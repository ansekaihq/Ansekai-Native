# Ansekai native SDK

The C++ core of the engine SDKs. It speaks [the client protocol](PROTOCOL.md) and shows one C header, `include/ansekai/ansekai.h`, so any engine can wrap it: Unity through P/Invoke, Unreal as a plugin, Godot as a GDExtension, or a game with its own engine directly.

It runs on Windows, macOS, Linux, Android and iOS. TLS comes from Mbed TLS built into the library, with the Mozilla roots inside, so a game checks certificates the same way on every platform and needs nothing installed.

## Use

```c
#include <ansekai/ansekai.h>

static void signed_in(void *user, const ansekai_result *result)
{
    if (result->error) {
        printf("login failed: %s\n", result->error); /* like "invalid_credentials" or "network_error" */
        return;
    }

    printf("signed in: %s\n", result->body);
}

ansekai_options options;
ansekai_options_init(&options);
options.url = "https://ansekai.dev";
options.game_key = "key from the SDK page of the panel";
options.storage_path = "<a folder of the game>/ansekai.json";

ansekai_client *client = ansekai_create(&options);

ansekai_login(client, "player@example.com", "a good password", signed_in, NULL);
ansekai_call(client, "data.set", "{\"key\":\"level\",\"value\":3}", NULL, NULL);

/* Every frame, on the main thread */
ansekai_poll(client);

/* When the game closes */
ansekai_destroy(client);
```

Calls never block. Each one returns a request id and the network work happens on threads of the SDK, `threads` of them, 3 by default. The callbacks run inside `ansekai_poll`, on the thread that calls it, so an engine calls it once a frame on its main thread and touches its scene from the callbacks safely. The strings of a result live until the callback returns, copy what you keep. No function waits for the network, also not `ansekai_room_input` and `ansekai_sync_move`: while it takes nothing the newest 32 inputs of a room wait and the older ones are dropped.

### When no answer came

A call without an answer has `status` 0, and `error` says whether the server may have run it:

| `error` | What happened | What a game does |
| --- | --- | --- |
| `network_error` | It never reached a server whole | Send it again when the network is back |
| `connection_lost` | It left and the connection broke before the answer | It may have run: read first, then decide |
| `timeout` | No answer came within `timeout_ms` | The same |

The SDK sends a call again by itself only when that can't run it twice: after `network_error` on a connection that broke, and for calls that change nothing, like `data.get`. `data.increment`, a plugin call or an upload never goes twice. A write with a `version` is safe to repeat, the server refuses the second one.

`ansekai_call` reaches every method of the protocol with its JSON parameters. Auth has its own functions too because the session belongs to the core: it is saved in `storage_path` and read back on the next run, the token goes with every call, and a session the server ended is gone from the device. Without `storage_path` the session lives in memory until the client is destroyed.

Google sign in takes the ID token the game got from the Google SDK of its platform: `ansekai_google(client, id_token, done, NULL)`. The game must have Google on and the client ID of that platform in the panel. `ansekai_upgrade_google` gives a guest the Google account instead of an email and a password.

### A forgotten password and the email

These calls send a code by mail. The game connects its own mail account on the Mail page of the panel, without one that can send they end with `mail_off`.

| Call | Does |
| --- | --- |
| `ansekai_forgot_password(client, email, language, done, user)` | Mails a code to a player who forgot the password, the body is `{"ticket"}`. The answer is the same for an email nobody has |
| `ansekai_reset_password(client, ticket, code, password, done, user)` | Sets a new password with the ticket and the code. Every session of the player ends, sign in with the new password after it |
| `ansekai_verify_email(client, language, done, user)` | Mails a code to the signed in player, the body is `{"ticket"}` |
| `ansekai_change_email(client, email, password, language, done, user)` | Asks to move the account to another email, the body is `{"ticket", "currentCode"}`. With `currentCode` the old address got a code too, both are needed |
| `ansekai_confirm_email(client, ticket, code, current_code, done, user)` | Finishes either of the two, the body is `{"player"}` with `verified` true. `current_code` is NULL when nothing asked for it. After a change of the email every other session of the player ends |

