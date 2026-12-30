#include "editor_window.hpp"
#include "formatting_editor.hpp"
#include "empty_solution.hpp"
#include "global_trigger_editor.hpp"
#include "image_archive_dialogs.hpp"

#include "control_scene.hpp"
#include "camera_management_dialog.hpp"
#include "camera_tuning.hpp"
#include "editor_inspector.hpp"
#include "condition_dialog.hpp"
#include "image_panel.hpp"
#include "image_source_strip.hpp"
#include "image_source_fields.hpp"
#include "module_history_panel.hpp"
#include "parameter_transfer.hpp"
#include "workspace_results.hpp"
#include "run_controller.hpp"
#include <QApplication>
#include "run_image.hpp"
#include "run_panel.hpp"
#include "workspace_appearance.hpp"
#include "workspace_icons.hpp"
#include "workspace_toolbox.hpp"
#include "workspace_style.hpp"
#include "workspace_ribbon.hpp"
#include "prototype_icons.hpp"

#include <QtNodes/GraphicsView>
#include <visionpro/core/shared_data.hpp>
#include <QtNodes/internal/NodeGraphicsObject.hpp>
#include <QAbstractSpinBox>
#include <QAction>
#include <QCloseEvent>
#include <QComboBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDir>
#include <QDockWidget>
#include <QFormLayout>
#include <QHash>
#include <QHeaderView>
#include <QInputDialog>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMenuBar>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPointer>
#include <QPushButton>
#include <QResizeEvent>
#include <QTabBar>
#include <QTextEdit>
#include <QStackedWidget>
#include <QTreeWidget>
#include <QSignalBlocker>
#include <QScreen>
#include <QScrollArea>
#include <QSettings>
#include <QSplitter>
#include <QStatusBar>
#include <QStringList>
#include <QThread>
#include <QTime>
#include <QTimer>
#include <QToolBar>
#include <QToolButton>
#include <QUndoStack>
#include <QVBoxLayout>

#include <visionpro/core/id_factory.hpp>
#include <visionpro/core/schema_id_factory.hpp>
#include <visionpro/infrastructure/subgraph_package.hpp>
#include <visionpro/workflow/validation.hpp>

#include <algorithm>
#include <exception>

namespace visionpro::ui {
namespace {
using namespace core;
using namespace workflow;

// Version 1 docked both the main commands and the local run controls as separate rows.
constexpr int workspace_layout_version = 2;

// A QWidgetAction (the tab bar) cannot be reached from the toolbar overflow menu.
// When the canvas is narrow, let ordinary actions move into overflow first.
class WorkflowBar final : public QToolBar {
public:
    using QToolBar::QToolBar;
    std::function<void(bool)> compact_changed;
    QLabel* trigger_status{};

private:
    bool event(QEvent* event) override
    {
        if (trigger_status && (event->type() == QEvent::LayoutRequest || event->type() == QEvent::Resize)) {
            // Let scrollable workflow tabs contract before clipping the status. Keep the
            // stop and workflow list buttons accessible even for very long route names.
            int available = contentsRect().width();
            for (int i = 0; i < layout()->count(); ++i) {
                const auto* item = layout()->itemAt(i);
                if (!item->isEmpty() && item->widget() != trigger_status) {
                    available -= item->minimumSize().width();
                }
            }
            const int text = trigger_status->fontMetrics().horizontalAdvance(trigger_status->text()) + trigger_status->indent();
            const int width = std::clamp(text, 1, std::max(1, available));
            if (trigger_status->minimumWidth() != width) {
                trigger_status->setMinimumWidth(width);
                // Qt skips geometry updates for widgets already in the overflow menu.
                layout()->invalidate();
            }
        }
        return QToolBar::event(event);
    }

