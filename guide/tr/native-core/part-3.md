# native-core — bölüm 3: HTTP istemcisi, anahtar değişimi, Self bağlantıları, soketler, picotls yapıştırıcı kodu, derleme ayarları

## Bu bölüm nedir

Önce sözcükler, çünkü sürekli geri gelirler:

- **Ansekai** bir oyun arka ucudur (game backend): oyunlara hesaplar, veritabanı, odalar, dosyalar ve daha fazlasını veren bir sunucu ürünüdür. **Tsunagi** onun sunucu tarafındaki io_uring ağ motorudur. **Kura** nesne deposudur (object store). **Kumi** görsel/Luau betik sistemidir. **main** ana sunucudur; bir **node** başka bir bölgedeki ek sunucudur; bir oyunun **home**'u o oyunu tutan sunucudur.
- **Native SDK** (bu depo, Ansekai-Native) bir oyunun bağladığı, C API'li bir C++20 kütüphanesidir. Merkezindeki nesne `Client`'tır (`client.cpp`, bölüm 2).
- **Link** (bağlantı), çağrıları taşıyan bir TCP veya UDP bağlantısıdır. Paketleri **Self paketleridir**: her biri, iki tarafın daha önce TLS üzerinden üzerinde anlaştığı bir anahtarla mühürlenir (sealed: şifrelenir ve doğrulanır).
- **Room** (oda) oyuncuların buluştuğu yerdir; **plugin** Luau ile yazılmış sunucu kodudur; **world** ve **sync** fizik eşitleme (physics sync) özelliğidir. Bu bölümde yalnızca "bağlantıyı kim kullanıyor" olarak geçerler.

Buradaki dosyalar:

- `net.hpp/.cpp`: Windows, Linux, Android ve Apple için düz TCP (`Socket`) ve UDP (`Datagram`) soketleri.
- `http.hpp/.cpp`: bağlantı havuzlu (`Pool`) küçük bir HTTP/1.1 istemcisi ve bir adres ayrıştırıcı (`Url`).
- `kem.hpp/.cpp`: bağlantılar için ML-KEM (kuantum sonrası anahtar değişimi) ve anahtar türetme.
- `link.hpp/.cpp`: TCP/UDP Self bağlantısı: `Session`, `Sealer`, `Link`.
- `pico.hpp/.cpp`: picotls'un (TLS 1.3) Mbed TLS kriptosunu, SDK'nın kök deposunu (root store), biletleri (tickets) ve X25519MLKEM768 hibrit grubunu kullanmasını sağlayan yapıştırıcı kod.
- `mbedtls/config.h`, `mbedtls/threading_alt.h`: ek Mbed TLS ayarları.
- `mlkem/all.c`, `mlkem/all.h`, `mlkem/mlkem_config.h`: mlkem-native kütüphanesinden üç ML-KEM seviyesinin derlemesi.

## Baştan sona nasıl çalışır

HTTP çağrısı:

```
Client (client.cpp) -> http::Pool::send(url, request, error)
   -> open_[url.text()] has a connection?  no -> Socket::connect (+ tls::Session::handshake when https)
   -> write head + body, stream a Source if there is one
   -> Connection::read: status line, headers, body (content-length, chunked or until close)
   -> keep-alive: keep the connection in open_, else erase it
   -> a reused connection that gave nothing is retried once with a fresh one
```

Bir bağlantının (link) açılması (`client.cpp` içindeki `Client::open_link` yapar):

```
kem::generate("ml_kem_768")            (only for the ml_kem_* exchanges)
   -> HTTPS call to /api/link/session or /api/rooms/link with the public key
   -> answer holds ciphertext + key (TLS part)
   -> kem::decapsulate -> secret; kem::derive(secret, tls key) -> 32 byte link key
   -> link::session_of(answer) -> Session{id, key, cipher, ports}
   -> Link(udp, session) ; Link::open(host) ; Link::listen(push, lost)
   -> Link::call / request / post
```

TLS 1.3 (`tls.cpp` ve `webtransport.cpp` kullanır): `pico::configure` bir picotls bağlamını (context) doldurur (hibritin başta olduğu anahtar değişimi listesi, Mbed TLS şifreleri, sertifika doğrulayıcı), `pico::remember` bilet kaydetmeyi bağlar, `pico::numeric` host'un sunucu adı olarak gönderilip gönderilemeyeceğine karar verir, `pico::group_name` üzerinde anlaşılan grubu adlandırır.

## Dosyalar

### `src/net.hpp` — soket sınıfları

Ad alanı (namespace) `ansekai::net`.

#### `kTimeout`, `kClosed`, `kFailed`
Bir okuma veya yazmanın bayt sayısı dışındaki sonuçları: `-1` zaman aşımı (süresinde hiçbir şey gelmedi), `-2` karşı taraf kapattı ya da soket açık değil, `-3` gerçek bir hata. Okuyan her yerde kullanılır: `http.cpp`, `link.cpp`, `tls.cpp`, `websocket.cpp`.

#### `class Socket`
Bir TCP bağlantısı. Tanıtıcı (handle) bir `std::intptr_t`'dir (Windows'ta `SOCKET`, başka yerde dosya tanımlayıcısı); `-1` kapalı demektir. Kopyalanamaz. Metotlar: `connect`, `send`, `receive`, `readable`, `close`, `open`. Her biri `net.cpp` başlığı altında açıklanır.

#### `class Datagram`
(`connect` ile) tek bir sunucuya bağlanmış bir UDP soketi: her gönderim oraya gider ve yalnızca o sunucunun paketleri geri gelir. Metotlar: `connect`, `send`, `receive`, `local_address`, `remote_address`, `close`, `open`. Kopyalanamaz.

#### `start()`
Burada bildirilir, `net.cpp` içinde tanımlanır.

### `src/net.cpp` — soketler ve ad çözümleme

Özel (private) olan her şey anonim bir ad alanındadır; `#if defined(_WIN32)` Windows'u POSIX'ten ayırır.

#### Platform yardımcıları (`Native`, `kInvalid`, `last_error`, `would_block`, `close_native`, `set_blocking`, `wait`, `wait_connected`)
`Native`, `SOCKET` veya `int`'tir. `last_error`, `WSAGetLastError()` veya `errno` döndürür. `would_block`, bir hatanın yalnızca "henüz değil" anlamına gelip gelmediğini söyler (`WSAEWOULDBLOCK`/`EINPROGRESS`/`EAGAIN`). `set_blocking` bloklama kipini değiştirir (`ioctlsocket` veya `fcntl`). `wait(handle, events, timeout_ms)` `WSAPoll` veya `poll`'dur ve POSIX'te bir sinyalle (`EINTR`) kesilirse tekrarlar. Windows'ta `wait_connected` `select` kullanır, çünkü eski `WSAPoll` (Windows 10 2004 öncesi) reddedilen bir bağlantıyı hiç bildirmez; POSIX'te `wait(..., POLLOUT, ...)`'dur.

