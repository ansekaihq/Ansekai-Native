// What a client does when a connection breaks, falls silent or is taken over, against servers on this machine: which calls go again and which never do,
// that nothing of the game waits for the network, and that a client ends while anything of it still runs
// It prints "ok", or the check that failed and returns 1
#include "ansekai/ansekai.h"
#include "client.hpp"
#include "fields.hpp"
#include "link.hpp"
#include "server.hpp"
#include "wire.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

using ansekai::Client;
using ansekai::Options;
using ansekai::Result;
using json = nlohmann::json;
using std::chrono::milliseconds;
using test::check;
using test::Connection;
using test::Server;

namespace
{
    using Clock = std::chrono::steady_clock;

    bool until(const std::function<bool()> &condition, int limit_ms = 9000)
    {
        for (auto end = Clock::now() + milliseconds(limit_ms); Clock::now() < end;)
        {
            if (condition())
            {
                return true;
            }

            std::this_thread::sleep_for(milliseconds(5));
        }

        return false;
    }

    int64_t since(Clock::time_point began)
    {
        return std::chrono::duration_cast<milliseconds>(Clock::now() - began).count();
    }

    Options options(int port, int timeout_ms = 2000)
    {
        Options made;

        made.url = "http://127.0.0.1:" + std::to_string(port);
        made.game_key = "key";
        made.timeout_ms = timeout_ms;
        made.threads = 3;
        return made;
    }

    // A call that writes its answer down
    struct Asked
    {
        std::optional<Result> answer;
    };

    std::shared_ptr<Asked> call(Client &client, const std::string &method, json params = json::object(), ansekai::Session session = ansekai::Session::None)
    {
        auto asked = std::make_shared<Asked>();

        client.call(method, std::move(params), session, [asked](const Result &result) { asked->answer = result; });
        return asked;
    }

    std::string wait(Client &client, const std::shared_ptr<Asked> &asked)
    {
        until([&] {
            client.poll();
            return asked->answer.has_value();
        });

        return !asked->answer ? "no answer" : asked->answer->error.empty() ? "ok" : asked->answer->error;
    }

    std::string ask(Client &client, const std::string &method, json params = json::object())
    {
        return wait(client, call(client, method, std::move(params)));
    }

    // How often each method came, over any connection
    class Counter
    {
    public:
        int add(const std::string &method)
        {
            std::lock_guard lock(mutex_);

            return ++came_[method];
        }

        int of(const std::string &method)
        {
            std::lock_guard lock(mutex_);

            return came_[method];
        }

    private:
        std::mutex mutex_;
        std::map<std::string, int> came_;
    };

    std::string path_of(const std::string &request)
    {
        auto start = request.find(' ') + 1;

        return request.substr(start, request.find(' ', start) - start);
    }

    // data.set out of /api/data/set
    std::string method_of(const std::string &path)
    {
        std::string method = path.substr(5, path.find('?') == std::string::npos ? std::string::npos : path.find('?') - 5);

        method[method.find('/')] = '.';
        return method;
    }

    std::string answer(const std::string &body, const std::string &headers = "", int status = 200)
    {
        return "HTTP/1.1 " + std::to_string(status) + " Test\r\n" + headers + "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
    }

