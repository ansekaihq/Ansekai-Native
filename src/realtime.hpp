#pragma once

#include "http.hpp"

#include <nlohmann/json.hpp>

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>

namespace ansekai
{
    class Client;

    // A value at a path that changed, value is JSON and "null" when the path was deleted
    struct Change
    {
        uint64_t subscription = 0;
        std::string path;
        std::string value = "null";
        bool deleted = false;
        int64_t revision = 0;
    };

    using Listener = std::function<void(const Change &)>;

    // The Realtime Database as a game hears it: what is at a path now and every change after, on a WebSocket of its own
    class Realtime
    {
    public:
        explicit Realtime(Client &client);

        // Destructor
        ~Realtime();

        Realtime(const Realtime &) = delete;
        Realtime &operator=(const Realtime &) = delete;

        // Hear a path and everything under it, the empty path hears the whole game
        uint64_t subscribe(const std::string &path, Listener listener);

        void unsubscribe(uint64_t id);

        // A change the server sent on the socket
        void push(const std::string &text);

        // The socket ended, the realtime thread connects again
        void lost();

        // A sign in or a sign out changes what this client may hear
        void signed_in_changed();

        // Another road took over, the server doesn't know on it what this client hears
        void moved();

        void stop();

    private:
        using Clock = std::chrono::steady_clock;

        // The newest a listener heard of a path
        struct Seen
        {
            int64_t revision = 0;
            bool deleted = false;
        };

        // What the game hears a path with. Each one knows for itself what it heard: another one on the same path starts with what is there now
        struct Heard
        {
            std::string path;
            Listener listener;
            std::map<std::string, Seen> seen; // A change can come twice
        };

        void loop();
        bool round(http::Pool &pool);
        bool connect(http::Pool &pool);
        bool watch(http::Pool &pool, const std::string &path);
        bool ping(http::Pool &pool);
        void deliver(const nlohmann::json &change);
        void failed();
        void again();

        Client &client_;
        std::thread thread_;
        std::mutex mutex_;
        std::condition_variable wake_;
        bool stopping_ = false;

        std::map<uint64_t, Heard> listeners_;
        std::map<std::string, int64_t> known_; // The revision up to which nothing of a watched path is missing, each path has its own
        std::set<std::string> fresh_;     // Paths the server doesn't hear yet
        std::set<std::string> forgotten_; // Paths nobody hears anymore
        bool connected_ = false;
        std::optional<Clock::time_point> worked_; // When the first path of this connection was heard, empty before that
        bool refresh_ = false;
        Clock::time_point next_ping_;
        Clock::time_point retry_at_;
        int retry_ms_;
        uint64_t next_id_ = 1;
    };
} // namespace ansekai
