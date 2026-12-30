#include "editor_window.hpp"

#include "control_graph_model.hpp"
#include "editor_inspector.hpp"
#include "run_controller.hpp"
#include "run_panel.hpp"
#include "workspace_appearance.hpp"
#include "workspace_toolbox.hpp"
#include "workspace_icons.hpp"
#include "workspace_results.hpp"
#include "workspace_style.hpp"
#include <visionpro/core/id_factory.hpp>
#include <visionpro/infrastructure/camera_trigger_route.hpp>
#include <visionpro/workflow/validation.hpp>
#include <visionpro/infrastructure/subgraph_package.hpp>
#include <visionpro/workflow/model.hpp>
#include "control_scene.hpp"
#include "run_image.hpp"

#include <QAction>
#include <QCheckBox>
#include <QContextMenuEvent>
#include <QDialog>
#include <QDialogButtonBox>
#include <QGridLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QMessageBox>
#include <QMouseEvent>
#include <QPushButton>
#include <QToolButton>
#include <QHeaderView>
#include <QStackedWidget>
#include <QTabBar>
#include <QToolBar>
#include <QTreeWidget>
#include <QVBoxLayout>
#include <algorithm>
#include <utility>

namespace visionpro::ui {
using namespace workflow;

namespace {
// QTabBar can emit tabBarClicked on press, before the platform's context event.
// Consume the whole right click, including clicks on a card's child controls.
class WorkflowMenuFilter final : public QObject {
public:
    WorkflowMenuFilter(QWidget* surface, std::function<void(QPoint)> show, QWidget* viewport = nullptr)
        : QObject(surface), show_(std::move(show))
    {
        surface->installEventFilter(this);
        // The overview owns just its two background surfaces, never card descendants.
        if (viewport) { viewport->installEventFilter(this); return; }
        for (auto* widget : surface->findChildren<QWidget*>()) { widget->installEventFilter(this); }
    }