    // Over HTTP: a server that takes a request and closes without an answer
    bool over_http()
    {
        Counter counter;
        std::atomic<bool> cut{false};
        Server server([&](Connection &connection) {
            for (std::string request = connection.request(); !request.empty(); request = connection.request())
            {
                std::string path = path_of(request);

                if (path != "/api/network/home" && cut)
                {
                    counter.add(method_of(path));
                    return;
                }

                connection.write(answer("{}"));

                // A server lets a quiet connection go, the next call finds it closed
                if (path == "/api/data/list")
                {
                    return;
                }
            }
        });

        Options one = options(server.port());

        one.threads = 1; // Every call takes the same connection

        Client client(one);

        if (!check(ask(client, "data.get") == "ok", "a call works"))
        {
            return false;
        }

        // The connection was open before, the server took the call: it may have run
        cut = true;

        std::string added = ask(client, "data.increment", {{"key", "coins"}, {"by", 100}});

        if (!check(added == "connection_lost" && counter.of("data.increment") == 1, "a write whose answer got lost goes once, got " + added + " after " + std::to_string(counter.of("data.increment"))))
        {
            return false;
        }

        // A new connection, nothing about it is stale: a read fails as one that changed nothing
        std::string read = ask(client, "data.get");

        if (!check(read == "network_error", "a read whose answer got lost, got " + read))
        {
            return false;
        }

        cut = false;

        if (!check(ask(client, "data.get") == "ok", "the client goes on"))
        {
            return false;
        }

        cut = true;

        if (!check(ask(client, "data.get") == "network_error" && counter.of("data.get") == 3, "a read on a connection that was open goes twice"))
        {
            return false;
        }

        cut = false;

        // The server closes after this answer, a write must not run into the closed connection
        if (!check(ask(client, "data.list") == "ok", "a call the server closes after"))
        {
            return false;
        }

        std::this_thread::sleep_for(milliseconds(100));
        return check(ask(client, "data.increment") == "ok", "a write after the server closed a quiet connection");
    }

    // A server whose modules ask for a WebSocket, what comes on it is up to the test
    Server::Talk sockets(Counter &http, std::function<void(Connection &)> talk, const std::string &headers = "X-Ansekai-Protocol: websocket\r\n")
    {
        return [&http, talk = std::move(talk), headers](Connection &connection) {
            for (std::string request = connection.request(); !request.empty(); request = connection.request())
            {
                std::string path = path_of(request);

                if (request.find("Upgrade: websocket") != std::string::npos)
                {
                    connection.write(test::upgrade(request));
                    talk(connection);
                    return;
                }

                http.add(method_of(path));
                connection.write(answer(path == "/api/storage/upload?name=a" ? R"({"file":{"id":"h"}})" : "{}", path == "/api/network/home" ? "" : headers));
            }
        };
    }

    // The next call on a WebSocket, null when the client is gone
    json heard(Connection &connection)
    {
        while (true)
        {
            std::string frame = test::client_frame(connection);

            if (frame.empty() || frame[0] == '\x88')
            {
                return nullptr;
            }

            if (frame[0] == '\x81')
            {
                return json::parse(frame.substr(1));
            }
        }
    }

    void reply(Connection &connection, const json &message, json rest = json::object())
    {
        rest["status"] = 200;
        rest["body"] = json::object();
        connection.write(test::server_frame(0x1, json{{"id", message["id"]}, {"reply", rest}}.dump()));
    }

    bool on_road(Client &client, const std::string &module)
    {
        ask(client, module + ".get");

        return until([&] { return client.protocol_of(module) == "websocket"; });
    }

    // On a WebSocket that breaks under a call: a write went once, a read goes on over HTTP
    bool over_road()
    {
        Counter http;
        Counter socket;
        Server server(sockets(http, [&](Connection &connection) {
            if (json message = heard(connection); !message.is_null())
            {
                socket.add(message["method"].get<std::string>());
            }
        }));
        Client client(options(server.port()));

        if (!check(on_road(client, "data"), "the module moves to the WebSocket"))
        {
            return false;
        }

        std::string added = ask(client, "data.increment");

        if (!check(added == "connection_lost" && socket.of("data.increment") == 1 && http.of("data.increment") == 0, "a write under a WebSocket that broke goes once, got " + added))
        {
            return false;
        }

        if (!check(on_road(client, "data"), "the module gets a new WebSocket"))
        {
            return false;
        }

        int before = http.of("data.get");

        return check(ask(client, "data.get") == "ok" && socket.of("data.get") == 1 && http.of("data.get") == before + 1, "a read goes on over HTTP");
    }

