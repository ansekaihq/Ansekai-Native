# native-tests — bölüm 1: native SDK'nın build dosyası, örnekleri ve testleri

## Bu bölüm ne anlatıyor

Ansekai bir oyun backend'idir (oyuncu hesaplarını, verileri, dosyaları, odaları vb. tutan sunucu). "Native SDK" (repo Ansekai-Native, klasör `SDKs/native`), düz bir C API'ye (`ansekai/ansekai.h`) sahip C++20 kütüphanesidir. Bir oyun motoru ya da bir C programı bu kütüphaneyi yükler ve onunla bir Ansekai sunucusuyla konuşur. Tsunagi, sunucu tarafının kullandığı io_uring ağ motorudur; bu SDK'nın parçası değildir. Kura, sunucunun dosya depolamasının arkasındaki nesne deposudur (object store). Kumi, oda eklentilerinin (plugin) kullandığı görsel/Luau betik sistemidir. "Oda" (room), bir sunucu düğümünde (node) çalışan küçük bir canlı oyun oturumudur; "eşleştirme" (matching) bir oyuncuyu bir odaya koyar; "home", bir oyunun üzerinde yaşadığı sunucu düğümüdür; "main" ana kontrol sunucusudur; "node" ek oyun sunucularından biridir; "modül" (module), bir oyunun backend'indeki tek bir özelliktir (veri, gerçek zamanlı, depolama, odalar); "link", bir modülün kullandığı bağlantıdır (HTTP, WebSocket, TCP, UDP, WebTransport). "Self packet", UDP/TCP linklerinde kullanılan mühürlü (sealed) pakettir (aşağıda `siv.cpp`'ye bakın). "World", bir odanın tutabildiği statik sahnedir (zeminler, duvarlar); sunucu hareketleri bununla kontrol eder. "Sync" ise hareket eden nesneleri oyuncular arasında kopyalayan özelliktir.

Bu bölüm kütüphanenin kendisini değil, kütüphanenin çevresindeki dosyaları içerir:

- `CMakeLists.txt` ve `cmake/no_check.cmake`: SDK'nın ve tüm üçüncü taraf kütüphanelerinin nasıl derlendiği.
- `examples/*.c`: yedi küçük program (smoke, rooms, live, links, files, sync, dns). C API örnekleridir, ama asıl işleri backend'in uçtan uca (end-to-end) testleri (`Ansekai/backend/tests/e2e/native.py`) tarafından, çalışan gerçek bir sunucuya karşı sürülmektir. Her biri `ok` yazdırıp 0 döndürür, ya da `FAILED <step>` yazdırıp 1 döndürür (kullanım hatası 2 döndürür).
- `tests/*`: sunucu gerektirmeyen ya da kütüphanenin içine uzanan küçük test programları: `timeline.c`, `siv.cpp`, `storage.cpp`, `tls_group.cpp`, `wire.cpp`, `http.cpp`, `roads.cpp`, `client.cpp` ve `calls.cpp` (kendi küçük sunucuları `server.cpp` içinde) ve `netfault.c` (`LD_PRELOAD` ile yüklenen bir hata enjeksiyonu (fault-injection) kütüphanesi).

## Baştan sona nasıl çalışır

```
cmake configure
  -> FetchContent downloads mbedtls, nlohmann_json, mlkem-native, ngtcp2, nghttp3, picotls
  -> nghttp3 is patched by cmake/no_check.cmake (remove its "check" target)
  -> ngtcp2 picotls glue is rewritten to use the Mbed TLS backend of picotls
  -> ansekai_quic (static), ansekai_mlkem (static), roots.cpp (generated CA bundle)
  -> library "ansekai" (shared or static) from src/*.cpp
  -> if ANSEKAI_EXAMPLES: example and test executables

end-to-end run (backend/tests/e2e/native.py):
  start real Ansekai server
  python test -> runs build/ansekai_<name> with args (url, game key, email, ...)
  program -> ansekai_create -> calls -> ansekai_poll loop -> prints "ok" or "FAILED ..."
  python checks the output and exit code
```

Tüm örnek programlar aynı kalıbı kullanır. SDK'nın oyun için kendi olay döngüsü (event loop) yoktur: program `ansekai_poll(client)` fonksiyonunu tekrar tekrar çağırır (bir oyun karesi gibi) ve callback'ler (`heard`, `changed`, `room_heard`) `ansekai_poll` içinde çalışır. Bu yüzden her programda "poll et, 5 ms uyu, bir bayrağa bak, N ms sonra vazgeç" döngüsü yapan bir yardımcı fonksiyon bulunur. Uyku, `pause_ms` makrosu ya da fonksiyonu aracılığıyla POSIX'te `nanosleep`, Windows'ta `Sleep` ile yapılır.

## Dosyalar

### `CMakeLists.txt` — SDK'yı, bağımlılıklarını, örnekleri ve testleri derler

CMake 3.24+ dosyasıdır. Proje adı `ansekai_native`, sürüm 1.4.2, diller C ve C++. Yukarıdan aşağıya okunur, bu yüzden bu bölüm de sırayla ilerler.

#### Proje ve dil ayarları
`project(ansekai_native VERSION 1.4.2 ...)`. C++20 gereklidir, derleyici eklentileri (extensions) kapalıdır. `CMAKE_POSITION_INDEPENDENT_CODE ON`, çünkü statik parçalar çalışma zamanında bir motorun yüklediği paylaşımlı (shared) kütüphanenin içine girer. Sürüm koda `ANSEKAI_SDK_VERSION` olarak geçirilir.

#### `ANSEKAI_SHARED` ve `ANSEKAI_EXAMPLES` seçenekleri
- `ANSEKAI_SHARED` (varsayılan ON): `libansekai.so` / `.dylib` / `ansekai.dll` derler. Statik kütüphane için OFF yapılır (iOS ve konsollar statik ister; iOS için CI build'i `-DANSEKAI_SHARED=OFF -DANSEKAI_EXAMPLES=OFF` verir).
- `ANSEKAI_EXAMPLES` (varsayılan ON): aşağıda listelenen örnek ve test programlarını derler.

#### Mbed TLS ayarları
Önbellek (cache) değişkenlerini ayarlar: program yok, test yok, ölümcül uyarı (fatal warning) yok, yalnızca statik kütüphane ve `MBEDTLS_USER_CONFIG_FILE`, `src/mbedtls/config.h` dosyasını gösterir. Sebep: her platformda aynı TLS ve kripto kütüphanesi olsun, böylece bir oyun telefonda ve masaüstünde aynı davransın. `mbedtls-3.6.7` sürümünden SHA256 kontrolüyle indirilir.

#### FetchContent bildirimleri
Hepsi sabitlenmiştir (pinned) ve (nlohmann_json hariç) hash kontrolüyle doğrulanır:
- `mbedtls` 3.6.7: TLS ve kripto.
- `nlohmann_json` 3.12.0: JSON (dosyada hash yok).
- `mlkem_native` 2.0.0: ML-KEM, yalnızca TLS'e güvenmeyen anahtar değişimlerinin kullandığı, kuantum sonrası (post-quantum) bir anahtar değişimi.
- `ngtcp2` 1.25.0: QUIC (WebTransport'un tabanı).
- `nghttp3` 1.18.0: HTTP/3. `CMakeLists.txt` dosyası üzerinde `cmake/no_check.cmake` çalıştıran bir `PATCH_COMMAND`'ı vardır.
- `picotls`: sürüm yayınlamaz, bu yüzden ana dalının (main branch) sabit bir commit'i kullanılır (`1ecbc754...`). `SOURCE_SUBDIR none` olduğundan yalnızca kaynakları kullanılır; kendi build'i, bizim kullanmadığımız OpenSSL ister.
Bunlardan önce: `ENABLE_LIB_ONLY`, `ENABLE_STATIC_LIB`, `ENABLE_OPENSSL OFF`, `BUILD_TESTING OFF`, paylaşımlı kütüphane kapalı; ngtcp2/nghttp3 için zorlanır.

#### ngtcp2 için picotls yapıştırıcısı (glue)
`ngtcp2`, picotls'un OpenSSL backend'ini adlandıran `crypto/picotls/picotls.c` dosyasıyla gelir. Dosya okunur, `#include <picotls/openssl.h>` yerine `<picotls/mbedtls.h>` ile `#define PTLS_OPENSSL_HAVE_CHACHA20_POLY1305 1` konur ve her `ptls_openssl_`, `ptls_mbedtls_` ile değiştirilir. Sonuç `build/generated/ngtcp2_crypto_mbedtls.c` dosyasına yazılır. Sebep: Mbed TLS backend'i aynı algoritmalara başka isimlerle sahiptir. Tuzak: bu, yukarı akış (upstream) dosyası üzerinde metin değiştirmedir; o dosyayı değiştiren yeni bir ngtcp2 sürümü bunu sessizce bozabilir.

#### `ansekai_quic` hedefi (statik)
Üretilen yapıştırıcıdan, ngtcp2 `crypto/shared.c` dosyasından ve picotls `picotls.c`, `hpke.c`, `pembase64.c`, `mbedtls.c` dosyalarından derlenir. Herkese açık (public) include dizinleri: ngtcp2 crypto include'ları, picotls include, nghttp3 include'ları (hem build hem kaynak dizini). Yorum, nghttp3 başlıklarının neden buradan geldiğini açıklar: nghttp3 başlıklarını yalnızca kurulu (installed) bir kopyaya verir ve kendi sistem nghttp3'üne sahip bir makine, farklı bir sürüm olabileceği için sistemdekini kullanmamalıdır. `HAVE_CONFIG_H` özeldir (private). `PTLS_HAVE_LOG=0` herkese açıktır, çünkü picotls günlüğü, iş parçacıklarının (thread) kilitsiz dokunduğu süreç genelinde bir durum tutar ve SDK onu hiç okumaz. `ngtcp2_static`, `nghttp3_static`, `mbedtls`, `mbedx509`, `mbedcrypto` kütüphanelerine herkese açık olarak bağlanır. C standardı 11 (yapıştırıcı `_Generic` kullanır, Visual Studio C11 ister) ve gizli görünürlük (hidden visibility).

#### `ansekai_quic` için Windows eklemeleri
Yalnızca `if(WIN32)` içinde: `picotlsvs/picotls/wintimeofday.c` (picotls eksik POSIX parçalarını orada tutar), onun include dizini ve `_WINDOWS WIN32_LEAN_AND_MEAN NOMINMAX` tanımlarını ekler (picotls başlıkları `windows.h` çeker).

#### `ngtcp2_static` ve `nghttp3_static` için gizli görünürlük
Bir `foreach`, sembolleri paylaşımlı kütüphaneden dışarı sızmasın diye `C_VISIBILITY_PRESET hidden` ayarlar.

#### `ansekai_mlkem` hedefi (statik)
`src/mlkem/all.c` dosyasından (üç ML-KEM seviyesinin hepsi tek bir statik parçada). Herkese açık include: `src/mlkem` ve mlkem-native `mlkem` dizini. Herkese açık tanım `MLK_CONFIG_FILE="mlkem_config.h"`. C99, gizli görünürlük.

#### Kendi `src/mbedtls` dizinimizin Mbed TLS include'u
`mbedcrypto`, `mbedx509`, `mbedtls` için `src/mbedtls` klasörü herkese açık include yoluna eklenir. Yorumdaki sebep: Mbed TLS iş parçacığı kilitlemeyi SDK'nın kendi mutex'leri üzerinden yapar, böylece aynı kod pthread olmayan platformlarda da çalışır.

#### Üretilen `roots.cpp`
`third_party/cacert.pem` (curl'ün yayınladığı Mozilla kökleri) HEX olarak okunur, bir regex ile `0x..,` baytlarına çevrilir ve `build/generated/roots.cpp` olarak yazılır. `ansekai::tls::kRoots` (baytlar ve sonda bir 0x00, böylece C string olur) ile `ansekai::tls::kRootsSize = sizeof(kRoots)` tanımlanır. Bu, bir sunucu sertifikasının karşı kontrol edildiği yerleşik CA kökleri kümesidir. Sınır durumu: `kRootsSize` sonlandırıcı sıfır baytını da içerir.

#### `sources` değişkeni
Kütüphane kaynaklarının listesi: `capi`, `client`, `fields`, `http`, `kem`, `link`, `net`, `pico`, `realtime`, `rooms`, `siv`, `storage`, `timeline`, `tls`, `webtransport`, `websocket`, `websocket_file`, `wire` (hepsi `src/*.cpp`) artı üretilen `roots.cpp`. Yeni bir kaynak dosyası eklemek için buraya eklenir.

#### `ansekai` hedefi
`ANSEKAI_SHARED` ise `add_library(ansekai SHARED ...)`; özel `ANSEKAI_BUILDING` ve herkese açık `ANSEKAI_SHARED` tanımlarıyla (başlık, dışa aktarma/içe aktarma (export/import) seçimi için bunları kullanır). Aksi halde STATIC. Her zaman özel tanım olarak `ANSEKAI_SDK_VERSION`. Herkese açık include `include/`; özel include'lar `src/` ve build `generated/` dizini.

#### Sembol görünürlüğü
C, C++ ve inline görünürlük gizlidir: kütüphaneden yalnızca C API çıkar. Apple paylaşımlı build'lerinde: `-exported_symbol _ansekai_*` bağlayıcı (linker) seçeneği. Diğer Windows dışı paylaşımlı build'lerde: `--version-script=src/exports.map` ve `--exclude-libs,ALL`. Sebep: kendi Mbed TLS'ini getiren bir motor (örneğin Godot) kendisininkini korur; bizimki onunla çakışmamalıdır. Windows, başlıktaki dışa aktarma makrosunu kullanır.

#### Bağlama ve uyarılar
Özel olarak `ansekai_quic mbedtls mbedx509 mbedcrypto ansekai_mlkem nlohmann_json::nlohmann_json Threads::Threads` kütüphanelerine bağlanır; Windows'ta ayrıca `ws2_32 bcrypt`. Uyarılar: MSVC'de `/W4 /utf-8`, aksi halde `-Wall -Wextra -Wpedantic`.

#### Örnek ve test çalıştırılabilirleri (`if(ANSEKAI_EXAMPLES)` içinde)
- `smoke rooms live links files sync` her biri için: `examples/<name>.c` dosyasından `ansekai_<name>` çalıştırılabilir dosyası, `ansekai` kütüphanesine (ve Windows dışında matematik için `m`) bağlanır.
- `tests/timeline.c` dosyasından `ansekai_timeline` (sunucu gerektirmez).
- Yalnızca Linux'ta: `examples/dns.c` dosyasından `ansekai_dns` ve `tests/netfault.c` dosyasından, `${CMAKE_DL_LIBS}` ile bağlanan (`dlsym` kullanır) `ansekai_netfault` paylaşımlı kütüphanesi.
- `tests/tls_group.cpp` dosyasından `ansekai_tls_group`; `src/tls.cpp`, `src/pico.cpp`, `src/net.cpp`, `src/kem.cpp`, `src/fields.cpp`, `src/webtransport.cpp` ve `roots.cpp` ile birlikte derlenir, çünkü kütüphanenin içine uzanır (iç sınıflar paylaşımlı kütüphanede gizlidir). Kütüphaneyle aynı bağımlılıklara bağlanır.
- `tests/siv.cpp` artı `src/siv.cpp` dosyalarından `ansekai_siv`, yalnızca `mbedcrypto`'ya bağlanır.
- `tests/storage.cpp` artı `src/storage.cpp` ve `src/fields.cpp` dosyalarından `ansekai_storage` (yalnızca Windows dışı), yalnızca nlohmann_json'a bağlanır.
- `ansekai_inside` (yalnızca Windows dışı), bütün `sources` listesi artı `tests/server.cpp`'den bir statik kütüphane, ve onun üstünde `ansekai_test_wire`, `ansekai_test_http`, `ansekai_test_roads` ve `ansekai_test_client`. Kütüphanenin çoğunu isterler, bu yüzden tek bir derlemesini paylaşırlar.

### `cmake/no_check.cmake` — nghttp3 için yama betiği

`FetchContent` tarafından `PATCH_COMMAND` olarak `-DFILE=<nghttp3 CMakeLists.txt>` ile çalıştırılan kısa bir betiktir. Dosyayı okur, tam metin `add_custom_target(check COMMAND ${CMAKE_CTEST_COMMAND})` ifadesini siler ve dosyayı geri yazar. Neden: hem ngtcp2 hem nghttp3 `check` adında bir hedef tanımlar ve tek bir build aynı isimde iki hedef tutamaz. Sınır durumu: nghttp3 o satırı değiştirirse, değiştirme hiçbir şey yapmaz ve configure, yinelenen hedef hatasıyla başarısız olur.

### `examples/dns.c` — hiç çözülmeyen bir isim `timeout` ile bitmelidir

Kullanım: `ansekai_dns <url> <game key>`. e2e testi tarafından `LD_PRELOAD=libansekai_netfault.so` ve `http://server.slow:PORT` gibi bir url ile çalıştırılır. Amaç: DNS sorgusunun çağrıyı zaman aşımından (timeout) daha uzun bloklamadığını kanıtlamak.

#### `typedef struct answer`
`done` ve 64 baytlık bir `error` metnini tutar.

#### `heard(user, result)`
Sonuç callback'i. `done = 1` yapar ve `result->error` değerini (ya da boş) `error` içine kopyalar. `ansekai_poll` içinden çağrılır.

#### `seconds()`
`clock_gettime(CLOCK_MONOTONIC)` ile saniye cinsinden monoton (monotonic) bir zaman döndürür. (Yalnızca POSIX; bu program yalnızca Linux'ta derlenir.)

#### `main(argc, argv)`
2 argüman ister, yoksa 2 döndürür. `ansekai_options_init` ile seçenekleri oluşturur, `url`, `game_key`, `timeout_ms = 1500` ayarlar ve istemciyi (client) yaratır. Tek bir çağrı başlatır: `data.get {"key":"x"}`. En fazla 15 saniye boyunca her 5 ms'de bir poll eder. Yalnızca çağrı bittiyse, hata tam olarak `timeout` ise ve 4.0 saniye veya daha kısa sürdüyse geçer (yorum: çağrı home'una ulaşamazsa onu bir kez daha dener, yani en fazla iki sorgu). Aksi halde `FAILED the lookup held the call: ...` yazdırır ve 1 döndürür. Başarıda istemciyi yok eder ve `ok` yazdırır. Not: FAILED yolunda istemci yok edilmez (süreç zaten çıkar).

### `examples/files.c` — depolama dosyaları: yükleme, indirme, devam etme, iptal

Kullanım: `ansekai_files <url> <game key> <email> <password> <ca pem file or -> <folder> [protocol]`. Kötü bir çağrıda yazdırılan kullanım satırı isteğe bağlı protocol'ü unutur, ama kod `argv[7]`'yi okur. Bir protocol ile (`websocket` ya da `webtransport`) oyunun depolama modülü onu ister ve her dosya o yoldan gider; varsayılan `http`'dir. `<folder>` mevcut olmalıdır ve programın yazdığı dosyaları tutar.

#### `typedef struct answer`
`done`, `status`, 64 baytlık bir `error` ve `size` ile birlikte heap üzerinde bir `body`. Dosyaların gövdeleri ikilidir (sıfır bayt içerebilir), bu yüzden gövde malloc ile ayrılır ve boyutu saklanır.

#### `client` (statik global)
Tüm yardımcıların kullandığı tek istemci.

#### `heard(user, result)`
Callback. done/status/error değerlerini saklar, eski bir gövde varsa serbest bırakır, sonra `result->body_size` bayt'ı yeni bir tampona (buffer) kopyalar ve sona bir sonlandırıcı sıfır koyar.

#### `wait_for(request, out, seen_done, seen_total)`
Başlatılmış bir çağrıyı en fazla 60 saniye bekler. `request` 0 ise (çağrı başlamadı) hemen 0 döndürür. Her döngüde (2 ms) `ansekai_transfer_progress` değerini okur, görülen en yüksek `done` değerini ve `total` değerini saklar, sonra poll eder. Yalnızca çağrı boş bir hatayla bittiyse true döndürür. Yani "false", başlamadı, zaman aşımı ya da hata anlamına gelebilir; bu durumda çağıranlar `out.error` değerine bakar.

#### `reset(out)`
Gövdeyi serbest bırakır ve tüm yapıyı sıfırlar.

#### `failed(step, detail)`
`FAILED step: detail` yazdırır ve 1 döndürür.

#### `read_file(path, size)`
Bir dosyanın tamamını ikili olarak malloc ile ayrılmış bir tampona (sonda sıfırla) okur ve `*size` değerini ayarlar. Açamazsa NULL döndürür. `ftell`/`fseek` için hata kontrolü yoktur.

#### `field_of(body, name, out, size)`
Küçük, saf (naive) bir JSON yardımcısı: gövdede `"name":"` ifadesini bulur ve bir sonraki tırnağa kadar kopyalar. Örnek: `{"file":{"id":"abc"}}` içinden, name `id` ile `abc` verir. Kaçış (escape) dizilerini işlemez ve kapanış tırnağının var olduğunu kontrol etmez (`strchr` sonucu doğrudan kullanılır) — bilinen sunucu cevapları için yeterlidir.

#### `id_of(body, id, size)`
`field_of(body, "id", ...)` çağırır.

#### `write_file(path, bytes, size)`
Baytları bir dosyaya yazar, başarıda 1 döndürür.

#### `main(argc, argv)`
6 argüman ve isteğe bağlı protocol ister. Adımlar sırayla (her hata `FAILED <step>` yazdırır):
1. İstemciyi `timeout_ms = 10000` ve `threads = 1` ile yarat. Tek iş parçacığı önemlidir: çağrılar tek bir sırada bekler, bu yüzden durdurulan bir çağrı kesinlikle hâlâ bekliyordur.
2. Oyuncu olmadan yükleme: `ansekai_upload(client,"x",1,NULL,...)` çağrısı `not_signed_in` ile bitmelidir.
3. `auth.register` ile kayıt ol.
4. `ansekai_protocol(client,"storage")` istenen protocol'e eşit olana kadar 100 ms aralıklarla en fazla 50 kez `storage.list` çağır. (Sunucu, istemciye modülün hangi linki istediğini söyler; dosyalar bundan sonra o yoldan gider.)
5. 3 MiB + 17 bayt sözde rastgele veri üret (basit bir doğrusal eşlik üreteci (linear congruential generator), seed 7), `<folder>/level.bin` dosyasına yaz ve `{"folder":"levels"}` parametreleriyle `ansekai_upload_file` ile yükle. Cevabın adının `level.bin`, klasörünün `levels`, boyutunun 3145745 olduğunu ve ilerlemenin bildirildiğini (`done != 0`, `total == big`) kontrol et. Id'yi (`level`) ve `etag`'i saklar.
6. `ansekai_download_file` ile `level.copy` dosyasına indir: baytlar eşit olmalı, `level.copy.part` dosyası kalmamalı; total bilinmeli.
7. Bellekteki baytları yükle (`"hello\0world"`, 11 bayt, ad `note.bin` ve `access` `players` ile), `ansekai_download` ile tamamını indir (offset 0, length 0) 11 bayt vermeli; `ansekai_download(id, 1, 3)` durum 206 (kısmi içerik, partial content) ile `ell` vermeli.
8. Değiştirme (replace): `{"id": id}` parametreleriyle `bye!` yükle; indirme 4 bayt `bye!` vermeli.
9. Sıradaki bir yüklemeyi durdur: büyük dosyanın `front` ve `stopped` yüklemelerini başlat, `ansekai_cancel_transfer(stopped)` çağır; `stopped`, `aborted` ile bitmeli ve `front` yine de tamamlanmalı.
10. Sıradaki bir çağrıyı durdur: başka bir yükleme başlat, sonra bir `data.set` çağrısı, `ansekai_cancel(call)`; çağrı `aborted` ile bitmeli ve o anahtarın sonraki `data.get` çağrısı `key_not_found` demeli (durdurulan bir çağrı hiç dışarı çıkmadı).
11. Devam etme (resume): verinin ilk megabaytını `resume.bin.part` olarak ve saklanan etag'i `resume.bin.part.etag` içine yaz, sonra id'nin `ansekai_download_file` çağrısını `resume.bin` dosyasına yap. Sonuç veriye eşit olmalı ve iki yan dosya da silinmiş olmalı.
12. Başka bir sürümün parçası: çöp bir `.part` ve eski bir etag dosyası yaz; indirme baştan başlamalı ve yine de doğru baytları vermeli.
13. Eksik bir dosya (tamamı sıfır uuid): hata `file_not_found`, yolda ne dosya ne de `.part` kalmamalı.
14. `storage.list` çıktısı `level.bin`, `note.bin`, `front.bin` göstermeli, `stopped.bin` göstermemeli; protocol hâlâ istenen olmalı.
Temizlik, tamponları serbest bırakır, istemciyi yok eder ve `ok` yazdırır. Sınır durumları: bir dosyanın var olduğunu kontrol etmek için `fopen(...)` ifadesini boolean gibi kullanır ve o handle'ı hiç kapatmaz (bir testte küçük bir sızıntı, zararsız). Erken dönüşler belleği serbest bırakmaz.

### `examples/links.c` — TCP, UDP ya da WebTransport üzerinden modüller

Kullanım: `ansekai_links <url> <game key> <email> <password> <ca pem file or -> <protocol>`. Oyunun veri ve gerçek zamanlı modülleri (test tarafından) `tcp`, `udp` ya da `webtransport` istemeye ayarlanır; odalar paylaşılan bir yol olarak kalır. Amaç: aynı çağrılar o link üzerinden de çalışmalı.

#### `typedef struct answer`
`done`, `status`, `error[64]`, `body[16384]`.

#### `client`, `last` globalleri
İstemci ve aboneliğin duyduğu en yeni değişiklik değeri (256 bayt).

#### `heard(user, result)`
Cevabı doldurur. Gövdeyi `snprintf` ile kopyaladığına dikkat: 16383 bayttan büyük bir gövde kesilir.

#### `changed(user, change)`
Abonelik callback'i: `change->value` değerini `last` içine kopyalar.

#### `call(method, params, out)`
`out` değerini temizler, `ansekai_call` başlatır, en fazla 15 sn poll eder (5 ms adımlarla). Bittiyse ve hata boşsa true döndürür. Bloklamayan API üzerine kurulu, bloklayan bir yardımcıdır.

#### `wait_change(value, ms)`
`last` metne eşit olana kadar, en fazla `ms` süreyle poll eder.

#### `failed(step, detail)`, `read_file(path)`
Diğer örneklerdeki gibi (`FAILED` yazdır; bir dosyanın tamamını oku, yoksa NULL).

#### `main(argc, argv)`
6 argüman ve protocol ister. `-` değilse CA dosyasını okur (CA = sertifika otoritesi (certificate authority); test sunucusu kendininkini kullanır). Adımlar:
1. İstemciyi yarat (timeout 5 sn), sonra `snprintf` ile oluşturulan bir JSON ile `auth.register` (tırnak içeren bir e-posta ya da parola bunu bozar; testler için sorun değil).
2. "İlk çağrı HTTP üzerinden gider, sunucu protocol'ü adlandırır ve sonrakiler onu alır": `ansekai_protocol(client,"data")` istenen protocol'e eşit olana kadar 100 ms aralıklarla en fazla 20 tur `data.set`; aksi halde `data moved` ile başarısız olur.
3. `count` üzerinde 5 kez `data.increment`, sonra `data.get` `"value":5` içermeli ve protocol hâlâ istenen olmalı.
4. 6000 `x` karakterlik bir değer (bir UDP paketinden büyük): `data.set` sonra `data.get` çalışmalı. Yorum, HTTP'nin bunu bu seferlik taşıdığını söyler, yani SDK çok büyük mesajlarda HTTP'ye geri düşer (fallback).
5. `rooms/1` üzerinde `realtime.set` değer 1; `ansekai_subscribe(client,"rooms",...)` anlık görüntüyü (snapshot) `1` olarak vermeli; sonra 2'ye bir set bir değişiklik olarak itilmeli (push); ve `ansekai_protocol(client,"realtime")` istenen olmalı.
Sonra istemciyi yok eder, CA metnini serbest bırakır ve `ok` yazdırır.

### `examples/live.c` — kopan bir bağlantıdan sağ çıkan abonelik

Kullanım: `ansekai_live <url> <game key> <email> <password> <path>`. e2e testi, bu program beklerken oyunun her soketini keser; program kendi kendine yeniden bağlanmalı ve yeni değeri duymalıdır.

#### `pause_ms`
Uyku makrosu ya da fonksiyonu (yukarıya bakın).

#### `last`, `signed_in`, `cut` globalleri
`last` en yeni değişiklik değeri; `signed_in` 0 bekliyor, 1 tamam, -1 hata; `cut`, gerçek zamanlı link `http` üzerinde görülürse 1 olur (yani koptuğu sırada geri düşmüştür).

#### `changed(user, change)`
Değeri `last` içine kopyalar.

#### `registered(user, result)`
`signed_in` değerini `result->error` üzerinden ayarlar.

#### `wait_for(client, value, ms)`
10 ms adımlarla poll eder. `last`, `value`'ya eşit olunca 1 döndürür. Bekleme sırasında `ansekai_protocol(client,"realtime")` `http` ise `cut = 1` yapar. Zaman aşımında 0 döndürür.

#### `main(argc, argv)`
5 argüman ister. İstemciyi yaratır (timeout 4 sn), kayıt olur, giriş için en fazla 10 sn bekler, yola abone olur ve 10 sn içinde `"before"` değerini (JSON tırnakları dahil) bekler. Sonra `cut = 0` yapar, `ready` yazdırır ve stdout'u flush eder (Python testi soketleri ne zaman keseceğini bilmek için bu satırı okur). `"after"` için en fazla 60 sn bekler. Son olarak, `cut` görüldüyse `the socket was cut and came back` ve `ok` yazdırır, aksi halde `FAILED the socket was never cut` yazdırır ve 1 döndürür. Tuzak: `cut` yalnızca bekleme sırasında bir poll `http` gözlemlerse ayarlanır; yeniden bağlanma bir poll adımından hızlıysa bu kontrol kaçırabilir (belirsiz: pratikte ne kadar sağlam olduğu).

### `examples/rooms.c` — C API ile odalar ve eşleştirme

Kullanım: `ansekai_rooms <url> <game key> <email> <password> [ca pem file or -] [protocol] [template]`. Oyun, test tarafından yapılmış şablonlara (template) ihtiyaç duyar: `native_duel` bir oyuncu için hemen bir oda açar, `native_pair` iki oyuncu bekler. `protocol`, odanın kullanması gereken linktir (varsayılan `websocket`); `template`, düello şablonunun adıdır (varsayılan `native_duel`).

#### `typedef struct answer`, `typedef struct room_log`
`answer`, `done/status/error/body[8192]` alanlarıdır. `room_log` her oda olayı türünü sayar (`joined`, `failed`, `closed`, `states`, `messages`) ve en yeni metinleri (`error`, `joined_data`, `message`, `closed_data`) tutar.

#### `heard`, `room_heard`
`heard` bir answer'ı doldurur. `room_heard` oda olayı callback'idir; `event->type` üzerinde switch yapar: `ANSEKAI_ROOM_JOINED`, `ANSEKAI_ROOM_MESSAGE`, `ANSEKAI_ROOM_STATE`, `ANSEKAI_ROOM_CLOSED`, `ANSEKAI_ROOM_FAILED`; diğerleri yok sayılır.

#### `wait_answer(out, ms)`, `wait_flag(flag, ms)`
Answer bitene ya da bir int bayrağı sıfırdan farklı olana kadar 5 ms adımlarla poll ederler.

#### `wait_state(room, text, ms)`
Odanın `ansekai_room_state` değeri metni içerene kadar poll eder. Başarısızlıkta `state was ...` yazdırır (son durum ya da `(none)`).

#### `assigned_to(user, room)`
`ansekai_on_assigned` için callback: oda id'sini `user` olarak verilen 256 baytlık bir tampona kopyalar.

#### `failed`, `read_file`
Öncekiler gibi.

#### `room_id_of(body, id, size)`
Bir JSON metninde ilk `"id":"` ifadesini bulur ve değeri kopyalar. Yoksa ya da sığmıyorsa 0 döndürür.

#### `main`
Adımlar:
1. Kayıt ol, oyuncu metnini al.
2. `ansekai_on_assigned` dinleyicisi, sonra `ansekai_match(client, duel_template, NULL, ...)` (eşleştirme bir oyuncu için hemen bir oda açar). Cevapta bir oda id'si olmalı ve atama (assigned) dinleyicisi 8 sn içinde aynı id ile çağrılmalı. Sonra dinleyiciyi kaldırır (`NULL, NULL`).
3. `ansekai_join(client, id, 1, room_heard, &duel)`: `1`, ikili (binary) formatı ister. `joined` için bekler; joined verisi `"players"` ve şablon adını içermeli; `ansekai_room_protocol` istenen protocol'e eşit olmalı.
4. Durum `"hp":100` ve `"$v":[1.0,2.0,3.0]` vektörüne ulaşmalı (ikili format vektör taşır; JSON bunları `$v` olarak gösterir).
5. `{"hit":10,"at":{"$v":[4,5,6]}}` için `ansekai_room_send` hatasız cevap vermeli ve durumdaki hp 90 olmalı; oda mesajı `"x":4` ve `"z":6` göstermeli (bir vektör sunucuda JSON'dan geçer ve x, y, z olarak geri gelir).
6. hit 5 ile `ansekai_room_input` (gönder ve unut, fire-and-forget): hp 85.
7. Zaman: `ansekai_room_ping` negatif olmayana kadar bekler, sonra `ping` değerinin 0 ile 1 arasında olduğunu, `ansekai_room_time` değerinin `time(NULL)` ile `drift` farkının 5 sn'nin altında olduğunu ve render zamanını kontrol eder: oda zamanı eksi `ansekai_room_render_time(room, 0)` 0.1 sn'dir (diğerleri varsayılan olarak 0.1 sn geriden çizilir) ve 0.25 ile fark 0.25 daha fazladır.
8. `{"done":true}` gönder: oda kapanır ve `closed_data` `"over":true` içerir. Kapanıştan sonra `ansekai_room_input` 0 döndürmeli. `ansekai_room_leave`.
9. JSON formatı: şablonla `rooms.create`, format 0 ile katıl. Durum hp 100. Protocol kontrolü: WebTransport yalnızca ikili formatı taşır, bu yüzden istenen `webtransport` ise bir JSON odası `websocket` alır. hit 30 gönder: hp 70. Ayrıl; sonra `ansekai_room_time` 0 olmalı (oda gitti).
10. İptal: `native_pair` için `ansekai_match` (iki oyuncu bekler); 1.5 sn sonra `ansekai_cancel` onu `aborted` hatasıyla bitirmeli.
11. Tamamı sıfır uuid'e katılmak bir `ANSEKAI_ROOM_FAILED` olayı üretmeli.
`ok` yazdırır. Not: kullanım satırı fazladan isteğe bağlı argümanları unutur.

### `examples/smoke.c` — C API ile tam bir oturum

Kullanım: `ansekai_smoke <url> <game key> <email> <password> <storage file> [ca pem file or -] [insecure 0 or 1] [untrusted]`. `untrusted` ile yalnızca güvenilmeyen sertifikalı bir sunucunun reddedildiğini kontrol eder.

#### `typedef struct answer`, `typedef struct sessions`, `session` globali
`answer` 4096 baytlık bir gövdeye sahiptir. `sessions` en yeni oturum değişikliğini tutar: `count`, `reason`, `player` (512 bayt), `error`.

#### `session_heard(user, change)`
`ansekai_on_session` callback'i: `count` değerini artırır, `reason`, `player`, `error` değerlerini saklar.

#### `session_is(reason, player, error)`
Son oturum değişikliğini kontrol eder: aynı reason, player metni `player` değerini içerir (ya da `player` NULL ise boştur) ve hata eşittir.

#### `typedef struct changes`, `changed`, `wait_change`
Abonelik değişikliklerinin sayısı, son yolu ve değeri. `wait_change`, değer metne eşit olana kadar poll eder.

#### `heard`, `wait_for(client, out)`
`wait_for`, answer bitene kadar en fazla 4000 tur (yaklaşık 20 sn) poll eder.

#### `failed(step, out)`
`FAILED step: status .. error '..' body ..` yazdırır ve 1 döndürür.

#### `read_file`
Dosyanın tamamı ya da NULL.

#### `open_client(argv, argc, ca)`
`storage_path = argv[5]` (oturumun tutulduğu dosya), `timeout_ms = 8000`, `ca_pem` ile bir istemci yaratır; argv[7] `1` ise `insecure_tls` ayarlar ve `session_heard` kurar.

#### `CALL(step, start)` makrosu
`out` değerini temizler, `start` çağrı ifadesini başlatır; 0 döndürürse (başlamadı) ya da hiç bitmezse `main` içinden `failed(step, &out)` döndürür. Makro tuzağı: çağıran fonksiyondan döner ve `out` ile `client` değişkenlerini adıyla kullanır.

#### `main`
Adımlar sırayla:
1. CA'yı oku, istemciyi aç, depolama dosyasını sil.
2. `untrusted` ise: `ansekai_me`, herhangi bir ağ çağrısı olmadan `{"player":null}` vermeli (oturum yok, yani çağrı gerekmez); `ansekai_login`, `certificate_error` ile başarısız olmalı; `ok` yazdır.
3. Başlangıçta kimse yok (`ansekai_player` 0 döndürür). `ansekai_me` `{"player":null}` verir.
4. `ansekai_register`: artık bir oyuncu tutuluyor ve oyun `ANSEKAI_SIGNED_IN` duydu.
5. `data.set`, `level`=3 için `data.get`; eksik bir anahtar durum 404 ile `key_not_found` verir; `nothing.here` metodu `unknown_method` verir; bozuk parametreler (`[1, 2`) hemen reddedilir (çağrı 0 döndürür).
6. Oturum korunur: aynı depolama dosyasıyla yok et ve yeniden aç; oyuncu hâlâ oradadır; `ansekai_me` çalışır.
7. `ansekai_logout`: oyuncu gitti, `ANSEKAI_SIGNED_OUT` duyuldu. Sonra `data.get`, `not_signed_in` verir. Tekrar giriş yap, veri hâlâ oradadır.
8. Aynı cihazın başka bir istemcisi çıkış yapar, böylece sunucu bu istemcinin hâlâ tuttuğu oturumu sonlandırmıştır; bir sonraki çağrısı `not_signed_in` döndürür ve oyun tam olarak bir oturum değişikliği daha duyar: `not_signed_in` hatasıyla `ANSEKAI_SESSION_ENDED`. Tekrar giriş `ANSEKAI_SIGNED_IN` verir.
9. 100 ms aralıklarla üç `data.get` çağrısı: veri modülü bir WebSocket ister, bu yüzden protocol `websocket` olmalıdır.
10. Gerçek zamanlı: `realtime.set` `rooms/1`=1, `rooms` için `ansekai_subscribe`: yol `rooms/1` ile snapshot `1`; `{"open":true}` değişikliği itilir; gerçek zamanlı protocol `websocket`. `ansekai_unsubscribe` sonrasında, 3'e bir değişiklik 1.5 sn içinde duyulmamalıdır.
11. Yanlış parola: durum 401 ve bir hata.
12. İçerik (yerelleştirme, localization): `ansekai_content(client,"tr-TR",...)` dil `tr` ve metin `Oyna` içermeli; ikinci çağrı yine aynı metinle durum 200 vermeli (yorum, bunun bir 304 ("not modified", değişmedi) sonrasında cihazdan geldiğini söyler).
Sonra yok eder, `ok`.

### `examples/sync.c` — senkronize nesneler, hile önleme düzeltmesi

Kullanım: `ansekai_sync <url> <game key> <room id> <email of one player> <email of another> <password> [ca pem file or -] [protocol]`. Odanın y 0'da bir zemini ve yakın yüzü x 4.5'te olan bir duvarı olan bir world'ü vardır. Alice kahramanını (hero) duvara ve duvarın içinden geçirmeye yürütür; Bob kahramanı snapshot'lardan çizer. (Sync = bir oyuncuya ait olan ve odanın diğerlerine kopyaladığı nesneler; oda her hareketi world'e karşı kontrol eder ve kötü olanları "düzeltir".)

#### `answer`, `room_log`, `alice`, `bob` globalleri
`room_log`, `joined`, `spawned`, `despawned`, `corrected` olaylarını sayar ve error, `spawned_data`, `corrected_data` değerlerini tutar.

#### `heard`, `room_heard`
`room_heard`, `ANSEKAI_ROOM_JOINED`, `ANSEKAI_ROOM_SYNC_SPAWNED`, `ANSEKAI_ROOM_SYNC_DESPAWNED`, `ANSEKAI_ROOM_SYNC_CORRECTED`, `ANSEKAI_ROOM_FAILED` olaylarını işler.

#### `poll_both(ms)`
`ms` süresince her 5 ms'de her iki istemciyi poll eder. İkisi de poll edilmelidir, çünkü callback'ler yalnızca poll içinde çalışır.

#### `wait_answer(out, ms)`, `wait_flag(flag, at_least, ms)`
Her iki istemci poll edilerek beklerler; `wait_flag`, bir sayacın bir sayıya ulaşmasını bekler.

#### `failed`, `read_file`, `problem` globali
Olağan yardımcılar; `problem`, son kayıt hatasını tutar.

#### `player(url, key, ca, email, password)`
Bir istemci yaratır ve kayıt olur, en fazla 10 sn poll eder. İstemciyi ya da NULL döndürür (sebebi `problem` içinde saklar).

#### `walk(room, hero, at, to_x, speed, log)`
Bir kahramanı gerçek zamanlı olarak saniyede 30 kare hızıyla (kare = 1/30 sn) hareket ettirir: her karede adımı hesaplar, `*at` değerini günceller, `ansekai_sync_move(alice, room, hero, position, turn, NULL)` gönderir ve 33 ms poll eder. Düzeltme sayacı artarsa, düzeltme metninden `strtof` ile `"position":[` değerini okur ve `*at` değerini oraya ayarlar, sonra döner (bir oyun nesneyi odanın söylediği yere koyar). `x + 12` işaretçi aritmetiğinin, metnin tam olarak `"position":[` ile başladığını varsaydığına dikkat.

#### `hold(room, hero, at, ms, log)`
Hareketsiz durur ama bir düzeltme gelene ya da süre bitene kadar her karede aynı pozisyonu göndermeye devam eder; düzeltme pozisyonunu uygular.

#### `drawn_x(room, hero)`
Bob'un kahramanı şu anda nerede çizeceği: `ansekai_room_render_time(bob, room, 0)` zamanında `ansekai_sync_sample`. x değerini ya da örnek (sample) yoksa NaN döndürür.

#### `main`
1. İki oyuncu kayıt olur, ikisi de odaya ikili formatla (`1`) katılır. Oda protocol'ü istenen olmalı.
2. Alice, `ansekai_sync_options_init` ve `ansekai_sync_spawn` ile bir `Hero` yaratır (kapsül (capsule) 1.8 m, `center[1]=0.9`, `max_speed=6`, veri `{"name":"Alice"}`). Cevap `"object":<id>` içerir. Bob, 8 sn içinde `"prefab":"Hero"` ve `Alice` içeren bir spawn duymalı; Alice kendi spawn'ını duymamalı.
3. 4.5 m/sn ile x=4.0'a yürü, 600 ms bekle (hold); Bob x=4.0'ı 0.05 içinde çizer ve Alice'in 0 düzeltmesi vardır.
4. 1 sn bekle, sonra 6 m/sn ile x=7'ye yürü (hıza izin var ama yol duvarı geçiyor): bir düzeltme gelmeli (henüz yoksa 5 sn'ye kadar hold: yolda kaybolan bir düzeltme, oyun göndermeye devam ederken yeniden gelir); `"epoch":1` içermeli. Bob kahramanı hiçbir zaman 4.5'in ötesinde görmez. Alice'in `at` değeri yaklaşık 4.0'a döner.
5. x=3'e yürü ve bekle: Bob 3.0 çizer ve tam olarak 1 düzeltme vardır (SDK yeni epoch'u aldı).
6. `ansekai_sync_despawn`: Bob bir despawn duyar. O nesnenin sonraki bir `ansekai_sync_move` çağrısı 0 döndürmelidir.
Her iki odadan ayrılır, her iki istemciyi yok eder ve `ok` yazdırır.

### `tests/netfault.c` — LD_PRELOAD ile hata enjeksiyonu

Bir test programı değil, Linux'ta `LD_PRELOAD` ile yüklenen bir paylaşımlı kütüphanedir (`libansekai_netfault.so`). Aynı isimli libc fonksiyonlarını geçersiz kılar (override), gerçeklerini `dlsym(RTLD_NEXT, ...)` ile bulur ve davranışı ortam değişkenlerinden değiştirir. `RTLD_NEXT` için `_GNU_SOURCE` gerekir.

#### `blocked(address)`
`ANSEKAI_TEST_BLOCKED_PORTS` değerini (virgüllü liste) okur. Bir IPv4 ya da IPv6 adresinin portunu alır. Port listedeyse 1 döndürür (port 0 hiçbir zaman eşleşmez). Eşleşme yalnızca listenin başında ya da bir virgülden hemen sonra olur, yani `4611`, `80,4611` içinde eşleşir ama `14611` içinde eşleşmez.

#### `getaddrinfo(node, service, hints, found)`
Geçersiz kılma. İsim `.slow` ile bitiyorsa (ve 5 karakterden uzunsa) ve sorgu sayısal değilse (`AI_NUMERICHOST` ayarlı değilse), 20 saniye uyur ve kötü bir ağdaki DNS sunucusu gibi `EAI_AGAIN` döndürür. Aksi halde gerçeğini çağırır. `dns.c` tarafından kullanılır (böylece SDK'nın sorgulardaki zaman aşımını test eder).

#### `connect(fd, address, size)`
Geçersiz kılma. Port engelliyse `ECONNREFUSED` ile -1 döndürür (portu engelleyen bir ağ gibi; TCP ve UDP port testleri için kullanılır). `ANSEKAI_TEST_UDP_FROM` ayarlıysa ve soket IPv4 UDP ise (`SO_TYPE` `SOCK_DGRAM`), önce soketi o yerel adrese `bind` eder (oturumu yapıldıktan sonra ağı değişen bir cihaz gibi). Sonra gerçek `connect` çağrılır. `bind` sonucu kontrol edilmez.

#### `recv(fd, buffer, size, flags)`
Geçersiz kılma. `ANSEKAI_TEST_UDP_LOSS` ayarlıysa ve soket UDP ise, datagram'ı okur ve `share` olasılığıyla (örneğin `0.25`) onu atar ve yeniden okur (döngü); bir datagram tutulduğunda ya da hata olduğunda döner. Sonuçlar tekrarlanabilsin diye sabit seed 12345 ile `rand_r` kullanır. TCP soketleri ve değişkensiz durumlar doğrudan gerçek çağrıya gider. Tuzak: bir datagram atıldığında, soket bloklayansa yeniden gerçek bir bloklayan `recv` içine girer; bloklamayan bir soket hatayı (örn. EAGAIN) doğal olarak döndürür. Yalnızca `recv` geçersiz kılınır, `recvfrom` ya da `recvmsg` değil (belirsiz: SDK'nın gerçekte hangisini kullandığı; testler onunla çalışıyor).

### `tests/siv.cpp` — bilinen vektörlere karşı AES-GCM-SIV

AES-GCM-SIV (RFC 8452), `src/siv.cpp` içindeki Self packet'ler (mühürlü paketler) için kullanılan mühürleme modudur. Bu program vektörleri standart girdiden okur, satır başına bir tane, hex olarak: `key nonce aad text sealed`. Bir tire `-` boş alan demektir. e2e testi `test_native_siv` bunları Python `cryptography` (`AESGCMSIV`) ile üretir; ilki RFC 8452 vektörüdür, sonra 16 ve 32 baytlık anahtarlarla 0-69, 255, 1000, 1400 uzunluklarında rastgele olanlar gelir. `N vectors` sonra `ok` yazdırır; en az bir vektör varsa ve hepsi geçtiyse çıkış 0.

#### `bytes(hex)` (anonim isim alanı (anonymous namespace))
Hex metnini bayt dizisine çevirir; `-` boş verir. Her çift üzerinde `std::stoi` kullanır; kötü hex için kontrol yoktur.

#### `hex(bytes)`
Baytları küçük harfli hex'e çevirir.

#### `main`
5 alanlı her satır için:
1. `ansekai::siv::seal(key, nonce, aad, text, sealed)` başarılı olmalı ve beklenene eşit olmalı (şifreli metin + 16 baytlık etiket (tag)).
2. Beklenen çıktı üzerinde `ansekai::siv::open(key, nonce, aad, body, tag, opened)` metni geri vermeli (son 16 bayt etikettir).
3. Çevrilmiş bir bit (gövdenin ilk baytı ya da gövde boşsa etiketin ilk baytı) `open` işlemini başarısız kılmalıdır (aksi halde "a forged packet opened").
5'ten az alanı olan satırlar atlanır. Hatada `FAILED ... of line N` yazdırır ve 1 döndürür.

### `tests/storage.cpp` — oturum dosyasının izinleri

Kütüphanenin içine uzanır (`storage.hpp`, sınıf `ansekai::Storage`). Oturum dosyası oyuncunun token'ını tutar, bu yüzden yalnızca sahibi okuyabilmelidir; eski bir sürümün dosyası herkese açık olsa bile. Yalnızca Windows dışında derlenir (Windows'un kullanıcı klasörü başkalarını zaten dışarıda tutar). `ok` ya da neyin başarısız olduğunu yazdırır.

#### `private_file(path)` (anonim isim alanı)
`stat` çalışıyorsa ve mode'da grup/diğer bitleri yoksa (`(mode & 077) == 0`) true döndürür.

#### `main`
1. `umask(022)`, böylece kod modları kendisi ayarlamasaydı normal bir dosya herkesçe okunabilir oluşturulurdu.
2. `ansekai-storage-<pid>` adlı geçici bir klasör ve `session.json` yolu oluşturur. Bir `Storage` yaratır, `set("session","a token")`; dosya özel (private) olmalı.
3. Grup ve diğer okuma bitlerini ekler (eski bir sürümün bırakabileceği gibi). Aynı yoldaki yeni bir `Storage`, `a token` değerini geri okumalı; sonra başka bir token `set` edilir; dosya yeniden özel olmalı (yazma onu kapatır).
4. `session.json.tmp` adının ve `session.json`'ın kendisinin altına başka bir dosyaya giden sembolik bağlar koyar ve bir token `set` eder: öbür dosya metnini korur, oturum dosyası yeniden gerçek ve özel bir dosyadır, yanında yarım yazılmış hiçbir şey kalmaz.
5. Klasörü siler, `ok` yazdırır. Hatada klasörü silmeden 1 döndürür (geride kalan geçici klasör).
`Storage`, yıkıcısı (destructor) çalışsın ve dosya kontrollerden önce yazılıp kapansın diye süslü parantez içinde kapsamlandırılır (scoped).

### `tests/timeline.c` — C API'nin timeline'ı

Sunucu gerektirmez. `ansekai_timeline_create`, `_push`, `_sample`, `_clear`, `_destroy` fonksiyonlarını test eder. Bir timeline snapshot'ları (zaman, sayı dizisi) tutar ve herhangi bir zamanda enterpole (interpolated) edilmiş bir değer verir (diğer oyuncuları biraz geçmişte çizmek için kullanılır).

#### `check(ok, what)`
ok değilse `FAILED what` yazdırır; `ok` döndürür.

#### `near(a, b)`
Fark 1e-9'un altındaysa true.

#### `main`
- `ansekai_timeline_create(3, 1.0)`: snapshot başına 3 sayı (x, z ve bir yaw), 1.0 saniyelik geçmiş tut. Boş bir timeline: `_sample` 0 döndürür.
- Snapshot'ları sırasız iter: zaman 101 `{10,4,-3}` sonra zaman 100 `{0,0,3}`. 100.25'te örnek x 2.5, z 1.0 verir (çeyrek yol, yani timeline zamana göre sıralar).
- Açı bayrağı: `_sample` fonksiyonunun üçüncü argümanı, hangi slotların açı olduğunu gösteren bir bit maskesidir (`1u << 2` = slot 2). 3'ten -3 radyana kadar pi'yi aşan kısa yoldan gitmeli, yaklaşık +-pi vermeli. Bayrak olmadan düz sayı doğrudan gider ve 0 verir.
- İlk snapshot'tan önce (zaman 50) ilk değerleri verir; sonuncudan sonra (zaman 500) son değerleri verir.
- Zaman 103'ü iter: en yeniden bir saniyeden daha eski snapshot'lar atılır, yani 100'de örnekleme 10 değerini verir (101 snapshot'ı, eskiler gitti); "en yeni ikisi her zaman kalır".
- Zamanı ya da bir sayısı sonlu olmayan bir anlık görüntü alınmaz ve NaN'da örnekleme, tek anlık görüntüyle bile, 0 döndürür; sonsuz bir zaman ilkini ya da sonuncusunu verir.
- `_clear`, örneklemeyi yeniden 0 döndürür yapar. `_destroy`. `ok` yazdırır.

### `tests/server.hpp` ve `tests/server.cpp` — içeri uzanan testlerin sunucusu

Bir program değil: 127.0.0.1 üzerinde, bir testin ne diyeceğini söylediği küçük bir sunucu; doğru ya da yanlış her şeyi söyler. Yalnızca test programlarındadır, asla kütüphanede değil.

- `make_certificate(for_server)`: o çalışma için Mbed TLS ile yapılan bir kök ve `localhost` için bir sertifika; genişletilmiş anahtar kullanımı `serverAuth` ya da `clientAuth`'tur. Depoda hiçbir anahtar durmaz.
- `Server(talk, certificate, old)`: boş bir portta dinler, her bağlantı `talk`'ı kendi iş parçacığında çalıştırır. Sertifika yoksa düz, varsa TLS'tir, `old` TLS 1.2'de durur. `port()`, `connections()`.
- `Connection`: `write(bytes)`, `read()`, `read(size)` ve `request()` (gövdesiyle birlikte bir başlık).
- `answers(reply)`: her isteğe, fonksiyonun o yol için verdiği `{status, body}` ile cevap veren bir `talk`.
- `upgrade(request)`, `server_frame(opcode, text)`, `client_frame(connection)`: bir WebSocket'in karşı tarafı.
- `check(ok, what)`: ok değilse `FAILED what` yazdırır.

### `tests/wire.cpp`, `tests/http.cpp`, `tests/roads.cpp`, `tests/client.cpp`, `tests/calls.cpp` — içeriden kütüphane

`ok` yazdırırlar ya da başarısız olan denetimi yazdırıp 1 döndürürler. Ansekai sunucusu gerekmez.

- `wire.cpp`: boyutları sonunu aşan ya da başa saran paketler, sonu olmayan listeler, çok derin JSON, başka türden alanlar, UTF-8 olmayan metinler ve hangi host'ların bu makine sayıldığı.
- `http.cpp`: sink ile ve sink'siz her boyutta parçalar, sonu olmayan başlıklar, neyin adres olup neyin olmadığı, içinde satır sonu olan bir başlık ve tek bir isteğin `timeout_ms`'i.
- `roads.cpp`: `Window`, yeniden gönderilen bir paketi yalnızca bir kez duyan bir TCP link'i, başka hiçbir şey olmazken gelen ping'i ve yükseltme cevabıyla birlikte gelen ping'i yanıtlayan bir WebSocket (düz ve TLS), ve iyi mesajların arasında yanlış biçimli mesajlar ya da istisna fırlatan geri çağrılar. Ayrıca TCP üzerindeki iki yol türü, yaşam belirtisi sorulunca cevap verirken ve vermezken, ve hiç gitmediği söylenen bir çağrıdan hiçbir şey göndermezken: çağrılar kuyrukta beklerken sunucu kendi tarafını bitirir, sonra gelen her şeyi okur.
- `client.cpp`: bütün bir `Client`'ın hangi sunucuya gittiği: ilk başlangıcın home'u, yeni bir home, verilen adres kapalıyken saklanan home, başka bir adresin home'u, bir 421, giden bir home (bunun için 10 saniye bekler), https bir sunucunun home, oda ve bölge için adlandırdığı düz HTTP; bir istemcinin sertifikası; hibrit ile bilinen sunucular; her türlü yanlış biçimli cevap.
- `calls.cpp`: bağlantı koptuğunda, sessizleştiğinde ya da yerini başkası aldığında bütün bir `Client`'ın ne yaptığı: bir yazma HTTP ve WebSocket üzerinden bir kez gider ve bir okuma sürer, bırakılan yoldaki çağrı cevabını alır, bütünüyle giden dosya bir kez gider, client'ını yok eden bir geri çağrı, oyunun durdurduğu bir yükleme, hiçbir şey okumayan bir sunucuya girdiler, bir yüklemenin ya da beklemenin ortasında biten client, bir çıkışın geçtiği giriş, ilk cevabı kaybolan sıra bekleyişi ve UDP'de kimsenin söylemediği bir değişiklik. Sonra bir bağlantıyı açtırıp üzerinde gideni yutan ağlar: UDP, yalnızca büyük datagramlar, bir yüklemenin ve bir indirmenin WebSocket'i, bir oda ve ondan sonraki, WebTransport ve onun sonraki denemesi, UDP'den başka bir şey almayan bir modül ve ona hiç yolu olmayan altı çağrı, engelli olmayan yavaş bir yol, bir yol açılırken bırakılan client, o sırada üç ve tek iş parçacığıyla süren çağrılar, cevabı bekletilmeyen bir dosya, her bağlantıyı bitiren bir sunucunun arkasındaki realtime, onun UDP'ye dönüşü ve oradaki ping'i, ve her seferinde ilk paketlerinden sonra ölen bir UDP. Ayrıca yalnızca bir modüle verilmeyen bir bağlantı, yeni bir yolun sorusu ve modülü HTTP almazken gitmeden bağlantısı biten bir yazma. `rest_ms` bir bağlantının dakikasını kısaltır. `ONLY=ad` birini çalıştırır.

### `tests/tls_group.cpp` — bir bağlantı hangi anahtar değişiminde anlaştı

Kütüphanenin içine uzanır (`net.hpp`, `tls.hpp`, `webtransport.hpp`). e2e testi `test_native_tls` bunu yalnızca bazı grupları ya da sürümleri kabul eden `openssl s_server` örneklerine karşı çalıştırır ve yazdırılan metni kontrol eder.

Kullanım: `ansekai_tls_group tls <host> <port> <ca pem file or -> [twice]` ya da `ansekai_tls_group quic <host> <port> <ca pem file or -> <path> [twice]`. `insecure` ca değeri `insecure_tls` anlamına gelir (sertifika kontrolünü atla; yalnızca bu makinedeki bir sunucu için). `-` yerleşik kökler demektir. Grubu yazdırır (örneğin `X25519MLKEM768`, `x25519`, `TLS 1.2`), `twice` verildiğinde ayrıca ` resumed` ya da ` full`; ya da `FAILED <why>` yazdırır ve 1 döndürür. 5'ten az argümanla kullanımı yazdırır ve 2 döndürür.

#### `main`
- Verilmişse CA dosyasını okur, `ansekai::tls::Config(ca, insecure, 5000)` oluşturur.
- `quic` modu: 1 ya da 2 tur döner (twice, ikinci oturumun ilkinin bileti (ticket) ile geri geldiği anlamına gelir). Her tur `ansekai::wt::Transport(config, 5000)` yaratır ve `open(host, port, path, error)` çağırır. Sonra üç iş parçacığı aynı anda sunucunun orada olup olmadığını sorar, yüz kez, ve hepsi duymak zorundadır, bu yüzden path modüllerinki olmalıdır. twice ise 300 ms uyur (oturum bileti el sıkışmadan (handshake) hemen sonra bir pakette gelir ve okuyucu iş parçacığı bu sırada onu alır). Son turda `transport.group()` ve (twice ise) `resumed()` -> `resumed` / `full` yazdırır. Sonra `close()`. 0 döndürür.
- `tls` modu: 1 ya da 2 tur döner. Her biri bir `net::Socket` ve `tls::Session` yaratır, `socket.connect(host, port, 5000, error)` ve `session.handshake(host, port, error)`. `Connection: close` ile `GET / HTTP/1.1` gönderir, `session.stop_waiting()` çağırır ve sonra `session.receive` fonksiyonunu `net::kClosed` döndürene kadar 10 ms uykularla en fazla 30 kez poll eder (biletler cevapla birlikte ya da hemen sonrasında gelir ve onunla okunur). Son turda `group()` ve, twice için, `resumed()` yazdırır.
Not: `argv[5]`, quic için path'tir ama tls için `twice`'tır; `quic` ile isteğe bağlı `twice` `argv[6]`'dır.

## Ayarlar, sabitler ve sınırlar

| Ad | Değer | Anlamı |
|---|---|---|
| project version | 1.4.2 | SDK sürümü, `ANSEKAI_SDK_VERSION` olarak geçirilir |
| `CMAKE_CXX_STANDARD` | 20 | gerekli, eklenti yok |
| `ANSEKAI_SHARED` | ON | paylaşımlı kütüphane; statik için OFF (iOS, konsollar) |
| `ANSEKAI_EXAMPLES` | ON | örnekleri ve testleri derle |
| Mbed TLS | 3.6.7 | TLS/kripto, kullanıcı config'i `src/mbedtls/config.h` |
| nlohmann_json | 3.12.0 | JSON |
| mlkem-native | 2.0.0 | ML-KEM kuantum sonrası |
| ngtcp2 / nghttp3 | 1.25.0 / 1.18.0 | QUIC / HTTP/3 |
| picotls | commit 1ecbc754... | Mbed TLS üzerinde QUIC için TLS 1.3 |
| `PTLS_HAVE_LOG` | 0 | picotls günlüğü kapalı (iş parçacığı güvenli değil) |
| `MLK_CONFIG_FILE` | "mlkem_config.h" | mlkem-native config'i |
| `ANSEKAI_TEST_BLOCKED_PORTS` | env, virgüllü liste | `connect` çağrısının reddedildiği portlar |
| `ANSEKAI_TEST_UDP_FROM` | env, IPv4 | bir UDP soketinin connect öncesi bağlandığı yerel adres |
| `ANSEKAI_TEST_UDP_LOSS` | env, 0.25 gibi | atılan alınan UDP datagram oranı |
| `.slow` host soneki | - | `getaddrinfo` 20 sn uyur sonra `EAI_AGAIN` |
| netfault rand seed | 12345 | tekrarlanabilir kayıp |
| dns.c timeout | 1500 ms, 4.0 sn altındaysa geçer, 15 sn'de vazgeçer | |
| smoke.c timeout | 8000 ms | wait_for yaklaşık 20 sn'ye kadar |
| links.c timeout | 5000 ms | çağrı beklemesi 15 sn |
| live.c timeout | 4000 ms, "after" beklemesi 60 sn | |
| rooms.c timeout | 8000 ms | |
| files.c timeout | 10000 ms, bekleme 60 sn, `threads = 1` | |
| sync.c timeout | 8000 ms; 30 kare/sn; maks hız 6; duvar 4.5'te | |
| files.c büyük dosya | 3 MiB + 17 = 3145745 bayt | |
| çıkış kodları | 0 ok, 1 başarısız, 2 kullanım | tüm programlar için (siv sıfır vektörde 1 döndürür) |

## Isıran şeyler

- Callback'ler yalnızca `ansekai_poll` içinde çalışır. Her örnek beklerken poll etmeye devam etmelidir; poll etmeden uyuyan bir program hiçbir şey duymaz. `sync.c` içinde iki istemci vardır, bu yüzden ikisi de poll edilmelidir (`poll_both`).
- Örnekler backend'in testleridir, bağımsız demolar değil: şablonlar (`native_duel`, `native_pair`), x=4.5'te bir duvarı olan bir world, `Oyna` kelimesini içeren yayınlanmış bir `tr` içeriği ve belirli bir protocol'e ayarlanmış depolama/veri modülleri beklerler. e2e kurulumu olmadan başarısız olurlar.
- `ansekai_files` bilerek `threads = 1` kullanır, böylece iptal testleri deterministik olur. Artırmayın.
- Bazı kullanım satırları gerçek argüman listesinden kısadır (`rooms.c`, `files.c`); doğru olan koddur.
- Kütüphanenin içine uzanan test programları (`tls_group`, `siv`, `storage`) kütüphane kaynaklarını doğrudan derler. Dört `ansekai_test_*` programı bütün `sources` listesini alır. Bir kaynak dosyayı yeniden adlandırırsanız ya da `src/tls.cpp`, `src/net.cpp`, `src/webtransport.cpp`, `src/pico.cpp`, `src/kem.cpp`, `src/siv.cpp` veya `src/storage.cpp` dosyalarına bir bağımlılık eklerseniz, bu çalıştırılabilirlerin `CMakeLists.txt` içindeki dosya listelerini de güncelleyin, aksi halde bağlama (link) başarısız olur.
- `netfault` yalnızca Linux'ta `LD_PRELOAD` ile çalışır ve yalnızca `getaddrinfo`, `connect` ve `recv` fonksiyonlarını geçersiz kılar.
- nghttp3 `check` hedef yaması ve picotls yapıştırıcı yeniden yazımı, yukarı akış dosyaları üzerinde metin değiştirmedir; ngtcp2/nghttp3/picotls sürümünü değiştirmek bir configure testi gerektirir.
- Gizli semboller: yeni bir dışa aktarılan C fonksiyonu ayrıca `src/exports.map` (Linux) ve başlığın dışa aktarma makrosunda da olmalıdır, yoksa paylaşımlı bir build onu göstermez (belirsiz: `exports.map` dosyasının tam içeriği bu parçanın parçası değildi).
- Birçok örnek JSON'u `snprintf` ile oluşturur ve `strstr` ile ayrıştırır; bu testler için uygundur ama oyunlar için bir kalıp değildir (kaçış yok).
- Başarısızlıkta `storage.cpp` içindeki geçici dosya sızıntısı ve `files.c` içindeki kapatılmamış `fopen` handle'ları kısa bir test çalışmasında zararsızdır.

## Nasıl değiştirilir

1. Bir sunucuyla konuşan yeni bir örnek/test programı ekleme: `examples/<name>.c` oluşturun, `<name>` değerini `CMakeLists.txt` içindeki `foreach(example smoke rooms live links files sync)` listesine ekleyin, kalıbı izleyin (`pause_ms`, `heard`, poll eden bir bekleme yardımcısı, `failed`, `ok` yazdır) ve `Ansekai/backend/tests/e2e/native.py` içine `build/ansekai_<name>` çalıştıran bir `test_native_<name>` fonksiyonu ekleyin.
2. Kütüphanenin iç yapısına ihtiyaç duyan bir test ekleme: `tests/<name>.cpp` yazın, `if(ANSEKAI_EXAMPLES)` içine gerekli `src/*.cpp` dosyalarıyla bir `add_executable` ve `target_include_directories(... "${CMAKE_CURRENT_SOURCE_DIR}/src")` ekleyin, yalnızca o kaynakların ihtiyaç duyduğuna bağlayın (`ansekai_siv`'in `mbedcrypto` ile yaptığı gibi).
3. Yeni bir ağ hatası ekleme: `tests/netfault.c` dosyasını düzenleyin, `static real` / `dlsym(RTLD_NEXT, ...)` kalıbıyla libc fonksiyonunun bir geçersiz kılmasını ekleyin, yeni bir `ANSEKAI_TEST_*` ortam değişkeni okuyun ve bunu `test_native_faults` içindeki `subprocess.run` çağrısının `env` değerinde ayarlayın.
4. Yeni bir kütüphane kaynak dosyası ekleme: `src/<name>.cpp` oluşturun, `CMakeLists.txt` içindeki `sources` listesine ekleyin ve bir test kaynakları doğrudan bağlıyorsa, oraya da ekleyin.
5. Üçüncü taraf bir kütüphaneyi güncelleme: `FetchContent_Declare` içindeki URL'yi ve `URL_HASH` değerini değiştirin, yeniden configure edin ve e2e native testlerini, özellikle `test_native_tls` ve `test_native_links` (webtransport) testlerini yeniden çalıştırın.
