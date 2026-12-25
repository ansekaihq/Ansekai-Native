# native-core — part 5: TLS header, WebSocket, WebTransport and the room wire format

## What this part is

Ansekai is a game backend. The native SDK (the C++ client library in `SDKs/native`) talks to an Ansekai server. The server may be one of many: "main" is the control server, a "node" is one of the game servers, and every game lives on one node for life, its "home". A "room" is a running match on a server. A "module" is one feature of the backend (data, realtime, storage, rooms...). A "road" (the `Road` class in `road.hpp`) is a connection that stays open and carries the calls of a module.

This part holds the files that put bytes on the wire:

- `tls.hpp`: the header that describes the TLS layer (encryption of a socket). The code is in `tls.cpp`, which belongs to another part. Only the interface is documented here.
- `websocket.hpp` and `websocket.cpp`: a hand-written WebSocket client (RFC 6455) that runs on top of a plain or TLS socket.
- `websocket_file.cpp`: the second half of the same `Socket` class, which moves files over a short-lived WebSocket of their own.
- `webtransport.hpp` and `webtransport.cpp`: a WebTransport client. WebTransport is HTTP/3 on QUIC (UDP). It gives one reliable stream and unreliable datagrams.
- `wire.cpp`: the binary format that rooms speak (tag + value, varints, floats, vectors). Its header `wire.hpp` is in another part but is described here because `wire.cpp` implements it.

Because the module note says PROTOCOL.md is the written wire protocol and should be summarized "in the part that holds it", the end of the "How it works" section holds a summary of `PROTOCOL.md`.

Tsunagi is the io_uring network engine of the server side. It is not used here: the client uses plain sockets (`net::Socket`, `net::Datagram` from `net.hpp`) and two libraries, Mbed TLS (for WebSocket TLS) and ngtcp2 + nghttp3 + picotls (for QUIC and HTTP/3).

## How it works from start to finish

Two roads exist in this part, `ws::Socket` and `wt::Transport`. Both implement `Road`. They look alike on purpose.

```
client.cpp (calls of a module)             rooms.cpp (a room)
        |                                        |
        v                                        v
  Road::call(method, params, token)        Room::attach(socket | transport)
        |                                        |
        v                                        v
  request(message)  --- id, write ---->  server        listen(push, lost, bytes)
        ^                                     |
        |   reader thread: read bytes ->  frames()/take()
        +---- reply with same id <------------+--> push(text) for events
                                                 --> bytes(packet) for binary room packets
```

WebSocket flow:

1. `Socket::open` connects the TCP socket, does the TLS handshake when the URL is `https`, sends an HTTP `GET ... Upgrade: websocket` with a random `Sec-WebSocket-Key`, reads the answer, checks it is `HTTP/1.1 101` and that `Sec-WebSocket-Accept` matches the SHA-1 + base64 proof. Then `alive_` becomes true.
2. `Socket::listen` starts a reader thread running `read`.
3. A caller uses `call` or `request`. It takes an id, stores an empty slot in `replies_`, writes a masked text frame and waits on a condition variable.
4. The reader thread gathers bytes, `frames` cuts them into WebSocket frames, `take` hands JSON texts to the waiting caller (when it has an `id`) or to `push_` (when it has an `event`). Binary messages go to `bytes_`.
5. `close` sends a close frame (code 1000), wakes waiters, joins the reader, resets TLS and the socket.

File flow over WebSocket: `Socket::send_file` makes a brand-new `Socket`, opens `/api/socket/file`, sends the head as a text frame, the file bytes as binary frames, then reads an answer head (text) and download bytes (binary). No reader thread runs. The caller's own thread does everything with `pump`.

WebTransport flow:

1. `Transport::open` connects a UDP socket (`net::Datagram`), builds the QUIC connection (`start_quic`), writes the first packets (`flush`), starts the reader thread, then waits (at most 4 seconds) for the phase to become `Open` or `Failed`.
2. The reader thread (`read`) loops: wait for a UDP packet or a QUIC timer, feed packets to `ngtcp2_conn_read_pkt`, handle timer expiry, call `advance` (start HTTP/3 once the handshake is done, open the session stream once the server answers 200) and `flush` (write everything waiting), then `deliver` what arrived to the game.
3. When the handshake finishes, `start_h3` creates the HTTP/3 layer, opens the control and QPACK streams and sends an extended CONNECT (`:protocol webtransport`). When the server answers 200, `advance` opens one bidirectional stream that begins with the varint `0x41` and the CONNECT stream id. Everything reliable goes on this stream, each packet framed with a QUIC varint length.
4. Datagrams start with the varint "CONNECT stream id / 4".
5. Files take a stream of their own (`Transport::file`): a zero byte, the head with its length, then bytes. QUIC flow control paces both sides.

### Summary of PROTOCOL.md

`PROTOCOL.md` ("The client protocol", version 1) is what every SDK speaks. Short version:

- A call is a module method like `data.set` plus a JSON object of parameters. Over HTTP each method has a path (for example `auth.login` is POST `/api/players/login`, `data.*` is `/api/data/<action>`, `realtime.*`, `plugins.call`, `storage.*`, `cache.*`, `rooms.*` likewise). Every request carries `X-Ansekai-Key` (the game key, not a secret) and `Authorization: Bearer <token>` when signed in.
- Answers: status below 400 is success. 400 or more has `{ "error": code, "retryAfter"? }`. The SDK itself makes status 0 errors: `network_error`, `timeout`, `certificate_error`, `tls_error`, `unknown_method`. Headers `X-Ansekai-Protocol`, `X-Ansekai-Browser`, `X-Ansekai-Lane` tell the SDK which road a module wants.
- Session: `register`, `login`, `guest`, `google` answer `{token, player, expiresAt}`. `not_signed_in` or `token_expired` ends the session on the device.
- Home: `GET /api/network/home` returns the game's home; `421` with `{home}` redirects; stale homes are forgotten and retried once.
- Content: `GET /api/content?language=...` with ETag / `If-None-Match`; 304 means the kept version is current.
- WebSocket: `GET /api/socket?key=<game key>&module=<module>`. Messages are JSON texts: call `{id, method, params, token}`, reply `{id, reply:{status, body, protocol, lane}}`, push `{event, ...}`. Client frames are masked. Realtime has `realtime.subscribe`, `unsubscribe`, `ping`, and `realtime.sync` for missed changes; broken sockets reopen after 1 s doubling to 30 s with jitter.
- Rooms: calls over HTTP (`rooms.match`, `current`, `cancel`, `create`, `list`, `regions`, `join`). `rooms.join` gives a short-lived ticket. The room socket is `GET /api/socket?ticket=<ticket>`. Events: `room.message`, `room.state`, `room.ping`, `room.closed`, `room.kicked`. Client types: `hello`, `message`, `pong`, `leave`.
- Binary format of rooms: first byte is the packet kind: `0x81` call, `0x82` input, `0x83` ack, `0x84` pong, `0x85` move, `0x91` reply, `0x92` event, `0x93` state, `0x94` ping, `0x95` snapshot. Values start with a tag: 0 nil, 1 false, 2 true, 3 int (zigzag varint), 4 float (f64), 5 text, 6 list, 7 map, 8 vector (three f32). Little endian, depth at most 32. A vector in JSON is `{"$v":[x,y,z]}`. This is what `wire.cpp` implements.
- Synced objects (`sync.spawn`, `sync.despawn`, `sync.list`, events `sync.spawned`, `sync.despawned`, `sync.correction`, `sync.authority`): limits of 8 objects per player and 256 per room, full snapshots once a second, corrections raise an epoch.
- TCP and UDP "Self" packets: sealed packets (header version 1, 16-byte session id, 8-byte counter; sealed kind, 4-byte id, body; 16-byte tag), key from `/api/link/session` or `/api/rooms/link` over TLS, optional ML-KEM on top, ciphers chacha20_poly1305 and AES/ARIA GCM families. Kinds: 1 request, 2 response, 3 push, 4 probe, 5 probe back. TCP frames are length-prefixed (4 bytes, max 16 KB); UDP is one datagram per packet, retried every 250 ms, calls over about 1400 bytes go over HTTP. Sessions idle for five minutes are forgotten.
- WebTransport: `GET /api/link/webtransport` gives `{port, certificateHash}`. Session is an extended CONNECT to `/api/webtransport?key=...&module=...` or `/api/rooms/webtransport?ticket=...`, ALPN `h3`. A client with no session within 4 seconds falls back to WebSocket. One bidirectional stream starting with varint `0x41` + CONNECT stream id; packets are length-prefixed with QUIC varints; datagrams start with stream id / 4 and carry inputs, pongs and acks up to 1000 bytes. The server drops quiet connections after 30 s; the client keeps alive every 10 s.
- TLS: servers are `https` in production; keys for TCP/UDP only leave over TLS; local dev may use `http`.

## Files

### `src/tls.hpp` — interface of the TLS layer

A header only. It declares `ansekai::tls::Config`, `ansekai::tls::Session` and `ansekai::tls::start`. The code is in `tls.cpp` (another part). It includes `net.hpp` and Mbed TLS headers. Modern TLS 1.3 with the post-quantum key exchange X25519MLKEM768 is done by picotls (see `pico.hpp`); Mbed TLS is the fallback for servers that only speak TLS 1.2.

#### `class Config`

What all TLS connections of one client share: trusted roots and random numbers. Not copyable (copy constructor and assignment are deleted). Owned by the client and passed by const reference to every `ws::Socket`, `wt::Transport` and `tls::Session`.

- `Config(const std::string &extra_pem, bool insecure, int timeout_ms)`: extra root certificates in PEM are trusted besides the built-in ones. `insecure` trusts any certificate (only honored for a server on this machine, see `insecure(host)`). `timeout_ms` is the handshake/read timeout.
- `~Config()`: frees Mbed TLS objects.
- `get()`: returns the `mbedtls_ssl_config` used to create Mbed TLS sessions.
- `error()`: why the roots could not be read; empty when they could.
- `roots()`: the parsed trusted roots, for checking certificates outside an Mbed TLS connection (the picotls verifier in `pico.cpp` uses this).
- `insecure(host)`: true only if insecure mode is on AND the host is this machine. A home on another machine is always checked.
- `timeout_ms()`: the timeout.
- `take_ticket(server)`: removes and returns a stored TLS session ticket for "host and port" (empty string when none). Each ticket is used once. Called from `pico.cpp` and `webtransport.cpp` via `pico::remember`.
- `keep_ticket(server, ticket, lifetime)`: stores a ticket the server gave, with a lifetime in seconds. Called from the picotls ticket callback in `pico.cpp`.
- `remember_hybrid(known, changed)`, `knows_hybrid(server)`, `accept_group(server, host, hybrid)`: the servers that agreed on X25519MLKEM768 once and are never taken without it again, see part 4.
- Private: `entropy_`, `random_`, `roots_`, `config_`, `error_`, `insecure_`, `timeout_ms_`, an inner `Ticket` struct (data and expiry time), and `tickets_` guarded by `tickets_mutex_` (both `mutable`, so the const methods can change them), and `hybrid_` with `hybrid_changed_` guarded by `hybrid_mutex_`. Tickets are shared between threads, so the mutex matters.

#### `class Session`

One TLS connection over a `net::Socket`. Not copyable.

- `Session(config, socket)`: holds references. The `Config` and the `Socket` must outlive the session.
- `~Session()`.
- `seal(message, out)`, `goodbye()`, `idle()`: see part 4.
- `struct Wire`: how Mbed TLS reaches the network, through the socket or into a text.
- `handshake(host, port, error)`: negotiates keys and checks that the certificate belongs to the host. Tries TLS 1.3 (picotls) first; on a server that only speaks TLS 1.2, and is not known for the hybrid, it uses `classic_handshake`. `port` is used to find a stored ticket for the same server. Returns false with an error code in `error`.
- `stop_waiting()`: from now on a read never blocks; it returns `net::kTimeout` when nothing is there. Needed because another thread (the reader thread) polls the socket and only reads when data is ready. `ws::Socket::open` calls this after the upgrade.
- `send(data, size)`: returns a count or a negative result.
- `receive(data, size)`: a byte count, or one of the `net` result codes (`kTimeout`, closed, failed).
- `group()`: the key exchange agreed, like `X25519MLKEM768`, or `TLS 1.2`.
- `resumed()`: true when the connection came back with an earlier ticket (no certificate was sent).
- `struct Modern`: forward-declared; it holds the picotls state (defined in `tls.cpp`).
- Private: `classic_handshake`, `config_`, `socket_`, `modern_` (unique_ptr), `context_` (Mbed TLS context), `classic_` (true when TLS 1.2 is in use), `waiting_` (true until `stop_waiting`).

#### `void start()`

Sets up Mbed TLS once per process (`std::call_once`): its thread locks (`mbedtls_threading_set_alt`) and its crypto (`psa_crypto_init`). Called from `kem.cpp` and from the `Config` constructor in `tls.cpp`, so normally you never call it by hand.

### `src/websocket.hpp` — the WebSocket class

