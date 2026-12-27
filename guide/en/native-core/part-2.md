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
3. The worker calls `run()`. `locate()` asks once per start (`GET /api/network/home`) which server holds the game; the home kept on the device stands in while there is no answer. `send()` picks a road or HTTP. HTTP goes through `over_http` -> `exchange`.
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
- `ca_pem`: extra root certificates in PEM. `insecure_tls`: skip the certificate check of a server on this machine (for local testing only).
- `sdk` (default `"native"`): name told to the server in `X-Ansekai-SDK` together with the version (so a Godot wrapper can say `godot`).

#### `struct Result`
How a call ended. Passed to every `Done` callback.
- `request`: the id the call got (set in `finish`).
- `status`: HTTP status, or the status in a road reply. 0 means "no answer".
- `error`: empty on success, else a short code from the server (`not_signed_in`, `busy`...) or from the client (`network_error`, `connection_lost`, `timeout`, `aborted`, `unknown_method`, `live_connection_needed`, `write_failed`, `read_failed`, `file_not_found`...). `network_error` is a call no server ran, `connection_lost` one that left before its connection broke.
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
Why the signed-in player changed: `SignedIn` (1: register/login/guest), `SignedOut` (2: the game logged out), `Ended` (3: the server ended it, `not_signed_in` or `token_expired`), `Upgraded` (4: a guest got an email or Google, or the player proved or changed the email, same player).

#### `using SessionListener`
`void(SessionChange, const std::string &player, const std::string &error)`. `player` is the player JSON or empty; `error` is filled only for `Ended`.

#### `enum class Session`
What a call does with the session besides calling: `None`, `Start` (answer is a new session), `Upgrade` (player in the session changes), `End` (logout: gone at once locally), `Me` (nobody signed in is an answer, not an error).

