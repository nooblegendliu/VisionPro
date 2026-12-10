#include <visionpro/infrastructure/camera_trigger_route.hpp>
#include <algorithm>

namespace visionpro::infrastructure {
using namespace core;
using namespace workflow;

Result<CameraAcquisitionSettings> camera_route_acquisition(const Solution& solution, const Workflow& flow)
{
    const auto fail = [&](ErrorCode code, std::string message) {
        Diagnostic d{code, Severity::Error, {}, std::move(message)};
        d.location.solution = solution.id; d.location.workflow = flow.id;
        if (flow.trigger && flow.trigger->camera) { d.location.resource = flow.trigger->camera->device; }
        return d;
    };
    if (!flow.trigger || flow.trigger->mode != TriggerMode::External || !flow.trigger->camera) {
        return fail(ErrorCode::InvalidResource, "请选择已配置相机外部触发入口的流程。");
    }
    const auto& binding = *flow.trigger->camera;
    const auto found = std::ranges::find(solution.resources, binding.device, &ResourceDefinition::id);
    if (found == solution.resources.end()) { return fail(ErrorCode::ResourceNotFound, "流程的触发相机不存在。"); }
    auto serial = camera_serial(*found);
    if (auto* d = std::get_if<Diagnostic>(&serial)) { d->location.workflow = flow.id; d->location.resource = found->id; return *d; }
    CameraAcquisitionSettings acquisition{binding.mode, std::chrono::milliseconds{binding.timeout_ms}};
    if (binding.settings_from_device) {
        const auto settings = camera_acquisition_settings(*found);
        if (const auto* d = std::get_if<Diagnostic>(&settings)) { return *d; }
        const auto value = std::get<std::optional<CameraAcquisitionSettings>>(settings);
        if (!value) { return fail(ErrorCode::InvalidResource, "该入口要求相机提供统一采集设置。"); }
        acquisition = *value;
    }
    if (acquisition.mode != CameraMode::Hardware || acquisition.timeout.count() < 1 || acquisition.timeout.count() > 60000) {
        return fail(ErrorCode::ConstraintViolation, "候选流程的有效采集设置必须是硬触发，取帧超时为 1～60000 毫秒。");
    }
    return acquisition;
}

Result<std::monostate> validate_camera_trigger_route(const Solution& solution, const CameraTriggerRoute& route)
{
    if (auto shape = validate_camera_trigger_route_shape(solution, route); std::holds_alternative<Diagnostic>(shape)) { return shape; }
    std::optional<CameraAcquisitionSettings> current;
    for (const auto id : route.workflows) {
        const auto next = camera_route_acquisition(solution, *find_workflow(solution, id));
        if (const auto* d = std::get_if<Diagnostic>(&next)) { return *d; }
        const auto& value = std::get<CameraAcquisitionSettings>(next);
        if (current && *current != value) {
            Diagnostic d{ErrorCode::ConstraintViolation, Severity::Error, {}, "同一物理流的候选流程必须使用相同的有效取帧超时。"};
            d.location.solution = solution.id; d.location.workflow = id; d.location.resource = route.camera; return d;
        }
        current = value;
    }
    return std::monostate{};
}
}
