// The whole client against servers on this machine: which server it goes to, what it refuses to go to, and answers that aren't what they should be
// It prints "ok", or the check that failed and returns 1
#include "client.hpp"
#include "fields.hpp"
#include "pico.hpp"
#include "server.hpp"
#include "tls.hpp"

#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

using ansekai::Client;
using ansekai::Options;
using ansekai::Result;
using json = nlohmann::json;
using test::check;
using test::Reply;
using test::Server;

namespace
{
    std::filesystem::path folder;

    bool until(Client &client, const std::function<bool()> &condition)
    {
        for (int waited = 0; waited < 8000; waited += 5)
        {
            client.poll();

            if (condition())
            {
                return true;
            }

            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }

        return false;
    }

    Result ask(Client &client, const std::string &method, json params = json::object())
    {
        std::optional<Result> answer;

        client.call(method, std::move(params), ansekai::Session::None, [&answer](const Result &result) { answer = result; });
        until(client, [&answer] { return answer.has_value(); });

        Result late;

        late.error = "no answer";
        return answer.value_or(late);
    }

    // Who answered a call, every server of these tests says its name
    std::string who(Client &client)
    {
        Result result = ask(client, "data.get", {{"key", "level"}});

        return result.error.empty() ? ansekai::text_of(ansekai::read_json(result.body), "name") : result.error;
    }

    std::string http(int port)
    {
        return "http://127.0.0.1:" + std::to_string(port);
    }

    std::string https(int port)
    {
        return "https://localhost:" + std::to_string(port);
    }

    json saved(const std::string &file)
    {
        std::ifstream in(folder / file);
        std::stringstream text;

        text << in.rdbuf();
        return ansekai::read_json(text.str());
    }

    void save(const std::string &file, const json &value)
    {
        std::ofstream(folder / file) << value.dump();
    }

    Options options(const std::string &url, const std::string &file, const std::string &ca = "")
    {
        Options made;

        made.url = url;
        made.game_key = "key";
        made.storage_path = file.empty() ? "" : (folder / file).string();
        made.timeout_ms = 4000;
        made.threads = 2;
        made.ca_pem = ca;
        return made;
    }

    // A server with a name, it says where the game lives and who it is
    Server::Talk named(const std::string &name, std::function<Reply()> home)
    {
        return test::answers([name, home = std::move(home)](const std::string &path, const std::string &) {
            return path == "/api/network/home" ? home() : Reply{200, json{{"name", name}}.dump()};
        });
    }

    Reply home_at(const std::string &url)
    {
        return {200, json{{"home", url}, {"region", ""}}.dump()};
    }

    // The home is asked for at every start, one the device knows stands in only while there is no answer
    bool homes()
    {
        Server first(named("first", [] { return Reply{500, "{}"}; }));
        Server second(named("second", [] { return Reply{500, "{}"}; }));
        std::string home = http(first.port());
        std::mutex mutex;
        std::string origin_url;

        {
            Server origin(named("origin", [&] {
                std::lock_guard lock(mutex);

                return home_at(home);
            }));

            origin_url = http(origin.port());

            {
                Client client(options(origin_url, "homes.json"));

                if (!check(who(client) == "first", "the first start goes to the home"))
                {
                    return false;
                }
            }

            if (!check(saved("homes.json")["home"] == json{{"origin", origin_url}, {"url", home}}, "the home stays on the device with the address it belongs to"))
            {
                return false;
            }

            {
                std::lock_guard lock(mutex);

                home = http(second.port());
            }

            Client client(options(origin_url, "homes.json"));

            if (!check(who(client) == "second", "a new start hears of the new home"))
            {
                return false;
            }
        }

        // The origin is gone from here on
        {
            Client client(options(origin_url, "homes.json"));

            if (!check(who(client) == "second", "a home the device knows works while the address of the game is down"))
            {
                return false;
            }
        }

        // One that gives no answer to the question, the home there is counts then
        Server other(named("other", [] { return Reply{500, "{}"}; }));

        {
            Client client(options(http(other.port()), "homes.json"));

            if (!check(who(client) == "other" && !saved("homes.json").contains("home"), "the home of another address is dropped"))
            {
                return false;
            }
        }

        // The text an older version kept doesn't say whose home it is
        save("old.json", {{"home", http(second.port())}});

        {
            Client client(options(http(other.port()), "old.json"));

            if (!check(who(client) == "other" && !saved("old.json").contains("home"), "a home of nobody is dropped"))
            {
                return false;
            }
        }

        // An empty answer, or a server from before networks: the game is where it was asked for
        for (const Reply &here : {home_at(""), Reply{404, R"({"error":"not_found"})"}})
        {
            Server itself(named("itself", [&here] { return here; }));

            save("here.json", {{"home", {{"origin", http(itself.port())}, {"url", http(second.port())}}}});

            Client client(options(http(itself.port()), "here.json"));

            if (!check(who(client) == "itself" && !saved("here.json").contains("home"), "the game lives where it was asked for"))
            {
                return false;
            }
        }

        return true;
    }

