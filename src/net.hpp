#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <optional>
#include <string>

namespace ansekai::net
{
    // Results of a read or a write besides a count of bytes
    inline constexpr int kTimeout = -1;
    inline constexpr int kClosed = -2;
    inline constexpr int kFailed = -3;

    // When the waits of a connection end, however long they were asked to be: a client that stops, or a file the game stopped, says it once for all of them
    class Stop
    {
    public:
        // Nothing waits longer than this from now on, an end that is nearer stays
        void within(int ms);

        bool passed() const;

    private:
        std::atomic<int64_t> at_{INT64_MAX}; // Milliseconds on the clock that never jumps back
    };

    // How long ago something was heard, the time a device slept over it counts too
    class Quiet
    {
    public:
        Quiet();

        void heard();

        std::chrono::milliseconds since() const;

    private:
        std::atomic<int64_t> steady_;
        std::atomic<int64_t> wall_;
    };

    // A TCP connection, on Windows the handle is a SOCKET, elsewhere a file descriptor
    class Socket
    {
    public:
        Socket() = default;

        // Destructor
        ~Socket();

        Socket(const Socket &) = delete;
        Socket &operator=(const Socket &) = delete;

        // Reach a server within the time, finding its name counts too, a name can have several addresses and each one is tried
        bool connect(const std::string &host, int port, int timeout_ms, std::string &error);

        // The waits of this socket end when one of these says so
        void stop_with(const Stop *stop, const Stop *other = nullptr);

        // Write everything or fail, a connection the other side closed never raises a signal
        // A network that takes nothing for the whole time gives kTimeout, a slow one that goes on takes as long as it needs
        int send(const unsigned char *data, std::size_t size, int timeout_ms);

        // Write what the network takes now without waiting, 0 when it takes nothing
        int send_some(const unsigned char *data, std::size_t size);

        // Read what is there, waiting at most the time, zero only looks
        int receive(unsigned char *data, std::size_t size, int timeout_ms);

        // Wait until there is something to read, or room to write when that is asked for too: 1 when there is, 0 when the time ran out, -1 when the socket broke
        int ready(int timeout_ms, bool or_room = false);

        // Wait until there is room to write, the same results
        int room(int timeout_ms);

        void close();

        bool open() const;

    private:
        bool stopped() const;
        int wait_for(short events, int timeout_ms);

        std::intptr_t handle_ = -1;
        const Stop *stop_ = nullptr;
        const Stop *other_ = nullptr;
    };

    // What waits to go out on a connection, so a send never holds the thread it comes from: what the network doesn't take now stays here and goes later
    // Its owner guards it with a lock
    class Outbox
    {
    public:
        // Turns a message into the bytes of the wire when its turn comes, like a record of TLS, false when that failed
        using Seal = std::function<bool(const std::string &message, std::string &out)>;

        void seal_with(Seal seal);

        // A message that has to go. The number is where it ends in everything this connection sends, nothing when it couldn't be sealed
        std::optional<uint64_t> add(const std::string &message);

        // A message the next one makes old, like an input of a frame. Only the newest wait while the network takes nothing
        void offer(std::string message);

        // Give the network what it takes now, false when the connection broke
        bool flush(Socket &socket);

        // The last of a connection: what has to go gets a moment for it, what was only offered stays
        void finish(Socket &socket);

        bool waiting() const;

        // Did everything up to this place leave
        bool left(uint64_t end) const;

        // The connection is over: what didn't leave by now never does, so its caller may send it another way. It takes nothing more
        void drop();

        bool dropped() const;

        // Something waits and the network took nothing for this long
        bool stuck(int ms) const;

    private:
        Seal seal_;
        std::string bytes_; // On their way, the first gone_ of them left already
        std::size_t gone_ = 0;
        uint64_t added_ = 0; // Bytes of the wire since the start
        uint64_t left_ = 0;  // And how many of them the network took
        bool dropped_ = false;
        std::deque<std::string> offered_;
        std::chrono::steady_clock::time_point moved_; // When the network last took something, or when something began to wait
    };

    // A UDP socket bound to one server, every send goes there and only its packets come back
    class Datagram
    {
    public:
        Datagram() = default;

        // Destructor
        ~Datagram();

        Datagram(const Datagram &) = delete;
        Datagram &operator=(const Datagram &) = delete;

        // Pick the address of the server within the time, IPv4 first because a game server listens there almost always
        bool connect(const std::string &host, int port, int timeout_ms, std::string &error, const Stop *stop = nullptr);

        // One packet, it may get lost on the way or here when the network takes none now, it never waits
        int send(const unsigned char *data, std::size_t size);

        // One packet, waiting at most the time
        int receive(unsigned char *data, std::size_t size, int timeout_ms);

        // The addresses of both ends as raw sockaddr bytes, QUIC names its path with them
        std::string local_address() const;
        std::string remote_address() const;

        void close();

        bool open() const;

    private:
        std::intptr_t handle_ = -1;
    };

    // Is a host this machine: localhost, an address in 127.0.0.0/8 or ::1, a name that only starts like one is not
    bool loopback(const std::string &host);

    // Prepare the sockets of the platform once for the process, only Windows needs it
    void start();
} // namespace ansekai::net
