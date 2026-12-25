# native-core — part 3: HTTP client, key exchange, Self links, sockets, picotls glue, build configs

## What this part is

Words first, because they come back all the time:

- **Ansekai** is a game backend: a server product that gives games accounts, a database, rooms, files and more. **Tsunagi** is its io_uring network engine on the server side. **Kura** is its object store. **Kumi** is its visual/Luau scripting. **main** is the main server; a **node** is an extra server in another region; a game's **home** is the server that holds that game.
- The **Native SDK** (this repo, Ansekai-Native) is a C++20 library with a C API that a game links. Its central object is `Client` (`client.cpp`, part 2).
- A **link** is a TCP or UDP connection that carries calls. Its packets are **Self packets**: each one is sealed (encrypted and authenticated) with a key that both sides agreed on earlier over TLS.
- A **room** is a place where players meet; a **plugin** is server code in Luau; a **world** and **sync** are the physics sync feature. They only appear in this part as "who uses the link".

The files here:

- `net.hpp/.cpp`: plain TCP (`Socket`) and UDP (`Datagram`) sockets for Windows, Linux, Android and Apple.
- `http.hpp/.cpp`: a small HTTP/1.1 client with a connection pool (`Pool`), an address parser (`Url`).
- `kem.hpp/.cpp`: ML-KEM (post-quantum key exchange) for links, and the key derivation.
- `link.hpp/.cpp`: the TCP/UDP Self link: `Session`, `Sealer`, `Link`.
- `pico.hpp/.cpp`: the glue that lets picotls (TLS 1.3) use Mbed TLS crypto, the SDK's root store, tickets and the hybrid group X25519MLKEM768.
- `mbedtls/config.h`, `mbedtls/threading_alt.h`: extra Mbed TLS settings.
- `mlkem/all.c`, `mlkem/all.h`, `mlkem/mlkem_config.h`: build of the three ML-KEM levels from the mlkem-native library.

## How it works from start to finish

HTTP call:

```
Client (client.cpp) -> http::Pool::send(url, request, error)
   -> open_[url.text()] has a connection?  no -> Socket::connect (+ tls::Session::handshake when https)
   -> write head + body, stream a Source if there is one
   -> Connection::read: status line, headers, body (content-length, chunked or until close)
   -> keep-alive: keep the connection in open_, else erase it
   -> a reused connection that gave nothing is retried once with a fresh one
```

Opening a link (done by `Client::open_link` in `client.cpp`):

```
kem::generate("ml_kem_768")            (only for the ml_kem_* exchanges)
   -> HTTPS call to /api/link/session or /api/rooms/link with the public key
   -> answer holds ciphertext + key (TLS part)
   -> kem::decapsulate -> secret; kem::derive(secret, tls key) -> 32 byte link key
   -> link::session_of(answer) -> Session{id, key, cipher, ports}
   -> Link(udp, session) ; Link::open(host) ; Link::listen(push, lost)
   -> Link::call / request / post
```

TLS 1.3 (used by `tls.cpp` and `webtransport.cpp`): `pico::configure` fills a picotls context (key exchange list with the hybrid first, Mbed TLS ciphers, certificate verifier), `pico::remember` hooks ticket saving, `pico::numeric` decides whether the host may go as a server name, `pico::group_name` names the agreed group.

## Files

### `src/net.hpp` — socket classes

Namespace `ansekai::net`.

#### `kTimeout`, `kClosed`, `kFailed`
Results of a read or write besides a byte count: `-1` timeout (nothing came in time), `-2` the other side closed or the socket is not open, `-3` a real error. Used everywhere that reads: `http.cpp`, `link.cpp`, `tls.cpp`, `websocket.cpp`.

#### `class Stop`, `class Quiet`, `class Outbox`
`Stop` says when the waits of connections end, however long they were asked to be. `within(ms)` sets the end (an earlier one stays), `passed()` tells. One belongs to a client and one to each transfer, and any thread may set it.

`Quiet` says how long ago something was heard. It looks at two clocks: the one that never jumps stands still in some devices that sleep, the one on the wall goes on, the longer time counts.

`Outbox` is what waits to go out on a connection, so a send never holds the thread it comes from. `add(message)` is for what has to go and returns where the message ends in everything this connection sends, `left(end)` says later whether everything up to there went out. `offer(message)` is for what the next one makes old, like the input of a frame: only the newest 32 wait. `flush(socket)` gives the network what it takes now, `stuck(ms)` is true when it took nothing for that long, `finish(socket)` gives a closing connection up to half a second for what has to go. `drop()` forgets everything that waits and takes nothing more, `dropped()` says so: a call that was told that it never left goes another way, the old connection must not send it after all. `seal_with` puts TLS in between; a message is sealed when it is added, an offered one only when it can go. Its owner guards it with a lock.

#### `class Socket`
A TCP connection. The handle is a `std::intptr_t` (a `SOCKET` on Windows, a file descriptor elsewhere); `-1` means closed. Not copyable. It never blocks: every wait has an end, and a `Stop` ends it early. Methods: `connect`, `stop_with`, `send`, `send_some`, `receive`, `ready`, `room`, `close`, `open`. Each one is explained under `net.cpp`.

#### `class Datagram`
A UDP socket tied (with `connect`) to one server: every send goes there and only that server's packets come back. Methods: `connect`, `send`, `receive`, `local_address`, `remote_address`, `close`, `open`. Not copyable.

#### `start()`
Declared here, defined in `net.cpp`.

### `src/net.cpp` — sockets and name lookup

Everything private is in an anonymous namespace, with `#if defined(_WIN32)` splitting Windows from POSIX.

