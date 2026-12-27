# The client protocol

What every SDK speaks to an Ansekai server. The Web SDK and the native SDK follow this page, a change to the protocol changes this page first.

Version 1. This page covers HTTP, the connection every SDK starts on, the WebSocket, WebTransport, TCP and UDP Self, and rooms over all of them.

## A call

A call is a method of a module, like `data.set`, with a JSON object of parameters. Over HTTP every method has a path:

| Method | Verb | Path |
| --- | --- | --- |
| `auth.register` | POST | `/api/players/register` |
| `auth.login` | POST | `/api/players/login` |
| `auth.guest` | POST | `/api/players/guest` |
| `auth.google` | POST | `/api/players/google` |
| `auth.upgrade` | POST | `/api/players/upgrade` |
| `auth.forgot` | POST | `/api/players/forgot` |
| `auth.reset` | POST | `/api/players/reset` |
| `auth.verify` | POST | `/api/players/verify` |
| `auth.email` | POST | `/api/players/email` |
| `auth.confirm` | POST | `/api/players/confirm` |
| `auth.logout` | POST | `/api/players/logout` |
| `auth.me` | GET | `/api/players/me` |
| `data.get`, `data.list`, `data.set`, `data.delete`, `data.increment` | POST | `/api/data/<action>` |
| `realtime.get`, `realtime.list`, `realtime.set`, `realtime.delete`, `realtime.sync` | POST | `/api/realtime/<action>` |
| `plugins.call` | POST | `/api/plugins/call` |
| `storage.info`, `storage.list`, `storage.url`, `storage.update`, `storage.delete` | POST | `/api/storage/<action>` |
| `cache.get`, `cache.set`, `cache.delete`, `cache.increment` | POST | `/api/cache/<action>` |
| `rooms.current`, `rooms.match`, `rooms.cancel`, `rooms.create`, `rooms.list`, `rooms.regions`, `rooms.join` | POST | `/api/rooms/<action>` |

A POST carries the parameters as its body with `Content-Type: application/json`, an empty object when there are none. A GET has no body.

Every request carries:

| Header | Value |
| --- | --- |
| `X-Ansekai-Key` | The game key from the SDK page of the panel. It names the game, it is not a secret |
| `Authorization` | `Bearer <token>` once a player is signed in |

## The answer

A status below 400 is a success and its body is the answer, JSON. A status of 400 or more has a body like:

```json
{ "error": "rate_limited", "retryAfter": 3 }
```

`error` is a code the game can act on, like `not_signed_in`, `token_expired`, `key_not_found`, `email_taken`, `sdk_disabled` or `rate_limited`. `retryAfter` comes with `rate_limited`, in seconds. A body without `error` is `server_error`.

Errors without an answer are made by the SDK, with status 0: `network_error`, `connection_lost`, `timeout`, `certificate_error`, `tls_error` and `unknown_method`.

A call that got no answer may have run. An SDK tells the game what it knows: `network_error` is a call that never left whole, so no server ran it, `connection_lost` is one that left before its connection broke, and after a `timeout` nobody knows. An SDK sends a call again by itself only in the first case, after a `421`, a `503` with `busy` or `wrong_connection`, which say that the server didn't run it, or when the call changes nothing, like `data.get`. The same holds for the bytes of a file: an upload whose last byte left isn't sent another way. A connection that was quiet for long, or over which a device slept, may be gone without a word: before a write goes on it the SDK asks for a sign of life, with a ping on a WebSocket and on the others with a message that is a list, whose answer is `invalid_request`.

Three headers can come with any answer:

| Header | Meaning |
| --- | --- |
| `X-Ansekai-Protocol` | The connection the module wants: `http`, `websocket`, `webtransport`, `tcp` or `udp`. The next calls of that module move there when the SDK can reach it, a call that can't move still works where it is |
| `X-Ansekai-Browser` | Only with `tcp` or `udp`: what a client that can't open them takes instead, `webtransport`, `websocket` or both with commas, in the order to try them. A browser follows it, a client that reaches TCP and UDP ignores it. With Only this connection these stay open too |
| `X-Ansekai-Lane` | The call has a road of its own, like a plugin with its own settings. Its next calls take that road and its protocol |

