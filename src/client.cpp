#include "client.hpp"

#include "fields.hpp"
#include "kem.hpp"
#include "wire.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <random>
#include <set>
#include <utility>

#ifndef _WIN32
#include <fcntl.h>
#include <unistd.h>
#endif

/**
 * Usings
 */
using ansekai::Client;
using ansekai::Result;
using json = nlohmann::json;

/**
 * Constants
 */
constexpr int kMaxThreads = 16;

constexpr std::chrono::seconds kLinkRetry(60); // A TCP or UDP that failed is tried again after this, the road standing in works meanwhile
constexpr int kBusyTries = 3; // A full server is asked again this many times before its busy reaches the game
constexpr int kKnownHomeWaitMs = 3000; // How long a start waits for the address the game was given when the device knows a home
constexpr std::chrono::seconds kHomeRest(10); // A home that is down doesn't send every call to ask for it
constexpr std::size_t kMaxRegions = 32;       // Regions whose servers are pinged, a game has a few
constexpr int kPingWaitMs = 3000;             // A server that needs longer is no close one
constexpr std::chrono::seconds kRested(40);   // A road quiet for longer is asked for a sign of life before a call that can't go twice
constexpr int kAnswerMs = 3000;               // How long that sign may take
constexpr int kLastCallMs = 3000;             // A call on its way when the client ends has this long, the thread that destroys it is the one the game draws on
constexpr std::chrono::milliseconds kLook(50); // How often a wait looks whether it should stop

namespace
{
    struct Route
    {
        const char *verb;
        const char *path;
    };

    // Every method a module answers over HTTP, the same table as the Web SDK
    const std::map<std::string, Route> kRoutes = {
        {"auth.register", {"POST", "/api/players/register"}},
        {"auth.login", {"POST", "/api/players/login"}},
        {"auth.guest", {"POST", "/api/players/guest"}},
        {"auth.google", {"POST", "/api/players/google"}},
        {"auth.upgrade", {"POST", "/api/players/upgrade"}},
        {"auth.logout", {"POST", "/api/players/logout"}},
        {"auth.me", {"GET", "/api/players/me"}},
        {"data.get", {"POST", "/api/data/get"}},
        {"data.list", {"POST", "/api/data/list"}},
        {"data.set", {"POST", "/api/data/set"}},
        {"data.delete", {"POST", "/api/data/delete"}},
        {"data.increment", {"POST", "/api/data/increment"}},
        {"realtime.get", {"POST", "/api/realtime/get"}},
        {"realtime.list", {"POST", "/api/realtime/list"}},
        {"realtime.set", {"POST", "/api/realtime/set"}},
        {"realtime.delete", {"POST", "/api/realtime/delete"}},
        {"realtime.sync", {"POST", "/api/realtime/sync"}},
        {"plugins.call", {"POST", "/api/plugins/call"}},
        {"storage.info", {"POST", "/api/storage/info"}},
        {"storage.list", {"POST", "/api/storage/list"}},
        {"storage.url", {"POST", "/api/storage/url"}},
        {"storage.update", {"POST", "/api/storage/update"}},
        {"storage.delete", {"POST", "/api/storage/delete"}},
        {"cache.get", {"POST", "/api/cache/get"}},
        {"cache.set", {"POST", "/api/cache/set"}},
        {"cache.delete", {"POST", "/api/cache/delete"}},
        {"cache.increment", {"POST", "/api/cache/increment"}},
        {"rooms.current", {"POST", "/api/rooms/current"}},
        {"rooms.match", {"POST", "/api/rooms/match"}},
        {"rooms.cancel", {"POST", "/api/rooms/cancel"}},
        {"rooms.create", {"POST", "/api/rooms/create"}},
        {"rooms.list", {"POST", "/api/rooms/list"}},
        {"rooms.regions", {"POST", "/api/rooms/regions"}},
        {"rooms.join", {"POST", "/api/rooms/join"}},
    };

    // Calls that change nothing, or nothing more the second time: one whose answer got lost goes again
    // The server may have run any other one already, the game hears "connection_lost" and decides
    const std::set<std::string> kTwice = {"auth.me",       "data.get",      "data.list",     "realtime.get", "realtime.list",  "realtime.sync", "realtime.subscribe", "realtime.unsubscribe",
                                          "realtime.ping", "storage.info",  "storage.list",  "storage.url",  "cache.get",      "rooms.current", "rooms.list",         "rooms.regions",
                                          "rooms.join",    "rooms.cancel"};

    constexpr int kMatchPollMs = 1000;
    constexpr std::chrono::seconds kAssignedEvery(2); // How often a listener of assigned rooms asks
    constexpr int kPingRounds = 3;

    // Methods only a connection that stays open carries
    const std::set<std::string> kLiveOnly = {"realtime.subscribe", "realtime.unsubscribe", "realtime.ping"};

    // The browser modes the server named with commas, only the two it knows and each once
    std::vector<std::string> browser_modes(const std::string &text)
    {
        std::vector<std::string> modes;
        std::size_t start = 0;

        while (start <= text.size())
        {
            std::size_t end = std::min(text.find(',', start), text.size());
            std::string mode = text.substr(start, end - start);

            if ((mode == "webtransport" || mode == "websocket") && std::ranges::find(modes, mode) == modes.end())
            {
                modes.push_back(mode);
            }

            start = end + 1;
        }

        return modes;
    }

    Result failed(const std::string &error)
    {
        Result result;

        result.error = error;
        return result;
    }

    // Work of a call: what goes wrong inside ends the call with an error, never the thread it runs on
    template <typename Work>
    Result guarded(Work work)
    {
        try
        {
            return work();
        }
        catch (const ansekai::wire::Broken &)
        {
            return failed("invalid_json"); // A message of the game nests too deep
        }
        catch (const json::type_error &problem)
        {
            return failed(problem.id == 316 ? "invalid_json" : "server_error"); // 316 is a text of the game that isn't UTF-8
        }
        catch (const std::exception &)
        {
            return failed("server_error");
        }
    }

    // What a reply inside a road says like HTTP would: its status, its body and the error in it
    void read_reply(const json &reply, Result &result)
    {
        const json &body = ansekai::field_of(reply, "body");

        result.status = static_cast<int>(ansekai::whole_of(reply, "status"));
        result.body = body.is_null() ? "null" : ansekai::write_json(body);

        if (result.status >= 400)
        {
            result.error = ansekai::text_of(body, "error");
            result.error = result.error.empty() ? "server_error" : result.error;
            result.retry_after = static_cast<int>(ansekai::whole_of(body, "retryAfter"));
        }
    }

    // A file next to the one a download makes. A link that waits under its name is never followed
    std::FILE *open_beside(const std::string &path, bool append)
    {
#ifdef _WIN32
        return std::fopen(path.c_str(), append ? "ab" : "wb");
#else
        int descriptor = ::open(path.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC | O_NOFOLLOW | (append ? O_APPEND : O_TRUNC), 0666);
        std::FILE *file = descriptor < 0 ? nullptr : ::fdopen(descriptor, append ? "ab" : "wb");

        if (descriptor >= 0 && !file)
        {
            ::close(descriptor);
        }

        return file;
#endif
    }

    std::string encode(const std::string &text)
    {
        static const char *hex = "0123456789ABCDEF";
        std::string out;

        for (unsigned char letter : text)
        {
            if (std::isalnum(letter) || letter == '-' || letter == '_' || letter == '.' || letter == '~')
            {
                out += static_cast<char>(letter);
            }
            else
            {
                out += '%';
                out += hex[letter >> 4];
                out += hex[letter & 0x0F];
            }
        }

        return out;
    }

    std::string hex_of(const std::string &bytes)
    {
        static const char *digits = "0123456789abcdef";
        std::string out;

        for (unsigned char byte : bytes)
        {
            out += digits[byte >> 4];
            out += digits[byte & 0x0F];
        }

        return out;
    }

    // Empty when it isn't hex
    std::string bytes_of_hex(const std::string &hex)
    {
        std::string out;

        if (hex.size() % 2 != 0 || !std::ranges::all_of(hex, [](unsigned char letter) { return std::isxdigit(letter) != 0; }))
        {
            return out;
        }

        for (std::size_t at = 0; at < hex.size(); at += 2)
        {
            auto digit = [](char letter) { return letter <= '9' ? letter - '0' : (letter | 0x20) - 'a' + 10; };

            out += static_cast<char>(digit(hex[at]) * 16 + digit(hex[at + 1]));
        }

        return out;
    }

    std::string module_of(const std::string &method)
    {
        return method.substr(0, method.find('.'));
    }
} // namespace

/**
 * The name and the version this client tells the server
 */
std::string Client::sdk_name() const
{
    return options_.sdk + "/" + ANSEKAI_SDK_VERSION;
}

/**
 * Constructor
 */
