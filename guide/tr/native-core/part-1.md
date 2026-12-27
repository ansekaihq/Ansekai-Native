# native-core — bölüm 1: tel protokolü (wire protocol), genel C başlığı ve C API yapıştırıcı katmanı

## Bu bölüm nedir

Ansekai bir oyun backend'idir: oyunlara hesap, veritabanı, oda, dosya ve daha fazlasını veren bir sunucu (ya da sunucu ağı). Tsunagi, sunucunun altındaki io_uring ağ motorudur (bu SDK'nın parçası değildir). Native SDK (repo Ansekai-Native), C++20 ile yazılmış istemci tarafıdır. Tek bir genel kapısı vardır: düz bir C başlığı, `ansekai.h`. Unity, Unreal, Godot ve diğer tüm motorlar bu başlığı sarmalar (wrap). İçeride asıl işi C++ `Client` sınıfı (`client.hpp`, `client.cpp`, diğer bölümlerde anlatılır) yapar.

Bu bölüm üç dosyayı içerir. Birincisi `PROTOCOL.md`: yazılı tel protokolü, yani SDK ile sunucunun birbirine hangi baytları ve JSON'u gönderdiği. İkincisi `include/ansekai/ansekai.h`: oyunun gördüğü C API. Üçüncüsü `src/capi.cpp`: her C fonksiyonunu C++ `Client` üzerindeki bir çağrıya çeviren ince katman. Karşılaşılacak kelimeler: **main** sunucu bir ağın ilk sunucusudur, **node** ağdaki diğer sunuculardan biridir, bir oyunun **home**'u (ev) o oyunu ömür boyu tutan tek sunucudur, **room** (oda) bir sunucuda çalışan ve bir maçı, lobiyi ya da dünyayı yürüten Luau programıdır, **module** (modül) `data` ya da `auth` gibi bir çağrı grubudur, **lane** (şerit) bir çağrının sahip olabileceği özel yoldur (örneğin kendi ayarları olan bir plugin), **Self packet** TCP ya da UDP üzerinden gönderilen mühürlü (şifreli) pakettir, **world** (dünya) odanın hareketleri kontrol ettiği bir seviye haritasıdır, **sync** bir oyuncunun nesnelerini diğerlerine gösteren sistemdir. **Plugin**, oyun sahibinin sunucuya yüklediği Luau kodudur. Kura, dosya depolamanın arkasındaki nesne deposudur (object store).

En önemli tasarım kuralı: çağrılar asla bloklanmaz. Her C fonksiyonu hemen bir istek kimliği (request id) döndürür. Ağ işi SDK thread'lerinde yapılır. Cevaplar, oyun `ansekai_poll` çağırana kadar bir kuyrukta bekler; callback'ler ancak o zaman, poll yapan thread'de (genellikle motorun ana thread'i) çalışır.

## Baştan sona nasıl çalışır

```
game thread                      SDK threads                      server
-----------                      -----------                      ------
ansekai_options_init
ansekai_create  ------------->   Client built (reads saved session)
ansekai_login(cb) -> id  ---->   worker thread sends HTTP/WS/UDP -->  answer
   (returns at once)             answer put in a queue    <--------
ansekai_poll  ------------->     takes the queue, runs cb(user, result)
ansekai_destroy
```

1. Oyun `ansekai_options` yapısını doldurur (her zaman `ansekai_options_init` üzerinden), sonra `ansekai_create` çağırır. Bir client ya da NULL alır.
2. Her çağrı (`ansekai_call`, `ansekai_login`, `ansekai_upload`...) `capi.cpp` içindeki bir yardımcıdan geçer. Yardımcı argümanları kontrol eder, bir JSON nesnesi kurar, C callback'ini bir C++ callback'ine sarar (`adapt`) ve ilgili `Client` metodunu çağırır. Dönen `0` her zaman "başlatılamadı, callback hiç çalışmayacak" demektir.
3. Oyun daha sonra her karede `ansekai_poll` çağırır. Bu, biten callback'leri çalıştırır.
4. Gerçek zamanlı değişiklikler, oda olayları ve oturum değişiklikleri de `ansekai_poll` ile gelir.
5. `ansekai_destroy` client'ı bitirir, onu bir callback de çağırabilir.

Tel protokolü (aşağıda, "Tel protokolü" bölümünde özetlenmiştir) SDK thread'lerinin gerçekte ne gönderdiğini anlatır.

## Tel protokolü (PROTOCOL.md özeti)

PROTOCOL.md sürüm 1'dir. HTTP, WebSocket, WebTransport, TCP ve UDP "Self" ile bunların hepsi üzerinden odaları kapsar. İçinde yazılı kural: protokoldeki bir değişiklik önce o sayfayı değiştirir, Web SDK ve native SDK onu izler.

### Bir çağrı

Çağrı, `data.set` gibi bir modülün metodu artı parametrelerin bir JSON nesnesidir. HTTP üzerinden her metodun bir yolu (path) vardır:

| Method | Verb | Path |
| --- | --- | --- |
| `auth.register`, `auth.login`, `auth.guest`, `auth.google`, `auth.upgrade`, `auth.forgot`, `auth.reset`, `auth.verify`, `auth.email`, `auth.confirm`, `auth.logout` | POST | `/api/players/<register, login, guest, google, upgrade, forgot, reset, verify, email, confirm, logout>` |
| `auth.me` | GET | `/api/players/me` |
| `data.get`, `data.list`, `data.set`, `data.delete`, `data.increment` | POST | `/api/data/<action>` |
| `realtime.get`, `realtime.list`, `realtime.set`, `realtime.delete`, `realtime.sync` | POST | `/api/realtime/<action>` |
| `plugins.call` | POST | `/api/plugins/call` |
| `storage.info`, `storage.list`, `storage.url`, `storage.update`, `storage.delete` | POST | `/api/storage/<action>` |
| `cache.get`, `cache.set`, `cache.delete`, `cache.increment` | POST | `/api/cache/<action>` |
| `rooms.current`, `rooms.match`, `rooms.cancel`, `rooms.create`, `rooms.list`, `rooms.regions`, `rooms.join` | POST | `/api/rooms/<action>` |

POST gövdesi, `Content-Type: application/json` ile gönderilen JSON parametrelerdir (parametre yoksa boş nesne). GET'in gövdesi yoktur. Her istek `X-Ansekai-Key` başlığını (oyun anahtarı; oyunu adlandırır, gizli değildir) ve oturum açıldıktan sonra `Authorization: Bearer <token>` başlığını taşır.

### Cevap

400'ün altındaki durum başarıdır ve gövde JSON cevaptır. 400 ve üzeri durumun gövdesi `{ "error": "rate_limited", "retryAfter": 3 }` gibidir. Oyunun üzerine işlem yapabileceği hata kodları: `not_signed_in`, `token_expired`, `key_not_found`, `email_taken`, `sdk_disabled`, `rate_limited` (saniye cinsinden `retryAfter` ile). `error` içermeyen bir gövde `server_error` demektir. SDK'nın kendisinin ürettiği hataların (sunucuya hiç ulaşmayanlar) durumu 0'dır: `network_error`, `timeout`, `certificate_error`, `tls_error`, `unknown_method`.

Üç başlık herhangi bir cevapla birlikte gelebilir:

| Header | Meaning |
| --- | --- |
| `X-Ansekai-Protocol` | Modülün istediği bağlantı: `http`, `websocket`, `webtransport`, `tcp` ya da `udp`. SDK ulaşabiliyorsa o modülün sonraki çağrıları oraya taşınır. Taşınamayan bir çağrı bulunduğu yerde yine çalışır |
| `X-Ansekai-Browser` | Yalnızca tcp ya da udp ile: tarayıcı istemcisinin bunun yerine kullandığı bağlantı (`webtransport`, `websocket` ya da virgülle ikisi birden). TCP ve UDP'ye ulaşabilen native istemci bunu yok sayar |
| `X-Ansekai-Lane` | Çağrının kendi yolu vardır (kendi ayarları olan bir plugin gibi). Sonraki çağrıları o yolu ve onun protokolünü kullanır |

### Oturum

`google`, `{ "idToken" }` alır. `register`, `login`, `guest` ve `google`, `{ "token", "player", "expiresAt" }` cevabını verir. `player` `{ "id", "email", "guest", "verified" }` biçimindedir; misafir için `email` null'dır; oyuncu e-postasını kanıtladıysa `verified` true'dur; hiç bitmeyen bir oturum için `expiresAt` null'dır. SDK oturumu cihazda saklar ve token'ı her çağrıyla gönderir. `upgrade`, `{ "email", "password" }` ya da `{ "idToken" }` alır ve `{ "player" }` cevabını verir: misafir kendi kimliğini ve token'ını korur. `me`, `{ "player" }` cevabını verir. `not_signed_in` ya da `token_expired` alan bir çağrı cihazdaki oturumu bitirir. `logout` önce oturumu cihazda bitirir, sonra sunucuya bildirir; böylece çevrimdışıyken de çalışır. Kimse oturum açmamışken `me`, sunucuya sormadan `{ "player": null }` cevabını verir.

