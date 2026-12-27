# native-core — part 1: the wire protocol, the public C header and the C API glue

## What this part is

Ansekai is a game backend: a server (or a network of servers) that gives games accounts, a database, rooms, files and more. Tsunagi is the io_uring network engine under the server (it is not part of this SDK). The native SDK (repo Ansekai-Native) is the client side written in C++20. It has one public door: a plain C header, `ansekai.h`. Unity, Unreal, Godot and any other engine wrap that header. Inside, the C++ `Client` class (`client.hpp`, `client.cpp`, covered in other parts) does the real work.

This part holds three files. First `PROTOCOL.md`, the written wire protocol: what bytes and JSON the SDK and the server send each other. Second `include/ansekai/ansekai.h`, the C API a game sees. Third `src/capi.cpp`, the thin layer that turns every C function into a call on the C++ `Client`. Words you will meet: a **main** server is the first server of a network, a **node** is another server in the network, the **home** of a game is the one server that holds that game for life, a **room** is a Luau program on a server that runs a match, a lobby or a world, a **module** is a group of calls like `data` or `auth`, a **lane** is a private road a call can have (for example a plugin with its own settings), a **Self packet** is a sealed (encrypted) packet sent over TCP or UDP, a **world** is a level map the room checks moves against, **sync** is the system that shows one player's objects to the others. A **plugin** is Luau code a game owner uploads to the server. Kura is the object store behind file storage.

The most important design rule: calls never block. Each C function returns a request id at once. Network work happens on SDK threads. Answers wait in a queue until the game calls `ansekai_poll`, and only then the callbacks run, on the thread that polls (usually the engine main thread).

## How it works from start to finish

```
game thread                      SDK threads                      server
-----------                      -----------                      ------
ansekai_options_init
ansekai_create  ------------->   Client built (reads saved session)
ansekai_login(cb) -> id  ---->   worker thread sends HTTP/WS/UDP -->  answer
   (returns at once)             answer put in a queue    <--------
ansekai_poll  ------------->     takes the queue, runs cb(user, result)
ansekai_destroy
```

1. The game fills `ansekai_options` (always through `ansekai_options_init`), then calls `ansekai_create`. It gets a client or NULL.
2. Every call (`ansekai_call`, `ansekai_login`, `ansekai_upload`...) goes through a helper in `capi.cpp`. The helper checks arguments, builds a JSON object, wraps the C callback in a C++ callback (`adapt`) and calls the matching `Client` method. A returned `0` always means "could not start, the callback will never run".
3. Later the game calls `ansekai_poll` every frame. That runs finished callbacks.
4. Realtime changes, room events and session changes also arrive through `ansekai_poll`.
5. `ansekai_destroy` ends the client, a callback may call it too.

The wire protocol (summarized below, section "The wire protocol") says what the SDK threads actually send.

## The wire protocol (summary of PROTOCOL.md)

PROTOCOL.md is version 1. It covers HTTP, the WebSocket, WebTransport, TCP and UDP "Self", and rooms over all of them. Rule written in it: a change to the protocol changes that page first, the Web SDK and the native SDK follow it.

### A call

A call is a method of a module, like `data.set`, plus a JSON object of parameters. Over HTTP each method has a path:

| Method | Verb | Path |
| --- | --- | --- |
| `auth.register`, `auth.login`, `auth.guest`, `auth.google`, `auth.upgrade`, `auth.forgot`, `auth.reset`, `auth.verify`, `auth.email`, `auth.confirm`, `auth.logout` | POST | `/api/players/<register, login, guest, google, upgrade, forgot, reset, verify, email, confirm, logout>` |
| `auth.me` | GET | `/api/players/me` |
| `data.get`, `data.list`, `data.set`, `data.delete`, `data.increment` | POST | `/api/data/<action>` |
| `realtime.get`, `realtime.list`, `realtime.set`, `realtime.delete`, `realtime.sync` | POST | `/api/realtime/<action>` |
| `plugins.call` | POST | `/api/plugins/call` |
| `storage.info`, `storage.list`, `storage.url`, `storage.update`, `storage.delete` | POST | `/api/storage/<action>` |
| `cache.get`, `cache.set`, `cache.delete`, `cache.increment` | POST | `/api/cache/<action>` |
| `rooms.current`, `rooms.match`, `rooms.cancel`, `rooms.create`, `rooms.list`, `rooms.regions`, `rooms.join` | POST | `/api/rooms/<action>` |

A POST body is the JSON parameters with `Content-Type: application/json` (an empty object when none). A GET has no body. Every request carries the header `X-Ansekai-Key` (the game key, it names the game, it is not a secret) and, once signed in, `Authorization: Bearer <token>`.

### The answer

Status below 400 is success and the body is the JSON answer. Status 400 or more has a body like `{ "error": "rate_limited", "retryAfter": 3 }`. Error codes the game can act on: `not_signed_in`, `token_expired`, `key_not_found`, `email_taken`, `sdk_disabled`, `rate_limited` (with `retryAfter` in seconds). A body without `error` means `server_error`. Errors made by the SDK itself (never reached the server) have status 0: `network_error`, `timeout`, `certificate_error`, `tls_error`, `unknown_method`.

Three headers can come with any answer:

| Header | Meaning |
| --- | --- |
| `X-Ansekai-Protocol` | The connection the module wants: `http`, `websocket`, `webtransport`, `tcp` or `udp`. Next calls of that module move there if the SDK can reach it. A call that cannot move still works where it is |
| `X-Ansekai-Browser` | Only with tcp or udp: what a browser client takes instead (`webtransport`, `websocket`, or both with commas). A native client that can reach TCP and UDP ignores it |
| `X-Ansekai-Lane` | The call has its own road (like a plugin with own settings). Its next calls take that road and its protocol |

### The session

`google` takes `{ "idToken" }`. `register`, `login`, `guest` and `google` answer `{ "token", "player", "expiresAt" }`. `player` is `{ "id", "email", "guest", "verified" }`; `email` is null for a guest; `verified` is true once the player proved the email; `expiresAt` is null for a session that never ends. The SDK keeps the session on the device and sends the token with every call. `upgrade` takes `{ "email", "password" }` or `{ "idToken" }` and answers `{ "player" }`: the guest keeps its id and token. `me` answers `{ "player" }`. A call that gets `not_signed_in` or `token_expired` ends the session on the device. `logout` ends it on the device first and tells the server after, so it works offline. `me` with nobody signed in answers `{ "player": null }` without asking the server.

