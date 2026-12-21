#include "editor_window.hpp"
#include "debug_configuration_widgets.hpp"
#include "preview_image.hpp"
#include "binding_picker.hpp"
#include "control_scene.hpp"
#include "data_type_text.hpp"
#include "editor_inspector.hpp"
#include "image_panel.hpp"
#include "image_source_fields.hpp"
#include "module_config.hpp"
#include "module_preview.hpp"
#include "roi_editor.hpp"
#include "run_controller.hpp"
#include "run_panel.hpp"
#include "toolbox_catalog.hpp"
#include "workspace_appearance.hpp"
#include "workspace_icons.hpp"
#include "workspace_style.hpp"

#include <QAction>
#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QSizeGrip>
#include <QStyle>
#include <QHeaderView>
#include <QInputDialog>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QPushButton>
#include <QScrollArea>
#include <QScrollBar>
#include <QScreen>
#include <QSet>
#include <QSettings>
#include <QSplitter>
#include <QTabBar>
#include <QTabWidget>
#include <QTableWidget>
#include <QToolButton>
#include <QTreeWidget>
#include <QUndoStack>
#include <QVBoxLayout>
#include <algorithm>
#include <ranges>

namespace visionpro::ui {
using namespace core;
using namespace workflow;
namespace {
using Channel = std::pair<NodeTarget, OutputId>;
// A captured input is viewable but cannot be subscribed as a node output.
using PreviewChannel = std::pair<NodeTarget, std::variant<InputId, OutputId>>;

bool matches_channel(const PreviewChannel& channel, const WorkspaceImageSource& source)
{
    if (channel.first.workflow != source.result.run.workflow || channel.first.node != source.result.invocation.node) {
        return false;
    }
    if (const auto* port = std::get_if<InputId>(&channel.second)) { return source.input == *port; }
    return source.output == std::get<OutputId>(channel.second);
}
QString label(std::string_view text) { return QString::fromUtf8(text); }

QTableWidget* table(QWidget* parent, QStringList headers)
{
    auto* t = new QTableWidget(0, headers.size(), parent);
    t->setHorizontalHeaderLabels(headers);
    t->horizontalHeader()->setSectionResizeMode(QHeaderView::Stretch);
    t->verticalHeader()->hide();
    t->setAlternatingRowColors(true);
    t->setEditTriggers(QAbstractItemView::NoEditTriggers);
    t->setSelectionBehavior(QAbstractItemView::SelectRows);
    t->setSelectionMode(QAbstractItemView::SingleSelection);
    return t;
}
void append_row(QTableWidget* t, const QStringList& values)
{
    const int row = t->rowCount();
    t->insertRow(row);
    int col = 0;
    for (const auto& v : values) {
        auto* field = new QTableWidgetItem(v);
        field->setToolTip(v);
        t->setItem(row, col++, field);
    }
}
QToolButton* icon_button(QWidget* owner, WorkspaceIcon icon, const QString& name)
{
    auto* b = new QToolButton(owner);
    b->setAutoRaise(true);
    b->setIcon(workspace_icon(icon, QColor(0x666666)));
    b->setToolTip(name);
    b->setAccessibleName(name);
    return b;
}
NodePlacement& ensure_placement(Solution& solution, const NodeTarget& target)
{
    auto layout = std::ranges::find(solution.layouts, target.workflow, &WorkflowLayout::workflow);
    if (layout == solution.layouts.end()) {
        solution.layouts.push_back({target.workflow, {}});
        layout = std::prev(solution.layouts.end());
    }
    auto it = std::ranges::find(layout->nodes, target.node, &NodePlacement::node);
    if (it != layout->nodes.end()) { return *it; }
    return layout->nodes.emplace_back(NodePlacement{target.node, 0, 0});
}
QString reading_key(const DisplayReading& field)
{
    return "@node/" + label(field.node.to_string()) + "/" + label(field.port.text());
}
}

// A dialog owns a separate image panel and result selection. Never drive the
// workspace selection or reparent the editor's image widgets for a preview.
class DebugConfiguration final : public QDialog {
public:
    DebugConfiguration(EditorWindow& editor, std::optional<WorkflowId> flow);
    void refresh();
private:
    void rebuild();
    void edit_exposure(WorkflowId flow, bool outputs, bool data_only = false);
    void add_subscription(Channel source, const QString& title, const QString& type, const QString& text, bool image);
    void choose_image(QToolButton* anchor, std::optional<Channel> previous);
    void change_image(std::optional<Channel> previous, std::optional<Channel> replacement);
    void render_image();
    QString run_label(const RunIdentity& identity) const;
    void build_flow_pages();
    void add_parameter(const NodeTarget& node, const ParameterDescriptor& field, const QString& name, const QString& source, bool disambiguate);
    void highlight_row(QWidget* row);
    std::optional<ToolDescriptor> descriptor(const Node& node) const;
    bool eventFilter(QObject* object, QEvent* event) override;
    EditorWindow& editor_;
    std::optional<WorkflowId> flow_;
    QTabWidget* pages_{};
    QTableWidget* inputs_{};
    QTableWidget* exports_{};
    QTableWidget* display_{};
    QTabBar* groups_{};
    QMenu* group_list_{};
    QToolButton* edit_parameters_{};
    QScrollArea* fields_{};
    QVBoxLayout* form_{};
    ImagePanel* preview_{};
    QLabel* image_context_{};
    QLabel* command_context_{};
    QLabel* draft_state_{};
    QTableWidget* results_{};
    QMenu* filter_{};
    QPushButton* repeat_{};
    QPushButton* stop_{};
    QPushButton* cancel_manual_{};
    QPushButton* execute_{};
    QWidget* left_{};
    std::vector<PreviewChannel> channels_;
    std::optional<NodeTarget> selected_;
    struct WatchedField { NodeTarget target; QWidget* row; QWidget* input; };
    std::map<QObject*, WatchedField> watches_;
    QString active_key_;
    QPointer<QWidget> active_row_;
    std::map<QString, bool> visible_;
    std::optional<ResultIdentity> rendered_;
    bool pending_{};
};

void EditorWindow::show_debug_configuration(std::optional<WorkflowId> flow)
{
    if (flow && !find_workflow(draft(), *flow)) { return; }
    auto& window = flow ? flow_settings_[*flow] : comprehensive_;
    if (!window) { window = new DebugConfiguration(*this, flow); }
    if (window->isMinimized()) { window->showNormal(); }
    else { window->show(); }
    window->raise();
    window->activateWindow();
    static_cast<DebugConfiguration*>(window.data())->refresh();
}

DebugConfiguration::DebugConfiguration(EditorWindow& editor, std::optional<WorkflowId> flow)
    : QDialog(&editor), editor_(editor), flow_(flow)
{
    setObjectName(flow ? "workflowSettingsDialog" : "comprehensiveConfigDialog");
    setWindowFlags(Qt::Dialog | Qt::FramelessWindowHint);
    setWindowTitle(flow ? tr("流程设置 · %1").arg(label(find_workflow(editor_.draft(), *flow)->name))
                        : tr("综合配置 · %1").arg(label(editor_.draft().name)));
    setFont(workspace_font(WorkspaceText::Secondary));
    debug_widgets::style_dialog(*this);
    resize(946, 586);
    auto* outer = new QVBoxLayout(this);
    outer->setContentsMargins(1, 0, 1, 1);
    outer->setSpacing(0);
    outer->addWidget(new debug_widgets::Caption(*this));
    auto* content = new QSplitter(Qt::Horizontal, this);
    content->setObjectName("debugColumns");
    content->setHandleWidth(5);
    auto* body = new QVBoxLayout;
    body->setContentsMargins(9, 8, 9, 10);
    body->addWidget(content);
    outer->addLayout(body, 1);
    content->setChildrenCollapsible(false);
    left_ = new QWidget(content);
    auto* left = new QVBoxLayout(left_);
    left->setContentsMargins(0,0,0,0);
    left_->setMinimumWidth(310);
    auto* param = new QWidget(left_);
    auto* column = new QVBoxLayout(param);
    column->setContentsMargins(0,0,0,0);
    column->setSpacing(0);
    auto* group_header = new QWidget(param);
    group_header->setAttribute(Qt::WA_StyledBackground);
    group_header->setObjectName("debugGroupHeader");
    auto* head = new QHBoxLayout(group_header);
    head->setContentsMargins(0, 0, 2, 0);
    head->setSpacing(2);
    groups_ = new QTabBar(group_header);
    groups_->setDrawBase(false);
    groups_->setDocumentMode(true);
    groups_->setExpanding(false);
    groups_->setElideMode(Qt::ElideRight);
    groups_->setUsesScrollButtons(true);
    groups_->setAccessibleName(tr("参数分组"));
    groups_->setObjectName("debugParameterGroup");
    head->addWidget(groups_, 1);
    auto* switch_group = new QToolButton(group_header);
    switch_group->setObjectName("debugGroupList");
    switch_group->setArrowType(Qt::DownArrow);
    switch_group->setAccessibleName(tr("选择参数分组"));
    switch_group->setToolTip(switch_group->accessibleName());
    switch_group->setPopupMode(QToolButton::InstantPopup);
    group_list_ = new QMenu(switch_group);
    switch_group->setMenu(group_list_);
    head->addWidget(switch_group);
    auto* edit = icon_button(group_header, WorkspaceIcon::Design, tr("编辑自定义运行参数"));
    edit_parameters_ = edit;
    edit->setObjectName("editDebugParameters");
    if (flow) { edit->setText(tr("编辑")); edit->setToolButtonStyle(Qt::ToolButtonTextBesideIcon); }
    head->addWidget(edit);
    column->addWidget(group_header);
    fields_ = new QScrollArea(param);
    fields_->setObjectName("debugFields");
    fields_->setFrameShape(QFrame::NoFrame);
    fields_->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    fields_->setWidgetResizable(true);
    column->addWidget(fields_, 1);
    if (flow) {
        pages_ = new QTabWidget(left_);
        pages_->setObjectName("flowConfigurationTabs");
        pages_->tabBar()->setExpanding(true);
        left->addWidget(pages_);
        build_flow_pages();
        pages_->insertTab(2, param, tr("调参分组"));
    } else { left->addWidget(param); }
    connect(edit, &QToolButton::clicked, this, [this,edit] {
        if (flow_) { edit_exposure(*flow_, false); return; }
        QMenu choices(this);
        for (const auto& f : editor_.draft().workflows) {
            choices.addAction(label(f.name), this, [this,id=f.id] { edit_exposure(id,false); });
        }
        if (choices.isEmpty()) { choices.addAction(tr("请先添加流程"))->setEnabled(false); }
        choices.exec(edit->mapToGlobal(edit->rect().bottomLeft()));
    });
    auto* right = new QSplitter(Qt::Vertical,content);
    right->setObjectName("debugPreviewResults");
    right->setHandleWidth(3);
    right->setChildrenCollapsible(false);
    auto* image_area = new QWidget(right);
    image_area->setPalette(workbench_palette());
    image_area->setAutoFillBackground(true);
    auto* image_column = new QVBoxLayout(image_area);
    image_column->setContentsMargins(0, 0, 0, 0);
    image_column->setSpacing(0);
    image_context_ = new QLabel(image_area);
    image_context_->setObjectName("debugImageContext");
    image_context_->setTextFormat(Qt::PlainText);
    image_context_->setWordWrap(true);
    image_context_->setTextInteractionFlags(Qt::TextSelectableByKeyboard | Qt::TextSelectableByMouse);
    image_column->addWidget(image_context_);
    preview_ = new ImagePanel(image_area);
    image_column->addWidget(preview_, 1);
    preview_->set_mode(ImagePanel::Mode::Configuration);
    preview_->setObjectName("debugImagePanel");
    auto* outputs = new QWidget(right);
    outputs->setObjectName("debugOutputArea");
    outputs->setAttribute(Qt::WA_StyledBackground);
    auto* output_layout = new QVBoxLayout(outputs);
    output_layout->setContentsMargins(0,0,0,0);
    output_layout->setSpacing(0);
    auto* header = new QWidget(outputs);
    header->setAttribute(Qt::WA_StyledBackground);
    header->setObjectName("debugOutputHeader");
    auto* caption = new QHBoxLayout(header);
    caption->setContentsMargins(0, 0, 6, 0);
    auto* heading = new QLabel(flow ? tr("输出结果") : tr("各流程最近运行"),header);
    heading->setObjectName("debugOutputTitle");
    heading->setMinimumHeight(qMax(28, fontMetrics().height()+8));
    caption->addWidget(heading);
    caption->addStretch();
    auto* filter = icon_button(outputs,WorkspaceIcon::Filter,tr("选择输出结果"));
    filter->setObjectName("debugOutputFilter");
    filter_ = new debug_widgets::OutputMenu(filter);
    filter_->setObjectName("debugOutputMenu");
    filter->setMenu(filter_);
    filter->setPopupMode(QToolButton::InstantPopup);
    caption->addWidget(filter);
    output_layout->addWidget(header);
    results_ = table(outputs, {tr("来源与参数"),tr("结果"),tr("轮次与快照")});
    results_->setObjectName("debugOutputs");
    results_->setShowGrid(false);
    results_->horizontalHeader()->setMinimumSectionSize(85);
    results_->verticalHeader()->setSectionResizeMode(QHeaderView::ResizeToContents);
    results_->horizontalHeader()->setDefaultAlignment(Qt::AlignLeft | Qt::AlignVCenter);
    results_->horizontalHeader()->setFixedHeight(qMax(27, fontMetrics().height()+8));
    results_->horizontalHeader()->setStyleSheet(QStringLiteral(
        "QHeaderView::section { background: #bfbfbf; color: #292929; border: none;"
        " border-right: 1px solid #dedede; padding: 0 8px; }"));
    results_->verticalHeader()->setDefaultSectionSize(qMax(29, fontMetrics().height()+9));
    auto* inset = new QVBoxLayout;
    inset->setContentsMargins(14, 7, 14, 6);
    inset->addWidget(results_);
    output_layout->addLayout(inset, 1);
    right->setSizes({350,163});
    content->setSizes(flow ? QList<int>{395,530} : QList<int>{365,550});
    auto* bar = new QWidget(this);
    bar->setAttribute(Qt::WA_StyledBackground);
    bar->setObjectName("debugFooter");
    auto* footer = new QHBoxLayout(bar);
    footer->setContentsMargins(4, 4, 1, 4);
    footer->setSpacing(6);
    outer->addWidget(bar);
    draft_state_ = new QLabel(bar);
    draft_state_->setObjectName("debugDraftState");
    draft_state_->setToolTip(tr("有效修改已进入草稿，可撤销。关闭窗口不会保存方案或停止运行。"));
    footer->addWidget(draft_state_);
    command_context_ = new QLabel(bar);
    command_context_->setObjectName("debugCommandContext");
    command_context_->setTextFormat(Qt::PlainText);
    command_context_->setWordWrap(true);
    command_context_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    footer->addWidget(command_context_, 1);
    const auto button = [&](const QString& name,const char* id) {
        auto* b = new QPushButton(name,this);
        b->setAutoDefault(false);
        b->setObjectName(id);
        footer->addWidget(b);
        return b;
    };
    repeat_ = button(flow ? tr("启动触发") : tr("连续运行方案"), "debugRepeat");
    if (flow) {
        stop_ = button(tr("停止接收并等待"),"debugStop");
        connect(stop_,&QPushButton::clicked,this,[this] {
            auto& controller = *editor_.run_controller_;
            if (controller.can_stop_trigger(*flow_)) { controller.stop_trigger(*flow_,TriggerStopMode::Drain); }
        });
        cancel_manual_ = button(tr("取消手动运行"), "debugCancelManual");
        connect(cancel_manual_, &QPushButton::clicked, this, [this] {
            auto& controller = *editor_.run_controller_;
            const auto targets = controller.cancellable_workflow_runs(*flow_);
            if (targets.empty()) { return; }
            if (targets.size() == 1) { controller.cancel(targets.front()); return; }
            QStringList choices;
            for (const auto& target : targets) { choices.append(run_label(target.identity())); }
            bool accepted{};
            const auto chosen = QInputDialog::getItem(this, tr("取消手动运行"), tr("选择要取消的运行"),
                choices, 0, false, &accepted);
            const auto index = choices.indexOf(chosen);
            if (accepted && index >= 0 && controller.can_cancel(targets[index])) {
                controller.cancel(targets[index]);
            }
        });
    }
    execute_ = button(flow ? tr("运行本流程") : tr("运行整方案"),"debugExecute");
    connect(button(tr("关闭"),"debugConfirm"),&QPushButton::clicked,this,&QDialog::accept);
    auto* grip = new QSizeGrip(bar);
    grip->setFixedWidth(9);
    footer->addWidget(grip, 0, Qt::AlignBottom);
    connect(execute_,&QPushButton::clicked,this,[this] {
        if (flow_) { editor_.start_run({}, {}, *flow_); }
        else if (!editor_.draft().graph) { editor_.show_solution_graph(); }
        else { editor_.solution_actions_.start->trigger(); }
    });
    connect(repeat_,&QPushButton::clicked,this,[this] {
        if (flow_) {
            editor_.run_controller_->arm_trigger(editor_.draft(), {editor_.source_,editor_.directory_,editor_.roots_,
                editor_.workspace_image_selection_->edit_generation},*flow_);
        } else if (!editor_.draft().graph && !editor_.run_controller_->solution_continuous()) { editor_.show_solution_graph(); }
        else { editor_.solution_actions_.continuous->trigger(); }
    });
    connect(preview_,&ImagePanel::source_changed,this,[this] {
        selected_.reset();
        active_key_.clear();
        highlight_row(nullptr);
        rendered_.reset();
        render_image();
    });
    connect(editor_.run_controller_,&RunController::changed,this,[this] { if (isVisible()) { refresh(); } });
    connect(&editor_.scene_->undoStack(), &QUndoStack::cleanChanged, this, [this] {
        if (isVisible()) { refresh(); }
    });
    connect(groups_, &QTabBar::currentChanged, this, [this] {
        selected_.reset();
        active_key_.clear();
        fields_->verticalScrollBar()->setValue(0);
        rebuild();
    });
    connect(&editor_.scene_->undoStack(),&QUndoStack::indexChanged,this,[this] {
        if (pending_) { return; }
        pending_=true;
        QTimer::singleShot(0,this,[this] { pending_=false; rebuild(); });
    });
    rebuild();
}

std::optional<ToolDescriptor> DebugConfiguration::descriptor(const Node& node) const
{
    const auto* config = std::get_if<ToolConfiguration>(&node.configuration);
    const auto* tool = config ? editor_.registry_.find_descriptor(config->type) : nullptr;
    if (!tool || tool->config_version != config->config_version) { return {}; }
    auto result = specialize_tool(*tool, node);
    for (auto& field : result.parameters) {
        if (field.display_name == field.id.text()) {
            field.display_name = display_field(label(field.display_name)).toStdString();
        }
    }
    for (auto& field : result.outputs) {
        if (field.display_name == field.id.text()) {
            field.display_name = field.id.text() == "image" ? "输出图像" : display_field(label(field.display_name)).toStdString();
        }
    }
    return result;
}

void DebugConfiguration::build_flow_pages()
{
    const auto page = [&](const QString& name) {
        auto* widget = new QWidget(pages_);
        pages_->addTab(widget, name);
        auto* layout = new QVBoxLayout(widget);
        layout->setContentsMargins(5, 7, 5, 5);
        return layout;
    };
    for (bool input : {true,false}) {
        auto* layout = page(input ? tr("公开输入") : tr("公开输出"));
        auto* hint = new QLabel(input ? tr("接收运行时传入的数据，或在方案映射中连接其他流程。")
                                     : tr("发布给下游流程。仅用于调试的字段，请添加到「画面与数据」。"), this);
        hint->setWordWrap(true);
        layout->addWidget(hint);
        QStringList headers{tr("名称"), tr("类型"), tr("端口 ID")};
        if (!input) { headers << tr("来源") << tr("下游引用"); }
        auto* ports = table(this, headers);
        ports->setObjectName(input ? "debugPublicInputs" : "debugPublicOutputs");
        ports->verticalHeader()->setSectionResizeMode(QHeaderView::ResizeToContents);
        ports->horizontalHeader()->setMinimumSectionSize(68);
        (input ? inputs_ : exports_) = ports;
        layout->addWidget(ports);
        auto* add = new QPushButton(input ? tr("添加输入…") : tr("添加输出…"), this);
        const auto edit = [this,input](int row) { editor_.inspector_->edit_debug_port(this,*flow_,input,row); };
        connect(add,&QPushButton::clicked,this,[edit] { edit(-1); });
        connect(ports,&QTableWidget::cellActivated,this,[edit](int row,int) { edit(row); });
        auto* modify = new QPushButton(tr("编辑…"), this);
        modify->setEnabled(false);
        connect(ports, &QTableWidget::currentCellChanged, modify,
            [modify](int row, int, int, int) { modify->setEnabled(row >= 0); });
        connect(modify, &QPushButton::clicked, this, [edit,ports] {
            if (ports->currentRow() >= 0) { edit(ports->currentRow()); }
        });
        auto* actions = new QHBoxLayout;
        actions->addWidget(add);
        actions->addWidget(modify);
        actions->addStretch();
        layout->addLayout(actions);
    }
    auto* display = page(tr("画面与数据"));
    auto* display_hint = new QLabel(tr("这些订阅只影响展示，增删时保留公开输出和下游绑定。"), this);
    display_hint->setWordWrap(true);
    display->addWidget(display_hint);
    display_ = table(this, {tr("参数名称"),tr("类型"),tr("关联关系")});
    display_->setObjectName("displaySubscriptions");
    display_->horizontalHeader()->setSectionResizeMode(0,QHeaderView::ResizeToContents);
    display_->horizontalHeader()->setSectionResizeMode(1,QHeaderView::ResizeToContents);
    display_->setSizeAdjustPolicy(QAbstractScrollArea::AdjustToContents);
    display_->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Maximum);
    display->addWidget(display_);
    auto* row = new QHBoxLayout;
    auto* add = new QToolButton(this);
    add->setObjectName("addDisplaySubscription");
    add->setText(tr("添加图像…"));
    row->addWidget(add);
    auto* add_data = new QPushButton(tr("添加数据…"), this);
    add_data->setObjectName("addDisplayData");
    row->addWidget(add_data);
    auto* batch = new QPushButton(tr("批量选择…"), this);
    batch->setObjectName("batchDisplaySubscriptions");
    row->addWidget(batch);
    row->addStretch();
    display->addLayout(row);
    display->addStretch();
    connect(add, &QToolButton::clicked, this, [this, add] { choose_image(add, {}); });
    connect(add_data, &QPushButton::clicked, this, [this] { edit_exposure(*flow_, true, true); });
    connect(batch, &QPushButton::clicked, this, [this] { edit_exposure(*flow_, true); });
    auto* communication = page(tr("通信触发"));
    auto* devices = new QPushButton(tr("通信设备与事件…"),this);
    connect(devices,&QPushButton::clicked,this,[this]{ editor_.show_solution_resources(ResourceView::Communication); });
    communication->addWidget(devices);
    auto* trigger = new QPushButton(tr("流程触发设置…"),this);
    connect(trigger,&QPushButton::clicked,this,[this]{ editor_.inspector_->edit_workflow_trigger(this,*flow_); });
    communication->addWidget(trigger);
    communication->addStretch();
}

