# Changelog

## Unreleased

- CI: the workflows only read by default, a job that publishes asks for more itself, and no checkout leaves its token for the steps after it, so a script of a dependency can't take it.

## 1.2.0

- Content: `ansekai_content` gets the texts in a language and the remote config the panel published. The session file keeps the last version, a start with nothing new is one small request and a start without a connection gets the kept one.

## 1.1.0

- Google sign in: `ansekai_google` signs in with the ID token Google gave the game, `ansekai_upgrade_google` gives a guest the Google account and keeps its id.

Earlier versions are on the releases page of GitHub.