Client::Client(Options options)
    : options_(std::move(options)), storage_(options_.storage_path), tls_(options_.ca_pem, options_.insecure_tls, std::max(options_.timeout_ms, 1))
{
    auto origin = http::Url::parse(options_.url);

    if (!origin)
    {
        problem_ = "invalid_url";
        return;
    }

    if (options_.game_key.empty())
    {
        problem_ = "invalid_key";
        return;
    }

    if (!tls_.error().empty())
    {
        problem_ = tls_.error();
        return;
    }

    origin_ = *origin;
    home_ = origin_;

    // The home of an earlier run stands in until the origin answered, one that belongs to another address is dropped
    json saved = storage_.get("home");
    auto home = text_of(saved, "origin") == origin_.text() ? address_of(text_of(saved, "url")) : std::nullopt;

    if (home)
    {
        home_ = *home;
    }
    else if (!saved.is_null())
    {
        storage_.set("home", nullptr);
    }

    // The servers that took the hybrid key exchange, none of them is taken without it in this run either
    std::set<std::string> hybrid;

    for (const auto &server : storage_.get("hybrid"))
    {
        if (server.is_string())
        {
            hybrid.insert(server.get<std::string>());
        }
    }

    tls_.remember_hybrid(std::move(hybrid), [this](const std::set<std::string> &servers) { storage_.set("hybrid", servers); });

    auto session = storage_.get("session");

    if (session.is_object() && !text_of(session, "token").empty())
    {
        session_ = session;
    }

    realtime_ = std::make_unique<Realtime>(*this);

    int threads = std::clamp(options_.threads, 1, kMaxThreads);

    for (int index = 0; index < threads; index++)
    {
        threads_.emplace_back([this] { work(); });
    }
}

/**
 * Destructor
 */
Client::~Client()
{
    close();

    {
        std::lock_guard lock(jobs_mutex_);

        stopping_ = true;
        jobs_.clear();
    }

    // Waits in line, files and rooms end now, then the sockets close, so nothing waits for its timeout
    // A call over HTTP that is on its way may be the last save, it has a moment to end
    stop_.within(0);
    calls_stop_.within(std::min(timeout_ms(), kLastCallMs));
    match_round_++;

    {
        std::lock_guard lock(transfers_mutex_);

        for (auto &[id, transfer] : transfers_)
        {
            transfer->stop.within(0);
        }
    }

    std::vector<std::shared_ptr<Room>> rooms;

    {
        std::lock_guard lock(rooms_mutex_);

        for (auto &[handle, room] : rooms_)
        {
            rooms.push_back(std::move(room));
        }

        for (const auto &leaving : leaving_)
        {
            if (auto room = leaving.lock())
            {
                rooms.push_back(std::move(room));
            }
        }

        rooms_.clear();
    }

    for (auto &room : rooms)
    {
        room->end();
    }

    rooms.clear();
    close_roads();

    if (realtime_)
    {
        realtime_->stop();
    }

    wake_.notify_all();

    for (auto &thread : threads_)
    {
        thread.join();
    }

    // One may have opened meanwhile, its thread must not find a client that is half gone
    close_roads();
}

void Client::close()
{
    closed_ = true;
}

// Every road stops first and is waited for then, so all of them together take as long as one
void Client::close_roads()
{
    std::vector<std::shared_ptr<Road>> roads;

    {
        std::lock_guard lock(lanes_mutex_);

        for (auto &[key, lane] : lanes_)
        {
            roads.push_back(std::move(lane.road));
        }

        for (const auto &retired : retired_)
        {
            roads.push_back(retired.lock());
        }

        roads.push_back(std::move(file_session_));
        retired_.clear();
    }

    std::erase(roads, nullptr);

    for (auto &road : roads)
    {
        road->shutdown();
    }

    for (auto &road : roads)
    {
        road->close();
    }
}

/**
 * Start a call
 */
uint64_t Client::call(const std::string &method, json params, Session session, Done done)
{
    if (!problem_.empty())
    {
        return 0;
    }

    Job job{0, method, std::move(params), session, "", std::move(done), nullptr, 0};
    bool signed_out = false;

    {
        std::lock_guard lock(state_);

        job.token = session_.is_object() ? text_of(session_, "token") : "";
        job.turn = session == Session::Start || session == Session::End ? ++next_turn_ : 0;

        // Signing out leaves the device at once, even when the server can't hear it
        if (session == Session::End)
        {
            session_turn_ = job.turn;
            signed_out = session_.is_object();
            session_ = nullptr;
            storage_.set("session", nullptr);
        }
    }

    if (signed_out)
    {
        realtime_->signed_in_changed();
        session_changed(SessionChange::SignedOut);
    }

    {
        std::lock_guard lock(jobs_mutex_);

        if (stopping_)
        {
            return 0;
        }

        job.id = next_id_++;
        active_.insert(job.id);
    }

    // Nobody to ask about or nobody to sign out: the answer is already known
    if ((session == Session::Me || session == Session::End) && job.token.empty())
    {
        Result result;

        result.body = session == Session::Me ? R"({"player":null})" : "null";
        finish(job, std::move(result));
        return job.id;
    }

    uint64_t id = job.id;

    {
        std::lock_guard lock(jobs_mutex_);

        jobs_.push_back(std::move(job));
    }

    wake_.notify_one();
    return id;
}

/**
 * Run the callbacks of the calls that ended and of the changes that came
 */
int Client::poll()
{
    if (closed_)
    {
        return 0;
    }

    // Code may send this player to a room any time, a question goes out every few seconds while someone listens
    {
        std::lock_guard lock(assigned_mutex_);
        auto now = std::chrono::steady_clock::now();

        std::string player = token();

        if (assigned_ && !assigned_asking_ && now >= assigned_next_ && !player.empty())
        {
            assigned_asking_ = true;
            assigned_next_ = now + kAssignedEvery;

            uint64_t asked = start([this](http::Pool &pool) { return rooms_call(pool, "current", json::object()); },
                                   [this, player](const Result &result) {
                                       std::function<void(const std::string &)> listener;
                                       std::string room;
                                       bool same = token() == player; // A room of someone who signed out meanwhile is no room of the player here now

                                       {
                                           std::lock_guard lock(assigned_mutex_);
                                           json answer = read_json(result.body);

                                           assigned_asking_ = false;

                                           if (same && result.error.empty() && answer.is_object() && answer.contains("room") && answer["room"].is_object() &&
                                               text_of(answer["room"], "id") != assigned_room_)
                                           {
                                               assigned_room_ = text_of(answer["room"], "id");
                                               room = answer["room"].dump();
                                               listener = assigned_;
                                           }
                                       }

                                       if (listener)
                                       {
                                           listener(room);
                                       }
                                   });

            assigned_asking_ = asked != 0;
        }
    }

    std::size_t waiting;
    int ran = 0;

    {
        std::lock_guard lock(finished_mutex_);

        waiting = finished_.size();
    }

    // One at a time: a callback may close the client, and one that throws takes no other with it
    for (; waiting > 0 && !closed_; waiting--)
    {
        std::function<void()> callback;

        {
            std::lock_guard lock(finished_mutex_);

            // A callback that polled itself took them already
            if (finished_.empty())
            {
                break;
            }

            callback = std::move(finished_.front());
            finished_.pop_front();
        }

        ran++;
        callback();
    }

    return ran;
}

std::string Client::player()
{
    std::lock_guard lock(state_);

    return session_.is_object() && session_.contains("player") ? session_["player"].dump() : "";
}

std::string Client::protocol_of(const std::string &module)
{
    std::lock_guard lock(lanes_mutex_);
    auto lane = lanes_.find(module);

    return lane != lanes_.end() && lane->second.road && lane->second.road->alive() ? lane->second.road->protocol() : "http";
}

ansekai::Realtime &Client::realtime()
{
    return *realtime_;
}

const std::string &Client::problem() const
{
    return problem_;
}

std::string Client::token()
{
    std::lock_guard lock(state_);

    return session_.is_object() ? text_of(session_, "token") : "";
}

void Client::later(std::function<void()> callback)
{
    std::lock_guard lock(finished_mutex_);

    finished_.push_back(std::move(callback));
}

const ansekai::tls::Config &Client::tls() const
{
    return tls_;
}

const ansekai::net::Stop *Client::stop() const
{
    return &stop_;
}

int Client::timeout_ms() const
{
    return std::max(options_.timeout_ms, 1);
}

// The realtime module keeps a road open while it hears: the one it asks for, or a WebSocket when that is HTTP
Result Client::live_call(http::Pool &pool, const std::string &method, const json &params)
{
    std::shared_ptr<Road> road;
    std::string wanted;
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms());

    while (!stop_.passed())
    {
        road = road_of("realtime");

        {
            std::lock_guard lock(lanes_mutex_);
            auto &lane = lanes_["realtime"];

            lane.held = true;
            wanted = lane.wanted == "tcp" || lane.wanted == "udp" || lane.wanted == "webtransport" ? lane.wanted : "websocket";

            // Another thread moves the road right now, it is soon there
            if (road || !lane.opening || std::chrono::steady_clock::now() > deadline)
            {
                break;
            }
        }

        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    if (!road && !(road = open_lane(pool, "realtime", wanted)))
    {
        return failed("network_error");
    }

    return over_road(*road, method, params, token());
}

