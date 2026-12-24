#include "tls.hpp"

#include "pico.hpp"
#include "roots.hpp"

#include <mbedtls/error.h>
#include <mbedtls/net_sockets.h>
#include <mbedtls/threading.h>
#include <psa/crypto.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <mutex>
#include <utility>

/**
 * Usings
 */
using ansekai::tls::Config;
using ansekai::tls::Session;

namespace
{
    constexpr const char *kPersonal = "ansekai native sdk";
    constexpr std::size_t kMaxHybrid = 64; // Servers kept for their hybrid, a game talks to a few

    // The locks of Mbed TLS are mutexes of the standard library
    void mutex_init(mbedtls_threading_mutex_t *mutex)
    {
        mutex->mutex = new std::mutex();
        mutex->is_valid = 1;
    }

    void mutex_free(mbedtls_threading_mutex_t *mutex)
    {
        if (mutex->is_valid)
        {
            delete static_cast<std::mutex *>(mutex->mutex);
            mutex->is_valid = 0;
        }
    }

    int mutex_lock(mbedtls_threading_mutex_t *mutex)
    {
        if (!mutex->is_valid)
        {
            return MBEDTLS_ERR_THREADING_BAD_INPUT_DATA;
        }

        static_cast<std::mutex *>(mutex->mutex)->lock();
        return 0;
    }

    int mutex_unlock(mbedtls_threading_mutex_t *mutex)
    {
        if (!mutex->is_valid)
        {
            return MBEDTLS_ERR_THREADING_BAD_INPUT_DATA;
        }

        static_cast<std::mutex *>(mutex->mutex)->unlock();
        return 0;
    }

    // Mbed TLS reads and writes through the socket of the SDK
    int send_bio(void *context, const unsigned char *data, std::size_t size)
    {
        auto &wire = *static_cast<Session::Wire *>(context);

        if (wire.kept)
        {
            wire.out.append(reinterpret_cast<const char *>(data), size);
            return static_cast<int>(size);
        }

        int sent = wire.socket.send(data, size, wire.timeout_ms);

        return sent >= 0 ? sent : sent == ansekai::net::kTimeout ? MBEDTLS_ERR_SSL_TIMEOUT : MBEDTLS_ERR_NET_SEND_FAILED;
    }

    int receive_bio(void *context, unsigned char *data, std::size_t size, uint32_t timeout_ms)
    {
        int read = static_cast<Session::Wire *>(context)->socket.receive(data, size, static_cast<int>(timeout_ms));

        if (read == ansekai::net::kTimeout)
        {
            return MBEDTLS_ERR_SSL_TIMEOUT;
        }

        if (read == ansekai::net::kClosed)
        {
            return 0;
        }

        return read >= 0 ? read : MBEDTLS_ERR_NET_RECV_FAILED;
    }

    int receive_now(void *context, unsigned char *data, std::size_t size)
    {
        int read = static_cast<Session::Wire *>(context)->socket.receive(data, size, 0);

        if (read == ansekai::net::kTimeout)
        {
            return MBEDTLS_ERR_SSL_WANT_READ;
        }

        if (read == ansekai::net::kClosed)
        {
            return 0;
        }

        return read >= 0 ? read : MBEDTLS_ERR_NET_RECV_FAILED;
    }

    // A read of Mbed TLS, for a server that only speaks TLS 1.2
    int receive_classic(mbedtls_ssl_context *context, unsigned char *data, std::size_t size, bool waiting)
    {
        while (true)
        {
            int read = mbedtls_ssl_read(context, data, size);

            // Nothing is there yet, a session that doesn't wait says so instead of trying again
            if (read == MBEDTLS_ERR_SSL_WANT_READ && !waiting)
            {
                return ansekai::net::kTimeout;
            }

            // TLS 1.3 sends tickets after the handshake, they aren't data
            if (read == MBEDTLS_ERR_SSL_WANT_READ || read == MBEDTLS_ERR_SSL_WANT_WRITE || read == MBEDTLS_ERR_SSL_RECEIVED_NEW_SESSION_TICKET)
            {
                continue;
            }

            if (read == MBEDTLS_ERR_SSL_TIMEOUT)
            {
                return ansekai::net::kTimeout;
            }

            if (read == 0 || read == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY)
            {
                return ansekai::net::kClosed;
            }

            return read < 0 ? ansekai::net::kFailed : read;
        }
    }
} // namespace

