# ARCHITECTURE of native-core

Module: the C++20 client library with a C API (repo Ansekai-Native, `SDKs/native`): `include/ansekai/ansekai.h`, `src/*`, `PROTOCOL.md`. Detailed entries for every symbol are in the part files; the index is [README.md](../guide/en/native-core/README.md). Turkish: [ARCHITECTURE.tr.md](ARCHITECTURE.tr.md).

Words: Ansekai = the game backend; Tsunagi = its io_uring network engine (server side, not here); Kura = object store; Kumi = visual/Luau scripting; main = central server; node = regional server; home = the node that holds a game; room = a live match; plugin = server Luau script; link = TCP/UDP connection carrying Self packets; world / sync = physics sync of objects.

## Parts and how they talk

```
game / engine wrapper
   | ansekai_* (ansekai.h)                         part 1
   v
capi.cpp  --adapt callbacks-->  Client (client.cpp)  part 2
                                  |  jobs_ queue -> worker threads
        +--------------+----------+-----------+--------------+
        v              v                      v              v
  http::Pool      Road (road.hpp)          Realtime        Room (rooms.cpp)
  (http.cpp)      ws::Socket | wt::Transport | link::Link   uses a Road
        |              |                      |              |
        v              v                      v              v
   net::Socket    tls::Session           kem + Sealer     wire::Writer/Reader
                  (picotls 1.3 | Mbed TLS 1.2)   (siv, link.cpp)
   Storage (file)   Timeline (blending)
```

- `Client` is the only object a game owns. It owns the `http::Pool` of each worker, the lanes (roads), `Storage`, `Realtime` and the rooms.
- Everything that must reach the game goes through `Client::later` and the `finished_` queue, so it runs inside `ansekai_poll`.
- `Road` is the common interface of `ws::Socket`, `wt::Transport` and `link::Link`.

## Main data flows

Normal call:

```
ansekai_login(cb) -> start -> Client::call -> Job in jobs_ -> returns request id
worker: run -> locate (GET /api/network/home, once per start) -> send
   road open for this module? yes -> over_road (ws / wt / tcp / udp)
                              no  -> over_http -> exchange -> Pool::send
   exchange: 421 = move home, 503 busy = retry (kBusyTries), >=400 = error
   no answer: again only when it never left whole or is in kTwice, else connection_lost or timeout
   follow: hint headers (x-ansekai-protocol, -lane, -browser, -files) -> open a lane later
   after: session change (login, logout, expired) -> Storage + Realtime
          the player alone changed (upgrade, confirm, a newer one from me) -> Storage
   finish -> finished_ queue, then the wish for the road the module asked for (own_wish or an opener thread)
game: ansekai_poll -> cb(user, result)
```

A code by mail:

```
ansekai_forgot_password -> auth.forgot (no session)  <- {"ticket"}
   player types the code -> ansekai_reset_password -> auth.reset ; every session ends, the game calls ansekai_login
ansekai_verify_email / ansekai_change_email -> auth.verify / auth.email (session)  <- {"ticket"} / {"ticket", "currentCode"}
   player types the code -> ansekai_confirm_email -> auth.confirm, role Upgrade: the player changes, the token stays, event Upgraded
```

The language goes along as `locale`. The server makes and checks tickets and codes, the SDK carries them and saves neither.

Opening a Self link:

```
kem::generate -> HTTPS call (/api/link/session or /api/rooms/link) with public key
 -> answer: ciphertext + key -> kem::decapsulate -> kem::derive (HKDF) -> 32 byte key
 -> link::session_of -> Link(udp, session) -> open -> listen -> call / request
```

Joining a room: `rooms.join` (ticket) -> open socket (link, WebTransport, or WebSocket; where nobody is heard in 4 s the WebSocket takes over with a new ticket, and what rests goes behind it) -> `Room::attach` -> `hello` -> events and state go to `emit` -> `client_.later` -> game poll.

Realtime: `subscribe` starts a thread; `connect`, `watch` each path, ping every 20 s (5 s on UDP), pushes arrive through `Realtime::push`, `deliver` dedupes by revision.

## State and where it lives