`language` is one like `"tr"` or `"en-US"`, the mail is in English or Turkish. NULL is English. A wrong code is `wrong_code`. After five of them, or when the ticket is too old, it is `code_expired`. The mail says that its code works for 30 minutes. The SDK doesn't save tickets, keep the one you got until the player typed the code.

`ansekai_me` asks the server who is signed in and keeps that player on the device, so an email that was proven on another device shows in `ansekai_player` too.

### When the player changes

```c
static void session_changed(void *user, const ansekai_session_change *change)
{
    if (change->reason == ANSEKAI_SESSION_ENDED) {
        /* change->error is "not_signed_in" or "token_expired", show the login screen */
    }
}

ansekai_on_session(client, session_changed, NULL);
```

The game hears a sign in, a logout, an upgrade of a guest, an email that was proven or changed and a session the server ended, through `ansekai_poll` like everything else. `change->player` is the player after the change, NULL when nobody is signed in.

### Hearing changes

```c
static void changed(void *user, const ansekai_change *change)
{
    printf("%s is now %s\n", change->path, change->deleted ? "gone" : change->value);
}

uint64_t rooms = ansekai_subscribe(client, "rooms", changed, NULL);
/* ... */
ansekai_unsubscribe(client, rooms);
```

What is at the path comes first, then every change at and under it. The client keeps a WebSocket open while anything is heard, opens it again after a drop, finds what it missed with a ping every 20 seconds and drops a change it already saw. Changes come through `ansekai_poll` like answers.

A module whose settings ask for a WebSocket moves there by itself: its first call goes over HTTP, the server names the socket and the next calls take it.

### Rooms

```c
static void in_room(void *user, const ansekai_room_event *event)
{
    if (event->type == ANSEKAI_ROOM_STATE) {
        /* event->data is what changed, ansekai_room_state gives everything */
    }
}

static void matched(void *user, const ansekai_result *result)
{
    /* result->body is the room, its "id" goes to ansekai_join */
    *(uint64_t *)user = ansekai_join(client, "<id of the room>", 1, in_room, NULL);
}

ansekai_match(client, "duel", NULL, matched, &room);

/* Every frame */
ansekai_room_input(client, room, "{\"move\":{\"$v\":[0,0,1]},\"at\":12.5}");
double now = ansekai_room_time(client, room);
```

`ansekai_match` waits in line until matching opens a room, a NULL region takes the closest one, `ansekai_cancel_match` stops waiting. A match holds one of the threads of the client while it waits. `ansekai_join` returns a handle at once, the room says `ANSEKAI_ROOM_JOINED` or `ANSEKAI_ROOM_FAILED` through `ansekai_poll`, then its messages, state changes and how it ended.

The binary format is smaller and carries vectors, the JSON one is easier to read. A vector is `{"$v": [x, y, z]}` in every JSON the SDK takes and gives. `ansekai_room_time` is the clock of the room, the same as `ansekai.room.time()` in its code, learned from its pings: draw others a little behind it and send that moment with a shot, the room rewinds to it. `ansekai_room_ping` is the round trip in seconds.

A room whose template asks for TCP, UDP or WebTransport is joined over it when the server is `https`, a network that blocks it falls back to the WebSocket every room has. WebTransport carries only the binary format, a room joined in JSON takes the WebSocket. `ansekai_room_protocol` says which one a room uses.

`ansekai_destroy` drops calls that are still waiting and stops uploads, downloads and waits in line at once. A call already on the network has 3 seconds to finish, or `timeout_ms` when that is less. A callback may destroy the client it came from, no other callback runs after it.

### Drawing others smoothly

```c
ansekai_timeline *enemy = ansekai_timeline_create(4, 1.0); /* x, y, z and the turn */

/* In ANSEKAI_ROOM_STATE, with the "time" of the change */
double at[4] = {x, y, z, yaw};
ansekai_timeline_push(enemy, time, at);

/* Every frame */
double now[4];
double moment = ansekai_room_render_time(client, room, 0);

if (ansekai_timeline_sample(enemy, moment, 1u << 3, now)) {
    /* draw the enemy at now[0], now[1], now[2] turned by now[3], the bit says the fourth number is an angle */
}

/* A shot goes with the same moment, the room checks it against what the player saw */
```

