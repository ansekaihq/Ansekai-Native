# native-tests MİMARİSİ

Modül: native SDK'nın build dosyası, örnekleri ve testleri (repo Ansekai-Native, `SDKs/native`). Her dosyanın ayrıntılı girdisi [guide/tr/native-tests/part-1.md](../guide/tr/native-tests/part-1.md) içinde, indeks [README.md](../guide/tr/native-tests/README.md). İngilizcesi: [ARCHITECTURE.md](ARCHITECTURE.md).

## Parçalar ve nasıl konuşurlar

```
CMakeLists.txt ---- FetchContent --> mbedtls, nlohmann_json, mlkem-native, ngtcp2, nghttp3, picotls
      |  (cmake/no_check.cmake nghttp3'ü yamalar)
      v
 ansekai_quic (statik)   ansekai_mlkem (statik)   roots.cpp (third_party/cacert.pem'den üretilir)
      \                       |                      /
       +--------- libansekai (src/*.cpp) ----------+
                        ^
   examples/*.c --------+  (sadece genel C API)
   tests/timeline.c ----+
   tests/netfault.c  (ayrı .so, LD_PRELOAD)
   tests/siv.cpp + src/siv.cpp         (kütüphane yok, iç kod)
   tests/storage.cpp + src/storage.cpp (kütüphane yok, iç kod)
   tests/tls_group.cpp + tls/pico/net/kem/fields/webtransport.cpp (iç kod)
   tests/{wire,http,roads,client,calls}.cpp --> ansekai_inside (statik: src/*.cpp + tests/server.cpp)
```

Sürücü: `Ansekai/backend/tests/e2e/native.py` gerçek bir sunucu başlatır ve derlenmiş programları çalıştırır. CI (`.github/workflows/build.yml`) birkaç platformda derler ve `ansekai_timeline`, `ansekai_storage` ile beş `ansekai_test_*` programını çalıştırır (Android ve iOS'ta hiçbirini, Windows'ta yalnızca ilkini).

## Ana veri akışları

Bir örneğin uçtan uca çalışması:

```
native.py --args(url, game key, email, password, ca, ...)--> ansekai_<name>
ansekai_<name>: ansekai_create -> ansekai_call(...) -> döngü { ansekai_poll; 5 ms uyu; bayrağa bak }
                       |                                   ^ callback'ler burada çalışır
                       v
                  Ansekai sunucusu
ansekai_<name> "ok" yazar (çıkış 0) | "FAILED <step>" (çıkış 1) | kullanım (çıkış 2)
native.py çıktıyı ve çıkış kodunu kontrol eder
```

Hata çalıştırması (Linux):

```
LD_PRELOAD=libansekai_netfault.so ansekai_dns http://server.slow:PORT key
  getaddrinfo("*.slow") -> 20 sn uyur -> EAI_AGAIN     (çağrı <= 4.0 sn içinde "timeout" ile bitmeli)
  connect(port ANSEKAI_TEST_BLOCKED_PORTS içinde)  -> ECONNREFUSED
  ANSEKAI_TEST_UDP_LOSS=0.25 ile UDP recv          -> datagram düşürür (rand_r, tohum 12345)
```

Build akışı: configure sabitlenmiş arşivleri indirir, nghttp3'ü yamalar, ngtcp2'nin picotls yapıştırıcısını Mbed TLS arka ucuna çevirir, `roots.cpp` üretir, sonra `ansekai`'yi (paylaşımlı ya da statik) ve `ANSEKAI_EXAMPLES` açıksa programları derler.

## Durum ve nerede yaşar

