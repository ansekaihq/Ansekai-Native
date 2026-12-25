#include "link.hpp"

#include "fields.hpp"
#include "siv.hpp"

#include <mbedtls/cipher.h>

/**
 * Usings
 */
using ansekai::link::Link;
using ansekai::link::Sealer;
using json = nlohmann::json;
using Clock = std::chrono::steady_clock;

/**
 * Constants
 */
constexpr unsigned char kVersion = 1;
constexpr std::size_t kIdSize = 16;
constexpr std::size_t kHeaderSize = 1 + kIdSize + 8;
constexpr std::size_t kTagSize = 16;
constexpr std::size_t kMessageHead = 1 + 4;
constexpr unsigned char kResponse = 2;
constexpr unsigned char kPush = 3;
constexpr unsigned char kProbe = 4;     // The server asks a new address of the session to prove it is this client
constexpr unsigned char kProbeBack = 5; // Its body goes back from the same address
constexpr unsigned char kFromServer = 1;
constexpr std::size_t kMaxDatagram = 1400;    // One packet that crosses any network without being cut
constexpr std::size_t kMaxFrame = 16 * 1024;  // The server takes no bigger frame over TCP
constexpr std::size_t kMaxIncoming = 1 << 20; // What the server sends is never this big
constexpr uint64_t kWindow = 64;              // How far behind the newest packet one that comes late still counts
constexpr int kResendMs = 250;
constexpr int kListenMs = 200;
constexpr int kOpenMs = 3000; // A network that takes no connection in this time blocks it, a WebSocket stands in
constexpr std::chrono::minutes kStale(4); // The server forgets a quiet session after five minutes

namespace
{
    struct Cipher
    {
        const char *name;
        std::size_t key_size;
    };

    // Every cipher of the server: Mbed TLS has the first four, AES-GCM-SIV has its own code
    constexpr Cipher kCiphers[] = {
        {"chacha20_poly1305", 32},
        {"aes_256_gcm", 32},
        {"aes_128_gcm", 16},
        {"aria_256_gcm", 32},
        {"aes_256_gcm_siv", 32},
        {"aes_128_gcm_siv", 16},
    };

    const Cipher *cipher_named(const std::string &name)
    {
        for (const auto &cipher : kCiphers)
        {
            if (name == cipher.name)
            {
                return &cipher;
            }
        }

        return nullptr;
    }

    std::optional<std::string> from_hex(const std::string &text)
    {
        if (text.size() % 2 != 0)
        {
            return std::nullopt;
        }

        std::string bytes;

        for (std::size_t index = 0; index < text.size(); index += 2)
        {
            auto digit = [](char letter) {
                return letter >= '0' && letter <= '9' ? letter - '0' : letter >= 'a' && letter <= 'f' ? letter - 'a' + 10 : letter >= 'A' && letter <= 'F' ? letter - 'A' + 10 : -1;
            };
            int high = digit(text[index]);
            int low = digit(text[index + 1]);

            if (high < 0 || low < 0)
            {
                return std::nullopt;
            }

            bytes += static_cast<char>(high * 16 + low);
        }

        return bytes;
    }

    void put_u32(std::string &out, uint32_t value)
    {
        for (int shift = 24; shift >= 0; shift -= 8)
        {
            out += static_cast<char>((value >> shift) & 0xFF);
        }
    }

    uint32_t get_u32(const std::string &bytes, std::size_t at)
    {
        uint32_t value = 0;

        for (std::size_t index = 0; index < 4; index++)
        {
            value = (value << 8) | static_cast<unsigned char>(bytes[at + index]);
        }

        return value;
    }

    auto bytes_of(const std::string &text)
    {
        return reinterpret_cast<const unsigned char *>(text.data());
    }
} // namespace

bool ansekai::link::supported(const std::string &cipher)
{
    return cipher_named(cipher) != nullptr;
}

