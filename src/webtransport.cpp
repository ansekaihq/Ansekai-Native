#include "webtransport.hpp"

#include "net.hpp"

#include <mbedtls/md.h>
#include <mbedtls/pk.h>
#include <mbedtls/x509_crt.h>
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

namespace
{
    constexpr uint8_t kAlpn[] = {'h', '3'};

    // What a server may sign the handshake with, Mbed TLS checks each of them
    constexpr uint16_t kSignatures[] = {0x0403, 0x0503, 0x0603, 0x0804, 0x0805, 0x0806, UINT16_MAX};

    ngtcp2_tstamp now_ns()
    {
        return static_cast<ngtcp2_tstamp>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
    }

    void random_bytes(uint8_t *data, std::size_t size)
    {
        psa_generate_random(data, size);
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

    // Bytes given to the stream of the session, they stay until the server acks them
    struct Outgoing
    {
        std::string data;
        uint64_t base = 0;       // The stream offset of data[0]
        std::size_t written = 0; // Bytes handed to QUIC
        bool blocked = false;

        void acked(uint64_t offset, uint64_t length)
        {
            uint64_t end = offset + length;

            if (end <= base)
            {
                return;
            }

            std::size_t drop = static_cast<std::size_t>(std::min<uint64_t>(end - base, written));

            data.erase(0, drop);
            base += drop;
            written -= drop;
        }
    };

    // The TLS of QUIC checks the certificate with the roots of the client, the same way its TLS over TCP does
    struct Verifier
    {
        ptls_verify_certificate_t super;
        const ansekai::tls::Config *tls;
        std::string host;
    };

    // The handshake is signed with the key of the certificate, the chain was checked already
    int verify_signature(void *context, uint16_t algorithm, ptls_iovec_t data, ptls_iovec_t signature)
    {
        auto *chain = static_cast<mbedtls_x509_crt *>(context);
        int result = PTLS_ALERT_DECRYPT_ERROR;

        if (data.base != nullptr)
        {
            mbedtls_md_type_t md = MBEDTLS_MD_NONE;
            bool pss = (algorithm & 0xff00) == 0x0800;

            switch (algorithm)
            {
            case 0x0403:
            case 0x0804:
                md = MBEDTLS_MD_SHA256;
                break;
            case 0x0503:
            case 0x0805:
                md = MBEDTLS_MD_SHA384;
                break;
            case 0x0603:
            case 0x0806:
                md = MBEDTLS_MD_SHA512;
                break;
            default:
                break;
            }

            const mbedtls_md_info_t *info = mbedtls_md_info_from_type(md);
            unsigned char hash[MBEDTLS_MD_MAX_SIZE];

            if (info != nullptr && mbedtls_md(info, data.base, data.len, hash) == 0)
            {
                std::size_t size = mbedtls_md_get_size(info);
                int checked;

                if (pss)
                {
                    mbedtls_pk_rsassa_pss_options options{md, MBEDTLS_RSA_SALT_LEN_ANY};

                    checked = mbedtls_pk_get_type(&chain->pk) == MBEDTLS_PK_RSA
                                  ? mbedtls_pk_verify_ext(MBEDTLS_PK_RSASSA_PSS, &options, &chain->pk, md, hash, size, signature.base, signature.len)
                                  : -1;
                }
                else
                {
                    checked = mbedtls_pk_can_do(&chain->pk, MBEDTLS_PK_ECDSA) ? mbedtls_pk_verify(&chain->pk, md, hash, size, signature.base, signature.len) : -1;
                }

                result = checked == 0 ? 0 : PTLS_ALERT_DECRYPT_ERROR;
            }
        }

        // picotls calls this once, or once with nothing to let go
        mbedtls_x509_crt_free(chain);
        delete chain;
        return result;
    }

    int verify_certificate(ptls_verify_certificate_t *self, ptls_t *, const char *, int (**verify_sign)(void *, uint16_t, ptls_iovec_t, ptls_iovec_t), void **verify_data,
                           ptls_iovec_t *certificates, std::size_t count)
    {
        auto &verifier = *reinterpret_cast<Verifier *>(self);
        auto *chain = new mbedtls_x509_crt;

        mbedtls_x509_crt_init(chain);

        bool parsed = count > 0;

        for (std::size_t index = 0; index < count && parsed; index++)
        {
            parsed = mbedtls_x509_crt_parse_der(chain, certificates[index].base, certificates[index].len) == 0;
        }

        uint32_t flags = 0;

        // An address is checked against the addresses of the certificate, a name against its names
        if (!parsed || (!verifier.tls->insecure() && mbedtls_x509_crt_verify(chain, verifier.tls->roots(), nullptr, verifier.host.c_str(), &flags, nullptr, nullptr) != 0))
        {
            mbedtls_x509_crt_free(chain);
            delete chain;
            return PTLS_ALERT_BAD_CERTIFICATE;
        }

        *verify_sign = verify_signature;
        *verify_data = chain;
        return 0;
    }

    bool numeric(const std::string &host)
    {
        return host.find(':') != std::string::npos || host.find_first_not_of("0123456789.") == std::string::npos;
    }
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
        Verifier verifier{};
        ngtcp2_crypto_picotls_ctx crypto{};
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
        random_bytes(cid->data, size);
        cid->datalen = size;
        random_bytes(token->data, sizeof(token->data));
        return 0;
    }

