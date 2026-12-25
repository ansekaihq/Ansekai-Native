#include "websocket.hpp"

#include "fields.hpp"

#include <mbedtls/base64.h>
#include <mbedtls/sha1.h>

#include <chrono>

/**
 * Usings
 */
using ansekai::ws::Socket;
using json = nlohmann::json;

/**
 * Constants
 */
constexpr int kText = 0x1;
constexpr int kBinary = 0x2;
constexpr int kClose = 0x8;
constexpr int kPing = 0x9;
constexpr int kPong = 0xA;
constexpr int kContinue = 0x0;
constexpr std::size_t kMaxMessage = 16 * 1024 * 1024;
constexpr int kListenMs = 200; // How often the reader looks whether it should stop
constexpr const char *kGuid = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";

namespace
{
    std::string base64(const unsigned char *data, std::size_t size)
    {
        std::string text(((size + 2) / 3) * 4 + 1, '\0');
        std::size_t written = 0;

        mbedtls_base64_encode(reinterpret_cast<unsigned char *>(text.data()), text.size(), &written, data, size);
        text.resize(written);
        return text;
    }

    // What the server must answer for a key, the proof that it speaks WebSocket
    std::string accept_for(const std::string &key)
    {
        std::string joined = key + kGuid;
        unsigned char digest[20];

        mbedtls_sha1(reinterpret_cast<const unsigned char *>(joined.data()), joined.size(), digest);
        return base64(digest, sizeof(digest));
    }
} // namespace

/**
 * Constructor
 */
Socket::Socket(const tls::Config &tls, int timeout_ms, const net::Stop *stop) : tls_(tls), timeout_ms_(timeout_ms), stop_(stop)
{
    socket_.stop_with(stop_);
}

/**
 * Destructor
 */
Socket::~Socket()
{
    close();
}

/**
 * Upgrade a connection to the server
 */
bool Socket::open(const http::Url &url, const std::string &target, std::string &error)
{
    url_ = url;

    if (!socket_.connect(url.host, url.port, timeout_ms_, error))
    {
        return false;
    }

    if (url.secure)
    {
        session_ = std::make_unique<tls::Session>(tls_, socket_);

        if (!session_->handshake(url.host, url.port, error))
        {
            return false;
        }
    }

    unsigned char nonce[16];

    for (auto &byte : nonce)
    {
        byte = static_cast<unsigned char>(masks_());
    }

    std::string key = base64(nonce, sizeof(nonce));
    std::string host = url.host.find(':') != std::string::npos ? "[" + url.host + "]" : url.host;

    if (url.port != (url.secure ? 443 : 80))
    {
        host += ":" + std::to_string(url.port);
    }

    std::string ask = "GET " + url.base + target + " HTTP/1.1\r\nHost: " + host + "\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: " + key +
                      "\r\nSec-WebSocket-Version: 13\r\n\r\n";
    auto bytes = reinterpret_cast<const unsigned char *>(ask.data());

    if ((session_ ? session_->send(bytes, ask.size()) : socket_.send(bytes, ask.size(), timeout_ms_)) < 0)
    {
        error = "network_error";
        return false;
    }

    // The answer to the upgrade, frames may follow it in the same read
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms_);
    std::size_t end;

    while ((end = buffer_.find("\r\n\r\n")) == std::string::npos)
    {
        unsigned char chunk[4096];
        int read = session_ ? session_->receive(chunk, sizeof(chunk)) : socket_.receive(chunk, sizeof(chunk), timeout_ms_);

        if (read <= 0 || buffer_.size() > 64 * 1024 || std::chrono::steady_clock::now() > deadline)
        {
            error = read == net::kTimeout ? "timeout" : "network_error";
            return false;
        }

        buffer_.append(reinterpret_cast<const char *>(chunk), static_cast<std::size_t>(read));
    }

    std::string head = buffer_.substr(0, end);

    buffer_.erase(0, end + 4);

    // A refusal is an ordinary answer with an error in its body, like invalid_key
    if (head.rfind("HTTP/1.1 101", 0) != 0)
    {
        auto body = buffer_.find('{');

        error = body == std::string::npos ? "" : text_of(read_json(buffer_.substr(body)), "error");
        error = error.empty() ? "network_error" : error;
        return false;
    }

    std::string lowered = head;

    for (auto &letter : lowered)
    {
        letter = static_cast<char>(std::tolower(static_cast<unsigned char>(letter)));
    }

    auto proof = lowered.find("sec-websocket-accept:");

    if (proof == std::string::npos || head.find(accept_for(key), proof) == std::string::npos)
    {
        error = "network_error";
        return false;
    }

    if (session_)
    {
        session_->stop_waiting();
        outbox_.seal_with([this](const std::string &message, std::string &out) { return session_->seal(message, out); });
    }

    heard_.heard();
    alive_ = true;
    return true;
}