    // A server that doesn't hold the game names the one that does, and a home that went away is asked for again
    bool moves()
    {
        std::atomic<bool> moved{false};
        Server target(named("target", [] { return Reply{500, "{}"}; }));
        std::string origin_url;
        std::unique_ptr<Server> home;
        std::string first;
        Server origin(named("origin", [&] { return home_at(moved ? http(target.port()) : first); }));

        home = std::make_unique<Server>(test::answers([&](const std::string &, const std::string &) { return Reply{421, json{{"error", "wrong_home"}, {"home", http(target.port())}}.dump()}; }));
        first = http(home->port());

        {
            Client client(options(http(origin.port()), "moves.json"));

            if (!check(who(client) == "target" && saved("moves.json")["home"]["url"] == http(target.port()), "421 moves the game"))
            {
                return false;
            }
        }

        // One start later the origin still names the first home, which is gone now, and hears of the new one only after a while
        home = std::make_unique<Server>(named("gone soon", [] { return Reply{500, "{}"}; }));
        first = http(home->port());

        Client client(options(http(origin.port()), "moves.json"));

        if (!check(who(client) == "gone soon", "the address of the game has the last word"))
        {
            return false;
        }

        home.reset();
        moved = true;

        // Right after the start it was asked, the first calls to a home that went away fail
        if (!check(who(client) == "network_error", "a home that is down isn't asked for with every call"))
        {
            return false;
        }

        std::this_thread::sleep_for(std::chrono::milliseconds(10200));
        return check(who(client) == "target", "a home that went away is asked for again");
    }

    // A game given over HTTPS never goes on over plain HTTP, whoever names the address: the origin, a 421, the device, a join or a region
    bool secure()
    {
        test::Certificate certificate = test::make_certificate(true);
        std::atomic<bool> wrong_home{false};
        std::string named_home;
        std::string room_url;
        std::string probe;
        Server plain(test::answers([](const std::string &, const std::string &) { return Reply{200, R"({"name":"plain"})"}; }));
        Server origin(test::answers([&](const std::string &path, const std::string &) -> Reply {
                          if (path == "/api/network/home")
                          {
                              return home_at(named_home);
                          }

                          if (path == "/api/rooms/join")
                          {
                              return {200, json{{"ticket", "secret"}, {"url", room_url}, {"room", {{"id", "r"}, {"connection", {{"mode", "tcp"}, {"encryption", "chacha20_poly1305"}, {"keyExchange", "tls"}}}}}}.dump()};
                          }

                          if (path == "/api/rooms/regions")
                          {
                              json regions = json::array({{{"name", "near"}, {"probe", probe}}, {{"name", "broken"}, {"probe", "https://localhost/ HTTP/1.1\r\nX: "}}, {{"name", "far"}, {"probe", ""}}});

                              return {200, json{{"regions", regions}, {"default", "far"}}.dump()};
                          }

                          if (path == "/api/rooms/match")
                          {
                              return {400, R"({"error":"template_not_found"})"};
                          }

                          return wrong_home ? Reply{421, json{{"error", "wrong_home"}, {"home", named_home}}.dump()} : Reply{200, R"({"name":"origin"})"};
                      }),
                      &certificate);

        named_home = http(plain.port());
        room_url = named_home;
        probe = named_home;
        save("secure.json", {{"home", {{"origin", https(origin.port())}, {"url", named_home}}}, {"session", {{"token", "t"}, {"player", {{"id", "p"}}}}}});

        Client client(options(https(origin.port()), "secure.json", certificate.ca));

        if (!check(who(client) == "origin", "a home over plain HTTP is refused"))
        {
            return false;
        }

        wrong_home = true;

        if (!check(who(client) == "wrong_home", "a 421 to plain HTTP is refused"))
        {
            return false;
        }

        wrong_home = false;

        std::string failed;
        int events = 0;

        client.join("r", true, [&](uint64_t, ansekai::RoomEvent event, const std::string &, const std::string &error) {
            events++;
            failed = event == ansekai::RoomEvent::Failed ? error : "another event";
        });

        if (!check(until(client, [&] { return events > 0; }) && failed == "invalid_url", "a room over plain HTTP is refused, got " + failed))
        {
            return false;
        }

        // Without a region the client pings the servers of the regions first
        std::optional<Result> matched;

        client.match("duel", "", [&matched](const Result &result) { matched = result; });

        return check(until(client, [&] { return matched.has_value(); }) && matched->error == "template_not_found", "matching after the pings") &&
               check(plain.connections() == 0, "nothing went out over plain HTTP") && check(events == 1, "a failed join is heard once");
    }

