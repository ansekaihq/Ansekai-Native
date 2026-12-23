#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace ansekai::net
{
    // Results of a read or a write besides a count of bytes
    inline constexpr int kTimeout = -1;
    inline constexpr int kClosed = -2;
    inline constexpr int kFailed = -3;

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

        // Write everything or fail, a connection the other side closed never raises a signal
        int send(const unsigned char *data, std::size_t size);

        // Read what is there, waiting at most the time, zero only looks
        int receive(unsigned char *data, std::size_t size, int timeout_ms);

        // Wait until there is something to read: 1 when there is, 0 when the time ran out, -1 when the socket broke
        int readable(int timeout_ms);

        void close();

        bool open() const;

    private:
        std::intptr_t handle_ = -1;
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
        bool connect(const std::string &host, int port, int timeout_ms, std::string &error);

        // One packet, it may get lost on the way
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
