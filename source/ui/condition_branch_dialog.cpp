#include "condition_branch_dialog.hpp"
#include "control_scene.hpp"
#include "image_source_fields.hpp"
#include "prototype_icons.hpp"

#include <QAction>
#include <QComboBox>
#include <QGridLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QLocale>
#include <QMouseEvent>
#include <QPainter>
#include <QPushButton>
#include <QScopedValueRollback>
#include <QScreen>
#include <QScrollArea>
#include <QScrollBar>
#include <QToolTip>
#include <QUndoStack>
#include <QUuid>
#include <QVBoxLayout>
#include <QWindow>
#include <cmath>

namespace visionpro::ui {
using namespace core;
using namespace workflow;
namespace {
namespace branch = tools::condition_branch;

class Title final : public QWidget {
public:
    using QWidget::QWidget;
    void mousePressEvent(QMouseEvent* event) override
    {
        if (event->button() == Qt::LeftButton) { window()->windowHandle()->startSystemMove(); }
    }
};

class Choice final : public QComboBox {
public:
    Choice(QWidget* parent, const char* name, const QString& label) : QComboBox(parent)
    {
        setObjectName(name);
        setAccessibleName(label);
        setFixedHeight(30);
        setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
    }
    void paintEvent(QPaintEvent* event) override
    {
        QComboBox::paintEvent(event);
        QPainter painter(this);
        painter.setPen(Qt::NoPen);
        painter.setBrush(QColor("#c6a48b"));
        painter.drawPolygon(QPolygon{{width() - 9, 27}, {width() - 3, 21}, {width() - 3, 27}});
    }
};

QString limit_text(const branch::Row& row, bool low)
{
    if (const auto* range = std::get_if<IntegerRange>(&row.range)) {
        return QString::number(low ? range->minimum : range->maximum);
    }
    const auto range = std::get<RealRange>(row.range);
    return QString::number(low ? range.minimum : range.maximum, 'g', QLocale::FloatingPointShortest);
}

void check_order(QWidget* parent, const branch::Row& row)
{
    const bool inverted = std::visit([](auto range) { return range.minimum > range.maximum; }, row.range);
    for (auto* limit : parent->findChildren<QLineEdit*>()) {
        limit->setStyleSheet(inverted ? "border:1px solid #bd4024;" : "");
        limit->setToolTip(inverted ? QObject::tr("下限不能大于上限") : limit->text());
    }
}
} // namespace

ConditionBranchDialog::ConditionBranchDialog(QWidget* owner, ControlGraphModel& model, ControlScene& scene,
    NodeTarget target, bool editable, Sources sources, Subscribe subscribe)
    : QDialog(owner, Qt::Dialog | Qt::FramelessWindowHint), model_(model), scene_(scene), target_(target),
      sources_(std::move(sources)), subscribe_(std::move(subscribe))
{
    setAttribute(Qt::WA_DeleteOnClose);
    setObjectName("propertiesDialog");
    setFixedWidth(728);
    auto font = this->font();
    font.setFamilies({QStringLiteral("Segoe UI"), QStringLiteral("Microsoft YaHei UI")});
    font.setPixelSize(13);
    setFont(font);
    setStyleSheet(R"(
        #propertiesDialog, #branchForm { background:#f2f3f5; }
        #branchTitle { background:#262628; border-top:2px solid #dc4437; }
        #branchTitle QLabel { color:white; font-size:14px; font-weight:bold; }
        #branchTitle QPushButton, #conditionRemove { border:0; background:transparent; }
        #branchTitle QPushButton:hover { background:#bb342d; }
        #branchForm QLabel { color:#505961; }
        #branchForm #branchName { color:#1c3a68; }
        #branchForm QComboBox, #branchForm QLineEdit, #conditionSubscribe, #conditionAdd {
            border:1px solid #c8cbd0; border-radius:3px; color:#273f61; background:white; padding:0 5px; }
        #branchForm QComboBox { color:#414751; }
        #branchForm QComboBox::drop-down { border:0; width:10px; }
        #branchForm QComboBox::down-arrow { image:none; }
        #branchForm QComboBox QAbstractItemView { background:white; color:#34393f;
            selection-background-color:#ffebd8; selection-color:#34393f; }
        #conditionSubscribe { text-align:left; color:#5f6369; background:#f4f5f7; padding:0 4px; }
        #branchForm QComboBox:focus, #branchForm QComboBox:hover, #branchForm QLineEdit:focus,
        #conditionSubscribe:hover, #conditionSubscribe:focus, #conditionAdd:focus, #conditionAdd:hover { border-color:#cb7331; }
        #conditionRemove:hover, #conditionRemove:focus { background:#ffe3d1; }
    )");
    auto* body = new QVBoxLayout(this);
    body->setSpacing(0);
    body->setContentsMargins(0, 0, 0, 0);
    auto* bar = new Title(this);
    bar->setObjectName("branchTitle");
    bar->setFixedHeight(36);
    auto* header = new QHBoxLayout(bar);
    header->setContentsMargins(10, 2, 0, 0);
    auto* title = new QLabel(bar);
    title->setTextFormat(Qt::PlainText);
    title->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    header->addWidget(title, 1);
    connect(this, &QDialog::windowTitleChanged, title, &QLabel::setText);
    auto* close = new QPushButton(bar);
    close->setAutoDefault(false);
    close->setObjectName("conditionClose");
    close->setAccessibleName(tr("关闭"));
    close->setFixedSize(36, 32);
    close->setIcon(prototype_icon("X", Qt::white));
    close->setIconSize({18, 18});
    connect(close, &QPushButton::clicked, this, &QDialog::accept);
    header->addWidget(close);
    body->addWidget(bar);
    scroll_ = new QScrollArea(this);
    scroll_->setEnabled(editable);
    scroll_->setFrameShape(QFrame::NoFrame);
    scroll_->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    scroll_->setWidgetResizable(true);
    body->addWidget(scroll_);
    auto& history = scene.undoStack();
    auto* undo = history.createUndoAction(scroll_);
    auto* redo = history.createRedoAction(scroll_);
    undo->setShortcut(QKeySequence::Undo);
    redo->setShortcut(QKeySequence::Redo);
    scroll_->addActions({undo, redo});
    connect(&history, &QUndoStack::indexChanged, this, [this] { if (!updating_) { refresh(); } });
    refresh();
}

void ConditionBranchDialog::done(int result)
{
    if (auto* field = focusWidget()) { field->clearFocus(); }
    disconnect(&scene_.undoStack(), nullptr, this, nullptr);
    QDialog::done(result);
}

void ConditionBranchDialog::write(std::vector<Row> next, std::optional<InputId> removed)
{
    // Keep editors alive across focus changes between adjacent numeric cells.
    const bool rebuild = next.size() != rows_.size();
    const QScopedValueRollback guard(updating_, true);
    if (scene_.edit_draft(tr("编辑条件分支"), [&](Solution& draft) -> Result<std::monostate> {
        auto flow = std::ranges::find(draft.workflows, target_.workflow, &Workflow::id);
        if (flow == draft.workflows.end()) { return Diagnostic{ErrorCode::UnknownTarget, Severity::Error, {}, "流程已移除。"}; }
        auto node = std::ranges::find(flow->nodes, target_.node, &Node::id);
        if (node == flow->nodes.end()) { return Diagnostic{ErrorCode::UnknownTarget, Severity::Error, {}, "条件分支已移除。"}; }
        auto value = branch::encode_rows(next);
        if (const auto* issue = std::get_if<Diagnostic>(&value)) { return *issue; }
        set_source_value(*node, "rows", std::get<ConfigValue>(std::move(value)));
        if (removed) { std::erase_if(node->bindings, [&](const Binding& b) { return b.target == BindingTarget{*removed}; }); }
        return std::monostate{};
    })) {
        rows_ = std::move(next);
        if (!rebuild) { return; }
    }
    refresh();
}

void ConditionBranchDialog::add()
{
    auto next = rows_;
    const std::string prefix = integer_ ? "int" : "float";
    int suffix = 0;
    while (std::ranges::find(rows_, prefix + std::to_string(suffix), &Row::name) != rows_.end()) { ++suffix; }
    const auto id = source_key<InputId>("condition_" + QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString());
    Row row{id, prefix + std::to_string(suffix), IntegerRange{0, 1}, true, {}};
    if (!integer_) { row.range = RealRange{0, 1}; }
    next.push_back(std::move(row));
    write(std::move(next));
    scroll_->verticalScrollBar()->setValue(scroll_->verticalScrollBar()->maximum());
}

void ConditionBranchDialog::refresh()
{
    const QScopedValueRollback guard(updating_, true);
    const auto* flow = find_workflow(model_.draft(), target_.workflow);
    const auto* node = flow ? find_node(*flow, target_.node) : nullptr;
    if (!is_condition_branch(node)) { reject(); return; }
    setWindowTitle(QStringLiteral("%1 %2").arg(1 + (node - flow->nodes.data())).arg(QString::fromStdString(node->name)));
    const auto previous = scroll_->verticalScrollBar()->value();
    if (auto* old = scroll_->takeWidget()) { old->hide(); old->deleteLater(); }
    auto* form = new QWidget;
    form->setObjectName("branchForm");
    auto* grid = new QGridLayout(form);
    grid->setContentsMargins(14, 10, 13, 9);
    grid->setHorizontalSpacing(10);
    grid->setVerticalSpacing(6);
    rows_.clear();
    if (const auto* value = source_value(*node, "rows")) {
        auto decoded = branch::decode_rows(*value);
        if (const auto* error = std::get_if<Diagnostic>(&decoded)) {
            grid->addWidget(new QLabel(QString::fromStdString(error->message), form), 0, 0);
            scroll_->setWidget(form);
            return;
        }
        rows_ = std::get<std::vector<Row>>(std::move(decoded));
    }
    const auto sources = sources_(*flow, *node);
    std::vector<std::pair<ControlOutputId, QString>> targets;
    for (const auto& link : flow->control_links) {
        if (link.source != node->id || !link.output || link.output == node->execution_policy.error_output) { continue; }
        if (const auto* destination = find_node(*flow, link.target)) {
            targets.emplace_back(*link.output, QString::number(1 + (destination - flow->nodes.data())));
        }
    }
    const QStringList labels{tr("名称"), tr("条件"), tr("有效值范围"), tr("判断"), tr("执行模块ID"), tr("操作")};
    const int widths[]{55, 141, 270, 64, 78, 36};
    for (int j = 0; j < labels.size(); ++j) {
        grid->setColumnStretch(j, widths[j]);
        grid->addWidget(new QLabel(labels[j], form), 0, j, j == 5 ? Qt::AlignCenter : Qt::AlignLeft);
    }
    int y = 1;
    for (std::size_t i = 0; i < rows_.size(); ++i, ++y) {
        const auto& row = rows_[i];
        const auto name = QString::fromStdString(row.name);
        auto* label = new QLabel(form);
        label->setTextFormat(Qt::PlainText);
        label->setText(label->fontMetrics().elidedText(name, Qt::ElideRight, 54));
        label->setToolTip(name);
        label->setObjectName("branchName");
        grid->addWidget(label, y, 0);
        auto* link = new QPushButton(form);
        link->setObjectName("conditionSubscribe");
        link->setProperty("inputId", QString::fromUtf8(row.id.text()));
        link->setProperty("row", static_cast<qulonglong>(i));
        link->setAutoDefault(false);
        link->setLayoutDirection(Qt::RightToLeft);
        link->setIcon(prototype_icon("Link2", QColor("#b47849")));
        link->setIconSize({15, 15});
        link->setFixedHeight(30);
        link->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
        const auto source = sources.find(row.id);
        const auto full = source == sources.end() ? tr("请选择") : source->second.label;
        link->setText(link->fontMetrics().elidedText(full, Qt::ElideRight, 96).replace("&", "&&"));
        link->setToolTip(source == sources.end() ? tr("订阅条件") : source->second.tooltip);
        link->setAccessibleName(name + " " + tr("订阅条件") + " " + full);
        connect(link, &QPushButton::clicked, this, [this, id = row.id, name, choose = subscribe_] { choose(this, id, name); });
        grid->addWidget(link, y, 1);
        auto* bounds = new QWidget(form);
        auto* pair = new QHBoxLayout(bounds);
        pair->setContentsMargins(0, 0, 0, 0);
        pair->setSpacing(5);
        for (bool low : {true, false}) {
            if (!low) { pair->addWidget(new QLabel(QStringLiteral("—"), bounds)); }
            auto* limit = new QLineEdit(limit_text(row, low), bounds);
            limit->setObjectName(low ? "branchMinimum" : "branchMaximum");
            limit->setAccessibleName(name + " " + (low ? tr("范围下限") : tr("范围上限")));
            limit->setFixedHeight(30);
            pair->addWidget(limit, 1);
            connect(limit, &QLineEdit::editingFinished, this, [this, limit, i, low, bounds] {
                if (updating_ || !scroll_->isAncestorOf(limit) || limit->text() == limit_text(rows_[i], low)) { return; }
                auto next = rows_;
                bool valid = false;
                if (auto* range = std::get_if<IntegerRange>(&next[i].range)) {
                    (low ? range->minimum : range->maximum) = limit->text().toLongLong(&valid);
                } else {
                    auto& real = std::get<RealRange>(next[i].range);
                    auto& value = low ? real.minimum : real.maximum;
                    value = limit->text().toDouble(&valid);
                    valid = valid && std::isfinite(value);
                }
                if (valid) { write(std::move(next)); }
                else {
                    const auto hint = std::holds_alternative<IntegerRange>(rows_[i].range)
                        ? tr("请输入 64 位整数。") : tr("请输入有限浮点数。");
                    QToolTip::showText(limit->mapToGlobal(limit->rect().bottomLeft()), hint, limit);
                }
                limit->setText(limit_text(rows_[i], low));
                check_order(bounds, rows_[i]);
            });
        }
        check_order(bounds, row);
        grid->addWidget(bounds, y, 2);
        auto* judge = new Choice(form, "branchJudge", name + " " + labels[3]);
        judge->addItems({"OK", "NG"});
        judge->setCurrentIndex(row.on_ok ? 0 : 1);
        connect(judge, &QComboBox::currentIndexChanged, this, [this, i](int index) {
            auto next = rows_;
            next[i].on_ok = index == 0;
            write(std::move(next));
        });
        grid->addWidget(judge, y, 3);
        auto* target = new Choice(form, "branchTarget", name + " " + labels[4]);
        target->setPlaceholderText(row.outlet || targets.empty() ? tr("未连接") : tr("请选择"));
        int current = -1;
        for (const auto& [outlet, number] : targets) {
            if (row.outlet == outlet) { current = target->count(); }
            target->addItem(number, QString::fromUtf8(outlet.text()));
        }
        target->setCurrentIndex(current);
        target->setEnabled(!targets.empty());
        connect(target, &QComboBox::currentIndexChanged, this, [this, i, target](int index) {
            if (index < 0) { return; }
            auto next = rows_;
            next[i].outlet = source_key<ControlOutputId>(target->itemData(index).toString().toStdString());
            write(std::move(next));
        });
        grid->addWidget(target, y, 4);
        auto* remove = new QPushButton(form);
        remove->setObjectName("conditionRemove");
        remove->setAutoDefault(false);
        remove->setAccessibleName(tr("删除 %1").arg(name));
        remove->setToolTip(remove->accessibleName());
        remove->setIcon(prototype_icon("CircleX", QColor("#84898e")));
        remove->setIconSize({17, 17});
        remove->setFixedSize(24, 24);
        connect(remove, &QPushButton::clicked, this, [this, i] {
            auto next = rows_;
            const auto removed = next[i].id;
            next.erase(next.begin() + i);
            write(std::move(next), removed);
        });
        grid->addWidget(remove, y, 5, Qt::AlignCenter);
    }
    auto* actions = new QHBoxLayout;
    actions->setSpacing(12);
    auto* type = new Choice(form, "conditionType", tr("新条件类型"));
    type->addItems({"int", "float"});
    type->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
    type->setFixedWidth(69);
    type->setCurrentIndex(integer_ ? 0 : 1);
    connect(type, &QComboBox::currentIndexChanged, this, [this](int index) { integer_ = index == 0; });
    actions->addWidget(type);
    auto* plus = new QPushButton(form);
    plus->setIcon(prototype_icon("Plus", QColor("#65696e")));
    plus->setIconSize({14, 14});
    plus->setFixedSize(22, 22);
    plus->setObjectName("conditionAdd");
    plus->setAutoDefault(false);
    plus->setAccessibleName(tr("添加规则"));
    plus->setToolTip(plus->accessibleName());
    connect(plus, &QPushButton::clicked, this, &ConditionBranchDialog::add);
    actions->addWidget(plus);
    actions->addStretch();
    grid->addLayout(actions, y, 0, 1, 6);
    scroll_->setWidget(form);
    // Measure after the scroll area has supplied the dialog font and stylesheet.
    form->ensurePolished();
    grid->activate();
    const int height = std::max(grid->minimumSize().height(), grid->sizeHint().height());
    setFixedHeight(36 + std::min(height, screen()->availableGeometry().height() * 2 / 3));
    scroll_->verticalScrollBar()->setValue(previous);
}
} // namespace visionpro::ui
