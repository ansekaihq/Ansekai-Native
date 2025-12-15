#include "siv.hpp"

#include <mbedtls/aes.h>
#include <mbedtls/platform_util.h>

#include <array>
#include <cstdint>
#include <cstring>

/**
 * Constants
 */
constexpr std::size_t kBlock = 16;
constexpr std::size_t kNonce = 12;
constexpr uint64_t kMaxText = uint64_t(1) << 36; // What one key and nonce may seal, from the RFC

namespace
{
    using Block = std::array<unsigned char, kBlock>;

    // One AES key, it encrypts single blocks
    class Aes
    {
    public:
        Aes(const unsigned char *key, std::size_t size)
        {
            mbedtls_aes_init(&context_);
            ready_ = mbedtls_aes_setkey_enc(&context_, key, static_cast<unsigned int>(size * 8)) == 0;
        }

        ~Aes()
        {
            mbedtls_aes_free(&context_);
        }

        Aes(const Aes &) = delete;
        Aes &operator=(const Aes &) = delete;

        bool ready() const
        {
            return ready_;
        }

        Block encrypt(const Block &in)
        {
            Block out;

            mbedtls_aes_crypt_ecb(&context_, MBEDTLS_AES_ENCRYPT, in.data(), out.data());
            return out;
        }

    private:
        mbedtls_aes_context context_;
        bool ready_;
    };

    Block reversed(const Block &in)
    {
        Block out;

        for (std::size_t index = 0; index < kBlock; index++)
        {
            out[index] = in[kBlock - 1 - index];
        }

        return out;
    }

    // A shift right of the whole block by one bit, in the bit order of GHASH
    void shift_right(Block &value)
    {
        for (std::size_t index = kBlock - 1; index > 0; index--)
        {
            value[index] = static_cast<unsigned char>((value[index] >> 1) | (value[index - 1] << 7));
        }

        value[0] >>= 1;
    }

    // x times a value of the field of GHASH: a shift, and the reduction when a bit falls out, without a branch
    void times_x(Block &value)
    {
        unsigned char carry = static_cast<unsigned char>(-(value[kBlock - 1] & 1));

        shift_right(value);
        value[0] ^= 0xE1 & carry;
    }

    // The product of two values of the field of GHASH, every bit costs the same whatever it is
    Block multiply(const Block &left, const Block &right)
    {
        Block product{};
        Block power = right;

        for (std::size_t bit = 0; bit < 128; bit++)
        {
            unsigned char mask = static_cast<unsigned char>(-((left[bit / 8] >> (7 - bit % 8)) & 1));

            for (std::size_t index = 0; index < kBlock; index++)
            {
                product[index] ^= power[index] & mask;
            }

            times_x(power);
        }

        return product;
    }

    // POLYVAL is GHASH with every block turned around and the key times x, appendix A of the RFC
    class Polyval
    {
    public:
        explicit Polyval(const Block &key) : key_(reversed(key))
        {
            times_x(key_);
        }

        void add(const unsigned char *data, std::size_t size)
        {
            for (std::size_t at = 0; at < size; at += kBlock)
            {
                Block block{};

                std::memcpy(block.data(), data + at, std::min(kBlock, size - at));
                block = reversed(block);

                for (std::size_t index = 0; index < kBlock; index++)
                {
                    sum_[index] ^= block[index];
                }

                sum_ = multiply(sum_, key_);
            }
        }

        Block result() const
        {
            return reversed(sum_);
        }

    private:
        Block key_;
        Block sum_{};
    };

    void put_le64(unsigned char *out, uint64_t value)
    {
        for (int index = 0; index < 8; index++)
        {
            out[index] = static_cast<unsigned char>(value >> (8 * index));
        }
    }

    // The two keys of one message: AES of a little endian counter and the nonce, the first half of each block counts
    bool derive(const std::string &key, const std::string &nonce, Block &authentication, std::string &encryption)
    {
        Aes aes(reinterpret_cast<const unsigned char *>(key.data()), key.size());

        if (!aes.ready())
        {
            return false;
        }

        std::size_t blocks = 2 + key.size() / 8;
        std::string keys;

        for (uint32_t counter = 0; counter < blocks; counter++)
        {
            Block in{};

            in[0] = static_cast<unsigned char>(counter);
            in[1] = static_cast<unsigned char>(counter >> 8);
            in[2] = static_cast<unsigned char>(counter >> 16);
            in[3] = static_cast<unsigned char>(counter >> 24);
            std::memcpy(in.data() + 4, nonce.data(), kNonce);

            Block out = aes.encrypt(in);

            keys.append(reinterpret_cast<const char *>(out.data()), 8);
        }

        std::memcpy(authentication.data(), keys.data(), kBlock);
        encryption = keys.substr(kBlock);
        mbedtls_platform_zeroize(keys.data(), keys.size());
        return true;
    }

