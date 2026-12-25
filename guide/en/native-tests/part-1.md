# native-tests — part 1: build file, examples and tests of the native SDK

## What this part is

Ansekai is a game backend (a server that stores player accounts, data, files, rooms and so on). The "native SDK" (repo Ansekai-Native, folder `SDKs/native`) is a C++20 library with a plain C API (`ansekai/ansekai.h`). A game engine or a C program loads it and talks to an Ansekai server with it. Tsunagi is the io_uring network engine that the server side uses; it is not part of this SDK. Kura is the object store behind the server's file storage. Kumi is the visual/Luau scripting used by room plugins. A "room" is a small live game session on a server node; "matching" puts a player into a room; a "home" is the server node a game lives on; "main" is the main control server; a "node" is one of the extra game servers; a "module" is one feature of a game's backend (data, realtime, storage, rooms); a "link" is the connection a module uses (HTTP, WebSocket, TCP, UDP, WebTransport). A "Self packet" is a sealed packet used on the UDP/TCP links (see `siv.cpp` below). A "world" is a static scene (floors, walls) a room can hold so the server can check moves, and "sync" is the feature that copies moving objects between players.

This part holds the files around the library, not the library itself:

- `CMakeLists.txt` and `cmake/no_check.cmake`: how the SDK and all its third-party libraries are built.
- `examples/*.c`: seven small programs (smoke, rooms, live, links, files, sync, dns). They are examples of the C API, but their real job is to be driven by the end-to-end tests of the backend (`Ansekai/backend/tests/e2e/native.py`) against a real running server. Each prints `ok` and returns 0, or prints `FAILED <step>` and returns 1 (usage error returns 2).
- `tests/*`: small test programs that need no server or that reach inside the library: `timeline.c`, `siv.cpp`, `storage.cpp`, `tls_group.cpp`, `wire.cpp`, `http.cpp`, `roads.cpp`, `client.cpp` and `calls.cpp` (with their own small server in `server.cpp`), and `netfault.c` (a fault-injection library loaded with `LD_PRELOAD`).

## How it works from start to finish

```
cmake configure
  -> FetchContent downloads mbedtls, nlohmann_json, mlkem-native, ngtcp2, nghttp3, picotls
  -> nghttp3 is patched by cmake/no_check.cmake (remove its "check" target)
  -> ngtcp2 picotls glue is rewritten to use the Mbed TLS backend of picotls
  -> ansekai_quic (static), ansekai_mlkem (static), roots.cpp (generated CA bundle)
  -> library "ansekai" (shared or static) from src/*.cpp
  -> if ANSEKAI_EXAMPLES: example and test executables

end-to-end run (backend/tests/e2e/native.py):
  start real Ansekai server
  python test -> runs build/ansekai_<name> with args (url, game key, email, ...)
  program -> ansekai_create -> calls -> ansekai_poll loop -> prints "ok" or "FAILED ..."
  python checks the output and exit code
```

All the example programs use the same pattern. The SDK has no event loop of its own for the game: the program calls `ansekai_poll(client)` again and again (like a game frame), and callbacks (`heard`, `changed`, `room_heard`) run inside `ansekai_poll`. So each program has a helper that loops "poll, sleep 5 ms, check a flag, give up after N ms". The sleep is `nanosleep` on POSIX and `Sleep` on Windows through the macro or function `pause_ms`.

## Files

### `CMakeLists.txt` — builds the SDK, its dependencies, the examples and the tests

A CMake 3.24+ file. Project name `ansekai_native`, version 1.4.1, languages C and C++. It is read top to bottom, so this entry goes in order.

#### Project and language settings
`project(ansekai_native VERSION 1.4.1 ...)`. C++20 is required with no compiler extensions. `CMAKE_POSITION_INDEPENDENT_CODE ON` because the static parts end up inside a shared library that an engine loads at run time. The version is passed to the code as `ANSEKAI_SDK_VERSION`.

#### Options `ANSEKAI_SHARED` and `ANSEKAI_EXAMPLES`
- `ANSEKAI_SHARED` (default ON): build `libansekai.so` / `.dylib` / `ansekai.dll`. Turn it OFF for a static library (iOS and consoles want static; the CI build for iOS passes `-DANSEKAI_SHARED=OFF -DANSEKAI_EXAMPLES=OFF`).
- `ANSEKAI_EXAMPLES` (default ON): build the example and test programs listed below.

#### Mbed TLS settings
Sets cache variables: no programs, no testing, no fatal warnings, static library only, and `MBEDTLS_USER_CONFIG_FILE` pointing to `src/mbedtls/config.h`. Reason: the same TLS and crypto library on every platform, so a game behaves the same on a phone and on a desktop. Downloaded from `mbedtls-3.6.7` with a SHA256 check.

#### FetchContent declarations
All are pinned and (except nlohmann_json) hash-checked:
- `mbedtls` 3.6.7: TLS and crypto.
- `nlohmann_json` 3.12.0: JSON (no hash in the file).
- `mlkem_native` 2.0.0: ML-KEM, a post-quantum key exchange used by the key exchanges that do not trust TLS alone.
- `ngtcp2` 1.25.0: QUIC (the base of WebTransport).
- `nghttp3` 1.18.0: HTTP/3. It has a `PATCH_COMMAND` that runs `cmake/no_check.cmake` on its `CMakeLists.txt`.
- `picotls`: no releases, so a fixed commit of its main branch (`1ecbc754...`). `SOURCE_SUBDIR none` so only its sources are used; its own build wants OpenSSL, which we do not use.
Before them: `ENABLE_LIB_ONLY`, `ENABLE_STATIC_LIB`, `ENABLE_OPENSSL OFF`, `BUILD_TESTING OFF`, shared lib off, forced for ngtcp2/nghttp3.

#### Picotls glue for ngtcp2
`ngtcp2` ships `crypto/picotls/picotls.c`, which names the OpenSSL backend of picotls. The file is read, `#include <picotls/openssl.h>` is replaced by `<picotls/mbedtls.h>` plus `#define PTLS_OPENSSL_HAVE_CHACHA20_POLY1305 1`, and every `ptls_openssl_` is replaced by `ptls_mbedtls_`. The result is written to `build/generated/ngtcp2_crypto_mbedtls.c`. Reason: the Mbed TLS backend has the same algorithms under other names. Trap: this is a text replace of an upstream file; a new ngtcp2 version that changes that file can break it silently.