    bool eventFilter(QObject* object, QEvent* event) override
    {
        if (event->type() == QEvent::ContextMenu) {
            auto* context = static_cast<QContextMenuEvent*>(event);
            if (context->reason() != QContextMenuEvent::Mouse) { show_(context->globalPos()); }
            return true;
        }
        if (event->type() != QEvent::MouseButtonPress && event->type() != QEvent::MouseButtonDblClick
            && event->type() != QEvent::MouseButtonRelease) { return false; }
        auto* mouse = static_cast<QMouseEvent*>(event);
        if (mouse->button() != Qt::RightButton) { return false; }
        if (event->type() == QEvent::MouseButtonRelease) {
            const auto position = std::exchange(press_, std::nullopt);
            if (position && mouse->buttons() == Qt::NoButton && static_cast<QWidget*>(object)->isVisible()) {
                show_(*position);
            }
        } else {
            press_ = mouse->globalPosition().toPoint();
        }
        return true;
    }

private:
    std::function<void(QPoint)> show_;
    std::optional<QPoint> press_;
};

class CameraCard final : public QPushButton {
public:
    using QPushButton::QPushButton;
    std::function<void()> open;
protected:
    void mouseDoubleClickEvent(QMouseEvent* event) override
    {
        if (event->button() != Qt::LeftButton) { QPushButton::mouseDoubleClickEvent(event); return; }
        event->accept();
        setDown(false);
        open();
    }
};

std::optional<std::uint32_t> workflow_milliseconds(const QString& text)
{
    // Keep the entire entry visible so a rejected sign or decimal cannot turn into a valid number.
    if (text.isEmpty() || !std::ranges::all_of(text, [](QChar c) { return c >= u'0' && c <= u'9'; })) { return {}; }
    bool ok = false;
    const auto value = text.toUInt(&ok);
    if (!ok || value > WorkflowRunPolicy::max_ms) { return {}; }
    return value;
}

void edit_workflow_time(ControlScene& scene, QWidget* owner, const QString& title, const QString& name,
                        bool interval, std::uint32_t initial, std::uint32_t period,
                        std::function<void(std::uint32_t)> apply)
{
    auto* dialog = new QDialog(owner);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->setObjectName(interval ? "workflowIntervalDialog" : "workflowTimeoutDialog");
    dialog->setWindowTitle(title);
    dialog->setPalette(configuration_palette());
    dialog->setFont(workspace_font());
    dialog->setMinimumWidth(360);
    auto* layout = new QVBoxLayout(dialog);
    layout->setContentsMargins(18, 16, 18, 14);
    layout->setSpacing(12);
    auto* target = new QLabel(dialog);
    target->setObjectName("workflowTimeTarget");
    target->setTextFormat(Qt::PlainText);
    target->setText(QObject::tr("流程  %1").arg(name));
    target->setWordWrap(true);
    target->setFont(workspace_font(WorkspaceText::Heading));
    layout->addWidget(target);
    auto* row = new QHBoxLayout;
    auto* label = new QLabel(interval ? QObject::tr("运行间隔") : QObject::tr("超时时间"), dialog);
    auto* input = new QLineEdit(QString::number(initial), dialog);
    input->setObjectName("workflowMilliseconds");
    input->setAccessibleName(label->text() + QObject::tr("（毫秒）"));
    input->setMinimumHeight(workspace_size::control_height);
    input->setInputMethodHints(Qt::ImhDigitsOnly);
    label->setBuddy(input);
    row->addWidget(label);
    row->addWidget(input, 1);
    row->addWidget(new QLabel(QStringLiteral("ms"), dialog));
    layout->addLayout(row);
    auto* hint = new QLabel(dialog);
    hint->setObjectName("workflowTimeHint");
    hint->setWordWrap(true);
    layout->addWidget(hint);
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, dialog);
    auto* ok = buttons->button(QDialogButtonBox::Ok);
    ok->setText(QObject::tr("确定"));
    ok->setDefault(true);
    buttons->button(QDialogButtonBox::Cancel)->setText(QObject::tr("取消"));
    layout->addWidget(buttons);
    const auto validate = [=] {
        const auto value = workflow_milliseconds(input->text());
        ok->setEnabled(value.has_value());
        auto message = interval ? QObject::tr("0 表示沿用当前连续运行节拍。") : QObject::tr("0 表示不限制本轮流程的执行时间。");
        if (!value) { message = QObject::tr("请输入 0 至 %1 之间的整数。").arg(WorkflowRunPolicy::max_ms); }
        else if (interval && period > *value) {
            message += QObject::tr("\n触发源周期为 %1 ms，实际间隔至少为 %1 ms。").arg(period);
        }
        auto palette = hint->palette();
        palette.setColor(QPalette::WindowText, value ? configuration_colors().secondary : configuration_colors().error);
        hint->setPalette(palette);
        hint->setText(message);
        input->setAccessibleDescription(message);
    };
    QObject::connect(input, &QLineEdit::textChanged, dialog, validate);
    QObject::connect(buttons, &QDialogButtonBox::accepted, dialog, &QDialog::accept);
    QObject::connect(buttons, &QDialogButtonBox::rejected, dialog, &QDialog::reject);
    QObject::connect(&scene, &QObject::destroyed, dialog, &QDialog::reject);
    QObject::connect(dialog, &QDialog::accepted, owner, [input, apply = std::move(apply)] {
        if (const auto value = workflow_milliseconds(input->text())) { apply(*value); }
    });
    validate();
    input->selectAll();
    dialog->open();
}
} // namespace

void EditorWindow::bind_workflow_menu(QWidget* surface, std::optional<core::WorkflowId> card)
{
    new WorkflowMenuFilter(surface, [this, surface, card](QPoint position) {
        if (!scene_ || !surface->isVisible()) { return; }
        auto target = card;
        if (!target) {
            const auto row = workflows_->tabAt(workflows_->mapFromGlobal(position));
            if (row < 0) { return; }
            const auto id = core::IdFactory::parse<core::WorkflowId>(workflows_->tabData(row).toString().toStdString());
            if (const auto* parsed = std::get_if<core::WorkflowId>(&id)) { target = *parsed; }
        }
        if (target && find_workflow(draft(), *target)) { show_workflow_menu(*target, position); }
    });
}

QString EditorWindow::workflow_removal_blocker(core::WorkflowId id) const
{
    if (!run_controller_->can_remove_workflow(id)) { return tr("请先停止运行、触发或通信监听，等待当前任务结束。"); }
    auto reason = scene_->workflow_removal_blocker(id);
    if (reason.isEmpty() && runtime_layout_uses_workflow(id)) {
        return tr("运行界面仍绑定此流程，请先在运行界面设计中移除或更换来源。");
    }
    return reason;
}

