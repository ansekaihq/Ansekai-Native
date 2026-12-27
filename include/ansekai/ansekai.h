/*
 * The C API of the Ansekai native SDK, Unity, Unreal, Godot and any other engine wrap this one header.
 *
 * Calls never block: each one returns a request id at once and the network work happens on threads of the SDK.
 * Answers wait in the client until the game calls ansekai_poll, the callbacks then run on the thread that polls,
 * which is the main thread of the engine. Every string the SDK gives is UTF-8 and lives until the callback returns.
 */
#ifndef ANSEKAI_H
#define ANSEKAI_H

#include <stddef.h>
#include <stdint.h>

#if defined(ANSEKAI_SHARED)
#if defined(_WIN32)
#if defined(ANSEKAI_BUILDING)
#define ANSEKAI_API __declspec(dllexport)
#else
#define ANSEKAI_API __declspec(dllimport)
#endif
#else
#define ANSEKAI_API __attribute__((visibility("default")))
#endif
#else
#define ANSEKAI_API
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef struct ansekai_client ansekai_client;

/* What a client starts with, fill it after ansekai_options_init so fields added later keep their defaults */
typedef struct ansekai_options
{
    uint32_t size;            /* sizeof(ansekai_options), set by ansekai_options_init */
    const char *url;          /* Address of the Ansekai server, like https://ansekai.dev */
    const char *game_key;     /* From the SDK page of the panel */
    const char *storage_path; /* A file where the session and the home of the game stay, NULL keeps them in memory; in a folder of the user, on Windows it keeps others out */
    int timeout_ms;           /* For one call, 10000 by default */
    int threads;              /* Calls that can wait on the network at once, 3 by default */
    const char *ca_pem;       /* More roots to trust in PEM, for a server with a certificate of its own */
    int insecure_tls;         /* 1 skips the certificate check of localhost, the addresses 127.x and ::1, other hosts are always checked */
    const char *sdk;          /* The plugin of an engine that wraps this SDK, like "godot", the server refuses it while the game has it off; NULL is "native" */
} ansekai_options;

/* How a call ended, error is NULL when it worked */
typedef struct ansekai_result
{
    uint64_t request;     /* The id the call returned */
    int status;           /* The HTTP status, 0 when no answer came */
    const char *error;    /* A code like "not_signed_in", "network_error", "connection_lost" or "timeout", NULL on success */
    int retry_after;      /* Seconds to wait before trying again, set with "rate_limited" */
    const char *body;     /* The answer as JSON, "null" when there is none */
    const char *protocol; /* The connection the module asks for, like "websocket", empty when this one is right */
    size_t body_size;     /* The bytes in body, the bytes of a file read into memory may hold zeros */
} ansekai_result;

/*
 * A call that got no answer has status 0 and one of three codes:
 *   "network_error"    no server ran it, it can go again
 *   "connection_lost"  it left and the connection broke before the answer came, the server may have run it
 *   "timeout"          no answer came within timeout_ms, the server may have run it or never got it
 * The SDK itself sends a call again only after the first one, or when the call changes nothing, like "data.get". After the other two a game reads
 * what is there before it sends a write like "data.increment" again.
 */
typedef void (*ansekai_callback)(void *user, const ansekai_result *result);

/* The version of the SDK, like "1.1.0" */
ANSEKAI_API const char *ansekai_version(void);

/* Fill the options with their defaults */
ANSEKAI_API void ansekai_options_init(ansekai_options *options);

/* Make a client for one game, NULL when the url or the key is missing, a saved session is read at once */
ANSEKAI_API ansekai_client *ansekai_create(const ansekai_options *options);

/*
 * Stop the client, waiting calls are dropped without their callbacks. One already on the network has 3 seconds to end, less when timeout_ms is less;
 * uploads, downloads and waits in line stop at once. A callback may destroy the client it came from: no other one runs then, and the client ends with that ansekai_poll.
 */
ANSEKAI_API void ansekai_destroy(ansekai_client *client);

