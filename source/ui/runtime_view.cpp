#include "editor_window.hpp"
#include "background_result.hpp"
#include "runtime_layout.hpp"
#include "solution_device_status.hpp"
#include "workspace_appearance.hpp"
#include "run_controller.hpp"
#include "run_image.hpp"
#include "run_panel.hpp"
#include "workspace_icons.hpp"
#include "workspace_style.hpp"

#include <visionpro/core/schema_id_factory.hpp>

#include <QAction>
#include <QSignalBlocker>
#include <QFile>
#include <QDragEnterEvent>
#include <QDragMoveEvent>
#include <utility>
#include <QApplication>
#include <QComboBox>
#include <QDialog>
#include <QDropEvent>
#include <QFileDialog>
#include <QFormLayout>
#include <QGridLayout>
#include <QHeaderView>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMenu>
#include <QMessageBox>
#include <QPainter>
#include <QPalette>
#include <QPushButton>
#include <QSaveFile>
#include <QScreen>
#include <QSettings>
#include <QSpinBox>
#include <QSplitter>
#include <QStyledItemDelegate>
#include <QTableWidget>
#include <QTabWidget>
#include <QTimer>
#include <QToolButton>

#include <algorithm>
#include <array>

namespace visionpro::ui {
namespace {

using namespace core;
using namespace workflow;
using namespace runtime;

QString setting_key(SolutionId id) { return QStringLiteral("runtime/layout/") + QString::fromStdString(id.to_string()); }

QByteArray stored_layout(const std::map<SolutionId, QByteArray>& layouts, QSettings* settings, SolutionId id)
{
    const auto found = layouts.find(id);
    if (found != layouts.end()) { return found->second; }
    return settings ? settings->value(setting_key(id)).toByteArray() : QByteArray{};
}

void set_runtime_ink(QLabel& label, const QColor& color)
{
    auto colors = label.palette();
    colors.setColor(QPalette::Active, label.foregroundRole(), color);
    colors.setColor(QPalette::Inactive, label.foregroundRole(), color);
    label.setPalette(colors);
}

class Cell final : public QLabel {
public:
    Cell(Kind kind, QWidget* parent) : QLabel(parent)
    {
        setAlignment(Qt::AlignCenter);
        setTextFormat(Qt::PlainText);
        setWordWrap(true);
        setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Ignored);
        if (kind == Kind::Image) {
            auto colors = palette();
            colors.setColor(QPalette::Base, workspace_colors().canvas);
            setPalette(colors);
            setBackgroundRole(QPalette::Base);
            setAutoFillBackground(true);
        }
    }
    void display(Visual visual)
    {
        image_ = std::move(visual.image);
        setText(visual.text);
        update();
    }
protected:
    void paintEvent(QPaintEvent* event) override
    {
        if (image_.isNull()) { QLabel::paintEvent(event); return; }
        QPainter painter(this);
        QRect target(QPoint{}, image_.size().scaled(size(), Qt::KeepAspectRatio));
        target.moveCenter(rect().center());
        painter.drawImage(target, image_);
    }
private:
    QImage image_;
};

using Command = std::function<void(QWidget*, const Channel&, bool)>;

enum class ViewMode { Preview, Trial, Live };

struct RuntimeContext {
    EditorWindow& editor;
    RunController& controller;
    const WorkspaceImageSelection& selection;
};

class RuntimeWindow final : public QDialog {
public:
    RuntimeWindow(QWidget* parent, const Layout& layout, RuntimeContext context, ViewMode mode,
        Command command = {}, bool writable = false)
        : QDialog(parent, Qt::Window), context_(context), controller_(context.controller), mode_(mode)
    {
        const bool preview = mode == ViewMode::Preview;
        const bool trial = mode == ViewMode::Trial;
        setPalette(workbench_palette());
        setAutoFillBackground(true);
        setObjectName(preview ? QStringLiteral("runtimePreviewWindow")
            : trial ? QStringLiteral("runtimeTrialWindow") : QStringLiteral("runtimeWindow"));
        setWindowTitle(preview ? tr("布局预览 · 只读") : trial ? tr("试运行 · 真实执行") : tr("运行模式"));
        setAttribute(Qt::WA_DeleteOnClose);
        setWindowModality(Qt::WindowModal);
        QSize initial(1120, 700);
        if (mode == ViewMode::Live && std::ranges::any_of(layout.items,
                [](const Item& item) { return item.kind == Kind::Product; })) {
            initial = QSize(1440, 800).boundedTo(parent->screen()->availableGeometry().size() - QSize(32, 64));
        }
        resize(initial);
        auto* main = new QVBoxLayout(this);
        main->setSpacing(workspace_size::gap);
        auto* shell = new QHBoxLayout;
        shell->setSpacing(12);
        const bool controls = std::ranges::any_of(layout.items, [](const Item& i) { return i.kind == Kind::Control && i.channel; });
        const int missing = layout.missing_sources();
        auto* badge = new QLabel(preview ? tr("只读预览") : trial ? tr("试运行 · 真实执行") :
            missing ? tr("布局草稿 · 禁止启动") : controls && writable ? tr("运行模式") : tr("仅监看 · 返回编辑控制"), this);
        badge->setObjectName(QStringLiteral("runtimeBadge"));
        badge->setFont(workspace_font(WorkspaceText::Heading));
        badge->setContentsMargins(10, 5, 10, 5);
        badge->setBackgroundRole(QPalette::Highlight);
        badge->setForegroundRole(QPalette::HighlightedText);
        badge->setAutoFillBackground(true);
        shell->addWidget(badge);
        activity_ = new QLabel(this);
        activity_->setObjectName(QStringLiteral("runtimeActivity"));
        activity_->setTextFormat(Qt::PlainText);
        activity_->setWordWrap(true);
        shell->addWidget(activity_, 1);
        devices_ = new QLabel(this);
        devices_->setTextFormat(Qt::PlainText);
        devices_->setWordWrap(true);
        devices_->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
        devices_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
        shell->addWidget(devices_, 1);
        if (!preview && !trial) {
            auto* retry = new QPushButton(tr("重试连接"), this);
            retry->setObjectName(QStringLiteral("runtimeRetryStation"));
            retry->setToolTip(tr("重新连接设备并恢复监听，等待新的运行命令"));
            retry->setAutoDefault(false);
            const auto update = [this, retry] {
                retry->setVisible(controller_.station_phase() == StationPhase::Faulted);
                retry->setEnabled(controller_.can_retry_station());
            };
            connect(&controller_, &RunController::changed, retry, update);
            connect(retry, &QPushButton::clicked, &controller_, &RunController::station_retry_requested);
            update();
            shell->addWidget(retry);
        }
        if (!preview && controls && writable && std::ranges::any_of(layout.items, [](const Item& item) {
                return item.kind == Kind::Control && item.channel && !item.channel->flow;
            })) {
            auto* cancel = new QPushButton(tr("取消当前方案轮次"), this);
            cancel->setObjectName(QStringLiteral("runtimeCancelSolution"));
            cancel->setToolTip(tr("请求取消本轮并停止后续轮次，等待清理完成"));
            cancel->setAutoDefault(false);
            const auto update = [this, cancel] { cancel->setVisible(controller_.can_cancel_solution()); };
            connect(&controller_, &RunController::changed, cancel, update);
            connect(cancel, &QPushButton::clicked, &controller_, &RunController::cancel_solution);
            update();
            shell->addWidget(cancel);
        }
        auto* back = new QPushButton(preview ? tr("退出预览") : trial ? tr("返回设计") : tr("返回编辑"), this);
        back->setObjectName(QStringLiteral("runtimeBack"));
        back->setMinimumHeight(workspace_size::control_height);
        back->setToolTip(tr("关闭窗口，保持已有运行任务"));
        shell->addWidget(back);
        connect(back, &QPushButton::clicked, this, &QDialog::accept);
        main->addLayout(shell);
        status_ = new QLabel(this);
        status_->setTextFormat(Qt::PlainText);
        status_->setWordWrap(true);
        status_->setText(preview ? tr("仅显示已有结果。运行控件已禁用。") :
            trial ? tr("点击运行控件会执行当前方案，可能触发设备、通信或归档。") : QString{});
        if (trial) { set_runtime_ink(*status_, workspace_colors().warning); }
        if (missing && !preview) {
            auto* row = new QHBoxLayout;
            auto* reason = new QLabel(tr("有 %1 个控件待绑定。请补齐来源或移除未使用的控件，再启动运行。").arg(missing), this);
            set_runtime_ink(*reason, workspace_colors().warning);
            reason->setWordWrap(true);
            row->addWidget(reason, 1);
            if (writable) {
                auto* repair = new QPushButton(tr("去绑定"), this);
                repair->setObjectName(QStringLiteral("runtimeBindSources"));
                const auto update = [this, repair] { repair->setEnabled(controller_.can_design_runtime()); };
                connect(&controller_, &RunController::changed, repair, update);
                connect(repair, &QPushButton::clicked, this, [this] { done(OpenDesigner); });
                update();
                row->addWidget(repair);
            }
            main->addLayout(row);
        }
        if (layout.items.empty()) {
            main->addStretch();
            main->addWidget(new QLabel(tr("本方案尚未配置运行布局。可在设计器中添加图像、判定和运行控制。"), this), 0, Qt::AlignCenter);
            if (mode == ViewMode::Live && writable) {
                auto* design = new QPushButton(tr("设计或导入布局"), this);
                design->setObjectName(QStringLiteral("runtimeDesignLayout"));
                main->addWidget(design, 0, Qt::AlignCenter);
                const auto update = [this, design] {
                    design->setEnabled(controller_.can_design_runtime());
                    design->setToolTip(design->isEnabled() ? QString{} : tr("请先返回编辑界面停止运行"));
                };
                connect(&controller_, &RunController::changed, design, update);
                connect(design, &QPushButton::clicked, this, [this] { done(OpenDesigner); });
                update();
            }
        }
        auto* tabs = layout.pages > 1 ? make_workspace_tab_widget(this) : nullptr;
        for (int page = 0; page <= layout.pages; ++page) {
            if (!page && std::ranges::none_of(layout.items, [](const Item& item) { return !item.page; })) { continue; }
            auto* canvas = new QWidget(this);
            auto* grid = new QGridLayout(canvas);
            grid->setContentsMargins(0, 0, 0, 0);
            grid->setSpacing(workspace_size::gap);
            for (int i = 0; i < grid_size; ++i) {
                grid->setColumnStretch(i, 1);
                if (page) { grid->setRowStretch(i, 1); }
            }
            if (page && tabs) { tabs->addTab(canvas, tr("画布 %1").arg(page)); }
            else { main->addWidget(canvas, page ? 1 : 0); }
            for (const auto& item : layout.items) {
                if (item.page != page) { continue; }
                auto* frame = new QFrame(canvas);
                frame->setBackgroundRole(QPalette::Base);
                frame->setForegroundRole(QPalette::WindowText);
                frame->setAutoFillBackground(true);
                auto* box = new QVBoxLayout(frame);
                box->setContentsMargins(12, 6, 12, 6);
                box->setSpacing(workspace_size::small_gap);
                auto caption = item.caption();
                if (item.channel && (item.kind == Kind::Control || item.kind == Kind::Judgement || item.kind == Kind::Product)
                    && caption != item.channel->caption) {
                    caption += QStringLiteral(" · ") + item.channel->caption;
                }
                auto* title = new QLabel(caption, frame);
                title->setTextFormat(Qt::PlainText);
                title->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
                title->setFont(workspace_font(WorkspaceText::Heading));
                const auto& rect = item.rect;
                const bool row = item.channel && rect.width() >= 2 && rect.height() == 1
                    && item.kind != Kind::Control && item.kind != Kind::Image && item.kind != Kind::Judgement;
                auto* line = row ? new QHBoxLayout : nullptr;
                if (row) {
                    box->addLayout(line, 1);
                    title->setAlignment(Qt::AlignLeft | Qt::AlignVCenter);
                    line->addWidget(title, 2);
                } else {
                    title->setAlignment(item.channel ? Qt::AlignLeft | Qt::AlignVCenter : Qt::AlignCenter);
                    box->addWidget(title, item.channel ? 0 : 1);
                }
                grid->addWidget(frame, rect.top(), rect.left(), rect.height(), rect.width());
                if (!item.channel) {
                    if (item.needs_source()) {
                        auto* reason = new QLabel(item.unresolved ? tr("来源失效") : tr("待绑定"), frame);
                        set_runtime_ink(*reason, item.unresolved ? workspace_colors().error : workspace_colors().warning);
                        box->addWidget(reason);
                    }
                    continue;
                }
                title->setToolTip(item.channel->label);
                if (item.kind == Kind::Control) {
                    auto* buttons = new QHBoxLayout;
                    box->addLayout(buttons);
                    for (bool repeat : {false, true}) {
                        if (item.commands != 0 && item.commands != (repeat ? 2 : 1)) { continue; }
                        auto* button = new QPushButton(frame);
                        button->setAutoDefault(false);
                        button->setMinimumHeight(workspace_size::control_height + 6);
                        button->setFont(workspace_font(WorkspaceText::Heading));
                        const auto& ink = workspace_colors();
                        button->setStyleSheet(QStringLiteral(R"(
                            QPushButton { border: 1px solid %1; border-radius: 3px; background: %2; color: %3; }
                            QPushButton:disabled { color: %4; }
                            QPushButton:enabled:hover, QPushButton:pressed { background: %5; color: %6; }
                            QPushButton:focus { border: 2px solid %7; }
                        )").arg(ink.border.name(), ink.button.name(), ink.text.name(), ink.disabled.name(),
                                ink.highlight.name(), ink.highlightedText.name(), ink.selection.name()));
                        button->setIcon(workspace_toolbar_icon(repeat ? WorkspaceIcon::Repeat : WorkspaceIcon::Run));
                        button->setObjectName(repeat ? QStringLiteral("runtimeContinuous") : QStringLiteral("runtimeSingle"));
                        button->setToolTip(item.channel->label);
                        buttons->addWidget(button);
                        const auto channel = *item.channel;
                        auto update = [this, button, repeat, channel, writable, missing, was_stopping = false]() mutable {
                            const auto& draft = context_.editor.draft();
                            bool enabled{};
                            if (channel.flow) {
                                const auto id = *channel.flow;
                                const auto* flow = find_workflow(draft, id);
                                const bool receiver = repeat && controller_.uses_camera_reception(id);
                                button->setVisible(!receiver);
                                const bool armed = controller_.can_stop_trigger(id);
                                button->setText(!repeat ? tr("运行本流程") : armed ? tr("停止接收") : tr("启动触发"));
                                enabled = repeat && armed ? true : flow && flow->enabled && (repeat
                                    ? controller_.can_arm_trigger(*flow) : controller_.can_submit(*flow));
                                const auto hint = repeat && !enabled && !armed ? tr("请检查流程启用状态、触发源和当前任务") : QString{};
                                button->setToolTip(channel.label + (hint.isEmpty() ? QString{} : u'\n' + hint));
                            } else {
                                const bool series = controller_.solution_continuous();
                                button->setText(repeat ? (series ? tr("本轮后停止") : tr("连续运行方案")) : tr("运行整方案"));
                                enabled = (series && repeat) || (draft.graph && controller_.can_start());
                                button->setToolTip(draft.graph ? channel.label : tr("请先在编辑界面设置方案入口与映射"));
                            }
                            // An incomplete layout may still stop an existing series or ordinary trigger.
                            const bool stopping = repeat && (channel.flow ? controller_.can_stop_trigger(*channel.flow)
                                                                          : controller_.solution_continuous());
                            if (repeat && was_stopping != stopping) {
                                was_stopping = stopping;
                                button->setIcon(workspace_toolbar_icon(stopping ? WorkspaceIcon::Stop : WorkspaceIcon::Repeat));
                            }
                            if (missing && !stopping) { button->setToolTip(tr("请先绑定所有显示控件的来源")); }
                            button->setEnabled(writable && mode_ != ViewMode::Preview && enabled && (!missing || stopping));
                        };
                        update();
                        connect(&controller_, &RunController::changed, button, update);
                        if (!preview && command && writable) {
                            connect(button, &QPushButton::clicked, this, [this, command, channel, repeat] { command(this, channel, repeat); });
                        }
                    }
                } else {
                    auto* cell = new Cell(item.kind, frame);
                    cell->setAccessibleName(caption);
                    cell->setObjectName(QStringLiteral("runtimeDisplay"));
                    auto font = workspace_font(WorkspaceText::Heading);
                    if (row) {
                        const auto extra = item.kind == Kind::Product ? 10 : (!page || item.kind == Kind::Number ? 6 : 1);
                        font.setPointSizeF(font.pointSizeF() + extra);
                        cell->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
                        line->addWidget(cell, 3);
                    } else { box->addWidget(cell, 1); }
                    cell->setFont(font);
                    cell->setText(tr("等待结果"));
                    if (!page) { cell->setMinimumHeight(std::max(32, cell->fontMetrics().height() + 4)); }
                    auto* detail = new QLabel(frame);
                    detail->setObjectName(QStringLiteral("runtimeDetail"));
                    detail->setTextFormat(Qt::PlainText);
                    detail->setAlignment(Qt::AlignCenter);
                    detail->setFont(workspace_font(WorkspaceText::Secondary));
                    detail->setWordWrap(true);
                    detail->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
                    box->addWidget(detail);
                    cells_.push_back({*item.channel, cell, detail});
                }
            }
        }
        if (tabs) { main->addWidget(tabs, 1); }
        auto* footer = new QHBoxLayout;
        footer->addWidget(status_, 1);
        origin_ = new QLabel(this);
        origin_->setObjectName(QStringLiteral("runtimeOrigin"));
        origin_->setTextFormat(Qt::PlainText);
        footer->addWidget(origin_);
        main->addLayout(footer);
        connect(&controller_, &RunController::changed, this, [this] { refresh(); });
        connect(&controller_, &RunController::operation_failed, this, [this](const Diagnostic& failure) {
            const auto hint = run_diagnostic_hint(failure, &context_.editor.draft());
            const auto raw = run_diagnostic_text(failure);
            set_runtime_ink(*status_, workspace_colors().error);
            status_->setText(hint.isEmpty() ? raw : hint);
            status_->setToolTip(raw);
        });
        connect(&controller_, &RunController::trigger_notice, this, [this](const QString& message) {
            set_runtime_ink(*status_, workspace_colors().text);
            status_->setToolTip({});
            status_->setText(message);
        });
        connect(this, &QDialog::finished, this, [this] { setObjectName(QString{}); });
        if (!preview) {
            auto* timer = new QTimer(this);
            connect(timer, &QTimer::timeout, this, [this] { refresh_devices(); });
            timer->start(1000);
            refresh_devices();
        }
        refresh();
    }
    static constexpr int OpenDesigner = 2;

private:
    struct Display {
        Channel source;
        Cell* cell;
        QLabel* detail;
        std::optional<RunIdentity> displayed{};
        QString measurement{};
        QString invocation{};
        bool shared_origin{};

