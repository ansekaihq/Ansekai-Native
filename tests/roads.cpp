// The connections that stay open against a server on this machine: a link hears every packet once, a WebSocket answers a ping while the game is quiet,
// and neither ends with a message that isn't what it should be
// It prints "ok", or the check that failed and returns 1
#include "link.hpp"
#include "server.hpp"
#include "websocket.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <functional>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using ansekai::link::Link;
using ansekai::link::Sealer;
using ansekai::link::Window;
using test::check;
using test::client_frame;
using test::server_frame;
using test::upgrade;

namespace
{
    bool until(const std::function<bool()> &condition)
    {
        for (int waited = 0; waited < 5000; waited += 5)
        {
            if (condition())
            {
                return true;
            }

            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }

        return false;
    }

    bool window()
    {
        Window seen;

        return check(!seen.take(0), "no packet has the counter 0") && check(seen.take(1) && seen.take(2) && !seen.take(1) && !seen.take(2), "a packet counts once") &&
               check(seen.take(70) && seen.take(69) && seen.take(7) && !seen.take(7) && !seen.take(6), "one that comes late counts inside the window") &&
               check(seen.take(1000) && !seen.take(70) && seen.take(999) && !seen.take(1000), "a jump leaves the old ones behind") &&
               check(seen.take(UINT64_MAX) && !seen.take(UINT64_MAX) && seen.take(UINT64_MAX - 63), "the last counters");
    }

    // A frame of the server on a TCP link, call is the number of the one it answers
    std::string frame(Sealer &sealer, const std::string &id, uint64_t counter, unsigned char kind, const std::string &body, char call = 0)
    {
        std::string header = '\1' + id;

        for (int shift = 56; shift >= 0; shift -= 8)
        {
            header += static_cast<char>((counter >> shift) & 0xFF);
        }

        std::string sealed;

        sealer.seal(std::string("\1\0\0\0", 4) + header.substr(17), header, std::string(1, static_cast<char>(kind)) + std::string(3, '\0') + call + body, sealed);

        std::string packet = header + sealed;
        std::string framed;

        for (int shift = 24; shift >= 0; shift -= 8)
        {
            framed += static_cast<char>((packet.size() >> shift) & 0xFF);
        }

        return framed + packet;
    }

    bool link()
    {
        const std::string id(16, '\x21');
        const std::string key(32, '\x42');
        Sealer sealer("chacha20_poly1305", key);
        std::atomic<bool> quit{false};
        test::Server server([&](test::Connection &connection) {
            std::string first = frame(sealer, id, 1, 3, "one");

            connection.write(first + first + frame(sealer, id, 2, 3, "bad") + first + frame(sealer, id, 3, 3, "three"));
            until([&] { return quit.load(); });
        });
        Link road(false, {id, key, "chacha20_poly1305", server.port(), 0}, 2000);
        std::string error;
        std::mutex mutex;
        std::vector<std::string> heard;

        if (!check(road.open("127.0.0.1", error), "a link opens"))
        {
            return false;
        }

        road.listen(
            [&](const std::string &body) {
                std::lock_guard lock(mutex);

                heard.push_back(body);

                if (body == "bad")
                {
                    throw std::runtime_error("a message nobody expected");
                }
            },
            [] {});

        auto last = [&] {
            std::lock_guard lock(mutex);

            return !heard.empty() && heard.back() == "three";
        };
        bool ok = check(until(last), "a link goes on after a broken message") && check(heard == std::vector<std::string>{"one", "bad", "three"}, "a packet sent again says nothing new") &&
                  check(road.alive(), "the link stays");

        quit = true;
        return ok;
    }