std::optional<ansekai::link::Session> ansekai::link::session_of(const json &answer, std::string &error)
{
    if (!answer.is_object())
    {
        error = "server_error";
        return std::nullopt;
    }

    const Cipher *cipher = cipher_named(text_of(answer, "encryption"));
    auto id = from_hex(text_of(answer, "sessionId"));
    auto key = from_hex(text_of(answer, "key"));

    if (!cipher)
    {
        error = "unsupported_encryption";
        return std::nullopt;
    }

    if (!id || id->size() != kIdSize || !key || key->size() < cipher->key_size)
    {
        error = "server_error";
        return std::nullopt;
    }

    return Session{*id, key->substr(0, cipher->key_size), cipher->name, port_of(answer, "tcpPort"), port_of(answer, "udpPort")};
}

/**
 * Remember a packet of the server
 */
bool ansekai::link::Window::take(uint64_t counter)
{
    if (counter > newest_)
    {
        uint64_t distance = counter - newest_;

        seen_ = (distance >= kWindow ? 0 : seen_ << distance) | 1;
        newest_ = counter;
        return true;
    }

    uint64_t distance = newest_ - counter;

    if (counter == 0 || distance >= kWindow || (seen_ >> distance & 1) != 0)
    {
        return false;
    }

    seen_ |= uint64_t{1} << distance;
    return true;
}

/**
 * Constructor
 */
Sealer::Sealer(const std::string &cipher, const std::string &key)
    : mode_(cipher == "chacha20_poly1305" ? Mode::Chacha : cipher.ends_with("_siv") ? Mode::Siv : Mode::Gcm), key_(mode_ == Mode::Siv ? key : "")
{
    mbedtls_chachapoly_init(&chachapoly_);
    mbedtls_gcm_init(&gcm_);

    if (mode_ == Mode::Chacha)
    {
        mbedtls_chachapoly_setkey(&chachapoly_, bytes_of(key));
    }
    else if (mode_ == Mode::Gcm)
    {
        mbedtls_gcm_setkey(&gcm_, cipher == "aria_256_gcm" ? MBEDTLS_CIPHER_ID_ARIA : MBEDTLS_CIPHER_ID_AES, bytes_of(key), static_cast<unsigned int>(key.size() * 8));
    }
}

/**
 * Destructor
 */
Sealer::~Sealer()
{
    mbedtls_chachapoly_free(&chachapoly_);
    mbedtls_gcm_free(&gcm_);
    mbedtls_platform_zeroize(key_.data(), key_.size());
}

bool Sealer::seal(const std::string &nonce, const std::string &header, const std::string &text, std::string &out)
{
    if (mode_ == Mode::Siv)
    {
        return siv::seal(key_, nonce, header, text, out);
    }

    std::lock_guard lock(mutex_);
    std::string sealed(text.size(), '\0');
    unsigned char tag[kTagSize];
    auto into = reinterpret_cast<unsigned char *>(sealed.data());
    int result = mode_ == Mode::Chacha ? mbedtls_chachapoly_encrypt_and_tag(&chachapoly_, text.size(), bytes_of(nonce), bytes_of(header), header.size(), bytes_of(text), into, tag)
                         : mbedtls_gcm_crypt_and_tag(&gcm_, MBEDTLS_GCM_ENCRYPT, text.size(), bytes_of(nonce), nonce.size(), bytes_of(header), header.size(), bytes_of(text), into, kTagSize, tag);

    if (result != 0)
    {
        return false;
    }

    out = sealed + std::string(reinterpret_cast<const char *>(tag), kTagSize);
    return true;
}