## The session

`google` takes `{ "idToken" }`, the ID token Google gave the game on its platform. `register`, `login`, `guest` and `google` answer `{ "token", "player", "expiresAt" }`. `player` is `{ "id", "email", "guest", "verified" }`, `email` is null for a guest, `verified` is true once the player proved the email, `expiresAt` is null for a session that never ends. The SDK keeps the session on the device and sends the token with every call.

`upgrade` takes `{ "email", "password" }` or `{ "idToken" }` and answers `{ "player" }`, the guest keeps its id and its token. `me` answers `{ "player" }`.

Codes by mail, for a game with a mail account in the panel, else they answer `503` with `mail_off`. `locale` picks the language of the mail and can be left out. Letters of a code count without spaces and in any case:

| Method | Takes | Answers |
| --- | --- | --- |
| `forgot` | `{ "email", "locale" }`, no session | `{ "ticket" }`, the same for an email nobody has |
| `reset` | `{ "ticket", "code", "password" }`, no session | `{}`, every session of the player is over |
| `verify` | `{ "locale" }` | `{ "ticket" }` |
| `email` | `{ "email", "password", "locale" }` | `{ "ticket", "currentCode" }`, with `currentCode` the address of the account got a code too |
| `confirm` | `{ "ticket", "code", "currentCode" }`, after `verify` or `email` | `{ "player" }`, this session goes on. After a change of the email the others are over |

A wrong code is `wrong_code`. After five of them, once it was used or when its time is over a ticket is `code_expired`, an hour after it was asked for. The mail names 30 minutes, the rest is for its way.

A call that gets `not_signed_in` or `token_expired` ends the session on the device. `logout` ends it on the device first and tells the server after, so signing out works without a network. `me` with nobody signed in answers `{ "player": null }` without asking the server.

## The home of a game

A network has many servers and every game lives on one of them for life. The SDK is given one address, the one the game shipped with, and asks it for the home of the game at every start:

```
GET /api/network/home
X-Ansekai-Key: <game key>

{ "home": "https://n1.example.com" }
```

Every call goes to the home. It is empty when the server that was asked holds the game, and an older server without networks answers `404`: the calls then stay on the given address.

The SDK keeps the home on the device together with the given address it belongs to, and drops it when the game comes with another one. At a start the given address has the last word: what it answers replaces the kept home, and only while it doesn't answer, for 3 seconds at most, the calls go to the kept one.

A server that doesn't hold the game answers `421` with `{ "home": "<address>" }`, the SDK moves there and sends the same call once more. Only the given address and the current home are heard, a `421` of a server the game left meanwhile says nothing. A home that can't be reached may be a stale note: the SDK asks the given address again, not more than once in 10 seconds, and tries the call once more when the game lives somewhere else now and the call can go again.

Servers of one network may have names on different domains. An address counts when it is `http` or `https` with a host, a port and a path and nothing else, and a game given over `https` takes only `https` ones. The same holds for the `url` of a room and the `probe` of a region.

## Content

The texts and remote config the panel published come over HTTP alone, with the game key and no token:

```
GET /api/content?language=tr-TR
X-Ansekai-Key: <game key>
If-None-Match: "<etag the device has>"

{ "version": 3, "language": "tr", "texts": { "menu.play": "Oyna" }, "config": { "shop.gems": 120 } }
```

The server picks the same language, then its base like `tr`, then any of that base, then the default one, and a text missing in a language holds the default one. The answer has an `ETag`; the SDK keeps it with the body in the session file and sends it next time, `304` with no body means the kept version is still live. A device language like `tr_TR` is read as its base. `404` with `no_content` means the game published nothing.

## WebSocket

A module that asks for `websocket` gets its own socket, and the Realtime Database always hears changes on one. The SDK opens it at the home of the game:

```
GET /api/socket?key=<game key>&module=<module or lane>
Upgrade: websocket
Sec-WebSocket-Version: 13
```

The key goes in the address because a browser can't add headers to a WebSocket. `module` is the road the socket carries, like `realtime`, `data` or a lane the server named. A refusal is an ordinary answer, like `401` with `{ "error": "invalid_key" }`. The socket is `wss` when the server is `https`.

Every message is one JSON text. A call:

```json
{ "id": 7, "method": "data.set", "params": { "key": "level", "value": 3 }, "token": "<token>" }
```

`token` is left out when nobody is signed in. Its reply carries the same `id`, with what HTTP would answer inside it:

```json
{ "id": 7, "reply": { "status": 200, "body": { "entry": { } }, "protocol": "http", "lane": "plugin:<id of the plugin>" } }
```

`protocol`, `browser` (a list) and `lane` mean what their headers mean over HTTP. The server runs the messages of one socket one at a time, in order, so a client can send several calls without waiting.

A message with `event` is a change the server sends by itself:

```json
{ "event": "realtime", "path": "rooms/1", "value": { "open": true }, "deleted": false, "revision": 42 }
```

Client frames are masked as the WebSocket standard wants. Both sides answer a ping with a pong that carries the same bytes, the SDK also while the game sends nothing: the server pings a quiet socket and closes one it hears nothing from.

### Hearing the Realtime Database

Three methods only exist on a connection that stays open:

| Method | Params | Answer |
| --- | --- | --- |
| `realtime.subscribe` | `{ path }` | The first page of what is there, `{ entries, next, revision }`, and from then on every change at and under the path |
| `realtime.unsubscribe` | `{ path }` | `{}` |
| `realtime.ping` | `{}` | `{ revision }`, the newest change the client may hear |

An entry is `{ path, value, version, updatedAt, access }`. `next` is where `realtime.list` with `{ path, after: next }` continues, null on the last page. The empty path hears the whole game.

A change can come twice, the SDK drops one whose `revision` isn't newer than the last a listener heard for that path. A pushed change can also be lost, so the SDK pings every 20 seconds: it keeps for each path it listens to the revision up to which nothing is missing, from the answer of its `realtime.subscribe` or of the last `realtime.sync`, and when the oldest of them is behind it calls `realtime.sync` with that one in `{ since }` and gets `{ revision, reset, changes }`. `reset` means too much was missed, the SDK subscribes to every path again. After a sign in or a sign out it does the same, what a client may hear depends on who it is. A socket that breaks is opened again after a second, then waits twice as long each time up to 30 seconds, with a random part so a server that comes back isn't hit by every client at once.

## Rooms

A room runs Luau on a server for a match, a lobby or a world. Its calls need a signed in player and always go over HTTP, the room itself is reached on a socket of its own.

| Call | Body | Answer |
| --- | --- | --- |
| `rooms.match` | `{ template, region? }` | `{ waiting, region }`, the player waits in line in that region |
| `rooms.current` | `{}` | `{ room, waiting }`, the newest open room code, matching or the player itself sent the player to, null when none |
| `rooms.cancel` | `{}` | `{ waiting, was }`, the player leaves the line, `was` says if it was in one |
| `rooms.create` | `{ template, region?, data? }` | `{ room }`, only for a template that lets players open rooms |
| `rooms.list` | `{ template?, region? }` | `{ rooms }` |
| `rooms.regions` | `{}` | `{ regions: [{ name, probe }], default }`, a probe is a server to ping, empty is the home of the game, null can't be pinged |
| `rooms.join` | `{ room }` | `{ ticket, url, room, webtransport }` |

A room is `{ id, template, region, tickRate, players, maxPlayers, closesIn, url, connection }`. Waiting in line is asking `rooms.current` every second until a new room comes, a line that forgot the player (`waiting` false) takes `rooms.match` again. Without a region the SDK pings the probes of the first 32 of `rooms.regions` and picks the fastest, `GET /api/network/ping` once to open the connection and the best of three after.

### The socket of a room

`rooms.join` gives a ticket that is good for a short while. The socket opens with it, at `url` when the room runs on another server and at the home of the game when `url` is empty. A `url` that doesn't count like the one of a home ends the join with `invalid_url`, the ticket doesn't leave for it:

```
GET /api/socket?ticket=<ticket>
```

The first message is `hello`, the room then hears join and answers `{ room, players }`. A room speaks JSON in text frames or its binary format in binary frames, the client picks one by the frames it sends.

In JSON a call is `{ id, type, data }` and its reply is `{ id, reply: { status, body } }`, events are texts with an `event`:

