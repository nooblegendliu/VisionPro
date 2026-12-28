#pragma once

#include <cstdint>

namespace visionpro::workflow::frame_grabber_limits {
// Local editing limits from the reviewed prototype, not a device capability query.
inline constexpr std::uint32_t max_dimension = 131072;
inline constexpr std::uint32_t max_buffers = 10000;
inline constexpr double min_rate = 0.1, max_rate = 100000.;
inline constexpr double min_exposure = 1., max_exposure = 10000000.;
inline constexpr double min_gain = 0., max_gain = 100.;
}