    // A module that moves to another connection takes no answer from the calls on the old one
    bool taken_over()
    {
        Counter http;
        Counter socket;
        Server server(sockets(http, [&](Connection &connection) {
            json slow;

            for (json message = heard(connection); !message.is_null(); message = heard(connection))
            {
                socket.add(message["method"].get<std::string>());

                if (message["method"] == "data.increment")
                {
                    slow = message;
                    continue;
                }

                // This answer moves the module to HTTP while the write still waits
                reply(connection, message, {{"protocol", "http"}});
                std::this_thread::sleep_for(milliseconds(300));
                reply(connection, slow);
            }
        }));
        Client client(options(server.port()));

        if (!check(on_road(client, "data"), "the module moves to the WebSocket"))
        {
            return false;
        }

        auto added = call(client, "data.increment");

        until([&] { return socket.of("data.increment") == 1; });

        std::string moved = ask(client, "data.set");
        std::string ended = wait(client, added);

        return check(moved == "ok" && client.protocol_of("data") == "http", "the module moves to HTTP") &&
               check(ended == "ok" && socket.of("data.increment") == 1 && http.of("data.increment") == 0, "a call on the road that was left gets its answer, got " + ended);
    }

    // A file of this many bytes that are all the same
    std::shared_ptr<ansekai::http::Source> file_of(uint64_t size)
    {
        auto left = std::make_shared<uint64_t>(size);
        auto source = std::make_shared<ansekai::http::Source>();

        source->size = size;
        source->read = [left](char *into, std::size_t count) {
            count = static_cast<std::size_t>(std::min<uint64_t>(count, *left));
            std::fill(into, into + count, 'x');
            *left -= count;
            return static_cast<long>(count);
        };
        source->rewind = [left, size] {
            *left = size;
            return true;
        };
        return source;
    }

    std::shared_ptr<Asked> upload(Client &client, uint64_t size, uint64_t *request = nullptr)
    {
        auto stored = std::make_shared<Asked>();
        uint64_t id = client.upload(file_of(size), {{"name", "a"}}, [stored](const Result &result) { stored->answer = result; });

        if (request)
        {
            *request = id;
        }

        return stored;
    }

    // The bytes of a file that left whole make one file, whatever became of the answer
    bool uploads()
    {
        Counter http;
        std::atomic<int> files{0};
        std::atomic<bool> early{false};
        Server server([&](Connection &connection) {
            for (std::string request = connection.request(); !request.empty(); request = connection.request())
            {
                std::string path = path_of(request);

                if (request.find("Upgrade: websocket") != std::string::npos)
                {
                    connection.write(test::upgrade(request));

                    json head = heard(connection);
                    std::size_t came = 0;

                    while (came < head["size"].get<std::size_t>() && !early)
                    {
                        came += test::client_frame(connection).size() - 1;
                    }

                    files++;
                    return;
                }

                http.add(method_of(path));
                connection.write(answer(path == "/api/players/guest"               ? R"({"token":"t","player":{"id":"p"}})"
                                        : path.starts_with("/api/storage/upload") ? R"({"file":{"id":"h"}})"
                                                                                  : "{}",
                                        path.starts_with("/api/storage") ? "X-Ansekai-Files: websocket\r\n" : ""));
            }
        });
        Client client(options(server.port()));

        wait(client, call(client, "auth.guest", json::object(), ansekai::Session::Start));
        ask(client, "storage.list");

        std::string whole = wait(client, upload(client, 100000));

        if (!check(whole == "connection_lost" && files == 1 && http.of("storage.upload") == 0, "a file that left whole goes once, got " + whole))
        {
            return false;
        }

        // The server closed long before the last byte, it can't have the file
        early = true;

        std::string cut = wait(client, upload(client, 30000000));

        return check(cut == "ok" && files == 2 && http.of("storage.upload") == 1, "a file that never left whole goes over HTTP, got " + cut);
    }

