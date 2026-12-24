#pragma once

#include <visionpro/workflow/model.hpp>
#include <QString>
#include <map>

namespace visionpro::ui {
struct FormatSource {
    workflow::OutputReference ref;
    QString module;
    QString field;
    core::DataType type;
    std::optional<core::DataValue> value;
};
using FormatSources = std::vector<FormatSource>;
using FormatBindings = std::map<core::InputId, workflow::OutputReference>;
} // namespace visionpro::ui