/**
 * Set up Mbed TLS for the process once
 */
void ansekai::tls::start()
{
    static std::once_flag once;

    std::call_once(once, [] {
        mbedtls_threading_set_alt(mutex_init, mutex_free, mutex_lock, mutex_unlock);
        psa_crypto_init();
    });
}

/**
 * Constructor
 */
Config::Config(const std::string &extra_pem, bool insecure, int timeout_ms) : insecure_(insecure), timeout_ms_(timeout_ms)
{
    start();
    mbedtls_entropy_init(&entropy_);
    mbedtls_ctr_drbg_init(&random_);
    mbedtls_x509_crt_init(&roots_);
    mbedtls_ssl_config_init(&config_);

    if (mbedtls_ctr_drbg_seed(&random_, mbedtls_entropy_func, &entropy_, reinterpret_cast<const unsigned char *>(kPersonal), std::char_traits<char>::length(kPersonal)) != 0)
    {
        error_ = "no_random";
    }

    // A root the parser doesn't know is skipped, the others still count
    mbedtls_x509_crt_parse(&roots_, kRoots, kRootsSize);

    if (!extra_pem.empty() && mbedtls_x509_crt_parse(&roots_, reinterpret_cast<const unsigned char *>(extra_pem.c_str()), extra_pem.size() + 1) < 0)
    {
        error_ = "invalid_ca_pem";
    }

    mbedtls_ssl_config_defaults(&config_, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT);
    mbedtls_ssl_conf_min_tls_version(&config_, MBEDTLS_SSL_VERSION_TLS1_2);
    // Optional keeps the result of the check for the handshake to read: only a server on this machine goes on without it
    mbedtls_ssl_conf_authmode(&config_, insecure ? MBEDTLS_SSL_VERIFY_OPTIONAL : MBEDTLS_SSL_VERIFY_REQUIRED);
    mbedtls_ssl_conf_ca_chain(&config_, &roots_, nullptr);
    mbedtls_ssl_conf_rng(&config_, mbedtls_ctr_drbg_random, &random_);
    mbedtls_ssl_conf_read_timeout(&config_, static_cast<uint32_t>(timeout_ms));
}

/**
 * Destructor
 */
Config::~Config()
{
    mbedtls_ssl_config_free(&config_);
    mbedtls_x509_crt_free(&roots_);
    mbedtls_ctr_drbg_free(&random_);
    mbedtls_entropy_free(&entropy_);
}

const mbedtls_ssl_config *Config::get() const
{
    return &config_;
}

const std::string &Config::error() const
{
    return error_;
}

// Mbed TLS takes the roots without const, it never changes them while it checks
mbedtls_x509_crt *Config::roots() const
{
    return const_cast<mbedtls_x509_crt *>(&roots_);
}

std::string Config::take_ticket(const std::string &server) const
{
    std::lock_guard lock(tickets_mutex_);
    auto found = tickets_.find(server);

    if (found == tickets_.end())
    {
        return "";
    }

    std::string ticket = found->second.until > std::chrono::steady_clock::now() ? std::move(found->second.data) : "";

    tickets_.erase(found);
    return ticket;
}

void Config::keep_ticket(const std::string &server, std::string ticket, uint32_t lifetime) const
{
    std::lock_guard lock(tickets_mutex_);

    // A day at most, whatever the server says, a ticket that old is a key nobody should lean on
    tickets_[server] = {std::move(ticket), std::chrono::steady_clock::now() + std::chrono::seconds(std::min<uint32_t>(lifetime == 0 ? 3600 : lifetime, 86400))};
}

