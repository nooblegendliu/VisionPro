#include "condition_dialog.hpp"
#include "condition_editor.hpp"
#include "branch_editor.hpp"
#include "prototype_icons.hpp"
#include "image_source_fields.hpp"
#include <visionpro/workflow/validation.hpp>
#include <QAction>
#include <QApplication>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QRadioButton>
#include <QTreeWidget>
#include <QMessageBox>
#include <QMouseEvent>
#include <QPushButton>
#include <QPointer>
#include <QScopeGuard>
#include <QScrollArea>
#include <QShortcut>
#include <QSizeGrip>
#include <QTabBar>
#include <QTableView>
#include <QUndoStack>
#include <QWindow>
#include <algorithm>

namespace visionpro::ui {
using namespace core;
using namespace workflow;
namespace {

QFont condition_font(int size)
{
    QFont font;
    font.setFamilies({QStringLiteral("Segoe UI"), QStringLiteral("Microsoft YaHei"), QStringLiteral("Microsoft YaHei UI")});
    font.setPixelSize(size);
    return font;
}

class TitleBar final : public QWidget {
public:
    using QWidget::QWidget;
    void maximize() { window()->isMaximized() ? window()->showNormal() : window()->showMaximized(); }
protected:
    void mousePressEvent(QMouseEvent* event) override
    {
        if (event->button() == Qt::LeftButton) { window()->windowHandle()->startSystemMove(); }
    }
    void mouseDoubleClickEvent(QMouseEvent* event) override
    {
        if (event->button() == Qt::LeftButton) { maximize(); }
    }
};

void apply_condition(const Solution& staged, Solution& destination, NodeTarget target)
{
    const auto* source = find_node(*find_workflow(staged, target.workflow), target.node);
    auto flow = std::ranges::find(destination.workflows, target.workflow, &Workflow::id);
    auto node = std::ranges::find(flow->nodes, target.node, &Node::id);
    node->bindings = source->bindings;
    // The canvas, title and variable mappings may have changed while the form was open.
    if (const auto* configured = find_placement(staged, target.workflow, target.node)) {
        auto layout = std::ranges::find(destination.layouts, target.workflow, &WorkflowLayout::workflow);
        if (layout == destination.layouts.end()) {
            destination.layouts.push_back({target.workflow, {}});
            layout = std::prev(destination.layouts.end());
        }
        auto item = std::ranges::find(layout->nodes, target.node, &NodePlacement::node);
        if (item != layout->nodes.end()) { item->display = configured->display; }
        else { layout->nodes.push_back(*configured); }
    }
}
} // namespace

std::optional<TypedSource> ConditionPicker::choose(QWidget* parent, const SourceChoices& choices,
    const BindingSource* current, const CheckSource& validate, const PickIndex& pick_index)
{
    // The document or its property window can close while exec() processes events.
    QPointer<QDialog> picker = new QDialog(parent, Qt::Dialog | Qt::FramelessWindowHint);
    const auto cleanup = qScopeGuard([&] { delete picker.data(); });
    auto& dialog = *picker;
    if (auto* owner = qobject_cast<QDialog*>(parent->window())) {
        QObject::connect(owner, &QDialog::finished, &dialog, &QDialog::reject);
    }
    dialog.setObjectName("conditionPicker");
    dialog.setWindowTitle(title);
    dialog.setFont(condition_font(13));
    dialog.setFixedWidth(440);
    dialog.setStyleSheet(R"(
        #conditionPicker { background:#f4f5f6; color:#333841; }
        #pickerTitle { background:#26282c; border-top:2px solid #d54d30; }
        #pickerTitle QLabel, #pickerTitle QPushButton { color:#f5f6f7; border:none; background:transparent; font-weight:bold; }
        #pickerTitle QPushButton:hover { background:#cd3a31; }
        #conditionPicker QLineEdit { background:white; color:#333841; border:1px solid #c4c8ce; border-radius:3px; padding:0 7px; }
        #conditionPicker QLineEdit:hover { border-color:#eba262; }
        #conditionPicker #bindingSearch { selection-background-color:#ffe3c7; selection-color:#333841; }
        #pickerType { color:#96520e; font:bold 13px "Consolas"; }
        #bindingResultTree { border:1px solid #d0d4d9; background:white; color:#333841; outline:none;
                            selection-background-color:#fff3e5; selection-color:#333841; }
        #bindingResultTree::item { padding:0 12px 0 10px; }
        #bindingResultTree::item:selected, #bindingResultTree::item:hover { background:#fff3e5; color:#333841; }
        #bindingResultTree QHeaderView { background:#e4e6e9; }
        #bindingResultTree QHeaderView::section { background:#e4e6e9; padding:0 13px; border:0; border-bottom:1px solid #d0d4d9; color:#333841; }
        #conditionUnsubscribe { color:#333841; spacing:10px; }
        #conditionUnsubscribe::indicator, #bindingResultTree::indicator {
            width:13px; height:13px; border-radius:7px; border:1px solid #81858a; background:white; }
        #conditionUnsubscribe::indicator:checked, #bindingResultTree::indicator:checked {
            border-color:#b66315; background:qradialgradient(cx:0.5,cy:0.5,radius:0.5,fx:0.5,fy:0.5,
                stop:0 #ea750b,stop:0.55 #ea750b,stop:0.65 white,stop:1 white); }
        #pickerFooter { border-top:1px solid #dcdfe2; background:#ebedf0; }
        #pickerFooter QPushButton { background:qlineargradient(x1:0,y1:0,x2:0,y2:1,stop:0 white,stop:1 #f3f3f4);
            color:#282c32; border:1px solid #c9ccd2; border-radius:3px; }
        #pickerFooter QPushButton:hover { background:#fff5e9; border-color:#e39850; }
        #pickerFooter #confirmSource { background:#ea750b; color:white; border-color:#de6b05; }
        #pickerFooter #confirmSource:hover { background:#d76702; border-color:#c25f02; }
        #pickerFooter #confirmSource:disabled { background:#e4e5e8; color:#777d84; border-color:#c6c9ce; }
        #pickerWarning { color:#bc3829; font-size:12px; }
    )");
    auto* layout = new QVBoxLayout(&dialog);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);
    auto* bar = new TitleBar(&dialog);
    bar->setObjectName("pickerTitle");
    bar->setFixedHeight(35);
    auto* head = new QHBoxLayout(bar);
    head->setContentsMargins(12, 2, 3, 0);
    auto* label = new QLabel(title, bar);
    label->setTextFormat(Qt::PlainText);
    label->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    label->setToolTip(title);
    head->addWidget(label, 1);
    auto* close = new QPushButton(bar);
    close->setIcon(prototype_icon("X", Qt::white));
    close->setIconSize({18, 18});
    close->setAccessibleName(QObject::tr("关闭"));
    close->setAutoDefault(false);
    close->setFixedSize(32, 31);
    QObject::connect(close, &QPushButton::clicked, &dialog, &QDialog::reject);
    head->addWidget(close);
    layout->addWidget(bar);

