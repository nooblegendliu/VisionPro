#pragma once

#include <visionpro/core/geometry.hpp>

#include <string>
#include <string_view>

namespace visionpro::infrastructure {

// The string carries resolved exclusions in their image frame, without the primary ROI.
[[nodiscard]] core::Result<std::string> encode_shield_regions(const core::RegionDefinition& region);
[[nodiscard]] core::Result<std::monostate> append_shield_regions(std::string_view text, core::RegionDefinition& target);

} // namespace visionpro::infrastructure
