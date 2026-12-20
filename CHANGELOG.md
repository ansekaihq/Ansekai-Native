# Changelog

## Unreleased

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
