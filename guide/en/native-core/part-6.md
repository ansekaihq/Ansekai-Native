# native-core — part 6: the room wire format (`wire.hpp`, `wire.cpp`)

## What this part is

Ansekai is a game backend. Tsunagi is its io_uring network engine. A "room" is a place on a server where Luau code (the server scripting language) runs for a match, a lobby or a world. A player talks to a room over a socket. A socket can carry JSON text frames, or binary frames in a compact format. This part is the binary format, as the native SDK reads and writes it.

The two files are small. `src/wire.hpp` declares the packet type bytes, an exception `Broken`, a `Writer` class and a `Reader` class. `src/wire.cpp` holds the code. The header comment says this is "the same as the one of the server and the Web SDK", so the three must stay identical byte for byte.

The format has two layers. First, a packet starts with one byte that says what it is (call, input, ack, pong, move, reply, event, state, ping, sync). Second, many packets carry a "value": a tag byte and then the data (nil, bool, int, float, text, list, map, vector). `Writer` builds both layers; `Reader` parses them. The only user of both is `src/rooms.cpp` (the room client, a different part of this module).

## How it works from start to finish

Sending a call (see `rooms.cpp`, the call-sending code, ids 0 and above):

```
wire::Writer w;
w.byte(wire::kCall).varint(id).text(type).value(data);
send(w.bytes());          // a binary frame
```

Receiving a packet (the packet handler in `rooms.cpp`):

```
wire::Reader r(packet);   // r keeps a reference, packet must outlive r
kind = r.byte();
if kind == kReply  -> varint id, varint status, value body
if kind == kEvent  -> text name, value data
if kind == kPing   -> f64 time, f64 rtt
if kind == kState  -> varint seq, byte full, f64 time, ...
if kind == kSync   -> f64 time, byte full, ...
a bad packet -> Reader throws wire::Broken -> caller catches it and drops the packet
```

A value on the wire:

```
tag byte | payload
0 nil    | nothing
1 false  | nothing
2 true   | nothing
3 int    | zigzag varint
4 float  | 8 bytes (f64, little endian)
5 text   | varint length, then the bytes
6 list   | varint count, then count values
7 map    | varint count, then count times (text key, value)
8 vector | 3 x f32 (12 bytes, little endian)
```

Tiny example. The JSON `{"hp": 5}` becomes: `07 01 02 68 70 03 0A`. That is: map, 1 entry, key of length 2 ("hp"), int tag, varint 10 (5 times 2 because of zigzag).

The `02` is the length of the key, `68 70` is "hp".

## Files

### `src/wire.hpp` — the declarations: packet bytes, `Broken`, `Writer`, `Reader`, `is_vector`

Everything lives in the namespace `ansekai::wire`. It includes `nlohmann/json.hpp` (the JSON library; a value is a `nlohmann::json`) because values pass through the API as JSON. The header includes only what it needs.

#### Packet type constants `kCall` ... `kSync`

`inline constexpr unsigned char` values. The first byte of every binary frame. Client to room: `kCall` 0x81, `kInput` 0x82, `kAck` 0x83, `kPong` 0x84, `kMove` 0x85. Room to client: `kReply` 0x91, `kEvent` 0x92, `kState` 0x93, `kPing` 0x94, `kSync` 0x95 (this is the "snapshot" in PROTOCOL.md). The client sends 0x8x, the room sends 0x9x. Used only in `rooms.cpp`: `kCall` when calling the room (also the first call with id 0 in the match flow), `kInput` for per-frame messages, `kAck` after a state packet, `kPong` after a ping, `kMove` for synced objects, and the 0x9x ones in the receive handler. Only the first byte decides the packet; there is no length prefix (one frame is one packet).

#### `struct Broken : std::runtime_error`

The one exception for a bad packet. Message: "a packet of the room is broken". Thrown by `Reader` on short data, a too-long varint, an unknown tag, or depth over the limit. Also thrown by `Writer::value` when depth is over the limit. `rooms.cpp` catches it in the call code and in the packet handler, and drops the packet instead of crashing. Anyone using `Reader` must catch it.

#### `class Writer`

