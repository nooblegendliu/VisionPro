#pragma once

#include <condition_detection.hpp>
#include <visionpro/workflow/model.hpp>
#include <visionpro/workflow/run.hpp>

#include <QStringList>
#include <functional>

class QTableView;
class QVBoxLayout;

namespace visionpro::ui {

using ConditionRow = tools::condition_detection::Row;
using WriteConditions = std::function<bool(const std::vector<ConditionRow>&, std::optional<core::InputId>)>;

void condition_settings(QVBoxLayout& page, std::vector<ConditionRow> rows, QStringList sources,
    bool any, const std::function<void(bool)>& set_mode, const WriteConditions& write,
    const std::function<void(core::InputId)>& subscribe);
bool select_condition(QTableView& table, const QString& id, int column = 0);
void show_condition_readings(QTableView& table, const workflow::NodeResult* result, bool previous);

} // namespace visionpro::ui