`ansekai_room_render_time` is the clock of the room a tenth of a second back, or the delay it gets. A timeline keeps a second of snapshots of numbers and blends the two around a moment, an angle turns the short way around. It belongs to the thread that uses it.

### Sent to a room

```c
static void assigned(void *user, const char *room)
{
    /* room is the JSON of the room code sent this player to, join it with its "id" */
}

ansekai_on_assigned(client, assigned, NULL);
```

Code of the game can put a player in a room, like a plugin that calls `ansekai.rooms.create` with the player in it or matching that found a room. The client asks every 2 seconds through `ansekai_poll` while a listener is set.

### Synced objects

An object this player moves goes to every other client of the room, no code of the room needed. In a room whose template has a world the server checks each move against it, and takes back one through a wall, inside one, too fast or a jump. What it checks with is set in the panel: the template of the room has the shape, the speed, the step and the skin of each prefab. The ones in the options only count on servers up to Ansekai 1.18.

```c
ansekai_sync_options hero;
ansekai_sync_options_init(&hero);
hero.prefab = "Hero";              /* What the other clients make for it */
hero.center[1] = 0.9f;             /* Up to Ansekai 1.18: a capsule of 1.8 m from the feet up */
hero.max_speed = 6;                /* Up to Ansekai 1.18: meters a second, 0 checks no speed */

ansekai_sync_spawn(client, room, &hero, spawned, NULL);   /* The body is {"object": 7} */

/* Every frame, where it is now */
ansekai_sync_move(client, room, object, position, rotation, velocity);

/* Others: ANSEKAI_ROOM_SYNC_SPAWNED tells of one, then draw it at the render time */
ansekai_sync_sample(client, room, other, ansekai_room_render_time(client, room, 0), position, rotation, NULL);
```

`ANSEKAI_ROOM_SYNC_CORRECTED` says the room took a move of one of yours back: put the object where the event says, the SDK sends the next moves from there. `ANSEKAI_ROOM_SYNC_DESPAWNED` says one of another player is gone, also when that player left. Synced objects need the binary format of `ansekai_join`.

### Stopping a call

Every call returns an id, `ansekai_cancel` stops it and its callback runs with `aborted`. A call that still waits in line never goes out. One already on the network may have run on the server, only its answer is dropped. An upload, a download and a wait in line stop for real.

### Texts and remote config

```c
static void loaded(void *user, const ansekai_result *result)
{
    /* {"version":3,"language":"tr","texts":{"menu.play":"Oyna"},"config":{"shop.gems":120}} */
    if (!result->error)
        read_content(result->body);
}

ansekai_content(client, "tr-TR", loaded, NULL);
```

`ansekai_content` gets what the Content page of the panel published: the same language, then its base like `tr` for `tr-TR`, then the default one of the game, and a text missing in a language holds the default one. The device keeps the last version in the session file, a start with nothing new is one small request and a start without a connection gets the kept version without an error. The error is `no_content` while the game published nothing. No player has to be signed in.

### Files

```c
static void uploaded(void *user, const ansekai_result *result)
{
    /* result->body is {"file":{"id":...}}, keep the id to reach the file again */
}

uint64_t upload = ansekai_upload_file(client, "saves/slot1.bin", "{\"folder\":\"saves\"}", uploaded, NULL);

/* Every frame while it runs */
uint64_t done, total;
if (ansekai_transfer_progress(client, upload, &done, &total)) {
    /* draw done of total */
}

ansekai_download_file(client, "<id of the file>", "saves/slot1.bin", downloaded, NULL);
ansekai_download(client, "<id of the file>", 0, 0, in_memory, NULL); /* result->body and result->body_size hold the bytes */
```

