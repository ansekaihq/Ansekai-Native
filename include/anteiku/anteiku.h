/*
 * The C API of the Anteiku native SDK, Unity, Unreal, Godot and any other engine wrap this one header.
 *
 * Calls never block: each one returns a request id at once and the network work happens on threads of the SDK.
 * Answers wait in the client until the game calls anteiku_poll, the callbacks then run on the thread that polls,
 * which is the main thread of the engine. Every string the SDK gives is UTF-8 and lives until the callback returns.
 */
#ifndef ANTEIKU_H
#define ANTEIKU_H

#include <stddef.h>
#include <stdint.h>

#if defined(ANTEIKU_SHARED)
#if defined(_WIN32)
#if defined(ANTEIKU_BUILDING)
#define ANTEIKU_API __declspec(dllexport)
#else
#define ANTEIKU_API __declspec(dllimport)
#endif
#else
#define ANTEIKU_API __attribute__((visibility("default")))
#endif
#else
#define ANTEIKU_API
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef struct anteiku_client anteiku_client;

/* What a client starts with, fill it after anteiku_options_init so fields added later keep their defaults */
typedef struct anteiku_options
{
    uint32_t size;            /* sizeof(anteiku_options), set by anteiku_options_init */
    const char *url;          /* Address of the Anteiku server, like https://play.example.com */
    const char *game_key;     /* From the SDK page of the panel */
    const char *storage_path; /* A file where the session and the home of the game stay, NULL keeps them in memory */
    int timeout_ms;           /* For one call, 10000 by default */
    int threads;              /* Calls that can wait on the network at once, 3 by default */
    const char *ca_pem;       /* More roots to trust in PEM, for a server with a certificate of its own */
    int insecure_tls;         /* 1 skips the certificate check, only for a server on your own machine */
} anteiku_options;

/* How a call ended, error is NULL when it worked */
typedef struct anteiku_result
{
    uint64_t request;     /* The id the call returned */
    int status;           /* The HTTP status, 0 when no answer came */
    const char *error;    /* A code like "not_signed_in", "network_error" or "timeout", NULL on success */
    int retry_after;      /* Seconds to wait before trying again, set with "rate_limited" */
    const char *body;     /* The answer as JSON, "null" when there is none */
    const char *protocol; /* The connection the module asks for, like "websocket", empty when this one is right */
} anteiku_result;

typedef void (*anteiku_callback)(void *user, const anteiku_result *result);

/* The version of the SDK, like "0.1.0" */
ANTEIKU_API const char *anteiku_version(void);

/* Fill the options with their defaults */
ANTEIKU_API void anteiku_options_init(anteiku_options *options);

/* Make a client for one game, NULL when the url or the key is missing, a saved session is read at once */
ANTEIKU_API anteiku_client *anteiku_create(const anteiku_options *options);

/* Stop the client, waiting calls are dropped without their callbacks, one already on the network ends first, at most timeout_ms */
ANTEIKU_API void anteiku_destroy(anteiku_client *client);

/* Run the callbacks of the calls that ended, on the thread that calls this, it returns how many ran */
ANTEIKU_API int anteiku_poll(anteiku_client *client);

/*
 * Call any method of a module, like "data.set" with {"key":"level","value":3}.
 * params is a JSON object or NULL, the token of the signed in player goes along by itself.
 * It returns 0 when the call can't start, the callback then never runs.
 */
ANTEIKU_API uint64_t anteiku_call(anteiku_client *client, const char *method, const char *params, anteiku_callback callback, void *user);

/* Create a player and sign them in, the session stays on the device */
ANTEIKU_API uint64_t anteiku_register(anteiku_client *client, const char *email, const char *password, anteiku_callback callback, void *user);

/* Sign a player in */
ANTEIKU_API uint64_t anteiku_login(anteiku_client *client, const char *email, const char *password, anteiku_callback callback, void *user);

/* Start without an account, the game must have guests on */
ANTEIKU_API uint64_t anteiku_guest(anteiku_client *client, anteiku_callback callback, void *user);

/* Give the guest of this device an email and a password, it keeps its id and everything it saved */
ANTEIKU_API uint64_t anteiku_upgrade(anteiku_client *client, const char *email, const char *password, anteiku_callback callback, void *user);

/* Sign out, the player is gone from this device even when the server can't be reached */
ANTEIKU_API uint64_t anteiku_logout(anteiku_client *client, anteiku_callback callback, void *user);

/* Ask the server who is signed in, the body is {"player":null} when nobody is */
ANTEIKU_API uint64_t anteiku_me(anteiku_client *client, anteiku_callback callback, void *user);

/* A value of the Realtime Database that changed, value is JSON and "null" when the path was deleted */
typedef struct anteiku_change
{
    uint64_t subscription; /* The id anteiku_subscribe returned */
    const char *path;      /* Like "rooms/1" */
    const char *value;
    int deleted;
    int64_t revision; /* Goes up with every change of the path */
} anteiku_change;

