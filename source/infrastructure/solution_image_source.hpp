#pragma once

#include <visionpro/workflow/model.hpp>

namespace visionpro::core { class ToolRegistry; }

namespace visionpro::infrastructure::detail {

enum class LegacyImageSource { Local, Acquire, Delivered };

[[nodiscard]] std::optional<LegacyImageSource> legacy_image_source(const workflow::Node& node);
void migrate_image_source(workflow::Node& node, LegacyImageSource source);
void migrate_persisted_tools(workflow::Solution& solution, const core::ToolRegistry* registry = nullptr);

} // namespace visionpro::infrastructure::detail
