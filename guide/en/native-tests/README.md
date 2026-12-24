# native-tests — module index

## What this module is

Ansekai is a game backend: a server that keeps player accounts, data, files, rooms and so on for games. The native SDK (repo Ansekai-Native, folder `SDKs/native`) is a C++20 library with a plain C API (`ansekai/ansekai.h`). A game engine or a C program loads it to talk to an Ansekai server.

This module is **not the library**. It is everything around the library that builds it and proves it works:

- `CMakeLists.txt` and `cmake/no_check.cmake`: build the SDK and all third-party libraries.
- `examples/*.c`: seven small C programs (smoke, rooms, live, links, files, sync, dns). They show the C API, but their real job is to be run by the backend end-to-end tests against a real server.
- `tests/*`: small test programs that need no server or that reach inside the library (`timeline.c`, `siv.cpp`, `storage.cpp`, `tls_group.cpp`, and `wire.cpp`, `http.cpp`, `roads.cpp`, `client.cpp`, `calls.cpp` with their server in `server.cpp`) and `netfault.c`, a fault-injection library loaded with `LD_PRELOAD`.

Words used here, in short:

- **Tsunagi**: the io_uring network engine the server side uses (not part of this SDK).
- **Kura**: the object store behind the server's file storage.
- **Kumi**: the visual/Luau scripting used by room plugins.
- **main**: the main control server. **node**: an extra game server. **home**: the node a game lives on.
- **room**: a small live game session on a node. **matching** puts a player into a room.
- **module**: one feature of a game's backend (data, realtime, storage, rooms). **link**: the connection a module uses (HTTP, WebSocket, TCP, UDP, WebTransport).
- **Self packet**: a sealed packet used on the UDP/TCP links (sealed by AES-GCM-SIV, see `tests/siv.cpp`).
- **world**: a static scene (floors, walls) a room can hold so the server can check moves. **sync**: copies moving objects between players. **plugin** and **loop** are server-side scripts and timers; this module does not touch them.

## Where it sits in the system

```
backend/tests/e2e/native.py (Python, starts a real server)
        | runs
        v
build/ansekai_<name>   (examples/ and tests/ programs)
        | link against / compile in
        v
libansekai (src/*.cpp, built by CMakeLists.txt)
        | talks to
        v
Ansekai server (HTTP, WebSocket, TCP, UDP, WebTransport)
```

- Who calls it: the CMake build (`.github/workflows/build.yml` for CI), and `Ansekai/backend/tests/e2e/native.py` (functions `test_native_sdk`, `test_native_rooms`, `test_native_sync`, `test_native_links`, `test_native_faults`, `test_native_tls`, `test_native_files`, `test_native_timeline`, `test_native_siv`, `test_native_reconnect`). CI itself runs only the ones that need no Ansekai server: `ansekai_timeline`, `ansekai_storage` and `ansekai_test_wire`, `_http`, `_roads` and `_client`.
- What it calls: the public C API of the SDK, and for the inside tests the internal sources directly.

## Files

All links go to [part-1.md](part-1.md).