        void show_origin(const QString& origin)
        {
            const auto text = measurement + origin + invocation;
            detail->setText(text);
            detail->setVisible(!shared_origin || !measurement.isEmpty());
            detail->setToolTip(text);
            cell->setToolTip(source.label + u'\n' + text);
            cell->setAccessibleDescription(text);
        }
    };
    struct Reading {
        Channel source;
        std::optional<RunHandle> run;
    };
    struct DisplayKey {
        std::optional<RunIdentity> identity;
        QString message;
        QString origin;
        bool operator==(const DisplayKey&) const = default;
    };

    void refresh_devices()
    {
        if (reading_devices_) { return; }
        std::vector<ResourceDefinition> devices;
        for (const auto& resource : context_.editor.draft().resources) {
            if (std::holds_alternative<DeviceResource>(resource.location)) { devices.push_back(resource); }
        }
        if (devices.empty()) { devices_->setText(tr("未配置设备")); return; }
        auto manager = controller_.existing_device_manager();
        if (!manager) { devices_->setText(tr("%1 台设备 · 尚无连接状态").arg(devices.size())); return; }
        reading_devices_ = true;
        on_worker(this, [manager, devices = std::move(devices)]() -> Result<QStringList> {
            QStringList states;
            for (const auto& resource : devices) {
                states << QString::fromStdString(resource.name) + QStringLiteral(" · ") + device_state(manager->status(resource));
            }
            return states;
        }, [this](Result<QStringList> result) {
            reading_devices_ = false;
            const auto* states = std::get_if<QStringList>(&result);
            devices_->setToolTip(states ? states->join(u'\n') : run_diagnostic_text(std::get<Diagnostic>(result)));
            devices_->setText(!states ? tr("设备状态不可用") : states->size() <= 2 ? states->join(QStringLiteral("  "))
                : tr("%1 台设备 · 悬停查看连接状态").arg(states->size()));
        });
    }