Panelde bir e-posta hesabı bağlamış oyunlar için e-postayla gelen kodlar. Şu anda gönderebilecek bir hesap yoksa cevap `mail_off` ile `503`'tür. `locale` e-postanın dilini seçer ve verilmeyebilir. Koddaki harfler boşluksuz sayılır, büyük küçük fark etmez.

| Method | Takes | Answers |
| --- | --- | --- |
| `forgot` | `{ "email", "locale" }`, oturumsuz | `{ "ticket" }`, kimsenin kullanmadığı bir e-posta için de aynısı |
| `reset` | `{ "ticket", "code", "password" }`, oturumsuz | `{}`, oyuncunun bütün oturumları biter |
| `verify` | `{ "locale" }` | `{ "ticket" }` |
| `email` | `{ "email", "password", "locale" }` | `{ "ticket", "currentCode" }`; `currentCode` true ise hesabın şu anki adresine de bir kod gitmiştir |
| `confirm` | `{ "ticket", "code", "currentCode" }`, `verify` ya da `email` sonrasında | `{ "player" }`, bu oturum devam eder; e-posta değiştiyse diğerleri biter |

Yanlış kod `wrong_code` verir. Beş yanlıştan sonra, çok eskidiğinde ya da bir kez kullanıldığında bilet `code_expired` olur.

### Bir oyunun home'u

Bir ağda çok sunucu vardır ve her oyun bunlardan birinde ömür boyu yaşar. SDK'ya bir adres verilir ve SDK ona her başlangıçta sorar: `X-Ansekai-Key` ile `GET /api/network/home`, cevap `{ "home": "https://n1.example.com" }`. Her çağrı home'a gider. Boş bir home (oyunu sunucunun kendisi tutar) ya da `404` (ağ desteği olmayan eski bir sunucu) verilen adres demektir. SDK home'u cihazda, ait olduğu verilen adresle birlikte saklar; başka bir adresin home'u atılır. Verilen adresin cevabı her zaman saklanan home'un yerine geçer; saklanan yalnızca cevap gelmediği sürece kullanılır (en çok 3 saniye beklenir). Oyunu tutmayan bir sunucu `{ "home": "<address>" }` ile `421` cevabı verir; SDK oraya geçer ve çağrıyı bir kez tekrarlar, ama yalnızca verilen adres ve şu anki home dinlenir. Bir home'a ulaşılamazsa verilen adrese yeniden sorulur (10 saniyede en çok bir kez) ve oyun artık başka bir yerdeyse çağrı bir kez tekrarlanır. Farklı alan adları sorun değildir, ama https ile verilen bir oyun home, oda (`url`) ve bölge probe'u için yalnızca https adreslerini kabul eder.

### İçerik (Content)

Panelin yayımladığı metinler ve uzaktan yapılandırma (remote config) yalnızca HTTP üzerinden, oyun anahtarıyla ve token olmadan gelir: isteğe bağlı `If-None-Match` ile `GET /api/content?language=tr-TR`. Cevap: `{ "version", "language", "texts": {...}, "config": {...} }`. Sunucu sırasıyla aynı dili, sonra onun tabanını (`tr`), sonra o tabandan herhangi birini, sonra varsayılanı seçer. Bir dilde eksik olan metin varsayılanı taşır. Cevabın bir `ETag`'i vardır; SDK onu gövdeyle birlikte oturum dosyasında saklar ve bir sonraki sefer gönderir; gövdesiz `304`, saklanan sürümün güncel olduğu anlamına gelir. `tr_TR` cihaz dili tabanıyla okunur. `no_content` ile `404`, hiçbir şey yayımlanmadığı anlamına gelir.

### WebSocket

`websocket` isteyen bir modül kendi soketini alır ve Realtime Database değişiklikleri her zaman bir soketten dinler. Oyunun home'unda açılır: `Upgrade: websocket`, sürüm 13 ile `GET /api/socket?key=<game key>&module=<module or lane>`. Tarayıcılar WebSocket'e başlık ekleyemediği için anahtar adrestedir. Bir ret sıradan bir cevaptır (401 `invalid_key` gibi). Sunucu `https` ise soket `wss` olur.

Her mesaj tek bir JSON metnidir. Bir çağrı: `{ "id": 7, "method": "data.set", "params": {...}, "token": "..." }` (oturum kapalıyken `token` bırakılır). Cevap aynı kimliği taşır: `{ "id": 7, "reply": { "status": 200, "body": {...}, "protocol": "http", "lane": "..." } }`. `protocol`, `browser` ve `lane`, başlıkların ifade ettiği şeyi ifade eder. Sunucu, bir soketin mesajlarını sırayla, teker teker çalıştırır. `event` içeren bir mesaj, sunucunun ittiği (push) bir değişikliktir: `{ "event": "realtime", "path", "value", "deleted", "revision" }`. İstemci çerçeveleri maskelidir (WebSocket standardı); iki taraf da ping'e pong ile cevap verir, SDK oyun hiçbir şey göndermezken de: sunucu sessiz bir sokete ping atar ve hiçbir şey duymadığını kapatır.

Realtime Database'i dinlemek, yalnızca açık bir bağlantıda bulunan üç metot kullanır:

| Method | Params | Answer |
| --- | --- | --- |
| `realtime.subscribe` | `{ path }` | ilk sayfa `{ entries, next, revision }`, sonra yolda ve altındaki her değişiklik |
| `realtime.unsubscribe` | `{ path }` | `{}` |
| `realtime.ping` | `{}` | `{ revision }` |

Bir kayıt (entry) `{ path, value, version, updatedAt, access }` biçimindedir. `next`, `realtime.list` `{ path, after: next }` ile devam eder; son sayfada null'dır. Boş yol tüm oyunu dinler. Bir değişiklik iki kez gelebilir: SDK, `revision` değeri o yol için son görülenden yeni olmayanı atar. İtilen bir değişiklik kaybolabilir, bu yüzden SDK her 20 saniyede bir ping atar; revision bildiği değilse `realtime.sync` `{ since }` çağırır ve `{ revision, reset, changes }` alır. `reset`, çok fazla şeyin kaçırıldığı ve SDK'nın her yola yeniden abone olduğu anlamına gelir. Oturum açıldıktan ya da kapatıldıktan sonra da aynısını yapar (bir istemcinin ne duyabileceği kim olduğuna bağlıdır). Kopan bir soket 1 saniye sonra yeniden açılır, sonra her seferinde iki kat daha uzun bekler ve en çok 30 saniyeye çıkar; geri dönen bir sunucuya bütün istemciler aynı anda yüklenmesin diye rastgele bir pay eklenir.

### Odalar

Oda çağrıları oturum açmış bir oyuncu gerektirir ve her zaman HTTP üzerinden gider. Odanın kendisine ayrı bir soketten ulaşılır.