#### Target `ansekai_quic` (static)
Built from the generated glue, ngtcp2 `crypto/shared.c`, and picotls `picotls.c`, `hpke.c`, `pembase64.c`, `mbedtls.c`. Public include dirs: ngtcp2 crypto includes, picotls include, nghttp3 includes (both the build and the source dir). The comment explains why nghttp3 headers come from here: nghttp3 gives its headers only to an installed copy, and a machine that has its own system nghttp3 must not use the system one because it may be another version. `HAVE_CONFIG_H` is private. `PTLS_HAVE_LOG=0` is public, because the picotls log keeps process-wide state that threads touch without a lock, and the SDK never reads it. Links publicly to `ngtcp2_static`, `nghttp3_static`, `mbedtls`, `mbedx509`, `mbedcrypto`. C standard 11 (the glue uses `_Generic`, Visual Studio needs C11) and hidden visibility.

#### Windows additions for `ansekai_quic`
Only `if(WIN32)`: adds `picotlsvs/picotls/wintimeofday.c` (picotls keeps its missing POSIX bits there), its include dir, and the definitions `_WINDOWS WIN32_LEAN_AND_MEAN NOMINMAX` (picotls headers pull in `windows.h`).

#### Hidden visibility for `ngtcp2_static` and `nghttp3_static`
A `foreach` sets `C_VISIBILITY_PRESET hidden` so their symbols do not leak out of the shared library.

#### Target `ansekai_mlkem` (static)
From `src/mlkem/all.c` (all three ML-KEM levels in one static part). Public include: `src/mlkem` and the mlkem-native `mlkem` dir. Public definition `MLK_CONFIG_FILE="mlkem_config.h"`. C99, hidden visibility.

#### Mbed TLS include of our own `src/mbedtls`
For `mbedcrypto`, `mbedx509`, `mbedtls` the folder `src/mbedtls` is added to the public include path. Reason in the comment: Mbed TLS threads lock through the SDK's own mutexes, so the same code runs on platforms without pthread.

#### Generated `roots.cpp`
`third_party/cacert.pem` (Mozilla roots as curl publishes them) is read as HEX, turned into `0x..,` bytes with a regex, and written as `build/generated/roots.cpp`. It defines `ansekai::tls::kRoots` (bytes plus a trailing 0x00 so it is a C string) and `ansekai::tls::kRootsSize = sizeof(kRoots)`. This is the built-in set of CA roots a server certificate is checked against. Edge case: `kRootsSize` includes the terminating zero byte.

#### Variable `sources`
List of library sources: `capi`, `client`, `fields`, `http`, `kem`, `link`, `net`, `pico`, `realtime`, `rooms`, `siv`, `storage`, `timeline`, `tls`, `webtransport`, `websocket`, `websocket_file`, `wire` (all `src/*.cpp`) plus the generated `roots.cpp`. To add a source file, add it here.

#### Target `ansekai`
`add_library(ansekai SHARED ...)` when `ANSEKAI_SHARED`, with `ANSEKAI_BUILDING` private and `ANSEKAI_SHARED` public definitions (the header uses them to choose export/import). Otherwise STATIC. Always `ANSEKAI_SDK_VERSION` as a private definition. Public include `include/`; private includes `src/` and the build `generated/` dir.

#### Symbol visibility
C, C++ and inline visibility are hidden: only the C API leaves the library. On Apple shared builds: linker option `-exported_symbol _ansekai_*`. On other non-Windows shared builds: `--version-script=src/exports.map` and `--exclude-libs,ALL`. Reason: an engine that brings its own Mbed TLS (for example Godot) keeps its own; ours must not clash. Windows uses the export macro in the header.

#### Linking and warnings
Links privately to `ansekai_quic mbedtls mbedx509 mbedcrypto ansekai_mlkem nlohmann_json::nlohmann_json Threads::Threads`; on Windows also `ws2_32 bcrypt`. Warnings: `/W4 /utf-8` on MSVC, otherwise `-Wall -Wextra -Wpedantic`.

#### Example and test executables (inside `if(ANSEKAI_EXAMPLES)`)
- For each of `smoke rooms live links files sync`: executable `ansekai_<name>` from `examples/<name>.c`, linked to `ansekai` (and `m` on non-Windows for math).
- `ansekai_timeline` from `tests/timeline.c` (needs no server).
- Only on Linux: `ansekai_dns` from `examples/dns.c`, and the shared library `ansekai_netfault` from `tests/netfault.c` linked with `${CMAKE_DL_LIBS}` (it uses `dlsym`).
- `ansekai_tls_group` from `tests/tls_group.cpp` compiled together with `src/tls.cpp`, `src/pico.cpp`, `src/net.cpp`, `src/kem.cpp`, `src/fields.cpp`, `src/webtransport.cpp` and `roots.cpp`, because it reaches inside the library (internal classes are hidden in the shared library). It links the same dependencies as the library.
- `ansekai_siv` from `tests/siv.cpp` plus `src/siv.cpp`, linked only to `mbedcrypto`.
- `ansekai_storage` (non-Windows only) from `tests/storage.cpp` plus `src/storage.cpp` and `src/fields.cpp`, linked only to nlohmann_json.
- `ansekai_inside` (non-Windows only), a static library of all `sources` plus `tests/server.cpp`, and on top of it `ansekai_test_wire`, `ansekai_test_http`, `ansekai_test_roads` and `ansekai_test_client`. They need most of the library, so they share one build of it.

### `cmake/no_check.cmake` — patch script for nghttp3

A short script run by `FetchContent` as `PATCH_COMMAND` with `-DFILE=<nghttp3 CMakeLists.txt>`. It reads the file, removes the exact text `add_custom_target(check COMMAND ${CMAKE_CTEST_COMMAND})` and writes the file back. Why: both ngtcp2 and nghttp3 define a target named `check`, and one build cannot hold two targets with the same name. Edge case: if nghttp3 changes that line, the replace does nothing and the configure fails with a duplicate target error.

### `examples/dns.c` — a name that never resolves must end in `timeout`

Usage: `ansekai_dns <url> <game key>`. It is run by the e2e test with `LD_PRELOAD=libansekai_netfault.so` and a url like `http://server.slow:PORT`. Goal: prove the DNS lookup does not block the call longer than its timeout.

