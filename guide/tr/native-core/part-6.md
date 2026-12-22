# native-core — bölüm 6: oda tel biçimi (`wire.hpp`, `wire.cpp`)

## Bu bölüm nedir

Ansekai bir oyun arka ucudur (backend). Tsunagi onun io_uring tabanlı ağ motorudur. "Oda" (room), bir sunucuda bir maç, bir lobi ya da bir dünya için Luau kodunun (sunucu betik dili) çalıştığı yerdir. Oyuncu odayla bir soket üzerinden konuşur. Soket JSON metin çerçeveleri (frame) ya da sıkı bir biçimde ikili (binary) çerçeveler taşıyabilir. Bu bölüm, yerel SDK'nın okuyup yazdığı haliyle o ikili biçimdir.

İki dosya küçüktür. `src/wire.hpp` paket tür baytlarını, bir `Broken` istisnasını, bir `Writer` sınıfını ve bir `Reader` sınıfını bildirir. `src/wire.cpp` kodu içerir. Başlık yorumu bunun "sunucunun ve Web SDK'nın kullandığıyla aynı" olduğunu söyler, yani üçü bayt bayt aynı kalmalıdır.

Biçimin iki katmanı vardır. Birincisi, bir paket, ne olduğunu söyleyen tek bir baytla başlar (call, input, ack, pong, move, reply, event, state, ping, sync). İkincisi, birçok paket bir "değer" (value) taşır: bir etiket (tag) baytı ve ardından veri (nil, bool, int, float, metin, liste, harita, vektör). `Writer` iki katmanı da kurar; `Reader` ikisini de ayrıştırır. İkisinin tek kullanıcısı `src/rooms.cpp`'dir (oda istemcisi, bu modülün başka bir bölümü).

## Baştan sona nasıl çalışır

Bir çağrı (call) göndermek (bkz. `rooms.cpp`, çağrı gönderen kod, 0 ve üzeri kimlikler):

```
wire::Writer w;
w.byte(wire::kCall).varint(id).text(type).value(data);
send(w.bytes());          // a binary frame
```

Bir paket almak (`rooms.cpp` içindeki paket işleyici):

```
wire::Reader r(packet);   // r keeps a reference, packet must outlive r
kind = r.byte();
if kind == kReply  -> varint id, varint status, value body
if kind == kEvent  -> text name, value data
if kind == kPing   -> f64 time, f64 rtt
if kind == kState  -> varint seq, byte full, f64 time, ...
if kind == kSync   -> f64 time, byte full, ...
a bad packet -> Reader throws wire::Broken -> caller catches it and drops the packet
```

Tel üzerindeki bir değer:

```
tag byte | payload
0 nil    | nothing
1 false  | nothing
2 true   | nothing
3 int    | zigzag varint
4 float  | 8 bytes (f64, little endian)
5 text   | varint length, then the bytes
6 list   | varint count, then count values
7 map    | varint count, then count times (text key, value)
8 vector | 3 x f32 (12 bytes, little endian)
```

Küçük bir örnek. `{"hp": 5}` JSON'u şuna dönüşür: `07 01 02 68 70 03 0A`. Yani: harita (map), 1 girdi, uzunluğu 2 olan anahtar ("hp"), int etiketi, varint 10 (zigzag yüzünden 5 çarpı 2).

`02` anahtarın uzunluğudur, `68 70` "hp"dir.

## Dosyalar

### `src/wire.hpp` — bildirimler: paket baytları, `Broken`, `Writer`, `Reader`, `is_vector`

