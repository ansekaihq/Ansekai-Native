#include "realtime.hpp"

#include "client.hpp"
#include "fields.hpp"

#include <algorithm>
#include <random>
#include <vector>

/**
 * Usings
 */
using ansekai::Realtime;
using json = nlohmann::json;

/**
 * Constants
 */
constexpr std::chrono::seconds kPing(20);
constexpr std::chrono::seconds kUdpPing(5); // A lost change has no other way to show up, and a router forgets a quiet road
constexpr int kFirstRetryMs = 1000;
constexpr int kLastRetryMs = 30000;
constexpr std::chrono::seconds kSteady(10); // A connection that carried what the game hears for this long was a good one, the wait after it is short again

namespace
{
    // Is the path the watched one or under it, the empty path watches everything
    bool covers(const std::string &watched, const std::string &path)
    {
        return watched.empty() || path == watched || (path.size() > watched.size() && path.compare(0, watched.size(), watched) == 0 && path[watched.size()] == '/');
    }

    // Without an answer the road is gone, however it ended, a refusal comes from a server that works
    bool gone(const ansekai::Result &result)
    {
        return result.error == "network_error" || result.error == "timeout" || result.error == "connection_lost";
    }

    json body_of(const ansekai::Result &result)
    {
        json body = ansekai::read_json(result.body);

        return body.is_object() ? body : json::object();
    }
} // namespace

/**
 * Constructor
 */
Realtime::Realtime(Client &client) : client_(client), retry_ms_(kFirstRetryMs)
{
}

/**
 * Destructor
 */
Realtime::~Realtime()
{
    stop();
}

void Realtime::stop()
{
    {
        std::lock_guard lock(mutex_);

        stopping_ = true;
    }

    wake_.notify_all();

    if (thread_.joinable())
    {
        thread_.join();
    }
}

/**
 * Hear a path
 */
uint64_t Realtime::subscribe(const std::string &path, Listener listener)
{
    // A path that isn't UTF-8 throws here, on the thread that asked, it would break every round later
    json(path).dump();

    std::lock_guard lock(mutex_);

    if (stopping_)
    {
        return 0;
    }

    uint64_t id = next_id_++;

    listeners_[id] = {path, std::move(listener), {}};
    fresh_.insert(path);
    forgotten_.erase(path);

    // The thread starts with the first listener, a game that never hears changes never has it
    if (!thread_.joinable())
    {
        retry_at_ = Clock::now();
        thread_ = std::thread([this] { loop(); });
    }

    wake_.notify_all();
    return id;
}

void Realtime::unsubscribe(uint64_t id)
{
    std::lock_guard lock(mutex_);
    auto found = listeners_.find(id);

    if (found == listeners_.end())
    {
        return;
    }

    std::string path = found->second.path;

    listeners_.erase(found);

    bool heard = std::any_of(listeners_.begin(), listeners_.end(), [&path](const auto &entry) { return entry.second.path == path; });

    if (!heard)
    {
        known_.erase(path);
        fresh_.erase(path);
        forgotten_.insert(path);
    }

    wake_.notify_all();
}

void Realtime::push(const std::string &text)
{
    json message = read_json(text);

    if (text_of(message, "event") == "realtime")
    {
        deliver(message);
    }
}

void Realtime::lost()
{
    std::lock_guard lock(mutex_);

    if (connected_)
    {
        again();
    }

    wake_.notify_all();
}

void Realtime::signed_in_changed()
{
    std::lock_guard lock(mutex_);

    refresh_ = true;
    wake_.notify_all();
}

// Another road took over: it hears every path again, and how soon it is pinged depends on what it is
void Realtime::moved()
{
    auto every = client_.protocol_of("realtime") == "udp" ? kUdpPing : kPing;
    std::lock_guard lock(mutex_);

    next_ping_ = Clock::now() + every;
    refresh_ = true;
    wake_.notify_all();
}

// The thread of the realtime module, until the client stops
void Realtime::loop()
{
    http::Pool pool(client_.tls(), client_.timeout_ms(), client_.stop());
    bool running = true;

    while (running)
    {
        // An answer that isn't what it should be ends this round, the next one connects again
        try
        {
            running = round(pool);
        }
        catch (const std::exception &)
        {
            failed();
        }
    }
}

