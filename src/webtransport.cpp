#include "webtransport.hpp"

#include "fields.hpp"
#include "net.hpp"
#include "pico.hpp"

#include <nghttp3/nghttp3.h>
#include <ngtcp2/ngtcp2.h>
#include <ngtcp2/ngtcp2_crypto.h>
#include <ngtcp2/ngtcp2_crypto_picotls.h>
#include <picotls.h>
#include <picotls/mbedtls.h>
#include <psa/crypto.h>

#include <array>
#include <chrono>
#include <cstring>
#include <deque>
#include <map>
#include <vector>

/**
 * Usings
 */
using ansekai::wt::Transport;
using json = nlohmann::json;

/**
 * Constants
 */
constexpr std::size_t kCidSize = 18;
constexpr std::size_t kMaxPacket = 1452;          // Bytes of one UDP packet this client writes
constexpr std::size_t kMaxDatagram = 1000;        // A bigger packet takes the stream, a datagram has to fit one packet
constexpr std::size_t kMaxMessage = 16 * 1024 * 1024;
constexpr uint64_t kStreamWindow = 1 << 20;
constexpr uint64_t kConnectionWindow = 4 << 20;
constexpr int kOpenMs = 4000;  // A network that blocks UDP takes the WebSocket after this, the same wait as in a browser
constexpr int kListenMs = 20; // The longest the reader sleeps, a write of another thread may have moved a timer of QUIC
constexpr std::chrono::seconds kIdleTimeout(30);
constexpr std::chrono::seconds kKeepAlive(10); // The server drops a connection quiet for 30 seconds
constexpr uint64_t kWebTransportBidi = 0x41;
constexpr uint64_t kFileAhead = 1 << 20;     // Bytes of an upload that wait for their acks, the next piece waits above this
constexpr std::size_t kFilePiece = 64 * 1024;
constexpr uint64_t kFileStopped = 0x10c;      // H3_REQUEST_CANCELLED, a file the game stopped
constexpr std::size_t kMaxWaiting = 32;        // Datagrams that wait for the network, half a second of a game that sends one every frame
constexpr std::size_t kMaxBehind = 256 * 1024; // An input too big for a datagram is left out while the stream has more than this to send
constexpr int kLookMs = 50;                    // How often a wait looks whether it should stop

namespace
{
    constexpr uint8_t kAlpn[] = {'h', '3'};

    ngtcp2_tstamp now_ns()
    {
        return static_cast<ngtcp2_tstamp>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
    }

    // False when the crypto has no random numbers, nothing that has to be a secret goes out then
    bool random_bytes(uint8_t *data, std::size_t size)
    {
        return psa_generate_random(data, size) == PSA_SUCCESS;
    }

    void put_varint(std::string &out, uint64_t value)
    {
        if (value < 0x40)
        {
            out.push_back(static_cast<char>(value));
        }
        else if (value < 0x4000)
        {
            out.push_back(static_cast<char>(0x40 | (value >> 8)));
            out.push_back(static_cast<char>(value));
        }
        else if (value < 0x40000000)
        {
            for (int shift = 24; shift >= 0; shift -= 8)
            {
                out.push_back(static_cast<char>((shift == 24 ? 0x80 : 0) | ((value >> shift) & 0xff)));
            }
        }
        else
        {
            for (int shift = 56; shift >= 0; shift -= 8)
            {
                out.push_back(static_cast<char>((shift == 56 ? 0xc0 : 0) | ((value >> shift) & 0xff)));
            }
        }
    }

    // A varint of QUIC, false while the bytes aren't all there
    bool take_varint(std::string_view data, std::size_t &position, uint64_t &value)
    {
        if (position >= data.size())
        {
            return false;
        }

        std::size_t size = std::size_t{1} << (static_cast<uint8_t>(data[position]) >> 6);

        if (data.size() - position < size)
        {
            return false;
        }

        value = static_cast<uint8_t>(data[position]) & 0x3f;

        for (std::size_t index = 1; index < size; index++)
        {
            value = (value << 8) | static_cast<uint8_t>(data[position + index]);
        }

        position += size;
        return true;
    }

    // Bytes given to a stream, they stay until the server acks them
    // QUIC keeps pointers to what it sent and sends it again from there when a packet is lost, so bytes it has never move:
    // they sit in chunks that stay where they are, only the last chunk grows and only while QUIC has nothing of it
    struct Outgoing
    {
        std::deque<std::string> chunks;
        uint64_t base = 0;    // The stream offset of the first byte of the first chunk
        uint64_t size = 0;    // Bytes in the chunks
        uint64_t written = 0; // Bytes handed to QUIC, counted from base
        bool blocked = false;
        bool fin = false;
        bool fin_written = false;
        bool over = false; // What waits here never leaves anymore

        void append(std::string_view bytes)
        {
            if (bytes.empty())
            {
                return;
            }

            if (!chunks.empty() && written <= size - chunks.back().size())
            {
                chunks.back().append(bytes);
            }
            else
            {
                chunks.emplace_back(bytes);
            }

            size += bytes.size();
        }

        // In front of everything, only while QUIC has nothing yet
        void prepend(const std::string &bytes)
        {
            if (chunks.empty())
            {
                chunks.emplace_back(bytes);
            }
            else
            {
                chunks.front().insert(0, bytes);
            }

            size += bytes.size();
        }

        uint64_t unsent() const
        {
            return size - written;
        }

        bool waiting() const
        {
            return !over && (written < size || (fin && !fin_written));
        }

        // The next bytes for QUIC, from one chunk
        std::string_view next() const
        {
            uint64_t skip = written;

            for (const std::string &chunk : chunks)
            {
                if (skip < chunk.size())
                {
                    return std::string_view(chunk).substr(skip);
                }

                skip -= chunk.size();
            }

            return {};
        }

        void wrote(std::size_t count)
        {
            written += count;
            fin_written = fin && written == size;
        }

        // QUIC acks from the start of the stream on, a chunk goes once all of it was acked
        void acked(uint64_t offset, uint64_t length)
        {
            uint64_t end = offset + length;

            while (!chunks.empty() && base + chunks.front().size() <= end && chunks.front().size() <= written)
            {
                uint64_t gone = chunks.front().size();

                base += gone;
                size -= gone;
                written -= gone;
                chunks.pop_front();
            }
        }
    };