    void refresh()
    {
        const auto& report = controller_.solution_report();
        const auto activity = controller_.solution_activity();
        QString task;
        switch (activity) {
        case SolutionActivity::CancelRequested: task = tr("方案取消中"); break;
        case SolutionActivity::CleaningUp: task = tr("方案清理中"); break;
        case SolutionActivity::Running: task = controller_.solution_continuous() ? tr("方案连续运行中") : tr("方案运行中"); break;
        case SolutionActivity::Idle: task = controller_.can_start() ? tr("空闲") : tr("流程执行中"); break;
        }
        switch (controller_.station_phase()) {
        case StationPhase::Idle: break;
        case StationPhase::Releasing: task = tr("等待旧方案退出及资源释放"); break;
        case StationPhase::Installing: task = tr("正在安装目标方案设备"); break;
        case StationPhase::Listening: task = tr("正在恢复通信监听"); break;
        case StationPhase::Waiting: task = tr("等待通信设备就绪"); break;
        case StationPhase::Faulted: task = tr("已停止 · %1").arg(controller_.station_fault()); break;
        }
        for (const auto& flow : context_.editor.draft().workflows) {
            if (controller_.can_stop_trigger(flow.id)) {
                task += tr(" · %1 触发已启动").arg(QString::fromStdString(flow.name));
            }
        }
        if (report) {
            task += tr(" · 最近方案报告 #%1 · %2").arg(report->sequence).arg(solution_status_text(*report));
        }
        const QColor activity_ink = controller_.station_phase() == StationPhase::Faulted
            ? workspace_colors().error : workspace_colors().text;
        if (activity_->palette().windowText().color() != activity_ink) { set_runtime_ink(*activity_, activity_ink); }
        activity_->setText(task);

        // A stand-alone workflow run must never be paired with a previous product report.
        const auto belongs = [&](const RunIdentity& id) {
            return report && std::ranges::any_of(report->runs, [&](const RunHandle& run) { return run.identity() == id; });
        };
        const bool needs_product = std::ranges::any_of(cells_, [](const Display& item) { return item.source.kind == Kind::Product; });
        const bool mixed = report && needs_product && std::ranges::any_of(context_.editor.draft().workflows, [&](const Workflow& flow) {
            const auto run = controller_.displayed_workflow(flow.id);
            return run && !belongs(run->identity());
        });
        std::vector<Reading> readings;
        std::vector<DisplayKey> keys;
        std::map<WorkflowId, std::optional<RunHandle>> selected;
        std::map<WorkflowId, QString> waiting;
        for (const auto& item : cells_) {
            const auto flow = *item.source.flow;
            auto [it, inserted] = selected.try_emplace(flow);
            if (inserted) {
                it->second = controller_.displayed_workflow(flow);
                if (it->second) {
                    const auto state = it->second->inspect();
                    const auto* progress = std::get_if<RunProgress>(&state);
                    if (!progress || !progress->quiescent) {
                        waiting.emplace(flow, !progress ? tr("运行记录不可用")
                            : progress->policy_stop ? workflow_status_text(*progress) : tr("执行中"));
                        it->second.reset();
                    }
                }
            }
            auto run = it->second;
            DisplayKey key;
            if (!run) {
                if (waiting.contains(flow)) { key.message = waiting.at(flow); }
                else if (report && std::ranges::find(report->skipped, flow) != report->skipped.end()) { key.message = tr("本轮跳过"); }
                else if (report) { key.message = tr("本轮未执行"); }
                else if (needs_product && item.source.kind != Kind::Product && item.source.kind != Kind::Image) {
                    key.message = tr("—");
                } else { key.message = controller_.can_start() ? tr("等待首次运行") : tr("等待本轮结果"); }
            } else if (item.source.kind == Kind::Product && (!belongs(run->identity()) || mixed
                    || report->status != ExecutionStatus::Succeeded || report->policy_stop)) {
                key.message = tr("无同轮整件判定");
                run.reset();
            } else {
                const auto& id = run->identity();
                key.identity = id;
                if (belongs(id)) {
                    key.origin = (activity == SolutionActivity::Running && controller_.can_cancel_solution()
                        ? tr("上轮 #%1") : tr("方案 #%1")).arg(report->sequence);
                } else { key.origin = tr("独立流程"); }
                const auto& source = context_.selection;
                const auto capture = source.capture_generations.find(id.snapshot);
                if (capture != source.capture_generations.end() && capture->second != source.edit_generation) {
                    key.origin.prepend(tr("旧快照 · "));
                }
                key.origin += tr(" · 运行 %1 · 快照 %2").arg(id.run.value()).arg(id.snapshot.snapshot.value());
            }
            keys.push_back(std::move(key));
            readings.push_back({item.source, std::move(run)});
        }
        if (keys == requested_) { return; }
        requested_ = keys;
        // Keep one visible origin for a common run. Independent or mixed results retain their own labels.
        const bool shared = keys.size() > 1 && keys.front().identity &&
            std::ranges::all_of(keys, [&](const auto& k) {
                return k.identity == keys.front().identity && k.origin == keys.front().origin;
            });
        origin_->setText(shared ? keys.front().origin : QString{});
        // An activity change can relabel a completed frame without converting its pixels again.
        for (std::size_t i = 0; i < keys.size(); ++i) {
            auto& display = cells_[i];
            display.shared_origin = shared;
            if (display.displayed && display.displayed == keys[i].identity) {
                display.show_origin(keys[i].origin);
                readings[i].run.reset();
                keys[i].identity.reset();
                continue;
            }
            display.displayed.reset();
            display.cell->display({keys[i].identity ? tr("读取中") : keys[i].message});
            if (display.source.kind == Kind::Product) { display.cell->parentWidget()->setPalette(palette()); }
            if (display.source.kind == Kind::Judgement) { display.cell->setPalette(palette()); }
            display.cell->setToolTip(display.source.label);
            display.cell->setAccessibleDescription(keys[i].origin);
            display.detail->setText(keys[i].origin);
            display.detail->setVisible(!shared && !keys[i].origin.isEmpty());
            display.detail->setToolTip({});
        }
        if (converting_) { pending_ = true; return; }
        if (std::ranges::none_of(readings, [](const Reading& reading) { return reading.run.has_value(); })) { return; }
        converting_ = true;
        on_worker(this, [readings = std::move(readings)]() -> Result<std::vector<Visual>> {
            std::vector<Visual> values;
            for (const auto& reading : readings) {
                values.push_back(reading.run ? read_visual(reading.source, *reading.run) : Visual{});
            }
            return values;
        }, [this, keys = std::move(keys)](Result<std::vector<Visual>> result) {
            converting_ = false;
            const auto* failure = std::get_if<Diagnostic>(&result);
            if (failure) {
                set_runtime_ink(*status_, workspace_colors().error);
                status_->setText(run_diagnostic_text(*failure));
            }
            for (std::size_t i = 0; i < cells_.size(); ++i) {
                auto& display = cells_[i];
                if (!keys[i].identity || keys[i].identity != requested_[i].identity || display.displayed == keys[i].identity) { continue; }
                if (failure) { display.cell->display({tr("读取失败")}); continue; }
                auto& value = std::get<std::vector<Visual>>(result)[i];
                display.displayed = keys[i].identity;
                display.measurement = value.detail.isEmpty() ? QString{} : value.detail + u'\n';
                display.invocation = value.invocation ? tr(" · 调用 %1").arg(value.invocation->invocation.value()) : QString{};
                display.show_origin(requested_[i].origin);
                if ((display.source.kind == Kind::Judgement || display.source.kind == Kind::Product)
                    && (value.text == QStringLiteral("OK") || value.text == QStringLiteral("NG"))) {
                    const auto& scheme = workspace_colors();
                    const auto tone = value.text == QStringLiteral("OK") ? scheme.positive : scheme.negative;
                    if (display.source.kind == Kind::Product) {
                        auto colors = palette();
                        colors.setColor(QPalette::Base, tone);
                        colors.setColor(QPalette::Text, scheme.surface);
                        colors.setColor(QPalette::WindowText, scheme.surface);
                        display.cell->parentWidget()->setPalette(colors);
                    } else {
                        set_runtime_ink(*display.cell, tone);
                    }
                }
                display.cell->display(std::move(value));
            }
            if (std::exchange(pending_, false)) {
                requested_.clear();
                refresh();
            }
        });
    }
    RuntimeContext context_;
    RunController& controller_;
    ViewMode mode_;
    QLabel *status_{}, *activity_{}, *devices_{}, *origin_{};
    std::vector<Display> cells_;
    std::vector<DisplayKey> requested_;
    bool reading_devices_{};
    bool converting_{};
    bool pending_{};
};