void EditorWindow::show_workflow_menu(core::WorkflowId id, const QPoint& position)
{
    const auto* target = find_workflow(draft(), id);
    if (!target) { return; }
    auto* menu = new QMenu(this);
    menu->setObjectName("workflowContextMenu");
    menu->setAttribute(Qt::WA_DeleteOnClose);
    style_context_menu(*menu);
    const auto valid = [this, id, current = document_edit_guard()] {
        return current() && find_workflow(draft(), id);
    };
    auto* export_flow = action(*menu, tr("流程导出"), "exportWorkflowHere", [this, id, valid] {
        if (valid()) { choose_subgraph_export(id); }
    });
    auto* copy = action(*menu, tr("流程拷贝"), "copyWorkflowHere", [this, id, valid] {
        if (!valid()) { return; }
        scene_->edit_draft(tr("流程拷贝"), [this, id](Solution& candidate) -> core::Result<std::monostate> {
            auto result = clone_workflow(candidate, id);
            if (auto* issue = std::get_if<core::Diagnostic>(&result)) { return std::move(*issue); }
            auto& cloned = std::get<WorkflowCopy>(result);
            candidate.workflows.push_back(std::move(cloned.workflow));
            if (cloned.layout) { candidate.layouts.push_back(std::move(*cloned.layout)); }
            // Disabled flows still participate in the hardware receiver plan.
            // Check the projection without writing its execution-only fields to the draft.
            if (std::ranges::any_of(candidate.workflows.back().nodes, [](const Node& node) {
                    return std::ranges::any_of(node.resources, [](const auto& slot) { return slot.slot.text() == "camera"; });
                })) {
                auto projected = candidate;
                auto checked = infrastructure::derive_camera_triggers(projected, registry_);
                if (auto* issue = std::get_if<core::Diagnostic>(&checked)) { return std::move(*issue); }
                if (const auto& trigger = projected.workflows.back().trigger; trigger && trigger->camera) {
                    return core::Diagnostic{core::ErrorCode::InvalidModel, core::Severity::Error, {},
                        "拷贝此流程会增加硬触发接收者，请先解除图像源的硬触发采集设置。"};
                }
            }
            return validate_public_catalog(candidate, registry_.descriptors());
        });
    });
    menu->addSeparator();
    const auto change = [this, valid, id](const QString& label, auto field, auto value) {
        if (!valid() || find_workflow(draft(), id)->run_policy.*field == value) { return; }
        scene_->edit_draft(label, [id, field, value](Solution& candidate) -> core::Result<std::monostate> {
            const auto flow = std::ranges::find(candidate.workflows, id, &Workflow::id);
            if (flow == candidate.workflows.end()) {
                return core::Diagnostic{core::ErrorCode::UnknownTarget, core::Severity::Error, {}, "设置的流程已不存在。"};
            }
            flow->run_policy.*field = value;
            return std::monostate{};
        });
    };
    const auto time_action = [&](const QString& title, const char* command, std::uint32_t WorkflowRunPolicy::*field) {
        return action(*menu, title, command, [this, id, title, field, valid, change] {
            if (!valid()) { return; }
            const auto& flow = *find_workflow(draft(), id);
            const auto period = flow.trigger && flow.trigger->mode == TriggerMode::Continuous ? flow.trigger->interval_ms : 0u;
            edit_workflow_time(*scene_, this, title, QString::fromStdString(flow.name), field == &WorkflowRunPolicy::interval_ms,
                flow.run_policy.*field, period, [change, title, field](std::uint32_t value) { change(title, field, value); });
        });
    };
    auto* interval = time_action(tr("设置运行间隔"), "setWorkflowIntervalHere", &WorkflowRunPolicy::interval_ms);
    auto* stop = menu->addAction(tr("流程执行 NG 时停止"));
    stop->setObjectName("stopWorkflowOnNgHere");
    stop->setCheckable(true);
    stop->setChecked(target->run_policy.stop_on_ng);
    stop->setToolTip(tr("流程中有模块判为 NG 时停止后续执行，跳过尚未启动的存图、发送数据等操作。"));
    menu->setToolTipsVisible(true);
    connect(stop, &QAction::triggered, this, [change](bool checked) {
        change(tr("流程执行 NG 时停止"), &WorkflowRunPolicy::stop_on_ng, checked);
    });
    auto* timeout = time_action(tr("设置流程超时时间"), "setWorkflowTimeoutHere", &WorkflowRunPolicy::timeout_ms);
    menu->addSeparator();
    auto* rename = action(*menu, tr("重命名"), "renameWorkflowHere", [this, id, valid] {
        if (valid()) { inspector_->rename_workflow(this, id); }
    });
    auto* remove = action(*menu, tr("删除"), "removeWorkflowHere", [this, id, valid] {
        if (valid()) { confirm_workflow_removal(id); }
    });
    const bool editable = valid();
    export_flow->setEnabled(editable && can_export_subgraph(id));
    copy->setEnabled(editable);
    for (auto* item : {interval, stop, timeout}) { item->setEnabled(editable); }
    const auto reason = editable ? workflow_removal_blocker(id) : QString{};
    rename->setEnabled(editable);
    remove->setEnabled(editable && reason.isEmpty());
    if (!reason.isEmpty()) { remove->setToolTip(reason); }
    menu->popup(position);
}

