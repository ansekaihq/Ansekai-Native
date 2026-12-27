# Changelog

## 1.5.0

- Added: `ansekai_forgot_password`, `ansekai_reset_password`, `ansekai_verify_email`, `ansekai_change_email` and `ansekai_confirm_email`. The codes come from the mail account a game connects in the panel. `ansekai_confirm_email` tells the session listener `ANSEKAI_UPGRADED` with the player as it is now. Needs a server of 1.21.
- Changed: `ansekai_me` keeps the player it gets on the device, so an email that was proven on another device shows in `ansekai_player` too.

## 1.4.2

- Fixed: a new connection carries no call before the server answered on it once. On a network that lets a UDP port, a TCP port, WebTransport or a WebSocket open and swallows what goes on it, no write is lost there anymore and none waits its whole time: the calls go over HTTP meanwhile and the next connection the module takes stands in. The same counts for a session of files, a file on a WebSocket of its own and the hello of a room, which has 4 seconds before the WebSocket takes its place. The first answer has 2 seconds, up to 5 where the way to the server is slow. The question costs one round trip and no limit, every server since 1.14 answers it before it counts anything.
- Fixed: a connection that didn't open or fell silent under a call rests for a minute, whichever it is. One the network blocks rests for every module and for rooms, one the server refused to a module rests for that module alone. It is tried before that only when nothing else can carry the call. One that falls silent again and again soon after it opened rests twice as long each time, up to a quarter of an hour.
- Changed: WebTransport that failed once is tried again after its minute too, it was off for the life of the client even when only the server was away for a moment.
- Fixed: calls to a module that refuses HTTP and has no way through the network end together and within `timeout_ms`. They wait for one connection beside the queue, so calls of other modules go on meanwhile, with `threads = 1` too.
- Fixed: a write that never left on the connection of such a module goes on the next one, it ended with `wrong_connection`.
- Fixed: realtime waits longer after every connection that ends, however it ended, and starts with a short wait again only after one that worked for 10 seconds. A proxy that opened and closed every connection was asked without a pause.
- Fixed: a call that was told `network_error` never leaves on the connection it was given to, also not while that one closes.
- Fixed: a download where the WebSocket of files is swallowed goes over HTTP after 2 seconds and the next ones at once, each waited its whole time.
- Realtime goes back to the TCP, UDP or WebTransport its module asks for once that may be tried again, it stayed on the WebSocket that stood in. It pings as often as that one needs from then on.

## 1.4.1

