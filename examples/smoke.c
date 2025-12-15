/*
 * A whole session through the C API against a real server, the end to end tests run it.
 *
 * anteiku_smoke <url> <game key> <email> <password> <storage file> [ca pem file or -] [insecure 0 or 1] [untrusted]
 *
 * With "untrusted" it only checks that a server whose certificate isn't trusted is refused.
 * It prints "ok" and returns 0, or prints the step that failed and returns 1.
 */
#include <anteiku/anteiku.h>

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
    char body[4096];
} answer;

typedef struct changes
{
    int count;
    char path[256];
    char value[1024];
} changes;

static void changed(void *user, const anteiku_change *change)
{
    changes *out = (changes *)user;

    out->count++;
    snprintf(out->path, sizeof(out->path), "%s", change->path);
    snprintf(out->value, sizeof(out->value), "%s", change->value);
}

/* Poll until a change with this value came, or the time ran out */
static int wait_change(anteiku_client *client, changes *seen, const char *value, int ms)
{
    for (int round = 0; round < ms / 5; round++)
    {
        anteiku_poll(client);

        if (strcmp(seen->value, value) == 0)
        {
            return 1;
        }

        pause_ms(5);
    }

    return 0;
}

static void heard(void *user, const anteiku_result *result)
{
    answer *out = (answer *)user;

    out->done = 1;
    out->status = result->status;
    snprintf(out->error, sizeof(out->error), "%s", result->error ? result->error : "");
    snprintf(out->body, sizeof(out->body), "%s", result->body);
}

/* Poll like a game loop until the answer comes, at most 20 seconds */
static int wait_for(anteiku_client *client, answer *out)
{
    for (int round = 0; round < 4000 && !out->done; round++)
    {
        anteiku_poll(client);

        if (!out->done)
        {
            pause_ms(5);
        }
    }

    return out->done;
}

