#pragma once

#include "http.hpp"
#include "storage.hpp"
#include "tls.hpp"

#include <nlohmann/json.hpp>

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace anteiku
{
    struct Options
    {
        std::string url;
        std::string game_key;
        std::string storage_path;
        int timeout_ms = 10000;
        int threads = 3;
        std::string ca_pem;
        bool insecure_tls = false;
    };

    // How a call ended
    struct Result
    {
        uint64_t request = 0;
        int status = 0;
        std::string error; // Empty on success
        int retry_after = 0;
        std::string body = "null";
        std::string protocol; // The connection the module asks for, empty when HTTP is right
    };

    using Done = std::function<void(const Result &)>;

    // What the calls of auth do with the session besides calling
    enum class Session
    {
        None,
        Start,   // register, login and guest: the answer is a new session
        Upgrade, // the guest got an email, the player in the session changes
        End,     // logout: the session is gone at once, the server hears it after
        Me,      // me: nobody signed in is an answer, not a call
    };

    // One game on one server, every call goes out on the threads of the client and comes back through poll
    class Client
    {
    public:
        explicit Client(Options options);

        // Destructor
        ~Client();

        Client(const Client &) = delete;
        Client &operator=(const Client &) = delete;

        // Start a call, 0 when it can't start
        uint64_t call(const std::string &method, nlohmann::json params, Session session, Done done);

        // Run the callbacks of the calls that ended on this thread
        int poll();

        // The signed in player as JSON, empty when nobody is
        std::string player();

        // Why the client can't work, empty when it can
        const std::string &problem() const;

    private:
        struct Job
        {
            uint64_t id;
            std::string method;
            nlohmann::json params;
            Session session;
            std::string token;
            Done done;
        };

        void work();
        Result run(http::Pool &pool, const Job &job);
        Result request(http::Pool &pool, const std::string &verb, const std::string &path, const nlohmann::json *body, const std::string &token, bool again = false);
        void locate(http::Pool &pool);
        bool forget_home();
        void after(const Job &job, Result &result);
        void finish(Job &job, Result result);

        Options options_;
        http::Url origin_;
        http::Url home_;
        bool located_ = false;
        Storage storage_;
        tls::Config tls_;
        std::string problem_;
        nlohmann::json session_; // {"token", "player", "expiresAt"} or null
        std::mutex state_;       // Guards the home and the session
        std::mutex locating_;    // One thread asks where the game lives, the others wait for its answer

        std::deque<Job> jobs_;
        std::mutex jobs_mutex_;
        std::condition_variable wake_;
        bool stopping_ = false;
        uint64_t next_id_ = 1;

        std::deque<std::pair<Done, Result>> finished_;
        std::mutex finished_mutex_;

        std::vector<std::thread> threads_;
    };
} // namespace anteiku
