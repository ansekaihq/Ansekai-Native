# ARCHITECTURE of native-tests

Module: build file, examples and tests of the native SDK (repo Ansekai-Native, `SDKs/native`). Detailed entries for every file are in [guide/en/native-tests/part-1.md](../guide/en/native-tests/part-1.md); the index is [README.md](../guide/en/native-tests/README.md). Turkish: [ARCHITECTURE.tr.md](ARCHITECTURE.tr.md).

## Parts and how they talk

```
CMakeLists.txt ---- FetchContent --> mbedtls, nlohmann_json, mlkem-native, ngtcp2, nghttp3, picotls
      |  (cmake/no_check.cmake patches nghttp3)
      v
 ansekai_quic (static)   ansekai_mlkem (static)   roots.cpp (generated from third_party/cacert.pem)
      \                       |                      /
       +--------- libansekai (src/*.cpp) ----------+
                        ^
   examples/*.c --------+  (public C API only)
   tests/timeline.c ----+
   tests/netfault.c  (separate .so, LD_PRELOAD)
   tests/siv.cpp + src/siv.cpp         (no library, internals)
   tests/storage.cpp + src/storage.cpp (no library, internals)
   tests/tls_group.cpp + tls/pico/net/kem/fields/webtransport.cpp (internals)
   tests/{wire,http,roads,client,calls}.cpp --> ansekai_inside (static: src/*.cpp + tests/server.cpp)
```

Driver: `Ansekai/backend/tests/e2e/native.py` starts a real server and runs the built programs. CI (`.github/workflows/build.yml`) builds on several platforms and runs `ansekai_timeline`, `ansekai_storage` and the five `ansekai_test_*` programs (not on Android and iOS, and only the first on Windows).

## Main data flows

End-to-end run of an example:

```
native.py --args(url, game key, email, password, ca, ...)--> ansekai_<name>
ansekai_<name>: ansekai_create -> ansekai_call(...) -> loop { ansekai_poll; sleep 5 ms; check flag }
                       |                                   ^ callbacks run here
                       v
                  Ansekai server
ansekai_<name> prints "ok" (exit 0) | "FAILED <step>" (exit 1) | usage (exit 2)
native.py checks output and exit code
```

Fault run (Linux):

```
LD_PRELOAD=libansekai_netfault.so ansekai_dns http://server.slow:PORT key
  getaddrinfo("*.slow") -> sleep 20 s -> EAI_AGAIN     (call must end "timeout" in <= 4.0 s)
  connect(port in ANSEKAI_TEST_BLOCKED_PORTS)  -> ECONNREFUSED
  recv on UDP with ANSEKAI_TEST_UDP_LOSS=0.25  -> drops datagrams (rand_r seed 12345)
```

Build flow: configure downloads pinned archives, patches nghttp3, rewrites the picotls glue of ngtcp2 to the Mbed TLS backend, generates `roots.cpp`, then builds `ansekai` (shared or static) and, if `ANSEKAI_EXAMPLES`, the programs.

## State and where it lives

- Memory: each program keeps globals (`client`, `last`, answer structs) and helper buffers; nothing persists after exit.
- Files: `smoke.c` keeps a session in the storage file given as argument (deleted at start); `files.c` writes `level.bin`, `level.copy`, `resume.bin` and `.part` / `.part.etag` side files in a given folder; `storage.cpp` makes a temp folder `ansekai-storage-<pid>`, `client.cpp` one named `ansekai-client-<pid>`; the build writes `build/generated/` (`roots.cpp`, `ngtcp2_crypto_mbedtls.c`).
- Database: none in this module. The server it talks to holds the data.

## Threads and locks

- The test programs poll from one thread. `files.c` sets `threads = 1` so calls wait in one line and cancel tests are deterministic.
- `tls_group.cpp` in `quic` mode relies on a reader thread inside `wt::Transport`; it sleeps 300 ms so the session ticket is read.
- Mbed TLS locks through the SDK's own mutexes (`src/mbedtls/config.h`); `PTLS_HAVE_LOG=0` because the picotls log is not thread safe.
- `server.cpp` gives every connection a thread of its own, the answers of a test lock what they share. Its destructor shuts the sockets down and joins them.
- `netfault.c` uses a static seed with `rand_r`; no locks.

