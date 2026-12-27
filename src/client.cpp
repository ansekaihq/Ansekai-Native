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

constexpr int kBusyTries = 3; // A full server is asked again this many times before its busy reaches the game
constexpr int kKnownHomeWaitMs = 3000; // How long a start waits for the address the game was given when the device knows a home
constexpr std::chrono::seconds kHomeRest(10); // A home that is down doesn't send every call to ask for it
constexpr std::size_t kMaxRegions = 32;       // Regions whose servers are pinged, a game has a few
constexpr int kPingWaitMs = 3000;             // A server that needs longer is no close one
constexpr std::chrono::seconds kRested(40);   // A road quiet for longer is asked for a sign of life before a call that can't go twice
constexpr int kAnswerMs = 3000;               // How long that sign may take
constexpr int kLastCallMs = 3000;             // A call on its way when the client ends has this long, the thread that destroys it is the one the game draws on
constexpr int kMostRests = 15;                 // A connection that falls silent again and again rests this many times as long as one that did once, not longer
constexpr int kWorkedRests = 5;                // One that worked for this many rests before it fell silent counts as the first one
constexpr std::size_t kOpeners = 2;            // Roads that open at once
constexpr std::chrono::seconds kVain(1);       // A call refused right after no road opened takes that as its answer, it would only try the same again
constexpr int kLeastCallMs = 2000;             // A call with less time than this left isn't sent anymore, nobody could say whether it ran
constexpr std::chrono::milliseconds kLook(50); // How often a wait looks whether it should stop

namespace
{
    // Did nothing at all come back, any other error is a word of the server or of this client
    bool unheard(const std::string &error)
    {
        return error == "network_error" || error == "timeout" || error == "connection_lost" || error == "no_answer";
    }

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
        {"auth.forgot", {"POST", "/api/players/forgot"}},
        {"auth.reset", {"POST", "/api/players/reset"}},
        {"auth.verify", {"POST", "/api/players/verify"}},
        {"auth.email", {"POST", "/api/players/email"}},
        {"auth.confirm", {"POST", "/api/players/confirm"}},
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
        parked_.clear();
        wishes_.clear();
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
    opened_.notify_all();
    opener_wake_.notify_all();

    for (auto &thread : threads_)
    {
        thread.join();
    }

    for (auto &thread : openers_)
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
// Only a call that may open one does, after a road ended that is the one that waited its time
Result Client::live_call(http::Pool &pool, const std::string &method, const json &params, bool open)
{
    std::string wanted;

    {
        std::lock_guard lock(lanes_mutex_);

        lanes_["realtime"].held = true;
    }

    auto road = road_of("realtime");

    if (!road)
    {
        settle("realtime");
        road = road_of("realtime");
    }

    {
        std::lock_guard lock(lanes_mutex_);
        auto &lane = lanes_["realtime"];

        wanted = lane.wanted == "tcp" || lane.wanted == "udp" || lane.wanted == "webtransport" ? lane.wanted : "websocket";
    }

    if (!road && (!open || !(road = open_lane(pool, "realtime", wanted, "", false))))
    {
        return failed("network_error");
    }

    Result result = over_road(*road, method, params, token());

    waited_in_vain("realtime", *road, result);

    // What stood in gives its place back once the road the module asks for may be tried again
    if (result.status != 0)
    {
        std::string move;

        follow("realtime", result.protocol, result.browser, move);

        if (!move.empty())
        {
            wish(move, result.protocol);
        }
    }

    return result;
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
        std::vector<Parked> late;

        {
            std::unique_lock lock(jobs_mutex_);

            // A call that waits for a road hears an answer when its time is over, however long the road takes
            for (late = late_calls(); !stopping_ && jobs_.empty() && late.empty(); late = late_calls())
            {
                auto next = std::ranges::min_element(parked_, {}, [](const Parked &parked) { return parked.job.until; });

                idle_++;

                if (next == parked_.end())
                {
                    wake_.wait(lock);
                }
                else
                {
                    // Its own copy, the list may move while this thread sleeps
                    auto until = next->job.until;

                    wake_.wait_until(lock, until);
                }

                idle_--;
            }

            if (stopping_)
            {
                return;
            }

            if (late.empty())
            {
                job = std::move(jobs_.front());
                jobs_.pop_front();
            }
        }

        if (!late.empty())
        {
            for (auto &parked : late)
            {
                give_up(std::move(parked));
            }

            continue;
        }

        if (!job.tried.opened)
        {
            job.until = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms());
        }