void DebugConfiguration::add_subscription(Channel source, const QString& title,
    const QString& type, const QString& text, bool image)
{
    const int row = display_->rowCount();
    append_row(display_, {title, type, {}});
    auto* cell = new QWidget(display_);
    auto* layout = new QHBoxLayout(cell);
    layout->setContentsMargins(2, 0, 1, 0);
    layout->setSpacing(1);
    auto* name = new QLabel(text, cell);
    name->setTextFormat(Qt::PlainText);
    name->setToolTip(text);
    name->setMinimumWidth(0);
    name->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    layout->addWidget(name, 1);
    if (image) {
        auto* link = icon_button(cell, WorkspaceIcon::Link, tr("订阅关联关系"));
        link->setObjectName("subscribeFlowImage");
        layout->addWidget(link);
        connect(link, &QToolButton::clicked, this, [this, link, source] { choose_image(link, source); });
    }
    auto* remove = new QToolButton(cell);
    remove->setObjectName("removeSubscription");
    remove->setText("×");
    remove->setToolTip(tr("移除显示项"));
    remove->setAutoRaise(true);
    layout->addWidget(remove);
    connect(remove, &QToolButton::clicked, this, [this, source] {
        change_image(source, {});
    });
    display_->setCellWidget(row, 2, cell);
}

