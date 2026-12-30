#pragma once

#include "module_display_settings.hpp"
#include "binding_result_tree.hpp"
#include "camera_binding_target.hpp"
#include "image_source_editor.hpp"

#include <visionpro/core/image.hpp>
#include <visionpro/core/tool_execution.hpp>
#include <visionpro/workflow/run.hpp>
#include <visionpro/workflow/run_handle.hpp>

#include <QWidget>
#include <functional>
#include <map>

class QScrollArea;
class QDialog;
class QTabBar;
class QSplitter;
class QVBoxLayout;

namespace visionpro {
namespace core { class ToolRegistry; }
namespace ui {

class ControlGraphModel;
class ControlScene;
class ModulePreview;
struct RoiEditContext;
class ImageView;

class EditorInspector final : public QWidget {
public:
    using HashFile = std::function<void(const QString&, std::function<void(std::string)>)>;
    using DeviceManager = std::function<void(std::optional<core::ResourceId>)>;
    using CameraManager = std::function<void(CameraBindingTarget)>;
    EditorInspector(ControlGraphModel& model, ControlScene& scene, const core::ToolRegistry& registry,
        QWidget* parent = nullptr, HashFile hash_file = {}, CameraManager camera_manager = {},
        DeviceManager communication_manager = {}, std::function<void()> resource_manager = {});
    void enable_module_preview(std::function<void()> layout_changed = {});
    void observe_cameras(RunController* runs) { source_runs_ = runs; }
    ModulePreview* module_preview() const noexcept { return preview_enabled_ ? preview_ : nullptr; }
    bool active_debug() const noexcept { return active_debug_; }
    QString active_debug_label() const;
    QString debug_binding(workflow::NodeTarget node, core::ParameterId parameter) const;
    void draw_region(const RoiEditContext& context, const core::RegionDefinition* current,
        std::function<void(core::RegionDefinition)> commit);
    void set_preview_image(std::optional<core::ImageHandle> image);
    using FormatPreviewInputs = std::function<std::vector<core::FixedToolInput>(const workflow::Workflow&, const workflow::Node&)>;
    void set_format_preview_inputs(FormatPreviewInputs inputs);
    void set_send_result(std::optional<core::NodeId> node, QString text, std::optional<core::DataValue> payload, QString details = {});
    using RegionOutput = std::function<std::optional<core::DataValue>(const core::InheritedRegion&)>;
    void set_roi_preview(const std::optional<workflow::NodeResult>& result,
        const std::function<std::optional<core::ImageHandle>()>& read_input, RegionOutput read_output, bool previous = false,
        const std::optional<workflow::RunHandle>& run = {});
    std::optional<core::ImageHandle> roi_input(const core::NodeId& node) const;
    RegionOutput roi_output(const core::WorkflowId& flow, const core::NodeId& node) const;
    void edit_workflow_trigger(QWidget* owner, core::WorkflowId flow);
    void rename_workflow(QWidget* owner, core::WorkflowId flow);
    void rename_node(QWidget* owner, workflow::NodeTarget target, const std::function<bool()>& valid = {});
    bool has_pending_parameters() const;
    bool can_reset_parameters(workflow::NodeTarget target) const;
    void reset_node_parameters(QWidget* owner, workflow::NodeTarget target, const std::function<bool()>& valid);
    void edit_debug_port(QWidget* owner, core::WorkflowId flow, bool input, int row);
    QWidget* debug_field(QWidget* owner, workflow::NodeTarget node, const core::ParameterDescriptor& parameter);
    void pin(std::optional<workflow::NodeTarget> target);
    const std::optional<workflow::NodeTarget>& pinned_node() const noexcept { return pinned_; }
    void refresh();
    bool focus_diagnostic_field(const core::DiagnosticLocation& location);
    bool focus_condition(const QString& input);
    QDialog* condition_branch_dialog(QWidget* owner, workflow::NodeTarget target, SourcePreview preview);
    void set_condition_preview(SourcePreview preview) { condition_preview_ = std::move(preview); }
    const SourcePreview& condition_preview() const { return condition_preview_; }

private:
    void queue_refresh();
    void end_region_edit();

    ControlGraphModel& model_;
    ControlScene& scene_;
    const core::ToolRegistry& registry_;
    HashFile hash_file_;
    SourcePreview condition_preview_;
    CameraManager camera_manager_;
    RunController* source_runs_{};
    SourceConstants source_constants_;
    DeviceManager communication_manager_;
    std::function<void()> resource_manager_;
    std::optional<core::NodeId> send_result_node_;
    QString send_result_text_;
    QString send_result_details_;
    std::optional<core::DataValue> send_result_payload_;
    QSplitter* split_{};
    QWidget* fields_{};
    QVBoxLayout* right_{};
    ModulePreview* preview_{};
    std::function<void()> preview_layout_changed_;
    ImageView* drawing_{};
    QWidget* region_editor_{};
    bool preview_enabled_{};
    bool active_debug_{};
    QScrollArea* scroll_;
    QTabBar* tabs_;
    std::optional<core::ImageHandle> preview_image_;
    FormatPreviewInputs format_preview_inputs_;
    std::optional<workflow::ResultIdentity> roi_result_;
    std::optional<core::ImageHandle> roi_input_;
    RegionOutput roi_output_;
    std::optional<workflow::NodeResult> preview_result_;
    bool preview_previous_{};
    QString call_summary_;
    std::map<QString, bool> section_open_;
    DisplaySectionState display_sections_;
    std::optional<core::NodeId> displayed_node_;
    std::optional<workflow::NodeTarget> pinned_;
    bool refresh_pending_{false};
};

} // namespace ui
} // namespace visionpro
