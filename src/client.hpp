#pragma once

#include "http.hpp"
#include "link.hpp"
#include "realtime.hpp"
#include "rooms.hpp"
#include "storage.hpp"
#include "tls.hpp"
#include "websocket.hpp"
#include "webtransport.hpp"

#include <nlohmann/json.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace ansekai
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
        std::string sdk = "native"; // Told to the server in X-Ansekai-SDK with the version
        int rest_ms = 60 * 1000;    // A connection that failed or fell silent is tried again after this, the tests don't wait that long
    };

    // How a call ended
    struct Result
    {
        uint64_t request = 0;
        int status = 0;
        std::string error; // Empty on success
        int retry_after = 0;
        std::string body = "null";
        std::string protocol; // The connection the module asks for, empty when the one in use is right
        std::string lane;     // The road of its own the server named for this call, empty for the road of its module
        std::vector<std::string> browser; // What stands in when its TCP or UDP can't open, in order: webtransport, websocket
        std::string files;                // Where the bytes of files go, said by every call of storage: http, websocket or webtransport
        std::string etag;                 // Of an answer that can be asked for again with If-None-Match, without its quotes
    };

    using Done = std::function<void(const Result &)>;

    // Why the signed in player changed
    enum class SessionChange
    {
        SignedIn = 1,  // register, login or guest gave a session
        SignedOut = 2, // the game logged out
        Ended = 3,     // the server ended it: not_signed_in or token_expired
        Upgraded = 4,  // the guest got an email, or an email was proven or changed, the player is the same one
    };

    // player is the JSON of the signed in player, empty when nobody is, error says why the server ended it
    using SessionListener = std::function<void(SessionChange change, const std::string &player, const std::string &error)>;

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

        // Run the callbacks of the calls that ended and of the changes that came, on this thread
        // A callback may close the client, what still waits then is dropped
        int poll();

        // No callback runs anymore, the threads end with the destructor
        void close();

        // The signed in player as JSON, empty when nobody is
        std::string player();

        // Hear every change of the signed in player through poll, an empty listener stops it
        void on_session(SessionListener listener);

        // The connection the calls of a module use now: http, websocket, webtransport, tcp or udp
        std::string protocol_of(const std::string &module);

        Realtime &realtime();

        // Wait in line for a room of a template, the answer is the room matching opened, an empty region takes the closest one
        uint64_t match(const std::string &template_name, const std::string &region, Done done);

        // Stop every wait in line, those calls end with "aborted"
        void cancel_matches();

        // Join an open room, its events come through poll, 0 when it can't start
        uint64_t join(const std::string &room_id, bool binary, RoomListener listener);

        // A room this client joined, null after it was let go
        std::shared_ptr<Room> room(uint64_t handle);


        // Let a room go: it says leave, its socket closes and no more events come
        uint64_t leave(uint64_t handle);

        // A message to a room that waits for the room to take it
        uint64_t room_send(uint64_t handle, nlohmann::json message, Done done);

        // Make or take away an object this player moves in a room, the body of a spawn has its number
        uint64_t sync_spawn(uint64_t handle, nlohmann::json options, Done done);
        uint64_t sync_despawn(uint64_t handle, uint32_t object, Done done);

        // Ask a room for every synced object on a thread of the client, a snapshot named one whose spawn never came
        void sync_list(uint64_t handle);

        // Save bytes as a file of the signed in player: name, access, folder and contentType in options, or id to put new bytes under a file
        uint64_t upload(std::shared_ptr<http::Source> source, nlohmann::json options, Done done);

        // Read the bytes of a file into a path, or into the body of the result with an empty path, a length of 0 reads to the end
        uint64_t download(const std::string &id, uint64_t offset, uint64_t length, const std::string &path, Done done);

        // How far an upload or a download went, false when it isn't running
        bool progress(uint64_t request, uint64_t &done, uint64_t &total);

        // Stop any call: one that waits in line never goes out, one on its way ends with "aborted" though the server may have done it
        // An upload, a download or a wait in line stops for real
        void cancel(uint64_t request);

        // The texts and remote config the panel published, in a language: the version kept on the device when the server says it is the same,
        // or when the server can't be reached. The answer is {version, language, texts, config}, "no_content" while the game published nothing
        uint64_t content(const std::string &language, Done done);

        // Hear when code sends this player to a room, it asks every 2 seconds through poll, an empty listener stops it
        void on_assigned(std::function<void(const std::string &room)> listener);

        // Why the client can't work, empty when it can
        const std::string &problem() const;

        // For the realtime module: its road stays on a WebSocket while it hears, calls on it wait for their answer
        Result live_call(http::Pool &pool, const std::string &method, const nlohmann::json &params, bool open = false);
        void release_live();
        std::string token();
        void later(std::function<void()> callback);
        const tls::Config &tls() const;
        int timeout_ms() const;
        const net::Stop *stop() const; // Ends the waits of its connections with the client

    private:
        // What X-Ansekai-SDK says, like godot/1.0.1
        std::string sdk_name() const;

        // What a call did already, each of them only once: it went over HTTP after its road broke, a road was opened for it
        struct Tried
        {
            bool http = false;
            bool opened = false;
        };

        struct Job
        {
            uint64_t id;
            std::string method;
            nlohmann::json params;
            Session session;
            std::string token;
            Done done;
            std::function<Result(http::Pool &)> task; // Work of its own instead of a call, like waiting in line
            uint64_t turn = 0;                        // Of a sign in or a sign out, a later one counts more
            std::string lane;                         // The road a module sent it to, empty before that
            Tried tried{};
            std::chrono::steady_clock::time_point until{}; // The end of its time, counted from when a thread took it
        };

        // A module that didn't take a call on the connection it came on, and what the game hears when no other one opens
        struct Refusal
        {
            std::string lane;                  // The module or a plugin with its own settings, empty when nothing was refused
            std::string protocol;              // The connection it asks for
            std::vector<std::string> accepted; // And every one it lets in
            std::string road;                  // The connection it refused, empty for HTTP
            Result result;
        };

        // A call that waits for a road beside the queue, it holds no thread
        struct Parked
        {
            Job job;
            Refusal refusal;
        };

        // A road somebody wants open
        struct Wish
        {
            std::string lane;
            std::string protocol;
            std::string refused; // The connection the module refused, it isn't taken for it
            bool running = false;
        };

        uint64_t start(std::function<Result(http::Pool &)> task, Done done);
        Result rooms_call(http::Pool &pool, const std::string &action, const nlohmann::json &body);
        std::string nearest_region(http::Pool &pool);

        // The road of a module or of a plugin with its own settings
        struct Lane
        {
            std::string wanted = "http";
            std::shared_ptr<Road> road; // A WebSocket, TCP or UDP, none means HTTP
            bool opening = false;
            bool held = false; // A module that hears changes keeps its road even when it asks for HTTP
            std::string exchange; // The key exchange of its TCP or UDP, learned from the server the first time
            std::vector<std::string> browser; // What the module takes when its TCP or UDP can't open, empty until the server says
            std::map<std::string, std::chrono::steady_clock::time_point> failed; // The connections that fell silent under a call of it or that it can't have, and how long each rests
            std::map<std::string, int> silences; // How often in a row each of them fell silent soon after it opened
        };

        // Why a connection didn't open
        enum class Failure
        {
            Away,    // The server wasn't reached at all, that says nothing about its connections
            Network, // The server is there and nothing got through on this one, no module will have it
            Module,  // The server said no, or this client can't speak what the module wants: the others may have it
        };

        // An upload or a download while it runs
        struct Transfer
        {
            std::atomic<uint64_t> done{0};
            std::atomic<uint64_t> total{0};
            net::Stop stop;
        };

        void work();
        Result run(http::Pool &pool, const Job &job, std::string &move, Refusal &refusal);
        Result send(http::Pool &pool, const std::string &key, const std::string &method, const nlohmann::json &params, const std::string &token,
                    std::chrono::steady_clock::time_point until, Tried tried, Refusal *refusal = nullptr);
        Result over_http(http::Pool &pool, const std::string &method, const nlohmann::json &params, const std::string &token);
        Result exchange(http::Pool &pool, http::Request request, const std::string &token, bool again = false, int busy = 0);
        bool retry(const http::Request &request, std::string &error);
        void rest(double seconds, const net::Stop *stop);
        Result over_road(http::Pool &pool, const nlohmann::json &head, http::Source *body, const http::Request &request, bool &taken);
        std::shared_ptr<Road> file_session(http::Pool &pool);
        void heard_files(const Result &result);
        void hint(const std::string &key, const Result &result);
        uint64_t transfer(std::function<Result(http::Pool &, Transfer &)> task, Done done);
        Result over_road(Road &road, const std::string &method, const nlohmann::json &params, const std::string &token, int wait_ms = 0);
        std::shared_ptr<Road> road_of(const std::string &key);
        void drop(const std::string &key, const std::shared_ptr<Road> &road);
        void settle(const std::string &key);
        bool answered(const std::shared_ptr<Road> &road, int wait_ms);
        std::chrono::steady_clock::time_point rested(int times = 1) const;
        bool resting(const std::string &key, const std::string &mode);
        void waited_in_vain(const std::string &key, Road &road, const Result &result);
        std::vector<std::string> ways_of(const std::string &key, const std::string &protocol);
        std::shared_ptr<Road> open_way(http::Pool &pool, const http::Url &url, const std::string &key, const std::string &mode, bool there, Failure &failure);

        // A road opens on the thread whose call asked for it while another one is free for calls, and on one beside them otherwise: a network that blocks a road holds
        // up nothing but the calls that have no other way
        void open_roads();
        void fulfill(http::Pool &pool, const Wish &wanted);
        std::optional<Wish> own_wish();
        bool hand_over();
        void wish(const std::string &lane, const std::string &protocol);
        bool want(Wish wish);
        void park(Job job, Refusal refusal);
        void opened(const std::string &lane);
        std::vector<Parked> late_calls();
        void give_up(Parked parked);
        bool takes(const Refusal &refusal);
        int left_of(std::chrono::steady_clock::time_point until) const;
        void retire(std::shared_ptr<Road> road);
        void road_lost(const Road *road);
        void close_roads();
        std::string way_to(const std::string &mode, const http::Url &server);
        std::shared_ptr<Road> open_lane(http::Pool &pool, const std::string &key, const std::string &protocol, const std::string &refused = "", bool there = true);
        std::shared_ptr<link::Link> open_link(http::Pool &pool, const http::Url &url, const std::string &path, nlohmann::json body, bool udp, std::string &exchange, std::string &error, int &answer_ms);
        int webtransport_port(http::Pool &pool, const http::Url &url);
        void follow(const std::string &key, const std::string &protocol, const std::vector<std::string> &browser, std::string &move);
        std::string lane_key(const std::string &method, const nlohmann::json &params);

        // Where the game lives: asked once at every start, a home the device remembers stands in while there is no answer
        void locate(http::Pool &pool);
        void ask_home(http::Pool &pool);
        void take_home(const http::Url &home);
        bool told_home(const http::Url &server, const std::string &home);
        bool home_moved(http::Pool &pool, const http::Url &silent);
        std::optional<http::Url> address_of(const std::string &text) const;
        void after(const Job &job, Result &result);
        void session_changed(SessionChange change, const std::string &error = "");
        void finish(Job &job, Result result);

        Options options_;
        http::Url origin_; // The address the game was given
        http::Url home_;
        bool located_ = false;
        std::chrono::steady_clock::time_point asked_{}; // When the origin was last asked for the home, under locating_
        Storage storage_;
        tls::Config tls_;
        std::string problem_;
        nlohmann::json session_; // {"token", "player", "expiresAt"} or null
        SessionListener session_listener_; // Under state_
        uint64_t next_turn_ = 0;           // Sign ins and sign outs in the order the game asked for them, under state_
        uint64_t session_turn_ = 0;        // The one the session comes from
        std::mutex state_;       // Guards the home and the session
        std::mutex locating_;    // One thread asks where the game lives, the others wait for its answer

        std::map<std::string, Lane> lanes_;
        std::map<std::string, std::string> plugin_lanes_; // The road the server named for a function of a plugin
        std::map<std::string, int> webtransport_ports_;   // By server, 0 where it has none
        std::string file_road_;                           // Where the bytes of files go, empty until a call of storage said
        std::shared_ptr<Road> file_session_;              // WebTransport for files alone, when storage is on another connection
        std::map<std::string, std::chrono::steady_clock::time_point> failed_; // The connections the network let nothing through on and how long each rests, for every module, those of a room on another server with its host
        std::optional<std::chrono::steady_clock::time_point> files_muted_; // A road of files fell silent, HTTP carries them until then
        std::vector<std::weak_ptr<Road>> retired_;        // Roads another one took over from, the last call on one closes it
        std::mutex lanes_mutex_;

        std::deque<Job> jobs_;
        std::mutex jobs_mutex_;
        std::condition_variable wake_;
        std::atomic<bool> stopping_{false};
        int idle_ = 0;                                // Threads that wait for a call, under jobs_mutex_
        std::vector<std::thread> openers_;            // They open roads when no thread of the calls is free for it, started the first time that happens
        std::condition_variable opener_wake_;
        std::condition_variable opened_;              // A wish came true or didn't
        std::vector<Wish> wishes_;                    // One for each lane at most, all of this under jobs_mutex_
        std::vector<Parked> parked_;
        std::map<std::string, std::chrono::steady_clock::time_point> vain_; // Lanes where nothing opened a moment ago
        std::atomic<bool> closed_{false};
        net::Stop stop_;       // Files, roads that open and the realtime thread end with the client at once
        net::Stop calls_stop_; // A call already on the network has a moment more
        uint64_t next_id_ = 1;

        std::deque<std::function<void()>> finished_;
        std::mutex finished_mutex_;

        std::vector<std::thread> threads_;
        std::unique_ptr<Realtime> realtime_;

        std::map<uint64_t, std::shared_ptr<Room>> rooms_;
        std::vector<std::weak_ptr<Room>> leaving_; // Rooms whose leave waits for its answer
        uint64_t next_room_ = 1;
        std::mutex rooms_mutex_;
        std::atomic<uint64_t> match_round_{0}; // Goes up when the game stops every wait in line
        std::atomic<uint64_t> match_turn_{0};  // Goes up with every wait, a player has one place in line and the newest wait owns it

        std::map<uint64_t, std::shared_ptr<Transfer>> transfers_;
        std::mutex transfers_mutex_;

        std::set<uint64_t> active_;    // Calls from their start to their end, under jobs_mutex_
        std::set<uint64_t> cancelled_; // Calls on their way that the game stopped, under jobs_mutex_
        std::set<uint64_t> matches_;   // Waits in line, under jobs_mutex_

        // The room code sent this player to, asked through poll
        std::function<void(const std::string &)> assigned_;
        std::string assigned_room_;
        bool assigned_asking_ = false;
        std::chrono::steady_clock::time_point assigned_next_{};
        std::mutex assigned_mutex_;
    };
} // namespace ansekai