/* Run the callbacks of the calls that ended, on the thread that calls this, it returns how many ran */
ANSEKAI_API int ansekai_poll(ansekai_client *client);

/*
 * Call any method of a module, like "data.set" with {"key":"level","value":3}.
 * params is a JSON object or NULL, the token of the signed in player goes along by itself.
 * It returns 0 when the call can't start, the callback then never runs.
 */
ANSEKAI_API uint64_t ansekai_call(ansekai_client *client, const char *method, const char *params, ansekai_callback callback, void *user);

/*
 * Create a player and sign them in, the session stays on the device.
 * The newest sign in or sign out counts: the answer of an older one that comes after it signs nobody in and ends with "aborted".
 */
ANSEKAI_API uint64_t ansekai_register(ansekai_client *client, const char *email, const char *password, ansekai_callback callback, void *user);

/*
 * Stop a call by the id it returned, its callback runs with "aborted" through ansekai_poll.
 * One that still waits in line never goes out. One already on the network may have run on the server, its answer is dropped.
 * An upload, a download or a wait in line stops for real.
 */
ANSEKAI_API void ansekai_cancel(ansekai_client *client, uint64_t request);

/* Sign a player in */
ANSEKAI_API uint64_t ansekai_login(ansekai_client *client, const char *email, const char *password, ansekai_callback callback, void *user);

/* Start without an account, the game must have guests on */
ANSEKAI_API uint64_t ansekai_guest(ansekai_client *client, ansekai_callback callback, void *user);

/* Give the guest of this device an email and a password, it keeps its id and everything it saved */
ANSEKAI_API uint64_t ansekai_upgrade(ansekai_client *client, const char *email, const char *password, ansekai_callback callback, void *user);

/* Sign in with the ID token that Google gave the game, the game must have Google on and the client ID in the panel
   A new Google account becomes a player, a player who registered its email gets it */
ANSEKAI_API uint64_t ansekai_google(ansekai_client *client, const char *id_token, ansekai_callback callback, void *user);

/* Give the guest of this device a Google account, it keeps its id and everything it saved */
ANSEKAI_API uint64_t ansekai_upgrade_google(ansekai_client *client, const char *id_token, ansekai_callback callback, void *user);

/*
 * Mail a code to a player who forgot the password, the body is {"ticket"}. It comes for an email nobody has too, so nobody learns who plays.
 * language is one like "tr" or "en-US", the mail is in English or Turkish. NULL is English. The error is "mail_off" while the game has no mail account in the panel.
 */
ANSEKAI_API uint64_t ansekai_forgot_password(ansekai_client *client, const char *email, const char *language, ansekai_callback callback, void *user);

/* Set a new password with the ticket and the code of the mail. Every session of the player ends, sign in with the new password after it
   The error is "wrong_code", and "code_expired" after five of them or once the time in the mail is over, the server waits a little longer */
ANSEKAI_API uint64_t ansekai_reset_password(ansekai_client *client, const char *ticket, const char *code, const char *password, ansekai_callback callback, void *user);

/* Mail a code to the signed in player, the body is {"ticket"} for ansekai_confirm_email */
ANSEKAI_API uint64_t ansekai_verify_email(ansekai_client *client, const char *language, ansekai_callback callback, void *user);

/* Ask to move the account to another email, the password proves who asks. The body is {"ticket", "currentCode"}
   With "currentCode": true the address the account has now got a code of its own, ansekai_confirm_email needs both */
ANSEKAI_API uint64_t ansekai_change_email(ansekai_client *client, const char *email, const char *password, const char *language, ansekai_callback callback, void *user);

/* Finish ansekai_verify_email or ansekai_change_email with the code of the mail, current_code is NULL when nothing asked for it
   The body is {"player"} and the session goes on, after a change every other session of the player ends */
ANSEKAI_API uint64_t ansekai_confirm_email(ansekai_client *client, const char *ticket, const char *code, const char *current_code, ansekai_callback callback, void *user);

