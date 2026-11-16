/*
 * Faults of the network for the end to end tests, loaded with LD_PRELOAD on Linux.
 *
 * A name that ends with .slow never answers in time, like a DNS server on a bad network.
 * A connect to a port listed in ANSEKAI_TEST_BLOCKED_PORTS, with commas, is refused, like a network that blocks it.
 */
#define _GNU_SOURCE

#include <dlfcn.h>
#include <errno.h>
#include <netdb.h>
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

    return real(fd, address, size);
}
