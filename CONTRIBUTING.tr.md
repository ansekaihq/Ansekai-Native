# Ansekai-Native deposuna katkı

İngilizce: [CONTRIBUTING.md](CONTRIBUTING.md). Yardımın için teşekkürler.

Bu depo herkese açık native istemci SDK'sı (`Ansekai-Native`): düz C API'li C++20 çekirdek, içinde Mbed TLS, picotls, ngtcp2 ve nghttp3. Godot, Unity ve diğerleri bunun üzerine kurulur. Tel biçimi `PROTOCOL.md` içinde.

İlk pull request'inde Ansekai'nin CLA'sını imzala, bkz. [CLA.md](https://github.com/ansekaihq/Ansekai/blob/main/CLA.md).

## Kurulum

CMake 3.24 veya üstü, Ninja ve C++20 derleyici. Kitaplıklar (Mbed TLS, mlkem-native, ngtcp2, nghttp3, picotls, nlohmann/json) kendiliğinden gelir. Uçtan uca testler ana Ansekai deposundan çalışır, bu yüzden bir sunucu klonu işe yarar.

## Derleme

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
```
`-DANSEKAI_SHARED=OFF` builds a static library, `-DANSEKAI_EXAMPLES=OFF` leaves the examples out. Other platforms are in the README.

## Test

```sh
cmake --build build
build/ansekai_timeline        # the test programs of tests/, CI runs them after the build
build/ansekai_storage
for name in wire http roads client calls; do build/ansekai_test_$name; done
```
The programs in `examples/` (`ansekai_smoke`, `ansekai_links`, `ansekai_rooms`, ...) are run against a real server by the end to end tests of the main Ansekai repo: `python3 backend/tests/e2e backend/build/ansekai` there picks up `build/ansekai_smoke` when it is built. CI (`.github/workflows/build.yml`) builds on Linux, Windows, macOS, Android and iOS.

## Kod stili

C API'nin arkasında düz C++20: kitaplıktan yalnızca `ansekai_*` fonksiyonları çıkar. Ansekai'nin diğer kısımlarıyla aynı adlandırma: `PascalCase` tipler, `snake_case` fonksiyon ve değişkenler, sonda `_` olan üyeler, `PascalCase` enum class değerleri. Başlıklar yalnızca gerekeni include eder. Yorumlar nedenini söyleyen düz İngilizce cümlelerdir. C API'den asla bir C++ tipi veya istisna sızdırma.

## Yeni özellik nasıl eklenir

Kod `src/` içine, herkese açık bildirimler `include/ansekai/` içine gider. Yeni bir çağrı için C fonksiyonu, tel biçimi değişirse `PROTOCOL.md` notu ve bir test gerekir: `tests/` içinde bir program veya backend e2e testlerinin çalıştırdığı bir örnek. Godot, Unity ve Web SDK'ları native API'yi izler, değişirse orada issue aç.

## Commit mesajları

`tür: yapılan iş`, geçmiş zaman, küçük harf (`feat`, `fix`, `build`, `docs`, `test`...). Sürüm yükseltme `build: raised the version to 1.4.0 for ...` biçimindedir ve yalnızca bakımcı yapar. Örnek: `fix: synced objects wait on no event that udp may lose`. Mesajı İngilizce yaz. Değişikliğini küçük adımlarla commit et, her commit'te tek fikir olsun.

## Pull request kontrol listesi

- [ ] Derleniyor ve yukarıdaki testler geçiyor (yeni davranış veya düzeltme için test ekle).
- [ ] Yukarıdaki stil kurallarına uyuldu, başlıklar ve dosyalar yalnızca gerekeni include ediyor.
- [ ] Changelog'da `Unreleased` altına bir satır eklendi.
- [ ] Değiştirdiğin modülün rehber sayfası güncellendi (aşağıya bak).
- [ ] Hiçbir sürüm numarası değişmedi, etiket atılmadı.
- [ ] Güvenlik etkisi düşünüldü, bkz. [THREAT_MODEL.md](https://github.com/ansekaihq/Ansekai/blob/main/THREAT_MODEL.md) (Ansekai deposunda; bu depo `SDKs/` içindeyken `../../THREAT_MODEL.md`).
- [ ] Commit mesajları yukarıdaki stile uyuyor.

## Changelog

Her değişiklik `CHANGELOG.md` en üstündeki `## Unreleased` altına bir satır ekler (başlık yoksa en yeni sürümün üstüne oluştur). Kullanıcı için yaz: ne değişti ve ne yapması gerekir, örneğin `- Sync: a ball glued to the feet on the floor goes back to the server.` Satır alanla başlar (`Security:`, `Sync:`, `Docs:`...). Satırlar İngilizce yazılır.

**Kendi başına sürüm yükseltme veya etiket atma.** Sürümleri bakımcı yükseltir ve Unreleased satırlarını yeni bir sürüm bölümünde birleştirir. `package.json`, `CMakeLists.txt` ve benzeri dosyalardaki sürüm numaralarına dokunma.

## Rehber ve nasıl güncellenir

Bu deponun okuma rehberi `guide/` altındadır: bir giriş sayfası ([guide/README.tr.md](guide/README.tr.md)), `guide/en/<modül>/` altında modül başına bir klasör ve `guide/tr/<modül>/` altında Türkçe ikizi, ayrıca her modülün kaynağının yanında `ARCHITECTURE.md` / `ARCHITECTURE.tr.md`. Bir modülü değiştirirsen rehber sayfasını ve mimari dosyasını aynı pull request içinde güncelle, elinden geliyorsa iki dilde (yalnızca birini yazarsan pull request'te belirt). Sade stili koru: nedir, kim kullanır, nereye bakılır, nerede ısırır. Her göreli bağlantının hâlâ bir dosyayı gösterdiğini kontrol et.

## Güvenlik

Tehdit modeli [THREAT_MODEL.md](https://github.com/ansekaihq/Ansekai/blob/main/THREAT_MODEL.md) (Ansekai deposunda; bu depo `SDKs/` içindeyken `../../THREAT_MODEL.md`) içindedir. Güvenlik sorununu herkese açık issue'da değil, Ansekai deposundaki `SECURITY.md` içindeki e-postaya özel olarak bildir.