    // A file on a stream of its own, the caller takes what came and gives the room back to flow control as it goes
    struct FileStream
    {
        Outgoing out;
        std::string in;
        bool ended = false;    // The server ended its side or reset the stream
        bool closed = false;   // QUIC let the stream go, nothing of it is sent again
        bool finished = false; // The caller is done with it
    };

} // namespace

namespace ansekai::wt
{
    struct Transport::State
    {
        enum class Phase
        {
            Handshake,
            Connecting, // The CONNECT of the session waits for its answer
            Open,
            Failed,
        };

        net::Datagram socket;
        ngtcp2_sockaddr_union local{};
        ngtcp2_socklen local_size = 0;
        ngtcp2_sockaddr_union remote{};
        ngtcp2_socklen remote_size = 0;
        ngtcp2_conn *conn = nullptr;
        nghttp3_conn *h3 = nullptr;
        ptls_context_t context{};
        pico::Verifier verifier{};
        ngtcp2_crypto_picotls_ctx crypto{};
        pico::Tickets tickets{};
        std::string ticket; // Of an earlier session to this server, the handshake skips the certificate with it
        std::array<ptls_raw_extension_t, 2> extensions{}; // The transport parameters of QUIC go in the first, the second ends the list
        ngtcp2_crypto_conn_ref ref{};
        std::string authority;
        std::string target;

        std::mutex mutex; // Everything of QUIC and HTTP/3, the reader and the writers take turns
        std::condition_variable changed;
        Phase phase = Phase::Handshake;
        std::string error;
        int status = 0;
        bool answered = false;
        int64_t session = -1; // The CONNECT stream, the session has its id
        int64_t stream = -1;  // The stream both ways for what must arrive
        Outgoing out;
        std::map<int64_t, FileStream> files; // Streams of files, each until QUIC and the caller are both done with it
        std::deque<std::string> datagrams; // With the quarter of the session id in front
        std::string in;                    // Packets of the stream that aren't whole yet
        std::deque<std::string> arrived;   // Whole packets for the game, handed over outside the lock

        ~State()
        {
            if (h3 != nullptr)
            {
                nghttp3_conn_del(h3);
            }

            if (conn != nullptr)
            {
                ngtcp2_conn_del(conn);
            }

            if (crypto.ptls != nullptr)
            {
                ngtcp2_crypto_picotls_deconfigure_session(&crypto);
                ptls_free(crypto.ptls);
            }
        }

        ngtcp2_path path()
        {
            return {{&local.sa, local_size}, {&remote.sa, remote_size}, nullptr};
        }

        void fail(const std::string &why)
        {
            if (phase != Phase::Failed)
            {
                error = phase == Phase::Open ? "network_error" : why;
                phase = Phase::Failed;
                changed.notify_all();
            }
        }
    };
} // namespace ansekai::wt

namespace
{
    using State = Transport::State;

    void take_stream(State &state, const uint8_t *data, std::size_t size)
    {
        state.in.append(reinterpret_cast<const char *>(data), size);

        std::size_t position = 0;

        for (;;)
        {
            std::size_t start = position;
            uint64_t length = 0;

            if (!take_varint(state.in, position, length) || state.in.size() - position < length)
            {
                position = start;
                break;
            }

            if (length > kMaxMessage)
            {
                state.fail("network_error");
                return;
            }

            state.arrived.emplace_back(state.in, position, static_cast<std::size_t>(length));
            position += static_cast<std::size_t>(length);
        }

        state.in.erase(0, position);

        if (state.in.size() > kMaxMessage + 8)
        {
            state.fail("network_error");
        }
    }

    // HTTP/3

    int h3_recv_header(nghttp3_conn *, int64_t stream_id, int32_t, nghttp3_rcbuf *name, nghttp3_rcbuf *value, uint8_t, void *user_data, void *)
    {
        auto &state = *static_cast<State *>(user_data);
        nghttp3_vec key = nghttp3_rcbuf_get_buf(name);
        nghttp3_vec text = nghttp3_rcbuf_get_buf(value);

        if (stream_id == state.session && std::string_view(reinterpret_cast<const char *>(key.base), key.len) == ":status")
        {
            state.status = std::atoi(std::string(reinterpret_cast<const char *>(text.base), text.len).c_str());
        }

        return 0;
    }

    int h3_end_headers(nghttp3_conn *, int64_t stream_id, int, void *user_data, void *)
    {
        auto &state = *static_cast<State *>(user_data);

        if (stream_id == state.session)
        {
            state.answered = true;
        }

        return 0;
    }

    // Capsules on the CONNECT stream, like the close of the session, its end tells enough
    int h3_recv_data(nghttp3_conn *, int64_t stream_id, const uint8_t *, std::size_t size, void *user_data, void *)
    {
        auto &state = *static_cast<State *>(user_data);

        ngtcp2_conn_extend_max_stream_offset(state.conn, stream_id, size);
        ngtcp2_conn_extend_max_offset(state.conn, size);
        return 0;
    }

    int h3_deferred_consume(nghttp3_conn *, int64_t stream_id, std::size_t consumed, void *user_data, void *)
    {
        auto &state = *static_cast<State *>(user_data);

        ngtcp2_conn_extend_max_stream_offset(state.conn, stream_id, consumed);
        ngtcp2_conn_extend_max_offset(state.conn, consumed);
        return 0;
    }

    int h3_stop_sending(nghttp3_conn *, int64_t stream_id, uint64_t error, void *user_data, void *)
    {
        ngtcp2_conn_shutdown_stream_read(static_cast<State *>(user_data)->conn, 0, stream_id, error);
        return 0;
    }

    int h3_reset_stream(nghttp3_conn *, int64_t stream_id, uint64_t error, void *user_data, void *)
    {
        ngtcp2_conn_shutdown_stream_write(static_cast<State *>(user_data)->conn, 0, stream_id, error);
        return 0;
    }

    void h3_rand(uint8_t *data, std::size_t size)
    {
        random_bytes(data, size);
    }

    // The CONNECT stays open as long as the session, its body never ends
    nghttp3_ssize h3_never(nghttp3_conn *, int64_t, nghttp3_vec *, std::size_t, uint32_t *, void *, void *)
    {
        return NGHTTP3_ERR_WOULDBLOCK;
    }

