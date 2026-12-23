#include "pico.hpp"

#include "kem.hpp"

#include <mbedtls/md.h>
#include <mbedtls/oid.h>
#include <mbedtls/pk.h>
#include <mbedtls/x509_crt.h>
#include <picotls/mbedtls.h>

#include <cstdlib>
#include <cstring>
#include <optional>

/**
 * Constants
 */
constexpr std::size_t kMlkemPublicKey = 1184;
constexpr std::size_t kMlkemCiphertext = 1088;
constexpr std::size_t kX25519Key = 32;
constexpr std::size_t kSecret = 32;

namespace
{
    // What a server may sign the handshake with, Mbed TLS checks each of them
    constexpr uint16_t kSignatures[] = {0x0403, 0x0503, 0x0603, 0x0804, 0x0805, 0x0806, UINT16_MAX};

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

    // The chain up to a root and the name of the host, and a certificate made for a server that signs: one for a client or a mail isn't taken
    bool vouched(const ansekai::pico::Verifier &verifier, mbedtls_x509_crt *chain)
    {
        uint32_t flags = 0;

        // An address is checked against the addresses of the certificate, a name against its names
        return mbedtls_x509_crt_verify(chain, verifier.tls->roots(), nullptr, verifier.host.c_str(), &flags, nullptr, nullptr) == 0 &&
               mbedtls_x509_crt_check_key_usage(chain, MBEDTLS_X509_KU_DIGITAL_SIGNATURE) == 0 &&
               mbedtls_x509_crt_check_extended_key_usage(chain, MBEDTLS_OID_SERVER_AUTH, MBEDTLS_OID_SIZE(MBEDTLS_OID_SERVER_AUTH)) == 0;
    }

    int verify_certificate(ptls_verify_certificate_t *self, ptls_t *, const char *, int (**verify_sign)(void *, uint16_t, ptls_iovec_t, ptls_iovec_t), void **verify_data,
                           ptls_iovec_t *certificates, std::size_t count)
    {
        auto &verifier = *reinterpret_cast<ansekai::pico::Verifier *>(self);
        auto *chain = new mbedtls_x509_crt;

        mbedtls_x509_crt_init(chain);

        bool parsed = count > 0;

        for (std::size_t index = 0; index < count && parsed; index++)
        {
            parsed = mbedtls_x509_crt_parse_der(chain, certificates[index].base, certificates[index].len) == 0;
        }

        if (!parsed || (!verifier.tls->insecure(verifier.host) && !vouched(verifier, chain)))
        {
            mbedtls_x509_crt_free(chain);
            delete chain;
            return PTLS_ALERT_BAD_CERTIFICATE;
        }

        *verify_sign = verify_signature;
        *verify_data = chain;
        return 0;
    }

    // X25519MLKEM768: ML-KEM-768 and X25519 together, breaking one of them later still leaves the other
    // The key share of the client is the public key of ML-KEM then the one of X25519, the server answers with a ciphertext and its own X25519
    // The secret is the one of ML-KEM then the one of X25519, as draft-ietf-tls-ecdhe-mlkem says
    struct Hybrid
    {
        ptls_key_exchange_context_t super{};
        std::optional<ansekai::kem::Pair> mlkem;
        ptls_key_exchange_context_t *x25519 = nullptr;
        std::string pubkey;
    };

    void release(Hybrid *hybrid)
    {
        if (hybrid->x25519)
        {
            hybrid->x25519->on_exchange(&hybrid->x25519, 1, nullptr, ptls_iovec_init(nullptr, 0));
        }

        delete hybrid;
    }

    int hybrid_exchange(ptls_key_exchange_context_t **context, int done, ptls_iovec_t *secret, ptls_iovec_t peer)
    {
        auto *hybrid = reinterpret_cast<Hybrid *>(*context);
        int result = 0;

        if (secret)
        {
            result = PTLS_ALERT_DECODE_ERROR;

            if (peer.len == kMlkemCiphertext + kX25519Key)
            {
                auto shared = ansekai::kem::decapsulate(*hybrid->mlkem, std::string(reinterpret_cast<const char *>(peer.base), kMlkemCiphertext));
                ptls_iovec_t classic = ptls_iovec_init(nullptr, 0);

                result = shared && shared->size() == kSecret ? hybrid->x25519->on_exchange(&hybrid->x25519, 0, &classic, ptls_iovec_init(peer.base + kMlkemCiphertext, kX25519Key))
                                                             : PTLS_ALERT_DECRYPT_ERROR;

                if (result == 0 && classic.len == kSecret)
                {
                    auto *joined = static_cast<uint8_t *>(std::malloc(kSecret * 2));

                    std::memcpy(joined, shared->data(), kSecret);
                    std::memcpy(joined + kSecret, classic.base, kSecret);
                    *secret = ptls_iovec_init(joined, kSecret * 2);
                }
                else if (result == 0)
                {
                    result = PTLS_ERROR_LIBRARY;
                }

                if (classic.base)
                {
                    ptls_clear_memory(classic.base, classic.len);
                    std::free(classic.base);
                }

                if (shared)
                {
                    ptls_clear_memory(shared->data(), shared->size());
                }
            }
        }

        if (done)
        {
            release(hybrid);
            *context = nullptr;
        }

        return result;
    }