#### Platform helpers (`Native`, `kInvalid`, `last_error`, `would_block`, `full`, `close_native`, `never_block`, `wait`, `wait_connected`)
`Native` is `SOCKET` or `int`. `last_error` returns `WSAGetLastError()` or `errno`. `would_block` says whether an error only means "not yet" (`WSAEWOULDBLOCK`/`EINPROGRESS`/`EAGAIN`), `full` whether the network has no room for a packet right now. `never_block` turns blocking off for good (`ioctlsocket` or `fcntl`). `wait(handle, events, timeout_ms)` is `WSAPoll` or `poll`, and on POSIX it repeats when interrupted by a signal (`EINTR`). `wait_connected` on Windows uses `select`, because old `WSAPoll` (before Windows 10 2004) never reports a refused connect; on POSIX it is `wait(..., POLLOUT, ...)`. `milliseconds(moment)` is a moment of any clock as a number.

#### `kSendFlags`, `native(handle)`, `remaining(deadline)`
`kSendFlags` is `MSG_NOSIGNAL` when it exists (so a closed connection is an error, not a signal that kills the game), else 0. `native` casts the stored `intptr_t` back to the real handle type. `remaining` is the milliseconds left until a deadline, never below 0.

#### `struct Lookup` (private)
Shared state between a name-lookup thread and the one who waits: mutex, condition variable, `finished`, `abandoned`, the `found` list. Held by `shared_ptr`, so whoever finishes last frees the result.

#### `resolve(host, port, type, protocol, timeout_ms, error)` (private)
Gives a `getaddrinfo` list, or `nullptr` with `error`. First tries the host as a number (`AI_NUMERICHOST`): no thread needed. Otherwise sets `error = "network_error"` and runs `getaddrinfo` on a detached thread, because `getaddrinfo` cannot take a time limit. The caller waits `timeout_ms` on the condition variable; if time runs out it marks the lookup `abandoned` (the thread frees the result when it finishes) and returns `nullptr` with `error = "timeout"`. If a thread cannot be made (`std::system_error`) it falls back to a plain blocking lookup. Caller must `freeaddrinfo` the result. Used by `Socket::connect` and `Datagram::connect`.
The wait looks every 50 ms whether its `Stop` passed.

#### `ansekai::net::start()`
On Windows calls `WSAStartup(2.2)` once (`std::call_once`). On other systems it does nothing. Called at the start of both `connect` functions.

#### `Socket::~Socket()`
Calls `close()`.

#### `Socket::connect(host, port, timeout_ms, error)`
Closes any old connection, then looks up the host (counted against the same `timeout_ms`; a deadline is made first). It tries each address in turn: creates a socket, sets `SO_NOSIGPIPE` where it exists (Apple), sets `TCP_NODELAY` (small calls go out at once), switches to non-blocking, calls `connect`, and if it is "in progress" waits with `wait_connected` for the remaining time and reads `SO_ERROR`. Success: back to blocking mode, stores the handle, clears `error`, returns true. Failure: closes the handle, goes to the next address, and stops when the time is gone. `error` is `network_error` for a refused or failed connect, `timeout` when the wait ran out (or the name lookup did). Callers: `http.cpp` (`Pool::send`), `tls.cpp` (reconnect), `link.cpp` (`Link::open` for TCP), `websocket.cpp`.
The socket stays in non-blocking mode after it.

#### `Socket::send(data, size, timeout_ms)`
Writes everything or fails. When the network has no room it waits for some, at most `timeout_ms` at a time: a network that takes nothing for that long gives `kTimeout`, a slow one that goes on takes as long as it needs. `kClosed` when not open, `kFailed` on an error.

#### `Socket::send_some(data, size)`
Writes what the network takes now and returns the count, 0 when it takes nothing. Never waits. `Outbox::flush` uses it.

#### `Socket::stop_with(stop, other)`, `Socket::wait_for(events, timeout_ms)`
`stop_with` names one or two `Stop`s for every wait of this socket (the one of the client, and the one of a file while it moves). `wait_for` is the private wait all others use: with a `Stop` it looks every 50 ms, and once that passed it only looks and never waits.

#### `Socket::receive(data, size, timeout_ms)`
Waits for readability (`POLLIN`) up to `timeout_ms` (0 only looks), then does one `recv`. Returns the byte count, `kTimeout`, `kClosed` (not open, or `recv` returned 0 = the other side closed) or `kFailed`.

#### `Socket::ready(timeout_ms, or_room)`
Waits until there is something to read, with `or_room` also until there is room to write: 1 when there is, 0 when the time ran out, -1 when the socket broke or is closed. The reader threads call it with a short time, and with `or_room` while their `Outbox` has something waiting.

#### `Socket::room(timeout_ms)`
The same for room to write alone.

#### `Stop::within`, `Stop::passed`, `Quiet::heard`, `Quiet::since`
The code of the two small classes above. Both only touch atomics.

#### `Outbox::add`, `offer`, `flush`, `finish`, `left`, `drop`, `dropped`, `stuck`
See the class above. `flush` seals the oldest offered message only when nothing else is on its way, so a newer one may still take the place of an older one before that.

#### `loopback(host)`
Is a host this machine: `localhost`, an address in 127.0.0.0/8 or `::1` (also in brackets). It parses the address, so a name that only starts like one is not. `Config::insecure` asks it.

#### `Datagram::~Datagram()`
Calls `close()`.

#### `Datagram::connect(host, port, timeout_ms, error)`
Closes the old socket, looks up the host (UDP socket type), and picks the first IPv4 address if there is one (a game server almost always listens there), else the first address. Creates the socket and `connect`s it (for UDP this only sets the remote address; it never says whether the server listens). On failure `error = "network_error"` (or what `resolve` set) and returns false.

#### `Datagram::send(data, size)`
One packet to the server. Never waits: a network with no room for it right now loses it, like any packet of UDP may get lost, and the size comes back as if it left. Only a real error is `kFailed`.

