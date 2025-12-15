#include "rooms.hpp"

#include "client.hpp"
#include "wire.hpp"

#include <chrono>
#include <cmath>

/**
 * Usings
 */
using anteiku::Room;
using anteiku::RoomEvent;
using json = nlohmann::json;

/**
 * Constants
 */
constexpr double kClockSmoothing = 0.2; // How much one ping of the room moves the clock

double anteiku::local_seconds()
{
    using namespace std::chrono;

    static const double anchor = duration<double>(system_clock::now().time_since_epoch()).count();
    static const auto started = steady_clock::now();

    return anchor + duration<double>(steady_clock::now() - started).count();
}

/**
 * Constructor
 */
Room::Room(Client &client, uint64_t handle, bool binary, RoomListener listener) : client_(client), handle_(handle), binary_(binary), listener_(std::move(listener))
{
}

/**
 * Destructor
 */
Room::~Room()
{
    end();

    // Never the thread of the socket: the client lets a room go from its own threads
    if (socket_)
    {
        socket_->close();
    }

    if (link_)
    {
        link_->close();
    }

    if (transport_)
    {
        transport_->close();
    }
}

/**
 * Reach the room through its socket and say hello
 */
bool Room::attach(std::shared_ptr<ws::Socket> socket, const json &info, std::string &error)
{
    socket_ = std::move(socket);
    socket_->listen([this](const std::string &message) { text(message); }, [this] { lost(); }, [this](const std::string &packet) { bytes(packet); });

    return hello(info, error);
}

// A link pushes both formats in one kind of packet, the binary one starts with a byte from 0x80
bool Room::attach(std::shared_ptr<link::Link> link, const json &info, std::string &error)
{
    link_ = std::move(link);
    link_->listen(
        [this](const std::string &body) {
            if (!body.empty() && static_cast<unsigned char>(body[0]) >= 0x80)
            {
                bytes(body);
            }
            else
            {
                text(body);
            }
        },
        [this] { lost(); });

    return hello(info, error);
}

bool Room::attach(std::shared_ptr<wt::Transport> transport, const json &info, std::string &error)
{
    transport_ = std::move(transport);
    transport_->listen([this](const std::string &message) { text(message); }, [this] { lost(); }, [this](const std::string &packet) { bytes(packet); });

    return hello(info, error);
}

std::string Room::protocol()
{
    std::lock_guard lock(mutex_);

    return link_ ? link_->protocol() : transport_ ? transport_->protocol() : "websocket";
}

// The first message, from then on the room can reach this player
bool Room::hello(const json &info, std::string &error)
{
    Result greeting = say("hello", nullptr);

    if (!greeting.error.empty())
    {
        error = greeting.error;
        return false;
    }

    json body = json::parse(greeting.body, nullptr, false);

    {
        std::lock_guard lock(mutex_);

        joined_ = true;
    }

    emit(RoomEvent::Joined, json{{"info", info}, {"players", body.is_object() ? body.value("players", json::array()) : json::array()}}.dump());
    return true;
}

/**
 * A call the room answers
 */
