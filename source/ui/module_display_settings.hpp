#pragma once

#include "module_display.hpp"
#include <functional>
#include <QString>

class QVBoxLayout;
class QWidget;

namespace visionpro::ui {

struct DisplaySectionState {
    bool graphics{true};
    bool text{};
};

using ModuleDisplayChange = std::function<void(workflow::ModuleDisplayConfig&)>;
using DisplaySourcePicker = std::function<std::optional<workflow::IndexOutputReference>(
    QWidget*, const std::optional<workflow::IndexOutputReference>&, bool string)>;
using DisplaySourceLabel = std::function<QString(const workflow::IndexOutputReference&)>;
void module_display_settings(QVBoxLayout& page, const workflow::ModuleDisplayConfig& display, const workflow::Node& node,
    const core::ToolDescriptor& tool, const DisplaySourcePicker& pick, const DisplaySourceLabel& label,
    const std::function<void(const ModuleDisplayChange&)>& edit, DisplaySectionState& sections);

} // namespace visionpro::ui