void Client::release_live()
{
    std::shared_ptr<Road> closing;

    {
        std::lock_guard lock(lanes_mutex_);
        auto &lane = lanes_["realtime"];

        lane.held = false;

        // Nothing is heard anymore, a module that asks for HTTP has no road open
        if (lane.wanted == "http")
        {
            closing = std::move(lane.road);
        }
    }

    retire(std::move(closing));
}

// One thread of the client: it takes calls until the client stops, its connections stay open between them
void Client::work()
{
    http::Pool pool(tls_, timeout_ms(), &calls_stop_);

    while (true)
    {
        Job job;

        {
            std::unique_lock lock(jobs_mutex_);

            wake_.wait(lock, [this] { return stopping_ || !jobs_.empty(); });

            if (stopping_)
            {
                return;
            }

            job = std::move(jobs_.front());
            jobs_.pop_front();
        }

        std::string move;
        Result result = guarded([&] { return job.task ? job.task(pool) : run(pool, job, move); });

        heard_files(result);

        after(job, result);
        finish(job, std::move(result));

        // The server asked for another road, the next calls take it once it is open
        if (!move.empty())
        {
            std::string wanted;

            {
                std::lock_guard lock(lanes_mutex_);

                wanted = lanes_[move].wanted;
            }

            guarded([&] {
                open_lane(pool, move, wanted);
                return Result{};
            });
        }
    }
}

Result Client::run(http::Pool &pool, const Job &job, std::string &move)
{
    std::string key = lane_key(job.method, job.params);

    locate(pool);

    Result result = send(pool, key, job.method, job.params, job.token);

    // A function of a plugin with its own settings keeps to the road the server named for it
    if (job.method == "plugins.call" && result.status != 0 && job.params.is_object())
    {
        std::string name = text_of(job.params, "name");
        std::lock_guard lock(lanes_mutex_);

        if (result.lane.empty())
        {
            plugin_lanes_.erase(name);
        }
        else
        {
            plugin_lanes_[name] = result.lane;
        }
    }

    // Rooms speak HTTP and the sockets of their rooms, they never move
    if (result.status != 0 && module_of(job.method) != "rooms")
    {
        follow(result.lane.empty() ? module_of(job.method) : result.lane, result.protocol, result.browser, move);
    }

    return result;
}

// A call takes the open road of its module when there is one, HTTP otherwise
Result Client::send(http::Pool &pool, const std::string &key, const std::string &method, const json &params, const std::string &token, bool again)
{
    bool twice = kTwice.contains(method);
    auto road = road_of(key);

    // UDP carries one packet, a call that doesn't fit goes over HTTP this once
    if (road && !road->fits(method.size() + params.dump().size() + token.size() + 64))
    {
        road = nullptr;
    }

    // A road may be gone without a word, like after a sleep of the device: a call that can't go twice isn't given to one that was quiet for long and doesn't answer
    if (road && !twice && road->quiet() > kRested && !road->answers(std::min(timeout_ms(), kAnswerMs)))
    {
        drop(key, road);
        road = nullptr;
    }

    Result result = road ? over_road(*road, method, params, token) : over_http(pool, method, params, token);

    // The road broke under the call, over HTTP it goes once more: when it never left whole, or when it changes nothing
    if (road && result.status == 0 && !again && (!road->alive() || road->stale()) && (result.error == "network_error" || twice))
    {
        return send(pool, key, method, params, token, true);
    }

    // Nothing was changed, so nothing is unsure
    if (twice && result.error == "connection_lost")
    {
        result.error = "network_error";
    }

    // A module that only takes its own connection refused this one, the same call goes once more on the right one
    // A road that stands in for TCP or UDP counts when the module named it, the server lets it in too
    if (result.error == "wrong_connection" && !again &&
        (result.protocol == "websocket" || result.protocol == "webtransport" || result.protocol == "tcp" || result.protocol == "udp"))
    {
        std::string target = result.lane.empty() ? key : result.lane;

        if (!result.browser.empty())
        {
            std::lock_guard lock(lanes_mutex_);

            lanes_[target].browser = result.browser;
        }

        auto opened = open_lane(pool, target, result.protocol);

        if (opened && (opened->protocol() == result.protocol || std::ranges::find(result.browser, opened->protocol()) != result.browser.end()))
        {
            return send(pool, target, method, params, token, true);
        }
    }

    return result;
}

Result Client::over_http(http::Pool &pool, const std::string &method, const json &params, const std::string &token)
{
    auto route = kRoutes.find(method);

    if (route == kRoutes.end())
    {
        return failed(kLiveOnly.contains(method) ? "live_connection_needed" : "unknown_method");
    }

    http::Request request{route->second.verb, route->second.path, {}, ""};

    request.twice = kTwice.contains(method);

    if (request.method == "POST")
    {
        request.headers.emplace_back("Content-Type", "application/json");
        request.body = (params.is_object() ? params : json::object()).dump();
    }

    return exchange(pool, std::move(request), token);
}

// Every request with the key and the token of the player goes through here, it follows the game to the server that holds it
// A body for a sink stays out of the result
Result Client::exchange(http::Pool &pool, http::Request request, const std::string &token, bool again, int busy)
{
    http::Url url;

    {
        std::lock_guard lock(state_);

        url = home_;
    }

    http::Request sent = request;

    sent.headers.emplace_back("X-Ansekai-Key", options_.game_key);
    sent.headers.emplace_back("X-Ansekai-SDK", sdk_name());

    if (!token.empty())
    {
        sent.headers.emplace_back("Authorization", "Bearer " + token);
    }

    std::string error;
    auto response = pool.send(url, sent, error);

    if (!response)
    {
        // A server may have run what left whole
        bool ran = pool.left() && !request.twice && request.method != "GET";

        // A home that doesn't answer may be a stale note, the address the game was given knows the one there is now
        if (!again && !ran && error != "aborted" && error != "read_failed" && error != "write_failed" && error != "invalid_request" && home_moved(pool, url))
        {
            return retry(request, error) ? exchange(pool, std::move(request), token, true, busy) : failed(error);
        }

        return failed(ran && error == "network_error" ? "connection_lost" : error);
    }

    Result result;
    json answer = read_json(response->body);
    auto protocol = response->header("x-ansekai-protocol");

    result.status = response->status;
    result.lane = response->header("x-ansekai-lane");
    result.files = response->header("x-ansekai-files");
    result.browser = browser_modes(response->header("x-ansekai-browser"));
    result.etag = response->header("etag");

    if (result.etag.starts_with("W/"))
    {
        result.etag.erase(0, 2);
    }

    std::erase(result.etag, '"');

    if (protocol == "http" || protocol == "websocket" || protocol == "webtransport" || protocol == "tcp" || protocol == "udp")
    {
        result.protocol = protocol;
    }

    // The game lives on another server, the call goes there once
    if (response->status == 421 && !again && told_home(url, text_of(answer, "home")))
    {
        return retry(request, error) ? exchange(pool, std::move(request), token, true, busy) : failed(error);
    }

    // A full server didn't run the call, it goes again after the wait it named
    // The wait is spread so a crowd that was turned away together, like at a launch, doesn't come back together
    if (response->status == 503 && text_of(answer, "error") == "busy" && busy < kBusyTries)
    {
        double seconds = std::atof(response->header("retry-after").c_str());
        thread_local std::mt19937 random{std::random_device{}()};
        std::uniform_real_distribution<double> spread(0.5, 1.5);

        rest((seconds > 0 ? seconds : 1) * spread(random), request.stop);
        return retry(request, error) ? exchange(pool, std::move(request), token, again, busy + 1) : failed(error);
    }

    if (response->status >= 400)
    {
        result.error = text_of(answer, "error");
        result.error = result.error.empty() ? "server_error" : result.error;
        result.retry_after = static_cast<int>(whole_of(answer, "retryAfter"));
    }

    result.body = answer.is_discarded() || response->body.empty() ? "null" : response->body;
    return result;
}

// A body read from a file starts again from its first byte, a sink drops what it took
bool Client::retry(const http::Request &request, std::string &error)
{
    if ((request.source && !request.source->rewind()) || (request.reset && !request.reset()))
    {
        error = request.source ? "read_failed" : "write_failed";
        return false;
    }

    return true;
}