void DebugConfiguration::change_image(std::optional<Channel> previous, std::optional<Channel> replacement)
{
    if (previous == replacement || !editor_.writable() || editor_.busy_) { return; }
    editor_.scene_->edit_draft(tr("修改流程显示来源"), [previous, replacement](Solution& draft) -> Result<std::monostate> {
        if (previous) {
            auto& outputs = ensure_placement(draft, previous->first).debug.outputs;
            std::erase_if(outputs, [&](const auto& out) { return out.id == previous->second; });
        }
        if (replacement) {
            auto& outputs = ensure_placement(draft, replacement->first).debug.outputs;
            if (std::ranges::find(outputs, replacement->second, &DebugOutput::id) == outputs.end()) {
                outputs.push_back({replacement->second});
            }
        }
        return std::monostate{};
    });
}

void DebugConfiguration::choose_image(QToolButton* anchor, std::optional<Channel> previous)
{
    const auto* flow = find_workflow(editor_.draft(), *flow_);
    if (!flow) { return; }
    auto* tree = new QTreeWidget(this);
    tree->setWindowFlags(Qt::Popup);
    tree->setAttribute(Qt::WA_DeleteOnClose);
    tree->setObjectName("flowImageSources");
    tree->setHeaderHidden(true);
    auto* none = new QTreeWidgetItem(tree, {tr("无")});
    std::map<QTreeWidgetItem*, Channel> choices;
    for (const auto& node : flow->nodes) {
        const auto schema = descriptor(node);
        if (!schema) { continue; }
        QTreeWidgetItem* root = nullptr;
        for (const auto& field : schema->outputs) {
            if (!is_preview_channel(field.type)) { continue; }
            if (!root) { root = new QTreeWidgetItem(tree, {label(node.name)}); }
            auto* row = new QTreeWidgetItem(root, {label(field.display_name)});
            const Channel channel{{flow->id, node.id}, field.id};
            choices.emplace(row, channel);
            if (previous == channel) { tree->setCurrentItem(row); }
        }
    }
    tree->expandAll();
    const auto generation = editor_.workspace_image_selection_->edit_generation;
    connect(tree, &QTreeWidget::itemActivated, this,
        [this, previous, tree, none, generation, choices = std::move(choices)](QTreeWidgetItem* item) {
            if (item != none && !choices.contains(item)) { return; }
            tree->close();
            if (editor_.workspace_image_selection_->edit_generation != generation) { return; }
            if (item == none && !previous) { return; }
            change_image(previous, item == none ? std::nullopt : std::optional{choices.at(item)});
        });
    tree->resize(275, 225);
    auto point = anchor->mapToGlobal(anchor->rect().bottomRight());
    point.rx() -= tree->width();
    if (point.y() + tree->height() > anchor->screen()->availableGeometry().bottom()) {
        point.ry() -= tree->height() + anchor->height();
    }
    tree->move(point);
    tree->show();
    tree->setFocus();
}