typedef void (*anteiku_change_callback)(void *user, const anteiku_change *change);

/*
 * Hear what is at a path now and every change at and under it, the empty path hears the whole game.
 * The client keeps a WebSocket open while anything is heard, connects again by itself and catches up on what it missed.
 * Changes come through anteiku_poll like answers, it returns the subscription id or 0.
 */
ANTEIKU_API uint64_t anteiku_subscribe(anteiku_client *client, const char *path, anteiku_change_callback callback, void *user);

/* Stop hearing, a change that came before still waiting in the client isn't delivered */
ANTEIKU_API void anteiku_unsubscribe(anteiku_client *client, uint64_t subscription);

/* What happened to a room, its data is JSON */
typedef enum anteiku_room_event_type
{
    ANTEIKU_ROOM_JOINED = 1,  /* {"info", "players"}: the socket is open and the room heard join */
    ANTEIKU_ROOM_MESSAGE = 2, /* What the code of the room sent with send or broadcast */
    ANTEIKU_ROOM_STATE = 3,   /* {"set", "removed", "full", "time"}: anteiku_room_state has it already */
    ANTEIKU_ROOM_CLOSED = 4,  /* {"reason", "result"}: the room ended */
    ANTEIKU_ROOM_KICKED = 5,  /* The code sent this player out, it can join again */
    ANTEIKU_ROOM_LOST = 6,    /* The connection dropped without the room ending */
    ANTEIKU_ROOM_FAILED = 7   /* Joining didn't work, error says why */
} anteiku_room_event_type;

typedef struct anteiku_room_event
{
    uint64_t room; /* The handle anteiku_join returned */
    int type;      /* An anteiku_room_event_type */
    const char *data;
    const char *error; /* Only with ANTEIKU_ROOM_FAILED */
} anteiku_room_event;

typedef void (*anteiku_room_callback)(void *user, const anteiku_room_event *event);

/*
 * Wait in line for a room of a template. The answer comes when matching opened one, its body is the room, join it then.
 * A NULL or empty region takes the region whose server answers this device the fastest. A wait holds one thread of the client.
 */
ANTEIKU_API uint64_t anteiku_match(anteiku_client *client, const char *template_name, const char *region, anteiku_callback callback, void *user);

/* Stop every wait in line of this client, those calls end with "aborted" */
ANTEIKU_API void anteiku_cancel_match(anteiku_client *client);

/*
 * Join an open room by its id, it returns a handle for the room or 0. Every event of the room goes to the callback through anteiku_poll.
 * binary 1 speaks the binary format of rooms, smaller and with vectors, 0 speaks JSON.
 * A vector is {"$v": [x, y, z]} in every JSON the SDK takes and gives, the code of the room sees a vector.
 */
ANTEIKU_API uint64_t anteiku_join(anteiku_client *client, const char *room_id, int binary, anteiku_room_callback callback, void *user);

/* Send JSON to the code of the room, it hears it in anteiku.on("message"), the answer says when the room took it */
ANTEIKU_API uint64_t anteiku_room_send(anteiku_client *client, uint64_t room, const char *message, anteiku_callback callback, void *user);

/* The same without waiting for anything, for inputs of every frame, 0 when the room is gone */
ANTEIKU_API int anteiku_room_input(anteiku_client *client, uint64_t room, const char *message);

/* Leave the room, its code hears leave and the handle stops working */
ANTEIKU_API void anteiku_room_leave(anteiku_client *client, uint64_t room);

/* The connection the room uses: "websocket", "webtransport", "tcp" or "udp", NULL for a room that is gone */
ANTEIKU_API const char *anteiku_room_protocol(anteiku_client *client, uint64_t room);

/* The clock of the room in seconds since 1970, the same as anteiku.room.time() in its code, 0 for a room that is gone */
ANTEIKU_API double anteiku_room_time(anteiku_client *client, uint64_t room);

/* Seconds a message takes to the room and back, negative before the room measured it */
ANTEIKU_API double anteiku_room_ping(anteiku_client *client, uint64_t room);

/* Everything the code wrote with anteiku.room.state, as one JSON object, written like anteiku_player */
ANTEIKU_API size_t anteiku_room_state(anteiku_client *client, uint64_t room, char *buffer, size_t size);

/* The connection the calls of a module use now: "http", "websocket", "webtransport", "tcp" or "udp" */
ANTEIKU_API const char *anteiku_protocol(anteiku_client *client, const char *module);

/*
 * The signed in player of this device as JSON, without asking the server.
 * It writes at most size bytes with the closing zero and returns the size the whole text needs with its zero, 0 when nobody is signed in.
 */
ANTEIKU_API size_t anteiku_player(anteiku_client *client, char *buffer, size_t size);

#ifdef __cplusplus
}
#endif

#endif
