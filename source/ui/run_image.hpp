#pragma once

#include <visionpro/core/result.hpp>
#include <visionpro/core/runtime_id.hpp>
#include <visionpro/core/tool_execution.hpp>
#include <visionpro/workflow/run.hpp>

#include <optional>
#include <functional>
#include <map>
#include <span>
#include <vector>
#include <QImage>
#include <QString>

namespace visionpro {
namespace workflow { class RunHandle; struct RunProgress; struct Solution; }
namespace ui {

class ImagePanel;
using DisplayValueReader = std::function<std::optional<core::DataValue>(const workflow::IndexOutputReference&, const core::ValueSemantics&)>;
DisplayValueReader display_value_reader(const workflow::RunHandle& run, const core::InvocationKey& consumer);

struct WorkspaceImageSource {
    workflow::ResultIdentity result;
    std::optional<core::OutputId> output;
    QString label;
    bool upstream{};
    bool subscribed_input{};
    QString local_path;
    // An input belongs to the consuming invocation, even if two ports read the same producer.
    std::optional<core::InputId> input{};
    [[nodiscard]] bool same_channel(const WorkspaceImageSource& other) const noexcept
    {
        return result.invocation.node == other.result.invocation.node && output == other.output && input == other.input;
    }
};

struct PreviewInput {
    core::InputId port;
    QString label;
};
[[nodiscard]] std::vector<PreviewInput> preview_inputs(const core::ToolDescriptor& tool);
[[nodiscard]] std::vector<WorkspaceImageSource> module_image_sources(
    const workflow::RunHandle& run, const workflow::NodeResult& selected);
[[nodiscard]] int preferred_image_source(const workflow::RunHandle& run, std::span<const WorkspaceImageSource> sources);
[[nodiscard]] core::Result<std::monostate> show_image_source(ImagePanel& panel, const workflow::RunHandle& run,
    const WorkspaceImageSource& source, const core::InvocationKey& consumer, const workflow::Solution* layout = nullptr,
    bool exact_output = false);

struct RunGraphic {
    core::InvocationKey invocation;
    core::OutputId port;
    core::SchemaId item;
    std::optional<core::DisplayItemStyle> style;
};

[[nodiscard]] QStringList append_run_graphics(ImagePanel& panel, const workflow::RunHandle& run,
    const workflow::RunProgress& progress, const WorkspaceImageSource& base, std::span<const RunGraphic> graphics,
    const workflow::Solution& layout);

// The window caches addresses only. The selected run owns the underlying images.
struct WorkspaceImageSelection {
    std::optional<workflow::ResultIdentity> consumer;
    std::vector<WorkspaceImageSource> sources;
    int rendered_index{-2};
    bool waiting_for_result{};
    bool rendered_live_style{};
    std::uint64_t rendered_generation{};
    std::optional<core::WorkflowId> workflow;
    std::optional<core::NodeId> node;
    std::uint64_t edit_generation{};
    std::map<workflow::SnapshotIdentity, std::uint64_t> capture_generations;
    std::optional<workflow::SnapshotIdentity> last_publication;
    enum class Mode { Follow, DraftPreview, SourcePreview, RunDetails };
    Mode mode{Mode::Follow};
};

[[nodiscard]] std::vector<WorkspaceImageSource> workspace_image_sources(
    const workflow::RunHandle& run, const workflow::NodeResult& selected, bool include_preceding = false,
    const workflow::Solution* display_layout = nullptr);
[[nodiscard]] core::Result<QImage> workspace_layer(const workflow::RunHandle& run,
    const WorkspaceImageSource& base, const WorkspaceImageSource& layer);
[[nodiscard]] core::Result<core::ImageHandle> aligned_workspace_pixels(const workflow::RunHandle& run,
    const WorkspaceImageSource& base, const WorkspaceImageSource& layer);
[[nodiscard]] std::optional<core::ImageHandle> invocation_input_image(const workflow::RunHandle& run,
    const core::InvocationKey& invocation);
[[nodiscard]] std::vector<std::pair<QString, core::ImageHandle>> invocation_image_inputs(
    const workflow::RunHandle& run, const core::InvocationKey& invocation);
[[nodiscard]] std::optional<core::DataValue> inherited_preview_output(const workflow::RunHandle& run,
    const core::InvocationKey& consumer, const core::InheritedRegion& source);
[[nodiscard]] std::vector<core::FixedToolInput> formatting_preview_inputs(const workflow::RunHandle& run,
    const core::InvocationKey& invocation, const workflow::Node& draft_node);
[[nodiscard]] core::Result<QImage> workspace_thumbnail(const workflow::RunHandle& run,
    const WorkspaceImageSource& source, const workflow::Solution& display_config);

[[nodiscard]] core::Result<std::monostate> show_run_image(ImagePanel& panel, const workflow::RunHandle& run,
    const core::InvocationKey& invocation, const std::optional<core::OutputId>& output,
    const workflow::Solution* display_config = nullptr, bool exact_port = false,
    const std::optional<core::InvocationKey>& display_consumer = {});

} // namespace ui
} // namespace visionpro