void EditorWindow::bind_overview_menu(QWidget* viewport)
{
    new WorkflowMenuFilter(flow_cards_, [this, viewport](QPoint position) {
        if (!scene_ || !overview_action_->isChecked() || !viewport->isVisible()) { return; }
        // Labels, disabled buttons and queue/camera cards can propagate mouse
        // events. Check the original point, not just the receiver of the event.
        const auto local = viewport->mapFromGlobal(position);
        const auto* hit = viewport->childAt(local);
        if (!viewport->rect().contains(local) || (hit && hit != flow_cards_)) { return; }

        auto* menu = new QMenu(this);
        menu->setObjectName("overviewContextMenu");
        menu->setAttribute(Qt::WA_DeleteOnClose);
        style_context_menu(*menu);
        const auto valid = document_edit_guard();
        const auto command = [&](QMenu& parent, const QString& label, const char* name,
                                 QAction* permission, Continuation invoke) {
            auto* item = action(parent, label, name, [valid, permission, invoke = std::move(invoke)] {
                if (valid() && permission->isEnabled()) { invoke(); }
            });
            item->setEnabled(valid() && permission->isEnabled());
        };
        command(*menu, tr("导入流程"), "importWorkflowHere", import_subgraph_,
            [this] { choose_subgraph_import(infrastructure::SubgraphKind::Workflow); });
        menu->addSeparator();
        auto* tools = menu->addMenu(tr("工具"));
        tools->setObjectName("overviewTools");
        style_context_menu(*tools);
        command(*tools, tr("流程"), "addOverviewWorkflow", new_workflow_, [this] { new_workflow_->trigger(); });
        command(*tools, tr("数据队列"), "addOverviewQueue", resources_, [this] { add_overview_queue(); });
        command(*tools, tr("全局相机"), "addOverviewCamera", cameras_, [this] { add_overview_camera(); });
        tools->menuAction()->setEnabled(valid());
        menu->popup(position);
    }, viewport);
}

void EditorWindow::confirm_workflow_removal(core::WorkflowId id)
{
    if (!new_workflow_->isEnabled()) { return; }
    const auto* flow = find_workflow(draft(), id);
    if (!flow) { return; }
    if (auto reason = workflow_removal_blocker(id); !reason.isEmpty()) { report_error(reason); return; }
    const QPointer<ControlScene> scene(scene_.get());
    const auto revision = scene->revision();
    const auto name = QString::fromStdString(flow->name);
    const auto impact = tr("确定删除流程“%1”吗？\n流程 ID  %2\n将同时删除其中的 %3 个模块、连线、布局、局部变量和触发设置。方案资源和其他流程将保留。")
        .arg(name, QString::fromStdString(id.to_string()), QString::number(flow->nodes.size()));
    QMessageBox box(QMessageBox::Question, tr("删除流程"), impact, QMessageBox::Yes | QMessageBox::Cancel, this);
    box.setTextFormat(Qt::PlainText);
    box.setDefaultButton(QMessageBox::Cancel);
    if (box.exec() != QMessageBox::Yes || !scene || revision != scene->revision() || !new_workflow_->isEnabled()) { return; }
    if (auto reason = workflow_removal_blocker(id); !reason.isEmpty()) { report_error(reason); return; }
    scene->remove_workflow(id);
}

