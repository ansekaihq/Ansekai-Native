// The HTTP client against a server on this machine that says anything: sizes no body has, answers without an end, addresses that hold more than a host
// It prints "ok", or the check that failed and returns 1
#include "http.hpp"
#include "server.hpp"
#include "tls.hpp"

#include <chrono>
#include <cstdio>
#include <string>

using ansekai::http::Pool;
using ansekai::http::Request;
using ansekai::http::Url;
using test::check;

namespace
{
    constexpr const char *kChunked = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n";

    struct Heard
    {
        bool answered = false;
        std::string body;
        std::string error;
        std::string sunk; // What a sink took
    };

    // One GET to a server that writes these bytes and closes
    Heard get(const std::string &bytes, bool sink)
    {
        test::Server server([&bytes](test::Connection &connection) {
            connection.request();
            connection.write(bytes);
        });
        ansekai::tls::Config tls("", false, 2000);
        Pool pool(tls, 2000);
        Heard heard;
        Request request{"GET", "/", {}, ""};

        if (sink)
        {
            request.sink = [&heard](const char *data, std::size_t size) {
                heard.sunk.append(data, size);
                return true;
            };
        }

        auto response = pool.send(*Url::parse("http://127.0.0.1:" + std::to_string(server.port())), request, heard.error);

        heard.answered = response.has_value();
        heard.body = response ? response->body : "";
        return heard;
    }

    bool chunks()
    {
        std::string big(200000, 'x');
        std::string good = std::string(kChunked) + "3\r\nabc\r\n30d40\r\n" + big + "\r\n0\r\n\r\n";

        for (bool sink : {false, true})
        {
            std::string where = sink ? " into a sink" : " into memory";
            Heard whole = get(good, sink);

            if (!check(whole.answered && (sink ? whole.sunk : whole.body) == "abc" + big, "chunks" + where))
            {
                return false;
            }

            // The biggest number there is, alone and after some bytes: nothing but what came is handed on
            for (const char *size : {"ffffffffffffffff", "fffffffffffffffe", "fffffffffffffffd", "10000000000000000"})
            {
                Heard lie = get(std::string(kChunked) + "3\r\nabc\r\n" + size + "\r\nrest", sink);

                if (!check(!lie.answered && lie.error == "network_error" && (lie.sunk.empty() || lie.sunk == "abc" || lie.sunk == "abcrest"), std::string("a chunk of ") + size + where))
                {
                    return false;
                }
            }

            if (!check(!get(std::string(kChunked) + "3\r\nabcdef\r\n0\r\n\r\n", sink).answered, "a chunk longer than it said" + where))
            {
                return false;
            }
        }

        return true;
    }

    bool heads()
    {
        std::string many = "HTTP/1.1 200 OK\r\n";

        for (int index = 0; index < 20000; index++)
        {
            many += "X-" + std::to_string(index) + ": y\r\n";
        }

        return check(!get(many + "Content-Length: 2\r\n\r\nok", false).answered, "headers without an end") &&
               check(!get("HTTP/1.1 200 OK\r\nX: " + std::string(200000, 'y') + "\r\nContent-Length: 2\r\n\r\nok", false).answered, "a header without an end") &&
               check(get("HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok", false).body == "ok", "a plain answer");
    }

    bool addresses()
    {
        bool ok = true;

        for (const char *text : {"https://ansekai.dev", "http://127.0.0.1:4000/game", "https://[::1]:8443/base/"})
        {
            ok = check(Url::parse(text).has_value(), std::string(text) + " is an address") && ok;
        }

        for (const char *text : {"https://ansekai.dev/ HTTP/1.1\r\nHost: other", "https://ansekai.dev/a b", "https://ansekai.dev\r\n", "https://ansekai.dev/\x7f", "https://ansekai.dev/\tx",
                                 "https://user@ansekai.dev", "https://ansekai.dev?x=1", "https://ansekai.dev/base?x=1", "https://ansekai.dev#x", "ftp://ansekai.dev", "https://", "https://a:0"})
        {
            ok = check(!Url::parse(text), std::string(text) + " is no address") && ok;
        }

        return ok;
    }

    bool requests()
    {
        test::Server server(test::answers([](const std::string &, const std::string &) { return test::Reply{200, "{}"}; }));
        test::Server silent([](test::Connection &connection) {
            connection.request();
            connection.request();
        });
        ansekai::tls::Config tls("", false, 3000);
        Pool pool(tls, 3000);
        std::string error;
        auto url = *Url::parse("http://127.0.0.1:" + std::to_string(server.port()));

        if (!check(!pool.send(url, {"GET", "/", {{"Range", "bytes=0-\r\nX-Other: 1"}}, ""}, error) && error == "invalid_request" && server.connections() == 0, "a header with a line end in it") ||
            !check(pool.send(url, {"GET", "/", {{"Range", "bytes=0-"}}, ""}, error).has_value(), "a header"))
        {
            return false;
        }

        // A request may wait less than its pool, the next one on the pool waits as long as ever
        Request quick{"GET", "/", {}, ""};
        auto started = std::chrono::steady_clock::now();

        quick.timeout_ms = 200;

        bool answered = pool.send(*Url::parse("http://127.0.0.1:" + std::to_string(silent.port())), quick, error).has_value();

        return check(!answered && error == "timeout" && std::chrono::steady_clock::now() - started < std::chrono::milliseconds(1500), "a wait of its own");
    }
} // namespace

int main()
{
    if (!chunks() || !heads() || !addresses() || !requests())
    {
        return 1;
    }

    std::puts("ok");
    return 0;
}
