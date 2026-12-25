# native-core — bölüm 5: TLS başlığı, WebSocket, WebTransport ve oda tel biçimi

## Bu bölüm nedir

Ansekai bir oyun backend'idir. Native SDK (`SDKs/native` içindeki C++ istemci kütüphanesi) bir Ansekai sunucusuyla konuşur. Sunucu birçoğundan biri olabilir: "main" kontrol sunucusudur, "node" oyun sunucularından biridir ve her oyun ömür boyu tek bir node üzerinde yaşar, bu node onun "home"udur (ev). "Room" (oda), bir sunucuda çalışan bir maçtır. "Module" (modül), backend'in bir özelliğidir (data, realtime, storage, rooms...). "Road" (yol; `road.hpp` içindeki `Road` sınıfı), açık kalan ve bir modülün çağrılarını taşıyan bir bağlantıdır.

Bu bölüm, baytları tele koyan dosyaları içerir:

- `tls.hpp`: TLS katmanını (bir soketin şifrelenmesi) tarif eden başlık. Kod, başka bir bölüme ait olan `tls.cpp` içindedir. Burada yalnızca arayüz belgelenir.
- `websocket.hpp` ve `websocket.cpp`: düz ya da TLS'li bir soketin üstünde çalışan, elle yazılmış bir WebSocket istemcisi (RFC 6455).
- `websocket_file.cpp`: aynı `Socket` sınıfının ikinci yarısı; dosyaları kendine ait kısa ömürlü bir WebSocket üzerinden taşır.
- `webtransport.hpp` ve `webtransport.cpp`: bir WebTransport istemcisi. WebTransport, QUIC (UDP) üzerindeki HTTP/3'tür. Tek bir güvenilir akış (stream) ve güvenilmez datagramlar sunar.
- `wire.cpp`: odaların konuştuğu ikili biçim (etiket + değer, varint'ler, float'lar, vektörler). Başlığı `wire.hpp` başka bir bölümdedir, ama `wire.cpp` onu uyguladığı için burada anlatılır.

Modül notu PROTOCOL.md'nin yazılı tel protokolü olduğunu ve "onu tutan bölümde" özetlenmesi gerektiğini söylediği için, "Baştan sona nasıl çalışır" bölümünün sonunda `PROTOCOL.md` özeti yer alır.

Tsunagi, sunucu tarafının io_uring ağ motorudur. Burada kullanılmaz: istemci düz soketleri (`net.hpp` içindeki `net::Socket`, `net::Datagram`) ve iki kütüphaneyi kullanır: Mbed TLS (WebSocket TLS'i için) ve ngtcp2 + nghttp3 + picotls (QUIC ve HTTP/3 için).

## Baştan sona nasıl çalışır

Bu bölümde iki yol vardır: `ws::Socket` ve `wt::Transport`. İkisi de `Road`'u uygular. Bilerek birbirine benzerler.

```
client.cpp (calls of a module)             rooms.cpp (a room)
        |                                        |
        v                                        v
  Road::call(method, params, token)        Room::attach(socket | transport)
        |                                        |
        v                                        v
  request(message)  --- id, write ---->  server        listen(push, lost, bytes)
        ^                                     |
        |   reader thread: read bytes ->  frames()/take()
        +---- reply with same id <------------+--> push(text) for events
                                                 --> bytes(packet) for binary room packets
```

WebSocket akışı:

1. `Socket::open` TCP soketini bağlar, URL `https` ise TLS el sıkışmasını yapar, rastgele bir `Sec-WebSocket-Key` ile bir HTTP `GET ... Upgrade: websocket` gönderir, yanıtı okur, `HTTP/1.1 101` olduğunu ve `Sec-WebSocket-Accept` değerinin SHA-1 + base64 kanıtıyla eşleştiğini denetler. Sonra `alive_` true olur.
2. `Socket::listen`, `read` çalıştıran bir okuyucu iş parçacığı (reader thread) başlatır.
3. Bir çağıran `call` ya da `request` kullanır. Bir id alır, `replies_` içine boş bir yuva koyar, maskelenmiş bir metin çerçevesi (text frame) yazar ve bir koşul değişkeni (condition variable) üzerinde bekler.
4. Okuyucu iş parçacığı baytları toplar, `frames` onları WebSocket çerçevelerine keser, `take` JSON metinlerini bekleyen çağırana (`id` taşıyorsa) ya da `push_`'a (`event` taşıyorsa) verir. İkili mesajlar `bytes_`'a gider.
5. `close` bir kapatma çerçevesi (kod 1000) gönderir, bekleyenleri uyandırır, okuyucuyu join eder, TLS'i ve soketi sıfırlar.

WebSocket üzerinden dosya akışı: `Socket::send_file` yepyeni bir `Socket` oluşturur, `/api/socket/file` adresini açar, başlığı (head) metin çerçevesi olarak, dosya baytlarını ikili çerçeveler olarak gönderir, sonra bir yanıt başlığını (metin) ve indirme baytlarını (ikili) okur. Hiçbir okuyucu iş parçacığı çalışmaz. Çağıranın kendi iş parçacığı her şeyi `pump` ile yapar.

WebTransport akışı:

1. `Transport::open` bir UDP soketi (`net::Datagram`) bağlar, QUIC bağlantısını kurar (`start_quic`), ilk paketleri yazar (`flush`), okuyucu iş parçacığını başlatır, sonra fazın (phase) `Open` ya da `Failed` olmasını bekler (en çok 4 saniye).
2. Okuyucu iş parçacığı (`read`) döngüde çalışır: bir UDP paketini ya da bir QUIC zamanlayıcısını bekler, paketleri `ngtcp2_conn_read_pkt`'a verir, zamanlayıcı süresinin dolmasını ele alır, `advance` çağırır (el sıkışma bitince HTTP/3'ü başlatır, sunucu 200 yanıtlayınca oturum akışını açar) ve `flush` çağırır (bekleyen her şeyi yazar), sonra gelenleri oyuna `deliver` eder.
3. El sıkışma bitince `start_h3` HTTP/3 katmanını oluşturur, kontrol ve QPACK akışlarını açar ve genişletilmiş bir CONNECT (`:protocol webtransport`) gönderir. Sunucu 200 yanıtlayınca `advance`, varint `0x41` ve CONNECT akış id'si ile başlayan tek bir çift yönlü akış açar. Güvenilir olan her şey bu akışa gider; her paket bir QUIC varint uzunluğuyla çerçevelenir.
4. Datagramlar "CONNECT akış id'si / 4" varint'iyle başlar.
5. Dosyalar kendi akışlarını alır (`Transport::file`): bir sıfır baytı, uzunluğuyla birlikte başlık, sonra baytlar. QUIC akış denetimi (flow control) iki tarafı da hızlandırıp yavaşlatır.

### PROTOCOL.md özeti

`PROTOCOL.md` ("İstemci protokolü", sürüm 1), her SDK'nın konuştuğu şeydir. Kısa hali:

- Bir çağrı, `data.set` gibi bir modül metodu artı parametrelerden oluşan bir JSON nesnesidir. HTTP üzerinde her metodun bir yolu vardır (örneğin `auth.login` POST `/api/players/login`, `data.*` `/api/data/<action>`; `realtime.*`, `plugins.call`, `storage.*`, `cache.*`, `rooms.*` de aynı biçimde). Her istek `X-Ansekai-Key` (oyun anahtarı, gizli değildir) taşır, oturum açıksa `Authorization: Bearer <token>` da taşır.
- Yanıtlar: 400'ün altındaki durum başarıdır. 400 ve üstü `{ "error": code, "retryAfter"? }` taşır. SDK'nın kendisi durum 0 hataları üretir: `network_error`, `timeout`, `certificate_error`, `tls_error`, `unknown_method`. `X-Ansekai-Protocol`, `X-Ansekai-Browser`, `X-Ansekai-Lane` başlıkları SDK'ya bir modülün hangi yolu istediğini söyler.
- Oturum: `register`, `login`, `guest`, `google` `{token, player, expiresAt}` yanıtlar. `not_signed_in` ya da `token_expired` cihazdaki oturumu sonlandırır.
- Home: `GET /api/network/home` oyunun home'unu döndürür; `{home}` ile `421` yönlendirir; eskimiş home'lar unutulur ve bir kez yeniden denenir.
- İçerik: `GET /api/content?language=...`, ETag / `If-None-Match` ile; 304, saklanan sürümün güncel olduğu anlamına gelir.
- WebSocket: `GET /api/socket?key=<game key>&module=<module>`. Mesajlar JSON metinleridir: çağrı `{id, method, params, token}`, yanıt `{id, reply:{status, body, protocol, lane}}`, push `{event, ...}`. İstemci çerçeveleri maskelenir. Realtime'da `realtime.subscribe`, `unsubscribe`, `ping` ve kaçırılan değişiklikler için `realtime.sync` vardır; kopan soketler 1 sn sonra yeniden açılır, bekleme jitter ile 30 sn'ye kadar ikiye katlanır.
- Odalar: HTTP üzerinden çağrılar (`rooms.match`, `current`, `cancel`, `create`, `list`, `regions`, `join`). `rooms.join` kısa ömürlü bir bilet (ticket) verir. Oda soketi `GET /api/socket?ticket=<ticket>` adresidir. Olaylar: `room.message`, `room.state`, `room.ping`, `room.closed`, `room.kicked`. İstemci türleri: `hello`, `message`, `pong`, `leave`.
- Odaların ikili biçimi: ilk bayt paket türüdür: `0x81` call, `0x82` input, `0x83` ack, `0x84` pong, `0x85` move, `0x91` reply, `0x92` event, `0x93` state, `0x94` ping, `0x95` snapshot. Değerler bir etiketle başlar: 0 nil, 1 false, 2 true, 3 int (zigzag varint), 4 float (f64), 5 text, 6 list, 7 map, 8 vector (üç f32). Little endian, derinlik en çok 32. JSON'da bir vektör `{"$v":[x,y,z]}` olarak yazılır. `wire.cpp`'nin uyguladığı şey budur.
- Senkronlanan nesneler (`sync.spawn`, `sync.despawn`, `sync.list`, olaylar `sync.spawned`, `sync.despawned`, `sync.correction`, `sync.authority`): oyuncu başına 8, oda başına 256 nesne sınırı, saniyede bir tam anlık görüntü (snapshot), düzeltmeler bir epoch'u yükseltir.
- TCP ve UDP "Self" paketleri: mühürlü (sealed) paketler (başlık sürümü 1, 16 baytlık oturum id'si, 8 baytlık sayaç; mühürlü tür, 4 baytlık id, gövde; 16 baytlık etiket), anahtar TLS üzerinden `/api/link/session` ya da `/api/rooms/link` ile gelir, üstüne isteğe bağlı ML-KEM, şifreler chacha20_poly1305 ve AES/ARIA GCM aileleri. Türler: 1 istek, 2 yanıt, 3 push, 4 probe, 5 probe back. TCP çerçeveleri uzunluk önekiyle gelir (4 bayt, en çok 16 KB); UDP'de paket başına bir datagram vardır, her 250 ms'de yeniden denenir, yaklaşık 1400 baytı aşan çağrılar HTTP üzerinden gider. Beş dakika boşta kalan oturumlar unutulur.
- WebTransport: `GET /api/link/webtransport` `{port, certificateHash}` verir. Oturum, `/api/webtransport?key=...&module=...` ya da `/api/rooms/webtransport?ticket=...` adresine genişletilmiş bir CONNECT'tir, ALPN `h3`. 4 saniye içinde oturum alamayan istemci WebSocket'e düşer. Tek bir çift yönlü akış varint `0x41` + CONNECT akış id'siyle başlar; paketler QUIC varint'leriyle uzunluk önekli gelir; datagramlar akış id'si / 4 ile başlar ve 1000 bayta kadar input, pong ve ack taşır. Sunucu sessiz bağlantıları 30 sn sonra bırakır; istemci her 10 sn'de keep-alive gönderir.
- TLS: sunucular üretimde `https`'tir; TCP/UDP anahtarları yalnızca TLS üzerinden çıkar; yerel geliştirmede `http` kullanılabilir.

## Dosyalar

### `src/tls.hpp` — TLS katmanının arayüzü

Yalnızca bir başlık. `ansekai::tls::Config`, `ansekai::tls::Session` ve `ansekai::tls::start`'ı bildirir. Kod `tls.cpp` içindedir (başka bir bölüm). `net.hpp` ve Mbed TLS başlıklarını içerir. Post-kuantum anahtar değişimi X25519MLKEM768 ile modern TLS 1.3'ü picotls yapar (bkz. `pico.hpp`); Mbed TLS, yalnızca TLS 1.2 konuşan sunucular için yedektir (fallback).

#### `class Config`

Bir istemcinin tüm TLS bağlantılarının paylaştığı şey: güvenilen kökler (roots) ve rastgele sayılar. Kopyalanamaz (kopya kurucu ve atama silinmiştir). İstemci sahiptir ve her `ws::Socket`, `wt::Transport` ve `tls::Session`'a const referansla verilir.

- `Config(const std::string &extra_pem, bool insecure, int timeout_ms)`: PEM biçimindeki ek kök sertifikalar, yerleşik olanlara ek olarak güvenilir sayılır. `insecure` her sertifikaya güvenir (yalnızca bu makinedeki bir sunucu için dikkate alınır, bkz. `insecure(host)`). `timeout_ms` el sıkışma/okuma zaman aşımıdır.
- `~Config()`: Mbed TLS nesnelerini serbest bırakır.
- `get()`: Mbed TLS oturumları oluşturmak için kullanılan `mbedtls_ssl_config`'i döndürür.
- `error()`: köklerin neden okunamadığı; okunabildiyse boştur.
- `roots()`: ayrıştırılmış güvenilir kökler; bir Mbed TLS bağlantısı dışında sertifika denetlemek için (`pico.cpp` içindeki picotls doğrulayıcısı bunu kullanır).
- `insecure(host)`: yalnızca güvensiz mod açıksa VE host bu makineyse true. Başka bir makinedeki home her zaman denetlenir.
- `timeout_ms()`: zaman aşımı.
- `take_ticket(server)`: "host ve port" için saklanan bir TLS oturum biletini (ticket) siler ve döndürür (yoksa boş string). Her bilet bir kez kullanılır. `pico.cpp` ve `webtransport.cpp` içinden `pico::remember` ile çağrılır.
- `keep_ticket(server, ticket, lifetime)`: sunucunun verdiği bir bileti saniye cinsinden ömrüyle saklar. `pico.cpp` içindeki picotls bilet geri çağrısından (callback) çağrılır.
- `remember_hybrid(known, changed)`, `knows_hybrid(server)`, `accept_group(server, host, hybrid)`: X25519MLKEM768 üzerinde bir kez anlaşmış ve bir daha asla onsuz kabul edilmeyen sunucular, bkz. bölüm 4.
- Özel (private): `entropy_`, `random_`, `roots_`, `config_`, `error_`, `insecure_`, `timeout_ms_`, bir iç `Ticket` struct'ı (veri ve bitiş zamanı) ve `tickets_mutex_` ile korunan `tickets_` (ikisi de `mutable`, böylece const metotlar bunları değiştirebilir), ayrıca `hybrid_mutex_` ile korunan `hybrid_` ve `hybrid_changed_`. Biletler iş parçacıkları arasında paylaşıldığı için mutex önemlidir.

#### `class Session`

Bir `net::Socket` üzerindeki tek bir TLS bağlantısı. Kopyalanamaz.

- `Session(config, socket)`: referansları tutar. `Config` ve `Socket`, oturumdan uzun yaşamalıdır.
- `~Session()`.
- `seal(message, out)`, `goodbye()`, `idle()`: bölüm 4'e bakın.
- `struct Wire`: Mbed TLS'in ağa nasıl ulaştığı, soket üzerinden ya da bir metnin içine.
- `handshake(host, port, error)`: anahtarları müzakere eder ve sertifikanın host'a ait olduğunu denetler. Önce TLS 1.3'ü (picotls) dener; yalnızca TLS 1.2 konuşan ve hibrit ile bilinmeyen bir sunucuda `classic_handshake` kullanır. `port`, aynı sunucu için saklanmış bir bilet bulmakta kullanılır. Başarısızsa false döner ve `error` içine bir hata kodu koyar.
- `stop_waiting()`: bundan sonra bir okuma asla bloklanmaz; orada bir şey yoksa `net::kTimeout` döner. Gereklidir, çünkü başka bir iş parçacığı (okuyucu iş parçacığı) soketi yoklar ve yalnızca veri hazır olunca okur. `ws::Socket::open`, yükseltmeden (upgrade) sonra bunu çağırır.
- `send(data, size)`: bir sayı ya da negatif bir sonuç döndürür.
- `receive(data, size)`: bir bayt sayısı ya da `net` sonuç kodlarından biri (`kTimeout`, kapandı, başarısız).
- `group()`: üzerinde anlaşılan anahtar değişimi, örneğin `X25519MLKEM768` ya da `TLS 1.2`.
- `resumed()`: bağlantı önceki bir biletle geri geldiyse true (sertifika gönderilmemiştir).
- `struct Modern`: ileri bildirim (forward declaration); picotls durumunu tutar (`tls.cpp` içinde tanımlıdır).
- Özel: `classic_handshake`, `config_`, `socket_`, `modern_` (unique_ptr), `context_` (Mbed TLS bağlamı), `classic_` (TLS 1.2 kullanılıyorsa true), `waiting_` (`stop_waiting`'e kadar true).

#### `void start()`

Mbed TLS'i süreç başına bir kez kurar (`std::call_once`): iş parçacığı kilitlerini (`mbedtls_threading_set_alt`) ve kriptosunu (`psa_crypto_init`). `kem.cpp` içinden ve `tls.cpp` içindeki `Config` kurucusundan çağrılır, yani normalde elle çağırmazsınız.

### `src/websocket.hpp` — WebSocket sınıfı

WebSocket konuşan bir `Road` olan `ansekai::ws::Socket`'i bildirir. `http.hpp` (`http::Url` için), `net.hpp`, `road.hpp`, `tls.hpp` dosyalarını içerir.

#### `class Socket : public Road`

Sunucuya bir WebSocket: çağrılar JSON metinleri olarak çıkar ve yanıtlarını bekler; değişiklikler kendiliğinden gelir. Kopyalanamaz.

Tür takma adları (type aliases):
- `Push`: `void(const std::string &text)`, sunucunun gönderdiği bir değişiklik (olay).
- `Lost`: `void()`, bağlantı bizim kapatmamız olmadan bitti.
- `Bytes`: `void(const std::string &bytes)`, bir ikili mesaj. Odalar ikili biçimlerini bunların içinde konuşur.

Genel (public) üyeler (her biri aşağıda `websocket.cpp` ve `websocket_file.cpp` içinde daha ayrıntılı açıklanır): kurucu, yıkıcı, `open`, `listen`, `protocol`, `call`, `request`, `send`, `alive`, `carries_files`, `file`, statik `send_file`, `close`, `shutdown`.

Bilmeye değer özel üyeler:
- `tls_`: paylaşılan `tls::Config`'e referans.
- `timeout_ms_`: çağrıların ve açılışların ne kadar bekleyeceği.
- `socket_`: TCP soketi (`net::Socket`).
- `session_`: TLS oturumu, düz `ws://` için null.
- `io_`: bir mutex, çünkü "TLS iki iş parçacığından aynı anda okuyup yazamaz". Her gönderme ve alma işlemini ve ayrıca rastgele maske üretecini korur.
- `alive_`, `stopping_`: atomik bayraklar.
- `reader_`: okuyucu iş parçacığı.
- `buffer_`: henüz tamamlanmamış çerçevelerin baytları. `message_`: birkaç çerçeveyle gelen bir mesaj. `binary_`: kısmi mesajın ikili olup olmadığı.
- `push_`, `lost_`, `bytes_`: `listen`'dan gelen geri çağrılar.
- `texts_`: dosya soketi tarafından kullanılır; ayarlıysa metin mesajları çağrı yanıtı sayılmak yerine buraya gider.
- `url_`: açıldığı URL (dosyalar için ikinci bir soket açarken kullanılır).
- `masks_`: `std::random_device` ile tohumlanan (seeded) `std::mt19937`; maskeler ve el sıkışma nonce'u için kullanılır.
- `waiting_mutex_`, `answered_` (koşul değişkeni), `replies_` (id'den isteğe bağlı JSON'a), `next_id_` (1'den başlar).
Bir gönderme ağı hiç beklemediği için: `outbox_` (`io_`'nun koruduğu bir `net::Outbox`) ağın almadıklarını tutar, `stop_` bir açılışın beklemelerini bitirir, `pongs_` `answers`'ın ping'lerine gelen cevapları sayar. Diğer açık üyeler: `offer`, `left`, `answers`.

### `src/websocket.cpp` — WebSocket istemcisi

Dosya düzeyi sabitler: opcode'lar `kText` 0x1, `kBinary` 0x2, `kClose` 0x8, `kPing` 0x9, `kPong` 0xA, `kContinue` 0x0; `kMaxMessage` 16 MiB; `kListenMs` 200 (okuyucunun durması gerekip gerekmediğine bakmak için ne sıklıkla uyandığı); `kGuid` RFC 6455'teki sihirli string.

#### `base64(data, size)` (anonim isim alanında)

Baytları Mbed TLS ile base64'e kodlar. `((size+2)/3)*4+1` karakter ayırır ve yazılan uzunluğa kırpar. El sıkışma nonce'u ve kabul kanıtı için kullanılır.

#### `accept_for(key)` (anonim isim alanında)

`key + kGuid`'in SHA-1'i, sonra base64. Sunucunun `Sec-WebSocket-Accept` içinde yanıtlaması gereken budur; gerçekten WebSocket konuştuğunun kanıtıdır.

#### `Socket::Socket(tls, timeout_ms, stop)`

Ayar referansını, zaman aşımını ve beklemelerinin `Stop`'unu saklar. Başka bir şey yapmaz; henüz bağlantı yok.

#### `Socket::~Socket()`

`close()` çağırır.

#### `Socket::open(url, target, error)`

Parametreler: bir `http::Url` (host, port, `secure`, `base` yol öneki) ve hedef (sorgulu yol, örneğin `/api/socket?key=...&module=data`). Başarıda true döner; başarısızlıkta `error` bir kod taşır.

Adımlar: `url_` kaydedilir; `socket_.connect` (hata net'ten gelir); secure ise `tls::Session` oluşturulur ve `handshake` yapılır; 16 rastgele bayt üretilip anahtar olarak base64'lenir; `Host` başlığı kurulur (IPv6 host'lar köşeli parantez içinde, port 443/80 değilse eklenir); yükseltme isteği gönderilir; `\r\n\r\n`'e kadar okunur (sınır 64 KB ve zaman aşımı; zaman aşımı `"timeout"`, diğer hatalar `"network_error"` verir); başlıktan sonraki fazla baytlar `buffer_` içinde tutulur (çerçeveler aynı okumada gelebilir). Durum satırı `HTTP/1.1 101` değilse gövde JSON olarak ayrıştırılır ve `error` string'i döndürülür (`invalid_key` gibi), yoksa `network_error`. Başlık küçük harfe çevrilir, `sec-websocket-accept:` aranır ve `accept_for(key)` ile karşılaştırılır; uyuşmazlık `network_error` verir. Son olarak `session_->stop_waiting()` ve `alive_ = true`.

Yan etkiler: bir soket açar, ağ G/Ç'si yapar, TLS başlatabilir. Okuyucu iş parçacığını başlatmaz.
Çağrıldığı yerler: `client.cpp` (modül soketleri, oda soketleri) ve `send_file`.
Tuzak: `masks_` rastgele üreteci burada kilitlenmez; başka iş parçacığı henüz çalışmadığı için sorun değildir.

#### `Socket::listen(push, lost, bytes)`

Geri çağrıları saklar ve `read` ile okuyucu iş parçacığını başlatır. `open`'dan sonra bir kez çağrılır. Bu olmazsa kimse okumaz ve `request` zaman aşımına uğrar.

#### `Socket::call(method, params, token, error)`

`{method, params}` oluşturur (params bir nesne olmalı, yoksa boş nesne), boş değilse `token` ekler ve `request` çağırır. `Road::call`'ı geçersiz kılar (override). `{status, body, protocol, lane}` yanıt nesnesini ya da `error` ile `nullopt` döndürür.

#### `Socket::request(message, error)`

Herhangi bir JSON mesajı gönderir ve aynı id'li cevabı bekler. `waiting_mutex_` altında bir id alır, `replies_`'e boş bir yuva koyar, `message["id"]`'yi kurar ve bir metin çerçevesi yazar. Sonra yuva dolana ya da `alive_` false olana kadar en çok `timeout_ms_` boyunca `answered_` üzerinde bekler. Sonuç: cevap; ya da `nullopt` ile `timeout` (bu arada hiçbir şey duyulmadıysa `silent_` de), `connection_lost` (soket, çerçeve gittikten sonra bitti, `left`'e bakın) ya da `network_error` (çerçeve hiç bütünüyle gitmedi).
Kenar: aynı anda çok istek yolda olabilir, her biri kendi id'sini bekler. `call` ve `rooms.cpp` (JSON kipindeki oda çağrıları) kullanır.

#### `Socket::protocol()`

`"websocket"` string'ini döndürür.

#### `Socket::alive()`

Atomik `alive_` bayrağını döndürür.

#### `Socket::send(payload, binary, end)`

Hiç cevap beklemeden bir mesaj gönderir, metin ya da ikili. Canlı değilse ya da soket koptuysa false. `end`, mesajın bu soketin gönderdiği her şeyin içinde bittiği yeri alır. Odalar çağrıları için kullanır.

#### `Socket::offer(payload, binary)`

Bir sonrakinin eskittiği şeyler için aynısı, girdiler, hareketler ve pong'lar gibi: ağ hiçbir şey almazken yalnızca en yeni 32'si bekler.

#### `Socket::withdraw(end)`

O yerde biten bir mesajı geri alır. Mesaj bütünüyle gittiyse false, sunucuda olabilir. Değilse bütün kuyruk atılır ve bu sokette artık hiçbir şey gitmez, böylece mesaj başka yoldan gidebilir.

#### `Socket::answers(wait_ms)`

Bir WebSocket ping'i ve pong'unu bekleme, sunucu ona kendiliğinden cevap verir.

#### `Socket::close()`

`stopping_` ayarlar. `alive_` true idiyse 1000 kodlu bir kapatma çerçevesi gönderir (`0x03 0xE8` baytları). Bekleyenleri `fail_waiting` ile uyandırır. Bir okuyucu iş parçacığı varsa: `close` okuyucu iş parçacığının kendisinden çağrılmışsa (bir geri çağrı soketi kapatıyorsa) iş parçacığını detach eder (bir iş parçacığı kendini join edemez); değilse join eder. Son olarak `io_` altında TLS oturumunu sıfırlar ve soketi kapatır. Birçok kez çağrılması güvenlidir. Yıkıcı tarafından çağrılır.
Hâlâ gitmesi gerekenler, soket kapanmadan önce yarım saniye alır (`Outbox::finish`), sonra TLS'in `goodbye`'ı.

#### `Socket::shutdown()`

`close` gibi ama okuyucuyu join etmeden ve hiçbir şeyi serbest bırakmadan: `stopping_` ayarlar, canlıysa kapatma çerçevesini gönderir, bekleyenleri uyandırır. Soketin kendi iş parçacığından çağrılması güvenlidir; `close()` yine de sonradan serbest bırakır. `rooms.cpp` içinden çağrılır.

#### `Socket::write(opcode, payload, end, offered)`

Tek bir maskeli çerçeve kurar: ilk bayt `0x80 | opcode` (her zaman son çerçeve; bu istemci bölmez), uzunluk 7 bit, ya da 126 + 2 bayt, ya da 127 + 8 bayt; sonra 4 baytlık rastgele maske (`masks_` paylaşıldığı için `io_` altında alınır), sonra maskeyle XOR'lanmış yük. İstemci çerçeveleri maskeli olmalıdır, yoksa sunucu reddeder. Çerçeve `io_` altında `Outbox`'a gider (atılabilecekler için `offered`) ve ağ şimdi aldığını alır. Asla beklemez, gerisini okuyucu gönderir. Soket koptuysa false.

#### `Socket::read()`

Okuyucu iş parçacığı. Durmadığı ve kopmadığı sürece döner: `socket_.ready(kListenMs)` kilidi tutmadan veri bekler (böylece diğerleri yazabilir), outbox'ta bir şey varken yazacak yeri de. Sonra `io_` altında bekleyeni göndermeyi sürdürür; bütün bir `timeout_ms_` boyunca hiçbir şey almayan ağ gitmiş sayılır, ondan önce gelen yine okunur. Var olan her şeyi 16 KB'lık parçalarla okur (TLS soketin gösterdiğinden fazlasını tutabilir, bu yüzden `net::kTimeout`'a kadar döner; başka pozitif olmayan her sonuç bağlantının koptuğu anlamına gelir) ve sunucunun duyulduğunu not eder. İlk tur beklemeden okur, çünkü çerçeveler yükseltme cevabıyla birlikte gelmiş olabilir. Sonra `hear()`; false kopma demektir. Sessiz bir oyunun sunucunun ping'leri için bir şey yapması gerekmez: bu iş parçacığı cevaplar. Çıkarken, durmayı biz istediysek yalnızca döner. Değilse: outbox atılır, böylece hiç gitmediği söylenen burada kalır, sonra `alive_ = false`, `fail_waiting()` ve `lost_` callback'i.

#### `Socket::hear()`
`frames()`'i çağırır. Bir mesajdan ya da geri çağrısından gelen istisna o mesajı düşürür ve arkasındaki çerçevelerle devam eder. Onu yalnızca okuyucu iş parçacığı kullanır: bir dosyanın soketi `frames()`'i kendisi çağırır, orada kaybolan bir mesaj dosyada bir delik olurdu, bu yüzden istisna çağrıyı bitirir.

#### `Socket::frames()`

`buffer_` içinden tam çerçeveleri keser. Sunucu kapattıysa ya da kuralları bozduysa false döner. Her çerçeve için: FIN, opcode, maske biti, uzunluk okunur (126 = 2 bayt daha, 127 = 8 bayt daha); tampon çok kısaysa true döner ve daha fazla bayt bekler. Sunucudan gelen maskeli bir çerçeve ya da 16 MiB üstü bir boyut false döndürür. Sonra yük tampondan silinir ve işlenir:

- Close: false döner.
- Ping: aynı yükü taşıyan `kPong` ile yanıtlanır.
- Pong: say ve `answers` içinde bekleyeni uyandır.
- Metin, ikili ya da continue olmayan her opcode: false döner.
- Metin/ikili yeni bir mesaj başlatır ve `binary_` ayarlar; continue çerçeveleri ekler. Tüm mesaj sınırı 16 MiB'dir.
- FIN biti ayarlıysa: ikili mesaj `bytes_`'a gider (ayarlıysa); metin mesajı `texts_` ayarlıysa oraya (dosya soketleri), değilse `take`'e gider.

Not: `bytes_` geri çağrısı olmayan bir ikili mesaj sessizce atılır.

#### `Socket::take(text)`

JSON'u ayrıştırır (geçersiz ya da nesne olmayan yok sayılır). `event` taşıyan bir mesaj `push_`'a gider. İşaretsiz bir `id` taşıyan mesaj, `replies_` içindeki bekleyen yuvayı `message["reply"]` ile (ya da boş bir nesneyle) doldurur ve tüm bekleyenleri uyandırır. Kimsenin beklemediği (zaten zaman aşımına uğramış) bir id'nin yanıtı atılır.

#### `Socket::fail_waiting()`

`waiting_mutex_`'i kilitler ve `answered_`'ı bildirir (notify). Kilitleme bilerek yapılır: bekleyen, koşulunda `alive_`'a bakar ve kilit, uyandırmanın kaçırılmasını önler.

### `src/websocket_file.cpp` — kendi WebSocket'inde dosyalar

`ansekai::ws::Socket`'in devamı. Bir dosya asla çağrı soketini paylaşmaz, böylece büyük baytlar çağrıları geciktirmez. Sabitler: `kFilePiece` 16 KiB (sunucu bu boyuta kadar mesaj alır), `kFileWaitMs` 200 (bir okumanın ne kadar bekleyeceği), `kText`, `kBinary`. (Bunlar, `websocket.cpp` içindeki aynı adların dosyaya özel kopyalarıdır.)

#### `Socket::carries_files()`

True döndürür. `Road` taban sınıfı, dosyaların bunu kullanıp kullanamayacağını söyler.

#### `Socket::file(move, error)`

`Road::file`'ı geçersiz kılar. Statik `send_file`'ı bu soketin TLS config'i, zaman aşımı ve URL'siyle çağırır. Yani bir dosya her seferinde yeni bir soket açar.

#### `Socket::send_file(tls, timeout_ms, url, move, error)` (statik)

Yepyeni bir `Socket` yapar, `/api/socket/file` adresini açar, `move_file` çalıştırır, kapatır, yanıtı döndürür (başarısızlıkta `nullopt` artı `error`). Mevcut bir çağrı soketi olmadan kullanılabilir. `client.cpp` içinden çağrılır (yükleme ve indirme, bir yol için yapılan denemeler arasında).
Beklemeleri hareketin `stop`'uyla biter. Açılamayan bir soket `network_error` verir, dosyanın baytları hiç gitmemiştir.

#### `Socket::move_file(move, answer_ms, error)`

Hepsi çağıranın iş parçacığında; okuyucu iş parçacığı yok. `FileMove` (`road.hpp` içinden) şunlara sahiptir: `head` (metodu `upload` ya da `download` olan, key, token, size... içeren JSON metni), `body` (yükleme için okunacak bir `http::Source`), `sink` (indirme baytlarını alır; false yazma hatası demektir), `progress` (false, `aborted` ile durdurur).

1. `texts_` (yanıt başlığını `reply` içine ayrıştırır, `length` okur) ve `bytes_` (`got`'u sayar, `sink` çağırır, sonra `progress`; `broke` ve `error`'u `write_failed` ya da `aborted` yapar) kurulur.
2. Bir ping gönderilir ve pong'u en çok `answer_ms` beklenir, gelmezse `no_answer`. Bir indirmenin başlığı ping'le birlikte gider, hiçbir şeyi değiştirmez ve fazladan bir gidiş dönüşe mal olmaz. Bir yüklemenin başlığı pong'u bekler: ağın yuttuğu bir yükleme zaten bir dosya olmuş olabilir ve başka yoldan gidemezdi. Başarısızlık `network_error`'dır.
3. Bir gövde varsa döngü: kaynaktan 16 KiB'a kadar okur, bir ikili çerçeve yazar, ilerlemeyi bildirir, sonra sunucunun zaten yanıt verip vermediğine bakmak için `pump(0)`. Döngü, yanıt erken geldiğinde (dosya çok büyük gibi bir ret; böylece kalanı evde kalır) ya da `pump(0)` sunucunun kapattığını söylediğinde durur. Kaynak 0 ya da daha azını döndürürse `read_failed`.
4. Sonra yanıtı ve indirme baytlarını bekler: yanıt yokken ya da `got < length` iken `pump(200)` kullanarak döner. Son süre (deadline) "sessizliğe" dayanır: bayt geldikçe yenilenir. Başarısızlık `timeout` ya da `network_error` verir.
5. Yanıt başlığını döndürür, `broke` ise `nullopt`.

Uç durum: JSON nesnesi olmayan bir başlık boş nesneye dönüşür, yani `length` 0 olur.
Her parçadan sonra ağ onu alana kadar bekler (`sent_on`, okumayı sürdürür, böylece erken bir cevap duyulur); bütün zaman aşımı boyunca hiçbir şey almayan ağ ya da ortada kapatan sunucu `network_error`'dur: sunucuda dosya yoktur. Son bayt gittikten sonra cevapsız bir bitiş `connection_lost` ya da `timeout`'tur, dosya orada olabilir.

#### `Socket::pump(wait_ms)`

Okunabilir veri için en çok `wait_ms` bekler (negatif dönüş kapandı demektir, false). `io_` altında mevcut her şeyi `buffer_` içine okur, sonra `frames()` çağırır. `frames() && open` döndürür; yanıttan sonra gelen kapanış bir dosyanın sonudur, bu yüzden önce çerçeveler alınır. Dikkat: bir TLS oturumu varsa soket hazır göstermese bile okur (TLS bayt tutuyor olabilir).
Outbox'ta bekleyeni de göndermeyi sürdürür.

### `src/webtransport.hpp` — WebTransport sınıfı

HTTP/3 ve QUIC üzerinde bir `Road` olan `ansekai::wt::Transport`'u bildirir. En üstteki yorum: ulaşması gereken şeyler için iki yönlü tek akış, kaybolabilecek şeyler için datagramlar. Akıştaki bir paket QUIC varint'i olarak uzunluğuyla başlar; bir datagram oturum id'sinin dörtte biriyle başlar.

#### `class Transport : public Road`

Kopyalanamaz. `Push`, `Lost`, `Bytes` takma adları WebSocket'tekiyle aynıdır (`Bytes` için paket 0x80'den bir baytla başlar). Genel: kurucu, yıkıcı, `open(host, port, target, error)`, `listen`, `protocol`, `alive`, `call`, `request`, `carries_files`, `file`, `send`, `send_datagram`, `close`, `shutdown`, `group`, `resumed` ve `struct State` (ileri bildirim, `.cpp` içinde tanımlı; böylece QUIC başlıkları bu başlığın dışında kalır).

Özel: `read`, `deliver`, `take`, `lose`, `tls_`, `timeout_ms_`, `state_` (unique_ptr<State>), `alive_`, `stopping_`, `reader_`, `listen_mutex_` (geri çağrıları ve `listening_`'i korur), `listening_`, `push_`, `lost_`, `bytes_` ve WebSocket'tekiyle aynı `waiting_mutex_` / `answered_` / `replies_` / `next_id_`.
Ayrıca `answers(wait_ms)`, `withdraw(end)` ve bir açılışın beklemesini bitiren `stop_`.

### `src/webtransport.cpp` — QUIC ve HTTP/3 istemcisi

ngtcp2 (QUIC), nghttp3 (HTTP/3), Mbed TLS kriptolu picotls (QUIC içinde TLS 1.3) ve rastgele sayılar için PSA kullanır. `pico.hpp` (başka bir bölüm) sertifika doğrulayıcısını, bilet deposunu, `configure`, `remember`, `numeric`, `group_name`'i sağlar.

Dosya düzeyi sabitler: aşağıdaki tabloya bakın.

#### `now_ns()`, `random_bytes()` (anonim isim alanında)

`now_ns`, steady-clock nanosaniyelerini `ngtcp2_tstamp` olarak döndürür. `random_bytes` bir tamponu `psa_generate_random` ile doldurur ve başarısız olursa false döndürür; bağlantı kimlikleri ve sıfırlama token'ları o zaman bağlantıyı bitirir. İkisi de QUIC geri çağrılarının her yerinde kullanılır.

#### `put_varint(out, value)`

Bir QUIC varint'i ekler: 1, 2, 4 ya da 8 bayt; ilk baytın üst iki biti uzunluğu söyler (00, 01, 10, 11). `wire.cpp`'nin LEB128 varint'i ile aynı değildir.

#### `take_varint(data, position, value)`

`position` konumunda bir QUIC varint'i okur ve konumu ilerletir. Baytların hepsi henüz orada değilse false döner (hiçbir şey değişmez).

#### `struct Outgoing`

Bir akışa verilen, sunucu onaylayana (ack) kadar tutulan baytlar. Sebep: QUIC gönderdiği şeye işaretçiler tutar ve kayıptan sonra oradan yeniden gönderir, bu yüzden baytlar asla yer değiştirmemelidir. Yerlerinde kalan parçalardan (chunk) oluşan bir `deque` içinde yaşarlar; yalnızca son parça büyüyebilir, o da yalnızca QUIC ondan henüz hiçbir şey almamışken.
- Alanlar: `chunks`, `base` (ilk parçanın ilk baytının akış ofseti), `size`, `written` (`base`'ten itibaren QUIC'e verilen baytlar), `blocked` (akış denetimi bekle diyor), `fin`, `fin_written`.
- `append(bytes)`: bayt ekler (boşları yok sayar). QUIC son parçadan henüz hiçbir şey almadıysa (`written <= size - back.size()`) onu uzatır, yoksa yeni bir parça başlatır.
- `prepend(bytes)`: her şeyin önüne koyar; yalnızca QUIC'in elinde hiçbir şey yokken güvenlidir. `0x41` + oturum id'si başlığı için kullanılır.
- `unsent()`: henüz QUIC'e verilmemiş baytlar.
- `waiting()`: yazılmayı bekleyen bayt ya da FIN.
- `next()`: QUIC için, tek bir parçadan, sonraki baytların görünümü.
- `wrote(count)`: `written`'ı ilerletir; tüm baytlar artı FIN gittiğinde `fin_written` ayarlar.
- `acked(offset, length)`: tamamen onaylanmış ve tamamen yazılmış parçaları serbest bırakır.

#### `struct FileStream`

Kendi akışındaki bir dosya: `out` (Outgoing), `in` (alınan, henüz teslim alınmamış baytlar), `ended` (sunucu kendi tarafını bitirdi ya da sıfırladı), `closed` (QUIC akışı bıraktı), `finished` (çağıran işini bitirdi). Kayıt yalnızca hem `closed` hem `finished` true olduğunda silinir.

#### `struct Transport::State`

Tüm QUIC durumu, tek bir mutex'in arkasında (`mutex`: "QUIC ve HTTP/3'ün her şeyi; okuyucu ve yazıcılar sırayla çalışır"). Alanlar: UDP `socket` (`net::Datagram`), yerel ve uzak adresler, `conn` (ngtcp2), `h3` (nghttp3), picotls `context`, `verifier`, `crypto`, `tickets`, `ticket` (önceki bir oturum bileti), `extensions` (iki elemanlı dizi; taşıma parametreleri ilkine girer, ikincisi listeyi bitirir), `ref` (conn ref), `authority`, `target`, `changed` (koşul değişkeni), `phase`, `error`, `status` (CONNECT yanıtı), `answered`, `session` (CONNECT akış id'si, başta -1), `stream` (güvenilir akış id'si), `out`, `files`, `datagrams` (her birinin önünde zaten oturum dörtte biri vardır), `in` (kısmi akış paketleri), `arrived` (oyun için tam paketler, kilidin dışında teslim edilir).

`enum class Phase`: `Handshake`, `Connecting` (CONNECT yanıtını bekler), `Open`, `Failed`.

- `~State()`: önce h3'ü, sonra conn'u siler, sonra picotls oturumunun yapılandırmasını kaldırır ve serbest bırakır. Sıra önemlidir.
- `path()`: yerel ve uzaktan bir `ngtcp2_path` kurar.
- `fail(why)`: yalnızca bir kez; hatayı ayarlar (zaten Open ise `network_error`, değilse `why`), fazı `Failed` yapar, herkesi uyandırır.

#### `take_stream(state, data, size)`

Baytları `state.in`'e ekler, sonra tam paketleri (QUIC varint uzunluğu + yük) `state.arrived` içine keser. 16 MiB'ın üstündeki bir uzunluk oturumu başarısız kılar; `in`'in 16 MiB + 8'in üstüne büyümesi de öyle. Kısmi paketler daha fazla bayt bekler.

#### HTTP/3 geri çağrıları

- `h3_recv_header`: CONNECT akışı için `:status`'u `state.status` içinde int olarak saklar.
- `h3_end_headers`: CONNECT akışının başlıkları bitince `state.answered` ayarlar.
- `h3_recv_data`: CONNECT akışındaki kapsüller (capsule; örneğin oturum kapatma) okunmaz; yalnızca akış denetimi payını geri verir (`ngtcp2_conn_extend_max_stream_offset`, `extend_max_offset`). "Sonu yeterince şey söyler."
- `h3_deferred_consume`: aynısı, sonradan tüketilen baytlar için.
- `h3_stop_sending` ve `h3_reset_stream`: nghttp3'ün isteklerini QUIC'e yansıtır (`ngtcp2_conn_shutdown_stream_read` / `_write`).
- `h3_rand`: nghttp3 için rastgele baytlar.
- `h3_never`: CONNECT isteğinin veri okuyucusu; sonsuza kadar `NGHTTP3_ERR_WOULDBLOCK` döndürür, böylece CONNECT gövdesi asla bitmez ve oturum açık kalır.
- `header(name, value)`: verilen görünümleri (view) gösteren bir `nghttp3_nv` kurar (submit'e kadar yaşamaları gerekir).

#### `start_h3(state)`

QUIC el sıkışmasından sonra çağrılır. nghttp3 istemcisini geri çağrılar ve ayarlarla oluşturur (QPACK tablo kapasitesi 0, engellenen akış yok, `h3_datagram = 1`), üç tek yönlü akış açar (kontrol, QPACK kodlayıcı, çözücü) ve bağlar, `state.session` olarak bir çift yönlü akış açar ve `:method CONNECT`, `:protocol webtransport`, `:scheme https`, `:authority`, `:path` (hedef) ve `sec-webtransport-http3-draft02: 1` başlıklarıyla genişletilmiş bir CONNECT gönderir. Fazı `Connecting` yapar. Herhangi bir adım başarısız olursa false döner.

#### QUIC geri çağrıları

- `get_conn(ref)`: bağlantıyı kripto kütüphanesine verir.
- `quic_recv_stream_data`: akış baytları. Güvenilir akış için: payı geri verir ve `take_stream`. Bir dosya akışı için: `in`'e ekler, FIN'de `ended` ayarlar, yalnızca bağlantı penceresini genişletir (akış penceresi, çağıran baytları alınca geri verilir), bekleyen çağıranı uyandırır. Diğerleri nghttp3'e geçirilir (`nghttp3_conn_read_stream2`); negatif sonuç `NGTCP2_ERR_CALLBACK_FAILURE`'dır.
- `quic_acked`: sunucu baytları onayladı. Güvenilir akışın ya da bir dosyanın parçalarını serbest bırakır; aksi halde nghttp3'e söyler (`nghttp3_conn_add_ack_offset`).
- `quic_stream_close`: oturum ya da güvenilir akış kapanırsa oturum başarısız olur (`network_error`). Bir dosya akışı `closed` ve `ended` olarak işaretlenir, çağıran `finished` ise silinir. Diğerleri nghttp3'e söylenir (`nghttp3_conn_close_stream`), `STREAM_NOT_FOUND` yok sayılır.
- `quic_stream_reset`: bir dosya akışı ended işaretlenir; diğerleri `nghttp3_conn_shutdown_stream_read`'e gider.
- `quic_extend_max_stream_data`: sunucu akış denetimi penceresini yükseltti; güvenilir akışta ya da dosya akışında `blocked`'i temizler, yoksa nghttp3 akışının engelini kaldırır.
- `quic_recv_datagram`: varint dörtte birini okur; `session / 4`'e eşitse geri kalanı `arrived`'a gider. Başka bir oturumun datagramları yok sayılır.
- `quic_rand`: QUIC için rastgele baytlar.
- `quic_new_cid`: yeni bir bağlantı id'si ve durumsuz sıfırlama belirteci (stateless reset token) üretir, ikisi de rastgele.

#### `start_quic(state, tls, host, port)`

QUIC istemcisini kurar. Kripto geri çağrılarını ngtcp2 picotls yardımcılarına, akış geri çağrılarını yukarıdakilere ayarlar; rastgele 18 baytlık bağlantı id'leri, UDP yük boyutu 1452, taşıma parametreleri (akış pencereleri 1 MiB, bağlantı penceresi 4 MiB, sunucunun açacağı çift yönlü akış sıfır, kendi kontrol ve QPACK akışları için üç tek yönlü, boşta kalma zaman aşımı 30 sn, en büyük datagram çerçevesi 65535), keep-alive 10 sn. Sonra picotls: `pico::configure` (doğrulayıcı ve gruplar), `pico::remember` (`quic://host:port` için bir bilet bulur), `ngtcp2_crypto_picotls_configure_client_context`, ptls istemcisini oluşturur, bağlantıya bağlar, ALPN listesini `h3` yapar, varsa kaydedilmiş bileti ayarlar, host sayısal bir adres değilse SNI adını ayarlar ("Bir adres asla ad olarak gitmez"). Erken veri (early data) bilerek kullanılmaz: yoldaki biri tarafından yeniden gönderilen bir çağrı iki kez çalışmamalıdır. Herhangi bir adım başarısız olursa false döner.

#### `flush(state)`

Bekleyen her şeyi yazar, en çok 1024 tur. Her tur bir kaynağı şu sırayla seçer: HTTP/3 (nghttp3 `writev_stream`, yalnızca bağlantı akış denetiminde yer varken); sonra güvenilir akış `state.out` (böylece bir dosya bir çağrıyı asla bekletmez); sonra bir dosya akışı; sonra hiçbir akışın işi yoksa ve faz Open ise bir datagram. Bir UDP paketi kurmak için `ngtcp2_conn_writev_stream` (ya da `writev_datagram`) çağırır ve `state.socket.send` ile gönderir. Sonuçları ele alır: `WRITE_MORE` devam eder; `STREAM_DATA_BLOCKED` akışı blocked işaretler; `STREAM_SHUT_WR` nghttp3 akışını kapatır; tek pakete sığmayan bir datagram kaybolmuş datagram gibi atılır (`INVALID_ARGUMENT`). Sıfır bayt yazılması her şeyin bittiği anlamına gelir, true döner. Ağır bir hata false döndürür. `state.mutex` tutulurken çağrılmalıdır. `open`, `read`, `send`, `send_datagram`, `file` tarafından çağrılır.

#### `advance(state)`

Paketler geldikten sonra: el sıkışma bittiyse ve faz hâlâ `Handshake` ise, müzakere edilen ALPN'nin `h3` olduğunu denetler ve `start_h3` çalıştırır; başarısızlık `network_error` ayarlar. Faz `Connecting` ise ve yanıt geldiyse: 200 olmayan bir durum `invalid_ticket` (401), `not_found` (404), `server_busy` (503) ya da `network_error` ile başarısız olur; aksi halde `state.stream` olarak bir çift yönlü akış açar, başlığı (varint `0x41`, varint oturum id'si) `out`'unun önüne ekler, fazı `Open` yapar ve `open`'ı uyandırır.

#### `Transport::Transport(tls, timeout_ms)` / `~Transport()`

Kurucu `State`'i ayırır; yıkıcı `close()` çağırır.

#### `Transport::open(host, port, target, error)`

UDP soketini bağlar (en çok `min(timeout, 4000)` ms bekleyerek), yerel ve uzak adresleri `State` içine kopyalar (boş ya da aşırı büyük bir adres `network_error`'dır), `authority` (IPv6 köşeli parantezli artı port) ve `target` kurar, sonra mutex altında `start_quic` ve `flush` yapar. Okuyucu iş parçacığını başlatır, Open ya da Failed için en çok `min(timeout, 4000)` ms bekler. Open: `alive_ = true`, true döner. Aksi halde hata, state hatası ya da `timeout`'tur ve `close()` çağırır. 4 sn sınırı "bir tarayıcıdakiyle aynı bekleme"dir: UDP'yi engelleyen bir ağda istemci bundan sonra WebSocket'i alır. `client.cpp` içinden çağrılır (`open_webtransport`).
Geçmiş bir `Stop` beklemeyi erken bitirir.

#### `Transport::read()`

Okuyucu iş parçacığı. Her döngüde: ne kadar uyuyacağını hesaplar (QUIC zamanlayıcısına kadar, en çok 20 ms: "başka bir iş parçacığının yazması bir zamanlayıcıyı kaydırmış olabilir"), `socket.receive`; mutex altında her paketi `ngtcp2_conn_read_pkt`'a verir, süre dolumunu ele alır, `advance`, `flush` yapar ve `Failed` olup olmadığına bakar. Başarısızlıkta `state.fail` çağırır. Kilit bırakıldıktan sonra `deliver()` çağırır. Döngü bittiğinde ve `alive_` true idiyse ve durdurulmuyorsa `lose()` çağırır (bitiren oyun değil, sunucu ya da ağdır).

#### `Transport::deliver()`

`listen_mutex_` altında; `listen` çalışana kadar hiçbir şey yapmaz ("listen'i bekler"). `state.arrived`'ı state mutex'i altında dışarı takas eder (swap), sonra geri çağrıları onun dışında çağırır: ilk baytı 0x80 ya da daha büyük olan bir paket `bytes_`'a gider; geri kalan her şey JSON metnidir ve `take`'e gider. Bir istisna yalnızca o paketi düşürür. Geri çağrıları state kilidi dışında çağırmak, bir geri çağrı `send` çağırdığında kilitlenmeleri (deadlock) önler.

#### `Transport::listen(push, lost, bytes)`

Geri çağrıları saklar, `listening_` ayarlar, sonra `deliver()` çağırır, böylece erken gelen paketler kaybolmaz.

#### `Transport::protocol()` / `alive()`

`"webtransport"` ve atomik bayrak.

#### `Transport::call(...)`, `Transport::request(...)`

WebSocket ile aynı: `call` mesajı kurar, `request` bir id alır, `send(message.dump())`, cevabı bekler (`wait_ms`, 0 olağan süredir), başarısızlıkta `timeout`, `connection_lost` ya da `network_error`. Tek bir paketin bile gelmediği bir zaman aşımı road'u `stale` yapar.

#### `Transport::answers(wait_ms)`, `Transport::withdraw(end)`

`answers` `[]` gönderir, bir liste çağrı değildir ve her cevap yeter. Cevap bir çağrının adını vermez (`"id": null`), bu yüzden cevaplar bir WebSocket'in pong'ları gibi sayılır (`heard_questions_`): aynı anda soran iş parçacıklarının hepsi onu duyar. `withdraw`, akışta bir yere kadar olan baytlar en az bir kez QUIC'e verildiyse false'tur; değilse oturum biter ve başka bir şey yazmaz, böylece çağrı başka yoldan gidebilir.

#### `Transport::send(packet)`

Paketi çerçeveler (QUIC varint uzunluğu + baytlar) ve mutex altında: canlı değilse, Open değilse ya da gönderilmemiş baytlar + bu paket 16 MiB'ı aşacaksa başarısız olur ("okumayı bırakmış bir sunucu bir WebSocket'in tutacağından fazlasını tutmaz"). `state.out`'a ekler ve `flush` yapar; flush başarısızlığı oturumu başarısız kılar. JSON mesajları ve büyük oda paketleri için kullanılır.
`end`, paketin akışta bittiği yeri alır.

#### `Transport::carries_files()` / `Transport::file(move, error)`

True. `file` yeni bir çift yönlü QUIC akışı açar (yalnızca Open ise), başlığı kuyruğa koyar: `0x41`, oturum id'si, bir sıfır baytı, varint olarak başlık uzunluğu, sonra başlık JSON'u. Yükleme: `kFilePiece` (64 KiB) parçaları okuyarak döner, ama yalnızca `file.out.size < kFileAhead` (1 MiB onaylanmamış bayt) iken, her seferinde 20 ms `changed` üzerinde bekler; sunucu akışı bitirdiyse (bir ret) göndermeyi erken bırakır; son parçaya FIN koyar; ilerlemeyi bildirir. İndirme ya da yanıt: akışı okur, başlığı biriktirir (varint uzunluğu + JSON), `reply` içine ayrıştırır (`length` = beklenen indirme baytları), sonra sonraki baytları `sink` ve `progress`'e geçirir. Çağıran baytları aldıkça `ngtcp2_conn_extend_max_stream_offset` ile akış denetimi payını geri verir. Sunucu kendi tarafını bitirdiğinde biter; `got < length` ya da yanıt yoksa `network_error`; `got > length` `network_error`; alınan her baytta yenilenen bir son süre `timeout` verir.

Lambdalar: `finish(stop)` akışı finished işaretler ve QUIC kapatmadıysa `kFileStopped` (0x10c, H3_REQUEST_CANCELLED) durdurma kodunu ya iki yöne (`stop`) ya da yalnızca yazma tarafına gönderir; `closed` ise kaydı siler. `failed(why)` `error` ayarlar, `finish(true)` çağırır, `nullopt` döndürür.

Hatalar: `network_error`, `read_failed`, `write_failed`, `aborted`, `timeout`.
Her bekleme hareketin `stop`'una ve oturumun aşamasına bakar, `close` ve `shutdown` onu `Failed` yapar. Bir yüklemeden bütün zaman aşımı boyunca hiçbir şey almayan sunucu onu bitirir. Bir yükleme için `failed` iki sonu ayırır: son baytı QUIC'e verilmeden önce sunucuda dosya yoktur (`network_error`), sonrasında dosya orada olabilir (`connection_lost` ya da `timeout`).

#### `Transport::send_datagram(packet)`

1000 baytı aşan bir paket onun yerine `send` (akış) ile gider. Aksi halde `session / 4` varint'ini öne ekler, `state.datagrams` içine kuyruğa koyar, flush yapar. Open değilse false döner. Bir datagram kaybolabilir; işi budur. `rooms.cpp` içinden input, pong ve ack için çağrılır.
Ağ hiçbir şey almazken yalnızca en yeni 32 datagram bekler, akışta gönderilecek 256 KiB'dan fazlası varken büyük bir girdi atılır.

#### `Transport::take(text)`

WebSocket ile aynı mantık: olaylar `push_`'a gider, yanıtlar `replies_`'ı doldurur ve bekleyenleri uyandırır.

#### `Transport::lose()`

Bekleyenleri uyandırır, sonra `lost_`'u çağırır (`listen_mutex_` altında kopyalanır, onun dışında çağrılır).

#### `Transport::resumed()` / `Transport::group()`

Mutex altında: `resumed` `ptls_is_psk_handshake` döndürür; `group` müzakere edilen anahtar değişimi adını `pico::group_name` ile döndürür (oturum yoksa boş string).

#### `Transport::shutdown()`

`stopping_`'i ve `alive_ = false`'u kurar, bekleyen bir dosyanın bitmesi için oturumu başarısız işaretler, bekleyenleri uyandırır. Bekleme yok, kapanış paketi yok. Okuyucu iş parçacığından güvenlidir.

#### `Transport::close()`

`stopping_` ayarlar. El sıkışma bittiyse ve bağlantı zaten kapanmıyorsa, uygulama hatası `H3_NO_ERROR` ile bir QUIC CONNECTION_CLOSE yazar ve gönderir, böylece sunucu hemen unutur. Sonra `alive_ = false` yapar, bekleyenleri uyandırır, okuyucudan çağrılmadıysa onu join eder. Yıkıcı tarafından çağrılır.
Oturumu da başarısız işaretler, böylece bekleyen bir dosya biter.

### `src/wire.cpp` — odaların ikili biçimi

`wire.hpp` içinde bildirilen `ansekai::wire::Writer`, `Reader` ve `is_vector`'ü uygular. `wire.hpp` ayrıca paket türü sabitlerini tanımlar (`kCall` 0x81, `kInput` 0x82, `kAck` 0x83, `kPong` 0x84, `kMove` 0x85, `kReply` 0x91, `kEvent` 0x92, `kState` 0x93, `kPing` 0x94, `kSync` 0x95) ve bir paket biçimi bozduğunda fırlatılan `struct Broken : std::runtime_error`'ı tanımlar. "Sunucununki ve Web SDK'nınkiyle aynıdır."

Dosya sabitleri: değer etiketleri `kNil` 0, `kFalse` 1, `kTrue` 2, `kInt` 3, `kFloat` 4, `kText` 5, `kList` 6, `kMap` 7, `kVector` 8; `kMaxDepth` 32; `kMaxExact` 9007199254740991 (2^53-1, bir double'ın tutabildiği en büyük tam sayı; "Luau'da başka sayı yoktur").

#### `little<Number>(value)` ve `from_little<Number>(data)` (anonim isim alanında)

Bir float ya da double'ı `memcpy` ile little-endian baytlara çevirir ve geri alır. Big-endian bir CPU'da (`std::endian::native == big`) baytlar ters çevrilir. Tel kuralı little endian'dır.

#### `is_vector(value)`

JSON, tek anahtarı `$v` olan ve değeri tam olarak üç sayılık bir dizi olan bir nesne ise true. JSON'un 3B bir vektörü bu şekilde adlandırır. `Writer::value` tarafından kullanılır.

#### `Writer`

Bir bayt string'i kurar. Tüm metotlar `*this` döndürür, böylece zincirlenebilir: `writer.byte(wire::kCall).varint(id).text(type).value(data)` (`rooms.cpp`'nin yaptığı gibi).
- `byte(value)`: bir bayt ekler.
- `varint(value)`: LEB128: bayt başına 7 bit, düşük bitler önce, son bayt dışındakilerin hepsinde yüksek bit ayarlı.
- `f32(value)`, `f64(value)`: little-endian float'lar.
- `text(value)`: varint uzunluk, sonra ham baytlar (kodlama denetimi yok).
- `value(json, depth = 0)`: bir JSON değerini etiketle yazar. 32'nin üstündeki derinlik `Broken` fırlatır. Kurallar: null etiket 0; boolean'lar etiket 1 ya da 2; işaretli tam sayılar ±(2^53-1) içindeyse zigzag ile etiket 3 (`n >= 0` için `n*2`, negatif için `-n*2-1`), değilse float; işaretsiz tam sayılar 2^53-1'e kadar `n*2` ile etiket 3, değilse float; float'lar etiket 4 (f64); string'ler etiket 5; bir vektör (`$v`) etiket 8 artı üç f32; diziler etiket 6 artı sayı artı öğeler; diğer her nesne etiket 7 artı sayı artı (metin anahtar, değer) çiftleri.
- `bytes()`: şimdiye kadar yazılan baytlar.

Örnek: 3 sayısı `03 06` olur (etiket 3, varint 6). -1 `03 01` olur. "hi" metni `05 02 68 69` olur.

Uç durum: harita anahtarlarının sırası nlohmann'ın yineleme sırasıdır (sıralı). Tam sayı değerli bir float (1.0 gibi) float kalır (etiket 4), int'e çevrilmez.

#### `Reader`

Bir string'den referansla okur (`explicit Reader(const std::string &bytes)`); string, okuyucudan uzun yaşamalıdır.
- `need(size)`: `size` hangi sayı olursa olsun, daha az bayt kalmışsa `Broken` fırlatır.
- `byte()`, `f32()`, `f64()`: `need` ile okur.
- `varint()`: en çok 10 bayt (kaydırma 64'ün altında); fazlası `Broken`.
- `text()`: uzunluğu okur, onu `need` eder, baytları kopyalar.
- `value(depth = 0)`: bir etiketi ve değeri okur; 32'nin üstündeki derinlik fırlatır; bilinmeyen bir etiket fırlatır. Int zigzag'ı çözer (çift `raw/2`, tek `-(raw/2)-1`). Bir vektör `{"$v": [x, y, z]}` olur. Liste ve harita bir varint sayısı okur ve döner (not: sayı, kalan baytlara karşı denetlenmez, ama bayt bittiğinde her öğe okuması `Broken` fırlatır, yani çok büyük sahte bir sayı hızla bir istisnayla biter).
- `done()`: her bayt tüketildiyse true. Çağıranlar, fazla bayt kalıp kalmadığını görmek için kullanır.

Kim kullanır: `rooms.cpp`, `kCall`, `kInput`, `kMove`, `kPong`, `kAck` paketlerini `Writer` ile kurar ve `kReply`, `kEvent`, `kPing`, `kSync`, `kState` paketlerini `Reader` ile okur, `wire::Broken`'ı yakalar (bozuk bir paket atılır).

## Ayarlar, sabitler ve sınırlar

| Ad | Değer | Anlamı |
| --- | --- | --- |
| `kMaxMessage` (websocket.cpp) | 16 MiB | En büyük WebSocket mesajı (çerçeve denetiminde de) |
| `kListenMs` (websocket.cpp) | 200 | `stopping_`'e bakmak için okuyucunun uyanması |
| `kGuid` | RFC 6455 GUID | Kabul kanıtı için kullanılır |
| Yükseltme yanıtı sınırı | 64 KB | Daha büyük başlık `network_error` verir |
| `kFilePiece` (websocket_file.cpp) | 16 KiB | WebSocket dosya mesajı boyutu |
| `kFileWaitMs` | 200 | Bir dosya taşınırken tek okuma beklemesi |
| `kCidSize` | 18 | QUIC bağlantı id'si uzunluğu |
| `kMaxPacket` | 1452 | İstemcinin yazdığı UDP paket boyutu |
| `kMaxDatagram` | 1000 | Daha büyük paketler akışı kullanır |
| `kMaxMessage` (webtransport.cpp) | 16 MiB | En büyük akış paketi ve gönderilmemiş kuyruk |
| `kStreamWindow` | 1 MiB | Akış başına akış denetimi penceresi |
| `kConnectionWindow` | 4 MiB | Bağlantı akış denetimi penceresi |
| `kOpenMs` | 4000 | Vazgeçmeden önce oturum için bekleme (WebSocket'e düşüş) |
| `kListenMs` (webtransport.cpp) | 20 | Okuyucunun en uzun uykusu |
| `kIdleTimeout` | 30 s | QUIC boşta kalma zaman aşımı |
| `kKeepAlive` | 10 s | Keep-alive aralığı |
| `kWebTransportBidi` | 0x41 | Bir WebTransport çift yönlü akışının açılış varint'i |
| `kFileAhead` | 1 MiB | Sonraki parça beklemeden önce onaylanmamış yükleme baytları |
| `kFilePiece` (webtransport.cpp) | 64 KiB | Yükleme parçası |
| `kFileStopped` | 0x10c | Durdurulan dosyalar için H3_REQUEST_CANCELLED |
| `kMaxWaiting` (webtransport.cpp) | 32 | Ağ hiçbir şey almazken bekleyen datagramlar |
| `kMaxBehind` (webtransport.cpp) | 256 KiB | Akışta gönderilecek daha fazlası varken büyük bir girdi atılır |
| `kMaxDepth` (wire.cpp) | 32 | Bir değerin en derin iç içeliği |
| `kMaxExact` | 2^53 - 1 | int olarak tutulan en büyük tam sayı |
| Değer etiketleri | 0 ile 8 | nil, false, true, int, float, text, list, map, vector |
| Paket türleri | 0x81 ile 0x85, 0x91 ile 0x95 | Bkz. `wire.hpp` ve PROTOCOL özeti |
| `kAlpn` | `h3` | QUIC el sıkışmasının ALPN'si |

## Isıran şeyler

- Her WebSocket gönderme ve alma işlemi, TLS iki iş parçacığından aynı anda okuyup yazamadığı için `io_` mutex'inden geçer. Okuyucu hazır olmayı kilitsiz bekler, sonra yalnızca okumak için kilidi alır. Beklerken `io_`'yu tutmayın.
- `io_`'yu tutan hiçbir şey bekleyemez. `Socket::write` her girdi için oyunun iş parçacığında çalışır: çerçeveyi outbox'a koyar ve ağa şimdi aldığını verir, fazlasını değil.
- Geri çağrılar (`push_`, `lost_`, `bytes_`) okuyucu iş parçacığında çalışır. Kendi soketinde `close()` çağıran bir geri çağrı, iş parçacığı detach edilerek ele alınır, ama `shutdown()` tercih edilmelidir.
- `Transport` tüm QUIC durumunu `state.mutex` altında tutar. `flush` ve her ngtcp2 çağrısı onun tutulmasını gerektirir. Oyun geri çağrıları bilerek bu kilidin dışında, `deliver` içinde çağrılır.
- `Outgoing` parçaları, QUIC onları gördükten sonra asla yer değiştirmemelidir. `append`'i düz bir string eklemeye çevirmeyin ve baytlar yazıldıktan sonra `prepend` çağırmayın.
- Datagramlar güvenilir değildir: sessizce atılabilirler (bir pakete sığmadıklarında da). Ulaşması gereken her şey akışa gider.
- `Transport::open` ve akış sıraya bağlıdır: el sıkışma, HTTP/3, CONNECT yanıtı 200, sonra `0x41` başlıklı akış. Open'dan önce `state.out`'a yazmak `send` tarafından reddedilir.
- WebSocket maskelemesi: sunucu maskesiz istemci çerçevelerini reddeder ve bu istemci maskeli bir sunucu çerçevesinde bağlantıyı kapatır.
- `frames()`, `bytes_` boşken bir ikili mesajı atar. Dosya soketleri ve oda soketleri bunu ayarlamalıdır.
- `wire.cpp` içindeki sayı işleme: 2^53-1'i aşan tam sayılar float olur; tam sayı değerli bir float float kalır. `{"$v":[x,y,z]}` vektör JSON biçimi, bir vektör göndermenin tek yoludur.
- `Reader::varint` LEB128'dir; `take_varint` (WebTransport) QUIC varint'idir. Farklı biçimlerdir.
- Dosya protokolleri farklıdır: WebSocket başlığı metin çerçevesi olarak gönderir; WebTransport başlığı bir sıfır baytından sonra varint uzunluğuyla çerçeveler.
- `Config::insecure` yalnızca bu makinedeki bir sunucu için çalışır; başka yerdeki bir home her zaman doğrulanır.
- `tls::start()`, TLS kullanımından önce süreç başına bir kez çalışmalıdır.
- PSA, `tls.cpp` içindeki `tls::start()` tarafından başlatılır (`psa_crypto_init`'i bir kez çağırır), onu da `tls::Config` kurucusu çalıştırır. Yani bir `Transport` kullanılmadan önce bir `Config` var olmalıdır.
- `Config::roots` üzerindeki yorum, Mbed TLS dışındaki sertifika denetimlerinin onu kullandığını söyler; `pico::Verifier` `pico.cpp` içindedir (başka bir bölüm).

## Nasıl değiştirilir

1. Yeni bir oda paket türü eklemek: sabitini `src/wire.hpp` içine ekleyin (başka bir bölüm), `PROTOCOL.md` içindeki özeti güncelleyin, `rooms.cpp`'nin onu `wire::Writer` ile yazmasını ya da `wire::Reader` ile okumasını sağlayın ve üçünün (SDK, Web SDK, sunucu) aynı kalması için Web SDK'yı ve sunucuyu güncelleyin. Yeni bir değer türü taşıyorsa, `wire.cpp` içine bir etiket sabiti, `Writer::value` içine bir dal ve `Reader::value` içine bir case ekleyin.
2. Bir zaman aşımını ya da boyut sınırını değiştirmek: WebSocket için `websocket.cpp` ya da `websocket_file.cpp` başındaki sabitleri düzenleyin; WebTransport için `webtransport.cpp` başındaki sabitleri düzenleyin (`kOpenMs`, `kKeepAlive`, `kIdleTimeout`, pencereler). Sunucu, 30 sn'nin hayli altında bir keep-alive bekler.
3. Yeni bir WebTransport hata durumunu ele almak: `webtransport.cpp` içinde durumun eşlendiği yerde (`401`, `404`, `503`) `advance` içine bir dal ekleyin ve `client.cpp`'nin yeni hata kodunu anladığından emin olun.
4. Yeni bir WebSocket kontrol çerçevesi işlemi eklemek: `websocket.cpp` içindeki `Socket::frames`'i düzenleyin. Bilinmeyen opcode'lar için false döndüren opcode denetimini unutmayın.
5. Yeni bir dosya başlığı ya da dosya yanıtı türü eklemek: bu, `Socket::move_file` (`websocket_file.cpp`) ve `Transport::file` (`webtransport.cpp`) tarafından paylaşılır. İkisini aynı adımda tutun ve `/api/socket/file` sunucu rotalarını ve akış başlığını güncelleyin.
