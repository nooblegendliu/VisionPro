#pragma once

#include <visionpro/core/image.hpp>
#include <visionpro/core/tool_execution.hpp>
#include <visionpro/workflow/run.hpp>

#include <QWidget>
#include <array>
#include <functional>

class QScrollArea;
class QTabBar;

namespace visionpro {
namespace core { class ToolRegistry; }
namespace ui {

class ControlGraphModel;
class ControlScene;

class EditorInspector final : public QWidget {
public:
    using HashFile = std::function<void(const QString&, std::function<void(std::string)>)>;
    using DeviceManager = std::function<void(std::optional<core::ResourceId>)>;
    EditorInspector(ControlGraphModel& model, ControlScene& scene, const core::ToolRegistry& registry,
        QWidget* parent = nullptr, HashFile hash_file = {}, DeviceManager camera_manager = {},
        DeviceManager communication_manager = {}, std::function<void()> resource_manager = {});
    void set_preview_image(std::optional<core::ImageHandle> image);
    using FormatPreviewInputs = std::function<std::vector<core::FixedToolInput>(const workflow::Workflow&, const workflow::Node&)>;
    void set_format_preview_inputs(FormatPreviewInputs inputs);
    void set_send_result(std::optional<core::NodeId> node, QString text, std::optional<core::DataValue> payload);
    using RegionOutput = std::function<std::optional<core::DataValue>(const core::InheritedRegion&)>;
    void set_roi_preview(const std::optional<workflow::NodeResult>& result,
        const std::function<std::optional<core::ImageHandle>()>& read_input, RegionOutput read_output);
    std::optional<core::ImageHandle> roi_input(const core::NodeId& node) const;
    RegionOutput roi_output(const core::WorkflowId& flow, const core::NodeId& node) const;
    void edit_workflow_trigger(QWidget* owner, core::WorkflowId flow);
    void pin(std::optional<workflow::NodeTarget> target);
    const std::optional<workflow::NodeTarget>& pinned_node() const noexcept { return pinned_; }
    void refresh();
    bool focus_diagnostic_field(const core::DiagnosticLocation& location);
    bool focus_condition(const QString& input);

private:
    void queue_refresh();

    ControlGraphModel& model_;
    ControlScene& scene_;
    const core::ToolRegistry& registry_;
    HashFile hash_file_;
    DeviceManager camera_manager_;
    DeviceManager communication_manager_;
    std::function<void()> resource_manager_;
    std::optional<core::NodeId> send_result_node_;
    QString send_result_text_;
    std::optional<core::DataValue> send_result_payload_;
    QScrollArea* scroll_;
    QTabBar* tabs_;
    std::optional<core::ImageHandle> preview_image_;
    FormatPreviewInputs format_preview_inputs_;
    std::optional<workflow::ResultIdentity> roi_result_;
    std::optional<core::ImageHandle> roi_input_;
    RegionOutput roi_output_;
    std::optional<std::int64_t> blob_threshold_;
    bool blob_advanced_{false};
    std::array<bool, 3> blob_sections_{true, true, false};
    std::optional<core::NodeId> displayed_node_;
    std::optional<workflow::NodeTarget> pinned_;
    bool refresh_pending_{false};
};

} // namespace ui
} // namespace visionpro
