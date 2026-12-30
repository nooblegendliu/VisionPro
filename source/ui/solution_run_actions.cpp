#include "solution_run_actions.hpp"

#include "run_controller.hpp"
#include "run_panel.hpp"
#include "runtime_layout.hpp"
#include "workspace_icons.hpp"

#include <QAction>
#include <QDialog>
#include <QDialogButtonBox>
#include <QMenu>
#include <QPlainTextEdit>
#include <QVBoxLayout>

#include <algorithm>
#include <set>

namespace visionpro::ui {
namespace {
using namespace workflow;

QString close_reason_label(ControlCloseReason reason)
{
    switch (reason) {
    case ControlCloseReason::NotSelected: return QObject::tr("未选中");
    case ControlCloseReason::Disabled: return QObject::tr("已禁用");
    case ControlCloseReason::Failed: return QObject::tr("上游失败");
    case ControlCloseReason::Cancelled: return QObject::tr("已取消");
    case ControlCloseReason::TimedOut: return QObject::tr("已超时");
    case ControlCloseReason::BusinessNG: return QObject::tr("因 NG 停止");
    }
    return {};
}

QString public_value(const OutputSlot& port)
{
    if (const auto* value = std::get_if<core::DataValue>(&port.content)) { return shared_value_text(*value); }
    if (const auto* invalid = std::get_if<InvalidOutput>(&port.content)) { return run_diagnostic_text(invalid->diagnostic); }
    switch (std::get<NotProduced>(port.content).reason) {
    case OutputAbsenceReason::NotSelected: return QObject::tr("未选中");
    case OutputAbsenceReason::Disabled: return QObject::tr("已禁用");
    case OutputAbsenceReason::ToolDidNotProduce: return QObject::tr("工具未产出");
    case OutputAbsenceReason::ConditionNotMet: return QObject::tr("条件未满足");
    case OutputAbsenceReason::Failed: return QObject::tr("失败");
    case OutputAbsenceReason::Cancelled: return QObject::tr("已取消");
    case OutputAbsenceReason::TimedOut: return QObject::tr("超时");
    }
    return {};
}

QStringList product_summary(const SolutionRunReport& report, const runtime::Layout* layout)
{
    if (report.policy_stop || report.status != ExecutionStatus::Succeeded || report.runs.empty()) {
        return {QObject::tr("整件判定 · 本轮无有效结果")};
    }
    if (!layout) { return {QObject::tr("整件判定 · 本机布局无法读取")}; }
    QStringList lines;
    std::set<std::pair<core::WorkflowId, core::OutputId>> seen;
    for (const auto& item : layout->items) {
        if (item.kind != runtime::Kind::Product) { continue; }
        if (!item.channel) {
            lines << (item.unresolved ? QObject::tr("整件判定 · 本机布局来源失效") : QObject::tr("整件判定 · 本机布局待绑定"));
            continue;
        }
        const auto& source = *item.channel;
        if (!seen.emplace(*source.flow, *source.port).second) { continue; }
        const auto run = std::ranges::find_if(report.runs, [&](const RunHandle& child) {
            return child.identity().snapshot == report.snapshot && child.identity().workflow == *source.flow;
        });
        const auto value = run == report.runs.end() ? QObject::tr("本轮未执行") : runtime::read_visual(source, *run).text;
        lines << QObject::tr("整件判定 · %1　来源（本机布局）%2").arg(value, source.label);
    }
    if (lines.isEmpty()) { lines << QObject::tr("整件判定 · 未配置（本机布局未指定判定来源）"); }
    return lines;
}
} // namespace

void show_solution_report(QWidget* owner, const SolutionRunReport& report, const runtime::Layout* captured)
{
    const auto name = [&](core::WorkflowId id) {
        if (!report.runs.empty()) {
            if (const auto* flow = find_workflow(report.runs.front().request().snapshot().solution(), id)) {
                return QString::fromStdString(flow->name);
            }
        }
        return QString::fromStdString(id.to_string());
    };
    QStringList lines{QObject::tr("方案第 %1 轮 · %2").arg(report.sequence).arg(solution_status_text(report))};
    if (report.policy_stop) { lines.last() += QStringLiteral(" · ") + name(report.policy_stop->workflow); }
    lines.append(product_summary(report, captured));
    for (const auto& child : report.runs) {
        auto state = child.inspect();
        const auto label = std::holds_alternative<RunProgress>(state) ? workflow_status_text(std::get<RunProgress>(state))
            : run_diagnostic_text(std::get<core::Diagnostic>(state));
        lines << QObject::tr("%1　第 %2 轮　%3").arg(name(child.identity().workflow)).arg(child.identity().run.value()).arg(label);
        if (const auto* progress = std::get_if<RunProgress>(&state)) {
            const auto* flow = find_workflow(child.request().snapshot().solution(), child.identity().workflow);
            for (const auto& call : progress->nodes) {
                if (!call.invocation || (call.status != ExecutionStatus::Succeeded && call.status != ExecutionStatus::TimedOut)) { continue; }
                const auto value = child.lookup(*call.invocation);
                const auto* record = std::get_if<std::optional<NodeResult>>(&value);
                if (!record || !*record || (*record)->data().judgement != Judgement::NG) { continue; }
                const auto* node = flow ? find_node(*flow, call.node) : nullptr;
                lines << QObject::tr("  模块判定 NG · %1 · 作用域 %2 · 调用 %3")
                    .arg(QString::fromStdString(node ? node->name : call.node.to_string()))
                    .arg(call.invocation->scope.value()).arg(call.invocation->invocation.value());
                if ((*record)->software_trigger_timed_out())
                    lines.last() += QStringLiteral(" · ") + run_diagnostic_hint((*record)->data().diagnostics.front());
            }
        }
        const auto result = child.public_result();
        if (const auto* public_result = std::get_if<WorkflowPublicResult>(&result)) {
            for (const auto& port : public_result->outputs) {
                auto line = QStringLiteral("  %1 = %2").arg(QString::fromUtf8(port.id.text()), public_value(port));
                const auto origin = std::ranges::find(public_result->exports, port.id, &RunExportTrace::output);
                if (origin != public_result->exports.end()) {
                    const auto& call = origin->producer.invocation;
                    const auto* flow = find_workflow(child.request().snapshot().solution(), child.identity().workflow);
                    const auto* node = flow ? find_node(*flow, call.node) : nullptr;
                    line += QObject::tr("　%1 · 作用域 %2 · 调用 %3 · 尝试 %4")
                        .arg(QString::fromStdString(node ? node->name : call.node.to_string())).arg(call.scope.value())
                        .arg(call.invocation.value()).arg(origin->producer.attempt.value());
                }
                lines << line;
            }
        } else { lines << run_diagnostic_text(std::get<core::Diagnostic>(result)); }
    }
    for (auto id : report.skipped) { lines << QObject::tr("%1　跳过").arg(name(id)); }
    for (const auto& edge : report.links) {
        const auto outlet = edge.link.output ? QStringLiteral(" · ") + QString::fromUtf8(edge.link.output->text()) : QString{};
        auto state = edge.status == ControlLinkStatus::Arrived ? QObject::tr("已到达")
            : edge.status == ControlLinkStatus::Closed ? QObject::tr("已关闭") : QObject::tr("等待");
        if (edge.close_reason) { state += QStringLiteral(" · ") + close_reason_label(*edge.close_reason); }
        lines << QObject::tr("%1%2 → %3　%4").arg(name(edge.link.source), outlet, name(edge.link.target), state);
    }
    for (const auto& item : report.deliveries) {
        lines << QObject::tr("%1 第 %2 轮 · %3 → %4 第 %5 轮 · %6").arg(name(item.source.workflow)).arg(item.source.run.value())
            .arg(QString::fromUtf8(item.output.text())).arg(name(item.target.workflow)).arg(item.target.run.value())
            .arg(QString::fromUtf8(item.input.text()));
    }
    for (const auto& issue : report.diagnostics) {
        const auto hint = run_diagnostic_hint(issue, report.runs.empty() ? nullptr : &report.runs.front().request().snapshot().solution());
        if (!hint.isEmpty()) { lines << hint; }
        lines << run_diagnostic_text(issue);
    }
    auto* dialog = new QDialog(owner);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->setObjectName(QStringLiteral("solutionRunReportDialog"));
    dialog->setWindowTitle(QObject::tr("整方案运行结果"));
    auto* layout = new QVBoxLayout(dialog);
    auto* text = new QPlainTextEdit(lines.join(u'\n'), dialog);
    text->setReadOnly(true);
    layout->addWidget(text);
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Close, dialog);
    QObject::connect(buttons, &QDialogButtonBox::rejected, dialog, &QDialog::close);
    layout->addWidget(buttons);
    dialog->resize(640, 380);
    dialog->show();
}