    // What the check of TLS 1.3 says to a certificate for localhost, no server would give out the one of a client by itself
    bool vouched(const test::Certificate &certificate)
    {
        ansekai::tls::Config config(certificate.ca, false, 1000);
        ptls_context_t context;
        ansekai::pico::Verifier verifier;
        mbedtls_x509_crt chain;
        int (*signature)(void *, uint16_t, ptls_iovec_t, ptls_iovec_t) = nullptr;
        void *data = nullptr;

        mbedtls_x509_crt_init(&chain);
        mbedtls_x509_crt_parse(&chain, reinterpret_cast<const unsigned char *>(certificate.certificate.c_str()), certificate.certificate.size() + 1);
        ansekai::pico::configure(context, verifier, config, "localhost");

        ptls_iovec_t der = ptls_iovec_init(chain.raw.p, chain.raw.len);
        bool taken = context.verify_certificate->cb(context.verify_certificate, nullptr, "localhost", &signature, &data, &der, 1) == 0;

        // Called with nothing it only lets the chain go
        if (taken)
        {
            signature(data, 0, ptls_iovec_init(nullptr, 0), ptls_iovec_init(nullptr, 0));
        }

        mbedtls_x509_crt_free(&chain);
        return taken;
    }

    // The certificate of a client is none of a server, and a server that took the hybrid once isn't taken without it
    bool certificates()
    {
        test::Certificate right = test::make_certificate(true);
        test::Certificate wrong = test::make_certificate(false);
        auto hello = [] { return home_at(""); };
        Server server(named("server", hello), &right);
        Server old(named("old", hello), &right, true);

        if (!check(vouched(right) && !vouched(wrong), "a certificate made for a server, not for a client"))
        {
            return false;
        }

        {
            Client client(options(https(server.port()), "", right.ca));

            if (!check(who(client) == "server", "the certificate of a server"))
            {
                return false;
            }
        }

        {
            Client client(options(https(server.port()), "", wrong.ca));

            if (!check(who(client) == "certificate_error", "a certificate of another root"))
            {
                return false;
            }
        }

        {
            Client client(options(https(old.port()), "tls.json", right.ca));

            if (!check(who(client) == "old" && !saved("tls.json").contains("hybrid"), "a server of TLS 1.2 is taken when nothing better was seen there"))
            {
                return false;
            }
        }

        // The device knows both servers for the hybrid, neither offers it now
        save("tls.json", {{"hybrid", {"localhost:" + std::to_string(old.port()), "localhost:" + std::to_string(server.port())}}});

        Client again(options(https(old.port()), "tls.json", right.ca));
        Client newer(options(https(server.port()), "tls.json", right.ca));

        return check(who(again) == "tls_error", "a server known for the hybrid isn't taken with TLS 1.2") && check(who(newer) == "tls_error", "a server known for the hybrid isn't taken without it");
    }

    // Answers of the wrong shape end their call with an error, the client goes on
    bool shapes()
    {
        std::mutex mutex;
        std::string next;
        Server server(test::answers([&](const std::string &path, const std::string &) {
            std::lock_guard lock(mutex);

            return path == "/api/network/home" ? home_at("") : Reply{200, next};
        }));
        json session = {{"session", {{"token", "t"}, {"player", {{"id", "p"}}}}}};

        save("shapes.json", session);

        Client client(options(http(server.port()), "shapes.json"));

        for (const char *body : {"[]", "5", "null", "\"text\"", "{", "{\"file\":7}", "{\"file\":{\"size\":\"big\",\"etag\":4}}", "{\"room\":5,\"ticket\":[],\"url\":3}", "{\"regions\":{\"a\":1}}",
                                 "{\"regions\":[1,\"b\",{\"name\":4,\"probe\":[]}]}", "{\"room\":{\"id\":5,\"connection\":7}}"})
        {
            {
                std::lock_guard lock(mutex);

                next = body;
            }

            int left = 4;
            auto done = [&left](const Result &) { left--; };

            client.download("id", 0, 0, (folder / "file").string(), done);
            client.download("id", 0, 0, "", done);
            client.content("en", done);
            client.join("r", true, [&left](uint64_t, ansekai::RoomEvent, const std::string &, const std::string &) { left--; });

            if (!check(until(client, [&left] { return left == 0; }), std::string("calls end after ") + body))
            {
                return false;
            }
        }

        std::string deep = "{\"entry\":" + std::string(50000, '[') + std::string(50000, ']') + "}";

        {
            std::lock_guard lock(mutex);

            next = deep;
        }

        if (!check(ask(client, "data.get").body == "null", "an answer that nests too deep is none"))
        {
            return false;
        }

        // What the game itself gives wrong comes back as an error too
        Result text = ask(client, "data.set", {{"key", "a\xff"}});

        {
            std::lock_guard lock(mutex);

            next = R"({"name":"still here"})";
        }

        return check(text.error == "invalid_json", "a text that isn't UTF-8, got " + text.error) && check(who(client) == "still here", "the client goes on");
    }
} // namespace

int main()
{
    folder = std::filesystem::temp_directory_path() / ("ansekai-client-" + std::to_string(getpid()));
    std::filesystem::create_directories(folder);

    bool ok = homes() && secure() && certificates() && shapes() && moves();

    std::filesystem::remove_all(folder);
    std::puts(ok ? "ok" : "failed");

    return ok ? 0 : 1;
}
