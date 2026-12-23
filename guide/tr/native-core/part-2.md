# native-core — bölüm 2: Client (client.hpp, client.cpp)

## Bu bölüm nedir

Ansekai bir oyun backend'idir: oyunlara hesaplar (oyuncular), veritabanı, dosyalar, önbellek (cache), odalar (canlı maçlar), eklentiler (plugins; sunucuda çalışan Luau betikleri) ve benzeri şeyler sunan bir sunucu ürünüdür. Tsunagi, sunucunun altındaki io_uring ağ motorudur. Kura, onun nesne deposudur (object store). "Main" sunucu, paneli ve kontrol verisini tutan sunucudur; "node", oyunları çalıştıran diğer sunucudur; bir oyunun "home"u (ana sunucusu), o oyunun ömür boyu yaşadığı tek sunucudur.

Bu bölüm, native SDK'nın (bir oyunun bağlandığı C++ kütüphanesi) kalbidir. `Client`, "bir sunucudaki bir oyun" demektir. Oyun ona bir URL ve bir oyun anahtarı (game key) verir. Ardından oyun `auth.login`, `data.get`, `storage.info`, `rooms.match` gibi metotları çağırır. Her çağrı bir kuyruğa konur ve küçük bir işçi iş parçacığı (worker thread) havuzunda çalıştırılır. Cevap işçi iş parçacığında TESLİM EDİLMEZ. İkinci bir kuyruğa konur ve oyunun kendi iş parçacığı `poll()` çağırdığında callback'i çalıştırır. Bu, tüm SDK'nın ana kuralıdır: oyun callback'leri yalnızca `poll()` içinde çalışır.

`client.hpp` herkese açık tipleri (`Options`, `Result`, `SessionChange`, `Session`, `Done`, `SessionListener`) ve tüm özel durumuyla birlikte `Client` sınıfını bildirir. `client.cpp` bunları gerçekler: rota tablosu, oturum (session) yönetimi, "road" mantığı (bir modülün hangi bağlantıyı kullandığı: http, websocket, webtransport, tcp, udp), dosya yükleme ve indirme, eşleştirme (matchmaking), odalara katılma ve oda senkronizasyonu yardımcıları.

Bir "road" (bkz. `road.hpp`), bir modülün çağrılarını taşıyan açık bir bağlantıdır. Bir "lane" (şerit), istemcinin bir modül anahtarı için tuttuğu kayıttır: hangi protokolün istendiği, hangi road'un açık olduğu, şu anda açılıp açılmadığı. Bir "link", TCP veya UDP road'udur (TLS üzerinden üretilen bir anahtarla mühürlenmiş paketler). Burada "module" (modül), `auth`, `data`, `realtime`, `storage`, `cache`, `rooms`, `plugins` gibi bir sunucu özellik grubudur.

## Baştan sona nasıl çalışır

```
game thread                         worker threads (Options.threads, 1..16)
-----------                         ----------------------------------------
Client(options)  -----------------> starts N threads running work()
call("data.get", params, ...)
   push Job in jobs_  ------------> work(): pop Job
                                      run(): locate() -> send()
                                         road open?  yes: over_road()   (ws/wt/tcp/udp)
                                                     no : over_http()   (kRoutes table)
                                         exchange(): add headers, pool.send(), handle
                                           421 (move home), 503 busy (retry), >=400 (error)
                                      follow(): server said "use tcp" -> remember, open later
                                      after(): update the session (login/logout/expired)
                                      finish(): push callback into finished_
poll()  <---------------------------- (finished_ queue)
   runs callbacks on the game thread
```

Adım adım:

1. Yapıcı (constructor) URL'yi, anahtarı ve TLS ayarını kontrol eder. Bir sorun varsa `problem_` doldurulur (`invalid_url`, `invalid_key` veya bir TLS hatası) ve her çağrı 0 döndürür. Aksi halde kaydedilmiş "home" ve "session" bilgisini `Storage`'dan (cihazdaki dosyalar) yeniden yükler ve işçi iş parçacıklarını başlatır.
2. `call()` o anki token ile bir `Job` oluşturur, onu `jobs_` içine koyar ve bir işçiyi uyandırır.
3. İşçi `run()` çağırır. `locate()` oyunu hangi sunucunun tuttuğunu her başlangıçta bir kez sorar (`GET /api/network/home`); cevap yokken cihazda saklanan home onun yerini tutar. `send()` bir road veya HTTP seçer. HTTP, `over_http` -> `request` -> `exchange` yolundan geçer.
4. Sunucu başlıklarda (header) ipuçlarıyla cevap verebilir: `x-ansekai-protocol` (bu modülün hangi bağlantıyı istediği), `x-ansekai-lane`, `x-ansekai-browser` (tcp/udp açılamadığında ne kullanılacağı), `x-ansekai-files` (dosya baytlarının nereye gideceği). `follow()` bunları lane içine kaydeder ve işçi, cevap kuyruğa konduktan hemen sonra istenen road'u açar.
5. `after()` oturum değişikliklerini uygular (bir login, token ve oyuncuyu cihaza kaydeder ve realtime modülüne haber verir).
6. `finish()` callback'i kuyruğa koyar. Oyunun `poll()` fonksiyonu onu çalıştırır.

Odalar: `match()` en yakın bölgeye (region) sorar, sırada bekler (bir işçi iş parçacığı her saniye `rooms.current` sorgular), sonra odayı döndürür. `join()` bir bilet (ticket) ister, sonra odanın soketini açar (TCP/UDP link, WebTransport veya WebSocket) ve onu bir `Room` nesnesine verir (rooms.cpp).

## Dosyalar

### `src/client.hpp` — herkese açık tipler ve Client'ın özel durumu

Başlık dosyası, bir oyunun veya C API'nin (`capi.cpp`) ihtiyaç duyduğu her şeyi ve ayrıca özel üyeleri içerir. `http.hpp`, `link.hpp`, `realtime.hpp`, `rooms.hpp`, `storage.hpp`, `tls.hpp`, `websocket.hpp`, `webtransport.hpp` dosyalarını include eder.

