#pragma once

#include <visionpro/workflow/binding.hpp>

#include <QWidget>
#include <functional>

class QLineEdit;

namespace visionpro::ui {
struct TypedSource {
    workflow::BindingSource source;
    core::DataType type;
    core::ValueSemantics semantics;
};
using PickIndex = std::function<std::optional<workflow::IndexSource>(QWidget*, const workflow::IndexSource*)>;
using CheckSource = std::function<core::Result<std::monostate>(core::BindingSourceKind, const core::DataType&, const core::ValueSemantics&)>;
using SourcePreview = std::function<QString(const workflow::BindingSource&)>;
using SourceChoices = std::vector<std::pair<QString, TypedSource>>;
using TreeSelectionChanged = std::function<void(int, const workflow::Selector&, const core::DataType*)>;
QString binding_field_label(const core::FieldId& id);

// The tree is a view of source declarations. An empty runtime list still has an element Schema.
QWidget* binding_result_tree(QWidget* owner, const SourceChoices& choices, const CheckSource& accepts,
    const PickIndex& pick_index, const workflow::BindingSource* current,
    const TreeSelectionChanged& changed, const SourcePreview& preview = {}, QLineEdit* search = nullptr);
} // namespace visionpro::ui
