#include "net.hpp"

#include <chrono>
#include <condition_variable>
#include <cstring>
#include <memory>
#include <mutex>
#include <system_error>
#include <thread>

#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

/**
 * Usings
 */
using ansekai::net::Socket;
using Clock = std::chrono::steady_clock;

namespace
{
#if defined(_WIN32)
    using Native = SOCKET;
    constexpr Native kInvalid = INVALID_SOCKET;

    int last_error()
    {
        return WSAGetLastError();
    }

    bool would_block(int error)
    {
        return error == WSAEWOULDBLOCK || error == WSAEINPROGRESS;
    }

    void close_native(Native handle)
    {
        closesocket(handle);
    }

    bool set_blocking(Native handle, bool blocking)
    {
        u_long mode = blocking ? 0 : 1;

        return ioctlsocket(handle, FIONBIO, &mode) == 0;
    }

    int wait(Native handle, short events, int timeout_ms)
    {
        WSAPOLLFD entry{handle, events, 0};

        return WSAPoll(&entry, 1, timeout_ms);
    }

    // WSAPoll before Windows 10 2004 never reports a refused connect, it waits for the whole timeout, select reports it at once
    int wait_connected(Native handle, int timeout_ms)
    {
        fd_set writable;
        fd_set failed;
        timeval time{timeout_ms / 1000, (timeout_ms % 1000) * 1000};

        FD_ZERO(&writable);
        FD_ZERO(&failed);
        FD_SET(handle, &writable);
        FD_SET(handle, &failed);

        return select(0, nullptr, &writable, &failed, &time);
    }
#else
    using Native = int;
    constexpr Native kInvalid = -1;

    int last_error()
    {
        return errno;
    }

    bool would_block(int error)
    {
        return error == EINPROGRESS || error == EWOULDBLOCK || error == EAGAIN;
    }

    void close_native(Native handle)
    {
        ::close(handle);
    }

    bool set_blocking(Native handle, bool blocking)
    {
        int flags = fcntl(handle, F_GETFL, 0);

        return flags >= 0 && fcntl(handle, F_SETFL, blocking ? flags & ~O_NONBLOCK : flags | O_NONBLOCK) == 0;
    }

    int wait(Native handle, short events, int timeout_ms)
    {
        pollfd entry{handle, events, 0};
        int ready;

        do
        {
            ready = poll(&entry, 1, timeout_ms);
        } while (ready < 0 && errno == EINTR);

        return ready;
    }

    int wait_connected(Native handle, int timeout_ms)
    {
        return wait(handle, POLLOUT, timeout_ms);
    }
#endif

#if defined(MSG_NOSIGNAL)
    constexpr int kSendFlags = MSG_NOSIGNAL; // Linux and Android: a closed connection is an error, not a signal that ends the game
#else
    constexpr int kSendFlags = 0;
#endif

    Native native(std::intptr_t handle)
    {
        return static_cast<Native>(handle);
    }

    int remaining(Clock::time_point deadline)
    {
        auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - Clock::now()).count();

        return left > 0 ? static_cast<int>(left) : 0;
    }

    // A lookup that may outlive the one who asked, the last of the two frees what it found
    struct Lookup
    {
        std::mutex mutex;
        std::condition_variable done;
        bool finished = false;
        bool abandoned = false;
        addrinfo *found = nullptr;
    };

    // The addresses of a host within the time, nullptr when there are none or they didn't come in time
    // getaddrinfo can't be given a time, so a name runs on a thread of its own and a lookup that hangs on a bad network is left behind
    addrinfo *resolve(const std::string &host, int port, int type, int protocol, int timeout_ms, std::string &error)
    {
        addrinfo hints{};
        addrinfo *found = nullptr;
        std::string service = std::to_string(port);

        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = type;
        hints.ai_protocol = protocol;
        hints.ai_flags = AI_NUMERICHOST;

        // An address needs no lookup and no thread
        if (getaddrinfo(host.c_str(), service.c_str(), &hints, &found) == 0 && found)
        {
            return found;
        }

        hints.ai_flags = 0;
        error = "network_error";

        auto lookup = std::make_shared<Lookup>();

        try
        {
            std::thread([lookup, host, service, hints] {
                addrinfo *result = nullptr;

                if (getaddrinfo(host.c_str(), service.c_str(), &hints, &result) != 0)
                {
                    result = nullptr;
                }

                std::lock_guard lock(lookup->mutex);

                if (lookup->abandoned)
                {
                    if (result)
                    {
                        freeaddrinfo(result);
                    }

                    return;
                }

                lookup->found = result;
                lookup->finished = true;
                lookup->done.notify_all();
            }).detach();
        }
        catch (const std::system_error &)
        {
            // No thread to spare, the lookup waits here like it always did
            return getaddrinfo(host.c_str(), service.c_str(), &hints, &found) == 0 ? found : nullptr;
        }

        std::unique_lock lock(lookup->mutex);

        if (!lookup->done.wait_for(lock, std::chrono::milliseconds(timeout_ms), [&lookup] { return lookup->finished; }))
        {
            lookup->abandoned = true;
            error = "timeout";
            return nullptr;
        }

        return lookup->found;
    }
} // namespace

