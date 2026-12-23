# native-core: modül dizini

Ansekai-Native deposunun (`SDKs/native`, ana depoda) `native-core` modülü. Her fonksiyonun, sınıfın ve sabitin ayrıntılı kaydı bu sayfanın yanındaki altı bölüm dosyasındadır. Mimari: [../../../src/ARCHITECTURE.tr.md](../../../src/ARCHITECTURE.tr.md). İngilizcesi: [../../en/native-core/README.md](../../en/native-core/README.md).

## Nedir, basitçe

Ansekai bir oyun arka ucudur: oyuna hesap, veritabanı, oda, dosya, önbellek ve sunucu betikleri veren bir sunucu (ya da sunucu ağı). Tsunagi, sunucunun altındaki io_uring ağ motorudur. Kura nesne deposudur. Kumi görsel/Luau betiklemedir. "main" merkez sunucudur, "node" bölgesel ek sunucudur, bir oyunun "home"u o oyunu ömür boyu tutan node'dur.

`native-core` bunun oyun tarafıdır: C API'si olan (`include/ansekai/ansekai.h`) bir C++20 kütüphanesi. Oyun bunu bağlar, bir `ansekai_client` yapar ve `ansekai_login` ya da `ansekai_match` gibi fonksiyonları çağırır. Sunucuyla HTTP, WebSocket, TCP veya UDP "Self" bağlantıları ve WebTransport (QUIC üstünde HTTP/3) ile konuşur. Kendi TLS'i, kendi WebSocket'i ve kendi ikili oda biçimi de vardır.

Ana kural: çağrılar asla bloklamaz. Her çağrı hemen bir istek numarası döndürür, ağ işini işçi iş parçacıkları yapar, cevaplar oyun `ansekai_poll` çağırana kadar kuyrukta bekler. Geri çağrılar yalnız orada, oyunun kendi iş parçacığında çalışır.

## Nerede durur

```
oyun / motor sarmalayıcı (Godot, Unity, C, C++)
        |  C API: ansekai_*            (onu kim çağırır)
        v
   native-core  (bu modül)
        |  HTTP, WebSocket, TCP/UDP Self, WebTransport, TLS
        v
 Ansekai sunucusu (main veya node)      (o kimi çağırır)
```

İşletim sistemi soketlerini ve şu kütüphaneleri çağırır: Mbed TLS, picotls, mlkem-native, ngtcp2, nghttp3, nlohmann_json. Örnekler ve testler (`native-tests` modülü, bkz. [../../../tests/ARCHITECTURE.tr.md](../../../tests/ARCHITECTURE.tr.md)) onu çağırır.

## Dosyalar

