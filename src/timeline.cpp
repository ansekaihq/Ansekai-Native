#include "timeline.hpp"

#include <algorithm>
#include <cmath>
#include <numbers>

/**
 * Usings
 */
using ansekai::Timeline;

namespace
{
    double blend(double from, double to, double amount, bool angle)
    {
        double delta = to - from;

        if (angle)
        {
            delta = std::remainder(delta, 2 * std::numbers::pi);
        }

        return from + delta * amount;
    }
} // namespace

/**
 * Constructor
 */
Timeline::Timeline(std::size_t count, double kept) : count_(count), kept_(kept > 0 ? kept : 1.0)
{
}

/**
 * Add a snapshot
 */
void Timeline::push(double time, const double *values)
{
    if (!std::isfinite(time) || !std::all_of(values, values + count_, [](double value) { return std::isfinite(value); }))
    {
        return;
    }

    auto at = entries_.end();

    while (at != entries_.begin() && std::prev(at)->time > time)
    {
        --at;
    }

    entries_.insert(at, Entry{time, std::vector<double>(values, values + count_)});

    double newest = entries_.back().time;

    while (entries_.size() > 2 && entries_.front().time < newest - kept_)
    {
        entries_.pop_front();
    }
}

/**
 * The numbers at a time
 */
bool Timeline::sample(double time, uint32_t angles, double *out) const
{
    // No time is a number, it is neither before nor after a snapshot
    if (entries_.empty() || std::isnan(time))
    {
        return false;
    }

    // Before the first or after the last snapshot both sides are that one
    const Entry *before = &entries_.front();
    const Entry *after = &entries_.back();

    if (time <= before->time)
    {
        after = before;
    }
    else if (time >= after->time)
    {
        before = after;
    }
    else
    {
        std::size_t index = entries_.size() - 1;

        while (entries_[index - 1].time > time)
        {
            index--;
        }

        before = &entries_[index - 1];
        after = &entries_[index];
    }

    double amount = after->time > before->time ? (time - before->time) / (after->time - before->time) : 1.0;

    for (std::size_t index = 0; index < count_; index++)
    {
        out[index] = blend(before->values[index], after->values[index], amount, index < 32 && (angles >> index & 1u) != 0);
    }

    return true;
}

void Timeline::clear()
{
    entries_.clear();
}

std::size_t Timeline::count() const
{
    return count_;
}
