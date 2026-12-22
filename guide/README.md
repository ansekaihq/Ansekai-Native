# Ansekai-Native guide

Turkish: [README.tr.md](README.tr.md).

This is the reading guide of Ansekai-Native: the public native client SDK (`Ansekai-Native`): a C++20 core with a plain C API, Mbed TLS, picotls, ngtcp2 and nghttp3 inside. Godot, Unity and others build on it. Its wire format is in `PROTOCOL.md`. Each module has a folder with an index page (`README.md`) and part files that explain every symbol in plain words, in English (`en/`) and in Turkish (`tr/`). The system-level view of each module is in its `ARCHITECTURE.md` file.

## Modules

### Modules

| Module | English | Türkçe | Architecture | What it is |
|---|---|---|---|---|
| `native-core` | [en](en/native-core/README.md) | [tr](tr/native-core/README.md) | [EN](../src/ARCHITECTURE.md) / [TR](../src/ARCHITECTURE.tr.md) | The C++20 core with its C API, TLS, QUIC and every module of the SDK. |
| `native-tests` | [en](en/native-tests/README.md) | [tr](tr/native-tests/README.md) | [EN](../tests/ARCHITECTURE.md) / [TR](../tests/ARCHITECTURE.tr.md) | The tests of the library and the example programs. |

## Reading order

1. `native-core`: start here.
2. `native-tests`.
Then read the root README and `CONTRIBUTING.md` before the first change.

## Contributing

To change something, read [CONTRIBUTING.md](../CONTRIBUTING.md) first; it also says how to keep this guide up to date.