`ansekai_upload_file` and `ansekai_download_file` move a file a piece at a time, a file of any size never sits whole in memory. A download goes to `path.part` and takes its name only when every byte came. One the network broke or the game stopped keeps `path.part` with the etag of the file in `path.part.etag`, and the next download of that file to that path goes on where it stopped, a file that changed meanwhile starts again. `ansekai_upload` saves bytes of memory, `ansekai_download` reads a file or a part of it into memory with an offset and a length. Options of an upload are JSON: `name`, `access` (private, players or public), `folder` and `contentType`, or `id` to put new bytes under a file that keeps its id. `ansekai_cancel` stops one, it ends with `aborted`.

The bytes follow the connection of the storage module. On a WebSocket every file takes a WebSocket of its own, on WebTransport a stream of its own in the session, each with the flow control of TCP or QUIC, so a big file never holds the calls up. On HTTP the bytes go over HTTPS, and so does the first file before a call of storage named the road, its answer moves the next ones. The Files tab of the panel can send them on another road than the calls, WebTransport then takes a session of its own for files. Storage takes no TCP or UDP. A road that breaks hands the file to HTTPS from its first byte. HTTP stays open for the bytes under Only this connection: a download picks up in the middle, a CDN can keep it and a signed link works without headers. Every other call of storage, `storage.list`, `storage.info`, `storage.update`, `storage.delete` and `storage.url`, goes through `ansekai_call` on the connection of the module.

### Where the session file goes

| Platform | Folder |
| --- | --- |
| Unity | `Application.persistentDataPath` |
| Unreal | `FPaths::ProjectSavedDir()` |
| Godot | `OS.get_user_data_dir()` |
| Android | `Context.getFilesDir()` |
| iOS and macOS | Application Support of the app |
| Windows | `%LOCALAPPDATA%\<game>` |
| Linux | `$XDG_DATA_HOME/<game>` |

The file holds the token of the player. It is always written as a new file only its user reads that takes the place of the old one. Windows has no such mode, a folder of the user keeps others out there, one for the whole machine like `%PROGRAMDATA%` doesn't.

### A server on your machine

A server with a certificate it made itself is trusted with `ca_pem`, the certificate in PEM. `insecure_tls = 1` skips the check of a server on this machine, `localhost`, an address in 127.x or `::1`, any other host is still checked. Never ship a game with it.

## Build

CMake 3.24 or newer and a C++20 compiler. Mbed TLS 3.6, mlkem-native 2.0, ngtcp2, nghttp3, picotls and nlohmann/json come by themselves. The three levels of ML-KEM are built in one file under the prefix `ansekai_mlkem` and never leave the library, their randomness comes from Mbed TLS.

WebTransport is QUIC from ngtcp2 and HTTP/3 from nghttp3, both plain C that never touch a socket, the SDK hands them its UDP packets. The TLS 1.3 of QUIC is picotls with its Mbed TLS backend, so there is one crypto library inside and no OpenSSL. The QUIC glue of ngtcp2 for picotls names its OpenSSL backend, CMake writes a copy with the names of the Mbed TLS one. The certificate is checked by Mbed TLS against the same roots as HTTPS.

HTTPS and WebSockets speak TLS 1.3 through the same picotls. A server gives tickets after the handshake, the client keeps them in memory by host and port and the next connection comes back with one: no certificate to send and check, and with the key exchange still required, so the key stays new and quantum safe. A ticket is used once. WebTransport keeps its own tickets the same way, a session after a drop needs no certificate and its answer fits the first flight QUIC allows. It sends no early data, a call sent again by someone on the path must not run twice. Every connection, these and the QUIC of WebTransport, offers X25519MLKEM768 first: ML-KEM-768 from mlkem-native and X25519 from Mbed TLS joined as draft-ietf-tls-ecdhe-mlkem says, so a key recorded today stays closed to a quantum computer later and still rests on X25519 if ML-KEM is ever broken. A server without it asks again for X25519 and the connection is classic, a server that only speaks TLS 1.2 is reached again with Mbed TLS. One that agreed on the hybrid once is kept with the session, by host and port, and is never taken without it again. `src/pico.cpp` holds the group and the check of the certificate, `ansekai_tls_group` prints the group a server agreed on and the end to end tests run it against servers of OpenSSL that take only some groups.

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