| Event | Fields |
| --- | --- |
| `room.message` | `data`, what the code sent with send or broadcast |
| `room.state` | `set`, `removed`, `full`, `time`: what ansekai.room.state changed, a full one replaces everything |
| `room.ping` | `time`, `rtt`: the clock of the room in seconds since 1970 and the last round trip, null at first |
| `room.closed` | `reason`, `result` |
| `room.kicked` | |

The types a client sends are `hello`, `message` (answers 202 when the room took it), `pong` with `{ time }` of the ping it answers, and `leave`. A client answers every ping at once, the room measures the round trip by it. The clock of the room is `time + rtt / 2` at the moment the ping came, the SDK moves its estimate a fifth of the way with every ping so one late packet doesn't make it jump.

### The binary format

A binary frame is one packet, its first byte says what it is:

| Byte | Packet | Then |
| --- | --- | --- |
| `0x81` | call | varint id, text type, value data |
| `0x82` | input | value: a message nobody waits for, for every frame |
| `0x83` | ack | varint seq, only where state may get lost |
| `0x84` | pong | f64 time |
| `0x85` | move | varint object, varint epoch, varint seq, f64 time of the room, ten f32: position, rotation x y z w, velocity |
| `0x91` | reply | varint id, varint status, value body |
| `0x92` | event | text name, value data |
| `0x93` | state | varint seq, byte full, f64 time, the new names, the set values, the removed names |
| `0x94` | ping | f64 time, f64 rtt (NaN when unknown) |
| `0x95` | snapshot | f64 time, byte full, varint total when full, varint count, then for each object varint object and the ten f32 of a move |

A value starts with a tag: 0 nil, 1 false, 2 true, 3 int, 4 float, 5 text, 6 list, 7 map, 8 vector. An int is a zigzag varint (`n * 2` for zero and up, `-n * 2 - 1` below), a float is an f64, a text and a list start with their length as a varint, a map with its count and then text keys with their values, a vector is three f32. Numbers are little endian. Nothing goes deeper than 32 levels. JSON has no vector, the SDKs write one as `{ "$v": [x, y, z] }`.

A state packet names a key once: its new names are a count and then `varint id, text name`, its set values a count and then `varint id, value`, its removed names a count of ids. A full state forgets every name before it. A state with a seq that isn't newer than the last one is old and dropped. A message the code sends goes through JSON on the server, a vector inside it arrives as `{ x, y, z }`, only the state keeps vectors.

### Synced objects

In the binary format a player can make objects that every client of the room sees the same. The call `sync.spawn` makes one, its data is `prefab`, `data` (JSON up to 1 KB), `shape` (`kind` capsule, sphere or box, `radius`, `height` of the straight part, `size`, `center` from the place of the object), `maxSpeed`, `step`, `skin`, `position` and `rotation`, and the reply is `{ object }`. What the room checks with, the `shape`, `maxSpeed`, `step` and `skin` of each `prefab`, is set in the panel for the template of the room; the ones a client sends only count on servers up to Ansekai 1.18, the SDKs keep sending them for those. `sync.despawn` with `{ object }` takes one of its own away. A player has 8 at most, a room 256.

The owner sends a move packet every frame like an input, also while the object stands still, the room sends the others a snapshot with every object that moved. The events `sync.spawned` (`object`, `owner`, `prefab`, `data`, `position`, `rotation`) and `sync.despawned` (`object`) go to everyone, a client that says hello gets every object there is.

An event pushed over UDP may get lost, so nothing depends on one arriving:

- Once a second a snapshot is full: it has every object but the player's own, `total` says how many in all its parts. A client that got them all drops the objects it has and the room hasn't, their despawn got lost. One that missed a part drops nothing.
- A client that sees an object in a snapshot it was never told of asks `sync.list`, the reply has `objects` like the spawned events, at most once a second. A call is asked again until its reply comes.
- Moves of an older epoch that keep coming half a second after a correction, or two round trips, bring the same correction again.

In a room with a world the room checks each move against it: through a wall, inside one, faster than `maxSpeed` or a jump. Such a move is taken back with the event `sync.correction` to the owner, with `object`, `epoch`, `seq` and where the object is. Its epoch goes up by one: the client sends its next moves with that epoch and from that place, the room drops moves of an older epoch since they were made before the client knew. docs/worlds.md of Ansekai has the rules.