    nghttp3_nv header(std::string_view name, std::string_view value)
    {
        return {reinterpret_cast<const uint8_t *>(name.data()), reinterpret_cast<const uint8_t *>(value.data()), name.size(), value.size(), NGHTTP3_NV_FLAG_NONE};
    }

    // HTTP/3 starts once the handshake is done, the session is asked for right away
    bool start_h3(State &state)
    {
        nghttp3_callbacks callbacks{};

        callbacks.recv_data = h3_recv_data;
        callbacks.deferred_consume = h3_deferred_consume;
        callbacks.recv_header = h3_recv_header;
        callbacks.end_headers = h3_end_headers;
        callbacks.stop_sending = h3_stop_sending;
        callbacks.reset_stream = h3_reset_stream;
        callbacks.rand = h3_rand;

        nghttp3_settings settings;

        nghttp3_settings_default(&settings);
        settings.qpack_max_dtable_capacity = 0;
        settings.qpack_blocked_streams = 0;
        settings.h3_datagram = 1;

        if (nghttp3_conn_client_new(&state.h3, &callbacks, &settings, nullptr, &state) != 0)
        {
            return false;
        }

        int64_t control = -1;
        int64_t encoder = -1;
        int64_t decoder = -1;

        if (ngtcp2_conn_open_uni_stream(state.conn, &control, nullptr) != 0 || ngtcp2_conn_open_uni_stream(state.conn, &encoder, nullptr) != 0 ||
            ngtcp2_conn_open_uni_stream(state.conn, &decoder, nullptr) != 0 || nghttp3_conn_bind_control_stream(state.h3, control) != 0 ||
            nghttp3_conn_bind_qpack_streams(state.h3, encoder, decoder) != 0 || ngtcp2_conn_open_bidi_stream(state.conn, &state.session, nullptr) != 0)
        {
            return false;
        }

        std::array<nghttp3_nv, 6> headers{
            header(":method", "CONNECT"),
            header(":protocol", "webtransport"),
            header(":scheme", "https"),
            header(":authority", state.authority),
            header(":path", state.target),
            header("sec-webtransport-http3-draft02", "1"),
        };
        nghttp3_data_reader reader{h3_never};

        state.phase = State::Phase::Connecting;
        return nghttp3_conn_submit_request(state.h3, state.session, headers.data(), headers.size(), &reader, nullptr) == 0;
    }

    // QUIC

    ngtcp2_conn *get_conn(ngtcp2_crypto_conn_ref *ref)
    {
        return static_cast<State *>(ref->user_data)->conn;
    }

    int quic_recv_stream_data(ngtcp2_conn *conn, uint32_t flags, int64_t stream_id, uint64_t, const uint8_t *data, std::size_t size, void *user_data, void *)
    {
        auto &state = *static_cast<State *>(user_data);

        if (stream_id == state.stream)
        {
            ngtcp2_conn_extend_max_stream_offset(conn, stream_id, size);
            ngtcp2_conn_extend_max_offset(conn, size);
            take_stream(state, data, size);
            return 0;
        }

        // The bytes of a file give their room on the stream back as the caller takes them
        if (auto file = state.files.find(stream_id); file != state.files.end())
        {
            file->second.in.append(reinterpret_cast<const char *>(data), size);
            file->second.ended = file->second.ended || (flags & NGTCP2_STREAM_DATA_FLAG_FIN) != 0;
            ngtcp2_conn_extend_max_offset(conn, size);
            state.changed.notify_all();
            return 0;
        }

        if (state.h3 == nullptr)
        {
            return 0;
        }

        nghttp3_ssize consumed = nghttp3_conn_read_stream2(state.h3, stream_id, data, size, (flags & NGTCP2_STREAM_DATA_FLAG_FIN) != 0 ? 1 : 0, now_ns());

        if (consumed < 0)
        {
            return NGTCP2_ERR_CALLBACK_FAILURE;
        }

        ngtcp2_conn_extend_max_stream_offset(conn, stream_id, static_cast<uint64_t>(consumed));
        ngtcp2_conn_extend_max_offset(conn, static_cast<uint64_t>(consumed));
        return 0;
    }

    int quic_acked(ngtcp2_conn *, int64_t stream_id, uint64_t offset, uint64_t length, void *user_data, void *)
    {
        auto &state = *static_cast<State *>(user_data);

        if (stream_id == state.stream)
        {
            state.out.acked(offset, length);
            return 0;
        }

        if (auto file = state.files.find(stream_id); file != state.files.end())
        {
            file->second.out.acked(offset, length);
            state.changed.notify_all();
            return 0;
        }

        return state.h3 != nullptr && nghttp3_conn_add_ack_offset(state.h3, stream_id, length) != 0 ? NGTCP2_ERR_CALLBACK_FAILURE : 0;
    }

    // The session ends with its CONNECT stream or with the stream that carries it
    int quic_stream_close(ngtcp2_conn *, uint32_t, int64_t stream_id, uint64_t rx_error, uint64_t, void *user_data, void *)
    {
        auto &state = *static_cast<State *>(user_data);

        if (stream_id == state.session || stream_id == state.stream)
        {
            state.fail("network_error");
        }

        if (auto file = state.files.find(stream_id); file != state.files.end())
        {
            file->second.closed = true;
            file->second.ended = true;

            if (file->second.finished)
            {
                state.files.erase(file);
            }

            state.changed.notify_all();
            return 0;
        }

        if (state.h3 != nullptr && stream_id != state.stream)
        {
            int result = nghttp3_conn_close_stream(state.h3, stream_id, rx_error == 0 ? NGHTTP3_H3_NO_ERROR : rx_error);

            if (result != 0 && result != NGHTTP3_ERR_STREAM_NOT_FOUND)
            {
                return NGTCP2_ERR_CALLBACK_FAILURE;
            }
        }

        return 0;
    }

    int quic_stream_reset(ngtcp2_conn *, int64_t stream_id, uint64_t, uint64_t, void *user_data, void *)
    {
        auto &state = *static_cast<State *>(user_data);

        if (auto file = state.files.find(stream_id); file != state.files.end())
        {
            file->second.ended = true;
            state.changed.notify_all();
            return 0;
        }

        if (state.h3 != nullptr && stream_id != state.stream)
        {
            nghttp3_conn_shutdown_stream_read(state.h3, stream_id);
        }

        return 0;
    }

