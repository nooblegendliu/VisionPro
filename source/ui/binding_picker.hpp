#pragma once

#include <visionpro/workflow/binding.hpp>

#include <functional>
#include <QString>

class QWidget;

namespace visionpro::ui {
struct RoiEditContext;
struct PickedOutput {
    workflow::OutputReference reference;
    core::DataType type;
    core::ValueSemantics semantics;
};
[[nodiscard]] std::optional<PickedOutput> choose_output_field(QWidget* parent, const RoiEditContext& context,
    const workflow::OutputReference* current, const std::function<bool(const core::DataType&)>& accepts);
[[nodiscard]] QString output_field_label(const RoiEditContext& context, const workflow::OutputReference& source);
} // namespace visionpro::ui