// A selected control can span most of the canvas. Keep the selection boundary
// visible while preserving the text color of an unresolved binding.
class DesignerCellDelegate final : public QStyledItemDelegate {
public:
    using QStyledItemDelegate::QStyledItemDelegate;

    void paint(QPainter* painter, const QStyleOptionViewItem& option, const QModelIndex& index) const override
    {
        QStyledItemDelegate::paint(painter, option, index);
        if (option.state & QStyle::State_Selected) {
            painter->save();
            painter->setPen(QPen(option.palette.accent(), 2));
            painter->setBrush(Qt::NoBrush);
            painter->drawRect(option.rect.adjusted(1, 1, -1, -1));
            painter->restore();
        }
    }

protected:
    void initStyleOption(QStyleOptionViewItem* option, const QModelIndex& index) const override
    {
        QStyledItemDelegate::initStyleOption(option, index);
        if (option->state & QStyle::State_Selected) {
            option->palette.setColor(QPalette::Highlight, configuration_colors().highlight);
            option->palette.setColor(QPalette::HighlightedText, configuration_colors().highlightedText);
        }
        if (!index.data(Qt::DisplayRole).isValid()) { return; }
        option->backgroundBrush = option->palette.alternateBase();
        if (index.data(Qt::UserRole).toBool()) {
            option->palette.setColor(QPalette::Text, configuration_colors().negative);
            option->palette.setColor(QPalette::HighlightedText, configuration_colors().negative);
        }
    }
};

class DesignerGrid final : public QTableWidget {
public:
    DesignerGrid(QListWidget* palette, QWidget* parent) : QTableWidget(grid_size, grid_size, parent), palette_(palette)
    {
        setObjectName(QStringLiteral("runtimeCanvas"));
        setItemDelegate(new DesignerCellDelegate(this));
        setEditTriggers(QAbstractItemView::NoEditTriggers);
        setSelectionMode(QAbstractItemView::SingleSelection);
        setDragDropMode(QAbstractItemView::DropOnly);
        setAcceptDrops(true);
        horizontalHeader()->setSectionResizeMode(QHeaderView::Stretch);
        verticalHeader()->setSectionResizeMode(QHeaderView::Stretch);
        horizontalHeader()->hide();
        verticalHeader()->hide();
    }
    std::function<void(int, int)> dropped;
protected:
    void dragEnterEvent(QDragEnterEvent* event) override
    {
        if (event->source() == palette_) { event->acceptProposedAction(); }
    }
    void dragMoveEvent(QDragMoveEvent* event) override
    {
        if (event->source() == palette_) { event->acceptProposedAction(); }
    }
    void dropEvent(QDropEvent* event) override
    {
        if (event->source() != palette_) { return; }
        const auto index = indexAt(event->position().toPoint());
        if (!index.isValid()) { return; }
        event->setDropAction(Qt::CopyAction);
        event->accept();
        dropped(index.row(), index.column());
    }
private:
    QListWidget* palette_;
};