- Bellek: her program globaller (`client`, `last`, answer struct'ları) ve yardımcı tamponlar tutar; çıkıştan sonra hiçbir şey kalmaz.
- Dosyalar: `smoke.c` oturumu argüman olarak verilen storage dosyasında tutar (başta silinir); `files.c` verilen klasöre `level.bin`, `level.copy`, `resume.bin` ve `.part` / `.part.etag` yan dosyalarını yazar; `storage.cpp` `ansekai-storage-<pid>`, `client.cpp` `ansekai-client-<pid>` geçici klasörünü yapar; build `build/generated/` yazar (`roots.cpp`, `ngtcp2_crypto_mbedtls.c`).
- Veritabanı: bu modülde yok. Veriyi konuştuğu sunucu tutar.

## Thread'ler ve kilitler

- Test programları tek thread'den poll eder. `files.c` `threads = 1` koyar, böylece çağrılar tek sırada bekler ve iptal testleri kesin sonuç verir.
- `tls_group.cpp` `quic` modunda `wt::Transport` içindeki bir okuyucu thread'e güvenir; oturum bileti okunsun diye 300 ms uyur.
- Mbed TLS SDK'nın kendi mutex'leriyle kilitler (`src/mbedtls/config.h`); picotls logu thread güvenli olmadığı için `PTLS_HAVE_LOG=0`.
- `server.cpp` her bağlantıya kendi thread'ini verir, bir testin cevapları paylaştıklarını kilitler. Yıkıcısı soketleri kapatır ve thread'leri bekler.
- `netfault.c` `rand_r` ile sabit tohum kullanır; kilit yok.

## Nasıl başarısız olur, nasıl toparlanır

- Başarısız adım `FAILED <step>` yazar ve hemen 1 döner; bellek ve geçici dosyalar temizlenmez (test süreçleri zaten çıkar; `storage.cpp` geçici klasörünü bırakır).
- Beklemelerin sınırı var (aşağıya bak); zaman aşımı bir başarısızlıktır.
- `live.c` toparlanmayı test eder: soketleri Python testi keser ve program 60 sn içinde `"after"` değerini duymalıdır.
- Build hataları: yukarı akıştaki bir satır değişirse `no_check.cmake` (çift `check` hedefi) ya da picotls metin değişimi bozulur.

## Güvenlik sınırları

- Güvendikleri: işaret edildiği sunucu; `ca pem` verilmezse gömülü CA kökleri; `insecure_tls` sadece yerel test sunucusu için.
- Kontrol ettikleri: sertifika hataları (`smoke.c untrusted` `certificate_error` bekler); adresler, boyutlar, yeniden gönderilen paketler ve yanlış biçimli cevaplar (`wire.cpp`, `http.cpp`, `roads.cpp`, `client.cpp`); bir yazmanın bir kez gittiği ve client'ın zamanında bittiği, bir bağlantıyı yutan ağlarda da (`calls.cpp`); çağrısına gitmediği söylendikten sonra bir yoldan hiçbir şeyin çıkmadığı (`roads.cpp`); sahte Self packet'ler reddedilir (`siv.cpp`); oyuncunun token'ını tutan oturum dosyası sadece sahibine açıktır ve asla bir bağın üzerinden yazılmaz (`storage.cpp`); anahtar değişimi grubu (`tls_group.cpp`, örneğin `X25519MLKEM768`); sunucu tarafı hile önleme düzeltmesi (`sync.c`).
- Örnekler JSON'u `snprintf` ile kurar, `strstr` ile okur: sadece test için, oyunlar için örnek desen değil.

## Performans sınırları

| Öğe | Değer |
|---|---|
| dns.c | timeout 1500 ms, 4.0 sn altında geçer, 15 sn'de vazgeçer |
| smoke.c | timeout 8000 ms, yaklaşık 20 sn bekler |
| links.c | timeout 5000 ms, çağrı bekleme 15 sn, 6000 karakterlik değer (bir UDP paketinden büyük) |
| live.c | timeout 4000 ms, "after" bekleme 60 sn |
| rooms.c | timeout 8000 ms |
| files.c | timeout 10000 ms, bekleme 60 sn, 3145745 baytlık dosya |
| sync.c | timeout 8000 ms, saniyede 30 kare |
| netfault | `.slow` sorgusu 20 sn uyur |

## Nasıl test edilir

| Program | Çalıştıran |
|---|---|
| `examples/smoke.c` | `test_native_sdk` |
| `examples/rooms.c` | `test_native_rooms` |
| `examples/sync.c` | `test_native_sync` |
| `examples/links.c` | `test_native_links` |
| `examples/dns.c`, `tests/netfault.c` | `test_native_faults` |
| `tests/tls_group.cpp` | `test_native_tls` |
| `examples/files.c` | `test_native_files` |
| `tests/timeline.c` | `test_native_timeline`, CI |
| `tests/siv.cpp` | `test_native_siv` |
| `examples/live.c` | `test_native_reconnect` (belirsiz: eşleme fonksiyon adından varsayıldı) |
| `tests/storage.cpp` | CI (Windows dışı) |
| `tests/wire.cpp`, `tests/http.cpp`, `tests/roads.cpp`, `tests/client.cpp`, `tests/calls.cpp` | CI (Windows dışı) |

## Nasıl eklenir / değiştirilir

1. Yeni sunucu örneği: `examples/<name>.c` oluştur, `<name>` adını `foreach(example smoke rooms live links files sync)` listesine ekle, `heard` / bekleme yardımcısı / `failed` / `ok` desenini izle, `native.py` içine `test_native_<name>` ekle.
2. Yeni iç test: `tests/<name>.cpp` yaz, gereken `src/*.cpp` ile `add_executable` ekle, `src` include'unu ver, sadece gerekeni bağla; hepsi `if(ANSEKAI_EXAMPLES)` içinde. Kütüphanenin çoğunu ya da bir sunucu isteyen bir test `foreach(test wire http roads client calls)` listesine girer: `ansekai_inside`'a bağlanır ve `tests/server.hpp`'yi kullanabilir.
3. Yeni ağ hatası: `tests/netfault.c` içine `dlsym(RTLD_NEXT, ...)` ile bir override ekle, yeni bir `ANSEKAI_TEST_*` değişkeni oku, `test_native_faults` içinde ayarla.
4. Yeni kütüphane kaynağı: `src/<name>.cpp` dosyasını `sources` listesine ekle; kaynakları doğrudan derleyen test hedefleri gerekiyorsa oraya da ekle.
5. Yeni dışa açılan C fonksiyonu: ayrıca `src/exports.map` ve header'daki export makrosu (belirsiz: `exports.map` içeriği burada okunmadı).
6. Bağımlılık güncelleme: `FetchContent_Declare` içindeki URL ve `URL_HASH` değiştir, yeniden configure et, `test_native_tls` ve `test_native_links` testlerini tekrar çalıştır.