    int quic_extend_max_stream_data(ngtcp2_conn *, int64_t stream_id, uint64_t, void *user_data, void *)
    {
        auto &state = *static_cast<State *>(user_data);

        if (stream_id == state.stream)
        {
            state.out.blocked = false;
        }
        else if (auto file = state.files.find(stream_id); file != state.files.end())
        {
            file->second.out.blocked = false;
        }
        else if (state.h3 != nullptr)
        {
            nghttp3_conn_unblock_stream(state.h3, stream_id);
        }

        return 0;
    }

    int quic_recv_datagram(ngtcp2_conn *, uint32_t, const uint8_t *data, std::size_t size, void *user_data)
    {
        auto &state = *static_cast<State *>(user_data);
        std::string_view bytes(reinterpret_cast<const char *>(data), size);
        std::size_t position = 0;
        uint64_t quarter = 0;

        if (take_varint(bytes, position, quarter) && state.session >= 0 && quarter == static_cast<uint64_t>(state.session) / 4)
        {
            state.arrived.emplace_back(bytes.substr(position));
        }

        return 0;
    }

    void quic_rand(uint8_t *data, std::size_t size, const ngtcp2_rand_ctx *)
    {
        random_bytes(data, size);
    }

    int quic_new_cid(ngtcp2_conn *, ngtcp2_cid *cid, ngtcp2_stateless_reset_token *token, std::size_t size, void *)
    {
        cid->datalen = size;
        return random_bytes(cid->data, size) && random_bytes(token->data, sizeof(token->data)) ? 0 : NGTCP2_ERR_CALLBACK_FAILURE;
    }

    bool start_quic(State &state, const ansekai::tls::Config &tls, const std::string &host, int port)
    {
        ngtcp2_callbacks callbacks{};

        callbacks.client_initial = ngtcp2_crypto_client_initial_cb;
        callbacks.recv_crypto_data = ngtcp2_crypto_recv_crypto_data_cb;
        callbacks.encrypt = ngtcp2_crypto_encrypt_cb;
        callbacks.decrypt = ngtcp2_crypto_decrypt_cb;
        callbacks.hp_mask = ngtcp2_crypto_hp_mask_cb;
        callbacks.recv_retry = ngtcp2_crypto_recv_retry_cb;
        callbacks.update_key = ngtcp2_crypto_update_key_cb;
        callbacks.delete_crypto_aead_ctx = ngtcp2_crypto_delete_crypto_aead_ctx_cb;
        callbacks.delete_crypto_cipher_ctx = ngtcp2_crypto_delete_crypto_cipher_ctx_cb;
        callbacks.get_path_challenge_data2 = ngtcp2_crypto_get_path_challenge_data2_cb;
        callbacks.version_negotiation = ngtcp2_crypto_version_negotiation_cb;
        callbacks.rand = quic_rand;
        callbacks.get_new_connection_id2 = quic_new_cid;
        callbacks.recv_stream_data = quic_recv_stream_data;
        callbacks.acked_stream_data_offset = quic_acked;
        callbacks.stream_close2 = quic_stream_close;
        callbacks.stream_reset = quic_stream_reset;
        callbacks.extend_max_stream_data = quic_extend_max_stream_data;
        callbacks.recv_datagram = quic_recv_datagram;

        ngtcp2_cid dcid;
        ngtcp2_cid scid;

        dcid.datalen = kCidSize;
        scid.datalen = kCidSize;

        if (!random_bytes(dcid.data, kCidSize) || !random_bytes(scid.data, kCidSize))
        {
            return false;
        }

        ngtcp2_settings settings;

        ngtcp2_settings_default(&settings);
        settings.initial_ts = now_ns();
        settings.max_tx_udp_payload_size = kMaxPacket;

        ngtcp2_transport_params params;

        ngtcp2_transport_params_default(&params);
        params.initial_max_stream_data_bidi_local = kStreamWindow;
        params.initial_max_stream_data_bidi_remote = kStreamWindow;
        params.initial_max_stream_data_uni = kStreamWindow;
        params.initial_max_data = kConnectionWindow;
        params.initial_max_streams_bidi = 0;
        params.initial_max_streams_uni = 3; // The control and QPACK streams of the server
        params.max_idle_timeout = static_cast<ngtcp2_duration>(std::chrono::duration_cast<std::chrono::nanoseconds>(kIdleTimeout).count());
        params.max_datagram_frame_size = 65535;

        ngtcp2_path path = state.path();

        if (ngtcp2_conn_client_new(&state.conn, &dcid, &scid, &path, NGTCP2_PROTO_VER_V1, &callbacks, &settings, &params, nullptr, &state) != 0)
        {
            return false;
        }

        ngtcp2_conn_set_keep_alive_timeout(state.conn, static_cast<ngtcp2_duration>(std::chrono::duration_cast<std::chrono::nanoseconds>(kKeepAlive).count()));

        ansekai::pico::configure(state.context, state.verifier, tls, host);
        state.ticket = ansekai::pico::remember(state.context, state.tickets, tls, "quic://" + host + ":" + std::to_string(port));

        if (ngtcp2_crypto_picotls_configure_client_context(&state.context) != 0)
        {
            return false;
        }

        ngtcp2_crypto_picotls_ctx_init(&state.crypto);
        state.crypto.ptls = ptls_client_new(&state.context);

        if (state.crypto.ptls == nullptr)
        {
            return false;
        }

        state.ref = {get_conn, &state};
        *ptls_get_data_ptr(state.crypto.ptls) = &state.ref;
        state.extensions[0].type = UINT16_MAX;
        state.extensions[1].type = UINT16_MAX;
        state.crypto.handshake_properties.additional_extensions = state.extensions.data();

        if (ngtcp2_crypto_picotls_configure_client_session(&state.crypto, state.conn) != 0)
        {
            return false;
        }

        static ptls_iovec_t protocols[] = {{const_cast<uint8_t *>(kAlpn), sizeof(kAlpn)}};

        state.crypto.handshake_properties.client.negotiated_protocols.list = protocols;
        state.crypto.handshake_properties.client.negotiated_protocols.count = 1;

        // No early data: a call of a game sent again by someone on the path must not run twice
        if (!state.ticket.empty())
        {
            state.crypto.handshake_properties.client.session_ticket = ptls_iovec_init(state.ticket.data(), state.ticket.size());
        }

        // An address never goes as a name
        if (!ansekai::pico::numeric(host))
        {
            ptls_set_server_name(state.crypto.ptls, host.c_str(), host.size());
        }

        ngtcp2_conn_set_tls_native_handle(state.conn, &state.crypto);
        return true;
    }

