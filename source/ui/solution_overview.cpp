#include "editor_window.hpp"

#include "control_graph_model.hpp"
#include "run_controller.hpp"
#include "run_panel.hpp"
#include "workspace_toolbox.hpp"
#include "workspace_icons.hpp"
#include "workspace_results.hpp"
#include <visionpro/workflow/model.hpp>
#include "control_scene.hpp"
#include "run_image.hpp"

#include <QAction>
#include <QCheckBox>
#include <QGridLayout>
#include <QGroupBox>
#include <QLabel>
#include <QMouseEvent>
#include <QPushButton>
#include <QToolButton>
#include <QHeaderView>
#include <QStackedWidget>
#include <QToolBar>
#include <QTreeWidget>
#include <algorithm>

namespace visionpro::ui {
using namespace workflow;

namespace {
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
} // namespace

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
                    .arg(state ? execution_status_text(state->status) : tr("不可用"));
                if (state && state->elapsed) {
                    latest += tr("\n%1 ms").arg(std::chrono::duration<double,std::milli>(*state->elapsed).count(), 0, 'f', 2);
                }
            }
            stats->setText(latest);
        };
        connect(run_controller_, &RunController::changed, card, update);
        update();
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
        round->setText(1, tr("方案第 %1 轮 · 执行%2 · 快照 %3").arg(report->sequence)
            .arg(execution_status_text(report->status)).arg(report->snapshot.snapshot.value()));
        for (std::size_t i = 0; i < report->runs.size(); ++i) {
            const auto& child = report->runs[i];
            const auto& id = child.identity();
            const auto* flow = find_workflow(child.request().snapshot().solution(), id.workflow);
            const auto progress = child.inspect();
            const auto* state = std::get_if<RunProgress>(&progress);
            auto* row = new QTreeWidgetItem(round, {QString::fromStdString(flow ? flow->name : id.workflow.to_string()),
                tr("流程第 %1 轮 · %2").arg(id.run.value()).arg(state ? execution_status_text(state->status) : tr("状态不可用"))});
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
