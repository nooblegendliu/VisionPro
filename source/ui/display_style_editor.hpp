#pragma once

#include <visionpro/core/tool_descriptor.hpp>
#include <optional>

class QWidget;

namespace visionpro::ui {
std::optional<core::DisplayItemStyle> choose_display_style(QWidget* parent, const core::DisplayItemStyle& initial,
    bool line_width = true);
} // namespace visionpro::ui
