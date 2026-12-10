#include <visionpro/infrastructure/device_migration.hpp>
#include <visionpro/infrastructure/camera.hpp>
#include "solution_image_source.hpp"

#include <algorithm>
#include <set>

namespace visionpro::infrastructure {
namespace {
using namespace core;
using namespace workflow;
using namespace std::chrono_literals;

struct Parameter {
    const ConfigValue* fixed{};
    bool valid{true};
};
Parameter parameter(const Node& node, std::string_view name)
{
    Parameter result;
    for (const auto& binding : node.bindings) {
        const auto* id = std::get_if<ParameterId>(&binding.target);
        if (!id || id->text() != name) { continue; }
        if (result.fixed || binding.sources.size() != 1 || binding.cardinality != BindingCardinality::SingleSource ||
            binding.conversion != ConversionKind::Exact || !binding.availability.accepted_absence.empty()) { return {nullptr, false}; }
        result.fixed = std::get_if<ConfigValue>(&binding.sources.front());
        if (!result.fixed) { return {nullptr, false}; }
    }
    return result;
}
std::string binding_value(const Node& node, std::string_view name)
{
    std::string value;
    for (const auto& binding : node.bindings) {
        const auto* target = std::get_if<ParameterId>(&binding.target);
        if (!target || target->text() != name) { continue; }
        for (const auto& source : binding.sources) {
            if (!value.empty()) { value += "、"; }
            if (const auto* v = std::get_if<ConfigValue>(&source)) {
                if (const auto* number = v->as_int64()) { value += std::to_string(*number); }
                else if (const auto* e = v->as_enum()) { value += e->text(); }
                else { value += "不支持的常量类型"; }
            } else if (const auto* var = std::get_if<GlobalReference>(&source)) { value += "变量 " + var->variable.to_string(); }
            else if (const auto* port = std::get_if<ScopedInputReference>(&source)) { value += "流程输入 " + std::string(port->input.text()); }
            else if (const auto* result = std::get_if<OutputReference>(&source)) { value += "节点结果 " + result->node.to_string(); }
            else { value += "设备引用"; }
        }
    }
    return value.empty() ? "无固定值" : value;
}
std::optional<std::string_view> choice(const Node& node, std::string_view name, std::string_view schema,
    std::initializer_list<std::string_view> allowed)
{
    const auto value = parameter(node, name);
    if (!value.valid) { return {}; }
    if (!value.fixed) { return *allowed.begin(); }
    const auto& type = value.fixed->type();
    if (!type.schema_id() || type.schema_id()->text() != schema || type.schema_version() != 1 ||
        !value.fixed->as_enum() || type.enum_members().size() != allowed.size()) { return {}; }
    for (auto item : allowed) {
        if (std::ranges::none_of(type.enum_members(), [&](const auto& member) { return member.id.text() == item; })) { return {}; }
    }
    return value.fixed->as_enum()->text();
}
bool references(const ConfigValue& value, ResourceId id)
{
    if (const auto* ref = value.as_resource_reference()) { return ref->id == id; }
    if (const auto* items = value.elements()) { return std::ranges::any_of(*items, [&](const auto& x) { return references(x, id); }); }
    if (const auto* fields = value.fields()) { return std::ranges::any_of(*fields, [&](const auto& x) { return references(x.value, id); }); }
    if (const auto* child = value.optional_value()) { return references(*child, id); }
    return false;
}
bool binding_references(const Node& node, ResourceId id)
{
    for (const auto& b : node.bindings) {
        for (const auto& source : b.sources) {
            if (const auto* ref = std::get_if<ResourceReference>(&source); ref && ref->id == id) { return true; }
            if (const auto* v = std::get_if<ConfigValue>(&source); v && references(*v, id)) { return true; }
        }
    }
    return false;
}
std::string describe(CameraAcquisitionSettings settings)
{
    std::string name;
    switch (settings.mode) {
    case CameraMode::Single: name = "单次采集"; break;
    case CameraMode::Continuous: name = "连续采集"; break;
    case CameraMode::Software: name = "软触发"; break;
    case CameraMode::Hardware: name = "硬触发"; break;
    }
    return name + "，取帧超时 " + std::to_string(settings.timeout.count()) + " ms";
}
struct Source {
    std::string location;
    CameraAcquisitionSettings settings;
    Node* node{};
    CameraTriggerBinding* trigger{};
    bool legacy{};
};

void migrate_one(Solution& draft, ResourceDefinition& resource, DeviceMigrationReport& report)
{
    const auto first_issue = report.conflicts.size();
    const auto problem = [&](const std::string& location, std::string reason) {
        report.conflicts.push_back({resource.id, location, std::move(reason)});
    };
    auto serial = camera_serial(resource);
    auto strobe = camera_strobe_channels(resource);
    auto acquisition = camera_acquisition_settings(resource);
    auto connection = camera_connection_settings(resource);
    if (std::holds_alternative<Diagnostic>(serial) || std::holds_alternative<Diagnostic>(strobe) ||
        std::holds_alternative<Diagnostic>(acquisition) || std::holds_alternative<Diagnostic>(connection)) {
        const auto* device = std::get_if<DeviceResource>(&resource.location);
        const auto version = device ? std::string(device->adapter.text()) + "，版本 " +
            std::to_string(device->configuration.type().schema_version()) : "非设备资源";
        problem("相机「" + resource.name + "」", "无法完整识别设备配置（" + version + "），原配置未改动。");
        return;
    }
    const auto saved = std::get<std::optional<CameraAcquisitionSettings>>(acquisition);
    std::vector<Source> sources;
    if (saved) { sources.push_back({"相机「" + resource.name + "」的统一参数", *saved}); }
    const auto entries = std::ranges::count_if(draft.workflows, [&](const auto& flow) {
        return flow.trigger && flow.trigger->camera && flow.trigger->camera->device == resource.id;
    });
    const bool has_order = std::ranges::find(draft.camera_trigger_routes, resource.id, &CameraTriggerRoute::camera)
        != draft.camera_trigger_routes.end();
    const bool ambiguous_routes = !has_order && entries > 1 && std::ranges::any_of(draft.workflows, [&](const auto& flow) {
        return flow.trigger && flow.trigger->camera && flow.trigger->camera->device == resource.id &&
            !flow.trigger->camera->settings_from_device;
    });
    for (auto& flow : draft.workflows) {
        const auto flow_name = "流程「" + flow.name + "」(" + flow.id.to_string() + ")";
        if (flow.trigger && flow.trigger->camera && flow.trigger->camera->device == resource.id) {
            auto& trigger = *flow.trigger->camera;
            const auto location = flow_name + "的相机触发入口";
            if (flow.trigger->mode != TriggerMode::External || (trigger.settings_from_device && !saved) ||
                (!trigger.settings_from_device && (trigger.mode < CameraMode::Single || trigger.mode > CameraMode::Hardware ||
                    trigger.timeout_ms < 1 || trigger.timeout_ms > 60000))) {
                problem(location, "触发模式或取帧超时无有效来源，原触发入口保留。");
            } else {
                const auto effective = trigger.settings_from_device ? *saved :
                    CameraAcquisitionSettings{trigger.mode, std::chrono::milliseconds{trigger.timeout_ms}};
                sources.push_back({location, effective, nullptr, &trigger});
                if (ambiguous_routes) {
                    problem(location, "触发源 " + std::string(flow.trigger->source.text()) + "，帧号输入 " +
                        std::string(flow.trigger->frame_input.text()) + "，图像输入 " + std::string(trigger.image_input.text()) +
                        "，" + describe(effective) + "。旧方案未记录这些入口的相机分派优先顺序，保留原路由和显式布防方式。");
                }
            }
        }
        for (auto& node : flow.nodes) {
            const auto location = flow_name + " / 节点「" + node.name + "」(" + node.id.to_string() + ")";
            if (binding_references(node, resource.id)) {
                problem(location, "参数或输入直接引用此设备，无法确定其取帧约定。");
            }
            const auto bound = std::ranges::find_if(node.resources, [&](const auto& r) { return r.resource.id == resource.id; });
            if (bound == node.resources.end()) { continue; }
            const auto* tool = std::get_if<ToolConfiguration>(&node.configuration);
            const bool acquisition_node = tool && tool->type.text() == "visionpro.camera.acquire";
            if (!tool || tool->config_version != 1 || (!acquisition_node && tool->type.text() != "visionpro.image.source" &&
                    tool->type.text() != "visionpro.camera.frame") ||
                bound->slot.text() != "camera" || bound->resource.kind != ResourceKind::Device || bound->resource.revision ||
                std::ranges::count_if(node.resources, [&](const auto& r) {
                    return r.slot.text() == "camera" || r.resource.id == resource.id; }) != 1) {
                problem(location, "设备槽、引用版本或工具类型不明确，不能确认此引用使用的采集参数。");
                continue;
            }
            if (tool->type.text() == "visionpro.camera.frame") { continue; } // Receives an already captured frame.
            if (!acquisition_node) {
                auto source = choice(node, "source_type", "visionpro.image.source.source_type", {"Local", "Camera", "SDK"});
                auto input = choice(node, "camera_input", "visionpro.image.source.camera_input", {"Acquire", "Delivered"});
                if (!source || (*source == "Camera" && !input)) {
                    problem(location, (!source ? "图像来源（" + binding_value(node, "source_type") :
                        "取帧方式（" + binding_value(node, "camera_input")) + "）不是可确认的固定选项。");
                    continue;
                }
                if (*source != "Camera" || *input == "Delivered") { continue; }
            } else {
                // Only the historical v1 inputs recognized by the persisted-tool converter can be converted.
                if (!tool->shared_targets.empty() || node.resources.size() != 1 ||
                    std::ranges::any_of(node.bindings, [](const auto& binding) {
                        const auto* p = std::get_if<ParameterId>(&binding.target);
                        return !p || (p->text() != "mode" && p->text() != "timeout_ms" && p->text() != "frame_origin");
                    })) {
                    problem(location, "旧采图节点带有未知参数、资源槽或共享数据绑定，不能保证转换等价。");
                    continue;
                }
            }
            const auto mode = choice(node, "mode", acquisition_node ? "visionpro.camera.acquire.mode" : "visionpro.image.source.mode",
                {"Single", "Continuous", "Software", "Hardware"});
            const auto timeout = parameter(node, "timeout_ms");
            const auto ms = timeout.fixed && timeout.fixed->as_int64() ? *timeout.fixed->as_int64() : 1000;
            if (!mode || !timeout.valid || (timeout.fixed && !timeout.fixed->as_int64()) || ms < 1 || ms > 60000) {
                problem(location, !mode ? "采集模式（" + binding_value(node, "mode") + "）不是可确认的固定模式。" :
                    "取帧超时（" + binding_value(node, "timeout_ms") + "）不是 1–60000 ms 的固定整数。");
                continue;
            }
            const auto local = CameraAcquisitionSettings{*mode == "Single" ? CameraMode::Single :
                *mode == "Continuous" ? CameraMode::Continuous : *mode == "Software" ? CameraMode::Software : CameraMode::Hardware,
                std::chrono::milliseconds{ms}};
            auto effective=local;
            if(!acquisition_node && saved) {
                if(!parameter(node,"mode").fixed) effective.mode=saved->mode;
                if(!timeout.fixed) effective.timeout=saved->timeout;
            }
            sources.push_back({location,effective,&node,nullptr,acquisition_node});
        }
    }
    if (sources.empty()) { return; }
    const bool different = std::ranges::any_of(sources, [&](const auto& s) { return s.settings != sources.front().settings; });
    if (different || report.conflicts.size() != first_issue) {
        for (const auto& s : sources) {
            if (std::any_of(report.conflicts.begin() + first_issue, report.conflicts.end(),
                [&](const auto& item) { return item.source == s.location; })) { continue; }
            problem(s.location, describe(s.settings) + (different ? "。与其他引用不一致，本设备未迁移。" : "。另有引用无法确认，本设备未迁移。"));
        }
        return;
    }
    const auto effective = sources.front().settings;
    if (!saved) {
        const auto base = camera_base_settings(resource);
        if (std::holds_alternative<Diagnostic>(base)) { problem(resource.name,"基础参数无效，未迁移。"); return; }
        auto upgraded = camera_device_config(std::get<std::string>(serial), std::get<unsigned>(strobe), effective,
            std::get<std::optional<CameraConnectionSettings>>(connection), std::get<std::optional<CameraBaseSettings>>(base));
        if (std::holds_alternative<Diagnostic>(upgraded)) {
            problem(resource.name, "无法保留现有设备配置，未进行转换。");
            return;
        }
        std::get<DeviceResource>(resource.location).configuration = std::get<ConfigValue>(std::move(upgraded));
        report.applied.push_back({resource.id, "相机「" + resource.name + "」", "统一采用" + describe(effective) + "。连接策略和频闪配置保持不变。"});
    }
    for (auto& s : sources) {
        bool changed{};
        if (s.node) {
            if (s.legacy) { detail::migrate_image_source(*s.node, detail::LegacyImageSource::Acquire); }
            const auto count = std::erase_if(s.node->bindings, [](const auto& b) {
                const auto* p = std::get_if<ParameterId>(&b.target);
                return p && (p->text() == "mode" || p->text() == "timeout_ms");
            });
            changed = count || s.legacy || !saved;
        } else if (s.trigger && !s.trigger->settings_from_device) {
            s.trigger->settings_from_device = true;
            // No local mode or timeout is written for a device-sourced trigger.
            s.trigger->mode = CameraMode::Single;
            s.trigger->timeout_ms = 1000;
            changed = true;
        }
        if (changed) { report.applied.push_back({resource.id, s.location, "改为引用相机的" + describe(s.settings) + "。"}); }
    }
}
}

void migrate_camera_devices(workflow::Solution& draft, DeviceMigrationReport& report)
{
    std::set<core::ResourceId> candidates;
    for (const auto& flow : draft.workflows) {
        if (flow.trigger && flow.trigger->camera) { candidates.insert(flow.trigger->camera->device); }
        for (const auto& node : flow.nodes) {
            bool bound = false;
            for (const auto& slot : node.resources) {
                if (slot.slot.text() == "camera") { candidates.insert(slot.resource.id); bound = true; }
            }
            const auto* tool = std::get_if<workflow::ToolConfiguration>(&node.configuration);
            if (bound || !tool || tool->config_version != 1) { continue; }
            const bool active = tool->type.text() == "visionpro.camera.acquire" ||
                (tool->type.text() == "visionpro.image.source" &&
                    choice(node, "source_type", "visionpro.image.source.source_type", {"Local", "Camera", "SDK"}) == "Camera" &&
                    choice(node, "camera_input", "visionpro.image.source.camera_input", {"Acquire", "Delivered"}) == "Acquire");
            if (active) {
                report.conflicts.push_back({std::nullopt, "流程「" + flow.name + "」(" + flow.id.to_string() + ") / 节点「" +
                    node.name + "」(" + node.id.to_string() + ")", "主动采图未绑定设备，无法确定应迁入哪台相机。保留节点原配置。"});
            }
        }
    }
    for (auto& resource : draft.resources) {
        const auto* device = std::get_if<core::DeviceResource>(&resource.location);
        const bool known = device && device->adapter.text().starts_with("visionpro.camera.");
        if (!candidates.erase(resource.id) && !known) { continue; }
        if (std::ranges::count(draft.resources, resource.id, &core::ResourceDefinition::id) != 1) {
            report.conflicts.push_back({resource.id, resource.name, "资源 ID 重复，无法唯一确定相机。"});
        } else { migrate_one(draft, resource, report); }
    }
    for (const auto& id : candidates) { report.conflicts.push_back({id, "相机 " + id.to_string(), "引用的设备不在方案资源表中。"}); }
}
} // namespace visionpro::infrastructure