// One round: it connects, tells the server what to hear, pings and catches up, never holding its lock while it calls, false when it should stop
bool Realtime::round(http::Pool &pool)
{
    std::vector<std::string> watch_now;
    std::vector<std::string> forget_now;
    bool connect_now = false;
    bool ping_now = false;
    bool release = false;

    {
        std::unique_lock lock(mutex_);
        auto now = Clock::now();
        // Nobody listening waits for a listener, nothing else has a time
        auto deadline = listeners_.empty() ? now + std::chrono::hours(1) : connected_ ? next_ping_ : retry_at_;

        wake_.wait_until(lock, std::max(deadline, now + std::chrono::milliseconds(1)), [this] {
            return stopping_ || !forgotten_.empty() || (connected_ && (!fresh_.empty() || refresh_)) || (!connected_ && !listeners_.empty() && Clock::now() >= retry_at_);
        });

        if (stopping_)
        {
            return false;
        }

        now = Clock::now();

        if (listeners_.empty())
        {
            // Nobody hears anything: the road goes back to HTTP and what this client knew is forgotten
            release = connected_;
            connected_ = false;
            known_.clear();
            fresh_.clear();
            forgotten_.clear();
        }
        else if (!connected_)
        {
            connect_now = now >= retry_at_;
        }
        else
        {
            if (refresh_)
            {
                for (const auto &[id, entry] : listeners_)
                {
                    fresh_.insert(entry.path);
                }

                refresh_ = false;
            }

            watch_now.assign(fresh_.begin(), fresh_.end());
            forget_now.assign(forgotten_.begin(), forgotten_.end());
            fresh_.clear();
            forgotten_.clear();
            ping_now = now >= next_ping_;
        }
    }

    if (release)
    {
        client_.release_live();
        return true;
    }

    if (connect_now)
    {
        if (!connect(pool))
        {
            failed();
        }

        return true;
    }

    bool fine = true;

    for (const auto &path : forget_now)
    {
        fine = fine && !gone(client_.live_call(pool, "realtime.unsubscribe", {{"path", path}}));
    }

    for (const auto &path : watch_now)
    {
        fine = fine && watch(pool, path);
    }

    if (fine && ping_now)
    {
        fine = ping(pool);
    }

    if (!fine)
    {
        failed();
    }

    return true;
}

// Open the road and tell the server every path again, what changed while away shows up as changes
bool Realtime::connect(http::Pool &pool)
{
    if (gone(client_.live_call(pool, "realtime.ping", json::object(), true)))
    {
        return false;
    }

    auto every = client_.protocol_of("realtime") == "udp" ? kUdpPing : kPing;
    std::lock_guard lock(mutex_);

    connected_ = true;
    worked_.reset();
    next_ping_ = Clock::now() + every;

    for (const auto &[id, entry] : listeners_)
    {
        fresh_.insert(entry.path);
    }

    wake_.notify_all();
    return true;
}

// A call without an answer: the road is gone, unless it told so itself already
void Realtime::failed()
{
    std::lock_guard lock(mutex_);

    if (connected_ || Clock::now() >= retry_at_)
    {
        again();
    }
}

// Waits longer every time, a server that comes back isn't hit by every client at once and one that lets each connection go isn't asked without an end
// Only a connection that worked for a while starts the wait over
void Realtime::again()
{
    static thread_local std::mt19937 random{std::random_device{}()};

    if (worked_ && Clock::now() - *worked_ >= kSteady)
    {
        retry_ms_ = kFirstRetryMs;
    }

    connected_ = false;
    worked_.reset();
    retry_at_ = Clock::now() + std::chrono::milliseconds(static_cast<int>(retry_ms_ * std::uniform_real_distribution<double>(0.5, 1.0)(random)));
    retry_ms_ = std::min(retry_ms_ * 2, kLastRetryMs);
}