    int hybrid_create(const ptls_key_exchange_algorithm_t *algorithm, ptls_key_exchange_context_t **context)
    {
        auto *hybrid = new Hybrid;

        hybrid->mlkem = ansekai::kem::generate("ml_kem_768");

        if (!hybrid->mlkem || hybrid->mlkem->public_key.size() != kMlkemPublicKey || ptls_mbedtls_x25519.create(&ptls_mbedtls_x25519, &hybrid->x25519) != 0 ||
            hybrid->x25519->pubkey.len != kX25519Key)
        {
            release(hybrid);
            return PTLS_ERROR_LIBRARY;
        }

        hybrid->pubkey = hybrid->mlkem->public_key + std::string(reinterpret_cast<const char *>(hybrid->x25519->pubkey.base), kX25519Key);
        hybrid->super.algo = algorithm;
        hybrid->super.pubkey = ptls_iovec_init(hybrid->pubkey.data(), hybrid->pubkey.size());
        hybrid->super.on_exchange = hybrid_exchange;
        *context = &hybrid->super;

        return 0;
    }

    // Only a server answers a key share, the SDK is always the client
    int hybrid_answer(const ptls_key_exchange_algorithm_t *, ptls_iovec_t *, ptls_iovec_t *, ptls_iovec_t)
    {
        return PTLS_ERROR_NOT_AVAILABLE;
    }

    ptls_key_exchange_algorithm_t x25519_mlkem768 = {PTLS_GROUP_X25519MLKEM768, 1, hybrid_create, hybrid_answer, 0, PTLS_GROUP_NAME_X25519MLKEM768};

    // The hybrid goes first: a server that knows it agrees at once, one that doesn't asks again for X25519 and the connection is classic
    ptls_key_exchange_algorithm_t *key_exchanges[] = {&x25519_mlkem768, &ptls_mbedtls_x25519, &ptls_mbedtls_secp256r1, nullptr};
} // namespace

void ansekai::pico::configure(ptls_context_t &context, Verifier &verifier, const tls::Config &config, const std::string &host)
{
    verifier = {{verify_certificate, kSignatures}, &config, host};
    context = {};
    context.random_bytes = ptls_mbedtls_random_bytes;
    context.get_time = &ptls_get_time;
    context.key_exchanges = key_exchanges;
    context.cipher_suites = ptls_mbedtls_cipher_suites;
    context.verify_certificate = &verifier.super;
    context.require_dhe_on_psk = 1;
}

namespace
{
    int save_ticket(ptls_save_ticket_t *self, ptls_t *, ptls_iovec_t input, const ptls_save_ticket_properties_t *properties)
    {
        auto &tickets = *reinterpret_cast<ansekai::pico::Tickets *>(self);

        tickets.config->keep_ticket(tickets.server, std::string(reinterpret_cast<const char *>(input.base), input.len), properties ? properties->lifetime : 0);
        return 0;
    }
} // namespace

std::string ansekai::pico::remember(ptls_context_t &context, Tickets &tickets, const tls::Config &config, std::string server)
{
    tickets = {{save_ticket}, &config, std::move(server)};
    context.save_ticket = &tickets.super;

    return config.take_ticket(tickets.server);
}

bool ansekai::pico::numeric(const std::string &host)
{
    return host.find(':') != std::string::npos || host.find_first_not_of("0123456789.") == std::string::npos;
}

std::string ansekai::pico::group_name(uint16_t id)
{
    switch (id)
    {
    case PTLS_GROUP_X25519MLKEM768:
        return PTLS_GROUP_NAME_X25519MLKEM768;
    case PTLS_GROUP_X25519:
        return PTLS_GROUP_NAME_X25519;
    case PTLS_GROUP_SECP256R1:
        return PTLS_GROUP_NAME_SECP256R1;
    default:
        return "group " + std::to_string(id);
    }
}