bool Sealer::open(const std::string &nonce, const std::string &header, const std::string &sealed, const std::string &tag, std::string &out)
{
    if (mode_ == Mode::Siv)
    {
        return siv::open(key_, nonce, header, sealed, tag, out);
    }

    std::lock_guard lock(mutex_);

    out.assign(sealed.size(), '\0');

    auto into = reinterpret_cast<unsigned char *>(out.data());
    int result = mode_ == Mode::Chacha ? mbedtls_chachapoly_auth_decrypt(&chachapoly_, sealed.size(), bytes_of(nonce), bytes_of(header), header.size(), bytes_of(tag), bytes_of(sealed), into)
                         : mbedtls_gcm_auth_decrypt(&gcm_, sealed.size(), bytes_of(nonce), nonce.size(), bytes_of(header), header.size(), bytes_of(tag), kTagSize, bytes_of(sealed), into);

    return result == 0;
}

/**
 * Constructor
 */
Link::Link(bool udp, Session session, int timeout_ms, const net::Stop *stop)
    : udp_(udp), session_(std::move(session)), timeout_ms_(timeout_ms), stop_(stop), sending_(session_.cipher, session_.key), receiving_(session_.cipher, session_.key)
{
    tcp_.stop_with(stop_);
}

/**
 * Destructor
 */
Link::~Link()
{
    close();
}

bool Link::open(const std::string &host, std::string &error)
{
    int wait = std::min(timeout_ms_, kOpenMs);
    bool opened = udp_ ? datagram_.connect(host, session_.udp_port, wait, error, stop_) : tcp_.connect(host, session_.tcp_port, wait, error);

    alive_ = opened;
    return opened;
}

void Link::listen(Push push, Lost lost)
{
    push_ = std::move(push);
    lost_ = std::move(lost);
    reader_ = std::thread([this] { read(); });
}

std::string Link::protocol() const
{
    return udp_ ? "udp" : "tcp";
}

bool Link::alive() const
{
    return alive_;
}

bool Link::fits(std::size_t size) const
{
    return kHeaderSize + kMessageHead + size + kTagSize <= (udp_ ? kMaxDatagram : kMaxFrame);
}

bool Link::stale() const
{
    return Road::stale() || used_.since() > kStale;
}

// A list is no call, the server says so and that is an answer
// Over UDP the question is as big as a packet gets: a network that only lets small ones through would take a small one and lose the calls
bool Link::answers(int wait_ms)
{
    std::string question = "[]";
    std::string error;

    if (udp_)
    {
        question = R"([")" + std::string(kMaxDatagram - kHeaderSize - kMessageHead - kTagSize - 4, '.') + R"("])";
    }

    return request(question, error, wait_ms).has_value();
}

// A call is the same JSON as on a WebSocket, its answer is what HTTP would say
std::optional<json> Link::call(const std::string &method, const json &params, const std::string &token, std::string &error, int wait_ms)
{
    json message = {{"method", method}, {"params", params.is_object() ? params : json::object()}};

    if (!token.empty())
    {
        message["token"] = token;
    }

    auto body = request(message.dump(), error, wait_ms);

    if (!body)
    {
        return std::nullopt;
    }

    json answer = read_json(*body);

    if (!answer.is_object())
    {
        error = "server_error";
        return std::nullopt;
    }

    return answer;
}

// Every packet counts up, a counter the server saw before is refused, so a packet sent again is sealed again
std::string Link::seal(uint32_t id, const std::string &body, unsigned char kind)
{
    std::string header;
    uint64_t counter = ++counter_;

    header += static_cast<char>(kVersion);
    header += session_.id;

    for (int shift = 56; shift >= 0; shift -= 8)
    {
        header += static_cast<char>((counter >> shift) & 0xFF);
    }

    std::string nonce = std::string(4, '\0') + header.substr(1 + kIdSize);
    std::string message;
    std::string sealed;

    message += static_cast<char>(kind);
    put_u32(message, id);
    message += body;

    if (!sending_.seal(nonce, header, message, sealed))
    {
        return "";
    }

    return header + sealed;
}

