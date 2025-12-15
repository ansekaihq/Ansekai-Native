# Anteiku native SDK

The C++ core of the engine SDKs. It speaks [the client protocol](../PROTOCOL.md) and shows one C header, `include/anteiku/anteiku.h`, so any engine can wrap it: Unity through P/Invoke, Unreal as a plugin, Godot as a GDExtension, or a game with its own engine directly.

It runs on Windows, macOS, Linux, Android and iOS. TLS comes from Mbed TLS built into the library, with the Mozilla roots inside, so a game checks certificates the same way on every platform and needs nothing installed.

## Use

```c
#include <anteiku/anteiku.h>

static void signed_in(void *user, const anteiku_result *result)
{
    if (result->error) {
        printf("login failed: %s\n", result->error); /* like "invalid_credentials" or "network_error" */
        return;
    }

    printf("signed in: %s\n", result->body);
}

anteiku_options options;
anteiku_options_init(&options);
options.url = "https://play.example.com";
options.game_key = "key from the SDK page of the panel";
options.storage_path = "<a folder of the game>/anteiku.json";

anteiku_client *client = anteiku_create(&options);

anteiku_login(client, "player@example.com", "a good password", signed_in, NULL);
anteiku_call(client, "data.set", "{\"key\":\"level\",\"value\":3}", NULL, NULL);

/* Every frame, on the main thread */
anteiku_poll(client);

/* When the game closes */
anteiku_destroy(client);
```

Calls never block. Each one returns a request id and the network work happens on threads of the SDK, `threads` of them, 3 by default. The callbacks run inside `anteiku_poll`, on the thread that calls it, so an engine calls it once a frame on its main thread and touches its scene from the callbacks safely. The strings of a result live until the callback returns, copy what you keep.

`anteiku_call` reaches every method of the protocol with its JSON parameters. Auth has its own functions too because the session belongs to the core: it is saved in `storage_path` and read back on the next run, the token goes with every call, and a session the server ended is gone from the device. Without `storage_path` the session lives in memory until the client is destroyed.

### Hearing changes

```c
static void changed(void *user, const anteiku_change *change)
{
    printf("%s is now %s\n", change->path, change->deleted ? "gone" : change->value);
}

uint64_t rooms = anteiku_subscribe(client, "rooms", changed, NULL);
/* ... */
anteiku_unsubscribe(client, rooms);
```

What is at the path comes first, then every change at and under it. The client keeps a WebSocket open while anything is heard, opens it again after a drop, finds what it missed with a ping every 20 seconds and drops a change it already saw. Changes come through `anteiku_poll` like answers.

A module whose settings ask for a WebSocket moves there by itself: its first call goes over HTTP, the server names the socket and the next calls take it.

`anteiku_destroy` drops calls that are still waiting. A call already on the network finishes first, it waits at most `timeout_ms`.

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

### A server on your machine

A server with a certificate it made itself is trusted with `ca_pem`, the certificate in PEM. `insecure_tls = 1` skips the check entirely, never ship a game with it.

## Build

CMake 3.24 or newer and a C++20 compiler. Mbed TLS 3.6 and nlohmann/json come by themselves.

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

That gives a shared library: `libanteiku.so`, `libanteiku.dylib` or `anteiku.dll`. Only the `anteiku_*` functions leave it, the Mbed TLS inside never meets the one of an engine like Godot. `-DANTEIKU_SHARED=OFF` builds a static library.

| Platform | Configure |
| --- | --- |
| Windows | `cmake -S . -B build -G "Visual Studio 17 2022" -A x64` |
| macOS | `cmake -S . -B build -G Ninja -DCMAKE_OSX_ARCHITECTURES="arm64;x86_64"` |
| Android | `cmake -S . -B build -G Ninja -DCMAKE_TOOLCHAIN_FILE=$ANDROID_NDK/build/cmake/android.toolchain.cmake -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=24` |
| iOS | `cmake -S . -B build -G Xcode -DCMAKE_SYSTEM_NAME=iOS -DANTEIKU_SHARED=OFF -DANTEIKU_EXAMPLES=OFF` |

`anteiku_smoke` in `examples/` runs a whole session against a server, the end to end tests of the backend run it over HTTP and TLS when it is built.

## What it does now

| Part | State |
| --- | --- |
| HTTP and HTTPS calls of every module | Done |
| Session on the device, home of the game, moves with 421 | Done |
| WebSocket: modules that ask for it move there, realtime changes, reconnects and catching up | Done |
| Rooms: the binary format, ticks and server time | Next |
| TCP and UDP Self with ChaCha20-Poly1305, AES-GCM, ARIA and ML-KEM | Later |
| WebTransport | Last |

A module that asks for TCP, UDP or WebTransport still answers over HTTP until the SDK reaches those, `result->protocol` names the one it wants and `anteiku_protocol` the one in use.
