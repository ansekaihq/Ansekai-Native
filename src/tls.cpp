#include "tls.hpp"

#include "roots.hpp"

#include <mbedtls/error.h>
#include <mbedtls/net_sockets.h>
#include <mbedtls/threading.h>
#include <psa/crypto.h>

#include <mutex>

/**
 * Usings
 */
using anteiku::tls::Config;
using anteiku::tls::Session;

namespace
{
    constexpr const char *kPersonal = "anteiku native sdk";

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
        int sent = static_cast<anteiku::net::Socket *>(context)->send(data, size);

        return sent >= 0 ? sent : MBEDTLS_ERR_NET_SEND_FAILED;
    }

    int receive_bio(void *context, unsigned char *data, std::size_t size, uint32_t timeout_ms)
    {
        int read = static_cast<anteiku::net::Socket *>(context)->receive(data, size, static_cast<int>(timeout_ms));

        if (read == anteiku::net::kTimeout)
        {
            return MBEDTLS_ERR_SSL_TIMEOUT;
        }

        if (read == anteiku::net::kClosed)
        {
            return 0;
        }

        return read >= 0 ? read : MBEDTLS_ERR_NET_RECV_FAILED;
    }

    int receive_now(void *context, unsigned char *data, std::size_t size)
    {
        int read = static_cast<anteiku::net::Socket *>(context)->receive(data, size, 0);

        if (read == anteiku::net::kTimeout)
        {
            return MBEDTLS_ERR_SSL_WANT_READ;
        }

        if (read == anteiku::net::kClosed)
        {
            return 0;
        }

        return read >= 0 ? read : MBEDTLS_ERR_NET_RECV_FAILED;
    }
} // namespace

/**
 * Set up Mbed TLS for the process once
 */
void anteiku::tls::start()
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
Config::Config(const std::string &extra_pem, bool insecure, int timeout_ms) : insecure_(insecure)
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
    mbedtls_ssl_conf_authmode(&config_, insecure ? MBEDTLS_SSL_VERIFY_NONE : MBEDTLS_SSL_VERIFY_REQUIRED);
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

bool Config::insecure() const
{
    return insecure_;
}

/**
 * Constructor
 */
Session::Session(const Config &config, net::Socket &socket) : socket_(socket)
{
    mbedtls_ssl_init(&context_);
    mbedtls_ssl_setup(&context_, config.get());
    mbedtls_ssl_set_bio(&context_, &socket_, send_bio, nullptr, receive_bio);
}

/**
 * Destructor
 */
Session::~Session()
{
    mbedtls_ssl_close_notify(&context_);
    mbedtls_ssl_free(&context_);
}

/**
 * Agree on keys and check the certificate
 */
bool Session::handshake(const std::string &host, std::string &error)
{
    mbedtls_ssl_set_hostname(&context_, host.c_str());

    int result;

    do
    {
        result = mbedtls_ssl_handshake(&context_);
    } while (result == MBEDTLS_ERR_SSL_WANT_READ || result == MBEDTLS_ERR_SSL_WANT_WRITE);

    if (result == 0)
    {
        return true;
    }

    error = result == MBEDTLS_ERR_SSL_TIMEOUT ? "timeout" : result == MBEDTLS_ERR_X509_CERT_VERIFY_FAILED ? "certificate_error" : "tls_error";
    return false;
}

void Session::stop_waiting()
{
    waiting_ = false;
    mbedtls_ssl_set_bio(&context_, &socket_, send_bio, receive_now, nullptr);
}

int Session::send(const unsigned char *data, std::size_t size)
{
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
            return net::kFailed;
        }

        sent += static_cast<std::size_t>(written);
    }

    return static_cast<int>(sent);
}

int Session::receive(unsigned char *data, std::size_t size)
{
    while (true)
    {
        int read = mbedtls_ssl_read(&context_, data, size);

        // Nothing is there yet, a session that doesn't wait says so instead of trying again
        if (read == MBEDTLS_ERR_SSL_WANT_READ && !waiting_)
        {
            return net::kTimeout;
        }

        // TLS 1.3 sends tickets after the handshake, they aren't data
        if (read == MBEDTLS_ERR_SSL_WANT_READ || read == MBEDTLS_ERR_SSL_WANT_WRITE || read == MBEDTLS_ERR_SSL_RECEIVED_NEW_SESSION_TICKET)
        {
            continue;
        }

        if (read == MBEDTLS_ERR_SSL_TIMEOUT)
        {
            return net::kTimeout;
        }

        if (read == 0 || read == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY)
        {
            return net::kClosed;
        }

        return read < 0 ? net::kFailed : read;
    }
}