#### `struct Options`
Oyunun istemciye verdikleri.
- `url`: oyun sunucusunun adresi (http:// veya https://).
- `game_key`: oyunun anahtarı, her istekte `X-Ansekai-Key` olarak gönderilir.
- `storage_path`: küçük cihaz dosyalarının (home, session, content cache) tutulacağı yer. `Storage` tarafından kullanılır.
- `timeout_ms` (varsayılan 10000): TLS ayarında ve her bağlantıda kullanılır. Hiçbir zaman 1'in altına inmez (`timeout_ms()` sınırlar).
- `threads` (varsayılan 3): işçi iş parçacığı sayısı. Yapıcı bunu 1..`kMaxThreads` (16) aralığına sıkıştırır.
- `ca_pem`: PEM biçiminde ek kök sertifikalar. `insecure_tls`: bu makinedeki bir sunucunun sertifika kontrolünü atlar (yalnızca yerel test için).
- `sdk` (varsayılan `"native"`): sunucuya `X-Ansekai-SDK` içinde sürümle birlikte bildirilen ad (böylece bir Godot sarmalayıcısı `godot` diyebilir).

#### `struct Result`
Bir çağrının nasıl bittiği. Her `Done` callback'ine verilir.
- `request`: çağrının aldığı id (`finish` içinde atanır).
- `status`: HTTP durumu veya bir road cevabındaki durum. 0, "hiçbir cevaba ulaşılamadı" (ağ sorunu) demektir.
- `error`: başarıda boş, aksi halde sunucudan (`not_signed_in`, `busy`...) veya istemciden (`network_error`, `timeout`, `aborted`, `unknown_method`, `live_connection_needed`, `write_failed`, `read_failed`, `file_not_found`...) gelen kısa bir kod.
- `retry_after`: saniye cinsinden, bir hata gövdesindeki `retryAfter` değerinden.
- `body`: cevap, JSON metni olarak; boşsa veya JSON değilse `"null"`. Bellek indirmesinde ham baytlardır.
- `protocol`: sunucunun bu modülden kullanmasını istediği bağlantı. Mevcut olan doğruysa boştur.
- `lane`: sunucunun bu çağrı için adlandırdığı, kendine ait bir road (kendi ayarları olan eklenti fonksiyonları için kullanılır).
- `browser`: tcp/udp açılamadığında sırayla denenecek yedek modlar (`webtransport`, `websocket`).
- `files`: dosya baytlarının gideceği yer: `http`, `websocket`, `webtransport`.
- `etag`: If-None-Match için, `W/` ve tırnaklar atılmış ETag.

#### `using Done`
`std::function<void(const Result &)>`. `poll()` içinden çağrılır.

#### `enum class SessionChange`
Oturum açmış oyuncunun neden değiştiği: `SignedIn` (1: register/login/guest), `SignedOut` (2: oyun çıkış yaptı), `Ended` (3: sunucu sonlandırdı, `not_signed_in` veya `token_expired`), `Upgraded` (4: bir misafire (guest) e-posta verildi, aynı oyuncu).

#### `using SessionListener`
`void(SessionChange, const std::string &player, const std::string &error)`. `player` oyuncu JSON'u veya boştur; `error` yalnızca `Ended` için doludur.

#### `enum class Session`
Bir çağrının, çağırmanın yanında oturumla ne yaptığı: `None`, `Start` (cevap yeni bir oturumdur), `Upgrade` (oturumdaki oyuncu değişir), `End` (logout: yerelde hemen gider), `Me` (kimsenin oturum açmamış olması bir cevaptır, hata değildir).

#### `class Client`
Kopyalama silinmiştir. Herkese açık metotlar, gerçeklemeleriyle birlikte aşağıda anlatılır. Özel kısımlar burada anlatılır:
- `struct Job`: kuyruğa konan bir birim: `id`, `method`, `params`, `session`, `token` (çağrı anında kopyalanır, böylece sonradan yapılan bir login eski bir çağrıyı değiştirmez), `done` ve `task` (çağrı yerine kendi işi, örneğin sırada beklemek veya bir aktarım).
- `struct Lane`: modül anahtarı başına: `wanted` (varsayılan "http"), `road`, `opening` (bir iş parçacığı onu açıyor), `held` (HTTP istense bile realtime modülü road'unu tutar), `exchange` (tcp/udp için öğrenilen anahtar değişimi adı), `browser` (yedekler), `link_failed` (tcp/udp'nin başarısız olduğu zaman).
- `struct Transfer`: bir yükleme/indirme için `done`, `total`, `cancelled` atomikleri.
- Üyeler: `options_`, `origin_` (oyuna verilen adres), `home_` (oyunun gerçekte yaşadığı yer), `located_`, `asked_` (origin'e en son ne zaman sorulduğu, `locating_` altında), `storage_`, `tls_`, `problem_`, `session_` (JSON `{token, player, expiresAt}` veya null), `session_listener_`, mutex'ler `state_` (home ve session) ve `locating_` (home'u bir iş parçacığı sorar), `lanes_mutex_` altında `lanes_`/`plugin_lanes_`/`webtransport_ports_`/`file_road_`/`file_session_`/`webtransport_blocked_` (atomik bir bayrak, yani kilit olmadan da okunabilir), `jobs_mutex_` ile `jobs_` kuyruğu, `wake_`, `stopping_`, `next_id_`, `finished_mutex_` ile `finished_` kuyruğu, `threads_`, `realtime_`, odalar (`rooms_`, `next_room_`, `rooms_mutex_`), `match_round_`, `transfers_` (`transfers_mutex_` ile), `active_`, `cancelled_`, `matches_` kümeleri (üçü de `jobs_mutex_` altında) ve "atanmış oda" (assigned room) dinleyicisinin durumu (`assigned_`, `assigned_room_`, `assigned_asking_`, `assigned_next_`, `assigned_mutex_`).

### `src/client.cpp` — gerçekleme

Çağıranlar: `capi.cpp` (C API her herkese açık metodu sarar), `realtime.cpp` (`live_call`, `release_live`, `protocol_of`, `later`, `tls`, `timeout_ms` kullanır), `rooms.cpp` (`timeout_ms`, `player`, `later`, `sync_list` kullanır).

#### `kMaxThreads` (16), `kLinkRetry` (60 s), `kBusyTries` (3)
Dosya düzeyinde sabitler. Aşağıdaki tabloya bakın.

#### `struct Route` ve `kRoutes`
Metot adından HTTP fiiline (verb) ve yola giden bir tablo. Web SDK ile aynı tablodur. HTTP üzerinden yalnızca bu tablodaki metotlar gidebilir. Dikkat: `auth.me` GET'tir, geri kalan her şey POST'tur. Metotlar: auth (register, login, guest, google, upgrade, logout, me), data (get, list, set, delete, increment), realtime (get, list, set, delete, sync), `plugins.call`, storage (info, list, url, update, delete), cache (get, set, delete, increment), rooms (current, match, cancel, create, list, regions, join). Yükleme ve indirme burada yoktur: kendi yolları vardır.

#### `kMatchPollMs` (1000), `kAssignedEvery` (2 s), `kPingRounds` (3)
Yerel sabitler: eşleştirmenin ne sıklıkla oda aradığı, atanmış oda dinleyicisinin ne sıklıkla sorduğu, bölge başına kaç zamanlı ping yapıldığı.

#### `kLiveOnly`
`realtime.subscribe`, `realtime.unsubscribe`, `realtime.ping` kümesi. HTTP üzerinden bunlar `unknown_method` yerine `live_connection_needed` döndürür.

#### `browser_modes(text)`
`x-ansekai-browser` başlığındaki virgüllü listeyi böler. Yalnızca `webtransport` ve `websocket` değerlerini, her birini bir kez ve sırayla tutar. Örnek: `"webtransport,foo,websocket,websocket"` sonucu `[webtransport, websocket]` verir.

#### Güvenli JSON okuma (`src/fields.hpp`, `src/fields.cpp`)
Sunucunun gönderdiği her şey bunlarla okunur, böylece eksik ya da başka türden bir alan asla istisna fırlatmaz. `read_json(text)` ayrıştırır; bozuk JSON ya da `kMaxDepth`'ten (300 seviye; sunucunun kendisi 256 okur) derin olan için atılmış (discarded) bir değer verir. `write_json(value)` oyun için bir metin yazar ve UTF-8 olmayan baytların yerine bilinmeyen harf işaretini koyar. `field_of(value, name)` bir alanı ya da null verir; `text_of`, `whole_of`, `number_of`, `flag_of` ve `port_of` onu string, tam sayı, sayı, bool ya da port olarak, olmazsa varsayılanını verir.

#### `guarded(work)`
Bir çağrının işini çalıştırır ve istisnayı başarısız bir `Result`'a çevirir, böylece hiçbir şey işçi iş parçacığını bitirmez: oyunun UTF-8 olmayan ya da çok derin bir metni için `invalid_json`, geri kalan her şey için `server_error`.

#### `read_reply(reply, result)`
Bir road üzerinden gelen cevaptan `Result`'ın status, body, error ve `retryAfter` alanlarını doldurur. İki `over_road` metodu da bunu kullanır.

#### `open_beside(path, append)`
Bir indirmenin `.part` ve `.part.etag` dosyalarını açar. Windows dışında bu adın altındaki bir sembolik bağ reddedilir (`O_NOFOLLOW`).

#### `failed(error)`
Yalnızca `error` alanı dolu (status 0) bir `Result` kurar.

#### `encode(text)`
Bir URL sorgusu için yüzde kodlaması (percent-encoding) yapar. Harfler, rakamlar ve `- _ . ~` kalır; diğer her bayt `%XX` olur. Örnek: `"a b"` sonucu `a%20b` olur.

#### `hex_of(bytes)` ve `bytes_of_hex(hex)`
Baytlardan küçük harfli hex'e ve geri. Metin hex değilse ya da basamak sayısı tekse `bytes_of_hex` boş bir string verir.

#### `module_of(method)`
İlk noktadan önceki kısım: `"data.get"` sonucu `"data"` verir. Normal çağrıların lane anahtarı budur.

#### `Client::sdk_name()`
`options_.sdk + "/" + ANSEKAI_SDK_VERSION` döndürür (sürüm, CMake'teki proje sürümünden gelir). `X-Ansekai-SDK` olarak gönderilir.

#### `Client::Client(options)`
"Baştan sona" bölümünde anlatılmıştır. Sıra: URL'yi ayrıştır, anahtarı kontrol et, TLS hatasını kontrol et, `origin_` ve `home_` değerlerini ayarla, kaydedilmiş `home`u yükle (yalnızca aynı origin ile saklanmışsa ve `address_of`'tan geçerse; başkası silinir), `hybrid` altında saklanan sunucuları `tls_`'e ver ve yenilerini sakla, kaydedilmiş `session`ı yükle (token'lı bir nesne olmalıdır), `Realtime` oluştur, iş parçacıklarını başlat. Hata durumunda `problem_` doldurulmuş ve iş parçacığı olmadan erken döner. Depolama hataları sessizdir (bunu storage nesnesi halleder).

#### `Client::~Client()`
Kapatma sırası önemlidir: `stopping_` ayarlanır ve kuyruktaki işler temizlenir; sırada bekleyenler bitsin diye `match_round_` artırılır; her oda bırakılır (`rooms_` içinden dışarı alınıp kilidin dışında düşürülür); her road lane'lerden (ve `file_session_` içinden) alınıp `close()` edilir, böylece hiçbir iş parçacığı zaman aşımını beklemez; realtime durdurulur; tüm işçiler uyandırılıp birleştirilir (join). `finished_` içinde bekleyen callback'ler asla çalıştırılmaz.

#### `Client::call(method, params, session, done)`
Herkese açık. İstek id'sini döndürür; istemcide sorun varsa veya duruyorsa 0 döndürür. O anki token'ı işe kopyalar. `Session::End` için oturum bellekten ve cihazdan hemen silinir (sunucu bunu hiç duymasa bile), ardından yalnızca gerçekten bir oturum varsa `realtime_->signed_in_changed()` ve bir `SignedOut` olayı gelir. Token'ı olmayan `Me` veya `End` için ağa hiç çıkmadan hemen cevap verir (`{"player":null}` veya `null`). Aksi halde iş kuyruğa konur ve bir işçi uyandırılır. Sınır durumu: işteki token, çağrı anındaki token'dır. Çağıran: C API.

#### `Client::poll()`
Herkese açık, oyun iş parçacığında. Önce, `on_assigned` ile biri dinliyorsa, kimse zaten sormuyorsa, 2 sn'lik zamanlayıcı dolmuşsa ve bir token varsa, gizli bir `rooms.current` isteği başlatır. Bu cevap geldiğinde, id'si en son duyurulandan farklı olan bir oda, oda JSON'uyla dinleyiciyi çağırır (yeni oda başına bir kez). Sonra `finished_` kuyruğunu dışarı alır ve her callback'i sırayla çalıştırır. Kaç tane çalıştığını döndürür. Callback'ler hiçbir kilit tutulmadan çalışır, bu yüzden istemciyi geri çağırabilirler.

#### `Client::player()`
Oyuncu JSON string'ini döndürür; kimse oturum açmamışsa `""` döndürür. `state_` altında.

#### `Client::protocol_of(module)`
O lane'in açık ve canlı road'unun protokolü; yoksa `"http"`.

#### `Client::realtime()`
`Realtime` nesnesini döndürür. Başarılı bir yapıcıdan sonra asla null değildir (`problem_` doluysa null'dur: çağırmayın).

#### `Client::problem()`
Yapıcıdan gelen hata metni; sorun yoksa boş.

#### `Client::token()`
Mevcut oturum token'ı veya `""`.

#### `Client::later(callback)`
Herhangi bir fonksiyonu `finished_` içine iter, böylece bir sonraki `poll()` içinde çalışır. Odalar ve realtime, olayları oyun iş parçacığında teslim etmek için kullanır.

#### `Client::tls()` ve `Client::timeout_ms()`
TLS ayarını ve zaman aşımını (en az 1) döndürür.

#### `Client::live_call(pool, method, params)`
Realtime modülü içindir. `realtime` lane'ini `held` olarak işaretler, istenen protokolü belirler (istenirse tcp/udp/webtransport, aksi halde websocket, çünkü HTTP değişiklikleri duyamaz), başka bir iş parçacığı road'u açarken zaman aşımına kadar bekler (her 10 ms'de bir yoklayarak), gerekirse `open_lane` ile açar, sonra `over_road` ile onun üzerinden çağırır. Hiçbir road açılamazsa `network_error` döndürür. Çağıran: realtime.cpp.

#### `Client::release_live()`
`held` bayrağını temizler. Modül HTTP istiyorsa road alınıp kapatılır (kilidin dışında).

#### `Client::work()`
İşçi iş parçacığı döngüsü. Tek bir `http::Pool` sahiplenir (böylece HTTP bağlantıları çağrılar arasında açık kalır). `wake_` üzerinde bekler, bir iş çeker, çalıştırır (`task(pool)` veya `run`), sonra `heard_files`, `after`, `finish`. `run`, `move` ayarlamışsa o lane'i hemen `open_lane` ile açar. `stopping_` olduğunda döner.

#### `Client::run(pool, job, move)`
Lane anahtarını alır, `locate`, `send`. Durumu olan bir `plugins.call` için, `result.lane` değerine göre eklentinin kendi lane'ini (`plugin_lanes_[name]`) saklar veya siler. `rooms` dışındaki her modül için lane ve ipuçlarıyla `follow` çağırır. Odalar asla taşınmaz: HTTP ve kendi soketlerini kullanırlar.

#### `Client::send(pool, key, method, params, token, again)`
Bir anahtar için road seçer. Road boyutu taşıyamıyorsa (`fits`; UDP tek bir paket taşır; boyut method + params + token + 64 olarak tahmin edilir) bu seferlik HTTP ile gider. Road bozulmuşsa ve status 0 ise bir kez HTTP üzerinden yeniden dener (`again`). Sunucu `wrong_connection` cevabı verip bir protokol adlandırırsa, tarayıcı yedeklerini saklar, o lane'i açar ve çağrıyı bir kez tekrarlar; yalnızca açılan road istenen protokol veya yedeklerden biri ise. Özyineleme `again` ile sınırlıdır.

#### `Client::over_http(pool, method, params, token)`
`kRoutes` içinde arar. Bilinmeyen metot `unknown_method` (veya `live_connection_needed`) verir. POST gövdeleri, params bir nesne ise params'tır, değilse `{}`. `request` çağırır.

#### `Client::request(pool, verb, path, body, token, again)`
JSON içerik türü ve gövde metniyle bir `http::Request` kurar, `exchange` çağırır.

#### `Client::exchange(pool, request, token, again, busy)`
Her HTTP çağrısı için tek kapı. `X-Ansekai-Key`, `X-Ansekai-SDK` ve (token varsa) `Authorization: Bearer` ekler. `home_` adresine gönderir. Sonra:
- Cevap yok: daha önce yeniden denenmemişse ve hata ağdan geliyorsa (`aborted`, `read_failed`, `write_failed` ya da `invalid_request` değilse) `home_moved` origin'e yeniden sorar ve oyun başka bir yerdeyse çağrı bir kez daha gider.
- `x-ansekai-protocol` (kabul edilen değerler http, websocket, webtransport, tcp, udp), `x-ansekai-lane`, `x-ansekai-files`, `x-ansekai-browser`, `etag` (`W/` ve tırnakları atar) başlıklarını okur.
- Status 421: gövde yeni bir `home` adlandırır. Sayılıp sayılmayacağına `told_home` karar verir ve onu saklar; sonra çağrı bir kez tekrarlanır.
- `busy` hatalı Status 503 (en fazla `kBusyTries` kez): `retry-after` saniye (yoksa 1) çarpı rastgele 0.5..1.5 kadar uyur, böylece birlikte geri çevrilen bir kalabalık birlikte geri dönmez, ve yeniden dener.
- Status >= 400: `error` gövdeden veya `server_error`, ve tam sayı ise `retryAfter`.
- `body`, boşsa veya JSON değilse `"null"`, değilse ham metindir.
Not: gövde bir sink'e akıtılan indirme olabilir (bu durumda gövde boştur).

#### `Client::retry(request, error)`
Bir isteği tekrarlamadan önce, dosya kaynağını başa sarar ve sink'i sıfırlar. Bu başarısız olursa tekrar `read_failed` veya `write_failed` ile iptal edilir.

#### `Client::over_road(road, method, params, token)` (bir road üzerinden çağrı)
`road.call` çağırır. `{status, body, protocol, lane, files, browser}` cevabını HTTP yoluyla birebir aynı şekilde bir `Result`a çevirir (böylece çağıranlar hangi road olduğunu umursamaz). Hata ve `retryAfter` aynı şekilde okunur. nullopt cevabı `failed(error)` olur.

#### `Client::road_of(key)`
Bir lane'in açık road'unu döndürür, yoksa null. Ölmüş bir road veya sunucunun sessizken unuttuğu bir link (`stale()`) burada (kilidin dışında) kaldırılıp kapatılır, böylece bir road kendi iş parçacığında kendini asla kapatmaz.

#### `Client::open_link(pool, url, path, body, udp, exchange, error)`
Bir TCP veya UDP linki kurar. `path`e (modüller için `/api/link/session`, odalar için `/api/rooms/link`) TLS üzerinden POST yapar; anahtarı ve anahtar değişimi `ml_kem...` ise `publicKey` içinde yeni bir açık anahtarı (`kem::generate`) gönderir. Değişim `ml_kem...` iken `kem::generate` başarısız olursa hata `unsupported_key_exchange` olur. Sunucu `invalid_public_key` cevabı verip desteklenen bir `keyExchange` adlandırırsa, onu benimser ve bir kez daha dener (en fazla iki deneme). Cevapta `ciphertext` varsa, decapsulate eder (`kem::decapsulate`) ve TLS anahtarıyla karıştırılmış oturum anahtarını türetir (`kem::derive`); başarısızlık `key_exchange_failed` olur. `link::session_of` oturumu okur; sonra bir `link::Link` oluşturulur ve `open(host)` bağlanır. Herhangi bir hatada `error` doldurularak null döndürür. `exchange` parametresi giriş/çıkıştır: öğrenilen değişim adı lane içinde tutulur.

#### `Client::webtransport_port(pool, url)`
Sunucu başına bir kez `GET /api/link/webtransport` sorar ve portu `webtransport_ports_` içinde önbelleğe alır (0 = yok). Başarısız bir istek 0 döndürür ve önbelleğe alınmaz; kullanılabilir port içermeyen bir cevap 0 olarak önbelleğe alınır.

#### `Client::open_webtransport(url, port, target)`
Bir `wt::Transport` (QUIC) açar. `timeout` veya `network_error` ile başarısız olursa `webtransport_blocked_` ayarlanır: o andan itibaren WebSocket onun yerini alır, bu istemci için sonsuza dek (WebTransport'u olmayan bir tarayıcı gibi).

#### `Client::open_lane(pool, key, protocol)`
Bir modülün istediği road'u açar. Başka bir iş parçacığı zaten açıyorsa veya istemci duruyorsa null döndürür; canlıysa ve zaten o protokolse mevcut road'u döndürür. Adımlar: `opening` işaretle, `locate`, sonra
1. tcp/udp: `open_link`; değişimi hatırla; başarısızlıkta `link_failed` ayarla; başarıda `listen` (`realtime` anahtarı için, ilk baytı 0x80'in altında olan paketler `realtime_->push`a gider, kayıp `realtime_->lost()` çağırır).
2. Yedek listesi: `["websocket"]`, webtransport için `["webtransport","websocket"]`, ya da sunucu adlandırmışsa tcp/udp için lane'in `browser` listesi.
3. WebTransport (https gerekir ve engelli olmamalıdır), anahtar `/api/webtransport?key=...&module=...` adresinde.
4. İzin veriliyorsa WebSocket `/api/socket?key=...&module=...`.
5. Kilit altında: `opening` temizle, yeni road'u yerine koy, eskisini kilidin dışında kapat.
Dikkat: fonksiyon nasıl biterse bitsin, istisnayla bitse bile `opening` temizlenir: ayarlandıktan hemen sonra yapılan bir koruma nesnesi bunu yapar.

#### `Client::follow(key, protocol, browser, move)`
Modül hangi bağlantıyı istediğini söyledi. `browser` saklanır, engelliyse `webtransport` `websocket`e eşlenir, `lane.wanted` ayarlanır. İstenen road yoksa, "dinlenmiyorsa" (resting) ve açılmıyorsa `move = key` ayarlanır (işçi onu cevaptan sonra açar). Lane'in canlı bir road'u varsa (yerine geçen) ve `link_failed` `kLinkRetry`den daha yakın bir zamandaysa, tcp/udp "dinleniyor" sayılır (böylece engelleyen bir ağ her çağrının zaman aşımını beklemesine yol açmaz). HTTP istiyorsa ve `held` olmayan bir road varsa o road'u kapatır.

#### `Client::lane_key(method, params)`
Normalde `module_of(method)`. `plugin_lanes_` içinde bilinen bir `name` ile `plugins.call` için, o eklentinin kendi lane'i.

#### `Client::locate(pool)`
Bu çalışmada origin'e bir kez sorulduğundan emin olur. `locating_`, bir iş parçacığının sormasına, diğerlerinin beklemesine izin verir. `ask_home` çağırır ve ne olursa olsun `located_` true olur.

#### `Client::ask_home(pool)`
Origin üzerinde `GET /api/network/home`, `locating_` altında çağrılır. Origin'den başka bir home biliniyorsa en çok `kKnownHomeWaitMs` bekler. 404 ya da boş bir `home` origin'in kendisi demektir, `address_of`'un kabul ettiği bir `home` şu ankinin yerine geçer, geri kalan her şeyde (cevap yok, 500) şu anki kalır.

#### `Client::take_home(home)`
`home_`'u ayarlar ve depolamada `home` altına `{origin, url}` yazar; home origin'in kendisiyse hiçbir şey saklanmaz. Dosya yalnızca bu not değiştiyse yazılır.

#### `Client::told_home(server, home)`
`server`'ın verdiği bir 421. Çağrı yoldayken home değiştiyse `server`'ın dediği yok sayılır ve çağrı yeni home'a gider. Aksi halde adlandırılan adres, `address_of` kabul ederse sayılır. Çağrının gideceği başka bir sunucu varsa true döndürür.

#### `Client::home_moved(pool, silent)`
`silent` home'u cevap vermedi. Başka bir çağrı yeni home'u zaten bulmadıysa, home origin'in kendisi değilse ve origin'e son `kHomeRest` içinde sorulmadıysa origin'e yeniden sorar. Home artık başka biriyse true. Aynı kalan bir home, origin kapalıyken de korunur.

#### `Client::address_of(text)`
Bir sunucunun adlandırdığı her adresin kuralı (home, odanın `url`'si, bölge probe'u): `Url::parse` kabul etmeli ve origin https ise adres de https olmalıdır. Başka bir alan adındaki adlar sorun değildir.

#### `Client::after(job, result)`
Bir çağrıdan sonra oturum muhasebesi, `state_` altında:
- Cevapta token ile `Start`: `{token, player, expiresAt}` saklanır, cihaza kaydedilir, `SignedIn` olayı.
- `Upgrade`: `player` değiştirilir, `Upgraded` olayı.
- Hata `not_signed_in` veya `token_expired` ve işin token'ı mevcut olana eşit: oturum temizlenir, `Ended` olayı (bu arada gelen daha yeni bir oturum korunur).
- `not_signed_in` ile `Me`: hata temizlenir ve gövde `{"player":null}` olur.
Sonra, kilidin dışında, oturum başladıysa veya bittiyse `realtime_->signed_in_changed()` (bir `Upgrade` bunu çağırmaz) ve olay için `session_changed`. Sınır durumu: `Ended` ile biten bir `Me` çağrısı için hata önce temizlenir, bu yüzden dinleyici boş bir `error` alır.

#### `Client::on_session(listener)`
Dinleyiciyi ayarlar (boş olan onu durdurur).

#### `Client::session_changed(change, error)`
Dinleyiciyi ve mevcut oyuncuyu kopyalar ve çağrıyı `later` ile kuyruğa koyar, böylece oyun bunu `poll()` içinde duyar.

#### `Client::finish(job, result)`
Id'yi `active_` ve `matches_` içinden kaldırır. Oyun iptal ettiyse (`cancelled_`), sonuç `aborted` olur. `request` ayarlanır ve callback kuyruğa konur.

#### `Client::start(task, done)`
Kendi işini (bir metot çağrısı değil) kuyruğa koyar. Sorun veya durma halinde 0 döndürür. poll, content, match, join, leave, `sync_spawn`, `sync_despawn`, `sync_list`, `room_send` ve `transfer` tarafından kullanılır.

#### `Client::transfer(task, done)`
`start` gibi, ama `transfers_` içine kaydedilen bir `Transfer` durumuyla (böylece `progress` ve `cancel` onu bulabilir). Durum, callback çalıştığında kaldırılır. İnce nokta: id bir shared pointer içinde tutulur, çünkü callback ona `start` dönmeden önce ihtiyaç duyar.

#### `Client::upload(source, options, done)`
Token gerekir (yoksa `not_signed_in`). `name` ve verilmişse `access`, `folder`, `id` ile sorguyu kurar (hepsi `encode` edilir); içerik türü varsayılanı `application/octet-stream`. İlerleme `state.done` değerini günceller ve false döndürmek `cancelled` durumunda onu durdurur. `locate`, sonra bir baş JSON ile (method upload, key, token, size, name, isteğe bağlı alanlar, contentType) `over_road`. Bir road kabul ettiyse cevap odur. Aksi halde `POST /api/storage/upload?...` olarak HTTP üzerinden gönderilir ve `hint("storage", ...)` bir sonraki dosya için sunucunun isteklerini izler.

#### `Client::download(id, offset, length, path, done)`
`path` boşsa baytlar `result.body` içinde (bellekte) biter. Bir path ile (not: bu durumda `offset` yok sayılır, başlangıç saklanan parçanın boyutu veya 0'dır):
1. Dosya `path.part` içine yazılır, dosyanın etag'i `path.part.etag` içinde.
2. Önce etag ve boyut için `storage.info` sorar. Kaydedilmiş etag ona eşitse ve parça varsa, parçanın boyutundan devam eder (resume). Farklı bir etag baştan başlar. `have > whole` veya bir boyut hatası baştan başlar. `storage.info` kendisi başarısız olursa o hata döndürülür (cevapta `file` nesnesi yoksa `file_not_found`) ve sunucu gerçekten cevap verdiyse (status 0 değil) parça dosyaları silinir. Etag dosyası veya parça yazılamazsa sonuç `write_failed` olur.
3. `from > 0` veya `length > 0` olduğunda bir `Range: bytes=from-end` başlığı eklenir.
4. Sink dosyaya veya belleğe yazar; `reset` (bir yeniden denemede kullanılır) parçayı `have` boyutuna kısaltır ve sona gider.
5. `have >= whole` ise hiçbir şey getirilmez. Aksi halde önce `over_road`, sonra HTTP.
6. Sonrasında: başarısız bir close `write_failed` olur. Devam edildiyse (`have`, 0 ile `whole` arasında) ama status 206 değilse, sunucu dosyanın tamamını göndermiştir ve baytları ikiye katlar, bu yüzden `network_error` ile başarısız olur ve parçayı unutur. Başarıda parça `path` olarak yeniden adlandırılır, etag dosyası silinir ve gövde `{"path","size"}` olur. `network_error`, `timeout` veya `aborted` durumunda parça bir sonraki deneme için kalır; diğer her hata onu siler.

#### `Client::over_road(pool, head, body, request, taken)` (dosya sürümü)
Sunucunun dosyalar için adlandırdığı road üzerinde bir dosya taşır. `road` kararı `file_road_`dan veya dosya taşıyorsa storage lane'inden gelir, yoksa http. WebTransport storage lane'inde veya ayrı bir oturumda (`file_session`) denenir, sonra bir WebSocket (`ws::Socket::send_file`). `taken` çağırana söyler: true "bu nihai cevaptır", false "HTTP kullan" demektir. Bir road bozulursa kaynak başa sarılır ve sonraki road birinci bayttan başlar. `aborted`, `read_failed`, `write_failed` her şeyi durdurur (`taken` true). Hiçbir şey dosyayı almadıysa boş bir `Result` döndürür.

#### `Client::file_session(pool)`
Storage başka bir bağlantıda yaşadığında, yalnızca dosyalar için bir WebTransport oturumu. Canlıyken yeniden kullanılır, bozulduysa değiştirilir. WebTransport portu yoksa veya açılamazsa null döndürür.

#### `Client::heard_files(result)`
`result.files` http, websocket veya webtransport ise onu `file_road_` içine saklar.

#### `Client::hint(pool, key, result)`
HTTP üzerinden giden dosya baytları için: cevabın isteklerini yine de uygular (`heard_files`, `follow`) ve taşınan lane'i açar.

#### `Client::progress(request, done, total)`
Bir yükleme veya indirmenin sayaçlarını okur. Çalışmıyorsa false.

#### `Client::cancel(request)`
Bir aktarımda `cancelled` ayarlar (progress callback'i bunu görür ve gerçekten durur). İş hâlâ kuyruktaysa kaldırılır ve `aborted` ile sonlandırılır. Zaten çalışıyorsa id `cancelled_` içine girer ve sonuç bittiğinde `aborted` olur (sunucu yine de yapmış olabilir). Çalışan bir match, beklemesi bitsin diye `match_round_` değerini artırır.

#### `Client::on_assigned(listener)`
Dinleyiciyi ayarlar ve zamanlayıcıyı sıfırlar, böylece bir sonraki `poll` hemen sorar.

#### `Client::rooms_call(pool, action, body)`
Oda çağrıları bir oyuncu gerektirir (aksi halde `not_signed_in`) ve her zaman HTTP üzerinden gider: `locate`, sonra `over_http("rooms."+action)`.

#### `Client::nearest_region(pool)`
`rooms.regions` çağırır. İkiden az bölge varsa tek olanı veya varsayılanı döndürür. Aksi halde ilk `kMaxRegions` bölgenin `probe` URL'sine ping atar (boş bir probe oyunun home'u demektir; `probe` alanı olmayan ya da `address_of`'un reddettiği bölgeler atlanır), her seferinde en çok `kPingWaitMs` bekler: bir ısınma isteği, sonra `kPingRounds` zamanlı istek, en küçük süre kazanır. Hiçbiri cevap vermezse varsayılanı verir. Başarısız bir liste `""` döndürür.

#### `Client::content(language, done)`
Metinleri ve uzaktan yapılandırmayı (remote config) getirir. Dil harflere, rakamlara, `-` ve `_` karakterlerine temizlenir (adres için güvenli). Son cevap cihazda tutulur (`content` anahtarı: language, etag, body). `If-None-Match` gönderir. Aynı dil için saklanmış bir kopya varsa, 304 onu status 200 olarak döndürür; `network_error` veya `timeout` onu hata temizlenmiş olarak döndürür ama status olduğu gibi kalır (bu ikisi için 0). O dil için saklanmış kopya yoksa `If-None-Match` gönderilmez ve hatalar olduğu gibi geçer. Taze bir 200 kaydedilir; `no_content` kaydedilmiş kopyayı siler. Yalnızca bir dil tutulur. Not: kaynak koddaki yorumu yanlışlıkla sırada beklemeyi anlatır (yanlış yere konmuş bir yorum), ama kod content'tir.

#### `Client::match(template, region, done)`
Sırada bekleme. `match_round_` değerinin bir anlık görüntüsünü alır. Görev: bölgeyi seç (verilen veya `nearest_region`), oyuncunun daha önce içinde olduğu odayı hatırlamak için `rooms.current` çağır, `rooms.match` çağır. Sonra döngü: 50 ms'lik adımlarla en fazla 1 sn uyur ve `stopped()` kontrol eder (istemci duruyor veya round değişti): durma halinde `rooms.cancel` çağırır ve `aborted` döndürür. Sonra `rooms.current`; öncekinden farklı id'li bir oda beklemeyi bitirir ve oda JSON'unu döndürür. Sıra oyuncuyu unuttuysa (`waiting` false), `rooms.match`i yeniden çağırır. Bir yoklamadaki hatalar yok sayılır. Bütün bu süre boyunca bir işçi iş parçacığını tutar. Kuyruğa konduktan sonra id `matches_` içine eklenir, böylece `cancel` onu durdurabilir.

#### `Client::cancel_matches()`
`match_round_` değerini artırır: bekleyen her match `aborted` ile biter.

#### `Client::join(room_id, binary, listener)`
Bir oda tutamacı (handle) döndürür (istek id'si değil), ya da 0 (`room_id` boşsa veya istemcide sorun varsa da 0). Olayların bir yeri olsun diye hemen bir `Room` yapar, sonra bir görev: `rooms.join`, `ticket`, isteğe bağlı `url` (başka bir sunucudaki oda), `room.connection` (`mode`, `keyExchange`, `encryption`) ve `webtransport.port` içeren bir giriş verir. `address_of`'un reddettiği bir `url`, katılımı `invalid_url` ile bitirir. Görevi hangi hata bitirirse bitirsin, görevin callback'i oyuna tek bir `Failed` olayıyla söyler. Bağlantı seçimi:
1. mode tcp/udp ise ve değişim ile şifre (cipher) destekleniyorsa: `/api/rooms/link` adresine `open_link`; geçici bir `Room`a bağla (`attempt`).
2. mode webtransport ise ve ikili (binary) biçim, https, engelli değilse: `/api/rooms/webtransport?ticket=` adresine `open_webtransport`.
3. Aksi halde veya bir başarısızlıktan sonra (her başarısızlık başka bir `rooms.join` ile yeni bir bilet ister): bir WebSocket `/api/socket?ticket=`.
`attempt`, denerken `rooms_[handle]` içine yeni bir Room koyar ve başarısızlıkta eskisini geri koyar. Oyun bu arada odayı bıraktıysa sessizce durur. Başarısızlıklar hatayla `RoomEvent::Failed` yayar. `start` başarısız olursa tutamaç kaldırılır.

#### `Client::room(handle)`
Bir tutamaç için Room veya null.

#### `Client::leave(handle)`
Odayı haritadan hemen kaldırır (artık olay yok) ve bir işçide leave der (odayı bekler). İstek id'sini veya 0 döndürür.

#### `Client::sync_spawn`, `sync_despawn`, `sync_list`
Sync = fizik senkronizasyonu (physics sync) özelliği: bir oyuncunun bir odada hareket ettirdiği nesneler diğerleriyle paylaşılır. Bunlar `Room::spawn`, `Room::despawn` ve `Room::list` metotlarını bir işçide çalıştırır (odanın cevabını beklerler). Tutamaç bilinmiyorsa 0 döndürürler. `sync_list` için callback ve id yoktur (anlık görüntü bir olay olarak gelir).

#### `Client::room_send(handle, message, done)`
Bir işçide `Room::say("message", message)` çalıştırır. Tutamaç bilinmiyorsa 0.

## Ayarlar, sabitler ve sınırlar

| Ad | Değer | Anlamı |
|---|---|---|
| `kMaxThreads` | 16 | işçi iş parçacığı üst sınırı |
| `Options.threads` | 3 | varsayılan işçi sayısı, 1..16 aralığına sıkıştırılır |
| `Options.timeout_ms` | 10000 | varsayılan zaman aşımı, asla 1'in altına inmez |
| `kLinkRetry` | 60 s | başarısız bir tcp/udp bundan önce yeniden denenmez |
| `kBusyTries` | 3 | bir 503 `busy` kaç kez yeniden denenir |
| busy bekleme yayılımı | 0.5..1.5 | `Retry-After` üzerinde rastgele çarpan (yoksa 1 sn) |
| `kMatchPollMs` | 1000 | sırada beklemenin ne sıklıkla oda aradığı (durma kontrolü her 50 ms) |
| `kAssignedEvery` | 2 s | atanmış oda dinleyicisinin ne sıklıkla sorduğu |
| `kPingRounds` | 3 | bölge başına zamanlı ping sayısı |
| `kMaxRegions` | 32 | ping atılan bölge sayısı |
| `kPingWaitMs` | 3000 | tek bir ping için en uzun bekleme |
| `kKnownHomeWaitMs` | 3000 | home biliniyorken bir başlangıcın origin'i ne kadar beklediği |
| `kHomeRest` | 10 s | origin'e bundan önce yeniden sorulmaz |
| `kMaxDepth` (fields.cpp) | 300 | okunan en derin JSON |
| `send` içindeki boyut payı | +64 | `fits` kontrol edilirken çağrı boyutuna eklenen bayt |
| storage anahtarları | `home` (`{origin, url}`), `session`, `content`, `hybrid` | cihazda tutulanlar |
| gönderilen başlıklar | `X-Ansekai-Key`, `X-Ansekai-SDK`, `Authorization` | her istekte |
| okunan başlıklar | `x-ansekai-protocol`, `-lane`, `-files`, `-browser`, `etag`, `retry-after` | sunucu ipuçları |

## Isıran şeyler (tuzaklar)

- Callback'ler yalnızca `poll()` içinde çalışır. Oyun hiç poll etmezse hiçbir cevap, olay veya oda mesajı gelmez.
- `Result.status == 0` hiçbir cevabın gelmediği anlamına gelir. Bir sunucu cevabı asla 0 değildir.
- Kilit kuralları: road'lar her zaman `lanes_mutex_` ve `state_` DIŞINDA kapatılır. Callback'ler ve dinleyiciler kilit altında kopyalanır ve dışında çağrılır. Düzenleme yaparken bunu koruyun.
- `open_lane`, aynı lane'i başka bir iş parçacığı zaten açıyorsa null döndürür. Çağıranlar null'ı kabul etmelidir.
- Sırada bekleme (`match`) uzun süre bir işçi iş parçacığını alır. `threads = 1` iken diğer çağrılar onun arkasında bekler.
- Çalışan normal bir çağrının `cancel`ı sunucuyu durdurmaz; yalnızca sonucu `aborted` olur.
- Bir https oyun asla düz http'ye inmez: bir sunucunun adlandırdığı her adres `address_of`'tan geçer. Yeni bir adres için de onu kullan.
- Kaydedilmiş bir home eski olabilir: origin'e her başlangıçta ve home cevap vermeyince yeniden sorulur.
- `webtransport_blocked_` istemcinin ömrü boyunca asla sıfırlanmaz.
- Devam ettirilen bir indirme `.part` ve `.part.etag` dosyalarına bağlıdır; bir indirme çalışırken bunları elle silmeyin veya yeniden adlandırmayın.
- `Session::End`, sunucu logout'u duymadan önce oturumu temizler; işin token'ı yine de gönderilir.
- Oda çağrıları her zaman oturum açmış bir oyuncu gerektirir ve asla başka bir road'a taşınmaz.
- Sunucunun JSON'unu `read_json` ve `fields.hpp` yardımcılarıyla oku, asla `json::value` ya da sabit bir nesnede `operator[]` ile değil: başka türden bir alan orada istisna fırlatır, eksik olan ise tanımsız davranıştır.

## Nasıl değiştirilir

1. HTTP üzerinden yeni bir sunucu metodu eklemek: `client.cpp` içindeki `kRoutes`a bir satır ekleyin (`{"module.name", {"POST", "/api/..."}}`). `Client::call` için başka bir şey gerekmez. C API veya bir sarmalayıcı bir fonksiyona ihtiyaç duyuyorsa, onu `capi.cpp` içine ekleyin (başka bir bölüm).
2. İstemcinin cihazda tuttuğu yeni bir şey eklemek: `content` gibi `storage_.get(key)` / `storage_.set(key, value)` kullanın ve yeniden başlatmadan sağ çıkması gerekiyorsa yapıcıda okuyun.
3. Yeni bir cevap ipucu başlığı eklemek: onu `exchange` içinde ve `over_road` içinde (road cevabı) okuyun, `client.hpp` içindeki `Result`a bir alan ekleyin ve `run` veya `follow` içinde buna göre davranın.
4. Yeni bir bağlantı türü (yeni bir `Road`) eklemek: `Road`u gerçekleyin (`road.hpp`), onu `open_lane` içinde açın (yedek döngüsünden önce), adı `exchange` ve `send` içindeki kabul edilen protokol listelerine ekleyin ve `follow` içinde ne yapacağına karar verin.
5. Yeni bir arka plan işi türü eklemek (`content` gibi): `start(task, done)` çağıran herkese açık bir metot yazın; görev işçinin `http::Pool`unu alır, önce `locate(pool)` çağırmalıdır ve bir `Result` döndürür. Uzun döngüler `stopping_` kontrol etmelidir.
