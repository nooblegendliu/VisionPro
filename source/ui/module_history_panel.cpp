#include "module_history_panel.hpp"
#include "background_result.hpp"
#include "blob_result_model.hpp"
#include "condition_result_model.hpp"
#include "coordinate_text.hpp"
#include "image_source_fields.hpp"
#include "formatting_text.hpp"
#include "send_data_editor.hpp"
#include <QDateTime>

#include "run_controller.hpp"
#include "run_panel.hpp"
#include "workspace_appearance.hpp"
#include "workspace_style.hpp"

#include <QCheckBox>
#include <QHeaderView>
#include <QHBoxLayout>
#include <QLabel>
#include <QMessageBox>
#include <QPainter>
#include <QSaveFile>
#include <QSignalBlocker>
#include <QKeyEvent>
#include <QStyle>
#include <QStyleOptionViewItem>
#include <QStyledItemDelegate>
#include <QTreeWidget>
#include <QVBoxLayout>

#include <algorithm>

namespace visionpro::ui {
namespace {
using namespace core;
using namespace workflow;

enum HistoryColumn { Round, Time, Summary, Execution, Verdict, Elapsed };
enum ConditionRole { ConditionId = Qt::UserRole, ConditionCells };

QString recorded_time(const NodeResultData& result)
{
    if (result.recorded_at == std::chrono::system_clock::time_point{}) { return {}; }
    const auto millis = std::chrono::duration_cast<std::chrono::milliseconds>(result.recorded_at.time_since_epoch()).count();
    return QDateTime::fromMSecsSinceEpoch(millis).toString(QStringLiteral("yyyy-MM-dd HH:mm:ss.zzz"));
}

bool matches_module(const RunHandle& run, const std::optional<WorkflowId>& workflow, const std::optional<NodeId>& node)
{
    if (run.identity().workflow != workflow) { return false; }
    const auto* target = std::get_if<NodeTarget>(&run.request().target());
    return !target || target->node == node;
}

void set_verdict_ink(QTreeWidgetItem& item, const QString& verdict)
{
    if (verdict == QStringLiteral("OK")) { item.setForeground(Verdict, workspace_colors().positive); }
    else if (verdict == QStringLiteral("NG")) { item.setForeground(Verdict, workspace_colors().negative); }
    else { item.setData(Verdict, Qt::ForegroundRole, QVariant{}); }
}

class HistoryRowDelegate final : public QStyledItemDelegate {
public:
    using QStyledItemDelegate::QStyledItemDelegate;

    QSize sizeHint(const QStyleOptionViewItem& option, const QModelIndex& index) const override
    {
        auto size = QStyledItemDelegate::sizeHint(option, index);
        size.setHeight(std::max({size.height(), workspace_size::row_height, option.fontMetrics.height() + workspace_size::gap}));
        return size;
    }