Her şey `ansekai::wire` ad alanındadır (namespace). `nlohmann/json.hpp` dosyasını içerir (JSON kütüphanesi; bir değer bir `nlohmann::json`'dur), çünkü değerler API içinden JSON olarak geçer. Başlık yalnızca ihtiyacı olanı içerir.

#### Paket türü sabitleri `kCall` ... `kSync`

`inline constexpr unsigned char` değerleridir. Her ikili çerçevenin ilk baytı. İstemciden odaya: `kCall` 0x81, `kInput` 0x82, `kAck` 0x83, `kPong` 0x84, `kMove` 0x85. Odadan istemciye: `kReply` 0x91, `kEvent` 0x92, `kState` 0x93, `kPing` 0x94, `kSync` 0x95 (PROTOCOL.md'deki "snapshot" budur). İstemci 0x8x gönderir, oda 0x9x gönderir. Yalnızca `rooms.cpp` içinde kullanılır: odayı çağırırken `kCall` (maç akışındaki id 0'lı ilk çağrı da dahil), çerçeve başına mesajlar için `kInput`, bir state paketinden sonra `kAck`, bir ping'den sonra `kPong`, eşzamanlı nesneler (synced objects) için `kMove` ve alma işleyicisinde 0x9x olanlar. Paketi yalnızca ilk bayt belirler; uzunluk öneki yoktur (bir çerçeve bir pakettir).

#### `struct Broken : std::runtime_error`

Bozuk paket için tek istisna. Mesaj: "a packet of the room is broken". `Reader` tarafından kısa veri, çok uzun bir varint, bilinmeyen bir etiket ya da sınırı aşan derinlik durumunda fırlatılır. Derinlik sınırı aşıldığında `Writer::value` tarafından da fırlatılır. `rooms.cpp` bunu çağrı kodunda ve paket işleyicide yakalar ve çökmek yerine paketi atar. `Reader` kullanan herkes bunu yakalamalıdır.

#### `class Writer`

Bir bayt dizisi (string) kurar. Her yöntem `Writer &` döndürür, böylece çağrılar zincirlenir: `w.byte(x).varint(y)`. Durum: tek bir özel `std::string bytes_`. İş parçacığı güvenli (thread safe) değildir, paket başına bir yazıcı kullanılır.

- `byte(unsigned char)`: bir bayt ekler.
- `varint(uint64_t)`: işaretsiz bir sayıyı 7 bitlik gruplar halinde ekler (aşağıdaki dosya girdisine bakın).
- `f32(float)`, `f64(double)`: little endian kayan noktalı sayılar ekler.
- `text(const std::string &)`: bir varint uzunluk ve ardından ham baytları ekler. Geçerli UTF-8 olup olmadığını denetlemez.
- `value(const nlohmann::json &, int depth = 0)`: etiketli bir değer ekler. `Broken` fırlatabilir. Bir JSON `{"$v":[x,y,z]}` vektör olarak yazılır.
- `bytes()`: şimdiye kadar kurulan baytlar, const referans olarak (yazıcı yaşadığı sürece geçerli). Çağıran bunu gönderir.

#### `class Reader`

Bir bayt dizisini ayrıştırır. Kurucu `explicit Reader(const std::string &bytes)` bir kopya değil bir referans tutar, bu yüzden dizi okuma boyunca yaşamalı ve değişmemelidir. 0'dan başlayan özel bir `offset_` tutar.

- `byte()`, `varint()`, `f32()`, `f64()`, `text()`: bir öğeyi okur ve ofseti ilerletir. Veri bittiğinde hepsi `Broken` fırlatır.
- `value(int depth = 0)`: etiketli bir değeri okur ve `nlohmann::json` olarak döndürür.
- `done()`: ofset sona ulaştığında doğrudur. Çağıranlar daha fazla veri gelip gelmediğini bilmek için kullanır (örneğin bir paketin isteğe bağlı bölümleri).
- `need(std::size_t)` özel: o kadardan az bayt kalmışsa `Broken` fırlatır.

#### `bool is_vector(const nlohmann::json &)`

JSON, tek anahtarı `$v` olan ve değeri tam olarak 3 sayılık bir dizi olan bir nesneyse doğrudur. Bir oyunun JSON içinde bir vektörü adlandırmasının tek yolu budur. `Writer::value` tarafından kullanılır. Yapılan bir aramada `wire.cpp` dışında ona yapılan bir çağrı bulunmadı.

### `src/wire.cpp` — yazıcının ve okuyucunun kodu

`using` satırları ve sabitlerle başlar, ardından iki yardımcılı isimsiz bir ad alanı gelir, sonra işlevler başlıktaki sırayla gelir.

#### Değer etiketi sabitleri `kNil` ... `kVector`

Dosyaya yerel `constexpr unsigned char`: `kNil` 0, `kFalse` 1, `kTrue` 2, `kInt` 3, `kFloat` 4, `kText` 5, `kList` 6, `kMap` 7, `kVector` 8. Paket sabitleriyle isim çakışması riskine dikkat: onlar `ansekai::wire` içindedir, bunlar yalnızca bu dosyada global'dir.

#### `kMaxDepth` = 32

Hiçbir şey 32 düzeyden derine yuvalanmaz (nest). `value` başında `depth > kMaxDepth` olarak denetlenir, yani derinlik 32'ye izin verilir, 33 `Broken` fırlatır. Düşmanca bir paketin yığını (stack) taşırmasını engeller.

#### `kMaxExact` = 9007199254740991

2^53 - 1, bir double'ın tam olarak tutabildiği en büyük tam sayı. Luau'da sayılar için yalnızca double vardır, bu yüzden daha büyük tam sayılar float olarak gönderilir.

#### `little<Number>(Number)` (özel yardımcı)

Bir float ya da double'ın baytlarını little endian olarak bir diziye kopyalar. Big endian bir makinede (`std::endian::native == std::endian::big`) baytları tersine çevirir. `memcpy` kullanır, yani hizalama (alignment) ya da takma ad (aliasing) sorunu yoktur. `Writer::f32` ve `Writer::f64` tarafından çağrılır.

#### `from_little<Number>(const char *)` (özel yardımcı)

Tersi: `sizeof(Number)` bayt okur, big endian'da tersine çevirir, bir değere kopyalar. `Reader::f32` ve `Reader::f64` tarafından çağrılır. Çağıran önce boyutu `need` ile denetlemiş olmalıdır.

#### `Writer::byte`, `Writer::varint`

`byte` bir char ekler. `varint` döngü yapar: değer 128 ya da daha büyükken alt 7 biti üst biti açık (0x80) olarak yazar ve 7 sağa kaydırır; sonra son grubu üst bit olmadan yazar. Örnek: 300, `AC 02` olur. Sıfır `00` olur. Bir uint64 en çok 10 bayt tutar.

#### `Writer::f32`, `Writer::f64`, `Writer::text`

`f32` ve `f64`, `little` üzerinden ekler. `text`, `varint(size)` ve ardından baytları yazar. NaN bir float olduğu gibi yazılır (ping paketi bilinmeyen bir gidiş-dönüş süresi için NaN kullanır, bkz. PROTOCOL.md).

#### `Writer::value`

Denetimlerin sırası önemlidir:

1. `depth > kMaxDepth` `Broken` fırlatır.
2. null `kNil` verir. Boolean `kTrue` ya da `kFalse` verir.
3. İşaretli tam sayı (ve işaretsiz değil): -kMaxExact ile kMaxExact arasındaysa `kInt` ve bir zigzag varint yazar: `n >= 0` için `n * 2`, negatif için `(-(n+1)) * 2 + 1`. Yani -1 1 olur, 1 2 olur, -2 3 olur. Küçük negatifler küçük kalır. Aralığın dışındaysa sayının double halini `kFloat` olarak yazar (bilerek duyarlılık kaybeder).
4. İşaretsiz tam sayı: kMaxExact'e kadarsa `kInt` ve `n * 2`; değilse `kFloat`.
5. Float: `kFloat` ve bir f64.
6. String: `kText` ve metin.
7. Bir vektör (`is_vector`): `kVector` ve üç f32. Dizi ve nesne durumlarından önce yapılır, çünkü JSON'da bir vektör bir nesnedir. Sayıların float'a çevrildiğine, yani duyarlılığın 32 bite düştüğüne dikkat.
8. Dizi: `kList`, varint sayı, her öğe `depth + 1` ile.
9. Geri kalan her şey nesne sayılır: `kMap`, varint sayı, sonra her öğe için `text(key)` ve değer.

Uç durumlar: ikili (binary) ya da atılmış (discarded) bir JSON değeri harita dalına düşer (belirsiz: nlohmann `binary` türünün kendi dalı yoktur ve harita dalına düşer; ne yazdığı denetlenmedi). Anahtarlar nlohmann'ın dolaştığı sırayla çıkar; varsayılan `json` türü için bu sıralıdır.

#### `Writer::bytes`

`bytes_` döndürür.

#### `Reader::Reader`, `Reader::need`

Kurucu referansı saklar. `need(size)`, `offset_ + size > bytes_.size()` ise `Broken` fırlatır.

#### `Reader::byte`

`need(1)`, ofsetteki baytı döndürür ve ilerler.

#### `Reader::varint`

En çok 10 grup okur (kaydırma 0, 7, ... 63). Her grup alt 7 bitini kaydırılmış olarak ekler. Grubun üst biti kapalıysa döner. 10 grubun hepsinde üst bit açıksa `Broken` fırlatır. Uç durum: 10. grup 1 bitten fazla anlamlı bit tutabilir; fazla bitler sessizce kaybolur (hiçbir şey onları reddetmez).

#### `Reader::f32`, `Reader::f64`

`need(4)` ya da `need(8)`, sonra `from_little`, sonra ilerleme.

#### `Reader::text`

Varint uzunluğu okur, sonra `need(size)`, o kadar baytı `substr` ile kopyalar, ilerler. `need` kopyadan önce yapılır, bu yüzden sadece fazla büyük olan sahte bir uzunluk `Broken` fırlatır. Uç durum: `need` `offset_ + size` hesaplar ve 2^64'e yakın bir uzunluk için bu toplam küçük bir sayıya sarıp (wrap) denetimi geçebilir (belirsiz: denenmedi; `substr` sonra verinin kalanına kırpar ve `offset_` de sarar, yani böyle bir paket olması gerektiği gibi reddedilmez). `static_cast<std::size_t>(size)` dönüşümü 64 bitte sorun değildir; 32 bitlik bir platformda 4 GB üstü bir uzunluk sarardı (belirsiz: kodda ele alınmamış).

#### `Reader::value`

Önce derinlik denetimi. Sonra bir etiket baytı okur ve dallanır:

- `kNil` null, `kFalse` false, `kTrue` true verir.
- `kInt`: bir varint `raw` okur; çift ise `raw / 2`, tek ise `-(raw / 2) - 1` verir (zigzag'ın tersi), `int64_t` olarak. Taşma yoktur: `raw / 2` en çok 2^63 - 1'dir, bir `int64_t`'ye sığar, negatif dal da sığar.
- `kFloat`: double olarak bir f64.
- `kText`: bir string.
- `kVector`: üç f32, `{"$v": [x, y, z]}` olarak döner.
- `kList`: sayıyı okur, sonra o kadar değeri bir JSON dizisine okur. Sayı üzerinde sınır denetimi olmadan `count` kez döndüğüne dikkat; ama her öğe en az bir bayt ister, bu yüzden sahte dev bir sayı veri bitince `Broken` ile durur (döngü yalnızca verinin izin verdiği hızda iş yaptıktan sonra).
- `kMap`: sayı, sonra anahtar metni ve değer, `items[key] = ...` ile atanır. Tekrarlanan bir anahtar öncekinin üzerine yazar.
- Başka her etiket `Broken` fırlatır.

#### `Reader::done`

`offset_ >= bytes_.size()`.

## Ayarlar, sabitler ve sınırlar

| Ad | Değer | Anlamı |
| --- | --- | --- |
| `kCall` | 0x81 | istemci çağrısı: varint id, text type, value data |
| `kInput` | 0x82 | kimsenin beklemediği istemci mesajı (her çerçeve) |
| `kAck` | 0x83 | istemci bir state paketini seq ile onaylar |
| `kPong` | 0x84 | istemcinin ping'e yanıtı, f64 time |
| `kMove` | 0x85 | eşzamanlı bir nesnenin sahibinin hareketi, başlıktan sonra on f32 |
| `kReply` | 0x91 | oda yanıtı: varint id, varint status, value body |
| `kEvent` | 0x92 | oda olayı: text name, value data |
| `kState` | 0x93 | oda durumu değişikliği |
| `kPing` | 0x94 | oda ping'i: f64 time, f64 rtt |
| `kSync` | 0x95 | eşzamanlı nesnelerin anlık görüntüsü (snapshot) |
| `kNil`..`kVector` | 0..8 | değer etiketleri: nil, false, true, int, float, text, list, map, vector |
| `kMaxDepth` | 32 | yuvalama sınırı, iki yönde de |
| `kMaxExact` | 2^53 - 1 | int olarak gönderilen en büyük tam sayı, daha büyüğü float olarak gider |

## Yazılı protokol (PROTOCOL.md özeti, odalar bölümü)

PROTOCOL.md tüm SDK'nın istemci protokolüdür. Oda soketi ve ikili biçim üzerindeki bölümler bu bölüme aittir.

HTTP üzerinden çağrılar (oturum açmış bir oyuncu gerekir): `rooms.match` (`{template, region?}`, yanıt `{waiting, region}`), `rooms.current` (en yeni açık oda kodu), `rooms.cancel`, `rooms.create` (yalnızca oyuncuların oda açmasına izin veren bir şablon için), `rooms.list`, `rooms.regions` (`{regions:[{name, probe}], default}`), `rooms.join` (`{room}` bir `{ticket, url, room, webtransport}` verir). Sırada beklemek, her saniye `rooms.current` sormak demektir. Bölge verilmezse SDK probe'ları pingler ve en hızlısını seçer.

Soket: `GET /api/socket?ticket=<ticket>`, oda başka bir sunucudaysa `url` adresinde, değilse oyunun ana adresinde. İlk mesaj `hello`'dur. İstemci, gönderdiği çerçevelerle JSON (metin çerçeveleri) ya da ikili (ikili çerçeveler) seçer. JSON çağrısı: `{id, type, data}`, yanıt `{id, reply:{status, body}}`. Olaylar: `room.message`, `room.state`, `room.ping`, `room.closed`, `room.kicked`. İstemci türleri: `hello`, `message` (202 ile yanıtlanır), `pong`, `leave`. Oda saati ping anındaki `time + rtt / 2`'dir; SDK tahminini her ping'de beşte bir oranında kaydırır.

İkili biçim: yukarıdaki paket tablosu PROTOCOL.md'dekiyle aynıdır. Bir state paketi bir anahtarı yalnızca bir kez adlandırır: yeni adlar (sayı, sonra varint id ve text ad), atanan değerler (sayı, sonra varint id ve value), kaldırılan id'ler (sayı). Tam (full) bir state her adı unutturur. seq değeri sonuncudan yeni olmayan bir state atılır. Kodun gönderdiği bir mesaj sunucuda JSON'dan geçer, bu yüzden içindeki bir vektör `{x,y,z}` olarak ulaşır; vektörleri yalnızca state korur.

Eşzamanlı nesneler (yalnızca ikili): `sync.spawn` (prefab, en çok 1 KB veri, shape, maxSpeed, step, skin, position, rotation) `{object}` ile yanıtlar; `sync.despawn`. Oyuncu başına en çok 8, oda başına 256. Sahibi her çerçevede, hareketsizken de, bir `0x85` move gönderir. Oda, hareket eden nesnelerle snapshot'lar (`0x95`) gönderir; saniyede bir tanesi tamdır ve `total` içerir. Olaylar `sync.spawned`, `sync.despawned`, `sync.correction` (geri alınan bir hareket, epoch bir artar; eski epoch'lu hareketler atılır), `sync.authority` (dinamik bir nesneyi kimin tuttuğu; sahibi null ise sunucu demektir). İstemci, hakkında hiç bilgi verilmemiş bir nesne için `sync.list` ister, saniyede en çok bir kez.

## Dikkat edilmesi gerekenler

- `Reader` bir referans tutar. Onu asla geçici bir diziden kurmayın, veri boşa (dangling) kalır.
- Her `Reader` çağrısı `Broken` fırlatabilir. Paketlerin işlendiği yerde yakalayın, yoksa ağdan gelen bozuk bir paket istemciyi çökertir.
- Alanların sırası biçimin tamamıdır. Paketler için alan adı ya da uzunluk yoktur, bu yüzden yazıcı ve okuyucu tam olarak anlaşmalı, ayrıca sunucu ve Web SDK ile de anlaşmalıdır.
- Int ve float: `5.0` gibi bir JSON sayısı nlohmann'da float'tır ve `kFloat` olarak gönderilir; karşı taraf int değil float görür. 2^53 - 1 üstündeki tam sayılar float olur ve duyarlılık kaybeder.
- Bir vektör tam olarak `{"$v":[n,n,n]}` olmalı ve nesnede başka bir şey bulunmamalıdır, yoksa harita olarak gönderilir. Parçaları float'a daraltılır.
- Derinlik sınırı iki yönde de sayılır. Derin bir değeri yazmak da `Broken` ile başarısız olur.
- Varint'ler işaretsizdir. İşaretli bir sayı zigzag adımına ihtiyaç duyar (`kInt` bunu yapar; id'ler ve seq için doğrudan `varint()` çağrıları yapmaz ve negatif olmamalıdır).
- Little endian floatları `little` ve `from_little` halleder; başka yerlerde floatları doğrudan çerçevelere `memcpy` etmeyin.