Declares `ansekai::ws::Socket`, a `Road` that speaks WebSocket. It includes `http.hpp` (for `http::Url`), `net.hpp`, `road.hpp`, `tls.hpp`.

#### `class Socket : public Road`

A WebSocket to the server: calls go out as JSON texts and wait for their reply; changes come in by themselves. Not copyable.

Type aliases:
- `Push`: `void(const std::string &text)`, a change (event) the server sent.
- `Lost`: `void()`, the connection ended without being closed by us.
- `Bytes`: `void(const std::string &bytes)`, a binary message. Rooms speak their binary format in them.

Public members (each is explained in more detail in `websocket.cpp` and `websocket_file.cpp` below): constructor, destructor, `open`, `listen`, `protocol`, `call`, `request`, `send`, `alive`, `carries_files`, `file`, static `send_file`, `close`, `shutdown`.

Private members worth knowing:
- `tls_`: reference to the shared `tls::Config`.
- `timeout_ms_`: how long calls and opens wait.
- `socket_`: the TCP socket (`net::Socket`).
- `session_`: the TLS session, null for plain `ws://`.
- `io_`: a mutex because "TLS can't read and write from two threads at once". It guards every send and receive and also the random mask generator.
- `alive_`, `stopping_`: atomic flags.
- `reader_`: the reader thread.
- `buffer_`: bytes of frames not yet complete. `message_`: a message that comes in several frames. `binary_`: whether the partial message is binary.
- `push_`, `lost_`, `bytes_`: the callbacks from `listen`.
- `texts_`: used by a file socket; when set, text messages go here instead of being treated as call replies.
- `url_`: the URL it was opened with (used to open a second socket for files).
- `masks_`: `std::mt19937` seeded from `std::random_device`, used for masks and the handshake nonce.
- `waiting_mutex_`, `answered_` (condition variable), `replies_` (id to optional JSON), `next_id_` (starts at 1).
Since a send never waits for the network: `outbox_` (a `net::Outbox` guarded by `io_`) holds what the network didn't take, `stop_` ends the waits of an open, `pongs_` counts the answers to the pings of `answers`. More public members: `offer`, `left`, `answers`.

### `src/websocket.cpp` — the WebSocket client

Constants (file level): opcodes `kText` 0x1, `kBinary` 0x2, `kClose` 0x8, `kPing` 0x9, `kPong` 0xA, `kContinue` 0x0; `kMaxMessage` 16 MiB; `kListenMs` 200 (how often the reader wakes to check if it should stop); `kGuid` the magic string from RFC 6455.

#### `base64(data, size)` (anonymous namespace)

Encodes bytes to base64 with Mbed TLS. Allocates `((size+2)/3)*4+1` chars and trims to the written length. Used for the handshake nonce and the accept proof.

#### `accept_for(key)` (anonymous namespace)

SHA-1 of `key + kGuid`, then base64. This is what the server must answer in `Sec-WebSocket-Accept`, proof that it really speaks WebSocket.

#### `Socket::Socket(tls, timeout_ms, stop)`

Stores the config reference, the timeout and the `Stop` of its waits. Does nothing else; no connection yet.

#### `Socket::~Socket()`

Calls `close()`.

#### `Socket::open(url, target, error)`

Parameters: an `http::Url` (host, port, `secure`, `base` path prefix), and the target (path with query, such as `/api/socket?key=...&module=data`). Returns true on success; on failure `error` has a code.

Steps: save `url_`; `socket_.connect` (error from net); if secure, create `tls::Session` and `handshake`; make 16 random bytes and base64 them as the key; build the `Host` header (IPv6 hosts in brackets, port added when it is not 443/80); send the upgrade request; read until `\r\n\r\n` (limit 64 KB and the timeout; a timeout gives `"timeout"`, other failures `"network_error"`); keep extra bytes after the header in `buffer_` (frames may follow in the same read). If the status line is not `HTTP/1.1 101`, the body is parsed as JSON and its `error` string is returned (like `invalid_key`), else `network_error`. The header is lowercased and `sec-websocket-accept:` is looked up and compared to `accept_for(key)`; a mismatch gives `network_error`. Last, `session_->stop_waiting()`, the outbox seals with the session from here on, and `alive_ = true`.

Side effects: opens a socket, does network I/O, may start TLS. It does not start the reader thread.
Called from: `client.cpp` (module sockets, room sockets) and `send_file`.
Trap: the random generator `masks_` is not locked here, which is fine because no other thread runs yet.

#### `Socket::listen(push, lost, bytes)`

Stores the callbacks and starts the reader thread with `read`. Call once after `open`. Without it nobody reads, and `request` would time out.

#### `Socket::call(method, params, token, error)`

Builds `{method, params}` (params must be an object, else an empty object), adds `token` when it is not empty, and calls `request`. Overrides `Road::call`. Returns the reply object `{status, body, protocol, lane}` or `nullopt` with `error`.

#### `Socket::request(message, error)`

Sends any JSON message and waits for the reply with the same id. Takes an id under `waiting_mutex_`, puts an empty slot in `replies_`, sets `message["id"]`, and writes a text frame. Then waits up to `timeout_ms_` on `answered_` until the slot is filled or `alive_` becomes false. Result: the reply; or `nullopt` with `timeout` (and `silent_` when nothing at all was heard meanwhile), `connection_lost` (the socket ended after the frame left, see `left`) or `network_error` (the frame never left whole).
Edge: many requests can be in flight at once, each waits on its own id. Used by `call` and by `rooms.cpp` (room calls in JSON mode).

#### `Socket::protocol()`

Returns the string `"websocket"`.

#### `Socket::alive()`

Returns the atomic `alive_` flag.

#### `Socket::send(payload, binary, end)`

Sends one message without waiting for any answer, text or binary. Returns false when not alive or the socket broke. `end` gets the place where the message stops in everything this socket sends. Used by rooms for their calls.

#### `Socket::offer(payload, binary)`

The same for what the next one makes old, like inputs, moves and pongs: while the network takes nothing only the newest 32 wait.

#### `Socket::withdraw(end)`

Takes a message back that ends at that place. False when it left whole, the server may have it. Otherwise the whole queue is dropped and nothing more leaves on this socket, so the message can go another way.

#### `Socket::answers(wait_ms)`

A ping of WebSocket and the wait for its pong, the server answers it by itself.

#### `Socket::close()`

