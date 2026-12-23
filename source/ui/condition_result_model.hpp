#pragma once

#include <visionpro/workflow/run_handle.hpp>

#include <QAbstractTableModel>
#include <QHash>

namespace visionpro::ui {

QString condition_value_text(const core::DataValue& value);

class ConditionResultModel final : public QAbstractTableModel {
public:
    explicit ConditionResultModel(QObject* parent) : QAbstractTableModel(parent) {}
    void set_result(std::optional<workflow::NodeResult> result, const workflow::RunHandle* run);
    const std::optional<workflow::NodeResult>& result() const { return result_; }
    QString condition_id(int row) const;
    QStringList history_values(int row) const;
    int rowCount(const QModelIndex& parent = {}) const override;
    int columnCount(const QModelIndex& parent = {}) const override;
    QVariant headerData(int section, Qt::Orientation orientation, int role) const override;
    QVariant data(const QModelIndex& index, int role = Qt::DisplayRole) const override;

private:
    std::optional<workflow::NodeResult> result_;
    const std::vector<core::DataValue>* rows_{};
    struct Source { QString label, trace; };
    QHash<QString, Source> sources_;
};

} // namespace visionpro::ui
