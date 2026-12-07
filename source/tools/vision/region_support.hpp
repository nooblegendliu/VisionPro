#pragma once

#include <visionpro/core/geometry.hpp>

namespace visionpro::tools::vision {

[[nodiscard]] const core::RegionCapabilities& vision_region_capabilities();
// Check one symbolic layer. Only the evaluated target must be a Pixel frame.
[[nodiscard]] core::Result<std::monostate> validate_region_support(const core::RegionDefinition& region);

} // namespace visionpro::tools::vision