Codes by mail, for a game that connected a mail account in the panel. Without one that can send now the answer is `503` with `mail_off`. `locale` picks the language of the mail and can be left out. The letters of a code count without spaces and in any case.

| Method | Takes | Answers |
| --- | --- | --- |
| `forgot` | `{ "email", "locale" }`, no session | `{ "ticket" }`, the same for an email nobody has |
| `reset` | `{ "ticket", "code", "password" }`, no session | `{}`, every session of the player is over |
| `verify` | `{ "locale" }` | `{ "ticket" }` |
| `email` | `{ "email", "password", "locale" }` | `{ "ticket", "currentCode" }`; with `currentCode` true the address of the account got a code too |
| `confirm` | `{ "ticket", "code", "currentCode" }`, after `verify` or `email` | `{ "player" }`, this session goes on; after a change of the email the others are over |

A wrong code is `wrong_code`. After five of them, when it is too old or once it was used, a ticket is `code_expired`.

### The home of a game

A network has many servers and each game lives on one of them for life. The SDK is given one address and asks it at every start: `GET /api/network/home` with `X-Ansekai-Key`, answer `{ "home": "https://n1.example.com" }`. Every call goes to the home. An empty home (the server holds the game itself) or a `404` (an older server without networks) means the given address. The SDK keeps the home on the device together with the given address; a home of another address is dropped. The answer of the given address always replaces the kept home; the kept one is used only while there is no answer (3 seconds at most). A server that does not hold the game answers `421` with `{ "home": "<address>" }`; the SDK moves there and repeats the call once, but only the given address and the current home are heard. If a home cannot be reached, the given address is asked again (at most once in 10 seconds) and the call is repeated once when the game lives somewhere else now. Names on different domains are fine, but a game given over https takes only https addresses, for homes, rooms (`url`) and region probes alike.

### Content

Texts and remote config the panel published come over HTTP only, with the game key and no token: `GET /api/content?language=tr-TR` with optional `If-None-Match`. Answer: `{ "version", "language", "texts": {...}, "config": {...} }`. The server picks the same language, then its base (`tr`), then any of that base, then the default. A text missing in a language holds the default one. The answer has an `ETag`; the SDK keeps it with the body in the session file and sends it next time; `304` with no body means the kept version is current. A device language `tr_TR` is read as its base. `404` with `no_content` means nothing was published.

### WebSocket

A module that asks for `websocket` gets its own socket, and the Realtime Database always hears changes on one. Opened at the home of the game: `GET /api/socket?key=<game key>&module=<module or lane>` with `Upgrade: websocket`, version 13. The key is in the address because browsers cannot add headers to a WebSocket. A refusal is an ordinary answer (like 401 `invalid_key`). The socket is `wss` when the server is `https`.

Every message is one JSON text. A call: `{ "id": 7, "method": "data.set", "params": {...}, "token": "..." }` (`token` left out when signed out). The reply has the same id: `{ "id": 7, "reply": { "status": 200, "body": {...}, "protocol": "http", "lane": "..." } }`. `protocol`, `browser` and `lane` mean what the headers mean. The server runs messages of one socket one at a time, in order. A message with `event` is a change the server pushes: `{ "event": "realtime", "path", "value", "deleted", "revision" }`. Client frames are masked (WebSocket standard); both sides answer a ping with a pong, the SDK also while the game sends nothing: the server pings a quiet socket and closes one it hears nothing from.

Hearing the Realtime Database uses three methods that exist only on an open connection:

| Method | Params | Answer |
| --- | --- | --- |
| `realtime.subscribe` | `{ path }` | first page `{ entries, next, revision }`, then every change at and under the path |
| `realtime.unsubscribe` | `{ path }` | `{}` |
| `realtime.ping` | `{}` | `{ revision }` |

An entry is `{ path, value, version, updatedAt, access }`. `next` continues with `realtime.list` `{ path, after: next }`, null on the last page. The empty path hears the whole game. A change can come twice: the SDK drops one whose `revision` is not newer than the last seen for that path. A pushed change can be lost, so the SDK pings every 20 seconds; if the revision is not the one it knows, it calls `realtime.sync` `{ since }` and gets `{ revision, reset, changes }`. `reset` means too much was missed and the SDK subscribes to every path again. After sign in or sign out it does the same (what a client may hear depends on who it is). A broken socket is reopened after 1 second, then waits twice as long each time up to 30 seconds, with a random part so a returning server is not hit by all clients at once.

### Rooms

Room calls need a signed-in player and always go over HTTP. The room itself is reached on a socket of its own.

| Call | Body | Answer |
| --- | --- | --- |
| `rooms.match` | `{ template, region? }` | `{ waiting, region }` |
| `rooms.current` | `{}` | `{ room, waiting }` (newest open room code or null) |
| `rooms.cancel` | `{}` | `{ waiting, was }` |
| `rooms.create` | `{ template, region?, data? }` | `{ room }` (only for templates that let players open rooms) |
| `rooms.list` | `{ template?, region? }` | `{ rooms }` |
| `rooms.regions` | `{}` | `{ regions: [{ name, probe }], default }` (probe: server to ping, empty is the home, null cannot be pinged) |
| `rooms.join` | `{ room }` | `{ ticket, url, room, webtransport }` |

A room object is `{ id, template, region, tickRate, players, maxPlayers, closesIn, url, connection }`. Waiting in line means asking `rooms.current` every second until a new room appears; a line that forgot the player (`waiting` false) takes `rooms.match` again. With no region the SDK pings the probes of the first 32 `rooms.regions` and takes the fastest (`GET /api/network/ping` once to open the connection, then best of three).

The socket of a room: `rooms.join` gives a short-lived ticket. The socket opens `GET /api/socket?ticket=<ticket>` at `url` (or at the home when `url` is empty). First message is `hello`; the room hears join and answers `{ room, players }`. A room speaks JSON in text frames or the binary format in binary frames; the client picks by the frames it sends. In JSON a call is `{ id, type, data }`, the reply `{ id, reply: { status, body } }`. Events:

| Event | Fields |
| --- | --- |
| `room.message` | `data` (what the room code sent) |
| `room.state` | `set`, `removed`, `full`, `time` (a full one replaces everything) |
| `room.ping` | `time`, `rtt` (room clock in seconds since 1970 and last round trip, null at first) |
| `room.closed` | `reason`, `result` |
| `room.kicked` | none |