bool Link::write(const std::string &packet, uint64_t *end, bool offered)
{
    std::lock_guard lock(write_mutex_);

    if (packet.empty() || !alive_)
    {
        return false;
    }

    used_.heard();

    if (udp_)
    {
        return datagram_.send(bytes_of(packet), packet.size()) >= 0;
    }

    // TCP carries a length before every packet
    std::string frame;

    put_u32(frame, static_cast<uint32_t>(packet.size()));
    frame += packet;

    if (offered)
    {
        outbox_.offer(std::move(frame));
    }
    else if (auto added = outbox_.add(frame); added && end)
    {
        *end = *added;
    }

    return outbox_.flush(tcp_);
}

std::optional<std::string> Link::request(const std::string &body, std::string &error, int wait_ms)
{
    if (!fits(body.size()))
    {
        error = "too_large";
        return std::nullopt;
    }

    uint32_t id;

    {
        std::lock_guard lock(waiting_mutex_);

        id = next_id_++;
        replies_[id] = std::nullopt;
    }

    auto wait = std::chrono::milliseconds(wait_ms > 0 ? std::min(wait_ms, timeout_ms_) : timeout_ms_);
    auto deadline = Clock::now() + wait;
    uint64_t end = 0;
    bool sent = write(seal(id, body), &end);
    std::unique_lock lock(waiting_mutex_);

    while (sent && alive_ && !replies_[id] && Clock::now() < deadline)
    {
        auto next = udp_ ? std::min(deadline, Clock::now() + std::chrono::milliseconds(kResendMs)) : deadline;

        answered_.wait_until(lock, next, [this, id] { return replies_[id].has_value() || !alive_; });

        // UDP may have lost the call or its answer, the server answers the same id once more without running it again
        if (udp_ && !replies_[id] && alive_ && Clock::now() < deadline)
        {
            lock.unlock();
            write(seal(id, body));
            lock.lock();
        }
    }

    auto reply = std::move(replies_[id]);

    replies_.erase(id);
    lock.unlock();

    if (!reply && sent && alive_)
    {
        // A road that heard nothing at all meanwhile is gone: a NAT that forgot it, a server that forgot the session
        error = "timeout";
        silent_ = silent_ || quiet() >= wait;
    }
    else if (!reply)
    {
        // Every packet of UDP left when it was sent, what TCP still had to send never reached the server whole
        bool left = sent;

        if (!udp_)
        {
            std::lock_guard writing(write_mutex_);

            left = end != 0 && outbox_.left(end);

            // It is told that it never left, so it never does
            if (end != 0 && !left)
            {
                outbox_.drop();
            }
        }

        error = left ? "connection_lost" : "network_error";
    }

    return reply;
}

bool Link::post(const std::string &body)
{
    if (!fits(body.size()))
    {
        return false;
    }

    uint32_t id;

    {
        std::lock_guard lock(waiting_mutex_);

        id = next_id_++;
    }

    return write(seal(id, body), nullptr, true);
}

void Link::shutdown()
{
    stopping_ = true;
    alive_ = false;

    std::lock_guard lock(waiting_mutex_);

    answered_.notify_all();
}

void Link::close()
{
    shutdown();

    if (reader_.joinable())
    {
        if (reader_.get_id() == std::this_thread::get_id())
        {
            reader_.detach();
        }
        else
        {
            reader_.join();
        }
    }

    std::lock_guard lock(write_mutex_);

    outbox_.finish(tcp_);
    tcp_.close();
    datagram_.close();
}