    // The callback of one call destroys the client the other answers wait in, like a game that leaves the scene
    struct Scene
    {
        ansekai_client *client = nullptr;
        int answers = 0;
    };

    bool destroyed_inside()
    {
        Server server(test::answers([](const std::string &, const std::string &) { return test::Reply{200, "{}"}; }));
        std::string url = "http://127.0.0.1:" + std::to_string(server.port());
        ansekai_options made;

        ansekai_options_init(&made);
        made.url = url.c_str();
        made.game_key = "key";

        auto scene = std::make_unique<Scene>();

        scene->client = ansekai_create(&made);

        for (int index = 0; index < 5; index++)
        {
            ansekai_call(
                scene->client, "data.get", nullptr,
                [](void *user, const ansekai_result *) {
                    auto *here = static_cast<Scene *>(user);

                    here->answers++;
                    ansekai_destroy(here->client);
                    here->client = nullptr;
                },
                scene.get());
        }

        // Every answer waits before the first one runs
        std::this_thread::sleep_for(milliseconds(500));

        int ran = ansekai_poll(scene->client);

        return check(ran == 1 && scene->answers == 1 && scene->client == nullptr, "the answers after a client was destroyed are dropped");
    }

    // A room whose server stops reading: the inputs of every frame take no time of the game, and the room is lost once nothing left for a whole wait
    bool silent_room()
    {
        std::atomic<bool> quit{false};
        Server server([&](Connection &connection) {
            for (std::string request = connection.request(); !request.empty(); request = connection.request())
            {
                std::string path = path_of(request);

                if (request.find("Upgrade: websocket") != std::string::npos)
                {
                    connection.write(test::upgrade(request));

                    std::string first = test::client_frame(connection).substr(1);
                    ansekai::wire::Reader hello(first);
                    ansekai::wire::Writer welcome;

                    hello.byte();
                    welcome.byte(ansekai::wire::kReply).varint(hello.varint()).varint(200).value({{"players", json::array({"p"})}});
                    connection.write(test::server_frame(0x2, welcome.bytes()));
                    until([&] { return quit.load(); }, 20000);
                    return;
                }

                connection.write(answer(path == "/api/players/guest" ? R"({"token":"t","player":{"id":"p"}})" : path == "/api/rooms/join" ? R"({"ticket":"x","url":"","room":{"id":"r"}})" : "{}"));
            }
        });
        Client client(options(server.port(), 1500));
        std::vector<ansekai::RoomEvent> events;

        wait(client, call(client, "auth.guest", json::object(), ansekai::Session::Start));

        uint64_t room = client.join("r", true, [&events](uint64_t, ansekai::RoomEvent event, const std::string &, const std::string &) { events.push_back(event); });
        auto came = [&](ansekai::RoomEvent event) {
            return until([&] {
                client.poll();
                return !events.empty() && events.back() == event;
            });
        };

        if (!check(came(ansekai::RoomEvent::Joined), "the room is joined"))
        {
            return false;
        }

        json input = {{"text", std::string(4000, 'x')}};
        auto began = Clock::now();
        int64_t slowest = 0;

        // Far more than any buffer on the way holds
        for (int index = 0; index < 4000; index++)
        {
            auto one = Clock::now();

            client.room(room)->input(input);
            slowest = std::max(slowest, since(one));
        }

        bool ok = check(slowest < 200, "inputs never wait, the slowest took " + std::to_string(slowest) + " ms after " + std::to_string(since(began)));

        // The game goes on every frame until it hears that the room is gone
        ok = check(until([&] {
                       client.poll();
                       client.room(room)->input(input);
                       return events.back() == ansekai::RoomEvent::Lost;
                   }),
                   "the room is lost") &&
             ok;

        quit = true;
        return ok;
    }

