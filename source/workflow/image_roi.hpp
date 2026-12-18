#pragma once

#include <visionpro/workflow/model.hpp>

namespace visionpro::workflow::detail {

// Only project a validation/execution copy. The editable solution keeps the
// geometric source and its file bindings for switching back to geometry.
[[nodiscard]] std::optional<core::ToolDescriptor> image_roi_tool(const Node& node,
    std::span<const core::ToolDescriptor> tools);
[[nodiscard]] core::Result<std::monostate> project_image_roi(Node& node, const core::ToolDescriptor& tool);
[[nodiscard]] core::Result<std::monostate> project_image_rois(Solution& solution, std::span<const core::ToolDescriptor> tools);

} // namespace visionpro::workflow::detail
