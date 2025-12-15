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

/* The connection the calls of a module use now: "http" or "websocket" */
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