#### `kSendFlags`, `native(handle)`, `remaining(deadline)`
`kSendFlags`, varsa `MSG_NOSIGNAL`'dır (böylece kapalı bir bağlantı, oyunu öldüren bir sinyal değil bir hata olur), yoksa 0. `native`, saklanan `intptr_t`'yi gerçek tanıtıcı türüne geri çevirir. `remaining`, bir son tarihe (deadline) kalan milisaniyedir, hiçbir zaman 0'ın altına inmez.

#### `struct Lookup` (özel)
Bir ad çözümleme iş parçacığı ile onu bekleyen arasındaki ortak durum: mutex, koşul değişkeni (condition variable), `finished`, `abandoned`, `found` listesi. `shared_ptr` ile tutulur, böylece en son biten sonucu serbest bırakır.

#### `resolve(host, port, type, protocol, timeout_ms, error)` (özel)
Bir `getaddrinfo` listesi verir, ya da `error` ile birlikte `nullptr`. Önce host'u sayı olarak dener (`AI_NUMERICHOST`): iş parçacığı gerekmez. Olmazsa `error = "network_error"` yapar ve `getaddrinfo`'yu ayrık (detached) bir iş parçacığında çalıştırır, çünkü `getaddrinfo` süre sınırı alamaz. Çağıran, koşul değişkeninde `timeout_ms` kadar bekler; süre biterse çözümlemeyi `abandoned` olarak işaretler (iş parçacığı bitince sonucu serbest bırakır) ve `error = "timeout"` ile `nullptr` döndürür. İş parçacığı oluşturulamazsa (`std::system_error`) düz bloklayan bir çözümlemeye geri döner. Çağıran sonucu `freeaddrinfo` ile serbest bırakmalıdır. `Socket::connect` ve `Datagram::connect` kullanır.

#### `ansekai::net::start()`
Windows'ta `WSAStartup(2.2)`'yi bir kez çağırır (`std::call_once`). Diğer sistemlerde bir şey yapmaz. İki `connect` fonksiyonunun başında çağrılır.

#### `Socket::~Socket()`
`close()` çağırır.

#### `Socket::connect(host, port, timeout_ms, error)`
Eski bağlantıyı kapatır, sonra host'u çözümler (aynı `timeout_ms`'den düşülür; önce bir son tarih oluşturulur). Her adresi sırayla dener: bir soket oluşturur, varsa (Apple) `SO_NOSIGPIPE` ayarlar, `TCP_NODELAY` ayarlar (küçük çağrılar hemen gider), bloklamayan (non-blocking) kipe geçer, `connect` çağırır, "sürüyor" (in progress) derse kalan süre için `wait_connected` ile bekler ve `SO_ERROR`'ı okur. Başarıda: bloklama kipine geri döner, tanıtıcıyı saklar, `error`'u temizler, true döndürür. Başarısızlıkta: tanıtıcıyı kapatır, sonraki adrese geçer ve süre bitince durur. `error`, reddedilen veya başarısız bağlantı için `network_error`, bekleme (veya ad çözümleme) süresi bittiğinde `timeout`'tur. Çağıranlar: `http.cpp` (`Pool::send`), `tls.cpp` (yeniden bağlanma), `link.cpp` (TCP için `Link::open`), `websocket.cpp`.

#### `Socket::send(data, size)`
Her şeyi yazar ya da başarısız olur. `::send` etrafında bir döngü, POSIX'te `EINTR` olunca tekrarlanır. Bayt sayısını (`size`'a eşit) döndürür, soket açık değilse `kClosed`, başka her hatada `kFailed`.

#### `Socket::receive(data, size, timeout_ms)`
`timeout_ms` kadar okunabilirliği (`POLLIN`) bekler (0 yalnızca bakar), sonra bir `recv` yapar. Bayt sayısını, `kTimeout`'u, `kClosed`'ı (açık değil ya da `recv` 0 döndürdü = karşı taraf kapattı) veya `kFailed`'ı döndürür.

#### `Socket::readable(timeout_ms)`
Okunacak bir şey için bekler. 1 = hazır, 0 = süre bitti, -1 = bozuldu ya da açık değil. Okumaz. `Link::read`, `websocket.cpp` ve `websocket_file.cpp` okuyucu döngüleri kullanır.

#### `loopback(host)`
Bir host bu makine mi: `localhost`, 127.0.0.0/8 içindeki bir adres ya da `::1` (köşeli parantezli de olur). Adresi ayrıştırır, bu yüzden yalnızca öyle başlayan bir ad sayılmaz. `Config::insecure` bunu sorar.

#### `Datagram::~Datagram()`
`close()` çağırır.

#### `Datagram::connect(host, port, timeout_ms, error)`
Eski soketi kapatır, host'u çözümler (UDP soket türü) ve varsa ilk IPv4 adresini seçer (bir oyun sunucusu neredeyse her zaman orada dinler), yoksa ilk adresi. Soketi oluşturur ve `connect` eder (UDP için bu yalnızca uzak adresi ayarlar; sunucunun dinleyip dinlemediğini asla söylemez). Başarısızlıkta `error = "network_error"` (ya da `resolve`'un ayarladığı) olur ve false döner.

#### `Datagram::send(data, size)`
Tek paket. Açık değilse `kClosed`, hatada `kFailed`, yoksa gönderilen bayt sayısı.

#### `Datagram::receive(data, size, timeout_ms)`
Süreye kadar bekler. TCP'deki gibi `kTimeout` veya `kFailed`. Bir `recv` hatası (örneğin bazı sistemlerde bildirilen, önceki bir gönderimin reddedilmiş paketi) başarısızlık olarak değil `kTimeout` olarak döndürülür, böylece okuyucu devam eder. Soket açık değilse dışında asla `kClosed` döndürmez.

#### `Datagram::local_address()` / `Datagram::remote_address()`
İki uç, bir string içinde ham `sockaddr` baytları olarak (soket kapalıyken ya da çağrı başarısız olursa boş). `webtransport.cpp` içindeki QUIC, yolunu adlandırmak için bunları kullanır.

#### `Datagram::close()` / `Datagram::open()`
Yerel tanıtıcıyı kapatır ve -1 yapar; `open`, `handle_ != -1`'dir.

#### `Socket::close()` / `Socket::open()`
TCP için aynısı.

Not: iki sınıfın da kilidi yoktur. Bir iş parçacığı okurken başka biri yazabilir, ama `close`, aynı soketin paralel kullanımına karşı güvenli değildir (çağıranlar önce okuyucuyu durdurur, bkz. `Link::close`).

### `src/http.hpp` — HTTP türleri

Ad alanı `ansekai::http`. `net.hpp` ve `tls.hpp`'yi içerir.

#### `struct Url`
Bir sunucunun nerede olduğu. Alanlar: `secure` (https), `host`, `port`, `base` (`/game` gibi bir yol öneki, kök için boş). `static parse(text)` bir adres okur, `text()` onu geri yazar.