    // Write what waits: HTTP/3 first, then the stream of the session, then datagrams
    bool flush(State &state)
    {
        // Who waited on it was told what left, nothing follows
        if (state.phase == State::Phase::Failed)
        {
            return false;
        }

        std::array<uint8_t, kMaxPacket> packet{};
        ngtcp2_path path = state.path();
        ngtcp2_tstamp now = now_ns();

        for (int rounds = 0; rounds < 1024; rounds++)
        {
            ngtcp2_pkt_info info{};
            int64_t stream_id = -1;
            int fin = 0;
            std::array<nghttp3_vec, 16> vecs{};
            nghttp3_ssize count = 0;
            Outgoing *own = nullptr;

            if (state.h3 != nullptr && ngtcp2_conn_get_max_data_left(state.conn) > 0)
            {
                count = nghttp3_conn_writev_stream(state.h3, &stream_id, &fin, vecs.data(), vecs.size());

                if (count < 0)
                {
                    return false;
                }
            }

            // The stream of the calls goes before the files, a file never holds a call up
            if (stream_id < 0 && state.stream >= 0 && !state.out.blocked && state.out.waiting())
            {
                stream_id = state.stream;
                own = &state.out;
            }

            for (auto file = state.files.begin(); stream_id < 0 && file != state.files.end(); ++file)
            {
                if (!file->second.closed && !file->second.out.blocked && file->second.out.waiting())
                {
                    stream_id = file->first;
                    own = &file->second.out;
                }
            }

            if (own != nullptr)
            {
                std::string_view bytes = own->next();

                vecs[0] = {reinterpret_cast<uint8_t *>(const_cast<char *>(bytes.data())), bytes.size()};
                count = 1;
                fin = own->fin && own->written + bytes.size() == own->size ? 1 : 0;
            }

            ngtcp2_ssize accepted = -1;
            ngtcp2_ssize written = 0;

            if (stream_id < 0 && !state.datagrams.empty() && state.phase == State::Phase::Open)
            {
                int got = 0;
                ngtcp2_vec vec{reinterpret_cast<uint8_t *>(state.datagrams.front().data()), state.datagrams.front().size()};

                written = ngtcp2_conn_writev_datagram(state.conn, &path, &info, packet.data(), packet.size(), &got, NGTCP2_WRITE_DATAGRAM_FLAG_MORE, 0, &vec, 1, now);

                // A datagram that didn't fit this packet tries the next one, one that fits no packet is lost like any datagram may be
                if (got != 0 || written == NGTCP2_ERR_INVALID_ARGUMENT)
                {
                    state.datagrams.pop_front();
                }

                if (written == NGTCP2_ERR_WRITE_MORE || written == NGTCP2_ERR_INVALID_ARGUMENT)
                {
                    continue;
                }
            }
            else
            {
                uint32_t flags = NGTCP2_WRITE_STREAM_FLAG_MORE | (fin ? NGTCP2_WRITE_STREAM_FLAG_FIN : 0);

                written = ngtcp2_conn_writev_stream(state.conn, &path, &info, packet.data(), packet.size(), &accepted, flags, stream_id,
                                                    reinterpret_cast<const ngtcp2_vec *>(vecs.data()), static_cast<std::size_t>(count), now);
            }

            if (accepted >= 0 && stream_id >= 0)
            {
                if (own != nullptr)
                {
                    own->wrote(static_cast<std::size_t>(accepted));
                }
                else if (nghttp3_conn_add_write_offset(state.h3, stream_id, static_cast<std::size_t>(accepted)) != 0)
                {
                    return false;
                }
            }

            if (written < 0)
            {
                if (written == NGTCP2_ERR_STREAM_DATA_BLOCKED || written == NGTCP2_ERR_STREAM_SHUT_WR)
                {
                    if (own != nullptr)
                    {
                        own->blocked = true;
                    }
                    else if (state.h3 != nullptr)
                    {
                        written == NGTCP2_ERR_STREAM_DATA_BLOCKED ? nghttp3_conn_block_stream(state.h3, stream_id) : nghttp3_conn_shutdown_stream_write(state.h3, stream_id);
                    }

                    continue;
                }

                if (written == NGTCP2_ERR_WRITE_MORE)
                {
                    continue;
                }

                return false;
            }

            if (written == 0)
            {
                return true;
            }

            state.socket.send(packet.data(), static_cast<std::size_t>(written));
        }

        return true;
    }

    // Move on after what came: HTTP/3 once the handshake is done, the stream once the session is accepted
    bool advance(State &state)
    {
        if (state.phase == State::Phase::Handshake && ngtcp2_conn_get_handshake_completed(state.conn))
        {
            const char *protocol = ptls_get_negotiated_protocol(state.crypto.ptls);

            // A server that took the hybrid once is never taken without it, like over TCP
            if (!state.tickets.config->accept_group(state.tickets.server, state.verifier.host, ptls_get_negotiated_group(state.crypto.ptls) == PTLS_GROUP_X25519MLKEM768))
            {
                state.fail("tls_error");
                return false;
            }

            if (protocol == nullptr || std::string_view(protocol) != "h3" || !start_h3(state))
            {
                state.fail("network_error");
                return false;
            }
        }

        if (state.phase == State::Phase::Connecting && state.answered)
        {
            if (state.status != 200)
            {
                state.fail(state.status == 401 ? "invalid_ticket" : state.status == 404 ? "not_found" : state.status == 503 ? "server_busy" : "refused");
                return false;
            }

            if (ngtcp2_conn_open_bidi_stream(state.conn, &state.stream, nullptr) != 0)
            {
                state.fail("network_error");
                return false;
            }

            std::string head;

            put_varint(head, kWebTransportBidi);
            put_varint(head, static_cast<uint64_t>(state.session));
            state.out.prepend(head);
            state.phase = State::Phase::Open;
            state.changed.notify_all();
        }

        return true;
    }
} // namespace

/**
 * Constructor
 */
Transport::Transport(const tls::Config &tls, int timeout_ms, const net::Stop *stop) : tls_(tls), timeout_ms_(timeout_ms), stop_(stop), state_(std::make_unique<State>())
{
}

