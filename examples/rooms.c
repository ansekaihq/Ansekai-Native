/*
 * Rooms through the C API against a real server, the end to end tests run it.
 *
 * ansekai_rooms <url> <game key> <email> <password> [ca pem file or -] [protocol] [template]
 *
 * The game needs the templates the tests make: native_duel opens a room for one player at once, native_pair waits for two.
 * The protocol is the one the room must use, websocket by default, the template one like native_duel that asks for it.
 * It prints "ok" and returns 0, or prints the step that failed and returns 1.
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
    int status;
    char error[64];
    char body[8192];
} answer;

/* Everything a room said, the newest of each kind */
typedef struct room_log
{
    int joined;
    int failed;
    int closed;
    int states;
    int messages;
    char error[64];
    char joined_data[2048];
    char message[2048];
    char closed_data[1024];
} room_log;

static ansekai_client *client;

static void heard(void *user, const ansekai_result *result)
{
    answer *out = (answer *)user;

    out->done = 1;
    out->status = result->status;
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
        snprintf(log->joined_data, sizeof(log->joined_data), "%s", event->data);
        break;
    case ANSEKAI_ROOM_MESSAGE:
        log->messages++;
        snprintf(log->message, sizeof(log->message), "%s", event->data);
        break;
    case ANSEKAI_ROOM_STATE:
        log->states++;
        break;
    case ANSEKAI_ROOM_CLOSED:
        log->closed++;
        snprintf(log->closed_data, sizeof(log->closed_data), "%s", event->data);
        break;
    case ANSEKAI_ROOM_FAILED:
        log->failed++;
        snprintf(log->error, sizeof(log->error), "%s", event->error ? event->error : "");
        break;
    default:
        break;
    }
}

static int wait_answer(answer *out, int ms)
{
    for (int waited = 0; waited < ms && !out->done; waited += 5)
    {
        ansekai_poll(client);
        pause_ms(5);
    }

    return out->done;
}

/* Poll until a flag of the log is set, at most ms */
static int wait_flag(const int *flag, int ms)
{
    for (int waited = 0; waited < ms && !*flag; waited += 5)
    {
        ansekai_poll(client);
        pause_ms(5);
    }

    return *flag;
}

/* Poll until the state of the room holds a text, at most ms */
static int wait_state(uint64_t room, const char *text, int ms)
{
    char state[4096];

    for (int waited = 0; waited < ms; waited += 5)
    {
        ansekai_poll(client);

        if (ansekai_room_state(client, room, state, sizeof(state)) && strstr(state, text))
        {
            return 1;
        }

        pause_ms(5);
    }

    printf("state was %s\n", ansekai_room_state(client, room, state, sizeof(state)) ? state : "(none)");
    return 0;
}

