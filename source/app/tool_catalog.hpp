#pragma once

#include <visionpro/core/tool_registry.hpp>

#include <optional>

namespace visionpro::app {

// Empty for types that have not been classified for this product.
[[nodiscard]] std::optional<core::ToolMaturity> catalog_maturity(const core::ToolTypeId& type) noexcept;
[[nodiscard]] core::Result<core::ToolRegistry> make_tool_registry();

} // namespace visionpro::app