/**
 * Start hearing the server
 */
void Socket::listen(Push push, Lost lost, Bytes bytes)
{
    push_ = std::move(push);
    lost_ = std::move(lost);
    bytes_ = std::move(bytes);
    reader_ = std::thread([this] { read(); });
}

/**
 * Send a call and wait for its reply
 */
std::optional<json> Socket::call(const std::string &method, const json &params, const std::string &token, std::string &error, int wait_ms)
{
    json message = {{"method", method}, {"params", params.is_object() ? params : json::object()}};

    if (!token.empty())
    {
        message["token"] = token;
    }

    return request(std::move(message), error, wait_ms);
}

/**
 * Send a message and wait for the reply that names it
 */
std::optional<json> Socket::request(json message, std::string &error, int wait_ms)
{
    uint64_t id;

    {
        std::lock_guard lock(waiting_mutex_);

        id = next_id_++;
        replies_[id] = std::nullopt;
    }

    message["id"] = id;

    uint64_t end = 0;

    if (!alive_ || !write(kText, message.dump(), &end))
    {
        error = end != 0 && !withdraw(end) ? "connection_lost" : "network_error";

        std::lock_guard lock(waiting_mutex_);

        replies_.erase(id);
        return std::nullopt;
    }

    auto wait = std::chrono::milliseconds(wait_ms > 0 ? std::min(wait_ms, timeout_ms_) : timeout_ms_);
    std::unique_lock lock(waiting_mutex_);
    bool heard = answered_.wait_for(lock, wait, [this, id] { return replies_[id].has_value() || !alive_; });
    auto reply = std::move(replies_[id]);

    replies_.erase(id);
    lock.unlock();

    if (!reply && heard)
    {
        error = withdraw(end) ? "network_error" : "connection_lost";
    }
    else if (!reply)
    {
        error = "timeout";
        silent_ = silent_ || quiet() >= wait;
    }

    return reply;
}

bool Socket::withdraw(uint64_t end)
{
    std::lock_guard lock(io_);

    if (outbox_.left(end))
    {
        return false;
    }

    outbox_.drop();
    return true;
}

// A ping of WebSocket, the server answers it by itself
bool Socket::answers(int wait_ms)
{
    uint64_t before;

    {
        std::lock_guard lock(waiting_mutex_);

        before = pongs_;
    }

    if (!alive_ || !write(kPing, ""))
    {
        return false;
    }

    std::unique_lock lock(waiting_mutex_);

    return answered_.wait_for(lock, std::chrono::milliseconds(wait_ms), [this, before] { return pongs_ != before || !alive_; }) && alive_;
}

std::string Socket::protocol() const
{
    return "websocket";
}

bool Socket::alive() const
{
    return alive_;
}

bool Socket::send(const std::string &payload, bool binary, uint64_t *end)
{
    return alive_ && write(binary ? kBinary : kText, payload, end);
}

bool Socket::offer(const std::string &payload, bool binary)
{
    return alive_ && write(binary ? kBinary : kText, payload, nullptr, true);
}

