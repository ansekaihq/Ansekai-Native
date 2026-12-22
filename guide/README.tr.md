# Ansekai-Native rehberi

İngilizce: [README.md](README.md).

Bu, Ansekai-Native için okuma rehberidir: herkese açık native istemci SDK'sı (`Ansekai-Native`): düz C API'li C++20 çekirdek, içinde Mbed TLS, picotls, ngtcp2 ve nghttp3. Godot, Unity ve diğerleri bunun üzerine kurulur. Tel biçimi `PROTOCOL.md` içinde. Her modülün bir klasörü, bir dizin sayfası (`README.md`) ve her sembolü sade sözlerle anlatan parça dosyaları vardır; İngilizce (`en/`) ve Türkçe (`tr/`). Her modülün sistem düzeyindeki görünümü kendi `ARCHITECTURE.tr.md` dosyasındadır.

## Modüller

### Modules

| Modül | İngilizce | Türkçe | Mimari | Ne olduğu |
|---|---|---|---|---|
| `native-core` | [en](en/native-core/README.md) | [tr](tr/native-core/README.md) | [EN](../src/ARCHITECTURE.md) / [TR](../src/ARCHITECTURE.tr.md) | C++20 çekirdek, C API'si, TLS, QUIC ve SDK'nın tüm modülleri. |
| `native-tests` | [en](en/native-tests/README.md) | [tr](tr/native-tests/README.md) | [EN](../tests/ARCHITECTURE.md) / [TR](../tests/ARCHITECTURE.tr.md) | Kütüphanenin testleri ve örnek programlar. |

## Okuma sırası

1. `native-core`: buradan başla.
2. `native-tests`.
Sonra ilk değişiklikten önce kök README ve `CONTRIBUTING.tr.md` oku.

## Katkı

Bir şeyi değiştirmeden önce [CONTRIBUTING.tr.md](../CONTRIBUTING.tr.md) oku; bu rehberin nasıl güncel tutulacağını da anlatır.