#### `typedef struct answer`
Holds `done` and a 64-byte `error` text.

#### `heard(user, result)`
Result callback. Sets `done = 1` and copies `result->error` (or empty) into `error`. Called from inside `ansekai_poll`.

#### `seconds()`
Returns a monotonic time in seconds using `clock_gettime(CLOCK_MONOTONIC)`. (POSIX only; this program is built on Linux only.)

#### `main(argc, argv)`
Needs 2 arguments or returns 2. Makes options with `ansekai_options_init`, sets `url`, `game_key`, `timeout_ms = 1500`, and creates the client. Starts one call `data.get {"key":"x"}`. Polls every 5 ms for at most 15 seconds. Passes only if the call is done, the error is exactly `timeout`, and it took 4.0 s or less (comment: the call tries its home once more if it cannot reach it, so two lookups at most). Otherwise prints `FAILED the lookup held the call: ...` and returns 1. On success it destroys the client and prints `ok`. Note: on the FAILED path the client is not destroyed (the process exits anyway).

### `examples/files.c` — files of storage: upload, download, resume, cancel

Usage: `ansekai_files <url> <game key> <email> <password> <ca pem file or -> <folder> [protocol]`. The usage line printed on a bad call forgets the optional protocol, but the code reads `argv[7]`. With a protocol (`websocket` or `webtransport`) the storage module of the game asks for it and every file goes that way; default is `http`. `<folder>` must exist and holds the files the program writes.

#### `typedef struct answer`
`done`, `status`, a 64-byte `error`, and a heap `body` with `size`. Files have binary bodies (may contain zero bytes), so the body is malloc'd and its size kept.

#### `client` (static global)
The one client used by all helpers.

#### `heard(user, result)`
Callback. Stores done/status/error, frees any older body, then copies `result->body_size` bytes into a new buffer and puts a terminating zero.

#### `wait_for(request, out, seen_done, seen_total)`
Waits up to 60 seconds for a started call. Returns 0 at once if `request` is 0 (the call did not start). Each loop (2 ms) it reads `ansekai_transfer_progress` and keeps the highest `done` seen and the `total`, then polls. Returns true only if the call finished with an empty error. So "false" can mean not started, timed out, or errored; callers then check `out.error`.

#### `reset(out)`
Frees the body and zeroes the whole struct.

#### `failed(step, detail)`
Prints `FAILED step: detail` and returns 1.

#### `read_file(path, size)`
Reads a whole file in binary into a malloc'd buffer (with trailing zero), sets `*size`. Returns NULL if it cannot open. No error checks on `ftell`/`fseek`.

#### `field_of(body, name, out, size)`
A tiny, naive JSON helper: finds `"name":"` in the body and copies up to the next quote. Example: from `{"file":{"id":"abc"}}` with name `id` it gives `abc`. It does not handle escapes and does not check that the closing quote exists (`strchr` result is used directly) — fine for the known server answers.

#### `id_of(body, id, size)`
Calls `field_of(body, "id", ...)`.

#### `write_file(path, bytes, size)`
Writes bytes to a file, returns 1 on success.

#### `main(argc, argv)`
Needs 6 args plus optional protocol. Steps in order (each failure prints `FAILED <step>`):
1. Create the client with `timeout_ms = 10000` and `threads = 1`. One thread matters: calls wait in one line, so a call that is stopped is surely still waiting.
2. Upload without a player: `ansekai_upload(client,"x",1,NULL,...)` must end with `not_signed_in`.
3. Register through `auth.register`.
4. Loop up to 50 times calling `storage.list` with 100 ms pauses until `ansekai_protocol(client,"storage")` equals the wanted protocol. (The server tells the client which link the module wants; the files go on that road from then on.)
5. Make 3 MiB + 17 bytes of pseudo-random data (a simple linear congruential generator, seed 7), write it to `<folder>/level.bin`, and `ansekai_upload_file` it with params `{"folder":"levels"}`. Check the answer has name `level.bin`, folder `levels`, size 3145745, and that progress was reported (`done != 0`, `total == big`). Saves the id (`level`) and `etag`.
6. `ansekai_download_file` to `level.copy`: bytes must be equal, and no `level.copy.part` file may be left; total must be known.
7. Upload bytes of memory (`"hello\0world"`, 11 bytes, with name `note.bin` and `access` `players`), `ansekai_download` whole (offset 0, length 0) must give 11 bytes; `ansekai_download(id, 1, 3)` must give `ell` with status 206 (partial content).
8. Replace: upload `bye!` with params `{"id": id}`; download must give 4 bytes `bye!`.
9. Stop an upload in line: start `front` and `stopped` uploads of the big file, call `ansekai_cancel_transfer(stopped)`; `stopped` must end with `aborted`, and `front` must still finish.
10. Stop a call in line: start another upload, then a `data.set` call, `ansekai_cancel(call)`; the call must end `aborted`, and later `data.get` of that key must say `key_not_found` (a stopped call never went out).
11. Resume: write the first megabyte of the data as `resume.bin.part` and the saved etag into `resume.bin.part.etag`, then `ansekai_download_file` of the id to `resume.bin`. Result must equal the data and both side files must be gone.
12. A part of another version: write junk `.part` and an old etag file; the download must start again and still give the right bytes.
13. A missing file (all-zero uuid): error `file_not_found`, no file and no `.part` left at the path.
14. `storage.list` must show `level.bin`, `note.bin`, `front.bin` and not `stopped.bin`; the protocol must still be the wanted one.
Cleanup frees buffers, destroys the client, prints `ok`. Edge cases: it uses `fopen(...)` as a boolean to check a file exists and never closes that handle (a small leak in a test, harmless). Early returns do not free memory.

### `examples/links.c` — modules over TCP, UDP or WebTransport

Usage: `ansekai_links <url> <game key> <email> <password> <ca pem file or -> <protocol>`. The game's data and realtime modules are set (by the test) to ask for `tcp`, `udp` or `webtransport`; rooms stay a shared path. Goal: the same calls must work over that link.

#### `typedef struct answer`
`done`, `status`, `error[64]`, `body[16384]`.

#### Globals `client`, `last`
The client and the newest change value (256 bytes) heard by the subscription.