class Designer final : public QDialog {
public:
    Designer(RuntimeContext context, Layout layout, Channels channels, Command command,
        std::function<void(const QByteArray&)> save, std::function<void()> settings)
        : QDialog(&context.editor, Qt::Window), layout_(std::move(layout)), channels_(std::move(channels)),
          controller_(context.controller), save_(std::move(save))
    {
        setObjectName(QStringLiteral("runtimeDesignerWindow"));
        setPalette(configuration_palette());
        setAutoFillBackground(true);
        setWindowTitle(tr("运行界面设计"));
        setWindowModality(Qt::WindowModal);
        setAttribute(Qt::WA_DeleteOnClose);
        resize(1160, 680);
        auto* main = new QVBoxLayout(this);
        auto* top = new QHBoxLayout;
        auto* save_button = new QPushButton(workspace_icon(WorkspaceIcon::Save), tr("保存本机布局"), this);
        save_button->setObjectName(QStringLiteral("runtimeSave"));
        top->addWidget(save_button);
        auto* open = new QPushButton(tr("导入布局"), this);
        open->setObjectName(QStringLiteral("runtimeImport"));
        top->addWidget(open);
        undo_ = new QPushButton(tr("撤销"), this);
        undo_->setObjectName(QStringLiteral("runtimeUndo"));
        undo_->setShortcut(QKeySequence::Undo);
        undo_->setEnabled(false);
        top->addWidget(undo_);
        auto* templates = new QToolButton(this);
        templates->setText(tr("添加模板"));
        templates->setPopupMode(QToolButton::InstantPopup);
        auto* choices = new QMenu(templates);
        templates->setMenu(choices);
        choices->addAction(tr("单图检测"), this, [this] { add_template(false); })->setObjectName(QStringLiteral("runtimeTemplateSingle"));
        choices->addAction(tr("输入与结果对照"), this, [this] { add_template(true); });
        top->addWidget(templates);
        top->addStretch();
        auto* size = new QComboBox(this);
        size->addItem(tr("预览尺寸 · 默认"), QSize(1120, 700));
        size->addItem(QStringLiteral("1280 × 720"), QSize(1280, 720));
        size->addItem(QStringLiteral("1920 × 1080"), QSize(1920, 1080));
        top->addWidget(size);
        auto* preview = new QPushButton(workspace_icon(WorkspaceIcon::Runtime), tr("只读预览"), this);
        preview->setObjectName(QStringLiteral("runtimePreview"));
        top->addWidget(preview);
        auto* trial = new QPushButton(tr("试运行（真实执行）"), this);
        trial->setObjectName(QStringLiteral("runtimeTrial"));
        top->addWidget(trial);
        auto* output = new QPushButton(tr("导出布局"), this);
        top->addWidget(output);
        auto* menu = new QToolButton(this);
        menu->setText(tr("菜单"));
        menu->setPopupMode(QToolButton::InstantPopup);
        menu->setMenu(new QMenu(menu));
        auto* remove_pending = menu->menu()->addAction(tr("移除所有待绑定控件"), this, [this] {
            if (!controller_.can_design_runtime()) { return; }
            const auto unbound = [](const Item& item) { return !item.unresolved && item.needs_source(); };
            if (std::ranges::none_of(layout_.items, unbound)) { return; }
            checkpoint();
            std::erase_if(layout_.items, unbound);
            render();
            notice_->setText(tr("已移除待绑定控件，保留已有绑定和固定文本。可撤销。"));
        });
        remove_pending->setObjectName(QStringLiteral("runtimeRemovePending"));
        menu->menu()->addAction(tr("本机通信切换"), this, settings);
        top->addWidget(menu);
        main->addLayout(top);
        auto* split = new QSplitter(this);
        split->setChildrenCollapsible(false);
        main->addWidget(split, 1);

        auto* left = new QWidget(split);
        auto* tools = new QVBoxLayout(left);
        tools->addWidget(new QLabel(tr("控件"), left));
        palette_ = new QListWidget(left);
        palette_->setObjectName(QStringLiteral("runtimePalette"));
        palette_->setDragEnabled(true);
        palette_->setDefaultDropAction(Qt::CopyAction);
        palette_->addItems(names());
        palette_->setCurrentRow(0);
        tools->addWidget(palette_);
        auto* insert = new QPushButton(tr("添加控件"), left);
        insert->setObjectName(QStringLiteral("runtimeInsert"));
        tools->addWidget(insert);
        split->addWidget(left);

        auto* center = new QWidget(split);
        auto* canvas = new QVBoxLayout(center);
        auto* page_bar = new QHBoxLayout;
        page_ = new QComboBox(center);
        page_->setObjectName(QStringLiteral("runtimePage"));
        page_->setAccessibleName(tr("编辑区域"));
        page_bar->addWidget(page_, 1);
        auto* add_page = new QPushButton(tr("新增画布"), center);
        auto* remove_page = new QPushButton(tr("移除空白画布"), center);
        page_bar->addWidget(add_page);
        page_bar->addWidget(remove_page);
        canvas->addLayout(page_bar);
        repairs_ = new QComboBox(center);
        repairs_->setObjectName(QStringLiteral("runtimeMissingSources"));
        repairs_->setAccessibleName(tr("定位待绑定或失效的来源"));
        repairs_->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
        connect(repairs_, &QComboBox::activated, this, [this](int row) {
            const auto& item = layout_.items.at(repairs_->itemData(row).toInt());
            pages(item.page);
            render(item.rect.topLeft());
        });
        canvas->addWidget(repairs_);
        grid_ = new DesignerGrid(palette_, center);
        canvas->addWidget(grid_, 1);
        split->addWidget(center);

        auto* right = new QWidget(split);
        auto* form = new QFormLayout(right);
        form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
        form->addRow(new QLabel(tr("控件属性"), right));
        title_ = new QLineEdit(right);
        title_->setObjectName(QStringLiteral("runtimeCaption"));
        title_->setMaxLength(256);
        form->addRow(tr("标题"), title_);
        search_ = new QLineEdit(right);
        search_->setObjectName(QStringLiteral("runtimeSearch"));
        search_->setPlaceholderText(tr("流程、模块或输出名称"));
        search_->setClearButtonEnabled(true);
        form->addRow(tr("查找来源"), search_);
        source_ = new QComboBox(right);
        source_->setObjectName(QStringLiteral("runtimeSource"));
        source_->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
        source_->setMinimumContentsLength(12);
        form->addRow(tr("数据源或目标"), source_);
        path_ = new QLabel(right);
        path_->setTextFormat(Qt::PlainText);
        path_->setWordWrap(true);
        path_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
        form->addRow(path_);
        commands_ = new QComboBox(right);
        commands_->addItems({tr("单次和连续"), tr("仅单次"), tr("仅连续")});
        form->addRow(tr("控制方式"), commands_);
        const std::array labels{tr("列"), tr("行"), tr("宽度（格）"), tr("高度（格）")};
        for (std::size_t i = 0; i < pos_.size(); ++i) {
            pos_[i] = new QSpinBox(right);
            pos_[i]->setRange(1, grid_size);
            form->addRow(labels[i], pos_[i]);
        }
        auto* apply = new QPushButton(tr("应用位置和尺寸"), right);
        form->addRow(apply);
        auto* remove = new QPushButton(tr("删除控件"), right);
        form->addRow(remove);
        split->addWidget(right);
        split->setSizes({165, 660, 300});
        split->setStretchFactor(1, 1);
        notice_ = new QLabel(this);
        notice_->setObjectName(QStringLiteral("runtimeNotice"));
        notice_->setTextFormat(Qt::PlainText);
        notice_->setWordWrap(true);
        main->addWidget(notice_);
        connect(&controller_, &RunController::changed, this, [this, split, save_button, open, templates] {
            const auto idle = controller_.can_design_runtime();
            split->setEnabled(idle);
            save_button->setEnabled(idle);
            open->setEnabled(idle);
            templates->setEnabled(idle);
            undo_->setEnabled(idle && !history_.empty());
        });
        connect(save_button, &QPushButton::clicked, this, [this] { this->save(); });
        connect(preview, &QPushButton::clicked, this, [this, context, size] {
            auto* view = new RuntimeWindow(this, layout_, context, ViewMode::Preview);
            view->resize(size->currentData().toSize());
            view->show();
        });
        connect(trial, &QPushButton::clicked, this, [this, context, command] {
            if (!check_bindings(true)) { return; }
            auto* view = new RuntimeWindow(this, layout_, context, ViewMode::Trial, command, true);
            view->show();
        });
        connect(undo_, &QPushButton::clicked, this, [this] {
            if (history_.empty() || !controller_.can_design_runtime()) { return; }
            auto change = std::move(history_.back());
            history_.pop_back();
            layout_ = std::move(change.layout);
            dirty_ = layout_.encode() != saved_;
            undo_->setEnabled(!history_.empty());
            pages(change.page);
            render(change.pos);
        });
        connect(search_, &QLineEdit::textChanged, this, [this] { sources(); });
        connect(open, &QPushButton::clicked, this, [this] { transfer(false); });
        connect(output, &QPushButton::clicked, this, [this] { transfer(true); });
        connect(page_, &QComboBox::currentIndexChanged, this, [this] { render(); });
        connect(add_page, &QPushButton::clicked, this, [this] {
            if (layout_.pages >= max_pages) { notice_->setText(tr("最多支持 %1 个画布。").arg(max_pages)); return; }
            checkpoint();
            ++layout_.pages;
            pages(layout_.pages);
        });
        connect(remove_page, &QPushButton::clicked, this, [this] {
            const int current = page_->currentIndex();
            if (!current || layout_.pages <= 1 || std::ranges::any_of(layout_.items, [current](const Item& item) {
                    return item.page == current;
                })) { notice_->setText(tr("只能移除空白画布，且至少保留一个画布。")); return; }
            checkpoint();
            for (auto& item : layout_.items) { if (item.page > current) { --item.page; } }
            --layout_.pages;
            pages(std::min(current, layout_.pages));
        });
        grid_->dropped = [this](int row, int column) { insert_at(row, column); };
        connect(insert, &QPushButton::clicked, this, [this] { insert_at(-1, -1); });
        connect(palette_, &QListWidget::itemActivated, this, [this] { insert_at(-1, -1); });
        connect(grid_, &QTableWidget::currentCellChanged, this, [this](int row, int column) { select(row, column); });
        connect(title_, &QLineEdit::textEdited, this, [this](const QString& text) {
            if (auto* item = current()) { checkpoint(true); item->title = text; update_cell(*item); }
        });
        connect(title_, &QLineEdit::editingFinished, this, [this] { editing_title_ = false; });
        connect(source_, &QComboBox::activated, this, [this] {
            if (auto* item = current()) {
                const auto index = source_->currentData().toInt();
                if (index == -2 || source_->currentIndex() < 0) { return; }
                checkpoint();
                item->unresolved.reset();
                item->channel = index < 0 ? std::optional<Channel>{} : channels_.at(index);
                if (item->channel && item->caption() == item->channel->caption) { title_->clear(); }
                title_->setPlaceholderText(item->caption());
                sources();
                show_hint();
                update_cell(*item);
            }
        });
        connect(commands_, &QComboBox::activated, this, [this](int index) {
            if (auto* item = current()) { checkpoint(); item->commands = index; }
        });
        connect(apply, &QPushButton::clicked, this, [this] {
            if (auto* item = current()) {
                const QRect rect(pos_[0]->value() - 1, pos_[1]->value() - 1, pos_[2]->value(), pos_[3]->value());
                if (!layout_.free(item->page, rect, selected_)) {
                    notice_->setText(tr("位置超出区域或与现有控件重叠。"));
                    return;
                }
                checkpoint();
                item->rect = rect;
                render(rect.topLeft());
            }
        });
        connect(remove, &QPushButton::clicked, this, [this] {
            if (!current()) { return; }
            checkpoint();
            layout_.items.erase(layout_.items.begin() + selected_);
            render();
        });
        connect(this, &QDialog::finished, this, [this] { setObjectName(QString{}); });
        saved_ = layout_.encode();
        pages(1);
        check_bindings(true);
    }