        std::string move;
        Refusal refusal;
        Result result = guarded([&] { return job.task ? job.task(pool) : run(pool, job, move, refusal); });

        if (!refusal.lane.empty())
        {
            park(std::move(job), std::move(refusal));

            if (auto wanted = own_wish())
            {
                fulfill(pool, *wanted);
            }

            continue;
        }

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

            {
                std::lock_guard lock(jobs_mutex_);

                want({move, wanted, "", false});
            }

            if (auto own = own_wish())
            {
                fulfill(pool, *own);
            }
        }
    }
}

// The calls that wait for a road and whose time is over. With jobs_mutex_ held
std::vector<Client::Parked> Client::late_calls()
{
    std::vector<Parked> late;
    auto now = std::chrono::steady_clock::now();

    for (auto parked = parked_.begin(); parked != parked_.end();)
    {
        if (parked->job.until > now)
        {
            parked++;
            continue;
        }

        late.push_back(std::move(*parked));
        parked = parked_.erase(parked);
    }

    return late;
}

// No road opened for a call, the game hears what it would have heard without the wait
void Client::give_up(Parked parked)
{
    after(parked.job, parked.refusal.result);
    finish(parked.job, std::move(parked.refusal.result));
}

// A call its module refused waits for a road that is taken, all calls of the module for the same one, and the threads go on with others
void Client::park(Job job, Refusal refusal)
{
    Parked parked{std::move(job), std::move(refusal)};

    {
        std::lock_guard lock(jobs_mutex_);

        if (stopping_)
        {
            return;
        }

        auto vain = vain_.find(parked.refusal.lane);
        bool hopeless = vain != vain_.end() && std::chrono::steady_clock::now() - vain->second < kVain;

        if (!hopeless && !cancelled_.contains(parked.job.id) && want({parked.refusal.lane, parked.refusal.protocol, parked.refusal.road, false}))
        {
            parked_.push_back(std::move(parked));

            // Another thread may sleep without knowing when this one ends
            wake_.notify_one();
            return;
        }
    }

    give_up(std::move(parked));
}

// The next calls of a module take the road it asks for once it is open
void Client::wish(const std::string &lane, const std::string &protocol)
{
    std::lock_guard lock(jobs_mutex_);

    if (want({lane, protocol, "", false}))
    {
        hand_over();
    }
}

// Ask for a road, one that is wanted already is wanted once. With jobs_mutex_ held
bool Client::want(Wish wish)
{
    if (stopping_)
    {
        return false;
    }

    if (std::ranges::find(wishes_, wish.lane, &Wish::lane) != wishes_.end())
    {
        return true;
    }

    wishes_.push_back(std::move(wish));
    return true;
}

// Let a thread beside the ones of the calls open what is wanted, false when there is none. With jobs_mutex_ held
bool Client::hand_over()
{
    if (openers_.size() < std::min(kOpeners, wishes_.size()))
    {
        try
        {
            openers_.emplace_back([this] { open_roads(); });
        }
        catch (const std::system_error &)
        {
            // A device without room for one more thread opens it on the ones it has
            if (openers_.empty())
            {
                return false;
            }
        }
    }

    opener_wake_.notify_one();
    return true;
}

// What a thread of the calls opens itself: its connection to the server is there already, a new thread would need one of its own first
// Not when it is the last one that is free, the next call would wait for it
std::optional<Client::Wish> Client::own_wish()
{
    std::lock_guard lock(jobs_mutex_);
    auto next = std::ranges::find(wishes_, false, &Wish::running);

    // One that was woken for a call that waits is on its way to it and not free
    bool last = idle_ <= static_cast<int>(jobs_.size());

    if (stopping_ || next == wishes_.end() || (last && hand_over()))
    {
        return std::nullopt;
    }

    next->running = true;
    return *next;
}

