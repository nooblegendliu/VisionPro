#pragma once

#include <algorithm>
#include <chrono>
#include <optional>

namespace visionpro::workflow {

// A source may wake later for cleanup or admission. Never count the work time twice.
[[nodiscard]] inline std::optional<std::chrono::steady_clock::time_point> next_workflow_start(
    std::chrono::steady_clock::time_point start, std::chrono::steady_clock::time_point finish,
    std::chrono::milliseconds interval, std::chrono::milliseconds delay = {})
{
    using Clock = std::chrono::steady_clock;
    constexpr auto limit = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::duration::max());
    if (interval.count() < 0 || delay.count() < 0 || interval > limit || delay > limit ||
        start > Clock::time_point::max() - interval || finish > Clock::time_point::max() - delay) {
        return std::nullopt;
    }
    return std::max(start + interval, finish + delay);
}

} // namespace visionpro::workflow