    QByteArray encoded_layout() const { return layout_.encode(); }
    void discard() { dirty_ = false; reject(); }
protected:
    void done(int status) override
    {
        if (dirty_) {
            const auto answer = QMessageBox::question(this, tr("运行界面设计"), tr("保存布局更改吗？"),
                QMessageBox::Save | QMessageBox::Discard | QMessageBox::Cancel);
            if (answer == QMessageBox::Cancel) { return; }
            if (answer == QMessageBox::Save && !save()) { return; }
        }
        QDialog::done(status);
    }

private:
    void checkpoint(bool title = false)
    {
        if (editing_title_ && title) { return; }
        editing_title_ = title;
        if (history_.size() == 40) { history_.erase(history_.begin()); }
        history_.push_back({layout_, page_->currentIndex(), {grid_->currentColumn(), grid_->currentRow()}});
        undo_->setEnabled(true);
        dirty_ = true;
    }

    bool check_bindings(bool require_complete)
    {
        for (const auto& item : layout_.items) {
            if (!item.unresolved && !(require_complete && item.needs_source())) { continue; }
            pages(item.page);
            render(item.rect.topLeft());
            notice_->setText(tr("%1 个控件需处理。%2 第 %3 行第 %4 列「%5」%6。请绑定或删除后再试运行。")
                .arg(layout_.missing_sources()).arg(page_->currentText()).arg(item.rect.y() + 1).arg(item.rect.x() + 1)
                .arg(item.caption(), item.unresolved ? tr("来源失效") : tr("待绑定")));
            source_->setFocus();
            return false;
        }
        return true;
    }

    void add_template(bool compare)
    {
        const bool append = std::ranges::any_of(layout_.items, [](const Item& item) { return item.page > 0; });
        if (append && layout_.pages >= max_pages) { notice_->setText(tr("画布已满，最多 %1 个。").arg(max_pages)); return; }
        checkpoint();
        const int page = append ? ++layout_.pages : 1;
        auto add = [&](Kind kind, QRect rect) {
            layout_.items.push_back({kind, names().at(static_cast<int>(kind)), page, rect, {}});
        };
        if (compare) {
            add(Kind::Image, {0, 0, 3, 4});
            add(Kind::Image, {3, 0, 3, 4});
            add(Kind::Judgement, {0, 4, 2, 2});
            add(Kind::Number, {2, 4, 2, 2});
            add(Kind::Execution, {4, 4, 2, 2});
        } else {
            add(Kind::Image, {0, 0, 4, 6});
            add(Kind::Judgement, {4, 0, 2, 2});
            add(Kind::Number, {4, 2, 2, 2});
            add(Kind::Execution, {4, 4, 2, 2});
        }
        if (layout_.free(0, {0, 0, 3, 1}) && std::ranges::none_of(layout_.items,
                [](const Item& item) { return item.kind == Kind::Control; })) {
            layout_.items.push_back({Kind::Control, {}, 0, {0, 0, 3, 1}, channels_.front()});
        }
        pages(page);
    }

    bool save()
    {
        if (!controller_.can_design_runtime()) {
            notice_->setText(tr("请先停止运行。"));
            return false;
        }
        if (!check_bindings(false)) { return false; }
        saved_ = layout_.encode();
        save_(saved_);
        dirty_ = false;
        const int missing = layout_.missing_sources();
        notice_->setText(missing ? tr("已保存本机草稿。%1 个控件待绑定，完成后才能试运行或导出。").arg(missing)
                                 : tr("已按方案标识保存到当前用户的布局设置，换机请导出布局。"));
        return true;
    }

    void pages(int selected)
    {
        const QSignalBlocker blocked(page_);
        page_->clear();
        page_->addItem(tr("固定栏"));
        for (int i = 1; i <= layout_.pages; ++i) { page_->addItem(tr("画布 %1").arg(i)); }
        page_->setCurrentIndex(selected);
        render();
    }

