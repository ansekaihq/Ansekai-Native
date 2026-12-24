# native-tests — modül indeksi

## Bu modül nedir

Ansekai bir oyun backend'idir: oyunlar için oyuncu hesaplarını, verileri, dosyaları, odaları ve benzerlerini tutan bir sunucu. Native SDK (repo Ansekai-Native, klasör `SDKs/native`) düz bir C API'si (`ansekai/ansekai.h`) olan bir C++20 kütüphanesidir. Bir oyun motoru ya da bir C programı onu yükleyip Ansekai sunucusuyla konuşur.

Bu modül **kütüphanenin kendisi değil**. Kütüphanenin etrafındaki, onu derleyen ve çalıştığını kanıtlayan her şey:

- `CMakeLists.txt` ve `cmake/no_check.cmake`: SDK'yı ve tüm üçüncü parti kütüphaneleri derler.
- `examples/*.c`: yedi küçük C programı (smoke, rooms, live, links, files, sync, dns). C API'yi gösterirler ama asıl işleri, backend'in uçtan uca testleri tarafından gerçek bir sunucuya karşı çalıştırılmaktır.
- `tests/*`: sunucu istemeyen ya da kütüphanenin içine uzanan küçük test programları (`timeline.c`, `siv.cpp`, `storage.cpp`, `tls_group.cpp` ve sunucuları `server.cpp` içinde olan `wire.cpp`, `http.cpp`, `roads.cpp`, `client.cpp`, `calls.cpp`) ve `LD_PRELOAD` ile yüklenen hata enjeksiyon kütüphanesi `netfault.c`.

Kısaca kullanılan kelimeler:

