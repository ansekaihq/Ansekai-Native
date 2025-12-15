#pragma once

#include <nlohmann/json.hpp>

#include <cstddef>
#include <optional>
#include <string>

namespace anteiku
{
    // A connection that stays open to a server and carries the calls of a module: a WebSocket, TCP or UDP
    class Road
    {
    public:
        virtual ~Road() = default;

        // websocket, tcp or udp
        virtual std::string protocol() const = 0;

        virtual bool alive() const = 0;

        // Send a call and wait for its reply, which is {"status", "body", "protocol", "lane"}
        virtual std::optional<nlohmann::json> call(const std::string &method, const nlohmann::json &params, const std::string &token, std::string &error) = 0;

        // Can a call of this many bytes go on this road, UDP carries one packet
        virtual bool fits(std::size_t) const
        {
            return true;
        }

        virtual void close() = 0;
    };
} // namespace anteiku
