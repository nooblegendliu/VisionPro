#include "condition_editor.hpp"
#include "workspace_icons.hpp"
#include "image_source_fields.hpp"
#include "run_panel.hpp"

#include <visionpro/core/schema_id_factory.hpp>
#include <QAbstractTableModel>
#include <QComboBox>
#include <QFormLayout>
#include <QGroupBox>
#include <QHeaderView>
#include <QLabel>
#include <QPushButton>
#include <QStyledItemDelegate>
#include <QTableView>
#include <QUuid>
#include <QVBoxLayout>

#include <algorithm>
#include <cmath>
#include <limits>
#include <set>

namespace visionpro::ui {
namespace {

enum Column { Name, Comment, Source, Minimum, Maximum, Reading, ColumnCount };

class TypeEditor final : public QStyledItemDelegate {
    using QStyledItemDelegate::QStyledItemDelegate;
    QWidget* createEditor(QWidget* parent, const QStyleOptionViewItem&, const QModelIndex&) const override
    {
        auto* type = new QComboBox(parent);
        type->setAccessibleName(tr("条件类型"));
        type->addItems({QStringLiteral("int"), QStringLiteral("float")});
        return type;
    }
    void setEditorData(QWidget* editor, const QModelIndex& index) const override
    {
        static_cast<QComboBox*>(editor)->setCurrentText(index.data(Qt::EditRole).toString());
    }
    void setModelData(QWidget* editor, QAbstractItemModel* model, const QModelIndex& index) const override
    {
        model->setData(index, static_cast<QComboBox*>(editor)->currentText());
    }
};

std::string available_name(const std::vector<ConditionRow>& rows, bool integer)
{
    std::set<std::string> names;
    for (const auto& row : rows) { names.insert(row.name); }
    const std::string prefix = integer ? "Int" : "Float";
    std::size_t suffix = 0;
    while (names.contains(prefix + std::to_string(suffix))) { ++suffix; }
    return prefix + std::to_string(suffix);
}

class ConditionTable final : public QAbstractTableModel {
public:
    ConditionTable(std::vector<ConditionRow> rows, QStringList sources, WriteConditions write, QLabel* error, QObject* parent)
        : QAbstractTableModel(parent), rows_(std::move(rows)), sources_(std::move(sources)), write_(std::move(write)), error_(error) {}