void DebugConfiguration::edit_exposure(WorkflowId id, bool outputs, bool data_only)
{
    const auto* current = find_workflow(editor_.draft(),id);
    if (!current || editor_.busy_ || !editor_.writable()) { return; }
    QDialog box(this);
    box.setObjectName(outputs ? "chooseFlowImage" : "chooseRuntimeParameters");
    box.setWindowTitle(data_only ? tr("添加显示数据") : outputs ? tr("批量选择") : tr("配置运行参数"));
    box.resize(outputs ? 465 : 720,430);
    auto* layout = new QVBoxLayout(&box);
    auto* search = new QLineEdit(&box);
    search->setPlaceholderText(tr("搜索模块或参数"));
    layout->addWidget(search);
    auto* tree = new QTreeWidget(&box);
    tree->setObjectName("exposureTree");
    tree->setHeaderLabels(outputs ? QStringList{tr("数据来源"),tr("类型")}
        : QStringList{tr("数据来源"),tr("类型"),tr("分组"),tr("自定义名称")});
    tree->setAlternatingRowColors(true);
    tree->header()->setSectionResizeMode(0,QHeaderView::Stretch);
    tree->header()->setSectionResizeMode(1,QHeaderView::ResizeToContents);
    layout->addWidget(tree);
    struct Candidate { NodeId node; std::variant<ParameterId,OutputId> field; QTreeWidgetItem* row; };
    std::vector<Candidate> items;
    auto* include_name = new QCheckBox(tr("包含模块名称"), &box);
    include_name->setObjectName("includeModuleName");
    include_name->setChecked(true);
    if (outputs) { layout->addWidget(include_name); }
    else { include_name->hide(); }
    for (const auto& n : current->nodes) {
        const auto tool = descriptor(n);
        if (!tool) { continue; }
        auto* parent = new QTreeWidgetItem(tree, {label(n.name)});
        const auto* placement = find_placement(editor_.draft(),id,n.id);
        const auto item = [&](const auto& field, bool on) {
            auto* row = new QTreeWidgetItem(parent,{label(field.display_name),type_text(field.type)});
            row->setData(0,Qt::UserRole,label(field.id.text()));
            row->setToolTip(0,label(field.id.text()));
            row->setCheckState(0,on ? Qt::Checked : Qt::Unchecked);
            items.push_back({n.id,field.id,row});
            return row;
        };
        if (outputs) {
            parent->setFlags(parent->flags() | Qt::ItemIsAutoTristate | Qt::ItemIsUserCheckable);
            parent->setCheckState(0, Qt::Unchecked);
            for (const auto& field : tool->outputs) {
                if (data_only && is_preview_channel(field.type)) { continue; }
                bool selected = false;
                if (placement) {
                    const auto& saved = placement->debug.outputs;
                    const auto it = std::ranges::find(saved, field.id, &DebugOutput::id);
                    selected = it != saved.end();
                    if (selected && !is_preview_channel(field.type)) { include_name->setChecked(it->include_node_name); }
                }
                item(field, selected);
            }
        } else {
            for (const auto& field : tool->parameters) {
                if (field.structural) { continue; }
                const DebugParameter* saved = nullptr;
                if (placement) {
                    const auto& list = placement->debug.parameters;
                    const auto it = std::ranges::find(list,field.id,&DebugParameter::id);
                    if (it != list.end()) { saved=&*it; }
                }
                auto* row = item(field,saved != nullptr);
                auto* group = new QLineEdit(saved ? label(saved->group) : tr("分组 0"),tree);
                group->setAccessibleName(tr("分组"));
                tree->setItemWidget(row,2,group);
                auto* alias = new QLineEdit(saved ? label(saved->label) : QString{},tree);
                alias->setPlaceholderText(label(field.display_name));
                alias->setAccessibleName(tr("自定义名称"));
                tree->setItemWidget(row,3,alias);
            }
        }
        parent->setHidden(parent->childCount()==0);
    }
    tree->expandAll();
    connect(search,&QLineEdit::textChanged,tree,[tree](const QString& term) {
        for (int i=0;i<tree->topLevelItemCount();++i) {
            auto* root=tree->topLevelItem(i);
            bool found=false;
            for (int j=0;j<root->childCount();++j) {
                auto* row=root->child(j);
                const bool match=(root->text(0)+row->text(0)+row->toolTip(0)).contains(term,Qt::CaseInsensitive);
                row->setHidden(!match);
                found |= match;
            }
            root->setHidden(!found);
        }
    });
    auto* warning = new QLabel(&box);
    layout->addWidget(warning);
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Cancel | QDialogButtonBox::Ok,&box);
    buttons->button(QDialogButtonBox::Ok)->setText(tr("确定"));
    buttons->button(QDialogButtonBox::Cancel)->setText(tr("取消"));
    layout->addWidget(buttons);
    connect(buttons,&QDialogButtonBox::rejected,&box,&QDialog::reject);
    connect(buttons,&QDialogButtonBox::accepted,&box,[&]{
        if (!outputs) {
            QSet<QString> names;
            for (const auto& c : items) {
                if (c.row->checkState(0)==Qt::Checked) {
                    names.insert(static_cast<QLineEdit*>(tree->itemWidget(c.row,2))->text().trimmed());
                }
            }
            if (names.size()>32 || names.contains(QString{})) { warning->setText(tr("分组名不能为空，最多 32 组")); return; }
        }
        box.accept();
    });
    const auto generation=editor_.workspace_image_selection_->edit_generation;
    if (box.exec()!=QDialog::Accepted || generation!=editor_.workspace_image_selection_->edit_generation) { return; }
    editor_.scene_->edit_draft(box.windowTitle(),[&](Solution& solution) -> Result<std::monostate> {
        for (const auto& c : items) {
            const bool selected = c.row->checkState(0)==Qt::Checked;
            if (!selected && !find_placement(solution, id, c.node)) { continue; }
            auto& debug=ensure_placement(solution, {id, c.node}).debug;
            if (outputs) {
                const auto& out=std::get<OutputId>(c.field);
                std::erase_if(debug.outputs, [&](const auto& field) { return field.id == out; });
                if (selected) { debug.outputs.push_back({out, include_name->isChecked()}); }
            } else {
                const auto& p=std::get<ParameterId>(c.field);
                std::erase_if(debug.parameters,[&](const auto& v){return v.id==p;});
                if (selected) {
                    const auto text = [&](int col) { return static_cast<QLineEdit*>(tree->itemWidget(c.row,col))->text().trimmed().toStdString(); };
                    debug.parameters.push_back({p,text(2),text(3)});
                }
            }
        }
        return std::monostate{};
    });
}