- Memory: `Client` fields (jobs_, finished_, lanes, session, home, `failed_`), `Realtime` (its listeners with what each one heard, `known_` per path), `Room` (replies_, state, `Timeline` per object, clock offset), connection pools. Nothing is shared between clients.
- Files: `Storage` keeps one small JSON file with keys `home` (with the address it belongs to), `session`, `content` and `hybrid` (the servers that agreed on X25519MLKEM768). It is rewritten whole on every `set`: a new file with a random name and mode 0600 (non-Windows) takes the place of the old one. Downloads leave `path.part` and `path.part.etag` for resume.
- Database: none. The server holds all data. TLS tickets are kept in memory in `tls::Config`.

## Threads and locks

- Game thread: calls the C API and `ansekai_poll`. All callbacks run here.
- Worker threads: `Options.threads` (default 3, clamped 1..16), each with its own `http::Pool` (a `Pool` is for one thread). A match wait holds one worker.
- `Realtime` thread (`loop`), a reader thread per `ws::Socket`, `wt::Transport` and `link::Link`.
- Locks: `lanes_mutex_` and `state_` in `Client`; the `Realtime` lock; `io_` in `ws::Socket` (TLS cannot read and write from two threads); `state.mutex` in `wt::Transport`; a mutex in `Storage`; Mbed TLS uses its own mutexes (`mbedtls/threading_alt.h`).
- The game thread never waits for the network: sockets don't block, what they don't take now stays in a `net::Outbox` and the reader thread sends it on; inputs that pile up are left out, the oldest first.
- Every wait ends with a `net::Stop`: files, roads that open and the realtime thread stop with the client at once, a call over HTTP has 3 seconds.
- A road another one took over from is retired: the calls on it get their answers and the last one closes it.
- Rules: close roads OUTSIDE `lanes_mutex_` and `state_`; copy callbacks and listeners under the lock and call them outside; never hold the Realtime lock or `io_` while waiting on the network; call `shutdown` not `close` from a reader callback.

## How it fails and recovers

- Bad URL, key or TLS setup: `problem_` is set and every call returns 0 (no callback comes).
- `Result.status == 0` means no answer; errors such as `network_error`, `connection_lost`, `timeout`, `aborted`, `certificate_error` come as codes.
- A call without an answer: `network_error` never left whole, no server ran it. `connection_lost` and `timeout` may have run. Only the first kind and calls that change nothing (`kTwice` in `client.cpp`) go again by themselves, an upload whose last byte left never does.
- A road quiet for 40 s is asked for a sign of life before a write goes on it, a pooled HTTP connection that quiet isn't given a write at all.
- Home: the given address is asked at every start (3 s at most when a home is known) and again when the home does not answer, not more than once in 10 s. While it gives no answer the known home stays. 421 of the current home moves it. 503 `busy` is retried 3 times with a random wait.
- A new road carries no call before the server answered on it once (`Client::answered`, `first_wait`: 2 s, up to 5 s when opening it was slow). Until then the calls go over HTTP or the road that stands in.
- A road that didn't open or fell silent under a call rests for 60 s (`Options::rest_ms`), noted by protocol: in `failed_` when the network let nothing through (every module, and rooms), in `Lane::failed` when the server refused it to one module or it fell silent under a call of one. `ways_of` gives the order: the wish, then the browser modes or the WebSocket. What rests goes last and is only tried when nothing else opens. WebTransport is no exception, it is tried again after its minute. A road that falls silent again and again soon after it opened rests twice as long each time, up to 15 minutes.
- A call its module refused on this connection parks beside the queue until one road opened for all of them, or until its `timeout_ms` is over. Workers keep one of them free for other calls, an opener thread (`kOpeners`) opens the road otherwise.
- Realtime reconnects with backoff 1 s up to 30 s plus jitter and then catches up with `realtime.sync`. Every way a connection ends counts, and the wait starts over only after one that carried a subscription for 10 s (`kSteady`).
- A call that hears `network_error` never leaves: a road that broke or was given up drops its queue (`Outbox::drop`), its close sends nothing of it.
- A UDP request is resent every 250 ms; a timeout during which nothing at all was heard ends the link and a new one is opened. The same silence on another road moves new calls off it.
- TLS 1.3 refused: close, reconnect with TLS 1.2 (Mbed TLS), but not for a server that is known for the hybrid: that ends with `tls_error`.
- An answer or a packet of the wrong shape: the call ends with `server_error`, a pushed message is left out, a round of `Realtime` starts again. No exception leaves a thread of the SDK or a C function.
- A resumed download uses `.part` and `.part.etag`.

