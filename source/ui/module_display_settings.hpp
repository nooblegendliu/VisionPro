#pragma once

#include "module_display.hpp"
#include <functional>
#include <QString>

class QVBoxLayout;
class QWidget;

namespace visionpro::core { class ToolRegistry; }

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
    const std::function<void(const ModuleDisplayChange&)>& edit, DisplaySectionState& sections,
    const workflow::Workflow* flow = nullptr, const core::ToolRegistry* registry = nullptr);
void condition_display_settings(QVBoxLayout& page, const workflow::TextDisplayItem& display,
    const workflow::Node& node, const core::ToolDescriptor& tool, const workflow::Workflow& flow,
    const core::ToolRegistry& registry, const DisplaySourcePicker& pick, const DisplaySourceLabel& label,
    const std::function<void(const ModuleDisplayChange&)>& edit);

} // namespace visionpro::ui