void DebugConfiguration::add_parameter(const NodeTarget& target, const ParameterDescriptor& field,
    const QString& name, const QString& source, bool disambiguate)
{
    auto* row = new QWidget(form_->parentWidget());
    row->setAttribute(Qt::WA_StyledBackground);
    row->setObjectName("debugParameterRow");
    const auto key = label(target.workflow.to_string()) + "/" + label(target.node.to_string()) + "/" + label(field.id.text());
    row->setProperty("parameterKey", key);
    auto* layout = new QHBoxLayout(row);
    layout->setContentsMargins(18, 3, 22, 4);
    layout->setSpacing(7);
    auto* control = editor_.inspector_->debug_field(row,target,field);
    if (!control) {
        control = new QWidget(row);
        auto* details = new QVBoxLayout(control);
        details->setContentsMargins(0,0,0,0);
        const auto subscription = editor_.inspector_->debug_binding(target, field.id);
        auto* info = new QLabel(subscription.isEmpty() ? tr("需在模块中编辑") : tr("已订阅 · %1").arg(subscription),control);
        info->setTextFormat(Qt::PlainText);
        info->setWordWrap(true);
        info->setTextInteractionFlags(Qt::TextSelectableByMouse | Qt::TextSelectableByKeyboard);
        info->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
        details->addWidget(info);
        auto* open = new QPushButton(tr("打开模块属性…"), control);
        details->addWidget(open, 0, Qt::AlignLeft);
        control->setFocusProxy(open);
        connect(open, &QPushButton::clicked, this, [this, target] {
            if (editor_.scene_->select_workflow(target.workflow) && editor_.scene_->reveal_node(target.node)) {
                editor_.show_properties();
            }
        });
    }
    const auto caption = disambiguate ? name + u'\n' + source : name;
    auto* title = new QLabel(caption, row);
    title->setObjectName("debugParameterName");
    title->setToolTip(source + " › " + label(field.id.text()));
    title->setTextFormat(Qt::PlainText);
    title->setWordWrap(true);
    auto* input = control->focusProxy() ? control->focusProxy() : control;
    input->setAccessibleName(caption);
    input->setProperty("debugParameter",label(field.id.text()));
    title->setBuddy(input);
    title->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    layout->addWidget(title, 36);
    layout->addWidget(control, 64);
    if (field.type.kind() == TypeKind::Int64 || field.type.kind() == TypeKind::Float64) {
        debug_widgets::add_number_buttons(input, field.type.kind() == TypeKind::Int64);
    }
    if (auto* combo = qobject_cast<QComboBox*>(input)) {
        auto* indicator = new QToolButton(combo);
        indicator->setFocusPolicy(Qt::NoFocus);
        indicator->setAttribute(Qt::WA_TransparentForMouseEvents);
        indicator->setFixedSize(14, 12);
        indicator->setArrowType(Qt::DownArrow);
        auto* indicator_layout = new QHBoxLayout(combo);
        indicator_layout->setContentsMargins(0, 0, 1, 0);
        indicator_layout->addWidget(indicator, 0, Qt::AlignVCenter | Qt::AlignRight);
    }
    row->setMinimumHeight(qMax(32, fontMetrics().height()+11));
    form_->addWidget(row);
    if (qobject_cast<QCheckBox*>(input)) { input->setFixedWidth(40); }
    if (key == active_key_) { highlight_row(row); }
    for (auto* w : {row, static_cast<QWidget*>(title), input, control}) {
        if (!watches_.emplace(w, WatchedField{target, row, input}).second) { continue; }
        w->installEventFilter(this);
    }
}