// Open the road somebody wants, the calls that waited for it go on
void Client::fulfill(http::Pool &pool, const Wish &wanted)
{
    guarded([&] {
        // The realtime module opens its own when it starts to hear
        if (!open_lane(pool, wanted.lane, wanted.protocol, wanted.refused))
        {
            settle(wanted.lane);
        }

        return Result{};
    });

    opened(wanted.lane);
}

// One thread that opens roads until the client stops
void Client::open_roads()
{
    http::Pool pool(tls_, timeout_ms(), &stop_);

    while (true)
    {
        Wish wanted;

        {
            std::unique_lock lock(jobs_mutex_);
            auto waiting = [this] { return std::ranges::find(wishes_, false, &Wish::running); };

            opener_wake_.wait(lock, [&] { return stopping_ || waiting() != wishes_.end(); });

            if (stopping_)
            {
                return;
            }

            auto next = waiting();

            next->running = true;
            wanted = *next;
        }

        fulfill(pool, wanted);
    }
}

// A road opened or none did: the calls that waited for it go on, in the order they came
void Client::opened(const std::string &lane)
{
    std::vector<Parked> waited;

    {
        std::lock_guard lock(jobs_mutex_);

        std::erase_if(wishes_, [&lane](const Wish &wish) { return wish.lane == lane; });

        for (auto parked = parked_.begin(); parked != parked_.end();)
        {
            if (parked->refusal.lane != lane)
            {
                parked++;
                continue;
            }

            waited.push_back(std::move(*parked));
            parked = parked_.erase(parked);
        }
    }

    std::vector<Parked> vain;
    std::vector<Job> ready;

    for (auto &parked : waited)
    {
        if (!takes(parked.refusal) || left_of(parked.job.until) < std::min(kLeastCallMs, timeout_ms() / 4))
        {
            vain.push_back(std::move(parked));
            continue;
        }

        parked.job.tried.opened = true;
        parked.job.lane = lane;
        ready.push_back(std::move(parked.job));
    }

    {
        std::lock_guard lock(jobs_mutex_);

        if (stopping_)
        {
            return;
        }

        if (!vain.empty())
        {
            vain_[lane] = std::chrono::steady_clock::now();
        }

        jobs_.insert(jobs_.begin(), std::make_move_iterator(ready.begin()), std::make_move_iterator(ready.end()));
    }

    opened_.notify_all();
    wake_.notify_all();

    for (auto &parked : vain)
    {
        give_up(std::move(parked));
    }
}

// Is there a road now that a module lets a call in on
bool Client::takes(const Refusal &refusal)
{
    std::lock_guard lock(lanes_mutex_);
    auto lane = lanes_.find(refusal.lane);
    auto road = lane == lanes_.end() ? nullptr : lane->second.road;

    return road && road->alive() && !road->stale() && road->protocol() != refusal.road && std::ranges::find(refusal.accepted, road->protocol()) != refusal.accepted.end();
}

int Client::left_of(std::chrono::steady_clock::time_point until) const
{
    auto left = std::chrono::duration_cast<std::chrono::milliseconds>(until - std::chrono::steady_clock::now()).count();

    return static_cast<int>(std::clamp<int64_t>(left, 0, timeout_ms()));
}

