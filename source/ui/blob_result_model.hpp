#pragma once
#include <visionpro/workflow/run.hpp>
#include <QAbstractTableModel>
#include <QStringList>

namespace visionpro::ui {

QStringList blob_history_fields(const workflow::NodeResult& result);
QString blob_history_summary(const workflow::NodeResult& result);

class BlobResultModel final : public QAbstractTableModel {
public:
    explicit BlobResultModel(QObject* parent) : QAbstractTableModel(parent) {}
    void set_result(std::optional<workflow::NodeResult> result);
    QString summary() const;
    std::optional<workflow::ResultIdentity> identity() const;
    int rowCount(const QModelIndex& parent = {}) const override;
    int columnCount(const QModelIndex& parent = {}) const override;
    QVariant data(const QModelIndex& index, int role = Qt::DisplayRole) const override;
    QVariant headerData(int section, Qt::Orientation orientation, int role) const override;

private:
    std::optional<workflow::NodeResult> result_;
    const std::vector<core::DataValue>* items_{};
};
} // namespace visionpro::ui