That gives a shared library: `libansekai.so`, `libansekai.dylib` or `ansekai.dll`. Only the `ansekai_*` functions leave it, the Mbed TLS inside never meets the one of an engine like Godot. `-DANSEKAI_SHARED=OFF` builds a static library.

| Platform | Configure |
| --- | --- |
| Windows | `cmake -S . -B build -G "Visual Studio 17 2022" -A x64` |
| macOS | `cmake -S . -B build -G Ninja -DCMAKE_OSX_ARCHITECTURES="arm64;x86_64"` |
| Android | `cmake -S . -B build -G Ninja -DCMAKE_TOOLCHAIN_FILE=$ANDROID_NDK/build/cmake/android.toolchain.cmake -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=24` |
| iOS | `cmake -S . -B build -G Xcode -DCMAKE_SYSTEM_NAME=iOS -DANSEKAI_SHARED=OFF -DANSEKAI_EXAMPLES=OFF` |

`examples/` holds the programs the end to end tests of the backend run when they are built: `ansekai_smoke` for a whole session over HTTP and TLS, `ansekai_links` for modules over TCP and UDP with every cipher and over WebTransport, `ansekai_rooms` for rooms in both formats and on every connection, `ansekai_live` for a subscription that comes back after the server cut its socket, `ansekai_files` for uploads and downloads, and `ansekai_siv` for AES-GCM-SIV against vectors of another implementation. `ansekai_timeline`, `ansekai_storage` and `ansekai_test_wire`, `_http`, `_roads` and `_client` need no server: the last four bring a small one of their own and check what the library does with sizes that lie, addresses it must not go to and messages of the wrong shape.

Mbed TLS has no AES-GCM-SIV, `src/siv.cpp` builds it from AES of Mbed TLS as RFC 8452 says, with POLYVAL through the GHASH field like its appendix A. Its multiplication takes the same time for every bit.

## What it does now

| Part | State |
| --- | --- |
| HTTP and HTTPS calls of every module | Done |
| Session on the device, home of the game asked for at every start, moves with 421 | Done |
| WebSocket: modules that ask for it move there, realtime changes, reconnects and catching up | Done |
| Rooms over the WebSocket: matching, both formats, state, messages, inputs, server time | Done |
| TCP and UDP Self for modules and rooms, with every cipher of the server: ChaCha20-Poly1305, AES-128/256-GCM, ARIA-256-GCM and AES-128/256-GCM-SIV | Done |
| ML-KEM 512, 768 and 1024 key exchange on top of TLS | Done |
| WebTransport for modules and rooms, over HTTP/3 and QUIC | Done |
| X25519MLKEM768 first on every TLS: HTTPS, WebSockets and QUIC | Done |
| Uploads and downloads of files, streamed from and to the disk, with progress, cancel and downloads that go on where they broke | Done |
| Render time and timelines to draw others smoothly, rooms code sends a player to, stopping any call | Done |
| TLS 1.3 tickets for HTTPS, WebSockets and WebTransport: a second connection to a server skips its certificate, the hybrid key exchange still runs | Done |

A module whose TCP or UDP can't be reached takes what its settings name for browsers, WebTransport then the WebSocket by default, and a module that only takes TCP or UDP still lets those in. It tries TCP or UDP again a minute later, not on every call. A module that asks for WebTransport takes the WebSocket where UDP is blocked. `result->protocol` names the connection a module wants and `ansekai_protocol` the one in use.

Finding the address of the server counts against `timeout_ms` too: a name that a bad network never answers fails with `timeout` instead of holding a thread of the client.

## Documentation

- [Guide](guide/README.md), Turkish [guide/README.tr.md](guide/README.tr.md): every module, file and function in plain words, next to the `ARCHITECTURE.md` files
- [CONTRIBUTING.md](CONTRIBUTING.md), Turkish [CONTRIBUTING.tr.md](CONTRIBUTING.tr.md): how to change the code and send it
- [Threat model of Ansekai](https://github.com/ansekaihq/Ansekai/blob/main/THREAT_MODEL.md): what is trusted, what is attacked and what stops it
