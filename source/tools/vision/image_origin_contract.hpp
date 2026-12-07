#pragma once

#include <visionpro/core/geometry.hpp>

namespace visionpro::tools::vision {

// Workflow validation checks that the frame is declared by the solution.
[[nodiscard]] core::Result<std::monostate> validate_file_frame_origin(const core::Point2D& origin);

} // namespace visionpro::tools::vision
