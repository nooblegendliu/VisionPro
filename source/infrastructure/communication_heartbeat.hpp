#pragma once
#include <chrono>
#include <cstdint>
#include <optional>

namespace visionpro::infrastructure::detail {
struct HeartbeatClock {
    using Time = std::chrono::steady_clock::time_point;
    std::uint64_t epoch{};
    Time due{};
    bool alternate{};
    // One complete interval after enabling/reconnecting. Never play missed ticks in a burst.
    std::optional<bool> tick(Time now, std::uint64_t current, std::chrono::milliseconds interval) {
        if (epoch != current) { epoch = current; alternate = false; due = now + interval; }
        if (!epoch || interval.count() <= 0 || now < due) { return {}; }
        due = now + interval;
        const bool choice = alternate;
        alternate = !alternate;
        return choice;
    }
};
}
