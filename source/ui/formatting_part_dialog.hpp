#pragma once

#include "formatting_source.hpp"
#include <formatting.hpp>

class QComboBox;
class QWidget;

namespace visionpro::ui {
tools::formatting::Subscription new_format_subscription();
QComboBox* format_separator(QWidget* owner, const QString& name, const QString& title, bool groups);
const FormatSource* format_source(const FormatSources& sources, const FormatBindings& bindings, core::InputId id);

// Both the fragment and its bindings stay local until the child dialog is accepted.
bool edit_format_part(QWidget* owner, tools::formatting::Part& part, bool existing, FormatBindings& bindings,
    const FormatSources& sources, const std::string& array_separator);
} // namespace visionpro::ui
