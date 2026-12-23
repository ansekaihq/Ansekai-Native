#include "http.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>

/**
 * Usings
 */
using ansekai::http::Pool;
using ansekai::http::Response;
using ansekai::http::Url;

/**
 * Constants
 */
constexpr std::size_t kMaxHead = 64 * 1024;
constexpr std::size_t kMaxBody = 64 * 1024 * 1024; // An answer bigger than this is a broken server, files go by their own address

namespace
{
    std::string lower(std::string text)
    {
        std::transform(text.begin(), text.end(), text.begin(), [](unsigned char letter) { return static_cast<char>(std::tolower(letter)); });

        return text;
    }

    std::string trim(const std::string &text)
    {
        auto first = text.find_first_not_of(" \t");
        auto last = text.find_last_not_of(" \t\r");

        return first == std::string::npos ? std::string() : text.substr(first, last - first + 1);
    }

    bool number(const std::string &text, std::size_t &value, int base = 10)
    {
        auto [end, problem] = std::from_chars(text.data(), text.data() + text.size(), value, base);

        return problem == std::errc() && end == text.data() + text.size();
    }

    // Letters that end a line or a word of a request, none of them belongs in an address or a header
    bool controls(const std::string &text)
    {
        return std::ranges::any_of(text, [](unsigned char letter) { return letter < 0x20 || letter == 0x7F; });
    }
} // namespace

/**
 * One connection to one server, plain or over TLS
 */
struct Pool::Connection
{
    net::Socket socket;
    std::unique_ptr<tls::Session> session;
    std::string buffer; // Bytes that came after the last answer
    int timeout_ms = 0;

    int send(const std::string &data)
    {
        auto bytes = reinterpret_cast<const unsigned char *>(data.data());

        return session ? session->send(bytes, data.size()) : socket.send(bytes, data.size());
    }

    // Read more bytes into the buffer, false when the connection ended
    bool more(std::string &error)
    {
        unsigned char chunk[16 * 1024];
        int read = session ? session->receive(chunk, sizeof(chunk)) : socket.receive(chunk, sizeof(chunk), timeout_ms);

        if (read > 0)
        {
            buffer.append(reinterpret_cast<const char *>(chunk), static_cast<std::size_t>(read));
            return true;
        }

        error = read == net::kTimeout ? "timeout" : "network_error";
        return false;
    }

    // Wait until the buffer holds at least size bytes
    bool fill(std::size_t size, std::string &error)
    {
        while (buffer.size() < size)
        {
            if (!more(error))
            {
                return false;
            }
        }

        return true;
    }

    // One line ending in CRLF, without it
    bool line(std::string &out, std::string &error)
    {
        std::size_t end;

        while ((end = buffer.find("\r\n")) == std::string::npos)
        {
            if (buffer.size() > kMaxHead)
            {
                error = "network_error";
                return false;
            }

            if (!more(error))
            {
                return false;
            }
        }

        out = buffer.substr(0, end);
        buffer.erase(0, end + 2);
        return true;
    }

    // Send the body of a source a piece at a time
    bool stream(const ansekai::http::Request &request, std::string &error)
    {
        char chunk[64 * 1024];
        uint64_t sent = 0;

        while (sent < request.source->size)
        {
            long got = request.source->read(chunk, static_cast<std::size_t>(std::min<uint64_t>(sizeof(chunk), request.source->size - sent)));

            if (got <= 0)
            {
                error = "read_failed";
                return false;
            }

            if (send(std::string(chunk, static_cast<std::size_t>(got))) < 0)
            {
                error = "network_error";
                return false;
            }

            sent += static_cast<uint64_t>(got);

            if (request.progress && !request.progress(sent, request.source->size))
            {
                error = "aborted";
                return false;
            }
        }

        return true;
    }

    // Hand body bytes to the sink of a request, or keep them
    bool take(const ansekai::http::Request *request, Response &response, const char *data, std::size_t size, uint64_t &done, uint64_t total, std::string &error)
    {
        done += size;

        if (sinking(request, response))
        {
            if (!request->sink(data, size))
            {
                error = "write_failed";
                return false;
            }
        }
        else
        {
            response.body.append(data, size);
        }

        if (request && request->progress && request->method == "GET" && !request->progress(done, total))
        {
            error = "aborted";
            return false;
        }

        return true;
    }

    static bool sinking(const ansekai::http::Request *request, const Response &response)
    {
        return request && request->sink && response.status >= 200 && response.status < 300;
    }

