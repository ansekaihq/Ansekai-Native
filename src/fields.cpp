#include "fields.hpp"

/**
 * Usings
 */
using json = nlohmann::json;

/**
 * Constants
 */
constexpr int kMaxDepth = 300; // The server reads 256 levels at most, its answers put a few around them

/**
 * Read a text
 */
json ansekai::read_json(const std::string &text)
{
    int depth = 0;
    bool quoted = false;

    // Copying and writing JSON takes a call for every level, one with too many would run out of stack
    for (std::size_t at = 0; at < text.size(); at++)
    {
        char letter = text[at];

        if (quoted)
        {
            at += letter == '\\' ? 1 : 0;
            quoted = letter != '"';
        }
        else if (letter == '"')
        {
            quoted = true;
        }
        else if (letter == '{' || letter == '[')
        {
            if (++depth > kMaxDepth)
            {
                return json(json::value_t::discarded);
            }
        }
        else if (letter == '}' || letter == ']')
        {
            depth--;
        }
    }

    return json::parse(text, nullptr, false);
}

std::string ansekai::write_json(const json &value)
{
    return value.dump(-1, ' ', false, json::error_handler_t::replace);
}

const json &ansekai::field_of(const json &value, const char *name)
{
    static const json nothing;
    auto found = value.find(name);

    return found == value.end() ? nothing : *found;
}

std::string ansekai::text_of(const json &value, const char *name)
{
    const json &field = field_of(value, name);

    return field.is_string() ? field.get<std::string>() : "";
}

int64_t ansekai::whole_of(const json &value, const char *name, int64_t fallback)
{
    const json &field = field_of(value, name);

    if (field.is_number_unsigned() && field.get<uint64_t>() > static_cast<uint64_t>(INT64_MAX))
    {
        return fallback;
    }

    return field.is_number_integer() ? field.get<int64_t>() : fallback;
}

double ansekai::number_of(const json &value, const char *name, double fallback)
{
    const json &field = field_of(value, name);

    return field.is_number() ? field.get<double>() : fallback;
}

bool ansekai::flag_of(const json &value, const char *name)
{
    const json &field = field_of(value, name);

    return field.is_boolean() && field.get<bool>();
}

int ansekai::port_of(const json &value, const char *name)
{
    int64_t port = whole_of(value, name);

    return port > 0 && port <= 65535 ? static_cast<int>(port) : 0;
}