| Dosya | Ne içerir | Nerede |
|---|---|---|
| `PROTOCOL.md` | Yazılı tel protokolü (HTTP, WebSocket, Self paketleri, odalar, ikili biçim). | [part-1.md](part-1.md#protocolmd--yazılı-tel-protokolü) |
| `include/ansekai/ansekai.h` | Genel C API: seçenekler, sonuç, geri çağrılar, her `ansekai_*` fonksiyonu. | [part-1.md](part-1.md#includeansekaiansekaih--genel-c-api) |
| `src/capi.cpp` | Her C fonksiyonunu C++ `Client` üzerinde bir çağrıya çevirir. | [part-1.md](part-1.md#srccapicpp--c-client-üstüne-gerçeklenen-c-api) |
| `src/client.hpp` | Herkese açık tipler ve `Client`ın özel durumu. | [part-2.md](part-2.md#srcclienthpp--herkese-açık-tipler-ve-clientın-özel-durumu) |
| `src/client.cpp` | Rota tablosu, işçi iş parçacıkları, oturum, yollar, home, odalar, dosyalar. | [part-2.md](part-2.md#srcclientcpp--gerçekleme) |
| `src/fields.hpp` ve `src/fields.cpp` | Sunucunun gönderdiği JSON'un güvenli okunması. | [part-2.md](part-2.md#srcclientcpp--gerçekleme) |
| `src/net.hpp` | `Socket` ve `Datagram` sınıfları ve sonuç kodları. | [part-3.md](part-3.md#srcnethpp--soket-sınıfları) |
| `src/net.cpp` | Ad çözümleme ve tüm platformlar için TCP/UDP soketleri. | [part-3.md](part-3.md#srcnetcpp--soketler-ve-ad-çözümleme) |
| `src/http.hpp` | `Url`, `Source`, `Request`, `Response`, `Pool`. | [part-3.md](part-3.md#srchttphpp--http-türleri) |
| `src/http.cpp` | Keep-alive destekli HTTP/1.1 istemcisi. | [part-3.md](part-3.md#srchttpcpp--http11-istemcisi) |
| `src/kem.hpp` | ML-KEM arayüzü. | [part-3.md](part-3.md#srckemhpp--ml-kem-arayüzü) |
| `src/kem.cpp` | ML-KEM anahtar çifti, decapsulation, HKDF ile link anahtarı. | [part-3.md](part-3.md#srckemcpp--ml-kem-ve-hkdf) |
| `src/link.hpp` | Self link tipleri: `Session`, `Sealer`, `Link`. | [part-3.md](part-3.md#srclinkhpp--self-bağlantı-türleri) |
| `src/link.cpp` | Self paketlerini TCP veya UDP üstünden mühürle, gönder, oku. | [part-3.md](part-3.md#srclinkcpp--self-paketlerini-mühürleme-gönderme-ve-okuma) |
| `src/pico.hpp` | picotls yapıştırıcı arayüzü. | [part-3.md](part-3.md#srcpicohpp--picotls-yapıştırıcı-arayüzü) |
| `src/pico.cpp` | Sertifikalar, hibrit X25519MLKEM768 grubu, biletler. | [part-3.md](part-3.md#srcpicocpp--sertifikalar-hibrit-grup-biletler) |
| `src/mbedtls/config.h` | Ek Mbed TLS ayarları. | [part-3.md](part-3.md#srcmbedtlsconfigh--ek-mbed-tls-ayarları) |
| `src/mbedtls/threading_alt.h` | Mbed TLS için mutex türü. | [part-3.md](part-3.md#srcmbedtlsthreading_alth--mutex-türü) |
| `src/mlkem/all.c` | Tek dosyada üç ML-KEM seviyesi. | [part-3.md](part-3.md#srcmlkemallc--tek-dosyada-üç-ml-kem-seviyesi) |
| `src/mlkem/all.h` | Üç seviyenin API'si. | [part-3.md](part-3.md#srcmlkemallh--üç-seviyenin-apisi) |
| `src/mlkem/mlkem_config.h` | mlkem-native yapılandırması. | [part-3.md](part-3.md#srcmlkemmlkem_configh--mlkem-native-yapılandırması) |
| `src/realtime.hpp` | `Realtime` sınıfı ve `Change`. | [part-4.md](part-4.md#srcrealtimehpp--realtime-sınıfı-ve-türleri) |
| `src/realtime.cpp` | Realtime Database yollarını izleyen işçi iş parçacığı. | [part-4.md](part-4.md#srcrealtimecpp--realtimeın-çalışan-iş-parçacığı) |
| `src/road.hpp` | `Road` arayüzü (açık kalan bağlantı). | [part-4.md](part-4.md#srcroadhpp--bir-yolun-arayüzü) |
| `src/rooms.hpp` | `Room`, `RoomEvent`, `RoomListener`. | [part-4.md](part-4.md#srcroomshpp--room-sınıfı-ve-roomevent) |
| `src/rooms.cpp` | Odanın içindeki oyuncu: mesajlar, saat, durum, eşzamanlanan nesneler. | [part-4.md](part-4.md#srcroomscpp--bir-odanın-içindeki-oyuncu) |
| `src/roots.hpp` | Yerleşik güvenilir kök sertifikalar. | [part-4.md](part-4.md#srcrootshpp--yerleşik-güvenilir-kökler) |
| `src/siv.hpp` ve `src/siv.cpp` | AES-GCM-SIV (RFC 8452). | [part-4.md](part-4.md#srcsivhpp-ve-srcsivcpp--aes-gcm-siv-rfc-8452) |
| `src/storage.hpp` ve `src/storage.cpp` | Cihazdaki küçük dosya (home, oturum, içerik). | [part-4.md](part-4.md#srcstoragehpp-ve-srcstoragecpp--cihazda-kalan-şeyler) |
| `src/timeline.hpp` ve `src/timeline.cpp` | Zaman içinde sayı anlık görüntüleri, harmanlama. | [part-4.md](part-4.md#srctimelinehpp-ve-srctimelinecpp--zaman-içinde-sayı-anlık-görüntüleri) |
| `src/tls.cpp` | TLS bağlantıları: picotls (1.3) ve Mbed TLS (1.2 yedeği). | [part-4.md](part-4.md#srctlscpp--tls-bağlantıları-bildirimler-tlshpp-içinde) |
| `src/tls.hpp` | TLS katmanının arayüzü: `Config`, `Session`, `start`. | [part-5.md](part-5.md#srctlshpp--tls-katmanının-arayüzü) |
| `src/websocket.hpp` | `ws::Socket` sınıfı. | [part-5.md](part-5.md#srcwebsockethpp--websocket-sınıfı) |
| `src/websocket.cpp` | Elle yazılmış RFC 6455 WebSocket istemcisi. | [part-5.md](part-5.md#srcwebsocketcpp--websocket-istemcisi) |
| `src/websocket_file.cpp` | Kısa ömürlü bir WebSocket üstünden dosyalar. | [part-5.md](part-5.md#srcwebsocket_filecpp--kendi-websocketinde-dosyalar) |
| `src/webtransport.hpp` | `wt::Transport` sınıfı. | [part-5.md](part-5.md#srcwebtransporthpp--webtransport-sınıfı) |
| `src/webtransport.cpp` | QUIC ve HTTP/3 WebTransport istemcisi. | [part-5.md](part-5.md#srcwebtransportcpp--quic-ve-http3-istemcisi) |
| `src/wire.hpp` | Paket baytları, `Broken`, `Writer`, `Reader`. | [part-6.md](part-6.md#srcwirehpp--bildirimler-paket-baytları-broken-writer-reader-is_vector) |
| `src/wire.cpp` | İkili oda biçiminin kodu (bölüm 5'te de özetlenir). | [part-6.md](part-6.md#srcwirecpp--yazıcının-ve-okuyucunun-kodu) |
Bölüm 5'te wire.cpp kaydının kısa bir kopyası da var; tamamı bölüm 6'dadır.

## Temel kavramlar

- **Client**: bir sunucudaki bir oyun. İşçi iş parçacıklarının, oturumun ve tüm yolların sahibidir.
- **Road (yol)** (`road.hpp`): açık kalan ve bir modülün çağrılarını taşıyan bağlantı: WebSocket (`ws::Socket`), WebTransport (`wt::Transport`) veya Self linki (`link::Link`).
- **Lane (şerit)**: client'ın bir modül anahtarı için tuttuğu kayıt: hangi protokol isteniyor, hangi yol açık.
- **Modül**: `auth`, `data`, `storage`, `rooms` gibi sunucu metodu grubu. Metot adı `module.method` biçimindedir.
- **Self paketi**: TCP veya UDP linkindeki paket; iki tarafın TLS üstünden (ML-KEM ve HKDF) ürettiği anahtarla mühürlenir.
- **Oturum (session)**: kayıtlı giriş (token ve oyuncu); `Storage` küçük bir dosyada tutar.
- **Home**: oyunu tutan sunucu. Her başlangıçta `GET /api/network/home` ile sorulur, cevap yokken kaydedilmiş olan onun yerini tutar.
- **Oda (room)**: sunucuda canlı bir maç; `Room` oyuncunun tarafıdır. **world / sync**: nesnelerin fizik eşzamanlaması (`sync.spawn`, `move`, anlık görüntüler).
- **Realtime**: Realtime Database dinleyicisi: bir yola abone olursun, değişiklikleri duyarsın.
- **Plugin**: sunucu tarafı Luau betiği. SDK yalnız onu çağırır.
- **Poll**: `ansekai_poll`, geri çağrıların çalıştığı tek yer.
- **Wire**: `wire::Writer` ve `wire::Reader`, ikili oda biçimi. Sunucu ve Web SDK ile aynı kalmak zorundadır.

## Yeni biri için okuma sırası

1. [Bölüm 1](part-1.md): protokol özeti ve genel C API. Buradan başla, oyunun gördüğü budur.
2. [Bölüm 2](part-2.md): `Client`, kalp.
3. [Bölüm 3](part-3.md): HTTP istemcisi, soketler, anahtar değişimi, Self linkleri.
4. [Bölüm 5](part-5.md): TLS arayüzü, WebSocket, WebTransport.
5. [Bölüm 4](part-4.md): Realtime, odalar, storage, timeline, TLS kodu, SIV.
6. [Bölüm 6](part-6.md): ikili oda biçimi.
7. Sonra iş parçacıkları, kilitler, hata durumları ve "nasıl değiştirilir" için [../../../src/ARCHITECTURE.tr.md](../../../src/ARCHITECTURE.tr.md).
