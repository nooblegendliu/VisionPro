#pragma once

#include "binding_result_tree.hpp"
#include <condition_detection.hpp>
#include <visionpro/workflow/model.hpp>
#include <map>

#include <QStringList>
#include <functional>

class QLabel;
class QTableView;
class QVBoxLayout;

namespace visionpro::ui {

using ConditionRow = tools::condition_detection::Row;
struct ConditionSource { QString label, tooltip; };
using ConditionSources = std::map<core::InputId, ConditionSource>;
using WriteConditions = std::function<bool(const std::vector<ConditionRow>&, std::optional<core::InputId>)>;

struct ConditionPicker {
    QString title;
    QString type;
    QString direct;
    SourcePreview preview;
    bool cleared{};

    std::optional<TypedSource> choose(QWidget* parent, const SourceChoices& choices,
        const workflow::BindingSource* current, const CheckSource& validate, const PickIndex& pick_index);
};
void condition_settings(QVBoxLayout& page, std::vector<ConditionRow> rows, ConditionSources sources,
    bool any, const std::function<void(bool)>& set_mode, const WriteConditions& write,
    const std::function<void(core::InputId, const QString&)>& subscribe, QLabel* error);
bool select_condition(QTableView& table, const QString& id, int column = 0);
void mark_condition_error(QTableView& table, const QString& id);

} // namespace visionpro::ui
