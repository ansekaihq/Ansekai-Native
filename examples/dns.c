/*
 * A server whose name never resolves, the end to end tests run it with the netfault library of the tests.
 *
 * ansekai_dns <url with a name that hangs> <game key>
 *
 * The call must end with timeout within its time, not hang with the lookup.
 * It prints "ok" and returns 0, or prints what went wrong and returns 1.
 */
#include <ansekai/ansekai.h>

#include <stdio.h>
#include <string.h>
#include <time.h>

typedef struct answer
{
    int done;
    char error[64];
} answer;

static void heard(void *user, const ansekai_result *result)
{
    answer *out = (answer *)user;

    out->done = 1;
    snprintf(out->error, sizeof(out->error), "%s", result->error ? result->error : "");
}

static double seconds(void)
{
    struct timespec now;

    clock_gettime(CLOCK_MONOTONIC, &now);
    return (double)now.tv_sec + (double)now.tv_nsec / 1e9;
}

int main(int argc, char **argv)
{
    if (argc < 3)
    {
        printf("usage: ansekai_dns <url> <game key>\n");
        return 2;
    }

    ansekai_options options;
    answer out = {0};

    ansekai_options_init(&options);
    options.url = argv[1];
    options.game_key = argv[2];
    options.timeout_ms = 1500;

    ansekai_client *client = ansekai_create(&options);
    double started = seconds();

    if (!client || !ansekai_call(client, "data.get", "{\"key\":\"x\"}", heard, &out))
    {
        printf("FAILED create\n");
        return 1;
    }

    while (!out.done && seconds() - started < 15)
    {
        struct timespec pause = {0, 5000000L};

        ansekai_poll(client);
        nanosleep(&pause, NULL);
    }

    double took = seconds() - started;

    /* The call tries its home once more when it can't reach it, two lookups at most */
    if (!out.done || strcmp(out.error, "timeout") != 0 || took > 4.0)
    {
        printf("FAILED the lookup held the call: done %d error '%s' after %.1f s\n", out.done, out.error, took);
        return 1;
    }

    ansekai_destroy(client);
    printf("ok\n");
    return 0;
}
