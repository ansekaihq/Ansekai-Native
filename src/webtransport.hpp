#pragma once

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
#include <string>
#include <thread>

// WebTransport over HTTP/3 and QUIC: one stream both ways for what must arrive, datagrams for what may get lost
// A packet on the stream starts with its length as a varint of QUIC, a datagram starts with the quarter of the id of its session
namespace ansekai::wt
{
    class Transport : public Road
    {
    public:
        using Push = std::function<void(const std::string &text)>;   // A change the server sent to the modules
        using Lost = std::function<void()>;                          // The session ended without being closed
        using Bytes = std::function<void(const std::string &bytes)>; // A packet of a room, it starts with a byte from 0x80

        Transport(const tls::Config &tls, int timeout_ms, const net::Stop *stop = nullptr);

        // Destructor
        ~Transport();

        Transport(const Transport &) = delete;
        Transport &operator=(const Transport &) = delete;

        // Reach the server over QUIC and open a session, target is the path with its query
        bool open(const std::string &host, int port, const std::string &target, std::string &error);

        // Start hearing the server, what came before waits for this
        void listen(Push push, Lost lost, Bytes bytes = {});

        std::string protocol() const override;
        bool alive() const override;

        // A call of the modules like on the WebSocket, its reply is {"status", "body", "protocol", "lane"}
        std::optional<nlohmann::json> call(const std::string &method, const nlohmann::json &params, const std::string &token, std::string &error, int wait_ms = 0) override;

        // Send any JSON message with an id of its own and wait for the reply that names it
        // 0 waits the usual time
        std::optional<nlohmann::json> request(nlohmann::json message, std::string &error, int wait_ms = 0);

        bool answers(int wait_ms) override;

        // A file takes a stream of its own in the session: a zero byte, its head, its bytes, flow control of QUIC keeps the pace both ways
        bool carries_files() const override;
        std::optional<nlohmann::json> file(const FileMove &move, std::string &error) override;

        // A packet on the stream, it arrives in order, end is where it stops in everything the stream carries
        bool send(const std::string &packet, uint64_t *end = nullptr);

        // Take back a packet of a session that is over, false when it left whole and the server may have it. One that was taken back never leaves
        bool withdraw(uint64_t end);

        // A packet that may get lost, one too big for a datagram takes the stream. While the network takes nothing only the newest of them wait
        bool send_datagram(const std::string &packet);

        // Say goodbye to the server, waiting calls end with network_error
        void close() override;

        // Stop without waiting for the reader, safe from its own thread, close() still frees it later
        void shutdown() override;

        // The key exchange the TLS of QUIC agreed on, like X25519MLKEM768
        std::string group();

        // The session came back with a ticket of an earlier one to this server, no certificate came
        bool resumed();

        struct State;

    private:
        void read();
        void deliver();
        void take(const std::string &text);
        void lose();

        const tls::Config &tls_;
        int timeout_ms_;
        const net::Stop *stop_;
        std::unique_ptr<State> state_;
        std::atomic<bool> alive_{false};
        std::atomic<bool> stopping_{false};
        std::thread reader_;
        std::mutex listen_mutex_; // Guards the callbacks and what came before them
        bool listening_ = false;
        Push push_;
        Lost lost_;
        Bytes bytes_;

        std::mutex waiting_mutex_;
        std::condition_variable answered_;
        std::map<uint64_t, std::optional<nlohmann::json>> replies_;
        uint64_t heard_questions_ = 0; // Answers to questions so far, one answer is enough for everyone who asked before it
        uint64_t next_id_ = 1;
    };
} // namespace ansekai::wt
