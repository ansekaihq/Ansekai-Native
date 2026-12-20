/*
 * Faults of the network for the end to end tests, loaded with LD_PRELOAD on Linux.
 *
 * A name that ends with .slow never answers in time, like a DNS server on a bad network.
 * A connect to a port listed in ANSEKAI_TEST_BLOCKED_PORTS, with commas, is refused, like a network that blocks it.
 * A UDP socket of IPv4 sends from ANSEKAI_TEST_UDP_FROM when it is set, like a device whose network changed after its session was made.
 * A UDP socket loses the share ANSEKAI_TEST_UDP_LOSS of what it receives, like 0.25, like a bad network; TCP loses nothing.
 */
#define _GNU_SOURCE

#include <dlfcn.h>
#include <errno.h>
#include <netdb.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static int blocked(const struct sockaddr *address)
{
    const char *list = getenv("ANSEKAI_TEST_BLOCKED_PORTS");
    int port = 0;

    if (!list || !address)
    {
        return 0;
    }

    if (address->sa_family == AF_INET)
    {
        port = ntohs(((const struct sockaddr_in *)address)->sin_port);
    }
    else if (address->sa_family == AF_INET6)
    {
        port = ntohs(((const struct sockaddr_in6 *)address)->sin6_port);
    }

    for (const char *at = list; *at; at++)
    {
        if ((at == list || at[-1] == ',') && atoi(at) == port && port != 0)
        {
            return 1;
        }
    }

    return 0;
}

int getaddrinfo(const char *node, const char *service, const struct addrinfo *hints, struct addrinfo **found)
{
    static int (*real)(const char *, const char *, const struct addrinfo *, struct addrinfo **);
    size_t size = node ? strlen(node) : 0;

    if (!real)
    {
        real = (int (*)(const char *, const char *, const struct addrinfo *, struct addrinfo **))dlsym(RTLD_NEXT, "getaddrinfo");
    }

    /* A name that needs a lookup hangs, an address that skips it doesn't */
    if (size > 5 && strcmp(node + size - 5, ".slow") == 0 && !(hints && (hints->ai_flags & AI_NUMERICHOST)))
    {
        sleep(20);
        return EAI_AGAIN;
    }

    return real(node, service, hints, found);
}

int connect(int fd, const struct sockaddr *address, socklen_t size)
{
    static int (*real)(int, const struct sockaddr *, socklen_t);

    if (!real)
    {
        real = (int (*)(int, const struct sockaddr *, socklen_t))dlsym(RTLD_NEXT, "connect");
    }

    if (blocked(address))
    {
        errno = ECONNREFUSED;
        return -1;
    }

    const char *from = getenv("ANSEKAI_TEST_UDP_FROM");
    int type = 0;
    socklen_t type_size = sizeof(type);

    if (from && address && address->sa_family == AF_INET && getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &type_size) == 0 && type == SOCK_DGRAM)
    {
        struct sockaddr_in local;

        memset(&local, 0, sizeof(local));
        local.sin_family = AF_INET;
        inet_pton(AF_INET, from, &local.sin_addr);
        bind(fd, (const struct sockaddr *)&local, sizeof(local));
    }

    return real(fd, address, size);
}

ssize_t recv(int fd, void *buffer, size_t size, int flags)
{
    static ssize_t (*real)(int, void *, size_t, int);
    static unsigned seed = 12345;

    if (!real)
    {
        real = (ssize_t(*)(int, void *, size_t, int))dlsym(RTLD_NEXT, "recv");
    }

    const char *loss = getenv("ANSEKAI_TEST_UDP_LOSS");
    int type = 0;
    socklen_t type_size = sizeof(type);

    if (!loss || getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &type_size) != 0 || type != SOCK_DGRAM)
    {
        return real(fd, buffer, size, flags);
    }

    /* A lost datagram is read and dropped, the next read gets the one after it or nothing yet */
    double share = atof(loss);

    for (;;)
    {
        ssize_t read = real(fd, buffer, size, flags);

        if (read < 0 || (double)rand_r(&seed) / RAND_MAX >= share)
        {
            return read;
        }
    }
}