#### `Datagram::receive(data, size, timeout_ms)`
Waits up to the time. `kTimeout` or `kFailed` as for TCP. A `recv` error (for example a refused packet of an earlier send, reported on some systems) is returned as `kTimeout`, not as failure, so the reader keeps going. Never returns `kClosed` except when the socket is not open.

#### `Datagram::local_address()` / `Datagram::remote_address()`
The two ends as raw `sockaddr` bytes in a string (empty when the socket is closed or the call fails). QUIC in `webtransport.cpp` uses them to name its path.

#### `Datagram::close()` / `Datagram::open()`
Close the native handle and set it to -1; `open` is `handle_ != -1`.

#### `Socket::close()` / `Socket::open()`
Same for TCP.

Note: neither class has a lock. One thread may read while another writes, but `close` is not safe against a parallel use of the same socket (the callers stop the reader first, see `Link::close`).

### `src/http.hpp` — HTTP types

Namespace `ansekai::http`. Includes `net.hpp` and `tls.hpp`.

#### `struct Url`
Where a server is. Fields: `secure` (https), `host`, `port`, `base` (a path prefix such as `/game`, empty for the root). `static parse(text)` reads an address, `text()` writes it back.

#### `struct Source`
A body too big to hold in memory. `size`, `read(buffer, max)` (bytes put in, below 0 when it broke), `rewind()` (back to the start, for a call sent again).

#### `struct Request`
`method` (GET or POST by the comment, the code sends any text), `path` (like `/api/data/set`), `headers` (list of name and value), `body`, `source` (sent instead of `body` when set), `sink` (gets the body of a 2xx answer piece by piece instead of memory; return false to stop), `reset` (drop what the sink took, for a call that goes again; (unclear: not called inside `http.cpp`, the callers use it)), `progress(done, total)` (return false to stop with `aborted`), `timeout_ms` (a shorter wait than the one of the pool, 0 takes that one).
`twice` says that the server may get the request twice, like a read; every GET may. `stop` is a `net::Stop` of its own, for an upload or a download.

#### `struct Response`
`status` (0 until read), `headers` (names in lower case), `body`, and `header(name)`.

#### `class Pool`
Open connections to the servers that one thread talks to. A pool never moves between threads. Constructor `Pool(tls_config, timeout_ms, stop)`, destructor, not copyable, `send(url, request, error)` and `left()`. Private: a `Connection` struct (defined in `http.cpp`), a reference `tls_` to the TLS config, `timeout_ms_`, `stop_`, `left_`, and `open_` (map from `url.text()` to a connection). The `Config` must outlive the pool.

### `src/http.cpp` — the HTTP/1.1 client

Constants: `kMaxHead` = 64 KiB (the longest allowed header line while looking for CRLF), `kMaxBody` = 64 MiB (an answer bigger than this is a broken server; files go by their own address).

#### `lower(text)`, `trim(text)`, `number(text, value, base)` (private helpers)
`lower` makes ASCII lower case. `trim` removes spaces and tabs at the start and spaces, tabs and `\r` at the end. `number` parses the whole text as an unsigned number with `std::from_chars`; true only when it consumed everything (so `"12x"` is false).

#### `struct Pool::Connection`
One connection to one server, plain or TLS. Fields: `socket`, `session` (a `tls::Session` when https), `buffer` (bytes that came after the last answer), `timeout_ms`.

- `send(data, error)`: through the TLS session or the socket, all of it or false; `error` is `timeout` when the network took nothing for the whole wait, else `network_error`.
- `alive()`: between two requests, is the server still there: one that closed the connection or said something nobody asked for is not. Tickets of TLS count as nothing.
- `more(error)`: reads up to 16 KiB into `buffer`. False on end; `error` is `timeout` for `kTimeout`, else `network_error`.
- `fill(size, error)`: reads until `buffer` has at least `size` bytes.
- `line(out, error)`: reads until CRLF and removes it. Gives `network_error` when the buffer grows past `kMaxHead` without a CRLF.
- `stream(request, error)`: sends the `Source` body in pieces of up to 64 KiB. `read_failed` when the source gives 0 or less, `network_error` when sending fails, `aborted` when `progress` says stop.
- `take(...)`: gives body bytes to the sink (a 2xx answer with a sink) or appends them to `response.body`. `write_failed` when the sink returns false. For a GET with `progress` it calls it with (done, total); false means `aborted`.
- `sinking(request, response)` (static): true when there is a request with a sink and the status is 200 to 299. So an error answer always lands in memory, never in the file.
- `read(response, keep, error, request)`: reads one answer. Needs a status line starting `HTTP/1.` with at least 12 characters; the code is the three characters from position 9. `keep` starts as true for HTTP/1.1 and false for 1.0, then the `Connection` header (`close` or `keep-alive`) overrides. Headers are stored with lower-cased names, all of them together may take `kMaxHead`. Body: `Transfer-Encoding: chunked` goes to `chunked`; a `Content-Length` with a sink streams to the sink without holding it all in memory; a `Content-Length` without a sink must be at most `kMaxBody` and is read whole; with no length the body is everything until the server closes (`keep` false; a timeout there is an error, a close is the end; the cap is checked only between reads). Errors: `network_error` for a bad status line or length, `timeout` from `more`.
- `chunked(response, error, request)`: reads chunk sizes in hex (a `;extension` part is cut). A size may be any number, so it is compared with the room left in `kMaxBody` (when there is no sink) before anything is added to it. The bytes of a chunk go on as they come, a chunk is never held whole, and the CRLF after it must be there. The trailers after the 0 chunk are skipped, up to `kMaxHead` of them.

