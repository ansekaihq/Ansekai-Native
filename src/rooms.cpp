#include "rooms.hpp"

#include "client.hpp"
#include "fields.hpp"
#include "wire.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>

/**
 * Usings
 */
using ansekai::Room;
using ansekai::RoomEvent;
using json = nlohmann::json;

/**
 * Constants
 */
constexpr double kClockSmoothing = 0.2; // How much one ping of the room moves the clock
constexpr double kMaxTime = 1e12;       // Seconds, no clock of a room is this far
constexpr int kHelloMs = 4000;          // How long a link or WebTransport has for the answer to the hello, the WebSocket stands in after that

namespace
{
    // A time of a room that can be counted with, not NaN, endless or so big that a frame is lost in it
    bool sane(double time)
    {
        return std::abs(time) <= kMaxTime;
    }

    // The time of a packet, one without a time that can be counted with is broken
    double moment(ansekai::wire::Reader &reader)
    {
        double time = reader.f64();

        if (!sane(time))
        {
            throw ansekai::wire::Broken();
        }

        return time;
    }

    // An object of a room in a field, its number is a whole one of 32 bits
    bool whole(const json &data, const char *name)
    {
        int64_t value = ansekai::whole_of(data, name, -1);

        return value >= 0 && value <= UINT32_MAX;
    }

    // Put the numbers of a list in out when it has this many, what isn't a number leaves out as it is
    void numbers(const json &list, std::size_t count, double *out)
    {
        if (list.is_array() && list.size() == count && std::ranges::all_of(list, [](const json &value) { return value.is_number(); }))
        {
            for (std::size_t index = 0; index < count; index++)
            {
                out[index] = list[index].get<double>();
            }
        }
    }
} // namespace

double ansekai::local_seconds()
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
        // Whether the room heard it or not, this player isn't in it without the connection
        error = greeting.error == "connection_lost" ? "network_error" : greeting.error;
        return false;
    }

    json body = read_json(greeting.body);

    {
        std::lock_guard lock(mutex_);

        joined_ = true;
    }

    emit(RoomEvent::Joined, write_json({{"info", info}, {"players", body.is_object() ? body.value("players", json::array()) : json::array()}}));
    return true;
}

/**
 * A call the room answers
 */