#### `heard(user, result)`
Fills the answer. Note it copies the body with `snprintf`, so a body over 16383 bytes is cut.

#### `changed(user, change)`
Subscription callback: copies `change->value` into `last`.

#### `call(method, params, out)`
Clears `out`, starts `ansekai_call`, polls up to 15 s (5 ms steps). Returns true if done and the error is empty. This is a blocking helper built on the non-blocking API.

#### `wait_change(value, ms)`
Polls until `last` equals the text, up to `ms`.

#### `failed(step, detail)`, `read_file(path)`
As in the other examples (print `FAILED`; read a whole file, NULL if missing).

#### `main(argc, argv)`
Needs 6 args plus protocol. Reads the CA file if not `-` (CA = certificate authority; the test server uses its own). Steps:
1. Create client (timeout 5 s), then `auth.register` with a JSON built by `snprintf` (an email or password with quotes would break it; fine for tests).
2. "The first call goes over HTTP, the server names the protocol and the next ones take it": up to 20 rounds of `data.set` with 100 ms pause until `ansekai_protocol(client,"data")` equals the wanted protocol; fail `data moved` otherwise.
3. 5 times `data.increment` on `count`, then `data.get` must contain `"value":5` and the protocol must still be the wanted one.
4. A value of 6000 `x` characters (bigger than one UDP packet): `data.set` then `data.get` must work. The comment says HTTP carries it this once, i.e. the SDK falls back to HTTP for too-big messages.
5. `realtime.set` on `rooms/1` value 1; `ansekai_subscribe(client,"rooms",...)` must give the snapshot `1`; then a set to 2 must be pushed as a change; and `ansekai_protocol(client,"realtime")` must be the wanted one.
Then destroys the client, frees the CA text, prints `ok`.

### `examples/live.c` — a subscription that survives a broken connection

Usage: `ansekai_live <url> <game key> <email> <password> <path>`. The e2e test cuts every socket of the game while this program waits; it must reconnect by itself and hear the new value.

#### `pause_ms`
Sleep macro or function (see above).

#### Globals `last`, `signed_in`, `cut`
`last` newest change value; `signed_in` is 0 waiting, 1 ok, -1 error; `cut` becomes 1 if the realtime link was seen on `http` (so it fell back while broken).

#### `changed(user, change)`
Copies value to `last`.

#### `registered(user, result)`
Sets `signed_in` from `result->error`.

#### `wait_for(client, value, ms)`
Polls in 10 ms steps. Returns 1 when `last` equals `value`. During the wait, if `ansekai_protocol(client,"realtime")` is `http`, it sets `cut = 1`. Returns 0 on timeout.

#### `main(argc, argv)`
Needs 5 args. Creates the client (timeout 4 s), registers, waits up to 10 s for sign in, subscribes to the path, waits for the value `"before"` (including JSON quotes) within 10 s. Then sets `cut = 0`, prints `ready` and flushes stdout (the Python test reads this line to know when to cut the sockets). Waits up to 60 s for `"after"`. Finally prints `the socket was cut and came back` and `ok` if `cut` was seen, otherwise `FAILED the socket was never cut` and returns 1. Trap: `cut` only gets set if a poll observed `http` while waiting; if the reconnect is faster than a poll step this check could miss it (unclear: how robust this is in practice).

### `examples/rooms.c` — rooms and matching through the C API

Usage: `ansekai_rooms <url> <game key> <email> <password> [ca pem file or -] [protocol] [template]`. The game needs templates made by the test: `native_duel` opens a room for one player at once, `native_pair` waits for two. `protocol` is the link the room must use (default `websocket`); `template` is the duel template name (default `native_duel`).

#### `typedef struct answer`, `typedef struct room_log`
`answer` is `done/status/error/body[8192]`. `room_log` counts each kind of room event (`joined`, `failed`, `closed`, `states`, `messages`) and keeps the newest texts (`error`, `joined_data`, `message`, `closed_data`).

#### `heard`, `room_heard`
`heard` fills an answer. `room_heard` is the room event callback; it switches on `event->type`: `ANSEKAI_ROOM_JOINED`, `ANSEKAI_ROOM_MESSAGE`, `ANSEKAI_ROOM_STATE`, `ANSEKAI_ROOM_CLOSED`, `ANSEKAI_ROOM_FAILED`; others ignored.

#### `wait_answer(out, ms)`, `wait_flag(flag, ms)`
Poll in 5 ms steps until the answer is done, or an int flag becomes non-zero.

#### `wait_state(room, text, ms)`
Polls until `ansekai_room_state` of the room contains the text. On failure prints `state was ...` (the last state, or `(none)`).

#### `assigned_to(user, room)`
Callback for `ansekai_on_assigned`: copies the room id into a 256-byte buffer given as `user`.

#### `failed`, `read_file`
As before.

#### `room_id_of(body, id, size)`
Finds the first `"id":"` in a JSON text and copies the value. Returns 0 if missing or it does not fit.

#### `main`
Steps:
1. Register, get the player text.
2. `ansekai_on_assigned` listener, then `ansekai_match(client, duel_template, NULL, ...)` (matching opens a room for one player at once). The answer must have a room id, and the assigned listener must be called with the same id within 8 s. Then it removes the listener (`NULL, NULL`).
3. `ansekai_join(client, id, 1, room_heard, &duel)`: the `1` asks for the binary format. Waits for `joined`; the joined data must contain `"players"` and the template name; `ansekai_room_protocol` must equal the wanted protocol.
4. The state must reach `"hp":100` and a vector `"$v":[1.0,2.0,3.0]` (the binary format carries vectors; JSON shows them as `$v`).
5. `ansekai_room_send` of `{"hit":10,"at":{"$v":[4,5,6]}}` must answer without error and the state hp becomes 90; the room message must show `"x":4` and `"z":6` (a vector goes through JSON on the server and comes back as x, y, z).
6. `ansekai_room_input` (fire-and-forget) with hit 5: hp 85.
7. Time: waits until `ansekai_room_ping` is not negative, then checks `ping` between 0 and 1, `drift` of `ansekai_room_time` against `time(NULL)` under 5 s, and the render time: the room time minus `ansekai_room_render_time(room, 0)` is 0.1 s (others are drawn 0.1 s behind by default), and with 0.25 the difference is 0.25 more.
8. Send `{"done":true}`: the room closes and `closed_data` has `"over":true`. After close, `ansekai_room_input` must return 0. `ansekai_room_leave`.
9. JSON format: `rooms.create` with the template, join with format 0. State hp 100. Protocol check: WebTransport carries only the binary format, so a JSON room takes `websocket` when the wanted is `webtransport`. Send hit 30: hp 70. Leave; then `ansekai_room_time` must be 0 (the room is gone).
10. Cancel: `ansekai_match` for `native_pair` (waits for two players); after 1.5 s `ansekai_cancel` must end it with error `aborted`.
11. Joining the all-zero uuid must produce an `ANSEKAI_ROOM_FAILED` event.
Prints `ok`. Note the usage line forgets the extra optional arguments.

