# native-core MİMARİSİ

Modül: C API'li C++20 istemci kütüphanesi (Ansekai-Native deposu, `SDKs/native`): `include/ansekai/ansekai.h`, `src/*`, `PROTOCOL.md`. Her sembolün ayrıntılı kaydı bölüm dosyalarındadır; dizin [README.md](../guide/tr/native-core/README.md). İngilizcesi: [ARCHITECTURE.md](ARCHITECTURE.md).

Sözlük: Ansekai = oyun arka ucu; Tsunagi = io_uring ağ motoru (sunucu tarafı, burada değil); Kura = nesne deposu; Kumi = görsel/Luau betikleme; main = merkez sunucu; node = bölgesel sunucu; home = oyunu tutan node; room = canlı maç; plugin = sunucu Luau betiği; link = Self paketleri taşıyan TCP/UDP bağlantısı; world / sync = nesnelerin fizik eşzamanlaması.

## Parçalar ve nasıl konuşurlar

```
oyun / motor sarmalayıcı
   | ansekai_* (ansekai.h)                         bölüm 1
   v
capi.cpp  --geri çağrıları sarar-->  Client (client.cpp)  bölüm 2
                                  |  jobs_ kuyruğu -> işçi iş parçacıkları
        +--------------+----------+-----------+--------------+
        v              v                      v              v
  http::Pool      Road (road.hpp)          Realtime        Room (rooms.cpp)
  (http.cpp)      ws::Socket | wt::Transport | link::Link   bir Road kullanır
        |              |                      |              |
        v              v                      v              v
   net::Socket    tls::Session           kem + Sealer     wire::Writer/Reader
                  (picotls 1.3 | Mbed TLS 1.2)   (siv, link.cpp)
   Storage (dosya)   Timeline (harmanlama)
```

- `Client`, oyunun sahip olduğu tek nesnedir. Her işçinin `http::Pool`unu, şeritleri (yolları), `Storage`ı, `Realtime`ı ve odaları taşır.
- Oyuna ulaşması gereken her şey `Client::later` ve `finished_` kuyruğundan geçer; yani `ansekai_poll` içinde çalışır.
- `Road`, `ws::Socket`, `wt::Transport` ve `link::Link`in ortak arayüzüdür.

## Ana veri akışları

Normal çağrı:

```
ansekai_login(cb) -> start -> Client::call -> jobs_ içinde Job -> istek numarası döner
işçi: run -> locate (GET /api/network/home, bir kez) -> send
   bu modül için yol açık mı? evet -> over_road (ws / wt / tcp / udp)
                              hayır -> over_http -> exchange -> Pool::send
   exchange: 421 = home değişti, 503 busy = tekrar (kBusyTries), >=400 = hata
   cevap yok: yalnızca hiç bütünüyle gitmediyse ya da kTwice içindeyse yeniden, yoksa connection_lost ya da timeout
   follow: ipucu başlıkları (x-ansekai-protocol, -lane, -browser, -files) -> şerit sonra açılır
   after: oturum değişimi (login, logout, expired) -> Storage + Realtime
          yalnızca oyuncu değişti (upgrade, confirm, me'den gelen daha yeni bir oyuncu) -> Storage
   finish -> finished_ kuyruğu, sonra modülün istediği yol için istek (own_wish ya da bir açıcı iş parçacığı)
oyun: ansekai_poll -> cb(user, result)
```

E-postayla gelen kod:

```
ansekai_forgot_password -> auth.forgot (oturumsuz)  <- {"ticket"}
   oyuncu kodu yazar -> ansekai_reset_password -> auth.reset ; bütün oturumlar biter, oyun ansekai_login çağırır
ansekai_verify_email / ansekai_change_email -> auth.verify / auth.email (oturumla)  <- {"ticket"} / {"ticket", "currentCode"}
   oyuncu kodu yazar -> ansekai_confirm_email -> auth.confirm, rolü Upgrade: oyuncu değişir, token kalır, Upgraded olayı
```

Dil `locale` olarak gider. Biletleri ve kodları sunucu üretir ve kontrol eder, SDK taşır ve ikisini de kaydetmez.

Self linki açmak:

