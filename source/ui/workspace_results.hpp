#pragma once

#include "module_history_panel.hpp"

#include <visionpro/core/tool_registry.hpp>
#include <visionpro/workflow/run_handle.hpp>

#include <QObject>
#include <QPointer>
#include <QStringList>
#include <map>

class QComboBox;
class QToolButton;
class QDialog;
class QDockWidget;
class QLabel;
class QPlainTextEdit;
class QPushButton;
class QMenu;
class QTabBar;
class QStackedWidget;
class QSpinBox;
class QTimer;
class QTableView;
class QTreeWidget;

namespace visionpro::ui {

class BlobResultModel;
class ConditionResultModel;
class FormattingTextView;
class ImagePanel;
class ImageComparison;
class RunController;
class CameraCommonForm;
class CameraTuning;

// All result pages use the run selected by the history panel.
class WorkspaceResults final : public QObject {
    Q_OBJECT
public:
    WorkspaceResults(QDockWidget& upper, QDockWidget& lower, ImagePanel& image, ModuleHistoryPanel& history);
    QTabBar* image_tabs() const { return image_tabs_; }
    QTabBar* result_tabs() const { return result_tabs_; }
    using ResourceSubject = std::variant<std::monostate, core::ResourceId, core::QueueId>;
    void set_resource(RunController* controller, ResourceSubject subject = {});
    void set_camera_tuning(CameraTuning*);
    const ResourceSubject& resource_subject() const noexcept { return resource_; }
    void set_flow_inspection(bool enabled);
    void clear_records();
    void reset_document();
    void update(const workflow::Solution& draft, const workflow::Workflow* draft_flow, const workflow::Node* draft_node,
        const core::ToolRegistry& registry, std::uint64_t edit_generation, const QString& context, bool editable);
signals:
    void view_changed();
    void source_preview_requested(const core::OutputId& output);
    void source_variable_requested(core::WorkflowId flow, core::NodeId node, core::OutputId output, QString field_name,
        bool unlink_only = false);
    void condition_requested(core::WorkflowId flow, core::NodeId node, QString condition_id);

private:
    using Port = std::pair<core::NodeId, core::OutputId>;
    void update_resource(const workflow::Solution& draft, std::uint64_t edit_generation, bool editable);
    void show_queue_selection();
    void show_pages(bool flow, QString current_label);
    void show_flow_outputs(const workflow::Workflow* flow, const std::optional<workflow::RunHandle>& run,
        const workflow::Solution& layout, const core::ToolRegistry& registry, std::uint64_t generation);
    bool eventFilter(QObject* watched, QEvent* event) override;
    void update_flow_image(const workflow::Workflow* flow, const core::ToolRegistry& registry,
        const std::optional<workflow::RunHandle>& run, std::uint64_t edit_generation, const workflow::Solution& layout,
        const std::optional<core::InvocationKey>& overlay);
    void update_outputs(const workflow::Node* node, const core::ToolDescriptor* tool,
        const std::optional<workflow::RunHandle>& run, const QString& message,
        const workflow::Solution& draft, std::uint64_t edit_generation, bool editable);

    ModuleHistoryPanel& history_;
    QTabBar* image_tabs_;
    QTabBar* result_tabs_;
    QStackedWidget* top_;
    QStackedWidget* pages_;
    bool inspect_flow_{};
    QPointer<RunController> controller_;
    ResourceSubject resource_;
    QTimer* resource_timer_;
    std::uint64_t resource_generation_{};
    bool resource_reading_{};
    QTreeWidget* resource_table_;
    QTreeWidget* resource_history_;
    QSpinBox* resource_page_;
    QString queue_name_;
    QString missing_queue_message_, missing_history_message_;
    ImagePanel* camera_image_;
    std::map<core::QueueId, std::uint64_t> queue_last_seen_;
    std::optional<core::SolutionSessionId> queue_session_;
    ModuleHistoryPanel::QueueHistory queue_history_;
    std::optional<workflow::ResultIdentity> camera_frame_;
    QLabel* resource_status_;
    CameraCommonForm* camera_form_;
    QString camera_error_;
    std::uint64_t camera_edit_generation_{};
    QLabel* branch_detail_;
    QDockWidget* lower_;
    QMenu* records_menu_;
    std::optional<workflow::RunIdentity> rendered_flow_;
    std::optional<core::ExecutionScopeId> flow_output_scope_;
    bool flow_output_live_{};
    QLabel* context_;
    QWidget* browse_bar_;
    QLabel* browse_label_;
    QPushButton* resume_latest_;
    QLabel* current_;
    QWidget* blob_controls_;
    QToolButton* blob_fields_;
    BlobResultModel* blob_model_;
    ConditionResultModel* condition_model_;
    QTableView* condition_table_;
    FormattingTextView* formatting_text_;
    QPlainTextEdit* formatting_details_;
    std::optional<workflow::ResultIdentity> formatting_call_;
    QLabel* help_;
    bool condition_outputs_{};
    QLabel* output_origin_;
    QTreeWidget* outputs_;
    QMenu* camera_variable_menu_;
    QWidget* output_reference_;
    QLabel* reference_{};
    bool source_page_{};
    std::optional<workflow::NodeTarget> source_node_;
    QComboBox* source_;
    QComboBox* call_;
    ImagePanel* flow_image_{};
    QToolButton* compare_mode_{};
    ImageComparison* comparison_{};
    std::optional<core::WorkflowId> workflow_;
    std::map<core::WorkflowId, std::pair<Port, QString>> chosen_;
    std::vector<Port> ports_;
    std::vector<core::InvocationKey> calls_;
    std::optional<core::InvocationKey> chosen_call_;
    std::optional<workflow::RunIdentity> calls_run_;
    std::optional<core::ExecutionScopeId> calls_scope_;
    std::optional<workflow::ResultIdentity> rendered_image_;
    std::optional<core::OutputId> rendered_port_;
    std::optional<core::InvocationKey> rendered_overlay_;
    std::optional<std::uint64_t> rendered_style_generation_;
    std::optional<workflow::SnapshotIdentity> source_snapshot_;
    std::optional<std::uint64_t> source_generation_;
    std::optional<workflow::ResultIdentity> rendered_outputs_;
    std::optional<std::uint64_t> output_generation_;
    bool mappings_editable_{};
    std::optional<workflow::NodeTarget> rendered_source_;
    QString output_message_;
    std::optional<workflow::RunHandle> output_run_;
    std::optional<core::InvocationKey> output_call_;
    QPointer<QDialog> output_detail_;
};

} // namespace visionpro::ui
