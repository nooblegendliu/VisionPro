#pragma once

#include <visionpro/core/tool_execution.hpp>

namespace visionpro::tools::vision::region_geometry {

void declare_outputs(core::ToolDescriptor& tool);
[[nodiscard]] core::Result<std::monostate> publish(std::vector<core::ToolOutput>& outputs,
    const core::RegionDefinition& region, const core::ImageHandle& image, bool geometric_detection,
    const core::ToolDescriptor& tool, bool clip_detection_box = false);

} // namespace visionpro::tools::vision::region_geometry
