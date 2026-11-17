#pragma once

#include "tls.hpp"

#include <picotls.h>

#include <cstdint>
#include <string>

// TLS 1.3 through picotls: the TLS of QUIC, and the TLS over TCP of HTTPS and WebSockets
// Its crypto is the Mbed TLS of the SDK, its certificates are checked against the roots of the client like every connection
namespace ansekai::pico
{
    struct Verifier
    {
        ptls_verify_certificate_t super;
        const tls::Config *tls;
        std::string host;
    };

    // Set up a context for one connection to a host: the groups with X25519MLKEM768 first, the ciphers and the check of the certificate
    void configure(ptls_context_t &context, Verifier &verifier, const tls::Config &config, const std::string &host);

    // An address that is no name, it never goes as the name of the server
    bool numeric(const std::string &host);

    // The name of a key exchange group, like X25519MLKEM768
    std::string group_name(uint16_t id);
} // namespace ansekai::pico