#### `struct Source`
Belleğe sığdırılamayacak kadar büyük bir gövde. `size`, `read(buffer, max)` (konan bayt sayısı, bozulduysa 0'ın altı), `rewind()` (başa dön, yeniden gönderilen bir çağrı için).

#### `struct Request`
`method` (yorumda GET veya POST, kod her metni gönderir), `path` (`/api/data/set` gibi), `headers` (ad ve değer listesi), `body`, `source` (ayarlıysa `body` yerine gönderilir), `sink` (2xx cevabının gövdesini bellek yerine parça parça alır; durdurmak için false döndür), `reset` (sink'in aldığını bırak, yeniden giden bir çağrı için; (belirsiz: `http.cpp` içinde çağrılmıyor, çağıranlar kullanır)), `progress(done, total)` (`aborted` ile durmak için false döndür), `timeout_ms` (havuzunkinden daha kısa bir bekleme, 0 havuzunkini kullanır).

#### `struct Response`
`status` (okunana kadar 0), `headers` (adlar küçük harfle), `body` ve `header(name)`.

#### `class Pool`
Bir iş parçacığının konuştuğu sunuculara açık bağlantılar. Bir havuz asla iş parçacıkları arasında taşınmaz. Kurucu `Pool(tls_config, timeout_ms)`, yıkıcı, kopyalanamaz, `send(url, request, error)`. Özel: bir `Connection` struct'ı (`http.cpp` içinde tanımlı), TLS yapılandırmasına bir `tls_` referansı, `timeout_ms_` ve `open_` (`url.text()`'ten bağlantıya harita). `Config`, havuzdan uzun yaşamalıdır.

### `src/http.cpp` — HTTP/1.1 istemcisi

Sabitler: `kMaxHead` = 64 KiB (CRLF ararken izin verilen en uzun başlık satırı), `kMaxBody` = 64 MiB (bundan büyük bir cevap bozuk bir sunucudur; dosyalar kendi adreslerinden gider).

#### `lower(text)`, `trim(text)`, `number(text, value, base)` (özel yardımcılar)
`lower` ASCII küçük harfe çevirir. `trim` baştaki boşluk ve sekmeleri, sondaki boşluk, sekme ve `\r`'leri siler. `number`, metnin tamamını `std::from_chars` ile işaretsiz sayı olarak ayrıştırır; yalnızca her şeyi tükettiyse true (yani `"12x"` false).

#### `struct Pool::Connection`
Bir sunucuya tek bağlantı, düz veya TLS. Alanlar: `socket`, `session` (https ise bir `tls::Session`), `buffer` (son cevaptan sonra gelen baytlar), `timeout_ms`.

- `send(data)`: TLS oturumu veya soket üzerinden; sayıyı ya da negatif bir sonuç döndürür.
- `more(error)`: `buffer`'a 16 KiB'a kadar okur. Bitişte false; `error`, `kTimeout` için `timeout`, yoksa `network_error`.
- `fill(size, error)`: `buffer`'da en az `size` bayt olana kadar okur.
- `line(out, error)`: CRLF'ye kadar okur ve onu siler. Tampon CRLF olmadan `kMaxHead`'i geçerse `network_error` verir.
- `stream(request, error)`: `Source` gövdesini 64 KiB'a kadar parçalarla gönderir. Kaynak 0 veya daha azı verirse `read_failed`, gönderim başarısız olursa `network_error`, `progress` dur derse `aborted`.
- `take(...)`: gövde baytlarını sink'e verir (sink'li 2xx cevabı) ya da `response.body`'ye ekler. Sink false döndürürse `write_failed`. `progress`'li bir GET için onu (done, total) ile çağırır; false `aborted` demektir.
- `sinking(request, response)` (static): sink'li bir istek varsa ve durum 200 ile 299 arasındaysa true. Yani bir hata cevabı her zaman belleğe düşer, asla dosyaya değil.
- `read(response, keep, error, request)`: bir cevap okur. `HTTP/1.` ile başlayan ve en az 12 karakterlik bir durum satırı ister; kod, 9. konumdan itibaren üç karakterdir. `keep`, HTTP/1.1 için true, 1.0 için false başlar, sonra `Connection` başlığı (`close` veya `keep-alive`) bunu geçersiz kılar. Başlıklar küçük harfli adlarla saklanır, hepsi birlikte en çok `kMaxHead` tutabilir. Gövde: `Transfer-Encoding: chunked` `chunked`'a gider; sink'li bir `Content-Length`, hepsini bellekte tutmadan sink'e akıtır; sink'siz bir `Content-Length` en fazla `kMaxBody` olmalıdır ve bütün olarak okunur; uzunluk yoksa gövde, sunucu kapatana kadar her şeydir (`keep` false; orada zaman aşımı bir hatadır, kapanma sondur; üst sınır yalnızca okumalar arasında denetlenir). Hatalar: kötü durum satırı veya uzunluk için `network_error`, `more`'dan `timeout`.
- `chunked(response, error, request)`: parça (chunk) boyutlarını onaltılık okur (`;extension` kısmı kesilir). Bir boyut herhangi bir sayı olabilir, bu yüzden (sink yokken) ona bir şey eklenmeden önce `kMaxBody` içinde kalan yerle karşılaştırılır. Bir parçanın baytları geldikçe ilerler, parça asla bütün olarak tutulmaz, ardındaki CRLF de orada olmalıdır. 0 parçasından sonraki trailer'lar en çok `kMaxHead` kadar atlanır.

#### `Url::parse(text)`
Yalnızca `https://` veya `http://` kabul eder. İlk `/`'ten sonraki kısım `base` olur (sondaki eğik çizgiler silinir). Otorite (authority) host ve porta ayrılır; `[köşeli parantez]` içindeki IPv6 adresi desteklenir. Varsayılan port 443 veya 80; verilen port 1 ile 65535 arası bir sayı olmalıdır. Başka bir şema, boş host, eksik `]`, kötü port, herhangi bir yerdeki boşluk ya da kontrol karakteri ve bir kullanıcı (`@`), sorgu ya da çapa için `nullopt` döndürür: adres, bir isteğin satırlarına olduğu gibi girer. Örnek: `https://ansekai.dev:8443/game/` secure, host `ansekai.dev`, port 8443, base `/game` verir. Çağıranlar: `client.cpp` içindeki `Client` (seçenekler URL'si ve bir sunucunun adlandırdığı her adres için `address_of`).

#### `Url::text()`
Adresi geri yazar: şema, host (iki nokta içeriyorsa köşeli parantezli IPv6), port yalnızca varsayılan olmadığında, sonra `base`. Bu string aynı zamanda bağlantı havuzunun anahtarıdır.

#### `Response::header(name)`
Küçük harfli bir adı arar; yoksa boş metin. Çağıran adı zaten küçük harfle vermelidir.

#### `Pool::Pool(tls, timeout_ms)` / `Pool::~Pool()`
Referansları saklar; yıkıcı varsayılandır (açık bağlantılar onunla kapanır).

#### `Pool::send(url, request, error)`
Başlığı (head) oluşturur: `METHOD base+path HTTP/1.1`, `Host` (varsayılan değilse portla), `Connection: keep-alive`, `Accept: application/json`, sonra istek başlıkları; GET olmayan isteklere ayrıca `Content-Length` eklenir (kaynak boyutu veya gövde boyutu). Adında ya da değerinde kontrol karakteri olan bir başlık, hiçbir şey gönderilmeden çağrıyı `invalid_request` ile bitirir. Anahtar `url.text()`'tir.

