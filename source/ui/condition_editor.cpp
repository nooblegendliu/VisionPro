#include "condition_editor.hpp"
#include "prototype_icons.hpp"
#include <QPainter>
#include <QRegularExpression>
#include <QLineEdit>
#include <visionpro/core/schema_id_factory.hpp>
#include <QAbstractTableModel>
#include <QComboBox>
#include <QFrame>
#include <QHeaderView>
#include <QLabel>
#include <QPushButton>
#include <QStyledItemDelegate>
#include <QTableView>
#include <QUuid>
#include <QVBoxLayout>

#include <algorithm>
#include <cmath>
#include <QLocale>
#include <set>

namespace visionpro::ui {
namespace {

using namespace tools::condition_detection;
enum Column { Name, Comment, Source, Minimum, Maximum, Remove, LowLink, Dash, HighLink, ColumnCount };

class ConditionCombo final : public QComboBox {
public:
    explicit ConditionCombo(QWidget* parent) : QComboBox(parent)
    {
        setStyleSheet("QComboBox { background:white; color:#4c515a; border:1px solid #c6cad0;"
                      " border-radius:2px; padding-left:8px; font-size:14px; }"
                      "QComboBox:focus, QComboBox:hover { border-color:#e6a65b; }"
                      "QComboBox::drop-down { border:0; width:18px; }"
                      "QComboBox::down-arrow { image:none; }");
    }

protected:
    void paintEvent(QPaintEvent* event) override
    {
        QComboBox::paintEvent(event);
        QPainter painter(this);
        arrow_.paint(&painter, width() - 17, (height() - 15) / 2, 15, 15);
    }

private:
    QIcon arrow_ = prototype_icon("ChevronDown", QColor("#505967"));
};

class ConditionView final : public QTableView {
public:
    using QTableView::QTableView;
    void resizeEvent(QResizeEvent* event) override
    {
        QTableView::resizeEvent(event);
        if (!model()) { return; }
        // Match the prototype's four flexible tracks, four gaps and fixed remove button.
        constexpr int gap = 5, remove = 18, link = 22, dash = 14;
        const int space = std::max(43 + 64 + 106 + 215, viewport()->width() - 4 * gap - remove);
        const int name = std::max(43, qRound(space * 0.48 / 5.4));
        const int range = std::max(215, qRound((space - name) * 2.46 / 4.92));
        const int middle = space - name - range;
        const int comment = std::max(64, qRound(middle * 0.86 / 2.46));
        const int endpoints = range - 2 * link - dash;
        setColumnWidth(Name, name + gap);
        setColumnWidth(Comment, comment + gap);
        setColumnWidth(Source, middle - comment + gap);
        setColumnWidth(Minimum, endpoints - endpoints / 2);
        setColumnWidth(LowLink, link);
        setColumnWidth(Dash, dash);
        setColumnWidth(Maximum, endpoints / 2);
        setColumnWidth(HighLink, link + gap);
        setColumnWidth(Remove, remove);
    }
};

class ValueEditor final : public QStyledItemDelegate {
    using QStyledItemDelegate::QStyledItemDelegate;
    QIcon link_ = prototype_icon("Link2", QColor("#bf845b"));

    static QRect field_rect(const QRect& cell, int column)
    {
        return cell.adjusted(0, 1, column == Comment || column == Source ? -5 : -2, -2);
    }