void Config::remember_hybrid(std::set<std::string> known, std::function<void(const std::set<std::string> &)> changed)
{
    std::lock_guard lock(hybrid_mutex_);

    hybrid_ = std::move(known);
    hybrid_changed_ = std::move(changed);
}

bool Config::knows_hybrid(const std::string &server) const
{
    std::lock_guard lock(hybrid_mutex_);

    return hybrid_.contains(server);
}

bool Config::accept_group(const std::string &server, const std::string &host, bool hybrid) const
{
    if (!hybrid)
    {
        return !knows_hybrid(server);
    }

    std::lock_guard lock(hybrid_mutex_);

    // A server nobody checked the certificate of proves nothing, and the first ones stay when the list is full
    if (!insecure(host) && hybrid_.size() < kMaxHybrid && hybrid_.insert(server).second && hybrid_changed_)
    {
        hybrid_changed_(hybrid_);
    }

    return true;
}

bool Config::insecure(const std::string &host) const
{
    return insecure_ && net::loopback(host);
}

int Config::timeout_ms() const
{
    return timeout_ms_;
}

namespace ansekai::tls
{
    // A connection of picotls: what came from the socket and isn't read yet, and what it decrypted and the caller hasn't taken
    struct Session::Modern
    {
        ptls_context_t context{};
        pico::Verifier verifier{};
        pico::Tickets tickets{};
        std::string ticket;
        ptls_t *tls = nullptr;
        ptls_handshake_properties_t properties{};
        std::string in;
        std::string plain;

        ~Modern()
        {
            if (tls)
            {
                ptls_free(tls);
            }
        }
    };
} // namespace ansekai::tls

namespace
{
    constexpr int kPeerAlert = PTLS_ERROR_CLASS_PEER_ALERT;

    // Write what picotls put in a buffer, all of it or an error of net
    int flush(ansekai::net::Socket &socket, ptls_buffer_t &buffer, int timeout_ms)
    {
        int sent = buffer.off == 0 ? 0 : socket.send(buffer.base, buffer.off, timeout_ms);

        ptls_buffer_dispose(&buffer);
        return sent;
    }
} // namespace

/**
 * Constructor
 */
Session::Session(const Config &config, net::Socket &socket) : config_(config), socket_(socket), wire_{socket, config.timeout_ms(), false, {}}
{
    mbedtls_ssl_init(&context_);
}

/**
 * Destructor
 */
Session::~Session()
{
    // One that doesn't wait said it through its outbox already. Nobody waits for a network that takes nothing here
    if (waiting_)
    {
        std::string last = goodbye();

        socket_.send_some(reinterpret_cast<const unsigned char *>(last.data()), last.size());
    }

    mbedtls_ssl_free(&context_);
}

std::string Session::goodbye()
{
    if (classic_)
    {
        wire_.kept = true;
        mbedtls_ssl_close_notify(&context_);

        return std::exchange(wire_.out, {});
    }

    if (!modern_ || !modern_->tls || !ptls_handshake_is_complete(modern_->tls))
    {
        return "";
    }

    ptls_buffer_t buffer;

    ptls_buffer_init(&buffer, const_cast<char *>(""), 0);
    ptls_send_alert(modern_->tls, &buffer, PTLS_ALERT_LEVEL_WARNING, PTLS_ALERT_CLOSE_NOTIFY);

    std::string last(reinterpret_cast<const char *>(buffer.base), buffer.off);

    ptls_buffer_dispose(&buffer);
    return last;
}

/**
 * Agree on keys and check the certificate
 */
