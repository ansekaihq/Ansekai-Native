/*
 * A whole session through the C API against a real server, the end to end tests run it.
 *
 * ansekai_smoke <url> <game key> <email> <password> <storage file> [ca pem file or -] [insecure 0 or 1] [untrusted]
 *
 * With "untrusted" it only checks that a server whose certificate isn't trusted is refused.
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
    char body[4096];
} answer;

/* The newest change of the signed in player the game heard */
typedef struct sessions
{
    int count;
    int reason;
    char player[512];
    char error[64];
} sessions;

static sessions session;

static void session_heard(void *user, const ansekai_session_change *change)
{
    (void)user;
    session.count++;
    session.reason = change->reason;
    snprintf(session.player, sizeof(session.player), "%s", change->player ? change->player : "");
    snprintf(session.error, sizeof(session.error), "%s", change->error ? change->error : "");
}

/* The game heard this change of the session last, with a player that holds the text or nobody when it is NULL */
static int session_is(int reason, const char *player, const char *error)
{
    return session.reason == reason && (player ? strstr(session.player, player) != NULL : session.player[0] == '\0') && strcmp(session.error, error) == 0;
}

typedef struct changes
{
    int count;
    char path[256];
    char value[1024];
} changes;

static void changed(void *user, const ansekai_change *change)
{
    changes *out = (changes *)user;

    out->count++;
    snprintf(out->path, sizeof(out->path), "%s", change->path);
    snprintf(out->value, sizeof(out->value), "%s", change->value);
}

/* Poll until a change with this value came, or the time ran out */
static int wait_change(ansekai_client *client, changes *seen, const char *value, int ms)
{
    for (int round = 0; round < ms / 5; round++)
    {
        ansekai_poll(client);

        if (strcmp(seen->value, value) == 0)
        {
            return 1;
        }

        pause_ms(5);
    }

    return 0;
}

static void heard(void *user, const ansekai_result *result)
{
    answer *out = (answer *)user;

    out->done = 1;
    out->status = result->status;
    snprintf(out->error, sizeof(out->error), "%s", result->error ? result->error : "");
    snprintf(out->body, sizeof(out->body), "%s", result->body);
}