bool DebugConfiguration::eventFilter(QObject* object,QEvent* event)
{
    if (event->type()==QEvent::MouseButtonPress || event->type()==QEvent::FocusIn) {
        const auto it=watches_.find(object);
        if (it != watches_.end()) {
            const auto& field = it->second;
            active_key_ = field.row->property("parameterKey").toString();
            highlight_row(field.row);
            // The operator can return to a parameter after choosing one of the
            // node's inputs. Focus changes must not undo that explicit choice.
            const auto row = preview_->selected_source();
            const bool own_input = !selected_ && row >= 0 && std::size_t(row) < channels_.size()
                && channels_[row].first == field.target && std::holds_alternative<InputId>(channels_[row].second);
            if (!own_input && selected_ != field.target) {
                selected_ = field.target;
                rendered_.reset();
                render_image();
            }
            if (object != field.input && event->type()==QEvent::MouseButtonPress) {
                field.input->setFocus(Qt::MouseFocusReason);
            }
        }
    }
    return QDialog::eventFilter(object,event);
}

void DebugConfiguration::highlight_row(QWidget* row)
{
    if (row == active_row_) { return; }
    const auto mark = [](QWidget* widget, bool active) {
        if (!widget) { return; }
        widget->setProperty("current", active);
        widget->style()->unpolish(widget);
        widget->style()->polish(widget);
        widget->update();
    };
    mark(active_row_, false);
    active_row_ = row;
    mark(row, true);
}

