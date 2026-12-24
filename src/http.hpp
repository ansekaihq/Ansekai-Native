#pragma once

#include "net.hpp"
#include "tls.hpp"

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace ansekai::http
{
    // Where a server is: http or https, its host and port, and a path it may live under
    struct Url
    {
        bool secure = false;
        std::string host;
        int port = 0;
        std::string base; // Like /game, empty for the root

        // Read an address like https://ansekai.dev:8443/base, nothing when it isn't one or holds a letter no address has
        static std::optional<Url> parse(const std::string &text);

        // The address again without a slash at the end
        std::string text() const;
    };

    // A body too big to hold, read a piece at a time from where it lies
    struct Source
    {
        uint64_t size = 0;
        std::function<long(char *, std::size_t)> read; // Bytes it put in, below 0 when the source broke
        std::function<bool()> rewind;                  // Back to the start, for a call that goes again
    };

    struct Request
    {
        std::string method; // GET or POST
        std::string path;   // Like /api/data/set
        std::vector<std::pair<std::string, std::string>> headers;
        std::string body;
        Source *source = nullptr; // Sent instead of body when set

        // Where the body of an answer that worked goes instead of the memory, with no limit on its size, false stops it
        std::function<bool(const char *, std::size_t)> sink{};
        std::function<bool()> reset{}; // Drop what the sink took, for a call that goes again

        // How far the bytes went each way, false stops the call with "aborted"
        std::function<bool(uint64_t done, uint64_t total)> progress{};

        int timeout_ms = 0; // For a server that isn't worth the whole wait of the pool, 0 takes that one

        // The server may get it twice, like a read: it goes again when a connection breaks under it. Any other goes again only when it never left whole
        bool twice = false;

        const net::Stop *stop = nullptr; // Ends the waits of this one, like the pool has one for all of its own
    };

    struct Response
    {
        int status = 0;
        std::map<std::string, std::string> headers; // Names in small letters
        std::string body;

        // A header or an empty text
        std::string header(const std::string &name) const;
    };

    // Connections that stay open to the servers one thread talks to, a pool never moves between threads
    class Pool
    {
    public:
        Pool(const tls::Config &tls, int timeout_ms, const net::Stop *stop = nullptr);

        // Destructor
        ~Pool();

        Pool(const Pool &) = delete;
        Pool &operator=(const Pool &) = delete;

        // Send a request and read its answer, error is "network_error", "timeout" or a TLS problem when no answer came
        // A header with a line end or another control character in it is no header, the error is "invalid_request" and nothing goes out
        std::optional<Response> send(const Url &url, const Request &request, std::string &error);

        // Did the last request leave whole: without an answer nobody knows then whether the server ran it, one that didn't was never run
        bool left() const;

    private:
        struct Connection;

        std::optional<Response> exchange(const Url &url, const Request &request, std::string &error);

        const tls::Config &tls_;
        int timeout_ms_;
        const net::Stop *stop_;
        bool left_ = false;
        std::map<std::string, std::unique_ptr<Connection>> open_;
    };
} // namespace ansekai::http