/* Poll like a game loop until the answer comes, at most 20 seconds */
static int wait_for(ansekai_client *client, answer *out)
{
    for (int round = 0; round < 4000 && !out->done; round++)
    {
        ansekai_poll(client);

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

static ansekai_client *open_client(char **argv, int argc, const char *ca)
{
    ansekai_options options;

    ansekai_options_init(&options);
    options.url = argv[1];
    options.game_key = argv[2];
    options.storage_path = argv[5];
    options.timeout_ms = 8000;
    options.ca_pem = ca;
    options.insecure_tls = argc > 7 && strcmp(argv[7], "1") == 0;

    ansekai_client *client = ansekai_create(&options);

    ansekai_on_session(client, session_heard, NULL);
    return client;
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
        printf("usage: ansekai_smoke <url> <game key> <email> <password> <storage file> [ca pem file or -] [insecure 0 or 1] [untrusted]\n");
        return 2;
    }

    char *ca = argc > 6 && strcmp(argv[6], "-") != 0 ? read_file(argv[6]) : NULL;
    ansekai_client *client = open_client(argv, argc, ca);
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
        CALL("untrusted", ansekai_me(client, heard, &out));

        if (strcmp(out.body, "{\"player\":null}") != 0)
        {
            return failed("untrusted needs no call without a session", &out);
        }

        CALL("untrusted", ansekai_login(client, argv[3], argv[4], heard, &out));

        if (strcmp(out.error, "certificate_error") != 0)
        {
            return failed("untrusted", &out);
        }

        ansekai_destroy(client);
        printf("ok\n");
        return 0;
    }

    if (ansekai_player(client, player, sizeof(player)) != 0)
    {
        return failed("nobody at the start", NULL);
    }

    CALL("me before", ansekai_me(client, heard, &out));

    if (out.error[0] || strcmp(out.body, "{\"player\":null}") != 0)
    {
        return failed("me before", &out);
    }

    CALL("register", ansekai_register(client, argv[3], argv[4], heard, &out));

    if (out.error[0] || ansekai_player(client, player, sizeof(player)) == 0 || !strstr(player, argv[3]))
    {
        return failed("register", &out);
    }

    if (!session_is(ANSEKAI_SIGNED_IN, argv[3], ""))
    {
        return failed("the game hears the sign in", NULL);
    }

    CALL("data.set", ansekai_call(client, "data.set", "{\"key\":\"level\",\"value\":3}", heard, &out));

    if (out.error[0] || !strstr(out.body, "\"value\":3"))
    {
        return failed("data.set", &out);
    }

    CALL("data.get", ansekai_call(client, "data.get", "{\"key\":\"level\"}", heard, &out));

    if (out.error[0] || !strstr(out.body, "\"value\":3"))
    {
        return failed("data.get", &out);
    }

    CALL("missing key", ansekai_call(client, "data.get", "{\"key\":\"nothing\"}", heard, &out));

    if (strcmp(out.error, "key_not_found") != 0 || out.status != 404)
    {
        return failed("missing key", &out);
    }

    CALL("unknown method", ansekai_call(client, "nothing.here", NULL, heard, &out));

    if (strcmp(out.error, "unknown_method") != 0)
    {
        return failed("unknown method", &out);
    }

    if (ansekai_call(client, "data.get", "[1, 2", heard, &out) != 0)
    {
        return failed("broken params are refused", NULL);
    }

    /* A new run of the game finds the session in the file */
    ansekai_destroy(client);
    client = open_client(argv, argc, ca);

    if (!client || ansekai_player(client, player, sizeof(player)) == 0 || !strstr(player, argv[3]))
    {
        return failed("session kept", NULL);
    }

    CALL("me after", ansekai_me(client, heard, &out));

    if (out.error[0] || !strstr(out.body, argv[3]))
    {
        return failed("me after", &out);
    }

    CALL("logout", ansekai_logout(client, heard, &out));

    if (out.error[0] || ansekai_player(client, player, sizeof(player)) != 0)
    {
        return failed("logout", &out);
    }

    if (!session_is(ANSEKAI_SIGNED_OUT, NULL, ""))
    {
        return failed("the game hears the logout", NULL);
    }

    CALL("data without a player", ansekai_call(client, "data.get", "{\"key\":\"level\"}", heard, &out));

    if (strcmp(out.error, "not_signed_in") != 0)
    {
        return failed("data without a player", &out);
    }

    CALL("login", ansekai_login(client, argv[3], argv[4], heard, &out));

    if (out.error[0])
    {
        return failed("login", &out);
    }

    CALL("data after login", ansekai_call(client, "data.get", "{\"key\":\"level\"}", heard, &out));

    if (out.error[0] || !strstr(out.body, "\"value\":3"))
    {
        return failed("data after login", &out);
    }

    /* Another client of the same device logs out, so the server ended the session this one still holds and its next call tells the game why */
    ansekai_client *other = open_client(argv, argc, ca);
    ansekai_client *mine = client;

    client = other;
    CALL("logout on another client", ansekai_logout(client, heard, &out));
    ansekai_destroy(other);
    client = mine;

    int before = session.count;

    CALL("data after the server ended it", ansekai_call(client, "data.get", "{\"key\":\"level\"}", heard, &out));

    if (strcmp(out.error, "not_signed_in") != 0 || session.count != before + 1 || !session_is(ANSEKAI_SESSION_ENDED, NULL, "not_signed_in"))
    {
        return failed("the game hears the server end the session", &out);
    }

    CALL("login again", ansekai_login(client, argv[3], argv[4], heard, &out));

    if (out.error[0] || !session_is(ANSEKAI_SIGNED_IN, argv[3], ""))
    {
        return failed("login again", &out);
    }

    /* The data module asks for a WebSocket, its next calls move there by themselves */
    for (int round = 0; round < 3; round++)
    {
        CALL("data on the way to a socket", ansekai_call(client, "data.get", "{\"key\":\"level\"}", heard, &out));

        if (out.error[0] || !strstr(out.body, "\"value\":3"))
        {
            return failed("data on the way to a socket", &out);
        }

        pause_ms(100);
    }

    if (strcmp(ansekai_protocol(client, "data"), "websocket") != 0)
    {
        return failed("data moved to a socket", NULL);
    }

    /* What is at a path now comes first, then every change by itself */
    changes seen = {0};

    CALL("realtime.set", ansekai_call(client, "realtime.set", "{\"path\":\"rooms/1\",\"value\":1}", heard, &out));

    if (out.error[0])
    {
        return failed("realtime.set", &out);
    }

    uint64_t subscription = ansekai_subscribe(client, "rooms", changed, &seen);

    if (subscription == 0 || !wait_change(client, &seen, "1", 10000) || strcmp(seen.path, "rooms/1") != 0)
    {
        return failed("snapshot", NULL);
    }

    CALL("change", ansekai_call(client, "realtime.set", "{\"path\":\"rooms/1\",\"value\":{\"open\":true}}", heard, &out));

    if (out.error[0] || !wait_change(client, &seen, "{\"open\":true}", 10000))
    {
        printf("seen %d %s %s\n", seen.count, seen.path, seen.value);
        return failed("change pushed", &out);
    }

    if (strcmp(ansekai_protocol(client, "realtime"), "websocket") != 0)
    {
        return failed("realtime hears on a socket", NULL);
    }

    /* After unsubscribe nothing comes anymore */
    ansekai_unsubscribe(client, subscription);
    CALL("change unheard", ansekai_call(client, "realtime.set", "{\"path\":\"rooms/1\",\"value\":3}", heard, &out));

    if (out.error[0] || wait_change(client, &seen, "3", 1500))
    {
        return failed("change unheard", &out);
    }

    CALL("wrong password", ansekai_login(client, argv[3], "not the password", heard, &out));

    if (out.status != 401 || out.error[0] == '\0')
    {
        return failed("wrong password", &out);
    }

    /* The tests published Oyna for tr, tr-TR gets it and the second start gets the same from the device after a 304 */
    CALL("content", ansekai_content(client, "tr-TR", heard, &out));

    if (out.error[0] || !strstr(out.body, "\"language\":\"tr\"") || !strstr(out.body, "Oyna"))
    {
        return failed("content", &out);
    }

    CALL("content kept", ansekai_content(client, "tr-TR", heard, &out));

    if (out.error[0] || out.status != 200 || !strstr(out.body, "Oyna"))
    {
        return failed("content kept", &out);
    }

    ansekai_destroy(client);
    free(ca);
    printf("ok\n");
    return 0;
}