// The thread of the link: TCP comes as frames with a length, UDP as packets
void Link::read()
{
    // A packet whose text isn't what it should be is dropped, the ones after it still count
    auto hear = [this](const std::string &packet) {
        try
        {
            take(packet);
        }
        catch (const std::exception &)
        {
        }
    };
    bool broke = false;
    std::string buffer;
    std::string chunk(udp_ ? 65536 : 16384, '\0');
    auto into = reinterpret_cast<unsigned char *>(chunk.data());

    // Nothing else says that a road of UDP is gone, one that kept silent under a call ends here
    while (!stopping_ && !broke && !(udp_ && silent_))
    {
        if (udp_)
        {
            int read = datagram_.receive(into, chunk.size(), kListenMs);

            if (read > 0)
            {
                hear(chunk.substr(0, static_cast<std::size_t>(read)));
            }
            else if (read == net::kFailed || read == net::kClosed)
            {
                break;
            }

            continue;
        }

        bool waiting;

        {
            std::lock_guard lock(write_mutex_);

            waiting = outbox_.waiting();
        }

        int ready = tcp_.ready(kListenMs, waiting);

        if (ready < 0)
        {
            break;
        }

        {
            std::lock_guard lock(write_mutex_);

            // A network that takes nothing for as long as a call may wait is gone, what came before is still read
            broke = !outbox_.flush(tcp_) || outbox_.stuck(timeout_ms_) || outbox_.dropped();
        }

        if (ready == 0)
        {
            continue;
        }

        int read = tcp_.receive(into, chunk.size(), 0);

        if (read <= 0)
        {
            if (read == net::kTimeout)
            {
                continue;
            }

            break;
        }

        buffer.append(chunk, 0, static_cast<std::size_t>(read));

        while (buffer.size() >= 4)
        {
            uint32_t size = get_u32(buffer, 0);

            if (size > kMaxIncoming)
            {
                broke = true;
                break;
            }

            if (buffer.size() < 4 + size)
            {
                break;
            }

            hear(buffer.substr(4, size));
            buffer.erase(0, 4 + size);
        }
    }

    // What still waits stays here: a call that hears it never left goes another way, the old one must not follow it
    if (!stopping_)
    {
        std::lock_guard lock(write_mutex_);

        outbox_.drop();
    }

    bool was = alive_.exchange(false);

    {
        std::lock_guard lock(waiting_mutex_);

        answered_.notify_all();
    }

    // Only a link that broke by itself is lost, one the client closed isn't
    if (was && !stopping_ && lost_)
    {
        lost_();
    }
}

// A packet that fails its tag is dropped without a word, anyone can send a UDP packet
void Link::take(const std::string &packet)
{
    if (packet.size() < kHeaderSize + kMessageHead + kTagSize || static_cast<unsigned char>(packet[0]) != kVersion)
    {
        return;
    }

    std::string header = packet.substr(0, kHeaderSize);
    std::string nonce = std::string(1, static_cast<char>(kFromServer)) + std::string(3, '\0') + header.substr(1 + kIdSize);
    std::string message;

    if (!receiving_.open(nonce, header, packet.substr(kHeaderSize, packet.size() - kHeaderSize - kTagSize), packet.substr(packet.size() - kTagSize), message))
    {
        return;
    }

    // Only a packet of the server gets this far, one that came before says nothing new
    uint64_t counter = static_cast<uint64_t>(get_u32(header, 1 + kIdSize)) << 32 | get_u32(header, 1 + kIdSize + 4);

    if (!window_.take(counter))
    {
        return;
    }

    heard_.heard();
    used_.heard();

    unsigned char kind = static_cast<unsigned char>(message[0]);
    uint32_t id = get_u32(message, 1);
    std::string body = message.substr(kMessageHead);

    if (kind == kPush)
    {
        if (push_)
        {
            push_(body);
        }

        return;
    }

    // The network of the device changed, a Wi-Fi to a mobile network: until the server hears its probe back it sends little to the new address
    if (kind == kProbe)
    {
        write(seal(0, body, kProbeBack), nullptr, true);
        return;
    }

    if (kind != kResponse)
    {
        return;
    }

    std::lock_guard lock(waiting_mutex_);
    auto waiting = replies_.find(id);

    if (waiting != replies_.end())
    {
        waiting->second = std::move(body);
        answered_.notify_all();
    }
}
