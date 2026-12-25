# native-core — part 4: realtime, rooms, road, siv, storage, timeline, tls

## What this part is

Ansekai is a game backend. The Native SDK is a C++20 library that a game links to talk to it. This part holds the "second half" of that library: the pieces that listen to live data, join rooms, store small things on disk, blend positions over time, and talk TLS.

Words you need first:

- **Client** = the one object a game makes. It owns everything else (see `client.hpp`, another part).
- **Home** = the server that holds the game. **Main** is the central server. A **node** is a regional server. A **room** is a live match on a server where players meet and the room's code runs. A **plugin** is a script (Luau) that runs on the server. **Kumi** is the visual way to make Luau scripts.
- **Realtime Database** = a tree of JSON values with paths like `lobby/players/7`. A game can "hear" a path and gets told when it changes.
- **Link** = a long-lived connection over TCP or UDP (`link.hpp`). **WebSocket** and **WebTransport** are other long-lived roads. A **road** is the common idea: a connection that stays open and carries calls.
- **Self packet** = a sealed (encrypted + authenticated) packet that a link sends. `siv.cpp` seals them.
- **World / sync** = objects (players, props) whose position and rotation the room shares. **Tsunagi** is Ansekai's server-side io_uring network engine, **Kura** is the server's object store; neither is used directly here, they are the server side of what this part talks to.

What is in this part: `realtime.*` (listening to database changes), `rooms.*` (one room the player is in, plus the sync of objects), `road.hpp` (the interface of a road), `roots.hpp` (the built-in trusted certificates), `siv.*` (AES-GCM-SIV encryption), `storage.*` (a small JSON file on the device), `timeline.*` (snapshots of numbers over time) and `tls.cpp` (TLS connections).

Note: `PROTOCOL.md` is not in this part's file list, so its summary is not here. This part does contain the pieces of the wire format that a room reads and writes (packet kinds in `Room::bytes` and `Room::move`).

## How it works from start to finish

### Realtime

```
game: client.realtime().subscribe("lobby", listener)
   -> Realtime::subscribe  -> starts thread running Realtime::loop (first listener only)
loop:
   not connected  -> connect()  (a realtime.ping call; ok => connected, every path becomes "fresh")
   connected      -> watch(path) for every fresh path: realtime.subscribe, then list pages,
                     deliver() each entry; then deliver "deleted" for known paths that vanished
                  -> ping() every 20 s (5 s on UDP): realtime.ping, compare revision,
                     if a path knows less: realtime.sync since=<oldest known> and deliver() what was missed
   server pushes an event on the socket -> Client calls Realtime::push -> deliver()
   socket dies -> Client calls Realtime::lost -> reconnect with backoff
deliver(): every listener remembers the revision it heard of each path, drops duplicates, queues its call with client_.later
           (the game's own thread runs it when it polls)
```

### Rooms

```
Client joins a room: makes Room, then Room::attach(socket | link | transport, info)
   attach -> listen(...) on the road, then hello(): say("hello") -> emits RoomEvent::Joined
road delivers a message -> Room::text (JSON format) or Room::bytes (binary format)
   -> clock / change / event -> emit(...) -> client_.later -> RoomListener on the game thread
game calls say(), input(), spawn(), move() ... -> sent on whichever road the room has
leave() -> say("leave") then end(); destructor closes the road
```

### TLS

```
Config (once per client): roots + random numbers + ticket cache
Session::handshake: try TLS 1.3 with picotls (X25519MLKEM768 key exchange first)
   if the server refuses the version -> close, reconnect, speak TLS 1.2 with Mbed TLS (classic)
Session::send / receive: same API for both stacks
```

## Files

### `src/realtime.hpp` — the Realtime class and its types

Declares `Change`, `Listener` and `Realtime`. Included by `client.hpp` and `realtime.cpp`.

