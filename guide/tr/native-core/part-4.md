# native-core — bölüm 4: realtime, rooms, road, siv, storage, timeline, tls

## Bu bölüm nedir

Ansekai bir oyun backend'idir. Native SDK, bir oyunun Ansekai ile konuşmak için bağladığı C++20 kütüphanesidir. Bu bölüm kütüphanenin "ikinci yarısını" içerir: canlı veriyi dinleyen, odalara katılan, diskte küçük şeyler saklayan, konumları zaman içinde harmanlayan ve TLS konuşan parçalar.

Önce bilinmesi gereken kelimeler:

- **Client** = bir oyunun oluşturduğu tek nesne. Diğer her şeye sahiptir (bkz. `client.hpp`, başka bir bölüm).
- **Home** = oyunu tutan sunucu. **Main** merkezi sunucudur. **Node** bölgesel bir sunucudur. **Room** (oda), bir sunucuda oyuncuların buluştuğu ve odanın kodunun çalıştığı canlı maçtır. **Plugin**, sunucuda çalışan bir betiktir (Luau). **Kumi**, Luau betikleri yapmanın görsel yoludur.
- **Realtime Database** = yolları `lobby/players/7` gibi olan bir JSON değerleri ağacı. Bir oyun bir yolu "dinleyebilir" ve o yol değiştiğinde haber alır.
- **Link** = TCP veya UDP üzerinden uzun ömürlü bir bağlantı (`link.hpp`). **WebSocket** ve **WebTransport** diğer uzun ömürlü yollardır. **Road** (yol) ortak fikirdir: açık kalan ve çağrıları taşıyan bir bağlantı.
- **Self packet** = bir link'in gönderdiği mühürlü (şifreli + doğrulanmış) paket. Onları `siv.cpp` mühürler.
- **World / sync** = konumunu ve dönüşünü (rotation) odanın paylaştığı nesneler (oyuncular, eşyalar). **Tsunagi**, Ansekai'nin sunucu tarafındaki io_uring ağ motorudur, **Kura** sunucunun nesne deposudur; ikisi de burada doğrudan kullanılmaz, bu bölümün konuştuğu şeyin sunucu tarafıdır.

Bu bölümde olanlar: `realtime.*` (veritabanı değişikliklerini dinleme), `rooms.*` (oyuncunun içinde olduğu tek oda ve nesnelerin senkronu), `road.hpp` (bir yolun arayüzü), `roots.hpp` (yerleşik güvenilir sertifikalar), `siv.*` (AES-GCM-SIV şifreleme), `storage.*` (cihazdaki küçük bir JSON dosyası), `timeline.*` (zaman içinde sayı anlık görüntüleri) ve `tls.cpp` (TLS bağlantıları).

Not: `PROTOCOL.md` bu bölümün dosya listesinde yok, bu yüzden özeti burada değil. Bu bölümde ise bir odanın okuduğu ve yazdığı tel formatı (wire format) parçaları var (`Room::bytes` ve `Room::move` içindeki paket türleri).

## Baştan sona nasıl çalışır

### Realtime

```
game: client.realtime().subscribe("lobby", listener)
   -> Realtime::subscribe  -> starts thread running Realtime::loop (first listener only)
loop:
   not connected  -> connect()  (a realtime.ping call; ok => connected, every path becomes "fresh")
   connected      -> watch(path) for every fresh path: realtime.subscribe, then list pages,
                     deliver() each entry; then deliver "deleted" for known paths that vanished
                  -> ping() every 20 s (5 s on UDP): realtime.ping, compare revision,
                     if a path knows less: realtime.sync since=<oldest known> and deliver() what was missed
   server pushes an event on the socket -> Client calls Realtime::push -> deliver()
   socket dies -> Client calls Realtime::lost -> reconnect with backoff
deliver(): every listener remembers the revision it heard of each path, drops duplicates, queues its call with client_.later
           (the game's own thread runs it when it polls)
```

### Rooms

```
Client joins a room: makes Room, then Room::attach(socket | link | transport, info)
   attach -> listen(...) on the road, then hello(): say("hello") -> emits RoomEvent::Joined
road delivers a message -> Room::text (JSON format) or Room::bytes (binary format)
   -> clock / change / event -> emit(...) -> client_.later -> RoomListener on the game thread
game calls say(), input(), spawn(), move() ... -> sent on whichever road the room has
leave() -> say("leave") then end(); destructor closes the road
```

### TLS

```
Config (once per client): roots + random numbers + ticket cache
Session::handshake: try TLS 1.3 with picotls (X25519MLKEM768 key exchange first)
   if the server refuses the version -> close, reconnect, speak TLS 1.2 with Mbed TLS (classic)
Session::send / receive: same API for both stacks
```

## Dosyalar

### `src/realtime.hpp` — Realtime sınıfı ve türleri

`Change`, `Listener` ve `Realtime` bildirimlerini içerir. `client.hpp` ve `realtime.cpp` tarafından dahil edilir.