#### `Url::parse(text)`
Accepts only `https://` or `http://`. The part after the first `/` becomes `base` (trailing slashes removed). The authority is split into host and port; an IPv6 address in `[brackets]` is supported. Default port 443 or 80; a given port must be a number from 1 to 65535. Returns `nullopt` for another scheme, an empty host, a missing `]`, a bad port, a space or a control character anywhere, and for a user (`@`), a query or an anchor: the address goes into the lines of a request as it is. Example: `https://ansekai.dev:8443/game/` gives secure, host `ansekai.dev`, port 8443, base `/game`. Callers: `Client` in `client.cpp` (the options URL, and `address_of` for every address a server names).

#### `Url::text()`
Writes the address back: scheme, host (IPv6 in brackets when it has a colon), the port only when it is not the default, then `base`. This string is also the key of the connection pool.

#### `Response::header(name)`
Looks up a lower-case name; empty text when missing. The caller must pass the name already in lower case.

#### `Pool::Pool(tls, timeout_ms, stop)` / `Pool::~Pool()`
Store the references; the destructor is the default one (the open connections close with it).

#### `Pool::send(url, request, error)`
`send` calls the private `exchange` and turns the error into `aborted` when the `stop` of the request passed.

`exchange` builds the head: `METHOD base+path HTTP/1.1`, `Host` (with the port when it is not the default), `Connection: keep-alive`, `Accept: application/json`, then the request headers; non-GET requests also get `Content-Length` (the source size or the body size). A header with a control character in its name or value ends the call with `invalid_request` before anything goes out. The key is `url.text()`.

It tries at most two times:
1. Takes the pooled connection or makes one: `Socket::connect` with the timeout and, for https, a `tls::Session` and `handshake`. A pooled one that isn't `alive()` is not used, and a request that can't go twice isn't given to one that was quiet for more than `kRested`. A failure to connect erases it and returns `nullopt` with `error`.
2. Rewinds a `source` on the second try (`read_failed` when it cannot), sends the head and body and streams the source. `left_` is true once all of it went out. A stream failure of `aborted` or `read_failed` ends the call. After other stream errors the server may have answered already, so it still tries to read the answer.
3. Reads the answer. On success it keeps the connection if `keep` and erases it otherwise, then returns the `Response`.
4. On failure it erases the connection. It tries again only on a reused connection that gave nothing back, and only when the request never left whole or may go twice: a server may have run one that left. Never after `timeout`, `aborted` or `write_failed`.

Side effects: network, the pool map, the body of a `sink`. It does not follow redirects and does not decode gzip. Callers: the `Client` methods in `client.cpp` (`exchange`, `locate`, ...) and `Realtime::loop`, which makes its own pool.

#### `Pool::left()`
Did the last request leave whole. Without an answer nobody knows then whether the server ran it; one that didn't leave whole was never run.

### `src/kem.hpp` — ML-KEM interface

Idea: the client makes a key pair, the server hides a random secret in the public key, only the private key finds it again. The link key joins that secret with the key that came over TLS, so breaking one of them later does not open the session. Namespace `ansekai::kem`.

#### `struct Pair`
`algorithm` (`ml_kem_512`, `ml_kem_768` or `ml_kem_1024`), `public_key`, `secret_key`. Movable, not copyable. The destructor wipes the secret key.

#### `supported(algorithm)`, `generate(algorithm)`, `decapsulate(pair, ciphertext)`, `derive(secret, tls_key)`
Explained under `kem.cpp`.

### `src/kem.cpp` — ML-KEM and HKDF

Includes `all.h` (the mlkem-native API) inside `extern "C"`. Constants: `kKeySize` = 32 (length of the link key), `kLabel` = `"ansekai link key"` (the HKDF info text).

#### `struct Level` and `kLevels` (private)
For each level: the name, the sizes of public key, secret key and ciphertext (from the `MLKEM512_/768_/1024_` macros), and function pointers to `ansekai_mlkem*_keypair_derand` and `ansekai_mlkem*_dec`.

#### `level_of(algorithm)`, `bytes_of(text)` (private)
Find a level by its name (or `nullptr`); cast a string to `const unsigned char *`.

#### `Pair::~Pair()`
Wipes `secret_key` with `mbedtls_platform_zeroize`.

#### `kem::supported(algorithm)`
True for `"tls"` (no ML-KEM, only the TLS key) or one of the three level names. Callers: `Client::open_link` and the connection chooser in `client.cpp`.

#### `kem::generate(algorithm)`
Calls `tls::start()` (so Mbed TLS and PSA are ready), draws 64 random bytes (`2 * MLKEM_SYMBYTES`) from `psa_generate_random`, and calls the deterministic `keypair_derand` with them. The coins are wiped after. Returns `nullopt` for an unknown name (including `"tls"`), a random failure, or a key-pair failure.

#### `kem::decapsulate(pair, ciphertext)`
Checks that the level is known and both the ciphertext and the secret key have the expected size; else `nullopt`. Returns the shared secret (`MLKEM_BYTES`, 32 bytes) or `nullopt` when decapsulation reports an error.

#### `kem::derive(secret, tls_key)`
HKDF with SHA-256: salt is `tls_key`, input key material is `secret`, info is `kLabel`, output 32 bytes. Returns `nullopt` if Mbed TLS fails. The server must do the same. Caller: `Client::open_link`.

### `src/link.hpp` — Self link types

Namespace `ansekai::link`.

#### `struct Session`
What the server gave for one connection: `id` (16 raw bytes), `key` (raw bytes, as long as the cipher wants), `cipher` (name), `tcp_port`, `udp_port`.

#### `session_of(answer, error)` and `supported(cipher)`
Explained under `link.cpp`.

#### `class Window`
The packets of the server that came already. `take(counter)` returns true once for each counter: a higher one moves the window on, one up to 63 behind the newest counts when its bit in `seen_` is still free (UDP may bring packets late), anything else is false.

