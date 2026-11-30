#pragma once

#include "roi.hpp"

namespace visionpro::tools::vision {
[[nodiscard]] core::Result<RoiEvaluation> segmentation_roi(const core::ImageFrame& image,
    const core::InvocationContextData& invocation);
} // namespace visionpro::tools::vision
