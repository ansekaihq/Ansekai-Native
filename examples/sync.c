/*
 * Synced objects through the C API against a real server, the end to end tests run it.
 *
 * ansekai_sync <url> <game key> <room id> <email of one player> <email of another> <password> [ca pem file or -] [protocol]
 *
 * The room has a world with a floor at y 0 and a wall whose near face is at x 4.5. One player walks its hero to the wall and through it,
 * the other draws the hero from the snapshots. It prints "ok" and returns 0, or prints the step that failed and returns 1.
 */
#include <ansekai/ansekai.h>

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(_WIN32)
#include <windows.h>
#define pause_ms(ms) Sleep(ms)
#else
static void pause_ms(int ms)
{
    struct timespec time = {ms / 1000, (long)(ms % 1000) * 1000000L};

    nanosleep(&time, NULL);
}
#endif

typedef struct answer
{
    int done;
    char error[64];
    char body[1024];
} answer;

/* What a room said that the test waits for */
typedef struct room_log
{
    int joined;
    int spawned;
    int despawned;
    int corrected;
    char error[64];
    char spawned_data[1024];
    char corrected_data[1024];
} room_log;

static ansekai_client *alice;
static ansekai_client *bob;

static void heard(void *user, const ansekai_result *result)
{
    answer *out = (answer *)user;

    out->done = 1;
    snprintf(out->error, sizeof(out->error), "%s", result->error ? result->error : "");
    snprintf(out->body, sizeof(out->body), "%s", result->body);
}

static void room_heard(void *user, const ansekai_room_event *event)
{
    room_log *log = (room_log *)user;

    switch (event->type)
    {
    case ANSEKAI_ROOM_JOINED:
        log->joined++;
        break;
    case ANSEKAI_ROOM_SYNC_SPAWNED:
        log->spawned++;
        snprintf(log->spawned_data, sizeof(log->spawned_data), "%s", event->data);
        break;
    case ANSEKAI_ROOM_SYNC_DESPAWNED:
        log->despawned++;
        break;
    case ANSEKAI_ROOM_SYNC_CORRECTED:
        log->corrected++;
        snprintf(log->corrected_data, sizeof(log->corrected_data), "%s", event->data);
        break;
    case ANSEKAI_ROOM_FAILED:
        snprintf(log->error, sizeof(log->error), "%s", event->error ? event->error : "");
        break;
    default:
        break;
    }
}

/* Both clients run their callbacks while the test waits */
static void poll_both(int ms)
{
    for (int waited = 0; waited < ms; waited += 5)
    {
        ansekai_poll(alice);
        ansekai_poll(bob);
        pause_ms(5);
    }
}

static int wait_answer(answer *out, int ms)
{
    for (int waited = 0; waited < ms && !out->done; waited += 5)
    {
        poll_both(5);
    }

    return out->done && !out->error[0];
}