    bool start_quic(State &state, const ansekai::tls::Config &tls, const std::string &host)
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
        random_bytes(dcid.data, kCidSize);
        random_bytes(scid.data, kCidSize);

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

        state.verifier = {{verify_certificate, kSignatures}, &tls, host};
        state.context.random_bytes = ptls_mbedtls_random_bytes;
        state.context.get_time = &ptls_get_time;
        state.context.key_exchanges = ptls_mbedtls_key_exchanges;
        state.context.cipher_suites = ptls_mbedtls_cipher_suites;
        state.context.verify_certificate = &state.verifier.super;
        state.context.require_dhe_on_psk = 1;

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

        // An address never goes as a name
        if (!numeric(host))
        {
            ptls_set_server_name(state.crypto.ptls, host.c_str(), host.size());
        }

        ngtcp2_conn_set_tls_native_handle(state.conn, &state.crypto);
        return true;
    }

    // Write what waits: HTTP/3 first, then the stream of the session, then datagrams
    bool flush(State &state)
    {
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
            bool own = false;

            if (state.h3 != nullptr && ngtcp2_conn_get_max_data_left(state.conn) > 0)
            {
                count = nghttp3_conn_writev_stream(state.h3, &stream_id, &fin, vecs.data(), vecs.size());

                if (count < 0)
                {
                    return false;
                }
            }

            if (stream_id < 0 && state.stream >= 0 && !state.out.blocked && state.out.written < state.out.data.size())
            {
                stream_id = state.stream;
                own = true;
                vecs[0] = {reinterpret_cast<uint8_t *>(state.out.data.data() + state.out.written), state.out.data.size() - state.out.written};
                count = 1;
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
                if (own)
                {
                    state.out.written += static_cast<std::size_t>(accepted);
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
                    if (own)
                    {
                        state.out.blocked = true;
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
                state.fail(state.status == 401 ? "invalid_ticket" : state.status == 404 ? "not_found" : state.status == 503 ? "server_busy" : "network_error");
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
            state.out.data.insert(0, head);
            state.phase = State::Phase::Open;
            state.changed.notify_all();
        }

        return true;
    }
} // namespace

/**
 * Constructor
 */
Transport::Transport(const tls::Config &tls, int timeout_ms) : tls_(tls), timeout_ms_(timeout_ms), state_(std::make_unique<State>())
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

    if (!state.socket.connect(host, port, std::min(timeout_ms_, kOpenMs), error))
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

        if (!start_quic(state, tls_, host) || !flush(state))
        {
            error = "network_error";
            return false;
        }
    }

    reader_ = std::thread([this] { read(); });

    std::unique_lock lock(state.mutex);
    bool settled = state.changed.wait_for(lock, std::chrono::milliseconds(std::min(timeout_ms_, kOpenMs)), [&state] { return state.phase == State::Phase::Open || state.phase == State::Phase::Failed; });

    if (state.phase == State::Phase::Open)
    {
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

std::optional<json> Transport::call(const std::string &method, const json &params, const std::string &token, std::string &error)
{
    json message = {{"method", method}, {"params", params.is_object() ? params : json::object()}};

    if (!token.empty())
    {
        message["token"] = token;
    }

    return request(std::move(message), error);
}

/**
 * Send a message and wait for the reply that names it
 */
std::optional<json> Transport::request(json message, std::string &error)
{
    uint64_t id;

    {
        std::lock_guard lock(waiting_mutex_);

        id = next_id_++;
        replies_[id] = std::nullopt;
    }

    message["id"] = id;

    if (!send(message.dump()))
    {
        std::lock_guard lock(waiting_mutex_);

        replies_.erase(id);
        error = "network_error";
        return std::nullopt;
    }

    std::unique_lock lock(waiting_mutex_);
    bool heard = answered_.wait_for(lock, std::chrono::milliseconds(timeout_ms_), [this, id] { return replies_[id].has_value() || !alive_; });
    auto reply = std::move(replies_[id]);

    replies_.erase(id);

    if (!reply)
    {
        error = heard ? "network_error" : "timeout";
    }

    return reply;
}

bool Transport::send(const std::string &packet)
{
    std::string framed;

    put_varint(framed, packet.size());
    framed += packet;

    std::lock_guard lock(state_->mutex);
    State &state = *state_;

    // A server that stopped reading holds no more than a WebSocket would
    if (!alive_ || state.phase != State::Phase::Open || state.out.data.size() - state.out.written + framed.size() > kMaxMessage)
    {
        return false;
    }

    state.out.data += framed;

    if (!flush(state))
    {
        state.fail("network_error");
        return false;
    }

    return true;
}

bool Transport::send_datagram(const std::string &packet)
{
    if (packet.size() > kMaxDatagram)
    {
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

    if (!flush(state))
    {
        state.fail("network_error");
        return false;
    }

    return true;
}

void Transport::take(const std::string &text)
{
    json message = json::parse(text, nullptr, false);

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

    if (!message.contains("id") || !message["id"].is_number_unsigned())
    {
        return;
    }

    std::lock_guard lock(waiting_mutex_);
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

void Transport::shutdown()
{
    stopping_ = true;
    alive_ = false;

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