Builds a byte string. Every method returns `Writer &` so calls chain: `w.byte(x).varint(y)`. State: one private `std::string bytes_`. Not thread safe, one writer per packet.

- `byte(unsigned char)`: append one byte.
- `varint(uint64_t)`: append an unsigned number in 7-bit groups (see the file entry below).
- `f32(float)`, `f64(double)`: append little endian floats.
- `text(const std::string &)`: append a varint length and then the raw bytes. It does not check for valid UTF-8.
- `value(const nlohmann::json &, int depth = 0)`: append a tagged value. Can throw `Broken`. A JSON `{"$v":[x,y,z]}` is written as a vector.
- `bytes()`: the bytes built so far, as a const reference (valid while the writer lives). The caller sends it.

#### `class Reader`

Parses a byte string. Constructor `explicit Reader(const std::string &bytes)` keeps a reference, not a copy, so the string must stay alive and unchanged while reading. It keeps a private `offset_`, starting at 0.

- `byte()`, `varint()`, `f32()`, `f64()`, `text()`: read one item and move the offset. All throw `Broken` when data runs out.
- `value(int depth = 0)`: read a tagged value and return it as `nlohmann::json`.
- `done()`: true when the offset has reached the end. Callers use it to know if more data follows (for example, optional parts of a packet).
- `need(std::size_t)` private: throws `Broken` if fewer than that many bytes remain.

#### `bool is_vector(const nlohmann::json &)`

True if the JSON is an object with exactly one key `$v` whose value is an array of exactly 3 numbers. This is the only way a game names a vector in JSON. Used by `Writer::value`. A grep found no call to it outside `wire.cpp`.

### `src/wire.cpp` — the code of the writer and the reader

Starts with `using` lines and constants, an anonymous namespace with two helpers, then the functions in the order of the header.

#### Value tag constants `kNil` ... `kVector`

File-local `constexpr unsigned char`: `kNil` 0, `kFalse` 1, `kTrue` 2, `kInt` 3, `kFloat` 4, `kText` 5, `kList` 6, `kMap` 7, `kVector` 8. Note the name clash risk with the packet constants: those are in `ansekai::wire`, these are global in this file only.

#### `kMaxDepth` = 32

Nothing nests deeper than 32 levels. Checked as `depth > kMaxDepth` at the start of `value`, so depth 32 is allowed and 33 throws `Broken`. It stops a hostile packet from blowing the stack.

#### `kMaxExact` = 9007199254740991

2^53 - 1, the biggest whole number a double holds exactly. Luau has only doubles for numbers, so larger integers are sent as floats.

#### `little<Number>(Number)` (private helper)

Copies the bytes of a float or double into a string, little endian. On a big endian machine (`std::endian::native == std::endian::big`) it reverses the bytes. Uses `memcpy`, so no alignment or aliasing problem. Called by `Writer::f32` and `Writer::f64`.

#### `from_little<Number>(const char *)` (private helper)

The reverse: reads `sizeof(Number)` bytes, reverses on big endian, copies into a value. Called by `Reader::f32` and `Reader::f64`. The caller must have checked the size with `need` first.

#### `Writer::byte`, `Writer::varint`

`byte` appends one char. `varint` loops: while the value is 128 or more, write the low 7 bits with the top bit set (0x80) and shift right 7; then write the last group without the top bit. Example: 300 becomes `AC 02`. Zero becomes `00`. A uint64 takes at most 10 bytes.

#### `Writer::f32`, `Writer::f64`, `Writer::text`

`f32` and `f64` append through `little`. `text` writes `varint(size)` then the bytes. A NaN float is written as it is (the ping packet uses NaN for an unknown round trip, see PROTOCOL.md).

#### `Writer::value`

Order of checks matters:

1. `depth > kMaxDepth` throws `Broken`.
2. null gives `kNil`. Boolean gives `kTrue` or `kFalse`.
3. Signed integer (and not unsigned): if between -kMaxExact and kMaxExact it writes `kInt` and a zigzag varint: `n >= 0` gives `n * 2`, a negative gives `(-(n+1)) * 2 + 1`. So -1 is 1, 1 is 2, -2 is 3. Small negatives stay small. Outside the range, it writes `kFloat` of the number as a double (it loses precision on purpose).
4. Unsigned integer: if up to kMaxExact, `kInt` and `n * 2`; else `kFloat`.
5. Float: `kFloat` and an f64.
6. String: `kText` and the text.
7. A vector (`is_vector`): `kVector` and three f32. Done before the array and object cases, because a vector is an object in JSON. Note the numbers are converted to float, so precision drops to 32 bits.
8. Array: `kList`, varint count, each item with `depth + 1`.
9. Anything else is treated as an object: `kMap`, varint count, then `text(key)` and the value for each item.

Edge cases: a binary or discarded JSON value falls to the map branch (unclear: the nlohmann `binary` type has no branch of its own and falls to the map branch; what it writes was not checked). Keys come out in the order nlohmann iterates, which is sorted for the default `json` type.

#### `Writer::bytes`

Returns `bytes_`.

#### `Reader::Reader`, `Reader::need`

Constructor stores the reference. `need(size)` throws `Broken` if `offset_ + size > bytes_.size()`.

#### `Reader::byte`

`need(1)`, return the byte at the offset and advance.

#### `Reader::varint`

Reads up to 10 groups (shift 0, 7, ... 63). Each group adds its low 7 bits shifted. If the group's top bit is clear it returns. If 10 groups all have the top bit set it throws `Broken`. Edge case: the 10th group can hold more than 1 meaningful bit; extra bits are silently lost (nothing rejects them).

#### `Reader::f32`, `Reader::f64`

`need(4)` or `need(8)`, then `from_little`, then advance.

#### `Reader::text`

Reads the varint length, then `need(size)`, copies that many bytes with `substr`, advances. The `need` is done before the copy, so a fake length that is simply too big throws `Broken`. Edge case: `need` computes `offset_ + size`, and for a length near 2^64 that sum can wrap around to a small number and pass the check (unclear: not tested; `substr` then clamps to the rest of the data and `offset_` wraps too, so such a packet is not rejected as it should be). The cast `static_cast<std::size_t>(size)` is fine on 64 bit; on a 32 bit platform a length above 4 GB would wrap (unclear: not handled in code).

#### `Reader::value`

Depth check first. Then reads a tag byte and switches:

- `kNil` gives null, `kFalse` false, `kTrue` true.
- `kInt`: reads a varint `raw`; even gives `raw / 2`, odd gives `-(raw / 2) - 1` (the zigzag inverse), as `int64_t`. There is no overflow: `raw / 2` is at most 2^63 - 1, so it fits an `int64_t`, and so does the negative branch.
- `kFloat`: an f64 as a double.
- `kText`: a string.
- `kVector`: three f32, returned as `{"$v": [x, y, z]}`.
- `kList`: reads the count, then that many values into a JSON array. Note it loops `count` times with no limit check on count; but each item needs at least one byte, so a fake huge count stops with `Broken` when data runs out (after the loop has done work only as fast as the data lets it).
- `kMap`: count, then key text and value, set with `items[key] = ...`. A repeated key overwrites the earlier one.
- Any other tag throws `Broken`.

#### `Reader::done`

`offset_ >= bytes_.size()`.

## Settings, constants and limits

| Name | Value | Meaning |
| --- | --- | --- |
| `kCall` | 0x81 | client call: varint id, text type, value data |
| `kInput` | 0x82 | client message nobody waits for (every frame) |
| `kAck` | 0x83 | client acknowledges a state packet by seq |
| `kPong` | 0x84 | client answer to a ping, f64 time |
| `kMove` | 0x85 | owner move of a synced object, ten f32 after the header |
| `kReply` | 0x91 | room reply: varint id, varint status, value body |
| `kEvent` | 0x92 | room event: text name, value data |
| `kState` | 0x93 | room state change |
| `kPing` | 0x94 | room ping: f64 time, f64 rtt |
| `kSync` | 0x95 | snapshot of synced objects |
| `kNil`..`kVector` | 0..8 | value tags: nil, false, true, int, float, text, list, map, vector |
| `kMaxDepth` | 32 | nesting limit, both directions |
| `kMaxExact` | 2^53 - 1 | biggest integer sent as int, bigger goes as float |