static int failed(const char *step, const answer *out)
{
    printf("FAILED %s: status %d error '%s' body %s\n", step, out ? out->status : 0, out ? out->error : "", out ? out->body : "");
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

static anteiku_client *open_client(char **argv, int argc, const char *ca)
{
    anteiku_options options;

    anteiku_options_init(&options);
    options.url = argv[1];
    options.game_key = argv[2];
    options.storage_path = argv[5];
    options.timeout_ms = 8000;
    options.ca_pem = ca;
    options.insecure_tls = argc > 7 && strcmp(argv[7], "1") == 0;

    return anteiku_create(&options);
}

#define CALL(step, start)                                                                                                                            \
    do                                                                                                                                               \
    {                                                                                                                                                \
        memset(&out, 0, sizeof(out));                                                                                                                \
        if ((start) == 0 || !wait_for(client, &out))                                                                                                 \
        {                                                                                                                                            \
            return failed(step, &out);                                                                                                               \
        }                                                                                                                                            \
    } while (0)

int main(int argc, char **argv)
{
    if (argc < 6)
    {
        printf("usage: anteiku_smoke <url> <game key> <email> <password> <storage file> [ca pem file or -] [insecure 0 or 1] [untrusted]\n");
        return 2;
    }

    char *ca = argc > 6 && strcmp(argv[6], "-") != 0 ? read_file(argv[6]) : NULL;
    anteiku_client *client = open_client(argv, argc, ca);
    answer out;
    char player[1024];

    if (!client)
    {
        return failed("create", NULL);
    }

    remove(argv[5]);

    /* A server whose certificate nobody vouches for is refused before anything is sent */
    if (argc > 8 && strcmp(argv[8], "untrusted") == 0)
    {
        CALL("untrusted", anteiku_me(client, heard, &out));

        if (strcmp(out.body, "{\"player\":null}") != 0)
        {
            return failed("untrusted needs no call without a session", &out);
        }

        CALL("untrusted", anteiku_login(client, argv[3], argv[4], heard, &out));

        if (strcmp(out.error, "certificate_error") != 0)
        {
            return failed("untrusted", &out);
        }

        anteiku_destroy(client);
        printf("ok\n");
        return 0;
    }

    if (anteiku_player(client, player, sizeof(player)) != 0)
    {
        return failed("nobody at the start", NULL);
    }

    CALL("me before", anteiku_me(client, heard, &out));

    if (out.error[0] || strcmp(out.body, "{\"player\":null}") != 0)
    {
        return failed("me before", &out);
    }

    CALL("register", anteiku_register(client, argv[3], argv[4], heard, &out));

    if (out.error[0] || anteiku_player(client, player, sizeof(player)) == 0 || !strstr(player, argv[3]))
    {
        return failed("register", &out);
    }

    CALL("data.set", anteiku_call(client, "data.set", "{\"key\":\"level\",\"value\":3}", heard, &out));

    if (out.error[0] || !strstr(out.body, "\"value\":3"))
    {
        return failed("data.set", &out);
    }

    CALL("data.get", anteiku_call(client, "data.get", "{\"key\":\"level\"}", heard, &out));

    if (out.error[0] || !strstr(out.body, "\"value\":3"))
    {
        return failed("data.get", &out);
    }

    CALL("missing key", anteiku_call(client, "data.get", "{\"key\":\"nothing\"}", heard, &out));

    if (strcmp(out.error, "key_not_found") != 0 || out.status != 404)
    {
        return failed("missing key", &out);
    }

    CALL("unknown method", anteiku_call(client, "nothing.here", NULL, heard, &out));

    if (strcmp(out.error, "unknown_method") != 0)
    {
        return failed("unknown method", &out);
    }

    if (anteiku_call(client, "data.get", "[1, 2", heard, &out) != 0)
    {
        return failed("broken params are refused", NULL);
    }

    /* A new run of the game finds the session in the file */
    anteiku_destroy(client);
    client = open_client(argv, argc, ca);

    if (!client || anteiku_player(client, player, sizeof(player)) == 0 || !strstr(player, argv[3]))
    {
        return failed("session kept", NULL);
    }

    CALL("me after", anteiku_me(client, heard, &out));

    if (out.error[0] || !strstr(out.body, argv[3]))
    {
        return failed("me after", &out);
    }

    CALL("logout", anteiku_logout(client, heard, &out));

    if (out.error[0] || anteiku_player(client, player, sizeof(player)) != 0)
    {
        return failed("logout", &out);
    }

    CALL("data without a player", anteiku_call(client, "data.get", "{\"key\":\"level\"}", heard, &out));

    if (strcmp(out.error, "not_signed_in") != 0)
    {
        return failed("data without a player", &out);
    }

    CALL("login", anteiku_login(client, argv[3], argv[4], heard, &out));

    if (out.error[0])
    {
        return failed("login", &out);
    }

    CALL("data after login", anteiku_call(client, "data.get", "{\"key\":\"level\"}", heard, &out));

    if (out.error[0] || !strstr(out.body, "\"value\":3"))
    {
        return failed("data after login", &out);
    }

    /* The data module asks for a WebSocket, its next calls move there by themselves */
    for (int round = 0; round < 3; round++)
    {
        CALL("data on the way to a socket", anteiku_call(client, "data.get", "{\"key\":\"level\"}", heard, &out));

        if (out.error[0] || !strstr(out.body, "\"value\":3"))
        {
            return failed("data on the way to a socket", &out);
        }

        pause_ms(100);
    }

    if (strcmp(anteiku_protocol(client, "data"), "websocket") != 0)
    {
        return failed("data moved to a socket", NULL);
    }

    /* What is at a path now comes first, then every change by itself */
    changes seen = {0};

    CALL("realtime.set", anteiku_call(client, "realtime.set", "{\"path\":\"rooms/1\",\"value\":1}", heard, &out));

    if (out.error[0])
    {
        return failed("realtime.set", &out);
    }

    uint64_t subscription = anteiku_subscribe(client, "rooms", changed, &seen);

    if (subscription == 0 || !wait_change(client, &seen, "1", 10000) || strcmp(seen.path, "rooms/1") != 0)
    {
        return failed("snapshot", NULL);
    }

    CALL("change", anteiku_call(client, "realtime.set", "{\"path\":\"rooms/1\",\"value\":{\"open\":true}}", heard, &out));

    if (out.error[0] || !wait_change(client, &seen, "{\"open\":true}", 10000))
    {
        printf("seen %d %s %s\n", seen.count, seen.path, seen.value);
        return failed("change pushed", &out);
    }

    if (strcmp(anteiku_protocol(client, "realtime"), "websocket") != 0)
    {
        return failed("realtime hears on a socket", NULL);
    }

    /* After unsubscribe nothing comes anymore */
    anteiku_unsubscribe(client, subscription);
    CALL("change unheard", anteiku_call(client, "realtime.set", "{\"path\":\"rooms/1\",\"value\":3}", heard, &out));

    if (out.error[0] || wait_change(client, &seen, "3", 1500))
    {
        return failed("change unheard", &out);
    }

    CALL("wrong password", anteiku_login(client, argv[3], "not the password", heard, &out));

    if (out.status != 401 || out.error[0] == '\0')
    {
        return failed("wrong password", &out);
    }

    anteiku_destroy(client);
    free(ca);
    printf("ok\n");
    return 0;
}