static int wait_flag(const int *flag, int at_least, int ms)
{
    for (int waited = 0; waited < ms && *flag < at_least; waited += 5)
    {
        poll_both(5);
    }

    return *flag >= at_least;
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

static char problem[1200];

static ansekai_client *player(const char *url, const char *key, const char *ca, const char *email, const char *password)
{
    ansekai_options options;
    answer out = {0};

    ansekai_options_init(&options);
    options.url = url;
    options.game_key = key;
    options.ca_pem = ca;
    options.timeout_ms = 8000;

    ansekai_client *made = ansekai_create(&options);

    if (!made || !ansekai_register(made, email, password, heard, &out))
    {
        return NULL;
    }

    for (int waited = 0; waited < 10000 && !out.done; waited += 5)
    {
        ansekai_poll(made);
        pause_ms(5);
    }

    snprintf(problem, sizeof(problem), "%s %s", out.done ? out.error : "no answer", out.body);

    return out.done && !out.error[0] ? made : NULL;
}

/* Walk the hero in real time, a move a frame like a game, to x from where it is; a correction stops it where the room put it, like a game does */
static void walk(uint64_t room, uint32_t hero, float *at, float to_x, float speed, const room_log *log)
{
    const float turn[4] = {0, 0, 0, 1};
    float frame = 1.0f / 30.0f;
    int corrected = log->corrected;

    while (fabsf(*at - to_x) > 0.001f)
    {
        if (log->corrected > corrected)
        {
            const char *x = strstr(log->corrected_data, "\"position\":[");

            *at = x ? strtof(x + 12, NULL) : *at;
            return;
        }

        float step = speed * frame;

        *at = fabsf(to_x - *at) <= step ? to_x : *at + (to_x > *at ? step : -step);

        float position[3] = {*at, 0, 0};

        ansekai_sync_move(alice, room, hero, position, turn, NULL);
        poll_both(33);
    }
}

/* Stand where the hero is and send it every frame like a game does, until the room corrects it or the time is over */
static void hold(uint64_t room, uint32_t hero, float *at, int ms, const room_log *log)
{
    const float turn[4] = {0, 0, 0, 1};
    int corrected = log->corrected;

    for (int waited = 0; waited < ms && log->corrected == corrected; waited += 33)
    {
        float position[3] = {*at, 0, 0};

        ansekai_sync_move(alice, room, hero, position, turn, NULL);
        poll_both(33);
    }

    if (log->corrected > corrected)
    {
        const char *x = strstr(log->corrected_data, "\"position\":[");

        *at = x ? strtof(x + 12, NULL) : *at;
    }
}

/* Where bob draws the hero now, at the render time of the room */
static float drawn_x(uint64_t room, uint32_t hero)
{
    float position[3];
    float rotation[4];

    if (!ansekai_sync_sample(bob, room, hero, ansekai_room_render_time(bob, room, 0), position, rotation, NULL))
    {
        return NAN;
    }

    return position[0];
}

int main(int argc, char **argv)
{
    if (argc < 7)
    {
        printf("usage: ansekai_sync <url> <game key> <room id> <email> <email> <password> [ca pem file or -] [protocol]\n");
        return 2;
    }

    char *ca = argc > 7 && strcmp(argv[7], "-") != 0 ? read_file(argv[7]) : NULL;
    const char *protocol = argc > 8 ? argv[8] : "websocket";
    char text[64];

    alice = player(argv[1], argv[2], ca, argv[4], argv[6]);
    bob = player(argv[1], argv[2], ca, argv[5], argv[6]);

    if (!alice || !bob)
    {
        return failed("register", problem);
    }

    room_log mine = {0};
    room_log theirs = {0};
    uint64_t room = ansekai_join(alice, argv[3], 1, room_heard, &mine);
    uint64_t watched = ansekai_join(bob, argv[3], 1, room_heard, &theirs);

    if (!room || !watched || !wait_flag(&mine.joined, 1, 10000) || !wait_flag(&theirs.joined, 1, 10000))
    {
        return failed("join", mine.error[0] ? mine.error : theirs.error);
    }

    if (strcmp(ansekai_room_protocol(alice, room), protocol) != 0)
    {
        return failed("the room uses its protocol", ansekai_room_protocol(alice, room));
    }

    /* A capsule of 1.8 m that walks 6 m/s at most */
    ansekai_sync_options options;
    answer out = {0};

    ansekai_sync_options_init(&options);
    options.prefab = "Hero";
    options.data = "{\"name\":\"Alice\"}";
    options.center[1] = 0.9f;
    options.max_speed = 6;

    if (!ansekai_sync_spawn(alice, room, &options, heard, &out) || !wait_answer(&out, 10000))
    {
        return failed("spawn", out.error);
    }

    const char *number = strstr(out.body, "\"object\":");
    uint32_t hero = number ? (uint32_t)strtoul(number + 9, NULL, 10) : 0;

    /* A spawn lost on the way comes with the list the client asks for when a snapshot names the hero */
    if (!hero || !wait_flag(&theirs.spawned, 1, 8000) || !strstr(theirs.spawned_data, "\"prefab\":\"Hero\"") || !strstr(theirs.spawned_data, "Alice"))
    {
        return failed("the other player hears of the hero", theirs.spawned_data);
    }

    if (mine.spawned != 0)
    {
        return failed("its own hero is no news to its player", mine.spawned_data);
    }

    /* To the wall at 4.5 m/s, bob draws it there once the render time passed the last move */
    float at = 0;

    walk(room, hero, &at, 4.0f, 4.5f, &mine);
    hold(room, hero, &at, 600, &mine);

    float drawn = drawn_x(watched, hero);

    if (!(fabsf(drawn - 4.0f) < 0.05f) || mine.corrected != 0)
    {
        snprintf(text, sizeof(text), "%.3f, %d corrections", drawn, mine.corrected);
        return failed("a fair walk reaches the other player", text);
    }

    /* Through the wall a second later: slow enough, but its way crosses the wall, the room puts it back */
    poll_both(1000);
    walk(room, hero, &at, 7.0f, 6.0f, &mine);

    /* A correction lost on the way comes again while the game keeps sending from the refused place */
    if (mine.corrected == 0)
    {
        hold(room, hero, &at, 5000, &mine);
    }

    if (mine.corrected == 0 || !strstr(mine.corrected_data, "\"epoch\":1"))
    {
        return failed("a move through the wall comes back", mine.corrected_data);
    }

    poll_both(1200);

    if (!(drawn_x(watched, hero) < 4.5f))
    {
        snprintf(text, sizeof(text), "%.3f", drawn_x(watched, hero));
        return failed("the other player never sees it beyond the wall", text);
    }

    /* The SDK took the new epoch, the next moves count again from where the room put the hero */
    if (fabsf(at - 4.0f) > 0.01f)
    {
        snprintf(text, sizeof(text), "%.3f", at);
        return failed("the correction puts the hero where it stood", text);
    }

    walk(room, hero, &at, 3.0f, 4.5f, &mine);
    hold(room, hero, &at, 600, &mine);

    if (!(fabsf(drawn_x(watched, hero) - 3.0f) < 0.05f) || mine.corrected != 1)
    {
        snprintf(text, sizeof(text), "%.3f, %d corrections", drawn_x(watched, hero), mine.corrected);
        return failed("moves go on after the correction", text);
    }

    /* Taking the hero away tells the other player */
    memset(&out, 0, sizeof(out));

    /* A despawn lost on the way: the next full snapshot doesn't have the hero */
    if (!ansekai_sync_despawn(alice, room, hero, heard, &out) || !wait_answer(&out, 10000) || !wait_flag(&theirs.despawned, 1, 8000))
    {
        return failed("despawn", out.error);
    }

    float position[3] = {0, 0, 0};
    const float turn[4] = {0, 0, 0, 1};

    if (ansekai_sync_move(alice, room, hero, position, turn, NULL) != 0)
    {
        return failed("an object that is gone takes no moves", NULL);
    }

    ansekai_room_leave(alice, room);
    ansekai_room_leave(bob, watched);
    ansekai_destroy(alice);
    ansekai_destroy(bob);
    free(ca);
    printf("ok\n");
    return 0;
}
