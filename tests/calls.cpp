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
#include <set>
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

    // What a server hands out for a TCP or UDP link, always the same one
    std::string session_of(int tcp_port, int udp_port)
    {
        return json{{"sessionId", "21212121212121212121212121212121"},
                    {"key", "4242424242424242424242424242424242424242424242424242424242424242"},
                    {"encryption", "chacha20_poly1305"},
                    {"tcpPort", tcp_port},
                    {"udpPort", udp_port}}
            .dump();
    }

    // The other side of a UDP link: what the function gives is the body of the answer, nothing when the packet never came
    class Packets
    {
    public:
        using Hear = std::function<std::optional<json>(const json &call, std::size_t size)>;

        explicit Packets(Hear hear) : hear_(std::move(hear)), socket_(socket(AF_INET, SOCK_DGRAM, 0))
        {
            sockaddr_in address{};
            socklen_t size = sizeof(address);

            address.sin_family = AF_INET;
            address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

            if (bind(socket_, reinterpret_cast<sockaddr *>(&address), sizeof(address)) != 0 || getsockname(socket_, reinterpret_cast<sockaddr *>(&address), &size) != 0)
            {
                std::puts("FAILED a socket of UDP for the test");
                std::exit(1);
            }

            port_ = ntohs(address.sin_port);
            thread_ = std::thread([this] { read(); });
        }

        ~Packets()
        {
            quit_ = true;
            thread_.join();
            close(socket_);
        }

        Packets(const Packets &) = delete;
        Packets &operator=(const Packets &) = delete;

        int port() const
        {
            return port_;
        }

        // How many clients asked whether anybody is there, by their ports
        std::size_t clients()
        {
            std::lock_guard lock(mutex_);

            return clients_.size();
        }

    private:
        void read()
        {
            const std::string id(16, '\x21');
            const std::string key(32, '\x42');
            ansekai::link::Sealer from_client("chacha20_poly1305", key);
            ansekai::link::Sealer to_client("chacha20_poly1305", key);
            uint64_t counter = 0;

            while (!quit_)
            {
                pollfd entry{socket_, POLLIN, 0};
                char buffer[2048];
                sockaddr_in from{};
                socklen_t length = sizeof(from);

                if (::poll(&entry, 1, 50) <= 0)
                {
                    continue;
                }

                auto got = recvfrom(socket_, buffer, sizeof(buffer), 0, reinterpret_cast<sockaddr *>(&from), &length);
                std::string packet(buffer, got > 0 ? static_cast<std::size_t>(got) : 0);
                std::string message;

                {
                    std::lock_guard lock(mutex_);

                    clients_.insert(from.sin_port);
                }

                if (packet.size() < 46 || !from_client.open(std::string(4, '\0') + packet.substr(17, 8), packet.substr(0, 25), packet.substr(25, packet.size() - 41), packet.substr(packet.size() - 16), message))
                {
                    continue;
                }

                json call = json::parse(message.substr(5));

                // What a new link asks is a list and no call
                if (!call.is_object())
                {
                    call = {{"method", "question"}};
                }

                auto body = hear_(call, packet.size());

                if (!body)
                {
                    continue;
                }

                std::string header = '\1' + id;

                counter++;

                for (int shift = 56; shift >= 0; shift -= 8)
                {
                    header += static_cast<char>((counter >> shift) & 0xFF);
                }

                std::string sealed;

                to_client.seal(std::string("\1\0\0\0", 4) + header.substr(17), header, '\2' + message.substr(1, 4) + json{{"status", 200}, {"body", *body}}.dump(), sealed);
                sealed = header + sealed;
                sendto(socket_, sealed.data(), sealed.size(), 0, reinterpret_cast<sockaddr *>(&from), length);
            }
        }

        Hear hear_;
        int socket_;
        int port_ = 0;
        std::set<unsigned short> clients_;
        std::mutex mutex_;
        std::atomic<bool> quit_{false};
        std::thread thread_;
    };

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

            if (frame[0] == '\x89')
            {
                connection.write(test::server_frame(0xA, frame.substr(1)));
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
        std::atomic<int64_t> revision{4};
        std::atomic<int64_t> asked_since{-1};
        Packets packets([&](const json &call, std::size_t) -> std::optional<json> {
            std::string method = call["method"];

            // a/x changed at 5, nobody was told
            json node = {{"path", "a/x"}, {"value", revision.load()}, {"version", revision.load()}};

            if (method == "realtime.subscribe")
            {
                bool here = call["params"]["path"] == "a";

                return json{{"entries", here ? json::array({node}) : json::array()}, {"next", nullptr}, {"revision", revision.load()}};
            }

            if (method == "realtime.ping")
            {
                return json{{"revision", revision.load()}};
            }

            if (method == "realtime.sync")
            {
                asked_since = call["params"]["since"].get<int64_t>();
                return json{{"revision", revision.load()}, {"reset", false}, {"changes", json::array({{{"path", "a/x"}, {"value", 5}, {"deleted", false}, {"revision", 5}}})}};
            }

            return json::object();
        });
        Server server([&](Connection &connection) {
            for (std::string request = connection.request(); !request.empty(); request = connection.request())
            {
                std::string path = path_of(request);

                connection.write(path == "/api/link/session" ? answer(session_of(1, packets.port()))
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

        return ok;
    }

    // A network that swallows UDP, or only what is big, in front of a module that asks for it: every write arrives once and none waits its whole time
    bool swallowed(std::size_t most, const std::string &what)
    {
        Counter came;
        std::atomic<int> sessions{0};
        Packets packets([&](const json &call, std::size_t size) -> std::optional<json> {
            if (size > most)
            {
                return std::nullopt;
            }

            came.add(call["method"].get<std::string>());
            return json::object();
        });
        Server server([&](Connection &connection) {
            for (std::string request = connection.request(); !request.empty(); request = connection.request())
            {
                std::string path = path_of(request);

                if (request.find("Upgrade: websocket") != std::string::npos)
                {
                    connection.write(test::upgrade(request));

                    for (json message = heard(connection); !message.is_null(); message = heard(connection))
                    {
                        came.add(message["method"].get<std::string>());
                        reply(connection, message, {{"protocol", "udp"}});
                    }

                    return;
                }

                if (path == "/api/link/session")
                {
                    sessions++;
                    connection.write(answer(session_of(1, packets.port())));
                    continue;
                }

                came.add(method_of(path));
                connection.write(answer("{}", path == "/api/network/home" ? "" : "X-Ansekai-Protocol: udp\r\n"));
            }
        });
        Client client(options(server.port(), 5000));
        bool ok = true;
        int64_t slowest = 0;

        for (int index = 1; index <= 6; index++)
        {
            auto began = Clock::now();
            std::string added = ask(client, "data.increment", {{"key", "coins"}, {"by", 1}, {"note", std::string(900, 'x')}});

            slowest = std::max(slowest, since(began));
            ok = check(added == "ok", "write " + std::to_string(index) + " on a network that swallows " + what + ", got " + added) && ok;
            std::this_thread::sleep_for(milliseconds(500));
        }

        return check(came.of("data.increment") == 6, "every write arrives once, " + std::to_string(came.of("data.increment")) + " came of 6") &&
               check(slowest < 1000, "a write goes another way at once, the slowest took " + std::to_string(slowest) + " ms") &&
               check(sessions == 1, "a road that failed rests, it was tried " + std::to_string(sessions) + " times") &&
               check(client.protocol_of("data") == "websocket", "a WebSocket stands in, it is " + client.protocol_of("data")) && ok;
    }

    bool swallowed_udp()
    {
        return swallowed(0, "UDP") && swallowed(700, "big packets of UDP");
    }

    // A module that takes nothing but UDP, or a WebSocket where that is blocked: its first calls wait shortly for the road, all of them for the same one
    bool strict_module()
    {
        Counter came;
        std::atomic<int> sessions{0};
        Packets packets([](const json &, std::size_t) { return std::optional<json>(); });
        Server server([&](Connection &connection) {
            for (std::string request = connection.request(); !request.empty(); request = connection.request())
            {
                std::string path = path_of(request);

                if (request.find("Upgrade: websocket") != std::string::npos)
                {
                    connection.write(test::upgrade(request));

                    for (json message = heard(connection); !message.is_null(); message = heard(connection))
                    {
                        came.add(message["method"].get<std::string>());
                        reply(connection, message, {{"protocol", "udp"}});
                    }

                    return;
                }

                sessions += path == "/api/link/session";
                connection.write(path == "/api/link/session"   ? answer(session_of(1, packets.port()))
                                 : path == "/api/network/home" ? answer("{}")
                                                               : answer(R"({"error":"wrong_connection"})", "X-Ansekai-Protocol: udp\r\nX-Ansekai-Browser: websocket\r\n", 403));
            }
        });
        Client client(options(server.port(), 8000));
        auto began = Clock::now();
        auto first = call(client, "data.increment");
        auto second = call(client, "data.increment");
        std::string one = wait(client, first);
        std::string two = wait(client, second);

        return check(one == "ok" && two == "ok" && came.of("data.increment") == 2, "both calls take the road that stands in, got " + one + " and " + two) &&
               check(since(began) < 4000, "they wait shortly for it, it took " + std::to_string(since(began)) + " ms") && check(sessions == 1, "one road was tried");
    }

    // A module that takes UDP and nothing this client could use in its place: a call that got lost there doesn't close it out until the rest of UDP is over
    bool only_udp()
    {
        Counter came;
        std::atomic<bool> deaf{false};
        Packets packets([&](const json &call, std::size_t) -> std::optional<json> {
            if (deaf)
            {
                return std::nullopt;
            }

            came.add(call["method"].get<std::string>());
            return json::object();
        });
        Server server([&](Connection &connection) {
            for (std::string request = connection.request(); !request.empty(); request = connection.request())
            {
                std::string path = path_of(request);

                connection.write(path == "/api/link/session"       ? answer(session_of(1, packets.port()))
                                 : path == "/api/network/home"     ? answer("{}")
                                 : path == "/api/link/webtransport" ? answer(R"({"webtransport":null})")
                                                                   : answer(R"({"error":"wrong_connection"})", "X-Ansekai-Protocol: udp\r\nX-Ansekai-Browser: webtransport\r\n", 403));
            }
        });
        Client client(options(server.port(), 1500));
        std::string first = ask(client, "data.increment");

        deaf = true;

        std::string lost = ask(client, "data.increment");

        deaf = false;

        std::string next = ask(client, "data.increment");

        return check(first == "ok" && lost == "timeout", "a call on UDP works and one that is swallowed says so, got " + first + " and " + lost) &&
               check(next == "ok" && came.of("data.increment") == 2, "the call after it takes UDP again, got " + next);
    }

    // A slow way to the server: the key took a second, so the first answer may take longer than on a quick one
    bool slow_network()
    {
        std::atomic<int64_t> first{0};
        auto start = Clock::now();
        Packets packets([&](const json &, std::size_t) -> std::optional<json> {
            int64_t none = 0;

            first.compare_exchange_strong(none, since(start));
            std::this_thread::sleep_until(start + milliseconds(first + 2300));
            return json::object();
        });
        Server server([&](Connection &connection) {
            for (std::string request = connection.request(); !request.empty(); request = connection.request())
            {
                std::string path = path_of(request);

                if (path == "/api/link/session")
                {
                    std::this_thread::sleep_for(milliseconds(1000));
                }

                connection.write(path == "/api/link/session" ? answer(session_of(1, packets.port())) : answer("{}", path == "/api/network/home" ? "" : "X-Ansekai-Protocol: udp\r\n"));
            }
        });
        Client client(options(server.port(), 10000));

        ask(client, "data.get");
        return check(until([&] { return client.protocol_of("data") == "udp"; }, 6000), "a slow network gets its UDP, it is " + client.protocol_of("data"));
    }

    // Three modules ask for a UDP that is swallowed, all at once: the threads that wait for its first answer leave one for the calls of the game
    bool free_thread()
    {
        Packets packets([](const json &, std::size_t) { return std::optional<json>(); });
        Server server([&](Connection &connection) {
            for (std::string request = connection.request(); !request.empty(); request = connection.request())
            {
                std::string path = path_of(request);

                connection.write(path == "/api/link/session" ? answer(session_of(1, packets.port())) : answer("{}", path == "/api/network/home" ? "" : "X-Ansekai-Protocol: udp\r\nX-Ansekai-Browser: webtransport\r\n"));
            }
        });
        Client client(options(server.port(), 10000));
        std::vector<std::shared_ptr<Asked>> first;

        for (const std::string method : {"data.get", "cache.get", "realtime.get"})
        {
            first.push_back(call(client, method));
        }

        for (auto &asked : first)
        {
            wait(client, asked);
        }

        std::this_thread::sleep_for(milliseconds(100));

        auto began = Clock::now();
        std::string next = ask(client, "data.increment");

        return check(next == "ok" && since(began) < 700, "a call goes on while roads open, it took " + std::to_string(since(began)) + " ms and got " + next);
    }

    // The game leaves while a road waits for its first answer, the thread that draws doesn't wait for it
    bool left_while_opening()
    {
        bool ok = true;

        // Also while calls wait for a road because their module takes nothing else
        for (const auto &[wish, strict] : std::vector<std::pair<std::string, bool>>{{"udp", false}, {"websocket", false}, {"udp", true}})
        {
            Packets packets([](const json &, std::size_t) { return std::optional<json>(); });
            std::atomic<bool> quit{false};
            Server server([&](Connection &connection) {
                for (std::string request = connection.request(); !request.empty(); request = connection.request())
                {
                    std::string path = path_of(request);

                    if (request.find("Upgrade: websocket") != std::string::npos)
                    {
                        connection.write(test::upgrade(request));
                        until([&] { return quit.load(); }, 20000);
                        return;
                    }

                    connection.write(path == "/api/link/session"   ? answer(session_of(1, packets.port()))
                                     : path == "/api/network/home" ? answer("{}")
                                     : strict                      ? answer(R"({"error":"wrong_connection"})", "X-Ansekai-Protocol: " + wish + "\r\n", 403)
                                                                   : answer("{}", "X-Ansekai-Protocol: " + wish + "\r\n"));
                }
            });
            auto client = std::make_unique<Client>(options(server.port(), 10000));

            client->realtime().subscribe("a", [](const ansekai::Change &) {});
            call(*client, "data.increment");
            call(*client, "data.increment");
            std::this_thread::sleep_for(milliseconds(400));

            auto began = Clock::now();

            client.reset();
            ok = check(since(began) < 700, "a client leaves at once while its " + wish + " opens, it took " + std::to_string(since(began)) + " ms") && ok;
            quit = true;
        }

        return ok;
    }

    // A proxy that opens the WebSocket of a file and swallows it: the server isn't heard, so the file goes over HTTP and arrives once
    bool swallowed_upload()
    {
        Counter http;
        std::atomic<bool> quit{false};
        Server server([&](Connection &connection) {
            for (std::string request = connection.request(); !request.empty(); request = connection.request())
            {
                std::string path = path_of(request);

                if (request.find("Upgrade: websocket") != std::string::npos)
                {
                    connection.write(test::upgrade(request));
                    until([&] { return quit.load(); }, 20000);
                    return;
                }

                http.add(method_of(path));
                connection.write(answer(path == "/api/players/guest"               ? R"({"token":"t","player":{"id":"p"}})"
                                        : path.starts_with("/api/storage/upload") ? R"({"file":{"id":"h"}})"
                                                                                  : "{}",
                                        path.starts_with("/api/storage") ? "X-Ansekai-Files: websocket\r\n" : ""));
            }
        });
        Client client(options(server.port(), 6000));

        wait(client, call(client, "auth.guest", json::object(), ansekai::Session::Start));
        ask(client, "storage.list");

        auto began = Clock::now();
        std::string first = wait(client, upload(client, 100000));
        int64_t took = since(began);

        began = Clock::now();

        std::string second = wait(client, upload(client, 100000));

        quit = true;
        return check(first == "ok" && second == "ok" && http.of("storage.upload") == 2, "both files arrive once, got " + first + " and " + second) &&
               check(took < 4000, "the first one goes another way soon, it took " + std::to_string(took) + " ms") &&
               check(since(began) < 1000, "the second one doesn't try it again, it took " + std::to_string(since(began)) + " ms");
    }

    // A room of UDP on a network that swallows it: the WebSocket takes its place with a ticket of its own, and the game only hears that it joined
    bool swallowed_room()
    {
        Counter http;
        Packets packets([](const json &, std::size_t) { return std::optional<json>(); });
        std::atomic<bool> quit{false};
        Server server([&](Connection &connection) {
            for (std::string request = connection.request(); !request.empty(); request = connection.request())
            {
                std::string path = path_of(request);

                if (request.find("Upgrade: websocket") != std::string::npos)
                {
                    connection.write(test::upgrade(request));

                    json hello = heard(connection);

                    connection.write(test::server_frame(0x1, json{{"id", hello["id"]}, {"reply", {{"status", 200}, {"body", {{"players", json::array({"p"})}}}}}}.dump()));
                    until([&] { return quit.load(); }, 20000);
                    return;
                }

                http.add(method_of(path));
                connection.write(answer(path == "/api/players/guest" ? R"({"token":"t","player":{"id":"p"}})"
                                        : path == "/api/rooms/join"  ? R"({"ticket":"x","url":"","room":{"id":"r","connection":{"mode":"udp","keyExchange":"tls","encryption":"chacha20_poly1305"}}})"
                                        : path == "/api/rooms/link"  ? session_of(1, packets.port())
                                                                     : "{}"));
            }
        });
        Client client(options(server.port(), 10000));
        std::vector<ansekai::RoomEvent> events;

        wait(client, call(client, "auth.guest", json::object(), ansekai::Session::Start));

        bool ok = true;

        // The second join knows already that nobody is heard over UDP here
        for (int64_t most : {6000, 700})
        {
            auto began = Clock::now();

            events.clear();
            client.join("r", false, [&events](uint64_t, ansekai::RoomEvent event, const std::string &, const std::string &) { events.push_back(event); });
            until([&] {
                client.poll();
                return !events.empty();
            });
            ok = check(events.size() == 1 && events[0] == ansekai::RoomEvent::Joined, "the room is joined and nothing else is heard") &&
                 check(since(began) < most, "the join takes the WebSocket soon, it took " + std::to_string(since(began)) + " ms") && ok;
        }

        quit = true;
        return check(http.of("rooms.join") == 3 && http.of("rooms.link") == 1, "every connection has a ticket of its own, " + std::to_string(http.of("rooms.join")) + " joins and " + std::to_string(http.of("rooms.link")) + " links") && ok;
    }

    // Every way a connection of the realtime module can end: the client waits longer each time, whatever worked before the end
    bool realtime_waits()
    {
        bool ok = true;

        for (const std::string end : {"at once", "after the ping", "after a subscription"})
        {
            std::atomic<int> opened{0};
            Counter http;
            Server server(sockets(http, [&](Connection &connection) {
                opened++;

                for (json message = end == "at once" ? json() : heard(connection); !message.is_null(); message = heard(connection))
                {
                    connection.write(test::server_frame(0x1, json{{"id", message["id"]}, {"reply", {{"status", 200}, {"body", {{"revision", 1}, {"entries", json::array()}, {"next", nullptr}}}}}}.dump()));

                    if (end == "after the ping" || message["method"] == "realtime.subscribe")
                    {
                        return;
                    }
                }
            }));
            Client client(options(server.port()));

            client.realtime().subscribe("a", [](const ansekai::Change &) {});
            client.realtime().subscribe("b", [](const ansekai::Change &) {});
            std::this_thread::sleep_for(milliseconds(5000));
            ok = check(opened >= 2 && opened <= 6, "a connection that ends " + end + " is asked again with longer waits, it opened " + std::to_string(opened) + " times in 5 seconds") && ok;
        }

        return ok;
    }

    // What a server with a WebSocket of its own talk says over HTTP, given by the path
    Server::Talk by_path(std::function<std::string(const std::string &path)> says, std::function<void(Connection &)> talk)
    {
        return [says = std::move(says), talk = std::move(talk)](Connection &connection) {
            for (std::string request = connection.request(); !request.empty(); request = connection.request())
            {
                if (request.find("Upgrade: websocket") != std::string::npos)
                {
                    connection.write(test::upgrade(request));
                    talk(connection);
                    return;
                }

                std::string path = path_of(request);

                connection.write(path == "/api/network/home"    ? answer("{}")
                                 : path == "/api/players/guest" ? answer(R"({"token":"t","player":{"id":"p"}})")
                                                                : says(request.find("\"module\":\"") == std::string::npos ? path : path + " " + request.substr(request.find("\"module\":\"") + 10)));
            }
        };
    }

    const std::string kRefused = R"({"error":"wrong_connection"})";

    // A WebSocket that opens and says nothing until the test ends
    std::function<void(Connection &)> silence(std::atomic<bool> &quit)
    {
        return [&quit](Connection &) { until([&quit] { return quit.load(); }, 30000); };
    }

    // A server ends its WebSocket with a write in the queue of the client, and the module takes nothing else: HTTP refuses the write, so it goes on the next
    // WebSocket, once
    bool strict_queue()
    {
        Counter came;
        std::atomic<bool> filling{false};
        std::atomic<bool> ending{false};
        std::atomic<bool> quit{false};
        std::atomic<bool> first{true};
        Server server(by_path([](const std::string &) { return answer(kRefused, "X-Ansekai-Protocol: websocket\r\n", 403); },
                              [&](Connection &connection) {
                                  bool deaf = first.exchange(false);

                                  for (json message = heard(connection); !message.is_null(); message = heard(connection))
                                  {
                                      came.add(message["method"].get<std::string>());
                                      reply(connection, message);

                                      if (deaf)
                                      {
                                          // The first bytes of what comes next, then nothing more is read
                                          connection.read(std::size_t{2});
                                          filling = true;
                                          until([&] { return ending.load(); }, 20000);
                                          connection.finish();
                                          until([&] { return quit.load(); }, 20000);
                                          return;
                                      }
                                  }
                              }));
        Client client(options(server.port(), 8000));
        std::string opened = ask(client, "data.increment");

        // Far more than the system takes for a connection nobody reads
        auto big = call(client, "data.set", {{"value", std::string(16000000, 'x')}});

        until([&] { return filling.load(); }, 20000);

        auto small = call(client, "data.increment");

        std::this_thread::sleep_for(milliseconds(300));
        ending = true;

        std::string added = wait(client, small);

        wait(client, big);
        quit = true;

        return check(opened == "ok" && added == "ok" && came.of("data.increment") == 2,
                     "a write that never left goes on the next WebSocket, got " + added + ", " + std::to_string(came.of("data.increment")) + " came of 2");
    }

    // Many calls at once to a module that has no way through this network: one road is tried for all of them, they end together and in their time,
    // and the calls of another module don't wait with them
    bool no_way()
    {
        bool ok = true;

        for (int timeout_ms : {10000, 2500})
        {
            Packets packets([](const json &, std::size_t) { return std::optional<json>(); });
            std::atomic<bool> quit{false};
            std::atomic<int> sessions{0};
            std::atomic<int> opened{0};
            Server server(by_path(
                [&](const std::string &path) {
                    sessions += path.starts_with("/api/link/session");
                    return path.starts_with("/api/link/session") ? answer(session_of(1, packets.port()))
                           : path.starts_with("/api/cache")      ? answer("{}")
                                                                 : answer(kRefused, "X-Ansekai-Protocol: udp\r\nX-Ansekai-Browser: websocket\r\n", 403);
                },
                [&](Connection &connection) {
                    opened++;
                    silence(quit)(connection);
                }));
            Client client(options(server.port(), timeout_ms));
            auto began = Clock::now();
            std::vector<std::shared_ptr<Asked>> asked;

            for (int index = 0; index < 6; index++)
            {
                asked.push_back(call(client, "data.increment"));
            }

            std::this_thread::sleep_for(milliseconds(200));

            auto other = Clock::now();
            std::string cache = ask(client, "cache.get");
            int64_t beside = since(other);
            std::string all;

            for (const auto &one : asked)
            {
                all += wait(client, one) + " ";
            }

            int64_t took = since(began);

            quit = true;
            ok = check(cache == "ok" && beside < 700, "a call of another module goes on, it took " + std::to_string(beside) + " ms") &&
                 check(took < std::min(timeout_ms + 400, 6000), "six calls without a way end in their time, they took " + std::to_string(took) + " ms of " + std::to_string(timeout_ms)) &&
                 check(all == "wrong_connection wrong_connection wrong_connection wrong_connection wrong_connection wrong_connection ", "they say what the module said, got " + all) &&
                 check(sessions == 1 && opened <= 1, "one road is tried for all of them, " + std::to_string(sessions) + " links and " + std::to_string(opened) + " WebSockets") && ok;
        }

        return ok;
    }

    // An answer that refuses one module says nothing about the network: the others get the connection it can't have, over UDP and over a WebSocket
    bool one_refused()
    {
        bool ok = true;

        for (const std::string wish : {"udp", "websocket"})
        {
            Packets packets([](const json &, std::size_t) { return std::optional<json>(json::object()); });
            std::string wishes = "X-Ansekai-Protocol: " + wish + "\r\nX-Ansekai-Browser: websocket\r\n";
            Server server([&](Connection &connection) {
                for (std::string request = connection.request(); !request.empty(); request = connection.request())
                {
                    std::string path = path_of(request);
                    bool data = request.find("\"module\":\"data\"") != std::string::npos || path.ends_with("module=data");

                    // Over its limits, or with a key exchange this client has none for
                    if (data)
                    {
                        connection.write(answer(R"({"error":"rate_limited","retryAfter":1})", "", 429));
                        continue;
                    }

                    if (request.find("Upgrade: websocket") != std::string::npos)
                    {
                        connection.write(test::upgrade(request));

                        for (json message = heard(connection); !message.is_null(); message = heard(connection))
                        {
                            reply(connection, message, {{"protocol", wish}});
                        }

                        return;
                    }

                    connection.write(path == "/api/link/session" ? answer(session_of(1, packets.port())) : answer("{}", path == "/api/network/home" ? "" : wishes));
                }
            });
            Client client(options(server.port(), 5000));

            ask(client, "data.get");
            std::this_thread::sleep_for(milliseconds(400));
            ask(client, "cache.get");
            ok = check(until([&] { return client.protocol_of("cache") == wish; }, 3000), "cache gets the " + wish + " that data was refused, it is on " + client.protocol_of("cache")) && ok;
        }

        return ok;
    }

    // A file is there once its answer came, the game hears it before storage moves to the connection it asks for
    bool heard_at_once()
    {
        Packets packets([](const json &, std::size_t) { return std::optional<json>(); });
        std::atomic<bool> quit{false};
        Server server(by_path(
            [&](const std::string &path) {
                return path.starts_with("/api/link/session")   ? answer(session_of(1, packets.port()))
                       : path.starts_with("/api/storage/upload") ? answer(R"({"file":{"id":"h"}})", "X-Ansekai-Protocol: udp\r\nX-Ansekai-Browser: websocket\r\nX-Ansekai-Files: http\r\n")
                                                                 : answer("{}", "X-Ansekai-Protocol: udp\r\nX-Ansekai-Browser: websocket\r\nX-Ansekai-Files: http\r\n");
            },
            silence(quit)));
        bool ok = true;

        for (bool up : {true, false})
        {
            Client client(options(server.port(), 10000));

            wait(client, call(client, "auth.guest", json::object(), ansekai::Session::Start));

            auto began = Clock::now();
            auto asked = std::make_shared<Asked>();

            if (up)
            {
                asked = upload(client, 1000);
            }
            else
            {
                client.download("f", 0, 0, "", [asked](const Result &result) { asked->answer = result; });
            }

            std::string got = wait(client, asked);

            ok = check(got == "ok" && since(began) < 700, std::string(up ? "an upload" : "a download") + " is heard at once, got " + got + " after " + std::to_string(since(began)) + " ms") && ok;
        }

        quit = true;
        return ok;
    }

    // A download where the WebSocket of a file opens and is swallowed: HTTP takes it soon, and the next one at once
    bool swallowed_download()
    {
        std::atomic<bool> quit{false};
        std::atomic<int> opened{0};
        Server server(by_path([](const std::string &path) { return answer(path.starts_with("/api/storage/file") ? "bytes" : "{}", "X-Ansekai-Files: websocket\r\n"); },
                              [&](Connection &connection) {
                                  opened++;
                                  silence(quit)(connection);
                              }));
        Client client(options(server.port(), 8000));
        bool ok = true;

        ask(client, "storage.list");

        for (int64_t most : {3500, 700})
        {
            auto asked = std::make_shared<Asked>();
            auto began = Clock::now();

            client.download("f", 0, 0, "", [asked](const Result &result) { asked->answer = result; });

            std::string got = wait(client, asked);

            ok = check(got == "ok" && asked->answer->body == "bytes" && since(began) < most, "a download goes another way, got " + got + " after " + std::to_string(since(began)) + " ms") && ok;
        }

        quit = true;
        return check(opened == 1, "a WebSocket nobody answers on rests, " + std::to_string(opened) + " opened") && ok;
    }

    // A game with one thread for its calls: a road that opens beside them holds none up
    bool one_thread()
    {
        Packets packets([](const json &, std::size_t) { return std::optional<json>(); });
        std::atomic<bool> quit{false};
        Server server(by_path([&](const std::string &path) { return path.starts_with("/api/link/session") ? answer(session_of(1, packets.port())) : answer("{}", "X-Ansekai-Protocol: udp\r\n"); }, silence(quit)));
        Options given = options(server.port(), 10000);

        given.threads = 1;

        Client client(given);
        int64_t slowest = 0;

        for (int index = 0; index < 5; index++)
        {
            auto began = Clock::now();

            ask(client, "data.increment");
            slowest = std::max(slowest, since(began));
            std::this_thread::sleep_for(milliseconds(100));
        }

        quit = true;
        return check(slowest < 700, "a call goes on with one thread, the slowest took " + std::to_string(slowest) + " ms");
    }

    // The question on a new road is no call: it counts for no module and is as big as a packet over UDP
    bool free_question()
    {
        std::vector<std::string> came;
        std::mutex mutex;
        Packets packets([&](const json &call, std::size_t size) {
            std::lock_guard lock(mutex);

            came.push_back(call["method"].get<std::string>() + " " + std::to_string(size));
            return std::optional<json>(json::object());
        });
        Server server(by_path([&](const std::string &path) { return path.starts_with("/api/link/session") ? answer(session_of(1, packets.port())) : answer("{}", "X-Ansekai-Protocol: udp\r\n"); },
                              [](Connection &) {}));
        Client client(options(server.port()));

        ask(client, "data.get");

        bool moved = until([&] { return client.protocol_of("data") == "udp"; }, 3000);

        ask(client, "data.get");

        std::lock_guard lock(mutex);

        return check(moved && came.size() >= 2 && came.front() == "question 1400" && came.back().starts_with("data.get "), "a link asks with a list, got " + (came.empty() ? "nothing" : came.front()));
    }

    // WebTransport that nobody answers on rests like the others and is tried again after that, a server that was away for a moment doesn't turn it off
    bool webtransport_again()
    {
        test::Certificate certificate = test::make_certificate(true);
        Packets quic([](const json &, std::size_t) { return std::optional<json>(); });
        Server server(by_path(
                          [&](const std::string &path) {
                              return path.starts_with("/api/link/webtransport") ? answer(json{{"webtransport", {{"port", quic.port()}, {"certificateHash", nullptr}}}}.dump()) : answer("{}", "X-Ansekai-Protocol: webtransport\r\n");
                          },
                          [](Connection &connection) {
                              for (json message = heard(connection); !message.is_null(); message = heard(connection))
                              {
                                  reply(connection, message, {{"protocol", "webtransport"}});
                              }
                          }),
                      &certificate);
        Options given = options(server.port(), 1000);

        given.url = "https://localhost:" + std::to_string(server.port());
        given.ca_pem = certificate.ca;
        given.rest_ms = 2500;

        Client client(given);

        ask(client, "data.get");

        bool stands = until([&] { return client.protocol_of("data") == "websocket"; }, 5000);
        std::size_t before = quic.clients();

        std::this_thread::sleep_for(milliseconds(2700));
        ask(client, "data.get");

        bool again = until([&] { return quic.clients() > before; }, 3000);

        return check(stands && before == 1, "the WebSocket stands in, it is " + client.protocol_of("data") + " after " + std::to_string(before) + " tries") &&
               check(again, "WebTransport is tried again after its rest") && check(client.protocol_of("data") == "websocket", "the WebSocket stays meanwhile");
    }

    // Realtime where UDP is swallowed for a while: it hears over a WebSocket and goes back to UDP once that may be tried again
    bool realtime_returns()
    {
        std::atomic<bool> deaf{true};
        std::atomic<int> pings{0};
        auto body = json{{"revision", 1}, {"entries", json::array()}, {"next", nullptr}};
        Packets packets([&](const json &call, std::size_t) {
            pings += call["method"] == "realtime.ping";
            return deaf ? std::nullopt : std::optional<json>(body);
        });
        Server server(by_path([&](const std::string &path) { return path.starts_with("/api/link/session") ? answer(session_of(1, packets.port())) : answer("{}", "X-Ansekai-Protocol: udp\r\n"); },
                              [&](Connection &connection) {
                                  for (json message = heard(connection); !message.is_null(); message = heard(connection))
                                  {
                                      connection.write(test::server_frame(0x1, json{{"id", message["id"]}, {"reply", {{"status", 200}, {"body", body}, {"protocol", "udp"}, {"browser", {"websocket"}}}}}.dump()));
                                  }
                              }));
        Options given = options(server.port(), 5000);

        given.rest_ms = 1500;

        Client client(given);

        ask(client, "realtime.get");
        client.realtime().subscribe("a", [](const ansekai::Change &) {});

        bool stands = until([&] { return client.protocol_of("realtime") == "websocket"; }, 6000);

        deaf = false;
        std::this_thread::sleep_for(milliseconds(1700));
        client.realtime().subscribe("b", [](const ansekai::Change &) {});

        bool returned = until([&] { return client.protocol_of("realtime") == "udp"; }, 6000);

        pings = 0;

        // A router forgets a quiet UDP soon, the ping of the WebSocket would come far too late
        return check(stands, "a WebSocket stands in for the UDP of realtime") && check(returned, "realtime goes back to UDP, it is on " + client.protocol_of("realtime")) &&
               check(until([&] { return pings > 0; }, 6500), "it is pinged as often as UDP needs");
    }

    // A network that lets the first packets of every UDP link through and no more: each time a write gets lost there UDP rests twice as long, and shortly again
    // after one that worked for long
    bool dying_udp()
    {
        std::atomic<bool> dying{true};
        std::atomic<int> links{0};
        Packets packets([&](const json &call, std::size_t) { return dying && call["method"] != "question" ? std::nullopt : std::optional<json>(json::object()); });
        Server server(by_path(
            [&](const std::string &path) {
                links += path.starts_with("/api/link/session");
                return path.starts_with("/api/link/session") ? answer(session_of(1, packets.port())) : answer("{}", "X-Ansekai-Protocol: udp\r\nX-Ansekai-Browser: websocket\r\n");
            },
            [](Connection &connection) {
                for (json message = heard(connection); !message.is_null(); message = heard(connection))
                {
                    reply(connection, message, {{"protocol", "udp"}, {"browser", {"websocket"}}});
                }
            }));
        Options given = options(server.port(), 400);

        given.rest_ms = 500;

        Client client(given);
        auto play = [&](int for_ms) {
            int lost = 0;

            // Three at once, what they lose together is one road that fell silent
            for (auto end = Clock::now() + milliseconds(for_ms); Clock::now() < end; std::this_thread::sleep_for(milliseconds(50)))
            {
                auto first = call(client, "data.increment");
                auto second = call(client, "data.increment");
                auto third = call(client, "data.increment");

                lost += (wait(client, first) != "ok") + (wait(client, second) != "ok") + (wait(client, third) != "ok");
            }

            return lost;
        };
        int lost = play(9000);
        int tried = links;

        // It works for more than five rests and dies again
        dying = false;

        bool back = until([&] {
            ask(client, "data.increment");
            std::this_thread::sleep_for(milliseconds(50));
            return client.protocol_of("data") == "udp";
        });

        play(3000);
        dying = true;
        play(500);
        links = 0;
        play(2500);

        return check(tried >= 3 && tried <= 5 && lost <= 15, "UDP that dies again and again is tried less and less, " + std::to_string(tried) + " times in 9 seconds and " + std::to_string(lost) + " writes lost") &&
               check(back, "it is used again once it works") && check(links >= 1, "after one that worked for long the rest is short again");
    }
} // namespace

int main()
{
    const std::vector<std::pair<const char *, bool (*)()>> tests = {
        {"over_http", over_http}, {"over_road", over_road}, {"taken_over", taken_over}, {"uploads", uploads}, {"destroyed_inside", destroyed_inside},
        {"cancelled", cancelled}, {"silent_room", silent_room}, {"ends", ends}, {"late_sign_in", late_sign_in}, {"lost_change", lost_change},
        {"lost_line", lost_line}, {"swallowed_udp", swallowed_udp}, {"strict_module", strict_module}, {"only_udp", only_udp},
        {"slow_network", slow_network}, {"left_while_opening", left_while_opening}, {"free_thread", free_thread},
        {"swallowed_upload", swallowed_upload}, {"swallowed_room", swallowed_room}, {"realtime_waits", realtime_waits},
        {"strict_queue", strict_queue}, {"no_way", no_way}, {"one_refused", one_refused}, {"heard_at_once", heard_at_once},
        {"swallowed_download", swallowed_download}, {"one_thread", one_thread}, {"free_question", free_question},
        {"webtransport_again", webtransport_again}, {"realtime_returns", realtime_returns}, {"dying_udp", dying_udp},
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
