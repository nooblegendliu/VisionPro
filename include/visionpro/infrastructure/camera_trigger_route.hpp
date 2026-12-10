#pragma once

#include <visionpro/infrastructure/camera.hpp>
#include <visionpro/workflow/model.hpp>

namespace visionpro::infrastructure {
// Checks the saved, effective hardware settings; does not enumerate, connect or arm a camera.
[[nodiscard]] core::Result<CameraAcquisitionSettings> camera_route_acquisition(const workflow::Solution& solution,
    const workflow::Workflow& flow);
[[nodiscard]] core::Result<std::monostate> validate_camera_trigger_route(const workflow::Solution& solution,
    const workflow::CameraTriggerRoute& route);
}
