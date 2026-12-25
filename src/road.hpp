#pragma once

#include "http.hpp"
#include "net.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>

namespace ansekai
{
    // How long a new road has for its first answer, no call takes it before. Short, a network that blocks it says nothing at all
    // A slow network needs longer and showed so while the road opened
    inline int first_wait(std::chrono::steady_clock::time_point began, int timeout_ms)
    {
        constexpr int kLeastMs = 2000;
        constexpr int kMostMs = 5000;
        auto took = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - began).count();

        return std::min(timeout_ms, static_cast<int>(std::clamp<int64_t>(took * 3, kLeastMs, kMostMs)));
    }

    // A file on a road of its own beside the calls: its head, the bytes of an upload, where the bytes of a download go
    struct FileMove
    {
        std::string head; // JSON: {"method":"upload","key","token","size",...} or {"method":"download","key","token","id",...}
        http::Source *body = nullptr;
        std::function<bool(const char *, std::size_t)> sink;
        std::function<bool(uint64_t done, uint64_t total)> progress; // False stops it with "aborted"
        const net::Stop *stop = nullptr;                             // The same for a file that waits and moves nothing
    };

    // A connection that stays open to a server and carries the calls of a module: a WebSocket, TCP or UDP
    class Road
    {
    public:
        virtual ~Road() = default;

        // websocket, tcp or udp
        virtual std::string protocol() const = 0;

        virtual bool alive() const = 0;

        // Send a call and wait for its reply, which is {"status", "body", "protocol", "lane"}
        // Without one the error says how far the call came: "network_error" never left whole, so no server ran it, "connection_lost" left before the road ended
        // and "timeout" heard nothing in time, the server may have run those two
        // It waits wait_ms, 0 is the usual time of the road
        virtual std::optional<nlohmann::json> call(const std::string &method, const nlohmann::json &params, const std::string &token, std::string &error, int wait_ms = 0) = 0;

        // Ask the server for a sign of life, false when none came in time. The question is a message that is no call: every server answers it before it looks at
        // a module, so it changes nothing and counts for no limit
        virtual bool answers(int wait_ms) = 0;

        // Should new calls go another way: the server may have forgotten this road, or nothing at all was heard on it while a call waited its whole time
        virtual bool stale() const
        {
            return silent_;
        }

        // Did a call wait its whole time here without a single word of the server
        bool silent() const
        {
            return silent_;
        }

        // How long ago the server was last heard
        std::chrono::milliseconds quiet() const
        {
            return heard_.since();
        }

        // How long the server was heard here after the road opened
        std::chrono::milliseconds worked() const
        {
            return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - opened_) - quiet();
        }

        // True for the first who finds the road silent, the others waited on the same one
        bool count_silence()
        {
            return !counted_.exchange(true);
        }

        // Can a call of this many bytes go on this road, UDP carries one packet
        virtual bool fits(std::size_t) const
        {
            return true;
        }

        // Does this road carry the bytes of files: a WebSocket of their own or a stream of WebTransport
        virtual bool carries_files() const
        {
            return false;
        }

        // Move one file, the reply is {"status", "headers", "body", "length"} and the bytes of a download went to the sink
        // The error of an upload is "network_error" when its bytes never went out whole, no server has the file then, the others are those of a call
        virtual std::optional<nlohmann::json> file(const FileMove &, std::string &error)
        {
            error = "unsupported";
            return std::nullopt;
        }

        // Stop without waiting for the thread that reads, close() still frees it later
        virtual void shutdown() = 0;

        // Calls that wait end with an error, the thread that reads is gone when it returns
        virtual void close() = 0;

    protected:
        const std::chrono::steady_clock::time_point opened_ = std::chrono::steady_clock::now();
        std::atomic<bool> counted_{false};
        net::Quiet heard_;
        std::atomic<bool> silent_{false};
    };
} // namespace ansekai