### `examples/smoke.c` — a whole session through the C API

Usage: `ansekai_smoke <url> <game key> <email> <password> <storage file> [ca pem file or -] [insecure 0 or 1] [untrusted]`. With `untrusted` it only checks that a server with an untrusted certificate is refused.

#### `typedef struct answer`, `typedef struct sessions`, global `session`
`answer` has a 4096-byte body. `sessions` keeps the newest session change: `count`, `reason`, `player` (512 bytes), `error`.

#### `session_heard(user, change)`
Callback from `ansekai_on_session`: increments `count`, stores `reason`, `player`, `error`.

#### `session_is(reason, player, error)`
Checks the last session change: same reason, the player text contains `player` (or is empty when `player` is NULL), and the error is equal.

#### `typedef struct changes`, `changed`, `wait_change`
Count, last path and value of subscription changes. `wait_change` polls until the value equals the text.

#### `heard`, `wait_for(client, out)`
`wait_for` polls up to 4000 rounds (about 20 s) until the answer is done.

#### `failed(step, out)`
Prints `FAILED step: status .. error '..' body ..` and returns 1.

#### `read_file`
Whole file or NULL.

#### `open_client(argv, argc, ca)`
Creates a client with `storage_path = argv[5]` (the file where the session is kept), `timeout_ms = 8000`, `ca_pem`, `insecure_tls` when argv[7] is `1`, and installs `session_heard`.

#### Macro `CALL(step, start)`
Clears `out`, starts the call expression `start`; if it returns 0 (not started) or never finishes, returns `failed(step, &out)` from `main`. Macro trap: it returns from the calling function and uses variables `out` and `client` by name.

#### `main`
Steps in order:
1. Read CA, open the client, delete the storage file.
2. If `untrusted`: `ansekai_me` must give `{"player":null}` without any network call (no session so no call needed); `ansekai_login` must fail with `certificate_error`; print `ok`.
3. Nobody at the start (`ansekai_player` returns 0). `ansekai_me` gives `{"player":null}`.
4. `ansekai_register`: a player is now held and the game heard `ANSEKAI_SIGNED_IN`.
5. `data.set`, `data.get` of `level`=3; a missing key gives `key_not_found` with status 404; method `nothing.here` gives `unknown_method`; broken params (`[1, 2`) are refused at once (the call returns 0).
6. Session kept: destroy and open again with the same storage file; the player is still there; `ansekai_me` works.
7. `ansekai_logout`: player gone, `ANSEKAI_SIGNED_OUT` heard. `data.get` then gives `not_signed_in`. Login again, data is still there.
8. Another client of the same device logs out, so the server ended the session this one still holds; its next call returns `not_signed_in` and the game hears exactly one more session change `ANSEKAI_SESSION_ENDED` with error `not_signed_in`. Login again gives `ANSEKAI_SIGNED_IN`.
9. Three `data.get` calls with 100 ms pauses: the data module asks for a WebSocket, so the protocol must become `websocket`.
10. Realtime: `realtime.set` `rooms/1`=1, `ansekai_subscribe` to `rooms`: snapshot `1` with path `rooms/1`; a change to `{"open":true}` is pushed; realtime protocol is `websocket`. After `ansekai_unsubscribe`, a change to 3 must not be heard within 1.5 s.
11. Wrong password: status 401 and an error.
12. Content (localization): `ansekai_content(client,"tr-TR",...)` must have language `tr` and the text `Oyna`; the second call must again give status 200 with the same text (the comment says it comes from the device after a 304, "not modified").
Then destroy, `ok`.

### `examples/sync.c` — synced objects, anti-cheat correction

Usage: `ansekai_sync <url> <game key> <room id> <email of one player> <email of another> <password> [ca pem file or -] [protocol]`. The room has a world with a floor at y 0 and a wall whose near face is at x 4.5. Alice walks her hero to the wall and through it; Bob draws the hero from the snapshots. (Sync = objects owned by a player that the room copies to others; the room checks each move against the world and "corrects" bad ones.)

#### `answer`, `room_log`, globals `alice`, `bob`
`room_log` counts `joined`, `spawned`, `despawned`, `corrected` events and keeps error, `spawned_data`, `corrected_data`.

#### `heard`, `room_heard`
`room_heard` handles `ANSEKAI_ROOM_JOINED`, `ANSEKAI_ROOM_SYNC_SPAWNED`, `ANSEKAI_ROOM_SYNC_DESPAWNED`, `ANSEKAI_ROOM_SYNC_CORRECTED`, `ANSEKAI_ROOM_FAILED`.

#### `poll_both(ms)`
Polls both clients every 5 ms for `ms`. Both must be polled because callbacks only run inside poll.

#### `wait_answer(out, ms)`, `wait_flag(flag, at_least, ms)`
Wait with both clients polled; `wait_flag` waits for a counter to reach a number.

#### `failed`, `read_file`, global `problem`
Usual helpers; `problem` holds the last register error.

#### `player(url, key, ca, email, password)`
Creates a client and registers, polling up to 10 s. Returns the client or NULL (storing the reason in `problem`).

#### `walk(room, hero, at, to_x, speed, log)`
Moves a hero in real time at 30 frames per second (frame = 1/30 s): each frame it computes the step, updates `*at`, sends `ansekai_sync_move(alice, room, hero, position, turn, NULL)` and polls 33 ms. If the correction counter rises, it reads `"position":[` from the correction text with `strtof` and sets `*at` there, then returns (a game puts the object where the room says). Note the pointer arithmetic `x + 12` assumes the text starts exactly with `"position":[`.

