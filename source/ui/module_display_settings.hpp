#pragma once

#include <visionpro/workflow/model.hpp>
#include <functional>
#include <array>
#include <QString>

class QVBoxLayout;
class QWidget;

namespace visionpro::ui {

using ThresholdDisplayChange = std::function<void(workflow::ThresholdDisplay&)>;
using BlobDisplayChange = std::function<void(workflow::BlobDisplay&)>;
using ConditionDisplayChange = std::function<void(workflow::ConditionDisplay&)>;
using DisplaySourcePicker = std::function<std::optional<workflow::IndexOutputReference>(
    QWidget*, const std::optional<workflow::IndexOutputReference>&, bool string)>;
using DisplaySourceLabel = std::function<QString(const workflow::IndexOutputReference&)>;
void condition_display_settings(QVBoxLayout& page, const workflow::ConditionDisplay& display,
    const DisplaySourcePicker& pick, const DisplaySourceLabel& label, const std::function<void(const ConditionDisplayChange&)>& edit);
void threshold_display_settings(QVBoxLayout& page, const workflow::ThresholdDisplay& display, bool geometry_roi,
    const DisplaySourcePicker& pick, const DisplaySourceLabel& label,
    const std::function<void(const ThresholdDisplayChange&)>& edit, const workflow::BlobDisplay* blob = nullptr,
    const std::function<void(const BlobDisplayChange&)>& edit_blob = {}, std::array<bool, 3>* sections = nullptr);

} // namespace visionpro::ui
