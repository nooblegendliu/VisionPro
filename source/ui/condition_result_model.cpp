#include "condition_result_model.hpp"
#include "image_source_fields.hpp"
#include "run_panel.hpp"
#include "workspace_appearance.hpp"

namespace visionpro::ui {
namespace {
using namespace core;
using namespace workflow;

enum Column { Name, Comment, Type, Actual, Minimum, Maximum, Verdict, Origin, ColumnCount };
constexpr const char* headers[]{"名称", "注释", "类型", "实际值", "下限", "上限", "单项结果", "来源"};

const DataValue* field(const DataValue& item, std::string_view name)
{
    return item.field(source_key<FieldId>(name));
}

QString string_field(const DataValue& item, std::string_view name)
{
    const auto* value = field(item, name);
    return value && value->as_string() ? QString::fromStdString(*value->as_string()) : QString{};
}
} // namespace

QString condition_value_text(const DataValue& value)
{
    if (value.type().kind() == TypeKind::Optional) {
        return value.optional_value() ? condition_value_text(*value.optional_value()) : QStringLiteral("—");
    }
    if (const auto* list = value.elements()) {
        QStringList entries;
        constexpr std::size_t limit = 64;
        for (std::size_t i = 0; i < std::min(list->size(), limit); ++i) {
            entries.append(shared_value_text((*list)[i]));
        }
        if (list->size() > limit) { entries.append(QStringLiteral("…")); }
        return u'[' + entries.join(QStringLiteral(", ")) + u']';
    }
    return value.as_string() ? QString::fromStdString(*value.as_string()) : shared_value_text(value);
}

void ConditionResultModel::set_result(std::optional<NodeResult> result, const RunHandle* run)
{
    if ((!result && !result_) || (result && result_ && result->data().identity == result_->data().identity)) { return; }
    beginResetModel();
    result_ = std::move(result);
    const auto* slot = result_ ? result_->output(source_key<OutputId>("details")) : nullptr;
    const auto* value = slot ? std::get_if<DataValue>(&slot->content) : nullptr;
    rows_ = value ? value->elements() : nullptr;
    sources_.clear();
    if (rows_ && run && run->identity() == result_->data().identity.run) {
        const auto inspected = run->inspect();
        const auto* progress = std::get_if<RunProgress>(&inspected);
        if (progress) {
            const auto call = std::ranges::find(progress->nodes, std::optional{result_->data().identity.invocation},
                &RunNodeProgress::invocation);
            const auto* flow = find_workflow(run->request().snapshot().solution(), run->identity().workflow);
            if (call != progress->nodes.end()) {
                for (const auto& binding : call->bindings) {
                    const auto* input = std::get_if<InputId>(&binding.target);
                    if (!input || binding.sources.empty()) { continue; }
                    const auto first = std::ranges::find_if(binding.sources, [](const auto& s) { return !s.selector_step; });
                    if (first == binding.sources.end()) { continue; }
                    QStringList trace;
                    for (const auto& source : binding.sources) { trace << run_source_text(source); }
                    sources_.insert(QString::fromUtf8(input->text()), Source{run_source_label(*first, flow), trace.join(u'\n')});
                }
            }
        }
    }
    endResetModel();
}

QString ConditionResultModel::condition_id(int row) const
{
    return rows_ && row >= 0 && row < rowCount() ? string_field((*rows_)[row], "condition_id") : QString{};
}

QStringList ConditionResultModel::history_values(int row) const
{
    const auto text = [&](int column) { return index(row, column).data().toString(); };
    const auto comment = text(Comment);
    const auto name = comment.isEmpty() ? text(Name) : comment;
    const auto verdict = text(Verdict);
    return {QStringLiteral("[%1]  %2 · %3").arg(row).arg(name, text(Origin)), text(Actual),
        QStringLiteral("[%1, %2]").arg(text(Minimum), text(Maximum)),
        verdict == "OK" ? QStringLiteral("OK · 1") : QStringLiteral("NG · 0")};
}

int ConditionResultModel::rowCount(const QModelIndex& parent) const
{
    return rows_ && !parent.isValid() ? static_cast<int>(rows_->size()) : 0;
}

int ConditionResultModel::columnCount(const QModelIndex& parent) const
{
    return parent.isValid() ? 0 : ColumnCount;
}

QVariant ConditionResultModel::headerData(int section, Qt::Orientation orientation, int role) const
{
    if (role == Qt::DisplayRole && orientation == Qt::Horizontal && section >= 0 && section < ColumnCount) { return tr(headers[section]); }
    return QAbstractTableModel::headerData(section, orientation, role);
}

QVariant ConditionResultModel::data(const QModelIndex& index, int role) const
{
    if (index.isValid() && index.column() == Verdict && role == Qt::ForegroundRole) {
        const auto verdict = string_field((*rows_)[index.row()], "result");
        if (verdict == "OK") { return workspace_colors().positive; }
        if (verdict == "NG") { return workspace_colors().negative; }
        return {};
    }
    if (!index.isValid() || (role != Qt::DisplayRole && role != Qt::ToolTipRole && role != Qt::UserRole)) { return {}; }
    const auto& row = (*rows_)[index.row()];
    const int column = index.column();
    switch (column) {
    case Name: return string_field(row, "name");
    case Comment: return string_field(row, "comment");
    case Verdict: return string_field(row, "result");
    case Origin: {
        const auto source = sources_.constFind(condition_id(index.row()));
        return source == sources_.cend() ? tr("—") : role == Qt::ToolTipRole ? source->trace : source->label;
    }
    default: break;
    }
    const auto* integer = field(row, "integer_values");
    const auto* numeric = integer ? integer->optional_value() : nullptr;
    if (column == Type) { return numeric ? QStringLiteral("int") : QStringLiteral("float"); }
    if (!numeric) {
        const auto* real = field(row, "real_values");
        numeric = real ? real->optional_value() : nullptr;
    }
    if (!numeric) { return {}; }
    const auto* value = field(*numeric, column == Actual ? "actual" : column == Minimum ? "minimum" : "maximum");
    if (!value) { return {}; }
    if (role == Qt::UserRole) {
        if (const auto* i = value->as_int64()) { return QVariant::fromValue(*i); }
        if (const auto* f = value->as_float64()) { return *f; }
    }
    return shared_value_text(*value);
}
} // namespace visionpro::ui