## The written protocol (summary of PROTOCOL.md, rooms part)

PROTOCOL.md is the client protocol of the whole SDK. The sections on the room socket and the binary format belong to this part.

Calls over HTTP (they need a signed in player): `rooms.match` (`{template, region?}`, answer `{waiting, region}`), `rooms.current` (newest open room code), `rooms.cancel`, `rooms.create` (only for a template that lets players open rooms), `rooms.list`, `rooms.regions` (`{regions:[{name, probe}], default}`), `rooms.join` (`{room}` gives `{ticket, url, room, webtransport}`). Waiting in line means asking `rooms.current` every second. Without a region the SDK pings the probes and picks the fastest.

The socket: `GET /api/socket?ticket=<ticket>`, at `url` if the room is on another server, else at the home of the game. The first message is `hello`. The client picks JSON (text frames) or binary (binary frames) by the frames it sends. JSON call: `{id, type, data}`, reply `{id, reply:{status, body}}`. Events: `room.message`, `room.state`, `room.ping`, `room.closed`, `room.kicked`. Client types: `hello`, `message` (answers 202), `pong`, `leave`. The room clock is `time + rtt / 2` at the ping; the SDK moves its estimate a fifth of the way per ping.

Binary format: the packet table above is the same as in PROTOCOL.md. A state packet names a key once: new names (count, then varint id and text name), set values (count, then varint id and value), removed ids (count). A full state forgets every name. A state whose seq is not newer than the last is dropped. A message the code sends goes through JSON on the server, so a vector in it arrives as `{x,y,z}`; only state keeps vectors.

Synced objects (binary only): `sync.spawn` (prefab, data up to 1 KB, shape, maxSpeed, step, skin, position, rotation) replies `{object}`; `sync.despawn`. At most 8 per player, 256 per room. The owner sends a `0x85` move every frame, also when still. The room sends snapshots (`0x95`) with objects that moved; once a second one is full, with `total`. Events `sync.spawned`, `sync.despawned`, `sync.correction` (a move taken back, the epoch goes up by one; older-epoch moves are dropped), `sync.authority` (who holds a dynamic object; owner null means the server). The client asks `sync.list` for an object it was never told of, at most once a second.

## Things that bite

- `Reader` holds a reference. Never build it from a temporary string, the data would dangle.
- Every `Reader` call can throw `Broken`. Catch it where packets are handled, or a bad packet from the network crashes the client.
- Order of fields is the whole format. There are no field names or lengths for packets, so writer and reader must agree exactly, and also with the server and the Web SDK.
- Int vs float: a JSON number like `5.0` is a float in nlohmann and is sent as `kFloat`; the other side sees a float, not an int. Integers above 2^53 - 1 become floats and lose precision.
- A vector must be exactly `{"$v":[n,n,n]}` with nothing else in the object, or it is sent as a map. Its parts are narrowed to float.
- The depth limit counts in both directions. Writing a deep value fails with `Broken` too.
- Varints are unsigned. A signed number needs the zigzag step (`kInt` does it; direct `varint()` calls for ids and seq do not and must be non negative).
- Little endian floats are handled by `little` and `from_little`; do not `memcpy` floats straight into frames elsewhere.

## How to change it

- Add a new packet type: add a `k...` constant in `wire.hpp` (pick a free byte, 0x8x client to room, 0x9x room to client), build it with `Writer` where it is sent and parse it with `Reader` in the packet handler of `rooms.cpp`. Change the server and the Web SDK the same way, and add the row to PROTOCOL.md.
- Add a new value type: add a tag constant in `wire.cpp` (next number, 9), a branch in `Writer::value` placed before the array and map fallbacks, and a `case` in `Reader::value`. Update the tag list in PROTOCOL.md and the other implementations.
- Change the depth limit: change `kMaxDepth` in `wire.cpp`, in both the server and the Web SDK too, or one side rejects what the other sends.
- Add a new primitive (for example a 16 bit int): declare it in both `Writer` and `Reader` in `wire.hpp`, implement it in `wire.cpp` using `little` and `from_little` for any multi-byte number.