ansekai::Result Room::say(const std::string &type, const json &data)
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

    // Nothing was heard on it before the hello: a network that blocks it costs the player this long and not the time of a whole call
    int wait = type == "hello" && !socket ? kHelloMs : 0;

    // A link answers a call itself: the reply packet in the binary format, the answer of HTTP in JSON
    if (link)
    {
        std::optional<std::string> answer;

        if (binary_)
        {
            wire::Writer writer;

            writer.byte(wire::kCall).varint(0).text(type).value(data);
            answer = link->request(writer.bytes(), error, wait);
        }
        else
        {
            answer = link->request(json{{"method", type}, {"params", data.is_null() ? json::object() : json{{"data", data}}}}.dump(), error, wait);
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
            reply = read_json(*answer);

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

        uint64_t end = 0;
        bool sent = transport ? transport->send(writer.bytes(), &end) : socket->send(writer.bytes(), true, &end);
        std::unique_lock lock(mutex_);
        bool heard = sent && answered_.wait_for(lock, std::chrono::milliseconds(wait > 0 ? std::min(wait, client_.timeout_ms()) : client_.timeout_ms()), [this, id] { return replies_[id].has_value() || ended_; });
        auto packet = std::move(replies_[id]);

        replies_.erase(id);
        lock.unlock();

        if (!packet)
        {
            if (sent && !heard)
            {
                result.error = "timeout";
                return result;
            }

            bool left = end != 0 && !(transport ? transport->withdraw(end) : socket->withdraw(end));

            result.error = left ? "connection_lost" : "network_error";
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

    const json &body = field_of(reply, "body");

    result.status = static_cast<int>(whole_of(reply, "status"));
    result.body = write_json(body);

    if (result.status >= 400)
    {
        result.error = text_of(body, "error");
        result.error = result.error.empty() ? "room_error" : result.error;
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

    return binary_ ? socket->offer(packet, true) : socket->offer(json{{"id", 0}, {"type", type}, {"data", data}}.dump(), false);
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

    return write_json(state_);
}

ansekai::Result Room::spawn(const json &options)
{
    // Moves and snapshots are packets of the binary format, the room refuses a player of JSON
    if (!binary_)
    {
        Result refused;

        refused.status = 400;
        refused.error = "sync_needs_binary";
        return refused;
    }

    Result result = say("sync.spawn", options);
    json body = read_json(result.body);

    if (result.error.empty() && whole(body, "object"))
    {
        std::lock_guard lock(mutex_);

        own_.try_emplace(static_cast<uint32_t>(whole_of(body, "object")));
    }

    return result;
}

ansekai::Result Room::despawn(uint32_t object)
{
    Result result = say("sync.despawn", {{"object", object}});

    if (result.error.empty())
    {
        std::lock_guard lock(mutex_);

        own_.erase(object);
    }

    return result;
}

bool Room::adopt(const json &data)
{
    auto object = static_cast<uint32_t>(whole_of(data, "object"));
    json player = read_json(client_.player());
    bool mine = player.is_object() && text_of(data, "owner") == text_of(player, "id");
    std::lock_guard lock(mutex_);

    // Ours is in own_ already, an object of another player gets a second of snapshots, the first one where it is now
    if (mine || own_.contains(object) || others_.contains(object))
    {
        return false;
    }

    Timeline &timeline = others_.try_emplace(object, 10, 1.0).first->second;
    double values[10] = {0, 0, 0, 0, 0, 0, 1, 0, 0, 0};

    numbers(field_of(data, "position"), 3, values);
    numbers(field_of(data, "rotation"), 4, values + 3);
    timeline.push(offset_ ? local_seconds() + *offset_ : local_seconds(), values);

    return true;
}

ansekai::Result Room::list()
{
    Result result = say("sync.list", nullptr);
    json body = read_json(result.body);

    if (result.error.empty() && field_of(body, "objects").is_array())
    {
        for (const json &object : body["objects"])
        {
            if (whole(object, "object") && adopt(object))
            {
                emit(RoomEvent::SyncSpawned, write_json(object));
            }
        }
    }

    return result;
}

bool Room::move(uint32_t object, const float *position, const float *rotation, const float *velocity)
{
    double time = server_time();
    wire::Writer writer;

    {
        std::lock_guard lock(mutex_);
        auto found = own_.find(object);

        if (found == own_.end() || ended_)
        {
            return false;
        }

        // The epoch says which corrections the client took: a move made before the last one is dropped by the room
        writer.byte(wire::kMove).varint(object).varint(found->second.epoch).varint(++found->second.seq).f64(time);
    }

    for (const float *values : {position, rotation, velocity})
    {
        for (int index = 0; index < (values == rotation ? 4 : 3); index++)
        {
            writer.f32(values[index]);
        }
    }

    return post("sync.move", nullptr, writer.bytes());
}

bool Room::sample(uint32_t object, double time, float *position, float *rotation, float *velocity)
{
    double values[10];

    {
        std::lock_guard lock(mutex_);
        auto found = others_.find(object);

        if (found == others_.end() || !found->second.sample(time, 0, values))
        {
            return false;
        }
    }

    // The rotation is blended by its numbers, made a whole quaternion again
    double length = std::sqrt(values[3] * values[3] + values[4] * values[4] + values[5] * values[5] + values[6] * values[6]);

    for (int index = 0; index < 3; index++)
    {
        position[index] = static_cast<float>(values[index]);
        velocity[index] = static_cast<float>(values[7 + index]);
    }

    for (int index = 0; index < 4; index++)
    {
        rotation[index] = static_cast<float>(length > 0 ? values[3 + index] / length : (index == 3 ? 1 : 0));
    }

    return true;
}

void Room::emit(RoomEvent event, const std::string &data, const std::string &error)
{
    client_.later([&client = client_, listener = listener_, handle = handle_, event, data, error] {
        // One that came before the game let the room go and still waited is none of its business anymore
        if (listener && client.room(handle))
        {
            listener(handle, event, data, error);
        }
    });
}

// The JSON format: events are texts with an event name
void Room::text(const std::string &text)
{
    json message = read_json(text);
    std::string name = text_of(message, "event");

    if (name.empty())
    {
        return;
    }

    if (name == "room.ping" && field_of(message, "time").is_number())
    {
        clock(number_of(message, "time"), field_of(message, "rtt").is_number() ? std::optional<double>(number_of(message, "rtt")) : std::nullopt);
    }
    else if (name == "room.state")
    {
        change(message.value("set", json::object()), message.value("removed", json::array()), flag_of(message, "full"), number_of(message, "time"));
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
        else if (kind == wire::kSync)
        {
            double time = moment(reader);
            bool full = reader.byte() == 1;
            uint64_t total = full ? reader.varint() : 0;
            bool missing = false;
            std::vector<uint32_t> gone;

            {
                std::lock_guard lock(mutex_);

                // The parts of a full snapshot have the same time, every object there is comes in one of them
                if (full && time != full_time_)
                {
                    full_time_ = time;
                    full_seen_.clear();
                }

                for (uint64_t count = reader.varint(); count > 0; count--)
                {
                    auto object = static_cast<uint32_t>(reader.varint());
                    double values[10];

                    for (double &value : values)
                    {
                        value = reader.f32();
                    }

                    if (full)
                    {
                        full_seen_.insert(object);
                    }

                    // An object the room never told of: its spawn got lost on the way, the client asks for every object
                    auto found = others_.find(object);

                    if (found == others_.end())
                    {
                        missing = missing || !own_.contains(object);
                        continue;
                    }

                // q and -q are the same turn, the blend takes the one on the side of the last snapshot so it turns the short way
                double last[10];

                if (found->second.sample(time + 1.0e6, 0, last) && last[3] * values[3] + last[4] * values[4] + last[5] * values[5] + last[6] * values[6] < 0)
                {
                    for (int index = 3; index < 7; index++)
                    {
                        values[index] = -values[index];
                    }
                }

                    found->second.push(time, values);
                }

                // Every part came: an object the client has and the room hasn't is gone, its despawn got lost
                if (full && full_seen_.size() >= total)
                {
                    for (auto entry = others_.begin(); entry != others_.end();)
                    {
                        if (full_seen_.contains(entry->first))
                        {
                            ++entry;
                            continue;
                        }

                        gone.push_back(entry->first);
                        entry = others_.erase(entry);
                    }

                    full_time_ = 0;
                    full_seen_.clear();
                }

                double now = local_seconds();

                missing = missing && now - listed_at_ >= 1;
                listed_at_ = missing ? now : listed_at_;
            }

            for (uint32_t object : gone)
            {
                emit(RoomEvent::SyncDespawned, write_json({{"object", object}}));
            }

            if (missing)
            {
                client_.sync_list(handle_);
            }
        }
        else if (kind == wire::kState)
        {
            json set = json::object();
            json removed = json::array();
            uint64_t seq = reader.varint();
            bool full = reader.byte() == 1;
            double time = moment(reader);

            {
                std::lock_guard lock(mutex_);

                // A state that comes after a newer one is old news
                if (seq <= state_seq_)
                {
                    return;
                }

                state_seq_ = seq;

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
    // The clock is kept as it is when a ping has no time in it, every place in the room is drawn by it
    if (!sane(time) || (rtt && !sane(*rtt)))
    {
        return;
    }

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

    emit(RoomEvent::State, write_json({{"set", set}, {"removed", removed}, {"full", full}, {"time", time}}));
}

void Room::event(const std::string &name, const json &data)
{
    if (name == "sync.spawned" && whole(data, "object"))
    {
        if (adopt(data))
        {
            emit(RoomEvent::SyncSpawned, write_json(data));
        }
    }
    else if (name == "sync.despawned" && whole(data, "object"))
    {
        {
            std::lock_guard lock(mutex_);

            if (others_.erase(static_cast<uint32_t>(whole_of(data, "object"))) == 0)
            {
                return;
            }
        }

        emit(RoomEvent::SyncDespawned, write_json(data));
    }
    else if (name == "sync.correction" && whole(data, "object") && whole(data, "epoch"))
    {
        {
            std::lock_guard lock(mutex_);
            auto found = own_.find(static_cast<uint32_t>(whole_of(data, "object")));

            if (found == own_.end())
            {
                return;
            }

            // From here the moves start from where the room put the object, the ones on their way are dropped by it
            found->second.epoch = static_cast<uint32_t>(whole_of(data, "epoch"));
        }

        emit(RoomEvent::SyncCorrected, write_json(data));
    }
    else if (name == "sync.authority" && whole(data, "object") && whole(data, "epoch"))
    {
        // An object of the world this player touched is ours to move until the room says otherwise, its moves start at the epoch of the event;
        // one that went to the server or another player is drawn from the snapshots again
        auto object = static_cast<uint32_t>(whole_of(data, "object"));
        std::string owner = text_of(data, "owner");
        bool mine = !owner.empty() && owner == text_of(read_json(client_.player()), "id");

        {
            std::lock_guard lock(mutex_);

            if (mine)
            {
                others_.erase(object);
                own_[object] = {static_cast<uint32_t>(whole_of(data, "epoch")), 0};
            }
            else
            {
                own_.erase(object);
            }
        }

        if (!mine)
        {
            json drawn = data;

            drawn["owner"] = "";
            adopt(drawn);
        }

        emit(RoomEvent::SyncAuthority, write_json(data));
    }
    else if (name == "room.message")
    {
        emit(RoomEvent::Message, write_json(data));
    }
    else if (name == "room.kicked")
    {
        end();
        emit(RoomEvent::Kicked, "null");
    }
    else if (name == "room.closed")
    {
        json closed = {{"reason", text_of(data, "reason")}, {"result", field_of(data, "result")}};

        end();
        emit(RoomEvent::Closed, write_json(closed));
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
