#include "kem.hpp"

#include "tls.hpp"

extern "C"
{
#include "all.h"
}

#include <mbedtls/hkdf.h>
#include <mbedtls/md.h>
#include <mbedtls/platform_util.h>
#include <psa/crypto.h>

#include <cstdint>

/**
 * Constants
 */
constexpr std::size_t kKeySize = 32;
constexpr const char *kLabel = "ansekai link key";

namespace
{
    struct Level
    {
        const char *name;
        std::size_t public_size;
        std::size_t secret_size;
        std::size_t ciphertext_size;
        int (*keypair)(uint8_t *, uint8_t *, const uint8_t *);
        int (*decapsulate)(uint8_t *, const uint8_t *, const uint8_t *);
    };

    // The arrays in the API of mlkem-native are pointers once they are passed on
    const Level kLevels[] = {
        {"ml_kem_512", MLKEM512_PUBLICKEYBYTES, MLKEM512_SECRETKEYBYTES, MLKEM512_CIPHERTEXTBYTES, ansekai_mlkem512_keypair_derand, ansekai_mlkem512_dec},
        {"ml_kem_768", MLKEM768_PUBLICKEYBYTES, MLKEM768_SECRETKEYBYTES, MLKEM768_CIPHERTEXTBYTES, ansekai_mlkem768_keypair_derand, ansekai_mlkem768_dec},
        {"ml_kem_1024", MLKEM1024_PUBLICKEYBYTES, MLKEM1024_SECRETKEYBYTES, MLKEM1024_CIPHERTEXTBYTES, ansekai_mlkem1024_keypair_derand, ansekai_mlkem1024_dec},
    };

    const Level *level_of(const std::string &algorithm)
    {
        for (const auto &level : kLevels)
        {
            if (algorithm == level.name)
            {
                return &level;
            }
        }

        return nullptr;
    }

    auto bytes_of(const std::string &text)
    {
        return reinterpret_cast<const unsigned char *>(text.data());
    }
} // namespace

/**
 * Destructor
 */
ansekai::kem::Pair::~Pair()
{
    mbedtls_platform_zeroize(secret_key.data(), secret_key.size());
}

bool ansekai::kem::supported(const std::string &algorithm)
{
    return algorithm == "tls" || level_of(algorithm) != nullptr;
}

std::optional<ansekai::kem::Pair> ansekai::kem::generate(const std::string &algorithm)
{
    const Level *level = level_of(algorithm);
    unsigned char coins[2 * MLKEM_SYMBYTES];

    tls::start();

    if (!level || psa_generate_random(coins, sizeof(coins)) != PSA_SUCCESS)
    {
        return std::nullopt;
    }

    Pair pair;

    pair.algorithm = algorithm;
    pair.public_key.assign(level->public_size, '\0');
    pair.secret_key.assign(level->secret_size, '\0');

    int result = level->keypair(reinterpret_cast<uint8_t *>(pair.public_key.data()), reinterpret_cast<uint8_t *>(pair.secret_key.data()), coins);

    mbedtls_platform_zeroize(coins, sizeof(coins));
    return result == 0 ? std::optional<Pair>(std::move(pair)) : std::nullopt;
}

std::optional<std::string> ansekai::kem::decapsulate(const Pair &pair, const std::string &ciphertext)
{
    const Level *level = level_of(pair.algorithm);

    if (!level || ciphertext.size() != level->ciphertext_size || pair.secret_key.size() != level->secret_size)
    {
        return std::nullopt;
    }

    std::string secret(MLKEM_BYTES, '\0');

    if (level->decapsulate(reinterpret_cast<uint8_t *>(secret.data()), bytes_of(ciphertext), bytes_of(pair.secret_key)) != 0)
    {
        return std::nullopt;
    }

    return secret;
}

std::optional<std::string> ansekai::kem::derive(const std::string &secret, const std::string &tls_key)
{
    std::string key(kKeySize, '\0');
    int result = mbedtls_hkdf(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), bytes_of(tls_key), tls_key.size(), bytes_of(secret), secret.size(),
                              reinterpret_cast<const unsigned char *>(kLabel), std::char_traits<char>::length(kLabel), reinterpret_cast<unsigned char *>(key.data()), key.size());

    return result == 0 ? std::optional<std::string>(std::move(key)) : std::nullopt;
}