anteiku::Result Room::say(const std::string &type, const json &data)
{
    Result result;
    std::shared_ptr<ws::Socket> socket;
    std::shared_ptr<link::Link> link;
    std::shared_ptr<wt::Transport> transport;

    {
        std::lock_guard lock(mutex_);

        socket = ended_ ? nullptr : socket_;
        link = ended_ ? nullptr : link_;
        transport = ended_ ? nullptr : transport_;
    }

    if ((!socket || !socket->alive()) && (!link || !link->alive()) && (!transport || !transport->alive()))
    {
        result.error = "room_not_found";
        return result;
    }

    json reply;
    std::string error;

    // A link answers a call itself: the reply packet in the binary format, the answer of HTTP in JSON
    if (link)
    {
        std::optional<std::string> answer;

        if (binary_)
        {
            wire::Writer writer;

            writer.byte(wire::kCall).varint(0).text(type).value(data);
            answer = link->request(writer.bytes(), error);
        }
        else
        {
            answer = link->request(json{{"method", type}, {"params", data.is_null() ? json::object() : json{{"data", data}}}}.dump(), error);
        }

        if (!answer)
        {
            result.error = error;
            return result;
        }

        if (binary_)
        {
            try
            {
                wire::Reader reader(*answer);

                if (reader.byte() != wire::kReply)
                {
                    throw wire::Broken();
                }

                reader.varint();
                reply = {{"status", reader.varint()}, {"body", reader.value()}};
            }
            catch (const wire::Broken &)
            {
                result.error = "network_error";
                return result;
            }
        }
        else
        {
            reply = json::parse(*answer, nullptr, false);

            if (!reply.is_object())
            {
                result.error = "network_error";
                return result;
            }
        }
    }
    else if (binary_)
    {
        uint64_t id;
        std::string error;

        {
            std::lock_guard lock(mutex_);

            id = next_id_++;
            replies_[id] = std::nullopt;
        }

        wire::Writer writer;

        writer.byte(wire::kCall).varint(id).text(type).value(data);

        bool sent = transport ? transport->send(writer.bytes()) : socket->send(writer.bytes(), true);
        std::unique_lock lock(mutex_);
        bool heard = sent && answered_.wait_for(lock, std::chrono::milliseconds(client_.timeout_ms()), [this, id] { return replies_[id].has_value() || ended_; });
        auto packet = std::move(replies_[id]);

        replies_.erase(id);

        if (!packet)
        {
            result.error = heard || !sent ? "network_error" : "timeout";
            return result;
        }

        try
        {
            wire::Reader reader(*packet);

            reader.byte();
            reader.varint();
            reply = {{"status", reader.varint()}, {"body", reader.value()}};
        }
        catch (const wire::Broken &)
        {
            result.error = "network_error";
            return result;
        }
    }
    else
    {
        json message = {{"type", type}};

        if (!data.is_null())
        {
            message["data"] = data;
        }

        auto answer = socket->request(std::move(message), error);

        if (!answer)
        {
            result.error = error;
            return result;
        }

        reply = std::move(*answer);
    }

    json body = reply.value("body", json());

    result.status = reply.value("status", 0);
    result.body = body.dump();

    if (result.status >= 400)
    {
        result.error = body.is_object() && body.contains("error") && body["error"].is_string() ? body["error"].get<std::string>() : "room_error";
    }

    return result;
}

/**
 * A message without waiting
 */
bool Room::input(const json &data)
{
    wire::Writer writer;

    writer.byte(wire::kInput).value(data);

    // The JSON format has no input packet, a message whose reply nobody waits for does the same
    return post("message", data, writer.bytes());
}

bool Room::post(const std::string &type, const json &data, const std::string &packet)
{
    std::shared_ptr<ws::Socket> socket;
    std::shared_ptr<link::Link> link;
    std::shared_ptr<wt::Transport> transport;

    {
        std::lock_guard lock(mutex_);

        socket = ended_ ? nullptr : socket_;
        link = ended_ ? nullptr : link_;
        transport = ended_ ? nullptr : transport_;
    }

    // What doesn't wait for an answer may get lost on WebTransport, the next one says the same or more
    if (transport)
    {
        return transport->send_datagram(packet);
    }

    if (link)
    {
        return binary_ ? link->post(packet) : link->post(json{{"method", type}, {"params", data.is_null() ? json::object() : json{{"data", data}}}}.dump());
    }

    if (!socket)
    {
        return false;
    }

    return binary_ ? socket->send(packet, true) : socket->send(json{{"id", 0}, {"type", type}, {"data", data}}.dump(), false);
}

void Room::leave()
{
    say("leave", nullptr);
    end();
}

double Room::server_time()
{
    std::lock_guard lock(mutex_);

    return local_seconds() + offset_.value_or(0.0);
}

double Room::ping()
{
    std::lock_guard lock(mutex_);

    return rtt_.value_or(-1.0);
}

std::string Room::state_json()
{
    std::lock_guard lock(mutex_);

    return state_.dump();
}

void Room::emit(RoomEvent event, const std::string &data, const std::string &error)
{
    client_.later([listener = listener_, handle = handle_, event, data, error] {
        if (listener)
        {
            listener(handle, event, data, error);
        }
    });
}

// The JSON format: events are texts with an event name
void Room::text(const std::string &text)
{
    json message = json::parse(text, nullptr, false);

    if (!message.is_object() || !message.contains("event") || !message["event"].is_string())
    {
        return;
    }

    std::string name = message["event"].get<std::string>();

    if (name == "room.ping" && message.contains("time") && message["time"].is_number())
    {
        clock(message["time"].get<double>(), message.contains("rtt") && message["rtt"].is_number() ? std::optional<double>(message["rtt"].get<double>()) : std::nullopt);
    }
    else if (name == "room.state")
    {
        change(message.value("set", json::object()), message.value("removed", json::array()), message.value("full", false), message.value("time", 0.0));
    }
    else
    {
        event(name, message.value("data", message));
    }
}