// A wait between two tries, it ends early with the client or with what waits
void Client::rest(double seconds, const net::Stop *stop)
{
    auto until = std::chrono::steady_clock::now() + std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double>(seconds));

    while (std::chrono::steady_clock::now() < until && !stopping_ && !(stop && stop->passed()))
    {
        std::this_thread::sleep_for(kLook);
    }
}

// The reply on a road is the same answer as over HTTP, with the wishes of the module inside it
Result Client::over_road(Road &road, const std::string &method, const json &params, const std::string &token)
{
    std::string error;
    auto reply = road.call(method, params, token, error);

    if (!reply)
    {
        return failed(error);
    }

    Result result;

    read_reply(*reply, result);
    result.protocol = text_of(*reply, "protocol");
    result.lane = text_of(*reply, "lane");
    result.files = text_of(*reply, "files");

    if (field_of(*reply, "browser").is_array())
    {
        std::string list;

        for (const auto &mode : (*reply)["browser"])
        {
            list += (mode.is_string() ? mode.get<std::string>() : "") + ",";
        }

        result.browser = browser_modes(list);
    }

    return result;
}

std::shared_ptr<ansekai::Road> Client::road_of(const std::string &key)
{
    std::shared_ptr<Road> dead;
    std::shared_ptr<Road> road;

    {
        std::lock_guard lock(lanes_mutex_);
        auto lane = lanes_.find(key);

        if (lane == lanes_.end() || !lane->second.road)
        {
            return nullptr;
        }

        // A road that broke, that kept silent under a call or that the server forgot is let go here and never on its own thread
        if (!lane->second.road->alive() || lane->second.road->stale())
        {
            dead = std::move(lane->second.road);
        }
        else
        {
            road = lane->second.road;
        }
    }

    if (dead)
    {
        retire(std::move(dead));

        if (key == "realtime")
        {
            realtime_->lost();
        }
    }

    return road;
}

// Let a road go that a call found gone, unless another one took its place already
void Client::drop(const std::string &key, const std::shared_ptr<Road> &road)
{
    std::shared_ptr<Road> gone;

    {
        std::lock_guard lock(lanes_mutex_);
        auto &lane = lanes_[key];

        if (lane.road == road)
        {
            gone = std::move(lane.road);
        }
    }

    if (gone)
    {
        retire(std::move(gone));

        if (key == "realtime")
        {
            realtime_->lost();
        }
    }
}

// No new call takes this road, the ones on it still get their answers: whoever holds it last closes it, at once when nobody does
void Client::retire(std::shared_ptr<Road> road)
{
    if (road)
    {
        std::lock_guard lock(lanes_mutex_);

        std::erase_if(retired_, [](const auto &retired) { return retired.expired(); });
        retired_.push_back(road);
    }
}

// The road of the realtime module ended by itself, one that another took over from says nothing about the one in use
void Client::road_lost(const Road *road)
{
    {
        std::lock_guard lock(lanes_mutex_);
        auto &lane = lanes_["realtime"];

        if (lane.road && lane.road.get() != road && lane.road->alive())
        {
            return;
        }
    }

    realtime_->lost();
}

// A key over TLS for a TCP or UDP link, then the link itself to the same host
// With ML-KEM the public key of a fresh pair goes along, a server that wants one the client didn't know about says which, once
std::shared_ptr<ansekai::link::Link> Client::open_link(http::Pool &pool, const http::Url &url, const std::string &path, json body, bool udp, std::string &exchange, std::string &error)
{
    std::optional<kem::Pair> pair;
    json answer;

    for (int attempt = 0; attempt < 2; attempt++)
    {
        if (exchange.starts_with("ml_kem") && !(pair = kem::generate(exchange)))
        {
            error = "unsupported_key_exchange";
            return nullptr;
        }

        if (pair)
        {
            body["publicKey"] = hex_of(pair->public_key);
        }

        http::Request request{"POST", path, {{"X-Ansekai-Key", options_.game_key}, {"X-Ansekai-SDK", sdk_name()}, {"Content-Type", "application/json"}}, body.dump()};

        request.twice = true; // A session nobody uses is forgotten

        auto response = pool.send(url, request, error);

        answer = response ? read_json(response->body) : json();

        if (response && response->status < 400)
        {
            break;
        }

        error = !text_of(answer, "error").empty() ? text_of(answer, "error") : error.empty() ? "server_error" : error;

        std::string wanted = text_of(answer, "keyExchange");

        // The module wants a key exchange this client didn't send, the answer named it
        if (error != "invalid_public_key" || attempt > 0 || pair || !kem::supported(wanted) || wanted == "tls")
        {
            return nullptr;
        }

        exchange = wanted;
    }

    // The secret the server hid for this pair joins the key of TLS, the link is sealed with what comes out
    if (answer.is_object() && answer.contains("ciphertext"))
    {
        auto secret = pair ? kem::decapsulate(*pair, bytes_of_hex(text_of(answer, "ciphertext"))) : std::nullopt;
        auto derived = secret ? kem::derive(*secret, bytes_of_hex(text_of(answer, "key"))) : std::nullopt;

        if (!derived)
        {
            error = "key_exchange_failed";
            return nullptr;
        }

        answer["key"] = hex_of(*derived);
    }

    auto session = link::session_of(answer, error);

    if (!session)
    {
        return nullptr;
    }

    auto link = std::make_shared<link::Link>(udp, std::move(*session), timeout_ms(), &stop_);

    return link->open(url.host, error) ? link : nullptr;
}

// Where a server takes WebTransport, asked once for each server
int Client::webtransport_port(http::Pool &pool, const http::Url &url)
{
    {
        std::lock_guard lock(lanes_mutex_);

        if (auto known = webtransport_ports_.find(url.text()); known != webtransport_ports_.end())
        {
            return known->second;
        }
    }

    std::string error;
    auto response = pool.send(url, http::Request{"GET", "/api/link/webtransport", {{"X-Ansekai-Key", options_.game_key}, {"X-Ansekai-SDK", sdk_name()}}, ""}, error);

    if (!response)
    {
        return 0;
    }

    int port = port_of(field_of(read_json(response->body), "webtransport"), "port");
    std::lock_guard lock(lanes_mutex_);

    webtransport_ports_[url.text()] = port;
    return port;
}

// A session over QUIC, a network that lets none through moves this client to the WebSocket for good like a browser without WebTransport
std::shared_ptr<ansekai::wt::Transport> Client::open_webtransport(const http::Url &url, int port, const std::string &target)
{
    auto transport = std::make_shared<wt::Transport>(tls_, timeout_ms(), &stop_);
    std::string error;

    if (transport->open(url.host, port, target, error))
    {
        return transport;
    }

    if (error == "timeout" || error == "network_error")
    {
        webtransport_blocked_ = true;
    }

    return nullptr;
}

// Open the road a module asks for at the home of the game: TCP or UDP with a key over TLS, a WebSocket otherwise or when those fail
std::shared_ptr<ansekai::Road> Client::open_lane(http::Pool &pool, const std::string &key, const std::string &protocol)
{
    {
        std::lock_guard lock(lanes_mutex_);
        auto &lane = lanes_[key];

        if (lane.opening || stopping_)
        {
            return nullptr;
        }

        if (lane.road && lane.road->alive() && lane.road->protocol() == protocol)
        {
            return lane.road;
        }

        lane.opening = true;
    }

    // However it ends, another call may open the lane after it
    std::shared_ptr<void> opened(nullptr, [this, &key](void *) {
        std::lock_guard lock(lanes_mutex_);

        lanes_[key].opening = false;
    });

    locate(pool);

    http::Url url;

    {
        std::lock_guard lock(state_);

        url = home_;
    }

    bool live = key == "realtime";
    std::shared_ptr<Road> road;
    std::string error;

    if (protocol == "tcp" || protocol == "udp")
    {
        std::string exchange;

        {
            std::lock_guard lock(lanes_mutex_);

            exchange = lanes_[key].exchange;
        }

        auto link = open_link(pool, url, "/api/link/session", {{"module", key}}, protocol == "udp", exchange, error);

        {
            std::lock_guard lock(lanes_mutex_);

            lanes_[key].exchange = exchange;

            if (!link)
            {
                lanes_[key].link_failed = std::chrono::steady_clock::now();
            }
        }

        if (link)
        {
            link->listen(
                [this, live](const std::string &body) {
                    if (live && !body.empty() && static_cast<unsigned char>(body[0]) < 0x80)
                    {
                        realtime_->push(body);
                    }
                },
                [this, live, self = link.get()] {
                    if (live)
                    {
                        road_lost(self);
                    }
                });
            road = link;
        }
    }

    // What stands in when TCP or UDP can't open is what the module named for browsers, in its order: a module that only takes those still lets them in
    // WebTransport has the WebSocket behind it, and a server that named nothing gets the WebSocket every module has
    std::vector<std::string> fallbacks = {"websocket"};

    if (protocol == "webtransport")
    {
        fallbacks = {"webtransport", "websocket"};
    }
    else if (protocol == "tcp" || protocol == "udp")
    {
        std::lock_guard lock(lanes_mutex_);

        if (!lanes_[key].browser.empty())
        {
            fallbacks = lanes_[key].browser;
        }
    }

    for (const std::string &mode : fallbacks)
    {
        if (road)
        {
            break;
        }

        // WebTransport needs TLS, the key of the game goes in the address like on the WebSocket
        if (mode != "webtransport" || !url.secure || webtransport_blocked_)
        {
            continue;
        }

        int port = webtransport_port(pool, url);
        auto transport = port > 0 ? open_webtransport(url, port, "/api/webtransport?key=" + encode(options_.game_key) + "&module=" + encode(key)) : nullptr;

        if (transport)
        {
            transport->listen(
                [this, live](const std::string &text) {
                    if (live)
                    {
                        realtime_->push(text);
                    }
                },
                [this, live, self = transport.get()] {
                    if (live)
                    {
                        road_lost(self);
                    }
                });
            road = transport;
        }
    }

    // A network that blocks UDP, a cipher this client can't speak or a server without TLS: the WebSocket, when the module takes it
    if (!road && std::ranges::find(fallbacks, "websocket") != fallbacks.end())
    {
        auto socket = std::make_shared<ws::Socket>(tls_, timeout_ms(), &stop_);

        if (socket->open(url, "/api/socket?key=" + encode(options_.game_key) + "&module=" + encode(key), error))
        {
            socket->listen(
                [this, live](const std::string &text) {
                    if (live)
                    {
                        realtime_->push(text);
                    }
                },
                [this, live, self = socket.get()] {
                    if (live)
                    {
                        road_lost(self);
                    }
                });
            road = socket;
        }
    }

    std::shared_ptr<Road> old;

    {
        std::lock_guard lock(lanes_mutex_);

        if (road)
        {
            old = std::exchange(lanes_[key].road, road);
        }
    }

    if (old)
    {
        retire(std::move(old));

        // The server sends the changes to the old road, it is told every path again
        if (live)
        {
            realtime_->moved();
        }
    }

    return road;
}