En fazla iki kez dener:
1. Havuzdaki bağlantıyı alır ya da bir tane yapar: zaman aşımıyla `Socket::connect` ve https için bir `tls::Session` ve `handshake`. Başarısızlık onu siler ve `error` ile `nullopt` döndürür.
2. Başlığı ve gövdeyi gönderir, sonra (bir `source` varsa) ikinci denemede onu başa sarar (yapamazsa `read_failed`) ve akıtır. `aborted` veya `read_failed` akış hatası çağrıyı bitirir. Diğer akış hataları bitirmez: sunucu zaten cevap vermiş olabilir, bu yüzden cevabı okumayı yine dener.
3. Cevabı okur. Başarıda `keep` ise bağlantıyı tutar, değilse siler, sonra `Response`'u döndürür.
4. Başarısızlıkta bağlantıyı siler. Yalnızca bağlantı yeniden kullanıldıysa (bu arada sunucu tarafından kapatılmış olabilir) ve hata `timeout`, `aborted` veya `write_failed` değilse ve hiçbir durum okunmadıysa yeniden dener. Başarısız olan yeni bir bağlantı yeniden denenmez, çünkü sunucu yarıda kopan bir çağrıyı çalıştırmış olabilir.

Yan etkiler: ağ, havuz haritası, bir `sink`'in gövdesi. Yönlendirmeleri (redirect) izlemez ve gzip çözmez (belirsiz: bu dosyada ikisi için de kod bulunamadı). Çağıranlar: `client.cpp` içindeki `Client` metotları (`exchange`, `locate`, ...) ve kendi havuzunu yapan `Realtime::loop`.

### `src/kem.hpp` — ML-KEM arayüzü

Fikir: istemci bir anahtar çifti yapar, sunucu rastgele bir sırrı açık anahtarın içine gizler, yalnızca özel anahtar onu yeniden bulur. Bağlantı anahtarı, bu sırrı TLS üzerinden gelen anahtarla birleştirir; böylece birini sonradan kırmak oturumu açmaz. Ad alanı `ansekai::kem`.

#### `struct Pair`
`algorithm` (`ml_kem_512`, `ml_kem_768` veya `ml_kem_1024`), `public_key`, `secret_key`. Taşınabilir, kopyalanamaz. Yıkıcı gizli anahtarı siler (wipe).

#### `supported(algorithm)`, `generate(algorithm)`, `decapsulate(pair, ciphertext)`, `derive(secret, tls_key)`
`kem.cpp` başlığı altında açıklanır.

### `src/kem.cpp` — ML-KEM ve HKDF

`extern "C"` içinde `all.h`'yi (mlkem-native API'si) içerir. Sabitler: `kKeySize` = 32 (bağlantı anahtarının uzunluğu), `kLabel` = `"ansekai link key"` (HKDF info metni).

#### `struct Level` ve `kLevels` (özel)
Her seviye için: ad, açık anahtar, gizli anahtar ve şifreli metin (ciphertext) boyutları (`MLKEM512_/768_/1024_` makrolarından) ve `ansekai_mlkem*_keypair_derand` ile `ansekai_mlkem*_dec`'e fonksiyon işaretçileri.

#### `level_of(algorithm)`, `bytes_of(text)` (özel)
Bir seviyeyi adıyla bulur (ya da `nullptr`); bir string'i `const unsigned char *`'a çevirir.

#### `Pair::~Pair()`
`secret_key`'i `mbedtls_platform_zeroize` ile siler.

#### `kem::supported(algorithm)`
`"tls"` (ML-KEM yok, yalnızca TLS anahtarı) veya üç seviye adından biri için true. Çağıranlar: `client.cpp` içindeki `Client::open_link` ve bağlantı seçici.

#### `kem::generate(algorithm)`
`tls::start()` çağırır (böylece Mbed TLS ve PSA hazırdır), `psa_generate_random`'dan 64 rastgele bayt çeker (`2 * MLKEM_SYMBYTES`) ve onlarla belirlenimci (deterministic) `keypair_derand`'ı çağırır. Rastgele değerler sonra silinir. Bilinmeyen bir ad (`"tls"` dahil), rastgelelik hatası ya da anahtar çifti hatası için `nullopt` döndürür.

#### `kem::decapsulate(pair, ciphertext)`
Seviyenin bilindiğini ve hem şifreli metnin hem gizli anahtarın beklenen boyutta olduğunu denetler; yoksa `nullopt`. Ortak sırrı (`MLKEM_BYTES`, 32 bayt) döndürür, ya da decapsulation hata bildirirse `nullopt`.

#### `kem::derive(secret, tls_key)`
SHA-256 ile HKDF: tuz (salt) `tls_key`, girdi anahtar malzemesi `secret`, info `kLabel`, çıktı 32 bayt. Mbed TLS başarısız olursa `nullopt` döndürür. Sunucu da aynısını yapmalıdır. Çağıran: `Client::open_link`.

### `src/link.hpp` — Self bağlantı türleri

Ad alanı `ansekai::link`.

#### `struct Session`
Sunucunun bir bağlantı için verdiği: `id` (16 ham bayt), `key` (ham baytlar, şifrenin istediği uzunlukta), `cipher` (ad), `tcp_port`, `udp_port`.

#### `session_of(answer, error)` ve `supported(cipher)`
`link.cpp` başlığı altında açıklanır.

#### `class Window`
Sunucunun daha önce gelmiş paketleri. `take(counter)` her sayaç için bir kez true döndürür: daha yüksek bir sayaç pencereyi ilerletir, en yeninin en çok 63 gerisindeki bir sayaç `seen_` içindeki biti hâlâ boşsa sayılır (UDP paketleri geç getirebilir), geri kalan her şey false'tur.

#### `class Sealer`
Mühürlemenin bir yönü (bağlantının iki tanesi vardır: `sending_` ve `receiving_`). Kurucu `(cipher, key)`, yıkıcı, kopyalanamaz. `seal(nonce, header, text, out)` ve `open(nonce, header, sealed, tag, out)`. Başlık (header) denetlenir ama gizlenmez; etiket (tag) metnin ardından gelir. Özel: bir `Mode` enum'u (`Chacha`, `Gcm`, `Siv`), saklanan `key_` (yalnızca SIV için tutulur, çünkü SIV her mesaj için anahtar türetir), bir Mbed ChaCha-Poly bağlamı, bir Mbed GCM bağlamı ve bir mutex.

