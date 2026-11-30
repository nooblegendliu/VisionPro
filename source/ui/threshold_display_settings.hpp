#pragma once

#include <visionpro/workflow/model.hpp>
#include <functional>
#include <QString>

class QVBoxLayout;
class QWidget;

namespace visionpro::ui {

using ThresholdDisplayChange = std::function<void(workflow::ThresholdDisplay&)>;
using CoordinatePicker = std::function<std::optional<workflow::IndexOutputReference>(
    QWidget*, const std::optional<workflow::IndexOutputReference>&)>;
void threshold_display_settings(QVBoxLayout& page, const workflow::ThresholdDisplay& display, bool geometry_roi,
    const CoordinatePicker& pick, const std::function<QString(const workflow::IndexOutputReference&)>& label,
    const std::function<void(const ThresholdDisplayChange&)>& edit);

} // namespace visionpro::ui