    void paint(QPainter* painter, const QStyleOptionViewItem& item, const QModelIndex& index) const override
    {
        painter->save();
        const auto column = index.column();
        if (column == Dash) {
            painter->setPen(QColor("#b3b5bc"));
            const auto center = item.rect.center();
            painter->drawLine(center - QPoint(5, 0), center + QPoint(5, 0));
            painter->restore();
            return;
        }
        auto rect = field_rect(item.rect, column);
        const bool linked = !(index.flags() & Qt::ItemIsEditable);
        const bool error = index.data(Qt::UserRole + 1).toBool();
        const bool current = item.state & QStyle::State_HasFocus;
        painter->setRenderHint(QPainter::Antialiasing);
        painter->setPen(QColor(error ? "#d4803f" : current ? "#eb7f24" : "#c6cad0"));
        painter->setBrush(QColor(linked ? "#f9fafb" : "#ffffff"));
        painter->drawRoundedRect(QRectF(rect).adjusted(0.5, 0.5, -0.5, -0.5), 2, 2);
        if (column == Source) {
            link_.paint(painter, rect.right() - 19, rect.top() + 8, 15, 15);
            rect.adjust(0, 0, -19, 0);
        }
        auto text = index.data().toString();
        if (!linked && column != Comment && index.siblingAtColumn(Name).data(Qt::EditRole) == "float") {
            const auto fixed = QString::number(text.toDouble(), 'f', 3);
            if (fixed.toDouble() == text.toDouble()) { text = fixed; }
        }
        auto font = item.font;
        font.setPixelSize(column == Comment ? 14 : 13);
        painter->setFont(font);
        painter->setPen(QColor(linked ? "#626c7b" : "#233853"));
        rect.adjust(column == Comment || column == Source ? 6 : 5, 0, -3, 0);
        painter->drawText(rect, Qt::AlignVCenter | Qt::AlignLeft,
            painter->fontMetrics().elidedText(text, Qt::ElideRight, rect.width()));
        painter->restore();
    }
    QWidget* createEditor(QWidget* parent, const QStyleOptionViewItem&, const QModelIndex& index) const override
    {
        auto* field = new QLineEdit(parent);
        field->setStyleSheet(QStringLiteral("background:white; color:#233853; border:1px solid #eb7f24;"
            "border-radius:2px; padding:0 3px; font-size:%1px;").arg(index.column() == Comment ? 14 : 13));
        return field;
    }
    void updateEditorGeometry(QWidget* editor, const QStyleOptionViewItem& item, const QModelIndex& index) const override
    {
        // Qt also invokes this for the permanent subscription button.
        editor->setGeometry(index.column() == Source ? item.rect : field_rect(item.rect, index.column()));
    }
};

class TypeEditor final : public QStyledItemDelegate {
    using QStyledItemDelegate::QStyledItemDelegate;
    void paint(QPainter* painter, const QStyleOptionViewItem& item, const QModelIndex& index) const override
    {
        painter->save();
        auto rect = item.rect.adjusted(0, 0, -5, 0);
        if (item.state & QStyle::State_HasFocus) { painter->fillRect(rect, QColor("#fff0df")); }
        painter->setFont(item.font);
        painter->setPen(QColor(index.data(Qt::UserRole + 1).toBool() ? "#b45414" : "#253658"));
        painter->drawText(rect, Qt::AlignVCenter | Qt::AlignLeft,
                          item.fontMetrics.elidedText(index.data().toString(), Qt::ElideRight, rect.width()));
        painter->restore();
    }
    QWidget* createEditor(QWidget* parent, const QStyleOptionViewItem&, const QModelIndex&) const override
    {
        auto* type = new ConditionCombo(parent);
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
    const std::string prefix = integer ? "int" : "float";
    std::size_t suffix = 0;
    while (names.contains(prefix + std::to_string(suffix))) { ++suffix; }
    return prefix + std::to_string(suffix);
}

class ConditionTable final : public QAbstractTableModel {
public:
    ConditionTable(std::vector<ConditionRow> rows, ConditionSources sources, WriteConditions write, QLabel* error, QObject* parent)
        : QAbstractTableModel(parent), rows_(std::move(rows)), sources_(std::move(sources)), write_(std::move(write)), error_(error) {}

