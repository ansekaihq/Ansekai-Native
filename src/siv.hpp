#pragma once

#include <string>

// AES-GCM-SIV of RFC 8452, Mbed TLS has AES but not this mode: every message derives its own keys from the key and the nonce,
// the tag is POLYVAL of the data under the first one, and the text is AES-CTR under the second one starting from the tag
namespace ansekai::siv
{
    // The key is 16 or 32 bytes, the nonce 12, out is the sealed text followed by the 16 bytes of the tag
    bool seal(const std::string &key, const std::string &nonce, const std::string &aad, const std::string &text, std::string &out);

    // Nothing comes out unless the tag is the one of this text
    bool open(const std::string &key, const std::string &nonce, const std::string &aad, const std::string &sealed, const std::string &tag, std::string &out);
} // namespace ansekai::siv