    auto* body = new QVBoxLayout;
    body->setContentsMargins(21, 17, 21, 17);
    body->setSpacing(0);
    layout->addLayout(body, 1);
    auto* search_row = new QHBoxLayout;
    search_row->setSpacing(8);
    auto* icon = new QLabel(&dialog);
    icon->setPixmap(prototype_icon("Search", QColor("#333841")).pixmap(16));
    search_row->addWidget(icon);
    auto* search = new QLineEdit(&dialog);
    search->setFixedHeight(29);
    search->setAccessibleName(QObject::tr("搜索模块或结果"));
    search_row->addWidget(search, 1);
    auto* kind = new QLabel(type, &dialog);
    kind->setObjectName("pickerType");
    search_row->addWidget(kind);
    body->addLayout(search_row);
    body->addSpacing(10);

    auto* manual = new QRadioButton(direct, &dialog);
    manual->setAutoExclusive(false);
    manual->setObjectName("conditionUnsubscribe");
    manual->setFixedHeight(20);
    auto* footer = new QWidget(&dialog);
    footer->setObjectName("pickerFooter");
    footer->setFixedHeight(50);
    auto* buttons = new QHBoxLayout(footer);
    buttons->setContentsMargins(16, 11, 16, 10);
    buttons->setSpacing(9);
    auto* warning = new QLabel(footer);
    warning->setObjectName("pickerWarning");
    warning->setWordWrap(true);
    buttons->addWidget(warning, 1);
    auto* cancel = new QPushButton(QObject::tr("取消"), footer);
    cancel->setObjectName("cancelSource");
    cancel->setAutoDefault(false);
    auto* confirm = new QPushButton(QObject::tr("确定"), footer);
    confirm->setObjectName("confirmSource");
    confirm->setDefault(true);
    for (auto* button : {cancel, confirm}) {
        button->setFixedSize(75, 29);
        buttons->addWidget(button);
    }
    layout->addWidget(footer);

