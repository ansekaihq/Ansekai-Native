#pragma once

#include "net.hpp"
#include "tls.hpp"

#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace anteiku::http
{
    // Where a server is: http or https, its host and port, and a path it may live under
    struct Url
    {
        bool secure = false;
        std::string host;
        int port = 0;
        std::string base; // Like /game, empty for the root

        // Read an address like https://play.example.com:8443/base, nothing when it isn't one
        static std::optional<Url> parse(const std::string &text);

        // The address again without a slash at the end
        std::string text() const;
    };

    struct Request
    {
        std::string method; // GET or POST
        std::string path;   // Like /api/data/set
        std::vector<std::pair<std::string, std::string>> headers;
        std::string body;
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
        Pool(const tls::Config &tls, int timeout_ms);

        // Destructor
        ~Pool();

        Pool(const Pool &) = delete;
        Pool &operator=(const Pool &) = delete;

        // Send a request and read its answer, error is "network_error", "timeout" or a TLS problem when no answer came
        std::optional<Response> send(const Url &url, const Request &request, std::string &error);

    private:
        struct Connection;

        const tls::Config &tls_;
        int timeout_ms_;
        std::map<std::string, std::unique_ptr<Connection>> open_;
    };
} // namespace anteiku::http
