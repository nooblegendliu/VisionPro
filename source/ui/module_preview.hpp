#pragma once

#include "run_image.hpp"
#include <visionpro/core/tool_registry.hpp>
#include <visionpro/workflow/run_handle.hpp>
#include <QWidget>

namespace visionpro::ui {
class ControlGraphModel;

// Resolves one invocation in the selected run. Ambiguous loop calls have no implicit default.
std::optional<core::InvocationKey> module_invocation(const workflow::RunHandle& run,
    const workflow::NodeTarget& target, std::optional<core::ExecutionScopeId> scope);

struct DisplayReading {
    core::NodeId node;
    core::OutputId port;
    QString name;
    QString value;
};
// Display subscriptions never add public ports or execute their producer.
std::vector<DisplayReading> display_readings(const workflow::Solution& layout, const workflow::Workflow& flow,
    const core::ToolRegistry& registry, const std::optional<workflow::RunHandle>& run,
    std::optional<core::ExecutionScopeId> scope = {});

class ModulePreview final : public QWidget {
public:
    ModulePreview(QWidget* parent, const ControlGraphModel& model);
    void present(const std::optional<workflow::RunHandle>& run, const std::optional<workflow::NodeResult>& result,
        bool live, bool previous, std::uint64_t generation);
    void clear();
private:
    void render();
    const workflow::Solution& layout_source() const;
    const ControlGraphModel& model_;
    ImagePanel* panel_;
    std::optional<workflow::RunHandle> run_;
    std::optional<workflow::ResultIdentity> consumer_;
    std::vector<WorkspaceImageSource> sources_;
    bool live_{};
    bool previous_{};
    std::uint64_t generation_{};
};
} // namespace visionpro::ui