    std::optional<TypedSource> selection;
    if (!preview) { preview = [](const BindingSource&) { return QStringLiteral("—"); }; }
    auto* sources = binding_result_tree(&dialog, choices, validate, pick_index, current,
        [&](int row, const Selector& path, const DataType* value_type) {
            selection.reset();
            if (value_type && row >= 0) {
                manual->setChecked(false);
                warning->clear();
                selection = choices.at(row).second;
                std::visit([&](auto& source) {
                    if constexpr (requires { source.selector; }) { source.selector = path; }
                }, selection->source);
                selection->type = *value_type;
            }
            confirm->setEnabled(manual->isChecked() || selection.has_value());
        }, preview, search);
    body->addWidget(sources, 1);
    body->addSpacing(9);
    body->addWidget(manual);
    auto* tree = sources->findChild<QTreeWidget*>("bindingResultTree");
    if (!current) {
        manual->setChecked(true);
        confirm->setEnabled(true);
        if (choices.empty()) { warning->setText(QObject::tr("没有可订阅的同类型来源。")); }
    } else if (!selection && !std::holds_alternative<ConfigValue>(*current)) {
        warning->setText(QObject::tr("原订阅来源不可用，请重新选择。"));
    }
    QObject::connect(manual, &QRadioButton::clicked, &dialog, [&] {
        manual->setChecked(true);
        tree->setCurrentItem(nullptr);
        tree->clearSelection();
        warning->clear();
        confirm->setEnabled(true);
    });
    QObject::connect(tree, &QTreeWidget::itemDoubleClicked, &dialog, [&](QTreeWidgetItem* item) {
        if (item == tree->currentItem() && selection) { dialog.accept(); }
    });
    QObject::connect(cancel, &QPushButton::clicked, &dialog, &QDialog::reject);
    QObject::connect(confirm, &QPushButton::clicked, &dialog, &QDialog::accept);
    search->setFocus();
    if (dialog.exec() != QDialog::Accepted || !picker) { return {}; }
    cleared = manual->isChecked();
    return cleared ? std::nullopt : selection;
}