/* Sign out, the player is gone from this device even when the server can't be reached */
ANSEKAI_API uint64_t ansekai_logout(ansekai_client *client, ansekai_callback callback, void *user);

/* Ask the server who is signed in, the body is {"player":null} when nobody is */
ANSEKAI_API uint64_t ansekai_me(ansekai_client *client, ansekai_callback callback, void *user);

/*
 * Get the texts in a language and the remote config that the panel published, NULL or "" is the default language of the game.
 * The body is {"version", "language", "texts": {key: text}, "config": {key: value}}: the same language, then its base like tr for tr-TR,
 * then the default one, and a text missing in a language holds the one of the default language.
 * The device keeps the last version: when nothing changed or the server can't be reached the kept one comes back without an error.
 * The error is "no_content" while the game published nothing, it then shows its own texts. No player has to be signed in.
 */
ANSEKAI_API uint64_t ansekai_content(ansekai_client *client, const char *language, ansekai_callback callback, void *user);

/* Why the signed in player changed */
typedef enum ansekai_session_reason
{
    ANSEKAI_SIGNED_IN = 1,     /* register, login or guest gave a session */
    ANSEKAI_SIGNED_OUT = 2,    /* the game logged out, on the device at once */
    ANSEKAI_SESSION_ENDED = 3, /* the server ended it, error says why: "not_signed_in" or "token_expired" */
    ANSEKAI_UPGRADED = 4       /* the guest got an email or Google, or the player proved or changed the email, and stays the same player */
} ansekai_session_reason;

typedef struct ansekai_session_change
{
    int reason;         /* One of ansekai_session_reason */
    const char *player; /* JSON of the signed in player, NULL when nobody is */
    const char *error;  /* For ANSEKAI_SESSION_ENDED, NULL otherwise */
} ansekai_session_change;

typedef void (*ansekai_session_callback)(void *user, const ansekai_session_change *change);

/*
 * Hear every change of the signed in player through ansekai_poll, so a game shows its login screen when the server ends a session.
 * One listener at a time, a new one replaces it and NULL stops it.
 */
ANSEKAI_API void ansekai_on_session(ansekai_client *client, ansekai_session_callback callback, void *user);

/* A value of the Realtime Database that changed, value is JSON and "null" when the path was deleted */
typedef struct ansekai_change
{
    uint64_t subscription; /* The id ansekai_subscribe returned */
    const char *path;      /* Like "rooms/1" */
    const char *value;
    int deleted;
    int64_t revision; /* Goes up with every change of the path */
} ansekai_change;

typedef void (*ansekai_change_callback)(void *user, const ansekai_change *change);

/*
 * Hear what is at a path now and every change at and under it, the empty path hears the whole game.
 * The client keeps a WebSocket open while anything is heard, connects again by itself and catches up on what it missed.
 * Changes come through ansekai_poll like answers, it returns the subscription id or 0.
 */
ANSEKAI_API uint64_t ansekai_subscribe(ansekai_client *client, const char *path, ansekai_change_callback callback, void *user);

/* Stop hearing, a change that came before still waiting in the client isn't delivered */
ANSEKAI_API void ansekai_unsubscribe(ansekai_client *client, uint64_t subscription);

