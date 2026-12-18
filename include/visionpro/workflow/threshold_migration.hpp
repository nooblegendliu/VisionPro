#pragma once

#include <visionpro/workflow/model.hpp>

namespace visionpro::workflow {

inline constexpr std::uint32_t threshold_config_version = 3;

// The method is persisted in bindings, so migration and tool registration must share its schema.
[[nodiscard]] const core::DataType& threshold_method_type();
[[nodiscard]] bool is_legacy_threshold(const Node& node) noexcept;
[[nodiscard]] bool supports_current_threshold(std::span<const core::ToolDescriptor> tools);
[[nodiscard]] core::Result<std::monostate> migrate_threshold(Node& node);
[[nodiscard]] core::Result<std::monostate> migrate_thresholds(Solution& solution);

} // namespace visionpro::workflow
