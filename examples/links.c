/*
 * Modules over TCP and UDP through the C API, the end to end tests run it.
 *
 * ansekai_links <url> <game key> <email> <password> <ca pem file or -> <protocol>
 *
 * The data and realtime modules of the game ask for the protocol, tcp, udp or webtransport, rooms is a shared path.
 * It prints "ok" and returns 0, or prints the step that failed and returns 1.
 */
#include <ansekai/ansekai.h>

#include <stdio.h>
#include <stdlib.h>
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

typedef struct answer
{
    int done;
    int status;
    char error[64];
    char body[16384];
} answer;

static ansekai_client *client;
static char last[256];

static void heard(void *user, const ansekai_result *result)
{
    answer *out = (answer *)user;

    out->done = 1;
    out->status = result->status;
    snprintf(out->error, sizeof(out->error), "%s", result->error ? result->error : "");
    snprintf(out->body, sizeof(out->body), "%s", result->body);
}

static void changed(void *user, const ansekai_change *change)
{
    (void)user;
    snprintf(last, sizeof(last), "%s", change->value);
}

static int call(const char *method, const char *params, answer *out)
{
    memset(out, 0, sizeof(*out));

    if (!ansekai_call(client, method, params, heard, out))
    {
        return 0;
    }

    for (int waited = 0; waited < 15000 && !out->done; waited += 5)
    {
        ansekai_poll(client);
        pause_ms(5);
    }

    return out->done && out->error[0] == '\0';
}

static int wait_change(const char *value, int ms)
{
    for (int waited = 0; waited < ms; waited += 5)
    {
        ansekai_poll(client);

        if (strcmp(last, value) == 0)
        {
            return 1;
        }

        pause_ms(5);
    }

    return 0;
}

static int failed(const char *step, const char *detail)
{
    printf("FAILED %s: %s\n", step, detail ? detail : "");
    return 1;
}

static char *read_file(const char *path)
{
    FILE *file = fopen(path, "rb");

    if (!file)
    {
        return NULL;
    }

    fseek(file, 0, SEEK_END);

    long size = ftell(file);
    char *text = (char *)malloc((size_t)size + 1);

    fseek(file, 0, SEEK_SET);

    size_t read = fread(text, 1, (size_t)size, file);

    text[read] = '\0';
    fclose(file);
    return text;
}

int main(int argc, char **argv)
{
    if (argc < 7)
    {
        printf("usage: ansekai_links <url> <game key> <email> <password> <ca pem file or -> <protocol>\n");
        return 2;
    }

    const char *wanted = argv[6];
    char *ca = strcmp(argv[5], "-") != 0 ? read_file(argv[5]) : NULL;
    ansekai_options options;
    answer out;

    ansekai_options_init(&options);
    options.url = argv[1];
    options.game_key = argv[2];
    options.ca_pem = ca;
    options.timeout_ms = 5000;
    client = ansekai_create(&options);

    if (!client)
    {
        return failed("create", NULL);
    }

    char account[256];

    snprintf(account, sizeof(account), "{\"email\":\"%s\",\"password\":\"%s\"}", argv[3], argv[4]);

    if (!call("auth.register", account, &out))
    {
        return failed("register", out.error);
    }

    /* The first call goes over HTTP, the server names the protocol and the next ones take it */
    for (int round = 0; round < 20 && strcmp(ansekai_protocol(client, "data"), wanted) != 0; round++)
    {
        if (!call("data.set", "{\"key\":\"level\",\"value\":3}", &out))
        {
            return failed("data.set", out.error);
        }

        pause_ms(100);
    }

    if (strcmp(ansekai_protocol(client, "data"), wanted) != 0)
    {
        return failed("data moved", ansekai_protocol(client, "data"));
    }

    for (int round = 0; round < 5; round++)
    {
        if (!call("data.increment", "{\"key\":\"count\",\"by\":1}", &out))
        {
            return failed("data.increment on the link", out.error);
        }
    }

    if (!call("data.get", "{\"key\":\"count\"}", &out) || !strstr(out.body, "\"value\":5") || strcmp(ansekai_protocol(client, "data"), wanted) != 0)
    {
        return failed("data.get on the link", out.error[0] ? out.error : out.body);
    }

    /* A value bigger than one UDP packet still gets saved, HTTP carries it this once */
    char big[8192];
    int at = snprintf(big, sizeof(big), "{\"key\":\"big\",\"value\":\"");

    memset(big + at, 'x', 6000);
    snprintf(big + at + 6000, sizeof(big) - (size_t)at - 6000, "\"}");

    if (!call("data.set", big, &out) || !call("data.get", "{\"key\":\"big\"}", &out) || !strstr(out.body, "xxxxxxxxxx"))
    {
        return failed("a big value", out.error);
    }

    /* Realtime hears on the same kind of road */
    if (!call("realtime.set", "{\"path\":\"rooms/1\",\"value\":1}", &out))
    {
        return failed("realtime.set", out.error);
    }

    if (!ansekai_subscribe(client, "rooms", changed, NULL) || !wait_change("1", 10000))
    {
        return failed("snapshot", last);
    }

    if (!call("realtime.set", "{\"path\":\"rooms/1\",\"value\":2}", &out) || !wait_change("2", 10000))
    {
        return failed("change pushed", last);
    }

    if (strcmp(ansekai_protocol(client, "realtime"), wanted) != 0)
    {
        return failed("realtime on the link", ansekai_protocol(client, "realtime"));
    }

    ansekai_destroy(client);
    free(ca);
    printf("ok\n");
    return 0;
}
