#include "wire.hpp"

#include <bit>
#include <cstring>

/**
 * Usings
 */
using ansekai::wire::Reader;
using ansekai::wire::Writer;
using json = nlohmann::json;

/**
 * Constants
 */
constexpr unsigned char kNil = 0;
constexpr unsigned char kFalse = 1;
constexpr unsigned char kTrue = 2;
constexpr unsigned char kInt = 3;
constexpr unsigned char kFloat = 4;
constexpr unsigned char kText = 5;
constexpr unsigned char kList = 6;
constexpr unsigned char kMap = 7;
constexpr unsigned char kVector = 8;
constexpr int kMaxDepth = 32;
constexpr int64_t kMaxExact = 9007199254740991; // The biggest whole number a double holds, Luau has no other numbers

namespace
{
    // Floats go little endian on every platform, the bytes are turned around on a big endian one
    template <typename Number>
    std::string little(Number value)
    {
        char bytes[sizeof(Number)];

        std::memcpy(bytes, &value, sizeof(Number));

        if constexpr (std::endian::native == std::endian::big)
        {
            for (std::size_t index = 0; index < sizeof(Number) / 2; index++)
            {
                std::swap(bytes[index], bytes[sizeof(Number) - 1 - index]);
            }
        }

        return std::string(bytes, sizeof(Number));
    }

    template <typename Number>
    Number from_little(const char *data)
    {
        char bytes[sizeof(Number)];

        std::memcpy(bytes, data, sizeof(Number));

        if constexpr (std::endian::native == std::endian::big)
        {
            for (std::size_t index = 0; index < sizeof(Number) / 2; index++)
            {
                std::swap(bytes[index], bytes[sizeof(Number) - 1 - index]);
            }
        }

        Number value;

        std::memcpy(&value, bytes, sizeof(Number));
        return value;
    }
} // namespace

bool ansekai::wire::is_vector(const json &value)
{
    if (!value.is_object() || value.size() != 1 || !value.contains("$v"))
    {
        return false;
    }

    const json &parts = value["$v"];

    return parts.is_array() && parts.size() == 3 && parts[0].is_number() && parts[1].is_number() && parts[2].is_number();
}

Writer &Writer::byte(unsigned char value)
{
    bytes_ += static_cast<char>(value);
    return *this;
}

Writer &Writer::varint(uint64_t value)
{
    while (value >= 0x80)
    {
        byte(static_cast<unsigned char>((value & 0x7F) | 0x80));
        value >>= 7;
    }

    return byte(static_cast<unsigned char>(value));
}

Writer &Writer::f32(float value)
{
    bytes_ += little(value);
    return *this;
}

Writer &Writer::f64(double value)
{
    bytes_ += little(value);
    return *this;
}

Writer &Writer::text(const std::string &value)
{
    varint(value.size());
    bytes_ += value;
    return *this;
}

Writer &Writer::value(const json &value, int depth)
{
    if (depth > kMaxDepth)
    {
        throw Broken();
    }

    if (value.is_null())
    {
        return byte(kNil);
    }

    if (value.is_boolean())
    {
        return byte(value.get<bool>() ? kTrue : kFalse);
    }

    // A whole number goes zigzagged, so a small negative one stays small
    if (value.is_number_integer() && !value.is_number_unsigned())
    {
        int64_t number = value.get<int64_t>();

        if (number >= -kMaxExact && number <= kMaxExact)
        {
            return byte(kInt).varint(number < 0 ? static_cast<uint64_t>(-(number + 1)) * 2 + 1 : static_cast<uint64_t>(number) * 2);
        }

        return byte(kFloat).f64(static_cast<double>(number));
    }

    if (value.is_number_unsigned())
    {
        uint64_t number = value.get<uint64_t>();

        return number <= static_cast<uint64_t>(kMaxExact) ? byte(kInt).varint(number * 2) : byte(kFloat).f64(static_cast<double>(number));
    }

    if (value.is_number_float())
    {
        return byte(kFloat).f64(value.get<double>());
    }

    if (value.is_string())
    {
        return byte(kText).text(value.get<std::string>());
    }

    if (is_vector(value))
    {
        const json &parts = value["$v"];

        return byte(kVector).f32(parts[0].get<float>()).f32(parts[1].get<float>()).f32(parts[2].get<float>());
    }

    if (value.is_array())
    {
        byte(kList).varint(value.size());

        for (const auto &item : value)
        {
            this->value(item, depth + 1);
        }

        return *this;
    }

    byte(kMap).varint(value.size());

    for (const auto &[key, item] : value.items())
    {
        text(key).value(item, depth + 1);
    }

    return *this;
}

const std::string &Writer::bytes() const
{
    return bytes_;
}

Reader::Reader(const std::string &bytes) : bytes_(bytes)
{
}

// The size may be any number a packet names, it is held against what is left before anything is added to it
void Reader::need(uint64_t size) const
{
    if (size > bytes_.size() - offset_)
    {
        throw Broken();
    }
}

unsigned char Reader::byte()
{
    need(1);
    return static_cast<unsigned char>(bytes_[offset_++]);
}

uint64_t Reader::varint()
{
    uint64_t value = 0;

    for (int shift = 0; shift < 64; shift += 7)
    {
        unsigned char part = byte();

        value |= static_cast<uint64_t>(part & 0x7F) << shift;

        if (part < 0x80)
        {
            return value;
        }
    }

    throw Broken();
}

float Reader::f32()
{
    need(4);

    float value = from_little<float>(bytes_.data() + offset_);

    offset_ += 4;
    return value;
}

double Reader::f64()
{
    need(8);

    double value = from_little<double>(bytes_.data() + offset_);

    offset_ += 8;
    return value;
}

std::string Reader::text()
{
    uint64_t size = varint();

    need(size);

    std::string value = bytes_.substr(offset_, static_cast<std::size_t>(size));

    offset_ += static_cast<std::size_t>(size);
    return value;
}

json Reader::value(int depth)
{
    if (depth > kMaxDepth)
    {
        throw Broken();
    }

    switch (byte())
    {
    case kNil:
        return nullptr;
    case kFalse:
        return false;
    case kTrue:
        return true;
    case kInt:
    {
        uint64_t raw = varint();

        return raw % 2 == 0 ? static_cast<int64_t>(raw / 2) : -static_cast<int64_t>(raw / 2) - 1;
    }
    case kFloat:
        return f64();
    case kText:
        return text();
    case kVector:
    {
        float x = f32();
        float y = f32();
        float z = f32();

        return {{"$v", {x, y, z}}};
    }
    case kList:
    {
        json items = json::array();

        for (uint64_t count = varint(); count > 0; count--)
        {
            items.push_back(value(depth + 1));
        }

        return items;
    }
    case kMap:
    {
        json items = json::object();

        for (uint64_t count = varint(); count > 0; count--)
        {
            std::string key = text();

            items[key] = value(depth + 1);
        }

        return items;
    }
    default:
        throw Broken();
    }
}

bool Reader::done() const
{
    return offset_ >= bytes_.size();
}