| Call | Body | Answer |
| --- | --- | --- |
| `rooms.match` | `{ template, region? }` | `{ waiting, region }` |
| `rooms.current` | `{}` | `{ room, waiting }` (en yeni açık oda kodu ya da null) |
| `rooms.cancel` | `{}` | `{ waiting, was }` |
| `rooms.create` | `{ template, region?, data? }` | `{ room }` (yalnızca oyuncuların oda açmasına izin veren şablonlar için) |
| `rooms.list` | `{ template?, region? }` | `{ rooms }` |
| `rooms.regions` | `{}` | `{ regions: [{ name, probe }], default }` (probe: ping atılacak sunucu, boş olan home'dur, null olan ping atılamaz demektir) |
| `rooms.join` | `{ room }` | `{ ticket, url, room, webtransport }` |

Bir oda nesnesi `{ id, template, region, tickRate, players, maxPlayers, closesIn, url, connection }` biçimindedir. Sırada beklemek, yeni bir oda görünene kadar her saniye `rooms.current` sormak demektir; oyuncuyu unutmuş bir sıra (`waiting` false) için tekrar `rooms.match` çağrılır. Bölge verilmezse SDK, `rooms.regions` içindeki ilk 32 bölgenin probe'larına ping atar ve en hızlısını seçer (bağlantıyı açmak için bir kez `GET /api/network/ping`, sonra üçün en iyisi).

Bir odanın soketi: `rooms.join` kısa ömürlü bir ticket verir. Soket, `url` adresinde (`url` boşsa home'da) `GET /api/socket?ticket=<ticket>` açar. İlk mesaj `hello`'dur; oda katılmayı duyar ve `{ room, players }` cevabını verir. Bir oda metin çerçevelerinde JSON, ikili (binary) çerçevelerde binary biçim konuşur; istemci gönderdiği çerçevelerle birini seçer. JSON'da bir çağrı `{ id, type, data }`, cevap `{ id, reply: { status, body } }` biçimindedir. Olaylar:

| Event | Fields |
| --- | --- |
| `room.message` | `data` (oda kodunun gönderdiği) |
| `room.state` | `set`, `removed`, `full`, `time` (tam olan her şeyin yerini alır) |
| `room.ping` | `time`, `rtt` (1970'ten beri saniye cinsinden oda saati ve son gidiş-dönüş süresi, başta null) |
| `room.closed` | `reason`, `result` |
| `room.kicked` | yok |

İstemcinin gönderdiği türler: `hello`, `message` (alındığında 202 cevabı verir), `{ time }` ile `pong`, `leave`. İstemci her ping'e hemen cevap verir; oda gidiş-dönüş süresini bundan ölçer. Oda saati, ping'in geldiği andaki `time + rtt / 2` değeridir; SDK, geç gelen bir paket sıçramaya yol açmasın diye tahminini her ping'de beşte bir oranında kaydırır.

### Binary biçim

Bir binary çerçeve tek bir pakettir; ilk baytı ne olduğunu söyler.

| Byte | Packet | Then |
| --- | --- | --- |
| `0x81` | call | varint id, text type, value data |
| `0x82` | input | value (kimsenin beklemediği bir mesaj) |
| `0x83` | ack | varint seq |
| `0x84` | pong | f64 time |
| `0x85` | move | varint object, varint epoch, varint seq, f64 room time, ten f32 (position, rotation x y z w, velocity) |
| `0x91` | reply | varint id, varint status, value body |
| `0x92` | event | text name, value data |
| `0x93` | state | varint seq, byte full, f64 time, new names, set values, removed names |
| `0x94` | ping | f64 time, f64 rtt (bilinmiyorsa NaN) |
| `0x95` | snapshot | f64 time, byte full, varint total when full, varint count, then per object varint id and ten f32 |

Bir değer bir etiketle (tag) başlar: 0 nil, 1 false, 2 true, 3 int (zigzag varint: sıfır ve üstü için `n*2`, altı için `-n*2-1`), 4 float (f64), 5 text (varint uzunluk), 6 list (uzunluk), 7 map (sayı, sonra metin anahtarlar ve değerler), 8 vector (üç f32). Sayılar little endian'dır. İç içe geçme 32 seviyede durur. JSON'da vektör yoktur, bu yüzden SDK'lar `{ "$v": [x, y, z] }` yazar. Bir state paketi bir anahtarı yalnızca bir kez adlandırır (yeni isimler: sayı, sonra `varint id, text name`; set değerleri: sayı sonra `varint id, value`; silinenler: kimliklerin sayısı). Tam (full) bir state öncesindeki her ismi unutturur. Seq'i sonuncudan yeni olmayan bir state eskidir ve atılır. Kodun gönderdiği bir mesaj sunucuda JSON'dan geçer, bu yüzden içindeki bir vektör `{ x, y, z }` olarak gelir; vektörleri yalnızca state korur.

### Senkronize nesneler (Synced objects)

Binary biçimde bir oyuncu, her istemcinin aynı şekilde gördüğü nesneler yaratabilir. `sync.spawn` verisi: `prefab`, `data` (en çok 1 KB JSON), `shape` (`kind` capsule/sphere/box, `radius`, `height`, `size`, `center`), `maxSpeed`, `step`, `skin`, `position`, `rotation`; cevap `{ object }`. Odanın neyle denetlediği (her `prefab` için şekil, hız, step ve skin) panelde odanın şablonunda ayarlanır; istemcinin gönderdiği değerler yalnızca Ansekai 1.18'e kadar olan sunucularda geçerlidir. `sync.despawn` `{ object }` oyuncunun kendi nesnesini kaldırır. Sınırlar: oyuncu başına 8 nesne, oda başına 256. Sahip her karede (dururken bile) bir `0x85` move paketi gönderir; oda diğerlerine hareket etmiş her nesneyi içeren bir snapshot gönderir. `sync.spawned` (`object`, `owner`, `prefab`, `data`, `position`, `rotation`) ve `sync.despawned` (`object`) olayları herkese gider; hello diyen bir istemci her nesneyi alır.

UDP olayları kaybedebileceği için: saniyede bir snapshot tam olur (oyuncunun kendi nesnesi dışındaki her nesne; `total` tüm parçalarda toplam kaç olduğunu söyler). Bütün parçaları almış bir istemci, odada olmayan nesneleri düşürür; bir parçayı kaçıran hiçbir şey düşürmez. Snapshot'ta bilinmeyen bir nesne gören istemci `sync.list` sorar (en çok saniyede bir); bir çağrı, cevabı gelene kadar yeniden sorulur. Bir düzeltmeden 0.5 saniye sonra (ya da iki gidiş-dönüş sonra) gelmeye devam eden eski epoch'a ait hareketler aynı düzeltmeyi yeniden getirir.

Dünyası olan bir odada oda her hareketi kontrol eder: duvardan geçmek, duvarın içinde olmak, `maxSpeed`'den hızlı gitmek ya da bir zıplama. Böyle bir hareket, sahibe `sync.correction` ile (`object`, `epoch`, `seq`, nesnenin bulunduğu yer) geri alınır. Epoch'u bir artar; istemci sonraki hareketleri o epoch ile ve o yerden gönderir; oda eski epoch'a ait hareketleri atar. (Kurallar Ansekai'nin docs/worlds.md dosyasındadır.)

Bir dünyada dinamik nesneler olabilir (top, kapı). Oda onları fizikle hareket ettirir; `authority` değeri `"server"`, boş `owner` ve editörün verdiği `key` ile `sync.spawned` olarak gelirler. Nesnesi dinamik bir nesneye dokunan oyuncu onu tutar: herkes `sync.authority` alır (`object`, `owner`, `epoch`, position). Tutan, onu o epoch ile `0x85` ile hareket ettirir ve oda nesnenin şekliyle bunu kontrol eder. Son dokunuştan bir saniye sonra ya da başka bir oyuncu aldığında, yeni bir `sync.authority` onu sunucuya (`owner` null) ya da başka bir oyuncuya verir ve istemci onu yeniden snapshot'lardan çizer.

### TCP ve UDP Self

Bir modül ya da oda şablonu `tcp` ya da `udp` isteyebilir. Paketleri, istemcinin TLS üzerinden aldığı bir anahtarla mühürlenir; sunucu düz HTTP üzerinden anahtar vermeyi reddeder. `POST /api/link/session` `{ "module": "data" }` (modül ya da lane) veya `POST /api/rooms/link` `{ "ticket" }` (oda). Cevap: `{ sessionId (32 hex), key (hex), encryption, keyExchange, mode, tcpPort, udpPort }`. İkisi de `X-Ansekai-Key` gerektirir. Bağlantı aynı ana makinede `tcpPort` ya da `udpPort` üzerinden kurulur.

ML-KEM (kuantum sonrası anahtar değişimi, post-quantum key exchange): bir modül ya da şablon TLS'in üstüne `ml_kem_512`, `ml_kem_768` ya da `ml_kem_1024` isteyebilir. İstemci o seviyede yeni bir anahtar çifti üretir ve ham açık anahtarını hex olarak aynı istekte `publicKey` olarak gönderir. Cevapta bu durumda ayrıca `ciphertext` bulunur; istemci onu özel anahtarla açar ve 32 baytlık bir sır (secret) elde eder. Bağlantı anahtarı `HKDF-SHA256(key = secret, salt = the key in the answer, info = "ansekai link key")` olup 32 bayttır. Açık anahtarı olmayan ya da başka seviyede olan bir istek `400 { "error": "invalid_public_key", "keyExchange": "ml_kem_768" }` alır; istemci doğrusuyla yeniden dener. Bir oda anahtar değişimini `room.connection.keyExchange` içinde bildirir.

| Encryption | Key | Cipher |
| --- | --- | --- |
| `chacha20_poly1305` | 32 bytes | ChaCha20-Poly1305 |
| `aes_256_gcm` | 32 bytes | AES-256-GCM |
| `aes_128_gcm` | 16 bytes | AES-128-GCM |
| `aria_256_gcm` | 32 bytes | ARIA-256-GCM |
| `aes_256_gcm_siv`, `aes_128_gcm_siv` | 32, 16 bytes | AES-GCM-SIV (RFC 8452) |

Anahtar gerekenden uzun olabilir; ilk baytları anahtardır.

Bir paket şunlardan oluşur: başlık (sürüm 1 bayt = 1, oturum kimliği 16 bayt, sayaç 8 bayt big endian), mühürlü kısım (kind 1 bayt, id 4 bayt big endian, gövde), etiket (tag) 16 bayt. Başlık etiketle doğrulanır ama gizlenmez. Nonce 12 bayttır: istemci paketleri için `00 00 00 00` + sayaç, sunucu paketleri için `01 00 00 00` + sayaç. Her taraf 1'den saymaya başlar ve bir sayacı bir kez kabul eder: gördüğü ya da en yeninin 64 veya daha fazla gerisindeki bir sayaç atılır, bu yüzden yeniden gönderilen bir paket bir sonraki sayaçla yeniden mühürlenir.

| Kind | Sender | Body |
| --- | --- | --- |
| 1 request | client | bir çağrı `{ method, params, token }` ya da bir oda binary paketi |
| 2 response | server | `{ status, body, protocol, lane }` ya da oda cevap paketi |
| 3 push | server | bir değişiklik ya da olay: JSON metni, ya da ilk bayt 0x80 veya üstüyse bir oda paketi |
| 4 probe | server | 16 hex karakter, kendini henüz kanıtlamamış bir adrese |
| 5 probe back | client | probe gövdesi, gittiği adresten geri gönderilir, id 0 |

TCP üzerinde her paket uzunluğunun (4 bayt big endian) arkasından gider; sunucu 16 KB'a kadar çerçeve kabul eder. UDP üzerinde bir paket tek bir datagramdır, asla bölünmez; bu yüzden yaklaşık 1400 bayta sığmayan bir çağrı HTTP üzerinden gider. UDP bir isteği ya da cevabı kaybedebilir: istemci her 250 ms'de yeniden gönderir, yeniden mühürleyerek, ve sunucu çağrıyı iki kez çalıştırmadan aynı id'ye yeniden cevap verir. UDP'de herkes bir adresi taklit edebilir, bu yüzden sunucu serbestçe yalnızca istemciye ait olduğu kanıtlanmış bir adrese gönderir (TLS üzerinden isteyen, bir TCP bağlantısının geldiği ya da bir probe'u geri gönderen adres). Başka bir adresten gelen paket (Wi-Fi'dan ayrılan bir telefon) bir probe alır; o dönene kadar o adres, gönderdiği baytın en çok üç katını alır (QUIC gibi). İstemci probe'u hemen geri gönderir; göndermeyen yine çalışır ama daha yavaştır. Sunucu kanıtlanmış son dört adresi tutar. Bir bağlantı üzerindeki oda, soketindeki gibi konuşur (binary: istek gövdesi çağrı paketi, cevap cevap paketidir; JSON: `{ method: <type>, params: { data } }`). Input'lar ve pong'lar kimsenin beklemediği isteklerdir. Sunucu 5 dakika sessiz kalan bir oturumu unutur. Realtime modülü UDP üzerinde her 5 saniyede, diğerlerinde her 20 saniyede ping atar. Zaman aşımı içinde cevap vermeyen bir UDP bağlantısı yok sayılır; istemci gerektiğinde yeni bir oturum açar.

### WebTransport

Bir modül ya da şablon `webtransport` isteyebilir: UDP üzerinde QUIC üstünde HTTP/3, QUIC içinde TLS 1.3, ALPN `h3`. Bir `https` sunucusu gerektirir. 4 saniye içinde oturumu olmayan bir istemci WebSocket'i alır ve bir dakika sonra yeniden dener. `GET /api/link/webtransport` `{ "webtransport": { "port": 4102, "certificateHash": "<64 hex>" or null } }` verir (sunucuda yoksa null); bir oda katılımı da aynı nesneyi verir. Oturum, `:protocol` = `webtransport` olan genişletilmiş bir CONNECT ile `/api/webtransport?key=<game key>&module=<module>` (modüller) ya da `/api/rooms/webtransport?ticket=<ticket>` (oda) yollarına açılır. Reddedilen bir oturum 401, 403, 404 ya da 503 cevabı verir ve başka bir şey vermez. 200'den sonra istemci, varint `0x41` ve CONNECT akışının kimliğiyle başlayan tek bir çift yönlü akış (bidirectional stream) açar; ulaşması gereken her şey iki yönde de bunun üzerinden gider, her paket uzunluğunun (QUIC varint) arkasından. Bir datagram, CONNECT akış kimliğinin 4'e bölümünün varint'i ile başlar. Modüller akış üzerinde WebSocket JSON'unu konuşur. Bir oda yalnızca binary konuşur: çağrılar, cevaplar, olaylar akışta; state ve ping'ler sığarsa datagramlarda. İstemci input'ları, pong'ları ve `0x83` ack'leri 1000 bayta kadar datagram olarak gönderir (daha büyüğü akışa gider). Bir state datagramı kaybolabileceği için istemci aldığı her state'in `seq`'ini ack'ler ve oda, en yeni ack'ten bu yana değişeni gönderir. `certificateHash`, kısa ömürlü bir sertifikayı sabitleyen (pin) tarayıcı içindir; native istemci sertifikayı HTTPS gibi denetler. Sunucu 30 saniye sessiz kalan bağlantıyı düşürür; istemci onu her 10 saniyede canlı tutar.

### TLS

Sunucu adresi üretimde `https`'tir. TCP ve UDP anahtarları yalnızca TLS üzerinden çıkar. Geliştirici makinesi `http` kullanabilir ya da SDK'ya güvenmesi söylenmiş bir sertifikayla `https` kullanabilir.

## Dosyalar

### `PROTOCOL.md` — yazılı tel protokolü

Kod değil, bir markdown sayfasıdır. Yukarıda tam olarak özetlenmiştir. Kaynaktaki bölüm sırası: Bir çağrı, Cevap, Oturum, Bir oyunun home'u, İçerik, WebSocket (Realtime Database'i dinlemeyle birlikte), Odalar (bir odanın soketi, binary biçim, senkronize nesneler), TCP ve UDP Self (ML-KEM, Bir paket), WebTransport, TLS. Onu okuyanlar: native SDK (`http.cpp`, `websocket.cpp`, `link.cpp`, `webtransport.cpp`, `rooms.cpp`, `realtime.cpp`, `wire.cpp`) ve Web SDK. Kural: önce onu değiştir, sonra kodu.

### `include/ansekai/ansekai.h` — genel C API

Tek başlık, saf C, C++'tan include etmek güvenli (`extern "C"` içerir). Aşağıdaki her şey burada bildirilir ve `src/capi.cpp` içinde tanımlanır.

#### `ANSEKAI_API` (makro)
Dışa aktarılan fonksiyonları işaretler. `ANSEKAI_SHARED` tanımlıyken: Windows'ta derlenirken (`ANSEKAI_BUILDING`) `__declspec(dllexport)`, kullanıcılar için `dllimport`; diğer yerlerde `visibility("default")`. `ANSEKAI_SHARED` olmadan boştur (statik kütüphane). Derleme ayrıca sembolleri sınırlamak için `exports.map` kullanır.

#### `ansekai_client` (opak struct)
Tek bir client'ın tutamacı. Oyun yalnızca bir işaretçi tutar. `capi.cpp` içinde `std::shared_ptr<Client>` etrafında bir sarmalayıcı olarak tanımlıdır.

#### `ansekai_options` (struct)
Bir istemcinin başlangıçta aldığı şey. Alanlar: `size` (init tarafından ayarlanır, sürümleme için kullanılır), `url` (`https://ansekai.dev` gibi sunucu adresi), `game_key`, `storage_path` (oturum ve home için bir dosya; NULL bunları bellekte tutar), `timeout_ms` (tek bir çağrı, varsayılan 10000), `threads` (aynı anda ağda bekleyebilecek çağrılar, varsayılan 3), `ca_pem` (PEM biçiminde ek güvenilen kökler), `insecure_tls` (1, sertifika denetimini yalnızca localhost, 127.x adresleri ve ::1 için atlar; diğer ana makineler her zaman denetlenir), `sdk` (bu SDK'yı saran bir motor plugin'inin adı, örneğin "godot"; oyunda kapalıyken sunucu bunu reddeder; NULL "native" demektir). Sonradan eklenen alanlar varsayılanlarını korusun diye `ansekai_options_init`'ten sonra doldurulur.

#### `ansekai_result` (struct)
Bir çağrının nasıl bittiği. `request` (çağrının döndürdüğü kimlik), `status` (HTTP durumu, cevap yoksa 0), `error` (kod ya da başarıda NULL), `retry_after` (saniye, "rate_limited" ile), `body` (JSON, yoksa "null"), `protocol` (modülün istediği bağlantı; mevcut olan doğruysa boş), `body_size` (body içindeki bayt sayısı; belleğe okunan bir dosya sıfır içerebilir, bu yüzden strlen değil bunu kullan). Metinler callback dönene kadar yaşar; gerekeni kopyala.
Cevap yoksa `status` 0'dır ve kod çağrının nereye kadar geldiğini söyler: `network_error` onu hiçbir sunucunun çalıştırmadığı, `connection_lost` çağrının gittiği ve cevaptan önce bağlantının koptuğu, `timeout` cevabın zamanında gelmediği anlamına gelir. Son ikisinden sonra sunucu çağrıyı çalıştırmış olabilir, bu yüzden oyun bir yazmayı tekrarlamadan önce orada ne olduğunu okur.

#### `ansekai_callback` (typedef)
`void (*)(void *user, const ansekai_result *result)`. `user`, oyunun çağrıyla birlikte verdiği işaretçidir.

#### `ansekai_version`
SDK sürüm metnini döndürür (örneğin "1.1.0"). Değer CMake proje sürümünden gelir (`CMakeLists.txt` içindeki `ANSEKAI_SDK_VERSION` tanımı).

#### `ansekai_options_init`
Options'ı sıfırlar ve varsayılanları ayarlar.

#### `ansekai_create`
Bir oyun için istemci oluşturur; url ya da anahtar eksikse NULL. Kayıtlı bir oturum hemen okunur.

#### `ansekai_destroy`
Client'ı durdurur. Bekleyen çağrılar callback'siz düşer, yüklemeler, indirmeler ve sırada beklemeler hemen durur, ağdaki bir çağrının bitmek için 3 saniyesi vardır (`timeout_ms` daha azsa o kadar). Bir callback içinden çağrılabilir: ondan sonra başka callback çalışmaz.

#### `ansekai_poll`
Biten çağrıların callback'lerini çağıran thread'de çalıştırır. Kaç tanesinin çalıştığını döndürür. Callback'lerin çalıştığı tek yer burasıdır.

#### `ansekai_call`
Bir modülün herhangi bir metodunu çağırır (örneğin `{"key":"level","value":3}` ile "data.set"). `params` bir JSON nesnesi ya da NULL'dır. Token kendiliğinden gider. Başlatılamazsa 0 döndürür (callback hiç çalışmaz).

#### `ansekai_register`, `ansekai_login`, `ansekai_guest`, `ansekai_upgrade`, `ansekai_google`, `ansekai_upgrade_google`, `ansekai_logout`, `ansekai_me`
`auth.*` metotları için kısayollar. Register ve login e-posta ile parola alır; guest oyunda misafirlerin açık olmasını gerektirir; upgrade, cihazın misafirine e-posta ve parola verir ve kimliğini ile kayıtlı verisini korur; google, Google ID token'ını alır (oyunda Google açık olmalı ve panelde client ID girilmiş olmalı); upgrade_google yükseltmeyi Google ile yapar; logout sunucuya ulaşılamasa bile oyuncuyu cihazdan kaldırır; me kimin oturum açtığını sorar (kimse yoksa `{"player":null}`) ve aldığı oyuncuyu cihazda saklar, böylece başka bir cihazda kanıtlanan e-posta `ansekai_player`'da da görünür.

#### `ansekai_forgot_password`, `ansekai_reset_password`
Parolasını unutan oyuncu için, oturum gerekmez. Birincisi e-postayı ve bir dil alır, gövdesi `{"ticket"}`'tır; kimsenin kullanmadığı bir e-posta için de cevap aynıdır. İkincisi o bileti, e-postadaki kodu ve yeni parolayı alır. Bununla oyuncunun bütün oturumları biter ve kimse içeri alınmaz, bu yüzden oyun ardından `ansekai_login` çağırır. `language`, "tr" ya da "en-US" gibi bir metindir: "tr" ile başlayan Türkçe, NULL ve geri kalan her şey İngilizce e-posta verir. Hatalar: oyunun panelde gönderebilecek bir e-posta hesabı yokken "mail_off", "wrong_code", beş yanlış koddan sonra ya da bilet çok eskiyse "code_expired".

#### `ansekai_verify_email`, `ansekai_change_email`, `ansekai_confirm_email`
Oturum açmış oyuncu için. Verify, hesabın e-postasına bir kod yollar, gövdesi `{"ticket"}`'tır. Change, yeni e-postayı, isteyenin kim olduğunu kanıtlayan parolayı ve bir dil alır, gövdesi `{"ticket", "currentCode"}`'dur: yeni adrese bir kod gider, `"currentCode": true` ise hesabın şu anki adresine de ayrı bir kod gitmiştir. Confirm ikisinden birini bilet ve kodla bitirir, `current_code` eski adresin kodu ya da NULL'dır. Gövdesi `verified` değeri true olan `{"player"}`'dır, oturum devam eder ve oturum dinleyicisi `ANSEKAI_UPGRADED` duyar. E-posta değiştiyse oyuncunun diğer bütün oturumları biter.

#### `ansekai_cancel`
Bir çağrıyı döndürdüğü kimlikle durdurur; callback'i `ansekai_poll` üzerinden "aborted" ile çalışır. Sırada bekleyen hiç gönderilmez. Zaten ağda olan sunucuda çalışmış olabilir; cevabı atılır. Yüklemeler (upload), indirmeler (download) ve sırada bekleme gerçekten durur.

#### `ansekai_content`
Panelin yayımladığı metinleri ve uzaktan yapılandırmayı alır. NULL ya da "" dil varsayılan demektir. Cihaz son sürümü saklar; bu yüzden "değişmedi" durumunda ya da ağ yokken saklanan hatasız döner. Hiçbir şey yayımlanmamışken "no_content" hatası. Hiçbir oyuncunun oturum açmış olması gerekmez.

#### `ansekai_session_reason` (enum)
`ANSEKAI_SIGNED_IN` = 1, `ANSEKAI_SIGNED_OUT` = 2, `ANSEKAI_SESSION_ENDED` = 3 (sunucu bitirdi, hata "not_signed_in" ya da "token_expired"), `ANSEKAI_UPGRADED` = 4 (misafir bir e-posta ya da Google hesabı aldı, veya oyuncu e-postasını kanıtladı ya da değiştirdi, oyuncu aynı kalır).

#### `ansekai_session_change` (struct) ve `ansekai_session_callback`
`reason`, `player` (JSON ya da NULL), `error` (yalnızca SESSION_ENDED için). Callback `void (*)(void *user, const ansekai_session_change *)` biçimindedir.

#### `ansekai_on_session`
Aynı anda tek dinleyici; yenisi eskisinin yerini alır; NULL durdurur. `ansekai_poll` üzerinden tetiklenir.

#### `ansekai_change` (struct) ve `ansekai_change_callback`
Değişen bir Realtime Database değeri: `subscription`, `path`, `value` (JSON, silindiyse "null"), `deleted`, `revision` (int64, yolun her değişiminde artar).

#### `ansekai_subscribe` / `ansekai_unsubscribe`
Subscribe bir yolda şu an olanı ve altındaki her değişikliği dinler (boş yol tüm oyunu dinler). İstemci, bir şey dinlendiği sürece bir WebSocket açık tutar, yeniden bağlanır ve geride kalanı yakalar. Bir abonelik kimliği ya da 0 döndürür. Unsubscribe onu durdurur; istemcide zaten bekleyen bir değişiklik teslim edilmez.

#### `ansekai_room_event_type` (enum)
`ANSEKAI_ROOM_JOINED` = 1, `MESSAGE` = 2, `STATE` = 3, `CLOSED` = 4, `KICKED` = 5, `LOST` = 6 (bağlantı koptu, oda bitmedi), `FAILED` = 7 (katılım başarısız, `error` nedenini söyler), `SYNC_SPAWNED` = 8, `SYNC_DESPAWNED` = 9, `SYNC_CORRECTED` = 10, `SYNC_AUTHORITY` = 11. Veri biçimleri başlıkta her sabitin yanında yazılıdır; yukarıdaki protokol olaylarıyla eşleşirler.

#### `ansekai_room_event` (struct) ve `ansekai_room_callback`
`room` (`ansekai_join`'den gelen tutamaç), `type`, `data` (JSON metni), `error` (yalnızca FAILED ile).

#### `ansekai_match`
Bir şablonun odası için sırada bekler. Cevap, eşleştirme bir oda açtığında gelir; gövdesi odadır; sonra ona katıl. NULL ya da boş bölge en hızlı bölge demektir. Bekleme istemcinin bir thread'ini tutar (bu yüzden `threads`, aynı anda kaç bekleme artı çağrı çalışabileceğini sınırlar).

#### `ansekai_assigned_callback` / `ansekai_on_assigned`
Oyunun kodu (oyuncuyla `ansekai.rooms.create` çağıran bir plugin gibi) bu oyuncuyu bir odaya gönderdiğinde duyar. Dinleyici ayarlıyken istemci her 2 saniyede bir sorar. Callback oda JSON'unu alır; "id"si ile katıl. NULL durdurur.

#### `ansekai_cancel_match`
Bu istemcinin sıradaki her beklemesini durdurur; o çağrılar "aborted" ile biter.

#### `ansekai_join`
Açık bir odaya kimliğiyle katılır; bir oda tutamacı ya da 0 döndürür. `binary` 1 binary biçimi kullanır (daha küçük, vektörleri vardır); 0 JSON kullanır. JSON'da vektör `{"$v":[x,y,z]}` biçimindedir.

#### `ansekai_room_send`
Oda koduna JSON gönderir (`ansekai.on("message")` içinde duyulur). Callback, odanın ne zaman aldığını söyler.

#### `ansekai_room_input`
Aynısı, hiçbir şey beklemeden, her kare gönderilen input'lar için. Oda yoksa 0 döndürür.

#### `ansekai_room_leave`
Odadan ayrılır; oda kodu leave'i duyar; tutamaç çalışmaz olur.

#### `ansekai_room_protocol`
"websocket", "webtransport", "tcp" ya da "udp" döndürür; kalmamış bir oda için NULL.

#### `ansekai_room_time`
1970'ten beri saniye cinsinden oda saati (oda kodundaki `ansekai.room.time()` ile aynı); kalmamış bir oda için 0.

#### `ansekai_room_ping`
Saniye cinsinden gidiş-dönüş süresi; ölçülmeden önce negatif.

#### `ansekai_room_render_time`
Diğerlerinin çizildiği an: oda saati eksi `delay` (delay 0 ya da daha azsa 0.1). Diğerlerini bu zamanda bir timeline'dan çiz ve bunu bir atışla (shot) birlikte gönder; böylece oda atışı aynı ana karşı kontrol eder.

#### `ansekai_shape_kind` (enum)
`ANSEKAI_SHAPE_CAPSULE` = 0, `SPHERE` = 1, `BOX` = 2.

#### `ansekai_sync_options` (struct)
`size`, `prefab`, `data` (en çok 1 KB JSON), `shape`, `radius` (0.4), `height` (1, kapsülün düz kısmı), `box[3]` (1x1x1), `center[3]` (0), `max_speed` (0 hız kontrolü yok demektir), `step` (0.3, bu yükseklikteki merdivenler duvar sayılmaz), `skin` (0.08), `position[3]`, `rotation[4]` (x, y, z, w). Varsayılanları `ansekai_sync_options_init` ayarlar. `shape` ile `skin` arasındaki alanlar yalnızca Ansekai 1.18'e kadar olan sunucularda geçerlidir: daha yeni olanlar, `prefab` için odanın şablonunda panelden ayarlananla denetler. SDK bunları eski sunucular için göndermeyi sürdürür.

#### `ansekai_sync_options_init`
Bu varsayılanları ayarlar.

#### `ansekai_sync_spawn` / `ansekai_sync_despawn`
Bu oyuncunun hareket ettirdiği bir nesne yaratır (cevap gövdesi `{"object": number}`) ya da birini kaldırır (diğerleri SYNC_DESPAWNED duyar).

#### `ansekai_sync_move`
Kendi nesnesinin şu anki yerini her karede, beklemeden verir. `velocity` NULL olabilir. Kendi olmayan bir nesne ya da kalmamış bir oda için 0 döndürür.

#### `ansekai_sync_sample`
Başka bir oyuncunun nesnesinin bir oda zamanında nerede olduğunu, snapshot'lar arasında harmanlanmış olarak verir; `ansekai_room_render_time` ile kullan. İlk snapshot'tan önce 0 döndürür.

#### `ansekai_room_state`
`ansekai.room.state` ile kodun yazdığı her şeyi tek bir JSON nesnesi olarak bir tampona (buffer) yazar, `ansekai_player` gibi.

#### `ansekai_timeline` ve fonksiyonları
`ansekai_timeline_create(count, kept_seconds)`, `_destroy`, `_push(time, values)`, `_sample(time, angles, out)`, `_clear`. Oda zamanına göre sayı snapshot'ları (başka bir oyuncunun x, y, z ve dönüşü). Bir timeline, onu kullanan thread'e aittir; client gerektirmez. En yeni olanın gerisinde `kept_seconds` kadar snapshot kalır (0 ya da daha azsa 1). En yeniden eski birini push etmek onu yerine koyar; zamanı ya da bir sayısı sonlu olmayan snapshot alınmaz. `angles` içindeki i. bit, i. sayıyı kısa yoldan dönen radyan cinsinden bir açı olarak işaretler. Snapshot yokken ya da zaman bir sayı değilken sample 0 döndürür.

#### `ansekai_upload`, `ansekai_upload_file`, `ansekai_download`, `ansekai_download_file`
Dosya depolama. Baytlar storage modülünü izler: kendi WebSocket'i ya da bir WebTransport akışı, aksi halde HTTPS. Diğer storage çağrıları (`storage.list`, `info`, `update`, `delete`, `url`) `ansekai_call` üzerinden gider. `options` JSON ya da NULL'dır: `{"name","access","folder","contentType"}`; `"id"` ile baytlar o dosyanın yerini alır ve kimliği kalır. Upload baytları dönmeden önce kopyalar. Upload_file diskten parça parça okur, asla bütün olarak değil; seçenekler aksini söylemedikçe ad dosya adıdır. Download belleğe okur (`body`, `body_size`; `offset` ve `length` bir parçayı okur, length 0 sona kadar okur). Download_file önce `path.part` dosyasına yazar ve yalnızca tüm baytlar geldiğinde `path`'e taşır; ağ yüzünden kopan ya da oyunun durdurduğu bir indirme `path.part` ve `path.part.etag` dosyalarını saklar, böylece aynı yola yapılan sonraki indirme devam eder; değişmiş bir dosya baştan başlar. Diğer hatalar geride bir şey bırakmaz. Gövde `{"path","size"}` biçimindedir.

#### `ansekai_transfer_progress`
Bir aktarım sürerken 1, bittiyse ya da hiç olmadıysa 0 döndürür; `done` ve `total` değerlerini doldurur (bilinmiyorken total 0).

#### `ansekai_cancel_transfer`
`ansekai_cancel` ile aynıdır.

#### `ansekai_protocol`
Bir modülün şu anda kullandığı bağlantı ("http", "websocket", "webtransport", "tcp", "udp").

#### `ansekai_player`
Oturum açmış oyuncunun JSON'unu (sunucuya sormadan) bir tampona yazar. Kapanış sıfırı dahil gereken boyutu döndürür, kimse oturum açmamışsa 0. Boyutu öğrenmek için tamponu NULL vererek bir kez çağır.

### `src/capi.cpp` — C++ `Client` üstüne gerçeklenen C API

Her fonksiyon ince bir sarmalayıcıdır: işaretçileri kontrol eder, metinleri ve JSON'u dönüştürür, `Client`'ı çağırır, her istisnayı (exception) yakalar (bir C++ istisnası asla C'ye geçmemelidir) ve 0 / NULL / hiçbir şey döndürür. Dosya `client.hpp` ve `timeline.hpp` dosyalarını include eder.

#### `ansekai_client` (struct tanımı)
`std::shared_ptr<Client> client` tutar. `ansekai_poll` çalıştığı sürece bir kopya alır; böylece client'ı yok eden bir callback bu struct'ı hemen, `Client`'ı ise poll bitince serbest bırakır.

#### `has` (iki şablon, anonim bir namespace içinde)
Özel. Options struct'ının bir alanının oyunun doldurduğu `size` içinde kalıp kalmadığını söyler. Bu sürüm numarası hilesidir: daha eski, daha küçük bir struct ile derlenmiş eski bir oyun yalnızca bildiği alanları ayarlar; yeni alanlar okunmaz, bu yüzden varsayılanlarını korurlar. Biri `ansekai_sync_options` için, biri `ansekai_options` için iki aşırı yükleme (overload) vardır. Hesap: alanın sonu = offset + sizeof(Field), `options->size` ile karşılaştırılır.

#### `text`
Özel. `const char*` değerini `std::string`'e çevirir, NULL boş olur.

#### `adapt`
Özel. Bir C callback'ini ve user işaretçisini C++ `Done` callback'ine sarar. Çağrıldığında C++ `Result`'tan yığın (stack) üzerinde bir `ansekai_result` kurar (boşsa error NULL) ve C callback'ini çağırır. Metinler `Result`'tan ödünç alınmıştır, bu yüzden yalnızca callback sırasında yaşarlar. NULL bir callback hiçbir şey yapmayan bir işleme (no-op) dönüşür: çağrı yine çalışır, cevabı kimse duymaz. Her çağrı fonksiyonu tarafından kullanılır.

#### `start`
Özel. Çağrılar için ortak yol: client yoksa 0 döndürür, aksi halde try/catch içinde `Client::call(method, params, session, adapt(...))` çağırır. `Session`, cevabın girişi (login) değiştirip değiştirmediğini client'a söyler (aşağıya bak).

#### `account`
Özel. C metinlerinden `{"email","password"}` JSON'unu kurar.

#### `ansekai_version`
`ANSEKAI_SDK_VERSION` değerini döndürür (CMake'ten gelen derleme tanımı).

#### `ansekai_options_init`
NULL'ı yok sayar. `memset` ile sıfırlar, `size = sizeof(*options)`, `timeout_ms = 10000`, `threads = 3` ayarlar.

#### `ansekai_create`
NULL'ı ve `storage_path` offset'inden küçük bir struct'ı reddeder (yani en azından `size`, `url` ve `game_key` bulunmalıdır). Her alanı yalnızca `has(...)` oyunun onu bildiğini söylüyorsa kopyalar; `timeout_ms` ve `threads` yalnızca 0'ın üzerindeyse kullanılır; `sdk` yalnızca boş değilse. `ansekai::Options` ve `Client` kurar. `client->problem()` boş değilse (`Client` kurucusu bunu `invalid_url`, `invalid_key` ya da TLS kurulum hatasına ayarlar) NULL döndürür ve client serbest bırakılır. Herhangi bir istisna NULL verir. Motor sarmalayıcıları ve `examples/` içindeki her örnek tarafından çağrılır.

#### `ansekai_destroy`
Önce `Client::close()`, böylece artık callback çalışmaz, sonra `delete client` (NULL sorun değil). `Client` son tutanıyla birlikte gider: burada, ya da bunun içinden çağrıldığı `ansekai_poll` biterken.

#### `ansekai_poll`
`Client`'ı paylaşılan işaretçinin bir kopyasıyla tutar ve `Client::poll()`'u try/catch içinde çağırır; çalışan callback sayısını döndürür. Oyunun bir callback'inin attığı istisna bu poll'u 0 ile bitirir, arkasındaki callback'ler bir sonrakinde çalışır.

#### `ansekai_call`
`params` değerini `json::parse(..., allow_exceptions = false)` ile ayrıştırır. NULL bir metodu, ayrıştırılamayan JSON'u ya da nesne olmayan bir JSON'u reddeder. `Session` rolünü metot adına göre seçer: `auth.register`, `auth.login`, `auth.guest`, `auth.google` `Start`; `auth.upgrade` ve `auth.confirm` `Upgrade`; `auth.logout` `End`; `auth.me` `Me`; geri kalan her şey `None`. Bu yüzden `auth.login` için genel bir çağrı da oturumu tıpkı `ansekai_login` gibi kaydeder. Sonra `start(...)`.

#### `ansekai_register`, `ansekai_login`, `ansekai_guest`, `ansekai_upgrade`, `ansekai_google`, `ansekai_upgrade_google`, `ansekai_logout`, `ansekai_me`
Her biri sabit bir metot adı, parametreler (e-posta çağrıları için `account(...)`, Google için `{"idToken": ...}`, guest/logout/me için boş nesne) ve bir oturum rolüyle `start` çağırır: register, login, guest ve google `Start` kullanır; iki upgrade da `Upgrade` kullanır (`ansekai_upgrade_google`, protokole uygun olarak `idToken` ile `auth.upgrade` metodunu kullanır); logout `End`; me `Me`. NULL e-posta, parola ya da token boş metne dönüşür (sunucu bu durumda hata ile cevap verir).

#### `ansekai_forgot_password`, `ansekai_reset_password`, `ansekai_verify_email`, `ansekai_change_email`, `ansekai_confirm_email`
Her biri kendi metoduyla (`auth.forgot`, `auth.reset`, `auth.verify`, `auth.email`, `auth.confirm`) `start` çağırır. Dil `locale` olarak gider; change parametrelerini `account(...)` ile kurar ve dili ekler. İlk dördü `None` rolünü kullanır, buradaki oturumda hiçbir şeyi değiştirmez. Confirm `Upgrade` kullanır: yükseltmede olduğu gibi oturumdaki oyuncu değişir ve oturum devam eder. Her NULL boş metin olur, bu yüzden NULL dil İngilizce demektir ve NULL `current_code` ikinci bir kod istenmediğini söyler.

#### `ansekai_on_session`
Oturum dinleyicisini ayarlar ya da temizler. C++ dinleyicisi `SessionChange`'i C struct'ına çevirir (`player` ve `error` boşken NULL) ve C callback'ini çağırır. Dinleyiciyi ayarlarken oluşan istisnalar yutulur (try/catch, daha sonra `ansekai_poll` içinde çalışan oyun callback'ini sarmaz).

#### `ansekai_subscribe`
Bir callback gerektirir (NULL 0 verir). `Client::realtime().subscribe(path, lambda)` çağırır, lambda bir `ansekai_change` kurar ve C callback'ini çağırır (`deleted` 1/0 olarak). Abonelik kimliğini döndürür.

#### `ansekai_unsubscribe`
`realtime().unsubscribe(id)` çağırır; hataları yok sayar.

#### `ansekai_protocol`
Beş statik metinden birini döndürür, böylece oyun işaretçiyi saklayabilir. Bilinmeyen değerler ve hatalar "http"ye eşlenir.

#### `parsed` ve `copy_out` (özel, ikinci anonim namespace)
`parsed(text)` JSON'u ayrıştırır, NULL metin `null` demektir; bozuk JSON için hiçbir şey döndürmez, böylece bozuk girdi bir şey dışarı çıkmadan reddedilir. `copy_out(text, buffer, size)` en çok `size - 1` bayt artı bir sıfır kopyalar ve her zaman `text.size() + 1` döndürür, böylece çağıran bir tampon boyutlandırabilir.

#### `ansekai_content`
`Client::content(language, adapt(...))` çağırır.

#### `ansekai_match`
Bir şablon adı gerektirir. `Client::match(template, region, done)` çağırır.

#### `ansekai_cancel_match`
Yalnızca bir sayacı artıran `Client::cancel_matches()` fonksiyonunu çağırır.

#### `ansekai_join`
Bir oda kimliği gerektirir. `Client::join(id, binary != 0, lambda)` çağırır; lambda bir `ansekai_room_event` kurar (boşsa error NULL) ve C callback'ini çağırır; NULL bir callback onu no-op yapar. Tutamacı döndürür.

#### `ansekai_room_send`
`message` değerini JSON olarak ayrıştırır (bozuk ya da NULL-client 0 verir) ve `Client::room_send(room, value, done)` çağırır. NULL bir `message` değerinin JSON `null` olarak okunduğunu ve gönderildiğini unutma.

#### `ansekai_sync_options_init`
Sıfırlar, sonra `size`, capsule şekli, radius 0.4, height 1, box 1x1x1, step 0.3, skin 0.08 ve rotation w = 1 (birim, identity) ayarlar.

#### `ansekai_sync_spawn`
NULL options'ı ya da `rotation` (son alan) alanını içermeyecek kadar küçük options'ı reddeder. Spawn JSON'unu kurar: `shape` (`kind` capsule/sphere/box tablosundan, aralık dışı bir şekil capsule olur; `radius`, `height`, `size`, `center`), `maxSpeed`, `step`, `skin`, `position`, `rotation` ve ayarlıysa `prefab`. `data` JSON olarak ayrıştırılır; bozuk JSON çağrının 0 döndürmesine yol açar. `Client::sync_spawn` çağırır. İsimler PROTOCOL.md içindeki `sync.spawn` verisiyle eşleşir.

#### `ansekai_sync_despawn`
`Client::sync_despawn(room, object, done)` çağırır.

#### `ansekai_sync_move`
Position ve rotation gerektirir. `Client::room(room)` ile odayı bulur ve `move(object, position, rotation, velocity or zero)` çağırır. 1 ya da 0 döndürür.

#### `ansekai_sync_sample`
Odayı bulur ve `sample(object, time, position, rotation, velocity or a throwaway)` çağırır. 1 ya da 0 döndürür.

#### `ansekai_room_input`
JSON'u ayrıştırır, odayı bulur, `input(value)` çağırır; 1 ya da 0.

#### `ansekai_room_leave`
`Client::leave(room)` çağırır.

#### `ansekai_room_protocol`
Odayı alır; kalmamışsa NULL. Protokolünü dört statik metinden birine eşler (başka her şey "websocket" olur).

#### `ansekai_room_time`, `ansekai_room_render_time`, `ansekai_room_ping`
Time: `server_time()` ya da kalmamış bir oda için 0.0. Render time: `server_time()` eksi delay (delay 0'ın üstünde değilse 0.1), kalmamış oda için 0.0. Ping: `ping()` ya da -1.0.

#### `ansekai_room_state`
`copy_out(room->state_json(), buffer, size)` çağırır, kalmamış oda için 0.

#### `ansekai_player`
`Client::player()` değerini alır. Boş ya da "null" 0 verir. Aksi halde `copy_out` gibi kopyalar (kod yeniden yazılmıştır) ve metin uzunluğu + 1 döndürür (tampon çok küçük olsa bile metnin tamamı).

#### `file_options`, `from_disk`, `type_of`, `send_file` (özel, üçüncü anonim namespace)
`file_options`: JSON seçenekleri; NULL boş nesne demektir; seçenekler nesne değilse hiçbir şey. `from_disk`: dosyayı `fopen` ile açar, `std::filesystem::file_size` ile ölçer, `size`, bir `read` fonksiyonu (`fread`) ve bir `rewind` fonksiyonu (başa `fseek`) içeren bir `http::Source` döndürür; FILE paylaşılır, böylece yükleme sürdüğü sürece açık kalır ve sonunda kapanır; dosya açılamazsa ya da ölçülemezse NULL döndürür. `type_of`: küçük harfe çevrilmiş dosya uzantısından bir content type tahmin eder (png, jpg, jpeg, webp, gif, json, txt, ogg, mp3, wav, mp4), aksi halde `application/octet-stream`; sunucu onu saklar ve indirmelerde döndürür. `send_file`: `Client::upload(source, options, done)` çağırır.

#### `ansekai_upload`
Boyut 0 değilse nesne options ve veri gerektirir. Baytları paylaşılan bir `std::string` içine kopyalar, üzerine bir `Source` kurar (`read` için bir offset sayacıyla, `rewind` ile sıfırlanır; istek yeniden gönderilmesi gerektiğinde, örneğin bir yönlendirmeden sonra, rewind kullanılır), sonra `send_file`.

#### `ansekai_upload_file`
Seçeneklerde ne `name` ne de `id` varsa `name` değerini (yolun dosya adı) doldurur, eksikse `contentType` değerini `type_of` ile doldurur. Sonra `send_file(from_disk(path), ...)`. Eksik dosya 0 verir.

#### `ansekai_download`
`Client::download(id, offset, length, "", done)` çağırır; boş yol belleğe demektir.

#### `ansekai_download_file`
Boş olmayan bir yol gerektirir. `Client::download(id, 0, 0, path, done)` çağırır.

#### `ansekai_transfer_progress`
`Client::progress(request, moved, whole)` çağırır; her zaman iki çıktıyı da yazar (çalışmıyorsa 0) ve 1 ya da 0 döndürür.

#### `ansekai_cancel_transfer` ve `ansekai_cancel`
İkisi de `Client::cancel(request)` çağırır; aynıdırlar.

#### `ansekai_timeline` (struct tanımı)
`ansekai::Timeline` sarar.

#### `ansekai_timeline_create`, `_destroy`, `_push`, `_sample`, `_clear`
Create, count 0'ı reddeder ve istisnaları yakalar. Destroy siler. Push ve sample NULL argümanları reddeder; sample 1 ya da 0 döndürür. Clear boşaltır. Thread güvenliği yoktur: timeline başına bir thread.

#### `ansekai_on_assigned`
`Client::on_assigned` üzerindeki atanmış oda (assigned-room) dinleyicisini ayarlar ya da temizler. Lambda oda JSON metnini C callback'ine iletir. `Client` içinde poll yalnızca bir oyuncu token'ı varken sorar ve dinleyici en son bildirdiği oda kimliği için tekrar tetiklenmez.

## Ayarlar, sabitler ve sınırlar

| Name | Value | Meaning |
| --- | --- | --- |
| `timeout_ms` varsayılanı | 10000 | tek bir çağrı için süre |
| `threads` varsayılanı | 3 | aynı anda ağda bekleyebilecek çağrılar (bir eşleştirme beklemesi birini tutar) |
| `insecure_tls` | 1 or 0 | sertifika denetimini yalnızca localhost, 127.x ve ::1 için atlar |
| sync varsayılanları | radius 0.4, height 1, box 1x1x1, step 0.3, skin 0.08, rotation (0,0,0,1) | `ansekai_sync_options_init` tarafından ayarlanır |
| `ansekai_on_assigned` poll | 2 seconds | istemcinin atanmış oda için ne sıklıkla sorduğu |
| Realtime ping | 20 s | WebSocket revision denetimi |
| Reconnect | 1 s, 30 s'ye kadar ikiye katlanır, artı rastgele | kopan WebSocket |
| `sync.spawn` verisi | en çok 1 KB, oyuncu başına 8 nesne, oda başına 256 | PROTOCOL.md'den |
| Binary iç içe geçme | 32 levels | değer derinliği |
| UDP istek boyutu | yaklaşık 1400 bayt | daha büyüğü HTTP üzerinden gider |
| UDP yeniden gönderim | her 250 ms | istek yeniden denemesi |
| TCP çerçevesi | en çok 16 KB | sunucu sınırı |
| WebTransport datagramı | 1000 bayt | daha büyüğü akışa gider |
| WebTransport bekleme | 4 s sonra WebSocket; canlı tutma 10 s; sunucu 30 s'de düşürür | |
| Link oturumu sessizliği | 5 dakika | sunucu oturumu unutur |
| Link üzerinde ping'ler | UDP'de 5 s, diğerlerinde 20 s | realtime modülü |
| `ANSEKAI_SDK_VERSION` | CMake içindeki proje sürümü | `ansekai_version` tarafından döndürülür |

## Isıran şeyler (Things that bite)

- `size` alanı sürüm kapısıdır. Her zaman önce `ansekai_options_init` / `ansekai_sync_options_init` çağır. `size`'ı elle yanlış ayarlayan bir oyunda alanlar yok sayılır. `ansekai_create`, en az `storage_path` offset'ine kadar olmasını ister. `ansekai_sync_spawn`, struct'ın `rotation` alanına ulaşmasını ister.
- `ansekai_options` ve `ansekai_sync_options` içindeki yeni alanlar yalnızca sona eklenmeli ve `capi.cpp` içinde `has(...)` ile okunmalıdır. Sırayı değiştirmek eski binary'leri bozar.
- `ansekai_result`, change struct'ları ve oda olaylarındaki metinler ödünç alınmıştır. Callback dönünce ölürler. Kopyala.
- Tüm callback'ler `ansekai_poll` içinde çalışır, asla SDK thread'lerinden değil. Oyun hiç poll yapmazsa hiçbir şey duymaz.
- Bir çağrıdan 0 dönmesi, hiçbir callback'in gelmeyeceği anlamına gelir. Onu bekleme.
- `ansekai_cancel` callback'i "aborted" ile çalıştırır (yine poll üzerinden). Zaten ağda olan bir çağrı sunucuda çalışmış olabilir.
- `ansekai_call` oturum rolünü metot adına göre seçer. Oturumu değiştiren yeni bir auth benzeri metot oraya eklenmelidir, yoksa oturum kaydedilmez.
- Hiçbir istisna C'ye geçemez. İşi istisna fırlatabilen her fonksiyon `guarded(otherwise, work)` ya da kendi try/catch'i içinde çalışır ve kalmamış bir client için ne veriyorsa onu verir.
- NULL message ile `ansekai_room_send` JSON `null` gönderir (parsed, NULL'ı `null` sayar), reddedilmez.
- Bir callback başka bir thread'de çalışırken `ansekai_destroy` çağırmak oyunun hatasıdır: poll ve destroy aynı thread'e aittir. Callback'in içinden çağırmak sorun değildir, client poll ile birlikte biter.
- `connection_lost` ve `timeout` hiçbir şey olmadığını söylemez. Onlardan sonra `data.increment`'i yeniden gönderen bir oyun iki kez ekleyebilir.
- `ansekai_player` ve `ansekai_room_state` sıfır dahil gereken boyutu döndürür. `size`'dan büyük bir dönüş, metnin kesildiği anlamına gelir.
- `ansekai_room_protocol` ve `ansekai_protocol` statik metin döndürür. `ansekai_protocol` bilinmeyeni "http"ye eşler, ama `ansekai_room_protocol` bilinmeyeni "websocket"e eşler.
- `path`'e yapılan bir indirme ağ kopunca `path.part` ve `path.part.etag` dosyalarını bırakır. Devam (resume) istiyorsan onları silme.
- PROTOCOL.md sözleşmedir. Koddaki teli değiştirirsen önce sayfayı değiştir.

## Nasıl değiştirilir

1. Yeni bir C fonksiyonu ekle (örneğin yeni bir çağrı kısayolu). Onu `include/ansekai/ansekai.h` içinde `ANSEKAI_API` ve aynı tarzda bir yorumla bildir. `src/capi.cpp` içinde tanımla: `client && client->client` kontrol et, bir `json` kur ve `start(client, "module.method", params, Session::None, callback, user)` çağır. `src/exports.map` içinde değişiklik gerekmez: `ansekai_*` ile eşleşen her sembolü dışa aktarır ve gerisini gizler. `CHANGELOG.md` içinde Unreleased altına bir satır ekle ve herhangi bir sürümü yükseltmeden önce sor. Gerekirse örnekleri ya da motor sarmalayıcılarını güncelle.
2. `ansekai_options`'a bir alan ekle. Onu `ansekai.h` içinde struct'ın sonuna ekle, sıfır değilse varsayılanını `ansekai_options_init` içinde ayarla ve `ansekai_create` içinde `if (has(options, &options->new_field))` altında oku. Üyeyi `client.hpp` içindeki `ansekai::Options`'a ekle ve `client.cpp` içinde kullan.
3. Sync spawn options'a bir alan ekle. `ansekai_sync_options`'a ekle, varsayılanı `ansekai_sync_options_init` içinde ayarla, `ansekai_sync_spawn` içindeki `spawn` JSON'una ekle (eski son alan değilse `has` ile koru). Sunucu tarafı önce onu anlamalıdır (bkz. PROTOCOL.md, Synced objects).
4. Yeni bir oda olayı türü ekle. `ansekai_room_event_type` sonuna bir sabit ekle (değer 12 ve üstü), veri biçimini belgele ve `Client`/`rooms.cpp`'nin aynı numarayla bir `RoomEvent` üretmesini sağla; `ansekai_join` zaten `static_cast<int>(type)` iletir.
5. Protokolü değiştir. Önce `PROTOCOL.md`'yi düzenle, sonra taşıma dosyalarını (`http.cpp`, `websocket.cpp`, `link.cpp`, `webtransport.cpp`, `rooms.cpp`, `wire.cpp`) ve Web SDK'yı, sonra Native testlerini.
