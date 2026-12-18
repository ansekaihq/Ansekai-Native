# Changelog

## Unreleased

- Security: a UDP link sends the probe of the server back when the network of the device changed, the server sends a new address little until it proves to be the client's (PROTOCOL.md).
- Security: the session file holds the token of the player and is written for its user alone (0600) on Linux, macOS and Android, it was readable by every user of the machine; a file of an older version is closed with the next write.
- CI: the workflows only read by default, a job that publishes asks for more itself, and no checkout leaves its token for the steps after it, so a script of a dependency can't take it.

## 1.2.0

- Content: `ansekai_content` gets the texts in a language and the remote config the panel published. The session file keeps the last version, a start with nothing new is one small request and a start without a connection gets the kept one.

## 1.1.0

- Google sign in: `ansekai_google` signs in with the ID token Google gave the game, `ansekai_upgrade_google` gives a guest the Google account and keeps its id.

Earlier versions are on the releases page of GitHub.
