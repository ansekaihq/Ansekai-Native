#pragma once

#include "link.hpp"
#include "websocket.hpp"
#include "timeline.hpp"
#include "webtransport.hpp"

#include <nlohmann/json.hpp>

#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>

namespace ansekai
{
    class Client;
    struct Result;

    // What happened to a room, in the order the game hears it
    enum class RoomEvent
    {
        Joined = 1,  // {"info", "players"}
        Message = 2, // What the code of the room sent
        State = 3,   // {"set", "removed", "full", "time"}, the whole state is there already
        Closed = 4,  // {"reason", "result"}
        Kicked = 5,
        Lost = 6,   // The connection dropped without the room ending
        Failed = 7, // Joining didn't work, the error says why
        SyncSpawned = 8,   // {"object", "owner", "prefab", "data", "position", "rotation"}: an object of another player
        SyncDespawned = 9, // {"object"}
        SyncCorrected = 10, // {"object", "position", "rotation", "velocity"}: the room took a move of one of ours back
        SyncAuthority = 11  // {"object", "owner", "epoch", "position", "rotation", "velocity"}: who holds an object of the world now, null for the server
    };

    using RoomListener = std::function<void(uint64_t room, RoomEvent event, const std::string &data, const std::string &error)>;

    // One room this player is in, its socket stays open until the room or the player leaves
    class Room
    {
    public:
        Room(Client &client, uint64_t handle, bool binary, RoomListener listener);

        // Destructor
        ~Room();

        Room(const Room &) = delete;
        Room &operator=(const Room &) = delete;

        // Reach the room through its socket and say hello, the room hears join
        bool attach(std::shared_ptr<ws::Socket> socket, const nlohmann::json &info, std::string &error);

        // The same over TCP or UDP, for a template that asks for one
        bool attach(std::shared_ptr<link::Link> link, const nlohmann::json &info, std::string &error);

        // The same over WebTransport, only the binary format: calls on its stream, inputs and the state as datagrams
        bool attach(std::shared_ptr<wt::Transport> transport, const nlohmann::json &info, std::string &error);

        // websocket, webtransport, tcp or udp
        std::string protocol();

        // A call the room answers, like a message that waits for the room to take it
        Result say(const std::string &type, const nlohmann::json &data);

        // A message without waiting for anything, for inputs of every frame
        bool input(const nlohmann::json &data);

        // Tell the room and close the socket, no more events come
        void leave();

        // The same without a word to the room, its calls that wait end with an error; safe from the thread of its socket
        void end();

        // The clock of the room in seconds since 1970, learned from its pings
        double server_time();

        // Seconds a message takes to the room and back, negative before the room measured it
        double ping();

        std::string state_json();

        // Make an object this player moves, the body has its number; the binary format only
        Result spawn(const nlohmann::json &options);

        // Take one of its objects away
        Result despawn(uint32_t object);

        // Every object of the room: those of others the client wasn't told of come now, like after a spawn that got lost
        Result list();

        // Where one of its objects is now, without waiting for anything, every frame; false for an object that isn't its own
        bool move(uint32_t object, const float *position, const float *rotation, const float *velocity);

        // Where an object of another player was at a time of the room, between the snapshots around it; false before its first one
        bool sample(uint32_t object, double time, float *position, float *rotation, float *velocity);

        // Tell the game something happened
        void emit(RoomEvent event, const std::string &data, const std::string &error = "");

    private:
        void text(const std::string &text);
        void bytes(const std::string &bytes);
        void lost();
        void clock(double time, std::optional<double> rtt);
        void change(const nlohmann::json &set, const nlohmann::json &removed, bool full, double time);
        void event(const std::string &name, const nlohmann::json &data);
        bool hello(const nlohmann::json &info, std::string &error);

        // Send what the next one makes old, without waiting for anything: the packet in the binary format, the type and its data in JSON
        bool post(const std::string &type, const nlohmann::json &data, const std::string &packet);

        Client &client_;
        uint64_t handle_;
        bool binary_;
        RoomListener listener_;
        std::shared_ptr<ws::Socket> socket_;
        std::shared_ptr<link::Link> link_;
        std::shared_ptr<wt::Transport> transport_;
        std::mutex mutex_;
        bool ended_ = false;
        bool joined_ = false; // Before the hello worked a drop is a failure to join, not a lost room
        std::optional<double> offset_; // The clock of the room minus the one here
        std::optional<double> rtt_;
        nlohmann::json state_ = nlohmann::json::object();
        std::map<uint64_t, std::string> names_; // Keys of the state by their number, the binary format names a key once
        uint64_t state_seq_ = 0;

        // Synced objects: ours count their moves and the corrections they took, those of others keep a second of snapshots to draw from
        struct Own
        {
            uint32_t epoch = 0;
            uint64_t seq = 0;
        };

        std::map<uint32_t, Own> own_;
        std::map<uint32_t, Timeline> others_; // Position, rotation and velocity, ten numbers
        double listed_at_ = 0;                // When the client last asked for every object, once a second at most
        double full_time_ = 0;                // The full snapshot being gathered, by its time, and the objects it had so far
        std::set<uint32_t> full_seen_;

        // An object of another player the client hears of, from its event or from a list; false when it knew it
        bool adopt(const nlohmann::json &data);

        // Replies of the binary format, a call has an id and the reply names it
        std::condition_variable answered_;
        std::map<uint64_t, std::optional<std::string>> replies_;
        uint64_t next_id_ = 1;
    };

    // A clock here that never jumps back, in seconds since 1970 when the process started
    double local_seconds();
} // namespace ansekai