## Security boundaries

- Trusts: the built-in roots (`roots.hpp`, from `third_party/cacert.pem`) or `ca_pem` given by the game; the server it is pointed at after the certificate check.
- Checks: certificate chain, that the certificate is one for servers, and the handshake signature; `insecure_tls` skips the chain only for this machine (`net::loopback`: localhost, 127.0.0.0/8, ::1; the handshake signature is still checked); every address a server names (home, room `url`, region probe) goes through `Client::address_of`: an https game never goes down to http; a server that took X25519MLKEM768 once is never taken without it; Self packets carry a 16 byte tag, a bad tag or a counter that came before is dropped silently; `Sec-WebSocket-Accept` is verified; server frames must be unmasked, client frames masked; size limits (HTTP head 64 KiB, body 64 MiB, WebSocket and WebTransport message 16 MiB, TCP frame from server 1 MiB, wire depth 32, JSON depth 300, 32 regions pinged); sizes are compared before anything is added to them; `wire::Reader` throws `Broken` on bad data and handlers catch it.
- The token goes in `Authorization`; the game key in `X-Ansekai-Key`.
- JSON of a server is read with `fields.hpp` (`read_json`, `text_of`, `whole_of`, ...), where a missing field or one of another type gives a fallback.

## Performance limits

| Item | Value |
|---|---|
| default timeout / threads | 10000 ms / 3 (max 16) |
| UDP packet | 1400 bytes (bigger goes over HTTP) |
| TCP frame | 16 KiB |
| WebTransport datagram | 1000 bytes (bigger on the stream) |
| WebTransport windows | stream 1 MiB, connection 4 MiB; idle 30 s, keep-alive 10 s |
| file pieces | 16 KiB (WebSocket), 64 KiB (WebTransport) |
| sync | 8 objects per player, 256 per room, `sync.list` once per second |

More in "Settings, constants and limits" of each part.

## How it is tested

Tests live in the `native-tests` module ([../tests/ARCHITECTURE.md](../tests/ARCHITECTURE.md)): `tests/siv.cpp` (SIV), `tests/storage.cpp` (Storage), `tests/timeline.c` (Timeline through the C API), `tests/tls_group.cpp` (key exchange group), `tests/netfault.c` (DNS and UDP loss faults), and the programs in `examples/` run against a real server by `Ansekai/backend/tests/e2e/native.py`. `tests/wire.cpp`, `tests/http.cpp`, `tests/roads.cpp` (link and WebSocket), `tests/client.cpp` (homes, joins, certificates, answers of the wrong shape) and `tests/calls.cpp` (what goes again when a connection breaks, a network that takes nothing, a client that ends in the middle) run against a small server of the tests themselves.

## How to add / change

1. New C function: declare in `ansekai.h` with `ANSEKAI_API`, define in `capi.cpp` (check `client && client->client`, build json, `start(...)`). `exports.map` exports all `ansekai_*`. Add a `CHANGELOG.md` line; ask before bumping a version.
2. New server method: one line in `kRoutes` in `client.cpp`; a new auth method that changes the session must also be known to `ansekai_call` so the session is saved.
3. New option: append at the end of `ansekai_options`, default in `ansekai_options_init`, read with `has(...)` in `ansekai_create`, add to `Options`.
4. New road kind: implement `Road`, open it in `open_lane`, add the name in `exchange` and `send`, decide in `follow`.
5. New room event or packet: constant in `rooms.hpp` / `wire.hpp`, handle in `Room::event` / `Room::bytes`, change the server and the Web SDK, edit `PROTOCOL.md` first.
6. New cipher, ML-KEM level, limit or TLS group: see "How to change it" in parts 3, 5 and 6.
7. Any wire change: `PROTOCOL.md` first, then code, the Web SDK and tests.