Sets `stopping_`. If `alive_` was true, sends a close frame with code 1000 (bytes `0x03 0xE8`). Wakes waiters with `fail_waiting`. If a reader thread exists: when `close` is called from the reader thread itself (a callback closing the socket), it detaches the thread (a thread can't join itself); else it joins. Finally, under `io_`, resets the TLS session and closes the socket. Safe to call many times. Called by the destructor.
What still has to go gets half a second (`Outbox::finish`) before the socket closes, then the `goodbye` of TLS.

#### `Socket::shutdown()`

Like `close` but without joining the reader or freeing anything: sets `stopping_`, sends the close frame if alive, wakes waiters. Safe from the socket's own thread; `close()` still frees later. Called from `rooms.cpp`.

#### `Socket::write(opcode, payload, end, offered)`

Builds one masked frame: first byte `0x80 | opcode` (always a final frame; this client never splits), length in 7 bits, or 126 + 2 bytes, or 127 + 8 bytes; then a 4-byte random mask (taken under `io_`, since `masks_` is shared), then the payload XOR the mask. Client frames must be masked or the server refuses. Under `io_` the frame goes to the `Outbox` (`offered` for what may be left out) and the network gets what it takes now. It never waits, the reader sends the rest on. False when the socket broke.

#### `Socket::read()`

The reader thread. Loop while not stopping and not broken: `socket_.ready(kListenMs)` waits for data without holding the lock (so other threads can still write), and for room to write too while the outbox has something. Then, under `io_`, it sends on what waits; a network that takes nothing for a whole `timeout_ms_` counts as gone, what came before is still read. It reads everything available in 16 KB chunks (TLS may hold more than the socket shows, so it loops until `net::kTimeout`; any other non-positive result means the connection broke) and notes that the server was heard. The first round reads without waiting, since frames may have come together with the answer to the upgrade. Then `hear()`; false means break. A quiet game needs nothing for the pings of the server: this thread answers them. On leaving, if the stop was requested by us, it just returns. Otherwise: the outbox is dropped, so what is told that it never left stays here, then `alive_ = false`, `fail_waiting()`, and the `lost_` callback.

#### `Socket::hear()`
Calls `frames()`. An exception from a message or its callback drops that message and goes on with the frames behind it. Only the reader thread uses it: a socket of a file calls `frames()` itself, there a lost message would be a hole in the file, so the exception ends the call.

#### `Socket::frames()`

Cuts whole frames out of `buffer_`. Returns false if the server closed or broke the rules. For each frame: reads FIN, opcode, mask bit, length (126 = 2 more bytes, 127 = 8 more bytes); if the buffer is too short, returns true and waits for more bytes. A masked frame from the server or a size above 16 MiB returns false. Then the payload is erased from the buffer and handled:

- Close: return false.
- Ping: answer with `kPong` carrying the same payload.
- Pong: count it and wake whoever waits in `answers`.
- Any opcode that is not text, binary or continue: return false.
- Text/binary start a new message and set `binary_`; continue frames append. The whole message cap is 16 MiB.
- When the FIN bit is set: a binary message goes to `bytes_` (when set); a text message goes to `texts_` when set (file sockets), else `take`.

Note: a binary message with no `bytes_` callback is dropped silently.

#### `Socket::take(text)`

Parses JSON (invalid or non-object is ignored). A message with `event` goes to `push_`. A message with an unsigned `id` fills the waiting slot in `replies_` with `message["reply"]` (or an empty object) and wakes all waiters. A reply for an id nobody waits for (timed out already) is dropped.

#### `Socket::fail_waiting()`

Locks `waiting_mutex_` and notifies `answered_`. The locking is on purpose: a waiter checks `alive_` in its predicate, and the lock avoids a missed wake-up.

### `src/websocket_file.cpp` — files on a WebSocket of their own

Continues `ansekai::ws::Socket`. A file never shares the call socket, so big bytes never hold calls up. Constants: `kFilePiece` 16 KiB (the server takes messages up to this size), `kFileWaitMs` 200 (how long one read waits), `kText`, `kBinary`. (These are file-local copies of the same names in `websocket.cpp`.)

#### `Socket::carries_files()`

Returns true. The `Road` base class says whether files can use it.

#### `Socket::file(move, error)`

Overrides `Road::file`. Calls the static `send_file` with this socket's TLS config, timeout and URL. So a file opens a new socket every time.

#### `Socket::send_file(tls, timeout_ms, url, move, error)` (static)

Makes a fresh `Socket`, opens `/api/socket/file`, runs `move_file`, closes it, returns the reply (`nullopt` plus `error` on failure). It can be used without an existing call socket. Called from `client.cpp` (upload and download, among the tries for a road).
Its waits end with the `stop` of the move. A socket that couldn't open gives `network_error`, the bytes of the file never left.

#### `Socket::move_file(move, answer_ms, error)`

All on the caller's thread; no reader thread. `FileMove` (from `road.hpp`) has `head` (JSON text with method `upload` or `download`, key, token, size...), `body` (a `http::Source` to read for upload), `sink` (gets download bytes; false means write failure), `progress` (false stops with `aborted`).

1. Installs `texts_` (parses the answer head into `reply`, reads `length`) and `bytes_` (counts `got`, calls `sink`, then `progress`; sets `broke` and `error` to `write_failed` or `aborted`).
2. Sends a ping and waits up to `answer_ms` for its pong, `no_answer` without one. The head of a download goes along with the ping, it changes nothing and costs no round trip more. The head of an upload waits for the pong: one that a network swallows may be a file already and couldn't go another way. Failure is `network_error`.
3. If there is a body, loops: reads up to 16 KiB from the source, writes a binary frame, reports progress, then `pump(0)` to see whether the server already answered. The loop stops when the reply arrives early (a refusal, like a file too big, so the rest stays home) or when `pump(0)` says the server closed. `read_failed` if the source returns 0 or less.
4. Then waits for the answer and download bytes: loops while no reply or `got < length`, using `pump(200)`. The deadline is "silence" based: it renews whenever bytes arrive. Failure gives `timeout` or `network_error`.
5. Returns the reply head, or `nullopt` when `broke`.

Edge: a head that is not a JSON object becomes an empty object, so `length` is 0.
After every piece it waits until the network took it (`sent_on`, still reading, so an early answer is heard); a network that takes nothing for the whole timeout or a server that closed in the middle is `network_error`: the server has no file then. Once the last byte left, an end without an answer is `connection_lost` or `timeout`, the file may be there.

#### `Socket::pump(wait_ms)`

Waits up to `wait_ms` for readable data (negative return means closed, false). Reads everything available under `io_` into `buffer_`, then calls `frames()`. Returns `frames() && open`; a close after the answer is the end of a file, so frames are taken first. Notice: when there is a TLS session it reads even if the socket shows nothing ready (TLS may hold bytes).
It also sends on what waits in the outbox.

### `src/webtransport.hpp` — the WebTransport class

Declares `ansekai::wt::Transport`, a `Road` over HTTP/3 and QUIC. Comment at the top: one stream both ways for what must arrive, datagrams for what may be lost. A packet on the stream starts with its length as a QUIC varint; a datagram starts with a quarter of the session id.

#### `class Transport : public Road`

Not copyable. Aliases `Push`, `Lost`, `Bytes` like the WebSocket (for `Bytes` the packet starts with a byte from 0x80). Public: constructor, destructor, `open(host, port, target, error)`, `listen`, `protocol`, `alive`, `call`, `request`, `carries_files`, `file`, `send`, `send_datagram`, `close`, `shutdown`, `group`, `resumed`, and `struct State` (forward-declared, defined in the `.cpp`, so QUIC headers stay out of this header).

Private: `read`, `deliver`, `take`, `lose`, `tls_`, `timeout_ms_`, `state_` (unique_ptr<State>), `alive_`, `stopping_`, `reader_`, `listen_mutex_` (guards the callbacks and `listening_`), `listening_`, `push_`, `lost_`, `bytes_`, and the same `waiting_mutex_` / `answered_` / `replies_` / `next_id_` as the WebSocket.
Also `answers(wait_ms)`, `withdraw(end)` and `stop_`, the `Stop` that ends the wait of an open.

### `src/webtransport.cpp` — the QUIC and HTTP/3 client

Uses ngtcp2 (QUIC), nghttp3 (HTTP/3), picotls with Mbed TLS crypto (TLS 1.3 inside QUIC) and PSA for random numbers. `pico.hpp` (another part) supplies the certificate verifier, the ticket store, `configure`, `remember`, `numeric`, `group_name`.

File-level constants: see the table below.

#### `now_ns()`, `random_bytes()` (anonymous namespace)

`now_ns` returns steady-clock nanoseconds as `ngtcp2_tstamp`. `random_bytes` fills a buffer with `psa_generate_random` and returns false when that fails; connection ids and reset tokens then end the connection. Both are used all over QUIC callbacks.

#### `put_varint(out, value)`

Appends a QUIC varint: 1, 2, 4 or 8 bytes with the two top bits of the first byte saying the length (00, 01, 10, 11). Not the same as the LEB128 varint of `wire.cpp`.

#### `take_varint(data, position, value)`

Reads a QUIC varint at `position` and advances it. Returns false if the bytes are not all there yet (nothing changed).

#### `struct Outgoing`

Bytes given to a stream, kept until the server acks them. Reason: QUIC keeps pointers to what it sent and resends from there after a loss, so bytes must never move. They live in a `deque` of chunks that stay in place; only the last chunk may grow, and only while QUIC has nothing of it.
- Fields: `chunks`, `base` (stream offset of the first byte of the first chunk), `size`, `written` (bytes handed to QUIC from `base`), `blocked` (flow control says wait), `fin`, `fin_written`.
- `append(bytes)`: adds bytes (ignores empty). Extends the last chunk if QUIC has not yet taken any of it (`written <= size - back.size()`), else starts a new chunk.
- `prepend(bytes)`: put in front of everything; only safe while QUIC has nothing. Used for the `0x41` + session-id head.
- `unsent()`: bytes not yet given to QUIC.
- `waiting()`: bytes or a FIN still to write.
- `next()`: a view of the next bytes for QUIC, from one chunk.
- `wrote(count)`: moves `written`; sets `fin_written` when all bytes plus FIN went.
- `acked(offset, length)`: frees whole chunks that are fully acked and fully written.

#### `struct FileStream`

A file on a stream of its own: `out` (Outgoing), `in` (bytes received, not yet taken), `ended` (server ended its side or reset), `closed` (QUIC let the stream go), `finished` (the caller is done). The entry is erased only when both `closed` and `finished` are true.

#### `struct Transport::State`

All QUIC state, behind one mutex (`mutex`: "Everything of QUIC and HTTP/3, the reader and the writers take turns"). Fields: the UDP `socket` (`net::Datagram`), local and remote addresses, `conn` (ngtcp2), `h3` (nghttp3), picotls `context`, `verifier`, `crypto`, `tickets`, `ticket` (an earlier session ticket), `extensions` (array of two; transport parameters go in the first, the second ends the list), `ref` (conn ref), `authority`, `target`, `changed` (condition variable), `phase`, `error`, `status` (the CONNECT answer), `answered`, `session` (the CONNECT stream id, -1 at first), `stream` (the reliable stream id), `out`, `files`, `datagrams` (each already has the session quarter in front), `in` (partial stream packets), `arrived` (whole packets for the game, delivered outside the lock).

`enum class Phase`: `Handshake`, `Connecting` (the CONNECT waits for its answer), `Open`, `Failed`.

- `~State()`: deletes h3, then conn, then deconfigures and frees the picotls session. Order matters.
- `path()`: builds an `ngtcp2_path` from local and remote.
- `fail(why)`: once only; sets the error (`network_error` when already Open, else `why`), phase `Failed`, wakes everyone.

#### `take_stream(state, data, size)`

Appends bytes to `state.in`, then cuts whole packets (QUIC varint length + payload) into `state.arrived`. A length above 16 MiB fails the session; so does `in` growing over 16 MiB + 8. Partial packets wait for more bytes.

#### HTTP/3 callbacks

- `h3_recv_header`: for the CONNECT stream, stores `:status` as an int in `state.status`.
- `h3_end_headers`: sets `state.answered` once headers of the CONNECT stream end.
- `h3_recv_data`: capsules on the CONNECT stream (such as the session close) are not read; it only gives the flow-control room back (`ngtcp2_conn_extend_max_stream_offset`, `extend_max_offset`). "Its end tells enough."
- `h3_deferred_consume`: same, for bytes consumed later.
- `h3_stop_sending` and `h3_reset_stream`: mirror nghttp3's wishes into QUIC (`ngtcp2_conn_shutdown_stream_read` / `_write`).
- `h3_rand`: random bytes for nghttp3.
- `h3_never`: the data reader of the CONNECT request; returns `NGHTTP3_ERR_WOULDBLOCK` forever, so the CONNECT body never ends and the session stays open.
- `header(name, value)`: builds an `nghttp3_nv` pointing at the given views (they must stay alive until submit).

#### `start_h3(state)`

Called after the QUIC handshake. Creates the nghttp3 client with callbacks and settings (QPACK table capacity 0, no blocked streams, `h3_datagram = 1`), opens three unidirectional streams (control, QPACK encoder, decoder) and binds them, opens a bidirectional stream as `state.session`, and submits an extended CONNECT with headers `:method CONNECT`, `:protocol webtransport`, `:scheme https`, `:authority`, `:path` (the target) and `sec-webtransport-http3-draft02: 1`. Sets phase to `Connecting`. Returns false if any step fails.

#### QUIC callbacks

- `get_conn(ref)`: gives the connection to the crypto library.
- `quic_recv_stream_data`: stream bytes. For the reliable stream: gives room back and `take_stream`. For a file stream: appends to `in`, sets `ended` on FIN, extends the connection window only (the stream window is returned when the caller takes the bytes), wakes the waiting caller. Else passes to nghttp3 (`nghttp3_conn_read_stream2`); a negative result is `NGTCP2_ERR_CALLBACK_FAILURE`.
- `quic_acked`: server acked bytes. Frees chunks of the reliable stream or a file; otherwise tells nghttp3 (`nghttp3_conn_add_ack_offset`).
- `quic_stream_close`: if the session or reliable stream closes, the session fails (`network_error`). A file stream is marked `closed` and `ended`, and erased if the caller is `finished`. Others are told to nghttp3 (`nghttp3_conn_close_stream`), ignoring `STREAM_NOT_FOUND`.
- `quic_stream_reset`: a file stream is marked ended; others go to `nghttp3_conn_shutdown_stream_read`.
- `quic_extend_max_stream_data`: the server raised the flow-control window; clears `blocked` on the reliable stream or file stream, else unblocks the nghttp3 stream.
- `quic_recv_datagram`: reads the varint quarter; if it equals `session / 4` the rest goes to `arrived`. Datagrams of another session are ignored.
- `quic_rand`: random bytes for QUIC.
- `quic_new_cid`: makes a new connection id and a stateless reset token, both random.

#### `start_quic(state, tls, host, port)`

Builds the QUIC client. Sets the crypto callbacks to the ngtcp2 picotls helpers, the stream callbacks above, random 18-byte connection ids, UDP payload size 1452, transport parameters (stream windows 1 MiB, connection window 4 MiB, zero bidirectional streams for the server to open, three unidirectional ones for its control and QPACK streams, idle timeout 30 s, max datagram frame 65535), keep-alive 10 s. Then picotls: `pico::configure` (verifier and groups), `pico::remember` (finds a ticket for `quic://host:port`), `ngtcp2_crypto_picotls_configure_client_context`, creates the ptls client, links it to the connection, sets the ALPN list to `h3`, sets the saved ticket if any, sets the SNI name unless the host is a numeric address ("An address never goes as a name"). No early data is used on purpose: a call sent again by someone on the path must not run twice. Returns false when any step fails.

#### `flush(state)`

Writes everything that waits, up to 1024 rounds. Each round picks a source in this order: HTTP/3 (nghttp3 `writev_stream`, only when connection flow control has room); then the reliable stream `state.out` (so a file never holds a call up); then a file stream; then, when no stream has work and the phase is Open, a datagram. It calls `ngtcp2_conn_writev_stream` (or `writev_datagram`) to build one UDP packet and sends it with `state.socket.send`. It handles results: `WRITE_MORE` continues; `STREAM_DATA_BLOCKED` marks the stream blocked; `STREAM_SHUT_WR` shuts the nghttp3 stream; a datagram that did not fit one packet is dropped like a lost datagram (`INVALID_ARGUMENT`). Zero bytes written means all done, return true. A hard error returns false. Must be called with `state.mutex` held. Called by `open`, `read`, `send`, `send_datagram`, `file`.

#### `advance(state)`

After packets came: if the handshake is done and the phase is still `Handshake`, check the negotiated ALPN is `h3` and run `start_h3`; failure sets `network_error`. If phase is `Connecting` and the answer arrived: a status not 200 fails with `invalid_ticket` (401), `not_found` (404), `server_busy` (503) or `network_error`; else open a bidirectional stream as `state.stream`, prepend the head (varint `0x41`, varint session id) to its `out`, set phase `Open` and wake `open`.

#### `Transport::Transport(tls, timeout_ms)` / `~Transport()`

The constructor allocates `State`; the destructor calls `close()`.

#### `Transport::open(host, port, target, error)`

Connects the UDP socket (waiting at most `min(timeout, 4000)` ms), copies local and remote addresses into `State` (an empty or oversized address is `network_error`), builds `authority` (IPv6 in brackets plus port) and `target`, then under the mutex `start_quic` and `flush`. Starts the reader thread, waits at most `min(timeout, 4000)` ms for Open or Failed. Open: `alive_ = true`, return true. Otherwise error is the state error or `timeout`, and it calls `close()`. The 4 s limit is "the same wait as in a browser": on a network that blocks UDP, the client takes the WebSocket after it. Called from `client.cpp` (`open_webtransport`).
A `Stop` that passed ends the wait early.

#### `Transport::read()`

The reader thread. Every loop: compute how long to sleep (until the QUIC timer, at most 20 ms: "a write of another thread may have moved a timer"), `socket.receive`; under the mutex feed every packet to `ngtcp2_conn_read_pkt`, handle expiry, `advance`, `flush`, and check for `Failed`. On failure call `state.fail`. After the lock is released call `deliver()`. When the loop ends and `alive_` was true and not stopping, call `lose()` (the server or network ended it, not the game).

#### `Transport::deliver()`

Under `listen_mutex_`; does nothing until `listen` ran ("it waits for listen"). Swaps out `state.arrived` under the state mutex, then calls the callbacks outside it: a packet whose first byte is 0x80 or more goes to `bytes_`; everything else is JSON text and goes to `take`. An exception drops that packet only. Calling callbacks outside the state lock avoids deadlocks when a callback calls `send`.

#### `Transport::listen(push, lost, bytes)`

Stores callbacks, sets `listening_`, then calls `deliver()` so packets that arrived early are not lost.

#### `Transport::protocol()` / `alive()`

`"webtransport"` and the atomic flag.

#### `Transport::call(...)`, `Transport::request(...)`

Same as the WebSocket: `call` builds the message, `request` takes an id, `send(message.dump())`, waits for the reply (`wait_ms`, 0 is the usual time), with `timeout`, `connection_lost` or `network_error` on failure. A timeout during which not one packet came makes the road `stale`.

#### `Transport::answers(wait_ms)`, `Transport::withdraw(end)`

`answers` sends `[]`, a list is no call and any answer will do. The answer names no call (`"id": null`), so answers are counted (`heard_questions_`) like the pongs of a WebSocket: threads that ask at the same moment all hear it. `withdraw` is false when the bytes up to a place in the stream were handed to QUIC at least once; otherwise the session fails and writes nothing more, so the call can go another way.

#### `Transport::send(packet)`

Frames the packet (QUIC varint length + bytes), and under the mutex: fails if not alive, not Open, or if unsent bytes + this packet would exceed 16 MiB ("a server that stopped reading holds no more than a WebSocket would"). Appends to `state.out` and `flush`es; a flush failure fails the session. Used for JSON messages and for big room packets.
`end` gets the place where the packet stops in the stream.

#### `Transport::carries_files()` / `Transport::file(move, error)`

True. `file` opens a new bidirectional QUIC stream (only if Open), queues the head: `0x41`, session id, a zero byte, the head length as a varint, then the head JSON. Upload: loops reading `kFilePiece` (64 KiB) pieces, but only while `file.out.size < kFileAhead` (1 MiB of unacked bytes), waiting on `changed` 20 ms at a time; stops sending early if the server ended the stream (a refusal); sets FIN on the last piece; reports progress. Download or answer: reads the stream, accumulates the head (varint length + JSON), parses it into `reply` (`length` = expected download bytes), then passes the following bytes to `sink` and `progress`. Gives back flow-control room with `ngtcp2_conn_extend_max_stream_offset` as the caller takes bytes. Ends when the server ends its side; `got < length` or no reply is `network_error`; `got > length` is `network_error`; a deadline that renews on every received byte gives `timeout`.

Lambdas: `finish(stop)` marks the stream finished and, if QUIC has not closed it, sends a stop code `kFileStopped` (0x10c, H3_REQUEST_CANCELLED) either both ways (`stop`) or only the write side; erases the entry when `closed`. `failed(why)` sets `error`, calls `finish(true)`, returns `nullopt`.

Errors: `network_error`, `read_failed`, `write_failed`, `aborted`, `timeout`.
Every wait looks at the `stop` of the move and at the phase of the session, `close` and `shutdown` set it to `Failed`. A server that takes nothing of an upload for the whole timeout ends it. For an upload `failed` tells two ends apart: before its last byte was handed to QUIC the server has no file (`network_error`), after it the file may be there (`connection_lost` or `timeout`).

#### `Transport::send_datagram(packet)`

A packet over 1000 bytes goes through `send` (the stream) instead. Otherwise prepends the varint `session / 4`, queues it in `state.datagrams`, flushes. Returns false when not Open. A datagram may get lost; that is its job. Called from `rooms.cpp` for inputs, pongs and acks.
While the network takes nothing only the newest 32 datagrams wait, and a big input is left out while the stream has more than 256 KiB to send.

#### `Transport::take(text)`

Same logic as the WebSocket: events go to `push_`, replies fill `replies_` and wake waiters.

#### `Transport::lose()`

Wakes waiters, then calls `lost_` (copied under `listen_mutex_`, called outside it).

#### `Transport::resumed()` / `Transport::group()`

Under the mutex: `resumed` returns `ptls_is_psk_handshake`; `group` returns the negotiated key exchange name via `pico::group_name` (empty string with no session).

#### `Transport::shutdown()`

Sets `stopping_` and `alive_ = false`, marks the session as failed so a file that waits ends, wakes waiters. No join, no close packet. Safe from the reader thread.

#### `Transport::close()`

Sets `stopping_`. If the handshake finished and the connection is not already closing, writes a QUIC CONNECTION_CLOSE with application error `H3_NO_ERROR` and sends it, so the server forgets at once. Then `alive_ = false`, wakes waiters, joins the reader unless called from it. Called by the destructor.
It marks the session as failed too, so a file that waits ends.

### `src/wire.cpp` — the binary format of rooms

Implements `ansekai::wire::Writer`, `Reader` and `is_vector` declared in `wire.hpp`. `wire.hpp` also defines the packet kind constants (`kCall` 0x81, `kInput` 0x82, `kAck` 0x83, `kPong` 0x84, `kMove` 0x85, `kReply` 0x91, `kEvent` 0x92, `kState` 0x93, `kPing` 0x94, `kSync` 0x95) and `struct Broken : std::runtime_error` thrown when a packet breaks the format. It is "the same as the one of the server and the Web SDK".

File constants: value tags `kNil` 0, `kFalse` 1, `kTrue` 2, `kInt` 3, `kFloat` 4, `kText` 5, `kList` 6, `kMap` 7, `kVector` 8; `kMaxDepth` 32; `kMaxExact` 9007199254740991 (2^53-1, the largest whole number a double holds "Luau has no other numbers").

#### `little<Number>(value)` and `from_little<Number>(data)` (anonymous namespace)

Turn a float or double into little-endian bytes and back with `memcpy`. On a big-endian CPU (`std::endian::native == big`) the bytes are reversed. Little endian is the wire rule.

#### `is_vector(value)`

True when the JSON is an object with exactly one key `$v` whose value is an array of exactly three numbers. That is how JSON names a 3D vector. Used by `Writer::value`.

#### `Writer`

Builds a byte string. All methods return `*this` so they chain: `writer.byte(wire::kCall).varint(id).text(type).value(data)` (as `rooms.cpp` does).
- `byte(value)`: appends one byte.
- `varint(value)`: LEB128: 7 bits per byte, low bits first, high bit set on all but the last byte.
- `f32(value)`, `f64(value)`: little-endian floats.
- `text(value)`: varint length then the raw bytes (no encoding check).
- `value(json, depth = 0)`: writes a JSON value with a tag. Depth above 32 throws `Broken`. Rules: null is tag 0; booleans tags 1 or 2; signed integers are tag 3 with zigzag (`n*2` for n >= 0, `-n*2-1` for negative) if they are within +-(2^53-1), else a float; unsigned integers are tag 3 with `n*2` up to 2^53-1, else a float; floats are tag 4 (f64); strings are tag 5; a vector (`$v`) is tag 8 plus three f32; arrays are tag 6 plus count plus items; any other object is tag 7 plus count plus (text key, value) pairs.
- `bytes()`: the bytes written so far.

Example: the number 3 becomes `03 06` (tag 3, varint 6). -1 becomes `03 01`. The text "hi" becomes `05 02 68 69`.

Edge: the order of map keys is nlohmann's iteration order (sorted). A float that is whole (like 1.0) stays a float (tag 4), it is not turned into an int.

#### `Reader`

Reads from a string by reference (`explicit Reader(const std::string &bytes)`); the string must outlive the reader.
- `need(size)`: throws `Broken` when fewer bytes remain, whatever number `size` is.
- `byte()`, `f32()`, `f64()`: read with `need`.
- `varint()`: up to 10 bytes (shift below 64); more is `Broken`.
- `text()`: reads the length, `need`s it, copies the bytes.
- `value(depth = 0)`: reads a tag and the value; depth above 32 throws; an unknown tag throws. Int decodes zigzag (even is `raw/2`, odd is `-(raw/2)-1`). A vector becomes `{"$v": [x, y, z]}`. List and map read a varint count and loop (note: the count is not checked against the remaining bytes, but each item read throws `Broken` when bytes run out, so a huge fake count ends quickly with an exception).
- `done()`: true when every byte is consumed. Callers use it to see if extra bytes remain.

Who uses it: `rooms.cpp` builds `kCall`, `kInput`, `kMove`, `kPong`, `kAck` packets with `Writer` and reads `kReply`, `kEvent`, `kPing`, `kSync`, `kState` packets with `Reader`, catching `wire::Broken` (a broken packet is dropped).

## Settings, constants and limits

| Name | Value | Meaning |
| --- | --- | --- |
| `kMaxMessage` (websocket.cpp) | 16 MiB | Biggest WebSocket message (also in frames check) |
| `kListenMs` (websocket.cpp) | 200 | Reader wake-up to see `stopping_` |
| `kGuid` | RFC 6455 GUID | Used for the accept proof |
| Upgrade answer limit | 64 KB | Bigger header gives `network_error` |
| `kFilePiece` (websocket_file.cpp) | 16 KiB | WebSocket file message size |
| `kFileWaitMs` | 200 | One read wait while moving a file |
| `kCidSize` | 18 | QUIC connection id length |
| `kMaxPacket` | 1452 | UDP packet size the client writes |
| `kMaxDatagram` | 1000 | Bigger packets use the stream |
| `kMaxMessage` (webtransport.cpp) | 16 MiB | Biggest stream packet and unsent queue |
| `kStreamWindow` | 1 MiB | Per-stream flow window |
| `kConnectionWindow` | 4 MiB | Connection flow window |
| `kOpenMs` | 4000 | Wait for the session before giving up (fallback to WebSocket) |
| `kListenMs` (webtransport.cpp) | 20 | Longest sleep of the reader |
| `kIdleTimeout` | 30 s | QUIC idle timeout |
| `kKeepAlive` | 10 s | Keep-alive interval |
| `kWebTransportBidi` | 0x41 | Opening varint of a WebTransport bidirectional stream |
| `kFileAhead` | 1 MiB | Unacked upload bytes before the next piece waits |
| `kFilePiece` (webtransport.cpp) | 64 KiB | Upload piece |
| `kFileStopped` | 0x10c | H3_REQUEST_CANCELLED for stopped files |
| `kMaxWaiting` (webtransport.cpp) | 32 | Datagrams that wait while the network takes nothing |
| `kMaxBehind` (webtransport.cpp) | 256 KiB | A big input is left out while the stream has more to send |
| `kMaxDepth` (wire.cpp) | 32 | Deepest nesting of a value |
| `kMaxExact` | 2^53 - 1 | Biggest whole number kept as int |
| Value tags | 0 to 8 | nil, false, true, int, float, text, list, map, vector |
| Packet kinds | 0x81 to 0x85, 0x91 to 0x95 | See `wire.hpp` and the PROTOCOL summary |
| `kAlpn` | `h3` | ALPN of the QUIC handshake |

## Things that bite

- Every WebSocket send and receive goes through the `io_` mutex because TLS cannot read and write from two threads at once. The reader waits for readiness without the lock, then takes it only to read. Do not hold `io_` while waiting.
- Nothing that holds `io_` may wait. `Socket::write` runs on the thread of the game for every input: it puts the frame in the outbox and gives the network what it takes now, no more.
- Callbacks (`push_`, `lost_`, `bytes_`) run on the reader thread. A callback that calls `close()` on its own socket is handled by detaching the thread, but prefer `shutdown()`.
- `Transport` keeps all QUIC state under `state.mutex`. `flush` and every ngtcp2 call need it held. Game callbacks are called in `deliver` outside that lock on purpose.
- `Outgoing` chunks must never move once QUIC has seen them. Do not change `append` to a plain string append, and do not call `prepend` after bytes were written.
- Datagrams are not reliable: they can be dropped silently (including when they do not fit a packet). Anything that must arrive goes on the stream.
- `Transport::open` and the stream both depend on the order: handshake, HTTP/3, CONNECT answer 200, then the stream with the `0x41` head. Writing to `state.out` before Open is refused by `send`.
- WebSocket masking: the server refuses unmasked client frames, and this client closes on a masked server frame.
- `frames()` drops a binary message when `bytes_` is empty. File sockets and room sockets must set it.
- Number handling in `wire.cpp`: integers beyond 2^53-1 become floats; a whole float stays a float. The vector JSON form `{"$v":[x,y,z]}` is the only way to send a vector.
- `Reader::varint` is LEB128; `take_varint` (WebTransport) is the QUIC varint. They are different formats.
- The file protocols differ: WebSocket sends the head as a text frame; WebTransport frames the head with a varint length after a zero byte.
- `Config::insecure` only works for a server on this machine; a home elsewhere is always verified.
- `tls::start()` must run once per process before TLS use.
- PSA is initialized by `tls::start()` in `tls.cpp` (it calls `psa_crypto_init` once), which the `tls::Config` constructor runs. So a `Config` must exist before a `Transport` is used.
- The comment on `Config::roots` says certificate checks outside Mbed TLS use it; `pico::Verifier` is in `pico.cpp` (another part).

## How to change it

1. Add a new room packet kind: add its constant in `src/wire.hpp` (another part), update the summary in `PROTOCOL.md`, make `rooms.cpp` write it with `wire::Writer` or read it with `wire::Reader`, and update the Web SDK and the server so all three stay the same. If it carries a new value type, add a tag constant in `wire.cpp`, a branch in `Writer::value` and a case in `Reader::value`.
2. Change a timeout or size limit: for the WebSocket edit the constants at the top of `websocket.cpp` or `websocket_file.cpp`; for WebTransport edit the constants at the top of `webtransport.cpp` (`kOpenMs`, `kKeepAlive`, `kIdleTimeout`, windows). The server expects a keep-alive well under 30 s.
3. Handle a new WebTransport error status: add a branch in `advance` in `webtransport.cpp` where the status is mapped (`401`, `404`, `503`), and make sure `client.cpp` understands the new error code.
4. Add a new WebSocket control frame handling: edit `Socket::frames` in `websocket.cpp`. Remember the opcode check that returns false for unknown opcodes.
5. Add a new kind of file head or file answer: it is shared by `Socket::move_file` (`websocket_file.cpp`) and `Transport::file` (`webtransport.cpp`). Keep both in step and update the server routes `/api/socket/file` and the stream head.