/**
 * Destructor
 */
Transport::~Transport()
{
    close();
}

/**
 * Reach the server over QUIC and open a session
 */
bool Transport::open(const std::string &host, int port, const std::string &target, std::string &error)
{
    State &state = *state_;

    if (!state.socket.connect(host, port, std::min(timeout_ms_, kOpenMs), error, stop_))
    {
        return false;
    }

    std::string local = state.socket.local_address();
    std::string remote = state.socket.remote_address();

    if (local.empty() || remote.empty() || local.size() > sizeof(state.local) || remote.size() > sizeof(state.remote))
    {
        error = "network_error";
        return false;
    }

    std::memcpy(&state.local, local.data(), local.size());
    std::memcpy(&state.remote, remote.data(), remote.size());
    state.local_size = static_cast<ngtcp2_socklen>(local.size());
    state.remote_size = static_cast<ngtcp2_socklen>(remote.size());
    state.authority = (host.find(':') != std::string::npos ? "[" + host + "]" : host) + ":" + std::to_string(port);
    state.target = target;

    {
        std::lock_guard lock(state.mutex);

        if (!start_quic(state, tls_, host, port) || !flush(state))
        {
            error = "network_error";
            return false;
        }
    }

    reader_ = std::thread([this] { read(); });

    std::unique_lock lock(state.mutex);
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(std::min(timeout_ms_, kOpenMs));
    bool settled = false;

    while (!settled && std::chrono::steady_clock::now() < deadline && !(stop_ && stop_->passed()))
    {
        settled = state.changed.wait_for(lock, std::chrono::milliseconds(kLookMs), [&state] { return state.phase == State::Phase::Open || state.phase == State::Phase::Failed; });
    }

    if (state.phase == State::Phase::Open)
    {
        heard_.heard();
        alive_ = true;
        return true;
    }

    error = settled ? state.error : "timeout";
    lock.unlock();
    close();
    return false;
}

/**
 * The thread of the transport: packets of the server, the timers of QUIC and what the game hears
 */
void Transport::read()
{
    State &state = *state_;
    std::array<unsigned char, 65536> buffer{};

    while (!stopping_)
    {
        int wait;

        {
            std::lock_guard lock(state.mutex);
            ngtcp2_tstamp expiry = ngtcp2_conn_get_expiry(state.conn);
            ngtcp2_tstamp now = now_ns();

            wait = expiry <= now ? 0 : static_cast<int>(std::min<ngtcp2_tstamp>((expiry - now) / 1000000 + 1, kListenMs));
        }

        int got = state.socket.receive(buffer.data(), buffer.size(), wait);
        bool failed = false;

        if (got > 0)
        {
            heard_.heard();
        }

        {
            std::lock_guard lock(state.mutex);

            while (got > 0 && !failed)
            {
                ngtcp2_path path = state.path();
                ngtcp2_pkt_info info{};

                failed = ngtcp2_conn_read_pkt(state.conn, &path, &info, buffer.data(), static_cast<std::size_t>(got), now_ns()) != 0;
                got = failed ? 0 : state.socket.receive(buffer.data(), buffer.size(), 0);
            }

            failed = failed || got == net::kFailed || got == net::kClosed;

            if (!failed && ngtcp2_conn_get_expiry(state.conn) <= now_ns())
            {
                failed = ngtcp2_conn_handle_expiry(state.conn, now_ns()) != 0;
            }

            failed = failed || !advance(state) || !flush(state) || state.phase == State::Phase::Failed;

            if (failed)
            {
                state.fail("network_error");
            }
        }

        deliver();

        if (failed)
        {
            break;
        }
    }

    // The server or the network ended it, not the game
    if (alive_.exchange(false) && !stopping_)
    {
        lose();
    }
}

// Hand what came to the game in order, it waits for listen
void Transport::deliver()
{
    std::lock_guard listening(listen_mutex_);

    if (!listening_)
    {
        return;
    }

    std::deque<std::string> arrived;

    {
        std::lock_guard lock(state_->mutex);

        arrived.swap(state_->arrived);
    }

    for (const auto &packet : arrived)
    {
        // A packet that isn't what it should be is dropped, the ones after it still count
        try
        {
            if (!packet.empty() && static_cast<unsigned char>(packet[0]) >= 0x80)
            {
                if (bytes_)
                {
                    bytes_(packet);
                }
            }
            else
            {
                take(packet);
            }
        }
        catch (const std::exception &)
        {
        }
    }
}

void Transport::listen(Push push, Lost lost, Bytes bytes)
{
    {
        std::lock_guard listening(listen_mutex_);

        push_ = std::move(push);
        lost_ = std::move(lost);
        bytes_ = std::move(bytes);
        listening_ = true;
    }

    deliver();
}

std::string Transport::protocol() const
{
    return "webtransport";
}

bool Transport::alive() const
{
    return alive_;
}

std::optional<json> Transport::call(const std::string &method, const json &params, const std::string &token, std::string &error, int wait_ms)
{
    json message = {{"method", method}, {"params", params.is_object() ? params : json::object()}};

    if (!token.empty())
    {
        message["token"] = token;
    }

    return request(std::move(message), error, wait_ms);
}

/**
 * Send a message and wait for the reply that names it
 */
std::optional<json> Transport::request(json message, std::string &error, int wait_ms)
{
    uint64_t id;

    {
        std::lock_guard lock(waiting_mutex_);

        id = next_id_++;
        replies_[id] = std::nullopt;
    }

    message["id"] = id;

    uint64_t end = 0;

    if (!send(message.dump(), &end))
    {
        error = end != 0 && !withdraw(end) ? "connection_lost" : "network_error";

        std::lock_guard lock(waiting_mutex_);

        replies_.erase(id);
        return std::nullopt;
    }

    auto wait = std::chrono::milliseconds(wait_ms > 0 ? std::min(wait_ms, timeout_ms_) : timeout_ms_);
    std::unique_lock lock(waiting_mutex_);
    bool heard = answered_.wait_for(lock, wait, [this, id] { return replies_[id].has_value() || !alive_; });
    auto reply = std::move(replies_[id]);

    replies_.erase(id);
    lock.unlock();

    if (!reply && heard)
    {
        error = withdraw(end) ? "network_error" : "connection_lost";
    }
    else if (!reply)
    {
        error = "timeout";
        silent_ = silent_ || quiet() >= wait;
    }

    return reply;
}