- **Tsunagi**: sunucu tarafının kullandığı io_uring ağ motoru (bu SDK'nın parçası değil).
- **Kura**: sunucunun dosya depolamasının arkasındaki nesne deposu.
- **Kumi**: oda plugin'lerinin kullandığı görsel/Luau betik sistemi.
- **main**: ana kontrol sunucusu. **node**: ek bir oyun sunucusu. **home**: bir oyunun yaşadığı node.
- **room (oda)**: bir node üzerinde küçük, canlı bir oyun oturumu. **matching (eşleştirme)** oyuncuyu bir odaya koyar.
- **module (modül)**: bir oyunun backend'indeki bir özellik (data, realtime, storage, rooms). **link (bağlantı)**: modülün kullandığı bağlantı türü (HTTP, WebSocket, TCP, UDP, WebTransport).
- **Self packet**: UDP/TCP bağlantılarında kullanılan mühürlü paket (AES-GCM-SIV ile mühürlenir, bkz. `tests/siv.cpp`).
- **world**: sunucunun hareketleri kontrol edebilmesi için odanın tuttuğu sabit sahne (zemin, duvar). **sync**: hareket eden nesneleri oyuncular arasında kopyalar. **plugin** ve **loop** sunucu tarafı betikleri ve zamanlayıcılarıdır; bu modül onlara dokunmaz.

## Sistemde nerede durur

```
backend/tests/e2e/native.py (Python, gerçek sunucuyu başlatır)
        | çalıştırır
        v
build/ansekai_<name>   (examples/ ve tests/ programları)
        | bağlanır / içine derlenir
        v
libansekai (src/*.cpp, CMakeLists.txt ile derlenir)
        | konuşur
        v
Ansekai sunucusu (HTTP, WebSocket, TCP, UDP, WebTransport)
```

- Onu kim çağırır: CMake derlemesi (CI için `.github/workflows/build.yml`) ve `Ansekai/backend/tests/e2e/native.py` (`test_native_sdk`, `test_native_rooms`, `test_native_sync`, `test_native_links`, `test_native_faults`, `test_native_tls`, `test_native_files`, `test_native_timeline`, `test_native_siv`, `test_native_reconnect` fonksiyonları). CI kendisi sadece Ansekai sunucusu istemeyenleri çalıştırır: `ansekai_timeline`, `ansekai_storage` ve `ansekai_test_wire`, `_http`, `_roads`, `_client`.
- O ne çağırır: SDK'nın genel C API'si; içeri uzanan testlerde de iç kaynak dosyalarını doğrudan.

## Dosyalar

Tüm bağlantılar [part-1.md](part-1.md) dosyasına gider.

| Dosya | Ne tutar | Bağlantı |
|---|---|---|
| `CMakeLists.txt` | SDK derlemesi, sabitlenmiş bağımlılıklar, örnek ve test hedefleri | [part-1](part-1.md#cmakeliststxt--sdkyı-bağımlılıklarını-örnekleri-ve-testleri-derler) |
| `cmake/no_check.cmake` | nghttp3'teki çift `check` hedefini siler | [part-1](part-1.md#cmakeno_checkcmake--nghttp3-için-yama-betiği) |
| `examples/dns.c` | hiç çözülmeyen isim `timeout` ile bitmeli | [part-1](part-1.md#examplesdnsc--hiç-çözülmeyen-bir-isim-timeout-ile-bitmelidir) |
| `examples/files.c` | dosya yükleme, indirme, devam etme, iptal | [part-1](part-1.md#examplesfilesc--depolama-dosyaları-yükleme-indirme-devam-etme-iptal) |
| `examples/links.c` | TCP, UDP ya da WebTransport üzerinden data ve realtime | [part-1](part-1.md#exampleslinksc--tcp-udp-ya-da-webtransport-üzerinden-modüller) |
| `examples/live.c` | kopan sokete rağmen yaşayan abonelik | [part-1](part-1.md#exampleslivec--kopan-bir-bağlantıdan-sağ-çıkan-abonelik) |
| `examples/rooms.c` | odalar, eşleştirme, oda zamanı | [part-1](part-1.md#examplesroomsc--c-api-ile-odalar-ve-eşleştirme) |
| `examples/smoke.c` | tam oturum: giriş, data, realtime, içerik | [part-1](part-1.md#examplessmokec--c-api-ile-tam-bir-oturum) |
| `examples/sync.c` | senkronize nesneler ve hile önleme düzeltmesi | [part-1](part-1.md#examplessyncc--senkronize-nesneler-hile-önleme-düzeltmesi) |
| `tests/netfault.c` | hata enjeksiyonu (`getaddrinfo`, `connect`, `recv`) | [part-1](part-1.md#testsnetfaultc--ld_preload-ile-hata-enjeksiyonu) |
| `tests/siv.cpp` | bilinen vektörlere karşı AES-GCM-SIV | [part-1](part-1.md#testssivcpp--bilinen-vektörlere-karşı-aes-gcm-siv) |
| `tests/server.hpp`, `tests/server.cpp` | aşağıdaki beş testin küçük sunucusu | [part-1](part-1.md#testsserverhpp-ve-testsservercpp--içeri-uzanan-testlerin-sunucusu) |
| `tests/wire.cpp`, `tests/http.cpp`, `tests/roads.cpp`, `tests/client.cpp`, `tests/calls.cpp` | içeriden kütüphane: paketler ve JSON, HTTP, link ve WebSocket, bütün client, kopan bağlantılar | [part-1](part-1.md#testswirecpp-testshttpcpp-testsroadscpp-testsclientcpp-testscallscpp--içeriden-kütüphane) |
| `tests/storage.cpp` | oturum dosyasının izinleri | [part-1](part-1.md#testsstoragecpp--oturum-dosyasının-izinleri) |
| `tests/timeline.c` | C API'nin interpolasyon timeline'ı | [part-1](part-1.md#teststimelinec--c-apinin-timelineı) |
| `tests/tls_group.cpp` | TLS ya da QUIC bağlantısının hangi anahtar değişiminde anlaştığı | [part-1](part-1.md#teststls_groupcpp--bir-bağlantı-hangi-anahtar-değişiminde-anlaştı) |
| ayarlar ve sınırlar | sürümler, ortam değişkenleri, zaman aşımları | [part-1](part-1.md#ayarlar-sabitler-ve-sınırlar) |
| tuzaklar | ısıran şeyler | [part-1](part-1.md#isıran-şeyler) |
| tarifler | nasıl değiştirilir | [part-1](part-1.md#nasıl-değiştirilir) |

Tüm modülün mimarisi: [tests/ARCHITECTURE.tr.md](../../../tests/ARCHITECTURE.tr.md).

## Anahtar kavramlar

- **Polling.** SDK'nın oyun döngüsü yoktur. Program `ansekai_poll(client)` fonksiyonunu tekrar tekrar çağırır (bir kare gibi) ve callback'ler sadece onun içinde çalışır. Her örnekte bir bekleme yardımcısı vardır: poll et, 5 ms uyu, bayrağa bak, N ms sonra vazgeç.
- **Çıktı sözleşmesi.** Her program `ok` yazıp 0 döner, ya da `FAILED <step>` yazıp 1 döner. Yanlış komut satırı 2 döner. Python testi bunu okur.
- **Örnekler aslında testtir.** Hazırlanmış bir sunucu isterler (`native_duel` ve `native_pair` şablonları, x 4.5'te duvarı olan bir world, `Oyna` kelimeli `tr` içeriği, belirli protokole ayarlı modüller).
- **İçeri uzanan testler.** `tls_group`, `siv` ve `storage` kütüphane kaynaklarını doğrudan derler, çünkü iç sınıflar paylaşımlı kütüphanede gizlidir. Dört `ansekai_test_*` programı bütün kütüphanenin tek bir statik derlemesini, `ansekai_inside`'ı paylaşır.
- **Hata enjeksiyonu.** `libansekai_netfault.so` libc davranışını ortam değişkenleriyle değiştirir (`ANSEKAI_TEST_BLOCKED_PORTS`, `ANSEKAI_TEST_UDP_FROM`, `ANSEKAI_TEST_UDP_LOSS`, `.slow` host son eki).
- **Gizli semboller.** Paylaşımlı kütüphaneden sadece C API çıkar.

## Yeni gelen için okuma sırası

1. [part-1](part-1.md#bu-bölüm-ne-anlatıyor) içinde "Bu bölüm ne anlatıyor" ve "Baştan sona nasıl çalışır".
2. [tests/timeline.c](part-1.md#teststimelinec--c-apinin-timelineı): en basit test, sunucu yok.
3. [examples/smoke.c](part-1.md#examplessmokec--c-api-ile-tam-bir-oturum): bir örneğin tam deseni.
4. `CMakeLists.txt`: nasıl derlendiği.
5. Diğer örnekler: rooms, links, live, files, sync, dns.
6. `netfault.c`, sonra içeri uzanan testler (`siv`, `storage`, `tls_group`, `wire`, `http`, `roads`, `client`).
7. "Isıran şeyler" ve "Nasıl değiştirilir".