    int rowCount(const QModelIndex& parent = {}) const override { return parent.isValid() ? 0 : static_cast<int>(rows_.size()); }
    int columnCount(const QModelIndex& parent = {}) const override { return parent.isValid() ? 0 : ColumnCount; }
    QVariant headerData(int column, Qt::Orientation orientation, int role) const override
    {
        if (orientation != Qt::Horizontal || role != Qt::DisplayRole) { return QAbstractTableModel::headerData(column, orientation, role); }
        static const QStringList labels{tr("名称 / 类型"), tr("注释"), tr("条件来源"), tr("最小有效值"), tr("最大有效值"), tr("实测与结论")};
        return labels.value(column);
    }
    QVariant data(const QModelIndex& index, int role) const override
    {
        if (!index.isValid()) { return {}; }
        const auto& row = rows_.at(index.row());
        if (role == Qt::UserRole) { return QString::fromUtf8(row.id.text()); }
        if (role == Qt::DecorationRole && index.column() == Source) { return workspace_icon(WorkspaceIcon::Link); }
        if (role != Qt::DisplayRole && role != Qt::EditRole && role != Qt::ToolTipRole) { return {}; }
        switch (index.column()) {
        case Name: {
            const auto type = std::holds_alternative<core::IntegerRange>(row.range) ? QStringLiteral("int") : QStringLiteral("float");
            if (role == Qt::EditRole) { return type; }
            if (role == Qt::ToolTipRole) { return tr("更改类型会清除该行的来源，并将范围重置为 [0, 0]。"); }
            return QStringLiteral("%1 · %2").arg(QString::fromStdString(row.name), type);
        }
        case Comment: return QString::fromStdString(row.comment);
        case Source: return sources_.value(index.row(), tr("选择来源…"));
        case Reading: return readings_.value(QString::fromUtf8(row.id.text()), missing_);
        case Minimum:
        case Maximum:
            return std::visit([&](const auto& range) {
                const auto limit = index.column() == Minimum ? range.minimum : range.maximum;
                if constexpr (std::is_integral_v<decltype(range.minimum)>) { return QString::number(limit); }
                else { return QString::number(limit, 'g', std::numeric_limits<double>::max_digits10); }
            }, row.range);
        default: return {};
        }
    }
    Qt::ItemFlags flags(const QModelIndex& index) const override
    {
        auto flags = QAbstractTableModel::flags(index);
        if (index.isValid() && index.column() != Source && index.column() != Reading) {
            flags |= Qt::ItemIsEditable;
        }
        return flags;
    }
    bool setData(const QModelIndex& index, const QVariant& value, int role) override
    {
        if (role != Qt::EditRole || !(flags(index) & Qt::ItemIsEditable)) { return false; }
        if (value.toString() == data(index, Qt::EditRole).toString()) { return true; }
        auto next = rows_;
        auto& row = next.at(index.row());
        std::optional<core::InputId> clear_binding;
        if (index.column() == Name) {
            const bool integer = value.toString() == QStringLiteral("int");
            if (!integer && value.toString() != QStringLiteral("float")) { return false; }
            row.name = available_name(rows_, integer);
            if (integer) { row.range = core::IntegerRange{0, 0}; }
            else { row.range = core::RealRange{0, 0}; }
            clear_binding = row.id;
        } else if (index.column() == Comment) {
            row.comment = value.toString().toStdString();
        } else {
            bool valid = false;
            std::visit([&](auto& range) {
                auto& limit = index.column() == Minimum ? range.minimum : range.maximum;
                if constexpr (std::is_integral_v<decltype(range.minimum)>) { limit = value.toString().toLongLong(&valid); }
                else { limit = value.toString().toDouble(&valid); valid = valid && std::isfinite(limit); }
            }, row.range);
            if (!valid) {
                error_->setText(std::holds_alternative<core::IntegerRange>(row.range)
                    ? tr("请输入 64 位整数。") : tr("请输入有限浮点数。"));
                error_->show();
                return false;
            }
        }
        if (!write_(next, clear_binding)) { return false; }
        rows_ = std::move(next);
        error_->hide();
        Q_EMIT dataChanged(index, index);
        return true;
    }
    void add(bool integer)
    {
        const auto id = core::SchemaIdFactory::parse<core::InputId>(
            "condition_" + QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString());
        if (const auto* issue = std::get_if<core::Diagnostic>(&id)) {
            error_->setText(QString::fromStdString(issue->message)); error_->show(); return;
        }
        auto next = rows_;
        ConditionRow row{std::get<core::InputId>(id), available_name(rows_, integer), {}, core::IntegerRange{0, 0}};
        if (!integer) { row.range = core::RealRange{0, 0}; }
        next.push_back(std::move(row));
        write_(next, {});
    }
    void remove(const QModelIndex& index)
    {
        if (!index.isValid()) { return; }
        auto next = rows_;
        const auto id = next[index.row()].id;
        next.erase(next.begin() + index.row());
        write_(next, id);
    }
    const core::InputId& input(int row) const { return rows_.at(row).id; }
    void show_readings(const workflow::NodeResult* result, bool previous)
    {
        readings_.clear();
        missing_ = result ? tr("无实测值") : tr("等待调用");
        const auto* slot = result ? result->output(source_key<core::OutputId>("details")) : nullptr;
        const auto* data = slot ? std::get_if<core::DataValue>(&slot->content) : nullptr;
        if (data && data->elements()) {
            for (const auto& row : *data->elements()) {
                const auto* id = row.field(source_key<core::FieldId>("condition_id"));
                const auto* verdict = row.field(source_key<core::FieldId>("result"));
                if (!id || !id->as_string() || !verdict || !verdict->as_string()) { continue; }
                for (const auto key : {"integer_values", "real_values"}) {
                    const auto* values = row.field(source_key<core::FieldId>(key));
                    if (!values || !values->optional_value()) { continue; }
                    const auto field = [&](const char* name) { return values->optional_value()->field(source_key<core::FieldId>(name)); };
                    const auto* measured = field("actual");
                    const auto* low = field("minimum");
                    const auto* high = field("maximum");
                    if (!measured || !low || !high) { continue; }
                    auto text = tr("%1 · %2").arg(shared_value_text(*measured), QString::fromUtf8(*verdict->as_string()));
                    if (*verdict->as_string() == "NG" || previous) {
                        text += tr(" · 范围 %1–%2").arg(shared_value_text(*low), shared_value_text(*high));
                    }
                    if (previous) { text.prepend(tr("此前配置 · ")); }
                    readings_.insert(QString::fromUtf8(*id->as_string()), text);
                }
            }
        }
        if (rowCount()) { emit dataChanged(index(0, Reading), index(rowCount() - 1, Reading)); }
    }

private:
    std::vector<ConditionRow> rows_;
    QStringList sources_;
    QHash<QString, QString> readings_;
    QString missing_{tr("等待调用")};
    WriteConditions write_;
    QLabel* error_;
};

} // namespace

void condition_settings(QVBoxLayout& page, std::vector<ConditionRow> rows, QStringList sources, bool any,
    const std::function<void(bool)>& set_mode, const WriteConditions& write,
    const std::function<void(core::InputId)>& subscribe)
{
    auto* group = new QGroupBox(QObject::tr("判断条件"), page.parentWidget());
    page.addWidget(group);
    auto* layout = new QVBoxLayout(group);
    auto* form = new QFormLayout;
    auto* mode = new QComboBox(group);
    mode->setObjectName("conditionMode");
    mode->addItems({QObject::tr("全部"), QObject::tr("任意")});
    mode->setCurrentIndex(any ? 1 : 0);
    auto* explanation = new QLabel(any ? QObject::tr("至少一个条件符合时，结果为 OK。")
                                       : QObject::tr("全部条件符合时，结果为 OK。"), group);
    explanation->setWordWrap(true);
    form->addRow(QObject::tr("判断方式"), mode);
    form->addRow(QString{}, explanation);
    layout->addLayout(form);
    QObject::connect(mode, &QComboBox::currentIndexChanged, mode, [set_mode](int i) { set_mode(i == 1); });

    auto* table = new QTableView(group);
    table->setObjectName("conditionTable");
    table->setAccessibleName(QObject::tr("判断条件"));
    auto* error = new QLabel(group);
    error->setWordWrap(true);
    error->setTextFormat(Qt::PlainText);
    if (!rows.empty()) {
        const auto checked = tools::condition_detection::validate_rows(rows);
        if (const auto* issue = std::get_if<core::Diagnostic>(&checked)) { error->setText(QString::fromStdString(issue->message)); }
    }
    error->setVisible(!error->text().isEmpty());
    auto* model = new ConditionTable(std::move(rows), std::move(sources), write, error, table);
    table->setModel(model);
    table->setItemDelegateForColumn(Name, new TypeEditor(table));
    table->setSelectionBehavior(QAbstractItemView::SelectRows);
    table->setSelectionMode(QAbstractItemView::SingleSelection);
    table->setAlternatingRowColors(true);
    table->setTabKeyNavigation(false);
    table->verticalHeader()->hide();
    table->horizontalHeader()->setSectionResizeMode(QHeaderView::Interactive);
    table->horizontalHeader()->moveSection(Reading, 1);
    table->horizontalHeader()->setSectionResizeMode(Reading, QHeaderView::ResizeToContents);
    table->horizontalHeader()->setSectionResizeMode(Source, QHeaderView::ResizeToContents);
    table->setMinimumHeight(table->horizontalHeader()->sizeHint().height() + 3 * table->verticalHeader()->defaultSectionSize() + 4);
    if (model->rowCount()) {
        table->setCurrentIndex(model->index(0, 0));
        layout->addWidget(table);
    } else {
        table->hide();
        layout->addWidget(new QLabel(QObject::tr("请添加判断条件"), group));
    }
    layout->addWidget(error);
    auto* actions = new QHBoxLayout;
    auto* type = new QComboBox(group);
    type->setObjectName("conditionType");
    type->setAccessibleName(QObject::tr("新条件类型"));
    type->addItems({QStringLiteral("int"), QStringLiteral("float")});
    actions->addWidget(type);
    auto* add = new QPushButton(QObject::tr("添加条件"), group);
    add->setObjectName("conditionAdd");
    actions->addWidget(add);
    QObject::connect(add, &QPushButton::clicked, model, [model, type] { model->add(type->currentIndex() == 0); });
    actions->addStretch();
    auto* bind = new QPushButton(workspace_icon(WorkspaceIcon::Link), QObject::tr("订阅…"), group);
    bind->setObjectName("conditionSubscribe");
    actions->addWidget(bind);
    auto* remove = new QPushButton(QObject::tr("删除"), group);
    remove->setObjectName("conditionRemove");
    remove->setAccessibleName(QObject::tr("删除选中的条件"));
    actions->addWidget(remove);
    layout->addLayout(actions);
    remove->setEnabled(model->rowCount() > 0);
    bind->setEnabled(model->rowCount() > 0);
    QObject::connect(remove, &QPushButton::clicked, table, [table, model] { model->remove(table->currentIndex()); });
    QObject::connect(bind, &QPushButton::clicked, table, [table, model, subscribe] {
        if (table->currentIndex().isValid()) { subscribe(model->input(table->currentIndex().row())); }
    });
    QObject::connect(table, &QTableView::activated, table, [model, subscribe](const QModelIndex& index) {
        if (index.column() == Source) { subscribe(model->input(index.row())); }
    });
}

void show_condition_readings(QTableView& table, const workflow::NodeResult* result, bool previous)
{
    if (auto* conditions = dynamic_cast<ConditionTable*>(table.model())) { conditions->show_readings(result, previous); }
}

bool select_condition(QTableView& table, const QString& id, int column)
{
    auto* model = table.model();
    for (int i = 0; i < model->rowCount(); ++i) {
        const auto index = model->index(i, column);
        if (index.data(Qt::UserRole).toString() == id) {
            table.setCurrentIndex(index);
            table.scrollTo(index);
            return true;
        }
    }
    return false;
}

} // namespace visionpro::ui