bool Session::handshake(const std::string &host, int port, std::string &error)
{
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(config_.timeout_ms());
    auto left = [&deadline] { return std::max(0, static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now()).count())); };

    modern_ = std::make_unique<Modern>();
    pico::configure(modern_->context, modern_->verifier, config_, host);

    std::string server = host + ":" + std::to_string(port);

    // A ticket of an earlier connection skips the certificate, the key exchange still runs so the key stays new and quantum safe
    modern_->ticket = pico::remember(modern_->context, modern_->tickets, config_, server);

    if (!modern_->ticket.empty())
    {
        modern_->properties.client.session_ticket = ptls_iovec_init(modern_->ticket.data(), modern_->ticket.size());
    }

    modern_->tls = ptls_client_new(&modern_->context);

    if (!modern_->tls)
    {
        error = "tls_error";
        return false;
    }

    if (!pico::numeric(host))
    {
        ptls_set_server_name(modern_->tls, host.c_str(), host.size());
    }

    for (;;)
    {
        ptls_buffer_t buffer;
        std::size_t used = modern_->in.size();

        ptls_buffer_init(&buffer, const_cast<char *>(""), 0);

        int result = ptls_handshake(modern_->tls, &buffer, modern_->in.data(), &used, &modern_->properties);

        modern_->in.erase(0, used);

        if (int sent = flush(socket_, buffer, left()); sent < 0)
        {
            error = sent == net::kTimeout ? "timeout" : "network_error";
            return false;
        }

        // What came after the handshake in the same read is data, it waits in the buffer for receive
        if (result == 0)
        {
            bool accepted = config_.accept_group(server, host, ptls_get_negotiated_group(modern_->tls) == PTLS_GROUP_X25519MLKEM768);

            error = accepted ? error : "tls_error";
            return accepted;
        }

        if (result != PTLS_ERROR_IN_PROGRESS)
        {
            // A server of TLS 1.2 refuses the version, it is reached again and Mbed TLS speaks its version
            // An alert before the keys comes from anyone on the way, a server known for the hybrid doesn't say this
            if ((result == kPeerAlert + PTLS_ALERT_PROTOCOL_VERSION || result == kPeerAlert + PTLS_ALERT_HANDSHAKE_FAILURE) && !config_.knows_hybrid(server))
            {
                modern_.reset();
                socket_.close();

                return socket_.connect(host, port, left(), error) && classic_handshake(host, error);
            }

            error = result == PTLS_ALERT_BAD_CERTIFICATE ? "certificate_error" : "tls_error";
            return false;
        }

        unsigned char chunk[16384];
        int read = socket_.receive(chunk, sizeof(chunk), left());

        if (read <= 0)
        {
            error = read == net::kTimeout ? "timeout" : "network_error";
            return false;
        }

        modern_->in.append(reinterpret_cast<const char *>(chunk), static_cast<std::size_t>(read));
    }
}

bool Session::classic_handshake(const std::string &host, std::string &error)
{
    classic_ = true;
    mbedtls_ssl_setup(&context_, config_.get());
    mbedtls_ssl_set_bio(&context_, &wire_, send_bio, nullptr, receive_bio);
    mbedtls_ssl_set_hostname(&context_, host.c_str());

    int result;

    do
    {
        result = mbedtls_ssl_handshake(&context_);
    } while (result == MBEDTLS_ERR_SSL_WANT_READ || result == MBEDTLS_ERR_SSL_WANT_WRITE);

    if (result == 0 && mbedtls_ssl_get_verify_result(&context_) != 0 && !config_.insecure(host))
    {
        error = "certificate_error";
        return false;
    }

    if (result == 0)
    {
        return true;
    }

    error = result == MBEDTLS_ERR_SSL_TIMEOUT ? "timeout" : result == MBEDTLS_ERR_X509_CERT_VERIFY_FAILED ? "certificate_error" : "tls_error";
    return false;
}

bool Session::resumed() const
{
    return !classic_ && modern_ && modern_->tls && ptls_is_psk_handshake(modern_->tls);
}

std::string Session::group() const
{
    return classic_ ? "TLS 1.2" : modern_ && modern_->tls ? pico::group_name(ptls_get_negotiated_group(modern_->tls)) : "";
}

void Session::stop_waiting()
{
    waiting_ = false;
    wire_.kept = true;

    if (classic_)
    {
        mbedtls_ssl_set_bio(&context_, &wire_, send_bio, receive_now, nullptr);
    }
}