    // Whatever a client is in the middle of, it ends soon
    bool ends()
    {
        std::atomic<bool> quit{false};
        std::atomic<int> waiting{0};
        std::atomic<bool> files_on_socket{false};
        Server server([&](Connection &connection) {
            for (std::string request = connection.read(); !request.empty(); request = connection.read())
            {
                std::string path = path_of(request);

                // It takes a file as slowly as it can, over HTTP and over a WebSocket
                if (path.starts_with("/api/storage/upload") || path == "/api/socket/file")
                {
                    if (path == "/api/socket/file")
                    {
                        connection.write(test::upgrade(request));
                    }

                    waiting++;
                    until([&] { return quit.load(); }, 20000);
                    return;
                }

                if (path == "/api/data/set")
                {
                    connection.write(answer(R"({"error":"busy"})", "Retry-After: 30\r\n", 503));
                    waiting++;
                    continue;
                }

                connection.write(answer(path == "/api/players/guest" ? R"({"token":"t","player":{"id":"p"}})" : "{}", path.starts_with("/api/storage") && files_on_socket ? "X-Ansekai-Files: websocket\r\n" : ""));
            }
        });
        bool ok = true;

        for (const std::string what : {"an upload over HTTP", "an upload over a WebSocket", "a wait of a full server"})
        {
            files_on_socket = what == "an upload over a WebSocket";
            waiting = 0;

            auto client = std::make_unique<Client>(options(server.port(), 5000));

            wait(*client, call(*client, "auth.guest", json::object(), ansekai::Session::Start));
            ask(*client, "storage.list");

            if (what == "a wait of a full server")
            {
                call(*client, "data.set");
            }
            else
            {
                upload(*client, uint64_t{1} << 30);
            }

            until([&] { return waiting > 0; });
            std::this_thread::sleep_for(milliseconds(300));

            auto began = Clock::now();

            client.reset();
            ok = check(since(began) < 1500, what + " ends with its client, it took " + std::to_string(since(began)) + " ms") && ok;
        }

        quit = true;
        return ok;
    }

    // An upload the game stopped ends although the server takes nothing
    bool cancelled()
    {
        std::atomic<bool> quit{false};
        std::atomic<bool> waiting{false};
        Server server([&](Connection &connection) {
            for (std::string request = connection.read(); !request.empty(); request = connection.read())
            {
                if (path_of(request).starts_with("/api/storage/upload"))
                {
                    waiting = true;
                    until([&] { return quit.load(); }, 20000);
                    return;
                }

                connection.write(answer(R"({"token":"t","player":{"id":"p"}})"));
            }
        });
        Client client(options(server.port(), 8000));
        uint64_t request = 0;

        wait(client, call(client, "auth.guest", json::object(), ansekai::Session::Start));

        auto stored = upload(client, uint64_t{1} << 30, &request);

        until([&] { return waiting.load(); });
        std::this_thread::sleep_for(milliseconds(300));

        auto began = Clock::now();

        client.cancel(request);

        std::string ended = wait(client, stored);

        quit = true;
        return check(ended == "aborted" && since(began) < 1000, "a stopped upload ends, got " + ended + " after " + std::to_string(since(began)) + " ms");
    }

    // A place in line whose answer got lost: the wait goes on when the server is there, and ends when it isn't
    bool lost_line()
    {
        std::atomic<int> lines{0};
        std::atomic<int> cancels{0};
        std::atomic<bool> away{false};
        Server server([&](Connection &connection) {
            for (std::string request = connection.request(); !request.empty(); request = connection.request())
            {
                std::string path = path_of(request);

                if (path == "/api/rooms/match")
                {
                    lines++;
                    return;
                }

                cancels += path == "/api/rooms/cancel";

                if (away && lines > 0)
                {
                    return;
                }

                connection.write(answer(path == "/api/players/guest"   ? R"({"token":"t","player":{"id":"p"}})"
                                        : path == "/api/rooms/current" ? (lines > 0 ? R"({"room":{"id":"r"},"waiting":false})" : R"({"room":null,"waiting":false})")
                                                                       : "{}"));
            }
        });
        Client client(options(server.port()));
        auto match = [&] {
            auto found = std::make_shared<Asked>();

            client.match("arena", "eu", [found](const Result &result) { found->answer = result; });
            return wait(client, found);
        };

        wait(client, call(client, "auth.guest", json::object(), ansekai::Session::Start));

        std::string found = match();

        if (!check(found == "ok" && lines == 1, "a wait whose first answer got lost finds its room, got " + found))
        {
            return false;
        }

        lines = 0;
        away = true;
        found = match();
        return check(found == "connection_lost" && lines == 1 && cancels > 0, "a wait whose server went away ends, got " + found);
    }