/* What happened to a room, its data is JSON */
typedef enum ansekai_room_event_type
{
    ANSEKAI_ROOM_JOINED = 1,  /* {"info", "players"}: the socket is open and the room heard join */
    ANSEKAI_ROOM_MESSAGE = 2, /* What the code of the room sent with send or broadcast */
    ANSEKAI_ROOM_STATE = 3,   /* {"set", "removed", "full", "time"}: ansekai_room_state has it already */
    ANSEKAI_ROOM_CLOSED = 4,  /* {"reason", "result"}: the room ended */
    ANSEKAI_ROOM_KICKED = 5,  /* The code sent this player out, it can join again */
    ANSEKAI_ROOM_LOST = 6,    /* The connection dropped without the room ending */
    ANSEKAI_ROOM_FAILED = 7,  /* Joining didn't work, error says why: "invalid_url" is a room at an address over plain HTTP for a game given over HTTPS */
    ANSEKAI_ROOM_SYNC_SPAWNED = 8,   /* {"object", "owner", "prefab", "data", "authority", "position", "rotation"}: an object of another player, draw it with
                                        ansekai_sync_sample. An object of the world has "authority": "server" and its "key", the id its editor gave it */
    ANSEKAI_ROOM_SYNC_DESPAWNED = 9, /* {"object"}: it is gone, also when its player left */
    ANSEKAI_ROOM_SYNC_CORRECTED = 10, /* {"object", "position", "rotation", "velocity"}: the room took a move of one of yours back, put it there */
    ANSEKAI_ROOM_SYNC_AUTHORITY = 11  /* {"object", "owner", "epoch", "position", "rotation", "velocity"}: who holds an object of the world now.
                                         Owner is this player: move it with ansekai_sync_move from there with your own physics until the next one.
                                         Anyone else or null for the server: draw it with ansekai_sync_sample again */
} ansekai_room_event_type;

typedef struct ansekai_room_event
{
    uint64_t room; /* The handle ansekai_join returned */
    int type;      /* An ansekai_room_event_type */
    const char *data;
    const char *error; /* Only with ANSEKAI_ROOM_FAILED */
} ansekai_room_event;

typedef void (*ansekai_room_callback)(void *user, const ansekai_room_event *event);

/*
 * Wait in line for a room of a template. The answer comes when matching opened one, its body is the room, join it then.
 * A NULL or empty region takes the region whose server answers this device the fastest. A wait holds one thread of the client.
 */
ANSEKAI_API uint64_t ansekai_match(ansekai_client *client, const char *template_name, const char *region, ansekai_callback callback, void *user);

/*
 * Hear when code of the game sends this player to a room, like a plugin that calls ansekai.rooms.create with the player in it.
 * The client asks every 2 seconds while a listener is set, room is the JSON of the room, join it with its "id". NULL stops it.
 */
typedef void (*ansekai_assigned_callback)(void *user, const char *room);

ANSEKAI_API void ansekai_on_assigned(ansekai_client *client, ansekai_assigned_callback callback, void *user);

/* Stop every wait in line of this client, those calls end with "aborted" */
ANSEKAI_API void ansekai_cancel_match(ansekai_client *client);

/*
 * Join an open room by its id, it returns a handle for the room or 0. Every event of the room goes to the callback through ansekai_poll.
 * binary 1 speaks the binary format of rooms, smaller and with vectors, 0 speaks JSON.
 * A vector is {"$v": [x, y, z]} in every JSON the SDK takes and gives, the code of the room sees a vector.
 */
ANSEKAI_API uint64_t ansekai_join(ansekai_client *client, const char *room_id, int binary, ansekai_room_callback callback, void *user);

/* Send JSON to the code of the room, it hears it in ansekai.on("message"), the answer says when the room took it */
ANSEKAI_API uint64_t ansekai_room_send(ansekai_client *client, uint64_t room, const char *message, ansekai_callback callback, void *user);

/* The same without waiting for anything, for inputs of every frame: a network that takes nothing keeps the newest 32 and drops the older ones, 0 when the room is gone */
ANSEKAI_API int ansekai_room_input(ansekai_client *client, uint64_t room, const char *message);

/* Leave the room, its code hears leave, the handle stops working and no event of it comes anymore */
ANSEKAI_API void ansekai_room_leave(ansekai_client *client, uint64_t room);

/* The connection the room uses: "websocket", "webtransport", "tcp" or "udp", NULL for a room that is gone */
ANSEKAI_API const char *ansekai_room_protocol(ansekai_client *client, uint64_t room);

/* The clock of the room in seconds since 1970, the same as ansekai.room.time() in its code, 0 for a room that is gone */
ANSEKAI_API double ansekai_room_time(ansekai_client *client, uint64_t room);

