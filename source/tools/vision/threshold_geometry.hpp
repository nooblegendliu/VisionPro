#pragma once

#include <visionpro/core/tool_execution.hpp>

namespace visionpro::tools::vision::threshold_geometry {

void declare_outputs(core::ToolDescriptor& tool);
[[nodiscard]] core::Result<std::monostate> publish(std::vector<core::ToolOutput>& outputs,
    const core::RegionDefinition& region, const core::ImageHandle& image, bool geometric_detection);

} // namespace visionpro::tools::vision::threshold_geometry