| File | What it holds | Link |
|---|---|---|
| `CMakeLists.txt` | build of the SDK, pinned dependencies, example and test targets | [part-1](part-1.md#cmakeliststxt--builds-the-sdk-its-dependencies-the-examples-and-the-tests) |
| `cmake/no_check.cmake` | removes the duplicate `check` target from nghttp3 | [part-1](part-1.md#cmakeno_checkcmake--patch-script-for-nghttp3) |
| `examples/dns.c` | a name that never resolves must end in `timeout` | [part-1](part-1.md#examplesdnsc--a-name-that-never-resolves-must-end-in-timeout) |
| `examples/files.c` | upload, download, resume, cancel of files | [part-1](part-1.md#examplesfilesc--files-of-storage-upload-download-resume-cancel) |
| `examples/links.c` | data and realtime over TCP, UDP or WebTransport | [part-1](part-1.md#exampleslinksc--modules-over-tcp-udp-or-webtransport) |
| `examples/live.c` | a subscription that survives a cut socket | [part-1](part-1.md#exampleslivec--a-subscription-that-survives-a-broken-connection) |
| `examples/rooms.c` | rooms, matching, room time | [part-1](part-1.md#examplesroomsc--rooms-and-matching-through-the-c-api) |
| `examples/smoke.c` | a whole session: login, data, realtime, content | [part-1](part-1.md#examplessmokec--a-whole-session-through-the-c-api) |
| `examples/sync.c` | synced objects and anti-cheat correction | [part-1](part-1.md#examplessyncc--synced-objects-anti-cheat-correction) |
| `tests/netfault.c` | fault injection (`getaddrinfo`, `connect`, `recv`) | [part-1](part-1.md#testsnetfaultc--fault-injection-with-ld_preload) |
| `tests/siv.cpp` | AES-GCM-SIV against known vectors | [part-1](part-1.md#testssivcpp--aes-gcm-siv-against-known-vectors) |
| `tests/server.hpp`, `tests/server.cpp` | the small server of the five tests below | [part-1](part-1.md#testsserverhpp-and-testsservercpp--the-server-of-the-inside-tests) |
| `tests/wire.cpp`, `tests/http.cpp`, `tests/roads.cpp`, `tests/client.cpp`, `tests/calls.cpp` | the library from inside: packets and JSON, HTTP, link and WebSocket, the whole client, lost connections | [part-1](part-1.md#testswirecpp-testshttpcpp-testsroadscpp-testsclientcpp-testscallscpp--the-library-from-inside) |
| `tests/storage.cpp` | permissions of the session file | [part-1](part-1.md#testsstoragecpp--permissions-of-the-session-file) |
| `tests/timeline.c` | interpolation timeline of the C API | [part-1](part-1.md#teststimelinec--the-timeline-of-the-c-api) |
| `tests/tls_group.cpp` | which key exchange a TLS or QUIC connection agreed on | [part-1](part-1.md#teststls_groupcpp--which-key-exchange-did-a-connection-agree-on) |
| settings and limits | versions, env variables, timeouts | [part-1](part-1.md#settings-constants-and-limits) |
| traps | things that bite | [part-1](part-1.md#things-that-bite) |
| recipes | how to change it | [part-1](part-1.md#how-to-change-it) |

Architecture of the whole module: [tests/ARCHITECTURE.md](../../../tests/ARCHITECTURE.md).

## Key concepts

- **Polling.** The SDK has no game loop. The program calls `ansekai_poll(client)` again and again (like a frame), and callbacks run only inside it. Every example has a wait helper: poll, sleep 5 ms, check a flag, give up after N ms.
- **Output contract.** Each program prints `ok` and returns 0, or prints `FAILED <step>` and returns 1. A bad command line returns 2. The Python test reads that.
- **The examples are tests.** They need a prepared server (templates `native_duel` and `native_pair`, a world with a wall at x 4.5, `tr` content with the word `Oyna`, modules set to a given protocol).
- **Inside tests.** `tls_group`, `siv` and `storage` compile library sources directly, because internal classes are hidden in the shared library. The four `ansekai_test_*` share one static build of the whole library, `ansekai_inside`.
- **Fault injection.** `libansekai_netfault.so` changes libc behaviour by environment variable (`ANSEKAI_TEST_BLOCKED_PORTS`, `ANSEKAI_TEST_UDP_FROM`, `ANSEKAI_TEST_UDP_LOSS`, host suffix `.slow`).
- **Hidden symbols.** Only the C API leaves the shared library.

## Reading order for a newcomer

1. "What this part is" and "How it works from start to finish" in [part-1](part-1.md#what-this-part-is).
2. [tests/timeline.c](part-1.md#teststimelinec--the-timeline-of-the-c-api): the simplest test, no server.
3. [examples/smoke.c](part-1.md#examplessmokec--a-whole-session-through-the-c-api): the full pattern of an example.
4. `CMakeLists.txt`: how it is built.
5. The other examples: rooms, links, live, files, sync, dns.
6. `netfault.c`, then the inside tests (`siv`, `storage`, `tls_group`, `wire`, `http`, `roads`, `client`).
7. "Things that bite" and "How to change it".