    // The tag: POLYVAL of the data, the nonce mixed in, the top bit cleared, then AES under the key of the message
    Block tag_of(Aes &aes, const Block &authentication, const std::string &nonce, const std::string &aad, const std::string &text)
    {
        Polyval polyval(authentication);
        unsigned char lengths[kBlock];

        polyval.add(reinterpret_cast<const unsigned char *>(aad.data()), aad.size());
        polyval.add(reinterpret_cast<const unsigned char *>(text.data()), text.size());
        put_le64(lengths, static_cast<uint64_t>(aad.size()) * 8);
        put_le64(lengths + 8, static_cast<uint64_t>(text.size()) * 8);
        polyval.add(lengths, kBlock);

        Block sum = polyval.result();

        for (std::size_t index = 0; index < kNonce; index++)
        {
            sum[index] ^= static_cast<unsigned char>(nonce[index]);
        }

        sum[kBlock - 1] &= 0x7F;
        return aes.encrypt(sum);
    }

    // AES-CTR whose counter is the tag with its top bit set, only the first 32 bits count up, little endian
    std::string counter_mode(Aes &aes, const Block &tag, const std::string &in)
    {
        Block counter = tag;
        std::string out(in.size(), '\0');

        counter[kBlock - 1] |= 0x80;

        for (std::size_t at = 0; at < in.size(); at += kBlock)
        {
            Block stream = aes.encrypt(counter);

            for (std::size_t index = 0; index < kBlock && at + index < in.size(); index++)
            {
                out[at + index] = static_cast<char>(in[at + index] ^ static_cast<char>(stream[index]));
            }

            uint32_t value = static_cast<uint32_t>(counter[0]) | static_cast<uint32_t>(counter[1]) << 8 | static_cast<uint32_t>(counter[2]) << 16 | static_cast<uint32_t>(counter[3]) << 24;

            value++;
            counter[0] = static_cast<unsigned char>(value);
            counter[1] = static_cast<unsigned char>(value >> 8);
            counter[2] = static_cast<unsigned char>(value >> 16);
            counter[3] = static_cast<unsigned char>(value >> 24);
        }

        return out;
    }

    bool usable(const std::string &key, const std::string &nonce, std::size_t size)
    {
        return (key.size() == 16 || key.size() == 32) && nonce.size() == kNonce && size <= kMaxText;
    }
} // namespace

bool anteiku::siv::seal(const std::string &key, const std::string &nonce, const std::string &aad, const std::string &text, std::string &out)
{
    Block authentication;
    std::string encryption;

    if (!usable(key, nonce, text.size()) || !derive(key, nonce, authentication, encryption))
    {
        return false;
    }

    Aes aes(reinterpret_cast<const unsigned char *>(encryption.data()), encryption.size());

    mbedtls_platform_zeroize(encryption.data(), encryption.size());

    if (!aes.ready())
    {
        return false;
    }

    Block tag = tag_of(aes, authentication, nonce, aad, text);

    out = counter_mode(aes, tag, text) + std::string(reinterpret_cast<const char *>(tag.data()), kBlock);
    return true;
}

bool anteiku::siv::open(const std::string &key, const std::string &nonce, const std::string &aad, const std::string &sealed, const std::string &tag, std::string &out)
{
    Block authentication;
    std::string encryption;

    if (tag.size() != kBlock || !usable(key, nonce, sealed.size()) || !derive(key, nonce, authentication, encryption))
    {
        return false;
    }

    Aes aes(reinterpret_cast<const unsigned char *>(encryption.data()), encryption.size());

    mbedtls_platform_zeroize(encryption.data(), encryption.size());

    if (!aes.ready())
    {
        return false;
    }

    Block given;

    std::memcpy(given.data(), tag.data(), kBlock);

    std::string text = counter_mode(aes, given, sealed);
    Block expected = tag_of(aes, authentication, nonce, aad, text);

    // Every byte is looked at, the time says nothing about where a forged tag goes wrong
    unsigned char difference = 0;

    for (std::size_t index = 0; index < kBlock; index++)
    {
        difference |= static_cast<unsigned char>(expected[index] ^ given[index]);
    }

    if (difference != 0)
    {
        mbedtls_platform_zeroize(text.data(), text.size());
        return false;
    }

    out = std::move(text);
    return true;
}