// The binary format: the first byte says what a packet is
void Room::bytes(const std::string &packet)
{
    try
    {
        wire::Reader reader(packet);
        unsigned char kind = reader.byte();

        if (kind == wire::kReply)
        {
            uint64_t id = reader.varint();
            std::lock_guard lock(mutex_);
            auto waiting = replies_.find(id);

            if (waiting != replies_.end())
            {
                waiting->second = packet;
                answered_.notify_all();
            }
        }
        else if (kind == wire::kEvent)
        {
            std::string name = reader.text();

            event(name, reader.value());
        }
        else if (kind == wire::kPing)
        {
            double time = reader.f64();
            double rtt = reader.f64();

            clock(time, std::isnan(rtt) ? std::nullopt : std::optional<double>(rtt));
        }
        else if (kind == wire::kState)
        {
            json set = json::object();
            json removed = json::array();
            bool full;
            double time;

            {
                std::lock_guard lock(mutex_);
                uint64_t seq = reader.varint();

                // A state that comes after a newer one is old news
                if (seq <= state_seq_)
                {
                    return;
                }

                state_seq_ = seq;
                full = reader.byte() == 1;
                time = reader.f64();

                if (full)
                {
                    names_.clear();
                }

                for (uint64_t count = reader.varint(); count > 0; count--)
                {
                    uint64_t id = reader.varint();

                    names_[id] = reader.text();
                }

                for (uint64_t count = reader.varint(); count > 0; count--)
                {
                    auto name = names_.find(reader.varint());
                    json value = reader.value();

                    if (name != names_.end())
                    {
                        set[name->second] = std::move(value);
                    }
                }

                for (uint64_t count = reader.varint(); count > 0; count--)
                {
                    auto name = names_.find(reader.varint());

                    if (name != names_.end())
                    {
                        removed.push_back(name->second);
                        names_.erase(name);
                    }
                }
            }

            change(set, removed, full, time);

            // A state in a datagram may get lost, the room sends what changed since the newest one this player has
            std::shared_ptr<wt::Transport> transport;
            uint64_t seq;

            {
                std::lock_guard lock(mutex_);

                transport = ended_ ? nullptr : transport_;
                seq = state_seq_;
            }

            if (transport)
            {
                wire::Writer ack;

                ack.byte(wire::kAck).varint(seq);
                transport->send_datagram(ack.bytes());
            }
        }
    }
    catch (const wire::Broken &)
    {
        // A broken packet is dropped, the next state is whole again
    }
}

void Room::lost()
{
    bool was;

    {
        std::lock_guard lock(mutex_);

        was = !ended_ && joined_;
        ended_ = true;
        answered_.notify_all();
    }

    if (was)
    {
        emit(RoomEvent::Lost, "null");
    }
}

// A ping carries the clock of the room, it was sent half a ping ago, the answer goes at once so the room measures the next one
void Room::clock(double time, std::optional<double> rtt)
{
    {
        std::lock_guard lock(mutex_);
        double sample = time + rtt.value_or(0.0) / 2 - local_seconds();

        rtt_ = rtt;
        offset_ = offset_ ? *offset_ + (sample - *offset_) * kClockSmoothing : sample;
    }

    wire::Writer writer;

    writer.byte(wire::kPong).f64(time);
    post("pong", {{"time", time}}, writer.bytes());
}

void Room::change(const json &set, const json &removed, bool full, double time)
{
    {
        std::lock_guard lock(mutex_);

        if (full)
        {
            state_ = json::object();
        }

        for (const auto &key : removed)
        {
            if (key.is_string())
            {
                state_.erase(key.get<std::string>());
            }
        }

        for (const auto &[key, value] : set.items())
        {
            state_[key] = value;
        }
    }

    emit(RoomEvent::State, json{{"set", set}, {"removed", removed}, {"full", full}, {"time", time}}.dump());
}

void Room::event(const std::string &name, const json &data)
{
    if (name == "room.message")
    {
        emit(RoomEvent::Message, data.dump());
    }
    else if (name == "room.kicked")
    {
        end();
        emit(RoomEvent::Kicked, "null");
    }
    else if (name == "room.closed")
    {
        json closed = {{"reason", data.is_object() ? data.value("reason", "") : ""}, {"result", data.is_object() ? data.value("result", json()) : json()}};

        end();
        emit(RoomEvent::Closed, closed.dump());
    }
}

// The socket stops here but lives until the room goes, this may run on the thread of the socket itself
void Room::end()
{
    std::shared_ptr<ws::Socket> socket;
    std::shared_ptr<link::Link> link;
    std::shared_ptr<wt::Transport> transport;

    {
        std::lock_guard lock(mutex_);

        ended_ = true;
        socket = socket_;
        link = link_;
        transport = transport_;
        answered_.notify_all();
    }

    if (socket)
    {
        socket->shutdown();
    }

    if (link)
    {
        link->shutdown();
    }

    if (transport)
    {
        transport->shutdown();
    }
}
