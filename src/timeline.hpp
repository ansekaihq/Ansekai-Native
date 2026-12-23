#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <vector>

// Snapshots of numbers by the time of a room, like the place and the turn of another player
// A game draws others a little behind the server, at the render time of the room, and a shot sent with that time is checked against the same moment
namespace ansekai
{
    class Timeline
    {
    public:
        // Count numbers in every snapshot, the ones older than kept seconds behind the newest go
        Timeline(std::size_t count, double kept);

        // A snapshot older than the newest goes in its place, one with a time or a number that isn't finite is left out
        void push(double time, const double *values);

        // The numbers at a time, between the two snapshots around it, false while there is none or when the time is no number
        // A bit of angles marks a number that is an angle in radians, it turns the short way around
        bool sample(double time, uint32_t angles, double *out) const;

        void clear();

        std::size_t count() const;

    private:
        struct Entry
        {
            double time;
            std::vector<double> values;
        };

        std::size_t count_;
        double kept_;
        std::deque<Entry> entries_;
    };
} // namespace ansekai