## Nasıl değiştirilir

- Yeni bir paket türü eklemek: `wire.hpp` içine bir `k...` sabiti ekleyin (boş bir bayt seçin, istemciden odaya 0x8x, odadan istemciye 0x9x), gönderildiği yerde `Writer` ile kurun ve `rooms.cpp` paket işleyicisinde `Reader` ile ayrıştırın. Sunucuyu ve Web SDK'yı aynı şekilde değiştirin ve PROTOCOL.md'ye satırı ekleyin.
- Yeni bir değer türü eklemek: `wire.cpp` içine bir etiket sabiti ekleyin (sıradaki sayı, 9), `Writer::value` içinde dizi ve harita yedeklerinden önce yer alan bir dal ekleyin ve `Reader::value` içine bir `case` ekleyin. PROTOCOL.md'deki etiket listesini ve diğer gerçeklemeleri güncelleyin.
- Derinlik sınırını değiştirmek: `wire.cpp` içindeki `kMaxDepth` değerini değiştirin, sunucuda ve Web SDK'da da değiştirin, yoksa bir taraf diğerinin gönderdiğini reddeder.
- Yeni bir ilkel tür eklemek (örneğin 16 bitlik bir int): `wire.hpp` içinde hem `Writer` hem `Reader` için bildirin, `wire.cpp` içinde çok baytlı her sayı için `little` ve `from_little` kullanarak gerçekleyin.