void DebugConfiguration::rebuild()
{
    const auto& draft = editor_.draft();
    const auto* fixed = flow_ ? find_workflow(draft,*flow_) : nullptr;
    if (flow_ && !fixed) { close(); return; }
    if (fixed) {
        setWindowTitle(tr("流程设置 · %1").arg(label(fixed->name)));
        inputs_->setRowCount(0);
        exports_->setRowCount(0);
        display_->setRowCount(0);
        for (const auto& v : fixed->interface.inputs) { append_row(inputs_,{label(v.display_name), type_text(v.type),label(v.id.text())}); }
        for (const auto& v : fixed->interface.outputs) {
            const auto mapping = std::ranges::find(fixed->outputs, v.id, &OutputMapping::output);
            const auto source = mapping == fixed->outputs.end() ? tr("待选择")
                : output_field_label({draft, editor_.registry_, fixed}, mapping->source);
            QStringList consumers;
            if (draft.graph) {
                for (const auto& binding : draft.graph->bindings) {
                    if (binding.source != fixed->id || binding.output != v.id) { continue; }
                    const auto* flow = find_workflow(draft, binding.target);
                    consumers << (flow ? label(flow->name) : tr("流程缺失")) + "." + label(binding.input.text());
                }
            }
            append_row(exports_, {label(v.display_name), type_text(v.type), label(v.id.text()), source,
                consumers.isEmpty() ? tr("无") : consumers.join(u'\n')});
        }
    }
    const auto group = groups_->tabData(groups_->currentIndex()).toString();
    const int scroll = fields_->verticalScrollBar()->value();
    const bool restore_focus = fields_->isAncestorOf(QApplication::focusWidget());
    const QSignalBlocker blocker(groups_);
    while (groups_->count()) { groups_->removeTab(groups_->count()-1); }
    group_list_->clear();
    QMap<QString, int> indexes;
    const auto add_group = [&](const QString& name) {
        if (indexes.contains(name)) { return; }
        const auto title = !flow_ && name == tr("分组 0") ? tr("综合参数1") : name;
        const auto index = groups_->addTab(title);
        groups_->setTabData(index, name);
        groups_->setTabToolTip(index, title);
        indexes.insert(name, index);
        group_list_->addAction(title, groups_, [this, index] { groups_->setCurrentIndex(index); });
    };
    watches_.clear();
    active_row_ = nullptr;
    if (auto* prior=fields_->takeWidget()) { prior->hide(); prior->deleteLater(); }
    auto* area=new QWidget(fields_);
    area->setObjectName("debugParameterRows");
    area->setAttribute(Qt::WA_StyledBackground);
    form_ = new QVBoxLayout(area);
    form_->setSpacing(0);
    form_->setContentsMargins(4, 1, 4, 6);
    const int last=preview_->selected_source();
    const auto previous=last>=0 && std::size_t(last)<channels_.size()?std::optional{channels_[last]}:std::nullopt;
    channels_.clear();
    QStringList sources;
    int first_image = -1;
    int configured = -1;
    struct Exposure { NodeTarget node; DebugParameter info; QString prefix; ParameterDescriptor field; };
    std::vector<Exposure> fields;
    filter_->clear();
    for (const auto& flow : draft.workflows) {
        if (flow_ && *flow_!=flow.id) { continue; }
        const auto prefix=label(flow.name)+".";
        const auto add = [&](const QString& id,const QString& title) {
            auto* a=filter_->addAction(prefix+title);
            a->setCheckable(true);
            auto key=label(flow.id.to_string())+"/"+id;
            const auto setting="debugOutputs/"+label(draft.id.to_string())+"/"+(flow_?"flow/":"all/")+key;
            if (!visible_.contains(key)) {
                visible_[key]=!editor_.layout_settings_ || editor_.layout_settings_->value(setting,true).toBool();
            }
            a->setChecked(visible_.at(key));
            connect(a,&QAction::toggled,this,[this,key,setting](bool on){
                visible_[key]=on;
                if (editor_.layout_settings_) { editor_.layout_settings_->setValue(setting,on); }
                refresh();
            });
        };
        add("@elapsed",tr("耗时（ms）"));
        for (const auto& out : flow.interface.outputs) { add(label(out.id.text()),label(out.display_name)); }
        if (fixed) {
            for (const auto& field : display_readings(draft, flow, editor_.registry_, {})) {
                add(reading_key(field), field.name);
            }
        }
        for (const auto& n : flow.nodes) {
            const auto tool=descriptor(n);
            if (!tool) { continue; }
            const auto* pos=find_placement(draft,flow.id,n.id);
            if (pos) {
                for (const auto& p : pos->debug.parameters) {
                    const auto param=std::ranges::find(tool->parameters,p.id,&ParameterDescriptor::id);
                    if (param==tool->parameters.end()) { continue; }
                    const auto group_name=label(p.group);
                    add_group(group_name);
                    fields.push_back({{flow.id,n.id},p,label(flow.name) + " › " + label(n.name),*param});
                }
            }
            for (const auto& out : tool->outputs) {
                const auto source=label(n.name)+"."+label(out.display_name);
                const bool chosen=pos && std::ranges::find(pos->debug.outputs,out.id,&DebugOutput::id)!=pos->debug.outputs.end();
                if (fixed && chosen) {
                    add_subscription(Channel{{flow.id, n.id}, out.id}, is_preview_channel(out.type) ? tr("输出图像") : label(out.display_name),
                        type_text(out.type), source, is_preview_channel(out.type));
                }
                if (!is_preview_channel(out.type)) { continue; }
                if (first_image < 0) { first_image = static_cast<int>(channels_.size()); }
                if (chosen && configured < 0) { configured = static_cast<int>(channels_.size()); }
                channels_.push_back({{flow.id,n.id},out.id});
                sources.push_back(fixed ? source : prefix+source);
            }
            for (const auto& input : preview_inputs(*tool)) {
                if (first_image < 0 && preview_image_input(*tool) && !is_image_output(&n)) {
                    first_image = static_cast<int>(channels_.size());
                }
                channels_.push_back({{flow.id, n.id}, input.port});
                sources.push_back((fixed ? QString{} : prefix) + label(n.name) + QStringLiteral(" · ") + input.label);
            }
        }
    }
    if (indexes.isEmpty()) { add_group(tr("分组 0")); }
    groups_->setCurrentIndex(indexes.value(group, 0));
    group_list_->actions().at(groups_->currentIndex())->setCheckable(true);
    group_list_->actions().at(groups_->currentIndex())->setChecked(true);
    const auto current = groups_->tabData(groups_->currentIndex()).toString();
    const auto caption = [](const Exposure& item) {
        return item.info.label.empty() ? label(item.field.display_name) : label(item.info.label);
    };
    QMap<QString, int> occurrences;
    for (const auto& item : fields) {
        if (label(item.info.group) == current) { ++occurrences[caption(item)]; }
    }
    for (const auto& item : fields) {
        if (label(item.info.group) != current) { continue; }
        const auto name = caption(item);
        add_parameter(item.node, item.field, name, item.prefix, occurrences.value(name) > 1);
    }
    if (occurrences.isEmpty()) {
        auto* hint = new QLabel(tr("尚未选择调试参数。添加后可在此修改草稿并查看对应图像。"), area);
        hint->setWordWrap(true);
        form_->addWidget(hint);
        auto* add = new QPushButton(flow_ ? tr("添加本流程参数…") : tr("选择流程并添加参数…"), area);
        add->setObjectName("addDebugParameters");
        connect(add, &QPushButton::clicked, edit_parameters_, &QToolButton::click);
        form_->addWidget(add, 0, Qt::AlignLeft);
    }
    form_->addStretch();
    fields_->setWidget(area);
    if (!active_row_) {
        selected_.reset();
        active_key_.clear();
    }
    QTimer::singleShot(0, area, [this, scroll, restore_focus] {
        fields_->verticalScrollBar()->setValue(scroll);
        if (restore_focus && active_row_ && isVisible()) {
            auto* title = active_row_->findChild<QLabel*>("debugParameterName");
            if (title && title->buddy()) { title->buddy()->setFocus(Qt::OtherFocusReason); }
        }
    });
    int index = configured >= 0 ? configured : first_image;
    if (previous && (!fixed || std::holds_alternative<InputId>(previous->second))) {
        const auto prior=std::ranges::find(channels_,*previous);
        index = prior == channels_.end() ? -1 : static_cast<int>(prior-channels_.begin());
    }
    preview_->set_sources(sources,index);
    rendered_.reset();
    refresh();
}

QString DebugConfiguration::run_label(const RunIdentity& identity) const
{
    const auto& display = *editor_.workspace_image_selection_;
    const auto captured = display.capture_generations.find(identity.snapshot);
    auto text = tr("第 %1 轮 · 快照 %2").arg(identity.run.value()).arg(identity.snapshot.snapshot.value());
    if (captured == display.capture_generations.end() || captured->second != display.edit_generation) {
        text += tr("\n此前配置 · 待重跑");
    }
    return text;
}

