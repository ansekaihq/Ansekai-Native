# native-core — part 2: the Client (client.hpp, client.cpp)

## What this part is

Ansekai is a game backend: a server product that gives games accounts (players), a database, files, a cache, rooms (live matches), plugins (Luau scripts that run on the server) and so on. Tsunagi is the io_uring network engine under the server. Kura is its object store. A "main" server is the one that holds the panel and the control data; a "node" is another server that runs games; the "home" of a game is the one server where that game lives for life.

This part is the heart of the native SDK (a C++ library a game links to). `Client` is "one game on one server". The game gives it a URL and a game key. After that the game calls methods like `auth.login`, `data.get`, `storage.info`, `rooms.match`. Every call is put in a queue and run on a small pool of worker threads. The answer is NOT delivered on the worker thread. It is put in a second queue, and the game's own thread runs the callback when it calls `poll()`. This is the main rule of the whole SDK: game callbacks only run inside `poll()`.

`client.hpp` declares the public types (`Options`, `Result`, `SessionChange`, `Session`, `Done`, `SessionListener`) and the `Client` class with all its private state. `client.cpp` implements it: the route table, the session handling, the "road" logic (which connection a module uses: http, websocket, webtransport, tcp, udp), file upload and download, matchmaking, joining rooms and room sync helpers.

A "road" (see `road.hpp`) is an open connection that carries calls of one module. A "lane" is the client's record for one module key: what protocol is wanted, which road is open, whether it is being opened right now. A "link" is the TCP or UDP road (sealed packets, with a key made over TLS). A "module" here is a server feature group such as `auth`, `data`, `realtime`, `storage`, `cache`, `rooms`, `plugins`.

## How it works from start to finish

```
game thread                         worker threads (Options.threads, 1..16)
-----------                         ----------------------------------------
Client(options)  -----------------> starts N threads running work()
call("data.get", params, ...)
   push Job in jobs_  ------------> work(): pop Job
                                      run(): locate() -> send()
                                         road open?  yes: over_road()   (ws/wt/tcp/udp)
                                                     no : over_http()   (kRoutes table)
                                         exchange(): add headers, pool.send(), handle
                                           421 (move home), 503 busy (retry), >=400 (error)
                                      follow(): server said "use tcp" -> remember, open later
                                      after(): update the session (login/logout/expired)
                                      finish(): push callback into finished_
poll()  <---------------------------- (finished_ queue)
   runs callbacks on the game thread
```

Step by step:

1. The constructor checks the URL, the key and TLS setup. If something is wrong, `problem_` is set (`invalid_url`, `invalid_key`, or a TLS error) and every call returns 0. Otherwise it reloads the saved "home" and "session" from `Storage` (files on the device) and starts the worker threads.
2. `call()` makes a `Job` with the current token, puts it in `jobs_`, and wakes a worker.
3. The worker calls `run()`. `locate()` asks once (`GET /api/network/home`) which server holds the game, and remembers it. `send()` picks a road or HTTP. HTTP goes through `over_http` -> `request` -> `exchange`.
4. The server may reply with hints in headers: `x-ansekai-protocol` (which connection this module wants), `x-ansekai-lane`, `x-ansekai-browser` (what to use when tcp/udp can't open), `x-ansekai-files` (where file bytes go). `follow()` stores them in the lane and the worker opens the wanted road right after the answer has been queued.
5. `after()` applies session changes (a login stores token + player on the device and tells the realtime module).
6. `finish()` queues the callback. The game's `poll()` runs it.

Rooms: `match()` asks the nearest region, waits in line (one worker thread polls `rooms.current` every second), then returns the room. `join()` asks for a ticket, then opens the room's socket (TCP/UDP link, WebTransport, or WebSocket) and hands it to a `Room` object (rooms.cpp).

## Files

### `src/client.hpp` — public types and the private state of Client

The header holds everything a game or the C API (`capi.cpp`) needs, plus private members. It includes `http.hpp`, `link.hpp`, `realtime.hpp`, `rooms.hpp`, `storage.hpp`, `tls.hpp`, `websocket.hpp`, `webtransport.hpp`.

#### `struct Options`
What the game gives the client.
- `url`: address of the game server (http:// or https://).
- `game_key`: the key of the game, sent as `X-Ansekai-Key` on every request.
- `storage_path`: where to keep the small device files (home, session, content cache). Used by `Storage`.
- `timeout_ms` (default 10000): used by TLS config and every connection. Never below 1 (`timeout_ms()` clamps).
- `threads` (default 3): worker threads. The constructor clamps to 1..`kMaxThreads` (16).
- `ca_pem`: extra root certificates in PEM. `insecure_tls`: skip certificate check (for local testing only).
- `sdk` (default `"native"`): name told to the server in `X-Ansekai-SDK` together with the version (so a Godot wrapper can say `godot`).

#### `struct Result`
How a call ended. Passed to every `Done` callback.
- `request`: the id the call got (set in `finish`).
- `status`: HTTP status, or the status in a road reply. 0 means "never reached an answer" (network problem).
- `error`: empty on success, else a short code from the server (`not_signed_in`, `busy`...) or from the client (`network_error`, `timeout`, `aborted`, `unknown_method`, `live_connection_needed`, `write_failed`, `read_failed`, `file_not_found`...).
- `retry_after`: seconds, from `retryAfter` in an error body.
- `body`: the answer as JSON text, `"null"` when empty or not JSON. For a memory download it is the raw bytes.
- `protocol`: the connection the server asks this module to use. Empty if the current one is right.
- `lane`: a road of its own the server named for this call (used for plugin functions with their own settings).
- `browser`: fallback modes when tcp/udp can't open, in order (`webtransport`, `websocket`).
- `files`: where file bytes go: `http`, `websocket`, `webtransport`.
- `etag`: the ETag without `W/` and quotes, for If-None-Match.

#### `using Done`
`std::function<void(const Result &)>`. Called from `poll()`.

#### `enum class SessionChange`
Why the signed-in player changed: `SignedIn` (1: register/login/guest), `SignedOut` (2: the game logged out), `Ended` (3: the server ended it, `not_signed_in` or `token_expired`), `Upgraded` (4: a guest got an email, same player).

#### `using SessionListener`
`void(SessionChange, const std::string &player, const std::string &error)`. `player` is the player JSON or empty; `error` is filled only for `Ended`.

#### `enum class Session`
What a call does with the session besides calling: `None`, `Start` (answer is a new session), `Upgrade` (player in the session changes), `End` (logout: gone at once locally), `Me` (nobody signed in is an answer, not an error).

#### `class Client`
Copying is deleted. Public methods are described below with their implementations. Private parts are described here:
- `struct Job`: one queued unit: `id`, `method`, `params`, `session`, `token` (copied at call time, so a later login doesn't change an old call), `done`, and `task` (work of its own instead of a call, like waiting in line or a transfer).
- `struct Lane`: per module key: `wanted` (default "http"), `road`, `opening` (a thread is opening it), `held` (the realtime module keeps its road even if HTTP is asked), `exchange` (key exchange name learned for tcp/udp), `browser` (fallbacks), `link_failed` (time tcp/udp failed).
- `struct Transfer`: `done`, `total`, `cancelled` atomics for an upload/download.
- Members: `options_`, `origin_` (the address the game was given), `home_` (where the game really lives), `located_`, `storage_`, `tls_`, `problem_`, `session_` (JSON `{token, player, expiresAt}` or null), `session_listener_`, mutexes `state_` (home and session) and `locating_` (one thread asks for the home), `lanes_`/`plugin_lanes_`/`webtransport_ports_`/`file_road_`/`file_session_`/`webtransport_blocked_` (an atomic flag, so it can also be read without the lock) under `lanes_mutex_`, the queue `jobs_` with `jobs_mutex_`, `wake_`, `stopping_`, `next_id_`, the queue `finished_` with `finished_mutex_`, `threads_`, `realtime_`, rooms (`rooms_`, `next_room_`, `rooms_mutex_`), `match_round_`, `transfers_` (with `transfers_mutex_`), the sets `active_`, `cancelled_`, `matches_` (all three under `jobs_mutex_`), and the "assigned room" listener state (`assigned_`, `assigned_room_`, `assigned_asking_`, `assigned_next_`, `assigned_mutex_`).

### `src/client.cpp` — the implementation

Callers: `capi.cpp` (the C API wraps every public method), `realtime.cpp` (uses `live_call`, `release_live`, `protocol_of`, `later`, `tls`, `timeout_ms`), `rooms.cpp` (uses `timeout_ms`, `player`, `later`, `sync_list`).

#### `kMaxThreads` (16), `kLinkRetry` (60 s), `kBusyTries` (3)
Constants at file level. See the table below.

#### `struct Route` and `kRoutes`
A table from method name to HTTP verb and path. It is the same table as the Web SDK. Only methods in this table can go over HTTP. Notice: `auth.me` is GET, everything else POST. Methods: auth (register, login, guest, google, upgrade, logout, me), data (get, list, set, delete, increment), realtime (get, list, set, delete, sync), `plugins.call`, storage (info, list, url, update, delete), cache (get, set, delete, increment), rooms (current, match, cancel, create, list, regions, join). Upload and download are not here: they have their own paths.

#### `kMatchPollMs` (1000), `kAssignedEvery` (2 s), `kPingRounds` (3)
Local constants: how often matching looks for a room, how often the assigned-room listener asks, how many timed pings per region.

#### `kLiveOnly`
Set of `realtime.subscribe`, `realtime.unsubscribe`, `realtime.ping`. Over HTTP these return `live_connection_needed` instead of `unknown_method`.

#### `browser_modes(text)`
Splits a comma list from `x-ansekai-browser`. Keeps only `webtransport` and `websocket`, each once, in order. Example: `"webtransport,foo,websocket,websocket"` gives `[webtransport, websocket]`.

#### `text_of(value, name)`
Safe string read: returns the string at `name` or `""` if missing or not a string. Used everywhere to avoid JSON exceptions.

#### `failed(error)`
Builds a `Result` that has only `error` set (status 0).

#### `encode(text)`
Percent-encodes for a URL query. Letters, digits and `- _ . ~` stay; every other byte becomes `%XX`. Example: `"a b"` becomes `a%20b`.

#### `hex_of(bytes)` and `bytes_of_hex(hex)`
Bytes to lowercase hex, and back. `bytes_of_hex` ignores a last odd digit and does not validate characters (bad input gives garbage bytes, not an error).

#### `module_of(method)`
The part before the first dot: `"data.get"` gives `"data"`. This is the lane key of normal calls.

#### `Client::sdk_name()`
Returns `options_.sdk + "/" + ANSEKAI_SDK_VERSION` (the version comes from the project version in CMake). Sent as `X-Ansekai-SDK`.

#### `Client::Client(options)`
Described in "start to finish". Order: parse URL, check key, check TLS error, set `origin_` and `home_`, load saved `home` (accepted only if it is https, or the given origin is not https: a secure game never downgrades), load saved `session` (must be an object with a token), create `Realtime`, start threads. On error it returns early with `problem_` set and no threads. Storage failures are silent (the storage object handles them).

#### `Client::~Client()`
Shutdown order matters: set `stopping_` and clear queued jobs; bump `match_round_` so waits in line end; let go every room (swap out of `rooms_` and drop them, outside the lock); take every road out of the lanes (and `file_session_`) and `close()` them so no thread waits for its timeout; stop realtime; wake and join all workers. Callbacks still sitting in `finished_` are never run.

#### `Client::call(method, params, session, done)`
Public. Returns the request id, or 0 if the client has a problem or is stopping. It copies the current token into the job. For `Session::End` the session is removed from memory and device at once (even if the server never hears it), then, only if a session really existed, `realtime_->signed_in_changed()` and a `SignedOut` event follow. For `Me` or `End` with no token it answers immediately without any network (`{"player":null}` or `null`). Otherwise the job is queued and a worker is woken. Edge case: the token in the job is the one at call time. Caller: the C API.

#### `Client::poll()`
Public, game thread. First, if someone listens with `on_assigned`, nobody is already asking, the 2 s timer passed and a token exists, it starts a hidden `rooms.current` request. When that answers, a room whose id differs from the last announced one calls the listener with the room JSON (once per new room). Then it swaps out `finished_` and runs every callback in order. Returns how many ran. Callbacks run without any lock held, so they can call back into the client.

#### `Client::player()`
Returns the player JSON string, or `""` if nobody is signed in. Under `state_`.

#### `Client::protocol_of(module)`
The protocol of the open, alive road of that lane, else `"http"`.

#### `Client::realtime()`
Returns the `Realtime` object. Never null after a successful constructor (with `problem_` set it is null: do not call).

#### `Client::problem()`
The error text from the constructor, empty if fine.

#### `Client::token()`
Current session token or `""`.

#### `Client::later(callback)`
Pushes any function into `finished_` so it runs in the next `poll()`. Used by rooms and realtime to deliver events on the game thread.

#### `Client::tls()` and `Client::timeout_ms()`
Return the TLS config and the timeout (at least 1).

#### `Client::live_call(pool, method, params)`
For the realtime module. It marks lane `realtime` as `held`, decides the wanted protocol (tcp/udp/webtransport as asked, otherwise websocket, since HTTP can't hear changes), waits up to the timeout (polling every 10 ms) while another thread is opening the road, opens it if needed via `open_lane`, then calls on it with `over_road`. Returns `network_error` if no road could be opened. Caller: realtime.cpp.

#### `Client::release_live()`
Clears `held`. If the module wants HTTP, the road is taken out and closed (outside the lock).

#### `Client::work()`
The worker thread loop. It owns one `http::Pool` (so its HTTP connections stay open between calls). It waits on `wake_`, pops a job, runs it (`task(pool)` or `run`), then `heard_files`, `after`, `finish`. If `run` set `move`, it opens that lane right away with `open_lane`. Returns when `stopping_`.

#### `Client::run(pool, job, move)`
Gets the lane key, `locate`, `send`. For `plugins.call` with a status it stores or erases the plugin's own lane (`plugin_lanes_[name]`) depending on `result.lane`. For any module except `rooms` it calls `follow` with the lane and hints. Rooms never move: they use HTTP and their own sockets.

#### `Client::send(pool, key, method, params, token, again)`
Chooses the road for a key. If the road can't carry the size (`fits`, UDP carries one packet; size is estimated as method + params + token + 64) it goes by HTTP this once. If the road broke and status is 0 it retries once over HTTP (`again`). If the server answers `wrong_connection` and names a protocol, it stores the browser fallbacks, opens that lane and repeats the call once, only if the opened road is the asked protocol or one of the fallbacks. Recursion is limited by `again`.

#### `Client::over_http(pool, method, params, token)`
Looks up `kRoutes`. Unknown gives `unknown_method` (or `live_connection_needed`). POST bodies are the params when it is an object, else `{}`. Calls `request`.

#### `Client::request(pool, verb, path, body, token, again)`
Builds an `http::Request` with a JSON content type and the body text, calls `exchange`.

#### `Client::exchange(pool, request, token, again, busy)`
The one door for every HTTP call. Adds `X-Ansekai-Key`, `X-Ansekai-SDK` and `Authorization: Bearer` (if a token). Sends to `home_`. Then:
- No response: if not already retried, the error is not `aborted`/`read_failed`/`write_failed`, and a remembered home differs from the origin, `forget_home` + `locate` and one retry (the saved home may be stale).
- Reads headers `x-ansekai-protocol` (accepted values http, websocket, webtransport, tcp, udp), `x-ansekai-lane`, `x-ansekai-files`, `x-ansekai-browser`, `etag` (strips `W/` and quotes).
- Status 421: the body names a new `home`. It is accepted only if https or the origin is not https. It is saved to storage and the call repeats once.
- Status 503 with error `busy` (up to `kBusyTries` times): sleeps `retry-after` seconds (1 if missing) times a random 0.5..1.5, so a crowd turned away together does not return together, and retries.
- Status >= 400: `error` from the body or `server_error`, and `retryAfter` if an integer.
- `body` is `"null"` when empty or not JSON, else the raw text.
Note the body may be a sink-streamed download (then the body is empty).

#### `Client::retry(request, error)`
Before repeating a request, rewinds a file source and resets a sink. If that fails the repeat is cancelled with `read_failed` or `write_failed`.

#### `Client::over_road(road, method, params, token)` (call over a road)
Calls `road.call`. Turns the reply `{status, body, protocol, lane, files, browser}` into a `Result` exactly like the HTTP path (so callers do not care which road). Error and `retryAfter` are read the same way. A reply of nullopt becomes `failed(error)`.

#### `Client::road_of(key)`
Returns the open road of a lane, or null. A road that is dead, or a link the server forgot while quiet (`stale()`), is removed and closed here (outside the lock) so a road never closes itself on its own thread.

#### `Client::open_link(pool, url, path, body, udp, exchange, error)`
Makes a TCP or UDP link. It POSTs to `path` (`/api/link/session` for modules, `/api/rooms/link` for rooms) over TLS, sending the key and, if the key exchange is `ml_kem...`, a fresh public key (`kem::generate`) in `publicKey`. If the exchange is `ml_kem...` but `kem::generate` fails, the error is `unsupported_key_exchange`. If the server answers `invalid_public_key` and names a supported `keyExchange`, it adopts that and tries once more (two attempts max). If the answer has `ciphertext`, it decapsulates (`kem::decapsulate`) and derives the session key (`kem::derive`) mixed with the TLS key; failure is `key_exchange_failed`. `link::session_of` reads the session; then a `link::Link` is created and `open(host)` connects. Returns null on any error with `error` filled. The `exchange` parameter is in/out: the learned exchange name is kept in the lane.

#### `Client::webtransport_port(pool, url)`
Asks `GET /api/link/webtransport` once per server and caches the port in `webtransport_ports_` (0 = none). A failed request returns 0 and is not cached; an answer without a usable port is cached as 0.

#### `Client::open_webtransport(url, port, target)`
Opens a `wt::Transport` (QUIC). If it fails with `timeout` or `network_error`, `webtransport_blocked_` is set: from then on the WebSocket stands in, forever for this client (like a browser without WebTransport).

#### `Client::open_lane(pool, key, protocol)`
Opens the road a module wants. Returns null if another thread is already opening it or the client is stopping; returns the existing road if it is alive and already that protocol. Steps: mark `opening`, `locate`, then
1. tcp/udp: `open_link`; remember the exchange; on failure set `link_failed`; on success `listen` (for the `realtime` key, packets whose first byte is below 0x80 go to `realtime_->push`, loss calls `realtime_->lost()`).
2. Fallback list: `["websocket"]`, or `["webtransport","websocket"]` for webtransport, or the lane's `browser` list for tcp/udp when the server named one.
3. WebTransport (needs https and not blocked), with the key in the address `/api/webtransport?key=...&module=...`.
4. WebSocket `/api/socket?key=...&module=...` if allowed.
5. Under the lock: clear `opening`, swap the new road in, close the old one outside the lock.
Caution: with `opening` set and a failure, `opening` is cleared anyway (the final lock block always runs).

#### `Client::follow(key, protocol, browser, move)`
The module said what connection it wants. Stores `browser`, maps `webtransport` to `websocket` if blocked, sets `lane.wanted`. If the wanted road is not there, not resting, and not being opened, sets `move = key` (the worker opens it after the answer). A tcp/udp counts as "resting" when the lane has an alive road (the one standing in) and `link_failed` is less than `kLinkRetry` ago (so a blocking network does not make each call wait for a timeout). If it wants HTTP and a road exists that is not `held`, closes that road.

#### `Client::lane_key(method, params)`
Normally `module_of(method)`. For `plugins.call` with a known `name` in `plugin_lanes_`, that plugin's own lane.

#### `Client::locate(pool)`
Makes sure the home is known. `locating_` lets one thread ask while others wait. It calls `GET /api/network/home` on the origin. An https origin never accepts an http home. Whatever happens, `located_` becomes true (an old server or a down server just keeps the given address). A found home is saved to storage.

#### `Client::forget_home()`
If the home differs from the origin, go back to the origin, clear `located_` and the saved home; returns true. Otherwise false.

#### `Client::after(job, result)`
Session bookkeeping after a call, under `state_`:
- `Start` with a token in the answer: store `{token, player, expiresAt}`, save to device, event `SignedIn`.
- `Upgrade`: replace `player`, event `Upgraded`.
- Error `not_signed_in` or `token_expired` and the job's token equals the current one: clear the session, event `Ended` (a newer session that came meanwhile is kept).
- `Me` with `not_signed_in`: error is cleared and body becomes `{"player":null}`.
Then, outside the lock, `realtime_->signed_in_changed()` if the session started or ended (an `Upgrade` does not call it) and `session_changed` for the event. Edge case: for a `Me` call that ends `Ended`, the error is cleared first, so the listener gets an empty `error`.

#### `Client::on_session(listener)`
Sets the listener (empty stops it).

#### `Client::session_changed(change, error)`
Copies the listener and the current player and queues the call with `later`, so the game hears it in `poll()`.

#### `Client::finish(job, result)`
Removes the id from `active_` and `matches_`. If the game cancelled it (`cancelled_`), the result becomes `aborted`. Sets `request` and queues the callback.

#### `Client::start(task, done)`
Queues work of its own (not a method call). Returns 0 on problem or stopping. Used by poll, content, match, join, leave, `sync_spawn`, `sync_despawn`, `sync_list`, `room_send` and `transfer`.

#### `Client::transfer(task, done)`
Like `start` but with a `Transfer` state saved in `transfers_` (so `progress` and `cancel` can find it). The state is removed when the callback runs. Subtle: the id is held in a shared pointer because the callback needs it before `start` returns.

#### `Client::upload(source, options, done)`
Needs a token (else `not_signed_in`). Builds the query `name`, and `access`, `folder`, `id` when given (all `encode`d), content type default `application/octet-stream`. Progress updates `state.done`, and returning false when `cancelled` stops it. `locate`, then `over_road` with a head JSON (method upload, key, token, size, name, optional fields, contentType). If a road took it, that is the answer. Otherwise it is sent over HTTP as `POST /api/storage/upload?...` and `hint("storage", ...)` follows the server's wishes for the next file.

#### `Client::download(id, offset, length, path, done)`
With an empty `path` the bytes end up in `result.body` (memory). With a path (note: then `offset` is ignored, the start is the size of the kept part or 0):
1. The file is written to `path.part`, with the file's etag in `path.part.etag`.
2. It first asks `storage.info` for the etag and the size. If the saved etag equals it and the part exists, it continues from the part's size (resume). A different etag starts again. `have > whole` or a size error starts again. If `storage.info` itself fails, that error is returned (`file_not_found` if the answer has no `file` object) and, when the server really answered (status not 0), the part files are removed. If the etag file or the part cannot be written, the result is `write_failed`.
3. A `Range: bytes=from-end` header is added when `from > 0` or `length > 0`.
4. The sink writes to the file or memory; `reset` (used on a retry) truncates the part back to `have` and seeks to the end.
5. If `have >= whole`, nothing is fetched. Otherwise `over_road` first, then HTTP.
6. After: a failed close is `write_failed`. If it resumed (`have` between 0 and `whole`) but the status is not 206, the server sent the whole file and would double the bytes, so it fails with `network_error` and forgets the part. On success the part is renamed to `path`, the etag file is removed, and the body is `{"path","size"}`. On `network_error`, `timeout` or `aborted` the part stays for the next try; any other error deletes it.

#### `Client::over_road(pool, head, body, request, taken)` (file version)
Moves one file on the road the server named for files. The decision `road` comes from `file_road_` or from the storage lane if it carries files, else http. WebTransport is tried on the storage lane or on a separate session (`file_session`), then a WebSocket (`ws::Socket::send_file`). `taken` tells the caller: true means "this is the final answer", false means "use HTTP". If a road breaks, the source is rewound and the next road starts from byte one. `aborted`, `read_failed`, `write_failed` stop everything (`taken` true). Returns an empty `Result` when nothing took the file.

#### `Client::file_session(pool)`
A WebTransport session just for files, when storage lives on another connection. Reused while alive, replaced if it broke. Returns null if no WebTransport port or it fails to open.

#### `Client::heard_files(result)`
Stores `result.files` in `file_road_` when it is http, websocket or webtransport.

#### `Client::hint(pool, key, result)`
For file bytes that went over HTTP: still apply the answer's wishes (`heard_files`, `follow`) and open the moved lane.

#### `Client::progress(request, done, total)`
Reads an upload or a download's counters. False when not running.

#### `Client::cancel(request)`
Sets `cancelled` on a transfer (the progress callback sees it and stops for real). If the job is still queued it is removed and ended with `aborted`. If it is already running, the id goes into `cancelled_` and the result becomes `aborted` when it ends (the server may still have done it). A running match bumps `match_round_` so its wait ends.

#### `Client::on_assigned(listener)`
Sets the listener and resets the timer so the next `poll` asks at once.

#### `Client::rooms_call(pool, action, body)`
Rooms calls need a player (`not_signed_in` otherwise) and always go over HTTP: `locate`, then `over_http("rooms."+action)`.

#### `Client::nearest_region(pool)`
Calls `rooms.regions`. With less than two regions it returns the only one or the default. Otherwise it pings each region's `probe` URL (an empty probe means the game's home; regions with no `probe` field are skipped): one warm-up request, then `kPingRounds` timed requests, the smallest time wins. Nothing answers gives the default. A failed list returns `""`.

#### `Client::content(language, done)`
Fetches texts and remote config. The language is cleaned to letters, digits, `-` and `_` (safe for the address). The last answer is kept on the device (`content` key: language, etag, body). It sends `If-None-Match`. If a kept copy for the same language exists, a 304 returns it as status 200; a `network_error` or a `timeout` returns it with the error cleared but the status stays as it was (0 for those two). Without a kept copy for that language no `If-None-Match` is sent and errors pass through. A fresh 200 is saved; `no_content` deletes the saved copy. Only one language is kept. Note: its comment in the source describes waiting in line by mistake (a misplaced comment), but the code is content.

#### `Client::match(template, region, done)`
Waiting in line. Takes a snapshot of `match_round_`. The task: pick the region (the given one, or `nearest_region`), call `rooms.current` to remember the room the player was in before, call `rooms.match`. Then loop: sleep in 50 ms steps up to 1 s, checking `stopped()` (client stopping or round changed): on stop it calls `rooms.cancel` and returns `aborted`. Then `rooms.current`; a room with a different id than before ends the wait and returns the room JSON. If the line forgot the player (`waiting` false), it calls `rooms.match` again. Errors in a poll are ignored. It holds one worker thread the whole time. After queueing, the id is added to `matches_` so `cancel` can stop it.

#### `Client::cancel_matches()`
Bumps `match_round_`: every waiting match ends with `aborted`.

#### `Client::join(room_id, binary, listener)`
Returns a room handle (not a request id), or 0 (also 0 when `room_id` is empty or the client has a problem). It makes a `Room` right away so events have a place, then a task: `rooms.join` gives an entry with `ticket`, optional `url` (room on another server), `room.connection` (`mode`, `keyExchange`, `encryption`) and `webtransport.port`. Connection choice:
1. mode tcp/udp and the exchange and cipher are supported: `open_link` to `/api/rooms/link`; attach to a temporary `Room` (`attempt`).
2. mode webtransport and binary format, https, not blocked: `open_webtransport` to `/api/rooms/webtransport?ticket=`.
3. Otherwise or after a failure (each failure asks for a new ticket with another `rooms.join`): a WebSocket `/api/socket?ticket=`.
`attempt` swaps a fresh Room into `rooms_[handle]` while trying and puts the old one back on failure. If the game let the room go meanwhile, it stops quietly. Failures emit `RoomEvent::Failed` with the error. If `start` fails the handle is removed.

#### `Client::room(handle)`
The Room for a handle or null.

#### `Client::leave(handle)`
Removes the room from the map at once (no more events) and says leave on a worker (it waits for the room). Returns the request id or 0.

#### `Client::sync_spawn`, `sync_despawn`, `sync_list`
Sync = the physics sync feature: objects a player moves in a room are shared with others. These run `Room::spawn`, `Room::despawn` and `Room::list` on a worker (they wait for the room's reply). They return 0 if the handle is unknown. `sync_list` has no callback and no id (a snapshot comes as an event).

#### `Client::room_send(handle, message, done)`
Runs `Room::say("message", message)` on a worker. 0 if the handle is unknown.

## Settings, constants and limits

| Name | Value | Meaning |
|---|---|---|
| `kMaxThreads` | 16 | upper limit of worker threads |
| `Options.threads` | 3 | default workers, clamped to 1..16 |
| `Options.timeout_ms` | 10000 | default timeout, never below 1 |
| `kLinkRetry` | 60 s | a failed tcp/udp is not tried again before this |
| `kBusyTries` | 3 | times a 503 `busy` is retried |
| busy wait spread | 0.5..1.5 | random factor on `Retry-After` (1 s if absent) |
| `kMatchPollMs` | 1000 | how often a wait in line looks for a room (checks stop every 50 ms) |
| `kAssignedEvery` | 2 s | how often the assigned-room listener asks |
| `kPingRounds` | 3 | timed pings per region |
| size margin in `send` | +64 | bytes added to the call size when checking `fits` |
| storage keys | `home`, `session`, `content` | what is kept on the device |
| headers sent | `X-Ansekai-Key`, `X-Ansekai-SDK`, `Authorization` | on every request |
| headers read | `x-ansekai-protocol`, `-lane`, `-files`, `-browser`, `etag`, `retry-after` | server hints |

## Things that bite

- Callbacks run only in `poll()`. If the game never polls, no answer, event or room message arrives.
- `Result.status == 0` means no answer came. A server answer is never 0.
- Lock rules: roads are always closed OUTSIDE `lanes_mutex_` and `state_`. Callbacks and listeners are copied under the lock and called outside it. Keep this when you edit.
- `open_lane` returns null when another thread is already opening the same lane. Callers must accept null.
- Waiting in line (`match`) takes a worker thread for a long time. With `threads = 1` other calls wait behind it.
- `cancel` of a running normal call does not stop the server; only its result becomes `aborted`.
- An https game never goes down to plain http, in `locate`, in the saved home and in a 421 answer.
- A saved home can be stale: `exchange` forgets it once and re-asks the origin.
- `webtransport_blocked_` never resets for the life of the client.
- A resumed download depends on the `.part` and `.part.etag` files; do not remove or rename them by hand while a download runs.
- `Session::End` clears the session before the server hears the logout; the token of the job is still sent.
- Rooms calls always need a signed-in player and never move to another road.
- `bytes_of_hex` does not check its input.

## How to change it

1. Add a new server method over HTTP: add one line to `kRoutes` in `client.cpp` (`{"module.name", {"POST", "/api/..."}}`). Nothing else is needed for `Client::call`. If the C API or a wrapper needs a function, add it in `capi.cpp` (another part).
2. Add a new thing the client keeps on the device: use `storage_.get(key)` / `storage_.set(key, value)` like `content` does, and read it in the constructor if it must survive a restart.
3. Add a new answer hint header: read it in `exchange` and in `over_road` (the road reply), add a field to `Result` in `client.hpp`, and act on it in `run` or `follow`.
4. Add a new connection kind (a new `Road`): implement `Road` (`road.hpp`), open it in `open_lane` (before the fallback loop), add the name to the accepted protocol lists in `exchange` and `send`, and decide what it does in `follow`.
5. Add a new kind of background work (like `content`): write a public method that calls `start(task, done)`; the task receives the worker's `http::Pool`, should call `locate(pool)` first, and returns a `Result`. Long loops must check `stopping_`.