/* Seconds a message takes to the room and back, negative before the room measured it */
ANSEKAI_API double ansekai_room_ping(ansekai_client *client, uint64_t room);

/*
 * The moment others are drawn at: the clock of the room a little in the past, delay seconds, 0.1 when it is 0 or less.
 * Draw others at this time from a timeline and send it with a shot, the room checks the shot against the same moment.
 */
ANSEKAI_API double ansekai_room_render_time(ansekai_client *client, uint64_t room, double delay);

/*
 * Synced objects, in the binary format of rooms only. An object this player moves goes to every other client of the room, in a room
 * with a world the server checks each move against it: through a wall, inside one, too fast or a jump comes back as ANSEKAI_ROOM_SYNC_CORRECTED.
 * What it checks with, the shape, the speed, the step and the skin of each prefab, is set in the panel for the template of the room.
 */
typedef enum ansekai_shape_kind
{
    ANSEKAI_SHAPE_CAPSULE = 0, /* Upright, radius and the height of its straight part */
    ANSEKAI_SHAPE_SPHERE = 1,  /* radius */
    ANSEKAI_SHAPE_BOX = 2      /* size */
} ansekai_shape_kind;

/*
 * What an object is, fill it after ansekai_sync_options_init so fields added later keep their defaults.
 * From shape to skin it only counts on servers up to Ansekai 1.18: newer ones take what the template of the room says for the prefab.
 */
typedef struct ansekai_sync_options
{
    uint32_t size;       /* sizeof(ansekai_sync_options), set by ansekai_sync_options_init */
    const char *prefab;  /* What other clients make for it, like the name of a prefab, NULL for none; the template of the room names it the same */
    const char *data;    /* JSON up to 1 KB other clients get with it, NULL for none */
    int shape;           /* An ansekai_shape_kind, the shape the server checks moves with: a capsule by default */
    float radius;        /* 0.4 */
    float height;        /* The straight part of a capsule, 1 */
    float box[3];        /* The size of a box, 1 x 1 x 1 */
    float center[3];     /* Of the shape, from the place of the object, 0 0 0 */
    float max_speed;     /* Meters a second at most, 0 checks no speed */
    float step;          /* Stairs as high as this are no wall, 0.3 */
    float skin;          /* Touching a wall this close is no hit, 0.08 */
    float position[3];   /* Where it starts */
    float rotation[4];   /* x, y, z, w */
} ansekai_sync_options;

ANSEKAI_API void ansekai_sync_options_init(ansekai_sync_options *options);

/* Make an object this player moves, the body of the answer is {"object": number} */
ANSEKAI_API uint64_t ansekai_sync_spawn(ansekai_client *client, uint64_t room, const ansekai_sync_options *options, ansekai_callback callback, void *user);

/* Take one of its objects away, the others hear ANSEKAI_ROOM_SYNC_DESPAWNED */
ANSEKAI_API uint64_t ansekai_sync_despawn(ansekai_client *client, uint64_t room, uint32_t object, ansekai_callback callback, void *user);

/*
 * Where one of its objects is now, every frame, without waiting for anything: rotation is x, y, z, w, velocity may be NULL.
 * 0 for an object that isn't its own or a room that is gone.
 */
ANSEKAI_API int ansekai_sync_move(ansekai_client *client, uint64_t room, uint32_t object, const float position[3], const float rotation[4], const float velocity[3]);

/*
 * Where an object of another player was at a time of the room, blended between the snapshots around it: sample it at
 * ansekai_room_render_time and it moves smoothly. 0 before its first snapshot; velocity may be NULL.
 */
ANSEKAI_API int ansekai_sync_sample(ansekai_client *client, uint64_t room, uint32_t object, double time, float position[3], float rotation[4], float velocity[3]);

/* Everything the code wrote with ansekai.room.state, as one JSON object, written like ansekai_player */
ANSEKAI_API size_t ansekai_room_state(ansekai_client *client, uint64_t room, char *buffer, size_t size);

