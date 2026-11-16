// AES-GCM-SIV against vectors on standard input, one per line in hex: key nonce aad text sealed
// A dash stands for an empty field. It prints "ok" when every line seals, opens and refuses a flipped bit
#include "siv.hpp"

#include <iostream>
#include <sstream>
#include <string>

namespace
{
    std::string bytes(const std::string &hex)
    {
        std::string out;

        if (hex == "-")
        {
            return out;
        }

        for (std::size_t at = 0; at + 1 < hex.size(); at += 2)
        {
            out += static_cast<char>(std::stoi(hex.substr(at, 2), nullptr, 16));
        }

        return out;
    }

    std::string hex(const std::string &bytes)
    {
        static const char *digits = "0123456789abcdef";
        std::string out;

        for (unsigned char byte : bytes)
        {
            out += digits[byte >> 4];
            out += digits[byte & 0x0F];
        }

        return out;
    }
} // namespace

int main()
{
    std::string line;
    int checked = 0;

    while (std::getline(std::cin, line))
    {
        std::istringstream fields(line);
        std::string key, nonce, aad, text, expected;

        if (!(fields >> key >> nonce >> aad >> text >> expected))
        {
            continue;
        }

        std::string sealed;
        std::string opened;
        std::string want = bytes(expected);

        if (!ansekai::siv::seal(bytes(key), bytes(nonce), bytes(aad), bytes(text), sealed) || sealed != want)
        {
            std::cout << "FAILED seal of line " << checked + 1 << ": got " << hex(sealed) << " wanted " << expected << "\n";
            return 1;
        }

        std::string body = want.substr(0, want.size() - 16);
        std::string tag = want.substr(want.size() - 16);

        if (!ansekai::siv::open(bytes(key), bytes(nonce), bytes(aad), body, tag, opened) || opened != bytes(text))
        {
            std::cout << "FAILED open of line " << checked + 1 << "\n";
            return 1;
        }

        // One flipped bit anywhere, in the text, the tag or the data it checks, and nothing comes out
        std::string broken = body.empty() ? tag : body;

        broken[0] ^= 1;

        if (body.empty() ? ansekai::siv::open(bytes(key), bytes(nonce), bytes(aad), body, broken, opened) : ansekai::siv::open(bytes(key), bytes(nonce), bytes(aad), broken, tag, opened))
        {
            std::cout << "FAILED a forged packet of line " << checked + 1 << " opened\n";
            return 1;
        }

        checked++;
    }

    std::cout << checked << " vectors\nok\n";
    return checked > 0 ? 0 : 1;
}