#### `class Link : public Road`
Bir sunucuya TCP veya UDP yolu. Türler: `Push` (bir sunucu push'unun gövdesiyle çağrılır: JSON metni, ya da ilk bayt 0x80 veya daha büyükse bir oda paketi) ve `Lost` (argümansız çağrılır). Genel metotlar: `open`, `listen`, `protocol`, `alive`, `call`, `fits`, `close`, `request`, `post`, `shutdown`, `stale`. Özel: `seal`, `write`, `read`, `take`. Özel veri: `udp_`, `session_`, `timeout_ms_`, `tcp_`, `datagram_`, iki sealer, okuyucunun `window_`'u, atomik `counter_`, `alive_`, `stopping_`, `last_used_`, `write_mutex_`, okuyucu iş parçacığı, iki geri çağrı (callback) ve bekleyen çağrılar için bir mutex, bir koşul değişkeni `answered_`, bir `replies_` haritası (id'den isteğe bağlı gövdeye) ve `next_id_` (1'den başlar). Kopyalanamaz.

### `src/link.cpp` — Self paketlerini mühürleme, gönderme ve okuma

Paket düzeni, koddan. Dış paket: `header` (1 bayt sürüm + 16 bayt oturum kimliği + 8 bayt sayaç, big endian), sonra mühürlü mesaj, sonra 16 baytlık etiket. İçerideki mühürlü mesaj: 1 bayt tür (kind), 4 bayt id (big endian), sonra gövde. TCP üzerinde her paketin önünde 4 baytlık bir uzunluk (big endian) bulunur. UDP üzerinde bir paket bir datagramdır.

Sabitler:

- `kVersion` = 1, `kIdSize` = 16, `kHeaderSize` = 25, `kTagSize` = 16, `kMessageHead` = 5.
- Türler: `kResponse` = 2, `kPush` = 3, `kProbe` = 4 (sunucu, oturumun yeni bir adresinden bu istemci olduğunu kanıtlamasını ister), `kProbeBack` = 5. Bir istek tür 1'i kullanır (`seal`'in varsayılanı, adlandırılmış sabit yok).
- `kFromServer` = 1 (sunucu paketleri için nonce'un ilk baytı).
- `kMaxDatagram` = 1400 (her ağdan kesilmeden geçen tek bir UDP paketi), `kMaxFrame` = 16 KiB (sunucu bundan büyük TCP çerçevesi (frame) almaz), `kMaxIncoming` = 1 MiB (sunucunun gönderdiği hiçbir şey bu kadar büyük değildir).
- `kResendMs` = 250 (UDP yeniden gönderim aralığı), `kListenMs` = 200 (okuyucunun uyanma aralığı), `kStale` = 4 dakika (sunucu sessiz bir oturumu beş dakikada unutur).

#### `Cipher`, `kCiphers`, `cipher_named(name)` (özel)
Altı şifre ve anahtar boyutları: `chacha20_poly1305` 32, `aes_256_gcm` 32, `aes_128_gcm` 16, `aria_256_gcm` 32, `aes_256_gcm_siv` 32, `aes_128_gcm_siv` 16. İlk dördünü Mbed TLS yapar; AES-GCM-SIV `siv.cpp`'dir. `cipher_named` girdiyi ya da `nullptr` döndürür.

#### `from_hex(text)`, `put_u32(out, value)`, `get_u32(bytes, at)`, `now_ms()`, `bytes_of(text)` (özel)
`from_hex`, onaltılık metni ham baytlara çözer (tek uzunluk ya da kötü basamak için `nullopt`). `put_u32` / `get_u32` 4 baytı big endian yazar ve okur (`get_u32` uzunluğu denetlemez; çağıranlar önce denetler). `now_ms`, sabit saatte (steady clock) milisaniyedir. `bytes_of`, bir string'i `const unsigned char *`'a çevirir.

#### `link::supported(cipher)`
Şifre adı `kCiphers` içindeyse true. Çağıran: `client.cpp` içindeki bağlantı seçici.

#### `link::session_of(answer, error)`
`/api/link/session` veya `/api/rooms/link` sunucu cevabını okur. Bir JSON nesnesi ister, yoksa `server_error`. `encryption`, `sessionId` (hex), `key` (hex), `tcpPort`, `udpPort` okunur. Hatalar: bilinmeyen şifre `unsupported_encryption` verir; 16 bayt olmayan bir oturum kimliği ya da şifrenin gerektirdiğinden kısa bir anahtar `server_error` verir. Daha uzun bir anahtar şifrenin boyutuna kesilir. Eksik portlar 0 olur.

#### `Sealer::Sealer(cipher, key)`
Kipi seçer: `chacha20_poly1305` için ChaCha, ad `_siv` ile bitiyorsa SIV, yoksa GCM. İki Mbed bağlamını da başlatır ve ChaCha veya GCM için anahtarı ayarlar (ad `aria_256_gcm` ise ARIA, yoksa AES; bit = anahtar boyutu çarpı 8). SIV için anahtarın bir kopyasını tutar. Anahtar ayarlama çağrılarının dönüş kodları denetlenmez.

#### `Sealer::~Sealer()`
İki bağlamı da serbest bırakır ve saklanan anahtarı siler.

#### `Sealer::seal(nonce, header, text, out)`
SIV: `siv::seal`. Diğerleri: bir mutex altında şifreler ve 16 baytlık bir etiket üretir; `out` = şifreli metin ve ardından etiket. Mbed TLS hata bildirirse false.

#### `Sealer::open(nonce, header, sealed, tag, out)`
SIV: `siv::open`. Diğerleri: mutex altında çözer ve etiketi denetler. Yalnızca etiket doğruysa true. (Başarısızlıkta `out` yeniden boyutlandırılmıştır ve belirsiz baytlar içerebilir; çağıran onu yok sayar.)

#### `Link::Link(udp, session, timeout_ms)`
Onları saklar, oturumun şifresi ve anahtarıyla iki sealer'ı da yapar (böylece her taraf kendi durumunu tutar), `last_used_`'ı şimdiye ayarlar. Henüz soket yok.

#### `Link::~Link()`
`close()` çağırır.

#### `Link::open(host, error)`
UDP `Datagram`'ı `udp_port`'a ya da TCP `Socket`'i `tcp_port`'a bağlar (`timeout_ms_` ile). `alive_`'ı sonuca ayarlar. Not: yalnızca bir soket açar; ilk çağrıya kadar hiçbir şey gönderilmez.

#### `Link::listen(push, lost)`
İki geri çağrıyı saklar ve okuyucu iş parçacığını (`read`) başlatır. `open`'dan sonra bir kez çağrılır.

#### `Link::protocol()` / `Link::alive()`
`"udp"` veya `"tcp"`; atomik `alive_`.

#### `Link::fits(size)`
`kHeaderSize + kMessageHead + size + kTagSize` en fazla 1400 (UDP) veya 16384 (TCP) ise true. Yani bir UDP gövdesi en fazla 1400 - 46 = 1354 bayt olabilir. `Client::send`, bir çağrıyı bir yol üzerinden göndermeden önce bunu (`Road::fits` aracılığıyla) sorar.

#### `Link::stale()`
4 dakikadan uzun süredir hiçbir şey gönderilmediyse veya alınmadıysa true. `Client`, bir bağlantıyı yeniden kullanmadan önce bunu denetler (bkz. `client.cpp`, `dynamic_pointer_cast<link::Link>` yakını).

#### `Link::call(method, params, token, error)`
JSON `{"method","params"}`'ı yapar (params bir nesne değilse `{}` ile değiştirilir) ve boş değilse `"token"` ekler, `request` ile gönderir ve cevabı ayrıştırır. Cevap, HTTP'nin söyleyeceği şeydir (`{"status","body",...}` gibi bir nesne). JSON nesnesi değilse `server_error`. Diğer yollarla aynı şekil.

#### `Link::seal(id, body, kind)` (özel)
Atomik `counter_`'ı artırır (her paket yukarı sayar; sunucu daha önce gördüğü bir sayacı reddeder, bu yüzden yeniden gönderim yeni bir sayaçla yeniden mühürlenir). Başlığı (sürüm, oturum kimliği, sayaç), nonce'u (4 sıfır bayt + 8 sayaç baytı), mesajı (tür, id, gövde) oluşturur, mühürler, header + sealed (etiket dahil) döndürür. Mühürleme başarısız olursa boş string döndürür.

#### `Link::write(packet)` (özel)
Paket boşsa ya da bağlantı canlı değilse false. `write_mutex_` altında `last_used_`'ı kaydeder ve gönderir: UDP tek datagram olarak, TCP 4 baytlık uzunluk artı paket olarak. Gönderim başarısız olmadıysa true.

#### `Link::request(body, error)`
Bir gövde gönderir ve cevabının gövdesini bekler. Sığmazsa `too_large`. Yeni bir id alır, `replies_` içinde boş bir yuva yapar, gönderir. Sonra cevaba, bağlantının ölmesine ya da son tarihe (`timeout_ms_`) kadar `answered_` üzerinde bekler. UDP'de her 250 ms'de uyanır ve aynı gövdeyi yeniden gönderir (yeniden mühürlenmiş); sunucu aynı id'ye tekrar cevap verir, ama onu yeniden çalıştırmaz. Sonunda yuvayı siler. Cevap yoksa: gönderildiyse ve hâlâ canlıysa `error` `timeout`, yoksa `network_error`; ve son tarihe kadar sessiz kalan bir UDP yolu canlı değil olarak işaretlenir ("onu unutmuş bir NAT ya da oturumu unutmuş bir sunucu"). Çağıranlar: `Link::call`, `Room::say` (rooms.cpp, bölüm 4).

#### `Link::post(body)`
Beklemeden gönderir (UDP kaybedebilir). Sığmazsa ya da yazma başarısız olursa false. `Room::post`, girdiler (inputs) ve onaylar (acks) için kullanır.

#### `Link::shutdown()`
`stopping_`'i ayarlar ve `alive_`'ı temizler, bekleyenleri uyandırır. Okuyucuyu beklemez, bu yüzden okuyucunun kendi iş parçacığından çağırmak güvenlidir. Soketleri kapatmaz.

#### `Link::close()`
`shutdown` çağırır, sonra okuyucu iş parçacığını join eder (okuyucunun kendisinden çağrılırsa detach eder), sonra iki soketi de kapatır. İki kez çağırmak güvenlidir.

#### `Link::read()` (özel, okuyucu iş parçacığı)
UDP: 64 KiB'lık bir tampona 200 ms süreli `Datagram::receive`, her paket `take`'e gider; `kFailed` veya `kClosed` döngüyü bitirir. TCP: `readable(200)`, bir `receive`, bir tampona ekleme, sonra çerçeveleri kesme: 4 baytlık bir boyut (`kMaxIncoming`'den büyükse bağlantı kayıp olarak biter), tüm çerçeveyi bekle, `take`. `take`'ten ya da geri çağrıdan gelen bir istisna yalnızca o paketi düşürür. Döngüden sonra: `alive_` temizlenir; bekleyenler uyandırılır; bağlantı canlıydıysa ve durması söylenmediyse `lost_` çağrılır. İstemcinin kapattığı bir bağlantı kayıp olarak bildirilmez.

#### `Link::take(packet)` (özel)
Çok kısa olan ya da yanlış sürüm baytlı olan ya da etiketi tutmayan bir paketi sessizce atar (UDP paketini herkes gönderebilir). Nonce, `kFromServer` + 3 sıfır bayt + başlıktaki 8 sayaç baytıdır. Bundan sonra `last_used_`'ı günceller. Tür `kPush`: gövdeyle `push_`'u çağırır. Tür `kProbe`: sunucu, cihaz ağ değiştirdikten sonra (Wi-Fi'dan mobile) yeni bir adresi doğrulayabilsin diye aynı gövdeyle `kProbeBack` (id 0) olarak hemen cevap verir. Tür `kResponse`: bekleyen yuvayı id ile bulur, gövdeyi saklar ve bekleyenleri uyandırır; bilinmeyen bir id yok sayılır. Diğer türler yok sayılır. Açılan bir paketin sayacı önce `Window::take`'ten geçer, daha önce gelmiş bir paket etiketi yanlış olan gibi atılır.

### `src/pico.hpp` — picotls yapıştırıcı arayüzü

Ad alanı `ansekai::pico`. `tls.hpp` ve `<picotls.h>`'yi içerir.

#### `struct Verifier`
`super` (bir `ptls_verify_certificate_t`: ilk kalmalı, kod aralarında cast yapar), `tls` (`Config`'e işaretçi), `host`.

#### `struct Tickets`
`super` (bir `ptls_save_ticket_t`, ilk), `config`, `server` (`host:port` ya da `quic://host:port` gibi anahtar).

#### `configure`, `remember`, `numeric`, `group_name`
`pico.cpp` başlığı altında açıklanır.

### `src/pico.cpp` — sertifikalar, hibrit grup, biletler

Sabitler: `kMlkemPublicKey` = 1184, `kMlkemCiphertext` = 1088 (ML-KEM-768 boyutları), `kX25519Key` = 32, `kSecret` = 32.

#### `kSignatures` (özel)
SDK'nın kabul ettiği imza algoritmaları: `0x0403`, `0x0503`, `0x0603` (P-256/384/521 üzerinde SHA-256/384/512 ile ECDSA), `0x0804`, `0x0805`, `0x0806` (SHA-256/384/512 ile RSA-PSS), `UINT16_MAX` ile sonlanır.

#### `verify_signature(context, algorithm, data, signature)` (özel)
picotls onu el sıkışma (handshake) verisi ve imzayla çağırır. Özetleme algoritmasını (hash) algoritmadan seçer, `data`'yı özetler, sonra imzayı yaprak (leaf) sertifikanın anahtarıyla denetler: `0x08xx` için RSA-PSS (RSA anahtarı gerekir; tuz uzunluğu herhangi), aksi halde ECDSA (ECDSA yapabilen bir anahtar gerekir). 0 veya `PTLS_ALERT_DECRYPT_ERROR` döndürür. Veri olmadan çağrılsa bile sertifika zincirini her zaman serbest bırakır (`context`, `verify_certificate` içinde ayrılmıştı).

#### `verify_certificate(self, ..., certificates, count)` (özel)
Sunucunun gönderdiği DER sertifikalarını bir `mbedtls_x509_crt` zincirine ayrıştırır. Ayrıştırma başarısız olursa ya da (`Config::insecure(host)` false iken) host adıyla `Config::roots()`'a karşı `mbedtls_x509_crt_verify` başarısız olursa `PTLS_ALERT_BAD_CERTIFICATE` döndürür. Aynı yardımcı (`vouched`) imzalayan bir sunucu için yapılmış bir sertifika ister: anahtar kullanımı yazıyorsa `digitalSignature`, genişletilmiş anahtar kullanımı yazıyorsa `serverAuth`. Başarıda `verify_signature`'ı ve zinciri picotls'a verir. Host denetimi adlar ve IP adresleri için çalışır (sertifikanın adreslerine karşı). Güvensiz (insecure) yerel host'larda, ayrıştırılabilmesi dışında zincir hakkında hiçbir şey denetlenmez.

#### `struct Hybrid` (özel)
Süren bir X25519MLKEM768 anahtar değişimi: `super` (picotls bağlamı, ilk), `mlkem` (bir `ansekai::kem::Pair`), `x25519` (`ptls_mbedtls_x25519`'dan bir picotls X25519 bağlamı), `pubkey` (anahtar payı: ML-KEM açık anahtarı sonra X25519 açık anahtarı, 1184 + 32 bayt).

#### `release(hybrid)` (özel)
İçteki X25519 bağlamını bırakır (`done = 1` ile `on_exchange`) ve nesneyi siler.

#### `hybrid_exchange(context, done, secret, peer)` (özel)
picotls onu sunucunun anahtar payıyla çağırır. Eş (peer) tam olarak 1088 + 32 bayt olmalıdır, yoksa `PTLS_ALERT_DECODE_ERROR`. ML-KEM kısmını `kem::decapsulate` ile açar, X25519 kısmını çalıştırır ve sırrı oluşturur: ML-KEM sırrı sonra X25519 sırrı (64 bayt, draft-ietf-tls-ecdhe-mlkem'in dediği gibi), picotls'un serbest bırakması için `malloc` ile ayrılır. Yanlış sır boyutları hata verir. Geçici sırlar silinir. `done` ise kendini serbest bırakır ve `*context`'i null yapar.

#### `hybrid_create(algorithm, context)` (özel)
Bir `Hybrid` yapar: `kem::generate("ml_kem_768")`, açık anahtar boyutunu denetler, X25519 bağlamını oluşturur, iki açık anahtarı birleştirir. Herhangi bir başarısızlık onu serbest bırakır ve `PTLS_ERROR_LIBRARY` döndürür.

#### `hybrid_answer(...)` (özel)
`PTLS_ERROR_NOT_AVAILABLE` döndürür: bir anahtar payına yalnızca sunucular cevap verir; SDK her zaman istemcidir.

#### `x25519_mlkem768`, `key_exchanges` (özel)
picotls algoritma girdisi (`PTLS_GROUP_X25519MLKEM768`) ve liste: önce hibrit, sonra düz X25519, sonra secp256r1. Hibriti bilmeyen bir sunucu X25519'u yeniden ister ve bağlantı klasik olur.

#### `pico::configure(context, verifier, config, host)`
`context`'i sıfırlar ve şunları ayarlar: Mbed TLS rastgele baytları, `ptls_get_time`, anahtar değişimi listesi, Mbed TLS şifre takımları (cipher suites), sertifika doğrulayıcı (`verifier` yapılandırma ve host ile doldurulur) ve `require_dhe_on_psk = 1` (devam ettirilen bir oturum yine de bir anahtar değişimi yapar, böylece anahtar yenidir ve kuantuma karşı güvenlidir). Çağıranlar: `tls.cpp` içindeki `Session::handshake` ve `webtransport.cpp`.

#### `save_ticket(self, ..., input, properties)` (özel)
picotls geri çağrısı: bileti `Config::keep_ticket(server, ticket, lifetime)` içine saklar (özellik yoksa ömür 0). 0 döndürür.

#### `pico::remember(context, tickets, config, server)`
`save_ticket`'ı bağlama bağlar ve `server`'a önceki bir bağlantının biletini `Config::take_ticket`'ten döndürür (yoksa boş; bir bilet bir kez alınır).

#### `pico::numeric(host)`
Host iki nokta içeriyorsa (IPv6) ya da yalnızca rakam ve noktalardan oluşuyorsa (IPv4) true. Böyle bir host asla sunucu adı (SNI) olarak gönderilmez.

#### `pico::group_name(id)`
Bilinen üç grup kimliği için `X25519MLKEM768`, `X25519`, `secp256r1`; aksi halde `"group <id>"`.

### `src/mbedtls/config.h` — ek Mbed TLS ayarları
Mbed TLS'in varsayılan yapılandırmasından sonra okunur. `MBEDTLS_THREADING_C` ve `MBEDTLS_THREADING_ALT`'ı açar (mutex'leri SDK sağlar, yani pthread gerekmez). `MBEDTLS_SELF_TEST`'i kapatır (hiç çalıştırılmaz ve eğri kodundaki bir sayaç kilitsiz yazılır). `MBEDTLS_PSA_ASSUME_EXCLUSIVE_BUFFERS`'ı açar (PSA tamponlar üzerinde yerinde çalışır; picotls çıktı alanı olarak `SIZE_MAX` verir, bu yüzden kopya yapılamaz).

### `src/mbedtls/threading_alt.h` — mutex türü
`mbedtls_threading_mutex_t`'yi, `void *mutex` (`tls.cpp` içinde yapılan bir `std::mutex*`) ve `char is_valid` içeren bir struct olarak tanımlar.

### `src/mlkem/all.c` — tek dosyada üç ML-KEM seviyesi
`mlkem_native.c`'yi `MLK_CONFIG_PARAMETER_SET` 512, 768 ve 1024 ile üç kez içerir. İlk include ortak kodu getirir (`MLK_CONFIG_MULTILEVEL_WITH_SHARED`), diğerleri getirmez (`MLK_CONFIG_MULTILEVEL_NO_SHARED`), böylece ortak kod bir kez derlenir. `ansekai_mlkem` statik kütüphanesine derlenir (bkz. `CMakeLists.txt`).

### `src/mlkem/all.h` — üç seviyenin API'si
`mlkem_native.h`'yi her parametre kümesiyle üç kez içerir, başlığın yeniden gelebilmesi için aralarında `MLK_H`'yi tanımsız yapar (undef). Ondan sonra `MLKEM512_...`, `MLKEM768_...`, `MLKEM1024_...` boyutları ve `ansekai_mlkem512_/768_/1024_` fonksiyonları vardır. `kem.cpp` kullanır.

### `src/mlkem/mlkem_config.h` — mlkem-native yapılandırması
`ansekai_mlkem` ad önekini, `MLK_CONFIG_MULTILEVEL_BUILD`'i (tüm seviyeler birlikte), `MLK_CONFIG_NO_RANDOMIZED_API`'yi (yalnızca rastgeleliği çağıranın verdiği fonksiyonlar; SDK onu Mbed TLS'ten çeker) ayarlar ve `MLK_BUILD_INTERNAL` tanımlıysa iç API'yi `static` yapar. CMake onu `MLK_CONFIG_FILE="mlkem_config.h"` ile geçirir.

## Ayarlar, sabitler ve sınırlar

| Ad | Değer | Anlam |
|---|---|---|
| `kMaxHead` (http) | 64 KiB | Vazgeçmeden önceki en uzun başlık satırı ve bütün başlıkların toplamı |
| `kMaxBody` (http) | 64 MiB | Bellekte tutulan en büyük cevap |
| Okuma parçası (http) | 16 KiB | Her `more` başına okunan bayt |
| Akış parçası (http) | 64 KiB | Bir adımda gönderilen `Source` baytı |
| Havuz yeniden denemeleri | 2 deneme | Yalnızca hiçbir şey vermeyen, yeniden kullanılmış bağlantı için |
| `net::kTimeout`, `kClosed`, `kFailed` | -1, -2, -3 | Özel okuma/yazma sonuçları |
| Varsayılan portlar | 443 / 80 | URL'de yoksa https / http |
| `kKeySize` (kem) | 32 bayt | HKDF'den bağlantı anahtarı |
| `kLabel` (kem) | `ansekai link key` | HKDF info metni |
| ML-KEM seviyeleri | 512, 768, 1024 | `ml_kem_512`, `ml_kem_768`, `ml_kem_1024` |
| `kMlkemPublicKey` / `kMlkemCiphertext` (pico) | 1184 / 1088 | Hibrit grupta ML-KEM-768 boyutları |
| Link `kVersion` | 1 | Paket sürüm baytı |
| Link başlık / mesaj başı / etiket | 25 / 5 / 16 bayt | Paket düzeni |
| `kMaxDatagram` (link) | 1400 bayt | Ek yük dahil UDP paket sınırı |
| `kMaxFrame` (link) | 16 KiB | Ek yük dahil TCP çerçeve sınırı |
| `kMaxIncoming` (link) | 1 MiB | Sunucudan gelen daha büyük bir TCP çerçevesi bağlantıyı bitirir |
| `kWindow` (link) | 64 paket | Sunucunun bir paketi ne kadar geç gelebilir |
| `kResendMs` | 250 ms | UDP istek yeniden gönderim aralığı |
| `kListenMs` | 200 ms | Okuyucu uyanma aralığı |
| `kStale` | 4 dakika | `Link::stale` eşiği |
| Link şifreleri | 6 | chacha20_poly1305, aes_256_gcm, aes_128_gcm, aria_256_gcm, aes_256_gcm_siv, aes_128_gcm_siv |

## Isıran şeyler

- Bir `Pool` tek iş parçacığı içindir. `Realtime` ve her işçi iş parçacığı kendi havuzunu yapar.
- Havuz anahtarı `Url::text()`'tir. Aynı host ve porta ama farklı `base`'e sahip iki URL iki ayrı bağlantıdır.
- Hata cevapları (2xx olmayan) asla bir `sink`'e gitmez; `Response::body` içinde kalır, böylece başarısız bir indirme dosyaya çöp yazmaz.
- Bir çağrı yeni bir bağlantıda yeniden denenmez ve zaman aşımından sonra da denenmez, çünkü sunucu onu çalıştırmış olabilir. Yalnızca hiçbir şey döndürmeyen eski, yeniden kullanılmış bir bağlantı yeniden denenir.
- Sink'siz `Content-Length` 64 MiB ile sınırlıdır; chunked sınırı da 64 MiB'dir; "kapanana kadar" durumu sınırı yalnızca okumalar arasında denetler.
- `Socket::send`, her şey yazılana kadar döner; soket bloklanmışsa bloklar (soketler `connect`'ten sonra bloklama kipindedir).
- `Datagram::receive` bir alma hatasını `kTimeout`'a çevirir, bu yüzden ölü bir UDP yolu yalnızca `Link::request` içindeki eksik cevaplardan anlaşılır.
- UDP `Link::request`, aynı gövdeyi her 250 ms'de yeni bir sayaçla yeniden gönderir; sunucu aynı id'ye çağrıyı iki kez çalıştırmadan tekrar cevap vermelidir (bu sunucunun işidir).
- Zaman aşımına uğrayan bir UDP isteği bağlantıyı canlı değil olarak işaretler; istemci yeni bir bağlantı açmalıdır.
- `Link::close`, okuyucu iş parçacığının geri çağrılarından kendini bekleyecek biçimde çağrılmamalıdır: bu durumda detach eder. Oradan `shutdown` kullanın.
- Etiketi tutmayan bir paket sessizce atılır, bu yüzden yanlış bir anahtar zaman aşımı gibi görünür.
- Sayaçlar: `counter_` yeniden gönderimler dahil her mühürlenen pakette yükselir; bir sayacı ya da nonce'u yeniden kullanmayın.
- `kem::generate("tls")` `nullopt` döndürür: `"tls"`, `supported` tarafından kabul edilir ama "ML-KEM yok, yalnızca TLS anahtarını kullan" anlamına gelir.
- `hybrid_exchange` sunucudan tam olarak 1120 bayt ister; başka her şey bir çözme (decode) hatasıdır.
- `verify_signature` zinciri serbest bırakır; picotls onu çağırdıktan sonra zinciri kullanmayın.
- Güvensiz mod zincir denetimini yalnızca yerel host'lar için atlar (`tls.cpp` içindeki `Config::insecure`), ama el sıkışmanın imzası yine yaprak anahtarla denetlenir.
- `Datagram::connect` IPv4'ü tercih eder; yalnızca IPv6 olan bir sunucu, yalnızca IPv4 adresi yoksa kullanılır.

## Nasıl değiştirilir

1. **Bir bağlantı şifresi ekle.** `link.cpp` içindeki `kCiphers`'a `{name, key_size}` ekleyin, yeni adı `Sealer` kurucusunda ve `seal`/`open` içinde ele alın. Sunucu da onu desteklemelidir (bkz. `PROTOCOL.md`).
2. **Bir ML-KEM seviyesi ya da yeni bir değişim ekle.** `kem.cpp` içindeki `kLevels`'a bir satır ekleyin (ve `mlkem/all.c` ile `mlkem/all.h` içine eşleşen bir include). `supported` ve `generate` onu adıyla alır.
3. **UDP boyutunu ya da yeniden gönderim süresini değiştir.** `link.cpp`'nin başındaki `kMaxDatagram` ve `kResendMs`'i düzenleyin. `kMaxDatagram`'ı yol MTU'sunun altında tutun. Sunucunun kendi sınırı vardır ve eşleşmelidir.
4. **HTTP sınırlarını değiştir.** `http.cpp`'nin başındaki `kMaxHead` ve `kMaxBody`'yi düzenleyin.
5. **Her HTTP çağrısına bir başlık ekle.** `Pool::send`'in başında oluşturulan string'e ekleyin ya da `Request::headers` içinde geçirin.
6. **Başka bir sertifika imza türüne izin ver.** Kimliğini `pico.cpp` içindeki `kSignatures`'a ve `verify_signature` içine bir case olarak ekleyin.
7. **Anahtar değişimi sırasını değiştir.** `pico.cpp` içindeki `key_exchanges`'i düzenleyin. Hibrit bilerek başta gelir.
8. **Bir platform soket ayarı ekle.** Onu `net.cpp` içindeki `Socket::connect`'e, o platform için bir `#if` içine koyun.
