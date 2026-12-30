#pragma once

#include <visionpro/workflow/run_handle.hpp>

#include <QWidget>
#include <array>

class QComboBox;
class QLabel;
class QPlainTextEdit;
class QPushButton;
class QTreeWidget;

namespace visionpro::workflow { struct SolutionRunReport; }

namespace visionpro::ui {

QString shared_value_text(const core::DataValue& value);
QString shared_value_text(const core::ConfigValue& value);
QString run_diagnostic_text(const core::Diagnostic& diagnostic);
QString run_diagnostic_hint(const core::Diagnostic& item, const workflow::Solution* snapshot = nullptr);
QString run_source_text(const workflow::SourceTrace& source);
QString run_source_label(const workflow::SourceTrace& source, const workflow::Workflow* flow);
QString execution_status_text(workflow::ExecutionStatus status);
QString execution_status_text(workflow::ExecutionStatus status, const std::optional<workflow::WorkflowStop>& cause);
QString workflow_status_text(const workflow::RunProgress& progress);
QString solution_status_text(const workflow::SolutionRunReport& report);
QString run_kind_text(const workflow::RunRequest& request);
struct RunStatusText { QString state, summary; };
RunStatusText run_status_text(const workflow::RunRequest& request, const workflow::RunProgress& progress);
QString node_execution_text(const workflow::RunNodeProgress& call);
QString condition_branch_result_text(const workflow::NodeResult& result);
QString integer_branch_result_text(const workflow::NodeResult& result, const workflow::Workflow& flow,
    const workflow::Node& branch, bool include_ids = true);

class RunPanel final : public QWidget {
    Q_OBJECT

public:
    explicit RunPanel(QWidget* parent = nullptr);

    void update_runs(std::span<const workflow::RunHandle> runs, std::uint64_t dropped);
    void set_camera_status(const QString& status);
    void set_cancel_enabled(bool enabled);
    void inspect_call(const workflow::RunHandle& run, const std::optional<core::InvocationKey>& invocation);
    void clear();
    void suspend();

    [[nodiscard]] std::optional<workflow::RunHandle> selected_run() const;
    [[nodiscard]] std::optional<core::InvocationKey> selected_invocation() const;
    [[nodiscard]] std::optional<std::int64_t> selected_iteration_index() const;
    [[nodiscard]] QString selected_scope_path() const;
    [[nodiscard]] std::optional<core::OutputId> selected_output() const;

signals:
    void image_requested();
    void review_call_requested();
    void cancel_requested();
    void selected_run_changed();

private:
    void rebuild_history();
    void select_history(int row);
    void refresh_run();
    void refresh_call();
    void refresh_output_buttons();
    void reset_display();
    void show_details(const QString& text);
    void show_refresh_failure();
    const workflow::RunNodeProgress* selected_node() const;

    QComboBox* history_{};
    QPushButton* cancel_{};
    QLabel* identity_{};
    QLabel* status_{};
    QLabel* completion_{};
    QLabel* cleanup_{};
    QLabel* notifications_{};
    QLabel* camera_{};
    struct IssueGroup {
        QPushButton* locate{};
        QString label;
        std::vector<int> rows;
    };
    std::array<IssueGroup, 3> issues_;
    QTreeWidget* nodes_{};
    QLabel* subject_{};
    QLabel* finding_{};
    QPushButton* review_{};
    QPushButton* details_toggle_{};
    QLabel* judgement_{};
    QComboBox* outputs_{};
    QPushButton* show_image_{};
    QPushButton* show_bytes_{};
    QPlainTextEdit* details_{};

    std::vector<workflow::RunHandle> runs_;
    std::optional<workflow::RunHandle> pinned_run_;
    std::optional<workflow::RunIdentity> displayed_run_;
    std::optional<workflow::RunProgress> progress_;
    std::optional<workflow::NodeResult> displayed_result_;
    QString details_text_;
    bool history_dirty_{};
};

} // namespace visionpro::ui
