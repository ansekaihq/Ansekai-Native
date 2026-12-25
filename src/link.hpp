#pragma once

#include "net.hpp"
#include "road.hpp"

#include <mbedtls/chachapoly.h>
#include <mbedtls/gcm.h>
#include <mbedtls/platform_util.h>
#include <nlohmann/json.hpp>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>

// TCP and UDP Self: a key that came over TLS seals every packet, the server only opens what this key sealed
namespace ansekai::link
{
    // What the server gave for one connection: who it is, the key and where to send
    struct Session
    {
        std::string id;  // 16 raw bytes
        std::string key; // Raw bytes, as long as the cipher wants
        std::string cipher;
        int tcp_port = 0;
        int udp_port = 0;
    };

    // Read the answer of /api/link/session or /api/rooms/link, the error says why it can't be used
    std::optional<Session> session_of(const nlohmann::json &answer, std::string &error);

    // Can this client seal packets with a cipher
    bool supported(const std::string &cipher);

    // The packets of the server that came already: each one counts once, one that UDP brings late counts while it isn't far behind the newest
    class Window
    {
    public:
        // Take a counter, false for one that came before or is too old to know
        bool take(uint64_t counter);

    private:
        uint64_t newest_ = 0;
        uint64_t seen_ = 0; // One bit for each packet behind the newest, which is the lowest one
    };

    // One direction of sealing, each side counts its own packets
    class Sealer
    {
    public:
        Sealer(const std::string &cipher, const std::string &key);

        // Destructor
        ~Sealer();

        Sealer(const Sealer &) = delete;
        Sealer &operator=(const Sealer &) = delete;

        // Seal in place: the header is checked but not hidden, the tag goes after the text
        bool seal(const std::string &nonce, const std::string &header, const std::string &text, std::string &out);
        bool open(const std::string &nonce, const std::string &header, const std::string &sealed, const std::string &tag, std::string &out);

    private:
        enum class Mode
        {
            Chacha,
            Gcm,
            Siv,
        };

        Mode mode_;
        std::string key_; // AES-GCM-SIV derives keys for every message from it
        mbedtls_chachapoly_context chachapoly_;
        mbedtls_gcm_context gcm_;
        std::mutex mutex_;
    };

    class Link : public Road
    {
    public:
        using Push = std::function<void(const std::string &body)>; // JSON text, or a packet of a room when it starts with a byte from 0x80
        using Lost = std::function<void()>;

        Link(bool udp, Session session, int timeout_ms, const net::Stop *stop = nullptr);

        // Destructor
        ~Link();

        Link(const Link &) = delete;
        Link &operator=(const Link &) = delete;

        bool open(const std::string &host, std::string &error);

        // Start hearing the server, a thread of the link reads from now on
        void listen(Push push, Lost lost);

        std::string protocol() const override;
        bool alive() const override;
        std::optional<nlohmann::json> call(const std::string &method, const nlohmann::json &params, const std::string &token, std::string &error, int wait_ms = 0) override;
        bool fits(std::size_t size) const override;
        bool answers(int wait_ms) override;
        void close() override;

        // Send any body and wait for the body of its answer, UDP sends it again until the answer comes, 0 waits the usual time and nothing waits longer than that
        std::optional<std::string> request(const std::string &body, std::string &error, int wait_ms = 0);

        // Send a body the next one makes old, without waiting for anything: UDP may lose it, on TCP only the newest wait while the network takes nothing
        bool post(const std::string &body);

        // Stop without waiting for the reader, safe from its own thread
        void shutdown() override;

        // The server forgets a session that stayed quiet for five minutes
        bool stale() const override;

    private:
        std::string seal(uint32_t id, const std::string &body, unsigned char kind = 1); // A request unless it says otherwise
        bool write(const std::string &packet, uint64_t *end = nullptr, bool offered = false);
        void read();
        void take(const std::string &packet);

        bool udp_;
        Session session_;
        int timeout_ms_;
        const net::Stop *stop_;
        net::Socket tcp_;
        net::Outbox outbox_; // Of TCP, a thread that sends never waits for the network
        net::Datagram datagram_;
        Sealer sending_;
        Sealer receiving_;
        Window window_; // Only the reader touches it
        std::atomic<uint64_t> counter_{0};
        std::atomic<bool> alive_{false};
        std::atomic<bool> stopping_{false};
        net::Quiet used_; // Heard or sent
        std::mutex write_mutex_;
        std::thread reader_;
        Push push_;
        Lost lost_;

        std::mutex waiting_mutex_;
        std::condition_variable answered_;
        std::map<uint32_t, std::optional<std::string>> replies_;
        uint32_t next_id_ = 1;
    };
} // namespace ansekai::link
