#include <visionpro/infrastructure/camera_trigger_route.hpp>
#include <visionpro/core/schema_id_factory.hpp>
#include <visionpro/workflow/validation.hpp>

#include <algorithm>
#include <iterator>
#include <limits>
#include <map>
#include <set>

namespace visionpro::infrastructure {
using namespace core;
using namespace workflow;

namespace {
template<class Id>
Id key(std::string_view value)
{ return std::get<Id>(SchemaIdFactory::parse<Id>(value)); }

const ConfigValue* setting(const Node& node, std::string_view name)
{
    const auto binding = std::ranges::find(node.bindings, BindingTarget{key<ParameterId>(name)}, &Binding::target);
    return binding != node.bindings.end() && binding->sources.size() == 1
        ? std::get_if<ConfigValue>(&binding->sources.front()) : nullptr;
}

std::string_view choice(const Node& node, std::string_view name, std::string_view fallback = {})
{
    const auto* value = setting(node, name);
    return value && value->as_enum() ? value->as_enum()->text() : fallback;
}

// Each changed public shape gets its own version even for duplicated workflows.
bool next_version(const Solution& solution, const ToolRegistry& registry, PublicInterface& boundary)
{
    auto latest = boundary.version;
    const auto include = [&](const auto& schema) {
        if (schema.id == boundary.id) { latest = std::max(latest, schema.version); }
    };
    for (const auto& flow : solution.workflows) {
        include(flow.interface);
        for (const auto& node : flow.nodes) {
            if (const auto* group = std::get_if<GroupConfiguration>(&node.configuration)) { include(group->interface); }
        }
    }
    for (const auto& tool : registry.descriptors()) { include(tool.schema); }
    if (latest == std::numeric_limits<std::uint32_t>::max()) { return false; }
    boundary.version = latest + 1;
    return true;
}

Result<std::monostate> project_source(Solution& solution, Workflow& flow, Node& node, const ToolRegistry& registry)
{
    const auto* configuration = std::get_if<ToolConfiguration>(&node.configuration);
    if (!configuration || configuration->type.text() != "visionpro.image.source" || configuration->config_version != 1 ||
        choice(node, "source_type") != "Camera" || choice(node, "camera_input", "Acquire") != "Acquire") {
        return std::monostate{};
    }
    const auto camera = std::ranges::find(node.resources, key<SchemaId>("camera"), &NodeResourceBinding::slot);
    const auto fail = [&](ErrorCode code, std::string message) {
        Diagnostic d{code, Severity::Error, {}, "流程「" + flow.name + "」节点「" + node.name + "」" + message};
        d.location.solution = solution.id;
        d.location.workflow = flow.id;
        d.location.node = node.id;
        if (camera != node.resources.end()) { d.location.resource = camera->resource.id; }
        return d;
    };
    if (camera == node.resources.end()) { return fail(ErrorCode::InvalidResource, "缺少关联的相机。"); }
    auto valid = validate_resource_reference(camera->resource, solution.resources);
    if (const auto* d = std::get_if<Diagnostic>(&valid)) { return fail(d->code, d->message); }
    const auto resource = std::ranges::find(solution.resources, camera->resource.id, &ResourceDefinition::id);
    const auto settings = camera_acquisition_settings(*resource);
    if (const auto* d = std::get_if<Diagnostic>(&settings)) { return fail(d->code, d->message); }
    const auto& saved = std::get<std::optional<CameraAcquisitionSettings>>(settings);
    if (saved ? saved->mode != CameraMode::Hardware : choice(node, "mode") != "Hardware") { return std::monostate{}; }
    if (flow.trigger) {
        return fail(ErrorCode::InvalidResource, "与已有触发入口冲突。一个流程只能接收一个硬触发来源，不能重复采图。");
    }
    for (const auto name : {"control_exposure", "control_gain"}) {
        const auto* value = setting(node, name);
        if (value && value->as_bool() && *value->as_bool()) {
            return fail(ErrorCode::ConstraintViolation, "硬触发图像已采集，不能在流程中覆盖曝光或增益。");
        }
    }
    const auto* timeout = setting(node, "timeout_ms");
    const auto ms = saved ? saved->timeout.count() : timeout && timeout->as_int64() ? *timeout->as_int64() : 1000;
    if (ms < 1 || ms > 60000) { return fail(ErrorCode::ConstraintViolation, "取帧超时应在 1～60000 毫秒之间。"); }
    const auto* origin = setting(node, "frame_origin");
    const auto* point = origin ? origin->as_point2d() : nullptr;
    auto coordinates = std::ranges::find_if(solution.coordinates, [&](const auto& def) {
        return (!point || def.id == point->coordinate_frame) &&
            def.kind == CoordinateKind::Image && def.unit == MeasurementUnit::Pixel;
    });
    if (point && (point->unit != MeasurementUnit::Pixel || coordinates == solution.coordinates.end())) {
        return fail(ErrorCode::InvalidCoordinate, "硬触发图像必须使用已定义的像素坐标系。");
    }
    if (coordinates == solution.coordinates.end()) {
        const auto id = key<CoordinateSystemId>("image." + node.id.to_string());
        solution.coordinates.push_back({id, CoordinateKind::Image, MeasurementUnit::Pixel,
            {0, 0}, {1, 0}, {0, -1}, Handedness::LeftHanded});
        coordinates = std::prev(solution.coordinates.end());
    }
    const auto* tool = registry.find_descriptor(configuration->type);
    if (!tool) { return fail(ErrorCode::InvalidModel, "缺少图像源工具描述。"); }
    const auto field = key<ParameterId>("camera_input");
    const auto parameter = std::ranges::find(tool->parameters, field, &ParameterDescriptor::id);
    if (parameter == tool->parameters.end()) { return fail(ErrorCode::InvalidModel, "缺少图像源取帧方式。"); }
    auto delivered = ConfigValue::enumeration(parameter->type, key<EnumMemberId>("Delivered"));
    if (const auto* d = std::get_if<Diagnostic>(&delivered)) { return fail(d->code, d->message); }

    const auto frame = key<InputId>("frame");
    const auto image = key<InputId>("image");
    const InputDescriptor port{image, "相机图像", DataType::image(), true, {}, {}, {},
        {MeasurementUnit::Pixel, coordinates->id}};
    // Forward through each immediate enclosing group. The resolver forbids
    // a nested node from reaching directly into its workflow's public inputs.
    auto* child = &node;
    std::set<NodeId> seen;
    for (;;) {
        if (!seen.insert(child->id).second || std::ranges::find(child->bindings,
            BindingTarget{image}, &Binding::target) != child->bindings.end()) {
            return fail(ErrorCode::InvalidModel, "已有图像输入绑定，不能覆盖。");
        }
        const auto parent = std::ranges::find(flow.containment, child->id, &Containment::child);
        if (parent == flow.containment.end()) {
            child->bindings.push_back({image, {ScopedInputReference{flow.id, {}, image, {}}}});
            break;
        }
        auto group = std::ranges::find(flow.nodes, parent->parent, &Node::id);
        auto* data = group == flow.nodes.end() ? nullptr : std::get_if<GroupConfiguration>(&group->configuration);
        if (!data || std::ranges::find(data->interface.inputs, image, &InputDescriptor::id) != data->interface.inputs.end()) {
            return fail(ErrorCode::InvalidModel, "所属组的图像输入冲突。");
        }
        if (!next_version(solution, registry, data->interface)) { return fail(ErrorCode::IdentityExhausted, "组接口版本已用尽。"); }
        data->interface.inputs.push_back(port);
        child->bindings.push_back({image, {ScopedInputReference{flow.id, group->id, image, {}}}});
        child = &*group;
    }
    auto& inputs = flow.interface.inputs;
    if (std::ranges::any_of(inputs, [&](const auto& p) { return p.id == frame || p.id == image; })) {
        return fail(ErrorCode::InvalidModel, "流程已有同名帧号或图像输入，不能覆盖。");
    }
    if (!next_version(solution, registry, flow.interface)) { return fail(ErrorCode::IdentityExhausted, "流程接口版本已用尽。"); }
    inputs.push_back({frame, "相机帧号", DataType::integer(), true, {}, {}, {}, {}});
    inputs.push_back(port);
    flow.trigger = WorkflowTrigger{TriggerMode::External, key<SchemaId>("camera." + flow.id.to_string()), frame, 0,
        CameraTriggerBinding{resource->id, image, coordinates->id, CameraMode::Hardware,
            static_cast<std::uint32_t>(ms), saved.has_value()}};
    std::erase_if(node.bindings, [&](const auto& b) { return b.target == BindingTarget{field}; });
    node.bindings.push_back({field, {std::get<ConfigValue>(std::move(delivered))}});
    auto checked = validate_workflow_trigger(flow);
    if (const auto* d = std::get_if<Diagnostic>(&checked)) { return fail(d->code, d->message); }
    return std::monostate{};
}
}

Result<std::monostate> derive_camera_triggers(Solution& execution, const ToolRegistry& registry,
    std::vector<Diagnostic>* warnings)
{
    std::set<ResourceId> previous;
    for (const auto& route : execution.camera_trigger_routes) {
        if (!previous.insert(route.camera).second) {
            Diagnostic d{ErrorCode::DuplicateIdentity, Severity::Error, {}, "同一相机存在重复的历史分派配置。"};
            d.location.solution = execution.id; d.location.resource = route.camera;
            return d;
        }
        auto checked = validate_camera_trigger_route(execution, route);
        if (const auto* d = std::get_if<Diagnostic>(&checked)) { return *d; }
    }
    auto projected = execution;
    std::map<ResourceId, std::vector<WorkflowId>> candidates;
    for (auto& flow : projected.workflows) {
        std::set<NodeId> visited;
        auto pending = flow.entries;
        while (!pending.empty()) {
            const auto id = pending.back();
            pending.pop_back();
            if (!visited.insert(id).second) { continue; }
            auto node = std::ranges::find(flow.nodes, id, &Node::id);
            if (node == flow.nodes.end()) { continue; }
            for (const auto& link : flow.control_links) {
                if (link.source == id) { pending.push_back(link.target); }
            }
            if (!node->enabled) { continue; }
            if (const auto* group = std::get_if<GroupConfiguration>(&node->configuration)) {
                pending.insert(pending.end(), group->entries.begin(), group->entries.end());
                continue;
            }
            auto converted = project_source(projected, flow, *node, registry);
            if (const auto* d = std::get_if<Diagnostic>(&converted)) { return *d; }
        }
        if (!flow.trigger || !flow.trigger->camera) { continue; }
        const auto& binding = *flow.trigger->camera;
        auto ownership = validate_camera_trigger_ownership(projected, flow, registry.descriptors());
        if (const auto* d = std::get_if<Diagnostic>(&ownership)) { return *d; }
        if (binding.settings_from_device) {
            const auto resource = std::ranges::find(projected.resources, binding.device, &ResourceDefinition::id);
            if (resource != projected.resources.end()) {
                const auto settings = camera_acquisition_settings(*resource);
                if (const auto* saved = std::get_if<std::optional<CameraAcquisitionSettings>>(&settings);
                    saved && *saved && (*saved)->mode != CameraMode::Hardware) { continue; }
            }
        } else if (binding.mode != CameraMode::Hardware) { continue; }
        auto checked = validate_camera_trigger_route(projected, {binding.device, {flow.id}});
        if (const auto* d = std::get_if<Diagnostic>(&checked)) { return *d; }
        candidates[binding.device].push_back(flow.id);
    }
    projected.camera_trigger_routes.clear();
    for (auto& [camera, flows] : candidates) {
        const auto old = std::ranges::find(execution.camera_trigger_routes, camera, &CameraTriggerRoute::camera);
        if (warnings && old != execution.camera_trigger_routes.end() && old->workflows != flows) {
            Diagnostic note{ErrorCode::InvalidModel, Severity::Warning, {}, "历史相机分派顺序已忽略，按方案流程顺序接收硬触发图像。"};
            note.location.solution = execution.id; note.location.resource = camera;
            warnings->push_back(std::move(note));
        }
        if (flows.size() < 2) { continue; }
        const auto& route = projected.camera_trigger_routes.emplace_back(CameraTriggerRoute{camera, std::move(flows)});
        auto checked = validate_camera_trigger_route(projected, route);
        if (const auto* d = std::get_if<Diagnostic>(&checked)) { return *d; }
    }
    execution = std::move(projected);
    return std::monostate{};
}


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