Types a client sends: `hello`, `message` (answers 202 when taken), `pong` with `{ time }`, `leave`. The client answers every ping at once; the room measures round trip from it. The room clock is `time + rtt / 2` at the moment the ping came; the SDK moves its estimate one fifth of the way with each ping so a late packet does not make it jump.

### The binary format

A binary frame is one packet; its first byte says what it is.

| Byte | Packet | Then |
| --- | --- | --- |
| `0x81` | call | varint id, text type, value data |
| `0x82` | input | value (a message nobody waits for) |
| `0x83` | ack | varint seq |
| `0x84` | pong | f64 time |
| `0x85` | move | varint object, varint epoch, varint seq, f64 room time, ten f32 (position, rotation x y z w, velocity) |
| `0x91` | reply | varint id, varint status, value body |
| `0x92` | event | text name, value data |
| `0x93` | state | varint seq, byte full, f64 time, new names, set values, removed names |
| `0x94` | ping | f64 time, f64 rtt (NaN when unknown) |
| `0x95` | snapshot | f64 time, byte full, varint total when full, varint count, then per object varint id and ten f32 |

A value starts with a tag: 0 nil, 1 false, 2 true, 3 int (zigzag varint: `n*2` for zero and up, `-n*2-1` below), 4 float (f64), 5 text (varint length), 6 list (length), 7 map (count, then text keys and values), 8 vector (three f32). Numbers are little endian. Nesting stops at 32 levels. JSON has no vector, so SDKs write `{ "$v": [x, y, z] }`. A state packet names a key once (new names: count, then `varint id, text name`; set values: count then `varint id, value`; removed: count of ids). A full state forgets every name before. A state with a seq not newer than the last is old and dropped. A message the code sends goes through JSON on the server, so a vector inside it arrives as `{ x, y, z }`; only the state keeps vectors.

### Synced objects

In the binary format a player can make objects every client sees the same. `sync.spawn` data: `prefab`, `data` (JSON up to 1 KB), `shape` (`kind` capsule/sphere/box, `radius`, `height`, `size`, `center`), `maxSpeed`, `step`, `skin`, `position`, `rotation`; reply `{ object }`. What the room checks with (shape, speed, step and skin of each `prefab`) is set in the panel for the template of the room; the values a client sends only count on servers up to Ansekai 1.18. `sync.despawn` `{ object }` removes an own object. Limits: 8 objects per player, 256 per room. The owner sends a `0x85` move packet every frame (even standing still); the room sends others a snapshot with every object that moved. Events `sync.spawned` (`object`, `owner`, `prefab`, `data`, `position`, `rotation`) and `sync.despawned` (`object`) go to everyone; a client that says hello gets every object.