#### `hold(room, hero, at, ms, log)`
Stands still but keeps sending the same position every frame until a correction comes or the time ends; applies the correction position.

#### `drawn_x(room, hero)`
Where Bob would draw the hero now: `ansekai_sync_sample` at `ansekai_room_render_time(bob, room, 0)`. Returns the x, or NaN when there is no sample.

#### `main`
1. Two players register, both join the room with the binary format (`1`). The room protocol must be the wanted one.
2. Alice spawns a `Hero` (capsule 1.8 m, `center[1]=0.9`, `max_speed=6`, data `{"name":"Alice"}`) with `ansekai_sync_options_init` and `ansekai_sync_spawn`. The answer has `"object":<id>`. Bob must hear a spawn with `"prefab":"Hero"` and `Alice` within 8 s; Alice must not hear her own spawn.
3. Walk to x=4.0 at 4.5 m/s, hold 600 ms; Bob draws x=4.0 within 0.05 and Alice has 0 corrections.
4. Wait 1 s, then walk to x=7 at 6 m/s (the speed is allowed but the way crosses the wall): a correction must come (if none yet, hold up to 5 s: a correction lost on the way comes again while the game keeps sending); it must contain `"epoch":1`. Bob never sees the hero beyond 4.5. Alice's `at` returns to about 4.0.
5. Walk to x=3 and hold: Bob draws 3.0 and there is exactly 1 correction (the SDK took the new epoch).
6. `ansekai_sync_despawn`: Bob hears a despawn. A later `ansekai_sync_move` of that object must return 0.
Leaves both rooms, destroys both clients, prints `ok`.

### `tests/netfault.c` — fault injection with LD_PRELOAD

Not a test program but a shared library (`libansekai_netfault.so`) loaded with `LD_PRELOAD` on Linux. It overrides libc functions with the same name, finds the real ones with `dlsym(RTLD_NEXT, ...)`, and changes behavior from environment variables. Needs `_GNU_SOURCE` for `RTLD_NEXT`.

#### `blocked(address)`
Reads `ANSEKAI_TEST_BLOCKED_PORTS` (comma list). Takes the port of an IPv4 or IPv6 address. Returns 1 if the port is in the list (port 0 never matches). A match is only at the start of the list or right after a comma, so `4611` matches in `80,4611` but not inside `14611`.

#### `getaddrinfo(node, service, hints, found)`
Override. If the name ends with `.slow` (and is longer than 5 characters) and the lookup is not numeric (`AI_NUMERICHOST` not set), it sleeps 20 seconds and returns `EAI_AGAIN`, like a DNS server on a bad network. Otherwise it calls the real one. Used by `dns.c` (and thus tests the SDK's timeout on lookups).

#### `connect(fd, address, size)`
Override. If the port is blocked, returns -1 with `ECONNREFUSED` (like a network that blocks it; used for TCP and UDP port tests). If `ANSEKAI_TEST_UDP_FROM` is set and the socket is IPv4 UDP (`SO_TYPE` is `SOCK_DGRAM`), it first `bind`s the socket to that local address (like a device whose network changed after its session was made). Then calls the real `connect`. The result of `bind` is not checked.

#### `recv(fd, buffer, size, flags)`
Override. If `ANSEKAI_TEST_UDP_LOSS` is set and the socket is UDP, it reads the datagram and, with the chance `share` (like `0.25`), drops it and reads again (loop), returning when a datagram is kept or on an error. Uses `rand_r` with a static seed 12345 so results are repeatable. TCP sockets and cases without the variable go straight to the real call. Trap: when a datagram is dropped, it loops into a real blocking `recv` again if the socket is blocking; a non-blocking socket returns the error (e.g. EAGAIN) naturally. Only `recv` is overridden, not `recvfrom` or `recvmsg` (unclear: which one the SDK actually uses; the tests work with it).

### `tests/siv.cpp` — AES-GCM-SIV against known vectors

AES-GCM-SIV (RFC 8452) is the sealing mode used for Self packets (sealed packets) in `src/siv.cpp`. This program reads vectors from standard input, one per line in hex: `key nonce aad text sealed`. A dash `-` means an empty field. The e2e test `test_native_siv` generates them with Python `cryptography` (`AESGCMSIV`), the first being the RFC 8452 vector, then random ones of lengths 0-69, 255, 1000, 1400 with 16 and 32 byte keys. Prints `N vectors` then `ok`; exit 0 if at least one vector and all passed.

#### `bytes(hex)` (anonymous namespace)
Hex text to a byte string; `-` gives empty. Uses `std::stoi` on each pair; no check for bad hex.

#### `hex(bytes)`
Bytes to lowercase hex.

#### `main`
For each line with 5 fields:
1. `ansekai::siv::seal(key, nonce, aad, text, sealed)` must succeed and equal the expected (ciphertext + 16 byte tag).
2. `ansekai::siv::open(key, nonce, aad, body, tag, opened)` on the expected output must give the text back (the last 16 bytes are the tag).
3. A flipped bit (first byte of the body, or of the tag when the body is empty) must make `open` fail ("a forged packet opened" otherwise).
Lines with fewer than 5 fields are skipped. On a failure prints `FAILED ... of line N` and returns 1.

### `tests/storage.cpp` — permissions of the session file

Reaches inside the library (`storage.hpp`, class `ansekai::Storage`). The session file holds the player's token, so only its owner may read it, also when a file of an older version was open to everyone. Built only on non-Windows (Windows' user folder already keeps others out). Prints `ok` or what failed.

#### `private_file(path)` (anonymous namespace)
Returns true if `stat` works and the mode has no group/other bits (`(mode & 077) == 0`).

#### `main`
1. `umask(022)` so that a normal file would be created world-readable if the code did not set modes itself.
2. Makes a temp folder `ansekai-storage-<pid>` and a path `session.json`. Creates a `Storage`, `set("session","a token")`; the file must be private.
3. Adds group and other read bits (as an old version could have left it). A new `Storage` on the same path must read back `a token`; then `set` another token; the file must be private again (the write closes it).
4. Puts symbolic links to another file under `session.json.tmp` and under `session.json` itself and sets a token: the other file keeps its text, the session file is a real private file again, and nothing half written stays beside it.
5. Removes the folder, prints `ok`. On a failure it returns 1 without removing the folder (a leftover temp folder).
`Storage` is scoped in braces so its destructor runs and the file is written/closed before checks.