    // Read the status, the headers and the body of one answer
    bool read(Response &response, bool &keep, std::string &error, const ansekai::http::Request *request = nullptr)
    {
        std::string status;

        if (!line(status, error) || status.rfind("HTTP/1.", 0) != 0 || status.size() < 12)
        {
            error = error.empty() ? "network_error" : error;
            return false;
        }

        std::size_t code = 0;

        if (!number(status.substr(9, 3), code))
        {
            error = "network_error";
            return false;
        }

        response.status = static_cast<int>(code);
        keep = status.rfind("HTTP/1.1", 0) == 0;

        std::size_t head = 0;

        for (std::string header; line(header, error) && !header.empty();)
        {
            auto colon = header.find(':');

            head += header.size();

            if (head > kMaxHead)
            {
                error = "network_error";
                return false;
            }

            if (colon != std::string::npos)
            {
                response.headers[lower(trim(header.substr(0, colon)))] = trim(header.substr(colon + 1));
            }
        }

        if (!error.empty())
        {
            return false;
        }

        auto connection = lower(response.header("connection"));

        keep = connection == "close" ? false : connection == "keep-alive" ? true : keep;

        if (lower(response.header("transfer-encoding")).find("chunked") != std::string::npos)
        {
            return chunked(response, error, request);
        }

        std::size_t length = 0;
        auto declared = response.header("content-length");

        // A body for a sink goes on as it comes, it is never all in memory
        if (!declared.empty() && sinking(request, response))
        {
            uint64_t done = 0;

            if (!number(declared, length))
            {
                error = "network_error";
                return false;
            }

            while (done < length)
            {
                if (buffer.empty() && !more(error))
                {
                    return false;
                }

                std::size_t count = static_cast<std::size_t>(std::min<uint64_t>(buffer.size(), length - done));

                if (!take(request, response, buffer.data(), count, done, length, error))
                {
                    return false;
                }

                buffer.erase(0, count);
            }

            return true;
        }

        if (!declared.empty())
        {
            if (!number(declared, length) || length > kMaxBody || !fill(length, error))
            {
                error = error.empty() ? "network_error" : error;
                return false;
            }

            response.body = buffer.substr(0, length);
            buffer.erase(0, length);
            return true;
        }

        // No length: the body is everything until the server closes
        keep = false;

        while (buffer.size() <= kMaxBody && more(error))
        {
        }

        if (error == "timeout")
        {
            return false;
        }

        error.clear();
        response.body = std::move(buffer);
        buffer.clear();
        return true;
    }

    bool chunked(Response &response, std::string &error, const ansekai::http::Request *request)
    {
        uint64_t done = 0;

        while (true)
        {
            std::string size_line;
            std::size_t size = 0;

            // A server can name any size, it is compared before anything is added to it
            if (!line(size_line, error) || !number(trim(size_line.substr(0, size_line.find(';'))), size, 16) || (!sinking(request, response) && size > kMaxBody - response.body.size()))
            {
                error = error.empty() ? "network_error" : error;
                return false;
            }

            if (size == 0)
            {
                // Trailers end with an empty line
                std::size_t trailers = 0;

                for (std::string trailer; line(trailer, error) && !trailer.empty();)
                {
                    trailers += trailer.size();

                    if (trailers > kMaxHead)
                    {
                        error = "network_error";
                        return false;
                    }
                }

                return error.empty();
            }

            // A chunk goes on as it comes, it is never all in memory
            while (size > 0)
            {
                if (buffer.empty() && !more(error))
                {
                    return false;
                }

                std::size_t count = std::min(buffer.size(), size);

                if (!take(request, response, buffer.data(), count, done, 0, error))
                {
                    return false;
                }

                buffer.erase(0, count);
                size -= count;
            }

            if (!fill(2, error) || buffer.compare(0, 2, "\r\n") != 0)
            {
                error = error.empty() ? "network_error" : error;
                return false;
            }

            buffer.erase(0, 2);
        }
    }
};

/**
 * Read an address
 */
