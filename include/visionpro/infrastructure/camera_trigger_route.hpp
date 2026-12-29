#pragma once

#include <visionpro/infrastructure/camera.hpp>
#include <visionpro/core/tool_registry.hpp>
#include <visionpro/workflow/model.hpp>

namespace visionpro::infrastructure {
// Transform an execution copy only. Single-camera entries retain their normal
// subscription path, shared streams are ordered by Solution::workflows.
[[nodiscard]] core::Result<std::monostate> derive_camera_triggers(workflow::Solution& execution,
    const core::ToolRegistry& registry, std::vector<core::Diagnostic>* warnings = nullptr);
// Only for edits. An already unassigned camera on another node is not a
// new conflict. Publication must still use derive_camera_triggers directly.
[[nodiscard]] core::Result<std::monostate> validate_camera_edit(const workflow::Solution& before,
    const workflow::Solution& after, const core::ToolRegistry& registry);
// Checks the saved, effective hardware settings; does not enumerate, connect or arm a camera.
[[nodiscard]] core::Result<CameraAcquisitionSettings> camera_route_acquisition(const workflow::Solution& solution,
    const workflow::Workflow& flow);
[[nodiscard]] core::Result<std::monostate> validate_camera_trigger_route(const workflow::Solution& solution,
    const workflow::CameraTriggerRoute& route);
}