Because UDP can lose events: once a second a snapshot is full (every object but the player's own, `total` tells how many in all its parts). A client that got all parts drops objects the room does not have; one that missed a part drops nothing. A client seeing an unknown object in a snapshot asks `sync.list` (at most once a second); a call is asked again until its reply comes. Moves of an older epoch that keep coming 0.5 seconds after a correction (or two round trips) bring the same correction again.

In a room with a world the room checks each move: through a wall, inside one, faster than `maxSpeed`, or a jump. Such a move is taken back with `sync.correction` to the owner (`object`, `epoch`, `seq`, where the object is). Its epoch goes up by one; the client sends next moves with that epoch from that place; the room drops moves of an older epoch. (The rules live in docs/worlds.md of Ansekai.)

A world may have dynamic objects (a ball, a door). The room moves them with physics; they arrive as `sync.spawned` with `authority` `"server"`, empty `owner` and the `key` the editor gave. A player whose object touches a dynamic one holds it: everyone gets `sync.authority` (`object`, `owner`, `epoch`, position). The holder moves it with `0x85` at that epoch, and the room checks it with the shape of the object. A second after the last touch, or when another player takes it, a new `sync.authority` gives it to the server (`owner` null) or another player, and the client draws it from snapshots again.

### TCP and UDP Self

A module or room template can ask for `tcp` or `udp`. Its packets are sealed with a key the client gets over TLS; the server refuses to give one over plain HTTP. `POST /api/link/session` `{ "module": "data" }` (module or lane) or `POST /api/rooms/link` `{ "ticket" }` (room). Answer: `{ sessionId (32 hex), key (hex), encryption, keyExchange, mode, tcpPort, udpPort }`. Both need `X-Ansekai-Key`. The link goes to the same host on `tcpPort` or `udpPort`.

ML-KEM (post-quantum key exchange): a module or template can ask `ml_kem_512`, `ml_kem_768` or `ml_kem_1024` on top of TLS. The client makes a fresh key pair of that level and sends its raw public key in hex as `publicKey` in the same request. The answer then also has `ciphertext`; the client opens it with the private key and gets a 32-byte secret. The link key is `HKDF-SHA256(key = secret, salt = the key in the answer, info = "ansekai link key")`, 32 bytes. A request without a public key or with another level gets `400 { "error": "invalid_public_key", "keyExchange": "ml_kem_768" }`; the client retries with the right one. A room names its key exchange in `room.connection.keyExchange`.

| Encryption | Key | Cipher |
| --- | --- | --- |
| `chacha20_poly1305` | 32 bytes | ChaCha20-Poly1305 |
| `aes_256_gcm` | 32 bytes | AES-256-GCM |
| `aes_128_gcm` | 16 bytes | AES-128-GCM |
| `aria_256_gcm` | 32 bytes | ARIA-256-GCM |
| `aes_256_gcm_siv`, `aes_128_gcm_siv` | 32, 16 bytes | AES-GCM-SIV (RFC 8452) |

The key may be longer than needed; its first bytes are the key.

A packet is: header (version 1 byte = 1, session id 16 bytes, counter 8 bytes big endian), sealed part (kind 1 byte, id 4 bytes big endian, body), tag 16 bytes. The header is authenticated by the tag but not hidden. The nonce is 12 bytes: `00 00 00 00` + counter for client packets, `01 00 00 00` + counter for server packets. Each side counts from 1 and takes a counter once: one it saw, or one 64 or more behind the newest, is dropped, so a resent packet is sealed again with the next counter.

| Kind | Sender | Body |
| --- | --- | --- |
| 1 request | client | a call `{ method, params, token }` or a room binary packet |
| 2 response | server | `{ status, body, protocol, lane }` or the room reply packet |
| 3 push | server | a change or event: JSON text, or a room packet when first byte is 0x80 or more |
| 4 probe | server | 16 hex characters, to an address that has not proved itself |
| 5 probe back | client | the probe body, sent back from the address it went to, id 0 |

Over TCP each packet goes after its length (4 bytes big endian); the server takes frames up to 16 KB. Over UDP a packet is one datagram, never split, so a call that does not fit in about 1400 bytes goes over HTTP. UDP may lose a request or response: the client resends every 250 ms, sealed again, and the server answers the same id again without running the call twice. Over UDP anyone can fake an address, so the server sends freely only to an address that proved to be the client's (the one that asked over TLS, one a TCP link came from, or one that sent a probe back). A packet from another address (a phone that left Wi-Fi) gets a probe; until it returns, that address gets at most three times the bytes it sent (like QUIC). A client sends the probe back at once; one that does not still works but slower. The server keeps the last four proven addresses. A room over a link speaks like on its socket (binary: request body is the call packet, response is the reply packet; JSON: `{ method: <type>, params: { data } }`). Inputs and pongs are requests nobody waits for. The server forgets a session quiet for 5 minutes. The realtime module pings every 5 seconds over UDP and every 20 over others. A UDP link with no answer in the timeout is gone; the client opens a new session when needed.

### WebTransport

A module or template can ask `webtransport`: HTTP/3 over QUIC on UDP, TLS 1.3 inside QUIC, ALPN `h3`. It needs an `https` server. A client with no session within 4 seconds takes the WebSocket and tries again a minute later. `GET /api/link/webtransport` gives `{ "webtransport": { "port": 4102, "certificateHash": "<64 hex>" or null } }` (null when the server has none); a room join gives the same object. The session is an extended CONNECT with `:protocol` = `webtransport` to paths `/api/webtransport?key=<game key>&module=<module>` (modules) or `/api/rooms/webtransport?ticket=<ticket>` (room). A refused session answers 401, 403, 404 or 503 and nothing more. After 200 the client opens one bidirectional stream starting with varint `0x41` and the id of the CONNECT stream; everything that must arrive goes on it both ways, each packet after its length as a QUIC varint. A datagram starts with the varint of the CONNECT stream id divided by 4. Modules speak the WebSocket JSON on the stream. A room speaks only binary: calls, replies, events on the stream; state and pings in datagrams when they fit. The client sends inputs, pongs and `0x83` acks as datagrams up to 1000 bytes (bigger goes on the stream). Because a state datagram can be lost, the client acks the `seq` of every state it took, and the room sends what changed since the newest acked. `certificateHash` is for a browser that pins a short-lived certificate; a native client checks the certificate like HTTPS. The server drops a connection quiet for 30 seconds; the client keeps it alive every 10.

### TLS

The server address is `https` in production. Keys for TCP and UDP only leave over TLS. A developer machine may use `http`, or `https` with a certificate the SDK is told to trust.

## Files

### `PROTOCOL.md` — the written wire protocol

A markdown page, not code. It is summarized in full above. Sections in source order: A call, The answer, The session, The home of a game, Content, WebSocket (with Hearing the Realtime Database), Rooms (socket of a room, binary format, synced objects), TCP and UDP Self (ML-KEM, A packet), WebTransport, TLS. Who reads it: the native SDK (`http.cpp`, `websocket.cpp`, `link.cpp`, `webtransport.cpp`, `rooms.cpp`, `realtime.cpp`, `wire.cpp`) and the Web SDK. Rule: change it first, then the code.

### `include/ansekai/ansekai.h` — the public C API

One header, pure C, safe to include from C++ (it has `extern "C"`). Everything below is declared here and defined in `src/capi.cpp`.

#### `ANSEKAI_API` (macro)
Marks exported functions. When `ANSEKAI_SHARED` is defined: on Windows `__declspec(dllexport)` while building (`ANSEKAI_BUILDING`) and `dllimport` for users; elsewhere `visibility("default")`. Without `ANSEKAI_SHARED` it is empty (static library). The build also uses `exports.map` to limit symbols.

#### `ansekai_client` (opaque struct)
A handle to one client. The game only holds a pointer. Defined in `capi.cpp` as a wrapper around `std::shared_ptr<Client>`.

#### `ansekai_options` (struct)
What a client starts with. Fields: `size` (set by init, used for versioning), `url` (server address like `https://ansekai.dev`), `game_key`, `storage_path` (a file for the session and the home; NULL keeps them in memory), `timeout_ms` (one call, default 10000), `threads` (calls that may wait on the network at once, default 3), `ca_pem` (extra trusted roots in PEM), `insecure_tls` (1 skips the certificate check for localhost, the addresses 127.x and ::1 only; other hosts always checked), `sdk` (name of an engine plugin wrapping this SDK, like "godot"; the server refuses it while the game has it off; NULL means "native"). Fill it after `ansekai_options_init` so fields added later keep their defaults.

#### `ansekai_result` (struct)
How a call ended. `request` (the id the call returned), `status` (HTTP status, 0 when no answer), `error` (code or NULL on success), `retry_after` (seconds, with "rate_limited"), `body` (JSON, "null" when none), `protocol` (the connection the module asks for; empty when the current one is right), `body_size` (bytes in body; a file read into memory may hold zeros, so use this and not strlen). Strings live until the callback returns; copy what you need.
Without an answer `status` is 0 and the code says how far the call came: `network_error` means no server ran it, `connection_lost` means it left and the connection broke before the answer, `timeout` means no answer came in time. After the last two the server may have run the call, so a game reads what is there before it repeats a write.

#### `ansekai_callback` (typedef)
`void (*)(void *user, const ansekai_result *result)`. `user` is the pointer the game passed with the call.

#### `ansekai_version`
Returns the SDK version text (like "1.1.0"). Value comes from the CMake project version (`ANSEKAI_SDK_VERSION` define in `CMakeLists.txt`).

#### `ansekai_options_init`
Zero-fills the options and sets defaults.

#### `ansekai_create`
Makes a client for one game; NULL when url or key is missing. A saved session is read at once.

#### `ansekai_destroy`
Stops the client. Waiting calls are dropped without callbacks, uploads, downloads and waits in line stop at once, and one call already on the network has 3 seconds to end (less when `timeout_ms` is less). It may be called inside a callback: no other callback runs then.

#### `ansekai_poll`
Runs callbacks of ended calls on the calling thread. Returns how many ran. This is the only place callbacks run.

#### `ansekai_call`
Calls any method of a module (like "data.set" with `{"key":"level","value":3}`). `params` is a JSON object or NULL. The token goes along by itself. Returns 0 when it cannot start (callback never runs).

#### `ansekai_register`, `ansekai_login`, `ansekai_guest`, `ansekai_upgrade`, `ansekai_google`, `ansekai_upgrade_google`, `ansekai_logout`, `ansekai_me`
Shortcuts for the `auth.*` methods. Register and login take email and password; guest needs the game to have guests on; upgrade gives the device's guest an email and password and keeps its id and saved data; google takes the Google ID token (the game needs Google on and the client ID in the panel); upgrade_google does the upgrade with Google; logout removes the player from the device even when the server cannot be reached; me asks who is signed in (`{"player":null}` when nobody) and keeps the player it gets on the device, so an email that was proven on another device shows in `ansekai_player` too.

#### `ansekai_forgot_password`, `ansekai_reset_password`
For a player who forgot the password, no session is needed. The first takes the email and a language and its body is `{"ticket"}`; the answer is the same for an email nobody has. The second takes that ticket, the code of the mail and the new password. Every session of the player ends with it and nobody is signed in, so the game calls `ansekai_login` after it. `language` is one like "tr" or "en-US": a text that starts with "tr" gives a Turkish mail, NULL and everything else an English one. Errors: "mail_off" while the game has no mail account in the panel that can send, "wrong_code", "code_expired" after five wrong codes or when the ticket is too old.

#### `ansekai_verify_email`, `ansekai_change_email`, `ansekai_confirm_email`
For the signed in player. Verify mails a code to the email of the account, its body is `{"ticket"}`. Change takes the new email, the password that proves who asks and a language, its body is `{"ticket", "currentCode"}`: the new address gets a code, and with `"currentCode": true` the address the account has now got one of its own. Confirm finishes either of the two with the ticket and the code, `current_code` is the one of the old address or NULL. Its body is `{"player"}` with `verified` true, the session goes on, and the session listener hears `ANSEKAI_UPGRADED`. After a change of the email every other session of the player ends.

#### `ansekai_cancel`
Stops a call by the id it returned; its callback runs with "aborted" through `ansekai_poll`. One still waiting in line never goes out. One already on the network may have run on the server; its answer is dropped. Uploads, downloads and a wait in line stop for real.

#### `ansekai_content`
Gets the texts and remote config the panel published. NULL or "" language is the default. The device keeps the last version, so on "unchanged" or no network the kept one returns without error. Error "no_content" while nothing is published. No player needs to be signed in.

#### `ansekai_session_reason` (enum)
`ANSEKAI_SIGNED_IN` = 1, `ANSEKAI_SIGNED_OUT` = 2, `ANSEKAI_SESSION_ENDED` = 3 (server ended it, error "not_signed_in" or "token_expired"), `ANSEKAI_UPGRADED` = 4 (the guest got an email or Google, or the player proved or changed the email, and stays the same player).

#### `ansekai_session_change` (struct) and `ansekai_session_callback`
`reason`, `player` (JSON or NULL), `error` (only for SESSION_ENDED). The callback is `void (*)(void *user, const ansekai_session_change *)`.

#### `ansekai_on_session`
One listener at a time; a new one replaces the old; NULL stops it. Fires through `ansekai_poll`.

#### `ansekai_change` (struct) and `ansekai_change_callback`
A Realtime Database value that changed: `subscription`, `path`, `value` (JSON, "null" if deleted), `deleted`, `revision` (int64, goes up on every change of the path).

#### `ansekai_subscribe` / `ansekai_unsubscribe`
Subscribe hears what is at a path now and every change under it (empty path hears the whole game). The client keeps a WebSocket open while anything is heard, reconnects and catches up. Returns a subscription id or 0. Unsubscribe stops it; a change already waiting in the client is not delivered.

#### `ansekai_room_event_type` (enum)
`ANSEKAI_ROOM_JOINED` = 1, `MESSAGE` = 2, `STATE` = 3, `CLOSED` = 4, `KICKED` = 5, `LOST` = 6 (connection dropped, room did not end), `FAILED` = 7 (join failed, `error` says why), `SYNC_SPAWNED` = 8, `SYNC_DESPAWNED` = 9, `SYNC_CORRECTED` = 10, `SYNC_AUTHORITY` = 11. Data shapes are written next to each constant in the header; they match the protocol events above.

#### `ansekai_room_event` (struct) and `ansekai_room_callback`
`room` (the handle from `ansekai_join`), `type`, `data` (JSON text), `error` (only with FAILED).

#### `ansekai_match`
Waits in line for a room of a template. The answer comes when matching opened one; its body is the room; join it then. NULL or empty region means the fastest region. A wait holds one thread of the client (so `threads` limits how many waits plus calls run at once).

#### `ansekai_assigned_callback` / `ansekai_on_assigned`
Hear when code of the game (like a plugin calling `ansekai.rooms.create` with the player) sends this player to a room. The client asks every 2 seconds while a listener is set. The callback gets the room JSON; join with its "id". NULL stops it.

#### `ansekai_cancel_match`
Stops every wait in line of this client; those calls end with "aborted".

#### `ansekai_join`
Joins an open room by id; returns a room handle or 0. `binary` 1 uses the binary format (smaller, has vectors); 0 uses JSON. In JSON a vector is `{"$v":[x,y,z]}`.

#### `ansekai_room_send`
Sends JSON to the room code (heard in `ansekai.on("message")`). The callback says when the room took it.

#### `ansekai_room_input`
Same without waiting for anything, for every-frame inputs. Returns 0 when the room is gone.

#### `ansekai_room_leave`
Leaves the room; the room code hears leave; the handle stops working.

#### `ansekai_room_protocol`
Returns "websocket", "webtransport", "tcp" or "udp"; NULL for a gone room.

#### `ansekai_room_time`
The room clock in seconds since 1970 (same as `ansekai.room.time()` in the room code); 0 for a gone room.

#### `ansekai_room_ping`
Round trip in seconds; negative before it is measured.

#### `ansekai_room_render_time`
The moment others are drawn at: room time minus `delay` (0.1 when delay is 0 or less). Draw others at this time from a timeline and send it with a shot so the room checks the shot against the same moment.

#### `ansekai_shape_kind` (enum)
`ANSEKAI_SHAPE_CAPSULE` = 0, `SPHERE` = 1, `BOX` = 2.

#### `ansekai_sync_options` (struct)
`size`, `prefab`, `data` (JSON up to 1 KB), `shape`, `radius` (0.4), `height` (1, the straight part of a capsule), `box[3]` (1x1x1), `center[3]` (0), `max_speed` (0 means no speed check), `step` (0.3, stairs this high are not walls), `skin` (0.08), `position[3]`, `rotation[4]` (x, y, z, w). Defaults are set by `ansekai_sync_options_init`. From `shape` to `skin` the fields only count on servers up to Ansekai 1.18: newer ones check with what the template of the room says for the `prefab`, set in the panel. The SDK keeps sending them for the older servers.

#### `ansekai_sync_options_init`
Sets those defaults.

#### `ansekai_sync_spawn` / `ansekai_sync_despawn`
Make an object this player moves (answer body `{"object": number}`) or take one away (others hear SYNC_DESPAWNED).

#### `ansekai_sync_move`
Gives the current place of an own object every frame, no waiting. `velocity` may be NULL. Returns 0 for an object that is not its own or a gone room.

#### `ansekai_sync_sample`
Where an object of another player was at a room time, blended between snapshots; use with `ansekai_room_render_time`. Returns 0 before the first snapshot.

#### `ansekai_room_state`
Writes everything the code wrote with `ansekai.room.state` as one JSON object into a buffer, like `ansekai_player`.

#### `ansekai_timeline` and its functions
`ansekai_timeline_create(count, kept_seconds)`, `_destroy`, `_push(time, values)`, `_sample(time, angles, out)`, `_clear`. Snapshots of numbers by room time (x, y, z, turn of another player). A timeline belongs to the thread that uses it; it needs no client. `kept_seconds` of snapshots stay behind the newest (1 when it is 0 or less). Pushing one older than the newest puts it in place; one with a time or a number that is not finite is left out. Bit i of `angles` marks number i as an angle in radians that turns the short way around. Sample returns 0 while there is no snapshot or when the time is no number.

#### `ansekai_upload`, `ansekai_upload_file`, `ansekai_download`, `ansekai_download_file`
File storage. Bytes follow the storage module: a WebSocket of their own or a WebTransport stream, HTTPS otherwise. Other storage calls (`storage.list`, `info`, `update`, `delete`, `url`) go through `ansekai_call`. `options` is JSON or NULL: `{"name","access","folder","contentType"}`; with `"id"` the bytes replace that file and its id stays. Upload copies the bytes before returning. Upload_file reads from disk a piece at a time, never whole; the name is the file name unless options say otherwise. Download reads into memory (`body`, `body_size`; `offset` and `length` read a part, length 0 reads to the end). Download_file writes to `path.part` first and moves it to `path` only when all bytes are there; a download broken by the network or stopped by the game keeps `path.part` and `path.part.etag` so the next download to the same path resumes; a changed file starts again. Other failures leave nothing. The body is `{"path","size"}`.

#### `ansekai_transfer_progress`
Returns 1 while a transfer runs, 0 when ended or never was; fills `done` and `total` (0 total while unknown).

#### `ansekai_cancel_transfer`
Same as `ansekai_cancel`.

#### `ansekai_protocol`
The connection a module uses now ("http", "websocket", "webtransport", "tcp", "udp").

#### `ansekai_player`
Writes the signed-in player JSON (no server ask) into a buffer. Returns the size needed including the closing zero, or 0 if nobody is signed in. Call once with a NULL buffer to learn the size.

### `src/capi.cpp` — the C API implemented on top of the C++ `Client`

Every function is a thin wrapper: check pointers, convert strings and JSON, call `Client`, catch every exception (a C++ exception must never cross into C) and return 0 / NULL / nothing. The file includes `client.hpp` and `timeline.hpp`.

#### `ansekai_client` (struct definition)
Holds `std::shared_ptr<Client> client`. `ansekai_poll` takes a copy for as long as it runs, so a callback that destroys the client frees this struct at once and the `Client` when the poll is over.

#### `has` (two templates, in an anonymous namespace)
Private. Tells if a field of the options struct lies inside the `size` the game filled. This is the version trick: an old game compiled with an older, smaller struct only sets the fields it knew; newer fields are not read, so they keep defaults. One overload for `ansekai_sync_options`, one for `ansekai_options`. Math: end of the field = offset + sizeof(Field), compared with `options->size`.

#### `text`
Private. `const char*` to `std::string`, NULL becomes empty.

#### `adapt`
Private. Wraps a C callback and user pointer into the C++ `Done` callback. When called it builds an `ansekai_result` on the stack from the C++ `Result` (error NULL when empty) and calls the C callback. The strings are borrowed from the `Result`, so they live only during the callback. A NULL callback becomes a no-op: the call still runs, nobody hears the answer. Used by every call function.

#### `start`
Private. The common path for calls: returns 0 if the client is missing, else `Client::call(method, params, session, adapt(...))` inside try/catch. `Session` tells the client whether the answer changes the login (see below).

#### `account`
Private. Builds `{"email","password"}` JSON from C strings.

#### `ansekai_version`
Returns `ANSEKAI_SDK_VERSION` (compile definition from CMake).

#### `ansekai_options_init`
Ignores NULL. `memset` zero, sets `size = sizeof(*options)`, `timeout_ms = 10000`, `threads = 3`.

#### `ansekai_create`
Refuses NULL and a struct smaller than the offset of `storage_path` (so `size`, `url` and `game_key` must at least exist). Copies each field only if `has(...)` says the game knew it; `timeout_ms` and `threads` are used only when above 0; `sdk` only when non-empty. Builds `ansekai::Options` and `Client`. If `client->problem()` is not empty (the `Client` constructor sets it to `invalid_url`, `invalid_key`, or the TLS setup error) it returns NULL and the client is freed. Any exception gives NULL. Called by the engine wrappers and every example in `examples/`.

#### `ansekai_destroy`
`Client::close()` so no callback runs anymore, then `delete client` (NULL is fine). The `Client` goes with its last holder: here, or at the end of the `ansekai_poll` this was called in.

#### `ansekai_poll`
Holds the `Client` with a copy of the shared pointer and calls `Client::poll()` inside try/catch; returns the count of callbacks run. An exception thrown by a callback of the game ends this poll with 0, the callbacks behind it run in the next one.

#### `ansekai_call`
Parses `params` with `json::parse(..., allow_exceptions = false)`. Refuses a NULL method, unparsable JSON or a JSON that is not an object. Chooses the `Session` role by method name: `auth.register`, `auth.login`, `auth.guest`, `auth.google` are `Start`; `auth.upgrade` and `auth.confirm` are `Upgrade`; `auth.logout` is `End`; `auth.me` is `Me`; anything else `None`. This is why a generic call to `auth.login` still saves the session just as `ansekai_login` does. Then `start(...)`.

#### `ansekai_register`, `ansekai_login`, `ansekai_guest`, `ansekai_upgrade`, `ansekai_google`, `ansekai_upgrade_google`, `ansekai_logout`, `ansekai_me`
Each calls `start` with a fixed method name, params (`account(...)` for email calls, `{"idToken": ...}` for Google, empty object for guest/logout/me) and a session role: register, login, guest and google use `Start`; both upgrades use `Upgrade` (`ansekai_upgrade_google` uses the method `auth.upgrade` with `idToken`, per the protocol); logout `End`; me `Me`. NULL email, password or token become empty strings (the server then answers with an error).

#### `ansekai_forgot_password`, `ansekai_reset_password`, `ansekai_verify_email`, `ansekai_change_email`, `ansekai_confirm_email`
Each calls `start` with its method (`auth.forgot`, `auth.reset`, `auth.verify`, `auth.email`, `auth.confirm`). The language goes as `locale`; change builds its params with `account(...)` and adds it. The first four use the role `None`, they change nothing of the session here. Confirm uses `Upgrade`: the player of the session is replaced and the session goes on, like after an upgrade. Every NULL becomes an empty string, so a NULL language is English and a NULL `current_code` says that none was asked for.

#### `ansekai_on_session`
Sets or clears the session listener. The C++ listener turns `SessionChange` into the C struct (`player` and `error` are NULL when empty) and calls the C callback. Exceptions while setting the listener are swallowed (the try/catch does not wrap the game callback itself, which runs later inside `ansekai_poll`).

#### `ansekai_subscribe`
Needs a callback (NULL gives 0). Calls `Client::realtime().subscribe(path, lambda)`, the lambda builds an `ansekai_change` and calls the C callback (`deleted` as 1/0). Returns the subscription id.

#### `ansekai_unsubscribe`
Calls `realtime().unsubscribe(id)`; ignores errors.

#### `ansekai_protocol`
Returns one of five static strings, so the game may keep the pointer. Unknown values and errors map to "http".

#### `parsed` and `copy_out` (private, second anonymous namespace)
`parsed(text)` parses JSON, NULL text means `null`; returns nothing for broken JSON so broken input is refused before anything goes out. `copy_out(text, buffer, size)` copies at most `size - 1` bytes plus a zero and always returns `text.size() + 1`, so the caller can size a buffer.

#### `ansekai_content`
Calls `Client::content(language, adapt(...))`.

#### `ansekai_match`
Needs a template name. Calls `Client::match(template, region, done)`.

#### `ansekai_cancel_match`
Calls `Client::cancel_matches()`, which only raises a counter.

#### `ansekai_join`
Needs a room id. Calls `Client::join(id, binary != 0, lambda)`; the lambda builds an `ansekai_room_event` (error NULL when empty) and calls the C callback; a NULL callback makes it a no-op. Returns the handle.

#### `ansekai_room_send`
Parses `message` as JSON (broken or NULL-client gives 0) and calls `Client::room_send(room, value, done)`. Note a NULL `message` is read as JSON `null` and goes out.

#### `ansekai_sync_options_init`
Zero-fills, then sets `size`, capsule shape, radius 0.4, height 1, box 1x1x1, step 0.3, skin 0.08 and rotation w = 1 (identity).

#### `ansekai_sync_spawn`
Refuses NULL options or options too small to include `rotation` (the last field). Builds the spawn JSON: `shape` (`kind` from a table capsule/sphere/box, an out-of-range shape becomes capsule; `radius`, `height`, `size`, `center`), `maxSpeed`, `step`, `skin`, `position`, `rotation`, and `prefab` if set. `data` is parsed as JSON; broken JSON makes the call return 0. Calls `Client::sync_spawn`. The names match the `sync.spawn` data in PROTOCOL.md.

#### `ansekai_sync_despawn`
Calls `Client::sync_despawn(room, object, done)`.

#### `ansekai_sync_move`
Needs position and rotation. Looks up `Client::room(room)` and calls `move(object, position, rotation, velocity or zero)`. Returns 1 or 0.

#### `ansekai_sync_sample`
Looks up the room and calls `sample(object, time, position, rotation, velocity or a throwaway)`. Returns 1 or 0.

#### `ansekai_room_input`
Parses JSON, looks up the room, calls `input(value)`; 1 or 0.

#### `ansekai_room_leave`
Calls `Client::leave(room)`.

#### `ansekai_room_protocol`
Gets the room; NULL when gone. Maps its protocol to one of four static strings (anything else is "websocket").

#### `ansekai_room_time`, `ansekai_room_render_time`, `ansekai_room_ping`
Time: `server_time()` or 0.0 for a gone room. Render time: `server_time()` minus delay (0.1 if delay is not above 0), 0.0 for a gone room. Ping: `ping()` or -1.0.

#### `ansekai_room_state`
Calls `copy_out(room->state_json(), buffer, size)`, 0 for a gone room.

#### `ansekai_player`
Gets `Client::player()`. Empty or "null" gives 0. Otherwise copies like `copy_out` (the code is written out again) and returns the text length + 1 (the whole text, even if the buffer was too small).

#### `file_options`, `from_disk`, `type_of`, `send_file` (private, third anonymous namespace)
`file_options`: JSON options; NULL means an empty object; nothing when the options are not an object. `from_disk`: opens the file with `fopen`, measures it with `std::filesystem::file_size`, returns a `http::Source` with `size`, a `read` function (`fread`) and a `rewind` function (`fseek` to start); the FILE is shared so it stays open as long as the upload and closes at the end; returns NULL when the file cannot be opened or measured. `type_of`: guesses a content type from the lowercased file ending (png, jpg, jpeg, webp, gif, json, txt, ogg, mp3, wav, mp4), else `application/octet-stream`; the server stores it and returns it on downloads. `send_file`: calls `Client::upload(source, options, done)`.

#### `ansekai_upload`
Needs object options and data unless size is 0. Copies the bytes into a shared `std::string`, builds a `Source` over it (with an offset counter for `read`, reset by `rewind`; a rewind is used when the request must be sent again, like after a redirect), then `send_file`.

#### `ansekai_upload_file`
Fills `name` (file name of path) when neither `name` nor `id` is in options, and `contentType` via `type_of` when missing. Then `send_file(from_disk(path), ...)`. A missing file gives 0.

#### `ansekai_download`
Calls `Client::download(id, offset, length, "", done)`; an empty path means into memory.

#### `ansekai_download_file`
Needs a non-empty path. Calls `Client::download(id, 0, 0, path, done)`.

#### `ansekai_transfer_progress`
Calls `Client::progress(request, moved, whole)`; always writes both outputs (0 when not running) and returns 1 or 0.

#### `ansekai_cancel_transfer` and `ansekai_cancel`
Both call `Client::cancel(request)`; they are the same.

#### `ansekai_timeline` (struct definition)
Wraps `ansekai::Timeline`.

#### `ansekai_timeline_create`, `_destroy`, `_push`, `_sample`, `_clear`
Create refuses count 0 and catches exceptions. Destroy deletes. Push and sample refuse NULL arguments; sample returns 1 or 0. Clear empties it. No thread safety: one thread per timeline.

#### `ansekai_on_assigned`
Sets or clears the assigned-room listener on `Client::on_assigned`. The lambda passes the room JSON string to the C callback. In `Client` the poll only asks while a player token exists, and the listener does not fire again for the same room id it last reported.

## Settings, constants and limits

| Name | Value | Meaning |
| --- | --- | --- |
| `timeout_ms` default | 10000 | time for one call |
| `threads` default | 3 | calls that may wait on the network at once (a match wait holds one) |
| `insecure_tls` | 1 or 0 | skips cert check only for localhost, 127.x and ::1 |
| sync defaults | radius 0.4, height 1, box 1x1x1, step 0.3, skin 0.08, rotation (0,0,0,1) | set by `ansekai_sync_options_init` |
| `ansekai_on_assigned` poll | 2 seconds | how often the client asks for an assigned room |
| Realtime ping | 20 s | WebSocket revision check |
| Reconnect | 1 s, doubled up to 30 s, plus random | broken WebSocket |
| `sync.spawn` data | 1 KB max, 8 objects per player, 256 per room | from PROTOCOL.md |
| Binary nesting | 32 levels | value depth |
| UDP request size | about 1400 bytes | bigger goes over HTTP |
| UDP resend | every 250 ms | request retry |
| TCP frame | up to 16 KB | server limit |
| WebTransport datagram | 1000 bytes | bigger goes on the stream |
| WebTransport wait | 4 s then WebSocket; keepalive 10 s; server drops at 30 s | |
| Link session quiet | 5 minutes | server forgets the session |
| Pings over links | 5 s on UDP, 20 s on other | realtime module |
| `ANSEKAI_SDK_VERSION` | project version in CMake | returned by `ansekai_version` |

## Things that bite

- The `size` field is the version door. Always call `ansekai_options_init` / `ansekai_sync_options_init` first. A game that sets `size` by hand wrongly will have fields ignored. `ansekai_create` needs at least up to the `storage_path` offset. `ansekai_sync_spawn` needs the struct to reach `rotation`.
- New fields in `ansekai_options` and `ansekai_sync_options` must be added at the end only, and read in `capi.cpp` with `has(...)`. Reordering breaks old binaries.
- Strings in `ansekai_result`, change structs and room events are borrowed. They die when the callback returns. Copy them.
- All callbacks run inside `ansekai_poll`, never from SDK threads. If the game never polls, it never hears anything.
- A return of 0 from a call means no callback will ever come. Do not wait for it.
- `ansekai_cancel` runs the callback with "aborted" (still through poll). A call already on the network may have run on the server.
- `ansekai_call` picks the session role by method name. A new auth-like method that changes the session must be added there, or the session will not be saved.
- No exception may cross into C. Every function whose work can throw runs inside `guarded(otherwise, work)` or its own try/catch and gives what it gives for a client that is gone.
- `ansekai_room_send` with a NULL message sends JSON `null` (parsed treats NULL as `null`), it is not refused.
- `ansekai_destroy` while a callback is running on another thread is the game's mistake: poll and destroy belong to the same thread. Inside a callback it is fine, the client ends when the poll does.
- `connection_lost` and `timeout` don't say that nothing happened. A game that sends `data.increment` again after them may add twice.
- `ansekai_player` and `ansekai_room_state` return the size needed, including the zero. A return bigger than `size` means the text was cut.
- `ansekai_room_protocol` and `ansekai_protocol` return static strings. `ansekai_protocol` maps unknown to "http" but `ansekai_room_protocol` maps unknown to "websocket".
- A download to `path` leaves `path.part` and `path.part.etag` on a network break. Do not delete them if you want resume.
- PROTOCOL.md is the contract. If you change the wire in code, change the page first.

## How to change it

1. Add a new C function (for example a new call shortcut). Declare it in `include/ansekai/ansekai.h` with `ANSEKAI_API` and a comment in the same style. Define it in `src/capi.cpp`: check `client && client->client`, build a `json` and call `start(client, "module.method", params, Session::None, callback, user)`. No change is needed in `src/exports.map`: it exports every symbol that matches `ansekai_*` and hides the rest. Add a line to `CHANGELOG.md` under Unreleased, and ask before bumping any version. Update the examples or the engine wrappers if needed.
2. Add a field to `ansekai_options`. Append it at the end of the struct in `ansekai.h`, set its default in `ansekai_options_init` if not zero, and read it in `ansekai_create` inside `if (has(options, &options->new_field))`. Add the member to `ansekai::Options` in `client.hpp` and use it in `client.cpp`.
3. Add a field to the sync spawn options. Append to `ansekai_sync_options`, set the default in `ansekai_sync_options_init`, add it to the `spawn` JSON in `ansekai_sync_spawn` (guard with `has` if it is not the last old field). The server side must understand it first (see PROTOCOL.md, Synced objects).
4. Add a new room event type. Add a constant to `ansekai_room_event_type` at the end (value 12 and up), document its data shape, and make `Client`/`rooms.cpp` raise a `RoomEvent` with the same number; `ansekai_join` already passes `static_cast<int>(type)`.
5. Change the protocol. Edit `PROTOCOL.md` first, then the transport files (`http.cpp`, `websocket.cpp`, `link.cpp`, `webtransport.cpp`, `rooms.cpp`, `wire.cpp`) and the Web SDK, then the Native tests.
