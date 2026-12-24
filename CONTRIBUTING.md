# Contributing to Ansekai-Native

Turkish: [CONTRIBUTING.tr.md](CONTRIBUTING.tr.md). Thank you for helping.

This repo is the public native client SDK (`Ansekai-Native`): a C++20 core with a plain C API, Mbed TLS, picotls, ngtcp2 and nghttp3 inside. Godot, Unity and others build on it. Its wire format is in `PROTOCOL.md`.

Sign the CLA of Ansekai in your first pull request, see [CLA.md](https://github.com/ansekaihq/Ansekai/blob/main/CLA.md).

## Setup

CMake 3.24 or newer, Ninja and a C++20 compiler. The libraries (Mbed TLS, mlkem-native, ngtcp2, nghttp3, picotls, nlohmann/json) come by themselves. The end to end tests run from the main Ansekai repo, so a server checkout is useful.

## Build

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
```
`-DANSEKAI_SHARED=OFF` builds a static library, `-DANSEKAI_EXAMPLES=OFF` leaves the examples out. Other platforms are in the README.

## Test

```sh
cmake --build build
build/ansekai_timeline        # the test programs of tests/, CI runs them after the build
build/ansekai_storage
for name in wire http roads client calls; do build/ansekai_test_$name; done
```
The programs in `examples/` (`ansekai_smoke`, `ansekai_links`, `ansekai_rooms`, ...) are run against a real server by the end to end tests of the main Ansekai repo: `python3 backend/tests/e2e backend/build/ansekai` there picks up `build/ansekai_smoke` when it is built. CI (`.github/workflows/build.yml`) builds on Linux, Windows, macOS, Android and iOS.

## Code style

Plain C++20 behind a C API: only `ansekai_*` functions leave the library. Same names as the rest of Ansekai: `PascalCase` types, `snake_case` functions and variables, members with a trailing `_`, `PascalCase` enum class values. Headers include only what they need. Comments are plain English sentences that say why. Never leak a C++ type or an exception through the C API.

## How to add a feature

Code goes in `src/`, public declarations in `include/ansekai/`. A new call needs its C function, a note in `PROTOCOL.md` if the wire changes, and a test: a program in `tests/` or an example the backend e2e tests run. The Godot, Unity and Web SDKs follow the native API, open an issue there if it changes.

## Commit messages

`type: what was done`, past tense, lower case (`feat`, `fix`, `build`, `docs`, `test`...). A version raise is `build: raised the version to 1.4.0 for ...`, made only by the maintainer. Example: `fix: synced objects wait on no event that udp may lose`. Write the message in English. Commit your change in small steps, one idea in each commit.

## Pull request checklist

- [ ] It builds and the tests above pass (add a test for new behavior or a fix).
- [ ] The style rules above are followed, headers and files include only what they need.
- [ ] A line is added under `Unreleased` in the changelog.
- [ ] The guide page of the module you changed is updated (see below).
- [ ] No version number changed, no tag made.
- [ ] Security impact was thought through, see the [THREAT_MODEL.md](https://github.com/ansekaihq/Ansekai/blob/main/THREAT_MODEL.md) (in the Ansekai repo; when this repo sits in `SDKs/`, it is `../../THREAT_MODEL.md`).
- [ ] The commit messages follow the style above.

## Changelog

Every change adds one line under `## Unreleased` at the top of `CHANGELOG.md` (create that heading above the newest version if it is missing). Write it for a user: what changed and what they do about it, like `- Sync: a ball glued to the feet on the floor goes back to the server.` Start with the area (`Security:`, `Sync:`, `Docs:`...).

**Never bump a version or make a tag yourself.** Versions are raised by the maintainer, who merges the Unreleased lines into a new version section. Do not edit version numbers in `package.json`, `CMakeLists.txt` or similar files.

## The guide and how to update it

The reading guide of this repo is in `guide/`: an entry page ([guide/README.md](guide/README.md)), one folder per module under `guide/en/<module>/` with a Turkish twin under `guide/tr/<module>/`, and an `ARCHITECTURE.md` / `ARCHITECTURE.tr.md` next to the source of each module. When you change a module, change its guide page and its architecture file in the same pull request, in both languages if you can (say so in the pull request if you write only one). Keep the plain style: what it is, who uses it, where to look, what bites. Check that every relative link still points at a file.

## Security

The threat model is in [THREAT_MODEL.md](https://github.com/ansekaihq/Ansekai/blob/main/THREAT_MODEL.md) (in the Ansekai repo; when this repo sits in `SDKs/`, it is `../../THREAT_MODEL.md`). Report a security problem privately to the email in `SECURITY.md` of the Ansekai repo, not in a public issue.