### `tests/timeline.c` — the timeline of the C API

Needs no server. Tests `ansekai_timeline_create`, `_push`, `_sample`, `_clear`, `_destroy`. A timeline keeps snapshots (time, array of numbers) and gives an interpolated value at any time (used to draw other players slightly in the past).

#### `check(ok, what)`
Prints `FAILED what` when not ok; returns `ok`.

#### `near(a, b)`
True when the difference is under 1e-9.

#### `main`
- `ansekai_timeline_create(3, 1.0)`: 3 numbers per snapshot (x, z and a yaw), keep 1.0 second of history. An empty timeline: `_sample` returns 0.
- Pushes snapshots out of order: time 101 `{10,4,-3}` then time 100 `{0,0,3}`. Sample at 100.25 gives x 2.5, z 1.0 (a quarter of the way, so the timeline sorts by time).
- Angle flag: the third argument of `_sample` is a bit mask of which slots are angles (`1u << 2` = slot 2). From 3 to -3 radians it must go the short way across pi, giving about +-pi. Without the flag, the plain number goes straight, giving 0.
- Before the first snapshot (time 50) gives the first values; after the last (time 500) gives the last values.
- Pushing time 103: snapshots older than one second behind the newest are dropped, so sampling at 100 gives the value 10 (the 101 snapshot, the older ones are gone); "the two newest always stay".
- A snapshot with a time or a number that is not finite is left out, and sampling at NaN returns 0, also with one snapshot; an endless time gives the first or the last one.
- `_clear` makes sampling return 0 again. `_destroy`. Prints `ok`.

### `tests/server.hpp` and `tests/server.cpp` — the server of the inside tests

Not a program: a small server on 127.0.0.1 that a test tells what to say, right or wrong. Only in the test programs, never in the library.

- `make_certificate(for_server)`: a root and a certificate for `localhost` made for the run with Mbed TLS, with `serverAuth` or `clientAuth` as its extended key usage. No key lies in the repository.
- `Server(talk, certificate, old)`: listens on a free port, each connection runs `talk` on its own thread. Plain without a certificate, TLS with one, `old` stops at TLS 1.2. `port()`, `connections()`.
- `Connection`: `write(bytes)`, `read()`, `read(size)` and `request()` (a head with its body).
- `answers(reply)`: a `talk` that answers every request with the `{status, body}` the function gives for its path.
- `upgrade(request)`, `server_frame(opcode, text)`, `client_frame(connection)`: the other side of a WebSocket.
- `check(ok, what)`: prints `FAILED what` when not ok.

### `tests/wire.cpp`, `tests/http.cpp`, `tests/roads.cpp`, `tests/client.cpp`, `tests/calls.cpp` — the library from inside

They print `ok`, or the check that failed and return 1. No Ansekai server is needed.

- `wire.cpp`: packets whose sizes go past their end or wrap around, lists without an end, JSON that nests too deep, fields of another type, texts that are not UTF-8, and which hosts count as this machine.
- `http.cpp`: chunks of every size with and without a sink, headers without an end, what is an address and what is not, a header with a line end in it, and `timeout_ms` of one request.
- `roads.cpp`: `Window`, a TCP link that hears a packet sent again only once, a WebSocket (plain and TLS) that answers a ping while nothing else happens and one that came with the answer to the upgrade, and messages of the wrong shape or callbacks that throw between good ones. And both kinds of road over TCP that answer when they are asked for a sign of life, or don't, and that send nothing of a call that was told that it never left: the server ends its side while calls wait in the queue, then reads everything that still comes.
- `client.cpp`: which server a whole `Client` goes to: the home of a first start, a new home, a home kept while the given address is down, one of another address, a 421, a home that went away (it waits 10 seconds for that), plain HTTP named by an https server for a home, a room and a region; the certificate of a client; servers known for the hybrid; answers of every wrong shape.
- `calls.cpp`: what a whole `Client` does when a connection breaks, falls silent or is taken over: a write goes once over HTTP and a WebSocket and a read goes on, a call on the road that was left gets its answer, a file that left whole goes once, a callback that destroys its client, an upload the game stopped, inputs to a server that reads nothing, a client that ends in the middle of an upload or a wait, a sign in that a sign out overtook, a wait in line whose first answer got lost, and a change over UDP that nobody told of. Then networks that let a connection open and swallow what goes on it: UDP, big datagrams only, the WebSocket of an upload and of a download, a room and the one after it, WebTransport and its next try, a module that takes nothing but UDP and six calls to it that have no way at all, a slow way that isn't blocked, a client that is left while a road opens, calls that go on meanwhile with three threads and with one, a file whose answer isn't held back, realtime behind a server that ends every connection, its way back to UDP and the ping there, and a UDP that dies after its first packets every time. Also a connection refused to one module only, the question of a new road, and a write whose connection ends before it left while its module takes no HTTP. `rest_ms` makes the minute of a connection short. `ONLY=name` runs one of them.

### `tests/tls_group.cpp` — which key exchange did a connection agree on

Reaches inside the library (`net.hpp`, `tls.hpp`, `webtransport.hpp`). The e2e test `test_native_tls` runs it against `openssl s_server` instances that accept only some groups or versions, and checks the printed text.

Usage: `ansekai_tls_group tls <host> <port> <ca pem file or -> [twice]` or `ansekai_tls_group quic <host> <port> <ca pem file or -> <path> [twice]`. The ca `insecure` means `insecure_tls` (skip certificate check; only for a server on this machine). `-` means the built-in roots. Prints the group (for example `X25519MLKEM768`, `x25519`, `TLS 1.2`), plus ` resumed` or ` full` when `twice` is given; or `FAILED <why>` and returns 1. With fewer than 5 arguments prints usage and returns 2.