    // The same over TLS, where bytes can wait inside the session after the socket has nothing to show
    bool websocket(const test::Certificate *certificate)
    {
        std::string where = certificate ? " over TLS" : "";
        std::string early;
        std::string idle;
        std::string call;
        std::atomic<bool> done{false};
        test::Server server(
            [&](test::Connection &connection) {
                // The first ping comes in one piece with the answer, the second when both sides were quiet for a while
                connection.write(upgrade(connection.request()) + server_frame(0x9, "early"));
                early = client_frame(connection);
                std::this_thread::sleep_for(std::chrono::milliseconds(600));
                connection.write(server_frame(0x9, "are you there"));
                idle = client_frame(connection);

                // Messages of the wrong shape, then the reply to the call
                call = client_frame(connection);
                connection.write(server_frame(0x1, "{\"event\":5}") + server_frame(0x1, "[1,2") + server_frame(0x1, "{\"id\":\"x\",\"reply\":7}") +
                                 server_frame(0x1, "{\"id\":1,\"reply\":{\"status\":200}}"));
                client_frame(connection);
                done = true;
            },
            certificate);
        ansekai::tls::Config tls(certificate ? certificate->ca : "", false, 3000);
        ansekai::ws::Socket socket(tls, 3000);
        std::string error;
        auto url = ansekai::http::Url::parse((certificate ? "https://localhost:" : "http://127.0.0.1:") + std::to_string(server.port()));

        if (!check(socket.open(*url, "/api/socket", error), "a WebSocket opens" + where + " " + error))
        {
            return false;
        }

        socket.listen([](const std::string &) { throw std::runtime_error("a message nobody expected"); }, [] {});
        std::this_thread::sleep_for(std::chrono::milliseconds(900));

        auto reply = socket.call("data.get", {{"key", "level"}}, "", error);
        bool ok = check(reply && reply->value("status", 0) == 200, "a reply after messages of the wrong shape" + where + " " + error);

        socket.close();

        return ok && check(until([&] { return done.load(); }), "the server is done" + where) && check(early == "\x8A" "early", "a ping right after the upgrade is answered" + where) &&
               check(idle == "\x8A" "are you there", "a ping while nothing else happens is answered with its own text" + where) &&
               check(call.substr(0, 1) == "\x81" && call.find("data.get") != std::string::npos, "the call" + where);
    }

    // A road that nobody answers on says so in time, for both kinds of road over TCP
    bool signs()
    {
        const std::string id(16, '\x21');
        const std::string key(32, '\x42');
        Sealer sealer("chacha20_poly1305", key);
        std::atomic<bool> quit{false};
        std::atomic<bool> speak{true};
        std::atomic<int> asked{0};
        test::Server sockets([&](test::Connection &connection) {
            connection.write(upgrade(connection.request()));

            for (std::string frame = client_frame(connection); !frame.empty(); frame = client_frame(connection))
            {
                asked += frame[0] == '\x89';

                if (speak && frame[0] == '\x89')
                {
                    connection.write(server_frame(0xA, frame.substr(1)));
                }
            }
        });
        test::Server links([&](test::Connection &connection) {
            // Only whether something came counts here, the answer names the first call of the link
            std::string size = connection.read(std::size_t{4});

            connection.read(static_cast<std::size_t>(static_cast<unsigned char>(size[2]) << 8 | static_cast<unsigned char>(size[3])));
            connection.write(frame(sealer, id, 1, 2, "{\"status\":404}", 1));
            until([&] { return quit.load(); });
        });
        ansekai::tls::Config tls("", false, 3000);
        ansekai::ws::Socket socket(tls, 3000);
        Link road(false, {id, key, "chacha20_poly1305", links.port(), 0}, 3000);
        std::string error;

        if (!check(socket.open(*ansekai::http::Url::parse("http://127.0.0.1:" + std::to_string(sockets.port())), "/api/socket", error) && road.open("127.0.0.1", error), "the roads open"))
        {
            return false;
        }

        socket.listen([](const std::string &) {}, [] {});
        road.listen([](const std::string &) {}, [] {});

        bool ok = check(socket.answers(2000) && asked == 1, "a WebSocket that is there answers a ping") && check(road.answers(2000), "a link that is there answers");
        auto began = std::chrono::steady_clock::now();

        speak = false;
        ok = ok && check(!socket.answers(300) && !road.answers(300), "a road where nobody answers") && check(road.stale() && road.alive(), "new calls leave a road that kept silent") &&
             check(std::chrono::steady_clock::now() - began < std::chrono::milliseconds(1500), "the wait for a sign of life has an end");
        quit = true;
        socket.close();
        return ok;
    }
} // namespace

int main()
{
    test::Certificate certificate = test::make_certificate(true);

    if (!window() || !link() || !websocket(nullptr) || !websocket(&certificate) || !signs())
    {
        return 1;
    }

    std::puts("ok");
    return 0;
}