// Tell the server to send the changes of a path, and show what is there now
bool Realtime::watch(http::Pool &pool, const std::string &path)
{
    auto answer = client_.live_call(pool, "realtime.subscribe", {{"path", path}});

    if (!answer.error.empty())
    {
        return !gone(answer);
    }

    {
        std::lock_guard lock(mutex_);

        if (connected_ && !worked_)
        {
            worked_ = Clock::now();
        }
    }

    json page = body_of(answer);
    int64_t revision = whole_of(page, "revision");
    std::set<std::string> present;

    while (true)
    {
        for (const auto &node : field_of(page, "entries"))
        {
            std::string at = text_of(node, "path");

            present.insert(at);
            deliver({{"path", at}, {"value", field_of(node, "value")}, {"deleted", false}, {"revision", whole_of(node, "version")}});
        }

        if (!page.contains("next") || !page["next"].is_string())
        {
            break;
        }

        auto more = client_.live_call(pool, "realtime.list", {{"path", path}, {"after", page["next"]}});

        if (!more.error.empty())
        {
            return !gone(more);
        }

        page = body_of(more);
    }

    // What a listener knew and the server doesn't have anymore was deleted while it was away
    std::set<std::string> gone;

    {
        std::lock_guard lock(mutex_);

        for (const auto &[id, entry] : listeners_)
        {
            for (const auto &[known, seen] : entry.seen)
            {
                if (!seen.deleted && covers(path, known) && !present.contains(known))
                {
                    gone.insert(known);
                }
            }
        }

        // The game may have stopped it meanwhile
        if (std::any_of(listeners_.begin(), listeners_.end(), [&path](const auto &entry) { return entry.second.path == path; }))
        {
            known_[path] = revision;
        }
    }

    for (const auto &known : gone)
    {
        deliver({{"path", known}, {"value", nullptr}, {"deleted", true}, {"revision", revision}});
    }

    return true;
}

// Keeps the player fresh on the server, and finds changes that never came
bool Realtime::ping(http::Pool &pool)
{
    auto every = client_.protocol_of("realtime") == "udp" ? kUdpPing : kPing;

    {
        std::lock_guard lock(mutex_);

        next_ping_ = Clock::now() + every;
    }

    auto answer = client_.live_call(pool, "realtime.ping", json::object());

    if (!answer.error.empty())
    {
        return !gone(answer);
    }

    int64_t revision = whole_of(body_of(answer), "revision");
    int64_t known = revision;

    // A path that was asked for later knows more than an older one may have missed, the oldest counts
    {
        std::lock_guard lock(mutex_);

        for (const auto &[path, heard] : known_)
        {
            // A game that started again counts from the beginning, what was heard before says nothing about it
            if (heard > revision)
            {
                for (auto &[id, entry] : listeners_)
                {
                    entry.seen.clear();
                }

                refresh_ = true;
                return true;
            }

            known = std::min(known, heard);
        }
    }

    if (revision == known)
    {
        return true;
    }

    auto missed = client_.live_call(pool, "realtime.sync", {{"since", known}});

    if (!missed.error.empty())
    {
        return !gone(missed);
    }

    json changes = body_of(missed);

    // Too much was missed, the server asks for every path again
    if (flag_of(changes, "reset"))
    {
        signed_in_changed();
        return true;
    }

    for (const auto &change : field_of(changes, "changes"))
    {
        deliver(change);
    }

    std::lock_guard lock(mutex_);

    for (auto &[path, heard] : known_)
    {
        heard = std::max(heard, whole_of(changes, "revision", revision));
    }

    return true;
}

// A change reaches every listener whose path covers it once, on the thread that polls
void Realtime::deliver(const json &change)
{
    std::string path = text_of(change, "path");
    int64_t revision = whole_of(change, "revision");
    std::vector<uint64_t> hearing;

    {
        std::lock_guard lock(mutex_);

        for (auto &[id, entry] : listeners_)
        {
            if (!covers(entry.path, path))
            {
                continue;
            }

            Seen &seen = entry.seen[path];

            if (seen.revision < revision)
            {
                seen = {revision, flag_of(change, "deleted")};
                hearing.push_back(id);
            }
        }
    }

    if (hearing.empty())
    {
        return;
    }

    Change heard;

    heard.path = path;
    heard.deleted = flag_of(change, "deleted");
    heard.value = heard.deleted ? "null" : write_json(field_of(change, "value"));
    heard.revision = revision;

    for (uint64_t id : hearing)
    {
        client_.later([this, id, heard]() mutable {
            Listener listener;

            {
                std::lock_guard lock(mutex_);
                auto found = listeners_.find(id);

                // A listener that stopped before the game polled hears nothing more
                if (found == listeners_.end())
                {
                    return;
                }

                listener = found->second.listener;
            }

            heard.subscription = id;
            listener(heard);
        });
    }
}