void DebugConfiguration::render_image()
{
    const auto pos = preview_->selected_source();
    const auto* channel = pos >= 0 && std::size_t(pos) < channels_.size() ? &channels_[pos] : nullptr;
    const auto target = selected_ ? selected_ : channel ? std::optional{channel->first} : std::nullopt;
    const auto run = target ? editor_.run_controller_->displayed_workflow(target->workflow) : std::nullopt;
    const auto select = [&](int row) {
        const QSignalBlocker block(preview_);
        preview_->select_source(row);
    };
    const auto empty = [&](const QString& text) {
        rendered_.reset();
        if (selected_) { select(-1); }
        preview_->clear_frame();
        preview_->set_provenance(text);
    };
    if (!target || !run) {
        image_context_->setText(target ? tr("等待流程运行") : tr("请选择预览来源"));
        empty(target ? tr("等待流程执行") : tr("请选择预览来源"));
        return;
    }
    const auto& snapshot = run->request().snapshot();
    const auto* flow = find_workflow(snapshot.solution(), target->workflow);
    const auto* node = flow ? find_node(*flow, target->node) : nullptr;
    auto context = tr("%1 › %2 · %3")
        .arg(flow ? label(flow->name) : tr("流程"), node ? label(node->name) : tr("模块"),
            run_label(run->identity()).replace(u'\n', QStringLiteral(" · ")));
    image_context_->setText(context);
    // A later loop iteration can make a previously unique call ambiguous in the same run.
    const auto call = module_invocation(*run, *target, {});
    if (!call) { empty(tr("本轮没有唯一的模块调用")); return; }
    const auto result = run->lookup(*call);
    const auto* record = std::get_if<std::optional<NodeResult>>(&result);
    if (!record || !*record || (*record)->data().status != ExecutionStatus::Succeeded) {
        empty(tr("本轮未产生有效图像"));
        return;
    }
    const auto& identity = (*record)->data().identity;
    image_context_->setText(context + tr(" · 调用 %1").arg(call->invocation.value()));
    if (rendered_ == identity) { return; }

    WorkspaceImageSource source{identity, {}, {}};
    if (!selected_ && std::holds_alternative<OutputId>(channel->second)) {
        // A manually requested output must not fall back to the module's input.
        source.output = std::get<OutputId>(channel->second);
    } else {
        auto candidates = module_image_sources(*run, **record);
        if (selected_) {
            const auto* tool = node ? snapshot.find_tool(*node) : nullptr;
            if (candidates.empty() && tool && !has_image_preview(*tool)) {
                // Text results can use a graphic from their exact upstream invocation.
                candidates = workspace_image_sources(*run, **record);
            }
            if (is_image_output(node)) {
                std::erase_if(candidates, [](const auto& entry) { return !entry.output; });
            }
            if (candidates.empty()) {
                empty(tr("所选参数的模块无可用图像"));
                return;
            }
            const auto preferred = preferred_image_source(*run, candidates);
            if (preferred < 0) { empty(tr("未指定参考图，请选择要查看的输入图像")); return; }
            source = candidates[preferred];
            const auto item = std::ranges::find_if(channels_, [&](const auto& entry) { return matches_channel(entry, source); });
            select(item == channels_.end() ? -1 : static_cast<int>(item - channels_.begin()));
        } else {
            const auto item = std::ranges::find_if(candidates, [&](const auto& entry) { return matches_channel(*channel, entry); });
            if (item == candidates.end()) { empty(tr("本次调用没有该端口的输入图像")); return; }
            source = *item;
        }
    }
    const auto shown = show_image_source(*preview_, *run, source, *call, nullptr, !selected_);
    if (const auto* error = std::get_if<Diagnostic>(&shown)) { empty(label(error->message)); return; }
    rendered_ = identity;
}

void DebugConfiguration::refresh()
{
    auto& controller=*editor_.run_controller_;
    const bool enabled=!editor_.busy_ && !editor_.close_confirmed_ && editor_.writable();
    left_->setEnabled(enabled);
    draft_state_->setText(editor_.scene_->undoStack().isClean() ? QString{} : tr("草稿未保存"));
    if (flow_) {
        const auto* flow=find_workflow(editor_.draft(),*flow_);
        if (!flow) { close(); return; }
        execute_->setEnabled(enabled && controller.can_submit(*flow));
        repeat_->setEnabled(enabled && controller.can_arm_trigger(*flow));
        const auto route = RunController::camera_route_order(editor_.draft(), *flow_);
        repeat_->setText(route.isEmpty() ? tr("启动触发") : tr("布防相机路由"));
        stop_->setText(route.isEmpty() ? tr("停止接收并等待") : tr("撤防本流程"));
        stop_->setEnabled(controller.can_stop_trigger(*flow_));
        const auto manual = controller.cancellable_workflow_runs(*flow_);
        cancel_manual_->setText(tr("取消手动运行（%1）").arg(manual.size()));
        cancel_manual_->setEnabled(!manual.empty());
        cancel_manual_->setToolTip(manual.size() > 1 ? tr("选择要取消的一轮") : tr("仅取消本流程的手动运行"));
        auto context = tr("触发 · %1").arg(controller.trigger_status(*flow_));
        if (!route.isEmpty()) { context += tr(" · 布防顺序 %1").arg(route); }
        else if (!flow->trigger && !repeat_->isEnabled() && !stop_->isEnabled() && controller.can_start()) {
            context += tr(" · 可在通信触发页设置");
        }
        command_context_->setText(context);
    } else {
        const bool no_graph=!editor_.draft().graph;
        execute_->setEnabled(enabled && (no_graph || editor_.solution_actions_.start->isEnabled()));
        const bool continuous = controller.solution_continuous();
        execute_->setText(no_graph ? tr("设置方案入口…") : tr("运行整方案"));
        repeat_->setEnabled(continuous || (enabled && !no_graph && editor_.solution_actions_.continuous->isEnabled()));
        repeat_->setText(continuous ? tr("本轮后停止") : tr("连续运行方案"));
        command_context_->setText(no_graph ? tr("请先设置方案入口与映射")
            : continuous ? tr("整方案连续运行 · 每轮使用独立快照") : tr("操作范围 · 整方案"));
        execute_->setToolTip(no_graph?tr("请先设置方案入口与映射"):tr("执行当前方案"));
        repeat_->setToolTip(no_graph?tr("请先设置方案入口与映射"):tr("连续执行或停止当前方案"));
    }
    const int scroll=results_->verticalScrollBar()->value();
    results_->setRowCount(0);
    for (const auto& f : editor_.draft().workflows) {
        if (flow_ && *flow_!=f.id) { continue; }
        const auto run=controller.displayed_workflow(f.id);
        QString time=tr("等待执行");
        std::optional<WorkflowPublicResult> published;
        if (run) {
            const auto progress=run->inspect();
            const auto* state=std::get_if<RunProgress>(&progress);
            if (state && state->elapsed) { time=QString::number(std::chrono::duration<double,std::milli>(*state->elapsed).count(),'f',3); }
            auto result=run->public_result();
            if (auto* values=std::get_if<WorkflowPublicResult>(&result)) { published=std::move(*values); }
        }
        const auto add=[&](const QString& id,const QString& name,const QString& value) {
            const auto it=visible_.find(label(f.id.to_string())+"/"+id);
            if (it==visible_.end() || !it->second) { return; }
            append_row(results_, {label(f.name)+"."+name, value, run ? run_label(run->identity()) : tr("等待运行")});
            if (run) {
                auto* item = results_->item(results_->rowCount()-1, 1);
                item->setToolTip(tr("%1 · 流程第 %2 轮 · 快照 %3").arg(value)
                    .arg(run->identity().run.value()).arg(run->identity().snapshot.snapshot.value()));
            }
        };
        add("@elapsed",tr("耗时（ms）"),time);
        for (const auto& out : f.interface.outputs) {
            QString value=tr("—");
            if (published) {
                const auto it=std::ranges::find(published->outputs,out.id,&OutputSlot::id);
                if (it!=published->outputs.end()) {
                    if (const auto* published_value=std::get_if<DataValue>(&it->content)) { value=shared_value_text(*published_value); }
                }
            }
            add(label(out.id.text()),label(out.display_name),value);
        }
        if (flow_) {
            for (const auto& field : display_readings(editor_.draft(), f, editor_.registry_, run)) {
                add(reading_key(field), field.name, field.value);
            }
        }
    }
    results_->verticalScrollBar()->setValue(scroll);
    render_image();
}

} // namespace visionpro::ui