#### `class Sealer`
One direction of sealing (the link has two: `sending_` and `receiving_`). Constructor `(cipher, key)`, destructor, not copyable. `seal(nonce, header, text, out)` and `open(nonce, header, sealed, tag, out)`. The header is checked but not hidden; the tag follows the text. Private: a `Mode` enum (`Chacha`, `Gcm`, `Siv`), the stored `key_` (kept only for SIV, which derives keys for every message), an Mbed ChaCha-Poly context, an Mbed GCM context, and a mutex.

#### `class Link : public Road`
A TCP or UDP road to a server. Types `Push` (called with the body of a server push: JSON text, or a room packet when the first byte is 0x80 or more) and `Lost` (called without arguments). Public methods: `open`, `listen`, `protocol`, `alive`, `call`, `answers`, `fits`, `close`, `request`, `post`, `shutdown`, `stale`. Private: `seal`, `write`, `read`, `take`. Private data: `udp_`, `session_`, `timeout_ms_`, `stop_`, `tcp_`, `outbox_` (of TCP), `datagram_`, the two sealers, the `window_` of the reader, atomics `counter_`, `alive_`, `stopping_`, `used_` (when something was last heard or sent), `write_mutex_`, the reader thread, the two callbacks, and for waiting calls a mutex, a condition variable `answered_`, a map `replies_` (id to optional body) and `next_id_` (starts at 1). Not copyable.

### `src/link.cpp` — sealing, sending and reading Self packets

Packet layout, from the code. Outer packet: `header` (1 byte version + 16 byte session id + 8 byte counter, big endian) then the sealed message, then a 16 byte tag. Sealed message inside: 1 byte kind, 4 byte id (big endian), then the body. Over TCP every packet is preceded by a 4 byte length (big endian). Over UDP one packet is one datagram.

Constants:

- `kVersion` = 1, `kIdSize` = 16, `kHeaderSize` = 25, `kTagSize` = 16, `kMessageHead` = 5.
- Kinds: `kResponse` = 2, `kPush` = 3, `kProbe` = 4 (the server asks a new address of the session to prove it is this client), `kProbeBack` = 5. A request uses kind 1 (the default of `seal`, no named constant).
- `kFromServer` = 1 (first byte of the nonce for server packets).
- `kMaxDatagram` = 1400 (one UDP packet that crosses any network uncut), `kMaxFrame` = 16 KiB (the server takes no bigger TCP frame), `kMaxIncoming` = 1 MiB (what the server sends is never this big).
- `kResendMs` = 250 (UDP resend interval), `kListenMs` = 200 (reader wake-up), `kStale` = 4 minutes (the server forgets a quiet session after five).

#### `Cipher`, `kCiphers`, `cipher_named(name)` (private)
The six ciphers and their key sizes: `chacha20_poly1305` 32, `aes_256_gcm` 32, `aes_128_gcm` 16, `aria_256_gcm` 32, `aes_256_gcm_siv` 32, `aes_128_gcm_siv` 16. Mbed TLS does the first four; AES-GCM-SIV is `siv.cpp`. `cipher_named` returns the entry or `nullptr`.

#### `from_hex(text)`, `put_u32(out, value)`, `get_u32(bytes, at)`, `bytes_of(text)` (private)
`from_hex` decodes hex text to raw bytes (`nullopt` for odd length or a bad digit). `put_u32` / `get_u32` write and read 4 bytes big endian (`get_u32` does not check the length; callers check first). `bytes_of` casts a string to `const unsigned char *`.

#### `link::supported(cipher)`
True if the cipher name is in `kCiphers`. Caller: the connection chooser in `client.cpp`.

#### `link::session_of(answer, error)`
Reads the server answer of `/api/link/session` or `/api/rooms/link`. Needs a JSON object, else `server_error`. Reads `encryption`, `sessionId` (hex), `key` (hex), `tcpPort`, `udpPort`. Errors: unknown cipher gives `unsupported_encryption`; a session id that is not 16 bytes, or a key shorter than the cipher needs, gives `server_error`. A longer key is cut to the cipher's size. Missing ports become 0.

#### `Sealer::Sealer(cipher, key)`
Picks the mode: ChaCha for `chacha20_poly1305`, SIV when the name ends in `_siv`, else GCM. Inits both Mbed contexts and sets the key for ChaCha or GCM (ARIA when the name is `aria_256_gcm`, else AES; bits = key size times 8). For SIV it keeps a copy of the key. Return codes of the set-key calls are not checked.

#### `Sealer::~Sealer()`
Frees both contexts and wipes the stored key.

#### `Sealer::seal(nonce, header, text, out)`
SIV: `siv::seal`. Others: under a mutex it encrypts and makes a 16 byte tag; `out` = ciphertext followed by the tag. False when Mbed TLS reports an error.

#### `Sealer::open(nonce, header, sealed, tag, out)`
SIV: `siv::open`. Others: under the mutex, decrypts and checks the tag. True only when the tag is right. (On failure `out` has been resized and may hold unspecified bytes; the caller ignores it.)

#### `Link::Link(udp, session, timeout_ms, stop)`
Stores them, makes both sealers with the session's cipher and key (so each side keeps its own state). `stop` ends the waits of its sockets. No socket yet.

#### `Link::~Link()`
Calls `close()`.

#### `Link::open(host, error)`
Connects the UDP `Datagram` to `udp_port` or the TCP `Socket` to `tcp_port` (with `timeout_ms_`). Sets `alive_` to the result. Note: it only opens a socket; nothing is sent until the first call.

#### `Link::listen(push, lost)`
Stores the two callbacks and starts the reader thread (`read`). Call once after `open`.

#### `Link::protocol()` / `Link::alive()`
`"udp"` or `"tcp"`; the atomic `alive_`.