// A module said which connection it wants, the road opens after the answer reached the game
void Client::follow(const std::string &key, const std::string &protocol, const std::vector<std::string> &browser, std::string &move)
{
    if (protocol.empty())
    {
        return;
    }

    if (!browser.empty())
    {
        std::lock_guard lock(lanes_mutex_);

        lanes_[key].browser = browser;
    }

    // Where QUIC never got through the WebSocket stands in for WebTransport, like it does in a browser that lacks it
    std::string reachable = protocol == "webtransport" && webtransport_blocked_ ? "websocket" : protocol;
    std::shared_ptr<Road> closing;

    {
        std::lock_guard lock(lanes_mutex_);
        auto &lane = lanes_[key];
        bool there = lane.road && lane.road->alive() && lane.road->protocol() == reachable;

        // A TCP or UDP that just failed isn't tried on every call, a network that blocks it would make each one wait for the timeout
        bool resting = (reachable == "tcp" || reachable == "udp") && lane.road && lane.road->alive() &&
                       std::chrono::steady_clock::now() - lane.link_failed < kLinkRetry;

        there = there || resting;

        lane.wanted = reachable;

        if (reachable != "http" && !there && !lane.opening)
        {
            move = key;
        }

        // HTTP can't hear changes, a road that hears keeps what it has
        if (reachable == "http" && lane.road && !lane.held)
        {
            closing = std::move(lane.road);
        }
    }

    retire(std::move(closing));
}

std::string Client::lane_key(const std::string &method, const json &params)
{
    if (method == "plugins.call" && params.is_object())
    {
        std::lock_guard lock(lanes_mutex_);
        auto lane = plugin_lanes_.find(text_of(params, "name"));

        if (lane != plugin_lanes_.end())
        {
            return lane->second;
        }
    }

    return module_of(method);
}

// The address of a home or a room that an answer names, a game given over HTTPS never goes on over plain HTTP, whoever names it
std::optional<ansekai::http::Url> Client::address_of(const std::string &text) const
{
    auto url = http::Url::parse(text);

    return url && (url->secure || !origin_.secure) ? url : std::nullopt;
}

// Every game lives on one server for life, the client asks where at every start and remembers it on the device for a start that gets no answer
void Client::locate(http::Pool &pool)
{
    std::lock_guard asking(locating_);

    {
        std::lock_guard lock(state_);

        if (located_)
        {
            return;
        }
    }

    ask_home(pool);

    std::lock_guard lock(state_);

    located_ = true;
}

// What the address the game was given says replaces the home there is, without an answer that one stays
void Client::ask_home(http::Pool &pool)
{
    http::Request request{"GET", "/api/network/home", {{"X-Ansekai-Key", options_.game_key}, {"X-Ansekai-SDK", sdk_name()}}, ""};

    {
        std::lock_guard lock(state_);

        request.timeout_ms = home_.text() == origin_.text() ? 0 : kKnownHomeWaitMs;
    }

    std::string error;
    auto response = pool.send(origin_, request, error);

    asked_ = std::chrono::steady_clock::now();

    if (!response)
    {
        return;
    }

    json answer = read_json(response->body);
    const json &named = field_of(answer, "home");

    // Empty is a server that holds the game itself, a server from before networks doesn't know the question
    if (response->status == 404 || (response->status == 200 && named.is_string() && named.get<std::string>().empty()))
    {
        take_home(origin_);
    }
    else if (auto home = response->status == 200 ? address_of(text_of(answer, "home")) : std::nullopt)
    {
        take_home(*home);
    }
}

// The home counts from now on, the device keeps it with the address it belongs to
void Client::take_home(const http::Url &home)
{
    json note = home.text() == origin_.text() ? json() : json{{"origin", origin_.text()}, {"url", home.text()}};
    std::lock_guard lock(state_);

    home_ = home;

    if (storage_.get("home") != note)
    {
        storage_.set("home", note);
    }
}

// A server said that the game lives elsewhere, true when the call has another server to go to
bool Client::told_home(const http::Url &server, const std::string &home)
{
    {
        std::lock_guard lock(state_);

        // The home changed while the call was on its way, only the one there is now says where the game went
        if (home_.text() != server.text())
        {
            return true;
        }
    }

    auto there = address_of(home);

    if (there)
    {
        take_home(*there);
    }

    return there.has_value();
}

// A home that doesn't answer may be a stale note: the address the game was given is asked again, true when the game lives somewhere else
bool Client::home_moved(http::Pool &pool, const http::Url &silent)
{
    std::lock_guard asking(locating_);
    auto elsewhere = [&] {
        std::lock_guard lock(state_);

        return home_.text() != silent.text();
    };

    if (!elsewhere() && silent.text() != origin_.text() && std::chrono::steady_clock::now() - asked_ > kHomeRest)
    {
        ask_home(pool);
    }

    return elsewhere();
}

// What a call changes in the session on this device
void Client::after(const Job &job, Result &result)
{
    bool changed = false;
    std::optional<SessionChange> heard;

    {
        std::lock_guard lock(state_);

        if (result.error.empty())
        {
            json answer = read_json(result.body);

            // The game signed someone else in or out since it asked, the answer comes too late to change who is here
            if (job.session == Session::Start && job.turn < session_turn_)
            {
                result = failed("aborted");
            }
            else if (job.session == Session::Start && answer.is_object() && !text_of(answer, "token").empty())
            {
                session_turn_ = job.turn;
                session_ = {{"token", answer["token"]}, {"player", answer.value("player", json())}, {"expiresAt", answer.value("expiresAt", json())}};
                storage_.set("session", session_);
                changed = true;
                heard = SessionChange::SignedIn;
            }

            if (job.session == Session::Upgrade && answer.is_object() && session_.is_object() && text_of(session_, "token") == job.token && answer.contains("player"))
            {
                session_["player"] = answer["player"];
                storage_.set("session", session_);
                heard = SessionChange::Upgraded;
            }
        }
        else if ((result.error == "not_signed_in" || result.error == "token_expired") && session_.is_object() && text_of(session_, "token") == job.token)
        {
            // The server ended the session, it is gone from the device too unless a new one came meanwhile
            session_ = nullptr;
            storage_.set("session", nullptr);
            changed = true;
            heard = SessionChange::Ended;
        }

        // Asking who is signed in when nobody is gets nobody, only a session that ran out is an error
        if (job.session == Session::Me && result.error == "not_signed_in")
        {
            result.error.clear();
            result.body = R"({"player":null})";
        }
    }

    // What this client may hear depends on who is signed in
    if (changed)
    {
        realtime_->signed_in_changed();
    }

    if (heard)
    {
        session_changed(*heard, *heard == SessionChange::Ended ? result.error : "");
    }
}

void Client::on_session(SessionListener listener)
{
    std::lock_guard lock(state_);

    session_listener_ = std::move(listener);
}

