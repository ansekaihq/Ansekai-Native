#pragma once

#include "net.hpp"

#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>
#include <mbedtls/ssl.h>
#include <mbedtls/x509_crt.h>

#include <string>

namespace ansekai::tls
{
    // What every TLS connection of one client shares: the roots it trusts and its random numbers
    class Config
    {
    public:
        // Extra roots in PEM are trusted besides the built in ones, insecure trusts any certificate
        Config(const std::string &extra_pem, bool insecure, int timeout_ms);

        // Destructor
        ~Config();

        Config(const Config &) = delete;
        Config &operator=(const Config &) = delete;

        const mbedtls_ssl_config *get() const;

        // Why the roots couldn't be read, empty when they could
        const std::string &error() const;

        // For checks of certificates outside a TLS connection of Mbed TLS, like the TLS of QUIC
        mbedtls_x509_crt *roots() const;
        bool insecure() const;

    private:
        mbedtls_entropy_context entropy_;
        mbedtls_ctr_drbg_context random_;
        mbedtls_x509_crt roots_;
        mbedtls_ssl_config config_;
        std::string error_;
        bool insecure_;
    };

    // One TLS connection over a socket
    class Session
    {
    public:
        Session(const Config &config, net::Socket &socket);

        // Destructor
        ~Session();

        Session(const Session &) = delete;
        Session &operator=(const Session &) = delete;

        // Agree on keys and check that the certificate belongs to the host
        bool handshake(const std::string &host, std::string &error);

        // From now on a read never waits, it gives net::kTimeout when nothing is there, for a socket another thread watches
        void stop_waiting();

        int send(const unsigned char *data, std::size_t size);

        // A count of bytes, or one of the results of net
        int receive(unsigned char *data, std::size_t size);

    private:
        mbedtls_ssl_context context_;
        net::Socket &socket_;
        bool waiting_ = true;
    };

    // Set up Mbed TLS for the process once: its locks and its crypto
    void start();
} // namespace ansekai::tls