```
kem::generate -> açık anahtarla HTTPS çağrısı (/api/link/session veya /api/rooms/link)
 -> cevap: ciphertext + key -> kem::decapsulate -> kem::derive (HKDF) -> 32 bayt anahtar
 -> link::session_of -> Link(udp, session) -> open -> listen -> call / request
```

Odaya girmek: `rooms.join` (bilet) -> soketi aç (link, WebTransport veya WebSocket; 4 sn'de kimsenin duyulmadığı yerde WebSocket yeni bir biletle yerini alır, dinlenen onun arkasına geçer) -> `Room::attach` -> `hello` -> olaylar ve durum `emit`e -> `client_.later` -> oyunun poll'u.

Realtime: `subscribe` bir iş parçacığı başlatır; `connect`, her yol için `watch`, 20 sn'de bir ping (UDP'de 5 sn), push'lar `Realtime::push` ile gelir, `deliver` revision ile tekrarları eler.

## Durum ve nerede durur

- Bellek: `Client` alanları (jobs_, finished_, şeritler, oturum, home, `failed_`), `Realtime` (her birinin duyduklarıyla dinleyiciler, yol başına `known_`), `Room` (replies_, durum, nesne başına `Timeline`, saat farkı), bağlantı havuzları. Client'lar arasında paylaşılan bir şey yok.
- Dosyalar: `Storage`, `home` (ait olduğu adresle), `session`, `content` ve `hybrid` (X25519MLKEM768 üzerinde anlaşmış sunucular) anahtarlı tek küçük JSON dosyası tutar. Her `set`te baştan yazılır: rastgele adlı ve 0600 modlu (Windows dışı) yeni bir dosya eskisinin yerini alır. İndirmeler devam için `path.part` ve `path.part.etag` bırakır.
- Veritabanı: yok. Tüm veri sunucudadır. TLS biletleri `tls::Config` içinde bellekte durur.

## İş parçacıkları ve kilitler

- Oyun iş parçacığı: C API'yi ve `ansekai_poll`u çağırır. Tüm geri çağrılar burada çalışır.
- İşçi iş parçacıkları: `Options.threads` (varsayılan 3, 1..16 arası), her birinin kendi `http::Pool`u var (bir `Pool` tek iş parçacığı içindir). Bir maç bekleyişi bir işçiyi tutar.
- `Realtime` iş parçacığı (`loop`), her `ws::Socket`, `wt::Transport` ve `link::Link` için bir okuyucu iş parçacığı.
- Kilitler: `Client` içinde `lanes_mutex_` ve `state_`; `Realtime` kilidi; `ws::Socket` içinde `io_` (TLS iki iş parçacığından aynı anda okuyup yazamaz); `wt::Transport` içinde `state.mutex`; `Storage` içinde bir mutex; Mbed TLS kendi mutex'lerini kullanır (`mbedtls/threading_alt.h`).
- Oyun iş parçacığı ağı asla beklemez: soketler bloklamaz, şimdi almadıkları bir `net::Outbox`'ta kalır ve okuyucu iş parçacığı göndermeyi sürdürür; biriken girdiler atılır, önce en eskisi.
- Her bekleme bir `net::Stop` ile biter: dosyalar, açılan yollar ve realtime iş parçacığı client ile hemen durur, HTTP üzerindeki bir çağrının 3 saniyesi vardır.
- Yerini başkasının aldığı bir yol emekliye ayrılır: üzerindeki çağrılar cevaplarını alır ve sonuncusu onu kapatır.
- Kurallar: yolları `lanes_mutex_` ve `state_` DIŞINDA kapat; geri çağrıları ve dinleyicileri kilit altında kopyala, dışında çağır; ağı beklerken Realtime kilidini veya `io_`yu tutma; okuyucu geri çağrısından `close` değil `shutdown` çağır.

## Nasıl bozulur, nasıl toparlanır