void EditorWindow::set_overview_visible(bool visible)
{
    if (!view_) { return; }
    overview_action_->setChecked(visible);
    work_pages_->setCurrentWidget(visible ? overview_page_ : static_cast<QWidget*>(view_));
    flow_commands_->setVisible(!visible && model_->workflow_id().has_value());
    if (visible) { rebuild_flow_cards(); refresh_overview(); }
    else {
        results_->set_resource(nullptr);
        inspect_flow_->setChecked(false);
    }
    refresh_actions();
}

void EditorWindow::rebuild_flow_cards()
{
    auto* grid = static_cast<QGridLayout*>(flow_cards_->layout());
    while (auto* item = grid->takeAt(0)) {
        item->widget()->hide();
        item->widget()->deleteLater();
        delete item;
    }
    int index = 0;
    const auto place = [&](QWidget* card) {
        grid->addWidget(card, index / 2, index % 2);
        card->show();
        ++index;
    };
    const auto section = [&](const QString& label) {
        index += index % 2;
        auto* heading = new QLabel(label, flow_cards_);
        auto font = heading->font();
        font.setBold(true);
        heading->setFont(font);
        grid->addWidget(heading, index / 2, 0, 1, 2);
        index += 2;
    };
    if (draft().workflows.empty()) { section(tr("使用流程栏的“+”添加首个流程")); }
    for (const auto& flow : draft().workflows) {
        const auto id = flow.id;
        auto* card = new QGroupBox(flow_cards_);
        card->setObjectName("workflowCard");
        card->setProperty("workflowId", QString::fromStdString(id.to_string()));
        auto* layout = new QGridLayout(card);
        const auto name = QString::fromStdString(flow.name);
        const bool entry = draft().graph && std::ranges::find(draft().graph->entries, id) != draft().graph->entries.end();
        auto* title = new QPushButton((entry ? tr("入口 · ") : QString{}) + fontMetrics().elidedText(name, Qt::ElideMiddle, 150), card);
        title->setFlat(true);
        title->setToolTip(tr("查看“%1”的图像和结果").arg(name));
        layout->addWidget(title, 0, 0, 1, 3);
        const auto select = [this,id] {
            results_->set_resource(nullptr);
            if (!scene_->select_workflow(id)) { return; }
            scene_->clearSelection();
            inspect_flow_->setChecked(true);
            refresh_workspace_selection();
        };
        connect(title, &QPushButton::clicked, this, select);
        const auto tool = [&](int col, WorkspaceIcon icon, const QString& label, auto invoke) {
            auto* b = new QToolButton(card);
            b->setIcon(workspace_toolbar_icon(icon));
            b->setToolTip(label);
            b->setAccessibleName(label);
            b->setAutoRaise(true);
            layout->addWidget(b, 1, col);
            connect(b, &QToolButton::clicked, this, invoke);
            return b;
        };
        auto* once = tool(0, WorkspaceIcon::Run, tr("执行流程"), [this,id,select] {
            select();
            start_run({}, {}, id);
        });
        auto* repeat = tool(1, WorkspaceIcon::Repeat, tr("启动触发"), [this,id,select] {
            select();
            if (run_controller_->can_stop_trigger(id)) { run_controller_->stop_trigger(id, TriggerStopMode::Drain); }
            else { run_controller_->arm_trigger(draft(), {source_,directory_,roots_,workspace_image_selection_->edit_generation},id); }
        });
        auto* settings = tool(2, WorkspaceIcon::Configure, tr("流程设置"), [this,id] { show_debug_configuration(id); });
        settings->setObjectName("openFlowSettings");
        once->setText(tr("单次"));
        once->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
        repeat->setObjectName("flowCardTrigger");
        repeat->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
        auto* route = new QLabel(card);
        route->setTextFormat(Qt::PlainText);
        route->setWordWrap(true);
        layout->addWidget(route, 3, 0, 1, 3);
        auto* stats = new QLabel(card);
        stats->setObjectName("flowCardState");
        layout->addWidget(stats, 2, 0, 1, 2);
        auto* enabled = new QCheckBox(tr("启用"), card);
        enabled->setObjectName("flowCardEnabled");
        enabled->setChecked(flow.enabled);
        layout->addWidget(enabled, 2, 2);
        connect(enabled, &QCheckBox::clicked, this, [this,id](bool state) {
            if (busy_ || !writable()) { return; }
            scene_->edit_draft(tr("更改流程启用状态"), [id,state](Solution& solution) -> core::Result<std::monostate> {
                for (auto& f : solution.workflows) { if (f.id == id) { f.enabled = state; } }
                return std::monostate{};
            });
        });
        const auto update = [this,id,stats,once,repeat,enabled,route] {
            const auto* current = model_ ? find_workflow(draft(), id) : nullptr;
            if (!current) { return; }
            const bool stop = run_controller_->can_stop_trigger(id);
            enabled->setEnabled(writable() && !busy_);
            enabled->setChecked(current->enabled);
            repeat->setVisible(!run_controller_->uses_camera_reception(id));
            once->setEnabled(writable() && !busy_ && run_controller_->can_submit(*current));
            repeat->setEnabled(stop || (writable() && !busy_ && run_controller_->can_arm_trigger(*current)));
            repeat->setIcon(workspace_toolbar_icon(stop ? WorkspaceIcon::Stop : WorkspaceIcon::Repeat));
            const auto action = stop ? tr("停止接收") : tr("启动触发");
            repeat->setText(fontMetrics().elidedText(action, Qt::ElideRight, 108));
            repeat->setAccessibleName(action);
            repeat->setToolTip(stop ? tr("%1，等待该流程在途运行完成").arg(action)
                : !current->trigger && !repeat->isEnabled() ? tr("请在流程属性中配置触发源") : action);
            const auto trigger_state = run_controller_->trigger_status(id);
            route->setText(trigger_state);
            route->setVisible(trigger_state != tr("未启动"));
            const auto& report = run_controller_->solution_report();
            const bool skipped = report && std::ranges::find(report->skipped, id) != report->skipped.end();
            QString latest = skipped ? tr("方案第 %1 轮 · 已跳过").arg(report->sequence) : tr("未执行");
            if (const auto run = run_controller_->displayed_workflow(id)) {
                auto progress = run->inspect();
                const auto* state = std::get_if<RunProgress>(&progress);
                latest = tr("流程第 %1 轮 · %2").arg(run->identity().run.value())
                    .arg(state ? workflow_status_text(*state) : tr("不可用"));
                if (state && state->elapsed) {
                    latest += tr("\n%1 ms").arg(std::chrono::duration<double,std::milli>(*state->elapsed).count(), 0, 'f', 2);
                }
            }
            stats->setText(latest);
            stats->setToolTip(latest);
        };
        connect(run_controller_, &RunController::changed, card, update);
        update();
        bind_workflow_menu(card, id);
        place(card);
    }
    const auto resource = [&](const QString& name, WorkspaceResults::ResourceSubject id) {
        auto* button = new QPushButton(name, flow_cards_);
        connect(button, &QPushButton::clicked, this, [this,id] { results_->set_resource(run_controller_, id); refresh_workspace_statistics(); });
        place(button);
    };
    if (std::ranges::any_of(draft().resources, [](const auto& item) { return is_camera_resource(item); })) {
        section(tr("全局相机"));
    }
    for (const auto& camera : draft().resources) {
        if (!is_camera_resource(camera)) { continue; }
        const auto id = camera.id;
        const auto name = QString::fromStdString(camera_display_name(draft(), camera));
        auto* button = new CameraCard(QString(name).replace("&", "&&"), flow_cards_);
        button->setObjectName("globalCameraCard");
        button->setProperty("resourceId", QString::fromStdString(id.to_string()));
        button->setAccessibleName(name);
        button->setCheckable(true);
        const auto select = [this, button, id] {
            button->setChecked(results_->resource_subject() == WorkspaceResults::ResourceSubject{id});
        };
        connect(results_, &WorkspaceResults::view_changed, button, select);
        select();
        connect(button, &QPushButton::clicked, this, [this, id] { results_->set_resource(run_controller_, id); });
        button->open = [this, id] { show_solution_resources(ResourceView::Cameras, id); };
        place(button);
    }
    if (!draft().queues.empty()) { section(tr("数据队列")); }
    for (const auto& queue : draft().queues) { resource(tr("数据队列 · ") + QString::fromStdString(queue.name), queue.id); }
}