Result Client::run(http::Pool &pool, const Job &job, std::string &move, Refusal &refusal)
{
    std::string key = job.lane.empty() ? lane_key(job.method, job.params) : job.lane;

    locate(pool);

    Result result = send(pool, key, job.method, job.params, job.token, job.until, job.tried, &refusal);

    if (!refusal.lane.empty())
    {
        return result;
    }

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

// A call takes the open road of its module when there is one, HTTP otherwise. Everything up to until is its time, a road that opens for it included
// With a refusal to fill, a call that needs another road comes back at once and its caller lets it wait
Result Client::send(http::Pool &pool, const std::string &key, const std::string &method, const json &params, const std::string &token,
                    std::chrono::steady_clock::time_point until, Tried tried, Refusal *refusal)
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

    Result result = road ? over_road(*road, method, params, token, tried.opened ? std::max(left_of(until), 1) : 0) : over_http(pool, method, params, token);

    if (road)
    {
        waited_in_vain(key, *road, result);
    }

    // The road broke under the call, over HTTP it goes once more: when it never left whole, or when it changes nothing
    if (road && result.status == 0 && !tried.http && (result.error == "network_error" || (twice && (!road->alive() || road->stale()))))
    {
        tried.http = true;
        return send(pool, key, method, params, token, until, tried, refusal);
    }

    // Nothing was changed, so nothing is unsure
    if (twice && result.error == "connection_lost")
    {
        result.error = "network_error";
    }

    if (result.error != "wrong_connection" || (result.protocol != "websocket" && result.protocol != "webtransport" && result.protocol != "tcp" && result.protocol != "udp"))
    {
        return result;
    }

    // A module that only takes its own connection refused this one, the same call goes once more on the right one
    // A road that stands in for TCP or UDP counts when the module named it, the server lets it in too
    Refusal refused{result.lane.empty() ? key : result.lane, result.protocol, result.browser, road ? road->protocol() : "", result};

    refused.accepted.push_back(result.protocol);

    // Its road broke before it left and the module takes no HTTP: no server ran it, that is what the game has to know
    if (tried.http)
    {
        refused.result = failed("network_error");
    }

    if (tried.opened)
    {
        return refused.result;
    }

    if (!result.browser.empty())
    {
        std::lock_guard lock(lanes_mutex_);

        lanes_[refused.lane].browser = result.browser;
    }

    if (refusal)
    {
        *refusal = std::move(refused);
        return refusal->result;
    }

    // Inside a task there is nothing to come back to, it waits here
    {
        std::unique_lock lock(jobs_mutex_);

        if (want({refused.lane, refused.protocol, refused.road, false}))
        {
            hand_over();
            opened_.wait_until(lock, until, [&] { return stopping_ || std::ranges::find(wishes_, refused.lane, &Wish::lane) == wishes_.end(); });
        }
    }

    if (!takes(refused) || left_of(until) < std::min(kLeastCallMs, timeout_ms() / 4))
    {
        return refused.result;
    }

    tried.opened = true;
    return send(pool, refused.lane, method, params, token, until, tried);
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
Result Client::over_road(Road &road, const std::string &method, const json &params, const std::string &token, int wait_ms)
{
    std::string error;
    auto reply = road.call(method, params, token, error, wait_ms);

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

// Wait while another thread opens the road of a module
void Client::settle(const std::string &key)
{
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms());

    while (!stop_.passed() && std::chrono::steady_clock::now() < deadline)
    {
        {
            std::lock_guard lock(lanes_mutex_);
            auto lane = lanes_.find(key);

            if (lane == lanes_.end() || !lane->second.opening)
            {
                return;
            }
        }

        std::this_thread::sleep_for(std::chrono::milliseconds(10));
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

// The first answer on a road that just opened. The client that ends ends this wait too, like it ends the roads in use
bool Client::answered(const std::shared_ptr<Road> &road, int wait_ms)
{
    {
        std::lock_guard lock(lanes_mutex_);

        if (stopping_)
        {
            return false;
        }

        retired_.push_back(road);
    }

    bool heard = road->answers(wait_ms);
    std::lock_guard lock(lanes_mutex_);

    std::erase_if(retired_, [&road](const auto &waiting) { return waiting.lock() == road; });
    return heard;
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
// answer_ms says how long its first answer may take, 0 when the server gave no answer here either and -1 when it said no or this client can't speak it
// With ML-KEM the public key of a fresh pair goes along, a server that wants one the client didn't know about says which, once
std::shared_ptr<ansekai::link::Link> Client::open_link(http::Pool &pool, const http::Url &url, const std::string &path, json body, bool udp, std::string &exchange, std::string &error, int &answer_ms)
{
    std::optional<kem::Pair> pair;
    json answer;

    answer_ms = -1;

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

        auto began = std::chrono::steady_clock::now();
        auto response = pool.send(url, request, error);

        answer_ms = !response || response->status >= 500 ? 0 : response->status >= 400 ? -1 : first_wait(began, timeout_ms());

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
            answer_ms = -1;
            return nullptr;
        }

        answer["key"] = hex_of(*derived);
    }

    auto session = link::session_of(answer, error);

    if (!session)
    {
        answer_ms = -1;
        return nullptr;
    }

    auto link = std::make_shared<link::Link>(udp, std::move(*session), timeout_ms(), &stop_);

    return link->open(url.host, error) ? link : nullptr;
}

// Where a server takes WebTransport, 0 for one that has none. Asked until it said so once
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

    if (!response || response->status != 200)
    {
        return 0;
    }

    int port = port_of(field_of(read_json(response->body), "webtransport"), "port");
    std::lock_guard lock(lanes_mutex_);

    webtransport_ports_[url.text()] = port;
    return port;
}

// Until when something that fails now rests, what stands in works meanwhile
std::chrono::steady_clock::time_point Client::rested(int times) const
{
    return std::chrono::steady_clock::now() + std::chrono::milliseconds(options_.rest_ms) * times;
}

// Does a connection rest for a module: it failed lately, on this network or under a call of the module. With lanes_mutex_ held
bool Client::resting(const std::string &key, const std::string &mode)
{
    auto rests = [&mode](const auto &failed) {
        auto found = failed.find(mode);

        return found != failed.end() && std::chrono::steady_clock::now() < found->second;
    };

    return rests(failed_) || rests(lanes_[key].failed);
}

// A call had its whole time on a road and nothing at all was heard there. The next road like it may open and fall silent again, so that kind rests for the module
// and no more calls than one a while get lost on it. One that was quiet for long before the call was forgotten, like after a sleep of the device, a new one is fine
// A network that lets a few packets through and then none does it every time, so the rest gets twice as long until one worked for long
void Client::waited_in_vain(const std::string &key, Road &road, const Result &result)
{
    if (result.error != "timeout" || !road.silent() || road.quiet() >= kRested + std::chrono::milliseconds(timeout_ms()) || !road.count_silence())
    {
        return;
    }

    std::lock_guard lock(lanes_mutex_);
    auto &lane = lanes_[key];
    int &silences = lane.silences[road.protocol()];

    silences = road.worked() >= std::chrono::milliseconds(options_.rest_ms) * kWorkedRests ? 1 : std::min(silences + 1, 5);
    lane.failed[road.protocol()] = rested(std::min(1 << (silences - 1), kMostRests));
}

// What can carry a module that asks for a protocol, in the order it is tried. With lanes_mutex_ held
// What stands in when TCP or UDP can't open is what the module named for browsers, in its order: a module that only takes those still lets them in
// WebTransport has the WebSocket behind it, and a server that named nothing gets the WebSocket every module has
std::vector<std::string> Client::ways_of(const std::string &key, const std::string &protocol)
{
    std::vector<std::string> ways = {protocol};
    const auto &named = lanes_[key].browser;

    if ((protocol == "tcp" || protocol == "udp") && !named.empty())
    {
        ways.insert(ways.end(), named.begin(), named.end());
    }
    else if (protocol != "websocket")
    {
        ways.emplace_back("websocket");
    }

    return ways;
}

// The name a connection to a server rests under: what the home doesn't let through is blocked everywhere, a room on another server may have a port of its own that is
std::string Client::way_to(const std::string &mode, const http::Url &server)
{
    std::lock_guard lock(state_);

    return server.host == home_.host ? mode : mode + " " + server.host;
}

// Open one connection for a module, there once the server answered on it: a network that swallows its packets, or a proxy that opens it, would swallow the call too
// there says that the server answered a moment ago
std::shared_ptr<ansekai::Road> Client::open_way(http::Pool &pool, const http::Url &url, const std::string &key, const std::string &mode, bool there, Failure &failure)
{
    bool live = key == "realtime";
    std::string error;

    if (mode == "tcp" || mode == "udp")
    {
        std::string exchange;

        {
            std::lock_guard lock(lanes_mutex_);

            exchange = lanes_[key].exchange;
        }

        int wait = 0;
        auto link = open_link(pool, url, "/api/link/session", {{"module", key}}, mode == "udp", exchange, error, wait);

        {
            std::lock_guard lock(lanes_mutex_);

            lanes_[key].exchange = exchange;
        }

        // The key came over HTTP, only what happens after it is about the link
        failure = wait == 0 ? Failure::Away : wait < 0 ? Failure::Module : Failure::Network;

        if (!link)
        {
            return nullptr;
        }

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

        return answered(link, wait) ? link : nullptr;
    }

    auto began = std::chrono::steady_clock::now();
    auto push = [this, live](const std::string &text) {
        if (live)
        {
            realtime_->push(text);
        }
    };

    // The key of the game goes in the address, a browser can add no header to these
    std::string query = "?key=" + encode(options_.game_key) + "&module=" + encode(key);

    if (mode == "webtransport")
    {
        // It needs TLS
        int port = url.secure ? webtransport_port(pool, url) : 0;
        auto transport = std::make_shared<wt::Transport>(tls_, timeout_ms(), &stop_);

        began = std::chrono::steady_clock::now();
        failure = Failure::Module;

        if (port <= 0)
        {
            return nullptr;
        }

        if (!transport->open(url.host, port, "/api/webtransport" + query, error))
        {
            failure = !unheard(error) ? Failure::Module : there ? Failure::Network : Failure::Away;
            return nullptr;
        }

        failure = Failure::Network;
        transport->listen(push, [this, live, self = transport.get()] {
            if (live)
            {
                road_lost(self);
            }
        });

        return answered(transport, first_wait(began, timeout_ms())) ? transport : nullptr;
    }

    auto socket = std::make_shared<ws::Socket>(tls_, timeout_ms(), &stop_);

    if (!socket->open(url, "/api/socket" + query, error))
    {
        failure = !unheard(error) ? Failure::Module : there ? Failure::Network : Failure::Away;
        return nullptr;
    }

    failure = Failure::Network;
    socket->listen(push, [this, live, self = socket.get()] {
        if (live)
        {
            road_lost(self);
        }
    });

    return answered(socket, first_wait(began, timeout_ms())) ? socket : nullptr;
}

// Open the road a module asks for at the home of the game, or what stands in for it: TCP or UDP with a key over TLS, WebTransport, a WebSocket
// What failed lately goes last, it is asked again only when nothing else opens. A connection the module refused isn't taken for it
// there says that the server answered a moment ago
std::shared_ptr<ansekai::Road> Client::open_lane(http::Pool &pool, const std::string &key, const std::string &protocol, const std::string &refused, bool there)
{
    std::shared_ptr<Road> standing; // What the calls use meanwhile, it stays when nothing better opens
    std::vector<std::string> ways;

    {
        std::lock_guard lock(lanes_mutex_);
        auto &lane = lanes_[key];

        if (lane.opening || stopping_)
        {
            return nullptr;
        }

        standing = lane.road && lane.road->alive() && !lane.road->stale() ? lane.road : nullptr;

        if (standing && standing->protocol() == protocol)
        {
            return standing;
        }

        ways = ways_of(key, protocol);
        std::erase(ways, refused);
        std::ranges::stable_partition(ways, [&](const std::string &mode) { return !resting(key, mode); });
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

    std::shared_ptr<Road> road;

    for (const std::string &mode : ways)
    {
        // The road that stands in already goes on
        if (standing && standing->protocol() == mode)
        {
            return standing;
        }

        Failure failure = Failure::Away;

        road = open_way(pool, url, key, mode, there, failure);

        if (road || stop_.passed())
        {
            break;
        }

        std::lock_guard lock(lanes_mutex_);

        // What the network swallows it swallows for every module, what the server refused to this one the others may have
        if (failure == Failure::Network)
        {
            failed_[mode] = rested();
        }
        else if (failure == Failure::Module || there)
        {
            lanes_[key].failed[mode] = rested();
        }
    }

    if (!road)
    {
        return nullptr;
    }

    std::shared_ptr<Road> old;

    {
        std::lock_guard lock(lanes_mutex_);

        old = std::exchange(lanes_[key].road, road);
        failed_.erase(road->protocol());
        lanes_[key].failed.erase(road->protocol());
    }

    if (old)
    {
        retire(std::move(old));

        // The server sends the changes to the old road, it is told every path again
        if (key == "realtime")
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

    std::shared_ptr<Road> closing;

    {
        std::lock_guard lock(lanes_mutex_);
        auto &lane = lanes_[key];
        std::string here = lane.road && lane.road->alive() ? lane.road->protocol() : "http";

        lane.wanted = protocol;

        // What failed lately isn't tried after every call: the road that stands in stays, and HTTP where all of them rest
        if (protocol != "http" && !lane.opening)
        {
            for (const std::string &mode : ways_of(key, protocol))
            {
                if (mode == here)
                {
                    break;
                }

                if (!resting(key, mode))
                {
                    move = key;
                    break;
                }
            }
        }

        // HTTP can't hear changes, a road that hears keeps what it has
        if (protocol == "http" && lane.road && !lane.held)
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

            // The server knows the player better, like an email that was proven on another device. Nothing happened here, so nobody hears of it
            if (job.session == Session::Me && answer.is_object() && session_.is_object() && text_of(session_, "token") == job.token && answer.value("player", json()).is_object() &&
                session_["player"] != answer["player"])
            {
                session_["player"] = answer["player"];
                storage_.set("session", session_);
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

            hint("storage", result);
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
                Result info = send(pool, lane_key("storage.info", params), "storage.info", params, token(), std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms()), Tried{});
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
                    hint("storage", result);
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
    bool quic = false;    // May a session of WebTransport be opened for it
    bool sockets = false; // And a WebSocket

    {
        std::lock_guard lock(lanes_mutex_);

        road = files_muted_ && std::chrono::steady_clock::now() < *files_muted_ ? "http" : file_road_;
        quic = !resting("storage", "webtransport");
        sockets = !resting("storage", "websocket");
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

    // A session that was quiet for long may be gone without a word, a file isn't given to one that doesn't answer
    auto on_session = [&](const std::shared_ptr<Road> &session, std::string &error) -> std::optional<json> {
        if (session->quiet() > kRested && !session->answers(std::min(timeout_ms(), kAnswerMs)))
        {
            session->shutdown();
            error = "network_error";
            return std::nullopt;
        }

        return session->file(move, error);
    };

    // WebTransport takes a stream of the session of storage, or a session of its own when storage is on another connection
    if (road == "webtransport" && url.secure)
    {
        if (lane && lane->protocol() == "webtransport")
        {
            tries.emplace_back([&](std::string &error) { return on_session(lane, error); });
        }
        else if (quic)
        {
            tries.emplace_back([&](std::string &error) -> std::optional<json> {
                auto session = file_session(pool);

                if (!session)
                {
                    error = "network_error";
                    return std::nullopt;
                }

                return on_session(session, error);
            });
        }
    }

    if ((road == "webtransport" || road == "websocket") && sockets)
    {
        tries.emplace_back([&](std::string &error) { return ws::Socket::send_file(tls_, timeout_ms(), url, move, error); });
    }

    taken = false;

    for (auto &attempt : tries)
    {
        std::string error;
        auto began = std::chrono::steady_clock::now();
        auto reply = attempt(error);

        // A road that broke gives the file to the next one from its first byte, what the game stopped or couldn't read stays stopped
        // An upload that left whole may be a file already, a second one would make another
        if (!reply)
        {
            // A WebSocket nobody answered on rests like the ones of the modules, and what fell silent under a file gets no other one for a while
            if (error == "no_answer")
            {
                std::lock_guard lock(lanes_mutex_);

                failed_["websocket"] = rested();
            }
            else if (error == "timeout" || (error == "network_error" && std::chrono::steady_clock::now() - began >= std::chrono::milliseconds(timeout_ms())))
            {
                std::lock_guard lock(lanes_mutex_);

                files_muted_ = rested();
            }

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
    auto began = std::chrono::steady_clock::now();
    auto transport = std::make_shared<wt::Transport>(tls_, timeout_ms(), &stop_);
    std::string error;
    bool open = port > 0 && transport->open(url.host, port, "/api/webtransport?key=" + encode(options_.game_key) + "&module=storage", error);

    if (open)
    {
        transport->listen([](const std::string &) {}, [] {});
    }

    // An upload that a network swallows may be a file already and can't go another way, so the server is heard first
    if (!open || !answered(transport, first_wait(began, timeout_ms())))
    {
        std::lock_guard lock(lanes_mutex_);

        (open || unheard(error) ? failed_ : lanes_["storage"].failed)["webtransport"] = rested();
        return nullptr;
    }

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
void Client::hint(const std::string &key, const Result &result)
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

        wish(move, wanted);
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
        auto parked = std::ranges::find_if(parked_, [request](const Parked &parked) { return parked.job.id == request; });

        if (queued != jobs_.end())
        {
            waiting = std::move(*queued);
            jobs_.erase(queued);
        }
        else if (parked != parked_.end())
        {
            waiting = std::move(parked->job);
            parked_.erase(parked);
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

            // A template that asks for TCP or UDP gets it with any key exchange and cipher of the server, WebTransport carries the binary format
            // Every room has a WebSocket, it stands in where the network blocks the others. What it blocked lately goes behind the WebSocket
            bool link = (mode == "tcp" || mode == "udp") && kem::supported(exchange) && link::supported(text_of(connection, "encryption"));
            bool quic = mode == "webtransport" && binary && target.secure && port_of(field_of(entry, "webtransport"), "port") > 0;
            std::string way = way_to(mode, target);
            std::vector<std::string> ways = {"websocket"};

            if (link || quic)
            {
                std::lock_guard lock(lanes_mutex_);
                bool rests = std::ranges::any_of(std::vector<std::string>{mode, way}, [this](const std::string &name) { return failed_.contains(name) && std::chrono::steady_clock::now() < failed_[name]; });

                ways.insert(rests ? ways.end() : ways.begin(), mode);
            }

            for (std::size_t turn = 0; turn < ways.size(); turn++)
            {
                // A ticket opens one connection, the next one takes a new one
                if (turn > 0)
                {
                    Result again = rooms_call(pool, "join", {{"room", room_id}});

                    entry = read_json(again.body);

                    if (!again.error.empty() || !entry.is_object())
                    {
                        return failed(again.error.empty() ? "server_error" : again.error);
                    }
                }

                std::string ticket = text_of(entry, "ticket");
                bool joined = false;
                bool opened = false;

                error.clear();

                if (ways[turn] == "websocket")
                {
                    auto socket = std::make_shared<ws::Socket>(tls_, timeout_ms(), &stop_);

                    joined = socket->open(target, "/api/socket?ticket=" + encode(ticket), error) && attempt([&](Room &trying) { return trying.attach(socket, info, error); });
                }
                else if (link)
                {
                    int wait = 0;
                    auto road = open_link(pool, target, "/api/rooms/link", {{"ticket", ticket}}, mode == "udp", exchange, error, wait);

                    opened = wait > 0;
                    joined = road && attempt([&](Room &trying) { return trying.attach(road, info, error); });
                }
                else
                {
                    auto session = std::make_shared<wt::Transport>(tls_, timeout_ms(), &stop_);

                    opened = true;
                    joined = session->open(target.host, port_of(field_of(entry, "webtransport"), "port"), "/api/rooms/webtransport?ticket=" + encode(ticket), error) &&
                             attempt([&](Room &trying) { return trying.attach(session, info, error); });
                }

                if (joined)
                {
                    return Result{};
                }

                // Nobody was heard on it: the next room doesn't pay for finding that out again
                if (opened && unheard(error) && !stop_.passed())
                {
                    std::lock_guard lock(lanes_mutex_);

                    failed_[way] = rested();
                }
            }

            return failed(error.empty() ? "network_error" : error);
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
