#include "client.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <map>
#include <set>
#include <utility>

/**
 * Usings
 */
using anteiku::Client;
using anteiku::Result;
using json = nlohmann::json;

/**
 * Constants
 */
constexpr int kMaxThreads = 16;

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
    };

    // Methods only a connection that stays open carries
    const std::set<std::string> kLiveOnly = {"realtime.subscribe", "realtime.unsubscribe", "realtime.ping"};

    std::string text_of(const json &value, const char *name)
    {
        auto found = value.find(name);

        return found != value.end() && found->is_string() ? found->get<std::string>() : "";
    }

    Result failed(const std::string &error)
    {
        Result result;

        result.error = error;
        return result;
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

    std::string module_of(const std::string &method)
    {
        return method.substr(0, method.find('.'));
    }
} // namespace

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

    // A home and a session from an earlier run of the game
    auto saved = storage_.get("home");

    if (auto home = saved.is_string() ? http::Url::parse(saved.get<std::string>()) : std::nullopt)
    {
        home_ = *home;
        located_ = true;
    }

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
    {
        std::lock_guard lock(jobs_mutex_);

        stopping_ = true;
        jobs_.clear();
    }

    // The sockets close first, so calls that wait on them end at once instead of at their timeout
    std::vector<std::shared_ptr<ws::Socket>> sockets;

    {
        std::lock_guard lock(lanes_mutex_);

        for (auto &[key, lane] : lanes_)
        {
            if (lane.socket)
            {
                sockets.push_back(std::move(lane.socket));
            }
        }
    }

    for (auto &socket : sockets)
    {
        socket->close();
    }

    if (realtime_)
    {
        realtime_->stop();
    }

    wake_.notify_all();

    for (auto &thread : threads_)
    {
        thread.join();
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

    Job job{0, method, std::move(params), session, "", std::move(done)};
    bool signed_out = false;

    {
        std::lock_guard lock(state_);

        job.token = session_.is_object() ? text_of(session_, "token") : "";

        // Signing out leaves the device at once, even when the server can't hear it
        if (session == Session::End)
        {
            signed_out = session_.is_object();
            session_ = nullptr;
            storage_.set("session", nullptr);
        }
    }

    if (signed_out)
    {
        realtime_->signed_in_changed();
    }

    {
        std::lock_guard lock(jobs_mutex_);

        if (stopping_)
        {
            return 0;
        }

        job.id = next_id_++;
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
    std::deque<std::function<void()>> ready;

    {
        std::lock_guard lock(finished_mutex_);

        ready.swap(finished_);
    }

    for (auto &callback : ready)
    {
        callback();
    }

    return static_cast<int>(ready.size());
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

    return lane != lanes_.end() && lane->second.socket && lane->second.socket->alive() ? "websocket" : "http";
}

anteiku::Realtime &Client::realtime()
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

const anteiku::tls::Config &Client::tls() const
{
    return tls_;
}

int Client::timeout_ms() const
{
    return std::max(options_.timeout_ms, 1);
}

// The realtime module keeps its road on a WebSocket while it hears, whatever the module asks for
Result Client::live_call(http::Pool &pool, const std::string &method, const json &params)
{
    std::shared_ptr<ws::Socket> socket;
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms());

    while (true)
    {
        {
            std::lock_guard lock(lanes_mutex_);
            auto &lane = lanes_["realtime"];

            lane.held = true;

            if (lane.socket && lane.socket->alive())
            {
                socket = lane.socket;
            }

            // Another thread moves the road right now, its socket is soon there
            if (socket || !lane.opening || std::chrono::steady_clock::now() > deadline)
            {
                break;
            }
        }

        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }

    if (!socket && !(socket = open_lane(pool, "realtime")))
    {
        return failed("network_error");
    }

    return over_socket(*socket, method, params, token());
}

void Client::release_live()
{
    std::shared_ptr<ws::Socket> closing;

    {
        std::lock_guard lock(lanes_mutex_);
        auto &lane = lanes_["realtime"];

        lane.held = false;

        if (lane.wanted != "websocket")
        {
            closing = std::move(lane.socket);
        }
    }

    if (closing)
    {
        closing->close();
    }
}

