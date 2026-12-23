#pragma once

#include <visionpro/workflow/run_handle.hpp>

#include <QPointer>
#include <QStringList>
#include <QWidget>

#include <map>
#include <set>
#include <tuple>

class QCheckBox;
class QLabel;
class QTreeWidget;
class QTreeWidgetItem;

namespace visionpro::ui {

class RunController;

class ModuleHistoryPanel final : public QWidget {
    Q_OBJECT

public:
    struct QueueObservation {
        core::SolutionId solution;
        workflow::SnapshotIdentity observed;
        core::UpdateOrigin producer;
        std::uint64_t sequence;
        QString correlation, timestamp, payload;
    };
    using QueueHistory = std::map<core::QueueId, std::vector<QueueObservation>>;
    explicit ModuleHistoryPanel(QWidget* parent = nullptr);
    void set_run_controller(RunController* controller);
    void clear();
    void clear_records();
    void save_records(const QString& path, QueueHistory queues = {});
    void set_selection(const workflow::Workflow* workflow, const workflow::Node* node);
    void update_runs(std::span<const workflow::RunHandle> runs);
    void browse_run(const workflow::RunHandle& run);
    bool browse_invocation(const workflow::RunIdentity& run, const core::InvocationKey& invocation);
    void set_following(bool follow);
    void set_details_visible(bool visible);
    [[nodiscard]] bool details_visible() const { return !heading_->isHidden(); }
    [[nodiscard]] std::span<const workflow::RunHandle> retained_runs() const { return retained_; }
    [[nodiscard]] bool record_visible(const workflow::RunIdentity& run, const workflow::RunNodeProgress& call) const;

    [[nodiscard]] std::optional<workflow::RunHandle> selected_run() const { return selected_run_; }
    [[nodiscard]] std::optional<workflow::RunHandle> run_for(const workflow::NodeTarget& target) const;
    [[nodiscard]] std::optional<core::InvocationKey> selected_invocation() const { return selected_call_; }
    [[nodiscard]] std::optional<core::ExecutionScopeId> selected_scope() const;
    [[nodiscard]] QString current_result() const;
    [[nodiscard]] const QString& statistics_text() const { return statistics_; }
    [[nodiscard]] const QString& statistics_details() const { return details_; }
    [[nodiscard]] const QString& selection_message() const { return message_; }
    [[nodiscard]] bool following_latest() const { return !pinned_run_ && !retired_; }

signals:
    void selection_changed();
    void browse_requested();
    void condition_requested(core::WorkflowId flow, core::NodeId node, QString condition_id);
    void records_saved(QString path, qsizetype count);

private:
    bool eventFilter(QObject* watched, QEvent* event) override;
    struct Row {
        std::optional<core::ExecutionScopeId> scope;
        std::optional<core::InvocationKey> invocation;
        bool published{};
        QStringList cells;
        QString tooltip;
        QString algorithm_time;
        QString summary_tooltip;
    };
    struct RunSummary {
        bool complete{};
        bool branch{};
        QString flow_name;
        QString node_name;
        QString run_statistics;
        QString dispatch_count;
        QString diagnostic;
        std::vector<Row> rows;
    };
    struct RowAddress {
        workflow::RunIdentity run;
        std::optional<core::ExecutionScopeId> scope;
        std::optional<core::InvocationKey> invocation;
        bool operator==(const RowAddress&) const = default;
    };
    RunSummary summarize(const workflow::RunHandle& run) const;
    std::optional<workflow::RunHandle> latest_run(core::WorkflowId workflow, std::optional<core::NodeId> node) const;
    void refresh();
    void pin_item(QTreeWidgetItem* item);
    void populate_conditions(QTreeWidgetItem* item);

    QWidget* heading_{};
    QLabel* module_{};
    QLabel* round_{};
    QCheckBox* follow_{};
    QTreeWidget* table_{};
    std::optional<core::WorkflowId> workflow_;
    std::optional<core::NodeId> node_;
    QString node_name_;
    bool image_source_{};
    bool blob_{};
    bool condition_{};
    QPointer<RunController> controller_;
    std::vector<workflow::RunHandle> retained_;
    std::set<workflow::RunIdentity> cleared_;
    using ClearedCall = std::tuple<core::NodeId, std::optional<core::ExecutionScopeId>, std::optional<core::InvocationKey>>;
    std::map<workflow::RunIdentity, std::set<ClearedCall>> cleared_calls_;
    std::optional<workflow::RunIdentity> retired_;
    std::optional<workflow::RunHandle> pinned_run_;
    std::optional<RowAddress> pinned_row_;
    std::vector<RowAddress> addresses_;
    std::map<workflow::RunIdentity, RunSummary> summaries_;
    std::optional<workflow::RunHandle> selected_run_;
    std::optional<core::InvocationKey> selected_call_;
    QStringList selected_cells_;
    bool selected_branch_{};
    QString statistics_;
    QString details_;
    QString message_;
};

} // namespace visionpro::ui