ConditionDialog::ConditionDialog(QWidget* parent, const Solution& draft, NodeTarget target,
    const ToolRegistry& registry, ControlScene& destination)
    : QDialog(parent, Qt::Dialog | Qt::FramelessWindowHint), target_(target),
      model_(draft, target.workflow, registry), scene_(model_), destination_(destination)
{
    setAttribute(Qt::WA_DeleteOnClose);
    setObjectName("propertiesDialog");
    const auto* flow = find_workflow(draft, target.workflow);
    const auto node = std::ranges::find(flow->nodes, target.node, &Node::id);
    branch_ = is_integer_branch(&*node);
    if (branch_) {
        setWindowModality(Qt::WindowModal);
        setFixedSize(380, 380);
    } else {
        setMinimumSize(508, 318);
        resize(694, 542);
    }
    setWindowTitle(QStringLiteral("%1 %2").arg(1 + (node - flow->nodes.begin())).arg(QString::fromStdString(node->name)));
    setStyleSheet(R"(
        QDialog#propertiesDialog { background:#f2f3f5; }
        #conditionTitle { background:#252525; border-top:2px solid #e14535; }
        #conditionTitle QLabel { color:#f5f6f7; font-size:14px; font-weight:bold; }
        #conditionTitle QPushButton { border:none; background:transparent; }
        #conditionTitle QPushButton:hover { background:#44474d; }
        #conditionTitle #conditionClose:hover { background:#cd3a31; }
        #conditionBar { background:#e7e8eb; border-top:1px solid #ced0d4; }
        #conditionBar QPushButton { background:#f0f1f3; border:1px solid #c3c6c9; color:#30343a; border-radius:2px; font-size:13px; }
        #conditionBar QPushButton:hover { background:#fff5e9; border-color:#e48435; }
        #conditionBar #conditionConfirm { background:white; border-color:#c8a57d; }
        #conditionBar #conditionContinuous:checked { background:#fff1dc; color:#a54e08; border-color:#f99d49; }
        #conditionBar QPushButton:disabled { color:#989da2; }
        #conditionError { color:#b12e27; }
    )");
    if (branch_) {
        setStyleSheet(styleSheet() + R"(
            #conditionBar { background:#e4e5e8; border-top:1px solid #dcdde2; }
            #conditionBar QPushButton, #conditionBar #conditionConfirm { color:#383f47; border:1px solid #bfc2c7;
                background:qlineargradient(x1:0,y1:0,x2:0,y2:1,stop:0 #f4f4f5,stop:1 #e1e2e5); }
            #conditionBar QPushButton:hover, #conditionBar #conditionConfirm:hover { border-color:#d47125; }
        )");
    }
    const auto font = condition_font(branch_ ? 13 : 14);
    setFont(font);
    auto* root = new QVBoxLayout(this);
    root->setSpacing(0);
    root->setContentsMargins(0, 0, 0, 0);
    auto* title = new TitleBar(this);
    title->setObjectName("conditionTitle");
    title->setFixedHeight(36);
    auto* head = new QHBoxLayout(title);
    head->setContentsMargins(12, 2, 3, 0);
    head->setSpacing(0);
    auto* name = new QLabel(windowTitle(), title);
    name->setTextFormat(Qt::PlainText);
    name->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Preferred);
    name->setToolTip(windowTitle());
    head->addWidget(name);
    const auto title_button = [&](const QString& icon, const QColor& color, int side, const QString& label) {
        auto* button = new QPushButton(title);
        button->setIcon(prototype_icon(icon, color));
        button->setIconSize({side, side});
        button->setAccessibleName(label);
        button->setToolTip(label);
        button->setAutoDefault(false);
        button->setFixedSize(32, 28);
        head->addWidget(button);
        return button;
    };
    if (branch_) {
        head->addStretch();
    } else {
        auto* help = title_button("CircleHelp", QColor("#ff8a17"), 16, tr("条件检测帮助"));
        help->setObjectName("conditionHelp");
        help->setFixedWidth(26);
        head->addStretch();
        auto* maximize = title_button("Square", QColor("#c7c9cc"), 14, tr("最大化或还原"));
        head->addSpacing(3);
        connect(maximize, &QPushButton::clicked, title, &TitleBar::maximize);
        connect(help, &QPushButton::clicked, this, [this] {
            QMessageBox::information(this, tr("条件检测"), tr("订阅条件值，设置或订阅上下限。两端均包含在有效范围内。\n"
                "双击名称切换类型。全部或任意条件通过时输出 OK 和 1，否则输出 NG 和 0。\n"
                "F5 执行当前模块，F6 连续执行或停止。确定后使用「保存方案」写入文件。"));
        });
    }
    auto* close = title_button("X", QColor("#f5f6f7"), 19, tr("关闭"));
    close->setObjectName("conditionClose");
    connect(close, &QPushButton::clicked, this, &QDialog::reject);
    root->addWidget(title);

    auto* bottom = new QWidget(this);
    bottom->setObjectName("conditionBar");
    bottom->setFixedHeight(43);
    auto* actions = new QHBoxLayout(bottom);
    actions->setContentsMargins(12, 8, branch_ ? 13 : 0, 7);
    actions->setSpacing(0);
    error_ = new QLabel(bottom);
    error_->setObjectName("conditionError");
    error_->setWordWrap(true);
    error_->setTextFormat(Qt::PlainText);
    error_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    auto small = font;
    small.setPixelSize(12);
    error_->setFont(small);
    actions->addWidget(error_, 1);
    auto* buttons = new QHBoxLayout;
    buttons->setSpacing(6);
    actions->addLayout(buttons);
    const auto action = [&](const QString& text, const char* object, auto slot) {
        auto* button = new QPushButton(text, bottom);
        button->setObjectName(object);
        button->setFixedSize(branch_ ? 58 : 65, 28);
        button->setAutoDefault(false);
        connect(button, &QPushButton::clicked, this, slot);
        buttons->addWidget(button);
        return button;
    };
    continuous_ = action(tr("连续执行"), "conditionContinuous", &ConditionDialog::toggle);
    continuous_->setFixedWidth(70);
    continuous_->setCheckable(true);
    once_ = action(tr("执行"), "conditionExecute", &ConditionDialog::run_once);
    action(tr("确定"), "conditionConfirm", &ConditionDialog::accept);
    inspector_ = new EditorInspector(model_, scene_, registry, this);
    inspector_->setObjectName("conditionForm");
    inspector_->setFont(font);
    auto* tabs = inspector_->findChild<QTabBar*>("moduleConfigTabs");
    tabs->parentWidget()->layout()->setSpacing(0);
    tabs->setFixedHeight(39);
    tabs->setStyleSheet(R"(
        QTabBar#moduleConfigTabs { background:white; border-bottom:1px solid #c6cbd0; font-size:14px; }
        #moduleConfigTabs::tab { background:white; padding:0px 18px; height:36px; color:#4c515a; border-bottom:2px solid transparent; }
        #moduleConfigTabs::tab:!selected:hover { background:#fff6ed; }
        #moduleConfigTabs::tab:selected { background:#fff1e4; color:#212429; border-color:#e8770b; font-weight:bold; }
    )");
    inspector_->pin(target);
    if (branch_) {
        // The input column stretches within the viewport. Only long target lists need scrolling.
        inspector_->findChild<QScrollArea*>()->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    }
    root->addWidget(inspector_, 1);
    root->addWidget(bottom);
    auto* grip = new QSizeGrip(bottom);
    grip->setFixedSize(12, 12);
    grip->setStyleSheet("background:transparent;");
    actions->addWidget(grip, 0, Qt::AlignBottom);
    grip->setVisible(!branch_);
    auto& history = scene_.undoStack();
    auto* undo = history.createUndoAction(this);
    auto* redo = history.createRedoAction(this);
    undo->setShortcut(QKeySequence::Undo);
    redo->setShortcut(QKeySequence::Redo);
    addActions({undo, redo});
    connect(&history, &QUndoStack::indexChanged, this, [this] {
        error_->setProperty("invalidEntry", false);
        error_->clear();
        if (preview) { preview(); }
    });
    connect(&scene_, &ControlScene::edit_failed, this, [this](const QString& text) { failure(text); });
    new QShortcut(QKeySequence(Qt::Key_F5), this, [this] { run_once(); });
    new QShortcut(QKeySequence(Qt::CTRL | Qt::Key_F5), this, [this] { run_once(); });
    new QShortcut(QKeySequence(Qt::Key_F6), this, [this] { toggle(); });
    timer_.setSingleShot(true);
    connect(&timer_, &QTimer::timeout, this, &ConditionDialog::run_once);
}