#### `Link::fits(size)`
True if `kHeaderSize + kMessageHead + size + kTagSize` is at most 1400 (UDP) or 16384 (TCP). So a UDP body can be at most 1400 - 46 = 1354 bytes. `Client::send` asks it (through `Road::fits`) before it sends a call over a road.

#### `Link::stale()`
True if nothing was sent or received for more than 4 minutes, or when nothing at all was heard while a call waited its whole time (`Road::stale`). `Client::road_of` doesn't give such a road to a new call.

#### `Link::answers(wait_ms)`
Asks the server for a sign of life with a list, `[]`. That is no call, the server says so before it looks at a module, so it counts for no limit, and any answer will do. Over UDP the question is as big as a datagram gets, a network that only lets small ones through would answer a small one and lose the calls.

#### `Link::call(method, params, token, error)`
Makes the JSON `{"method","params"}` (params replaced by `{}` if it is not an object) plus `"token"` when not empty, sends it with `request` and parses the answer. The answer is whatever HTTP would say (an object like `{"status","body",...}`). `server_error` when it is not a JSON object. Same shape as the other roads.

#### `Link::seal(id, body, kind)` (private)
Increments the atomic `counter_` (every packet counts up; the server refuses a counter it saw before, so a resend is sealed again with a new counter). Builds the header (version, session id, counter), the nonce (4 zero bytes + the 8 counter bytes), the message (kind, id, body), seals it, returns header + sealed (the tag included). Returns an empty string when sealing fails.

#### `Link::write(packet, end, offered)` (private)
Under `write_mutex_`: false when the packet is empty or the link is not alive. It notes the use and sends: UDP as one datagram, TCP as a 4 byte length plus the packet through the `Outbox`, which never waits. `end` gets the place where the packet stops in the stream of TCP, `offered` is for what may be left out while the network takes nothing. False when the link broke.

#### `Link::request(body, error, wait_ms)`
Sends a body and waits for the body of its answer, `wait_ms` or the usual time when it is 0. `too_large` if it does not fit. Takes a new id, makes an empty slot in `replies_`, sends. Then waits on `answered_` until the reply, the link dying or the deadline. On UDP it wakes every 250 ms and sends the same body again (freshly sealed); the server answers the same id once more without running it again. At the end it removes the slot. No reply: `timeout` when the link is still alive, and if nothing at all was heard meanwhile the link counts as gone (`silent_`: a NAT or a server that forgot it). When the link ended: `connection_lost` if the call had left, `network_error` if it never left whole. Callers: `Link::call`, `Link::answers`, `Room::say` (rooms.cpp, part 4).

#### `Link::post(body)`
Sends what the next one makes old, without waiting. UDP may lose it; on TCP only the newest wait while the network takes nothing. False if it does not fit or the link broke. Used by `Room::post` for inputs, moves, pongs and acks.

#### `Link::shutdown()`
Sets `stopping_` and clears `alive_`, wakes waiters. Does not wait for the reader, so it is safe from the reader's own thread. It does not close sockets.

#### `Link::close()`
Calls `shutdown`, then joins the reader thread (or detaches it when called from the reader itself), then gives what TCP still has to send a moment and closes both sockets. Safe to call twice.

#### `Link::read()` (private, the reader thread)
UDP: `Datagram::receive` with a 200 ms time into a 64 KiB buffer, each packet goes to `take`; `kFailed` or `kClosed` ends the loop, and so does a call that heard nothing in its whole time: nothing else says that a road of UDP is gone. TCP: `ready(200)`, also for room to write while the `Outbox` has something; it sends that on, and a network that takes nothing for a whole `timeout_ms_` ends the link. Then one `receive`, append to a buffer, cut frames: a 4 byte size (bigger than `kMaxIncoming` ends the link as lost), wait for the whole frame, `take`. An exception from `take` or from the callback drops that packet only. After the loop: `alive_` is cleared; waiters are woken; if the link was alive and was not told to stop, `lost_` is called. A link closed by the client is not reported lost.

#### `Link::take(packet)` (private)
Silently drops a packet that is too short or has the wrong version byte, or whose tag fails (anyone can send a UDP packet). The nonce is `kFromServer` + 3 zero bytes + the 8 counter bytes of the header. After that it updates `used_`. Kind `kPush`: calls `push_` with the body. Kind `kProbe`: answers at once with the same body as `kProbeBack` (id 0) so the server can verify a new address after the device changed network (Wi-Fi to mobile). Kind `kResponse`: finds the waiting slot by id, stores the body and wakes waiters; an unknown id is ignored. Other kinds are ignored. The counter of an opened packet goes through `Window::take` first, a packet that came before is dropped like one with a wrong tag.

### `src/pico.hpp` — picotls glue interface

Namespace `ansekai::pico`. Includes `tls.hpp` and `<picotls.h>`.

#### `struct Verifier`
`super` (a `ptls_verify_certificate_t`: must stay first, the code casts between them), `tls` (pointer to the `Config`), `host`.

#### `struct Tickets`
`super` (a `ptls_save_ticket_t`, first), `config`, `server` (the key like `host:port` or `quic://host:port`).

#### `configure`, `remember`, `numeric`, `group_name`
Explained under `pico.cpp`.

### `src/pico.cpp` — certificates, the hybrid group, tickets

Constants: `kMlkemPublicKey` = 1184, `kMlkemCiphertext` = 1088 (ML-KEM-768 sizes), `kX25519Key` = 32, `kSecret` = 32.

#### `kSignatures` (private)
The signature algorithms the SDK accepts: `0x0403`, `0x0503`, `0x0603` (ECDSA with SHA-256/384/512 on P-256/384/521), `0x0804`, `0x0805`, `0x0806` (RSA-PSS with SHA-256/384/512), ended by `UINT16_MAX`.