    void transfer(bool writing)
    {
        if (writing && !check_bindings(true)) { return; }
        if (!writing && dirty_ && QMessageBox::question(this, tr("导入布局"), tr("替换当前未保存的布局吗？")) != QMessageBox::Yes) { return; }
        const auto path = writing ? QFileDialog::getSaveFileName(this, tr("导出布局"), "runtime.json", tr("运行布局 (*.json)"))
                                  : QFileDialog::getOpenFileName(this, tr("导入布局"), {}, tr("运行布局 (*.json)"));
        if (path.isEmpty()) { return; }
        const auto bytes = layout_.encode();
        setEnabled(false);
        on_worker(this, [path, writing, bytes]() -> Result<QByteArray> {
            if (writing) {
                QSaveFile file(path);
                if (file.open(QIODevice::WriteOnly) && file.write(bytes) == bytes.size() && file.commit()) { return QByteArray{}; }
            } else {
                QFile file(path);
                if (file.open(QIODevice::ReadOnly) && file.size() > 0 && file.size() <= 1024 * 1024) {
                    auto result = file.readAll();
                    if (result.size() == file.size()) { return result; }
                }
            }
            return Diagnostic{ErrorCode::SolutionIoFailure, Severity::Error, {}, "布局文件读写失败或文件大小无效。"};
        }, [this, writing](Result<QByteArray> result) {
            setEnabled(true);
            if (const auto* error = std::get_if<Diagnostic>(&result)) { notice_->setText(run_diagnostic_text(*error)); return; }
            if (writing) { notice_->setText(tr("已导出运行布局。")); return; }
            auto loaded = decode_layout(std::get<QByteArray>(result), channels_);
            if (!loaded) { notice_->setText(tr("布局格式、控件位置或数据源无效，保留当前布局。")); return; }
            checkpoint();
            layout_ = std::move(*loaded);
            pages(1);
            check_bindings(true);
        });
    }

    void insert_at(int row, int column)
    {
        if (palette_->currentRow() < 0) { return; }
        const auto kind = static_cast<Kind>(palette_->currentRow());
        const int page = page_->currentIndex();
        const auto add = [&](QRect rect) {
            if (!layout_.free(page, rect)) { return false; }
            Item item{kind, names().at(static_cast<int>(kind)), page, rect, {}};
            if (kind == Kind::Control) { item.channel = channels_.front(); }
            checkpoint();
            layout_.items.push_back(std::move(item));
            render(rect.topLeft());
            return true;
        };
        const int height = page && kind == Kind::Image ? 3 : 1;
        if (row >= 0) {
            if (add({column, row, 2, height}) || add({column, row, 1, 1})) { return; }
        } else {
            for (int width : {2,1}) {
                for (int y = 0; y < (page ? grid_size : 1); ++y) {
                    for (int x = 0; x < grid_size; ++x) {
                        if (add({x, y, width, width == 2 ? height : 1})) { return; }
                    }
                }
            }
        }
        notice_->setText(tr("此处没有可用空间。"));
    }

    void update_cell(const Item& item)
    {
        auto* cell = grid_->item(item.rect.top(), item.rect.left());
        if (!cell) { return; }
        const auto label = item.channel ? item.channel->label : names().at(static_cast<int>(item.kind));
        const auto line = item.unresolved ? tr("来源失效") : item.needs_source() ? tr("待绑定") : label;
        cell->setText(item.caption() + QStringLiteral("\n") + line);
        cell->setData(Qt::UserRole, item.unresolved.has_value());
        cell->setToolTip(label);
    }

    void render(QPoint pos = {})
    {
        const QSignalBlocker blocked(grid_);
        grid_->clearSpans();
        grid_->clearContents();
        grid_->setRowCount(page_->currentIndex() ? grid_size : 1);
        for (const auto& item : layout_.items) {
            if (item.page != page_->currentIndex()) { continue; }
            const auto& r = item.rect;
            auto* cell = new QTableWidgetItem;
            cell->setTextAlignment(Qt::AlignCenter);
            grid_->setItem(r.top(), r.left(), cell);
            if (r.width() > 1 || r.height() > 1) { grid_->setSpan(r.top(), r.left(), r.height(), r.width()); }
            update_cell(item);
        }
        grid_->setCurrentCell(pos.y(), pos.x());
        select(pos.y(), pos.x());
        show_hint();
    }

    void show_hint()
    {
        repairs_->clear();
        for (std::size_t i = 0; i < layout_.items.size(); ++i) {
            const auto& item = layout_.items[i];
            if (!item.needs_source()) { continue; }
            const auto page = item.page ? tr("画布 %1").arg(item.page) : tr("固定栏");
            repairs_->addItem(tr("%1 · %2 · 第 %3 行第 %4 列 · %5").arg(item.unresolved ? tr("失效") : tr("待绑定"), page).arg(item.rect.y() + 1)
                .arg(item.rect.x() + 1).arg(item.caption()), static_cast<int>(i));
            if (static_cast<int>(i) == selected_) { repairs_->setCurrentIndex(repairs_->count() - 1); }
        }
        repairs_->setVisible(repairs_->count() > 0);
        const auto count = repairs_->count();
        notice_->setText(count ? tr("有 %1 个控件待绑定。选中控件后，在右侧查找并选择来源。").arg(count)
            : tr("从左侧拖入控件或双击添加，在右侧设置数据源及占用的网格。"));
    }

    Item* current() { return selected_ < 0 ? nullptr : &layout_.items.at(selected_); }
    void select(int row, int column)
    {
        selected_ = -1;
        for (std::size_t i = 0; i < layout_.items.size(); ++i) {
            const auto& item = layout_.items[i];
            if (item.page == page_->currentIndex() && item.rect.contains(column, row)) { selected_ = static_cast<int>(i); break; }
        }
        const auto* item = current();
        title_->parentWidget()->setEnabled(item != nullptr);
        editing_title_ = false;
        const bool automatic = item && item->channel && item->caption() == item->channel->caption;
        title_->setText(item && !automatic ? item->title : QString{});
        title_->setPlaceholderText(item ? item->caption() : QString{});
        { const QSignalBlocker blocked(search_); search_->clear(); }
        sources();
        if (!item) { return; }
        commands_->setEnabled(item->kind == Kind::Control);
        commands_->setCurrentIndex(item->commands);
        pos_[0]->setValue(item->rect.left()+1);
        pos_[1]->setValue(item->rect.top()+1);
        pos_[2]->setValue(item->rect.width());
        pos_[3]->setValue(item->rect.height());
    }

    void sources()
    {
        const auto* item = current();
        source_->clear();
        path_->clear();
        if (!item) { return; }
        int selected = -1;
        if (item->unresolved) {
            source_->addItem(tr("来源失效 · 重新绑定"), -2);
            selected = 0;
        } else if (item->kind != Kind::Control) {
            source_->addItem(item->kind == Kind::Text ? tr("固定文本") : tr("未绑定"), -1);
            if (!item->channel) { selected = 0; }
        }
        for (std::size_t i = 0; i < channels_.size(); ++i) {
            const auto& channel = channels_[i];
            if (channel.kind != item->kind || !channel.label.contains(search_->text().trimmed(), Qt::CaseInsensitive)) { continue; }
            source_->addItem(channel.label, static_cast<int>(i));
            if (item->channel && item->channel->key() == channel.key()) { selected = source_->count() - 1; }
        }
        source_->setCurrentIndex(selected);
        const auto path = item->unresolved ? tr("原来源失效 · %1").arg(QString::fromUtf8(QJsonDocument(*item->unresolved).toJson(QJsonDocument::Compact)))
            : item->channel ? item->channel->label + (item->channel->unit.isEmpty() ? QString{} : tr(" · 单位 %1").arg(item->channel->unit))
            : item->kind == Kind::Product ? tr("需将判定映射为流程公开输出，再指定整件判定。")
            : item->kind == Kind::Judgement ? tr("仅支持检测判定或条件结果。执行状态单独显示。") : source_->currentText();
        path_->setText(path);
        source_->setToolTip(path);
    }

