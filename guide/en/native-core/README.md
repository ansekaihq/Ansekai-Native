# native-core: module index

Module `native-core` of the repo Ansekai-Native (`SDKs/native` in the main repo). Detailed entries for every function, class and constant are in six part files next to this page. The architecture is in [../../../src/ARCHITECTURE.md](../../../src/ARCHITECTURE.md). Turkish: [../../tr/native-core/README.md](../../tr/native-core/README.md).

## What it is, in plain words

Ansekai is a game backend: a server (or a network of servers) that gives a game accounts, a database, rooms, files, a cache and server scripts. Tsunagi is the io_uring network engine under the server. Kura is the object store. Kumi is the visual/Luau scripting. "main" is the central server, a "node" is an extra regional server, and the "home" of a game is the node that holds it for life.

`native-core` is the client side of this for games: a C++20 library with a C API (`include/ansekai/ansekai.h`). A game links it, makes one `ansekai_client`, and calls functions like `ansekai_login` or `ansekai_match`. It talks to the server over HTTP, WebSocket, TCP or UDP "Self" links, and WebTransport (HTTP/3 on QUIC). It also has its own TLS, its own WebSocket and its own binary room format.

The main rule: calls never block. Each call returns a request id at once, worker threads do the network work, and the answers wait in a queue until the game calls `ansekai_poll`. Callbacks run only there, on the game's thread.

## Where it sits

```
game / engine wrapper (Godot, Unity, C, C++)
        |  C API: ansekai_*            (who calls it)
        v
   native-core  (this module)
        |  HTTP, WebSocket, TCP/UDP Self, WebTransport, TLS
        v
 Ansekai server (main or node)          (what it calls)
```

It calls the operating system sockets and these libraries: Mbed TLS, picotls, mlkem-native, ngtcp2, nghttp3, nlohmann_json. The examples and tests (module `native-tests`, see [../../../tests/ARCHITECTURE.md](../../../tests/ARCHITECTURE.md)) call it.

## Files

