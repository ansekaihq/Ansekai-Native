#pragma once

#include <nlohmann/json.hpp>

#include <cstdint>
#include <string>

// JSON of a server: a field may be missing or of another type, reading one gives its fallback and never throws
namespace ansekai
{
    // Read a text, discarded when it isn't JSON or nests deeper than anything a server sends
    nlohmann::json read_json(const std::string &text);

    // Write a text for the game, bytes of the server that aren't UTF-8 become the sign for an unknown letter
    std::string write_json(const nlohmann::json &value);

    // A field of an object, null when there is none
    const nlohmann::json &field_of(const nlohmann::json &value, const char *name);

    std::string text_of(const nlohmann::json &value, const char *name);
    int64_t whole_of(const nlohmann::json &value, const char *name, int64_t fallback = 0);
    double number_of(const nlohmann::json &value, const char *name, double fallback = 0);
    bool flag_of(const nlohmann::json &value, const char *name);

    // The port in a field, 0 when it holds none
    int port_of(const nlohmann::json &value, const char *name);
} // namespace ansekai