/**
 * Say goodbye to the server
 */
void Socket::close()
{
    stopping_ = true;

    if (alive_.exchange(false))
    {
        // A close frame with the code for a normal end
        write(kClose, std::string("\x03\xE8", 2));
    }

    fail_waiting();

    if (reader_.joinable())
    {
        // The reader may be the one that let the socket go, it can't wait for itself
        if (reader_.get_id() == std::this_thread::get_id())
        {
            reader_.detach();
        }
        else
        {
            reader_.join();
        }
    }

    std::lock_guard lock(io_);

    outbox_.finish(socket_);

    // The end of TLS follows what left already, a network that takes nothing doesn't get it and a connection that ended in the middle of a message neither
    if (session_ && !outbox_.waiting() && !outbox_.dropped())
    {
        std::string last = session_->goodbye();

        socket_.send_some(reinterpret_cast<const unsigned char *>(last.data()), last.size());
    }

    session_.reset();
    socket_.close();
}

void Socket::shutdown()
{
    stopping_ = true;

    if (alive_.exchange(false))
    {
        write(kClose, std::string("\x03\xE8", 2));
    }

    fail_waiting();
}

// A frame of the client is always masked, the server refuses one that isn't. It never waits: what the network doesn't take now the reader sends on
bool Socket::write(int opcode, const std::string &payload, uint64_t *end, bool offered)
{
    std::string frame;
    std::size_t size = payload.size();

    frame += static_cast<char>(0x80 | opcode);

    if (size < 126)
    {
        frame += static_cast<char>(0x80 | size);
    }
    else if (size <= 0xFFFF)
    {
        frame += static_cast<char>(0x80 | 126);
        frame += static_cast<char>((size >> 8) & 0xFF);
        frame += static_cast<char>(size & 0xFF);
    }
    else
    {
        frame += static_cast<char>(0x80 | 127);

        for (int shift = 56; shift >= 0; shift -= 8)
        {
            frame += static_cast<char>((static_cast<uint64_t>(size) >> shift) & 0xFF);
        }
    }

    char mask[4];

    {
        std::lock_guard lock(io_);

        for (auto &byte : mask)
        {
            byte = static_cast<char>(masks_());
        }
    }

    frame.append(mask, 4);

    for (std::size_t index = 0; index < size; index++)
    {
        frame += static_cast<char>(payload[index] ^ mask[index % 4]);
    }

    std::lock_guard lock(io_);

    if (offered)
    {
        outbox_.offer(std::move(frame));
    }
    else if (auto added = outbox_.add(frame); !added)
    {
        return false;
    }
    else if (end)
    {
        *end = *added;
    }

    return outbox_.flush(socket_);
}

// The thread of the socket: it waits without the lock, so calls go out while nothing comes in
void Socket::read()
{
    bool broke = false;
    bool first = true;

    while (!stopping_ && !broke)
    {
        bool waiting;

        {
            std::lock_guard lock(io_);

            waiting = outbox_.waiting();
        }

        // What came together with the answer to the upgrade is read already, the socket doesn't show it anymore
        int ready = std::exchange(first, false) ? 1 : socket_.ready(kListenMs, waiting);

        if (ready < 0)
        {
            broke = true;
            break;
        }

        {
            std::lock_guard lock(io_);

            // A network that takes nothing for as long as a call may wait is gone, what came before is still read
            bool cut = !outbox_.flush(socket_) || outbox_.stuck(timeout_ms_) || outbox_.dropped();

            if (ready == 0 && !cut)
            {
                continue;
            }

            // Read everything there is, TLS may hold more than the socket shows
            while (true)
            {
                unsigned char chunk[16 * 1024];
                int read = session_ ? session_->receive(chunk, sizeof(chunk)) : socket_.receive(chunk, sizeof(chunk), 0);

                if (read > 0)
                {
                    heard_.heard();
                    buffer_.append(reinterpret_cast<const char *>(chunk), static_cast<std::size_t>(read));
                    continue;
                }

                broke = cut || read != net::kTimeout;
                break;
            }
        }

        if (!hear())
        {
            broke = true;
        }
    }

    if (stopping_)
    {
        return;
    }

    // What still waits stays here: a call that hears it never left goes another way, the old one must not follow it
    {
        std::lock_guard lock(io_);

        outbox_.drop();
    }

    alive_ = false;
    fail_waiting();

    if (lost_)
    {
        lost_();
    }
}