A world may have objects that move, like a ball or a door. The room moves them with physics and they come like the objects of others: `sync.spawned` with `authority` `"server"`, an empty `owner` and the `key` the editor gave the object, then in the snapshots. A player whose object touches a dynamic one holds it: everyone gets the event `sync.authority` with `object`, `owner`, `epoch` and where the object is. The holder moves it from there with `0x85` at that epoch and the room checks those moves with the shape of the object; a second after its last touch, or when another player takes it, a new `sync.authority` gives it to the server (`owner` is `null`) or to that player, and the client draws it from the snapshots again.

## TCP and UDP Self

A module or a room template can ask for `tcp` or `udp`. Its packets are sealed with a key the client gets over TLS, the server refuses to hand one out over plain HTTP:

```
POST /api/link/session           { "module": "data" }      for a module or a lane
POST /api/rooms/link             { "ticket": "<ticket>" }  for a room, with the ticket of rooms.join

{ "sessionId": "<32 hex>", "key": "<hex>", "encryption": "chacha20_poly1305", "keyExchange": "tls", "mode": "udp", "tcpPort": 4103, "udpPort": 4104 }
```

Both need `X-Ansekai-Key`. The link goes to the same host as the call, on `tcpPort` or `udpPort`.

### ML-KEM

A module or a template can ask for `ml_kem_512`, `ml_kem_768` or `ml_kem_1024` on top of TLS. The client makes a fresh pair of that level and sends its public key, raw and in hex, as `publicKey` in the same request. The answer then has a `ciphertext` too: the client opens it with its private key, gets a secret of 32 bytes, and the key of the link is

```
HKDF-SHA256(key = secret, salt = the key in the answer, info = "ansekai link key"), 32 bytes
```

so breaking TLS later, or ML-KEM, doesn't open the session alone. A request without a public key, or with one of another level, gets `400 { "error": "invalid_public_key", "keyExchange": "ml_kem_768" }`: a client that didn't know sends it again with the right one. A room names its key exchange in `room.connection.keyExchange` already.

| Encryption | Key | Cipher |
| --- | --- | --- |
| `chacha20_poly1305` | 32 bytes | ChaCha20-Poly1305 |
| `aes_256_gcm` | 32 bytes | AES-256-GCM |
| `aes_128_gcm` | 16 bytes | AES-128-GCM |
| `aria_256_gcm` | 32 bytes | ARIA-256-GCM |
| `aes_256_gcm_siv`, `aes_128_gcm_siv` | 32, 16 bytes | AES-GCM-SIV of RFC 8452 |

The key may be longer than the cipher needs, its first bytes are the key.

### A packet

```
header   version 1 (1 byte), session id (16 bytes), counter (8 bytes, big endian)
sealed   kind (1 byte), id (4 bytes, big endian), body
tag      16 bytes
```

The header is checked by the tag but not hidden. The nonce is 12 bytes: `00 00 00 00` and the counter for what the client sends, `01 00 00 00` and the counter for what the server sends. Each side counts its own packets from 1 and takes a counter only once: one it saw before, or one 64 or more behind the newest, is dropped. So a packet sent again is sealed again with the next counter.

| Kind | Who sends it | Body |
| --- | --- | --- |
| 1, request | client | A call: `{ method, params, token }` like on a WebSocket, or a packet of the binary format of rooms |
| 2, response | server | The answer to the request with the same id: `{ status, body, protocol, lane }`, or the reply packet of a room |
| 3, push | server | A change or an event: JSON text, or a packet of a room when its first byte is `0x80` or more |
| 4, probe | server | 16 hex characters, to an address of the session that didn't prove itself yet |
| 5, probe back | client | The body of the probe, sent back from the address it went to, with id 0 |

Over TCP every packet goes after its length as 4 bytes big endian, the server takes frames up to 16 KB. Over UDP a packet is one datagram, nothing cuts a message into parts, so a call that doesn't fit in about 1400 bytes goes over HTTP. UDP may lose a request or its response: the client sends the request again every 250 milliseconds, sealed again, and the server answers the same id again without running the call twice.