#### `class Client`
Copying is deleted. Public methods are described below with their implementations. Private parts are described here:
- `struct Job`: one queued unit: `id`, `method`, `params`, `session`, `token` (copied at call time, so a later login doesn't change an old call), `done`, and `task` (work of its own instead of a call, like waiting in line or a transfer).
- `struct Lane`: per module key: `wanted` (default "http"), `road`, `opening` (a thread is opening it), `held` (the realtime module keeps its road even if HTTP is asked), `exchange` (key exchange name learned for tcp/udp), `browser` (fallbacks), `failed` (the connections that fell silent under a call of this module or that it can't have, by protocol, and when).
- `struct Transfer`: `done` and `total` (atomics) and `stop`, a `net::Stop` that ends every wait of an upload or a download.
- Members: `options_`, `origin_` (the address the game was given), `home_` (where the game really lives), `located_`, `asked_` (when the origin was last asked, under `locating_`), `storage_`, `tls_`, `problem_`, `session_` (JSON `{token, player, expiresAt}` or null), `session_listener_`, mutexes `state_` (home and session) and `locating_` (one thread asks for the home), `lanes_`/`plugin_lanes_`/`webtransport_ports_`/`file_road_`/`file_session_`/`failed_`/`files_muted_` under `lanes_mutex_`, the queue `jobs_` with `jobs_mutex_`, beside it `parked_`, `wishes_`, `vain_`, `openers_` and `idle_`, `wake_`, `stopping_`, `next_id_`, the queue `finished_` with `finished_mutex_`, `threads_`, `realtime_`, rooms (`rooms_`, `next_room_`, `rooms_mutex_`), `match_round_`, `transfers_` (with `transfers_mutex_`), the sets `active_`, `cancelled_`, `matches_` (all three under `jobs_mutex_`), and the "assigned room" listener state (`assigned_`, `assigned_room_`, `assigned_asking_`, `assigned_next_`, `assigned_mutex_`).
- More members: `turn` in a `Job` with `next_turn_` and `session_turn_` (sign ins and sign outs in the order the game asked for them), `stop_` (files, roads that open and the realtime thread end with the client at once) and `calls_stop_` (a call over HTTP has a moment more), `closed_` (no callback runs anymore), `retired_` (roads another one took over from), `leaving_` (rooms whose leave waits for its answer) and `match_turn_` (the newest wait in line owns the place).

### `src/client.cpp` — the implementation

Callers: `capi.cpp` (the C API wraps every public method), `realtime.cpp` (uses `live_call`, `release_live`, `protocol_of`, `later`, `tls`, `timeout_ms`), `rooms.cpp` (uses `timeout_ms`, `player`, `later`, `sync_list`).

#### `kMaxThreads` (16), `kBusyTries` (3), `Options::rest_ms` (60 s)
Constants at file level. See the table below.

#### `struct Route` and `kRoutes`
A table from method name to HTTP verb and path. It is the same table as the Web SDK. Only methods in this table can go over HTTP. Notice: `auth.me` is GET, everything else POST. Methods: auth (register, login, guest, google, upgrade, forgot, reset, verify, email, confirm, logout, me), data (get, list, set, delete, increment), realtime (get, list, set, delete, sync), `plugins.call`, storage (info, list, url, update, delete), cache (get, set, delete, increment), rooms (current, match, cancel, create, list, regions, join). Upload and download are not here: they have their own paths.

#### `kMatchPollMs` (1000), `kAssignedEvery` (2 s), `kPingRounds` (3)
Local constants: how often matching looks for a room, how often the assigned-room listener asks, how many timed pings per region.

#### `kLiveOnly`
Set of `realtime.subscribe`, `realtime.unsubscribe`, `realtime.ping`. Over HTTP these return `live_connection_needed` instead of `unknown_method`.
#### `kTwice`
The methods that change nothing, or nothing more the second time (`data.get`, `storage.list`, `rooms.current`, `realtime.*` reads, ...). Only they go again after their answer got lost. A new method that only reads belongs here; one that writes never does.

#### `browser_modes(text)`
Splits a comma list from `x-ansekai-browser`. Keeps only `webtransport` and `websocket`, each once, in order. Example: `"webtransport,foo,websocket,websocket"` gives `[webtransport, websocket]`.

#### Safe JSON reads (`src/fields.hpp`, `src/fields.cpp`)
Everything a server sent is read through these, so a missing field or one of another type never throws. `read_json(text)` parses and gives a discarded value for broken JSON or one deeper than `kMaxDepth` (300 levels; the server itself reads 256). `write_json(value)` writes a text for the game and puts the sign for an unknown letter where bytes are not UTF-8. `field_of(value, name)` gives a field or null; `text_of`, `whole_of`, `number_of`, `flag_of` and `port_of` give it as a string, a whole number, a number, a bool or a port, or their fallback.

#### `guarded(work)`
Runs the work of a call and turns an exception into a failed `Result`, so nothing ends the worker thread: `invalid_json` for a text of the game that is not UTF-8 or nests too deep, `server_error` for anything else.

#### `read_reply(reply, result)`
Fills status, body, error and `retryAfter` of a `Result` from a reply that came over a road. Used by both `over_road` methods.

#### `open_beside(path, append)`
Opens the `.part` and `.part.etag` files of a download. On non-Windows a symbolic link under that name is refused (`O_NOFOLLOW`).

#### `failed(error)`
Builds a `Result` that has only `error` set (status 0).

#### `encode(text)`
Percent-encodes for a URL query. Letters, digits and `- _ . ~` stay; every other byte becomes `%XX`. Example: `"a b"` becomes `a%20b`.

#### `hex_of(bytes)` and `bytes_of_hex(hex)`
Bytes to lowercase hex, and back. `bytes_of_hex` gives an empty string when the text is not hex or has an odd digit.

#### `module_of(method)`
The part before the first dot: `"data.get"` gives `"data"`. This is the lane key of normal calls.

#### `Client::sdk_name()`
Returns `options_.sdk + "/" + ANSEKAI_SDK_VERSION` (the version comes from the project version in CMake). Sent as `X-Ansekai-SDK`.

#### `Client::Client(options)`
Described in "start to finish". Order: parse URL, check key, check TLS error, set `origin_` and `home_`, load the saved `home` (only one kept with the same origin, and through `address_of`; any other is removed), give the servers saved under `hybrid` to `tls_` and keep new ones, load saved `session` (must be an object with a token), create `Realtime`, start threads. On error it returns early with `problem_` set and no threads. Storage failures are silent (the storage object handles them).

#### `Client::~Client()`
Shutdown order matters. `close()` first, then `stopping_` and the queued jobs go. `stop_` ends the files, the roads that are being opened and the realtime thread at once; `calls_stop_` gives a call over HTTP that is on its way `kLastCallMs`, because it may be the last save of the game and the thread that destroys the client is the one the game draws on. `match_round_` ends the waits in line. Every room, also one whose `leave` waits, gets `end()` so its calls wake up. `close_roads` ends every road, realtime stops, the workers are joined, and `close_roads` runs once more for a road that opened meanwhile. Callbacks still in `finished_` never run.

#### `Client::close()`
Sets `closed_`: `poll` runs no callback after it. The C API calls it before it lets go of the client, so a callback can destroy the client it came from.

#### `Client::close_roads()` (private)
Takes every road out of the lanes, `file_session_` and the ones in `retired_`, calls `shutdown()` on all of them and then `close()`, so all together take as long as one.

#### `Client::call(method, params, session, done)`
Public. Returns the request id, or 0 if the client has a problem or is stopping. It copies the current token into the job. For `Session::End` the session is removed from memory and device at once (even if the server never hears it), then, only if a session really existed, `realtime_->signed_in_changed()` and a `SignedOut` event follow. For `Me` or `End` with no token it answers immediately without any network (`{"player":null}` or `null`). Otherwise the job is queued and a worker is woken. Edge case: the token in the job is the one at call time. Caller: the C API.
A sign in or a sign out takes the next `turn`, a sign out counts at once.

#### `Client::poll()`
Public, game thread. Gives 0 after `close()`. First, if someone listens with `on_assigned`, nobody is already asking, the 2 s timer passed and a token exists, it starts a hidden `rooms.current` request. When that answers and the same player is still signed in, a room whose id differs from the last announced one calls the listener with the room JSON (once per new room). Then it runs the callbacks that were in `finished_` when it began, in order and one at a time: it takes one out, runs it and looks at `closed_` again, so a callback may destroy the client and one that throws takes no other with it. Returns how many ran. Callbacks run without any lock held, so they can call back into the client.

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
For the realtime module. It marks lane `realtime` as `held`, takes its road with `road_of` (one that kept silent is let go there), waits with `settle` while another thread is opening it, and opens one with `open_lane` only when `open` is true: `Realtime::connect` says so, every other call ends with `network_error` without a road, so nothing goes around the wait between two connections. The wanted protocol is tcp/udp/webtransport as asked, otherwise websocket, since HTTP can't hear changes. After an answer it looks with `follow` whether the module wants another road that may be tried again, so what stood in gives its place back. Caller: realtime.cpp.

#### `Client::release_live()`
Clears `held`. If the module wants HTTP, the road is taken out of the lane and retired.

#### `Client::work()`
The worker thread loop. It owns one `http::Pool` (so its HTTP connections stay open between calls). It waits on `wake_`, pops a job, runs it (`task(pool)` or `run`), then `heard_files`, `after`, `finish`, and only after the game has its answer it looks after the road the module asked for (`want`). A job whose module refused the connection isn't finished but parked. Calls that waited for a road until their time was over (`late_calls`) end here too. Returns when `stopping_`.

#### `Client::want(wish)`, `wish(lane, protocol)`, `own_wish()`, `hand_over()`, `open_roads()`, `fulfill(pool, wish)`
A `Wish` is a road somebody wants open, one for each lane at most. A worker takes the one it made itself (`own_wish`) while another worker is idle, its HTTP connection is there already. Otherwise one of `kOpeners` threads beside the workers opens it (`open_roads`, started by `hand_over` the first time). So a network that swallows a road never holds the last thread that is free for calls, also with `threads = 1`. `fulfill` runs `open_lane` and then `opened`.

#### `Client::park(job, refusal)`, `opened(lane)`, `takes(refusal)`, `give_up(parked)`
A call its module refused (`Refusal`: the lane, what it accepts, what the game hears if nothing opens) waits in `parked_` beside the queue and holds no thread. All calls of a module wait for the same road. When it is there `opened` puts them back in front of the queue in their order, marked `tried.opened`; when none opened they end together with the refusal, and one that is refused in the second after that (`vain_`) ends at once. The road is part of the time of a call: `until` is `timeout_ms` after a thread took it, and with less than `kLeastCallMs` left it isn't sent anymore, nobody could say whether it ran.

#### `Client::run(pool, job, move)`
Gets the lane key, `locate`, `send`. For `plugins.call` with a status it stores or erases the plugin's own lane (`plugin_lanes_[name]`) depending on `result.lane`. For any module except `rooms` it calls `follow` with the lane and hints. Rooms never move: they use HTTP and their own sockets.

#### `Client::send(pool, key, method, params, token, again)`
Chooses the road for a key. If the road can't carry the size (`fits`, UDP carries one packet; size is estimated as method + params + token + 64) it goes by HTTP this once. A call that isn't in `kTwice` is only given to a road that is surely there: when nothing was heard on it for `kRested`, `answers` asks for a sign of life first (`kAnswerMs`), and a road without one is dropped and HTTP takes the call.

If the call never left whole (`network_error`) it goes once more over HTTP. So does one in `kTwice` when the road broke or kept silent (status 0, not `alive` or `stale`). Anything else ends with `connection_lost` or `timeout`, the server may have run it. A read never ends with `connection_lost`, it is `network_error` then. When the module refused the connection (`wrong_connection`) `send` fills `refusal` and comes back, the worker parks the call; inside a task, like the `storage.info` of a download, it waits for the road itself. `Tried` remembers both ways apart, so a write that went over HTTP because its road broke still gets a new road when HTTP is refused. Without one it ends with `network_error`, it never left.

If the server answers `wrong_connection` and names a protocol, it stores the browser fallbacks, opens that lane and repeats the call once, only if the opened road is the asked protocol or one of the fallbacks. Recursion is limited by `again`.

#### `Client::over_http(pool, method, params, token)`
Looks up `kRoutes`. Unknown gives `unknown_method` (or `live_connection_needed`). Builds the `http::Request`: a POST body is the params when it is an object, else `{}`, and `twice` says whether the method is in `kTwice`. Calls `exchange`.

#### `Client::exchange(pool, request, token, again, busy)`
The one door for every HTTP call. Adds `X-Ansekai-Key`, `X-Ansekai-SDK` and `Authorization: Bearer` (if a token). Sends to `home_`. Then:
- No response: when the request left whole (`pool.left()`) and can't go twice, the server may have run it: it ends with `connection_lost` (or `timeout`). Otherwise, if not already retried and the error comes from the network (not `aborted`, `read_failed`, `write_failed` or `invalid_request`), `home_moved` asks the origin again and the call goes once more when the game lives somewhere else.
- Reads headers `x-ansekai-protocol` (accepted values http, websocket, webtransport, tcp, udp), `x-ansekai-lane`, `x-ansekai-files`, `x-ansekai-browser`, `etag` (strips `W/` and quotes).
- Status 421: the body names a new `home`. `told_home` decides whether it counts and keeps it; the call then repeats once, that server didn't run it.
- Status 503 with error `busy` (up to `kBusyTries` times): `rest`s `retry-after` seconds (1 if missing) times a random 0.5..1.5, so a crowd turned away together does not return together, and retries.
- Status >= 400: `error` from the body or `server_error`, and `retryAfter` if an integer.
- `body` is `"null"` when empty or not JSON, else the raw text.
Note the body may be a sink-streamed download (then the body is empty).

#### `Client::retry(request, error)`
Before repeating a request, rewinds a file source and resets a sink. If that fails the repeat is cancelled with `read_failed` or `write_failed`.

#### `Client::rest(seconds, stop)`
A sleep between two tries in steps of 50 ms, it ends early when the client stops or `stop` passed.

#### `Client::over_road(road, method, params, token)` (call over a road)
Calls `road.call`. Turns the reply `{status, body, protocol, lane, files, browser}` into a `Result` exactly like the HTTP path (so callers do not care which road). Error and `retryAfter` are read the same way. A reply of nullopt becomes `failed(error)`.

#### `Client::road_of(key)`
Returns the open road of a lane, or null. A road that is dead or `stale()` (the server forgot it, or it kept silent under a call) is taken out of the lane and retired, and for the `realtime` lane `realtime_->lost()` follows. Never on the thread of the road itself.

#### `Client::drop(key, road)`, `Client::retire(road)`, `Client::road_lost(road)`
`drop` lets a road go that a call found gone, unless another one took its place already.

`retire` is how a road leaves: no new call takes it, the calls on it still get their answers, and whoever holds the last `shared_ptr` closes it (at once when nobody does). `retired_` remembers it weakly so the destructor can end it. Closing a road that others still wait on would leave their writes without an answer.

`road_lost` is what a road of the realtime module calls when it ended by itself. One that another road took over from says nothing about the one in use.

#### `Client::open_link(pool, url, path, body, udp, exchange, error)`
Makes a TCP or UDP link. It POSTs to `path` (`/api/link/session` for modules, `/api/rooms/link` for rooms) over TLS, sending the key and, if the key exchange is `ml_kem...`, a fresh public key (`kem::generate`) in `publicKey`. If the exchange is `ml_kem...` but `kem::generate` fails, the error is `unsupported_key_exchange`. If the server answers `invalid_public_key` and names a supported `keyExchange`, it adopts that and tries once more (two attempts max). If the answer has `ciphertext`, it decapsulates (`kem::decapsulate`) and derives the session key (`kem::derive`) mixed with the TLS key; failure is `key_exchange_failed`. `link::session_of` reads the session; then a `link::Link` is created and `open(host)` connects. Returns null on any error with `error` filled. The `exchange` parameter is in/out: the learned exchange name is kept in the lane.

#### `Client::webtransport_port(pool, url)`
Asks `GET /api/link/webtransport` once per server and caches the port in `webtransport_ports_` (0 = none). A failed request returns 0 and is not cached; an answer without a usable port is cached as 0.

#### `Client::way_to(mode, server)`
The name a connection to a server rests under in `failed_`: the protocol alone for the home, with the host for a room on another server, whose port may be blocked while the one of the home isn't.

#### `Client::open_lane(pool, key, protocol, refused, there)`
Opens the road a module wants, or what stands in for it. Returns null if another thread is already opening it or the client is stopping; returns the road there is when it is alive and already that protocol. Steps: mark `opening`, `locate`, then
1. `ways_of(key, protocol)` gives the connections in their order: the wish, then the `browser` list the server named for tcp/udp, or the WebSocket. The one the module just `refused` is left out.
2. What is `resting` goes to the end of the list: it is tried again only when nothing else opens, a module that takes nothing else still gets its calls through.
3. Each one is opened with `open_way` until one works. When the road that is in use now comes up in the list it stays and is returned.
4. What a failure says is in `Failure`: `Network` (it opened or should have and nothing came back) rests in `failed_` for every module, `Module` (the server said no, like a limit of this module, or this client can't speak its key exchange) in `Lane::failed` for this one, `Away` (the server wasn't reached) says nothing. `there` says that the server answered a moment ago, then a WebSocket or WebTransport that isn't reached is blocked.
5. Under the lock: clear `opening`, swap the new road in.
Caution: `opening` is cleared however the function ends, also by an exception: a guard object made right after it was set does it.
The old road is retired, not closed. When it was the one of the `realtime` module, `realtime_->moved()` tells the server every path again on the new one.

#### `Client::open_way(pool, url, key, mode, there, failure)`, `Client::answered(road, wait_ms)`
`open_way` opens one connection: tcp/udp with `open_link`, WebTransport at `/api/webtransport?key=...&module=...` (needs https), the WebSocket at `/api/socket?key=...&module=...`. It sets the callbacks of the `realtime` key (packets whose first byte is below 0x80 go to `realtime_->push`, the end to `road_lost`) and then asks the server a question with `answered`. Only a road with an answer is given out: a network that swallows its packets, or a proxy that opens a WebSocket and forwards nothing, would swallow the first write too, and nobody could say whether it ran. While `answered` waits the road is in `retired_`, so a client that is destroyed ends this wait like it ends the roads in use.

#### `Client::resting(key, mode)`, `Client::waited_in_vain(key, road, result)`
`resting` says whether a connection failed less than `rest_ms` ago, for this module or on this network. `waited_in_vain` notes one that fell silent under a call. A road that was quiet for more than `kRested` before the call doesn't count: it was forgotten, like after a sleep of the device, and a new one works at once. One silence counts once however many calls waited on it (`Road::count_silence`). `Lane::silences` counts them in a row: a network that lets a few packets through and then none would get a write lost every minute, so the rest doubles each time up to `kMostRests` and starts over after a road that worked for `kWorkedRests` rests (`Road::worked`).

#### `Client::follow(key, protocol, browser, move)`
The module said what connection it wants. Stores `browser`, sets `lane.wanted`. Goes through `ways_of`: when the road in use comes first nothing happens, when one that isn't `resting` comes before it `move = key` (a wish after the answer). When all of them rest the calls stay on HTTP, so a blocking network doesn't make each call open one again. If it wants HTTP and a road exists that is not `held`, closes that road.
A road that is let go is retired.

#### `Client::lane_key(method, params)`
Normally `module_of(method)`. For `plugins.call` with a known `name` in `plugin_lanes_`, that plugin's own lane.

#### `Client::locate(pool)`
Makes sure the origin was asked once in this run. `locating_` lets one thread ask while others wait. It calls `ask_home`, and whatever happens `located_` becomes true.

#### `Client::ask_home(pool)`
`GET /api/network/home` on the origin, called under `locating_`. When a home other than the origin is known it waits `kKnownHomeWaitMs` at most. A 404 or an empty `home` means the origin itself, a `home` that `address_of` accepts replaces the current one, anything else (no answer, a 500) leaves the current one.

#### `Client::take_home(home)`
Sets `home_` and saves `{origin, url}` under `home` in the storage; nothing is saved when the home is the origin itself. The file is only written when the note changed.

#### `Client::told_home(server, home)`
A 421 of `server`. If the home changed while the call was on its way, what `server` says is ignored and the call goes to the new home. Otherwise the named address counts when `address_of` accepts it. Returns true when the call has another server to go to.

#### `Client::home_moved(pool, silent)`
The home `silent` did not answer. Unless another call already found a new home, the home is the origin itself, or the origin was asked in the last `kHomeRest`, it asks the origin again. True when the home is another one now. A home that stays the same is kept, also when the origin is down.

#### `Client::address_of(text)`
The rule for every address a server names (home, room `url`, region probe): `Url::parse` must accept it, and with an https origin it must be https. Names on another domain are fine.

#### `Client::after(job, result)`
Session bookkeeping after a call, under `state_`:
- `Start` with a token in the answer: store `{token, player, expiresAt}`, save to device, event `SignedIn`.
- `Upgrade` (`auth.upgrade` and `auth.confirm`): replace `player`, save to device, event `Upgraded`.
- `Me` with a player that is another one than the saved one, for example with an email that was proven on another device: replace `player` and save to device. No event, nobody signed in or out here.
- Error `not_signed_in` or `token_expired` and the job's token equals the current one: clear the session, event `Ended` (a newer session that came meanwhile is kept).
- `Me` with `not_signed_in`: error is cleared and body becomes `{"player":null}`.
Then, outside the lock, `realtime_->signed_in_changed()` if the session started or ended (an `Upgrade` does not call it) and `session_changed` for the event. Edge case: for a `Me` call that ends `Ended`, the error is cleared first, so the listener gets an empty `error`.
A `Start` whose `turn` is older than the one the session comes from changes nothing and ends with `aborted`: the game signed someone else in or out since. An `Upgrade` only changes the player of the session it was asked with.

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
Moves one file on the road the server named for files. The decision `road` comes from `file_road_` or from the storage lane if it carries files, else http. WebTransport is tried on the storage lane or on a separate session (`file_session`), then a WebSocket (`ws::Socket::send_file`). `taken` tells the caller: true means "this is the final answer", false means "use HTTP". If a road breaks, the source is rewound and the next road starts from byte one. A road where nobody answered rests like the ones of the modules (`resting`), one that fell silent under a file keeps the next files on HTTP (`files_muted_`). A session that was quiet for more than `kRested` is asked before a file is given to it. `aborted`, `read_failed`, `write_failed` stop everything (`taken` true). Returns an empty `Result` when nothing took the file.
An upload that ends with `connection_lost` or `timeout` left whole, the server may have the file: it stops there (`taken` true) instead of making a second one on the next road.

#### `Client::file_session(pool)`
A WebTransport session just for files, when storage lives on another connection. Reused while alive, replaced if it broke. Returns null if no WebTransport port or it fails to open.

#### `Client::heard_files(result)`
Stores `result.files` in `file_road_` when it is http, websocket or webtransport.

#### `Client::hint(key, result)`
For file bytes that went over HTTP: still apply the answer's wishes (`heard_files`, `follow`) and wish for the lane that moved. It opens later, the game hears of its file first.

#### `Client::progress(request, done, total)`
Reads an upload or a download's counters. False when not running.

#### `Client::cancel(request)`
Sets `cancelled` on a transfer (the progress callback sees it and stops for real). If the job is still queued it is removed and ended with `aborted`. If it is already running, the id goes into `cancelled_` and the result becomes `aborted` when it ends (the server may still have done it). A running match bumps `match_round_` so its wait ends.
The `stop` of a transfer ends its waits at once, also when the network takes nothing.

#### `Client::on_assigned(listener)`
Sets the listener and resets the timer so the next `poll` asks at once.

#### `Client::rooms_call(pool, action, body)`
Rooms calls need a player (`not_signed_in` otherwise) and always go over HTTP: `locate`, then `over_http("rooms."+action)`.

#### `Client::nearest_region(pool)`
Calls `rooms.regions`. With less than two regions it returns the only one or the default. Otherwise it pings the `probe` URL of each of the first `kMaxRegions` regions (an empty probe means the game's home; regions with no `probe` field, or one that `address_of` refuses, are skipped), waiting `kPingWaitMs` at most each time: one warm-up request, then `kPingRounds` timed requests, the smallest time wins. Nothing answers gives the default. A failed list returns `""`.

#### `Client::content(language, done)`
Fetches texts and remote config. The language is cleaned to letters, digits, `-` and `_` (safe for the address). The last answer is kept on the device (`content` key: language, etag, body). It sends `If-None-Match`. If a kept copy for the same language exists, a 304 returns it as status 200; a `network_error` or a `timeout` returns it with the error cleared but the status stays as it was (0 for those two). Without a kept copy for that language no `If-None-Match` is sent and errors pass through. A fresh 200 is saved; `no_content` deletes the saved copy. Only one language is kept. Note: its comment in the source describes waiting in line by mistake (a misplaced comment), but the code is content.

#### `Client::match(template, region, done)`
Waiting in line. Takes a snapshot of `match_round_`. The task: pick the region (the given one, or `nearest_region`), call `rooms.current` to remember the room the player was in before, call `rooms.match`. Then loop: sleep in 50 ms steps up to 1 s, checking `stopped()` (client stopping or round changed): on stop it calls `rooms.cancel` and returns `aborted`. Then `rooms.current`; a room with a different id than before ends the wait and returns the room JSON. If the line forgot the player (`waiting` false), it calls `rooms.match` again. Errors in a poll are ignored. It holds one worker thread the whole time. After queueing, the id is added to `matches_` so `cancel` can stop it.
When the answer of the first `rooms.match` got lost (`connection_lost`, `timeout`) the player may be in line, so the wait goes on; if the first `rooms.current` gets no answer either, the server is away and the call ends with that error. A poll that says nobody is signed in ends it too. On a stop `rooms.cancel` only goes out while no newer wait began, a player has one place in line.

#### `Client::cancel_matches()`
Bumps `match_round_`: every waiting match ends with `aborted`.

#### `Client::join(room_id, binary, listener)`
Returns a room handle (not a request id), or 0 (also 0 when `room_id` is empty or the client has a problem). It makes a `Room` right away so events have a place, then a task: `rooms.join` gives an entry with `ticket`, optional `url` (room on another server), `room.connection` (`mode`, `keyExchange`, `encryption`) and `webtransport.port`. A `url` that `address_of` refuses ends the join with `invalid_url`. Whatever error ends the task, the callback of the task tells the game with one `Failed` event. Connection choice:
1. mode tcp/udp and the exchange and cipher are supported: `open_link` to `/api/rooms/link`. mode webtransport, binary format and https: a session at `/api/rooms/webtransport?ticket=`.
2. A WebSocket `/api/socket?ticket=`, every room has one. What rests (`failed_`, `way_to`) goes behind it, so a network that blocks UDP costs the time of the `hello` (4 seconds) once and not at every join.
3. Every connection after the first gets a new ticket with another `rooms.join`. One where nobody was heard rests from then on.
`attempt` swaps a fresh Room into `rooms_[handle]` while trying and puts the old one back on failure. If the game let the room go meanwhile, it stops quietly. Failures emit `RoomEvent::Failed` with the error. If `start` fails the handle is removed.

#### `Client::room(handle)`
The Room for a handle or null.

#### `Client::leave(handle)`
Removes the room from the map at once (no more events) and says leave on a worker (it waits for the room). Returns the request id or 0.
The room is kept weakly in `leaving_` until then, so the destructor can end its wait.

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
| `Options::rest_ms` | 60 s | a connection that failed or fell silent is not tried again before this while something else works; the tests set less |
| `kMostRests` | 15 | the longest rest of a connection that falls silent again and again, in rests |
| `kWorkedRests` | 5 | a road that worked this long, in rests, starts the count over |
| `kOpeners` | 2 | threads beside the workers that open roads |
| `kVain` | 1 s | a call refused this soon after no road opened ends at once |
| `kLeastCallMs` | 2000 | with less time left a call isn't sent on a new road |
| `kBusyTries` | 3 | times a 503 `busy` is retried |
| busy wait spread | 0.5..1.5 | random factor on `Retry-After` (1 s if absent) |
| `kMatchPollMs` | 1000 | how often a wait in line looks for a room (checks stop every 50 ms) |
| `kAssignedEvery` | 2 s | how often the assigned-room listener asks |
| `kPingRounds` | 3 | timed pings per region |
| `kMaxRegions` | 32 | regions that are pinged |
| `kPingWaitMs` | 3000 | longest wait for one ping |
| `kKnownHomeWaitMs` | 3000 | how long a start waits for the origin when a home is known |
| `kHomeRest` | 10 s | the origin is not asked again sooner than this |
| `kRested` | 40 s | a road quiet for longer is asked for a sign of life before a write |
| `kAnswerMs` | 3000 | how long that sign may take |
| `kLastCallMs` | 3000 | what a call on its way has when the client ends |
| `kLook` | 50 ms | how often a wait looks whether it should stop |
| `kMaxDepth` (fields.cpp) | 300 | deepest JSON that is read |
| size margin in `send` | +64 | bytes added to the call size when checking `fits` |
| storage keys | `home` (`{origin, url}`), `session`, `content`, `hybrid` | what is kept on the device |
| headers sent | `X-Ansekai-Key`, `X-Ansekai-SDK`, `Authorization` | on every request |
| headers read | `x-ansekai-protocol`, `-lane`, `-files`, `-browser`, `etag`, `retry-after` | server hints |

## Things that bite

- Callbacks run only in `poll()`. If the game never polls, no answer, event or room message arrives.
- `Result.status == 0` means no answer came. A server answer is never 0.
- Lock rules: roads are always closed OUTSIDE `lanes_mutex_` and `state_`. Callbacks and listeners are copied under the lock and called outside it. Keep this when you edit.
- `open_lane` returns null when another thread is already opening the same lane. Callers must accept null, or wait with `settle`.
- `jobs_`, `parked_`, `wishes_`, `vain_`, `openers_` and `idle_` are all under `jobs_mutex_`, never held together with `lanes_mutex_`.
- Waiting in line (`match`) takes a worker thread for a long time. With `threads = 1` other calls wait behind it.
- `cancel` of a running normal call does not stop the server; only its result becomes `aborted`.
- An https game never goes down to plain http: every address a server names goes through `address_of`. Use it for any new one.
- A saved home can be stale: the origin is asked at every start, and again when the home does not answer.
- `after` and `finish` of a parked call may run on an opener thread.
- A resumed download depends on the `.part` and `.part.etag` files; do not remove or rename them by hand while a download runs.
- `Session::End` clears the session before the server hears the logout; the token of the job is still sent.
- Rooms calls always need a signed-in player and never move to another road.
- Read JSON of a server with `read_json` and the helpers of `fields.hpp`, never with `json::value` or `operator[]` on a constant: a field of another type throws there, and a missing one is undefined.
- Never send a call again by hand after status 0. `kTwice` and the error say what may go again, a write that goes twice adds twice.
- Don't `close()` a road that calls may still wait on, `retire` it.

## How to change it

1. Add a new server method over HTTP: add one line to `kRoutes` in `client.cpp` (`{"module.name", {"POST", "/api/..."}}`). Nothing else is needed for `Client::call`. If the C API or a wrapper needs a function, add it in `capi.cpp` (another part).
2. Add a new thing the client keeps on the device: use `storage_.get(key)` / `storage_.set(key, value)` like `content` does, and read it in the constructor if it must survive a restart.
3. Add a new answer hint header: read it in `exchange` and in `over_road` (the road reply), add a field to `Result` in `client.hpp`, and act on it in `run` or `follow`.
4. Add a new connection kind (a new `Road`): implement `Road` (`road.hpp`), open it in `open_way`, give it a place in `ways_of`, and add the name to the accepted protocol lists in `exchange` and `send`.
5. Add a new kind of background work (like `content`): write a public method that calls `start(task, done)`; the task receives the worker's `http::Pool`, should call `locate(pool)` first, and returns a `Result`. Long loops must check `stopping_`.
