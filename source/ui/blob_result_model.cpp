#include "blob_result_model.hpp"
#include "image_source_fields.hpp"
#include "run_panel.hpp"
#include <visionpro/tools/blob_overlay.hpp>

namespace visionpro::ui {
namespace {
using namespace core;

struct Column { const char* field; const char* label; };
constexpr Column columns[]{
    {"ordinal","序号"}, {"item_judgement","判断"}, {"area","面积 (px²)"}, {"perimeter","周长 (px)"},
    {"centroid","质心 X"}, {"centroid","质心 Y"}, {"major_axis_angle_deg","方向 (°)"}, {"long_axis","长轴 (px)"},
    {"short_axis","短轴 (px)"}, {"rectangularity","矩形度"}, {"circularity","圆形度"}, {"centroid_offset","质心偏移"},
    {"axis_ratio","轴比"}, {"gray_min","最小灰度"}, {"gray_max","最大灰度"}, {"gray_mean","平均灰度"},
    {"gray_stddev","灰度标准差"}, {"contrast","灰度对比度"}
};
const DataValue* output(const workflow::NodeResult& result, std::string_view key)
{
    const auto* slot = result.output(source_key<OutputId>(key));
    return slot ? std::get_if<DataValue>(&slot->content) : nullptr;
}
}

void BlobResultModel::set_result(std::optional<workflow::NodeResult> result)
{
    if (identity() == (result ? std::optional{result->data().identity} : std::nullopt)) { return; }
    beginResetModel();
    result_ = std::move(result);
    const auto* value = result_ ? output(*result_, "items") : nullptr;
    items_ = value ? value->elements() : nullptr;
    endResetModel();
}

std::optional<workflow::ResultIdentity> BlobResultModel::identity() const
{
    return result_ ? std::optional{result_->data().identity} : std::nullopt;
}

QString BlobResultModel::summary() const
{
    if (!result_) { return tr("尚无所选调用的结果"); }
    const auto& call = result_->data();
    auto state = execution_status_text(call.status);
    if (call.elapsed) { state += tr(" · %1 ms").arg(std::chrono::duration<double, std::milli>(*call.elapsed).count(), 0, 'f', 2); }
    if (!items_) { return state; }
    const auto integer = [&](std::string_view key) { return *output(*result_, key)->as_int64(); };
    const bool cut = *output(*result_, "truncated")->as_bool();
    const auto judged = QString::fromStdString(*output(*result_, "judgement_text")->as_string());
    return tr("%1 · %2\n候选 %3　筛选通过 %4　输出 %5%6　总面积 %7 px²")
        .arg(state, judged == "NotEvaluated" ? tr("未评价") : judged)
        .arg(integer("candidate_count")).arg(integer("eligible_count")).arg(rowCount())
        .arg(cut ? tr("（已截断）") : QString{}).arg(*output(*result_, "total_area")->as_float64());
}

int BlobResultModel::rowCount(const QModelIndex& parent) const
{
    return items_ && !parent.isValid() ? static_cast<int>(items_->size()) : 0;
}
int BlobResultModel::columnCount(const QModelIndex& parent) const
{
    return parent.isValid() ? 0 : static_cast<int>(std::size(columns));
}
QVariant BlobResultModel::headerData(int section, Qt::Orientation orientation, int role) const
{
    if (role == Qt::DisplayRole && orientation == Qt::Horizontal) { return tr(columns[section].label); }
    return QAbstractTableModel::headerData(section, orientation, role);
}
QVariant BlobResultModel::data(const QModelIndex& index, int role) const
{
    if (!index.isValid() || (role != Qt::DisplayRole && role != Qt::UserRole)) { return {}; }
    const auto& item = (*items_)[index.row()];
    const auto& field = tools::vision::blob_field(item, columns[index.column()].field);
    if (const auto* center = field.as_point2d()) { return index.column() == 4 ? center->x : center->y; }
    if (const auto* value = field.as_enum()) {
        return value->text() == "NotEvaluated" ? tr("未评价") : QString::fromUtf8(value->text());
    }
    if (const auto* value = field.as_int64()) { return QVariant::fromValue(*value); }
    const auto* number = field.type().kind() == TypeKind::Optional ? field.optional_value() : &field;
    if (!number) { return role == Qt::DisplayRole ? QVariant{QStringLiteral("—")} : QVariant{}; }
    return *number->as_float64();
}
} // namespace visionpro::ui
