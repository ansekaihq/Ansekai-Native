#pragma once

#include "http.hpp"
#include "net.hpp"
#include "road.hpp"
#include "tls.hpp"

#include <nlohmann/json.hpp>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <string>
#include <thread>

namespace ansekai::ws
{
    // A WebSocket to the server: calls go out as JSON texts and wait for their reply, changes come in by themselves
    class Socket : public Road
    {
    public:
        using Push = std::function<void(const std::string &text)>; // A change the server sent
        using Lost = std::function<void()>;                         // The connection ended without being closed
        using Bytes = std::function<void(const std::string &bytes)>; // A binary message, rooms speak their binary format in them

        Socket(const tls::Config &tls, int timeout_ms, const net::Stop *stop = nullptr);

        // Destructor
        ~Socket();

        Socket(const Socket &) = delete;
        Socket &operator=(const Socket &) = delete;

        // Upgrade a connection to the server, target is the path with its query
        bool open(const http::Url &url, const std::string &target, std::string &error);

        // Start hearing the server, a thread of the socket reads from now on
        void listen(Push push, Lost lost, Bytes bytes = {});

        std::string protocol() const override;

        // Send a call and wait for its reply, which is {"status", "body", "protocol", "lane"}
        std::optional<nlohmann::json> call(const std::string &method, const nlohmann::json &params, const std::string &token, std::string &error, int wait_ms = 0) override;

        // Send any JSON message with an id of its own and wait for the reply that names it
        // 0 waits the usual time
        std::optional<nlohmann::json> request(nlohmann::json message, std::string &error, int wait_ms = 0);

        // Send a message without waiting for anything, binary or text, end is where it stops in everything this socket sends
        bool send(const std::string &payload, bool binary, uint64_t *end = nullptr);

        // Send a message the next one makes old, like an input of a frame: while the network takes nothing only the newest of them wait
        bool offer(const std::string &payload, bool binary);

        // Take back a message of a connection that is over, false when it left whole and the server may have it. One that was taken back never leaves
        bool withdraw(uint64_t end);

        bool answers(int wait_ms) override;

        bool alive() const override;

        // A file takes a WebSocket of its own, its bytes never wait in front of the calls on this one
        bool carries_files() const override;
        std::optional<nlohmann::json> file(const FileMove &move, std::string &error) override;

        // One file on a WebSocket of its own to a server, without a socket of calls
        static std::optional<nlohmann::json> send_file(const tls::Config &tls, int timeout_ms, const http::Url &url, const FileMove &move, std::string &error);

        // Say goodbye to the server, waiting calls end with network_error
        void close() override;

        // Say goodbye without waiting for the reader, safe from the thread of the socket itself, close() still frees it later
        void shutdown() override;

    private:
        std::optional<nlohmann::json> move_file(const FileMove &move, int answer_ms, std::string &error);
        bool pump(int wait_ms);
        bool write(int opcode, const std::string &payload, uint64_t *end = nullptr, bool offered = false);
        void read();
        bool hear();
        bool frames();
        void take(const std::string &text);
        void fail_waiting();

        const tls::Config &tls_;
        int timeout_ms_;
        const net::Stop *stop_;
        net::Socket socket_;
        std::unique_ptr<tls::Session> session_;
        net::Outbox outbox_; // A thread that sends never waits for the network, what it takes later the reader sends on
        std::mutex io_;      // TLS can't read and write from two threads at once, held only for what doesn't wait
        std::atomic<bool> alive_{false};
        std::atomic<bool> stopping_{false};
        std::thread reader_;
        std::string buffer_;  // Bytes of frames not read yet
        std::string message_; // A message that comes in several frames
        bool binary_ = false; // What the message in parts is
        Push push_;
        Lost lost_;
        Bytes bytes_;
        std::function<void(const std::string &)> texts_; // A socket of a file hears its answer here instead of as a reply
        http::Url url_;
        std::mt19937 masks_{std::random_device{}()};

        std::mutex waiting_mutex_;
        std::condition_variable answered_;
        std::map<uint64_t, std::optional<nlohmann::json>> replies_;
        uint64_t next_id_ = 1;
        uint64_t pongs_ = 0;
    };
} // namespace ansekai::ws
