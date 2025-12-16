#include "client.hpp"

#include <algorithm>
#include <map>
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

    {
        std::lock_guard lock(state_);

        job.token = session_.is_object() ? text_of(session_, "token") : "";

        // Signing out leaves the device at once, even when the server can't hear it
        if (session == Session::End)
        {
            session_ = nullptr;
            storage_.set("session", nullptr);
        }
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
 * Run the callbacks of the calls that ended
 */
int Client::poll()
{
    std::deque<std::pair<Done, Result>> ready;

    {
        std::lock_guard lock(finished_mutex_);

        ready.swap(finished_);
    }

    for (auto &[done, result] : ready)
    {
        if (done)
        {
            done(result);
        }
    }

    return static_cast<int>(ready.size());
}

std::string Client::player()
{
    std::lock_guard lock(state_);

    return session_.is_object() && session_.contains("player") ? session_["player"].dump() : "";
}

const std::string &Client::problem() const
{
    return problem_;
}

// One thread of the client: it takes calls until the client stops, its connections stay open between them
void Client::work()
{
    http::Pool pool(tls_, std::max(options_.timeout_ms, 1));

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

        Result result = run(pool, job);

        after(job, result);
        finish(job, std::move(result));
    }
}

Result Client::run(http::Pool &pool, const Job &job)
{
    auto route = kRoutes.find(job.method);

    if (route == kRoutes.end())
    {
        return failed("unknown_method");
    }

    locate(pool);

    bool post = std::string(route->second.verb) == "POST";
    json body = job.params.is_object() ? job.params : json::object();

    return request(pool, route->second.verb, route->second.path, post ? &body : nullptr, job.token);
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

    if (protocol == "websocket" || protocol == "webtransport" || protocol == "tcp" || protocol == "udp")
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
    std::lock_guard lock(state_);

    if (result.error.empty())
    {
        json answer = json::parse(result.body, nullptr, false);

        if (job.session == Session::Start && answer.is_object() && !text_of(answer, "token").empty())
        {
            session_ = {{"token", answer["token"]}, {"player", answer.value("player", json())}, {"expiresAt", answer.value("expiresAt", json())}};
            storage_.set("session", session_);
        }

        if (job.session == Session::Upgrade && answer.is_object() && session_.is_object() && answer.contains("player"))
        {
            session_["player"] = answer["player"];
            storage_.set("session", session_);
        }

        return;
    }

    // The server ended the session, it is gone from the device too unless a new one came meanwhile
    if ((result.error == "not_signed_in" || result.error == "token_expired") && session_.is_object() && text_of(session_, "token") == job.token)
    {
        session_ = nullptr;
        storage_.set("session", nullptr);
    }

    // Asking who is signed in when nobody is gets nobody, only a session that ran out is an error
    if (job.session == Session::Me && result.error == "not_signed_in")
    {
        result.error.clear();
        result.body = R"({"player":null})";
    }
}

void Client::finish(Job &job, Result result)
{
    result.request = job.id;

    std::lock_guard lock(finished_mutex_);

    finished_.emplace_back(std::move(job.done), std::move(result));
}
