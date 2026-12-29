#pragma once

#include <visionpro/core/value.hpp>
#include <functional>
#include <QString>

class QWidget;
class QUndoStack;

namespace visionpro::ui {

// The editor keeps integer text exact even for the full non-negative Int64
// interval. Only the pointer position is quantized on very large scales.
struct SourceNumberRange {
    double minimum{}, maximum{}, increment{};
    QString unit;
};

QWidget* source_number(QWidget* owner, QUndoStack& history, const core::ConfigValue& current,
    const SourceNumberRange& range, const std::function<bool(const core::ConfigValue&)>& commit);

} // namespace visionpro::ui
