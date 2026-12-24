#pragma once

#include "net.hpp"

#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>
#include <mbedtls/ssl.h>
#include <mbedtls/x509_crt.h>

#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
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

        // For checks of certificates outside a TLS connection of Mbed TLS, like the one of picotls
        mbedtls_x509_crt *roots() const;
        // Insecure is for a server on this machine only: a home somewhere else is checked however the game was set up
        bool insecure(const std::string &host) const;
        int timeout_ms() const;

        // A ticket a server gave to come back without its certificate, by host and port, each one is used once
        std::string take_ticket(const std::string &server) const;
        void keep_ticket(const std::string &server, std::string ticket, uint32_t lifetime) const;

        // A server that agreed on X25519MLKEM768 once is never taken without it again, by host and port like the tickets
        // The ones known from earlier runs, and who keeps the list when a new one joins it
        void remember_hybrid(std::set<std::string> known, std::function<void(const std::set<std::string> &)> changed);
        bool knows_hybrid(const std::string &server) const;

        // What a connection agreed on, false when this server gave more before
        bool accept_group(const std::string &server, const std::string &host, bool hybrid) const;

    private:
        mbedtls_entropy_context entropy_;
        mbedtls_ctr_drbg_context random_;
        mbedtls_x509_crt roots_;
        mbedtls_ssl_config config_;
        std::string error_;
        bool insecure_;
        int timeout_ms_;

        struct Ticket
        {
            std::string data;
            std::chrono::steady_clock::time_point until;
        };

        mutable std::map<std::string, Ticket> tickets_;
        mutable std::mutex tickets_mutex_;

        mutable std::set<std::string> hybrid_;
        std::function<void(const std::set<std::string> &)> hybrid_changed_;
        mutable std::mutex hybrid_mutex_;
    };

    // One TLS connection over a socket: TLS 1.3 of picotls with X25519MLKEM768 first, so the key stays safe from a quantum computer later
    // A server that only speaks TLS 1.2 is reached again with Mbed TLS, unless it spoke TLS 1.3 with the hybrid before
    class Session
    {
    public:
        Session(const Config &config, net::Socket &socket);

        // Destructor
        ~Session();

        Session(const Session &) = delete;
        Session &operator=(const Session &) = delete;

        // Agree on keys and check that the certificate belongs to the host, the port is for reaching it again with TLS 1.2
        bool handshake(const std::string &host, int port, std::string &error);

        // From now on a read never waits, it gives net::kTimeout when nothing is there, and nothing is written here anymore: what goes out comes from seal
        // For a socket another thread watches
        void stop_waiting();

        int send(const unsigned char *data, std::size_t size);

        // What goes on the wire for a message, for the outbox of a session that doesn't wait, and what says that no more comes
        bool seal(const std::string &message, std::string &out);
        std::string goodbye();

        // A count of bytes, or one of the results of net
        int receive(unsigned char *data, std::size_t size);

        // Between two requests: is the other side still there and silent, a look that doesn't wait
        bool idle();

        // The key exchange the connection agreed on, like X25519MLKEM768, or TLS 1.2
        std::string group() const;

        // The connection came back with a ticket of an earlier one, the server sent no certificate
        bool resumed() const;

        struct Modern;

        // How Mbed TLS reaches the network: through the socket, or into a text once the session doesn't wait anymore
        struct Wire
        {
            net::Socket &socket;
            int timeout_ms;
            bool kept = false;
            std::string out;
        };

    private:
        bool classic_handshake(const std::string &host, std::string &error);

        const Config &config_;
        net::Socket &socket_;
        Wire wire_;
        std::unique_ptr<Modern> modern_;
        mbedtls_ssl_context context_;
        bool classic_ = false;
        bool waiting_ = true;
    };

    // Set up Mbed TLS for the process once: its locks and its crypto
    void start();
} // namespace ansekai::tls