// The game hears it through poll like an answer, with the player as it is at that moment
void Client::session_changed(SessionChange change, const std::string &error)
{
    SessionListener listener;
    std::string signed_in;

    {
        std::lock_guard lock(state_);

        listener = session_listener_;
        signed_in = session_.is_object() && session_.contains("player") ? session_["player"].dump() : "";
    }

    if (listener)
    {
        later([listener = std::move(listener), change, signed_in = std::move(signed_in), error] { listener(change, signed_in, error); });
    }
}

void Client::finish(Job &job, Result result)
{
    {
        std::lock_guard lock(jobs_mutex_);

        active_.erase(job.id);
        matches_.erase(job.id);

        if (cancelled_.erase(job.id) > 0)
        {
            result = failed("aborted");
        }
    }

    result.request = job.id;
    later([done = std::move(job.done), result = std::move(result)] {
        if (done)
        {
            done(result);
        }
    });
}

// Work of its own goes in line with the calls, its answer comes back the same way
uint64_t Client::start(std::function<Result(http::Pool &)> task, Done done)
{
    if (!problem_.empty())
    {
        return 0;
    }

    uint64_t id;

    {
        std::lock_guard lock(jobs_mutex_);

        if (stopping_)
        {
            return 0;
        }

        id = next_id_++;
        active_.insert(id);
        jobs_.push_back(Job{id, "", nullptr, Session::None, "", std::move(done), std::move(task), 0});
    }

    wake_.notify_one();
    return id;
}

// An upload or a download goes in line with the calls, the game can ask how far it went and stop it
uint64_t Client::transfer(std::function<Result(http::Pool &, Transfer &)> task, Done done)
{
    auto state = std::make_shared<Transfer>();
    std::shared_ptr<uint64_t> id = std::make_shared<uint64_t>(0);

    *id = start([task = std::move(task), state](http::Pool &pool) { return task(pool, *state); },
                [this, id, done = std::move(done)](const Result &result) {
                    {
                        std::lock_guard lock(transfers_mutex_);

                        transfers_.erase(*id);
                    }

                    if (done)
                    {
                        done(result);
                    }
                });

    if (*id != 0)
    {
        std::lock_guard lock(transfers_mutex_);

        transfers_[*id] = state;
    }

    return *id;
}

uint64_t Client::upload(std::shared_ptr<http::Source> source, json options, Done done)
{
    return transfer(
        [this, source, options = std::move(options)](http::Pool &pool, Transfer &state) {
            std::string token = this->token();

            if (token.empty())
            {
                return failed("not_signed_in");
            }

            std::string query = "name=" + encode(text_of(options, "name"));

            for (const char *field : {"access", "folder", "id"})
            {
                if (!text_of(options, field).empty())
                {
                    query += std::string("&") + field + "=" + encode(text_of(options, field));
                }
            }

            std::string type = text_of(options, "contentType");
            http::Request request{"POST", "/api/storage/upload?" + query, {{"Content-Type", type.empty() ? "application/octet-stream" : type}}, ""};

            state.total = source->size;
            request.source = source.get();
            request.stop = &state.stop;
            request.progress = [&state](uint64_t done, uint64_t) {
                state.done = done;
                return !state.stop.passed();
            };

            locate(pool);

            // The road of the module carries the bytes when it can, HTTP takes them otherwise
            json head = {{"method", "upload"}, {"key", options_.game_key}, {"token", token}, {"size", source->size}, {"name", text_of(options, "name")}};

            for (const char *field : {"access", "folder", "id"})
            {
                if (!text_of(options, field).empty())
                {
                    head[field] = text_of(options, field);
                }
            }

            head["contentType"] = type.empty() ? "application/octet-stream" : type;

            bool taken = false;
            Result road = over_road(pool, head, source.get(), request, taken);

            if (taken)
            {
                return road;
            }

            Result result = exchange(pool, std::move(request), token);

            hint(pool, "storage", result);
            return result;
        },
        std::move(done));
}

uint64_t Client::download(const std::string &id, uint64_t offset, uint64_t length, const std::string &path, Done done)
{
    return transfer(
        [this, id, offset, length, path](http::Pool &pool, Transfer &state) {
            // A file comes in next to its path as path.part and takes its name only when every byte is there
            // A download the network broke keeps its part and the etag of the file, the next one to the same path goes on from there
            std::string part = path + ".part";
            std::string tag = part + ".etag";
            std::unique_ptr<std::FILE, int (*)(std::FILE *)> file(nullptr, std::fclose);
            std::string memory;
            uint64_t written = 0;
            uint64_t have = 0;
            uint64_t whole = 0;
            uint64_t from = offset;
            std::error_code problem;

            locate(pool);

            auto forget = [&] {
                std::filesystem::remove(part, problem);
                std::filesystem::remove(tag, problem);
            };

            if (!path.empty())
            {
                // The etag of the file now, on the road storage takes like every call of it
                json params = {{"id", id}};
                Result info = send(pool, lane_key("storage.info", params), "storage.info", params, token());
                json answer = read_json(info.body);

                if (!info.error.empty() || !field_of(answer, "file").is_object())
                {
                    if (info.status != 0)
                    {
                        forget();
                    }

                    return info.error.empty() ? failed("file_not_found") : info;
                }

                std::string etag = text_of(answer["file"], "etag");
                std::string saved;

                whole = static_cast<uint64_t>(std::max<int64_t>(whole_of(answer["file"], "size"), 0));

                if (std::ifstream in(tag); in)
                {
                    std::getline(in, saved);
                }

                // The same bytes as before go on where they stopped, another version of the file starts again
                have = saved == etag && std::filesystem::exists(part) ? std::filesystem::file_size(part, problem) : 0;

                if (problem || have > whole)
                {
                    have = 0;
                }

                if (have == 0)
                {
                    file.reset(open_beside(tag, false));

                    if (!file || std::fputs(etag.c_str(), file.get()) < 0 || std::fclose(file.release()) != 0)
                    {
                        return failed("write_failed");
                    }
                }

                file.reset(open_beside(part, have > 0));

                if (!file)
                {
                    return failed("write_failed");
                }

                from = have;
            }

            http::Request request{"GET", "/api/storage/file?id=" + encode(id), {}, ""};
            bool ranged = from > 0 || length > 0;

            if (ranged)
            {
                request.headers.emplace_back("Range", "bytes=" + std::to_string(from) + "-" + (length > 0 ? std::to_string(from + length - 1) : ""));
            }

            request.sink = [&](const char *data, std::size_t size) {
                written += size;

                if (file)
                {
                    return std::fwrite(data, 1, size, file.get()) == size;
                }

                memory.append(data, size);
                return true;
            };
            request.reset = [&] {
                written = 0;
                memory.clear();

                if (!file)
                {
                    return true;
                }

                // A call that goes again starts where this one started
                std::error_code cut;

                return std::fflush(file.get()) == 0 && (std::filesystem::resize_file(part, have, cut), !cut) && std::fseek(file.get(), 0, SEEK_END) == 0;
            };
            request.stop = &state.stop;
            request.progress = [&state, have, whole](uint64_t done, uint64_t total) {
                state.done = have + done;
                state.total = whole > 0 ? whole : total;
                return !state.stop.passed();
            };

            Result result;
            bool taken = false;

            // Nothing is left when the part already holds the whole file
            if (path.empty() || have < whole)
            {
                json head = {{"method", "download"}, {"key", options_.game_key}, {"token", token()}, {"id", id}};

                if (ranged)
                {
                    head["offset"] = from;
                    head["length"] = length;
                }

                result = over_road(pool, head, nullptr, request, taken);

                if (!taken)
                {
                    result = exchange(pool, std::move(request), token());
                    hint(pool, "storage", result);
                }
            }

            bool closed = !file || std::fclose(file.release()) == 0;

            if (result.error.empty() && !closed)
            {
                result = failed("write_failed");
            }

            // A server that sent the whole file for a part would have doubled what came before
            if (result.error.empty() && have > 0 && have < whole && result.status != 206)
            {
                result = failed("network_error");
                forget();
                return result;
            }

            if (!path.empty())
            {
                if (result.error.empty())
                {
                    std::filesystem::rename(part, path, problem);
                }

                // Only the network or the game stopped it, the part waits for the next download
                bool again = result.error == "network_error" || result.error == "timeout" || result.error == "aborted";

                if (!result.error.empty() || problem)
                {
                    if (!again || problem)
                    {
                        forget();
                    }

                    return result.error.empty() ? failed("write_failed") : result;
                }

                std::filesystem::remove(tag, problem);
                result.body = json{{"path", path}, {"size", have + written}}.dump();
            }
            else if (result.error.empty())
            {
                result.body = std::move(memory);
            }

            return result;
        },
        std::move(done));
}

