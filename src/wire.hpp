#pragma once

#include <nlohmann/json.hpp>

#include <cstdint>
#include <stdexcept>
#include <string>

// The binary format of rooms, the same as the one of the server and the Web SDK: a tag, then the value
// Whole numbers are varints, text and lists start with their length and a vector is three floats
// A vector is {"$v": [x, y, z]} in JSON, the only way a game names one
namespace ansekai::wire
{
    // Packets of rooms, the first byte says what a packet is
    inline constexpr unsigned char kCall = 0x81;
    inline constexpr unsigned char kInput = 0x82;
    inline constexpr unsigned char kAck = 0x83;
    inline constexpr unsigned char kPong = 0x84;
    inline constexpr unsigned char kMove = 0x85;
    inline constexpr unsigned char kReply = 0x91;
    inline constexpr unsigned char kEvent = 0x92;
    inline constexpr unsigned char kState = 0x93;
    inline constexpr unsigned char kPing = 0x94;
    inline constexpr unsigned char kSync = 0x95;

    // A packet that doesn't follow the format
    struct Broken : std::runtime_error
    {
        Broken() : std::runtime_error("a packet of the room is broken") {}
    };

    class Writer
    {
    public:
        Writer &byte(unsigned char value);
        Writer &varint(uint64_t value);
        Writer &f32(float value);
        Writer &f64(double value);
        Writer &text(const std::string &value);

        // Anything JSON holds, {"$v": [x, y, z]} goes as a vector
        Writer &value(const nlohmann::json &value, int depth = 0);

        const std::string &bytes() const;

    private:
        std::string bytes_;
    };

    class Reader
    {
    public:
        explicit Reader(const std::string &bytes);

        unsigned char byte();
        uint64_t varint();
        float f32();
        double f64();
        std::string text();
        nlohmann::json value(int depth = 0);

        bool done() const;

    private:
        void need(std::size_t size) const;

        const std::string &bytes_;
        std::size_t offset_ = 0;
    };

    // Is this JSON a vector, {"$v": [x, y, z]}
    bool is_vector(const nlohmann::json &value);
} // namespace ansekai::wire