SolutionRunActions add_solution_run_actions(QMenu& menu, RunController& controller,
    std::function<const Solution*()> current_draft, std::function<RunDocument()> current_document)
{
    auto* start = menu.addAction(QObject::tr("运行整方案…"));
    auto* continuous = menu.addAction(QObject::tr("连续运行方案"));
    auto* stop = menu.addAction(QObject::tr("取消整方案运行"));
    auto* result = menu.addAction(QObject::tr("查看整方案运行结果…"));
    start->setObjectName(QStringLiteral("runSolution"));
    continuous->setObjectName(QStringLiteral("runSolutionContinuous"));
    stop->setObjectName(QStringLiteral("cancelSolutionRun"));
    result->setObjectName(QStringLiteral("viewSolutionRunReport"));
    auto* owner = qobject_cast<QWidget*>(controller.parent());
    QObject::connect(stop, &QAction::triggered, &controller, &RunController::cancel_solution);
    controller.set_current_solution([current_draft, current_document](std::uint64_t generation)
        -> std::optional<std::pair<Solution, RunDocument>> {
        const auto* draft = current_draft();
        if (!draft) { return {}; }
        auto document = current_document();
        if (document.edit_generation == generation) { return {}; }
        return std::pair{*draft, std::move(document)};
    });
    const auto run = [=, &controller](bool repeat) {
        if (repeat && controller.solution_continuous()) {
            controller.stop_continuous_solution();
            return;
        }
        const auto* active = current_draft();
        if (!active || !active->graph || !controller.can_start()) { return; }
        const auto draft = *active;
        const auto source = current_document();
        std::vector<SolutionEntryInputs> inputs;
        for (auto entry : draft.graph->entries) {
            const auto* flow = find_workflow(draft, entry);
            if (!flow || !flow->enabled) { continue; }
            auto ports = flow->interface.inputs;
            for (auto& input : ports) { input.display_name = flow->name + " / " + input.display_name; }
            auto entered = choose_run_inputs(owner, draft, ports, false);
            if (!entered) { return; }
            inputs.push_back({entry, std::move(*entered)});
        }
        const auto* latest = current_draft();
        if (!latest || latest->id != draft.id || source.edit_generation != current_document().edit_generation) { return; }
        controller.start_solution(draft, source, std::move(inputs), repeat);
    };
    QObject::connect(start, &QAction::triggered, &menu, [run] { run(false); });
    QObject::connect(continuous, &QAction::triggered, &menu, [run] { run(true); });
    QObject::connect(&controller, &RunController::changed, continuous, [continuous, &controller] {
        const bool running = controller.solution_continuous();
        const auto label = running ? QObject::tr("本轮后停止") : QObject::tr("连续运行方案");
        if (continuous->iconText() != label) {
            continuous->setText(label);
            continuous->setIconText(label);
            continuous->setIcon(workspace_icon(running ? WorkspaceIcon::Stop : WorkspaceIcon::Repeat));
        }
        continuous->setToolTip(running ? QObject::tr("停止发起新轮，等待当前轮完成")
                                       : QObject::tr("按方案入口连续执行，上一轮清理完成后再开始下一轮"));
    });
    return {start, stop, result, continuous};
}
} // namespace visionpro::ui