## How it fails and recovers

- A failed step prints `FAILED <step>` and returns 1 at once; memory and temp files are not cleaned (test processes exit anyway; `storage.cpp` leaves its temp folder).
- Waits have limits (see below); a timeout is a failure.
- `live.c` tests recovery: sockets are cut by the Python test and the program must hear `"after"` within 60 s.
- Build failures: a changed upstream line breaks `no_check.cmake` (duplicate `check` target) or the picotls text replace.

## Security boundaries

- Trusts: the server it is pointed at; the built-in CA roots unless `ca pem` is given; `insecure_tls` only for a local test server.
- Checks: certificate errors (`smoke.c untrusted` expects `certificate_error`); addresses, sizes, sent again packets and answers of the wrong shape (`wire.cpp`, `http.cpp`, `roads.cpp`, `client.cpp`); that a write goes once and a client ends in time, also on networks that swallow a connection (`calls.cpp`); that nothing leaves a road after its call was told so (`roads.cpp`); forged Self packets are refused (`siv.cpp`); the session file with the player's token is owner-only and never written through a link (`storage.cpp`); key exchange group (`tls_group.cpp`, for example `X25519MLKEM768`); server-side anti-cheat correction (`sync.c`).
- The examples build JSON with `snprintf` and parse with `strstr`: tests only, not a pattern for games.

## Performance limits

| Item | Value |
|---|---|
| dns.c | timeout 1500 ms, pass under 4.0 s, give up at 15 s |
| smoke.c | timeout 8000 ms, wait about 20 s |
| links.c | timeout 5000 ms, call wait 15 s, 6000-character value (bigger than a UDP packet) |
| live.c | timeout 4000 ms, "after" wait 60 s |
| rooms.c | timeout 8000 ms |
| files.c | timeout 10000 ms, wait 60 s, file of 3145745 bytes |
| sync.c | timeout 8000 ms, 30 frames/s |
| netfault | `.slow` lookup sleeps 20 s |

## How it is tested

| Program | Run by |
|---|---|
| `examples/smoke.c` | `test_native_sdk` |
| `examples/rooms.c` | `test_native_rooms` |
| `examples/sync.c` | `test_native_sync` |
| `examples/links.c` | `test_native_links` |
| `examples/dns.c`, `tests/netfault.c` | `test_native_faults` |
| `tests/tls_group.cpp` | `test_native_tls` |
| `examples/files.c` | `test_native_files` |
| `tests/timeline.c` | `test_native_timeline`, CI |
| `tests/siv.cpp` | `test_native_siv` |
| `examples/live.c` | `test_native_reconnect` (unclear: mapping assumed from the function name) |
| `tests/storage.cpp` | CI (non-Windows) |
| `tests/wire.cpp`, `tests/http.cpp`, `tests/roads.cpp`, `tests/client.cpp`, `tests/calls.cpp` | CI (non-Windows) |

## How to add / change

1. New server example: create `examples/<name>.c`, add `<name>` to `foreach(example smoke rooms live links files sync)`, follow the `heard` / wait helper / `failed` / `ok` pattern, add `test_native_<name>` in `native.py`.
2. New inside test: write `tests/<name>.cpp`, add `add_executable` with the needed `src/*.cpp`, include `src`, link only what is needed, inside `if(ANSEKAI_EXAMPLES)`. One that needs most of the library or a server goes into `foreach(test wire http roads client calls)`: it links `ansekai_inside` and may use `tests/server.hpp`.
3. New network fault: add an override in `tests/netfault.c` with `dlsym(RTLD_NEXT, ...)`, read a new `ANSEKAI_TEST_*` variable, set it in `test_native_faults`.
4. New library source: add `src/<name>.cpp` to `sources`; add to test targets that compile sources directly if needed.
5. New exported C function: also `src/exports.map` and the header's export macro (unclear: contents of `exports.map` not read here).
6. Update a dependency: change URL and `URL_HASH` in its `FetchContent_Declare`, reconfigure, re-run `test_native_tls` and `test_native_links`.