// A file on the road the server named for files: a stream of WebTransport with a WebSocket of its own behind it, taken is false when HTTP has to carry it
Result Client::over_road(http::Pool &pool, const json &head, http::Source *body, const http::Request &request, bool &taken)
{
    auto lane = road_of("storage");
    std::string road;

    {
        std::lock_guard lock(lanes_mutex_);

        road = file_road_;
    }

    if (road.empty())
    {
        road = lane && lane->carries_files() ? lane->protocol() : "http";
    }

    http::Url url;

    {
        std::lock_guard lock(state_);

        url = home_;
    }

    FileMove move{head.dump(), body, request.sink, request.progress, request.stop};
    std::vector<std::function<std::optional<json>(std::string &)>> tries;

    // WebTransport takes a stream of the session of storage, or a session of its own when storage is on another connection
    if (road == "webtransport" && url.secure)
    {
        if (lane && lane->protocol() == "webtransport")
        {
            tries.emplace_back([&](std::string &error) { return lane->file(move, error); });
        }
        else if (!webtransport_blocked_)
        {
            tries.emplace_back([&](std::string &error) -> std::optional<json> {
                auto session = file_session(pool);

                if (!session)
                {
                    error = "network_error";
                    return std::nullopt;
                }

                return session->file(move, error);
            });
        }
    }

    if (road == "webtransport" || road == "websocket")
    {
        tries.emplace_back([&](std::string &error) { return ws::Socket::send_file(tls_, timeout_ms(), url, move, error); });
    }

    taken = false;

    for (auto &attempt : tries)
    {
        std::string error;
        auto reply = attempt(error);

        // A road that broke gives the file to the next one from its first byte, what the game stopped or couldn't read stays stopped
        // An upload that left whole may be a file already, a second one would make another
        if (!reply)
        {
            if (error == "aborted" || error == "read_failed" || error == "write_failed" || (body && (error == "connection_lost" || error == "timeout")))
            {
                taken = true;
                return failed(error);
            }

            if ((body && !body->rewind()) || (request.reset && !request.reset()))
            {
                taken = true;
                return failed(body ? "read_failed" : "write_failed");
            }

            continue;
        }

        taken = true;

        Result result;

        read_reply(*reply, result);
        return result;
    }

    return {};
}

// A session of WebTransport for files alone, one that broke is opened again the next time
std::shared_ptr<ansekai::Road> Client::file_session(http::Pool &pool)
{
    {
        std::lock_guard lock(lanes_mutex_);

        if (file_session_ && file_session_->alive() && !file_session_->stale())
        {
            return file_session_;
        }
    }

    http::Url url;

    {
        std::lock_guard lock(state_);

        url = home_;
    }

    int port = webtransport_port(pool, url);
    auto transport = port > 0 ? open_webtransport(url, port, "/api/webtransport?key=" + encode(options_.game_key) + "&module=storage") : nullptr;

    if (!transport)
    {
        return nullptr;
    }

    transport->listen([](const std::string &) {}, [] {});

    std::shared_ptr<Road> old;

    {
        std::lock_guard lock(lanes_mutex_);

        old = std::exchange(file_session_, transport);
    }

    retire(std::move(old));
    return transport;
}

// Every call of storage says where the bytes of its files go
void Client::heard_files(const Result &result)
{
    if (result.files == "http" || result.files == "websocket" || result.files == "webtransport")
    {
        std::lock_guard lock(lanes_mutex_);

        file_road_ = result.files;
    }
}

// The bytes went over HTTP, the answer still says where the module wants them, the next file goes there
void Client::hint(http::Pool &pool, const std::string &key, const Result &result)
{
    std::string move;

    heard_files(result);

    follow(key, result.protocol, result.browser, move);

    if (!move.empty())
    {
        std::string wanted;

        {
            std::lock_guard lock(lanes_mutex_);

            wanted = lanes_[move].wanted;
        }

        open_lane(pool, move, wanted);
    }
}

bool Client::progress(uint64_t request, uint64_t &done, uint64_t &total)
{
    std::lock_guard lock(transfers_mutex_);
    auto found = transfers_.find(request);

    if (found == transfers_.end())
    {
        return false;
    }

    done = found->second->done;
    total = found->second->total;
    return true;
}

void Client::cancel(uint64_t request)
{
    {
        std::lock_guard lock(transfers_mutex_);

        if (auto found = transfers_.find(request); found != transfers_.end())
        {
            found->second->stop.within(0);
        }
    }

    std::optional<Job> waiting;
    bool match = false;

    {
        std::lock_guard lock(jobs_mutex_);
        auto queued = std::ranges::find_if(jobs_, [request](const Job &job) { return job.id == request; });

        if (queued != jobs_.end())
        {
            waiting = std::move(*queued);
            jobs_.erase(queued);
        }
        else if (active_.contains(request))
        {
            cancelled_.insert(request);
            match = matches_.contains(request);
        }
    }

    // A wait in line holds a thread, it stops at once like cancel_matches does
    if (match)
    {
        match_round_++;
    }

    if (waiting)
    {
        finish(*waiting, failed("aborted"));
    }
}

void Client::on_assigned(std::function<void(const std::string &)> listener)
{
    std::lock_guard lock(assigned_mutex_);

    assigned_ = std::move(listener);
    assigned_next_ = {};
}

// The calls of rooms always need a player and always go over HTTP
Result Client::rooms_call(http::Pool &pool, const std::string &action, const json &body)
{
    std::string token = this->token();

    if (token.empty())
    {
        return failed("not_signed_in");
    }

    locate(pool);
    return over_http(pool, "rooms." + action, body, token);
}

// The region whose server answers this device the fastest, the default of the game when nothing answers
std::string Client::nearest_region(http::Pool &pool)
{
    Result answer = rooms_call(pool, "regions", json::object());
    json body = read_json(answer.body);

    if (!answer.error.empty() || !body.is_object())
    {
        return "";
    }

    const json &regions = field_of(body, "regions");
    std::string fallback = text_of(body, "default");

    if (!regions.is_array() || regions.size() < 2)
    {
        return !regions.is_array() || regions.empty() ? fallback : text_of(regions[0], "name");
    }

    std::string best = fallback;
    double fastest = 1e9;

    for (std::size_t index = 0; index < std::min(regions.size(), kMaxRegions) && !stopping_; index++)
    {
        const json &region = regions[index];

        // A region without a server to ping can't be measured, an empty probe is the home of the game
        if (!field_of(region, "probe").is_string())
        {
            continue;
        }

        http::Url url;

        {
            std::lock_guard lock(state_);

            url = home_;
        }

        // The address of its server counts like the one of a home
        if (std::string named = text_of(region, "probe"); !named.empty())
        {
            auto probe = address_of(named);

            if (!probe)
            {
                continue;
            }

            url = *probe;
        }

        // The first round opens the connection, the best of the others counts
        std::string error;
        http::Request ping{"GET", "/api/network/ping", {}, ""};

        ping.timeout_ms = kPingWaitMs;

        if (!pool.send(url, ping, error))
        {
            continue;
        }

        for (int round = 0; round < kPingRounds; round++)
        {
            auto began = std::chrono::steady_clock::now();
            auto response = pool.send(url, ping, error);
            double took = std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count();

            if (response && response->status < 400 && took < fastest)
            {
                fastest = took;
                best = text_of(region, "name");
            }
        }
    }

    return best;
}

// Waiting in line holds one thread of the client, it looks every second whether matching opened a room
uint64_t Client::content(const std::string &language, Done done)
{
    // Only what a language can hold goes into the address, like tr-TR or the tr_TR of a device
    std::string asked;

    for (char letter : language)
    {
        if (std::isalnum(static_cast<unsigned char>(letter)) || letter == '-' || letter == '_')
        {
            asked += letter;
        }
    }

    return start(
        [this, asked](http::Pool &pool) {
            // One language stays on the device, the last one the game asked for
            json kept = storage_.get("content");
            bool same = kept.is_object() && text_of(kept, "language") == asked && kept.contains("body") && kept["body"].is_string();
            http::Request request{"GET", "/api/content?language=" + asked, {}, ""};

            if (same)
            {
                request.headers.emplace_back("If-None-Match", "\"" + text_of(kept, "etag") + "\"");
            }

            locate(pool);

            Result result = exchange(pool, request, "");

            if (same && (result.status == 304 || result.error == "network_error" || result.error == "timeout"))
            {
                result.status = result.status == 304 ? 200 : result.status;
                result.error.clear();
                result.body = kept["body"].get<std::string>();
            }
            else if (result.error.empty() && result.status == 200)
            {
                storage_.set("content", {{"language", asked}, {"etag", result.etag}, {"body", result.body}});
            }
            else if (result.error == "no_content")
            {
                storage_.set("content", nullptr);
            }

            return result;
        },
        std::move(done));
}