#### `struct Change`
Bir dinleyicinin (listener) duyduğu şey. Alanlar: `subscription` (`subscribe`'ın döndürdüğü id), `path`, `value` (JSON metni, silindiğinde `"null"`), `deleted` (bool), `revision` (sunucunun bu değişiklik için numarası; yüksek olan daha yenidir).

#### `using Listener`
`std::function<void(const Change &)>`. Bir oyunun `subscribe`'a verdiği fonksiyon.

#### `class Realtime`
Bir oyunun duyduğu haliyle Realtime Database, kendi bağlantısında. Kopyalanamaz. Bilmeye değer üyeler: `thread_` (işçi), `mutex_` ve `wake_` (kilit ve uyandırma), `listeners_` (id'den bir `Heard`'e: yolu, dinleyicisi ve `seen`, yani her yol için duyduğu en yeni `Seen` revision'ı; çünkü bir değişiklik iki kez gelebilir ve aynı yoldaki başka bir dinleyici orada şimdi olanla başlar), `known_` (izlenen her yol için, o yolda hiçbir şeyin eksik olmadığı revision), `fresh_` (sunucunun henüz göndermediği yollar), `forgotten_` (artık kimsenin duymadığı yollar), `connected_`, `refresh_`, `next_ping_`, `retry_at_`, `retry_ms_`, `worked_` (bu bağlantıda ilk yolun ne zaman duyulduğu), `next_id_`.
Açık metotlar aşağıda `realtime.cpp` altında anlatılır.

### `src/realtime.cpp` — Realtime'ın çalışan iş parçacığı

Üstteki sabitler: `kPing` (20 sn), `kUdpPing` (5 sn), `kFirstRetryMs` (1000), `kLastRetryMs` (30000), `kSteady` (10 sn). UDP daha sık ping atar, çünkü UDP'de kaybolan bir değişikliğin başka türlü ortaya çıkma yolu yoktur ve bir yönlendirici (router) sessiz kalan bir UDP yolunu unutur.

#### `covers(watched, path)` (özel yardımcı)
`path`, izlenen yolun kendisi ise veya onun altında yer alıyorsa doğru döner (izlenen metinden sonraki karakter `/` olmalıdır). Boş izlenen yol her şeyi kapsar. Örnek: izlenen `lobby`, `lobby/a`'yı kapsar ama `lobbyx`'i kapsamaz.

#### `silent(result)` (özel yardımcı)
Hata `network_error` veya `timeout` ise doğru döner. Yalnızca sessizlik yolun gittiği anlamına gelir. Başka her hata (bir ret) sunucunun hayatta olduğu anlamına gelir.

#### `body_of(result)` (özel yardımcı)
Sonuç gövdesini JSON olarak ayrıştırır; JSON nesnesi değilse boş bir nesne verir.

#### `Realtime::Clock` (özel takma ad)
`std::chrono::steady_clock`; `next_ping_` ve `retry_at_` için kullanılır.

#### `Realtime::Realtime(Client &)`
Client'ı saklar ve ilk yeniden deneme gecikmesini ayarlar. Bir iş parçacığı başlatmaz. `Client` tarafından oluşturulur (`realtime_ = make_unique<Realtime>`).

#### `Realtime::~Realtime()` ve `Realtime::stop()`
`stop`, `stopping_` değerini ayarlar, iş parçacığını uyandırır ve onu birleştirir (join). Yıkıcı (destructor) onu çağırır. `Client` da kapanışta `stop` çağırır. İki kez çağrılması güvenlidir.

#### `Realtime::subscribe(path, listener)`
Bir dinleyici ekler, id'sini döndürür (zaten duruyorsa 0). Yolu `fresh_` içine koyar, `forgotten_` içinden çıkarır. Bu ilk dinleyiciyse iş parçacığını başlatır (önce `retry_at_` değerini şimdiye ayarlar, böylece ilk bağlanma hemen denenir; hiç dinlemeyen bir oyunda iş parçacığı hiç olmaz). İş parçacığını uyandırır. Boş yol = tüm oyunu dinle. C API'den client üzerinden çağrılır.

#### `Realtime::unsubscribe(id)`
Dinleyiciyi kaldırır. Aynı yola sahip başka dinleyici yoksa, yol `fresh_` içinden `forgotten_` içine taşınır; böylece iş parçacığı sunucuya bildirir. Bilinmeyen id hiçbir şey yapmaz.
`known_` kaydı da gider.

#### `Realtime::push(text)`
Bir soketten mesaj geldiğinde `Client` tarafından çağrılır. JSON'u ayrıştırır; `"event": "realtime"` içeren bir nesneyse `deliver` çağırır. Başka her şey yok sayılır.

#### `Realtime::lost()`
Soket sona erdiğinde `Client` tarafından çağrılır. Bağlıysa bağlı değil olarak işaretler ve hemen yeniden dener (`retry_at_ = now`). İş parçacığını uyandırır.

#### `Realtime::signed_in_changed()`
Oturum açma/kapamadan sonra `Client` tarafından çağrılır (oyuncunun duyabildiği şey değişti). `refresh_` ayarlanır, böylece her yol sunucuya yeniden bildirilir. Sunucu `reset` dediğinde `ping` de bunu çağırır.
#### `Realtime::moved()`
Sunucunun değişiklikleri gönderdiği road'un yerini başkası aldığında `Client` çağırır. `signed_in_changed` gibi, yenisinde her yolu yeniden ister ve sonraki ping'i onun ne olduğuna göre ayarlar: UDP'ye bir WebSocket'in 20 saniyesinden sonra değil 5 saniye sonra bir ping gerekir.

#### `Realtime::loop()` (iş parçacığı gövdesi) ve `Realtime::round(pool)`
`loop` kendi `http::Pool` nesnesini oluşturur ve `round` false döndürene kadar (client durur) onu çalıştırır. Bir turdaki istisna, örneğin yanlış biçimli bir cevap, `failed()` sayılır: sonraki tur yeniden bağlanır. Bir tur: kilit altında yapılacak bir şey olana kadar bekler (durdurma, unutulan yollar, bağlıyken taze yollar veya yenileme, bağlı değilken yeniden deneme zamanı). Sonra karar verir:
- Dinleyici yok: bağlıysa `release` ayarlanır (client `release_live` ile düz HTTP'ye döner) ve tüm durum unutulur (`known_`).
- Bağlı değil: yeniden deneme zamanı gelmişse `connect_now`.
- Bağlı: taze ve unutulan listeleri alır, ping atıp atmayacağına karar verir.
Sonra kilidin dışında (ağı çağırırken kilidini asla tutmaz): release, connect, unutulan yollar için `realtime.unsubscribe` gönderme, taze yollar için `watch`, zamanı geldiyse `ping`. Her sessiz başarısızlık `failed()` çağırır.

#### `Realtime::connect(pool)`
`realtime.ping` gönderir, road açabilen tek çağrı budur. Cevap yoksa false döner. Aksi halde `connected_` ayarlar, `worked_` değerini unutur, sonraki ping'i ayarlar (`client_.protocol_of("realtime")` değerine göre UDP için 5 sn, diğerleri için 20 sn) ve her dinleyici yolunu `fresh_` içine koyar, böylece her şey sunucuya yeniden bildirilir. Uzaktayken yapılan değişiklikler değişiklik olarak görünür.

#### `Realtime::failed()`, `Realtime::again()`
`failed` cevap almayan bir çağrı içindir, `lost` bittiğini kendisi söyleyen bir road için; bir kopuş bir kez sayılır. İkisi de `again` ile biter: bağlı değil olarak işaretler ve yeniden deneme zamanını jitter'lı üstel geri çekilme (exponential backoff) ile ayarlar: `retry_ms_` çarpı 0.5 ile 1.0 arasında rastgele bir sayı kadar bekler, sonra `retry_ms_` değerini 30 sn'ye kadar ikiye katlar. Bu, tüm client'ların geri dönen sunucuya aynı anda yüklenmesini önler. Beklemeyi ancak bir aboneliği (`worked_`, `watch` içinde ayarlanır) `kSteady` boyunca taşımış bir bağlantı baştan başlatır, böylece her bağlantıyı açıp yeniden kapatan bir proxy'ye giderek daha seyrek sorulur.

#### `Realtime::watch(pool, path)`
Yol için `realtime.subscribe` çağırır. Cevapta `revision` ve `entries` (her biri `path`, `value`, `version`) ve belki `next` vardır. Her girişi teslim eder, `next` bir metin oldukça `after` ile `realtime.list` çağırır. Sonra `path` altında bir dinleyicinin bildiği ama girişlerde olmayan her yol bir kez silinmiş olarak teslim edilir (istemci uzaktayken silinmiştir). Oyun yolu bu arada durdurmadıysa `known_[path]` sayfanın revision'ı olur. Yalnızca sessizlikte false döndürür. Not: silinme değişikliği sayfanın `revision`'ını taşır, daha yenisini duymuş bir dinleyici onu atar.

#### `Realtime::ping(pool)`
Sonraki ping zamanını kurar, `realtime.ping` çağırır. `known_` içindeki en eski revision sayılır: sonradan istenen bir yol, daha eskisinin kaçırmış olabileceğinden fazlasını bilir. O, sunucunun `revision`'ının gerisindeyse `since` olarak o en eskiyle `realtime.sync` çağrılır, her değişiklik teslim edilir ve her yol yeni revision'ı bilir. Cevap `reset` derse (çok şey kaçırıldı) her yolu yeniden istemek için `signed_in_changed` çağırır. Bir yolun bildiğinden küçük bir `revision`, oyunun baştan saymaya başladığını gösterir: dinleyicilerin gördükleri unutulur ve her yol yeniden istenir.

#### `Realtime::deliver(change)`
Kilit altında: yolu değişeni kapsayan her dinleyici için, `seen`'indekinden yeni olmayan bir revision eskidir ya da tekrardır ve atılır, değilse saklanır ve id toplanır. Bir `Change` kurar (değer JSON metni, silindiyse `"null"`) ve toplanan her dinleyici için `client_.later(...)` kuyruğa koyar. Kuyruktaki iş dinleyiciyi yeniden arar (oyun yoklamadan duran bir dinleyici hiçbir şey duymaz), kopyalar, sonra çağırır. Yani dinleyiciler oyunun yoklayan iş parçacığında çalışır, realtime iş parçacığında değil.

### `src/road.hpp` — bir yolun arayüzü

Yalnızca bildirimler; .cpp yok. `http::Source` için `http.hpp` dahil eder.

#### `struct FileMove`
Bir yol üzerindeki tek bir dosya aktarımını tanımlar: `head` (`{"method":"upload","key","token","size",...}` veya `{"method":"download","key","token","id",...}` gibi JSON metni), `body` (yüklenecek baytlarla `http::Source *`), `sink` (indirilen baytlarla çağrılır; durdurmak için false döndürülür) ve `progress` (biten ve toplam ile çağrılır; false döndürmek aktarımı "aborted" ile durdurur).
Bir de `stop`: bekleyen ve hiçbir şey taşımayan bir dosyayı bitiren `net::Stop`.

#### `class Road`
Açık kalan ve bir modülün çağrılarını taşıyan soyut bağlantı: WebSocket, WebTransport, TCP ya da UDP. Metotlar:
- `protocol()` "websocket", "webtransport", "tcp" ya da "udp" döndürür.
- `alive()`.
- `call(method, params, token, error)` bir çağrı gönderir ve `{"status","body","protocol","lane"}` cevabını bekler; başarısızlıkta `nullopt` döndürür ve `error`'u kurar. Hata çağrının nereye kadar geldiğini söyler: `network_error` hiç bütünüyle gitmedi, `connection_lost` road bitmeden gitti, `timeout` zamanında hiçbir şey duymadı.
- `answers(wait_ms)` hiçbir şeyi değiştirmeyen ve hiçbir sınıra sayılmayan bir şeyle sunucudan yaşam belirtisi ister.
- `stale()` yeni çağrıların başka yoldan gideceğini söyler: sunucu road'u unutmuş olabilir ya da bir çağrı bütün süresini beklerken üzerinde hiçbir şey duyulmamıştır (`silent_`, onu `silent()` verir).
- `quiet()` sunucunun en son ne kadar önce duyulduğudur (`heard_`), `worked()` road açıldıktan sonra ne kadar süre duyulduğu, `count_silence()` road'u sessiz bulan ilk çağıran için true'dur.
- `fits(size)` varsayılan true; TCP ve UDP değiştirir, UDP tek paket taşır.
- `carries_files()` varsayılan false.
- `file(move, error)` varsayılan olarak `error = "unsupported"` kurar ve `nullopt` döndürür. Dosya taşıyan bir road `{"status","headers","body","length"}` döndürür. Bir yükleme için `network_error`, baytlarının hiç bütünüyle çıkmadığı anlamına gelir.
- `shutdown()` okuyucuyu beklemeden durdurur, `close()` onu da bekler.
`Road`'dan üç sınıf türer: `ws::Socket` (`websocket.hpp`), `wt::Transport` (`webtransport.hpp`) ve `link::Link` (`link.hpp`). `Room` bunlardan birini tutar.

### `src/rooms.hpp` — Room sınıfı ve RoomEvent

#### `enum class RoomEvent`
Bir oyunun bir oda hakkında duyduğu şey: `Joined`=1 (`{"info","players"}`), `Message`=2 (oda kodu tarafından gönderilir), `State`=3 (`{"set","removed","full","time"}`), `Closed`=4 (`{"reason","result"}`), `Kicked`=5, `Lost`=6 (oda bitmeden bağlantı koptu), `Failed`=7 (katılma başarısız oldu, hata nedenini söyler), `SyncSpawned`=8 (başka bir oyuncunun nesnesi), `SyncDespawned`=9, `SyncCorrected`=10 (oda bizim bir hareketimizi geri aldı), `SyncAuthority`=11 (bir dünya nesnesini şimdi kim tutuyor; null sunucu demektir).

#### `struct Room::Own` (özel)
Bu oyuncunun hareket ettirdiği bir nesne: `epoch` (uint32, alınan düzeltmeler, 0'dan başlar) ve `seq` (uint64, gönderilen hareket sayısı, 0'dan başlar). Nesne numarasına göre `own_` içinde saklanır.

#### `using RoomListener`
`function<void(uint64_t room, RoomEvent, const std::string &data, const std::string &error)>`.

#### `class Room`
Bu oyuncunun içinde olduğu tek oda. Yolu, oda veya oyuncu ayrılana kadar açık kalır. Bir WebSocket (`socket_`), bir link (`link_`) veya WebTransport (`transport_`) kullanabilir; yalnızca biri ayarlıdır. Diğer üyeler: `binary_` (ikili veya JSON formatı), `ended_`, `joined_` (hello çalışmadan önce kopma, kayıp oda değil başarısız katılmadır), `offset_` (oda saati eksi yerel saat), `rtt_`, `state_` (tüm durum JSON olarak), `names_` (numaraya göre durum anahtarları, ikili format bir anahtarı bir kez adlandırır), `state_seq_`, `own_` (`epoch` ve `seq` ile senkronlu nesnelerimiz), `others_` (diğer oyuncunun nesnesi başına on sayılık bir `Timeline`), `listed_at_`, `full_time_`, `full_seen_`, `replies_` ve `answered_` (çağrı id'sine göre ikili cevaplar), `next_id_`.

#### `double local_seconds()`
Burada bildirilir, `rooms.cpp` içinde tanımlanır.

### `src/rooms.cpp` — bir odanın içindeki oyuncu

Sabit `kClockSmoothing` = 0.2: tek bir oda ping'inin saat ofsetini ne kadar oynattığı.

#### `local_seconds()`
1970'ten beri geçen ve asla geri sıçramayan saniyeler: duvar saatini bir kez alır (statik `anchor`) ve o andan beri geçen steady clock süresini ekler. Tüm oda zaman hesaplarında kullanılır.

#### `Room::Room(...)`
Client'ı, handle'ı, formatı ve dinleyiciyi saklar. `Client` tarafından oluşturulur.

#### `Room::~Room()`
`end()` çağırır, sonra var olan yolu kapatır. Yorum, bunun asla soketin kendi iş parçacığında yapılmaması gerektiğini söyler: client bir odayı kendi iş parçacıklarından bırakır.

#### `Room::attach(shared_ptr<ws::Socket>, info, error)`
Soketi alır, üç dinleyici ayarlar (metin, kayıp, bayt), sonra `hello`. Hello başarısız olduysa `error` ile false döner.

#### `Room::attach(shared_ptr<link::Link>, info, error)`
TCP/UDP üzerinden aynısı. Bir link'in iki format için tek tür paketi vardır, bu yüzden geri çağrı (callback) karar verir: ilk bayt >= 0x80 ise ikili (`bytes`), değilse `text`.

#### `Room::attach(shared_ptr<wt::Transport>, info, error)`
WebTransport üzerinden aynısı (başlık yorumuna göre yalnızca ikili format).

#### `Room::protocol()`
Link'in veya transport'un protokol adını döndürür; ikisi de yoksa "websocket".

#### `Room::hello(info, error)` (özel)
`say("hello")` çağırır; bu, yerini bir WebSocket'in alabileceği bir linkte ve WebTransport'ta `kHelloMs` (4 sn), bir WebSocket'te bir çağrının süresi kadar bekler. Hatada `error` ayarlar ve false döner. Aksi halde `joined_` ayarlar ve `{"info", "players"}` ile `Joined` yayar (oyuncular cevaptan, yoksa boş dizi).
Burada `connection_lost`, `network_error` olur: oda duymuş olsun olmasın, bağlantı olmadan oyuncu içinde değildir.

#### `Room::say(type, data)`
Odanın cevapladığı bir çağrı. Yol işaretçilerini kilit altında kopyalar (bittiyse null). Hiçbir yol canlı değilse `room_not_found` hatası döner. Sonra yola göre:
- **Link**: ikili `kCall`, varint 0, metin türü, değer yazar; JSON `{"method","params":{"data"}}` gönderir. `link->request` çağırır. İkili cevap `kReply` ile başlamalı, sonra varint (id), varint status, değer (gövde). Yanlış ilk bayt veya `wire::Broken` `network_error` olur.
- **Soket veya transport, ikili**: bir id ayırır, `replies_` içine null bir yuva koyar, `kCall` gönderir, sonra yuva dolana veya oda bitene kadar `client_.timeout_ms()` süresine kadar `answered_` üzerinde bekler. Paket yoksa: duyulduysa veya gönderilmediyse `network_error` hatası, değilse `timeout`.
- **Soket, JSON**: `socket->request({"type","data"})`.
Sonuç: `status` ve `body`; status >= 400 ise hata gövdenin `error` string'i veya `room_error`.
Yan etkiler: ağ trafiği, zaman aşımına kadar bloklayabilir.
Cevap yoksa hata, bir road'unki gibi, çağrının gidip gitmediğini söyler: `timeout`, `connection_lost` ya da `network_error`.

#### `Room::input(data)`
Bekleme olmadan bir mesaj, kare başına girdi için. Bir `kInput` paketi oluşturur ve `post("message", data, packet)` çağırır. JSON formatında girdi paketi yoktur, bu yüzden beklenen cevabı olmayan bir "message" aynı şeyi yapar.

#### `Room::post(type, data, packet)` (özel)
Bir sonrakinin eskittiğini, ne cevabı ne ağı bekleyerek gönderir: oyunun iş parçacığı onu her karede çağırır. WebTransport: `send_datagram(packet)` (kaybolabilir, sonraki aynısını ya da fazlasını söyler). Bağlantı: ikili `post(packet)` ya da JSON `post({"method","params"})`. Soket: `offer`, ikili ya da JSON `{"id":0,"type","data"}`. Ağ hiçbir şey almazken yalnızca en yeni 32'si bekler. Road yoksa false.

#### `Room::leave()`
`say("leave")` sonra `end()`. Artık olay gelmez.

#### `Room::server_time()`
`local_seconds() + offset_` (ilk ping'den önce ofset 0).

#### `Room::ping()`
Saniye cinsinden gidiş-dönüş süresi, oda ölçmeden önce -1.

#### `Room::state_json()`
Tüm durum, kilit altında JSON metni olarak.

#### `whole(value)` (özel yardımcı)
0'dan UINT32_MAX'a kadar bir tam sayı için doğru. Gerekli, çünkü ikili format işaretli tam sayılar verir ve JSON işaretsiz olanlar verebilir.

#### `Room::spawn(options)`
Bu oyuncunun hareket ettirdiği bir nesne yapar. Yalnızca ikili format: JSON ile 400 status ve `sync_needs_binary` hatası döner. `say("sync.spawn")` çağırır; cevapta geçerli bir `object` numarası varsa onu `own_` içine ekler.

#### `Room::despawn(object)`
`say("sync.despawn")`; başarıda onu `own_` içinden kaldırır.

#### `Room::adopt(data)` (özel)
Başka bir oyuncunun nesnesini ele alır. Sahibi biz isek veya `own_` ya da `others_` içindeyse false döner (zaten biliniyor). Aksi halde bir `Timeline(10, 1.0)` yapar (on sayı: konum x,y,z, dönüş x,y,z,w, hız x,y,z; bir saniyelik anlık görüntü), varsayılan değerlerden başlar (kimlik dönüşü, `w=1`), veri doğru boyutta dizilerse konum ve dönüşü verilerden doldurur ve ilk anlık görüntüyü oda zamanında iter. True döner. Id'mizi öğrenmek için `client_.player()` kullanır. Çağıranlar: `list`, `event` (`sync.spawned`, `sync.authority`).

#### `Room::list()`
`say("sync.list")`: odanın her nesnesi. Bilmediğimiz her nesne için `adopt` yapar ve `SyncSpawned` yayar. Kaybolan bir spawn'dan sonra kullanılır. `Client::sync_list` üzerinden de çağrılır.

#### `Room::move(object, position, rotation, velocity)`
Nesnelerimizden birinin şimdi nerede olduğunu gönderir. Bizim değilse veya bittiyse false döner. Bir `kMove` paketi oluşturur: nesne, `epoch`, artan bir `seq`, f64 zaman (`server_time()`), sonra 3 + 4 + 3 float. `post("sync.move", ...)` ile gönderilir. Epoch, odaya client'ın hangi düzeltmeleri aldığını söyler; oda eski bir epoch'un hareketlerini atar. C API'den her karede çağrılır.

#### `Room::sample(object, time, position, rotation, velocity)`
Başka bir oyuncunun bir nesnesinin bir zamanda nerede olduğu, `Timeline` üzerinden. Bilinmiyorsa veya henüz anlık görüntü yoksa false. Dönüş sayıları tek tek harmanlanır, sonra yeniden bir quaternion yapmak için uzunluklarına bölünür (uzunluk 0 ise kimlik verir).

#### `Room::emit(event, data, error)`
Dinleyici çağrısını `client_.later` ile kuyruğa koyar, böylece oyun onu yoklayan iş parçacığında sırayla duyar. Sırası geldiğinde oyun odayı bırakmışsa çağrılmaz. Herkese açık.

#### `Room::text(text)` (özel)
JSON formatı. String bir `event` içeren bir nesne olmayan her şeyi yok sayar. Sayısal `time` içeren `room.ping`, `clock` çağırır (verilmişse `rtt` ile). `room.state`, `change` çağırır. Başka her şey `event`'e gider; varsa `data` ile, yoksa tüm mesajla.

#### `Room::bytes(packet)` (özel)
İkili format; ilk bayt türdür (`wire.hpp` sabitleri):
- `kReply` (0x91): çağrı id'sini okur; bir çağrı bunu bekliyorsa paketi saklar ve `answered_` üzerinde uyandırır.
- `kEvent` (0x92): ad ve değer, `event`'e gider.
- `kPing` (0x94): f64 zaman ve f64 rtt (NaN yok demektir), `clock`'a gider.
- `kSync` (0x95): f64 zaman, bir `full` baytı, full ise toplam sayı, sonra bir sayı ve nesne başına: varint id ve on f32 sayı. Bilinen her diğer nesne için bir anlık görüntü iter (quaternion son anlık görüntünün karşı tarafındaysa işaretini çevirir, böylece harmanlama kısa dönüşü alır). Bir sayısı sonlu olmayan nesne son anlık görüntüsünü korur. Bilinmeyen nesneler (bizim olmayan): spawn kaybolmuştur, bu yüzden `missing` ayarlanır ve client `sync_list` ister, en fazla saniyede bir. Tam bir anlık görüntünün parçaları bir zamanı paylaşır; `total` nesnenin hepsi görüldüğünde, client'ta olup odada olmayan nesneler kaldırılır ve `SyncDespawned` yayılır.
- `kState` (0x93): seq, `full` baytı, zaman, sonra yeni anahtar adları, sonra anahtar numarasına göre değerler, sonra kaldırılan anahtar numaraları. `seq`, `state_seq_` değerinden yeni değilse yok sayılır. Tam bir durum adları temizler. Sonra `change`. WebTransport'ta ayrıca en yeni seq ile bir `kAck` datagram'ı gönderir, böylece oda o zamandan beri değişeni gönderebilir.
Bir anlık görüntünün ve bir durumun zamanı `moment` ile okunur: NaN, sonsuz ya da `kMaxTime`'ın ötesindeki bir zaman paketi bozuk yapar. Bir `wire::Broken` istisnası (exception) paketi atar; sonraki durum yine tam olur. Olayların alanları `fields.hpp` yardımcılarıyla okunur, `object` ya da `epoch` alanı olmayan bir olay yok sayılır.

#### `Room::lost()` (özel)
`ended_` ayarlar, bekleyen çağrıları uyandırır. `Lost` yalnızca oda katılmışsa ve zaten bitmemişse yayılır.

#### `Room::clock(time, rtt)` (özel)
Zamanı ya da rtt'si sonlu olmayan ya da `kMaxTime`'ı aşan bir ping yok sayılır. `sample = time + rtt/2 - local_seconds()` hesaplar ve `offset_` değerini ona doğru yüzde 20 oynatır (ilki doğrudan ayarlar). rtt'yi saklar. Sonra odanın bir sonraki gidiş-dönüşü ölçebilmesi için bir `kPong` paketi (veya JSON `pong`) ile cevap verir.

#### `Room::change(set, removed, full, time)` (özel)
`state_` değerini günceller (tam olan onu sıfırlar, kaldırılan anahtarlar silinir, ayarlanan anahtarlar yazılır) ve `{"set","removed","full","time"}` ile `State` yayar.

#### `Room::event(name, data)` (özel)
- `sync.spawned`: `adopt`, yeniyse `SyncSpawned` yayar.
- `sync.despawned`: `others_` içinden siler; yalnızca oradaysa `SyncDespawned` yayar.
- `sync.correction`: bizim nesnelerimizden biri için, `epoch` değerini olaydan ayarlar ve `SyncCorrected` yayar. Oda, hâlâ yoldaki hareketlerimizi atar.
- `sync.authority`: sahip biz isek `others_` içinden çıkarıp olayın epoch'u ve seq 0 ile `own_` içine koyar; değilse `own_` içinden kaldırır ve boş sahiple `adopt` yapar (anlık görüntülerden çizilir). `SyncAuthority` yayar.
- `room.message`: `Message` yayar.
- `room.kicked`: `end()`, `Kicked` yayar.
- `room.closed`: `end()`, `{"reason","result"}` ile `Closed` yayar.

#### `Room::end()`
`ended_`'i kurar, bekleyen çağrıları uyandırır ve road'da `shutdown()` çağırır (`close` değil): road, oda yok edilene kadar yaşar. Road'un kendi iş parçacığında çalışabilir. Herkese açık: client'ın yıkıcısı her odayı onunla bitirir, bir çağrının hâlâ tuttuğunu da.

### `src/roots.hpp` — yerleşik güvenilir kökler

#### `kRoots` ve `kRootsSize`
`extern` bildirimleri: Mbed TLS'in istediği gibi sıfır baytla biten, PEM formatında Mozilla kök sertifikaları. Tanım bir kaynak dosya değildir: `CMakeLists.txt`, derleme zamanında `third_party/cacert.pem` dosyasından (curl'ün yayınladığı paket) `roots.cpp` üretir. `Config::Config` tarafından kullanılır.

### `src/siv.hpp` ve `src/siv.cpp` — AES-GCM-SIV (RFC 8452)

Mbed TLS'te AES var ama bu mod yok, bu yüzden burada yazılmıştır. `link.cpp` tarafından Self paketlerini mühürlemek ve açmak için kullanılır (`siv::seal` ve `siv::open`). Fikir: her mesaj, anahtardan ve nonce'tan kendi iki anahtarını türetir; etiket (tag), verinin birinci anahtar altındaki POLYVAL değeridir; metin, etiketten başlayarak ikinci anahtar altında AES-CTR ile üretilir. Sabitler: `kBlock` 16, `kNonce` 12, `kMaxText` 2^36 (bir anahtar ve nonce'un mühürleyebileceği miktar, RFC'den).

#### `Block`
`std::array<unsigned char,16>`.

#### `class Aes` (özel)
`mbedtls_aes_context` sarmalar. Yapıcı (constructor) bir şifreleme anahtarı ayarlar (bit = boyut*8). `ready()` anahtarın kabul edilip edilmediğini söyler. `encrypt(block)` bir ECB bloğu yapar. Yıkıcıda bağlamı serbest bırakır. Kopyalanamaz.

#### `reversed(block)`
Bir bloğun baytlarını ters çevirir. POLYVAL, blokları döndürülmüş GHASH'tir.

#### `shift_right(value)`
Tüm bloğu GHASH bit sırasında bir bit sağa kaydırır.

#### `times_x(value)`
GHASH alanında x ile çarpar: kaydırma ve bir bit taştıysa ilk bayta `0xE1` XOR'lama. Dallanma (branch) ile değil maske ile yapılır, böylece zamanlama sırlara bağlı olmaz.

#### `multiply(left, right)`
İki alan değerinin çarpımı, 128 tur, her biri bitler ne olursa olsun aynı maliyette (sabit zaman, constant time).

#### `class Polyval` (özel)
Anahtarın ters çevrilmiş ve x ile çarpılmış halinden başlar. `add(data, size)` veriyi 16 baytlık bloklar halinde alır (sonuncusu sıfırla doldurulur), her birini ters çevirir, toplama XOR'lar ve anahtarla çarpar. `result()` ters çevrilmiş toplamı döndürür.

#### `put_le64(out, value)`
64 bitlik bir sayıyı little endian yazar.

#### `derive(key, nonce, authentication, encryption)`
İki mesaj başı anahtarı üretir: sayaç 0'dan `2 + key.size()/8 - 1`'e kadar, (little-endian sayaç + nonce) AES ile şifrelenir ve her bloğun ilk 8 baytı tutulur. İlk 16 bayt kimlik doğrulama anahtarıdır, gerisi şifreleme anahtarıdır (16 veya 32 bayt). Geçici tamponu sıfırlar (zeroize). Anahtar reddedilirse false.

#### `tag_of(aes, authentication, nonce, aad, text)`
aad, metin üzerinde POLYVAL, sonra iki bit uzunluğunun bloğu; nonce'u ilk 12 bayta XOR'la, son baytın üst bitini temizle, AES ile şifrele: bu 16 baytlık etikettir.

#### `counter_mode(aes, tag, in)`
İlk sayaç bloğu üst biti ayarlanmış etiket olan AES-CTR; yalnızca ilk 32 bit, little endian, artar. Aynı fonksiyon mühürler ve açar (XOR).

#### `usable(key, nonce, size)`
Anahtar 16 veya 32 bayt, nonce 12 bayt, boyut en fazla `kMaxText` olmalıdır.

#### `siv::seal(key, nonce, aad, text, out)`
Kötü anahtar/nonce/boyut için false döner. Aksi halde `out` = mühürlü metin ve ardından 16 baytlık etiket. `aad`, doğrulanan ama şifrelenmeyen veridir (link.cpp paket başlığını verir).

#### `siv::open(key, nonce, aad, sealed, tag, out)`
Etiket ayrı gelir (16 bayt olmalı). Önce çözer, o metnin etiketini yeniden hesaplar ve erken durmadan her baytı karşılaştırır (süre, sahte bir etiketin nerede başarısız olduğunu söylemez). Farklıysa metni sıfırlar ve false döner, `out`'a dokunulmaz. Etiket eşleşmedikçe hiçbir şey çıkmaz.

### `src/storage.hpp` ve `src/storage.cpp` — cihazda kalan şeyler

Bir dosyaya kaydedilen küçük bir JSON nesnesi. Kullanımdaki anahtarlar (`client.cpp` içinde grep): `session`, `home`, `content`, `hybrid`. `Client` tarafından `options_.storage_path` ile oluşturulur.

#### `path_of(text)` (özel yardımcı)
Her platformda bir UTF-8 string'den `std::filesystem::path` yapar (Windows aksi halde makinenin kod sayfasını kullanırdı).

#### `write_private(path, text)` (özel yardımcı)
Yalnızca kullanıcısının okuyabildiği yeni bir dosya yazar (dosya oyuncunun token'ını tutar) ve aldığı adı `path` içine koyar. Ad rastgele harflerle biter ve dosya önceden var olmamalıdır; böylece oturum dosyasının yanındaki bir adın altında bekleyen hiçbir şeye, örneğin bir bağa, yazılmaz. Windows dışında onu `mkstemp` 0600 modu ile oluşturur, sonra bir yazma döngüsü (EINTR'de yeniden dener) ve `close` gelir. Windows'ta `x` ile `_wfopen`'dır; dosya klasörünün haklarını alır, bu yüzden yol kullanıcının bir klasöründe olmalıdır. Bütünü yazılamayan bir dosya silinir. Her başarısızlıkta false döner.

#### `Storage::Storage(path)`
Boş yol = yalnızca bellek, oyun kapanınca gider. Aksi halde dosyayı okur; JSON nesnesi değilse boş sayılır (oyuncu yeniden oturum açar).

#### `Storage::get(key)`
Değeri veya JSON null döndürür. Kilit altında.

#### `Storage::set(key, value)`
Null değer anahtarı kaldırır. Her değişiklikten sonra dosyayı yazar. Kilit altında.

#### `Storage::write()` (özel)
Üst klasörleri oluşturur, `<path>.tmp.<rastgele>` dosyasını `write_private` ile yazar, sonra gerçek dosyanın üzerine yeniden adlandırır (rename); böylece yarıda bir çökme eski dosyayı bırakır. Yeniden adlandırma başarısız olursa yeni dosya silinir. Hatalar sessizdir (değer o zaman yalnızca bellekte kalır).

### `src/timeline.hpp` ve `src/timeline.cpp` — zaman içinde sayı anlık görüntüleri

Bir oyun diğer oyuncuları sunucunun biraz gerisinde ("render time", çizim zamanı) iki anlık görüntü arasında harmanlayarak çizer; o zamanla gönderilen bir atış aynı ana göre kontrol edilir. C API tarafından da dışa aktarılır (`capi.cpp` içinde `ansekai_timeline`) ve `Room` tarafından diğer oyuncuların nesneleri için kullanılır.

#### `blend(from, to, amount, angle)` (özel yardımcı)
Doğrusal harmanlama; `angle` true ise fark `std::remainder(delta, 2*pi)` içinden geçer, böylece kısa yoldan döner.

#### `Timeline::Timeline(count, kept)`
Anlık görüntü başına `count` sayı; en yeniden `kept` saniyeden daha eski anlık görüntüler atılır. `kept` <= 0 ise 1.0 olur.

#### `Timeline::push(time, values)`
Zamanı ya da sayılarından biri sonlu olmayan bir anlık görüntüyü almaz. Diğerlerini zaman sırasına göre ekler (daha eski olan kendi yerine girer), `count` double kopyalar. Sonra `newest - kept` değerinden eski anlık görüntüleri atar, ama her zaman en az ikisini tutar.

#### `Timeline::sample(time, angles, out)`
Boşsa ya da `time` NaN ise false. İlk anlık görüntüden önce veya sonuncudan sonra iki taraf da o anlık görüntüdür (extrapolation, öteleme yok). Aksi halde zamanı çevreleyen ikisini bulur ve her sayıyı harmanlar. `angles` değerinin `i` biti (ilk 32 sayı için) `i` sayısını radyan cinsinden bir açı olarak işaretler. Room 0 verir, çünkü quaternion parçalarını harmanlar.

#### `Timeline::clear()` / `Timeline::count()`
Tüm anlık görüntüleri bırakır / anlık görüntü başına sayıyı döndürür.

### `src/tls.cpp` — TLS bağlantıları (bildirimler `tls.hpp` içinde)

İki yığın (stack): **picotls** (TLS 1.3, önce X25519MLKEM768 anahtar değişimi, kuantum sonrası (post-quantum) bir hibrit, `pico.cpp` ile sarmalanmış) ve **Mbed TLS** (yalnızca sunucu sadece TLS 1.2 konuşuyorsa kullanılır).

#### `kPersonal` (özel)
Rastgele sayı üreteci için kişiselleştirme string'i `"ansekai native sdk"`.

#### `mutex_init`, `mutex_free`, `mutex_lock`, `mutex_unlock` (özel)
Mbed TLS'in kilitleri için `std::mutex` kullanmasını sağlar (`mbedtls_threading_set_alt`). Geçersiz bir mutex üzerinde kilitleme `MBEDTLS_ERR_THREADING_BAD_INPUT_DATA` verir.

#### `send_bio`, `receive_bio`, `receive_now` (özel)
Mbed TLS'in SDK'nın `net::Socket` nesnesi üzerinden okuyup yazması için geri çağrılar. `receive_bio` zaman aşımına sahiptir (timeout `MBEDTLS_ERR_SSL_TIMEOUT` olur, closed 0 olur). `receive_now` asla beklemez (timeout `WANT_READ` olur); `stop_waiting` sonrası kullanılır.
Bağlamları `Session::Wire`'dır: soket ve bir yazmanın ne kadar bekleyebileceği, ya da oturum artık beklemiyorsa (`kept`) baytların onun yerine gittiği bir metin.

#### `receive_classic(context, data, size, waiting)` (özel)
Mbed TLS'ten okur. Orada hiçbir şey yoksa ve oturum beklemiyorsa `net::kTimeout` döner. `WANT_READ/WRITE` ve TLS 1.3 oturum biletlerini (session ticket) atlayarak döner. Karşı tarafın kapatması `net::kClosed`, diğer negatifler `net::kFailed` verir.

#### `tls::start()`
Süreç başına bir kez (`std::call_once`): iş parçacığı kilitlerini ayarla ve `psa_crypto_init()`. `kem.cpp` ve `Config` tarafından da çağrılır.

#### `Config::Config(extra_pem, insecure, timeout_ms)`
Entropi ve rastgele üreteci başlatır (tohumlama başarısız olursa `no_random` hatası), `kRoots` ayrıştırır (bilinmeyen kökler atlanır), verilmişse `extra_pem` ayrıştırır (kötüyse `invalid_ca_pem` hatası), Mbed TLS client yapılandırmasını ayarlar: en düşük TLS 1.2, `insecure` iken doğrulama modu OPTIONAL (böylece el sıkışma sonucu okuyabilir) yoksa REQUIRED, kök zinciri, RNG ve okuma zaman aşımı. `Config::error()` saklanan hatayı döndürür.

#### `Config::~Config()`
Dört Mbed TLS nesnesinin hepsini serbest bırakır.

#### `Config::get()`, `error()`, `roots()`, `timeout_ms()`
Erişimciler (accessor). `roots()` const'u kaldırır, çünkü Mbed TLS const olmayan bir işaretçi ister ama onu değiştirmez; picotls doğrulayıcısı bunu kullanır.

#### `Config::take_ticket(server)` / `keep_ticket(server, ticket, lifetime)`
`host:port` ile bir oturum bileti önbelleği (`tickets_mutex_` ile korunur). Bir bilet, sunucu sertifikasını göndermeden bağlantının geri gelmesini sağlar. `take_ticket` onu kaldırır (her biri bir kez kullanılır) ve süresi dolmuşsa boş döner. `keep_ticket` onu bir ömürle saklar: sunucu 0 dediyse 3600 sn, asla 86400 sn'den fazla değil.

#### `Config::remember_hybrid(known, changed)` / `knows_hybrid(server)` / `accept_group(server, host, hybrid)`
X25519MLKEM768 üzerinde bir kez anlaşmış sunucular, `host:port` ile (WebTransport için `quic://host:port`). `Client` oturum dosyasındaki listeyi verir ve `changed` çağrıldığında onu saklar. `accept_group` her TLS 1.3 el sıkışmasından sonra çalışır: hibrit ile sunucu listeye katılır (sertifikası `insecure` ile atlanan katılmaz, `kMaxHybrid`'den fazlası da), onsuz ise listedeki bir sunucu için cevap false olur ve bağlantı `tls_error` ile biter.

#### `Config::insecure(host)`
Yalnızca `insecure` ayarlıysa VE `net::loopback(host)` ise doğru: `localhost`, 127.0.0.0/8 içindeki bir adres ya da `::1`. Başka yerdeki bir home her zaman denetlenir.

#### `struct Session::Modern`
Picotls durumunu tutar: bağlam, doğrulayıcı, biletler, bilet metni, `ptls_t`, el sıkışma özellikleri, `in` (soketten okunan ama henüz çözülmeyen baytlar) ve `plain` (çözülmüş ama henüz alınmamış baytlar). Yıkıcı `ptls_t` nesnesini serbest bırakır.

#### `kPeerAlert` (özel)
`PTLS_ERROR_CLASS_PEER_ALERT`. Karşı taraf bir alert gönderdiğinde `ptls_handshake` ve `ptls_receive` dönüşleriyle karşılaştırmak için bir alert numarasına eklenir.

#### `flush(socket, buffer, timeout_ms)` (özel yardımcı)
Picotls'in bir tampona koyduğu her şeyi gönderir, hiçbir şey almayan bir ağı en çok `timeout_ms` bekler ve tamponu bırakır. Sayıyı ya da bir `net` hatasını döndürür.

#### `Session::Session(config, socket)` / `Session::~Session()`
Yapıcı Mbed TLS bağlamını başlatır. Yıkıcı, bekleyen türden bir oturumun `goodbye()`'ını beklemeden ağa verir, sonra bırakır. Beklemeyen bir oturum onu outbox'ı üzerinden söylemiştir.

#### `Session::goodbye()`
Artık bir şey gelmeyeceğini söyleyen baytlar: Mbed TLS'in close notify'ı ya da picotls'in close_notify uyarısı (yalnızca el sıkışma bittiyse).

#### `Session::handshake(host, port, error)`
Son tarih = yapılandırma zaman aşımı. Bir picotls client'ı kurar (`pico::configure`), önbellekte bilet varsa onu yükler (`pico::remember`; anahtar değişimi yine çalışır, böylece anahtar yeni ve kuantum güvenli kalır), host sayısal bir adres değilse sunucu adını ayarlar. Döngü: `ptls_handshake`, çıktıyı flush, sürmekteyken soketten daha fazla oku. Başarıda true döner (el sıkışmadan sonraki fazla baytlar `in` içinde kalır). Başarıda `accept_group` da onaylamalıdır. Sunucu `PROTOCOL_VERSION` veya `HANDSHAKE_FAILURE` peer alert'i gönderirse ve hibrit ile bilinmiyorsa (bu kadar erken bir alert yoldaki herkesten gelebilir) picotls'u bırakır, soketi kapatıp yeniden bağlar, sonra `classic_handshake` çalıştırır. Hatalar: `network_error`, `timeout`, `certificate_error` (kötü sertifika), `tls_error`.

#### `Session::classic_handshake(host, error)` (özel)
Mbed TLS ile TLS 1.2: kurulum, BIO ve host adını ayarlama, `mbedtls_ssl_handshake` döngüsü. Başarısız sertifika denetimi, `config_.insecure(host)` değilse `certificate_error` olur. Zaman aşımı `timeout`, diğer başarısızlıklar `tls_error` verir.

#### `Session::resumed()`
Picotls bir PSK (bilet) el sıkışması yaptıysa doğru: sunucu sertifika göndermedi.

#### `Session::group()`
`pico::group_name` içinden anahtar değişimi adı, klasik için `"TLS 1.2"`, el sıkışmadan önce boş.

#### `Session::stop_waiting()`
Okumalar artık hiç beklemez ve bir şey yoksa `net::kTimeout` döndürür (başka bir iş parçacığının izlediği soket için), buradan sokete de artık bir şey yazılmaz: çıkanlar `seal`'dan gelir. Klasik: BIO'yu `receive_now`'a çevirir.

#### `Session::seal(message, out)`
Bir mesaj için hatta giden: bir ya da daha çok kayıt. Onları ağ aldıkça yazan bir `Outbox` için. Mühürlenemediyse false.

#### `Session::idle()`
HTTP istemcisinin iki isteği arasında: karşı taraf hâlâ orada ve sessiz mi. Beklemeden okur; TLS biletleri sayılmaz, bir kapanış ya da kimsenin istemediği veri false verir.

#### `Session::send(data, size)`
Picotls: `ptls_send`, sonra flush; boyutu, ağ bütün bekleme boyunca hiçbir şey almadıysa `net::kTimeout`'u, yoksa `net::kFailed`'ı döndürür. Klasik: hepsi yazılana kadar `mbedtls_ssl_write` döngüsü.

#### `Session::receive(data, size)`
Klasik: `receive_classic`. Picotls: önce `plain` içinde zaten olan baytları verir; yoksa `in` içindeki baytları çözer (el sıkışma sonrası bir bilet hiçbir şeye çözülmez ve döngü sürer); yoksa soketi okur (`waiting_` ise yapılandırma zaman aşımına kadar bekler, değilse hiç beklemez). Bir close_notify alert'i `net::kClosed`, diğer hatalar `net::kFailed` verir.

## Ayarlar, sabitler ve sınırlar

| Ad | Değer | Anlamı |
|---|---|---|
| `kPing` (realtime.cpp) | 20 sn | Realtime ping aralığı |
| `kUdpPing` | 5 sn | Realtime modülü UDP üzerinde çalışırken ping aralığı |
| `kFirstRetryMs` | 1000 | İlk yeniden bağlanma gecikmesi |
| `kLastRetryMs` | 30000 | En büyük yeniden bağlanma gecikmesi (0.5 ile 1.0 jitter öncesi) |
| `kClockSmoothing` (rooms.cpp) | 0.2 | Tek bir oda ping'inin saat ofsetindeki ağırlığı |
| Diğer nesneler için Timeline | 10 sayı, 1.0 sn tutulur | konum 3, dönüş 4, hız 3 |
| Sync isteği hızı | saniyede bir | `listed_at_`, `sync_list` çağrısını sınırlar |
| `kBlock`, `kNonce` (siv.cpp) | 16, 12 | AES blok ve nonce boyutu |
| `kMaxText` | 2^36 bayt | Anahtar ve nonce başına RFC 8452 sınırı |
| SIV anahtarı | 16 veya 32 bayt | AES-128 veya AES-256 |
| Bilet ömrü | 0 ise 3600 sn, en fazla 86400 sn | `Config::keep_ticket` |
| `kMaxHybrid` (tls.cpp) | 64 | hibrit için hatırlanan sunucular, ilk gelenler kalır |
| `kMaxTime` (rooms.cpp) | 1e12 sn | bir odanın bunun ötesindeki zamanı sayılmaz |
| Storage dosya modu | 0600 | yalnızca sahibi (Windows dışı) |
| `kPersonal` | "ansekai native sdk" | RNG kişiselleştirmesi |
| Paket türleri (wire.hpp) | call 0x81, input 0x82, ack 0x83, pong 0x84, move 0x85, reply 0x91, event 0x92, state 0x93, ping 0x94, sync 0x95 | İkili oda formatı |
| Link metin ve ikili | ilk bayt >= 0x80 ikilidir | `Room::attach(link)` |

## Isıran şeyler

- **Ağı çağırırken asla Realtime kilidini tutma.** `loop` listeleri kilit altında kopyalar ve sonra dışarıda çağırır. Bunu koru.
- **Dinleyiciler sonra çalışır.** `deliver`, `client_.later` ile kuyruğa alır; dinleyici oyun yoklayınca çalışır ve bu arada kaldırılan bir dinleyici hiçbir şey duymaz.
- **Revision tekilleştirme.** Bir dinleyicinin `seen`'i, o yol için duyduğu sonuncudan yeni olmayan her değişikliği atar. `known_` başka bir şeydir: izlenen bir yolda nereye kadar hiçbir şeyin eksik olmadığı. Başka bir yol istendi diye bir yolunkini asla yükseltmeyin.
- **Geri çekilme jitter'ı.** `again()` yalnızca biten ya da sessiz kalan bir bağlantı içindir; canlı bir sunucudan gelen ret yeniden bağlanmayı tetiklemez.
- **Room yıkımı.** `end()` yolu yalnızca `shutdown` eder; `close` yıkıcıda olur ve yıkıcı yolun iş parçacığında çalışmamalıdır.
- **Cevap yuvaları.** İkili `say` içinde `replies_` yuvası göndermeden önce oluşturulur ve sonra silinir; oda biterse bekleyen çağrılar uyanır ve `connection_lost`, hiç gitmedilerse `network_error` verir.
- **Sync için yalnızca ikili.** `spawn` JSON odalarını `sync_needs_binary` ile reddeder; `move` her zaman ikili paket oluşturur.
- **Epoch sırası.** `sync.correction` üzerinde epoch bir sonraki `move`'dan önce değişmelidir, yoksa oda hareketleri atar. `sync.authority` üzerinde nesne seq 0'dan yeniden başlar.
- **Quaternion işareti.** Anlık görüntüler son olanın karşı tarafındaysa çevrilir; kaldırma, yoksa avatarlar uzun yoldan döner. Not: `Room::sample` parçaları harmanlar ve yeniden normalleştirir.
- **Tam anlık görüntüler parçalar halinde gelir.** Despawn tespiti yalnızca aynı `time` için `full_seen_.size() >= total` olduğunda çalışır.
- **Durum seq.** Daha eski `kState` paketleri atılır; WebTransport'ta bir datagram sıra dışı gelebilir.
- **SIV elle yazılmış kriptodur.** RFC 8452 test vektörleri olmadan alan matematiğini değiştirme (belirsiz: testlerin nerede olduğu; bu bölümde değil). Anahtar ve nonce uzunluğu `usable` ile denetlenir; aynı anahtarla yeniden kullanılan bir nonce yalnızca eşitliği sızdırır (SIV özelliği), yine de nonce'ları benzersiz tut.
- **TLS geri dönüşü yeniden bağlanır.** TLS 1.2 geri dönüşünde soket kapatılır ve yeniden bağlanır, bu yüzden eski bağlantı durumunu tutan her şey geçersizdir.
- **`insecure` yalnızca yerel içindir.** Bayrak olsa bile localhost/127.x/::1 olmayan her host doğrulanır.
- **Hibrit hatırlanır.** Aynı host ve portta X25519MLKEM768 sunmayı bırakan bir sunucuyu, onu önceden tanıyan her istemci reddeder. Liste, oturum dosyasındaki `hybrid`'dir.
- **Biletler tek kullanımlıktır** ve sertifikayı atlar; el sıkışma yine de yeni bir anahtar değişimi yapar.
- **Storage hataları sessizce yazar**; salt okunur bir klasör, oturumun saklanmadığı anlamına gelir.
- **Storage iş parçacığı güvenliği** her çağrının etrafındaki bir mutex'tir; dosya her `set` işleminde baştan yazılır.

## Nasıl değiştirilir

1. **Yeni bir oda olayı ekle.** `rooms.hpp` içindeki `RoomEvent`'e bir değer ekle (numaraları sabit tut; C API'yi geçerler). Olay adını `rooms.cpp` içindeki `Room::event` içinde işle ve `emit` çağır. Sonra `capi.cpp` ve diğer SDK'ların enum listelerinde eşle (bu bölümün dışında).
2. **Yeni bir ikili paket türü ekle.** Sabiti `wire.hpp` içine ekle, `wire::Writer` ile yaz ve `post` ile gönder veya `Room::bytes` içinde yeni bir `else if (kind == ...)` dalı olarak oku. `try/catch wire::Broken` yapısını koru.
3. **Realtime zamanlamasını değiştir.** `realtime.cpp` üstündeki `kPing`, `kUdpPing`, `kFirstRetryMs`, `kLastRetryMs`, `kSteady` değerlerini düzenle. Geri çekilme `Realtime::again` içindedir.
4. **Cihazda yeni bir şey sakla.** `Client` içinden `storage_.get("name")` / `storage_.set("name", json)` çağır (`home`, `session`, `content` nasıl kullanılıyor bak); `storage.cpp` içinde değiştirilecek bir şey yok.
5. **Kök sertifika ekle.** PEM'i `third_party/cacert.pem` içine ekle; `CMakeLists.txt` `roots.cpp` dosyasını yeniden üretir. Yalnızca tek bir oyun için `Config::Config` içinde ayrıştırılan `ca_pem` seçeneğini kullan.
6. **`Timeline`'ın neyi harmanladığını değiştir.** Oluştururken farklı bir `count` ver ve `sample` içindeki `angles` bit maskesini kullan; `Room::adopt` ve `Room::sample` düzeni on sayıya sabitler, bu yüzden değiştirmek ikisini ve `Room::bytes` içindeki paket ayrıştırmayı (`kSync`) düzenlemek demektir.