/**
 * Is a host this machine
 */
bool ansekai::net::loopback(const std::string &host)
{
    // An IPv6 address may stand in brackets like in a URL
    std::string address = host.size() > 2 && host.front() == '[' && host.back() == ']' ? host.substr(1, host.size() - 2) : host;
    unsigned char bytes[16];

    if (inet_pton(AF_INET, address.c_str(), bytes) == 1)
    {
        return bytes[0] == 127;
    }

    static const unsigned char kLoopback[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};

    return host == "localhost" || (inet_pton(AF_INET6, address.c_str(), bytes) == 1 && std::memcmp(bytes, kLoopback, sizeof(bytes)) == 0);
}

/**
 * Prepare the sockets of the platform
 */
void ansekai::net::start()
{
#if defined(_WIN32)
    static std::once_flag once;

    std::call_once(once, [] {
        WSADATA data;

        WSAStartup(MAKEWORD(2, 2), &data);
    });
#endif
}

/**
 * Destructor
 */
Socket::~Socket()
{
    close();
}

/**
 * Reach a server within the time
 */
bool Socket::connect(const std::string &host, int port, int timeout_ms, std::string &error)
{
    close();
    start();

    // Finding the name counts against the same time as connecting
    auto deadline = Clock::now() + std::chrono::milliseconds(timeout_ms);
    addrinfo *found = resolve(host, port, SOCK_STREAM, IPPROTO_TCP, timeout_ms, error);

    if (!found)
    {
        return false;
    }

    error = "network_error";

    for (addrinfo *address = found; address; address = address->ai_next)
    {
        Native handle = ::socket(address->ai_family, address->ai_socktype, address->ai_protocol);

        if (handle == kInvalid)
        {
            continue;
        }

#if defined(SO_NOSIGPIPE)
        // Apple has no flag on send, the socket itself stops the signal
        int one = 1;

        setsockopt(handle, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif

        // Small calls go out at once, a game waits on every answer
        int nodelay = 1;

        setsockopt(handle, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char *>(&nodelay), sizeof(nodelay));

        if (!set_blocking(handle, false))
        {
            close_native(handle);
            continue;
        }

        int result = ::connect(handle, address->ai_addr, static_cast<int>(address->ai_addrlen));
        bool connected = result == 0;

        if (!connected && would_block(last_error()))
        {
            // A connect that failed shows up too, its error is read below
            int ready = wait_connected(handle, remaining(deadline));
            int failure = 0;
            socklen_t length = sizeof(failure);

            if (ready == 0)
            {
                error = "timeout";
            }

            connected = ready > 0 && getsockopt(handle, SOL_SOCKET, SO_ERROR, reinterpret_cast<char *>(&failure), &length) == 0 && failure == 0;
        }

        if (connected && set_blocking(handle, true))
        {
            handle_ = static_cast<std::intptr_t>(handle);
            freeaddrinfo(found);
            error.clear();
            return true;
        }

        close_native(handle);

        if (remaining(deadline) == 0)
        {
            break;
        }
    }

    freeaddrinfo(found);
    return false;
}

/**
 * Write everything or fail
 */
int Socket::send(const unsigned char *data, std::size_t size)
{
    if (!open())
    {
        return kClosed;
    }

    std::size_t sent = 0;

    while (sent < size)
    {
        auto written = ::send(native(handle_), reinterpret_cast<const char *>(data + sent), static_cast<int>(size - sent), kSendFlags);

        if (written < 0)
        {
#if !defined(_WIN32)
            if (errno == EINTR)
            {
                continue;
            }
#endif

            return kFailed;
        }

        sent += static_cast<std::size_t>(written);
    }

    return static_cast<int>(sent);
}

/**
 * Read what is there
 */
int Socket::receive(unsigned char *data, std::size_t size, int timeout_ms)
{
    if (!open())
    {
        return kClosed;
    }

    int ready = wait(native(handle_), POLLIN, timeout_ms);

    if (ready == 0)
    {
        return kTimeout;
    }

    if (ready < 0)
    {
        return kFailed;
    }

    auto read = ::recv(native(handle_), reinterpret_cast<char *>(data), static_cast<int>(size), 0);

    if (read == 0)
    {
        return kClosed;
    }

    return read < 0 ? kFailed : static_cast<int>(read);
}

int Socket::readable(int timeout_ms)
{
    if (!open())
    {
        return -1;
    }

    int ready = wait(native(handle_), POLLIN, timeout_ms);

    return ready > 0 ? 1 : ready == 0 ? 0 : -1;
}

/**
 * Destructor
 */
ansekai::net::Datagram::~Datagram()
{
    close();
}

/**
 * Pick the address of the server
 */
bool ansekai::net::Datagram::connect(const std::string &host, int port, int timeout_ms, std::string &error)
{
    close();
    start();

    addrinfo *found = resolve(host, port, SOCK_DGRAM, IPPROTO_UDP, timeout_ms, error);

    if (!found)
    {
        return false;
    }

    // UDP never says whether the other side listens, so the family most servers use goes first
    addrinfo *chosen = found;

    for (addrinfo *address = found; address; address = address->ai_next)
    {
        if (address->ai_family == AF_INET)
        {
            chosen = address;
            break;
        }
    }

    Native handle = ::socket(chosen->ai_family, chosen->ai_socktype, chosen->ai_protocol);

    if (handle == kInvalid || ::connect(handle, chosen->ai_addr, static_cast<int>(chosen->ai_addrlen)) != 0)
    {
        if (handle != kInvalid)
        {
            close_native(handle);
        }

        freeaddrinfo(found);
        error = "network_error";
        return false;
    }

    freeaddrinfo(found);
    handle_ = static_cast<std::intptr_t>(handle);
    return true;
}

int ansekai::net::Datagram::send(const unsigned char *data, std::size_t size)
{
    if (!open())
    {
        return kClosed;
    }

    auto sent = ::send(native(handle_), reinterpret_cast<const char *>(data), static_cast<int>(size), kSendFlags);

    return sent < 0 ? kFailed : static_cast<int>(sent);
}

int ansekai::net::Datagram::receive(unsigned char *data, std::size_t size, int timeout_ms)
{
    if (!open())
    {
        return kClosed;
    }

    int ready = wait(native(handle_), POLLIN, timeout_ms);

    if (ready == 0)
    {
        return kTimeout;
    }

    if (ready < 0)
    {
        return kFailed;
    }

    auto read = ::recv(native(handle_), reinterpret_cast<char *>(data), static_cast<int>(size), 0);

    // A refused packet of an earlier send shows up here on some systems, it is no data and no reason to stop
    return read < 0 ? kTimeout : static_cast<int>(read);
}

std::string ansekai::net::Datagram::local_address() const
{
    sockaddr_storage address{};
    socklen_t size = sizeof(address);

    if (!open() || getsockname(native(handle_), reinterpret_cast<sockaddr *>(&address), &size) != 0)
    {
        return {};
    }

    return {reinterpret_cast<const char *>(&address), static_cast<std::size_t>(size)};
}

std::string ansekai::net::Datagram::remote_address() const
{
    sockaddr_storage address{};
    socklen_t size = sizeof(address);

    if (!open() || getpeername(native(handle_), reinterpret_cast<sockaddr *>(&address), &size) != 0)
    {
        return {};
    }

    return {reinterpret_cast<const char *>(&address), static_cast<std::size_t>(size)};
}

void ansekai::net::Datagram::close()
{
    if (open())
    {
        close_native(native(handle_));
        handle_ = -1;
    }
}

bool ansekai::net::Datagram::open() const
{
    return handle_ != -1;
}

void Socket::close()
{
    if (open())
    {
        close_native(native(handle_));
        handle_ = -1;
    }
}

bool Socket::open() const
{
    return handle_ != -1;
}