    int rowCount(const QModelIndex& parent = {}) const override { return parent.isValid() ? 0 : static_cast<int>(rows_.size()); }
    int columnCount(const QModelIndex& parent = {}) const override { return parent.isValid() ? 0 : ColumnCount; }
    QVariant headerData(int column, Qt::Orientation orientation, int role) const override
    {
        if (orientation != Qt::Horizontal || role != Qt::DisplayRole) { return QAbstractTableModel::headerData(column, orientation, role); }
        static const QStringList labels{tr("名称"), tr("注释"), tr("条件"), tr("有效值范围")};
        return labels.value(column);
    }
    QVariant data(const QModelIndex& index, int role) const override
    {
        if (!index.isValid()) { return {}; }
        const auto& row = rows_.at(index.row());
        if (role == Qt::UserRole) { return QString::fromUtf8(row.id.text()); }
        if (role == Qt::UserRole + 1) { return invalid_ == QString::fromUtf8(row.id.text()); }
        if (role == Qt::ForegroundRole && invalid_ == QString::fromUtf8(row.id.text())) { return QColor("#d53535"); }
        if (role != Qt::DisplayRole && role != Qt::EditRole && role != Qt::ToolTipRole) { return {}; }
        switch (index.column()) {
        case Name: {
            const auto type = std::holds_alternative<core::IntegerRange>(row.range) ? QStringLiteral("int") : QStringLiteral("float");
            if (role == Qt::EditRole) { return type; }
            if (role == Qt::ToolTipRole) { return tr("双击更改类型，清除本行的三处订阅并重置为 [0, 1]。"); }
            return QString::fromStdString(row.name);
        }
        case Comment: return QString::fromStdString(row.comment);
        case Dash: return QStringLiteral("—");
        case Source:
        case Minimum:
        case Maximum: {
            const auto id = index.column() == Minimum ? minimum_input(row.id) :
                index.column() == Maximum ? maximum_input(row.id) : row.id;
            if (auto found = sources_.find(id); found != sources_.end()) {
                return role == Qt::ToolTipRole ? found->second.tooltip : found->second.label;
            }
            if (index.column() == Source) { return tr("请选择"); }
            return std::visit([&](const auto& range) {
                const auto limit = index.column() == Minimum ? range.minimum : range.maximum;
                if constexpr (std::is_integral_v<decltype(range.minimum)>) { return QString::number(limit); }
                else { return QString::number(limit, 'g', QLocale::FloatingPointShortest); }
            }, row.range);
        }
        default: return {};
        }
    }
    Qt::ItemFlags flags(const QModelIndex& index) const override
    {
        auto flags = QAbstractTableModel::flags(index);
        if (!index.isValid()) { return flags; }
        const auto& id = rows_.at(index.row()).id;
        if (index.column() == Name || index.column() == Comment ||
            (index.column() == Minimum && !sources_.contains(minimum_input(id))) ||
            (index.column() == Maximum && !sources_.contains(maximum_input(id)))) {
            flags |= Qt::ItemIsEditable;
        }
        return flags;
    }
    bool setData(const QModelIndex& index, const QVariant& value, int role) override
    {
        if (role != Qt::EditRole || !(flags(index) & Qt::ItemIsEditable)) { return false; }
        if (value.toString() == data(index, Qt::EditRole).toString()) {
            if (invalid_ == index.data(Qt::UserRole).toString()) {
                error_->setProperty("invalidEntry", false);
                error_->clear();
                mark({});
            }
            return true;
        }
        auto next = rows_;
        auto& row = next.at(index.row());
        std::optional<core::InputId> clear_binding;
        if (index.column() == Name) {
            const bool integer = value.toString() == QStringLiteral("int");
            if (!integer && value.toString() != QStringLiteral("float")) { return false; }
            row.name = available_name(rows_, integer);
            if (integer) { row.range = core::IntegerRange{0, 1}; }
            else { row.range = core::RealRange{0, 1}; }
            clear_binding = row.id;
        } else if (index.column() == Comment) {
            row.comment = value.toString().toStdString();
        } else {
            bool valid = false;
            std::visit([&](auto& range) {
                auto& limit = index.column() == Minimum ? range.minimum : range.maximum;
                if constexpr (std::is_integral_v<decltype(range.minimum)>) { limit = value.toString().toLongLong(&valid); }
                else {
                    static const QRegularExpression decimal(QStringLiteral(R"(^[+-]?(?:\d+(?:\.\d{0,3})?|\.\d{1,3})$)"));
                    limit = value.toString().toDouble(&valid);
                    valid = valid && std::isfinite(limit) && decimal.match(value.toString().trimmed()).hasMatch();
                }
            }, row.range);
            if (!valid) {
                invalid_ = QString::fromUtf8(row.id.text());
                error_->setProperty("invalidEntry", true);
                error_->setText(QString::fromStdString(row.name) + (std::holds_alternative<core::IntegerRange>(row.range)
                    ? tr(" 请输入 64 位整数。") : tr(" 请输入最多三位小数。")));
                error_->show();
                emit dataChanged(this->index(index.row(), Name), this->index(index.row(), Maximum));
                return false;
            }
        }
        if (!write_(next, clear_binding)) { return false; }
        rows_ = std::move(next);
        invalid_.clear();
        error_->setProperty("invalidEntry", false);
        error_->clear();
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
        ConditionRow row{std::get<core::InputId>(id), available_name(rows_, integer), {}, core::IntegerRange{0, 1}};
        if (!integer) { row.range = core::RealRange{0, 1}; }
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
    void mark(const QString& id)
    {
        invalid_ = id;
        if (rowCount()) { emit dataChanged(index(0, Name), index(rowCount() - 1, Maximum)); }
    }

private:
    std::vector<ConditionRow> rows_;
    ConditionSources sources_;
    QString invalid_;
    WriteConditions write_;
    QLabel* error_;
};

} // namespace

void condition_settings(QVBoxLayout& page, std::vector<ConditionRow> rows, ConditionSources sources, bool any,
    const std::function<void(bool)>& set_mode, const WriteConditions& write,
    const std::function<void(core::InputId, const QString&)>& subscribe, QLabel* error)
{
    auto* group = page.parentWidget();
    page.setContentsMargins(14, 18, 13, 15);
    page.setSpacing(0);
    auto* title = new QLabel(QObject::tr("判断方式"), group);
    title->setFixedHeight(22);
    title->setIndent(11);
    title->setStyleSheet("color:#2f333a; font-size:14px; font-weight:bold;");
    page.addWidget(title);
    page.addSpacing(9);
    auto* form = new QHBoxLayout;
    form->setContentsMargins(30, 0, 0, 11);
    form->setSpacing(9);
    auto* mode = new ConditionCombo(group);
    mode->setObjectName("conditionMode");
    mode->setFixedSize(192, 32);
    mode->addItems({QObject::tr("全部"), QObject::tr("任意")});
    mode->setCurrentIndex(any ? 1 : 0);
    auto* explanation = new QLabel(any ? QObject::tr("任一条件符合，判断结果为 OK")
                                       : QObject::tr("全部条件符合，判断结果为 OK"), group);
    explanation->setWordWrap(true);
    explanation->setStyleSheet("color:#59616b; font-size:13px;");
    form->addWidget(mode);
    form->addWidget(explanation, 1);
    page.addLayout(form);
    QObject::connect(mode, &QComboBox::currentIndexChanged, mode, [set_mode](int i) { set_mode(i == 1); });
    auto* line = new QFrame(group);
    line->setFixedHeight(1);
    line->setStyleSheet("background:#d8dbde;");
    page.addWidget(line);
    page.addSpacing(10);
    auto* table = new ConditionView(group);
    table->setObjectName("conditionTable");
    table->setAccessibleName(QObject::tr("判断条件"));

    if (!error) {
        error = new QLabel(group);
        error->setTextFormat(Qt::PlainText);
        page.addWidget(error);
    }
    auto* model = new ConditionTable(std::move(rows), std::move(sources), write, error, table);
    table->setModel(model);
    table->setItemDelegateForColumn(Name, new TypeEditor(table));
    auto* values = new ValueEditor(table);
    for (auto column : {Comment, Source, Minimum, Maximum, Dash}) {
        table->setItemDelegateForColumn(column, values);
    }
    table->setSelectionMode(QAbstractItemView::SingleSelection);
    table->setEditTriggers(QAbstractItemView::DoubleClicked | QAbstractItemView::EditKeyPressed | QAbstractItemView::AnyKeyPressed);
    table->setShowGrid(false);
    table->setFrameShape(QFrame::NoFrame);
    table->setStyleSheet(R"(
        QTableView { background:transparent; color:#253658; selection-color:#253658; selection-background-color:transparent; font-size:14px; }
        QHeaderView { background:transparent; font-size:13px; }
        QHeaderView::section { background:transparent; color:#4e545c; border:0; padding:0; }
        QPushButton { margin:1px 0px 2px 0px; padding:0; border:1px solid #c6cad0; border-radius:2px; background:#f8f8f9; }
        QPushButton#conditionHighLink { margin-right:5px; }
        QPushButton[linked=true] { background:#ffefe1; border-color:#dfa475; }
        QPushButton:hover { background:#fff6ec; border-color:#e6a65b; }
        QPushButton#conditionSubscribe, QPushButton#conditionRemove { border:none; background:transparent; }
        QPushButton#conditionSubscribe { margin-right:5px; }
        QPushButton#conditionSubscribe:hover { border:1px solid #e6a65b; }
        QPushButton#conditionRemove:hover { background:#ffe3d1; }
    )");
    table->setTabKeyNavigation(false);
    table->verticalHeader()->hide();
    table->verticalHeader()->setDefaultSectionSize(35);
    auto* header = table->horizontalHeader();
    header->setFixedHeight(32);
    header->setHighlightSections(false);
    header->setSectionsClickable(false);
    header->setMinimumSectionSize(8);
    header->setSectionResizeMode(QHeaderView::Fixed);
    header->setDefaultAlignment(Qt::AlignLeft | Qt::AlignVCenter);
    const int order[]{Name, Comment, Source, Minimum, LowLink, Dash, Maximum, HighLink, Remove};
    int position = 0;
    for (auto column : order) { header->moveSection(header->visualIndex(column), position++); }
    table->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    table->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    table->setFixedHeight(32 + model->rowCount() * 35);
    if (model->rowCount()) { table->setCurrentIndex(model->index(0, 0)); }
    page.addWidget(table);
    const auto link = prototype_icon("Link2", QColor("#bf845b"));
    const auto cross = prototype_icon("CircleX", QColor("#94999e"));
    for (int i = 0; i < model->rowCount(); ++i) {
        const auto id = model->input(i);
        const auto button = [&](int column, const char* object, const QString& label) {
            auto* control = new QPushButton(table);
            control->setObjectName(object);
            control->setAutoDefault(false);
            control->setToolTip(label);
            control->setAccessibleName(model->index(i, Name).data().toString() + " " + label);
            table->setIndexWidget(model->index(i, column), control);
            return control;
        };
        for (const auto column : {Source, LowLink, HighLink}) {
            auto* bind = button(column, column == Source ? "conditionSubscribe" :
                column == LowLink ? "conditionLowLink" : "conditionHighLink",
                column == Source ? QObject::tr("订阅条件") : column == LowLink ? QObject::tr("订阅下限") : QObject::tr("订阅上限"));
            const auto field = model->index(i, column == Source ? Source : column == LowLink ? Minimum : Maximum);
            if (column != Source) {
                bind->setIcon(link);
                bind->setIconSize({16, 16});
                bind->setProperty("linked", !(field.flags() & Qt::ItemIsEditable));
            }
            if (!(field.flags() & Qt::ItemIsEditable)) { bind->setToolTip(field.data(Qt::ToolTipRole).toString()); }
            QObject::connect(bind, &QPushButton::clicked, table, [=] {
                table->setCurrentIndex(field);
                subscribe(column == Source ? id : column == LowLink ? minimum_input(id) : maximum_input(id),
                          model->index(i, Name).data().toString());
            });
        }
        auto* remove = button(Remove, "conditionRemove", QObject::tr("删除条件"));
        remove->setIcon(cross);
        remove->setIconSize({16, 16});
        QObject::connect(remove, &QPushButton::clicked, table, [=] { model->remove(model->index(i, Name)); });
    }
    QObject::connect(table, &QTableView::clicked, table, [table](const QModelIndex& index) {
        if (index.column() != Name && (index.flags() & Qt::ItemIsEditable)) { table->edit(index); }
    });
    page.addSpacing(8);
    auto* actions = new QHBoxLayout;
    actions->setSpacing(12);
    auto* type = new ConditionCombo(group);
    type->setObjectName("conditionType");
    type->setFixedSize(78, 32);
    type->setAccessibleName(QObject::tr("新条件类型"));
    type->addItems({QStringLiteral("int"), QStringLiteral("float")});
    type->setCurrentText(QStringLiteral("float"));
    actions->addWidget(type);
    auto* add = new QPushButton(group);
    add->setIcon(prototype_icon("Plus", QColor("#626870")));
    add->setIconSize({16, 16});
    add->setStyleSheet("QPushButton { border:1px solid #c6cad0; border-radius:2px; background:#fafafa; padding:0; }"
                       "QPushButton:hover { background:#fff6ec; border-color:#e6a65b; }");
    add->setAccessibleName(QObject::tr("添加条件"));
    add->setObjectName("conditionAdd");
    add->setAutoDefault(false);
    add->setFixedSize(23, 21);
    actions->addWidget(add);
    QObject::connect(add, &QPushButton::clicked, model, [model, type] { model->add(type->currentIndex() == 0); });
    actions->addStretch();
    page.addLayout(actions);
    page.addStretch(1);
}

void mark_condition_error(QTableView& table, const QString& id)
{
    if (auto* model = dynamic_cast<ConditionTable*>(table.model())) {
        for (int i = 0; i < model->rowCount(); ++i) {
            const auto& row = model->input(i);
            if (id == QString::fromUtf8(minimum_input(row).text()) || id == QString::fromUtf8(maximum_input(row).text())) {
                model->mark(QString::fromUtf8(row.text()));
                return;
            }
        }
        model->mark(id);
    }
}

bool select_condition(QTableView& table, const QString& id, int column)
{
    auto* model = table.model();
    for (int i = 0; i < model->rowCount(); ++i) {
        const auto index = model->index(i, column);
        const auto key = index.data(Qt::UserRole).toString();
        const bool low = id == key + ".minimum";
        const bool high = id == key + ".maximum";
        if (key == id || low || high) {
            table.setCurrentIndex(model->index(i, low ? Minimum : high ? Maximum : column));
            table.scrollTo(index);
            return true;
        }
    }
    return false;
}

} // namespace visionpro::ui