// A list is no call, the server says so and that is an answer. It names no call, so whoever waits for one looks whether any came
bool Transport::answers(int wait_ms)
{
    uint64_t before;

    {
        std::lock_guard lock(waiting_mutex_);

        before = heard_questions_;
    }

    if (!send("[]"))
    {
        return false;
    }

    auto wait = std::chrono::milliseconds(std::min(wait_ms, timeout_ms_));
    std::unique_lock lock(waiting_mutex_);
    bool heard = answered_.wait_for(lock, wait, [this, before] { return heard_questions_ != before || !alive_; });

    silent_ = silent_ || (!heard && quiet() >= wait);
    return heard_questions_ != before;
}

bool Transport::withdraw(uint64_t end)
{
    std::lock_guard lock(state_->mutex);

    if (state_->out.base + state_->out.written >= end)
    {
        return false;
    }

    // A session that failed writes nothing more
    state_->fail("network_error");
    return true;
}

bool Transport::send(const std::string &packet, uint64_t *end)
{
    std::string framed;

    put_varint(framed, packet.size());
    framed += packet;

    std::lock_guard lock(state_->mutex);
    State &state = *state_;

    // A server that stopped reading holds no more than a WebSocket would
    if (!alive_ || state.phase != State::Phase::Open || state.out.unsent() + framed.size() > kMaxMessage)
    {
        return false;
    }

    state.out.append(framed);

    if (end)
    {
        *end = state.out.base + state.out.size;
    }

    if (!flush(state))
    {
        state.fail("network_error");
        return false;
    }

    return true;
}

bool Transport::carries_files() const
{
    return true;
}

std::optional<json> Transport::file(const FileMove &move, std::string &error)
{
    State &state = *state_;
    int64_t id = -1;

    {
        std::lock_guard lock(state.mutex);

        if (!alive_ || state.phase != State::Phase::Open || ngtcp2_conn_open_bidi_stream(state.conn, &id, nullptr) != 0)
        {
            error = "network_error";
            return std::nullopt;
        }

        std::string head;

        put_varint(head, kWebTransportBidi);
        put_varint(head, static_cast<uint64_t>(state.session));
        head.push_back('\0');
        put_varint(head, move.head.size());
        head += move.head;

        FileStream &file = state.files[id];

        file.out.append(head);
        file.out.fin = move.body == nullptr || move.body->size == 0;

        if (!flush(state))
        {
            state.fail("network_error");
        }
    }

    // The stream stays in the table until QUIC let it go too, it may still send its bytes again until then
    auto finish = [&state, id](bool stop)
    {
        std::lock_guard lock(state.mutex);
        auto file = state.files.find(id);

        if (file == state.files.end())
        {
            return;
        }

        // A stopped file ends both ways, one the server answered early ends the bytes it still had to send
        if (!file->second.closed && (stop || !file->second.out.fin))
        {
            stop ? ngtcp2_conn_shutdown_stream(state.conn, 0, id, kFileStopped) : ngtcp2_conn_shutdown_stream_write(state.conn, 0, id, kFileStopped);
            flush(state);
        }

        file->second.finished = true;

        if (file->second.closed)
        {
            state.files.erase(file);
        }
    };
    auto stopped = [&move] { return move.stop != nullptr && move.stop->passed(); };
    auto failed = [&](const std::string &why)
    {
        error = why;

        // Nothing came on the whole session for as long as the file waited, the next one takes another road
        if (why == "timeout")
        {
            silent_ = silent_ || quiet() >= std::chrono::milliseconds(timeout_ms_);
        }

        // The server may have an upload once its last byte left, before that it has none
        if (move.body != nullptr && (why == "network_error" || why == "timeout"))
        {
            std::lock_guard lock(state.mutex);
            auto file = state.files.find(id);
            bool whole = file != state.files.end() && file->second.out.fin_written;

            error = !whole ? "network_error" : why == "timeout" ? "timeout" : "connection_lost";

            // It goes another way now, not one more byte of it leaves here
            if (file != state.files.end())
            {
                file->second.out.over = true;
            }
        }

        finish(true);
        return std::nullopt;
    };

    // The bytes of an upload go as fast as the server acks them
    if (move.body != nullptr && move.body->size > 0)
    {
        std::string chunk(kFilePiece, '\0');
        uint64_t sent = 0;
        uint64_t left = 0;
        auto moved = std::chrono::steady_clock::now();

        while (sent < move.body->size)
        {
            if (stopped())
            {
                return failed("aborted");
            }

            {
                std::unique_lock lock(state.mutex);
                FileStream &file = state.files[id];

                state.changed.wait_for(lock, std::chrono::milliseconds(kListenMs), [&] { return file.out.size < kFileAhead || file.ended || state.phase == State::Phase::Failed; });

                // The wait is for a server that takes nothing, a slow one goes on
                if (uint64_t now = file.out.base + file.out.written; now != left)
                {
                    left = now;
                    moved = std::chrono::steady_clock::now();
                }

                if (state.phase == State::Phase::Failed)
                {
                    lock.unlock();
                    return failed("network_error");
                }

                // The server answered before the last byte, like for a file too big
                if (file.ended)
                {
                    break;
                }

                if (file.out.size >= kFileAhead)
                {
                    if (std::chrono::steady_clock::now() - moved > std::chrono::milliseconds(timeout_ms_))
                    {
                        lock.unlock();
                        return failed("timeout");
                    }

                    continue;
                }
            }

            long read = move.body->read(chunk.data(), static_cast<std::size_t>(std::min<uint64_t>(chunk.size(), move.body->size - sent)));

            if (read <= 0)
            {
                return failed("read_failed");
            }

            sent += static_cast<uint64_t>(read);

            {
                std::lock_guard lock(state.mutex);
                FileStream &file = state.files[id];

                file.out.append(std::string_view(chunk.data(), static_cast<std::size_t>(read)));
                file.out.fin = sent == move.body->size;

                if (!flush(state))
                {
                    state.fail("network_error");
                }
            }

            if (move.progress && !move.progress(sent, move.body->size))
            {
                return failed("aborted");
            }
        }
    }

    // The answer: its head framed like a packet, then the bytes of a download until the end of the stream
    std::string head;
    std::optional<json> reply;
    uint64_t length = 0;
    uint64_t got = 0;
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms_);

    for (;;)
    {
        if (stopped())
        {
            return failed("aborted");
        }

        std::string taken;
        bool ended = false;

        {
            std::unique_lock lock(state.mutex);
            FileStream &file = state.files[id];

            state.changed.wait_for(lock, std::chrono::milliseconds(kListenMs), [&] { return !file.in.empty() || file.ended || state.phase == State::Phase::Failed; });

            if (state.phase == State::Phase::Failed)
            {
                lock.unlock();
                return failed("network_error");
            }

            taken = std::move(file.in);
            file.in.clear();
            ended = file.ended;

            // What the caller took makes room for more, the reader sends it with its next packets
            if (!taken.empty() && !file.closed)
            {
                ngtcp2_conn_extend_max_stream_offset(state.conn, id, taken.size());
                flush(state);
            }
        }

        if (!taken.empty())
        {
            deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms_);
        }

        std::string_view bytes = taken;

        if (!reply)
        {
            head += taken;
            bytes = {};

            std::size_t position = 0;
            uint64_t size = 0;

            if (take_varint(head, position, size) && head.size() - position >= size)
            {
                json parsed = read_json(head.substr(position, static_cast<std::size_t>(size)));

                reply = parsed.is_object() ? parsed : json::object();
                length = reply->contains("length") && (*reply)["length"].is_number_unsigned() ? (*reply)["length"].get<uint64_t>() : 0;
                head.erase(0, position + static_cast<std::size_t>(size));
                taken = std::move(head);
                bytes = taken;
            }
            else if (head.size() > kMaxMessage)
            {
                return failed("network_error");
            }
        }

        if (!bytes.empty())
        {
            got += bytes.size();

            if (got > length || !move.sink || !move.sink(bytes.data(), bytes.size()))
            {
                return failed(got > length ? "network_error" : "write_failed");
            }

            if (move.progress && !move.progress(got, length))
            {
                return failed("aborted");
            }
        }

        if (ended)
        {
            if (!reply || got < length)
            {
                return failed("network_error");
            }

            finish(false);
            return reply;
        }

        if (std::chrono::steady_clock::now() > deadline)
        {
            return failed("timeout");
        }
    }
}

