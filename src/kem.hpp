#pragma once

#include <optional>
#include <string>

// ML-KEM for a link: the client makes a pair, the server hides a secret in the public key, only the private key finds it again.
// The key of the link joins that secret with the one that came over TLS, breaking one of them later doesn't open the session
namespace anteiku::kem
{
    struct Pair
    {
        std::string algorithm; // ml_kem_512, ml_kem_768 or ml_kem_1024
        std::string public_key;
        std::string secret_key;

        Pair() = default;
        Pair(Pair &&) = default;
        Pair &operator=(Pair &&) = default;
        Pair(const Pair &) = delete;
        Pair &operator=(const Pair &) = delete;

        // Destructor, the private key leaves no trace in memory
        ~Pair();
    };

    // Can this client do a key exchange: tls, or one of the three levels of ML-KEM
    bool supported(const std::string &algorithm);

    // A fresh pair, nothing for an unknown algorithm or when there is no randomness
    std::optional<Pair> generate(const std::string &algorithm);

    // The secret the server hid in a ciphertext for this pair
    std::optional<std::string> decapsulate(const Pair &pair, const std::string &ciphertext);

    // HKDF-SHA256 of the secret with the key of TLS as its salt, 32 bytes, the same as the server does
    std::optional<std::string> derive(const std::string &secret, const std::string &tls_key);
} // namespace anteiku::kem
