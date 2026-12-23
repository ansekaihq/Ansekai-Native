#include "websocket.hpp"

#include "fields.hpp"

#include <algorithm>
#include <chrono>
#include <memory>

// The files of a WebSocket: each one takes a socket of its own at /api/socket/file

/**
 * Usings
 */
using ansekai::ws::Socket;
using json = nlohmann::json;

/**
 * Constants
 */
constexpr std::size_t kFilePiece = 16 * 1024; // The server takes messages up to this size
constexpr int kFileWaitMs = 200;               // How long one read of a file waits for the server
constexpr int kText = 0x1;
constexpr int kBinary = 0x2;

bool Socket::carries_files() const
{
    return true;
}

std::optional<json> Socket::file(const FileMove &move, std::string &error)
{
    return send_file(tls_, timeout_ms_, url_, move, error);
}

std::optional<json> Socket::send_file(const tls::Config &tls, int timeout_ms, const http::Url &url, const FileMove &move, std::string &error)
{
    auto own = std::make_unique<Socket>(tls, timeout_ms);

    if (!own->open(url, "/api/socket/file", error))
    {
        return std::nullopt;
    }

    auto reply = own->move_file(move, error);

    own->close();
    return reply;
}

// On the thread of the caller, no reader runs: the head, the bytes in messages the server takes, then the answer and the bytes of a download
std::optional<json> Socket::move_file(const FileMove &move, std::string &error)
{
    std::optional<json> reply;
    uint64_t length = 0;
    uint64_t got = 0;
    bool broke = false;

    texts_ = [&](const std::string &text)
    {
        json head = read_json(text);

        reply = head.is_object() ? head : json::object();
        length = head.is_object() && head.contains("length") && head["length"].is_number_unsigned() ? head["length"].get<uint64_t>() : 0;
    };
    bytes_ = [&](const std::string &bytes)
    {
        got += bytes.size();

        if (!move.sink || !move.sink(bytes.data(), bytes.size()))
        {
            error = "write_failed";
            broke = true;
        }
        else if (move.progress && !move.progress(got, length))
        {
            error = "aborted";
            broke = true;
        }
    };

    if (!write(kText, move.head))
    {
        error = "network_error";
        return std::nullopt;
    }

    if (move.body)
    {
        char chunk[kFilePiece];
        uint64_t sent = 0;

        // A refusal can come before the last byte, like for a file too big, the rest stays home then
        while (sent < move.body->size && !reply)
        {
            long read = move.body->read(chunk, static_cast<std::size_t>(std::min<uint64_t>(sizeof(chunk), move.body->size - sent)));

            if (read <= 0)
            {
                error = "read_failed";
                return std::nullopt;
            }

            if (!write(kBinary, std::string(chunk, static_cast<std::size_t>(read))))
            {
                error = "network_error";
                return std::nullopt;
            }

            sent += static_cast<uint64_t>(read);

            if (move.progress && !move.progress(sent, move.body->size))
            {
                error = "aborted";
                return std::nullopt;
            }

            if (!pump(0))
            {
                break;
            }
        }
    }

    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms_);

    while (!broke && (!reply || got < length))
    {
        auto before = got;
        bool open = pump(kFileWaitMs);

        if (reply && got >= length)
        {
            break;
        }

        // The wait is for silence, a long download goes on as long as bytes come
        if (got != before)
        {
            deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms_);
        }

        if (!open || std::chrono::steady_clock::now() > deadline)
        {
            error = open ? "timeout" : "network_error";
            return std::nullopt;
        }
    }

    if (broke)
    {
        return std::nullopt;
    }

    return reply;
}

// Read what came and take its frames, false when the server closed
bool Socket::pump(int wait_ms)
{
    int ready = socket_.readable(wait_ms);

    if (ready < 0)
    {
        return false;
    }

    bool open = true;

    if (ready > 0 || session_)
    {
        std::lock_guard lock(io_);

        while (true)
        {
            unsigned char chunk[16 * 1024];
            int read = session_ ? session_->receive(chunk, sizeof(chunk)) : socket_.receive(chunk, sizeof(chunk), 0);

            if (read > 0)
            {
                buffer_.append(reinterpret_cast<const char *>(chunk), static_cast<std::size_t>(read));
                continue;
            }

            open = read == net::kTimeout;
            break;
        }
    }

    // A close after the answer is the end of a file, its frames are taken first
    return frames() && open;
}

