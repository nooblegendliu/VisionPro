#pragma once

#include <visionpro/workflow/model.hpp>

namespace visionpro::workflow {

inline constexpr std::string_view image_output_id = "visionpro.image.output";
inline constexpr std::uint32_t image_output_config_version = 2;

[[nodiscard]] bool supports_current_image_output(std::span<const core::ToolDescriptor> tools);
[[nodiscard]] bool needs_image_output_migration(const Node& node);
[[nodiscard]] core::Result<std::monostate> migrate_image_output(Node& node);
[[nodiscard]] core::Result<std::monostate> migrate_image_outputs(Solution& solution);

} // namespace visionpro::workflow
