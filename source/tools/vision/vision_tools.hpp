#pragma once

#include <visionpro/core/tool_registry.hpp>

namespace visionpro::tools::vision {

[[nodiscard]] std::span<const core::ToolDescriptor> tool_descriptors();
[[nodiscard]] std::vector<core::ToolRegistration> registrations();

} // namespace visionpro::tools::vision