// One thread of the client: it takes calls until the client stops, its connections stay open between them
void Client::work()
{
    http::Pool pool(tls_, timeout_ms());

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
        Result result = run(pool, job, move);

        after(job, result);
        finish(job, std::move(result));

        // The server asked for a WebSocket, the next calls of that road take it once it is open
        if (!move.empty())
        {
            open_lane(pool, move);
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

    if (result.status != 0)
    {
        follow(result.lane.empty() ? module_of(job.method) : result.lane, result.protocol, move);
    }

    return result;
}

// A call takes the WebSocket of its road when there is one, HTTP otherwise
Result Client::send(http::Pool &pool, const std::string &key, const std::string &method, const json &params, const std::string &token, bool again)
{
    auto socket = socket_of(key);
    Result result = socket ? over_socket(*socket, method, params, token) : over_http(pool, method, params, token);

    // The socket broke under the call, the road is HTTP again and the call goes there once
    if (socket && !socket->alive() && result.status == 0 && !again)
    {
        return send(pool, key, method, params, token, true);
    }

    // A module that only takes its own connection refused this one, the same call goes once more on the right one
    if (result.error == "wrong_connection" && result.protocol == "websocket" && !again)
    {
        std::string target = result.lane.empty() ? key : result.lane;

        if (open_lane(pool, target))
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

    bool post = std::string(route->second.verb) == "POST";
    json body = params.is_object() ? params : json::object();

    return request(pool, route->second.verb, route->second.path, post ? &body : nullptr, token);
}

// Every call to the server goes through here, it follows the game to the server that holds it
Result Client::request(http::Pool &pool, const std::string &verb, const std::string &path, const json *body, const std::string &token, bool again)
{
    http::Url url;

    {
        std::lock_guard lock(state_);

        url = home_;
    }

    http::Request request{verb, path, {{"X-Anteiku-Key", options_.game_key}}, ""};

    if (body)
    {
        request.headers.emplace_back("Content-Type", "application/json");
        request.body = body->dump();
    }

    if (!token.empty())
    {
        request.headers.emplace_back("Authorization", "Bearer " + token);
    }

    std::string error;
    auto response = pool.send(url, request, error);

    if (!response)
    {
        // A remembered home that doesn't answer may be a stale note, the address the game was given knows the new one
        if (!again && forget_home())
        {
            locate(pool);
            return this->request(pool, verb, path, body, token, true);
        }

        return failed(error);
    }

    Result result;
    json answer = json::parse(response->body, nullptr, false);
    auto protocol = response->header("x-anteiku-protocol");

    result.status = response->status;
    result.lane = response->header("x-anteiku-lane");

    if (protocol == "http" || protocol == "websocket" || protocol == "webtransport" || protocol == "tcp" || protocol == "udp")
    {
        result.protocol = protocol;
    }

    // The game lives on another server, the call goes there once
    if (response->status == 421 && !again)
    {
        if (auto home = http::Url::parse(text_of(answer, "home")))
        {
            {
                std::lock_guard lock(state_);

                home_ = *home;
                located_ = true;
            }

            storage_.set("home", home->text());
            return this->request(pool, verb, path, body, token, true);
        }
    }

    if (response->status >= 400)
    {
        result.error = answer.is_object() && !text_of(answer, "error").empty() ? text_of(answer, "error") : "server_error";

        if (answer.is_object() && answer.contains("retryAfter") && answer["retryAfter"].is_number_integer())
        {
            result.retry_after = answer["retryAfter"].get<int>();
        }
    }

    result.body = answer.is_discarded() || response->body.empty() ? "null" : response->body;
    return result;
}

// The reply on a socket is the same answer as over HTTP, with the wishes of the module inside it
Result Client::over_socket(ws::Socket &socket, const std::string &method, const json &params, const std::string &token)
{
    std::string error;
    auto reply = socket.call(method, params, token, error);

    if (!reply)
    {
        return failed(error);
    }

    Result result;
    json body = reply->value("body", json());

    result.status = reply->value("status", 0);
    result.body = body.dump();
    result.protocol = text_of(*reply, "protocol");
    result.lane = text_of(*reply, "lane");

    if (result.status >= 400)
    {
        result.error = body.is_object() && !text_of(body, "error").empty() ? text_of(body, "error") : "server_error";

        if (body.is_object() && body.contains("retryAfter") && body["retryAfter"].is_number_integer())
        {
            result.retry_after = body["retryAfter"].get<int>();
        }
    }

    return result;
}

std::shared_ptr<anteiku::ws::Socket> Client::socket_of(const std::string &key)
{
    std::shared_ptr<ws::Socket> dead;
    std::shared_ptr<ws::Socket> socket;

    {
        std::lock_guard lock(lanes_mutex_);
        auto lane = lanes_.find(key);

        if (lane == lanes_.end() || !lane->second.socket)
        {
            return nullptr;
        }

        // A socket that broke is let go here, never on its own thread
        if (!lane->second.socket->alive())
        {
            dead = std::move(lane->second.socket);
        }
        else
        {
            socket = lane->second.socket;
        }
    }

    return socket;
}

// Open the WebSocket of a road at the home of the game, the address carries the key because a browser can't add headers
std::shared_ptr<anteiku::ws::Socket> Client::open_lane(http::Pool &pool, const std::string &key)
{
    {
        std::lock_guard lock(lanes_mutex_);
        auto &lane = lanes_[key];

        if (lane.opening || stopping_)
        {
            return nullptr;
        }

        if (lane.socket && lane.socket->alive())
        {
            return lane.socket;
        }

        lane.opening = true;
    }

    locate(pool);

    http::Url url;

    {
        std::lock_guard lock(state_);

        url = home_;
    }

    auto socket = std::make_shared<ws::Socket>(tls_, timeout_ms());
    std::string error;
    bool opened = socket->open(url, "/api/socket?key=" + encode(options_.game_key) + "&module=" + encode(key), error);

    if (opened)
    {
        bool live = key == "realtime";

        socket->listen(
            [this, live](const std::string &text) {
                if (live)
                {
                    realtime_->push(text);
                }
            },
            [this, live] {
                if (live)
                {
                    realtime_->lost();
                }
            });
    }

    std::shared_ptr<ws::Socket> old;

    {
        std::lock_guard lock(lanes_mutex_);
        auto &lane = lanes_[key];

        lane.opening = false;

        if (opened)
        {
            old = std::exchange(lane.socket, socket);
        }
    }

    if (old)
    {
        old->close();
    }

    return opened ? socket : nullptr;
}

// A module said which connection it wants, a WebSocket is opened after the answer reached the game
void Client::follow(const std::string &key, const std::string &protocol, std::string &move)
{
    if (protocol.empty())
    {
        return;
    }

    std::shared_ptr<ws::Socket> closing;

    {
        std::lock_guard lock(lanes_mutex_);
        auto &lane = lanes_[key];
        bool open = lane.socket && lane.socket->alive();

        lane.wanted = protocol;

        if (protocol == "websocket" && !open && !lane.opening)
        {
            move = key;
        }

        // HTTP can't hear changes, a road that hears keeps its socket
        if (protocol == "http" && lane.socket && !lane.held)
        {
            closing = std::move(lane.socket);
        }
    }

    if (closing)
    {
        closing->close();
    }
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

// Every game lives on one server for life, the client asks once where and remembers it on the device
void Client::locate(http::Pool &pool)
{
    std::lock_guard asking(locating_);
    http::Url origin;

    {
        std::lock_guard lock(state_);

        if (located_)
        {
            return;
        }

        origin = origin_;
    }

    std::string error;
    auto response = pool.send(origin, {"GET", "/api/network/home", {{"X-Anteiku-Key", options_.game_key}}, ""}, error);
    json answer = response && response->status == 200 ? json::parse(response->body, nullptr, false) : json();
    auto home = http::Url::parse(text_of(answer.is_object() ? answer : json::object(), "home"));

    // A server from before networks or one that is down: the calls stay on the address the game was given
    {
        std::lock_guard lock(state_);

        if (home)
        {
            home_ = *home;
        }

        located_ = true;
    }

    if (home)
    {
        storage_.set("home", home->text());
    }
}

bool Client::forget_home()
{
    {
        std::lock_guard lock(state_);

        if (home_.text() == origin_.text())
        {
            return false;
        }

        home_ = origin_;
        located_ = false;
    }

    storage_.set("home", nullptr);
    return true;
}

// What a call changes in the session on this device
void Client::after(const Job &job, Result &result)
{
    bool changed = false;

    {
        std::lock_guard lock(state_);

        if (result.error.empty())
        {
            json answer = json::parse(result.body, nullptr, false);

            if (job.session == Session::Start && answer.is_object() && !text_of(answer, "token").empty())
            {
                session_ = {{"token", answer["token"]}, {"player", answer.value("player", json())}, {"expiresAt", answer.value("expiresAt", json())}};
                storage_.set("session", session_);
                changed = true;
            }

            if (job.session == Session::Upgrade && answer.is_object() && session_.is_object() && answer.contains("player"))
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
}

void Client::finish(Job &job, Result result)
{
    result.request = job.id;
    later([done = std::move(job.done), result = std::move(result)] {
        if (done)
        {
            done(result);
        }
    });
}