#### `main`
- Reads the CA file if given, builds `ansekai::tls::Config(ca, insecure, 5000)`.
- Mode `quic`: loops 1 or 2 rounds (twice means the second session comes back with the ticket of the first). Each round creates `ansekai::wt::Transport(config, 5000)` and calls `open(host, port, path, error)`. Then three threads at once ask whether the server is there, a hundred times, and all of them have to hear it, so the path has to be one of the modules. If twice it sleeps 300 ms (the session ticket comes in a packet right after the handshake and the reader thread takes it meanwhile). On the last round prints `transport.group()` and (when twice) `resumed()` -> `resumed` / `full`. Then `close()`. Returns 0.
- Mode `tls`: loops 1 or 2 rounds. Each creates a `net::Socket` and `tls::Session`, `socket.connect(host, port, 5000, error)` and `session.handshake(host, port, error)`. It sends `GET / HTTP/1.1` with `Connection: close`, calls `session.stop_waiting()` and then polls `session.receive` up to 30 times with 10 ms sleeps until it returns `net::kClosed` (tickets come with or right after the answer and are read with it). On the last round prints `group()` and, for twice, `resumed()`.
Note: `argv[5]` is the path for quic but `twice` for tls; with `quic` the optional `twice` is `argv[6]`.

## Settings, constants and limits

| Name | Value | Meaning |
|---|---|---|
| project version | 1.4.1 | SDK version, passed as `ANSEKAI_SDK_VERSION` |
| `CMAKE_CXX_STANDARD` | 20 | required, no extensions |
| `ANSEKAI_SHARED` | ON | shared library; OFF for static (iOS, consoles) |
| `ANSEKAI_EXAMPLES` | ON | build examples and tests |
| Mbed TLS | 3.6.7 | TLS/crypto, user config `src/mbedtls/config.h` |
| nlohmann_json | 3.12.0 | JSON |
| mlkem-native | 2.0.0 | ML-KEM post-quantum |
| ngtcp2 / nghttp3 | 1.25.0 / 1.18.0 | QUIC / HTTP/3 |
| picotls | commit 1ecbc754... | TLS 1.3 for QUIC on Mbed TLS |
| `PTLS_HAVE_LOG` | 0 | picotls log off (not thread safe) |
| `MLK_CONFIG_FILE` | "mlkem_config.h" | config of mlkem-native |
| `ANSEKAI_TEST_BLOCKED_PORTS` | env, comma list | ports whose `connect` is refused |
| `ANSEKAI_TEST_UDP_FROM` | env, IPv4 | local address a UDP socket binds to before connect |
| `ANSEKAI_TEST_UDP_LOSS` | env, like 0.25 | share of received UDP datagrams dropped |
| `.slow` host suffix | - | `getaddrinfo` sleeps 20 s then `EAI_AGAIN` |
| netfault rand seed | 12345 | repeatable loss |
| dns.c timeout | 1500 ms, pass if under 4.0 s, give up at 15 s | |
| smoke.c timeout | 8000 ms | wait_for up to about 20 s |
| links.c timeout | 5000 ms | call wait 15 s |
| live.c timeout | 4000 ms, "after" wait 60 s | |
| rooms.c timeout | 8000 ms | |
| files.c timeout | 10000 ms, wait 60 s, `threads = 1` | |
| sync.c timeout | 8000 ms; 30 frames/s; max speed 6; wall at 4.5 | |
| files.c big file | 3 MiB + 17 = 3145745 bytes | |
| exit codes | 0 ok, 1 failed, 2 usage | for all programs (siv returns 1 for zero vectors) |

## Things that bite

- Callbacks run only inside `ansekai_poll`. Every example must keep polling while it waits; a program that sleeps without polling never hears anything. In `sync.c` there are two clients, so both must be polled (`poll_both`).
- The examples are tests of the backend, not stand-alone demos: they expect templates (`native_duel`, `native_pair`), a world with a wall at x=4.5, a published `tr` content with the word `Oyna`, and storage/data modules set to a specific protocol. Without the e2e setup they fail.
- `ansekai_files` uses `threads = 1` on purpose, so cancel tests are deterministic. Do not raise it.
- Some usage lines are shorter than the real argument list (`rooms.c`, `files.c`); the code is the truth.
- Test programs that reach inside the library (`tls_group`, `siv`, `storage`) compile library sources directly. The four `ansekai_test_*` take the whole `sources` list. If you rename a source file or add a dependency to `src/tls.cpp`, `src/net.cpp`, `src/webtransport.cpp`, `src/pico.cpp`, `src/kem.cpp`, `src/siv.cpp` or `src/storage.cpp`, update the file lists in `CMakeLists.txt` for these executables too, otherwise the link fails.
- `netfault` only works on Linux with `LD_PRELOAD` and only overrides `getaddrinfo`, `connect` and `recv`.
- The nghttp3 `check` target patch and the picotls glue rewrite are text replaces of upstream files; changing a version of ngtcp2/nghttp3/picotls needs a configure test.
- Hidden symbols: a new exported C function must also be in `src/exports.map` (Linux) and the header's export macro, or a shared build will not show it (unclear: the exact contents of `exports.map` were not part of this chunk).
- Many examples build JSON with `snprintf` and parse it with `strstr`; this is fine for tests but not a pattern for games (no escaping).
- The temp file leak in `storage.cpp` on failure and unclosed `fopen` handles in `files.c` are harmless in a short test run.

## How to change it

1. Add a new example/test program that talks to a server: create `examples/<name>.c`, add `<name>` to the `foreach(example smoke rooms live links files sync)` list in `CMakeLists.txt`, follow the pattern (`pause_ms`, `heard`, a wait helper that polls, `failed`, print `ok`), and add a `test_native_<name>` function in `Ansekai/backend/tests/e2e/native.py` that runs `build/ansekai_<name>`.
2. Add a test that needs the library's internals: write `tests/<name>.cpp`, add an `add_executable` with the needed `src/*.cpp` files and `target_include_directories(... "${CMAKE_CURRENT_SOURCE_DIR}/src")` inside `if(ANSEKAI_EXAMPLES)`, link only what those sources need (as `ansekai_siv` does with `mbedcrypto`).
3. Add a new network fault: edit `tests/netfault.c`, add an override of the libc function with the `static real` / `dlsym(RTLD_NEXT, ...)` pattern, read a new `ANSEKAI_TEST_*` environment variable, and set it in the `env` of the `subprocess.run` call in `test_native_faults`.
4. Add a new library source file: create `src/<name>.cpp`, add it to the `sources` list in `CMakeLists.txt`, and, if a test links sources directly, add it there too.
5. Update a third-party library: change the URL and `URL_HASH` in its `FetchContent_Declare`, reconfigure, and re-run the e2e native tests, especially `test_native_tls` and `test_native_links` (webtransport).
