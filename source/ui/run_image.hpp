#pragma once

#include <visionpro/core/result.hpp>
#include <visionpro/core/runtime_id.hpp>
#include <visionpro/core/tool_execution.hpp>
#include <visionpro/workflow/run.hpp>

#include <optional>
#include <functional>
#include <map>
#include <vector>
#include <QImage>
#include <QString>

namespace visionpro {
namespace workflow { class RunHandle; struct Solution; }
namespace ui {

class ImagePanel;
using DisplayValueReader = std::function<std::optional<core::DataValue>(const workflow::IndexOutputReference&, const core::ValueSemantics&)>;
DisplayValueReader display_value_reader(const workflow::RunHandle& run, const core::InvocationKey& consumer);

struct WorkspaceImageSource {
    workflow::ResultIdentity result;
    std::optional<core::OutputId> output;
    QString label;
    bool upstream{};
};

// The window caches addresses only. The selected run owns the underlying images.
struct WorkspaceImageSelection {
    std::optional<workflow::ResultIdentity> consumer;
    std::vector<WorkspaceImageSource> sources;
    int rendered_index{-2};
    bool waiting_for_result{};
    bool rendered_live_style{};
    std::optional<core::WorkflowId> workflow;
    std::optional<core::NodeId> node;
    std::uint64_t edit_generation{};
    std::map<workflow::SnapshotIdentity, std::uint64_t> capture_generations;
    std::optional<workflow::SnapshotIdentity> last_publication;
    enum class Mode { Follow, DraftPreview, SourcePreview, RunDetails };
    Mode mode{Mode::Follow};
};

[[nodiscard]] std::vector<WorkspaceImageSource> workspace_image_sources(
    const workflow::RunHandle& run, const workflow::NodeResult& selected);
[[nodiscard]] std::optional<core::ImageHandle> invocation_input_image(const workflow::RunHandle& run,
    const core::InvocationKey& invocation);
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
