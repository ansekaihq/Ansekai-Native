/*
 * A subscription that outlives a broken connection, the end to end tests run it.
 *
 * ansekai_live <url> <game key> <email> <password> <path>
 *
 * It hears the path, prints "ready" once the value "before" is there, then waits up to a minute for the value "after".
 * The tests cut every socket of the game in between, so "after" only comes when the client connected again by itself.
 */
#include <ansekai/ansekai.h>

#include <stdio.h>
#include <string.h>

#if defined(_WIN32)
#include <windows.h>
#define pause_ms(ms) Sleep(ms)
#else
#include <time.h>
static void pause_ms(int ms)
{
    struct timespec time = {ms / 1000, (long)(ms % 1000) * 1000000L};

    nanosleep(&time, NULL);
}
#endif

static char last[256];
static int signed_in;
static int cut; /* The socket of realtime was gone for a while */

static void changed(void *user, const ansekai_change *change)
{
    (void)user;
    snprintf(last, sizeof(last), "%s", change->value);
}

static void registered(void *user, const ansekai_result *result)
{
    (void)user;
    signed_in = result->error ? -1 : 1;
}

static int wait_for(ansekai_client *client, const char *value, int ms)
{
    for (int waited = 0; waited < ms; waited += 10)
    {
        ansekai_poll(client);

        if (strcmp(last, value) == 0)
        {
            return 1;
        }

        if (strcmp(ansekai_protocol(client, "realtime"), "http") == 0)
        {
            cut = 1;
        }

        pause_ms(10);
    }

    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 6)
    {
        printf("usage: ansekai_live <url> <game key> <email> <password> <path>\n");
        return 2;
    }

    ansekai_options options;

    ansekai_options_init(&options);
    options.url = argv[1];
    options.game_key = argv[2];
    options.timeout_ms = 4000;

    ansekai_client *client = ansekai_create(&options);

    if (!client || !ansekai_register(client, argv[3], argv[4], registered, NULL))
    {
        printf("FAILED create\n");
        return 1;
    }

    for (int waited = 0; waited < 10000 && signed_in == 0; waited += 10)
    {
        ansekai_poll(client);
        pause_ms(10);
    }

    if (signed_in != 1 || !ansekai_subscribe(client, argv[5], changed, NULL) || !wait_for(client, "\"before\"", 10000))
    {
        printf("FAILED subscribe, last %s\n", last);
        return 1;
    }

    cut = 0;
    printf("ready\n");
    fflush(stdout);

    if (!wait_for(client, "\"after\"", 60000))
    {
        printf("FAILED after the cut, last %s\n", last);
        return 1;
    }

    ansekai_destroy(client);
    printf(cut ? "the socket was cut and came back\nok\n" : "FAILED the socket was never cut\n");
    return cut ? 0 : 1;
}