ConditionDialog::~ConditionDialog()
{
    // Clearing the scene's undo stack emits indexChanged during destruction.
    disconnect(&scene_.undoStack(), nullptr, this, nullptr);
    delete inspector_;
}

void ConditionDialog::failure(const QString& message, const QString& row)
{
    stop();
    pending_ = false;
    once_->setEnabled(true);
    error_->setText(message);
    error_->setToolTip(message);
    if (auto* table = inspector_->findChild<QTableView*>("conditionTable")) {
        mark_condition_error(*table, row);
        if (!row.isEmpty()) { inspector_->focus_condition(row); }
    }
}

bool ConditionDialog::prepare(Solution& draft)
{
    if (auto* current = focusWidget()) { current->clearFocus(); }
    if (error_->property("invalidEntry").toBool()) { return false; }
    const auto* flow = find_workflow(draft, target_.workflow);
    if (branch_) {
        auto* form = inspector_->findChild<BranchEditor*>();
        auto current = std::ranges::find(draft.workflows, target_.workflow, &Workflow::id);
        if (!form || !flow || !is_integer_branch(find_node(*flow, target_.node))) {
            failure(tr("找不到当前分支模块。"));
            return false;
        }
        auto node = std::ranges::find(current->nodes, target_.node, &Node::id);
        if (const auto error = form->apply(*node); !error.isEmpty()) { failure(error); return false; }
        const auto check = validate_edited_binding(draft, *flow, *node, source_key<InputId>("value"), model_.tool_registry().descriptors());
        if (const auto* issue = std::get_if<Diagnostic>(&check)) {
            failure(QString::fromStdString(issue->message));
            return false;
        }
        error_->clear();
        return true;
    }
    if (!flow || !is_condition_detection(find_node(*flow, target_.node))) {
        failure(tr("条件检测节点已从方案中移除。"));
        return false;
    }
    apply_condition(staged(), draft, target_);
    const auto* node = find_node(*flow, target_.node);
    const auto* configured = source_value(*node, "conditions");
    if (!configured) { failure(tr("请添加判断条件。")); return false; }
    const auto parsed = tools::condition_detection::decode_rows(*configured);
    if (const auto* issue = std::get_if<Diagnostic>(&parsed)) {
        failure(QString::fromStdString(issue->message));
        return false;
    }
    const auto& rows = std::get<std::vector<ConditionRow>>(parsed);
    std::vector<InputId> inputs;
    for (const auto& binding : node->bindings) {
        if (const auto* id = std::get_if<InputId>(&binding.target)) { inputs.push_back(*id); }
    }
    const auto valid = tools::condition_detection::validate_rows(rows, inputs);
    if (const auto* issue = std::get_if<Diagnostic>(&valid)) {
        const auto* item = issue->location.path.empty() ? nullptr : std::get_if<DiagnosticElementIndex>(&issue->location.path.front());
        failure(QString::fromStdString(issue->message), item ? QString::fromUtf8(rows.at(item->value).id.text()) : QString{});
        return false;
    }
    for (const auto& row : rows) {
        const auto key = QString::fromUtf8(row.id.text());
        if (std::ranges::find(inputs, row.id) == inputs.end()) {
            failure(tr("%1 尚未订阅条件来源。").arg(QString::fromStdString(row.name)), key);
            return false;
        }
        for (const auto& id : {row.id, tools::condition_detection::minimum_input(row.id), tools::condition_detection::maximum_input(row.id)}) {
            if (std::ranges::find(inputs, id) == inputs.end()) { continue; }
            const auto check = validate_edited_binding(draft, *flow, *node, id, model_.tool_registry().descriptors());
            if (const auto* issue = std::get_if<Diagnostic>(&check)) {
                failure(QString::fromStdString(row.name + " " + issue->message), key);
                return false;
            }
        }
    }
    error_->clear();
    return true;
}