    void resizeEvent(QResizeEvent* event) override
    {
        const bool compact = event->size().width() < 285;
        if (compact != compact_ && compact_changed) {
            compact_ = compact;
            compact_changed(compact);
        }
        QToolBar::resizeEvent(event);
    }
    bool compact_{};
};

class PropertiesDialog final : public QDialog {
public:
    explicit PropertiesDialog(QWidget* parent) : QDialog(parent)
    {
        setObjectName(QStringLiteral("propertiesDialog"));
        setWindowFlag(Qt::WindowContextHelpButtonHint, false);
        setSizeGripEnabled(true);
        resize(680, 540);
        auto* layout = new QVBoxLayout(this);
        auto* buttons = new QDialogButtonBox(QDialogButtonBox::Close, this);
        buttons->button(QDialogButtonBox::Close)->setText(tr("关闭"));
        buttons->button(QDialogButtonBox::Close)->setAutoDefault(false);
        layout->addWidget(buttons);
        connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    }

protected:
    void keyPressEvent(QKeyEvent* event) override
    {
        // Inline editors commit on Enter. An unhandled Enter must not activate a different field's button.
        if (event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter) {
            event->accept();
            return;
        }
        QDialog::keyPressEvent(event);
    }
};

QWidget* make_empty_guide(QWidget* canvas, QAction* open,
    const std::function<void(const std::filesystem::path&)>& open_example)
{
    auto* panel = new QWidget(canvas);
    panel->setObjectName("emptyCanvasGuide");
    auto* guide_layout = new QVBoxLayout(canvas);
    guide_layout->setContentsMargins(0, 0, 0, 0);
    guide_layout->addWidget(panel, 0, Qt::AlignCenter);
    auto* guide = new QVBoxLayout(panel);
    guide->setContentsMargins(0, 0, 0, 0);
    guide->setSpacing(12);
    auto* hint = new QLabel(QObject::tr("从左侧工具箱拖入模块，或双击模块添加"), panel);
    hint->setAlignment(Qt::AlignCenter);
    guide->addWidget(hint);
    auto* links = new QHBoxLayout;
    links->setSpacing(12);
    links->addStretch();
    auto* browse = new QToolButton(panel);
    browse->setText(QObject::tr("打开方案"));
    browse->setObjectName("emptyCanvasOpen");
    QObject::connect(browse, &QToolButton::clicked, open, &QAction::trigger);
    links->addWidget(browse);
    // Preview bundles may include an editable example next to bin/. Never auto-open it.
    const QDir example(QCoreApplication::applicationDirPath() + QStringLiteral("/../blob-analysis"));
    if (example.exists(QStringLiteral("solution.json"))) {
        auto* sample = new QToolButton(panel);
        sample->setText(QObject::tr("打开示例流程"));
        sample->setObjectName("emptyCanvasExample");
        QObject::connect(sample, &QToolButton::clicked, panel, [open_example, example] {
            open_example(std::filesystem::path(example.absolutePath().toStdU16String()));
        });
        links->addWidget(sample);
    }
    links->addStretch();
    guide->addLayout(links);
    panel->setStyleSheet(QStringLiteral(R"(
        QLabel { color: #c7c9cc; font-size: 13px; }
        QToolButton { background: #383a3d; color: #e7e8ea; border: 1px solid #64676b; padding: 5px 14px; }
        QToolButton:hover, QToolButton:focus { background: #494b4f; border-color: #fc8415; }
        #emptyCanvasExample { color: #ffb878; }
    )"));
    return panel;
}

QWidget* panel_header(QDockWidget* owner, QTabBar* tabs, QToolButton* collapse = nullptr)
{
    auto* header = new QWidget(owner);
    header->setObjectName(QStringLiteral("workspacePanelHeader"));
    header->setAttribute(Qt::WA_StyledBackground);
    auto* layout = new QVBoxLayout(header);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);
    auto* row = new QHBoxLayout;
    row->setContentsMargins(0, 0, 4, 0);
    tabs->setExpanding(false);
    tabs->setDrawBase(false);
    row->addWidget(tabs, 1);
    if (collapse) { row->addWidget(collapse); }
    layout->addLayout(row);
    header->setMinimumHeight(std::max(workspace_size::header_height, tabs->fontMetrics().height() + workspace_size::gap));
    return header;
}

std::optional<std::string> ask_name(QWidget* owner, const QString& title, const QString& initial = {})
{
    bool accepted = false;
    const auto name = QInputDialog::getText(owner, title, QObject::tr("名称"), QLineEdit::Normal, initial, &accepted).trimmed();
    if (!accepted || name.isEmpty()) { return std::nullopt; }
    return name.toStdString();
}

QString diagnostic_location(const Solution& draft, const DiagnosticLocation& location)
{
    QStringList parts;
    const auto* flow = location.workflow ? find_workflow(draft, *location.workflow) : nullptr;
    if (flow) {
        parts.push_back(QString::fromStdString(flow->name));
        if (location.node) {
            const auto* node = find_node(*flow, *location.node);
            parts.push_back(QString::fromStdString(node ? node->name : location.node->to_string()));
        }
    }
    if (location.input) { parts.push_back(QString::fromStdString(std::string(location.input->text()))); }
    if (location.parameter) { parts.push_back(QString::fromStdString(std::string(location.parameter->text()))); }
    return parts.join(QStringLiteral(" / "));
}
} // namespace

EditorWindow::EditorWindow(Solution draft, ToolRegistry registry, QWidget* parent, QSettings* layout_settings)
    : QMainWindow(parent), registry_(std::move(registry)), layout_settings_(layout_settings)
{
    initialize_workspace_appearance();
    setPalette(workbench_palette());
    setFont(workspace_font());
    resize(1440, 800);
    validation_timer_ = new QTimer(this);
    validation_timer_->setSingleShot(true);
    validation_timer_->setInterval(90);
    connect(validation_timer_, &QTimer::timeout, this, [this] { validate_draft(); });
    create_docks();
    properties_dialog_ = new PropertiesDialog(this);
    auto* buttons = properties_dialog_->findChild<QDialogButtonBox*>();
    configured_debug_ = buttons->addButton(tr("调试本模块"), QDialogButtonBox::ActionRole);
    configured_debug_->setObjectName(QStringLiteral("debugConfiguredNode"));
    configured_debug_->setShortcut(QKeySequence(Qt::CTRL | Qt::Key_F5));
    configured_debug_->setAutoDefault(false);
    configured_status_ = new QLabel(properties_dialog_);
    configured_status_->setObjectName(QStringLiteral("configuredRunStatus"));
    static_cast<QVBoxLayout*>(properties_dialog_->layout())->insertWidget(0, configured_status_);
    connect(configured_debug_, &QPushButton::clicked, this, [this] {
        if (const auto target = inspector_->pinned_node()) {
            start_run(inspector_->active_debug() ? DebugStatePolicy::Active : DebugStatePolicy::Isolated, target);
        }
    });
    connect(properties_dialog_, &QDialog::finished, this, [this] {
        configure_source_window(*properties_dialog_, false);
        inspector_->pin({});
    });
    create_actions();
    create_log_bar();
    replace_canvas(std::move(draft));
    default_window_state_ = saveState(workspace_layout_version);
    default_canvas_state_ = canvas_host_->saveState(workspace_layout_version);
    restore_workspace_layout();
}

EditorWindow::~EditorWindow()
{
    // The parameter editors borrow the inspector and the active document.
    for (auto* dialog : findChildren<CameraManagementDialog*>()) { delete dialog; }
    delete branch_dialog_.data();
    delete formatting_dialog_.data();
    delete condition_dialog_.data();
    delete comprehensive_.data();
    for (auto& [id, dialog] : flow_settings_) { delete dialog.data(); }
    if (scene_) {
        disconnect(scene_.get(), nullptr, this, nullptr);
        disconnect(&scene_->undoStack(), nullptr, this, nullptr);
    }
    delete inspector_;
    delete view_;
    scene_.reset();
    model_.reset();
}

const Solution& EditorWindow::draft() const noexcept { return model_->draft(); }

bool EditorWindow::writable() const noexcept
{ return !source_ || source_->can_save(); }

bool EditorWindow::event(QEvent* event)
{
    // Editable fields normally claim these themselves. Also keep unhandled keys
    // (e.g. Delete in a read-only text view) from reaching the graph actions.
    if (event->type() == QEvent::ShortcutOverride) {
        const auto* key = static_cast<QKeyEvent*>(event);
        if (key->matches(QKeySequence::Copy) || key->matches(QKeySequence::Paste) || key->matches(QKeySequence::Delete)) {
            auto* focus = QApplication::focusWidget();
            if (qobject_cast<QLineEdit*>(focus) || qobject_cast<QTextEdit*>(focus)
                || qobject_cast<QPlainTextEdit*>(focus) || qobject_cast<QAbstractSpinBox*>(focus)) {
                event->accept();
                return true;
            }
        }
    }
    return QMainWindow::event(event);
}

QAction* EditorWindow::action(QMenu& menu, const QString& label, const char* name, Continuation invoke,
    const QKeySequence& shortcut)
{
    auto* item = menu.addAction(label);
    item->setObjectName(QString::fromLatin1(name));
    item->setShortcut(shortcut);
    connect(item, &QAction::triggered, this, [this, invoke = std::move(invoke)] {
        try { invoke(); }
        catch (const std::exception& error) { report_error(QString::fromUtf8(error.what())); }
        catch (...) { report_error(QStringLiteral("编辑操作失败。")); }
    });
    return item;
}

void EditorWindow::create_actions()
{
    auto* ribbon = new WorkspaceRibbon(this);
    setMenuWidget(ribbon);
    auto* menus = ribbon->menu;
    auto& file = *menus->addMenu(tr("文件"));
    auto& settings = *menus->addMenu(tr("设置"));
    auto& utilities = *menus->addMenu(tr("工具"));
    auto& view = *menus->addMenu(tr("系统"));
    new_ = action(file, tr("新建方案…"), "newSolution",
        [this] { confirm_replacement([this] { make_new_document(); }); }, QKeySequence::New);
    open_ = action(file, tr("打开方案…"), "openSolution", [this] { choose_open(); }, QKeySequence::Open);
    save_ = action(file, tr("保存方案"), "saveSolution", [this] { save_document(); }, QKeySequence::Save);
    save_as_ = action(file, tr("另存为…"), "saveSolutionAs",
        [this] { choose_transfer(infrastructure::SolutionTransfer::SaveAs); }, QKeySequence::SaveAs);
    independent_copy_ = action(file, tr("保存独立副本…"), "saveIndependentCopy",
        [this] { choose_transfer(infrastructure::SolutionTransfer::IndependentCopy); });
    file.addSeparator();
    export_workflow_ = action(file, tr("导出当前流程…"), "exportWorkflow",
        [this] { if (const auto flow = model_->workflow_id()) { choose_subgraph_export(*flow); } });
    export_group_ = action(file, tr("导出选中的工具组…"), "exportGroup",
        [this] {
            const auto selected = scene_->selected_nodes();
            if (selected.size() == 1 && model_->workflow_id()) { choose_subgraph_export(*model_->workflow_id(), selected.front()); }
        });
    import_subgraph_ = action(file, tr("导入子图包…"), "importSubgraph",
        [this] { choose_subgraph_import(); });
    file.addSeparator();
    resource_copy_ = action(file, tr("复制资源到方案…"), "copyResource", [this] { choose_resource_copy(); });
    resource_root_ = action(file, tr("设置资源根目录…"), "setResourceRoot", [this] { choose_resource_root(); });
    resources_ = action(file, tr("方案资源…"), "solutionResources", [this] { show_solution_resources(); });
    cameras_ = action(file, tr("相机管理…"), "globalCameraManagement",
        [this] { show_solution_resources(ResourceView::Cameras); }, QKeySequence(Qt::ALT | Qt::Key_C));
    communication_ = action(file, tr("通信管理…"), "communicationManagement", [this] { show_solution_resources(ResourceView::Communication); });
    file.addSeparator();
    action(file, tr("退出"), "exitEditor", [this] { close(); }, QKeySequence::Quit);

    auto& edit = *utilities.addMenu(tr("编辑(&E)"));
    undo_ = action(edit, tr("撤销"), "undoDraft", [this] { scene_->undoStack().undo(); }, QKeySequence::Undo);
    redo_ = action(edit, tr("重做"), "redoDraft", [this] { scene_->undoStack().redo(); }, QKeySequence::Redo);
    copy_ = action(edit, tr("复制节点"), "copyNodes", [this] { scene_->copy_selected_nodes(); }, QKeySequence::Copy);
    paste_ = action(edit, tr("粘贴节点"), "pasteNodes", [this] { scene_->paste_nodes(); }, QKeySequence::Paste);
    edit.addSeparator();
    rename_ = action(edit, tr("重命名方案…"), "renameSolution", [this] {
        const auto name = ask_name(this, tr("重命名方案"), QString::fromStdString(draft().name));
        if (!name || *name == draft().name) { return; }
        scene_->edit_draft(QStringLiteral("Rename solution"), [&](Solution& candidate) -> Result<std::monostate> {
            candidate.name = *name;
            return std::monostate{};
        });
    });
    add_frame_ = action(edit, tr("添加坐标系…"), "addCoordinateFrame", [this] { add_coordinate_frame(); });

    auto& graph = *utilities.addMenu(tr("流程(&W)"));
    new_workflow_ = action(graph, tr("添加流程…"), "addWorkflow", [this] {
        const auto valid = document_edit_guard();
        if (const auto name = ask_name(this, tr("新建流程"), tr("流程"))) {
            if (valid()) { scene_->add_workflow(*name); }
        }
    });
    remove_workflow_ = action(graph, tr("移除当前流程"), "removeWorkflow", [this] {
        if (const auto id = model_->workflow_id()) { confirm_workflow_removal(*id); }
    });
    add_tool_ = action(graph, tr("添加选中工具"), "addTool", [this] {
        add_workspace_tool(tools_->selected_type());
    });
    connect(tools_, &WorkspaceToolbox::toolActivated, add_tool_, &QAction::trigger);
    connect(tools_, &WorkspaceToolbox::selectionChanged, this, [this] {
        add_tool_->setEnabled(tools_->isEnabled() && !tools_->selected_type().isEmpty());
    });
    add_group_ = action(graph, tr("添加工具组…"), "addGroup", [this] {
        if (const auto name = ask_name(this, tr("新建工具组"), tr("工具组"))) {
            scene_->add_group(*name, view_->view_center(), ControlScene::GroupKind::Group, true);
        }
    });
    add_loop_ = action(graph, tr("添加循环…"), "addLoop", [this] {
        if (const auto name = ask_name(this, tr("新建循环"), tr("循环"))) {
            scene_->add_group(*name, view_->view_center(), ControlScene::GroupKind::Loop, true);
        }
    });
    connect_steps_ = action(graph, tr("连接执行步骤…"), "connectSteps",
        [this] { choose_control_connection(); }, QKeySequence(Qt::CTRL | Qt::Key_L));
    remove_nodes_ = action(graph, tr("删除选中节点"), "removeNodes", [this] {
        scene_->remove_selected_nodes();
    }, QKeySequence::Delete);
    remove_link_ = action(graph, tr("删除选中连线"), "removeLink", [this] {
        if (const auto link = scene_->selected_control()) { scene_->remove_control(*link); }
    }, QKeySequence::Delete);
    up_ = action(graph, tr("返回上层"), "parentGroup", [this] { scene_->parent_scope(); });
    arrange_ = action(graph, tr("整理当前层级"), "arrangeScope", [this] { scene_->arrange_scope(); });
    auto* props = action(graph, tr("模块属性…"), "showProperties", [this] { show_properties(); });
    auto* flow_props = action(graph, tr("流程属性…"), "workflowProperties", [this] {
        scene_->clearSelection();
        show_properties();
    });

    create_run_actions(*utilities.addMenu(tr("运行(&R)")));
    utilities.addSeparator();
    settings.addAction(cameras_);
    settings.addAction(communication_);
    global_triggers_ = action(settings, tr("全局触发…"), "globalTriggerManagement", [this] {
        edit_global_triggers(this, *model_, *scene_, *run_controller_, writable());
    });
    global_triggers_->setToolTip(tr("配置接收事件或上传字符串触发的流程"));
    action(settings, tr("本机通信切换…"), "switchSettings", [this] { show_switch_settings(); });
    settings.addSeparator();
    action(settings, tr("方案入口与映射…"), "solutionGraph", [this] { show_solution_graph(); });
    flow_settings_action_ = action(graph, tr("流程设置…"), "flowSettings", [this] {
        if (const auto id = model_->workflow_id()) { show_debug_configuration(*id); }
    });
    auto* comprehensive = action(settings, tr("综合配置"), "comprehensiveConfig", [this] { show_debug_configuration(); });
    runtime_design_ = action(settings, tr("运行界面设计"), "runtimeDesigner", [this] { show_runtime_designer(); });
    runtime_mode_ = action(settings, tr("运行模式"), "runtimeMode", [this] { show_runtime_mode(); });
    archive_policy_ = action(settings, tr("采集策略…"), "imageArchiveSettings", [this] {
        edit_archive_policy(this, draft().image_archive, [this](auto policy) {
            scene_->edit_draft(tr("修改大文件存图策略"), [policy=std::move(policy)](Solution& solution) -> Result<std::monostate> {
                solution.image_archive = policy;
                return std::monostate{};
            });
        });
    });
    clear_results_ = action(utilities, tr("清空结果"), "clearSolutionResults", [this] {
        if (!run_controller_->clear_retained_results()) { show_status(tr("请先停止运行和触发任务")); return; }
        results_->clear_records();
        module_history_->update_runs({});
        scene_->display_runs({}, {});
        auto& selection = *workspace_image_selection_;
        selection.mode = WorkspaceImageSelection::Mode::Follow;
        selection.consumer.reset();
        selection.sources.clear();
        selection.rendered_index = -2;
        images_->set_manual_view(false);
        images_->set_sources({}, -1);
        images_->clear_frame();
        show_status(tr("已清空当前方案的执行结果"));
    });
    flush_archive_ = action(utilities, tr("完成存图队列写入"), "flushImageArchive", [this] { run_controller_->flush_archive(); });
    action(utilities, tr("存图大数据解压…"), "imagePackageTool", [this] { open_image_packages(this); });
    inspect_flow_ = view.addAction(tr("查看流程图像及双画面对照"));
    inspect_flow_->setObjectName(QStringLiteral("inspectFlowImage"));
    inspect_flow_->setCheckable(true);
    connect(inspect_flow_, &QAction::toggled, results_, &WorkspaceResults::set_flow_inspection);
    show_history_ = view.addAction(tr("显示结果面板"));
    show_history_->setObjectName(QStringLiteral("showResultPanel"));
    show_history_->setCheckable(true);
    show_history_->setChecked(true);
    connect(show_history_, &QAction::toggled, result_history_dock_, &QWidget::setVisible);
    action(view, tr("恢复默认布局"), "resetWorkspaceLayout", [this] { restore_default_layout(); });
    view.addSeparator();
    view.addAction(props);
    for (auto* dock : {diagnostics_dock_, run_dock_}) {
        view.addAction(dock->toggleViewAction());
    }
    view.addSeparator();
    preview_image_ = action(view, tr("打开图像…"), "openPreviewImage", [this] { choose_preview_image(); });
    preview_resource_ = action(view, tr("打开图像资源…"), "openPreviewResource",
        [this] { choose_preview_resource(); });
    preview_roi_ = action(view, tr("预览选中 ROI"), "previewSelectedRoi",
        [this] { preview_selected_roi(); });
    view.addSeparator();
    remove_invalid_link_ = action(view, tr("移除诊断指示的控制线"), "removeDiagnosedLink",
        [this] { remove_diagnosed_link(); });

    auto& help = *menus->addMenu(tr("帮助"));
    auto* reference = action(help, tr("开发参考"), "workspaceGuide", [this] {
        QMessageBox guide(QMessageBox::NoIcon, tr("开发参考"), tr("工作台快捷操作"), QMessageBox::Close, this);
        guide.setInformativeText(tr(
            "从左侧选择工具分类，双击模块或将它拖入画布。拖动节点可调整位置，锁定布局后仍可双击编辑参数。\n\n"
            "F5 运行当前流程，Ctrl+F5 调试所选模块。顶部运行按钮控制整方案，流程页签内的按钮控制当前流程。\n\n"
            "Alt+C 打开相机管理。在通信管理中添加设备、设置收发事件并启动监听，在全局触发中指定执行目标。"));
        guide.button(QMessageBox::Close)->setText(tr("关闭"));
        guide.exec();
    }, QKeySequence::HelpContents);
    auto* toolbar = toolbar_ = ribbon->commands;
    view.addAction(toolbar->toggleViewAction());
    auto quick = [toolbar](QAction* action, const char* name, int limit = 0) {
        action->setIcon(prototype_toolbar_icon(QString::fromLatin1(name), limit));
        toolbar->addAction(action);
        auto* button = qobject_cast<QToolButton*>(toolbar->widgetForAction(action));
        button->setAccessibleName(action->iconText());
        return button;
    };
    quick(save_, "save");
    quick(open_, "open", 27);
    quick(undo_, "undo");
    quick(redo_, "redo");
    lock_layout_ = graph.addAction(tr("锁定流程布局"));
    lock_layout_->setObjectName("lockWorkflowLayout");
    lock_layout_->setCheckable(true);
    connect(lock_layout_, &QAction::toggled, this, [this](bool locked) {
        lock_layout_->setToolTip(locked ? tr("解锁流程布局") : tr("锁定流程布局"));
        if (scene_) {
            scene_->set_layout_locked(locked);
            refresh_actions();
        }
    });
    quick(lock_layout_, "lock");
    toolbar->addSeparator();
    cameras_->setIconText(tr("相机管理"));
    quick(cameras_, "camera")->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    toolbar->addSeparator();
    resources_->setToolTip(tr("全局变量与方案资源"));
    quick(resources_, "variables");
    quick(communication_, "communication");
    quick(global_triggers_, "trigger");
    toolbar->addSeparator();
    auto* scripts = new QAction(tr("全局脚本"), toolbar);
    scripts->setObjectName("globalScripts");
    scripts->setToolTip(tr("全局脚本（当前版本未提供）"));
    scripts->setEnabled(false);
    quick(scripts, "script");
    toolbar->addSeparator();
    quick(clear_results_, "clear", 25);
    quick(solution_actions_.start, "run");
    auto* repeat = quick(solution_actions_.continuous, "repeat");
    connect(solution_actions_.continuous, &QAction::changed, repeat,
        [this, repeat, play = prototype_toolbar_icon("repeat"), stop = prototype_icon("Square")] {
            repeat->setIcon(run_controller_->solution_continuous() ? stop : play);
            repeat->setAccessibleName(solution_actions_.continuous->iconText());
        });
    solution_actions_.stop->setIcon(prototype_icon("Square", QColor(0xff9672)));
    toolbar->addAction(solution_actions_.stop);
    toolbar->addSeparator();
    quick(comprehensive, "configure", 27);
    quick(runtime_design_, "designer", 24);
    auto* stretch = new QWidget(toolbar);
    stretch->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
    toolbar->addWidget(stretch);
    auto add_label = [toolbar](QAction* action, const char* icon, QColor color) {
        action->setIcon(prototype_icon(QString::fromLatin1(icon), color));
        // Direct children of QToolBar inherit its 31 px icon size, including text buttons.
        auto* holder = new QWidget(toolbar);
        auto* layout = new QHBoxLayout(holder);
        layout->setContentsMargins(0, 0, 0, 0);
        auto* button = new QToolButton(holder);
        button->setDefaultAction(action);
        button->setIconSize({16, 16});
        button->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
        button->setAccessibleName(action->text());
        layout->addWidget(button);
        toolbar->addWidget(holder);
        return button;
    };
    add_label(reference, "BookOpen", QColor(0xf3b87b))->setObjectName("guideButton");
    toolbar->addSeparator();
    add_label(runtime_mode_, "PanelRight", QColor(0xd5d6d9));

    auto* title = ribbon->title;
    auto* title_layout = new QHBoxLayout(title);
    title_layout->setContentsMargins(0, 0, 2, 0);
    title_layout->setSpacing(2);
    solution_name_ = new QToolButton(title);
    solution_name_->setObjectName("solutionName");
    connect(solution_name_, &QToolButton::clicked, rename_, &QAction::trigger);
    title_layout->addWidget(solution_name_);
    document_role_ = new QLabel(title);
    document_role_->setObjectName("documentRole");
    title_layout->addWidget(document_role_);
    auto top_button = [&](const char* name, const QString& tip, const QIcon& icon) {
        auto* button = new QToolButton(title);
        button->setObjectName(QString::fromLatin1(name));
        button->setToolTip(tip);
        button->setAccessibleName(tip);
        button->setIcon(icon);
        button->setIconSize({15, 15});
        title_layout->addWidget(button);
        return button;
    };
    auto* history = top_button("showRunInfo", tr("运行信息"), prototype_icon("History"));
    connect(history, &QToolButton::clicked, this, [this] { run_dock_->show(); run_dock_->raise(); });
    auto* fold = top_button("toggleWorkspaceToolbar", tr("折叠快捷工具栏"), prototype_icon("ChevronUp"));
    const auto update_fold = [fold](bool visible) {
        fold->setIcon(prototype_icon(visible ? "ChevronUp" : "ChevronDown"));
        fold->setToolTip(visible ? tr("折叠快捷工具栏") : tr("展开快捷工具栏"));
        fold->setAccessibleName(fold->toolTip());
    };
    connect(toolbar, &QToolBar::visibilityChanged, fold, update_fold);
    update_fold(!toolbar->isHidden());
    connect(fold, &QToolButton::clicked, toolbar->toggleViewAction(), &QAction::trigger);
    auto* full = top_button("toggleWorkspaceFullScreen", tr("切换全屏（F11）"),
        workspace_toolbar_icon(WorkspaceIcon::Fullscreen));
    full->setShortcut(QKeySequence(Qt::Key_F11));
    connect(full, &QToolButton::clicked, this, [this] {
        setWindowState(windowState() ^ Qt::WindowFullScreen);
    });
    auto* close = top_button("closeWorkspace", tr("退出"), prototype_icon("X"));
    close->setVisible(isFullScreen());
    connect(close, &QToolButton::clicked, this, &QWidget::close);
    style_workspace_bars(*menus, *toolbar, *statusBar());
    title->setStyleSheet(menus->styleSheet());

    workspace_trigger_ = action(graph, tr("启动当前流程触发"), "startWorkspaceTrigger", [this, flow_props] {
        if (arm_trigger_->isEnabled()) { arm_trigger_->trigger(); }
        else {
            flow_props->trigger();
            show_status(tr("请先在流程属性中配置连续时钟或外部触发源。"));
        }
    });
    properties_dialog_->addActions({undo_, redo_, save_, run_workflow_, cancel_run_});

    auto* strip = new WorkflowBar(tr("流程栏"), canvas_host_);
    strip->setObjectName("workflowBar");
    strip->setMovable(false);
    strip->setFloatable(false);
    strip->setFixedHeight(36);
    strip->setIconSize({17, 17});
    canvas_host_->addToolBar(strip);
    overview_action_ = strip->addAction(prototype_icon("Workflow"), tr("所有流程"));
    overview_action_->setObjectName("showSolutionOverview");
    overview_action_->setCheckable(true);
    connect(overview_action_, &QAction::triggered, this, &EditorWindow::set_overview_visible);
    flow_settings_action_->setIcon(prototype_icon("Settings"));
    strip->addAction(flow_settings_action_);
    auto* variables = strip->addAction(prototype_icon("Braces"), tr("变量与方案资源"));
    connect(variables, &QAction::triggered, resources_, &QAction::trigger);
    connect(resources_, &QAction::enabledChanged, variables, &QAction::setEnabled);
    up_->setIcon(prototype_icon("ChevronUp"));
    strip->addAction(up_);
    scope_path_ = new QLabel(strip);
    scope_path_->setTextFormat(Qt::PlainText);
    strip->addWidget(scope_path_);
    workflows_ = make_workspace_tab_bar(strip);
    workflows_->setObjectName("workflowSelector");
    workflows_->setAccessibleName(tr("方案中的流程"));
    workflows_->setDocumentMode(true);
    workflows_->setDrawBase(false);
    workflows_->setExpanding(false);
    workflows_->setElideMode(Qt::ElideMiddle);
    workflows_->setUsesScrollButtons(true);
    workflows_->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Preferred);
    strip->addWidget(workflows_);
    connect(workflows_, &QTabBar::tabBarClicked, this, [this](int row) {
        if (row >= 0) set_overview_visible(false);
    });
    connect(workflows_, &QTabBar::currentChanged, this, [this](int row) {
        if (!scene_ || row < 0) return;
        set_overview_visible(false);
        auto id = IdFactory::parse<WorkflowId>(workflows_->tabData(row).toString().toStdString());
        if (const auto* target = std::get_if<WorkflowId>(&id)) scene_->select_workflow(*target);
    });

    // The selected tab owns the compact local commands. They move with selection.
    flow_commands_ = new QToolBar(tr("当前流程操作"), workflows_);
    flow_commands_->setObjectName("workflowRunBar");
    flow_commands_->setMovable(false);
    flow_commands_->setFloatable(false);
    flow_commands_->setIconSize({16, 16});
    auto* clear = flow_commands_->addAction(prototype_icon("Trash2"), tr("清空结果"));
    connect(clear, &QAction::triggered, clear_results_, &QAction::trigger);
    connect(clear_results_, &QAction::enabledChanged, clear, &QAction::setEnabled);
    run_workflow_->setIcon(prototype_icon("CirclePlay", Qt::white));
    flow_commands_->addAction(run_workflow_);
    cancel_workflow_->setIcon(prototype_icon("Square", QColor(0xff9672)));
    flow_commands_->addAction(cancel_workflow_);
    workspace_trigger_->setIcon(prototype_icon("Play"));
    flow_commands_->addAction(workspace_trigger_);
    flow_commands_->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
    flow_commands_->hide();
    bind_workflow_menu(workflows_);

    new_workflow_->setIcon(prototype_icon("Plus"));
    strip->addAction(new_workflow_);
    strip->compact_changed = [this, strip, variables](bool compact) {
        strip->insertActions(compact ? new_workflow_ : up_, {flow_settings_action_, variables});
        scope_path_->setVisible(!compact);
    };
    auto* stop_trigger = new QToolButton(strip);
    stop_trigger->setObjectName("stopWorkflowTrigger");
    drain_trigger_->setIcon(prototype_icon("Square", QColor(0xff9672)));
    stop_trigger->setDefaultAction(drain_trigger_);
    stop_trigger->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    stop_trigger->setPopupMode(QToolButton::MenuButtonPopup);
    auto* strategies = new QMenu(stop_trigger);
    strategies->addAction(drain_trigger_);
    strategies->addAction(cancel_trigger_);
    stop_trigger->setMenu(strategies);
    trigger_stop_button_ = strip->addWidget(stop_trigger);
    route_status_ = new QLabel(strip);
    route_status_->setObjectName("workflowTriggerStatus");
    route_status_->setTextFormat(Qt::PlainText);
    route_status_->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
    strip->trigger_status = route_status_;
    route_status_->setIndent(6);
    route_status_widget_ = strip->addWidget(route_status_);
    auto* space = new QWidget(strip);
    space->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
    strip->addWidget(space);
    auto* manage = new QToolButton(strip);
    manage->setObjectName("workflowList");
    manage->setIcon(prototype_icon("ChevronDown"));
    manage->setToolTip(tr("切换或管理流程"));
    manage->setAccessibleName(manage->toolTip());
    manage->setPopupMode(QToolButton::InstantPopup);
    auto* management = new QMenu(manage);
    connect(management, &QMenu::aboutToShow, this, [this, management, flow_props] {
        management->clear();
        for (const auto& flow : draft().workflows) {
            auto* select = management->addAction(QString::fromStdString(flow.name).replace(u'&', "&&"));
            select->setCheckable(true);
            select->setChecked(model_->workflow_id() == flow.id && !overview_action_->isChecked());
            connect(select, &QAction::triggered, this, [this, id = flow.id] {
                set_overview_visible(false);
                scene_->select_workflow(id);
            });
        }
        management->addSeparator();
        management->addActions({flow_settings_action_, flow_props, arrange_, remove_workflow_});
    });
    manage->setMenu(management);
    strip->addWidget(manage);
    strip->setStyleSheet(QStringLiteral(R"(
        #workflowBar { background: #424447; border: none; border-bottom: 1px solid #2e3033; padding: 0; spacing: 0; min-height: 35px; }
        #workflowRunBar { background: transparent; border: none; padding: 0; spacing: 0; }
        QToolButton, QLabel { color: #d1d2d3; }
        QToolButton { background: transparent; border: none; padding: 3px 5px; }
        #workflowRunBar QToolButton { padding: 3px; }
        #workflowList::menu-indicator { image: none; }
        QToolButton:disabled { color: #aaadb2; }
        QToolButton:hover, QToolButton:checked { background: #63666a; }
        QToolButton:focus { border-bottom: 2px solid #ef8623; }
        #workflowSelector::tab { color: #b6b9be; background: #424447; font-size: 13px; border-right: 1px solid #343639; padding: 0 10px; height: 35px; }
        #workflowSelector::tab:selected { color: white; background: #55575a; font-weight: 600; }
    )"));
}

void EditorWindow::create_log_bar()
{
    auto* history = new QDialog(this);
    history->setWindowTitle(tr("工作区日志"));
    history->setPalette(workbench_palette());
    history->resize(650, 320);
    auto* layout = new QVBoxLayout(history);
    event_history_ = new QPlainTextEdit(history);
    event_history_->setObjectName(QStringLiteral("workspaceEventHistory"));
    event_history_->setReadOnly(true);
    event_history_->setMaximumBlockCount(200);
    layout->addWidget(event_history_);

    last_event_ = new QLabel(statusBar());
    last_event_->setTextFormat(Qt::PlainText);
    last_event_->setFont(workspace_font(WorkspaceText::Secondary));
    last_event_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    statusBar()->addWidget(last_event_, 1);
    solution_run_status_ = new QLabel(statusBar());
    solution_run_status_->setObjectName(QStringLiteral("solutionRunStatus"));
    solution_run_status_->setAccessibleName(tr("方案运行状态"));
    statusBar()->addPermanentWidget(solution_run_status_);
    listener_status_ = new QToolButton(statusBar());
    listener_status_->setObjectName(QStringLiteral("workspaceCommunicationStatus"));
    listener_status_->setIcon(workspace_toolbar_icon(WorkspaceIcon::Communication));
    listener_status_->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    connect(listener_status_, &QToolButton::clicked, communication_, &QAction::trigger);
    statusBar()->addPermanentWidget(listener_status_);
    auto* logs = new QToolButton(statusBar());
    logs->setObjectName(QStringLiteral("openWorkspaceLog"));
    logs->setText(tr("日志"));
    logs->setIcon(workspace_toolbar_icon(WorkspaceIcon::Details));
    logs->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    logs->setToolTip(tr("查看当前方案的工作区日志"));
    statusBar()->addPermanentWidget(logs);
    connect(logs, &QToolButton::clicked, history, [history] {
        history->show();
        history->raise();
        history->activateWindow();
    });
}

void EditorWindow::record_event(const QString& message)
{
    const auto entry = QTime::currentTime().toString(QStringLiteral("HH:mm:ss")) + QStringLiteral("  ") + message.simplified();
    event_history_->appendPlainText(entry);
    last_event_->setText(entry);
    last_event_->setToolTip(entry);
}

void EditorWindow::create_docks()
{
    auto* columns = new QSplitter(Qt::Horizontal, this);
    workspace_splitter_ = columns;
    columns->setHandleWidth(workspace_size::splitter);
    columns->setObjectName(QStringLiteral("workspaceSplitter"));
    columns->setChildrenCollapsible(false);
    setCentralWidget(columns);

    auto* toolbox = new QWidget(columns);
    toolbox->setObjectName(QStringLiteral("nodeToolbox"));
    toolbox->setFixedWidth(WorkspaceToolbox::rail_width);
    tools_ = new WorkspaceToolbox(registry_, this);
    tools_->attach_to_slot(*toolbox);

    // Diagnostics dock beneath the canvas, leaving the image and history visible.
    auto* editor = new QWidget(columns);
    editor->setObjectName(QStringLiteral("flowWorkspace"));
    auto* editor_layout = new QVBoxLayout(editor);
    editor_layout->setSizeConstraint(QLayout::SetMinimumSize);
    editor_layout->setContentsMargins(0, 0, 0, 0);
    editor_layout->setSpacing(0);
    canvas_host_ = new QMainWindow(editor);
    canvas_host_->setWindowFlags(Qt::Widget);
    work_pages_ = new QStackedWidget(canvas_host_);
    work_pages_->setObjectName(QStringLiteral("workspacePages"));
    canvas_host_->setCentralWidget(work_pages_);
    overview_ = new QTreeWidget(work_pages_);
    overview_->setObjectName(QStringLiteral("solutionOverview"));
    overview_->setAccessibleName(tr("方案总览"));
    overview_->setHeaderLabels({tr("流程与关系"), tr("定义 / 本轮状态")});
    overview_->setAlternatingRowColors(true);
    overview_->setUniformRowHeights(true);
    overview_page_ = new QWidget(work_pages_);
    auto* overview_layout = new QVBoxLayout(overview_page_);
    auto* overview_title = new QHBoxLayout;
    auto* title = new QLabel(tr("所有流程"), overview_page_);
    title->setFont(workspace_font(WorkspaceText::Category));
    overview_title->addWidget(title);
    overview_title->addStretch();
    auto* graph = new QPushButton(tr("方案入口与映射…"), overview_page_);
    connect(graph, &QPushButton::clicked, this, [this] { show_solution_graph(); });
    overview_title->addWidget(graph);
    overview_layout->addLayout(overview_title);
    auto* scroll = new QScrollArea(overview_page_);
    scroll->setWidgetResizable(true);
    flow_cards_ = new QWidget(scroll);
    flow_cards_->setObjectName(QStringLiteral("workflowCards"));
    auto* card_layout = new QGridLayout(flow_cards_);
    card_layout->setAlignment(Qt::AlignTop);
    card_layout->setColumnStretch(0, 1);
    card_layout->setColumnStretch(1, 1);
    scroll->setWidget(flow_cards_);
    bind_overview_menu(scroll->viewport());
    overview_layout->addWidget(scroll, 1);
    auto* details = new QToolButton(overview_page_);
    details->setText(tr("流程关系与运行报告"));
    details->setCheckable(true);
    details->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    details->setArrowType(Qt::RightArrow);
    overview_layout->addWidget(details);
    overview_layout->addWidget(overview_, 1);
    overview_->hide();
    connect(details, &QToolButton::toggled, overview_, [this, details](bool open) {
        details->setArrowType(open ? Qt::DownArrow : Qt::RightArrow);
        overview_->setVisible(open);
    });
    work_pages_->addWidget(overview_page_);
    connect(overview_, &QTreeWidget::itemActivated, this, [this](QTreeWidgetItem* item) {
        const auto id = IdFactory::parse<WorkflowId>(item->data(0, Qt::UserRole).toString().toStdString());
        const auto* target = std::get_if<WorkflowId>(&id);
        const auto row = item->data(1, Qt::UserRole);
        if (!target) { return; }
        const auto child = row.isValid() ? std::optional{run_controller_->solution_report()->runs.at(row.toULongLong())}
                                         : std::nullopt;
        set_overview_visible(false);
        if (scene_->select_workflow(*target) && child) { module_history_->browse_run(*child); }
    });
    editor_layout->addWidget(canvas_host_, 1);
    auto* stats_bar = new QWidget(editor);
    stats_bar->setObjectName("workflowFooter");
    stats_bar->setStyleSheet(QStringLiteral(R"(
        #workflowFooter { background: #393b3e; border-top: 1px solid #292b2d; }
        QLabel, QToolButton { color: #eeeeef; }
        QToolButton { background: transparent; border: 1px solid transparent; padding: 2px 6px; }
        QToolButton:hover, QToolButton:focus { background: #515458; border-color: #ff9e56; }
    )"));
    auto* stats_layout = new QHBoxLayout(stats_bar);
    stats_layout->setContentsMargins(7, 3, 5, 3);
    workspace_stats_ = new QLabel(stats_bar);
    workspace_stats_->setObjectName(QStringLiteral("workspaceStats"));
    workspace_stats_->setTextFormat(Qt::PlainText);
    workspace_stats_->setFont(workspace_font(WorkspaceText::Secondary));
    workspace_stats_->setSizePolicy(QSizePolicy::Minimum, QSizePolicy::Preferred);
    stats_layout->addWidget(workspace_stats_, 1);
    auto* inspect_run = new QToolButton(stats_bar);
    inspect_run->setText(tr("运行详情"));
    inspect_run->setObjectName("openRunDetails");
    inspect_run->setToolTip(tr("查看工作台所示轮次的失败、超时、模块 NG 和调用记录"));
    connect(inspect_run, &QToolButton::clicked, this, [this] {
        run_dock_->show();
        run_dock_->raise();
        if (const auto run = module_history_->selected_run()) {
            run_panel_->inspect_call(*run, module_history_->selected_invocation());
        }
    });
    stats_layout->addWidget(inspect_run);
    diagnostics_button_ = new QToolButton(stats_bar);
    diagnostics_button_->setObjectName(QStringLiteral("openDiagnostics"));
    diagnostics_button_->setText(tr("诊断"));
    stats_layout->addWidget(diagnostics_button_);
    editor_layout->addWidget(stats_bar);

    auto* results = new QSplitter(Qt::Vertical, columns);
    results_splitter_ = results;
    results->setHandleWidth(workspace_size::splitter);
    results->setObjectName(QStringLiteral("resultsSplitter"));
    results->setChildrenCollapsible(false);
    images_dock_ = new QDockWidget(tr("输出图"), results);
    images_dock_->setObjectName(QStringLiteral("imagesDock"));
    images_dock_->setFeatures(QDockWidget::NoDockWidgetFeatures);
    images_ = new ImagePanel(images_dock_);
    images_->set_mode(ImagePanel::Mode::Module);
    images_->setObjectName(QStringLiteral("imagePanel"));
    image_source_strip_ = new ImageSourceStrip(images_);
    connect(images_, &ImagePanel::previous_requested, this, [this] { image_source_strip_->step_preview(-1); });
    connect(images_, &ImagePanel::next_requested, this, [this] { image_source_strip_->step_preview(1); });
    connect(image_source_strip_, &ImageSourceStrip::navigation_changed, images_, &ImagePanel::set_navigation);
    image_source_strip_->read_folder_variable = [this](const GlobalReference& reference) -> std::optional<QString> {
        if (!run_controller_) { return {}; }
        auto status = run_controller_->shared_preview();
        const auto* session = std::get_if<std::optional<SessionSharedPreview>>(&status);
        if (!session || !*session || (*session)->snapshot.solution().id != draft().id) { return {}; }
        auto read = (*session)->data->read(reference.variable);
        const auto* entry = std::get_if<GlobalVariableEntry>(&read);
        if (!entry || (reference.required_revision && *reference.required_revision != entry->revision)
            || !entry->current_value.as_string()) { return QString{}; }
        return QString::fromUtf8(*entry->current_value.as_string());
    };
    static_cast<QVBoxLayout*>(images_->layout())->addWidget(image_source_strip_);
    connect(image_source_strip_, &ImageSourceStrip::notice, this, &EditorWindow::show_status);
    connect(image_source_strip_, &ImageSourceStrip::preview_requested, this, &EditorWindow::open_source_preview);
    connect(image_source_strip_, &ImageSourceStrip::preview_invalidated, this, [this] {
        if (run_controller_) { run_controller_->cancel_image_picks(); }
        if (workspace_image_selection_->mode == WorkspaceImageSelection::Mode::SourcePreview) {
            images_->clear_frame();
        }
    });
    auto* history = new QDockWidget(tr("模块历史结果"), results);
    result_history_dock_ = history;
    history->setObjectName(QStringLiteral("moduleHistoryDock"));
    history->setFeatures(QDockWidget::NoDockWidgetFeatures);
    // While folded the title bar is the only visible child. Its maximum width
    // must not constrain the image pane sharing this vertical splitter.
    history->layout()->setSizeConstraint(QLayout::SetMinimumSize);
    module_history_ = new ModuleHistoryPanel(history);
    results_ = new WorkspaceResults(*images_dock_, *history, *images_, *module_history_);
    auto* collapse = new QToolButton(history);
    collapse->setObjectName(QStringLiteral("collapseResults"));
    collapse->setAutoRaise(true);
    collapse->setCheckable(true);
    collapse->setArrowType(Qt::DownArrow);
    collapse->setToolTip(tr("收起或展开结果"));
    collapse->setAccessibleName(collapse->toolTip());
    images_dock_->setTitleBarWidget(panel_header(images_dock_, results_->image_tabs()));
    history->setTitleBarWidget(panel_header(history, results_->result_tabs(), collapse));
    connect(collapse, &QToolButton::toggled, history, [history, results, columns, collapse, sizes = QList<int>{}](bool folded) mutable {
        const auto widths = columns->sizes();
        if (folded) { sizes = results->sizes(); }
        history->widget()->setVisible(!folded);
        collapse->setArrowType(folded ? Qt::UpArrow : Qt::DownArrow);
        history->setMaximumHeight(folded ? history->titleBarWidget()->sizeHint().height() + 2 : QWIDGETSIZE_MAX);
        if (!folded) { results->setSizes(sizes); }
        // Hiding the results body changes its minimum width. Keep the user's horizontal split.
        columns->setSizes(widths);
    });
    connect(results_, &WorkspaceResults::view_changed, this, &EditorWindow::refresh_workspace_statistics);
    connect(results_, &WorkspaceResults::source_variable_requested, this, &EditorWindow::map_source_variable);
    connect(results_, &WorkspaceResults::condition_requested, this, [this](WorkflowId flow, NodeId node, const QString& id) {
        const bool selected = model_->workflow_id() == flow && scene_->selected_nodes() == std::vector<NodeId>{node};
        if (!selected && (!scene_->select_workflow(flow) || !scene_->reveal_node(node))) {
            show_status(tr("当前方案中找不到该条件检测节点。"));
            return;
        }
        show_properties();
        if (!condition_dialog_ || !condition_dialog_->inspector().focus_condition(id)) { show_status(tr("该历史条件已从当前配置中移除。")); }
    });
    connect(results_, &WorkspaceResults::source_preview_requested, this, [this](const OutputId& output) {
        image_source_strip_->cancel_preview();
        auto& display = *workspace_image_selection_;
        display.mode = WorkspaceImageSelection::Mode::Follow;
        images_->set_manual_view(false);
        present_workspace_image();
        const auto it = std::ranges::find_if(display.sources, [&](const auto& s) {
            return s.output == output && display.node == s.result.invocation.node && !s.upstream;
        });
        if (it != display.sources.end()) { images_->select_source(static_cast<int>(it - display.sources.begin())); }
    });
    results->addWidget(images_dock_);
    results->addWidget(history);
    style_debug_workspace(*results);
    results->setSizes({510, 215});
    columns->addWidget(toolbox);
    columns->addWidget(editor);
    columns->addWidget(results);
    // Style just the handles. A sheet on the splitter also changes palette
    // inheritance in diagnostics, the overview and every future canvas child.
    for (int i = 1; i < columns->count(); ++i) {
        columns->handle(i)->setStyleSheet(QStringLiteral(
            "QSplitterHandle { background:#292b2e; } QSplitterHandle:hover { background:#ed7d24; }"));
    }
    columns->setStretchFactor(1, 1);
    columns->setStretchFactor(2, 1);
    columns->setSizes({WorkspaceToolbox::rail_width, 700, 650});

    connect(images_, &ImagePanel::frame_changed, this, [this] {
        if (inspector_) { inspector_->set_preview_image(images_->frame()); }
        refresh_actions();
    });

    diagnostics_dock_ = new QDockWidget(tr("诊断"), canvas_host_);
    diagnostics_dock_->setObjectName(QStringLiteral("diagnosticsDock"));
    diagnostics_dock_->setPalette(workbench_palette());
    diagnostics_ = new QListWidget(diagnostics_dock_);
    diagnostics_->setObjectName(QStringLiteral("editorDiagnostics"));
    diagnostics_dock_->setWidget(diagnostics_);
    diagnostics_dock_->setAllowedAreas(Qt::BottomDockWidgetArea);
    canvas_host_->addDockWidget(Qt::BottomDockWidgetArea, diagnostics_dock_);
    diagnostics_dock_->hide();
    connect(diagnostics_button_, &QToolButton::clicked, this, [this] {
        diagnostics_dock_->show();
        diagnostics_dock_->raise();
        diagnostics_dock_->activateWindow();
        if (!diagnostics_->currentItem() && diagnostics_->count()) { diagnostics_->setCurrentRow(0); }
        diagnostics_->setFocus(Qt::OtherFocusReason);
    });
    connect(diagnostics_, &QListWidget::itemActivated, this, [this](QListWidgetItem* item) {
        try { locate_diagnostic(item); }
        catch (const std::exception& failure) { report_error(QString::fromUtf8(failure.what())); }
        catch (...) { report_error(tr("无法定位此诊断。")); }
    });
    connect(diagnostics_, &QListWidget::currentItemChanged, this, [this] { if (scene_) { refresh_actions(); } });
    create_run_dock();
    run_dock_->setPalette(workbench_palette());
    run_controller_->set_switch_availability([this] {
        const auto* modal = QApplication::activeModalWidget();
        return !busy_ && !close_when_idle_ && !close_confirmed_
            && (!modal || (switch_runtime_ && modal->objectName() == "runtimeWindow" && modal->parentWidget() == this));
    });
    connect(run_controller_, &RunController::communication_switch_requested,
        this, &EditorWindow::open_triggered_document);
    connect(run_controller_, &RunController::station_retry_requested, this, &EditorWindow::retry_machine_switch);
    connect(run_controller_, &RunController::changed, this, [this, last = std::optional<std::uint64_t>{}, waiting = false]() mutable {
        const auto& report = run_controller_->solution_report();
        const auto sequence = report ? std::optional{report->sequence} : std::nullopt;
        const bool pending = !report && run_controller_->solution_activity() != SolutionActivity::Idle;
        if ((sequence != last || pending != waiting) && overview_action_ && overview_action_->isChecked()) { refresh_overview(); }
        last = sequence;
        waiting = pending;
    });
}

void EditorWindow::replace_canvas(Solution replacement, bool editable, bool same_document)
{
    const auto initial = replacement.workflows.empty() ? std::optional<WorkflowId>{} : replacement.workflows.front().id;
    auto model = std::make_unique<ControlGraphModel>(std::move(replacement), initial, registry_);
    auto scene = std::make_unique<ControlScene>(*model);
    scene->set_editing_enabled(editable);
    auto view = std::make_unique<WorkflowCanvas>(scene.get(), tools_, [this](const QString& type, QPointF position) {
        try { add_workspace_tool(type, position); }
        catch (const std::exception& error) { report_error(QString::fromUtf8(error.what())); }
        catch (...) { report_error(tr("无法添加工具。")); }
    });
    auto inspector = std::make_unique<EditorInspector>(*model, *scene, registry_, nullptr,
        [this](const QString& path, std::function<void(std::string)> apply) { hash_resource_file(path, std::move(apply)); },
        [this](CameraBindingTarget origin) { show_solution_resources(ResourceView::Cameras, origin.original, origin); },
        [this](std::optional<ResourceId> id) { if (!busy_) { show_solution_resources(ResourceView::Communication, id); } },
        [this] { if (!busy_ && writable()) { show_solution_resources(); } });
    for (auto* registered : view->actions()) {
        if (registered != view->clearSelectionAction()) { view->removeAction(registered); }
    }
    view->setObjectName(QStringLiteral("workflowCanvas"));
    // The replacement is ready. Cancel unsent work for the old document before
    // exposing any widgets or definitions from the new one.
    if (!same_document) {
        parameter_clipboard_.reset();
        run_controller_->cancel_installed_document();
    }
    if (scene_) {
        close_runtime_windows();
        delete comprehensive_.data();
        for (auto& [id, dialog] : flow_settings_) { delete dialog.data(); }
        flow_settings_.clear();
        results_->set_resource(nullptr);
        inspect_flow_->setChecked(false);
    }
    for (auto* dialog : findChildren<CameraManagementDialog*>()) { delete dialog; }
    for (auto name : {QStringLiteral("solutionResourcesDialog"), QStringLiteral("communicationManagementDialog")}) {
        for (auto* dialog : findChildren<QDialog*>(name)) { dialog->close(); }
    }
    if (condition_dialog_) { condition_dialog_->done(QDialog::Rejected); }
    if (branch_dialog_) { branch_dialog_->done(QDialog::Rejected); }
    if (formatting_dialog_) { formatting_dialog_->done(QDialog::Rejected); }
    properties_dialog_->hide();
    configure_source_window(*properties_dialog_, false);
    // Reset the selection and retire pending thumbnails before replacing its model.
    image_source_strip_->set_selection(nullptr, nullptr, {}, {}, {}, false);
    if (scene_) {
        disconnect(scene_.get(), nullptr, this, nullptr);
        disconnect(&scene_->undoStack(), nullptr, this, nullptr);
    }
    delete inspector_;
    delete view_;
    scene_.reset();
    model_.reset();
    model_ = std::move(model);
    scene_ = std::move(scene);
    scene_->set_layout_locked(lock_layout_->isChecked());
    view_ = view.release();
    empty_canvas_ = make_empty_guide(view_, open_, [this](const std::filesystem::path& example) {
        confirm_replacement([this, example] { open_document(example); });
    });
    inspector_ = inspector.release();
    inspector_->observe_cameras(run_controller_);
    inspector_->enable_module_preview([this] {
        if (!properties_dialog_->isVisible()) { return; }
        refresh_properties_layout();
        refresh_workspace_statistics();
    });
    work_pages_->addWidget(view_);
    work_pages_->setCurrentWidget(view_);
    overview_action_->setChecked(false);
    static_cast<QVBoxLayout*>(properties_dialog_->layout())->insertWidget(0, inspector_, 1);
    inspector_->setEnabled(editable);
    event_history_->clear();
    last_event_->setText(editable ? tr("双击模块打开参数窗口，按 F5 运行当前流程")
                                  : tr("当前方案只读，双击模块查看参数"));
    last_event_->setToolTip({});
    statusBar()->clearMessage();
    showing_run_image_ = false;
    *workspace_image_selection_ = {};
    results_->reset_document();
    images_->set_sources({}, -1);
    images_->set_manual_view(false);
    images_->clear_frame();
    run_error_.reset();
    module_history_->clear();
    run_panel_->clear();
    run_controller_->reset_document(same_document);
    camera_tuning_ = new CameraTuning(*scene_, *model_, *run_controller_);
    results_->set_camera_tuning(camera_tuning_);
    run_controller_->reconcile_cameras(draft(), {});
    shown_workflow_.reset();
    shown_scope_.reset();
    canvas_views_.clear();

    connect(scene_.get(), &ControlScene::edit_failed, this, [this](const QString& message) { report_error(message); });
    connect(scene_.get(), &ControlScene::edit_notice, this, [this](const QString& message) { show_status(message); });
    connect(scene_.get(), &QtNodes::BasicGraphicsScene::nodeDoubleClicked, this, [this](QtNodes::NodeId node) {
        QTimer::singleShot(0, scene_.get(), [this, node] {
            auto* item = scene_->nodeGraphicsObject(node);
            if (!item || scene_->open_group(node)) { return; }
            if (!item->isSelected() || scene_->selectedItems().size() != 1) {
                scene_->clearSelection();
                item->setSelected(true);
            }
            show_properties();
        });
    });
    connect(scene_.get(), &ControlScene::canvas_context_requested, this, &EditorWindow::show_canvas_menu);
    connect(scene_.get(), &ControlScene::clipboard_changed, this, &EditorWindow::refresh_actions);
    connect(model_.get(), &QtNodes::AbstractGraphModel::modelReset, this, [this] {
        if (!showing_run_image_) {
            images_->clear_overlays();
        } else if (workspace_image_selection_->mode == WorkspaceImageSelection::Mode::Follow && module_history_->following_latest()) {
            workspace_image_selection_->rendered_index = -2;
            present_workspace_image();
        } else if (workspace_image_selection_->mode == WorkspaceImageSelection::Mode::RunDetails
            && module_history_->following_latest() && !run_controller_->runs().empty()) {
            const auto selected = run_panel_->selected_run();
            if (selected && selected->identity() == run_controller_->runs().back().identity()) {
                show_selected_run_image();
            }
        }
        refresh_canvas();
    });
    connect(scene_.get(), &QGraphicsScene::selectionChanged, this, [this] {
        if (!showing_run_image_) { images_->clear_overlays(); }
        refresh_actions();
        refresh_workspace_selection();
    });
    connect(&scene_->undoStack(), &QUndoStack::indexChanged, this, [this] {
        ++workspace_image_selection_->edit_generation;
        image_source_strip_->cancel_preview();
        run_controller_->cancel_image_picks();
        run_controller_->reconcile_cameras(draft(), directory_.value_or(std::filesystem::path{}));
        run_controller_->prune_display(draft());
        refresh_workspace_statistics();
        present_workspace_image();
        queue_diagnostics();
        refresh_actions();
    });
    connect(&scene_->undoStack(), &QUndoStack::cleanChanged, this, [this] { refresh_actions(); });
    issues_.clear();
    refresh_canvas();
    queue_diagnostics();
}

void EditorWindow::refresh_canvas()
{
    if (overview_action_->isChecked()) { rebuild_flow_cards(); refresh_overview(); }
    const QSignalBlocker blocker(workflows_);
    for (int i = 0; i < workflows_->count(); ++i) {
        if (workflows_->tabButton(i, QTabBar::RightSide) == flow_commands_) {
            workflows_->setTabButton(i, QTabBar::RightSide, nullptr);
            break;
        }
    }
    while (workflows_->count() > static_cast<int>(draft().workflows.size())) { workflows_->removeTab(workflows_->count() - 1); }
    int selected = -1;
    int row = 0;
    for (const auto& flow : draft().workflows) {
        auto name = QString::fromStdString(flow.name);
        if (!flow.enabled) { name += tr("（已禁用）"); }
        if (row == workflows_->count()) { workflows_->addTab(name); }
        else { workflows_->setTabText(row, name); }
        const auto id = QString::fromStdString(flow.id.to_string());
        workflows_->setTabData(row, id);
        workflows_->setTabToolTip(row, name + u'\n' + id);
        if (model_->workflow_id() == flow.id) { selected = row; }
        ++row;
    }
    workflows_->setCurrentIndex(selected);
    if (selected >= 0) {
        workflows_->setTabButton(selected, QTabBar::RightSide, flow_commands_);
        flow_commands_->setVisible(!overview_action_->isChecked());
    } else {
        flow_commands_->hide();
    }
    const auto path = model_->scope() ? model_->scope_path() : QString{};
    scope_path_->setText(scope_path_->fontMetrics().elidedText(path, Qt::ElideLeft, 150));
    scope_path_->setToolTip(path);
    up_->setVisible(model_->scope().has_value());
    if (shown_workflow_ != model_->workflow_id() || shown_scope_ != model_->scope()) {
        switch_canvas_view();
    }
    refresh_actions();
    refresh_workspace_selection();
}

void EditorWindow::show_canvas_menu(QPointF position, QPoint screen, QtNodes::NodeId node,
    std::optional<QtNodes::ConnectionId> connection)
{
    const auto workflow = model_->workflow_id();
    const auto* flow = workflow ? find_workflow(draft(), *workflow) : nullptr;
    if (!flow || overview_action_->isChecked()) { return; }
    const auto target = model_->domain_node(node);
    const auto selected = target ? scene_->selected_nodes() : std::vector<NodeId>{};
    if (node != QtNodes::InvalidNodeId && (!target || std::ranges::find(selected, *target) == selected.end())) { return; }
    const auto current = [this, scene = QPointer(scene_.get()), revision = scene_->revision(),
                             workflow, scope = model_->scope(), selected] {
        return scene && scene == scene_.get() && scene->revision() == revision && !busy_ && !close_confirmed_
            && !overview_action_->isChecked() && model_->workflow_id() == workflow && model_->scope() == scope
            && (selected.empty() || std::ranges::is_permutation(selected, scene->selected_nodes()));
    };

    auto* menu = new QMenu(view_);
    menu->setObjectName("canvasContextMenu");
    menu->setAttribute(Qt::WA_DeleteOnClose);
    style_context_menu(*menu);
    const auto command = [&](const QString& label, const char* name, bool enabled, Continuation invoke) {
        auto* item = action(*menu, label, name, [current, invoke = std::move(invoke)] {
            if (current()) { invoke(); }
        });
        item->setEnabled(enabled && !busy_ && !close_confirmed_);
    };
    const auto forward = [&](const QString& label, const char* name, QAction* original) {
        command(label, name, original->isEnabled(), [original] {
            if (original->isEnabled()) { original->trigger(); }
        });
    };
    if (connection) {
        command(tr("删除"), "deleteControl", writable(), [this, edge = *connection] {
            if (model_->connectionExists(edge)) { scene_->remove_control(edge); }
        });
    } else if (target) {
        forward(tr("复制"), "copySelection", copy_);
        forward(tr("删除"), "deleteSelection", remove_nodes_);
        menu->addSeparator();
        for (const bool enabled : {true, false}) {
            if (std::ranges::none_of(selected, [&](const auto& id) { return find_node(*flow, id)->enabled != enabled; })) {
                continue;
            }
            command(enabled ? tr("启用") : tr("禁用"), enabled ? "enableSelection" : "disableSelection", writable(),
                [this, selected, enabled] { scene_->set_nodes_enabled(selected, enabled); });
        }
        if (selected.size() == 1) {
            const auto* source = find_node(*flow, *target);
            const auto* group = std::get_if<GroupConfiguration>(&source->configuration);
            if (!group) {
                menu->addSeparator();
                const NodeTarget address{*workflow, *target};
                const auto valid = [this, current, address] { return current() && can_write_parameters(address); };
                const bool writable_target = valid();
                auto snapshot = capture_parameters(*source, registry_);
                const bool transferable = snapshot.has_value();
                command(tr("复制参数"), "copyParameters", transferable,
                    [this, snapshot = std::move(snapshot)] {
                        if (snapshot) { parameter_clipboard_ = std::make_shared<ParameterSnapshot>(*snapshot); }
                    });
                command(tr("粘贴参数"), "pasteParameters", writable_target && parameter_clipboard_
                        && plan_parameter_paste(*parameter_clipboard_, *source, registry_).has_value(),
                    [this, address, saved = parameter_clipboard_] {
                        if (saved && saved == parameter_clipboard_) { paste_parameters(address); }
                    });
                command(tr("重置参数"), "resetParameters", writable_target && inspector_->can_reset_parameters(address),
                    [this, address, valid] { if (valid()) { inspector_->reset_node_parameters(this, address, valid); } });
            } else if (!group->loop) {
                menu->addSeparator();
                const NodeTarget address{*workflow, *target};
                command(tr("导出Group"), "exportGroupHere", can_export_subgraph(*workflow, *target),
                    [this, address] { choose_subgraph_export(address.workflow, address.node); });
                command(tr("重命名"), "renameGroupHere", writable(), [this, address] {
                    if (writable()) { inspector_->rename_node(this, address, document_edit_guard(true)); }
                });
            }
            menu->addSeparator();
            command(tr("属性…"), "selectionProperties", true, [this] { show_properties(); });
            if (!is_image_source(source) && !(group && group->loop)) {
                forward(tr("调试所选模块…"), "debugSelection", debug_node_);
            }
        }
    } else {
        command(tr("粘贴"), "pasteAtCursor", paste_->isEnabled(), [this, position] { scene_->paste_nodes(position); });
        command(tr("导入Group"), "importGroupHere", import_subgraph_->isEnabled(),
            [this, position] { choose_subgraph_import(infrastructure::SubgraphKind::Group, position); });
        command(tr("模块查询"), "queryModules", true, [this] { query_modules(); });
        menu->addSeparator();
        tools_->populate_tool_menu(*menu);
        connect(menu, &QMenu::triggered, this, [this, current, position](QAction* choice) {
            if (choice->objectName() != "addToolAtCursor" || !current() || !tools_->isEnabled()) { return; }
            try { add_workspace_tool(choice->data().toString(), position, choice->text()); }
            catch (const std::exception& error) { report_error(QString::fromUtf8(error.what())); }
            catch (...) { report_error(tr("无法添加工具。")); }
        });
    }
    menu->popup(screen);
}

bool EditorWindow::can_write_parameters(NodeTarget target) const
{
    return writable() && !busy_ && !close_confirmed_ && !overview_action_->isChecked()
        && model_->workflow_id() == target.workflow && scene_->selected_nodes() == std::vector{target.node}
        && !formatting_dialog_ && !branch_dialog_ && (!condition_dialog_ || condition_dialog_->target() != target)
        && (!properties_dialog_->isVisible() || !inspector_->has_pending_parameters());
}

void EditorWindow::paste_parameters(NodeTarget target)
{
    if (!parameter_clipboard_ || !can_write_parameters(target)) { return; }
    const auto* flow = find_workflow(draft(), target.workflow);
    const auto* node = flow ? find_node(*flow, target.node) : nullptr;
    if (!node) { return; }
    const auto plan = plan_parameter_paste(*parameter_clipboard_, *node, registry_);
    if (!plan || plan->changes.empty()) { return; }
    if (!plan->subscriptions.empty()) {
        const QPointer<ControlScene> scene = scene_.get();
        const auto revision = scene->revision();
        const auto snapshot = parameter_clipboard_;
        QStringList fields;
        for (const auto& field : plan->subscriptions) { fields << QString::fromStdString(field); }
        if (QMessageBox::question(this, tr("粘贴参数"),
                tr("将解除以下参数的订阅并改用常量，是否继续？\n%1").arg(fields.join("、")),
                QMessageBox::Yes | QMessageBox::Cancel, QMessageBox::Cancel) != QMessageBox::Yes
            || !scene || scene != scene_.get() || revision != scene->revision()
            || snapshot != parameter_clipboard_ || !can_write_parameters(target)) { return; }
    }
    scene_->edit_draft(tr("粘贴参数"), [&](Solution& candidate) -> Result<std::monostate> {
        const auto owner = std::ranges::find(candidate.workflows, target.workflow, &Workflow::id);
        if (owner != candidate.workflows.end()) {
            const auto dest = std::ranges::find(owner->nodes, target.node, &Node::id);
            if (dest != owner->nodes.end()) { return apply_parameter_paste(*plan, candidate, *owner, *dest, registry_); }
        }
        return Diagnostic{ErrorCode::UnknownTarget, Severity::Error, {}, "粘贴参数的目标模块已失效。"};
    });
}

void EditorWindow::query_modules()
{
    const auto active = model_->workflow_id();
    auto* dialog = new QDialog(this);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->setWindowTitle(tr("模块查询"));
    dialog->setObjectName("moduleQuery");
    dialog->setPalette(configuration_palette());
    dialog->resize(660, 390);
    auto* layout = new QVBoxLayout(dialog);
    auto* filters = new QHBoxLayout;
    auto* range = new QComboBox(dialog);
    range->addItems({tr("当前流程"), tr("全流程")});
    auto* name = new QLineEdit(dialog);
    name->setPlaceholderText(tr("输入模块名称"));
    name->setClearButtonEnabled(true);
    filters->addWidget(range);
    filters->addWidget(name, 1);
    layout->addLayout(filters);
    auto* results = new QTreeWidget(dialog);
    results->setRootIsDecorated(false);
    results->setHeaderLabels({tr("流程"), tr("层级路径"), tr("序号"), tr("模块名称")});
    results->header()->setSectionResizeMode(1, QHeaderView::Stretch);
    results->setColumnWidth(0, 150);
    results->setColumnWidth(2, 56);
    results->setColumnWidth(3, 180);
    layout->addWidget(results);
    auto* empty = new QLabel(tr("未找到匹配的模块"), dialog);
    empty->setAlignment(Qt::AlignCenter);
    layout->addWidget(empty);

    // Keep row identities separate from labels, including duplicate names in nested groups.
    std::vector<std::pair<WorkflowId, NodeId>> targets;
    for (const auto& flow : draft().workflows) {
        std::map<NodeId, NodeId> parents;
        for (const auto& link : flow.containment) { parents.try_emplace(link.child, link.parent); }
        std::size_t ordinal = 0;
        for (const auto& node : flow.nodes) {
            QStringList path;
            auto part = parents.find(node.id);
            while (part != parents.end() && std::size_t(path.size()) < parents.size()) {
                const auto* group = find_node(flow, part->second);
                if (!group) { break; }
                path.prepend(QString::fromStdString(group->name));
                part = parents.find(group->id);
            }
            auto* row = new QTreeWidgetItem(results, {QString::fromStdString(flow.name),
                path.isEmpty() ? tr("根层级") : path.join(" / "), QString::number(++ordinal),
                QString::fromStdString(node.name)});
            row->setData(0, Qt::UserRole, flow.id == active);
            row->setToolTip(1, row->text(1));
            targets.emplace_back(flow.id, node.id);
        }
    }
    const auto filter = [=] {
        QTreeWidgetItem* first = nullptr;
        const auto pattern = name->text().trimmed();
        for (int i = 0; i < results->topLevelItemCount(); ++i) {
            auto* row = results->topLevelItem(i);
            const bool visible = (range->currentIndex() || row->data(0, Qt::UserRole).toBool())
                && row->text(3).contains(pattern, Qt::CaseInsensitive);
            row->setHidden(!visible);
            if (visible && !first) { first = row; }
        }
        results->setCurrentItem(first);
        empty->setVisible(!first);
    };
    connect(range, &QComboBox::currentIndexChanged, dialog, filter);
    connect(name, &QLineEdit::textChanged, dialog, filter);
    connect(model_.get(), &QtNodes::AbstractGraphModel::modelReset, dialog, &QDialog::reject);
    connect(scene_.get(), &QObject::destroyed, dialog, &QDialog::reject);
    const auto locate = [this, dialog, results, targets = std::move(targets), scene = QPointer(scene_.get()),
                         revision = scene_->revision()] {
        const int row = results->indexOfTopLevelItem(results->currentItem());
        if (row < 0 || !dialog->isVisible() || !scene || scene != scene_.get() || scene->revision() != revision
            || busy_ || close_confirmed_ || overview_action_->isChecked()) { return; }
        const auto [flow, node] = targets[row];
        const auto* owner = find_workflow(draft(), flow);
        if (!owner || !find_node(*owner, node)) { dialog->reject(); return; }
        dialog->accept();
        scene->reveal_node(node);
    };
    connect(results, &QTreeWidget::itemClicked, dialog, locate);
    connect(results, &QTreeWidget::itemActivated, dialog, locate);
    connect(name, &QLineEdit::returnPressed, dialog, locate);
    filter();
    name->setFocus();
    dialog->open();
}

void EditorWindow::add_workspace_tool(const QString& type, std::optional<QPointF> drop, const QString& group_name)
{
    if (!writable() || busy_ || close_confirmed_ || !model_->workflow_id() || type.isEmpty()) { return; }
    const auto position = drop.value_or(view_->view_center());
    if (type == QStringLiteral("@group") || type == QStringLiteral("@loop")) {
        const bool loop = type == QStringLiteral("@loop");
        const QPointer<ControlScene> scene = scene_.get();
        const auto revision = scene->revision();
        const auto name = group_name.isEmpty()
            ? ask_name(this, loop ? tr("新建循环") : tr("新建工具组"), loop ? tr("循环") : tr("工具组"))
            : std::optional{group_name.toStdString()};
        if (name) {
            if (!scene || scene != scene_.get() || scene->revision() != revision || !tools_->isEnabled()) { return; }
            scene_->add_group(*name, position, loop ? ControlScene::GroupKind::Loop : ControlScene::GroupKind::Group, !drop);
        }
        return;
    }
    const auto parsed = SchemaIdFactory::parse<ToolTypeId>(type.toStdString());
    if (const auto* id = std::get_if<ToolTypeId>(&parsed); id && registry_.find_descriptor(*id)) {
        scene_->add_tool(*id, position, drop ? ControlScene::ToolPlacement::Exact : ControlScene::ToolPlacement::FindSpace);
    }
}

void EditorWindow::choose_control_connection()
{
    const QPointer<QWidget> previous_focus = focusWidget();
    QDialog dialog(this);
    dialog.setWindowTitle(tr("连接执行步骤"));
    auto* form = new QFormLayout(&dialog);
    auto* source = new QComboBox(&dialog);
    auto* outlet = new QComboBox(&dialog);
    auto* target = new QComboBox(&dialog);
    source->setObjectName(QStringLiteral("controlSource"));
    outlet->setObjectName(QStringLiteral("controlOutlet"));
    target->setObjectName(QStringLiteral("controlTarget"));
    form->addRow(tr("起点(&S)"), source);
    form->addRow(tr("执行出口(&O)"), outlet);
    form->addRow(tr("终点(&T)"), target);
    auto* issue = new QLabel(&dialog);
    form->addRow(issue);
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
    auto* confirm = buttons->button(QDialogButtonBox::Ok);
    confirm->setText(tr("连接"));
    confirm->setDefault(true);
    form->addRow(buttons);

    const auto visible = model_->allNodeIds();
    const auto& flow = *find_workflow(draft(), *model_->workflow_id());
    QHash<QString, int> name_counts;
    for (const auto id : visible) {
        ++name_counts[model_->nodeData(id, QtNodes::NodeRole::Caption).toString()];
    }
    for (const auto& node : flow.nodes) {
        const auto id = model_->canvas_id(node.id);
        if (!visible.contains(id)) { continue; }
        auto name = model_->nodeData(id, QtNodes::NodeRole::Caption).toString();
        if (name_counts.value(name) > 1) { name += QStringLiteral(" [%1]").arg(QString::fromStdString(node.id.to_string())); }
        source->addItem(name, id);
        target->addItem(name, id);
    }
    const auto selected = scene_->selected_nodes();
    if (selected.size() == 1) { source->setCurrentIndex(source->findData(model_->canvas_id(selected.front()))); }
    target->setCurrentIndex(source->currentIndex() == 0 ? 1 : 0);
    const auto update_outlets = [&] {
        const QSignalBlocker blocker(outlet);
        outlet->clear();
        for (const auto& port : model_->ports(source->currentData().toUInt())) {
            if (!port.id) { outlet->addItem(port.name); continue; }
            const auto id = QString::fromUtf8(port.id->text());
            outlet->addItem(port.name.isEmpty() || port.name == id ? id : tr("%1 [%2]").arg(port.name, id));
        }
    };
    const auto connection = [&] {
        return QtNodes::ConnectionId{source->currentData().toUInt(), static_cast<QtNodes::PortIndex>(outlet->currentIndex()),
            target->currentData().toUInt(), 0};
    };
    const auto validate = [&] {
        const auto link = connection();
        const bool possible = model_->connectionPossible(link);
        confirm->setEnabled(possible);
        if (!possible) {
            if (outlet->count() == 0) { issue->setText(tr("起点没有可用的控制出口。")); }
            else if (link.outNodeId == link.inNodeId) { issue->setText(tr("请选择不同的起点和终点。")); }
            else if (model_->connection_conflicts(link)) { issue->setText(tr("起点已连接到此终点。")); }
            else { issue->setText(tr("此连线会形成循环，请选择其他步骤。")); }
        }
        issue->setVisible(!possible);
    };
    connect(source, &QComboBox::currentIndexChanged, &dialog, [&] { update_outlets(); validate(); });
    connect(outlet, &QComboBox::currentIndexChanged, &dialog, validate);
    connect(target, &QComboBox::currentIndexChanged, &dialog, validate);
    connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    update_outlets();
    validate();
    source->setFocus();
    if (dialog.exec() == QDialog::Accepted && scene_->connect_control(connection())) {
        show_status(tr("已将 %1 的 %2 出口连接到 %3。").arg(source->currentText(), outlet->currentText(), target->currentText()));
    }
    activateWindow();
    QWidget* next_focus = previous_focus && previous_focus->isVisible() && previous_focus->isEnabled()
        ? previous_focus.data() : view_;
    next_focus->setFocus(Qt::OtherFocusReason);
}

void EditorWindow::refresh_properties_layout()
{
    const bool visual = inspector_->module_preview() != nullptr;
    if (visual != properties_dialog_->property("visualLayout").toBool()) {
        properties_dialog_->setProperty("visualLayout", visual);
        if (visual) {
            properties_dialog_->setProperty("previousGeometry", properties_dialog_->saveGeometry());
            const auto available = screen()->availableGeometry().adjusted(8, 8, -8, -40);
            const auto size = QSize(1080, 690).boundedTo(available.size());
            properties_dialog_->resize(size);
            properties_dialog_->move(available.center() - QPoint(size.width() / 2, size.height() / 2));
        } else {
            properties_dialog_->restoreGeometry(properties_dialog_->property("previousGeometry").toByteArray());
        }
    }
}

void EditorWindow::show_properties()
{
    const auto selected = scene_->selected_nodes();
    const auto flow = model_->workflow_id();
    const auto target = flow && selected.size() == 1 ? std::optional{NodeTarget{*flow, selected.front()}} : std::nullopt;
    if (condition_dialog_ && (!target || condition_dialog_->target() != *target) && !condition_dialog_->close()) { return; }
    const auto* workflow = flow ? find_workflow(draft(), *flow) : nullptr;
    const auto* selected_node = target && workflow ? find_node(*workflow, target->node) : nullptr;
    const bool source = is_image_source(selected_node);
    if (!source) { configure_source_window(*properties_dialog_, false); }
    if (target && (is_formatting(selected_node) || is_condition_detection(selected_node) || is_condition_branch(selected_node) || is_integer_branch(selected_node))) {
        properties_dialog_->hide();
        inspector_->pin({});
        open_logic_editor(*target, view_->width());
        return;
    }
    inspector_->pin(target);
    if (source) {
        configured_status_->hide();
        configured_debug_->setEnabled(false);
        configured_debug_->hide();
        refresh_properties_layout();
        configure_source_window(*properties_dialog_, true, QStringLiteral("%1 %2")
            .arg(selected_node - workflow->nodes.data() + 1).arg(QString::fromStdString(selected_node->name)));
    }
    auto* done = properties_dialog_->findChild<QDialogButtonBox*>()->button(QDialogButtonBox::Close);
    done->setText(tr("关闭"));
    refresh_properties_layout();
    refresh_workspace_statistics();
    properties_dialog_->show();
    refresh_properties_status();
    properties_dialog_->raise();
    properties_dialog_->activateWindow();
}

void EditorWindow::refresh_properties_status()
{
    if (!properties_dialog_->isVisible()) { return; }
    const auto target = inspector_->pinned_node();
    const auto flow_id = target ? std::optional{target->workflow} : model_->workflow_id();
    const auto* flow = flow_id ? find_workflow(draft(), *flow_id) : nullptr;
    const auto* node = flow && target ? find_node(*flow, target->node) : nullptr;
    if (properties_dialog_->property("sourceLayout").toBool()) {
        if (!is_image_source(node)) { properties_dialog_->close(); return; }
        configure_source_window(*properties_dialog_, true, QStringLiteral("%1 %2")
            .arg(node - flow->nodes.data() + 1).arg(QString::fromStdString(node->name)));
        return;
    }
    const auto flow_name = flow ? QString::fromStdString(flow->name) : tr("流程");
    QString title = tr("流程属性 · %1").arg(flow_name);
    if (target) {
        title = node ? tr("模块属性 · %1 / %2").arg(flow_name, QString::fromStdString(node->name))
                     : tr("模块属性 · 模块已删除");
        if (node) {
            const auto parent = std::ranges::find(flow->containment, node->id, &Containment::child);
            if (parent != flow->containment.end()) {
                if (const auto* group = find_node(*flow, parent->parent)) {
                    title = tr("模块属性 · %1 / %2 / %3").arg(flow_name, QString::fromStdString(group->name),
                        QString::fromStdString(node->name));
                }
            }
            if (const auto* config = std::get_if<ToolConfiguration>(&node->configuration)) {
                if (const auto* tool = registry_.find_descriptor(config->type)) {
                    title += QStringLiteral(" · ") + QString::fromStdString(tool->display_name);
                }
            }
        }
    }
    properties_dialog_->setWindowTitle(title);
    const auto* group = node ? std::get_if<GroupConfiguration>(&node->configuration) : nullptr;
    configured_debug_->setText(inspector_->active_debug() ? inspector_->active_debug_label() : tr("调试本模块"));
    configured_debug_->setVisible(node && !(group && group->loop));
    configured_debug_->setEnabled(node && writable() && !busy_ && !close_confirmed_ && run_controller_->can_submit(*flow));
    configured_status_->setVisible(node);
}

void EditorWindow::switch_canvas_view()
{
    if (shown_workflow_ && view_->isVisible()) {
        canvas_views_[{*shown_workflow_, shown_scope_}] = {view_->getScale(), view_->view_center()};
    }
    shown_workflow_ = model_->workflow_id();
    shown_scope_ = model_->scope();
    scene_->setOrientation(model_->layout_orientation());
    if (shown_workflow_) {
        const auto saved = canvas_views_.find({*shown_workflow_, shown_scope_});
        if (saved != canvas_views_.end()) {
            view_->restore_view(saved->second.scale, saved->second.center);
            return;
        }
    }
    QRectF entry;
    if (const auto* flow = shown_workflow_ ? find_workflow(draft(), *shown_workflow_) : nullptr) {
        const auto* entries = &flow->entries;
        if (shown_scope_) {
            if (const auto* node = find_node(*flow, *shown_scope_)) {
                if (const auto* group = std::get_if<GroupConfiguration>(&node->configuration)) { entries = &group->entries; }
            }
        }
        for (const auto& id : *entries) {
            if (auto* graphic = scene_->nodeGraphicsObject(model_->canvas_id(id))) {
                entry = graphic->sceneBoundingRect();
                break;
            }
        }
    }
    view_->open_at_actual_size(entry);
}

void EditorWindow::refresh_actions()
{
    if (!scene_) { return; }
    const bool available = !busy_ && !close_confirmed_;
    const bool editable = available && writable();
    const bool on_canvas = !overview_action_->isChecked();
    const bool active = on_canvas && model_->workflow_id().has_value();
    const auto editable_node_count = editable && active ? model_->allNodeIds().size() : 0;
    empty_canvas_->setVisible(editable && active && !model_->scope() && !source_
        && draft().workflows.size() == 1 && editable_node_count == 0);
    lock_layout_->setEnabled(available);
    arrange_->setEnabled(editable_node_count > 0 && !scene_->layout_locked());
    const auto selected = on_canvas ? scene_->selected_nodes() : std::vector<NodeId>{};
    const bool has_nodes = !selected.empty();
    const auto* flow = active ? find_workflow(draft(), *model_->workflow_id()) : nullptr;
    const auto* selected_node = flow && selected.size() == 1 ? find_node(*flow, selected.front()) : nullptr;
    const auto* group = selected_node ? std::get_if<GroupConfiguration>(&selected_node->configuration) : nullptr;
    const auto& history = scene_->undoStack();
    const auto selection = diagnostics_->currentItem();
    const int issue = selection ? selection->data(Qt::UserRole).toInt() : -1;
    const bool has_resource = std::ranges::any_of(draft().resources, [](const ResourceDefinition& resource) {
        return std::holds_alternative<ExternalFileResource>(resource.location);
    });
    new_->setEnabled(available);
    open_->setEnabled(available);
    save_->setEnabled(editable && (!directory_ || !history.isClean() || !source_ || source_->offline_device_draft()
        || !source_->migration_notices().empty()));
    save_as_->setEnabled(editable);
    independent_copy_->setEnabled(editable);
    export_workflow_->setEnabled(active && can_export_subgraph(*model_->workflow_id()));
    export_group_->setEnabled(group && can_export_subgraph(*model_->workflow_id(), selected_node->id));
    import_subgraph_->setEnabled(editable);
    archive_policy_->setEnabled(editable);
    flush_archive_->setEnabled(run_controller_ && run_controller_->can_flush_archive());
    resource_copy_->setEnabled(editable && source_.has_value() && has_resource);
    resource_root_->setEnabled(available);
    resources_->setEnabled(available);
    cameras_->setEnabled(available);
    for (auto* dialog : findChildren<CameraManagementDialog*>()) { dialog->setEnabled(available); }
    communication_->setEnabled(available);
    global_triggers_->setEnabled(available);
    const bool listening = run_controller_->communication_events_running();
    listener_status_->setVisible(listening || !draft().communication_events.empty());
    listener_status_->setEnabled(available);
    listener_status_->setText(listening ? tr("通信监听中") : tr("通信未监听"));
    listener_status_->setAccessibleName(tr("%1，打开通信管理").arg(listener_status_->text()));
    listener_status_->setToolTip(tr("%1\n点击打开通信管理").arg(run_controller_->communication_event_status()));
    const bool can_submit = editable && flow && run_controller_->can_submit(*flow);
    run_workflow_->setEnabled(can_submit);
    run_workflow_->setToolTip(can_submit ? tr("单次运行当前流程（F5）") : tr("需要可运行的当前流程和可用的运行会话"));
    const auto targets = flow ? run_controller_->cancellable_workflow_runs(flow->id) : std::vector<RunHandle>{};
    cancel_workflow_->setEnabled(!close_confirmed_ && !targets.empty());
    cancel_workflow_->setVisible(!targets.empty());
    cancel_workflow_->setToolTip(targets.empty() ? tr("当前流程没有可取消的独立运行")
        : targets.size() == 1 ? tr("取消当前流程的第 %1 轮").arg(targets.front().identity().run.value()) : tr("选择要取消的流程轮次"));
    solution_actions_.start->setEnabled(editable && draft().graph && run_controller_->can_start());
    solution_actions_.continuous->setEnabled(run_controller_->solution_continuous()
        || (editable && draft().graph && run_controller_->can_start()));
    clear_results_->setEnabled(available && run_controller_->can_start() && !run_controller_->solution_continuous()
        && !listening && std::ranges::none_of(draft().workflows,
            [this](const Workflow& f) { return run_controller_->can_stop_trigger(f.id); }));
    flow_settings_action_->setEnabled(available && active);
    runtime_design_->setEnabled(editable && run_controller_->can_design_runtime());
    runtime_mode_->setEnabled(available);
    solution_actions_.start->setToolTip(draft().graph ? tr("从方案入口执行已编排的流程") : tr("当前方案未配置流程间编排"));
    const bool can_cancel_solution = run_controller_->can_cancel_solution();
    solution_actions_.stop->setVisible(can_cancel_solution);
    solution_actions_.stop->setEnabled(can_cancel_solution);
    solution_actions_.stop->setToolTip(solution_actions_.stop->isEnabled() ? tr("取消当前整方案运行") : tr("当前没有可取消的整方案运行"));
    QString solution_state;
    const auto activity = run_controller_->solution_activity();
    if (activity == SolutionActivity::Running) {
        solution_state = run_controller_->solution_continuous() ? tr("方案连续运行中") : tr("方案运行中");
    }
    else if (activity == SolutionActivity::CancelRequested) { solution_state = tr("方案已请求取消"); }
    else if (const auto& report = run_controller_->solution_report()) {
        solution_state = tr("方案第 %1 轮 · 执行%2").arg(report->sequence).arg(execution_status_text(report->status));
        if (activity == SolutionActivity::CleaningUp) { solution_state += tr(" · 正在清理"); }
    }
    solution_run_status_->setText(solution_state);
    solution_actions_.report->setEnabled(run_controller_->solution_report().has_value());
    run_group_->setEnabled(can_submit && group && !group->loop);
    debug_node_->setEnabled(can_submit && selected_node && !(group && group->loop));
    debug_node_->setText(group ? tr("调试所选工具组…") : tr("调试所选模块…"));
    const auto selected_run = workspace_cancel_target();
    const auto flow_name = flow ? QString::fromStdString(flow->name) : tr("当前流程");
    cancel_run_->setText(selected_run ? tr("取消“%1”第 %2 轮").arg(flow_name).arg(selected_run->identity().run.value())
                                      : tr("取消工作台所示轮次"));
    cancel_run_->setEnabled(!close_confirmed_ && selected_run && run_controller_->can_cancel(*selected_run));
    const auto detail_run = run_panel_->selected_run();
    run_panel_->set_cancel_enabled(!close_confirmed_ && run_dock_->isVisible() && detail_run && run_controller_->can_cancel(*detail_run));
    arm_trigger_->setEnabled(editable && flow && run_controller_->can_arm_trigger(*flow));
    const bool receiver = flow && run_controller_->uses_camera_reception(flow->id);
    const auto arm_label = tr("启动当前流程触发源");
    arm_trigger_->setText(arm_label);
    arm_trigger_->setToolTip(arm_label);
    arm_trigger_->setVisible(!receiver);
    send_frame_->setVisible(!receiver);
    drain_trigger_->setVisible(!receiver);
    cancel_trigger_->setVisible(!receiver);
    workspace_trigger_->setToolTip(arm_label);
    workspace_trigger_->setIconText(tr("启动触发"));
    const bool armed = available && flow && run_controller_->can_stop_trigger(flow->id);
    workspace_trigger_->setVisible(!receiver);
    workspace_trigger_->setEnabled(editable && flow && !receiver && (!flow->trigger || arm_trigger_->isEnabled()));
    run_panel_->set_camera_status(flow ? run_controller_->camera_status(flow->id) : QString{});
    send_frame_->setEnabled(available && flow && run_controller_->can_send_frame(flow->id));
    drain_trigger_->setText(tr("停止“%1”触发并等待在途运行").arg(flow_name));
    drain_trigger_->setIconText(tr("停止接收"));
    drain_trigger_->setToolTip(drain_trigger_->text());
    cancel_trigger_->setText(tr("停止“%1”触发并取消在途运行").arg(flow_name));
    drain_trigger_->setEnabled(armed);
    cancel_trigger_->setEnabled(armed);
    QString state, state_details;
    if (flow && (flow->trigger || receiver)) {
        state = run_controller_->trigger_status(flow->id);
        state_details = tr("%1 · %2").arg(flow_name, state);
    }
    trigger_stop_button_->setVisible(armed);
    route_status_widget_->setVisible(!state.isEmpty());
    route_status_->setText(state);
    route_status_->setToolTip(state_details);
    reset_state_->setEnabled(editable && selected_node && std::holds_alternative<ToolConfiguration>(selected_node->configuration)
        && run_controller_->can_reset_state({*model_->workflow_id(), selected_node->id}));
    run_limits_->setEnabled(!close_confirmed_);
#ifdef VISIONPRO_WITH_OPENCV
    preview_image_->setEnabled(available);
    preview_resource_->setEnabled(available && std::ranges::any_of(draft().resources,
        [](const ResourceDefinition& resource) { return resource.kind == ResourceKind::Image; }));
    preview_roi_->setEnabled(available && images_->frame().has_value() && selected.size() == 1);
#else
    preview_image_->setEnabled(false);
    preview_resource_->setEnabled(false);
    preview_roi_->setEnabled(false);
#endif
    rename_->setEnabled(editable);
    add_frame_->setEnabled(editable);
    new_workflow_->setEnabled(editable);
    remove_workflow_->setEnabled(editable && active && run_controller_->can_remove_workflow(*model_->workflow_id()));
    tools_->setEnabled(editable && active);
    add_tool_->setEnabled(editable && active && !tools_->selected_type().isEmpty());
    add_group_->setEnabled(editable && active);
    add_loop_->setEnabled(editable && active);
    connect_steps_->setEnabled(editable_node_count >= 2);
    remove_nodes_->setEnabled(editable && has_nodes && !scene_->selected_control());
    remove_link_->setEnabled(editable && on_canvas && scene_->selected_control().has_value());
    remove_invalid_link_->setEnabled(editable && displayed_validation_revision_ == validation_revision_
        && issue >= 0 && static_cast<std::size_t>(issue) < issues_.size()
        && issues_[static_cast<std::size_t>(issue)].location.control_link.has_value());
    copy_->setEnabled(available && has_nodes);
    scene_->set_editing_enabled(editable);
    paste_->setEnabled(editable && active && scene_->can_paste_nodes());
    undo_->setEnabled(editable && history.canUndo());
    redo_->setEnabled(editable && history.canRedo());
    up_->setEnabled(model_->scope().has_value());
    inspector_->setEnabled(editable);
    const auto name = QString::fromStdString(draft().name);
    setWindowTitle(QStringLiteral("VisionPro · %1[*]").arg(name));
    const auto caption = !writable() ? tr("只读 · %1").arg(name)
        : history.isClean() ? name : tr("%1 *").arg(name);
    document_role_->setText(writable() ? tr("编辑") : tr("只读"));
    solution_name_->setText(solution_name_->fontMetrics().elidedText(caption, Qt::ElideMiddle, 200).replace(u'&', "&&"));
    solution_name_->setAccessibleName(tr("当前方案 · %1").arg(caption));
    solution_name_->setEnabled(editable);
    solution_name_->setToolTip(editable ? tr("%1\n点击重命名方案").arg(name) : caption);
    setWindowModified(!history.isClean());
    refresh_properties_status();
}

void EditorWindow::add_coordinate_frame()
{
    QDialog dialog(this);
    dialog.setWindowTitle(QStringLiteral("添加坐标系"));
    auto* form = new QFormLayout(&dialog);
    auto* name = new QLineEdit(&dialog);
    name->setObjectName(QStringLiteral("coordinateFrameId"));
    auto* kind = new QComboBox(&dialog);
    kind->setObjectName(QStringLiteral("coordinateFrameKind"));
    kind->addItems({QStringLiteral("物理坐标（毫米，X 向右，Y 向上）"), QStringLiteral("图像坐标（像素，X 向右，Y 向下）")});
    form->addRow(QStringLiteral("坐标系 ID"), name);
    form->addRow(QStringLiteral("坐标约定"), kind);
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
    form->addRow(buttons);
    connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    if (dialog.exec() != QDialog::Accepted) { return; }
    scene_->edit_draft(QStringLiteral("添加坐标系"), [&](Solution& candidate) -> Result<std::monostate> {
        auto parsed = SchemaIdFactory::parse<CoordinateSystemId>(name->text().trimmed().toStdString());
        if (auto* issue = std::get_if<Diagnostic>(&parsed)) { return *issue; }
        const auto id = std::get<CoordinateSystemId>(parsed);
        if (std::ranges::find(candidate.coordinates, id, &CoordinateFrameDefinition::id) != candidate.coordinates.end()) {
            return Diagnostic{ErrorCode::DuplicateIdentity, Severity::Error, {}, "This coordinate frame ID is already declared."};
        }
        const bool image = kind->currentIndex() == 1;
        candidate.coordinates.push_back({id, image ? CoordinateKind::Image : CoordinateKind::Physical,
            image ? MeasurementUnit::Pixel : MeasurementUnit::Millimetre, {0, 0}, {1, 0}, {0, image ? -1.0 : 1.0},
            image ? Handedness::LeftHanded : Handedness::RightHanded});
        return std::monostate{};
    });
}

void EditorWindow::make_new_document()
{
    const auto name = ask_name(this, tr("新建方案"), tr("未命名方案"));
    if (!name) { return; }
    auto solution = make_empty_solution(*name);
    if (const auto* failure = std::get_if<Diagnostic>(&solution)) {
        report_error(QString::fromStdString(failure->message));
        return;
    }
    replace_canvas(std::get<Solution>(std::move(solution)));
    directory_.reset();
    source_.reset();
    pending_baseline_.reset();
    file_notices_.clear();
    render_diagnostics();
    refresh_actions();
}

bool EditorWindow::confirm_replacement(Continuation next)
{
    if (busy_) { return false; }
    if (branch_dialog_ && !branch_dialog_->close()) { return false; }
    if (formatting_dialog_ && !formatting_dialog_->close()) { return false; }
    if (condition_dialog_ && !condition_dialog_->close()) { return false; }
    if (scene_->undoStack().isClean()) { next(); return true; }
    const auto choice = QMessageBox::question(this, QStringLiteral("尚未保存的修改"),
        QStringLiteral("是否保存对“%1”的修改？").arg(QString::fromStdString(draft().name)),
        QMessageBox::Save | QMessageBox::Discard | QMessageBox::Cancel, QMessageBox::Save);
    if (choice == QMessageBox::Save) { begin_save(std::move(next)); }
    if (choice == QMessageBox::Discard) { next(); return true; }
    return false;
}

void EditorWindow::closeEvent(QCloseEvent* event)
{
    event->ignore();
    if (busy_) {
        close_when_idle_ = true;
        show_status(QStringLiteral("文件操作完成后将关闭窗口。"));
        return;
    }
    if (branch_dialog_ && !branch_dialog_->close()) { return; }
    if (formatting_dialog_ && !formatting_dialog_->close()) { return; }
    if (condition_dialog_ && !condition_dialog_->close()) { return; }
    if (!close_confirmed_ && !scene_->undoStack().isClean()) {
        try {
            confirm_replacement([this] {
                close_confirmed_ = true;
                refresh_actions();
                QTimer::singleShot(0, this, [this] { close(); });
            });
        } catch (...) {
            report_error(QStringLiteral("无法关闭编辑器。"));
        }
        return;
    }
    close_confirmed_ = true;
    if (run_controller_->has_session_work()) {
        run_panel_->clear();
        run_controller_->reset_document();
        show_status(QStringLiteral("正在等待运行结束并释放资源…"));
        refresh_actions();
        return;
    }
    save_workspace_layout();
    properties_dialog_->hide();
    event->accept();
}

void EditorWindow::restore_default_layout()
{
    const QSize available = screen()->availableGeometry().size();
    setWindowState(windowState() & ~Qt::WindowMaximized & ~Qt::WindowFullScreen);
    resize(QSize(1440, 800).boundedTo(available));
    restoreState(default_window_state_, workspace_layout_version);
    toolbar_->show();
    canvas_host_->restoreState(default_canvas_state_, workspace_layout_version);
    tools_->close_drawer();
    show_history_->setChecked(true);
    workspace_splitter_->setSizes({WorkspaceToolbox::rail_width, 700, 650});
    results_splitter_->setSizes({510, 215});
    properties_dialog_->resize(QSize(680, 540).boundedTo(available));
    if (layout_settings_) { layout_settings_->remove(QStringLiteral("workspace/layout")); }
}

void EditorWindow::restore_workspace_layout()
{
    if (!layout_settings_) { return; }
    auto& settings = *layout_settings_;
    settings.beginGroup(QStringLiteral("workspace/layout"));
    const int version = settings.value("version").toInt();
    if (version != 1 && version != workspace_layout_version) {
        settings.endGroup();
        return;
    }
    // Qt matches toolbars by objectName even after they move under the ribbon or a tab.
    // Replaying the old dock rows positions these children outside their parents' clips.
    const bool restored = restoreGeometry(settings.value("geometry").toByteArray())
        && (version == 1 || (restoreState(settings.value("window").toByteArray(), workspace_layout_version)
            && canvas_host_->restoreState(settings.value("canvasWindow").toByteArray(), workspace_layout_version)))
        && workspace_splitter_->restoreState(settings.value("columns").toByteArray())
        && results_splitter_->restoreState(settings.value("results").toByteArray());
    if (restored) {
        // Older layouts reserved a wider first column. Give the space back to the canvas.
        auto sizes = workspace_splitter_->sizes();
        if (sizes.front() != WorkspaceToolbox::rail_width) {
            sizes[1] += sizes.front() - WorkspaceToolbox::rail_width;
            sizes[0] = WorkspaceToolbox::rail_width;
            workspace_splitter_->setSizes(sizes);
        }
    }
    show_history_->setChecked(settings.value("showResults", true).toBool());
    toolbar_->setVisible(settings.value("showToolbar", true).toBool());
    properties_dialog_->resize(settings.value("propertiesSize", QSize(680, 540)).toSize()
        .boundedTo(screen()->availableGeometry().size()));
    settings.endGroup();
    if (!restored) { restore_default_layout(); }
}

void EditorWindow::save_workspace_layout()
{
    if (!layout_settings_) { return; }
    auto& settings = *layout_settings_;
    settings.beginGroup(QStringLiteral("workspace/layout"));
    settings.setValue("version", workspace_layout_version);
    settings.setValue("geometry", saveGeometry());
    settings.setValue("window", saveState(workspace_layout_version));
    settings.setValue("showToolbar", !toolbar_->isHidden());
    settings.setValue("canvasWindow", canvas_host_->saveState(workspace_layout_version));
    settings.setValue("columns", workspace_splitter_->saveState());
    settings.setValue("results", results_splitter_->saveState());
    settings.setValue("showResults", show_history_->isChecked());
    settings.remove("pinned");
    settings.remove("drawerWidth");
    settings.setValue("propertiesSize", properties_dialog_->property("sourceLayout").toBool()
        ? properties_dialog_->property("standardSize").toSize() : properties_dialog_->size());
    settings.endGroup();
}

void EditorWindow::queue_diagnostics()
{
    ++validation_revision_;
    validation_timer_->start();
}

void EditorWindow::validate_draft()
{
    if (validating_) { return; }
    const auto revision = validation_revision_;
    auto result = std::make_shared<std::vector<Diagnostic>>();
    auto* worker = QThread::create([candidate = draft(), registry = registry_, result] {
        try {
            auto validation = diagnose_solution(candidate, registry.descriptors());
            if (auto* failure = std::get_if<Diagnostic>(&validation)) {
                result->push_back(std::move(*failure));
            } else {
                *result = std::get<std::vector<Diagnostic>>(std::move(validation));
            }
        } catch (...) {
            result->push_back({ErrorCode::ExecutionBoundaryFailure, Severity::Error, {}, "Could not validate the draft."});
        }
    });
    validating_ = true;
    connect(worker, &QThread::finished, this, [this, revision, result] {
        validating_ = false;
        if (revision == validation_revision_) {
            issues_ = std::move(*result);
            displayed_validation_revision_ = revision;
            render_diagnostics();
        } else {
            validation_timer_->start();
        }
    });
    connect(worker, &QThread::finished, worker, &QObject::deleteLater);
    worker->start();
}

void EditorWindow::render_diagnostics()
{
    diagnostics_->clear();
    for (const auto& notice : file_notices_) {
        auto* item = new QListWidgetItem(notice, diagnostics_);
        item->setData(Qt::UserRole, -1);
        item->setToolTip(notice);
    }
    if (source_) {
        const auto notices = source_->migration_notices();
        for (std::size_t index = 0; index < notices.size(); ++index) {
            auto* item = new QListWidgetItem(QString::fromStdString(notices[index].message), diagnostics_);
            item->setData(Qt::UserRole, -1);
            item->setData(Qt::UserRole + 2, static_cast<int>(index));
            item->setToolTip(item->text());
        }
    }
    for (std::size_t index = 0; index < issues_.size(); ++index) {
        const auto& diagnostic = issues_[index];
        const auto location = diagnostic_location(draft(), diagnostic.location);
        const auto message = QString::fromStdString(diagnostic.message);
        auto* item = new QListWidgetItem(location.isEmpty() ? message : location + QStringLiteral("  —  ") + message, diagnostics_);
        item->setData(Qt::UserRole, static_cast<int>(index));
        item->setToolTip(item->text());
    }
    if (run_error_) {
        const auto location = diagnostic_location(draft(), run_error_->location);
        const auto message = tr("运行 · %1").arg(run_diagnostic_text(*run_error_));
        auto* item = new QListWidgetItem(location.isEmpty() ? message : location + QStringLiteral("  —  ") + message, diagnostics_);
        item->setData(Qt::UserRole, -1);
        item->setData(Qt::UserRole + 1, true);
        item->setToolTip(item->text());
    }
    diagnostics_button_->setText(diagnostics_->count() ? tr("诊断 (%1)").arg(diagnostics_->count()) : tr("诊断"));
    refresh_actions();
}

void EditorWindow::locate_diagnostic(QListWidgetItem* item)
{
    const int index = item->data(Qt::UserRole).toInt();
    const auto* diagnostic = item->data(Qt::UserRole + 1).toBool() && run_error_ ? &*run_error_
        : (index >= 0 && static_cast<std::size_t>(index) < issues_.size() ? &issues_[static_cast<std::size_t>(index)] : nullptr);
    const auto notice = item->data(Qt::UserRole + 2);
    if (source_ && notice.isValid()) {
        const auto notices = source_->migration_notices();
        const auto row = notice.toUInt();
        if (row < notices.size()) { diagnostic = &notices[row]; }
    }
    if (!diagnostic) { return; }
    const auto location = diagnostic->location;
    if (location.workflow && overview_action_->isChecked()) { set_overview_visible(false); }
    if (location.workflow && !scene_->select_workflow(*location.workflow)) { return; }
    if (location.node) {
        if (!scene_->reveal_node(*location.node)) { return; }
        if (const auto* graphic = scene_->nodeGraphicsObject(model_->canvas_id(*location.node))) { view_->centerOn(graphic); }
    } else if (location.workflow && location.input) {
        while (model_->scope() && scene_->parent_scope()) {}
        scene_->clearSelection();
    } else {
        return;
    }
    const auto* flow = location.workflow ? find_workflow(draft(), *location.workflow) : nullptr;
    const auto* node = flow && location.node ? find_node(*flow, *location.node) : nullptr;
    if (location.input || location.parameter || (location.control_link && (is_integer_branch(node) || is_condition_branch(node)))) {
        show_properties();
        if (formatting_dialog_) {
            if (auto* editor = formatting_dialog_->findChild<FormattingEditor*>()) { editor->focus_diagnostic(location); }
            return;
        }
        if (branch_dialog_) {
            const auto* row = location.path.empty() ? nullptr : std::get_if<DiagnosticElementIndex>(&location.path.front());
            auto* field = branch_dialog_->findChild<QWidget*>("conditionAdd");
            for (auto* link : branch_dialog_->findChildren<QPushButton*>("conditionSubscribe")) {
                if ((location.input && link->property("inputId").toString() == QString::fromUtf8(location.input->text()))
                    || (row && link->property("row").toULongLong() == row->value)) { field = link; break; }
            }
            if (field) { field->setFocus(Qt::OtherFocusReason); }
            return;
        }
        auto* property_editor = condition_dialog_ ? &condition_dialog_->inspector() : inspector_;
        if (!property_editor->focus_diagnostic_field(location)) {
            show_status(tr("当前属性中找不到此诊断对应的字段。"));
        }
    }
}

void EditorWindow::remove_diagnosed_link()
{
    if (displayed_validation_revision_ != validation_revision_) { return; }
    const auto* selected = diagnostics_->currentItem();
    if (!selected) { return; }
    const int index = selected->data(Qt::UserRole).toInt();
    if (index < 0 || static_cast<std::size_t>(index) >= issues_.size()) { return; }
    const auto location = issues_[static_cast<std::size_t>(index)].location;
    if (!location.workflow || !location.control_link) { return; }
    scene_->edit_draft(QStringLiteral("Remove diagnosed control link"), [location](Solution& candidate) -> Result<std::monostate> {
        const auto flow = std::ranges::find(candidate.workflows, *location.workflow, &Workflow::id);
        if (flow != candidate.workflows.end()) {
            auto link = std::ranges::find(flow->control_links, *location.control_link, &ControlLink::id);
            if (link != flow->control_links.end()) {
                auto source = std::ranges::find(flow->nodes, link->source, &Node::id);
                flow->control_links.erase(link);
                if (source != flow->nodes.end() && is_integer_branch(&*source)) { return update_branch_outlets(*source, *flow); }
                return std::monostate{};
            }
        }
        return Diagnostic{ErrorCode::InvalidControlLink, Severity::Error, location, "The control link is no longer present."};
    });
}

void EditorWindow::report_error(const QString& message)
{
    file_notices_ = {message};
    render_diagnostics();
    show_status(message);
}

void EditorWindow::show_status(const QString& message)
{
    record_event(message);
    statusBar()->showMessage(message, 8500);
}

} // namespace visionpro::ui
