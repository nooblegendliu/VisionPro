#pragma once

#include <QString>

#include <string_view>

namespace visionpro::core { struct ToolDescriptor; }

namespace visionpro::ui {

enum class ToolboxCategory {
    Acquisition, Location, Measurement, Recognition, Defect, DeepLearning,
    Calibration, Coordinates, ImageProcessing, Color, Logic, Communication, Variables
};

struct ToolboxEntry {
    ToolboxCategory category;
    QString name;
    QString glyph;
};

QString display_field(const QString& declared);
QString camera_diagnostic_name(std::string_view output);
ToolboxEntry toolbox_entry(const core::ToolDescriptor& tool);
ToolboxEntry toolbox_entry(std::string_view type, const QString& original,
    ToolboxCategory fallback = ToolboxCategory::Logic);

} // namespace visionpro::ui