uint64_t Client::match(const std::string &template_name, const std::string &region, Done done)
{
    uint64_t round = match_round_;
    uint64_t turn = ++match_turn_;

    uint64_t id = start(
        [this, template_name, region, round, turn](http::Pool &pool) {
            auto stopped = [this, round] { return stopping_ || match_round_ != round; };
            std::string where = region.empty() ? nearest_region(pool) : region;
            json body = {{"template", template_name}};

            if (!where.empty())
            {
                body["region"] = where;
            }

            Result before = rooms_call(pool, "current", json::object());
            json known = read_json(before.body);
            std::string earlier = known.is_object() && known.contains("room") && known["room"].is_object() ? text_of(known["room"], "id") : "";
            Result waiting = rooms_call(pool, "match", body);

            // Without an answer the player may be in line, the first question below tells and takes the line again when not
            bool heard = waiting.error.empty();

            if (!heard && waiting.error != "connection_lost" && waiting.error != "timeout")
            {
                return waiting;
            }

            while (true)
            {
                for (int slept = 0; slept < kMatchPollMs; slept += 50)
                {
                    if (stopped())
                    {
                        // A newer wait has the place in line now
                        if (match_turn_ == turn)
                        {
                            rooms_call(pool, "cancel", json::object());
                        }

                        return failed("aborted");
                    }

                    std::this_thread::sleep_for(std::chrono::milliseconds(50));
                }

                Result now = rooms_call(pool, "current", json::object());
                json state = read_json(now.body);

                // Nobody is signed in anymore, no answer will ever have a room
                if (now.error == "not_signed_in" || now.error == "token_expired")
                {
                    return now;
                }

                if (!now.error.empty() || !state.is_object())
                {
                    // Nothing was heard since the player asked for a place, the server is away
                    if (!heard)
                    {
                        rooms_call(pool, "cancel", json::object());
                        return waiting;
                    }

                    continue;
                }

                heard = true;

                if (state.contains("room") && state["room"].is_object() && text_of(state["room"], "id") != earlier)
                {
                    Result found;

                    found.status = now.status;
                    found.body = state["room"].dump();
                    return found;
                }

                // A line that forgot the player, after a restart of the server or a long wait, takes it again
                if (!flag_of(state, "waiting"))
                {
                    rooms_call(pool, "match", body);
                }
            }
        },
        std::move(done));

    // A cancel of this call stops the wait, only a match holds a thread this long
    {
        std::lock_guard lock(jobs_mutex_);

        if (active_.contains(id))
        {
            matches_.insert(id);
        }
    }

    return id;
}

void Client::cancel_matches()
{
    match_round_++;
}

// The join gives a ticket, the socket of the room opens with it on the server the room runs on
uint64_t Client::join(const std::string &room_id, bool binary, RoomListener listener)
{
    if (!problem_.empty() || room_id.empty())
    {
        return 0;
    }

    uint64_t handle;
    std::shared_ptr<Room> room;

    {
        std::lock_guard lock(rooms_mutex_);

        handle = next_room_++;
        room = std::make_shared<Room>(*this, handle, binary, listener);
        rooms_[handle] = room;
    }

    uint64_t started = start(
        [this, room, room_id, handle, binary, listener](http::Pool &pool) {
            Result answer = rooms_call(pool, "join", {{"room", room_id}});
            json entry = read_json(answer.body);

            if (!answer.error.empty() || !entry.is_object())
            {
                return failed(answer.error.empty() ? "server_error" : answer.error);
            }

            // A room on another server is reached there, with the same key and session
            http::Url target;

            {
                std::lock_guard lock(state_);

                target = home_;
            }

            // Its address counts like the one of a home, the ticket and the key of a link leave for no other
            if (std::string named = text_of(entry, "url"); !named.empty())
            {
                auto there = address_of(named);

                if (!there)
                {
                    return failed("invalid_url");
                }

                target = *there;
            }

            json info = entry.value("room", json());
            json connection = info.is_object() ? info.value("connection", json::object()) : json::object();
            std::string mode = text_of(connection, "mode");
            std::string error;

            std::string exchange = text_of(connection, "keyExchange");

            // An attempt on another connection is a room of its own, it holds the handle from before its hello because the game asks about it once it heard joined
            // A failure on the way tells the game nothing, the room that waits for the WebSocket gets the handle back
            auto attempt = [&](const std::function<bool(Room &)> &attach) {
                auto trying = std::make_shared<Room>(*this, handle, binary, listener);

                {
                    std::lock_guard lock(rooms_mutex_);

                    // The game let the room go already
                    if (!rooms_.contains(handle))
                    {
                        return true;
                    }

                    rooms_[handle] = trying;
                }

                if (attach(*trying))
                {
                    return true;
                }

                std::lock_guard lock(rooms_mutex_);

                if (auto found = rooms_.find(handle); found != rooms_.end() && found->second == trying)
                {
                    found->second = room;
                }

                return false;
            };

            // A template that asks for TCP or UDP gets it with any key exchange and cipher of the server
            if ((mode == "tcp" || mode == "udp") && kem::supported(exchange) && link::supported(text_of(connection, "encryption")))
            {
                auto link = open_link(pool, target, "/api/rooms/link", {{"ticket", text_of(entry, "ticket")}}, mode == "udp", exchange, error);

                if (link && attempt([&](Room &trying) { return trying.attach(link, info, error); }))
                {
                    return Result{};
                }

                // A network that blocks it falls back to the WebSocket every room has, with a new ticket
                Result again = rooms_call(pool, "join", {{"room", room_id}});

                entry = read_json(again.body);

                if (!again.error.empty() || !entry.is_object())
                {
                    return failed(again.error.empty() ? "server_error" : again.error);
                }
            }

            int port = port_of(field_of(entry, "webtransport"), "port");

            // WebTransport carries the binary format, its port comes with the join
            if (mode == "webtransport" && binary && target.secure && !webtransport_blocked_ && port > 0)
            {
                auto transport = open_webtransport(target, port, "/api/rooms/webtransport?ticket=" + encode(text_of(entry, "ticket")));

                if (transport && attempt([&](Room &trying) { return trying.attach(transport, info, error); }))
                {
                    return Result{};
                }

                Result again = rooms_call(pool, "join", {{"room", room_id}});

                entry = read_json(again.body);

                if (!again.error.empty() || !entry.is_object())
                {
                    return failed(again.error.empty() ? "server_error" : again.error);
                }
            }

            auto socket = std::make_shared<ws::Socket>(tls_, timeout_ms(), &stop_);

            if (!socket->open(target, "/api/socket?ticket=" + encode(text_of(entry, "ticket")), error) || !room->attach(socket, info, error))
            {
                return failed(error.empty() ? "network_error" : error);
            }

            return Result{};
        },
        [this, handle, listener](const Result &result) {
            // However the join went wrong the game hears it as an event of the room, unless it let the room go
            if (!result.error.empty() && listener && this->room(handle))
            {
                listener(handle, RoomEvent::Failed, "null", result.error);
            }
        });

    if (started == 0)
    {
        std::lock_guard lock(rooms_mutex_);

        rooms_.erase(handle);
        return 0;
    }

    return handle;
}

std::shared_ptr<ansekai::Room> Client::room(uint64_t handle)
{
    std::lock_guard lock(rooms_mutex_);
    auto found = rooms_.find(handle);

    return found == rooms_.end() ? nullptr : found->second;
}

// Saying leave waits for the room, so it runs on a thread of the client
uint64_t Client::leave(uint64_t handle)
{
    std::shared_ptr<Room> room;

    {
        std::lock_guard lock(rooms_mutex_);
        auto found = rooms_.find(handle);

        if (found == rooms_.end())
        {
            return 0;
        }

        room = std::move(found->second);
        rooms_.erase(found);
        std::erase_if(leaving_, [](const auto &leaving) { return leaving.expired(); });
        leaving_.push_back(room);
    }

    return start(
        [room](http::Pool &) mutable {
            room->leave();
            room.reset();
            return Result{};
        },
        nullptr);
}

uint64_t Client::sync_spawn(uint64_t handle, json options, Done done)
{
    auto target = room(handle);

    return target ? start([target, options = std::move(options)](http::Pool &) { return target->spawn(options); }, std::move(done)) : 0;
}

uint64_t Client::sync_despawn(uint64_t handle, uint32_t object, Done done)
{
    auto target = room(handle);

    return target ? start([target, object](http::Pool &) { return target->despawn(object); }, std::move(done)) : 0;
}

void Client::sync_list(uint64_t handle)
{
    if (auto target = room(handle))
    {
        start([target](http::Pool &) { return target->list(); }, [](const Result &) {});
    }
}

uint64_t Client::room_send(uint64_t handle, json message, Done done)
{
    auto target = room(handle);

    if (!target)
    {
        return 0;
    }

    return start([target, message = std::move(message)](http::Pool &) { return target->say("message", message); }, std::move(done));
}
