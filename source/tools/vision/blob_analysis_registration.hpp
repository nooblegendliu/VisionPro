#pragma once

#include <visionpro/core/tool_registry.hpp>

namespace visionpro::tools::vision {

[[nodiscard]] core::ToolDescriptor blob_analysis_descriptor();
[[nodiscard]] core::ToolRegistration blob_analysis_registration(core::ToolDescriptor descriptor);

} // namespace visionpro::tools::vision