std::optional<Url> Url::parse(const std::string &text)
{
    Url url;
    std::string rest;

    // It goes into the lines of a request, a space or a line end in it would start another part of one
    if (controls(text) || text.find(' ') != std::string::npos)
    {
        return std::nullopt;
    }

    if (text.rfind("https://", 0) == 0)
    {
        url.secure = true;
        rest = text.substr(8);
    }
    else if (text.rfind("http://", 0) == 0)
    {
        rest = text.substr(7);
    }
    else
    {
        return std::nullopt;
    }

    auto slash = rest.find('/');
    std::string authority = rest.substr(0, slash);

    url.base = slash == std::string::npos ? "" : rest.substr(slash);

    // Only a host and its port: no user in front of it, no query or anchor behind it
    if (authority.find_first_of("@?#\\") != std::string::npos || url.base.find_first_of("?#") != std::string::npos)
    {
        return std::nullopt;
    }

    while (!url.base.empty() && url.base.back() == '/')
    {
        url.base.pop_back();
    }

    std::string port;

    // An IPv6 address stands in brackets, its colons aren't the port
    if (!authority.empty() && authority.front() == '[')
    {
        auto close = authority.find(']');

        if (close == std::string::npos)
        {
            return std::nullopt;
        }

        url.host = authority.substr(1, close - 1);
        port = authority.size() > close + 1 && authority[close + 1] == ':' ? authority.substr(close + 2) : "";
    }
    else
    {
        auto colon = authority.find(':');

        url.host = authority.substr(0, colon);
        port = colon == std::string::npos ? "" : authority.substr(colon + 1);
    }

    std::size_t value = url.secure ? 443 : 80;

    if (url.host.empty() || (!port.empty() && (!number(port, value) || value == 0 || value > 65535)))
    {
        return std::nullopt;
    }

    url.port = static_cast<int>(value);
    return url;
}

std::string Url::text() const
{
    std::string host_part = host.find(':') != std::string::npos ? "[" + host + "]" : host;
    bool usual = port == (secure ? 443 : 80);

    return (secure ? "https://" : "http://") + host_part + (usual ? "" : ":" + std::to_string(port)) + base;
}

std::string Response::header(const std::string &name) const
{
    auto found = headers.find(name);

    return found == headers.end() ? std::string() : found->second;
}

/**
 * Constructor
 */
Pool::Pool(const tls::Config &tls, int timeout_ms) : tls_(tls), timeout_ms_(timeout_ms)
{
}

/**
 * Destructor
 */
Pool::~Pool() = default;

/**
 * Send a request and read its answer
 */
std::optional<Response> Pool::send(const Url &url, const Request &request, std::string &error)
{
    std::string host_header = url.host.find(':') != std::string::npos ? "[" + url.host + "]" : url.host;

    if (url.port != (url.secure ? 443 : 80))
    {
        host_header += ":" + std::to_string(url.port);
    }

    std::string head = request.method + " " + url.base + request.path + " HTTP/1.1\r\nHost: " + host_header + "\r\nConnection: keep-alive\r\nAccept: application/json\r\n";

    for (const auto &[name, value] : request.headers)
    {
        if (controls(name) || controls(value))
        {
            error = "invalid_request";
            return std::nullopt;
        }

        head += name + ": " + value + "\r\n";
    }

    if (request.method != "GET")
    {
        head += "Content-Length: " + std::to_string(request.source ? request.source->size : request.body.size()) + "\r\n";
    }

    std::string bytes = head + "\r\n" + request.body;
    std::string key = url.text();
    int timeout_ms = request.timeout_ms > 0 ? std::min(request.timeout_ms, timeout_ms_) : timeout_ms_;

    // A connection that stayed open may have been closed by the server meanwhile, a fresh one gets one more try
    for (int attempt = 0; attempt < 2; attempt++)
    {
        auto &connection = open_[key];
        bool reused = connection != nullptr;

        error.clear();

        if (!connection)
        {
            connection = std::make_unique<Connection>();

            if (!connection->socket.connect(url.host, url.port, timeout_ms, error))
            {
                open_.erase(key);
                return std::nullopt;
            }

            if (url.secure)
            {
                connection->session = std::make_unique<tls::Session>(tls_, connection->socket);

                if (!connection->session->handshake(url.host, url.port, error))
                {
                    open_.erase(key);
                    return std::nullopt;
                }
            }
        }

        connection->timeout_ms = timeout_ms;

        Response response;
        bool keep = false;
        bool sent = connection->send(bytes) >= 0;

        // A body that goes again starts from its first byte
        if (sent && request.source && attempt > 0 && !request.source->rewind())
        {
            error = "read_failed";
            open_.erase(key);
            return std::nullopt;
        }

        // A server may answer before the whole body came, like for a file too big, so a body that broke on the network still reads the answer
        if (sent && request.source && !connection->stream(request, error) && (error == "aborted" || error == "read_failed"))
        {
            open_.erase(key);
            return std::nullopt;
        }

        if (sent && connection->read(response, keep, error, &request))
        {
            if (!keep)
            {
                open_.erase(key);
            }

            return response;
        }

        open_.erase(key);

        // Only a connection that was open before and gave nothing back is tried again, the server may have run a call that broke halfway
        if (!reused || error == "timeout" || error == "aborted" || error == "write_failed" || response.status != 0)
        {
            return std::nullopt;
        }
    }

    return std::nullopt;
}