- Security: the home of a game is kept with the address it belongs to and is asked for again at every start, so a wrong one doesn't stay. While that address can't be reached the kept home is used, after 3 seconds at most. A home that an older version kept is asked for once more.
- Security: a game given over HTTPS goes only to HTTPS addresses for its rooms and for the pings of the regions too. A join that names another one fails with `invalid_url`. Addresses with a space, a line end, a user or a query in them are none.
- Security: a server that agreed on X25519MLKEM768 once is never taken without it again, the session file remembers it by host and port.
- Security: a certificate made only for clients isn't taken as the one of a server, and `insecure_tls` counts for `localhost`, the addresses in 127.x and `::1`, not for names that begin like them.
- Security: a TCP or UDP link takes every packet of the server once, one sent again is dropped.
- Security: the session file is always written as a new file with a name of its own, never through a link that waits beside it. The parts of a download aren't written through a link either.
- Answers and packets of the wrong shape, with sizes that can't be, times that are no number or JSON without an end, end their call with an error or are left out, they don't end the game anymore. A text of the game that isn't UTF-8 gives `invalid_json`.
- Sync: the shape, the speed, the step and the skin a room checks with come from its template in the panel on servers after Ansekai 1.18. The options of `ansekai_sync_spawn` only count on older ones.
- Matching without a region pings at most 32 regions and waits 3 seconds for each at most.
- Tests: `ansekai_test_wire`, `ansekai_test_http`, `ansekai_test_roads`, `ansekai_test_client` and `ansekai_test_calls` check the library from inside against a small server of their own, CI runs them.
- Changed: a call that left before its connection broke ends with the new error `connection_lost`, the server may have run it. It is sent again by itself only when it never left whole or changes nothing, so a write like `data.increment`, a plugin call or an upload runs once. `network_error` now always means that no server ran the call. A game that repeats its writes looks at what is there first after `connection_lost` and `timeout`.
- Changed: a call on a connection a module leaves, because the panel gave it another one, still gets its answer there.
- Changed: `ansekai_destroy` stops uploads, downloads and waits in line at once and gives a call on the network 3 seconds, or `timeout_ms` when that is less. It may be called inside a callback.
- Changed: no event of a room comes after `ansekai_room_leave`.
- Changed: the newest sign in or sign out counts. The answer of an older sign in that comes after it signs nobody in and ends with `aborted`.
- Fixed: `ansekai_room_input` and `ansekai_sync_move` never wait for the network. While it takes nothing the newest 32 inputs wait, the older ones are dropped, and a room whose network takes nothing for a whole `timeout_ms` is lost.
- Fixed: a connection that heard nothing while a call waited its whole time isn't used for the next calls. One that was quiet for 40 seconds, like while a device slept, is asked for a sign of life before a write goes on it.
- Fixed: a room over UDP whose server went away tells `ANSEKAI_ROOM_LOST`.
- Realtime: a second listener on a path hears what is there now, a change that got lost comes also when another path was listened to after it, a deleted path is told once, and the changes go on when the module moves to another connection.
- Matching: a wait in line goes on when the answer of its first call got lost, and ends when nobody is signed in anymore.
- Build: nlohmann/json is checked by its hash and the actions of the workflow are named by their commit.

## 1.4.0

- Objects of the world: a world may have objects the room moves, like a ball or a door, they come with `ANSEKAI_ROOM_SYNC_SPAWNED` and their `key`. `ANSEKAI_ROOM_SYNC_AUTHORITY` says who holds one: a player that touches a ball holds it, its client moves it with `ansekai_sync_move` until the room gives it back to the server, then draws it with `ansekai_sync_sample` again.

## 1.3.0

- Synced objects: `ansekai_sync_spawn`, `ansekai_sync_move` every frame, `ansekai_sync_despawn` and `ansekai_sync_sample` to draw the objects of others between their snapshots. The room events `ANSEKAI_ROOM_SYNC_SPAWNED`, `ANSEKAI_ROOM_SYNC_DESPAWNED` and `ANSEKAI_ROOM_SYNC_CORRECTED`: a move the room took back starts a new epoch, the next moves count from where the room put the object (PROTOCOL.md). Nothing waits on an event that UDP may lose: an object a snapshot names that the client was never told of comes with `sync.list`, and one a full snapshot doesn't have is despawned.

## 1.2.2

- Security: `insecure_tls` skips the check of a certificate only for localhost and 127.x, a home on another host is always checked; it trusted any server the game was sent to.
- Security: a game given over HTTPS never takes a home over plain HTTP, from an answer or from the session file.

## 1.2.1

- Security: a UDP link sends the probe of the server back when the network of the device changed, the server sends a new address little until it proves to be the client's (PROTOCOL.md).
- Security: the session file holds the token of the player and is written for its user alone (0600) on Linux, macOS and Android, it was readable by every user of the machine; a file of an older version is closed with the next write.
- CI: the workflows only read by default, a job that publishes asks for more itself, and no checkout leaves its token for the steps after it, so a script of a dependency can't take it.

## 1.2.0

- Content: `ansekai_content` gets the texts in a language and the remote config the panel published. The session file keeps the last version, a start with nothing new is one small request and a start without a connection gets the kept one.

## 1.1.0

- Google sign in: `ansekai_google` signs in with the ID token Google gave the game, `ansekai_upgrade_google` gives a guest the Google account and keeps its id.

Earlier versions are on the releases page of GitHub.