void EditorWindow::refresh_overview()
{
    overview_->clear();
    const auto& solution = draft();
    const auto flow_name = [&](core::WorkflowId id) {
        const auto* flow = find_workflow(solution, id);
        return QString::fromStdString(flow ? flow->name : id.to_string());
    };
    auto* flows = new QTreeWidgetItem(overview_, {tr("流程")});
    for (const auto& flow : solution.workflows) {
        const bool entry = solution.graph && std::ranges::find(solution.graph->entries, flow.id) != solution.graph->entries.end();
        auto state = flow.enabled ? tr("已启用") : tr("已禁用");
        if (entry) { state += tr(" · 方案入口"); }
        auto* row = new QTreeWidgetItem(flows, {QString::fromStdString(flow.name), state});
        row->setData(0, Qt::UserRole, QString::fromStdString(flow.id.to_string()));
        row->setToolTip(0, tr("双击或按 Enter 打开流程"));
    }
    if (solution.workflows.empty()) { flows->setText(1, tr("可从流程栏的“+”添加流程")); }
    auto* control = new QTreeWidgetItem(overview_, {tr("执行顺序")});
    auto* bindings = new QTreeWidgetItem(overview_, {tr("数据来源（公开端口映射）")});
    if (solution.graph) {
        for (const auto& edge : solution.graph->links) {
            new QTreeWidgetItem(control, {flow_name(edge.source) + QStringLiteral(" → ") + flow_name(edge.target),
                edge.output ? QString::fromUtf8(edge.output->text()) : tr("成功后执行")});
        }
        for (const auto& binding : solution.graph->bindings) {
            new QTreeWidgetItem(bindings, {
                flow_name(binding.source) + QStringLiteral(" / ") + QString::fromUtf8(binding.output.text()),
                flow_name(binding.target) + QStringLiteral(" / ") + QString::fromUtf8(binding.input.text())});
        }
    }
    if (control->childCount() == 0) { control->setText(1, tr("未配置")); }
    if (bindings->childCount() == 0) { bindings->setText(1, tr("未配置")); }
    const auto& report = run_controller_->solution_report();
    auto* round = new QTreeWidgetItem(overview_, {tr("方案运行报告")});
    if (report) {
        round->setText(1, tr("方案第 %1 轮 · %2 · 快照 %3").arg(report->sequence)
            .arg(solution_status_text(*report)).arg(report->snapshot.snapshot.value()));
        for (std::size_t i = 0; i < report->runs.size(); ++i) {
            const auto& child = report->runs[i];
            const auto& id = child.identity();
            const auto* flow = find_workflow(child.request().snapshot().solution(), id.workflow);
            const auto progress = child.inspect();
            const auto* state = std::get_if<RunProgress>(&progress);
            auto* row = new QTreeWidgetItem(round, {QString::fromStdString(flow ? flow->name : id.workflow.to_string()),
                tr("流程第 %1 轮 · %2").arg(id.run.value()).arg(state ? workflow_status_text(*state) : tr("状态不可用"))});
            row->setData(0, Qt::UserRole, QString::fromStdString(id.workflow.to_string()));
            row->setData(1, Qt::UserRole, static_cast<qulonglong>(i));
        }
        for (auto id : report->skipped) {
            const auto* flow = report->runs.empty() ? nullptr
                : find_workflow(report->runs.front().request().snapshot().solution(), id);
            new QTreeWidgetItem(round, {QString::fromStdString(flow ? flow->name : id.to_string()), tr("跳过")});
        }
    } else {
        round->setText(1, run_controller_->solution_activity() == SolutionActivity::Idle ? tr("暂无方案报告") : tr("等待本次报告"));
    }
    overview_->expandAll();
    overview_->header()->setSectionResizeMode(0, QHeaderView::ResizeToContents);
}
} // namespace visionpro::ui