static void assigned_to(void *user, const char *room)
{
    snprintf((char *)user, 256, "%s", room);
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

/* The id of a room out of its JSON, the tests know it is the first "id" */
static int room_id_of(const char *body, char *id, size_t size)
{
    const char *start = strstr(body, "\"id\":\"");

    if (!start)
    {
        return 0;
    }

    start += 6;

    const char *end = strchr(start, '"');

    if (!end || (size_t)(end - start) >= size)
    {
        return 0;
    }

    memcpy(id, start, (size_t)(end - start));
    id[end - start] = '\0';
    return 1;
}

int main(int argc, char **argv)
{
    if (argc < 5)
    {
        printf("usage: ansekai_rooms <url> <game key> <email> <password> [ca pem file or -]\n");
        return 2;
    }

    char *ca = argc > 5 && strcmp(argv[5], "-") != 0 ? read_file(argv[5]) : NULL;
    const char *protocol = argc > 6 ? argv[6] : "websocket";
    const char *duel_template = argc > 7 ? argv[7] : "native_duel";
    char create[128];
    ansekai_options options;
    answer out;
    char id[64];
    char player[512];

    ansekai_options_init(&options);
    options.url = argv[1];
    options.game_key = argv[2];
    options.ca_pem = ca;
    options.timeout_ms = 8000;
    client = ansekai_create(&options);

    if (!client)
    {
        return failed("create", NULL);
    }

    memset(&out, 0, sizeof(out));

    if (!ansekai_register(client, argv[3], argv[4], heard, &out) || !wait_answer(&out, 10000) || out.error[0])
    {
        return failed("register", out.error);
    }

    ansekai_player(client, player, sizeof(player));

    /* A listener of assigned rooms hears the room matching sends this player to */
    char assigned[256] = {0};

    ansekai_on_assigned(client, assigned_to, assigned);

    /* Matching opens a room for one player at once, the closest region is the only one */
    memset(&out, 0, sizeof(out));

    if (!ansekai_match(client, duel_template, NULL, heard, &out) || !wait_answer(&out, 20000) || out.error[0] || !room_id_of(out.body, id, sizeof(id)))
    {
        return failed("match", out.error[0] ? out.error : out.body);
    }

    for (int waited = 0; waited < 8000 && !strstr(assigned, id); waited += 10)
    {
        ansekai_poll(client);
        pause_ms(10);
    }

    if (!strstr(assigned, id))
    {
        return failed("assigned room", assigned);
    }

    ansekai_on_assigned(client, NULL, NULL);

    /* The binary format: the state carries a vector */
    room_log duel = {0};
    uint64_t room = ansekai_join(client, id, 1, room_heard, &duel);

    if (!room || !wait_flag(&duel.joined, 10000))
    {
        return failed("join", duel.error);
    }

    if (!strstr(duel.joined_data, "\"players\"") || !strstr(duel.joined_data, duel_template))
    {
        return failed("joined says who is there", duel.joined_data);
    }

    if (strcmp(ansekai_room_protocol(client, room), protocol) != 0)
    {
        return failed("the room uses its protocol", ansekai_room_protocol(client, room));
    }

    if (!wait_state(room, "\"hp\":100", 10000) || !wait_state(room, "\"$v\":[1.0,2.0,3.0]", 1000))
    {
        return failed("state with a vector", NULL);
    }

    memset(&out, 0, sizeof(out));

    if (!ansekai_room_send(client, room, "{\"hit\":10,\"at\":{\"$v\":[4,5,6]}}", heard, &out) || !wait_answer(&out, 10000) || out.error[0])
    {
        return failed("room send", out.error);
    }

    if (!wait_state(room, "\"hp\":90", 10000))
    {
        return failed("a message changes the state", NULL);
    }

    /* A message of the room goes through JSON on the server, a vector in it arrives as x, y and z */
    if (!wait_flag(&duel.messages, 10000) || !strstr(duel.message, "\"x\":4") || !strstr(duel.message, "\"z\":6"))
    {
        return failed("a vector comes back", duel.message);
    }

    /* An input waits for nothing, the room still hears it */
    if (!ansekai_room_input(client, room, "{\"hit\":5}") || !wait_state(room, "\"hp\":85", 10000))
    {
        return failed("input", NULL);
    }

    /* The room pings every second, its clock is the clock of the world */
    for (int waited = 0; waited < 5000 && ansekai_room_ping(client, room) < 0; waited += 5)
    {
        ansekai_poll(client);
        pause_ms(5);
    }

    double ping = ansekai_room_ping(client, room);
    double drift = fabs(ansekai_room_time(client, room) - (double)time(NULL));
    double behind = ansekai_room_time(client, room) - ansekai_room_render_time(client, room, 0);

    /* Others are drawn a tenth of a second behind the clock of the room unless the game says otherwise */
    if (fabs(behind - 0.1) > 0.01 || fabs(ansekai_room_time(client, room) - ansekai_room_render_time(client, room, 0.25) - 0.25) > 0.01)
    {
        return failed("render time", NULL);
    }

    if (ping < 0 || ping > 1 || drift > 5)
    {
        char detail[128];

        snprintf(detail, sizeof(detail), "ping %f drift %f", ping, drift);
        return failed("server time", detail);
    }

    memset(&out, 0, sizeof(out));
    ansekai_room_send(client, room, "{\"done\":true}", heard, &out);

    if (!wait_flag(&duel.closed, 10000) || !strstr(duel.closed_data, "\"over\":true"))
    {
        return failed("the room closes with its result", duel.closed_data);
    }

    if (ansekai_room_input(client, room, "{\"hit\":1}"))
    {
        return failed("a closed room takes nothing", NULL);
    }

    ansekai_room_leave(client, room);

    /* The JSON format, in a room the player opens itself */
    memset(&out, 0, sizeof(out));

    snprintf(create, sizeof(create), "{\"template\":\"%s\"}", duel_template);

    if (!ansekai_call(client, "rooms.create", create, heard, &out) || !wait_answer(&out, 10000) || out.error[0] || !room_id_of(out.body, id, sizeof(id)))
    {
        return failed("create a room", out.error[0] ? out.error : out.body);
    }

    room_log open = {0};
    uint64_t second = ansekai_join(client, id, 0, room_heard, &open);

    if (!second || !wait_flag(&open.joined, 10000) || !wait_state(second, "\"hp\":100", 10000))
    {
        return failed("join in JSON", open.error);
    }

    /* WebTransport carries only the binary format, a JSON room of its template takes the WebSocket */
    if (strcmp(ansekai_room_protocol(client, second), strcmp(protocol, "webtransport") == 0 ? "websocket" : protocol) != 0)
    {
        return failed("the JSON room uses its protocol", ansekai_room_protocol(client, second));
    }

    memset(&out, 0, sizeof(out));

    if (!ansekai_room_send(client, second, "{\"hit\":30}", heard, &out) || !wait_answer(&out, 10000) || out.error[0] || !wait_state(second, "\"hp\":70", 10000))
    {
        return failed("a message in JSON", out.error);
    }

    ansekai_room_leave(client, second);

    if (ansekai_room_time(client, second) != 0)
    {
        return failed("a room that was left is gone", NULL);
    }

    /* A wait in line for two players stops when the game stops that call */
    memset(&out, 0, sizeof(out));

    uint64_t out_request = ansekai_match(client, "native_pair", NULL, heard, &out);

    if (!out_request)
    {
        return failed("match for two", NULL);
    }

    pause_ms(1500);
    ansekai_cancel(client, out_request);

    if (!wait_answer(&out, 10000) || strcmp(out.error, "aborted") != 0)
    {
        return failed("cancel a wait", out.error);
    }

    /* A room that isn't there */
    room_log missing = {0};

    if (!ansekai_join(client, "00000000-0000-0000-0000-000000000000", 1, room_heard, &missing) || !wait_flag(&missing.failed, 10000))
    {
        return failed("a missing room fails", NULL);
    }

    ansekai_destroy(client);
    free(ca);
    printf("ok\n");
    return 0;
}