    struct Change { Layout layout; int page; QPoint pos; };
    std::vector<Change> history_;
    QByteArray saved_;
    bool editing_title_{};
    QLineEdit* search_{};
    QLabel* path_{};
    QPushButton* undo_{};
    Layout layout_;
    Channels channels_;
    RunController& controller_;
    std::function<void(const QByteArray&)> save_;
    bool dirty_{};
    int selected_{-1};
    QListWidget* palette_{};
    DesignerGrid* grid_{};
    QComboBox *page_{}, *source_{}, *commands_{}, *repairs_{};
    QLineEdit* title_{};
    std::array<QSpinBox*, 4> pos_{};
    QLabel* notice_{};
};

Command runtime_command(EditorWindow& editor, RunController& controller, SolutionRunActions actions,
    std::function<RunDocument()> document)
{
    return [&editor, &controller, actions, document](QWidget* owner, const Channel& channel, bool repeat) {
        const auto& draft = editor.draft();
        if (!channel.flow) {
            if (!draft.graph) {
                QMessageBox::information(owner, QObject::tr("运行方案"), QObject::tr("请先在编辑界面设置方案入口与映射。"));
                return;
            }
            (repeat ? actions.continuous : actions.start)->trigger();
            return;
        }
        const auto id = *channel.flow;
        const auto* flow = find_workflow(draft, id);
        if (!flow || !flow->enabled) {
            QMessageBox::information(owner, QObject::tr("运行流程"), QObject::tr("目标流程不存在或已禁用。"));
            return;
        }
        if (repeat) {
            if (controller.can_stop_trigger(id)) { controller.stop_trigger(id, TriggerStopMode::Drain); }
            else if (controller.can_arm_trigger(*flow)) { controller.arm_trigger(draft, document(), id); }
            else { QMessageBox::information(owner, QObject::tr("连续运行"), QObject::tr("请先在流程属性中配置触发源。")); }
            return;
        }
        if (!controller.can_submit(*flow)) { return; }
        const auto snapshot = draft;
        auto source = document();
        auto values = choose_run_inputs(owner, snapshot, find_workflow(snapshot, id)->interface.inputs, false);
        if (!values || source.edit_generation != document().edit_generation || editor.draft().id != snapshot.id) { return; }
        const auto trigger = std::get<SchemaId>(SchemaIdFactory::parse<SchemaId>("visionpro.runtime.workflow"));
        controller.start(snapshot, std::move(source),
            {WorkflowTarget{id}, std::move(values->values), {TriggerKind::Manual, trigger}}, std::move(values->images));
    };
}

bool activate_existing(EditorWindow& window, const QString& name)
{
    if (auto* dialog = window.findChild<QDialog*>(name, Qt::FindDirectChildrenOnly)) {
        dialog->showNormal();
        dialog->raise();
        dialog->activateWindow();
        return true;
    }
    return false;
}
} // namespace

void EditorWindow::connect_runtime_report()
{
    // Layouts are local. Capture the accepted series' bindings, including an unsaved trial,
    // without putting presentation settings in the workflow snapshot.
    connect(run_controller_, &RunController::solution_started, this, [this](SolutionId id) {
        auto* designer = findChild<QDialog*>(QStringLiteral("runtimeDesignerWindow"), Qt::FindDirectChildrenOnly);
        if (designer && designer->findChild<QDialog*>(QStringLiteral("runtimeTrialWindow"))) {
            report_layout_ = static_cast<Designer*>(designer)->encoded_layout();
        } else {
            report_layout_ = stored_layout(runtime_layouts_, layout_settings_, id);
        }
    });
    connect(solution_actions_.report, &QAction::triggered, this, [this] {
        const auto& report = run_controller_->solution_report();
        if (!report) { return; }
        std::optional<Layout> layout;
        if (!report->runs.empty()) {
            const auto& snapshot = report->runs.front().request().snapshot().solution();
            layout = decode_layout(report_layout_, runtime_channels(snapshot, registry_));
        }
        show_solution_report(this, *report, layout ? &*layout : nullptr);
    });
}

void EditorWindow::show_runtime_designer()
{
    if (activate_existing(*this, QStringLiteral("runtimeDesignerWindow"))) { return; }
    if (!writable() || busy_ || !run_controller_->can_design_runtime()) { show_status(tr("请先停止运行，再设计运行界面。")); return; }
    const auto id = draft().id;
    auto channels = runtime_channels(draft(), registry_);
    auto layout = decode_layout(stored_layout(runtime_layouts_, layout_settings_, id), channels);
    if (!layout) {
        if (QMessageBox::question(this, tr("运行界面设计"),
            tr("保存的布局版本或绑定无效。要从空白布局开始吗？仅在保存时替换旧布局。")) != QMessageBox::Yes) { return; }
        layout = Layout{};
    }
    auto command = runtime_command(*this, *run_controller_, solution_actions_, [this] {
        return RunDocument{source_, directory_, roots_, workspace_image_selection_->edit_generation};
    });
    auto* designer = new Designer({*this, *run_controller_, *workspace_image_selection_}, std::move(*layout), std::move(channels), std::move(command),
        [this, id](const QByteArray& bytes) {
            runtime_layouts_[id] = bytes;
            if (layout_settings_) { layout_settings_->setValue(setting_key(id), bytes); }
        }, [this] { show_switch_settings(); });
    designer->show();
}

bool EditorWindow::runtime_layout_valid(const Solution& solution) const
{
    const auto bytes = stored_layout(runtime_layouts_, layout_settings_, solution.id);
    const auto layout = decode_layout(bytes, runtime_channels(solution, registry_));
    return layout && !layout->missing_sources();
}

bool EditorWindow::runtime_layout_uses_workflow(WorkflowId id) const
{
    // Decode without resolving channels. Even a temporarily missing port retains its workflow.
    const auto key = QString::fromStdString(id.to_string());
    const auto uses = [&](const QByteArray& bytes) {
        const auto layout = decode_layout(bytes, {});
        return layout && std::ranges::any_of(layout->items, [&](const Item& item) {
            return item.unresolved && item.unresolved->value("workflow").toString() == key;
        });
    };
    if (uses(stored_layout(runtime_layouts_, layout_settings_, draft().id))) { return true; }
    auto* designer = findChild<QDialog*>(QStringLiteral("runtimeDesignerWindow"), Qt::FindDirectChildrenOnly);
    return designer && uses(static_cast<Designer*>(designer)->encoded_layout());
}

void EditorWindow::show_runtime_mode()
{
    if (activate_existing(*this, QStringLiteral("runtimeWindow"))) { return; }
    const auto& solution = draft();
    const auto layout = decode_layout(stored_layout(runtime_layouts_, layout_settings_, solution.id),
        runtime_channels(solution, registry_));
    if (!layout || layout->needs_repair()) { report_error(tr("运行布局或来源失效，请在运行界面设计中修复。")); return; }
    auto command = runtime_command(*this, *run_controller_, solution_actions_, [this] {
        return RunDocument{source_, directory_, roots_, workspace_image_selection_->edit_generation};
    });
    auto* view = new RuntimeWindow(this, *layout, {*this, *run_controller_, *workspace_image_selection_},
        ViewMode::Live, std::move(command), writable());
    view->setWindowTitle(tr("运行模式 · %1").arg(QString::fromStdString(solution.name)));
    connect(view, &QDialog::finished, this, [this](int result) {
        set_switch_runtime(false);
        if (result == RuntimeWindow::OpenDesigner) { QTimer::singleShot(0, this, &EditorWindow::show_runtime_designer); }
        if (isVisible()) { activateWindow(); }
    });
    view->show();
    set_switch_runtime(!layout->missing_sources());
}

void EditorWindow::close_runtime_windows()
{
    if (auto* view = findChild<QDialog*>(QStringLiteral("runtimeWindow"), Qt::FindDirectChildrenOnly)) { view->reject(); }
    if (auto* designer = findChild<QDialog*>(QStringLiteral("runtimeDesignerWindow"), Qt::FindDirectChildrenOnly)) {
        static_cast<Designer*>(designer)->discard();
    }
}

} // namespace visionpro::ui