#### `struct Change`
What a listener hears. Fields: `subscription` (the id returned by `subscribe`), `path`, `value` (JSON text, `"null"` when deleted), `deleted` (bool), `revision` (the server's number for this change; higher means newer).

#### `using Listener`
`std::function<void(const Change &)>`. The function a game gives to `subscribe`.

#### `class Realtime`
The Realtime Database as a game hears it, on a connection of its own. Not copyable. Members worth knowing: `thread_` (the worker), `mutex_` and `wake_` (lock and wake-up signal), `listeners_` (id to a `Heard`: its path, its listener and `seen`, the newest `Seen` revision it heard of every path, because a change can arrive twice and another listener on the same path starts with what is there now), `known_` (for each watched path the revision up to which nothing of it is missing), `fresh_` (paths the server does not yet send us), `forgotten_` (paths nobody hears now), `connected_`, `refresh_`, `next_ping_`, `retry_at_`, `retry_ms_`, `worked_` (when the first path of this connection was heard), `next_id_`.
Public methods are described under `realtime.cpp` below.

### `src/realtime.cpp` — the worker thread of Realtime

Constants at the top: `kPing` (20 s), `kUdpPing` (5 s), `kFirstRetryMs` (1000), `kLastRetryMs` (30000), `kSteady` (10 s). UDP pings faster because a lost change on UDP has no other way to show up, and a router forgets a quiet UDP road.

#### `covers(watched, path)` (private helper)
True when `path` is exactly the watched path or lives under it (the next character after the watched text must be `/`). The empty watched path covers everything. Example: watched `lobby` covers `lobby/a` but not `lobbyx`.

#### `silent(result)` (private helper)
True when the error is `network_error` or `timeout`. Only silence means the road is gone. Any other error (a refusal) means the server is alive.

#### `body_of(result)` (private helper)
Parses the result body as JSON; gives an empty object if it is not a JSON object.

#### `Realtime::Clock` (private alias)
`std::chrono::steady_clock`, used for `next_ping_` and `retry_at_`.

#### `Realtime::Realtime(Client &)`
Stores the client and sets the first retry delay. Does not start a thread. Created by `Client` (`realtime_ = make_unique<Realtime>`).

#### `Realtime::~Realtime()` and `Realtime::stop()`
`stop` sets `stopping_`, wakes the thread and joins it. The destructor calls it. `Client` also calls `stop` on shutdown. Safe to call twice.

#### `Realtime::subscribe(path, listener)`
Adds a listener, returns its id (0 if already stopping). Puts the path in `fresh_`, removes it from `forgotten_`. Starts the thread if this is the first listener (it sets `retry_at_` to now first, so the first connect is tried at once; a game that never listens never has the thread). Wakes the thread. Empty path = hear the whole game. Called from the C API through the client.

#### `Realtime::unsubscribe(id)`
Removes the listener. If no other listener has the same path, the path moves from `fresh_` to `forgotten_` so the thread tells the server. Unknown id does nothing.
Its `known_` goes too.

#### `Realtime::push(text)`
Called by `Client` when a message arrives on a socket. Parses JSON; if it is an object with `"event": "realtime"` it calls `deliver`. Anything else is ignored.

#### `Realtime::lost()`
Called by `Client` when the socket ended. If connected, marks not connected and retries at once (`retry_at_ = now`). Wakes the thread.

#### `Realtime::signed_in_changed()`
Called by `Client` after sign in/out (what the player may hear changed). Sets `refresh_` so every path is told to the server again. `ping` also calls it when the server says `reset`.
#### `Realtime::moved()`
Called by `Client` when another road took over from the one the server sent the changes to. It asks for every path again on the new one, like `signed_in_changed`, and sets the next ping by what that one is: UDP needs one after 5 seconds, not after the 20 of a WebSocket.

#### `Realtime::loop()` (thread body) and `Realtime::round(pool)`
`loop` makes its own `http::Pool` and runs `round` until it returns false (the client stops). An exception in a round, like an answer of the wrong shape, counts as `failed()`: the next round connects again. A round: under the lock it waits until something to do (stop, forgotten paths, fresh paths or refresh when connected, or retry time when not connected). Then decides:
- No listeners: if it was connected, set `release` (the client goes back to plain HTTP via `release_live`), and forget all state (`known_`).
- Not connected: `connect_now` when the retry time has come.
- Connected: take the fresh and forgotten lists, decide whether to ping.
Then, outside the lock (it never holds its lock while calling the network): release, connect, send `realtime.unsubscribe` for forgotten paths, `watch` for fresh paths, `ping` if due. Any silent failure calls `failed()`.

#### `Realtime::connect(pool)`
Sends `realtime.ping`, the only call that may open a road. Without an answer, returns false. Otherwise sets `connected_`, forgets `worked_`, sets the next ping (5 s for UDP, 20 s else, from `client_.protocol_of("realtime")`) and puts every listener path in `fresh_` so everything is told to the server again. Changes made while away show up as changes.

#### `Realtime::failed()`, `Realtime::again()`
`failed` is for a call that got no answer, `lost` for a road that said so itself; one break counts once. Both end in `again`, which marks not connected and sets the retry time using exponential backoff with jitter: wait `retry_ms_` times a random number between 0.5 and 1.0, then double `retry_ms_` up to 30 s. This stops all clients hitting a returning server together. Only a connection that carried a subscription (`worked_`, set in `watch`) for `kSteady` starts the wait over, so a proxy that opens every connection and closes it again is asked less and less.

#### `Realtime::watch(pool, path)`
Calls `realtime.subscribe` for the path. The answer has `revision` and `entries` (each `path`, `value`, `version`) and maybe `next`. It delivers each entry, and while `next` is a string it calls `realtime.list` with `after`. Then every path under `path` that a listener knew and that isn't among the entries is delivered as deleted, once (it was deleted while the client was away). `known_[path]` becomes the revision of the page, unless the game stopped the path meanwhile. Returns false only on silence. Note: the deleted change carries the page's `revision`, a listener that heard something newer drops it.

#### `Realtime::ping(pool)`
Sets the next ping time, calls `realtime.ping`. The oldest revision in `known_` counts: a path that was asked for later knows more than an older one may have missed. If it is behind the server's `revision`, `realtime.sync` is called with `since` that oldest one, each change is delivered and every path knows the new revision. If the answer says `reset` (too much was missed) it calls `signed_in_changed` to ask for every path again. A `revision` below what a path knows means that the game started counting again: what the listeners saw is forgotten and every path is asked for again.

#### `Realtime::deliver(change)`
Under the lock: for every listener whose path covers the changed one, a revision that isn't newer than the one in its `seen` is old or a duplicate and is dropped, otherwise it is stored and the id collected. Builds a `Change` (value dumped to JSON text, `"null"` when deleted) and for each collected listener queues `client_.later(...)`. The queued job looks the listener up again (a listener that stopped before the game polled hears nothing), copies it, then calls it. So listeners run on the game's polling thread, not on the realtime thread.

### `src/road.hpp` — interface of a road

Only declarations; no .cpp. Includes `http.hpp` for `http::Source`.

#### `struct FileMove`
Describes one file transfer on a road: `head` (JSON text such as `{"method":"upload","key","token","size",...}` or `{"method":"download","key","token","id",...}`), `body` (`http::Source *` with the upload bytes), `sink` (called with downloaded bytes; return false to stop) and `progress` (called with done and total; returning false stops the move with "aborted").
And `stop`, a `net::Stop` that ends a file that waits and moves nothing.

#### `class Road`
Abstract connection that stays open and carries a module's calls: WebSocket, WebTransport, TCP or UDP. Methods:
- `protocol()` returns "websocket", "webtransport", "tcp" or "udp".
- `alive()`.
- `call(method, params, token, error)` sends a call and waits for the reply `{"status","body","protocol","lane"}`; returns `nullopt` and sets `error` on failure. The error says how far the call came: `network_error` never left whole, `connection_lost` left before the road ended, `timeout` heard nothing in time.
- `answers(wait_ms)` asks the server for a sign of life with something that changes nothing and counts for no limit.
- `stale()` says that new calls go another way: the server may have forgotten the road, or nothing at all was heard on it while a call waited its whole time (`silent_`, which `silent()` gives).
- `quiet()` is how long ago the server was last heard (`heard_`), `worked()` how long it was heard after the road opened, `count_silence()` is true for the first who finds the road silent.
- `fits(size)` default true; TCP and UDP override it, UDP carries one packet.
- `carries_files()` default false.
- `file(move, error)` default sets `error = "unsupported"` and returns `nullopt`. A road that carries files returns `{"status","headers","body","length"}`. For an upload `network_error` means that its bytes never went out whole.
- `shutdown()` stops without waiting for the reader, `close()` also waits for it.
Three classes derive from `Road`: `ws::Socket` (`websocket.hpp`), `wt::Transport` (`webtransport.hpp`) and `link::Link` (`link.hpp`). `Room` holds one of them.

### `src/rooms.hpp` — Room class and RoomEvent

#### `enum class RoomEvent`
What a game hears about a room: `Joined`=1 (`{"info","players"}`), `Message`=2 (sent by the room code), `State`=3 (`{"set","removed","full","time"}`), `Closed`=4 (`{"reason","result"}`), `Kicked`=5, `Lost`=6 (connection dropped without the room ending), `Failed`=7 (joining failed, the error says why), `SyncSpawned`=8 (an object of another player), `SyncDespawned`=9, `SyncCorrected`=10 (the room took back a move of ours), `SyncAuthority`=11 (who holds a world object now; null means the server).

#### `struct Room::Own` (private)
One object this player moves: `epoch` (uint32, the corrections taken, starts 0) and `seq` (uint64, count of moves sent, starts 0). Stored in `own_` by object number.

#### `using RoomListener`
`function<void(uint64_t room, RoomEvent, const std::string &data, const std::string &error)>`.

#### `class Room`
One room this player is in. Its road stays open until the room or the player leaves. It can use a WebSocket (`socket_`), a link (`link_`) or WebTransport (`transport_`); only one is set. Other members: `binary_` (binary or JSON format), `ended_`, `joined_` (before hello worked, a drop is a failed join, not a lost room), `offset_` (room clock minus local clock), `rtt_`, `state_` (the whole state as JSON), `names_` (state keys by number, the binary format names a key once), `state_seq_`, `own_` (our synced objects with `epoch` and `seq`), `others_` (a `Timeline` of ten numbers per other player's object), `listed_at_`, `full_time_`, `full_seen_`, `replies_` and `answered_` (binary replies by call id), `next_id_`.

#### `double local_seconds()`
Declared here, defined in `rooms.cpp`.

### `src/rooms.cpp` — a player inside a room

Constant `kClockSmoothing` = 0.2: how much one room ping moves the clock offset.

#### `local_seconds()`
Seconds since 1970 that never jumps back: it takes the wall clock once (static `anchor`) and adds the steady clock elapsed since. Used for all room time math.

#### `Room::Room(...)`
Stores client, handle, format and listener. Created by `Client`.

#### `Room::~Room()`
Calls `end()` then closes whichever road exists. The comment says never on the socket's own thread: the client lets a room go from its own threads.

#### `Room::attach(shared_ptr<ws::Socket>, info, error)`
Takes the socket, sets three listeners (text, lost, bytes), then `hello`. Returns false with `error` if hello failed.

#### `Room::attach(shared_ptr<link::Link>, info, error)`
Same over TCP/UDP. A link has one kind of packet for both formats, so the callback decides: first byte >= 0x80 means binary (`bytes`), otherwise `text`.

#### `Room::attach(shared_ptr<wt::Transport>, info, error)`
Same over WebTransport (binary format only, per the header comment).

#### `Room::protocol()`
Returns the link's or transport's protocol name, "websocket" if neither.

#### `Room::hello(info, error)` (private)
Calls `say("hello")`, which waits `kHelloMs` (4 s) on a link and on WebTransport, where a WebSocket can take their place, and the time of a call on a WebSocket. On error sets `error` and returns false. Otherwise sets `joined_` and emits `Joined` with `{"info", "players"}` (players from the reply, or an empty array).
A `connection_lost` becomes `network_error` here: whether the room heard it or not, the player isn't in it without the connection.

#### `Room::say(type, data)`
A call that the room answers. Copies the road pointers under the lock (null if ended). If no road is alive, returns error `room_not_found`. Then, by road:
- **Link**: binary writes `kCall`, varint 0, text type, value; JSON sends `{"method","params":{"data"}}`. Calls `link->request`. Binary reply must start with `kReply`, then varint (id), varint status, value (body). A wrong first byte or a `wire::Broken` becomes `network_error`.
- **Socket or transport, binary**: allocates an id, stores a null slot in `replies_`, sends `kCall`, then waits on `answered_` up to `client_.timeout_ms()` until the slot is filled or the room ended. No packet: `timeout` when nothing came in time, `connection_lost` when the call had left before the room ended, else `network_error`.
- **Socket, JSON**: `socket->request({"type","data"})`.
Result: `status` and `body`; if status >= 400 the error is the body's `error` string or `room_error`.
Side effects: network traffic, may block up to the timeout.
Without a reply the error says whether the call left, like the one of a road.

#### `Room::input(data)`
A message without waiting, for per-frame input. Builds a `kInput` packet and calls `post("message", data, packet)`. The JSON format has no input packet, so a "message" with no waited reply does the same.

#### `Room::post(type, data, packet)` (private)
Sends what the next one makes old, without waiting for an answer or for the network: the thread of the game calls it every frame. WebTransport: `send_datagram(packet)` (may be lost, the next one says the same or more). Link: binary `post(packet)` or JSON `post({"method","params"})`. Socket: `offer`, binary or JSON `{"id":0,"type","data"}`. While the network takes nothing only the newest 32 wait. Returns false if no road.

#### `Room::leave()`
`say("leave")` then `end()`. No more events come.

#### `Room::server_time()`
`local_seconds() + offset_` (offset 0 before the first ping).

#### `Room::ping()`
Round trip in seconds, or -1 before the room measured it.

#### `Room::state_json()`
The whole state as JSON text, under the lock.

#### `whole(value)` (private helper)
True for an integer from 0 to UINT32_MAX. Needed because the binary format gives signed integers and JSON may give unsigned ones.

#### `Room::spawn(options)`
Makes an object this player moves. Binary format only: with JSON it returns status 400 and error `sync_needs_binary`. Calls `say("sync.spawn")`; if the reply has a valid `object` number, adds it to `own_`.

#### `Room::despawn(object)`
`say("sync.despawn")`; on success removes it from `own_`.

#### `Room::adopt(data)` (private)
Handles an object of another player. Returns false (already known) if the owner is us, or it is in `own_` or `others_`. Otherwise makes a `Timeline(10, 1.0)` (ten numbers: position x,y,z, rotation x,y,z,w, velocity x,y,z; one second of snapshots), starts from default values (identity rotation, `w=1`), fills position and rotation from the data when they are arrays of the right size, and pushes the first snapshot at the room time. Returns true. Uses `client_.player()` to learn our id. Callers: `list`, `event` (`sync.spawned`, `sync.authority`).

#### `Room::list()`
`say("sync.list")`: every object of the room. For each object we did not know, `adopt` and emit `SyncSpawned`. Used after a lost spawn. Called also via `Client::sync_list`.

#### `Room::move(object, position, rotation, velocity)`
Sends where one of our objects is now. Returns false if not ours or ended. Builds a `kMove` packet: object, `epoch`, a growing `seq`, f64 time (`server_time()`), then 3 + 4 + 3 floats. Sent with `post("sync.move", ...)`. The epoch tells the room which corrections the client took; the room drops moves of an older epoch. Called every frame from the C API.

#### `Room::sample(object, time, position, rotation, velocity)`
Where an object of another player was at a time, from its `Timeline`. False if unknown or there is no snapshot yet. The rotation numbers are blended one by one then divided by their length to make a quaternion again (if the length is 0 it gives identity).

#### `Room::emit(event, data, error)`
Queues the listener call through `client_.later`, so the game hears it on its polling thread, in order. When its turn comes and the game let the room go meanwhile, it isn't called. Public.

#### `Room::text(text)` (private)
JSON format. Ignores anything not an object with a string `event`. `room.ping` with a numeric `time` calls `clock` (with `rtt` if given). `room.state` calls `change`. Anything else goes to `event`, with `data` if present or the whole message.

#### `Room::bytes(packet)` (private)
Binary format; first byte is the kind (constants from `wire.hpp`):
- `kReply` (0x91): read the call id; if a call waits for it, store the packet and wake `answered_`.
- `kEvent` (0x92): name and value, goes to `event`.
- `kPing` (0x94): f64 time and f64 rtt (NaN means none) goes to `clock`.
- `kSync` (0x95): f64 time, a `full` byte, total count if full, then a count and per object: varint id and ten f32 numbers. For each known other object, pushes a snapshot (flipping the sign of the quaternion if it is on the opposite side of the last snapshot so the blend takes the short turn). An object with a number that is not finite keeps its last snapshot. Unknown objects (not own): the spawn was lost, so `missing` is set and the client asks `sync_list`, once a second at most. The parts of a full snapshot share a time; when all `total` objects were seen, objects the client has and the room does not are removed and `SyncDespawned` is emitted.
- `kState` (0x93): seq, `full` byte, time, then new key names, then values by key number, then removed key numbers. Ignored if `seq` is not newer than `state_seq_`. A full state clears the names. Then `change`. On WebTransport it also sends a `kAck` datagram with the newest seq so the room can send what changed since.
The time of a snapshot and of a state is read with `moment`: NaN, an endless one or one beyond `kMaxTime` makes the packet broken. A `wire::Broken` exception drops the packet; the next state is whole again. The fields of events are read with the helpers of `fields.hpp`, an event without its `object` or `epoch` is ignored.

#### `Room::lost()` (private)
Sets `ended_`, wakes waiting calls. Emits `Lost` only if the room had joined and was not already ended.

#### `Room::clock(time, rtt)` (private)
A ping whose time or rtt is not finite, or beyond `kMaxTime`, is ignored. Computes `sample = time + rtt/2 - local_seconds()` and moves `offset_` by 20 percent toward it (the first one sets it). Stores rtt. Then answers with a `kPong` packet (or JSON `pong`) so the room can measure the next round trip.

#### `Room::change(set, removed, full, time)` (private)
Updates `state_` (a full one resets it, removed keys erased, set keys written) and emits `State` with `{"set","removed","full","time"}`.

#### `Room::event(name, data)` (private)
- `sync.spawned`: `adopt`, and emit `SyncSpawned` if new.
- `sync.despawned`: erase from `others_`; emit `SyncDespawned` only if it was there.
- `sync.correction`: for one of our objects, set its `epoch` from the event and emit `SyncCorrected`. The room drops our moves still in flight.
- `sync.authority`: if the owner is us, drop from `others_` and put in `own_` with the event's epoch and seq 0; otherwise remove from `own_` and `adopt` it with an empty owner (drawn from snapshots). Emit `SyncAuthority`.
- `room.message`: emit `Message`.
- `room.kicked`: `end()`, emit `Kicked`.
- `room.closed`: `end()`, emit `Closed` with `{"reason","result"}`.

#### `Room::end()`
Sets `ended_`, wakes waiting calls and calls `shutdown()` on the road (not `close`): the road lives until the room is destroyed. It may run on the road's own thread. Public: the destructor of the client ends every room with it, also one that a call still holds.

### `src/roots.hpp` — built-in trusted roots

#### `kRoots` and `kRootsSize`
`extern` declarations: the Mozilla root certificates in PEM, ended with a zero byte as Mbed TLS wants. The definition is not a source file: `CMakeLists.txt` generates `roots.cpp` from `third_party/cacert.pem` (the bundle curl publishes) at build time. Used by `Config::Config`.

### `src/siv.hpp` and `src/siv.cpp` — AES-GCM-SIV (RFC 8452)

Mbed TLS has AES but not this mode, so it is written here. Used by `link.cpp` to seal and open Self packets (`siv::seal` and `siv::open`). The idea: every message derives its own two keys from the key and the nonce; the tag is POLYVAL of the data under the first key; the text is AES-CTR under the second key, starting from the tag. Constants: `kBlock` 16, `kNonce` 12, `kMaxText` 2^36 (what one key and nonce may seal, from the RFC).

#### `Block`
`std::array<unsigned char,16>`.

#### `class Aes` (private)
Wraps `mbedtls_aes_context`. Constructor sets an encryption key (bits = size*8). `ready()` says whether the key was accepted. `encrypt(block)` does one ECB block. Frees the context in the destructor. Not copyable.

#### `reversed(block)`
Reverses the bytes of a block. POLYVAL is GHASH with blocks turned around.

#### `shift_right(value)`
Shifts the whole block right by one bit in GHASH bit order.

#### `times_x(value)`
Multiplies by x in the GHASH field: shift, and if a bit fell out, XOR `0xE1` into the first byte. Done with a mask, not a branch, so timing does not depend on secrets.

#### `multiply(left, right)`
Product of two field values, 128 rounds, each costing the same whatever the bits are (constant time).

#### `class Polyval` (private)
Starts from the key reversed and multiplied by x. `add(data, size)` takes data in 16-byte blocks (the last one zero padded), reverses each, XORs into the sum and multiplies by the key. `result()` returns the reversed sum.

#### `put_le64(out, value)`
Writes a 64-bit number little endian.

#### `derive(key, nonce, authentication, encryption)`
Makes the two per-message keys: for counter 0 to `2 + key.size()/8 - 1`, AES-encrypt (little-endian counter + nonce) and keep the first 8 bytes of each block. The first 16 bytes are the authentication key, the rest is the encryption key (16 or 32 bytes). Zeroizes the temporary buffer. False if the key is rejected.

#### `tag_of(aes, authentication, nonce, aad, text)`
POLYVAL over aad, text, then a block of the two bit lengths; XOR the nonce into the first 12 bytes, clear the top bit of the last byte, AES-encrypt: that is the 16-byte tag.

#### `counter_mode(aes, tag, in)`
AES-CTR whose first counter block is the tag with its top bit set; only the first 32 bits count up, little endian. The same function seals and opens (XOR).

#### `usable(key, nonce, size)`
Key must be 16 or 32 bytes, nonce 12 bytes, size at most `kMaxText`.

#### `siv::seal(key, nonce, aad, text, out)`
Returns false for bad key/nonce/size. Else `out` = sealed text followed by the 16-byte tag. `aad` is data that is authenticated but not encrypted (link.cpp passes the packet header).

#### `siv::open(key, nonce, aad, sealed, tag, out)`
The tag comes separately (must be 16 bytes). It decrypts first, recomputes the tag of that text and compares every byte without stopping early (the time says nothing about where a forged tag fails). If different it zeroizes the text and returns false and `out` is untouched. Nothing comes out unless the tag matches.

### `src/storage.hpp` and `src/storage.cpp` — what stays on the device

A small JSON object saved in a file. Keys in use (grep in `client.cpp`): `session`, `home`, `content`, `hybrid`. Created by `Client` with `options_.storage_path`.

#### `path_of(text)` (private helper)
Makes a `std::filesystem::path` from a UTF-8 string on every platform (Windows would otherwise use the machine code page).

#### `write_private(path, text)` (private helper)
Writes a new file only its user can read (the file holds the player's token) and puts the name it got into `path`. The name ends in random letters and the file must not exist before, so nothing that waits under a name beside the session file, like a link, is written to. Elsewhere than on Windows `mkstemp` makes it with mode 0600, then a write loop (retries on EINTR) and `close`. On Windows it is `_wfopen` with `x`; the file takes the rights of its folder, which is why the path belongs in a folder of the user. A file that could not be written whole is removed. Returns false on any failure.

#### `Storage::Storage(path)`
Empty path = memory only, gone when the game closes. Otherwise reads the file; if it is not a JSON object it is treated as empty (the player just signs in again).

#### `Storage::get(key)`
Returns the value or JSON null. Under the lock.

#### `Storage::set(key, value)`
A null value removes the key. Writes the file after every change. Under the lock.

#### `Storage::write()` (private)
Creates the parent folders, writes `<path>.tmp.<random>` with `write_private`, then renames it over the real file, so a crash halfway leaves the old file. When the rename fails the new file is removed. Errors are silent (the value then stays only in memory).

### `src/timeline.hpp` and `src/timeline.cpp` — snapshots of numbers over time

A game draws other players a little behind the server (the "render time"), blending between two snapshots; a shot sent with that time is checked against the same moment. Also exported by the C API (`ansekai_timeline` in `capi.cpp`) and used by `Room` for other players' objects.

#### `blend(from, to, amount, angle)` (private helper)
Linear blend; if `angle` is true the difference goes through `std::remainder(delta, 2*pi)` so it turns the short way around.

#### `Timeline::Timeline(count, kept)`
`count` numbers per snapshot; snapshots older than `kept` seconds behind the newest are dropped. A `kept` <= 0 becomes 1.0.

#### `Timeline::push(time, values)`
Leaves out a snapshot whose time or one of whose numbers is not finite. Inserts the others in time order (an older one goes in its place), copying `count` doubles. Then drops snapshots older than `newest - kept`, but always keeps at least two.

#### `Timeline::sample(time, angles, out)`
False when empty or when `time` is NaN. Before the first or after the last snapshot both sides are that snapshot (no extrapolation). Otherwise finds the two around the time and blends each number. Bit `i` of `angles` (for the first 32 numbers) marks number `i` as an angle in radians. Room passes 0 because it blends quaternion parts.

#### `Timeline::clear()` / `Timeline::count()`
Drop all snapshots / return numbers per snapshot.

### `src/tls.cpp` — TLS connections (the declarations are in `tls.hpp`)

Two stacks: **picotls** (TLS 1.3, key exchange X25519MLKEM768 first, a post-quantum hybrid, wrapped by `pico.cpp`) and **Mbed TLS** (used only when the server speaks TLS 1.2 only).

#### `kPersonal` (private)
Personalization string `"ansekai native sdk"` for the random generator.

#### `mutex_init`, `mutex_free`, `mutex_lock`, `mutex_unlock` (private)
Make Mbed TLS use `std::mutex` for its locks (`mbedtls_threading_set_alt`). Lock on an invalid mutex gives `MBEDTLS_ERR_THREADING_BAD_INPUT_DATA`.

#### `send_bio`, `receive_bio`, `receive_now` (private)
Callbacks so Mbed TLS reads and writes through the SDK's `net::Socket`. `receive_bio` has a timeout (timeout becomes `MBEDTLS_ERR_SSL_TIMEOUT`, closed becomes 0). `receive_now` never waits (timeout becomes `WANT_READ`); used after `stop_waiting`.
Their context is `Session::Wire`: the socket and how long a write may wait, or, once the session doesn't wait anymore (`kept`), a text the bytes go into instead.

#### `receive_classic(context, data, size, waiting)` (private)
Reads from Mbed TLS. If nothing is there and the session does not wait, returns `net::kTimeout`. Loops past `WANT_READ/WRITE` and TLS 1.3 session tickets. Peer close gives `net::kClosed`; other negatives give `net::kFailed`.

#### `tls::start()`
Once per process (`std::call_once`): set the thread locks and `psa_crypto_init()`. Also called by `kem.cpp` and `Config`.

#### `Config::Config(extra_pem, insecure, timeout_ms)`
Starts entropy and random generator (error `no_random` if seeding fails), parses `kRoots` (unknown roots are skipped), parses `extra_pem` if given (error `invalid_ca_pem` if bad), sets the Mbed TLS client config: minimum TLS 1.2, verify mode OPTIONAL when `insecure` (so the handshake can read the result) else REQUIRED, the root chain, the RNG and the read timeout. `Config::error()` returns the stored error.

#### `Config::~Config()`
Frees all four Mbed TLS objects.

#### `Config::get()`, `error()`, `roots()`, `timeout_ms()`
Accessors. `roots()` casts away const because Mbed TLS wants a non-const pointer but does not change it; the picotls verifier uses it.

#### `Config::take_ticket(server)` / `keep_ticket(server, ticket, lifetime)`
A session ticket cache by `host:port` (guarded by `tickets_mutex_`). A ticket lets a connection come back without the server sending its certificate. `take_ticket` removes it (each is used once) and returns empty if expired. `keep_ticket` stores it with a lifetime: 3600 s if the server said 0, never more than 86400 s.

#### `Config::remember_hybrid(known, changed)` / `knows_hybrid(server)` / `accept_group(server, host, hybrid)`
The servers, by `host:port` (`quic://host:port` for WebTransport), that agreed on X25519MLKEM768 once. `Client` gives the list of the session file and saves it when `changed` is called. `accept_group` runs after every TLS 1.3 handshake: with the hybrid the server joins the list (not one whose certificate `insecure` skipped, and not more than `kMaxHybrid`), without it the answer is false for a server on the list and the connection ends with `tls_error`.

#### `Config::insecure(host)`
True only when `insecure` was set AND `net::loopback(host)`: `localhost`, an address in 127.0.0.0/8 or `::1`. A home elsewhere is always checked.

#### `struct Session::Modern`
Holds the picotls state: context, verifier, tickets, the ticket text, the `ptls_t`, handshake properties, `in` (bytes read from the socket and not yet decrypted) and `plain` (decrypted bytes not yet taken). The destructor frees the `ptls_t`.

#### `kPeerAlert` (private)
`PTLS_ERROR_CLASS_PEER_ALERT`. Added to an alert number to compare with what `ptls_handshake` and `ptls_receive` return when the other side sent an alert.

#### `flush(socket, buffer, timeout_ms)` (private helper)
Sends everything picotls put in a buffer, waiting at most `timeout_ms` for a network that takes nothing, and disposes it. Returns the count or an error of `net`.

#### `Session::Session(config, socket)` / `Session::~Session()`
The constructor inits the Mbed TLS context. The destructor gives the network the `goodbye()` of a session that waits, without waiting for it, then frees. One that doesn't wait said it through its outbox.

#### `Session::goodbye()`
The bytes that say no more comes: a close notify of Mbed TLS or a close_notify alert of picotls (only if the handshake finished).

#### `Session::handshake(host, port, error)`
Deadline = config timeout. Builds a picotls client (`pico::configure`), loads a ticket if one is cached (`pico::remember`; the key exchange still runs so the key stays new and quantum safe), sets the server name unless the host is a numeric address. Loop: `ptls_handshake`, flush output, read more from the socket when in progress. On success returns true (extra bytes after the handshake stay in `in`). On success `accept_group` still has to agree. If the server sends a peer alert `PROTOCOL_VERSION` or `HANDSHAKE_FAILURE` and is not known for the hybrid (an alert this early can come from anyone on the way), it drops picotls, closes and reconnects the socket, then runs `classic_handshake`. Errors: `network_error`, `timeout`, `certificate_error` (bad certificate), `tls_error`.

#### `Session::classic_handshake(host, error)` (private)
TLS 1.2 with Mbed TLS: set up, set the BIO and hostname, loop `mbedtls_ssl_handshake`. A failed certificate check is `certificate_error` unless `config_.insecure(host)`. Timeout gives `timeout`, other failures `tls_error`.

#### `Session::resumed()`
True when picotls did a PSK (ticket) handshake: the server sent no certificate.

#### `Session::group()`
The key exchange name from `pico::group_name`, `"TLS 1.2"` for classic, empty before the handshake.

#### `Session::stop_waiting()`
Reads never wait from now on and return `net::kTimeout` when nothing is there (for a socket another thread watches), and nothing is written to the socket here anymore: what goes out comes from `seal`. Classic: swaps the BIO to `receive_now`.

#### `Session::seal(message, out)`
What goes on the wire for a message: one or more records. For an `Outbox`, which writes them when the network takes them. False when it couldn't be sealed.

#### `Session::idle()`
Between two requests of the HTTP client: is the other side still there and silent. Reads without waiting; tickets of TLS count as nothing, a close or data nobody asked for gives false.

#### `Session::send(data, size)`
Picotls: `ptls_send` then flush; returns size, or `net::kTimeout` when the network took nothing for the whole wait, or `net::kFailed`. Classic: loops `mbedtls_ssl_write` until all is written.

#### `Session::receive(data, size)`
Classic: `receive_classic`. Picotls: first gives bytes already in `plain`; else decrypts bytes in `in` (a post-handshake ticket decrypts to nothing and the loop goes on); else reads the socket (waits up to the config timeout if `waiting_`, else not at all). A close_notify alert gives `net::kClosed`, other errors `net::kFailed`.

## Settings, constants and limits

| Name | Value | Meaning |
|---|---|---|
| `kPing` (realtime.cpp) | 20 s | Realtime ping interval |
| `kUdpPing` | 5 s | Ping interval when the realtime module runs on UDP |
| `kFirstRetryMs` | 1000 | First reconnect delay |
| `kLastRetryMs` | 30000 | Largest reconnect delay (before jitter 0.5 to 1.0) |
| `kClockSmoothing` (rooms.cpp) | 0.2 | Weight of one room ping on the clock offset |
| Timeline for other objects | 10 numbers, 1.0 s kept | position 3, rotation 4, velocity 3 |
| Sync request rate | once per second | `listed_at_` limits `sync_list` |
| `kBlock`, `kNonce` (siv.cpp) | 16, 12 | AES block and nonce size |
| `kMaxText` | 2^36 bytes | RFC 8452 limit per key and nonce |
| SIV key | 16 or 32 bytes | AES-128 or AES-256 |
| Ticket lifetime | 3600 s if 0, max 86400 s | `Config::keep_ticket` |
| `kMaxHybrid` (tls.cpp) | 64 | servers remembered for the hybrid, the first ones stay |
| `kMaxTime` (rooms.cpp) | 1e12 s | a time of a room beyond this is none |
| Storage file mode | 0600 | owner only (non-Windows) |
| `kPersonal` | "ansekai native sdk" | RNG personalization |
| Packet kinds (wire.hpp) | call 0x81, input 0x82, ack 0x83, pong 0x84, move 0x85, reply 0x91, event 0x92, state 0x93, ping 0x94, sync 0x95 | Binary room format |
| Link text vs binary | first byte >= 0x80 is binary | `Room::attach(link)` |

## Things that bite

- **Never hold the Realtime lock while calling the network.** `loop` copies lists under the lock and calls out after. Keep that.
- **Listeners run later.** `deliver` queues through `client_.later`; the listener runs when the game polls, and a listener removed meanwhile hears nothing.
- **Revision dedupe.** The `seen` of a listener drops any change that isn't newer than the last one it heard for that path. `known_` is something else: up to where nothing of a watched path is missing. Never raise it for a path because another path was asked for.
- **Backoff jitter.** `again()` is only for a connection that ended or kept silent; a refusal from a live server does not trigger a reconnect.
- **Room destruction.** `end()` only `shutdown`s the road; `close` happens in the destructor, which must not run on the road's thread.
- **Reply slots.** In the binary `say`, a slot in `replies_` is created before sending and erased after; if the room ends, waiting calls wake and give `connection_lost`, or `network_error` when they never left.
- **Binary only for sync.** `spawn` refuses JSON rooms with `sync_needs_binary`; `move` builds binary packets always.
- **Epoch order.** On `sync.correction` the epoch must change before the next `move`, or the room drops moves. On `sync.authority` the object restarts at seq 0.
- **Quaternion sign.** Snapshots are flipped when on the opposite side of the last one; do not remove or avatars spin the long way. Note `Room::sample` blends parts and renormalizes.
- **Full snapshots come in parts.** Despawn detection only runs when `full_seen_.size() >= total` for the same `time`.
- **State seq.** Older `kState` packets are dropped; a datagram can arrive out of order on WebTransport.
- **SIV is hand written crypto.** Do not change field math without the RFC 8452 test vectors (unclear: where the tests live; not in this part). Key and nonce length are checked by `usable`; a nonce reused with the same key leaks only equality (SIV property), but keep nonces unique anyway.
- **TLS fallback reconnects.** On TLS 1.2 fallback the socket is closed and connected again, so anything that kept the old connection state is invalid.
- **`insecure` is local only.** Even with the flag, any host that is not localhost/127.x/::1 is verified.
- **The hybrid is remembered.** A server that stops offering X25519MLKEM768 on the same host and port is refused by every client that knew it before. The list is `hybrid` in the session file.
- **Tickets are single use** and skip the certificate; the handshake still does a fresh key exchange.
- **Storage writes errors silently**; a read-only folder means the session is not kept.
- **Thread safety of Storage** is a mutex around each call; the file is rewritten whole on every `set`.

## How to change it

1. **Add a new room event.** Add a value to `RoomEvent` in `rooms.hpp` (keep numbers stable; they cross the C API). Handle the event name in `Room::event` in `rooms.cpp` and call `emit`. Then map it in `capi.cpp` and the other SDKs' enum lists (outside this part).
2. **Add a new binary packet kind.** Add the constant in `wire.hpp`, write it with `wire::Writer` and send via `post`, or read it as a new `else if (kind == ...)` branch in `Room::bytes`. Keep the `try/catch wire::Broken`.
3. **Change realtime timing.** Edit `kPing`, `kUdpPing`, `kFirstRetryMs`, `kLastRetryMs`, `kSteady` at the top of `realtime.cpp`. Backoff is in `Realtime::again`.
4. **Store a new thing on the device.** Call `storage_.get("name")` / `storage_.set("name", json)` from `Client` (see how `home`, `session`, `content` are used); nothing to change in `storage.cpp`.
5. **Add a root certificate.** Add the PEM to `third_party/cacert.pem`; `CMakeLists.txt` regenerates `roots.cpp`. For one game only use the `ca_pem` option, parsed in `Config::Config`.
6. **Change what `Timeline` blends.** Pass a different `count` when constructing and use the `angles` bit mask in `sample`; `Room::adopt` and `Room::sample` fix the layout at ten numbers, so changing it means editing both and the packet parsing in `Room::bytes` (`kSync`).