#### `verify_signature(context, algorithm, data, signature)` (private)
picotls calls it with the handshake data and signature. Chooses the hash from the algorithm, hashes `data`, then checks the signature with the leaf certificate's key: RSA-PSS (needs an RSA key; salt length any) for `0x08xx`, ECDSA (needs an ECDSA-capable key) otherwise. Returns 0 or `PTLS_ALERT_DECRYPT_ERROR`. It always frees the certificate chain (`context` was allocated in `verify_certificate`), even when called with no data.

#### `verify_certificate(self, ..., certificates, count)` (private)
Parses the DER certificates the server sent into an `mbedtls_x509_crt` chain. If parsing fails, or (when `Config::insecure(host)` is false) `mbedtls_x509_crt_verify` against `Config::roots()` with the host name fails, returns `PTLS_ALERT_BAD_CERTIFICATE`. The same helper (`vouched`) wants a certificate made for a server that signs: `digitalSignature` when it names a key usage and `serverAuth` when it names an extended key usage. On success it hands `verify_signature` and the chain to picotls. The host check works for names and for IP addresses (against the certificate's addresses). For insecure local hosts nothing about the chain is checked except that it parses.

#### `struct Hybrid` (private)
One X25519MLKEM768 key exchange in progress: `super` (picotls context, first), `mlkem` (an `ansekai::kem::Pair`), `x25519` (a picotls X25519 context from `ptls_mbedtls_x25519`), `pubkey` (the key share: ML-KEM public key then X25519 public key, 1184 + 32 bytes).

#### `release(hybrid)` (private)
Lets the inner X25519 context go (`on_exchange` with `done = 1`) and deletes the object.

#### `hybrid_exchange(context, done, secret, peer)` (private)
picotls calls it with the server's key share. The peer must be exactly 1088 + 32 bytes else `PTLS_ALERT_DECODE_ERROR`. It decapsulates the ML-KEM part with `kem::decapsulate`, runs the X25519 part, and builds the secret: ML-KEM secret then X25519 secret (64 bytes, as draft-ietf-tls-ecdhe-mlkem says), allocated with `malloc` for picotls to free. Wrong secret sizes give an error. Temporary secrets are wiped. When `done` it frees itself and sets `*context` to null.

#### `hybrid_create(algorithm, context)` (private)
Makes a `Hybrid`: `kem::generate("ml_kem_768")`, checks the public key size, creates the X25519 context, joins the two public keys. Any failure releases it and returns `PTLS_ERROR_LIBRARY`.

#### `hybrid_answer(...)` (private)
Returns `PTLS_ERROR_NOT_AVAILABLE`: only servers answer a key share; the SDK is always the client.

#### `x25519_mlkem768`, `key_exchanges` (private)
The picotls algorithm entry (`PTLS_GROUP_X25519MLKEM768`) and the list: the hybrid first, then plain X25519, then secp256r1. A server that does not know the hybrid asks again for X25519 and the connection is classic.

#### `pico::configure(context, verifier, config, host)`
Resets `context` and sets: Mbed TLS random bytes, `ptls_get_time`, the key exchange list, the Mbed TLS cipher suites, the certificate verifier (`verifier` is filled with the config and host), and `require_dhe_on_psk = 1` (a resumed session still runs a key exchange, so the key is new and quantum safe). Callers: `Session::handshake` in `tls.cpp`, and `webtransport.cpp`.

#### `save_ticket(self, ..., input, properties)` (private)
picotls callback: stores the ticket in `Config::keep_ticket(server, ticket, lifetime)` (lifetime 0 when no properties). Returns 0.

#### `pico::remember(context, tickets, config, server)`
Hooks `save_ticket` into the context and returns the ticket of an earlier connection to `server` from `Config::take_ticket` (empty when none; a ticket is taken once).

#### `pico::numeric(host)`
True when the host contains a colon (IPv6) or only digits and dots (IPv4). Such a host never goes as the server name (SNI).

#### `pico::group_name(id)`
`X25519MLKEM768`, `X25519`, `secp256r1` for the three known group ids, else `"group <id>"`.

### `src/mbedtls/config.h` — extra Mbed TLS settings
Read after Mbed TLS' default config. Turns on `MBEDTLS_THREADING_C` and `MBEDTLS_THREADING_ALT` (the SDK supplies the mutexes, so no pthread is needed). Turns off `MBEDTLS_SELF_TEST` (never run, and a counter in its curve code is written without a lock). Turns on `MBEDTLS_PSA_ASSUME_EXCLUSIVE_BUFFERS` (PSA works on buffers in place; picotls passes `SIZE_MAX` as output room, so a copy cannot be made).

### `src/mbedtls/threading_alt.h` — the mutex type
Defines `mbedtls_threading_mutex_t` as a struct with `void *mutex` (a `std::mutex*` made in `tls.cpp`) and `char is_valid`.

### `src/mlkem/all.c` — three ML-KEM levels in one file
Includes `mlkem_native.c` three times with `MLK_CONFIG_PARAMETER_SET` 512, 768 and 1024. The first include brings the shared code (`MLK_CONFIG_MULTILEVEL_WITH_SHARED`), the others do not (`MLK_CONFIG_MULTILEVEL_NO_SHARED`), so shared code compiles once. Built into the static library `ansekai_mlkem` (see `CMakeLists.txt`).

### `src/mlkem/all.h` — the API of all three levels
Includes `mlkem_native.h` three times with each parameter set, undefining `MLK_H` between them so the header can come again. After it, `MLKEM512_...`, `MLKEM768_...`, `MLKEM1024_...` sizes and the `ansekai_mlkem512_/768_/1024_` functions exist. Used by `kem.cpp`.

### `src/mlkem/mlkem_config.h` — configuration for mlkem-native
Sets the name prefix `ansekai_mlkem`, `MLK_CONFIG_MULTILEVEL_BUILD` (all levels together), `MLK_CONFIG_NO_RANDOMIZED_API` (only functions that take randomness from the caller; the SDK draws it from Mbed TLS), and makes the inner API `static` when `MLK_BUILD_INTERNAL` is defined. CMake passes it with `MLK_CONFIG_FILE="mlkem_config.h"`.

## Settings, constants and limits

| Name | Value | Meaning |
|---|---|---|
| `kMaxHead` (http) | 64 KiB | Longest header line, and all headers together, before giving up |
| `kMaxBody` (http) | 64 MiB | Biggest answer held in memory |
| Read chunk (http) | 16 KiB | Bytes read per `more` |
| Stream chunk (http) | 64 KiB | Bytes of a `Source` sent per step |
| Pool retries | 2 attempts | Only for a reused connection that gave nothing, and a request that may go twice or never left whole |
| `net::kTimeout`, `kClosed`, `kFailed` | -1, -2, -3 | Special read/write results |
| Default ports | 443 / 80 | https / http when the URL has none |
| `kKeySize` (kem) | 32 bytes | Link key from HKDF |
| `kLabel` (kem) | `ansekai link key` | HKDF info text |
| ML-KEM levels | 512, 768, 1024 | `ml_kem_512`, `ml_kem_768`, `ml_kem_1024` |
| `kMlkemPublicKey` / `kMlkemCiphertext` (pico) | 1184 / 1088 | ML-KEM-768 sizes in the hybrid group |
| Link `kVersion` | 1 | Packet version byte |
| Link header / message head / tag | 25 / 5 / 16 bytes | Packet layout |
| `kMaxDatagram` (link) | 1400 bytes | UDP packet limit including the overhead |
| `kMaxFrame` (link) | 16 KiB | TCP frame limit including the overhead |
| `kMaxIncoming` (link) | 1 MiB | A bigger TCP frame from the server ends the link |
| `kWindow` (link) | 64 packets | How late a packet of the server may come |
| `kResendMs` | 250 ms | UDP request resend interval |
| `kListenMs` | 200 ms | Reader wake-up |
| `kStale` | 4 minutes | `Link::stale` threshold |
| `kRested` (http) | 40 s | A connection quiet for longer isn't given a request that can't go twice |
| `kLookMs` (net) | 50 ms | How often a wait looks whether it should stop |
| `kMaxOffered` (net) | 32 | Inputs that wait while the network takes nothing |
| `kFinishMs` (net) | 500 ms | What a closing connection waits for what it still has to send |
| Link ciphers | 6 | chacha20_poly1305, aes_256_gcm, aes_128_gcm, aria_256_gcm, aes_256_gcm_siv, aes_128_gcm_siv |

## Things that bite

- A `Pool` is for one thread. `Realtime` and each worker thread make their own.
- The pool key is `Url::text()`. Two URLs with the same host and port but a different `base` are two connections.
- Error answers (not 2xx) never go to a `sink`; they stay in `Response::body`, so a failed download does not write garbage into the file.
- A request that left whole is only sent again when it may go twice (`Request::twice` or GET), a server may have run it. One that never left whole may always go again, `left()` tells them apart.
- `Content-Length` with no sink is limited to 64 MiB; the chunked limit is also 64 MiB; the "until close" case checks the limit only between reads.
- Sockets never block. `Socket::send` waits with an end and belongs to the threads of the client; a call that may come from the thread of the game goes through an `Outbox`, which never waits.
- `Datagram::receive` turns a receive error into `kTimeout`, so a dead UDP road is only found by the missing replies in `Link::request`.
- UDP `Link::request` resends the same body with a new counter every 250 ms; the server must answer the same id again without running the call twice (that is the server's job).
- A UDP request that times out while nothing at all was heard ends the link; the client must open a new link.
- `Link::close` must not be called from the reader thread's callbacks in a way that waits for itself: it detaches in that case. Use `shutdown` from there.
- A packet that fails its tag is dropped silently, so a wrong key looks like a timeout.
- Counters: `counter_` rises on every sealed packet, including resends; do not reuse a counter or a nonce.
- `kem::generate("tls")` returns `nullopt`: `"tls"` is accepted by `supported` but means "no ML-KEM, use only the TLS key".
- `hybrid_exchange` needs exactly 1120 bytes from the server; anything else is a decode error.
- `verify_signature` frees the chain; do not use the chain after picotls calls it.
- Insecure mode skips the chain check for local hosts only (`Config::insecure` in `tls.cpp`), but the signature of the handshake is still checked with the leaf key.
- `Datagram::connect` prefers IPv4; an IPv6-only server is used only when there is no IPv4 address.

## How to change it

1. **Add a link cipher.** Add `{name, key_size}` to `kCiphers` in `link.cpp`, handle the new name in the `Sealer` constructor and in `seal`/`open`. The server must support it too (see `PROTOCOL.md`).
2. **Add an ML-KEM level or a new exchange.** Add a row to `kLevels` in `kem.cpp` (and a matching include in `mlkem/all.c` and `mlkem/all.h`). `supported` and `generate` pick it up by name.
3. **Change the UDP size or resend time.** Edit `kMaxDatagram` and `kResendMs` at the top of `link.cpp`. Keep `kMaxDatagram` below the path MTU. The server has its own limit that must match.
4. **Change HTTP limits.** Edit `kMaxHead` and `kMaxBody` at the top of `http.cpp`.
5. **Add a header to every HTTP call.** Add it in the string built at the start of `Pool::send`, or pass it in `Request::headers`.
6. **Allow another certificate signature type.** Add its id to `kSignatures` in `pico.cpp` and a case in `verify_signature`.
7. **Change the key exchange order.** Edit `key_exchanges` in `pico.cpp`. The hybrid goes first on purpose.
8. **Add a platform socket tweak.** Put it in `Socket::connect` in `net.cpp`, inside a `#if` for that platform.