Over UDP anyone can write any address in a packet, so the server only sends freely to an address that proved to be the client's: the one that asked for the session over TLS, one a TCP link came from, or one that sent a probe back. A packet of the session from another address, a phone that left its Wi-Fi, gets a probe, and until the probe comes back that address gets at most three times the bytes it sent, like QUIC. What doesn't fit is dropped like a lost packet, the client's next try brings more room. A client sends the probe back as soon as it comes; one that doesn't still works, its answers come slower on the new address. The server keeps the last four addresses that proved themselves.

A room over a link speaks like on its socket: in the binary format the body of a request is the call packet and the response is the reply packet, in JSON a request is `{ method: <type>, params: { data } }`. Inputs and pongs are requests whose response nobody waits for.

The server forgets a session that stayed quiet for five minutes. The realtime module pings every 5 seconds over UDP and every 20 over anything else, a router forgets a quiet UDP road too. A UDP link that hears nothing at all while a call waits its whole timeout is gone, the client opens a new session when it needs one.

A network can hand out the session over HTTPS and swallow what goes to the port. So the SDK asks a question on every connection of the modules before it gives a call to it, and again before a write on one that was quiet for 40 seconds. The question is a message that is a list instead of an object: `[]`, over UDP `["..."]` filled to a whole datagram because some networks only let small ones through. It is no call, so a server answers `{ "status": 400, "body": { "error": "invalid_request" } }` before it looks at a module or counts it for a limit, on a WebSocket and WebTransport with `"id": null`. Without any answer in a few seconds the connection is closed and another one stands in for a minute. The native SDK asks a WebSocket with a ping of its own, also the one of a file before the bytes of an upload and together with the head of a download. A browser can't send a ping, there a file is only given to a WebSocket when the server was heard on one in the last 40 seconds, on `/api/socket/file` it answers a head `[]` with `400` too. A room has no question, its `hello` has 4 seconds on everything but the WebSocket.

## WebTransport

A module or a room template can ask for `webtransport`: HTTP/3 over QUIC on UDP, with the TLS 1.3 inside QUIC and the ALPN `h3`. It needs a server on `https`. A client that gets no session within 4 seconds takes the WebSocket and tries again a minute later, the network may let no QUIC through or the server was away for a moment.

```
GET /api/link/webtransport       { "webtransport": { "port": 4102, "certificateHash": "<64 hex>" or null } }, null when the server has none
```

The join of a room gives the same object as `webtransport`. The session is an extended CONNECT to the host of the server on that port, `:protocol` is `webtransport`:

```
/api/webtransport?key=<game key>&module=<module>    the modules, like /api/socket of the WebSocket
/api/rooms/webtransport?ticket=<ticket>             a room, with the ticket of rooms.join
```

A refused session answers 401, 403, 404 or 503 and nothing more. After 200 the client opens one bidirectional stream that starts with the varint `0x41` and the id of the CONNECT stream, everything that must arrive goes on it both ways. A packet on the stream goes after its length as a varint of QUIC. A datagram starts with the varint of the id of the CONNECT stream divided by 4.

The modules speak the JSON of the WebSocket on the stream: `{ id, method, params, token }` and its `{ id, reply }`, changes as `{ event, ... }`. A room speaks only the binary format: calls, replies and events on the stream, the state and the pings in datagrams when they fit. The client sends inputs, pongs and `0x83` acks as datagrams up to 1000 bytes, a bigger one on the stream. A state in a datagram may get lost, so the client acks the `seq` of every state it took and the room sends what changed since the newest one acked. `certificateHash` is for a browser that pins a short lived certificate, a native client checks the certificate like on HTTPS.

The server drops a connection quiet for 30 seconds, the client keeps it alive every 10.

## TLS

The server address is `https` in production. Keys for TCP and UDP only leave over TLS. A server on the machine of a developer can use `http`, or `https` with a certificate the SDK is told to trust.

The native SDK offers X25519MLKEM768 first and remembers on the device which servers, by host and port, agreed on it: such a server is never taken without it again, neither with another group nor with TLS 1.2, the connection ends with `tls_error`. The certificate of a server has to be one for servers, with `serverAuth` when it names an extended key usage and `digitalSignature` when it names a key usage.