bool Session::seal(const std::string &message, std::string &out)
{
    auto data = reinterpret_cast<const unsigned char *>(message.data());

    if (!classic_)
    {
        ptls_buffer_t buffer;

        ptls_buffer_init(&buffer, const_cast<char *>(""), 0);

        bool sealed = modern_ && ptls_send(modern_->tls, &buffer, data, message.size()) == 0;

        if (sealed)
        {
            out.assign(reinterpret_cast<const char *>(buffer.base), buffer.off);
        }

        ptls_buffer_dispose(&buffer);
        return sealed;
    }

    if (send(data, message.size()) < 0)
    {
        return false;
    }

    out = std::exchange(wire_.out, {});
    return true;
}

bool Session::idle()
{
    // Tickets come after the handshake, they are read here and count as nothing
    unsigned char byte;
    bool waited = std::exchange(waiting_, false);

    if (classic_)
    {
        mbedtls_ssl_set_bio(&context_, &wire_, send_bio, receive_now, nullptr);
    }

    int read = receive(&byte, 1);

    waiting_ = waited;

    if (classic_ && waited)
    {
        mbedtls_ssl_set_bio(&context_, &wire_, send_bio, nullptr, receive_bio);
    }

    return read == net::kTimeout;
}

int Session::send(const unsigned char *data, std::size_t size)
{
    if (!classic_)
    {
        ptls_buffer_t buffer;

        ptls_buffer_init(&buffer, const_cast<char *>(""), 0);

        if (!modern_ || ptls_send(modern_->tls, &buffer, data, size) != 0)
        {
            ptls_buffer_dispose(&buffer);
            return net::kFailed;
        }

        int sent = flush(socket_, buffer, config_.timeout_ms());

        return sent < 0 ? sent : static_cast<int>(size);
    }

    std::size_t sent = 0;

    while (sent < size)
    {
        int written = mbedtls_ssl_write(&context_, data + sent, size - sent);

        if (written == MBEDTLS_ERR_SSL_WANT_READ || written == MBEDTLS_ERR_SSL_WANT_WRITE)
        {
            continue;
        }

        if (written < 0)
        {
            return written == MBEDTLS_ERR_SSL_TIMEOUT ? net::kTimeout : net::kFailed;
        }

        sent += static_cast<std::size_t>(written);
    }

    return static_cast<int>(sent);
}

int Session::receive(unsigned char *data, std::size_t size)
{
    if (classic_)
    {
        return receive_classic(&context_, data, size, waiting_);
    }

    if (!modern_)
    {
        return net::kFailed;
    }

    for (;;)
    {
        if (!modern_->plain.empty())
        {
            std::size_t count = std::min(size, modern_->plain.size());

            std::memcpy(data, modern_->plain.data(), count);
            modern_->plain.erase(0, count);
            return static_cast<int>(count);
        }

        // Records that came already, a ticket after the handshake decrypts to nothing and the loop reads on
        if (!modern_->in.empty())
        {
            ptls_buffer_t buffer;
            std::size_t used = modern_->in.size();

            ptls_buffer_init(&buffer, const_cast<char *>(""), 0);

            int result = ptls_receive(modern_->tls, &buffer, modern_->in.data(), &used);

            modern_->in.erase(0, used);

            if (result == 0)
            {
                modern_->plain.append(reinterpret_cast<const char *>(buffer.base), buffer.off);
                ptls_buffer_dispose(&buffer);
                continue;
            }

            ptls_buffer_dispose(&buffer);
            return result == kPeerAlert + PTLS_ALERT_CLOSE_NOTIFY ? net::kClosed : net::kFailed;
        }

        unsigned char chunk[16384];
        int read = socket_.receive(chunk, sizeof(chunk), waiting_ ? config_.timeout_ms() : 0);

        if (read <= 0)
        {
            return read == 0 ? net::kClosed : read;
        }

        modern_->in.append(reinterpret_cast<const char *>(chunk), static_cast<std::size_t>(read));
    }
}
