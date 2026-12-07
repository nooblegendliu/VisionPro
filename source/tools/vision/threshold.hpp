#pragma once

#include <visionpro/core/tool_registry.hpp>

namespace visionpro::tools::vision {

[[nodiscard]] core::ToolDescriptor threshold_descriptor();
[[nodiscard]] core::ToolRegistration threshold_registration(core::ToolDescriptor descriptor);

} // namespace visionpro::tools::vision