bool Transport::send_datagram(const std::string &packet)
{
    if (packet.size() > kMaxDatagram)
    {
        {
            std::lock_guard lock(state_->mutex);

            if (state_->out.unsent() > kMaxBehind)
            {
                return false;
            }
        }

        return send(packet);
    }

    std::lock_guard lock(state_->mutex);
    State &state = *state_;

    if (!alive_ || state.phase != State::Phase::Open)
    {
        return false;
    }

    std::string datagram;

    put_varint(datagram, static_cast<uint64_t>(state.session) / 4);
    datagram += packet;
    state.datagrams.push_back(std::move(datagram));

    if (state.datagrams.size() > kMaxWaiting)
    {
        state.datagrams.pop_front();
    }

    if (!flush(state))
    {
        state.fail("network_error");
        return false;
    }

    return true;
}

void Transport::take(const std::string &text)
{
    json message = read_json(text);

    if (!message.is_object())
    {
        return;
    }

    if (message.contains("event"))
    {
        if (push_)
        {
            push_(text);
        }

        return;
    }

    // The answer to a question names no call
    bool question = message.contains("id") && message["id"].is_null() && message.contains("reply");

    if (!question && (!message.contains("id") || !message["id"].is_number_unsigned()))
    {
        return;
    }

    std::lock_guard lock(waiting_mutex_);

    if (question)
    {
        heard_questions_++;
        answered_.notify_all();
        return;
    }

    auto waiting = replies_.find(message["id"].get<uint64_t>());

    if (waiting != replies_.end())
    {
        waiting->second = message.value("reply", json::object());
        answered_.notify_all();
    }
}

// The session ended by itself: waiting calls stop and the owner hears it
void Transport::lose()
{
    {
        std::lock_guard lock(waiting_mutex_);

        answered_.notify_all();
    }

    Lost lost;

    {
        std::lock_guard listening(listen_mutex_);

        lost = lost_;
    }

    if (lost)
    {
        lost();
    }
}

bool Transport::resumed()
{
    std::lock_guard lock(state_->mutex);

    return state_->crypto.ptls && ptls_is_psk_handshake(state_->crypto.ptls);
}

std::string Transport::group()
{
    std::lock_guard lock(state_->mutex);

    return state_->crypto.ptls ? ansekai::pico::group_name(ptls_get_negotiated_group(state_->crypto.ptls)) : "";
}

void Transport::shutdown()
{
    stopping_ = true;
    alive_ = false;

    // A file that waits hears it too, the reader that would tell it is on its way out
    {
        std::lock_guard lock(state_->mutex);

        state_->fail("network_error");
    }

    std::lock_guard lock(waiting_mutex_);

    answered_.notify_all();
}

/**
 * Say goodbye to the server
 */
void Transport::close()
{
    stopping_ = true;

    {
        std::lock_guard lock(state_->mutex);
        State &state = *state_;

        // The server forgets the connection at once instead of after its idle time
        if (state.conn != nullptr && ngtcp2_conn_get_handshake_completed(state.conn) && !ngtcp2_conn_in_closing_period(state.conn) &&
            !ngtcp2_conn_in_draining_period(state.conn))
        {
            std::array<uint8_t, kMaxPacket> packet{};
            ngtcp2_path path = state.path();
            ngtcp2_pkt_info info{};
            ngtcp2_ccerr error;

            ngtcp2_ccerr_set_application_error(&error, NGHTTP3_H3_NO_ERROR, nullptr, 0);

            ngtcp2_ssize written = ngtcp2_conn_write_connection_close(state.conn, &path, &info, packet.data(), packet.size(), &error, now_ns());

            if (written > 0)
            {
                state.socket.send(packet.data(), static_cast<std::size_t>(written));
            }
        }

        // A file that waits hears it too, the reader that would tell it is on its way out
        state.fail("network_error");
    }

    alive_ = false;

    {
        std::lock_guard lock(waiting_mutex_);

        answered_.notify_all();
    }

    if (reader_.joinable() && reader_.get_id() != std::this_thread::get_id())
    {
        reader_.join();
    }
}
