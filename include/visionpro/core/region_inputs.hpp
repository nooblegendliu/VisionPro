#pragma once

#include <visionpro/core/tool_descriptor.hpp>

namespace visionpro::core {

// Check the shield binding produced when the active mask input replaces the
// primary shape. A catalog template can still contain mutually exclusive modes.
[[nodiscard]] Result<std::monostate> validate_image_roi_projection(const ToolDescriptor& active);

} // namespace visionpro::core