| File | What it holds | Where |
|---|---|---|
| `PROTOCOL.md` | The written wire protocol (HTTP, WebSocket, Self packets, rooms, binary format). | [part-1.md](part-1.md#protocolmd--the-written-wire-protocol) |
| `include/ansekai/ansekai.h` | The public C API: options, result, callbacks, every `ansekai_*` function. | [part-1.md](part-1.md#includeansekaiansekaih--the-public-c-api) |
| `src/capi.cpp` | Turns each C function into a call on the C++ `Client`. | [part-1.md](part-1.md#srccapicpp--the-c-api-implemented-on-top-of-the-c-client) |
| `src/client.hpp` | Public types and the private state of `Client`. | [part-2.md](part-2.md#srcclienthpp--public-types-and-the-private-state-of-client) |
| `src/client.cpp` | Route table, worker threads, session, roads, home, rooms, files. | [part-2.md](part-2.md#srcclientcpp--the-implementation) |
| `src/fields.hpp` and `src/fields.cpp` | Safe reads of JSON that a server sent. | [part-2.md](part-2.md#srcclientcpp--the-implementation) |
| `src/net.hpp` | `Socket` and `Datagram` classes and result codes. | [part-3.md](part-3.md#srcnethpp--socket-classes) |
| `src/net.cpp` | Name lookup and TCP/UDP sockets for all platforms. | [part-3.md](part-3.md#srcnetcpp--sockets-and-name-lookup) |
| `src/http.hpp` | `Url`, `Source`, `Request`, `Response`, `Pool`. | [part-3.md](part-3.md#srchttphpp--http-types) |
| `src/http.cpp` | The HTTP/1.1 client with keep-alive. | [part-3.md](part-3.md#srchttpcpp--the-http11-client) |
| `src/kem.hpp` | ML-KEM interface. | [part-3.md](part-3.md#srckemhpp--ml-kem-interface) |
| `src/kem.cpp` | ML-KEM key pair, decapsulation, HKDF link key. | [part-3.md](part-3.md#srckemcpp--ml-kem-and-hkdf) |
| `src/link.hpp` | Self link types: `Session`, `Sealer`, `Link`. | [part-3.md](part-3.md#srclinkhpp--self-link-types) |
| `src/link.cpp` | Seal, send and read Self packets over TCP or UDP. | [part-3.md](part-3.md#srclinkcpp--sealing-sending-and-reading-self-packets) |
| `src/pico.hpp` | picotls glue interface. | [part-3.md](part-3.md#srcpicohpp--picotls-glue-interface) |
| `src/pico.cpp` | Certificates, hybrid X25519MLKEM768 group, tickets. | [part-3.md](part-3.md#srcpicocpp--certificates-the-hybrid-group-tickets) |
| `src/mbedtls/config.h` | Extra Mbed TLS settings. | [part-3.md](part-3.md#srcmbedtlsconfigh--extra-mbed-tls-settings) |
| `src/mbedtls/threading_alt.h` | The mutex type for Mbed TLS. | [part-3.md](part-3.md#srcmbedtlsthreading_alth--the-mutex-type) |
| `src/mlkem/all.c` | Three ML-KEM levels in one file. | [part-3.md](part-3.md#srcmlkemallc--three-ml-kem-levels-in-one-file) |
| `src/mlkem/all.h` | API of the three levels. | [part-3.md](part-3.md#srcmlkemallh--the-api-of-all-three-levels) |
| `src/mlkem/mlkem_config.h` | Configuration for mlkem-native. | [part-3.md](part-3.md#srcmlkemmlkem_configh--configuration-for-mlkem-native) |
| `src/realtime.hpp` | `Realtime` class and `Change`. | [part-4.md](part-4.md#srcrealtimehpp--the-realtime-class-and-its-types) |
| `src/realtime.cpp` | Worker thread that watches Realtime Database paths. | [part-4.md](part-4.md#srcrealtimecpp--the-worker-thread-of-realtime) |
| `src/road.hpp` | The `Road` interface (a connection that stays open). | [part-4.md](part-4.md#srcroadhpp--interface-of-a-road) |
| `src/rooms.hpp` | `Room`, `RoomEvent`, `RoomListener`. | [part-4.md](part-4.md#srcroomshpp--room-class-and-roomevent) |
| `src/rooms.cpp` | A player inside a room: messages, clock, state, synced objects. | [part-4.md](part-4.md#srcroomscpp--a-player-inside-a-room) |
| `src/roots.hpp` | Built-in trusted root certificates. | [part-4.md](part-4.md#srcrootshpp--built-in-trusted-roots) |
| `src/siv.hpp` and `src/siv.cpp` | AES-GCM-SIV (RFC 8452). | [part-4.md](part-4.md#srcsivhpp-and-srcsivcpp--aes-gcm-siv-rfc-8452) |
| `src/storage.hpp` and `src/storage.cpp` | Small file on the device (home, session, content). | [part-4.md](part-4.md#srcstoragehpp-and-srcstoragecpp--what-stays-on-the-device) |
| `src/timeline.hpp` and `src/timeline.cpp` | Snapshots of numbers over time, blended. | [part-4.md](part-4.md#srctimelinehpp-and-srctimelinecpp--snapshots-of-numbers-over-time) |
| `src/tls.cpp` | TLS connections: picotls (1.3) and Mbed TLS (1.2 fallback). | [part-4.md](part-4.md#srctlscpp--tls-connections-the-declarations-are-in-tlshpp) |
| `src/tls.hpp` | Interface of the TLS layer: `Config`, `Session`, `start`. | [part-5.md](part-5.md#srctlshpp--interface-of-the-tls-layer) |
| `src/websocket.hpp` | The `ws::Socket` class. | [part-5.md](part-5.md#srcwebsockethpp--the-websocket-class) |
| `src/websocket.cpp` | Hand-written RFC 6455 WebSocket client. | [part-5.md](part-5.md#srcwebsocketcpp--the-websocket-client) |
| `src/websocket_file.cpp` | Files over a short-lived WebSocket. | [part-5.md](part-5.md#srcwebsocket_filecpp--files-on-a-websocket-of-their-own) |
| `src/webtransport.hpp` | The `wt::Transport` class. | [part-5.md](part-5.md#srcwebtransporthpp--the-webtransport-class) |
| `src/webtransport.cpp` | QUIC and HTTP/3 WebTransport client. | [part-5.md](part-5.md#srcwebtransportcpp--the-quic-and-http3-client) |
| `src/wire.hpp` | Packet bytes, `Broken`, `Writer`, `Reader`. | [part-6.md](part-6.md#srcwirehpp--the-declarations-packet-bytes-broken-writer-reader-is_vector) |
| `src/wire.cpp` | Code of the binary room format (also summarized in part 5). | [part-6.md](part-6.md#srcwirecpp--the-code-of-the-writer-and-the-reader) |
Part 5 also has a short copy of the wire.cpp entry; part 6 is the full one.

## Key concepts

- **Client**: one game on one server. Owns the worker threads, the session and every road.
- **Road** (`road.hpp`): a connection that stays open and carries calls of one module: WebSocket (`ws::Socket`), WebTransport (`wt::Transport`) or a Self link (`link::Link`).
- **Lane**: the client's record for one module key: which protocol is wanted and which road is open.
- **Module**: a group of server methods such as `auth`, `data`, `storage`, `rooms`. A method name is `module.method`.
- **Self packet**: a packet on a TCP or UDP link, sealed with a key that both sides made over TLS (ML-KEM and HKDF).
- **Session**: the saved login (token and player), kept in a small file by `Storage`.
- **Home**: the server that holds the game. Asked for at every start with `GET /api/network/home`, the saved one stands in while there is no answer.
- **Room**: a live match on a server; `Room` is the player's side. **world / sync**: physics sync of objects (`sync.spawn`, `move`, snapshots).
- **Realtime**: the Realtime Database listener: you subscribe to a path and hear changes.
- **Plugin**: a server-side Luau script. The SDK only calls it.
- **Poll**: `ansekai_poll`, the only place callbacks run.
- **Wire**: `wire::Writer` and `wire::Reader`, the binary room format. It must stay equal to the server and the Web SDK.

## Reading order for a newcomer

1. [Part 1](part-1.md): the protocol summary and the public C API. Start here, it is what a game sees.
2. [Part 2](part-2.md): `Client`, the heart.
3. [Part 3](part-3.md): HTTP client, sockets, key exchange, Self links.
4. [Part 5](part-5.md): TLS interface, WebSocket, WebTransport.
5. [Part 4](part-4.md): Realtime, rooms, storage, timeline, TLS code, SIV.
6. [Part 6](part-6.md): the binary room format.
7. Then read [../../../src/ARCHITECTURE.md](../../../src/ARCHITECTURE.md) for threads, locks, failure and "how to change it".