- Kötü URL, anahtar veya TLS kurulumu: `problem_` set edilir ve her çağrı 0 döner (geri çağrı gelmez).
- `Result.status == 0` cevap gelmedi demektir; `network_error`, `connection_lost`, `timeout`, `aborted`, `certificate_error` gibi hatalar kod olarak gelir.
- Cevapsız bir çağrı: `network_error` hiç bütünüyle gitmedi, hiçbir sunucu çalıştırmadı. `connection_lost` ve `timeout` çalışmış olabilir. Kendiliğinden yalnızca ilk tür ve hiçbir şey değiştirmeyen çağrılar (`client.cpp` içindeki `kTwice`) yeniden gider, son baytı gitmiş bir yükleme asla.
- 40 sn sessiz kalan bir yola, yazmadan önce yaşam belirtisi sorulur; o kadar sessiz kalan bir HTTP bağlantısına hiç yazma verilmez.
- Home: verilen adrese her başlangıçta (home biliniyorsa en çok 3 sn beklenir) ve home cevap vermeyince yeniden sorulur, 10 sn'de en çok bir kez. Cevap gelmedikçe bilinen home kalır. Şu anki home'un 421'i onu değiştirir. 503 `busy` rastgele beklemeyle 3 kez denenir.
- Yeni bir yol, sunucu üzerinde bir kez cevap vermeden çağrı taşımaz (`Client::answered`, `first_wait`: 2 sn, açılışı yavaş olduysa 5 sn'ye kadar). O zamana kadar çağrılar HTTP'den ya da yerine geçen yoldan gider.
- Açılmayan ya da bir çağrının altında sessiz kalan yol 60 sn dinlenir (`Options::rest_ms`), protokolüyle yazılır: ağ hiçbir şey geçirmediyse `failed_` içine (bütün modüller ve odalar için), sunucu onu bir modüle vermediyse ya da bir modülün çağrısında sessiz kaldıysa `Lane::failed` içine. Sırayı `ways_of` verir: önce istenen, sonra tarayıcı kipleri ya da WebSocket. Dinlenen en sona gider ve ancak başka hiçbiri açılmazsa denenir. WebTransport istisna değildir, bir dakikası dolunca yeniden denenir. Açıldıktan kısa süre sonra tekrar tekrar sessiz kalan bir yol her seferinde iki kat uzun dinlenir, en çok 15 dakika.
- Modülünün bu bağlantıda reddettiği bir çağrı, hepsi için tek bir yol açılana ya da `timeout_ms`i dolana kadar kuyruğun yanında bekler. İşçilerden biri diğer çağrılar için boş kalır, yoksa yolu bir açıcı iş parçacığı (`kOpeners`) açar.
- Realtime 1 sn'den 30 sn'ye kadar geri çekilme ve rastgelelikle yeniden bağlanır, sonra `realtime.sync` ile kaçırdıklarını yakalar. Bağlantı nasıl biterse bitsin sayılır, bekleme ancak bir aboneliği 10 sn taşımış bir bağlantıdan sonra baştan başlar (`kSteady`).
- `network_error` duyan bir çağrı asla gitmez: kopan ya da bırakılan yol kuyruğunu atar (`Outbox::drop`), kapanışı ondan hiçbir şey göndermez.
- UDP isteği 250 ms'de bir yeniden gönderilir; hiçbir şeyin duyulmadığı bir zaman aşımı linki bitirir ve yeni link açılır. Başka bir yoldaki aynı sessizlik yeni çağrıları ondan uzaklaştırır.
- TLS 1.3 reddedilirse: kapat, TLS 1.2 (Mbed TLS) ile yeniden bağlan; hibrit ile bilinen bir sunucuda ise bağlantı `tls_error` ile biter.
- Yanlış biçimli bir cevap ya da paket: çağrı `server_error` ile biter, itilen bir mesaj atlanır, `Realtime`'ın turu yeniden başlar. Hiçbir istisna SDK'nın bir iş parçacığından ya da bir C fonksiyonundan dışarı çıkmaz.
- Devam eden indirme `.part` ve `.part.etag` kullanır.

## Güvenlik sınırları

- Güvenir: yerleşik kökler (`roots.hpp`, `third_party/cacert.pem`'den) veya oyunun verdiği `ca_pem`; sertifika kontrolünden sonra işaret edilen sunucu.
- Kontrol eder: sertifika zinciri, sertifikanın sunucular için olduğu ve el sıkışma imzası; `insecure_tls` zinciri yalnız bu makine için atlar (`net::loopback`: localhost, 127.0.0.0/8, ::1; el sıkışma imzası yine kontrol edilir); bir sunucunun adlandırdığı her adres (home, odanın `url`'si, bölge probe'u) `Client::address_of`'tan geçer: https oyunu asla http'ye inmez; X25519MLKEM768'i bir kez kabul etmiş sunucu onsuz asla kabul edilmez; Self paketlerinde 16 baytlık etiket vardır, kötü etiketli ya da sayacı daha önce gelmiş paket sessizce atılır; `Sec-WebSocket-Accept` doğrulanır; sunucu çerçeveleri maskesiz, istemci çerçeveleri maskeli olmalı; boyut sınırları (HTTP başlığı 64 KiB, gövde 64 MiB, WebSocket ve WebTransport mesajı 16 MiB, sunucudan TCP çerçevesi 1 MiB, wire derinliği 32, JSON derinliği 300, ping atılan 32 bölge); boyutlar, onlara bir şey eklenmeden önce karşılaştırılır; `wire::Reader` kötü veride `Broken` fırlatır ve işleyiciler yakalar.
- Token `Authorization` içinde, oyun anahtarı `X-Ansekai-Key` içinde gider.
- Sunucunun JSON'u `fields.hpp` ile okunur (`read_json`, `text_of`, `whole_of`, ...); eksik ya da başka türden bir alan orada varsayılanını verir.

## Başarım sınırları

| Madde | Değer |
|---|---|
| varsayılan zaman aşımı / iş parçacığı | 10000 ms / 3 (en çok 16) |
| UDP paketi | 1400 bayt (büyüğü HTTP'den gider) |
| TCP çerçevesi | 16 KiB |
| WebTransport datagramı | 1000 bayt (büyüğü akıştan) |
| WebTransport pencereleri | akış 1 MiB, bağlantı 4 MiB; boşta 30 sn, keep-alive 10 sn |
| dosya parçaları | 16 KiB (WebSocket), 64 KiB (WebTransport) |
| sync | oyuncu başına 8, odada 256 nesne, `sync.list` saniyede bir |

Ayrıntı her bölümün "Settings, constants and limits" kısmındadır.

## Nasıl test edilir

Testler `native-tests` modülündedir ([../tests/ARCHITECTURE.tr.md](../tests/ARCHITECTURE.tr.md)): `tests/siv.cpp` (SIV), `tests/storage.cpp` (Storage), `tests/timeline.c` (C API üstünden Timeline), `tests/tls_group.cpp` (anahtar değişim grubu), `tests/netfault.c` (DNS ve UDP kaybı hataları) ve `examples/` içindeki programlar; bunları `Ansekai/backend/tests/e2e/native.py` gerçek bir sunucuya karşı çalıştırır. `tests/wire.cpp`, `tests/http.cpp`, `tests/roads.cpp` (link ve WebSocket), `tests/client.cpp` (home'lar, katılma, sertifikalar, yanlış biçimli cevaplar) ve `tests/calls.cpp` (bağlantı kopunca neyin yeniden gittiği, hiçbir şey almayan bir ağ, ortasında biten bir client) testlerin kendi küçük sunucusuna karşı çalışır.

## Nasıl eklenir / değiştirilir

1. Yeni C fonksiyonu: `ansekai.h`'de `ANSEKAI_API` ile bildir, `capi.cpp`'de tanımla (`client && client->client` kontrolü, json kur, `start(...)`). `exports.map` tüm `ansekai_*`ları dışa açar. `CHANGELOG.md`'ye satır ekle; sürüm yükseltmeden önce sor.
2. Yeni sunucu metodu: `client.cpp`'de `kRoutes`a bir satır; oturumu değiştiren yeni bir auth benzeri metot `ansekai_call` tarafından da bilinmeli ki oturum kaydedilsin.
3. Yeni seçenek: `ansekai_options`ın sonuna ekle, `ansekai_options_init`te varsayılan ver, `ansekai_create`te `has(...)` ile oku, `Options`a ekle.
4. Yeni yol türü: `Road`u gerçekle, `open_lane`de aç, adı `exchange` ve `send`e ekle, `follow`da ne yapacağına karar ver.
5. Yeni oda olayı veya paket: `rooms.hpp` / `wire.hpp`'ye sabit, `Room::event` / `Room::bytes`te işle, sunucuyu ve Web SDK'yı da değiştir, önce `PROTOCOL.md`yi düzenle.
6. Yeni şifre, ML-KEM seviyesi, sınır veya TLS grubu: bölüm 3, 5 ve 6'daki "How to change it".
7. Her tel değişikliği: önce `PROTOCOL.md`, sonra kod, Web SDK ve testler.