/*
 * Snapshots of numbers by the time of a room, like x, y, z and the turn of another player from the state of the room.
 * Push them with the time of each state change, sample them at ansekai_room_render_time and the player moves smoothly.
 * A timeline belongs to the thread that uses it, it needs no client.
 */
typedef struct ansekai_timeline ansekai_timeline;

/* Count numbers in every snapshot, kept_seconds of them stay behind the newest, 1 when it is 0 or less */
ANSEKAI_API ansekai_timeline *ansekai_timeline_create(size_t count, double kept_seconds);

ANSEKAI_API void ansekai_timeline_destroy(ansekai_timeline *timeline);

/* Add a snapshot of count numbers, one older than the newest goes in its place, one with a time or a number that isn't finite is left out */
ANSEKAI_API void ansekai_timeline_push(ansekai_timeline *timeline, double time, const double *values);

/*
 * Write the count numbers at a time to out, blended between the two snapshots around it, 0 while there is none or when the time is no number.
 * Bit i of angles marks number i as an angle in radians, it turns the short way around.
 */
ANSEKAI_API int ansekai_timeline_sample(const ansekai_timeline *timeline, double time, uint32_t angles, double *out);

ANSEKAI_API void ansekai_timeline_clear(ansekai_timeline *timeline);

/*
 * Files of storage. The bytes follow the storage module: a WebSocket of their own or a stream of WebTransport, HTTPS otherwise.
 * Every other call of storage like "storage.list", "storage.info", "storage.update", "storage.delete" and "storage.url" goes through ansekai_call.
 *
 * options is a JSON object or NULL: {"name":"save.bin","access":"private","folder":"saves","contentType":"application/octet-stream"}.
 * With "id" the bytes replace the ones of that file and its id stays. The body of the answer is {"file":{...}} with the id to keep.
 */

/* Save bytes as a new file of the signed in player, the bytes are copied before it returns */
ANSEKAI_API uint64_t ansekai_upload(ansekai_client *client, const void *data, size_t size, const char *options, ansekai_callback callback, void *user);

/* Save a file of the disk, it is read a piece at a time and never held whole, the name is the one of the file unless options say another */
ANSEKAI_API uint64_t ansekai_upload_file(ansekai_client *client, const char *path, const char *options, ansekai_callback callback, void *user);

/* Read the bytes of a file into memory, body and body_size hold them; offset and length read a part, a length of 0 reads to the end */
ANSEKAI_API uint64_t ansekai_download(ansekai_client *client, const char *file_id, uint64_t offset, uint64_t length, ansekai_callback callback, void *user);

/*
 * Write the bytes of a file to a path a piece at a time, the body is {"path":"...","size":n}.
 * They go to path.part first, the path appears only when every byte is there.
 * A download the network broke or the game stopped keeps path.part and path.part.etag: the next download of the same file
 * to the same path goes on where it stopped, a file that changed meanwhile starts again. Other failures leave nothing.
 */
ANSEKAI_API uint64_t ansekai_download_file(ansekai_client *client, const char *file_id, const char *path, ansekai_callback callback, void *user);

/* How far an upload or a download went in bytes, 1 while it runs and 0 when it ended or never was; total is 0 while it isn't known */
ANSEKAI_API int ansekai_transfer_progress(ansekai_client *client, uint64_t request, uint64_t *done, uint64_t *total);

/* Stop an upload or a download, its callback runs with "aborted", the same as ansekai_cancel */
ANSEKAI_API void ansekai_cancel_transfer(ansekai_client *client, uint64_t request);

/* The connection the calls of a module use now: "http", "websocket", "webtransport", "tcp" or "udp" */
ANSEKAI_API const char *ansekai_protocol(ansekai_client *client, const char *module);

/*
 * The signed in player of this device as JSON, without asking the server.
 * It writes at most size bytes with the closing zero and returns the size the whole text needs with its zero, 0 when nobody is signed in.
 */
ANSEKAI_API size_t ansekai_player(ansekai_client *client, char *buffer, size_t size);

#ifdef __cplusplus
}
#endif

#endif