    // The answer of a sign in that a sign out overtook signs nobody in
    bool late_sign_in()
    {
        Server server(test::answers([](const std::string &path, const std::string &) {
            if (path == "/api/players/guest")
            {
                std::this_thread::sleep_for(milliseconds(300));
                return test::Reply{200, R"({"token":"late","player":{"id":"late"}})"};
            }

            return test::Reply{200, path == "/api/players/login" ? R"({"token":"new","player":{"id":"new"}})" : "{}"};
        }));
        Client client(options(server.port()));
        auto late = call(client, "auth.guest", json::object(), ansekai::Session::Start);

        call(client, "auth.logout", json::object(), ansekai::Session::End);

        if (!check(wait(client, late) == "aborted" && client.player().empty(), "a sign in the game signed out of meanwhile"))
        {
            return false;
        }

        late = call(client, "auth.guest", json::object(), ansekai::Session::Start);

        std::string login = wait(client, call(client, "auth.login", json::object(), ansekai::Session::Start));

        return check(login == "ok" && wait(client, late) == "aborted" && client.token() == "new", "the player who signed in later stays");
    }

    // The realtime module over UDP, where a change may get lost: a server that keeps one to itself and tells of it only when it is asked what was missed
    bool lost_change()
    {
        const std::string id(16, '\x21');
        const std::string key(32, '\x42');
        int udp = socket(AF_INET, SOCK_DGRAM, 0);
        sockaddr_in address{};
        socklen_t size = sizeof(address);

        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

        if (bind(udp, reinterpret_cast<sockaddr *>(&address), sizeof(address)) != 0 || getsockname(udp, reinterpret_cast<sockaddr *>(&address), &size) != 0)
        {
            return check(false, "a socket of UDP for the test");
        }

        std::atomic<bool> quit{false};
        std::atomic<int64_t> revision{4};
        std::atomic<int64_t> asked_since{-1};
        std::thread packets([&] {
            ansekai::link::Sealer from_client("chacha20_poly1305", key);
            ansekai::link::Sealer to_client("chacha20_poly1305", key);
            uint64_t counter = 0;

            while (!quit)
            {
                pollfd entry{udp, POLLIN, 0};
                char buffer[2048];
                sockaddr_in from{};
                socklen_t length = sizeof(from);

                if (::poll(&entry, 1, 50) <= 0)
                {
                    continue;
                }

                auto got = recvfrom(udp, buffer, sizeof(buffer), 0, reinterpret_cast<sockaddr *>(&from), &length);
                std::string packet(buffer, got > 0 ? static_cast<std::size_t>(got) : 0);
                std::string message;

                if (packet.size() < 46 || !from_client.open(std::string(4, '\0') + packet.substr(17, 8), packet.substr(0, 25), packet.substr(25, packet.size() - 41), packet.substr(packet.size() - 16), message))
                {
                    continue;
                }

                json call = json::parse(message.substr(5));
                std::string method = call["method"];
                json body = json::object();

                // a/x changed at 5, nobody was told
                json node = {{"path", "a/x"}, {"value", revision.load()}, {"version", revision.load()}};

                if (method == "realtime.subscribe")
                {
                    bool here = call["params"]["path"] == "a";

                    body = {{"entries", here ? json::array({node}) : json::array()}, {"next", nullptr}, {"revision", revision.load()}};
                }
                else if (method == "realtime.ping")
                {
                    body = {{"revision", revision.load()}};
                }
                else if (method == "realtime.sync")
                {
                    asked_since = call["params"]["since"].get<int64_t>();
                    body = {{"revision", revision.load()}, {"reset", false}, {"changes", json::array({{{"path", "a/x"}, {"value", 5}, {"deleted", false}, {"revision", 5}}})}};
                }

                std::string header = '\1' + id;

                counter++;

                for (int shift = 56; shift >= 0; shift -= 8)
                {
                    header += static_cast<char>((counter >> shift) & 0xFF);
                }

                std::string sealed;

                to_client.seal(std::string("\1\0\0\0", 4) + header.substr(17), header, '\2' + message.substr(1, 4) + json{{"status", 200}, {"body", body}}.dump(), sealed);
                sealed = header + sealed;
                sendto(udp, sealed.data(), sealed.size(), 0, reinterpret_cast<sockaddr *>(&from), length);
            }
        });
        Server server([&](Connection &connection) {
            for (std::string request = connection.request(); !request.empty(); request = connection.request())
            {
                std::string path = path_of(request);

                connection.write(path == "/api/link/session" ? answer(json{{"sessionId", "21212121212121212121212121212121"},
                                                                           {"key", "4242424242424242424242424242424242424242424242424242424242424242"},
                                                                           {"encryption", "chacha20_poly1305"},
                                                                           {"tcpPort", 1},
                                                                           {"udpPort", ntohs(address.sin_port)}}
                                                                          .dump())
                                                             : answer("{}", path == "/api/network/home" ? "" : "X-Ansekai-Protocol: udp\r\n"));
            }
        });
        bool ok = true;

        {
            Client client(options(server.port()));
            std::vector<int64_t> first;
            std::vector<int64_t> again;
            auto hear = [&](std::vector<int64_t> &into, const std::string &path) {
                client.realtime().subscribe(path, [&into](const ansekai::Change &change) { into.push_back(change.revision); });
            };
            auto has = [&](std::vector<int64_t> &heard, std::vector<int64_t> wanted, int limit_ms) {
                return until(
                    [&] {
                        client.poll();
                        return heard == wanted;
                    },
                    limit_ms);
            };

            ask(client, "realtime.get");
            hear(first, "a");
            ok = check(has(first, {4}, 5000), "what is at a path comes first");
            hear(again, "a");
            ok = ok && check(has(again, {4}, 5000) && first.size() == 1, "a second listener on the path hears it too, and only that one");

            // The change is lost on its way, then the game asks for another path that knows the newest revision
            revision = 5;

            std::vector<int64_t> other;

            hear(other, "b");
            ok = ok && check(has(first, {4, 5}, 9000) && has(again, {4, 5}, 1000), "a change that got lost comes although another path was asked for after it") && check(asked_since == 4, "from where the first path stood");
        }

        quit = true;
        packets.join();
        close(udp);
        return ok;
    }
} // namespace

int main()
{
    const std::vector<std::pair<const char *, bool (*)()>> tests = {
        {"over_http", over_http}, {"over_road", over_road},     {"taken_over", taken_over}, {"uploads", uploads},           {"destroyed_inside", destroyed_inside},
        {"cancelled", cancelled}, {"silent_room", silent_room}, {"ends", ends},             {"late_sign_in", late_sign_in}, {"lost_change", lost_change},
        {"lost_line", lost_line},
    };
    const char *only = std::getenv("ONLY");
    bool ok = true;

    for (const auto &[name, run] : tests)
    {
        if (!only || std::string(only) == name)
        {
            ok = run() && ok;
        }
    }

    std::puts(ok ? "ok" : "failed");
    return ok ? 0 : 1;
}