// A message that isn't what it should be is dropped, the ones after it still count, false like frames
bool Socket::hear()
{
    while (true)
    {
        std::size_t before = buffer_.size();

        try
        {
            return frames();
        }
        catch (const std::exception &)
        {
            message_.clear();
        }

        // Its frame is out of the buffer already, one that couldn't even be taken out would come back forever
        if (buffer_.size() == before)
        {
            return false;
        }
    }
}

// Take the whole frames out of the buffer, false when the server closed or broke the rules
bool Socket::frames()
{
    while (buffer_.size() >= 2)
    {
        auto byte = [this](std::size_t index) { return static_cast<unsigned char>(buffer_[index]); };
        bool last = byte(0) & 0x80;
        int opcode = byte(0) & 0x0F;
        bool masked = byte(1) & 0x80;
        uint64_t size = byte(1) & 0x7F;
        std::size_t head = 2;

        if (size == 126)
        {
            if (buffer_.size() < 4)
            {
                return true;
            }

            size = (static_cast<uint64_t>(byte(2)) << 8) | byte(3);
            head = 4;
        }
        else if (size == 127)
        {
            if (buffer_.size() < 10)
            {
                return true;
            }

            size = 0;

            for (std::size_t index = 2; index < 10; index++)
            {
                size = (size << 8) | byte(index);
            }

            head = 10;
        }

        // The server never masks, and nothing is this big
        if (masked || size > kMaxMessage)
        {
            return false;
        }

        if (buffer_.size() < head + size)
        {
            return true;
        }

        std::string payload = buffer_.substr(head, static_cast<std::size_t>(size));

        buffer_.erase(0, head + static_cast<std::size_t>(size));

        if (opcode == kClose)
        {
            return false;
        }

        if (opcode == kPing)
        {
            write(kPong, payload, nullptr, true);
            continue;
        }

        if (opcode == kPong)
        {
            std::lock_guard lock(waiting_mutex_);

            pongs_++;
            answered_.notify_all();
            continue;
        }

        if (opcode != kText && opcode != kBinary && opcode != kContinue)
        {
            return false;
        }

        if (opcode != kContinue)
        {
            binary_ = opcode == kBinary;
        }

        message_ += payload;

        if (message_.size() > kMaxMessage)
        {
            return false;
        }

        if (last && binary_)
        {
            if (bytes_)
            {
                bytes_(std::exchange(message_, {}));
            }

            message_.clear();
        }
        else if (last && texts_)
        {
            texts_(std::exchange(message_, {}));
        }
        else if (last)
        {
            take(std::exchange(message_, {}));
        }
    }

    return true;
}

// A reply goes to the call that waits for it, anything with an event is a change
void Socket::take(const std::string &text)
{
    json message = read_json(text);

    if (!message.is_object())
    {
        return;
    }

    if (message.contains("event"))
    {
        if (push_)
        {
            push_(text);
        }

        return;
    }

    if (!message.contains("id") || !message["id"].is_number_unsigned())
    {
        return;
    }

    std::lock_guard lock(waiting_mutex_);
    auto waiting = replies_.find(message["id"].get<uint64_t>());

    if (waiting != replies_.end())
    {
        waiting->second = message.value("reply", json::object());
        answered_.notify_all();
    }
}

void Socket::fail_waiting()
{
    std::lock_guard lock(waiting_mutex_);

    answered_.notify_all();
}