    void paint(QPainter* painter, const QStyleOptionViewItem& option, const QModelIndex& index) const override
    {
        if (index.column() == Summary && index.data(Qt::ForegroundRole).isValid() && option.widget) {
            QStyleOptionViewItem cell(option);
            initStyleOption(&cell, index);
            const auto text = cell.text;
            cell.text.clear();
            cell.widget->style()->drawControl(QStyle::CE_ItemViewItem, &cell, painter, cell.widget);
            const auto verdict = text.section(u'　', 0, 0);
            auto rect = cell.rect.adjusted(6, 0, -6, 0);
            painter->save();
            painter->setPen(index.data(Qt::ForegroundRole).value<QBrush>().color());
            painter->drawText(rect, Qt::AlignLeft | Qt::AlignVCenter, verdict);
            rect.setLeft(rect.left() + cell.fontMetrics.horizontalAdvance(verdict));
            painter->setPen(workspace_colors().text);
            painter->drawText(rect, Qt::AlignLeft | Qt::AlignVCenter,
                cell.fontMetrics.elidedText(text.mid(verdict.size()), Qt::ElideRight, rect.width()));
            painter->restore();
            return;
        }
        QStyledItemDelegate::paint(painter, option, index);
        if (!index.parent().isValid()) { return; }
        const auto cells = index.data(ConditionCells).toStringList();
        if (cells.size() != 4) { return; }
        const auto rect = option.rect.adjusted(5, 0, -8, 0);
        const int x[] = {0, rect.width() * 4 / 10, rect.width() * 6 / 10, rect.width() * 8 / 10, rect.width()};
        painter->save();
        painter->setPen(index.data(ConditionId).toString().isEmpty() ? workspace_colors().secondary : workspace_colors().text);
        for (int col = 0; col < 4; ++col) {
            if (col == 3 && cells[col].startsWith("OK")) { painter->setPen(workspace_colors().positive); }
            if (col == 3 && cells[col].startsWith("NG")) { painter->setPen(workspace_colors().negative); }
            const auto cell = QRect(rect.x() + x[col], rect.top(), x[col + 1] - x[col] - 4, rect.height());
            painter->drawText(cell, Qt::AlignVCenter | (col == 3 ? Qt::AlignRight : Qt::AlignLeft),
                option.fontMetrics.elidedText(cells[col], Qt::ElideRight, cell.width()));
        }
        painter->restore();
    }

protected:
    void initStyleOption(QStyleOptionViewItem* option, const QModelIndex& index) const override
    {
        QStyledItemDelegate::initStyleOption(option, index);
        if (index.column() == Verdict && option->state.testFlag(QStyle::State_Selected)) {
            const auto ink = index.data(Qt::ForegroundRole);
            if (ink.isValid()) { option->palette.setBrush(QPalette::HighlightedText, ink.value<QBrush>()); }
        }
    }
};

QString dash() { return QStringLiteral("—"); }

QString elapsed_text(const std::optional<std::chrono::nanoseconds>& elapsed)
{
    if (!elapsed) { return dash(); }
    const auto ms = std::chrono::duration<double, std::milli>(*elapsed).count();
    return QStringLiteral("%1 ms").arg(ms, 0, 'g', 5);
}

QString algorithm_time(const NodeResultData& result)
{
    QStringList times;
    for (const auto& measurement : result.timings) {
        if (measurement.scope != TimingScope::ToolAlgorithm || !measurement.value) { continue; }
        double ms = *measurement.value;
        switch (measurement.unit) {
        case TimingUnit::Unknown: continue;
        case TimingUnit::Nanoseconds: ms /= 1'000'000.; break;
        case TimingUnit::Microseconds: ms /= 1'000.; break;
        case TimingUnit::Milliseconds: break;
        case TimingUnit::Seconds: ms *= 1'000.; break;
        }
        times.append(QStringLiteral("%1 ms").arg(ms, 0, 'g', 5));
    }
    return times.isEmpty() ? dash() : times.join(QStringLiteral(" / "));
}

bool geometry_output(const OutputSlot& output)
{
    const auto* type = &output.type;
    while (type->element_type()) { type = type->element_type(); }
    switch (type->kind()) {
    case TypeKind::Point2D:
    case TypeKind::Line2D:
    case TypeKind::Circle2D:
    case TypeKind::Pose2D:
    case TypeKind::Region2D:
    case TypeKind::RasterMask: return true;
    default: return false;
    }
}

QString result_summary(const NodeResultData& result, QString& tooltip)
{
    constexpr qsizetype field_limit = 8;
    constexpr qsizetype text_limit = 240;
    QStringList fields;
    qsizetype omitted = 0;
    // Measurements can follow several image ports. Keep declaration order within each group.
    for (const bool geometry : {true, false}) {
        for (const auto& output : result.outputs) {
            if (std::holds_alternative<NotProduced>(output.content) || geometry_output(output) != geometry) { continue; }
            if (fields.size() == field_limit) { ++omitted; continue; }
            const auto id = QString::fromUtf8(output.id.text());
            QString field;
            if (const auto* value = std::get_if<DataValue>(&output.content)) {
                const auto* bytes = value->as_binary();
                const auto text = bytes ? QStringLiteral("Binary (%1 bytes)").arg(bytes->size()) : shared_value_text(*value);
                field = QStringLiteral("%1 = %2").arg(id, text);
            } else if (const auto* invalid = std::get_if<InvalidOutput>(&output.content)) {
                field = QStringLiteral("%1 · %2").arg(id, run_diagnostic_text(invalid->diagnostic));
            }
            if (field.size() > text_limit) { field = field.left(text_limit) + QStringLiteral("…"); }
            fields.append(field);
        }
    }
    if (omitted) { fields.append(QStringLiteral("另有 %1 项").arg(omitted)); }
    tooltip = fields.join(u'\n');
    return fields.isEmpty() ? dash() : fields.join(QStringLiteral(" · "));
}

std::optional<RunIdentity> identity(const std::optional<RunHandle>& run)
{
    return run ? std::optional{run->identity()} : std::nullopt;
}
} // namespace

ModuleHistoryPanel::ModuleHistoryPanel(QWidget* parent) : QWidget(parent)
{
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(10, 10, 10, 8);
    layout->setSpacing(3);
    heading_ = new QWidget(this);
    heading_->setObjectName("historyHeading");
    auto* heading = new QHBoxLayout(heading_);
    heading->setContentsMargins(0, 0, 0, 0);
    module_ = new QLabel(this);
    module_->setTextFormat(Qt::PlainText);
    module_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    round_ = new QLabel(this);
    round_->setObjectName(QStringLiteral("historyRound"));
    round_->setFont(workspace_font(WorkspaceText::Secondary));
    follow_ = new QCheckBox(QStringLiteral("跟随最新"), this);
    follow_->setObjectName(QStringLiteral("followLatest"));
    follow_->setChecked(true);
    heading->addWidget(module_, 1);
    heading->addWidget(round_);
    heading->addWidget(follow_);
    layout->addWidget(heading_);

    table_ = new QTreeWidget(this);
    table_->setObjectName(QStringLiteral("moduleHistoryTable"));
    table_->setRootIsDecorated(false);
    table_->setAlternatingRowColors(true);
    table_->setHorizontalScrollMode(QAbstractItemView::ScrollPerPixel);
    table_->setAccessibleName(tr("历史结果"));
    table_->setAccessibleDescription(tr("选择一条记录锁定历史，按 Esc 恢复跟随最新。右键可导出记录或显示详情。"));
    table_->installEventFilter(this);
    table_->setItemDelegate(new HistoryRowDelegate(table_));
    table_->setUniformRowHeights(true);
    table_->setWordWrap(false);
    table_->setSelectionMode(QAbstractItemView::SingleSelection);
    table_->setHeaderLabels({tr("执行序号"), tr("时间"), tr("模块数据"), tr("执行"), tr("判定"), tr("耗时")});
    set_details_visible(false);
    table_->header()->setFont(workspace_font(WorkspaceText::Secondary));
    table_->headerItem()->setTextAlignment(Elapsed, Qt::AlignRight | Qt::AlignVCenter);
    table_->header()->setStretchLastSection(false);
    table_->header()->moveSection(Verdict, 1);
    table_->header()->setSectionResizeMode(QHeaderView::ResizeToContents);
    table_->header()->setSectionResizeMode(Round, QHeaderView::Interactive);
    table_->header()->resizeSection(Round, 82);
    layout->addWidget(table_, 1);

    connect(table_, &QTreeWidget::currentItemChanged, this, [this](QTreeWidgetItem* item) {
        if (!item) { return; }
        pin_item(item);
        emit browse_requested();
    });
    connect(table_, &QTreeWidget::itemClicked, this, [this](QTreeWidgetItem* item) {
        pin_item(item);
        emit browse_requested();
    });
    connect(table_, &QTreeWidget::itemExpanded, this, [this](QTreeWidgetItem* item) {
        if (!condition_ || item->parent()) { return; }
        pin_item(item);
        populate_conditions(item);
        emit browse_requested();
    });
    connect(table_, &QTreeWidget::itemActivated, this, [this](QTreeWidgetItem* item) {
        const auto id = item->data(Round, ConditionId).toString();
        if (!item->parent() || id.isEmpty()) { return; }
        pin_item(item);
        if (selected_run_ && selected_call_) {
            emit condition_requested(selected_run_->identity().workflow, selected_call_->node, id);
        }
    });
    connect(follow_, &QCheckBox::toggled, this, [this](bool follow) {
        if (follow) {
            retired_.reset();
            pinned_run_.reset();
            pinned_row_.reset();
        } else {
            pinned_run_ = selected_run_;
            const auto row = table_->indexOfTopLevelItem(table_->currentItem());
            if (row >= 0) { pinned_row_ = addresses_.at(static_cast<std::size_t>(row)); }
        }
        refresh();
        emit browse_requested();
    });
    refresh();
}

bool ModuleHistoryPanel::eventFilter(QObject* watched, QEvent* event)
{
    if (watched == table_ && (event->type() == QEvent::ShortcutOverride || event->type() == QEvent::KeyPress)) {
        const auto* key = static_cast<QKeyEvent*>(event);
        if (key->key() == Qt::Key_Escape && key->modifiers() == Qt::NoModifier && !following_latest()) {
            // While reviewing a record, Escape belongs to this table before the canvas clears its selection.
            event->accept();
            if (event->type() == QEvent::KeyPress) { set_following(true); }
            return true;
        }
    }
    return QWidget::eventFilter(watched, event);
}

void ModuleHistoryPanel::set_following(bool follow)
{
    if (follow_->isEnabled()) { follow_->setChecked(follow); }
}

void ModuleHistoryPanel::set_details_visible(bool visible)
{
    heading_->setVisible(visible);
    for (const int column : {Execution, Elapsed}) { table_->setColumnHidden(column, !visible); }
    table_->setColumnHidden(Time, blob_ && !visible);
}

void ModuleHistoryPanel::set_run_controller(RunController* controller)
{
    controller_ = controller;
}

void ModuleHistoryPanel::clear()
{
    cleared_.clear();
    cleared_calls_.clear();
    retired_.reset();
    retained_.clear();
    pinned_run_.reset();
    pinned_row_.reset();
    workflow_.reset();
    node_.reset();
    node_name_.clear();
    image_source_ = false;
    blob_ = false;
    condition_ = false;
    summaries_.clear();
    refresh();
}

void ModuleHistoryPanel::clear_records()
{
    // A running workflow may publish further calls after the user clears the table.
    const auto clear_run = [this](const RunHandle& run) {
        const auto state = run.inspect();
        const auto* progress = std::get_if<RunProgress>(&state);
        if (!progress || progress->quiescent) {
            cleared_.insert(run.identity());
            cleared_calls_.erase(run.identity());
            return;
        }
        auto& calls = cleared_calls_[run.identity()];
        for (const auto& call : progress->nodes) {
            if (call.status != ExecutionStatus::Pending && call.status != ExecutionStatus::Running) {
                calls.emplace(call.node, call.scope, call.invocation);
            }
        }
    };
    for (const auto& run : retained_) { clear_run(run); }
    if (controller_) {
        for (const auto& run : controller_->displayed_runs()) {
            if (std::ranges::find(retained_, run.identity(), &RunHandle::identity) == retained_.end()) { clear_run(run); }
        }
    }
    retained_.clear();
    summaries_.clear();
    retired_.reset();
    pinned_run_.reset();
    pinned_row_.reset();
    refresh();
}

bool ModuleHistoryPanel::record_visible(const RunIdentity& id, const RunNodeProgress& call) const
{
    const auto cutoff = cleared_calls_.find(id);
    if (cutoff == cleared_calls_.end()) { return !cleared_.contains(id); }
    return call.status != ExecutionStatus::Pending && call.status != ExecutionStatus::Running
        && !cutoff->second.contains({call.node, call.scope, call.invocation});
}

void ModuleHistoryPanel::save_records(const QString& path, QueueHistory queues)
{
    if (path.isEmpty()) { return; }
    // Capture the available calls before the worker starts. A call finishing
    // while the file is written belongs to the next export.
    struct ExportRun {
        RunHandle run;
        RunProgress progress;
    };
    std::vector<ExportRun> captured;
    for (const auto& run : retained_) {
        auto state = run.inspect();
        if (const auto* error = std::get_if<Diagnostic>(&state)) {
            QMessageBox::warning(this, tr("无法读取结果"), run_diagnostic_text(*error));
            return;
        }
        auto& progress = std::get<RunProgress>(state);
        std::erase_if(progress.nodes, [&](const auto& call) { return !record_visible(run.identity(), call); });
        captured.push_back({run, std::move(progress)});
    }
    on_worker(this, [path, captured = std::move(captured), queues = std::move(queues)]() -> Result<qsizetype> {
        QSaveFile file(path);
        const auto failure = [&] {
            return Diagnostic{ErrorCode::ExecutionBoundaryFailure, Severity::Error, {}, file.errorString().toStdString()};
        };
        if (!file.open(QIODevice::WriteOnly)) { return failure(); }
        const auto write = [&](QStringList fields) {
            for (auto& field : fields) {
                field.replace('"', QStringLiteral("\"\""));
                field = u'"' + field + u'"';
            }
            const auto bytes = (fields.join(u',') + QStringLiteral("\r\n")).toUtf8();
            return file.write(bytes) == bytes.size();
        };
        if (file.write("\xEF\xBB\xBF", 3) != 3 || !write({tr("方案"), tr("会话"), tr("流程"), tr("模块"), tr("名称"),
            tr("快照"), tr("轮次"), tr("作用域"), tr("调用"), tr("尝试"), tr("时间"), tr("执行"), tr("判定"),
            tr("耗时"), tr("输出"), tr("值或缺失原因"), tr("单位"), tr("图像引用")})) { return failure(); }
        qsizetype count = 0;
        for (const auto& [run, progress] : captured) {
            const auto& id = run.identity();
            const auto& snapshot = run.request().snapshot();
            const auto* flow = find_workflow(snapshot.solution(), id.workflow);
            if (!flow) { continue; }
            for (const auto& call : progress.nodes) {
                if (call.status == ExecutionStatus::Pending || call.status == ExecutionStatus::Running) { continue; }
                const auto* node = find_node(*flow, call.node);
                if (!node) { continue; }
                std::optional<NodeResult> result;
                if (call.invocation) {
                    auto entry = run.lookup(*call.invocation);
                    if (auto* error = std::get_if<Diagnostic>(&entry)) { return *error; }
                    result = std::get<std::optional<NodeResult>>(entry);
                }
                const auto* data = result ? &result->data() : nullptr;
                const auto verdict = data ? data->judgement : Judgement::NotEvaluated;
                const QStringList common{QString::fromStdString(snapshot.solution().id.to_string()), QString::fromStdString(id.snapshot.session.to_string()),
                    QString::fromStdString(id.workflow.to_string()), QString::fromStdString(call.node.to_string()), QString::fromStdString(node->name),
                    QString::number(id.snapshot.snapshot.value()), QString::number(id.run.value()), call.scope ? QString::number(call.scope->value()) : QString{},
                    call.invocation ? QString::number(call.invocation->invocation.value()) : QString{},
                    data ? QString::number(data->identity.attempt.value()) : QString{}, data ? recorded_time(*data) : QString{},
                    node_execution_text(call), verdict == Judgement::OK ? "OK" : verdict == Judgement::NG ? "NG" : tr("未评价"),
                    data ? elapsed_text(data->elapsed) : QString{}};
                if (!data || data->outputs.empty()) {
                    if (!write(common + QStringList{{}, node_execution_text(call), {}, {}})) { return failure(); }
                    ++count;
                    continue;
                }
                const auto* group = std::get_if<GroupConfiguration>(&node->configuration);
                const auto* tool = snapshot.find_tool(*node);
                for (const auto& output : data->outputs) {
                    QString text, unit, image;
                    if (const auto* value = std::get_if<DataValue>(&output.content)) {
                        text = shared_value_text(*value);
                        if (const auto* frame = value->as_image()) {
                            if (frame->frame) {
                                image = QStringLiteral("%1/%2").arg(QString::fromStdString(frame->frame->source.to_string())).arg(frame->frame->sequence);
                            } else { image = tr("按本行调用和端口定位"); }
                        }
                    } else if (const auto* invalid = std::get_if<InvalidOutput>(&output.content)) {
                        text = run_diagnostic_text(invalid->diagnostic);
                    } else {
                        switch (std::get<NotProduced>(output.content).reason) {
                        case OutputAbsenceReason::NotSelected: text = tr("未选中"); break;
                        case OutputAbsenceReason::Disabled: text = tr("已禁用"); break;
                        case OutputAbsenceReason::ToolDidNotProduce: text = tr("工具未产出"); break;
                        case OutputAbsenceReason::Failed: text = tr("失败"); break;
                        case OutputAbsenceReason::Cancelled: text = tr("取消"); break;
                        case OutputAbsenceReason::TimedOut: text = tr("超时"); break;
                        case OutputAbsenceReason::ConditionNotMet: text = tr("条件未满足"); break;
                        }
                    }
                    if (group || tool) {
                        const auto& ports = group ? group->interface.outputs : tool->outputs;
                        const auto port = std::ranges::find(ports, output.id, &OutputDescriptor::id);
                        if (port != ports.end() && port->semantics.unit != MeasurementUnit::Unspecified) { unit = unit_symbol(port->semantics.unit); }
                    }
                    if (!write(common + QStringList{QString::fromUtf8(output.id.text()), text, unit, image})) { return failure(); }
                    ++count;
                }
            }
        }
        for (const auto& [queue, messages] : queues) {
            for (const auto& message : messages) {
                const auto* producer = std::get_if<SessionInvocationKey>(&message.producer);
                if (!write({QString::fromStdString(message.solution.to_string()), QString::fromStdString(message.observed.session.to_string()),
                    {}, QString::fromStdString(queue.to_string()), tr("队列观察记录"), QString::number(message.observed.snapshot.value()),
                    producer ? QString::number(producer->key.workflow_run.value()) : QString{},
                    producer ? QString::number(producer->key.scope.value()) : QString{},
                    producer ? QString::number(producer->key.invocation.value()) : QString{},
                    {}, message.timestamp, tr("已入队"), {}, {},
                    tr("序号 %1 · %2").arg(message.sequence).arg(message.correlation), message.payload, {}, {}})) { return failure(); }
                ++count;
            }
        }
        if (!file.commit()) { return failure(); }
        return count;
    }, [this, path](Result<qsizetype> outcome) {
        if (auto* issue = std::get_if<Diagnostic>(&outcome)) { QMessageBox::warning(this, tr("保存失败"), run_diagnostic_text(*issue)); }
        else { emit records_saved(path, std::get<qsizetype>(outcome)); }
    });
}

void ModuleHistoryPanel::set_selection(const Workflow* workflow, const Node* node)
{
    const auto flow_id = workflow ? std::optional{workflow->id} : std::nullopt;
    const auto node_id = node ? std::optional{node->id} : std::nullopt;
    const auto node_name = node ? QString::fromStdString(node->name) : QString{};
    const bool source = is_image_source(node);
    if (workflow_ == flow_id && node_ == node_id && node_name_ == node_name
        && image_source_ == source) { return; }
    if (workflow_ != flow_id) {
        retired_.reset();
        pinned_run_.reset();
        pinned_row_.reset();
    } else if (node_ != node_id && pinned_row_) {
        pinned_row_->invocation.reset(); // Keep the iteration while resolving the new module's call.
    }
    if (workflow_ != flow_id || node_ != node_id) {
        summaries_.clear();
    }
    workflow_ = flow_id;
    node_ = node_id;
    node_name_ = node_name;
    image_source_ = source;
    blob_ = is_blob_analysis(node);
    condition_ = is_condition_detection(node);
    table_->setColumnHidden(Verdict, condition_);
    table_->setRootIsDecorated(condition_);
    table_->setColumnHidden(Time, blob_ && !details_visible());
    table_->header()->setSectionResizeMode(Summary, QHeaderView::Stretch);
    refresh();
}

void ModuleHistoryPanel::update_runs(std::span<const RunHandle> runs)
{
    if (!cleared_.empty() || !cleared_calls_.empty()) {
        const auto current = controller_ ? controller_->displayed_runs() : std::vector<RunHandle>{};
        const auto expired = [&](const RunIdentity& id) {
            return std::ranges::find(runs, id, &RunHandle::identity) == runs.end()
                && std::ranges::find(current, id, &RunHandle::identity) == current.end();
        };
        std::erase_if(cleared_, expired);
        std::erase_if(cleared_calls_, [&](const auto& entry) { return expired(entry.first); });
    }
    retained_.clear();
    for (const auto& run : runs) {
        if (cleared_.contains(run.identity())) { continue; }
        if (cleared_calls_.contains(run.identity())) {
            const auto state = run.inspect();
            const auto* progress = std::get_if<RunProgress>(&state);
            if (!progress || std::ranges::none_of(progress->nodes,
                [&](const auto& call) { return record_visible(run.identity(), call); })) { continue; }
        }
        retained_.push_back(run);
    }
    if (pinned_run_ && std::ranges::find(retained_, pinned_run_->identity(), &RunHandle::identity) == retained_.end()) {
        retired_ = pinned_run_->identity();
        pinned_run_.reset();
        pinned_row_.reset();
    }
    refresh();
}

void ModuleHistoryPanel::browse_run(const RunHandle& run)
{
    if (workflow_ != run.identity().workflow ||
        std::ranges::find(retained_, run.identity(), &RunHandle::identity) == retained_.end()) { return; }
    retired_.reset();
    pinned_run_ = run;
    pinned_row_.reset();
    refresh();
    emit browse_requested();
}

bool ModuleHistoryPanel::browse_invocation(const RunIdentity& run, const InvocationKey& invocation)
{
    const auto found = std::ranges::find_if(addresses_, [&](const RowAddress& item) {
        return item.run == run && item.invocation == invocation;
    });
    if (found == addresses_.end()) { return false; }
    pin_item(table_->topLevelItem(static_cast<int>(found - addresses_.begin())));
    emit browse_requested();
    return selected_run_ && selected_run_->identity() == run && selected_call_ == invocation;
}

std::optional<RunHandle> ModuleHistoryPanel::run_for(const NodeTarget& target) const
{
    // A modeless properties window can stay on a different node from the canvas.
    if (!following_latest() || (workflow_ == target.workflow && node_ == target.node)) {
        return workflow_ == target.workflow ? selected_run_ : std::nullopt;
    }
    return latest_run(target.workflow, target.node);
}

std::optional<RunHandle> ModuleHistoryPanel::latest_run(WorkflowId workflow, std::optional<NodeId> node) const
{
    if (!controller_) {
        for (auto it = retained_.rbegin(); it != retained_.rend(); ++it) {
            if (matches_module(*it, workflow, node)) { return *it; }
        }
        return {};
    }
    auto run = controller_->displayed_module(workflow, node);
    if (!run || cleared_.contains(run->identity())) { return {}; }
    if (cleared_calls_.contains(run->identity())) {
        const auto state = run->inspect();
        const auto* progress = std::get_if<RunProgress>(&state);
        if (!progress || std::ranges::none_of(progress->nodes, [&](const auto& call) {
            return (!node || call.node == *node) && record_visible(run->identity(), call);
        })) { return {}; }
    }
    return run;
}

ModuleHistoryPanel::RunSummary ModuleHistoryPanel::summarize(const RunHandle& run) const
{
    RunSummary summary;
    const auto& solution = run.request().snapshot().solution();
    const auto* flow = find_workflow(solution, run.identity().workflow);
    const auto* definition = flow && node_ ? find_node(*flow, *node_) : nullptr;
    if (flow) { summary.flow_name = QString::fromStdString(flow->name); }
    if (definition) {
        summary.node_name = QString::fromStdString(definition->name);
        summary.branch = is_integer_branch(definition) || is_condition_branch(definition);
    }
    auto inspected = run.inspect();
    if (const auto* failure = std::get_if<Diagnostic>(&inspected)) {
        summary.diagnostic = run_diagnostic_text(*failure);
        return summary;
    }
    const auto& progress = std::get<RunProgress>(inspected);
    summary.complete = progress.quiescent;
    auto state = execution_status_text(progress.status);
    if (!progress.quiescent && progress.status != ExecutionStatus::Pending && progress.status != ExecutionStatus::Running) {
        state += QStringLiteral("（清理中）");
    }
    summary.run_statistics = QStringLiteral("执行%1").arg(state);
    summary.dispatch_count = QStringLiteral("已派发 %1 次").arg(progress.call_order.size());
    if (progress.elapsed) { summary.run_statistics += QStringLiteral(" · 流程 %1").arg(elapsed_text(progress.elapsed)); }
    if (!definition) {
        if (flow && !node_) {
            summary.node_name = summary.flow_name;
            QStringList values_text;
            auto values = run.public_result();
            if (const auto* result = std::get_if<WorkflowPublicResult>(&values)) {
                for (const auto& port : result->outputs) {
                    const auto* output = std::get_if<DataValue>(&port.content);
                    values_text << QString::fromUtf8(port.id.text()) + " = " + (output ? shared_value_text(*output) : tr("未产出"));
                }
            }
            summary.rows.push_back({{}, {}, true, {QString::number(run.identity().run.value()), {},
                values_text.isEmpty() ? summary.run_statistics : values_text.join(QStringLiteral(" · ")), state, dash(), elapsed_text(progress.elapsed)},
                tr("快照 %1").arg(run.identity().snapshot.snapshot.value()), dash()});
        }
        return summary;
    }
    // Body calls are appended as their scopes are created. Present the last iteration first.
    for (auto it = progress.nodes.rbegin(); it != progress.nodes.rend(); ++it) {
        const auto& call = *it;
        if (call.node != definition->id || !record_visible(run.identity(), call)) { continue; }
        auto label = QString::number(run.identity().run.value());
        if (std::holds_alternative<NodeTarget>(run.request().target())) {
            label += run.request().debug_state() == DebugStatePolicy::Active ? tr(" · 模块执行") : tr(" · 隔离调试");
        }
        auto tooltip = QStringLiteral("快照 %1").arg(run.identity().snapshot.snapshot.value());
        if (call.scope) {
            tooltip += QStringLiteral(" · 作用域 %1").arg(call.scope->value());
            const auto iteration = std::ranges::find(progress.iterations, *call.scope, &RunLoopIteration::scope);
            if (iteration != progress.iterations.end()) { label += QStringLiteral(" · 迭代 %1").arg(iteration->index); }
            else if (call.scope->value() != 0) { label += QStringLiteral(" · 域 %1").arg(call.scope->value()); }
        }
        Row row{call.scope, call.invocation, false,
            {label, {}, dash(), node_execution_text(call), dash(), dash()}, tooltip, dash()};
        if ((summary.branch || is_formatting(definition) || is_send_data(definition)) && call.status == ExecutionStatus::Failed && !call.invocation) {
            // An unhandled preparation failure stops the run before the call receives an address.
            // Recovered failures for earlier calls are also retained, with their invocation attached.
            const auto failed = std::ranges::find_if(progress.diagnostics, [&](const Diagnostic& issue) {
                return issue.location.node == call.node && !issue.location.invocation && issue.severity == Severity::Error;
            });
            const auto status = summary.branch ? tr("分支执行失败") : is_send_data(definition) ? tr("发送失败") : tr("格式化失败");
            row.cells[Summary] = failed == progress.diagnostics.end() ? status : status + QStringLiteral(" · ") + run_diagnostic_text(*failed);
        }
        if (call.invocation) {
            row.tooltip += QStringLiteral(" · 调用 %1").arg(call.invocation->invocation.value());
            if (call.status != ExecutionStatus::Pending && call.status != ExecutionStatus::Running) {
                const auto lookup = run.lookup(*call.invocation);
                if (const auto* record = std::get_if<std::optional<NodeResult>>(&lookup); record && *record) {
                    const auto& published = (*record)->data();
                    row.published = true;
                    row.cells[Time] = recorded_time(published);
                    row.tooltip += tr(" · 尝试 %1").arg(published.identity.attempt.value());
                    if (published.judgement == Judgement::OK) { row.cells[Verdict] = QStringLiteral("OK"); }
                    else if (published.judgement == Judgement::NG) { row.cells[Verdict] = QStringLiteral("NG"); }
                    if ((*record)->software_trigger_timed_out()) {
                        row.cells[Summary] = run_diagnostic_hint(published.diagnostics.front());
                        row.summary_tooltip = run_diagnostic_text(published.diagnostics.front());
                    } else if (is_send_data(definition)) {
                        row.cells[Summary] = send_result_text(**record).section(u'\n', 0, 0);
                    } else if (is_formatting(definition)) {
                        if (const auto raw = formatting_output(**record)) {
                            const auto visible = visible_format_text(QString::fromUtf8(*raw));
                            row.cells[Summary] = tr("%1 字节 · %2").arg(raw->size()).arg(visible.isEmpty() ? tr("空文本") : visible.left(120));
                        }
                    } else if (summary.branch) {
                        const auto choice = is_condition_branch(definition) ? condition_branch_result_text(**record)
                            : integer_branch_result_text(**record, *flow, *definition);
                        if (!choice.isEmpty()) { row.cells[Summary] = choice; }
                    } else if (is_image_source(definition)) {
                        QStringList values_text;
                        for (const auto& out : published.outputs) {
                            const auto* v = std::get_if<DataValue>(&out.content);
                            if (!v) { continue; }
                            if (out.id.text() == "image" && v->as_image()) {
                                const auto& img = v->as_image()->image;
                                values_text << tr("%1 × %2 px").arg(img.width()).arg(img.height());
                            } else if (out.id.text() == "sn" && v->as_int64()) { values_text << tr("SN %1").arg(*v->as_int64()); }
                            else if (out.id.text() == "file_name" && v->as_string()) { values_text << QString::fromUtf8(*v->as_string()); }
                        }
                        row.cells[Summary] = values_text.isEmpty() ? execution_status_text(published.status) : values_text.join(QStringLiteral(" · "));
                    } else if (is_blob_analysis(definition) && published.status == ExecutionStatus::Succeeded) {
                        const auto fields = blob_history_fields(**record);
                        row.cells[Summary] = blob_history_summary(**record);
                        row.summary_tooltip = fields.join(u'\n');
                    } else if (is_condition_detection(definition) && published.status == ExecutionStatus::Succeeded) {
                        const auto output = [&](std::string_view id) {
                            const auto* slot = (*record)->output(source_key<OutputId>(id));
                            const auto* value = slot ? std::get_if<DataValue>(&slot->content) : nullptr;
                            return value ? condition_value_text(*value) : dash();
                        };
                        const auto mode = source_enum(*definition, "judge_mode", "All") == "All" ? tr("全部") : tr("任意");
                        row.cells[Summary] = QStringLiteral("%1 · %2　%3　%4　%5").arg(row.cells[Verdict],
                            output("module_status"), mode, output("condition_results"), output("condition_statuses"));
                    } else if (is_image_output(definition)) {
                        QStringList files;
                        for (const auto& out : published.outputs) {
                            const auto* value = std::get_if<DataValue>(&out.content);
                            if (!value) { continue; }
                            if (out.id.text() == "image" && value->as_image()) {
                                const auto& image = value->as_image()->image;
                                files << tr("输出图像 %1 × %2 px").arg(image.width()).arg(image.height());
                            } else if ((out.id.text() == "original_name" || out.id.text() == "rendered_name" || out.id.text() == "big_file_path")
                                       && value->as_string()) {
                                files << QString::fromUtf8(*value->as_string());
                            }
                        }
                        row.cells[Summary] = files.isEmpty() ? tr("本次未生成图像或文件") : files.join(QStringLiteral(" · "));
                    } else { row.cells[Summary] = result_summary(published, row.summary_tooltip); }
                    if (published.status == ExecutionStatus::Failed && !published.diagnostics.empty()) {
                        row.cells[Summary] = run_diagnostic_text(published.diagnostics.front());
                        row.summary_tooltip.clear();
                    }
                    row.cells[Elapsed] = elapsed_text(published.elapsed);
                    row.algorithm_time = algorithm_time(published);
                } else if (const auto* diagnostic = std::get_if<Diagnostic>(&lookup)) {
                    row.cells[Summary] = diagnostic->code == ErrorCode::ResultRetired
                        ? tr("结果已淘汰 · %1").arg(run_diagnostic_text(*diagnostic)) : run_diagnostic_text(*diagnostic);
                }
            }
        }
        row.tooltip.prepend(label + " · ");
        row.tooltip += tr(" · %1 · %2 · 耗时 %3\n选择记录锁定历史，按 Esc 恢复跟随最新。")
            .arg(row.cells[Execution], row.cells[Verdict], row.cells[Elapsed]);
        if (row.cells[Summary] == dash()) { row.cells[Summary] = row.cells[Execution]; }
        summary.rows.push_back(std::move(row));
    }
    return summary;
}

void ModuleHistoryPanel::pin_item(QTreeWidgetItem* item)
{
    if (item && item->parent()) { item = item->parent(); }
    const auto index = table_->indexOfTopLevelItem(item);
    if (index < 0 || static_cast<std::size_t>(index) >= addresses_.size()) { return; }
    const auto address = addresses_[static_cast<std::size_t>(index)];
    if (pinned_row_ == address) { return; }
    if (!pinned_run_ || pinned_run_->identity() != address.run) {
        const auto run = std::ranges::find(retained_, address.run, &RunHandle::identity);
        if (run == retained_.end()) { return; }
        pinned_run_ = *run;
    }
    retired_.reset();
    pinned_row_ = address;
    refresh();
}

void ModuleHistoryPanel::populate_conditions(QTreeWidgetItem* item)
{
    if (!selected_call_ || !selected_run_ || item->childCount()) { return; }
    const auto lookup = selected_run_->lookup(*selected_call_);
    const auto* record = std::get_if<std::optional<NodeResult>>(&lookup);
    if (!record || !*record) { return; }
    ConditionResultModel conditions(this);
    conditions.set_result(*record, &*selected_run_);
    const auto append = [&](const QStringList& cells, const QString& id) {
        auto* row = new QTreeWidgetItem(item);
        row->setFirstColumnSpanned(true);
        row->setData(Round, ConditionId, id);
        row->setData(Round, ConditionCells, cells);
        row->setData(Round, Qt::AccessibleTextRole, cells.join(u' '));
        row->setToolTip(Round, cells.join(u' '));
        if (id.isEmpty()) { row->setFlags(Qt::ItemIsEnabled); }
    };
    append({tr("条件项"), tr("条件值"), tr("有效范围"), tr("结果")}, {});
    for (int i = 0; i < conditions.rowCount(); ++i) {
        append(conditions.history_values(i), conditions.condition_id(i));
    }
}

void ModuleHistoryPanel::refresh()
{
    const auto previous_run = identity(selected_run_);
    const auto previous_call = selected_call_;
    const auto previous_stats = statistics_;
    const auto previous_details = details_;
    const auto previous_message = message_;
    std::vector<RunHandle> visible;
    for (auto it = retained_.rbegin(); it != retained_.rend(); ++it) {
        if (matches_module(*it, workflow_, node_)) { visible.push_back(*it); }
    }
    selected_run_ = following_latest() && workflow_ ? latest_run(*workflow_, node_) : pinned_run_;
    // A current result can outlive its history row. Summarize it for the
    // workbench without making it browsable or including it in an export.
    const bool current_only = selected_run_
        && std::ranges::find(visible, selected_run_->identity(), &RunHandle::identity) == visible.end();
    if (current_only) { visible.push_back(*selected_run_); }
    std::erase_if(summaries_, [&](const auto& entry) {
        return std::ranges::find(visible, entry.first, &RunHandle::identity) == visible.end();
    });
    selected_call_.reset();
    selected_cells_.clear();
    selected_branch_ = false;
    statistics_ = QStringLiteral("等待运行");
    details_.clear();
    message_ = node_ ? QStringLiteral("此流程尚无运行记录") : QStringLiteral("请选择一个模块查看输出");
    auto title = node_name_;
    QString round_caption;
    const QSignalBlocker table_blocker(table_);
    const QSignalBlocker follow_blocker(follow_);
    follow_->setEnabled(!following_latest() || (selected_run_ && !current_only));
    follow_->setChecked(following_latest());
    if (retired_) {
        round_caption = tr("历史 · 第 %1 轮已淘汰").arg(retired_->run.value());
        statistics_ = round_caption;
        message_ = details_ = tr("结果已淘汰，请选择其他记录或恢复跟随最新。");
    }
    auto old_addresses = std::move(addresses_);
    addresses_.clear();
    int selected_index = -1;
    for (const auto& run : visible) {
        const auto& id = run.identity();
        auto& summary = summaries_[id];
        if (!summary.complete) { summary = summarize(run); }
        const bool selected = selected_run_ && selected_run_->identity() == id;
        if (selected) {
            selected_branch_ = summary.branch;
            if (!summary.node_name.isEmpty()) { title = summary.node_name; }
            const auto round = QStringLiteral("第 %1 轮").arg(id.run.value());
            round_caption = (pinned_run_ ? QStringLiteral("历史 · ") : QStringLiteral("最新 · ")) + round;
            statistics_ = pinned_run_ ? round_caption : round;
            if (!summary.run_statistics.isEmpty()) { statistics_ += QStringLiteral(" · ") + summary.run_statistics; }
            details_ = QStringLiteral("%1 · %2 · 快照 %3").arg(summary.flow_name, round_caption)
                .arg(id.snapshot.snapshot.value());
            if (!summary.dispatch_count.isEmpty()) { details_ += u'\n' + summary.dispatch_count; }
            if (node_) { message_ = QStringLiteral("该轮没有此模块的调用"); }
            if (!summary.diagnostic.isEmpty()) {
                message_ = summary.diagnostic;
                details_ += u'\n' + summary.diagnostic;
            }
        }
        const bool ambiguous = selected && pinned_row_ && !pinned_row_->invocation
            && std::ranges::count_if(summary.rows, [&](const Row& row) {
                return row.scope == pinned_row_->scope;
            }) > 1;
        if (selected && node_ && pinned_row_ && summary.diagnostic.isEmpty()) {
            message_ = ambiguous ? tr("此作用域有多次调用，请在历史结果中选择")
                                 : tr("此模块在锁定的作用域内没有调用");
        }
        for (const auto& row : summary.rows) {
            const int index = static_cast<int>(addresses_.size());
            if (selected && !ambiguous && selected_cells_.isEmpty() && (!pinned_row_ || (pinned_row_->scope == row.scope
                && (!pinned_row_->invocation || pinned_row_->invocation == row.invocation)))) {
                if (!current_only) { selected_index = index; }
                selected_cells_ = row.cells;
                if (row.published) { selected_call_ = row.invocation; }
                message_ = row.published ? QString{} : row.cells[Summary] != dash() ? row.cells[Summary]
                    : QStringLiteral("模块%1，当前没有已发布输出").arg(row.cells[Execution]);
                details_ += QStringLiteral("\n%1 · 模块耗时 %2 · 算法耗时 %3")
                    .arg(summary.node_name, row.cells[Elapsed], row.algorithm_time);
            }
            if (selected && current_only) { continue; }
            auto* item = index < table_->topLevelItemCount() ? table_->topLevelItem(index) : new QTreeWidgetItem(table_);
            const RowAddress address{id, row.scope, row.invocation};
            if (static_cast<std::size_t>(index) >= old_addresses.size() || old_addresses[index] != address) {
                item->setExpanded(false);
                qDeleteAll(item->takeChildren());
            }
            const bool expandable = condition_ && row.published && row.cells[Verdict] != dash();
            item->setChildIndicatorPolicy(expandable ? QTreeWidgetItem::ShowIndicator : QTreeWidgetItem::DontShowIndicatorWhenChildless);
            if (item->text(Verdict) != row.cells[Verdict]) {
                set_verdict_ink(*item, row.cells[Verdict]);
            }
            const auto ink = condition_ ? item->data(Verdict, Qt::ForegroundRole) : QVariant{};
            if (item->data(Summary, Qt::ForegroundRole) != ink) { item->setData(Summary, Qt::ForegroundRole, ink); }
            for (int col = 0; col < row.cells.size(); ++col) {
                if (item->text(col) != row.cells[col]) {
                    item->setText(col, row.cells[col]);
                    if (col == Round || col == Time) { item->setTextAlignment(col, Qt::AlignCenter); }
                    if (col == Elapsed) { item->setTextAlignment(col, Qt::AlignRight | Qt::AlignVCenter); }
                    if (col > Summary) { item->setToolTip(col, row.cells[col]); }
                }
            }
            const auto& summary_hint = row.summary_tooltip.isEmpty() ? row.cells[Summary] : row.summary_tooltip;
            if (item->toolTip(Summary) != summary_hint) { item->setToolTip(Summary, summary_hint); }
            if (item->toolTip(Round) != row.tooltip) { item->setToolTip(Round, row.tooltip); }
            addresses_.push_back(address);
        }
    }
    while (table_->topLevelItemCount() > static_cast<int>(addresses_.size())) {
        delete table_->takeTopLevelItem(table_->topLevelItemCount() - 1);
    }
    auto* selection = selected_index >= 0 ? table_->topLevelItem(selected_index) : nullptr;
    auto* current = table_->currentItem();
    if (current != selection && !(selection && current && current->parent() == selection)) { table_->setCurrentItem(selection); }
    if (title.isEmpty()) { title = node_ ? QStringLiteral("所选模块") : QStringLiteral("请选择一个模块"); }
    if (module_->text() != title) {
        module_->setText(title);
        module_->setToolTip(title);
    }
    round_->setText(round_caption);
    round_->setVisible(!round_caption.isEmpty());
    if (previous_run != identity(selected_run_) || previous_call != selected_call_
        || previous_stats != statistics_ || previous_details != details_ || previous_message != message_) { emit selection_changed(); }
}

std::optional<ExecutionScopeId> ModuleHistoryPanel::selected_scope() const
{
    if (selected_call_) { return selected_call_->scope; }
    return pinned_row_ ? pinned_row_->scope : std::nullopt;
}

QString ModuleHistoryPanel::current_result() const
{
    if (!selected_call_) { return message_; }
    const auto& cells = selected_cells_;
    if (selected_branch_) {
        return tr("%1 · %2\n执行 %3\n%4").arg(module_->text(), cells[Round], cells[Execution], cells[Summary]);
    }
    const auto& verdict = cells[Verdict];
    QStringList lines{QStringLiteral("%1 · %2").arg(module_->text(), cells[Round]),
        tr("执行状态：%1　检测判定：%2").arg(cells[Execution], verdict == dash() ? tr("未评价") : verdict)};
    return lines.join(u'\n');
}

} // namespace visionpro::ui