void ConditionDialog::accept()
{
    auto candidate = staged();
    if (!prepare(candidate)) { return; }
    const bool changed = branch_ ? inspector_->findChild<BranchEditor*>()->changed() : !scene_.undoStack().isClean();
    if (changed && !destination_.edit_draft(branch_ ? tr("修改分支模块") : tr("修改条件检测"), [&](Solution& draft) -> Result<std::monostate> {
        if (!prepare(draft)) { return Diagnostic{ErrorCode::InvalidValue, Severity::Error, {}, error_->text().toStdString()}; }
        return std::monostate{};
    })) { return; }
    stop();
    QDialog::accept();
}

void ConditionDialog::reject()
{
    stop();
    if (auto* current = focusWidget()) { current->clearFocus(); }
    if (!branch_ && !scene_.undoStack().isClean()) {
        QMessageBox message(QMessageBox::Question, tr("条件检测"), tr("保留尚未确认的参数修改？"), QMessageBox::NoButton, this);
        auto* keep = message.addButton(tr("保留"), QMessageBox::AcceptRole);
        auto* discard = message.addButton(tr("放弃"), QMessageBox::DestructiveRole);
        message.addButton(tr("取消"), QMessageBox::RejectRole);
        message.exec();
        if (message.clickedButton() == keep) { accept(); return; }
        if (message.clickedButton() != discard) { return; }
    }
    QDialog::reject();
}

void ConditionDialog::stop()
{
    repeating_ = false;
    timer_.stop();
    continuous_->setChecked(false);
    continuous_->setText(tr("连续执行"));
    once_->setEnabled(!pending_);
}

void ConditionDialog::toggle()
{
    if (repeating_) { stop(); return; }
    if (pending_) { continuous_->setChecked(false); return; }
    repeating_ = true;
    continuous_->setChecked(true);
    continuous_->setText(tr("停止执行"));
    run_once();
}

void ConditionDialog::run_once()
{
    if (pending_ || !execute) { return; }
    pending_ = true;
    once_->setEnabled(false);
    if (!execute()) { pending_ = false; stop(); }
}

void ConditionDialog::finished_run(const RunHandle& run, ExecutionStatus status)
{
    if (!pending_ || run.request().target() != RunTarget{target_}) { return; }
    pending_ = false;
    if (status != ExecutionStatus::Succeeded) {
        const auto inspected = run.inspect();
        const auto* progress = std::get_if<RunProgress>(&inspected);
        if (progress && !progress->diagnostics.empty()) {
            const auto& issue = progress->diagnostics.front();
            failure(QString::fromStdString(issue.message), issue.location.input ? QString::fromUtf8(issue.location.input->text()) : QString{});
        } else { failure(tr("本轮未产生有效判定。")); }
        return;
    }
    if (repeating_) { timer_.start(200); }
    else { stop(); }
}
} // namespace visionpro::ui
