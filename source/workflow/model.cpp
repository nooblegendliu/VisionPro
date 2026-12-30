#include <visionpro/core/communication_adapter.hpp>
#include <visionpro/workflow/named_send.hpp>
#include <visionpro/workflow/model.hpp>
#include <visionpro/workflow/frame_grabber_limits.hpp>
#include <visionpro/core/text.hpp>
#include "model_shape.hpp"

#include <visionpro/core/send_pattern.hpp>
#include <algorithm>
#include <cmath>
#include <limits>
#include <map>
#include <set>
#include <tuple>
#include <type_traits>

namespace visionpro::workflow {
core::ToolDescriptor specialize_tool(const core::ToolDescriptor& descriptor, const Node& node)
{
    auto selected = descriptor;
    if (!descriptor.specialize) { return selected; }
    std::vector<core::FixedToolParameter> parameters;
    for (const auto& binding : node.bindings) {
        const auto* id = std::get_if<core::ParameterId>(&binding.target);
        if (!id || binding.sources.size() != 1) { continue; }
        const auto* constant = std::get_if<core::ConfigValue>(&binding.sources.front());
        if (!constant) { continue; }
        const auto declared = std::ranges::find(descriptor.parameters, *id, &core::ParameterDescriptor::id);
        if (declared != descriptor.parameters.end() && declared->binding.time == core::BindingTime::SnapshotBuild) {
            parameters.push_back({*id, *constant});
        }
    }
    std::vector<core::ToolResourceBinding> resources;
    for (const auto& binding : node.resources) { resources.push_back({binding.slot, binding.resource}); }
    descriptor.specialize(selected, parameters, resources);
    return selected;
}
namespace {
using Check = core::Result<std::monostate>;
using detail::Parents;
core::Diagnostic error(core::ErrorCode code, std::string message)
{ return {code, core::Severity::Error, {}, std::move(message)}; }
bool failed(const Check& checked) { return std::holds_alternative<core::Diagnostic>(checked); }
bool valid_name(const std::string& name)
{ return !name.empty() && name.find('\0') == std::string::npos && core::is_valid_utf8(name); }

core::Result<Parents> parent_map(const Workflow& workflow)
{
    const auto fail = [&](core::NodeId node, std::string message) {
        auto result = error(core::ErrorCode::InvalidContainment, std::move(message));
        result.location.workflow = workflow.id;
        result.location.node = node;
        return result;
    };
    std::map<core::NodeId, const Node*> nodes;
    for (const auto& node : workflow.nodes) {
        if (!nodes.emplace(node.id, &node).second) { return fail(node.id, "Containment requires unique node identities."); }
    }
    Parents parents;
    for (const auto& link : workflow.containment) {
        const auto parent = nodes.find(link.parent);
        if (parent == nodes.end() || !nodes.contains(link.child) || link.parent == link.child
            || !std::holds_alternative<GroupConfiguration>(parent->second->configuration)
            || !parents.emplace(link.child, link.parent).second) {
            return fail(link.child, "Each contained node needs one existing Group parent; self ownership is forbidden.");
        }
    }
    for (const auto& [child, parent] : parents) {
        std::set<core::NodeId> visited{child};
        auto next = parent;
        while (true) {
            if (!visited.insert(next).second) { return fail(child, "Containment cannot form a cycle."); }
            const auto entry = parents.find(next);
            if (entry == parents.end()) { break; }
            next = entry->second;
        }
    }
    return parents;
}

std::vector<core::NodeId> direct_children(const Workflow& workflow, const Parents& parents,
    const std::optional<core::NodeId>& parent)
{
    std::vector<core::NodeId> result;
    for (const auto& node : workflow.nodes) {
        const auto found = parents.find(node.id);
        if ((!parent && found == parents.end()) || (parent && found != parents.end() && found->second == *parent)) {
            result.push_back(node.id);
        }
    }
    return result;
}

Check mappings(const PublicInterface& interface, const std::vector<OutputMapping>& outputs)
{
    std::set<core::OutputId> mapped;
    for (const auto& mapping : outputs) {
        if (!mapped.insert(mapping.output).second
            || std::ranges::find(interface.outputs, mapping.output, &core::OutputDescriptor::id) == interface.outputs.end()) {
            auto result = error(core::ErrorCode::InvalidModel, "Export targets must be unique, declared public output identities.");
            result.location.output = mapping.output;
            return result;
        }
        if (std::ranges::any_of(mapping.source.selector, [](const auto& step) { return std::holds_alternative<DynamicElementSelection>(step); })) {
            auto result = error(core::ErrorCode::InvalidSelector, "A public export mapping requires a fixed selector.");
            result.location.output = mapping.output;
            return result;
        }
        if (const auto* field = std::get_if<SystemField>(&mapping.source.output)) {
            switch (*field) {
            case SystemField::ExecutionStatus: case SystemField::Judgement:
            case SystemField::Diagnostics: case SystemField::Elapsed: break;
            default: return error(core::ErrorCode::InvalidModel, "Export references an unknown system field.");
            }
        }
    }
    return std::monostate{};
}

Check entry_check(const Workflow& workflow, const Parents& parents, const std::optional<core::NodeId>& parent,
    const std::vector<core::NodeId>& entries)
{
    const auto candidates = direct_children(workflow, parents, parent);
    std::set<core::NodeId> seen;
    for (const auto& entry : entries) {
        if (!seen.insert(entry).second || std::ranges::find(candidates, entry) == candidates.end()) {
            auto result = error(core::ErrorCode::InvalidModel, "Entry identities must be unique, existing nodes in this immediate scope.");
            result.location.node = entry;
            return result;
        }
    }
    return std::monostate{};
}

Check control_mappings(const PublicInterface& interface, const std::vector<ControlOutputMapping>& mappings)
{
    std::set<core::ControlOutputId> targets;
    for (const auto& mapping : mappings) {
        if (!targets.insert(mapping.output).second || std::ranges::find(interface.control_outputs,
            mapping.output, &core::ControlOutputDescriptor::id) == interface.control_outputs.end()) {
            return error(core::ErrorCode::InvalidModel, "Control export targets must be unique, declared public control outlets.");
        }
    }
    return std::monostate{};
}

Check validate_loop(const GroupConfiguration& group, const Node& node, const Parents& parents)
{
    const auto& loop = *group.loop;
    if (loop.step == 0 || loop.interval_ms < 0) {
        return error(core::ErrorCode::ConstraintViolation, "Loop step must be nonzero and interval_ms must be nonnegative.");
    }
    if (!group.interface.control_outputs.empty()) {
        return error(core::ErrorCode::MissingCapability, "Loop regions support only unconditional completion.");
    }
    for (const std::string_view name : {"start", "end", "index"}) {
        const auto input = std::ranges::find_if(group.interface.inputs,
            [&](const auto& descriptor) { return descriptor.id.text() == name; });
        if (input == group.interface.inputs.end() || input->type != core::DataType::integer()) {
            return error(core::ErrorCode::InvalidSchema, "A loop requires Int64 inputs named start, end and index.");
        }
        if (name == "index" && (input->required || std::ranges::find(node.bindings,
                BindingTarget{input->id}, &Binding::target) != node.bindings.end())) {
            auto diagnostic = error(core::ErrorCode::InvalidBinding, "The loop index is assigned internally and cannot have an external binding.");
            diagnostic.location.input = input->id;
            return diagnostic;
        }
    }
    if (loop.break_source) {
        const auto found = parents.find(*loop.break_source);
        if (found == parents.end() || found->second != node.id) {
            return error(core::ErrorCode::ScopeViolation, "The loop break source must be a direct child of the loop.");
        }
    }
    std::set<core::OutputId> exported;
    for (const auto& item : loop.exports) {
        const auto port = std::ranges::find(group.interface.outputs, item.output, &core::OutputDescriptor::id);
        if (port == group.interface.outputs.end() || !exported.insert(item.output).second) {
            return error(core::ErrorCode::InvalidModel, "Each loop export must name a distinct public output.");
        }
        const auto fail_export = [&](std::string message) {
            auto diagnostic = error(core::ErrorCode::TypeMismatch, std::move(message));
            diagnostic.location.output = item.output;
            return diagnostic;
        };
        if (item.mode == LoopExportMode::Sum) {
            if ((port->type.kind() != core::TypeKind::Int64 && port->type.kind() != core::TypeKind::Float64)
                || !item.initial || item.initial->type() != port->type) {
                return fail_export("Sum requires an Int64 or Float64 output and an initial value of the same type.");
            }
        } else {
            if (item.initial) { return fail_export("Only Sum accepts an initial value."); }
            if (item.mode == LoopExportMode::Collect && port->type.kind() != core::TypeKind::List) {
                return fail_export("Collect requires a List output.");
            }
            if (item.mode != LoopExportMode::Collect && item.mode != LoopExportMode::First && item.mode != LoopExportMode::Last) {
                return fail_export("Unknown loop export mode.");
            }
        }
    }
    if (exported.size() != group.interface.outputs.size()) {
        return error(core::ErrorCode::MissingRequiredValue, "Every loop output requires an explicit export mode.");
    }
    return std::monostate{};
}

} // namespace

namespace detail {

core::Result<Parents> validate_containment(const Workflow& workflow)
{ return parent_map(workflow); }

Check validate_workflow_interface_shape(const Workflow& workflow, const Parents& parents)
{
    if (!valid_name(workflow.name)) { return error(core::ErrorCode::InvalidModel, "Workflow names require nonempty UTF-8 without NUL."); }
    if (auto checked = validate_workflow_admission(workflow.admission); failed(checked)) { return checked; }
    if (workflow.run_policy.interval_ms > WorkflowRunPolicy::max_ms ||
        workflow.run_policy.timeout_ms > WorkflowRunPolicy::max_ms) {
        auto issue = error(core::ErrorCode::ConstraintViolation,
            "Workflow interval and timeout must be in the range 0 to 2147483647 ms.");
        issue.location.workflow = workflow.id;
        return issue;
    }
    for (auto checked : {validate_public_interface(workflow.interface), validate_workflow_trigger(workflow), mappings(workflow.interface, workflow.outputs),
        entry_check(workflow, parents, std::nullopt, workflow.entries), control_mappings(workflow.interface, workflow.control_exports)}) {
        if (failed(checked)) { return checked; }
    }
    return std::monostate{};
}

Check validate_node_shape(const Workflow& workflow, const Parents& parents, const Node& node, bool independent)
{
    const auto with_node = [&](Check checked) {
        if (auto* failure = std::get_if<core::Diagnostic>(&checked)) { failure->location.node = node.id; }
        return checked;
    };
    if (!valid_name(node.name) || node.join != JoinPolicy::AllActivated) {
        return with_node(error(core::ErrorCode::InvalidModel, "Node name or join policy is invalid."));
    }
    if (const auto* tool = std::get_if<ToolConfiguration>(&node.configuration)) {
        if (tool->config_version == 0) { return with_node(error(core::ErrorCode::InvalidModel, "Tool configuration version must be positive.")); }
    } else {
        const auto& group = std::get<GroupConfiguration>(node.configuration);
        if (node.execution_policy != NodeExecutionPolicy{}) {
            return with_node(error(core::ErrorCode::MissingCapability, "Execution policies apply to tool nodes only."));
        }
        for (auto checked : {validate_public_interface(group.interface), mappings(group.interface, group.outputs),
            entry_check(workflow, parents, node.id, group.entries), control_mappings(group.interface, group.control_exports)}) {
            if (failed(checked)) { return with_node(std::move(checked)); }
        }
        if (group.loop) {
            if (auto checked = validate_loop(group, node, parents); failed(checked)) { return with_node(std::move(checked)); }
        }
    }
    std::set<BindingTarget> targets;
    for (const auto& binding : node.bindings) {
        if (independent && std::holds_alternative<core::InputId>(binding.target)) { continue; }
        if (auto checked = validate_binding_shape(binding); failed(checked)) { return with_node(std::move(checked)); }
        if (!targets.insert(binding.target).second) {
            auto result = error(core::ErrorCode::InvalidBinding, "A node target cannot have two separately editable bindings.");
            std::visit([&](auto id) {
                if constexpr (std::is_same_v<decltype(id), core::InputId>) { result.location.input = id; }
                else { result.location.parameter = id; }
            }, binding.target);
            return with_node(std::move(result));
        }
    }
    std::set<core::SchemaId> slots;
    for (const auto& resource : node.resources) {
        if (!slots.insert(resource.slot).second) { return with_node(error(core::ErrorCode::InvalidModel, "Node resource slots must be unique.")); }
        if (auto checked = core::validate_resource_reference(resource.resource); failed(checked)) { return with_node(std::move(checked)); }
    }
    return std::monostate{};
}

Check validate_branch_links(const Workflow& workflow, std::optional<core::NodeId> selected)
{
    std::set<core::NodeId> branches;
    for (const auto& node : workflow.nodes) {
        if (selected && *selected != node.id) { continue; }
        const auto* tool = std::get_if<ToolConfiguration>(&node.configuration);
        if (tool && tool->type.text() == "visionpro.logic.branch") { branches.insert(node.id); }
    }
    if (branches.empty()) { return std::monostate{}; }
    // Count the error outlet too. It must not provide a second path to a business target.
    std::set<std::pair<core::NodeId, core::NodeId>> connections;
    for (const auto& link : workflow.control_links) {
        if (branches.contains(link.source) && !connections.emplace(link.source, link.target).second) {
            auto issue = error(core::ErrorCode::InvalidControlLink, "同一分支与同一目标模块之间只允许一条控制连线。");
            issue.location.workflow = workflow.id;
            issue.location.node = link.source;
            issue.location.control_link = link.id;
            return issue;
        }
    }
    return std::monostate{};
}

Check validate_workflow_shape(const Workflow& workflow)
{
    if (auto checked = validate_branch_links(workflow); failed(checked)) { return checked; }
    auto ownership = validate_containment(workflow);
    if (const auto* failure = std::get_if<core::Diagnostic>(&ownership)) { return *failure; }
    const auto& parents = std::get<Parents>(ownership);
    if (auto checked = validate_workflow_interface_shape(workflow, parents); failed(checked)) { return checked; }
    for (const auto& node : workflow.nodes) {
        if (auto checked = validate_node_shape(workflow, parents, node); failed(checked)) { return checked; }
    }
    return std::monostate{};
}

} // namespace detail

const Workflow* find_workflow(const Solution& solution, const core::WorkflowId& id) noexcept
{
    const auto found = std::ranges::find(solution.workflows, id, &Workflow::id);
    return found == solution.workflows.end() ? nullptr : &*found;
}
const Node* find_node(const Workflow& workflow, const core::NodeId& id) noexcept
{
    const auto found = std::ranges::find(workflow.nodes, id, &Node::id);
    return found == workflow.nodes.end() ? nullptr : &*found;
}

core::Result<std::vector<core::NodeId>> children(const Workflow& workflow, std::optional<core::NodeId> parent)
{
    auto ownership = parent_map(workflow);
    if (const auto* failure = std::get_if<core::Diagnostic>(&ownership)) { return *failure; }
    if (parent) {
        const auto* node = find_node(workflow, *parent);
        if (!node || !std::holds_alternative<GroupConfiguration>(node->configuration)) {
            auto result = error(core::ErrorCode::InvalidContainment, "Child enumeration requires an existing Group parent.");
            result.location.workflow = workflow.id; result.location.node = *parent;
            return result;
        }
    }
    return direct_children(workflow, std::get<Parents>(ownership), parent);
}

core::Result<std::vector<core::NodeId>> descendants(const Workflow& workflow, const core::NodeId& group)
{
    auto first = children(workflow, group);
    if (const auto* failure = std::get_if<core::Diagnostic>(&first)) { return *failure; }
    const auto parents = std::get<Parents>(parent_map(workflow));
    std::vector<core::NodeId> result;
    auto pending = std::get<std::vector<core::NodeId>>(first);
    std::ranges::reverse(pending);
    while (!pending.empty()) {
        const auto node = pending.back(); pending.pop_back(); result.push_back(node);
        auto nested = direct_children(workflow, parents, node);
        pending.insert(pending.end(), nested.rbegin(), nested.rend());
    }
    return result;
}

Check validate_public_interface(const PublicInterface& interface)
{
    const auto contextualize = [&](Check checked) {
        if (auto* failure = std::get_if<core::Diagnostic>(&checked)) { failure->location.schema = interface.id; }
        return checked;
    };
    if (interface.version == 0) { return contextualize(error(core::ErrorCode::InvalidSchema, "Public Schema version must be positive.")); }
    std::set<core::InputId> inputs;
    for (const auto& input : interface.inputs) {
        if (!inputs.insert(input.id).second) {
            auto result = error(core::ErrorCode::DuplicateIdentity, "Public input identities must be unique.");
            result.location.input = input.id; return contextualize(std::move(result));
        }
        if (auto checked = core::validate_input_descriptor(input); failed(checked)) { return contextualize(std::move(checked)); }
    }
    std::set<core::OutputId> outputs;
    for (const auto& output : interface.outputs) {
        if (!outputs.insert(output.id).second) {
            auto result = error(core::ErrorCode::DuplicateIdentity, "Public output identities must be unique.");
            result.location.output = output.id; return contextualize(std::move(result));
        }
        if (auto checked = core::validate_output_descriptor(output); failed(checked)) { return contextualize(std::move(checked)); }
    }
    std::set<core::ControlOutputId> controls;
    for (const auto& output : interface.control_outputs) {
        if (!controls.insert(output.id).second || !valid_name(output.display_name)) {
            return contextualize(error(core::ErrorCode::InvalidSchema, "Public control outlets require unique identities and valid names."));
        }
    }
    return std::monostate{};
}

Check validate_workflow_admission(const WorkflowAdmission& admission)
{
    if (admission.max_in_flight == 0) {
        return error(core::ErrorCode::InvalidModel, "A workflow needs at least one in-flight slot.");
    }
    if (admission.overflow != AdmissionOverflow::Busy && admission.overflow != AdmissionOverflow::Reject) {
        return error(core::ErrorCode::InvalidModel, "Unknown workflow admission overflow policy.");
    }
    return std::monostate{};
}

Check validate_node_execution_policy(const NodeExecutionPolicy& policy, const core::ToolDescriptor& tool)
{
    if (policy.max_retries && tool.execution.retry == core::ToolRetry::Never) {
        return error(core::ErrorCode::MissingCapability, "The tool does not support automatic retries.");
    }
    if (policy.error_output && std::ranges::find(tool.control_outputs, *policy.error_output,
            &core::ControlOutputDescriptor::id) != tool.control_outputs.end()) {
        return error(core::ErrorCode::InvalidControlLink, "The error outlet must differ from every success outlet.");
    }
    return std::monostate{};
}

Check validate_workflow_trigger(const Workflow& workflow)
{
    if (!workflow.trigger) { return std::monostate{}; }
    const auto& trigger = *workflow.trigger;
    const auto fail = [&](core::ErrorCode code, std::string message, std::optional<core::InputId> input = {}) {
        auto result = error(code, std::move(message));
        result.location.workflow = workflow.id;
        result.location.input = input;
        return result;
    };
    switch (trigger.mode) {
    case TriggerMode::Continuous:
        if (!trigger.interval_ms) { return fail(core::ErrorCode::ConstraintViolation, "A continuous trigger requires a positive interval."); }
        break;
    case TriggerMode::External:
        if (trigger.interval_ms) { return fail(core::ErrorCode::ConstraintViolation, "An external trigger requires a zero interval."); }
        break;
    default: return fail(core::ErrorCode::InvalidModel, "Unknown workflow trigger mode.");
    }
    const auto& inputs = workflow.interface.inputs;
    const auto frame = std::ranges::find(inputs, trigger.frame_input, &core::InputDescriptor::id);
    if (frame == inputs.end()) { return fail(core::ErrorCode::UnknownTarget, "The trigger frame input is absent.", trigger.frame_input); }
    if (frame->type != core::DataType::integer()) {
        return fail(core::ErrorCode::TypeMismatch, "The trigger frame input must have type Int64.", frame->id);
    }
    if (const auto& camera = trigger.camera) {
        if (trigger.mode != TriggerMode::External || (!camera->settings_from_device && (camera->timeout_ms == 0 || camera->timeout_ms > 60000))) {
            return fail(core::ErrorCode::ConstraintViolation, "Camera entries require external admission and a timeout of 1..60000 ms.");
        }
        if (!camera->settings_from_device) {
            switch (camera->mode) {
            case core::CameraMode::Single: case core::CameraMode::Continuous:
            case core::CameraMode::Software: case core::CameraMode::Hardware: break;
            default: return fail(core::ErrorCode::InvalidEnumValue, "Unknown camera acquisition mode.");
            }
        }
        const auto image = std::ranges::find(inputs, camera->image_input, &core::InputDescriptor::id);
        if (image == inputs.end() || image->type != core::DataType::image()) {
            return fail(core::ErrorCode::TypeMismatch, "A camera entry requires an Image public input.", camera->image_input);
        }
        if ((image->semantics.unit != core::MeasurementUnit::Unspecified && image->semantics.unit != core::MeasurementUnit::Pixel)
            || (image->semantics.coordinate_system && *image->semantics.coordinate_system != camera->coordinate_frame)) {
            return fail(core::ErrorCode::CoordinateMismatch, "Camera image input must accept the configured pixel frame.", camera->image_input);
        }
    }
    for (const auto& input : inputs) {
        if (trigger.camera && trigger.camera->image_input == input.id) { continue; }
        if (input.id != frame->id && (input.required || !input.default_value)) {
            return fail(core::ErrorCode::MissingRequiredValue, "Other public inputs of a triggered workflow must declare defaults.", input.id);
        }
    }
    return std::monostate{};
}

bool result_variable_compatible(const core::DataType& output, const core::DataType& variable) noexcept
{
    return variable == output || (variable.kind() == core::TypeKind::Optional && *variable.element_type() == output);
}

const std::vector<core::GlobalVariableDefinition>& local_variable_definitions(const Workflow& flow, core::NodeId node) noexcept
{
    const auto parent = std::ranges::find(flow.containment, node, &Containment::child);
    if (parent == flow.containment.end()) { return flow.local_variables; }
    const auto* owner = find_node(flow, parent->parent);
    if (const auto* group = owner ? std::get_if<GroupConfiguration>(&owner->configuration) : nullptr) { return group->local_variables; }
    static const std::vector<core::GlobalVariableDefinition> empty;
    return empty;
}

Check validate_communication_event_shape(const Solution& solution, const CommunicationEventRule& rule)
{
    const auto fail = [&](core::ErrorCode code, std::string message,
        std::optional<core::WorkflowId> flow = {}, std::optional<core::InputId> input = {}) {
        auto d = error(code, "通信事件 " + rule.name + " [" + rule.id.to_string() + "] " + message);
        d.location.solution = solution.id; d.location.resource = rule.device;
        d.location.workflow = flow; d.location.input = input;
        return d;
    };
    if (!valid_name(rule.name)) { return fail(core::ErrorCode::InvalidModel, "需要有效的事件名称。"); }
    if(rule.switch_solution && (rule.switch_solution->empty() || !core::is_valid_utf8(*rule.switch_solution)))
        return fail(core::ErrorCode::InvalidValue,"切换方案需要有效路径。");
    const auto definition = std::ranges::find(solution.resources, rule.device, &core::ResourceDefinition::id);
    if (definition == solution.resources.end()) { return fail(core::ErrorCode::ResourceNotFound, "来源设备不存在。"); }
    const auto* device = std::get_if<core::DeviceResource>(&definition->location);
    const auto* tcp = std::get_if<TcpFrameEvent>(&rule.source);
    if (tcp && tcp->uploaded && rule.targets.empty() && !rule.all_workflows && !rule.switch_solution) {
        return fail(core::ErrorCode::MissingRequiredValue,"上传字符串触发需要至少一项执行动作。");
    }
    if (definition->kind != core::ResourceKind::Device || !device ||
        !(tcp ? (core::is_byte_communication_adapter(device->adapter.text()) ||
            (tcp->uploaded && core::is_plc_communication_adapter(device->adapter.text()))) : core::is_plc_communication_adapter(device->adapter.text()))) {
        return fail(core::ErrorCode::ResourceKindMismatch, "事件来源与所选设备协议不符。");
    }
    if (tcp && tcp->uploaded && (tcp->parser || rule.reply)) {
        return fail(core::ErrorCode::InvalidValue, "上传字符串触发不设置解析或设备回复。");
    }
    if (tcp && tcp->equals && tcp->equals->size() > communication_event_max_bytes) {
        return fail(core::ErrorCode::SizeOverflow, "TCP 匹配正文超过 64 KiB。");
    }
    const auto* parser = tcp && tcp->parser ? &*tcp->parser : nullptr;
    const auto* plc = std::get_if<PlcPollEvent>(&rule.source);
    const auto* fields = parser ? &parser->columns : plc && !plc->columns.empty() ? &plc->columns : nullptr;
    if (parser && (parser->columns.empty() || (parser->options.format==EventInputFormat::Text && (parser->delimiter.empty() || !core::is_valid_utf8(parser->delimiter))))) {
        return fail(core::ErrorCode::InvalidValue, "按列解析需要非空 UTF-8 分隔符和至少一个字段。");
    }
    const auto options=parser ? parser->options : plc ? plc->options : EventMatchOptions{};
    if(options.format!=EventInputFormat::Text && options.length && *options.length>512)
        return fail(core::ErrorCode::ConstraintViolation,"字节长度比对最多 512 字节。");
    if(plc && options.format==EventInputFormat::Text) return fail(core::ErrorCode::InvalidValue,"寄存器解析需要字节格式。");
    if (fields) {
        std::set<core::FieldId> ids;
        for (const auto& field : *fields) {
            if (!valid_name(field.name)) return fail(core::ErrorCode::InvalidValue,"字段需要有效名称。");
            if (!ids.insert(field.id).second) return fail(core::ErrorCode::DuplicateIdentity,"解析字段 ID 重复。");
            if (field.slice.has_value() != (options.format!=EventInputFormat::Text) || (field.type==EventColumnType::Bytes && !field.slice))
                return fail(core::ErrorCode::InvalidValue,"按字节解析需要为每个字段指定范围。");
            const bool edge=field.comparison==EventComparison::Rising || field.comparison==EventComparison::Falling;
            if((edge && (field.type!=EventColumnType::Int64 || field.condition)) ||
               (!edge && field.comparison!=EventComparison::Equal && !field.condition))
                return fail(core::ErrorCode::InvalidValue,"变化沿需要整数字段；数值比较需要配置比较值。");
            if(field.type==EventColumnType::Bytes && field.condition) {
                const auto* hex=std::get_if<std::string>(&*field.condition);
                if(!hex || !core::decode_hex(*hex)) return fail(core::ErrorCode::InvalidValue,"字节比较值应为十六进制。");
            }
            if (field.slice) {
                const auto& s=*field.slice;
                if (!s.size || (field.type!=EventColumnType::Bytes && (s.swap_bytes || s.reverse_words) && s.size%2) ||
                    (field.type==EventColumnType::Int64 && s.size!=1 && s.size!=2 && s.size!=4) ||
                    (field.type==EventColumnType::Float64 && s.size!=4 && s.size!=8))
                    return fail(core::ErrorCode::InvalidValue,"字段「"+field.name+"」的字节数与类型或字序不符。");
            }
            if (field.condition) {
                const auto& c=*field.condition;
                const auto* i=std::get_if<EventIntegerBounds>(&c);
                const auto* f=std::get_if<EventRealBounds>(&c);
                if ((field.type==EventColumnType::Text && !std::holds_alternative<std::string>(c)) ||
                    (field.type==EventColumnType::Int64 && (!i || i->min>i->max)) ||
                    (field.type==EventColumnType::Float64 && (!f || !std::isfinite(f->min) || !std::isfinite(f->max) || f->min>f->max)))
                    return fail(core::ErrorCode::InvalidValue,"字段「"+field.name+"」的匹配条件无效。");
            }
        }
    }
    if (rule.reply) {
        const auto* raw = std::get_if<TcpEventReply>(&*rule.reply);
        if ((raw != nullptr) != (tcp != nullptr)) return fail(core::ErrorCode::ResourceKindMismatch, "回复必须与事件来源设备协议一致。");
        if (raw && raw->pattern) {
            if (!raw->bytes.empty() || !fields) return fail(core::ErrorCode::InvalidValue,"字段回复需要字段解析规则。");
            auto pattern=core::parse_send_pattern(*raw->pattern,false);
            if (const auto* issue=std::get_if<core::Diagnostic>(&pattern)) return fail(issue->code,issue->message);
            for (const auto& param:std::get<core::SendPattern>(pattern).fields) {
                const auto col=std::ranges::find_if(*fields,[&](const auto& c){return c.id.text()==param.id.text();});
                if (col==fields->end() || event_column_type(col->type)!=param.type)
                    return fail(core::ErrorCode::TypeMismatch,"回复引用的字段不存在或类型不匹配。");
            }
        } else if (raw && (raw->bytes.empty() || raw->bytes.size() > communication_event_max_bytes))
            return fail(core::ErrorCode::ConstraintViolation, "TCP 固定回复的长度必须为 1～65536 字节。");
    }
    std::set<std::pair<core::WorkflowId,std::optional<core::NodeId>>> seen;
    for (const auto& target : rule.targets) {
        const auto* flow = find_workflow(solution, target.workflow);
        if (!flow || (target.node && !find_node(*flow, *target.node))) {
            auto issue = fail(core::ErrorCode::UnknownTarget, flow ? "模块不存在。" : "目标流程不存在。", target.workflow);
            issue.location.node = target.node;
            return issue;
        }
        if(target.reset_state && !target.node) return fail(core::ErrorCode::UnknownTarget,"模块动作需要指定模块。",flow->id);
        if (!seen.emplace(flow->id,target.node).second) { return fail(core::ErrorCode::DuplicateIdentity, "同一事件不能重复添加同一目标流程。", flow->id); }
        if(target.node) {
            // Tool input schemas live in the registry and are checked by RunRequest.
            if(target.reset_state && (!target.fields.empty() || target.input))
                return fail(core::ErrorCode::InvalidValue,"重置模块状态不接受数据输入。");
            if(!target.fields.empty() && (!fields || std::ranges::any_of(target.fields,[&](const auto& m){
                return std::ranges::find(*fields,m.field,&EventColumn::id)==fields->end();})))
                return fail(core::ErrorCode::InvalidValue,"模块输入所用的字段已移除。");
            continue;
        }
        std::set<core::InputId> bound;
        if ((fields && target.input) || (!fields && !target.fields.empty())) {
            return fail(core::ErrorCode::TypeMismatch, "输入映射与报文解析方式不一致。", flow->id);
        }
        if (target.input) {
            bound.insert(*target.input);
            const auto input = std::ranges::find(flow->interface.inputs, *target.input, &core::InputDescriptor::id);
            if (input == flow->interface.inputs.end()) { return fail(core::ErrorCode::UnknownTarget, "目标公开输入不存在。", flow->id, target.input); }
            if (input->type != (tcp ? core::DataType::binary() : core::DataType::integer())) {
                return fail(core::ErrorCode::TypeMismatch, tcp ? "接收 TCP 正文的公开输入必须是 Binary。" : "接收寄存器数值的公开输入必须是 Int64。", flow->id, target.input);
            }
        }
        for (const auto& m : target.fields) {
            const auto column = std::ranges::find(*fields,m.field,&EventColumn::id);
            const auto input = std::ranges::find(flow->interface.inputs,m.input,&core::InputDescriptor::id);
            if (column == fields->end() || input == flow->interface.inputs.end()) {
                return fail(core::ErrorCode::UnknownTarget, "关联的字段或流程公开输入不存在。",flow->id,m.input);
            }
            if (!bound.insert(m.input).second) { return fail(core::ErrorCode::DuplicateIdentity,"同一流程输入不能接收两个字段。",flow->id,m.input); }
            if (input->type != event_column_type(column->type)) {
                return fail(core::ErrorCode::TypeMismatch,"字段「"+column->name+"」与流程输入类型不一致。",flow->id,m.input);
            }
        }
        for (const auto& input : flow->interface.inputs) {
            if (!bound.contains(input.id) && (input.required || !input.default_value)) {
                return fail(core::ErrorCode::MissingRequiredValue, "未映射的公开输入必须为非必填并提供默认值。", flow->id, input.id);
            }
        }
    }
    return std::monostate{};
}

Check validate_camera_trigger_route_shape(const Solution& solution, const CameraTriggerRoute& route)
{
    const auto fail = [&](core::ErrorCode code, std::string message, std::optional<core::WorkflowId> flow = {}) {
        auto d = error(code, std::move(message));
        d.location.solution = solution.id; d.location.resource = route.camera; d.location.workflow = flow; return d;
    };
    const auto resource = std::ranges::find(solution.resources, route.camera, &core::ResourceDefinition::id);
    if (resource == solution.resources.end()) { return fail(core::ErrorCode::ResourceNotFound, "分派顺序所引用的相机不存在。"); }
    const auto* device = std::get_if<core::DeviceResource>(&resource->location);
    if (resource->kind != core::ResourceKind::Device || !device ||
        (device->adapter.text() != "visionpro.camera.simulated" && device->adapter.text() != "visionpro.camera.mvs")) {
        return fail(core::ErrorCode::ResourceKindMismatch, "硬触发分派必须引用相机设备。");
    }
    if (route.workflows.empty()) { return fail(core::ErrorCode::MissingRequiredValue, "相机硬触发配置缺少流程引用。"); }
    std::set<core::WorkflowId> seen;
    std::optional<core::CoordinateSystemId> coordinates;
    std::optional<std::uint32_t> legacy_timeout;
    for (const auto id : route.workflows) {
        if (!seen.insert(id).second) { return fail(core::ErrorCode::DuplicateIdentity, "同一相机的分派顺序中流程重复。", id); }
        const auto* flow = find_workflow(solution, id);
        if (!flow) { return fail(core::ErrorCode::UnknownTarget, "相机硬触发的候选流程不存在。", id); }
        if (!flow->trigger || flow->trigger->mode != TriggerMode::External || !flow->trigger->camera ||
            flow->trigger->camera->device != route.camera) {
            return fail(core::ErrorCode::InvalidResource, "候选流程必须使用选定相机作为外部触发来源。", id);
        }
        if (auto shape = validate_workflow_trigger(*flow); auto* d = std::get_if<core::Diagnostic>(&shape)) {
            d->location.resource = route.camera; d->location.solution = solution.id; return shape;
        }
        const auto& binding = *flow->trigger->camera;
        const auto frame = std::ranges::find(solution.coordinates, binding.coordinate_frame, &core::CoordinateFrameDefinition::id);
        if (frame == solution.coordinates.end() || frame->unit != core::MeasurementUnit::Pixel) {
            return fail(core::ErrorCode::CoordinateMismatch, "分派所用的图像坐标系必须在方案中定义且单位为像素。", id);
        }
        if (coordinates && *coordinates != binding.coordinate_frame) {
            return fail(core::ErrorCode::CoordinateMismatch, "共享同一帧的候选流程必须使用同一图像坐标系。", id);
        }
        coordinates = binding.coordinate_frame;
        if (binding.settings_from_device) { continue; }
        if (binding.mode != core::CameraMode::Hardware || (legacy_timeout && *legacy_timeout != binding.timeout_ms)) {
            return fail(core::ErrorCode::ConstraintViolation, "候选流程须使用硬触发，且同一采集流的取帧超时须一致。", id);
        }
        legacy_timeout = binding.timeout_ms;
    }
    return std::monostate{};
}

namespace {
Check validate_module_display(const Workflow& flow, const Node& owner, const NodePlacement& placement)
{
    const auto parent = [&](core::NodeId node) -> std::optional<core::NodeId> {
        const auto found = std::ranges::find(flow.containment, node, &Containment::child);
        if (found == flow.containment.end()) { return {}; }
        return found->parent;
    };
    const auto scope = parent(placement.node);
    const auto local = [&](const IndexOutputReference& source) {
        return source.workflow == flow.id && find_node(flow, source.node) && parent(source.node) == scope;
    };
    std::set<core::SchemaId> items;
    const auto layer = [&](const auto& entry) -> Check {
        if (!items.insert(entry.item).second) {
            return error(core::ErrorCode::DuplicateIdentity, "Display layer IDs must be unique across graphics and text.");
        }
        if (!entry.layer.style.valid()) {
            return error(core::ErrorCode::ConstraintViolation, "A display layer has an invalid color, opacity or thickness.");
        }
        return std::monostate{};
    };
    for (const auto& graphic : placement.display.graphics) {
        if (auto checked = layer(graphic); failed(checked)) { return checked; }
    }
    const auto* tool = std::get_if<ToolConfiguration>(&owner.configuration);
    const bool formatted = tool && tool->type.text() == "visionpro.logic.format" && tool->config_version == 2;
    for (const auto& text : placement.display.texts) {
        if (auto checked = layer(text); failed(checked)) { return checked; }
        const bool format_caption = formatted && text.item.text() == "text";
        if (text.font_size < 1 || text.font_size > (format_caption ? 4096 : 512)
            || (!format_caption && (text.text_x < 0 || text.text_y < 0))
            || !core::is_valid_utf8(text.caption)) {
            return error(core::ErrorCode::ConstraintViolation, format_caption
                ? "格式化显示文本需要有效的 UTF-8 内容和 1 至 4096 的字号。"
                : "Display text needs UTF-8, a font size of 1 to 512 and nonnegative coordinates.");
        }
        const auto check_reference = [&](const IndexOutputReference& source) -> Check {
            if (!local(source)) {
                return error(core::ErrorCode::ScopeViolation, "Display text must reference a node in the same workflow and scope.");
            }
            if (const auto* field = std::get_if<SystemField>(&source.output)) {
                switch (*field) {
                case SystemField::ExecutionStatus: case SystemField::Judgement:
                case SystemField::Diagnostics: case SystemField::Elapsed: break;
                default: return error(core::ErrorCode::InvalidEnumValue, "Display text references an unknown system field.");
                }
            }
            return std::monostate{};
        };
        for (const auto* source : {&text.text_x_source, &text.text_y_source, &text.caption_source}) {
            if (!*source) { continue; }
            if (auto checked = check_reference(**source); failed(checked)) { return checked; }
        }
        std::set<std::string_view> tokens;
        for (const auto& field : text.fields) {
            const auto& token = field.token;
            if (text.caption_source || text.append_judgement || token.size() < 3 || token.front() != '{'
                || token.back() != '}' || token.find_first_of("{}", 1) != token.size() - 1
                || text.caption.find(token) == std::string::npos || !tokens.insert(token).second) {
                return error(core::ErrorCode::ConstraintViolation, "Display fields must uniquely identify placeholders in the text template.");
            }
            if (auto checked = check_reference(field.source); failed(checked)) { return checked; }
        }
    }
    std::set<std::tuple<core::NodeId, core::OutputId, core::SchemaId>> upstream;
    for (const auto& entry : placement.display.upstream) {
        const auto& ref = entry.source;
        const auto* port = std::get_if<core::OutputId>(&ref.output);
        if (!port || !ref.selector.empty()) {
            return error(core::ErrorCode::InvalidSelector, "An upstream display layer needs a complete output port.");
        }
        if (!local(ref) || ref.node == placement.node) {
            return error(core::ErrorCode::ScopeViolation, "An upstream display layer requires another node in the same workflow and scope.");
        }
        if (!upstream.emplace(ref.node, *port, entry.item).second) {
            return error(core::ErrorCode::DuplicateIdentity, "An upstream display layer occurs twice for the same source output.");
        }
        if (entry.style && !entry.style->valid()) {
            return error(core::ErrorCode::ConstraintViolation, "An upstream display layer has an invalid style.");
        }
    }
    return std::monostate{};
}
} // namespace

bool is_camera_resource(const core::ResourceDefinition& resource) noexcept
{
    const auto* device = std::get_if<core::DeviceResource>(&resource.location);
    return resource.kind == core::ResourceKind::Device && device &&
        (device->adapter.text() == "visionpro.camera.mvs" || device->adapter.text() == "visionpro.camera.simulated");
}

namespace {
core::Result<core::CameraId> next_camera_id(const std::set<core::CameraId>& used, core::CameraId first)
{
    while (used.contains(first)) {
        if (first == std::numeric_limits<core::CameraId>::max()) {
            return error(core::ErrorCode::IdentityExhausted, "相机 ID 已用完。");
        }
        ++first;
    }
    return first;
}
core::Result<CameraIdCatalog> camera_numbers(std::span<const core::ResourceDefinition> resources,
    std::span<const FrameGrabberCamera> cards)
{
    CameraIdCatalog result;
    std::set<core::CameraId> used;
    for (const auto& r : resources) {
        if (!r.camera_id) { continue; }
        if (!is_camera_resource(r)) {
            auto d = error(core::ErrorCode::ResourceKindMismatch, "非相机资源「" + r.name + "」不能配置相机 ID。");
            d.location.resource = r.id;
            return d;
        }
        if (!used.insert(*r.camera_id).second) {
            const auto other = std::ranges::find(resources, r.camera_id, &core::ResourceDefinition::camera_id);
            auto d = error(core::ErrorCode::DuplicateIdentity, "相机「" + other->name + "」与「" + r.name +
                "」使用了同一相机 ID " + std::to_string(*r.camera_id) + "。");
            d.location.resource = r.id;
            return d;
        }
        result.emplace(r.id, *r.camera_id);
    }
    for (const auto& card : cards) {
        if (!used.insert(card.camera_id).second)
            return error(core::ErrorCode::DuplicateIdentity, "采集卡「" + card.name + "」的相机 ID " +
                std::to_string(card.camera_id) + " 已被使用。");
    }
    // Reserve every explicit number before filling gaps in legacy resource order.
    core::CameraId first = 1;
    for (const auto& r : resources) {
        if (r.camera_id || !is_camera_resource(r)) { continue; }
        const auto next = next_camera_id(used, first);
        if (const auto* d = std::get_if<core::Diagnostic>(&next)) { return *d; }
        first = std::get<core::CameraId>(next);
        used.insert(first);
        result.emplace(r.id, first);
    }
    return result;
}

core::Result<core::CameraId> lookup_camera_id(const core::Result<CameraIdCatalog>& ids, core::ResourceId id)
{
    if (const auto* d = std::get_if<core::Diagnostic>(&ids)) { return *d; }
    const auto& catalog = std::get<CameraIdCatalog>(ids);
    if (const auto it = catalog.find(id); it != catalog.end()) { return it->second; }
    auto d = error(core::ErrorCode::InvalidResource, "找不到相机 " + id.to_string() + "。");
    d.location.resource = id;
    return d;
}
} // namespace

core::Result<CameraIdCatalog> camera_id_catalog(std::span<const core::ResourceDefinition> resources)
{
    return camera_numbers(resources, {});
}

core::Result<CameraIdCatalog> camera_id_catalog(const Solution& solution)
{
    return camera_numbers(solution.resources, solution.frame_grabber_cameras);
}

core::Result<core::CameraId> resolve_camera_id(std::span<const core::ResourceDefinition> resources, core::ResourceId id)
{
    return lookup_camera_id(camera_id_catalog(resources), id);
}

core::Result<core::CameraId> resolve_camera_id(const Solution& solution, core::ResourceId id)
{
    return lookup_camera_id(camera_id_catalog(solution), id);
}

core::Result<core::CameraId> allocate_camera_id(const Solution& solution, std::span<const core::CameraId> reserved)
{
    const auto ids = camera_id_catalog(solution);
    if (const auto* d = std::get_if<core::Diagnostic>(&ids)) { return *d; }
    std::set<core::CameraId> used(reserved.begin(), reserved.end());
    for (const auto& card : solution.frame_grabber_cameras) used.insert(card.camera_id);
    for (const auto& entry : std::get<CameraIdCatalog>(ids)) { used.insert(entry.second); }
    return next_camera_id(used, 1);
}

std::string camera_display_name(core::CameraId id, std::string_view name)
{
    return std::to_string(id) + " " + std::string(name);
}

std::string camera_display_name(const Solution& solution, const core::ResourceDefinition& resource)
{
    const auto id = resolve_camera_id(solution, resource.id);
    const auto* number = std::get_if<core::CameraId>(&id);
    return number ? camera_display_name(*number, resource.name) : resource.name;
}

Check validate_frame_grabber_cameras(const Solution& solution)
{
    using namespace frame_grabber_limits;
    using core::ErrorCode;
    const auto numbers = camera_id_catalog(solution);
    if (const auto* failure = std::get_if<core::Diagnostic>(&numbers)) return *failure;
    const auto& cards = solution.frame_grabber_cameras;
    if (cards.empty()) return std::monostate{};
    const auto rows = std::get<CameraIdCatalog>(numbers).size() + cards.size();
    std::set<core::FrameGrabberCameraId> ids;
    std::set<std::string> names;
    for (const auto& r : solution.resources) if (is_camera_resource(r)) names.insert(r.name);
    std::optional<std::uint32_t> previous;
    for (const auto& card : cards) {
        const auto invalid = [&](std::string message, ErrorCode code = ErrorCode::ConstraintViolation) {
            return error(code, "采集卡 " + std::to_string(card.camera_id) + "「" + card.name + "」" + message);
        };
        if (!ids.insert(card.id).second) return invalid("配置 ID 重复。", ErrorCode::DuplicateIdentity);
        if (!valid_name(card.name) || card.name.find_first_not_of(" \t\r\n") == std::string::npos)
            return invalid("名称无效。", ErrorCode::InvalidModel);
        if (!names.insert(card.name).second) return invalid("名称已被使用。", ErrorCode::DuplicateIdentity);
        if (card.order >= rows || (previous && *previous >= card.order)) return invalid("列表顺序无效。");
        previous = card.order;
        if (card.file) {
            if (auto check = core::validate_resource_path(*card.file); failed(check))
                return invalid("配置文件路径无效。", ErrorCode::InvalidPath);
            const std::string_view suffix = std::holds_alternative<HkrConfig>(card.config) ? ".hcf" :
                std::holds_alternative<DalsaConfig>(card.config) ? ".ccf" : ".dcf";
            const auto& path = card.file->path;
            const auto filename = std::string_view(path).substr(path.find_last_of("/\\") + 1);
            const auto lower = [](char c) { return c >= 'A' && c <= 'Z' ? char(c + ('a' - 'A')) : c; };
            if (filename.size() <= suffix.size() || !std::ranges::equal(
                filename.substr(filename.size() - suffix.size()), suffix, {}, lower))
                return invalid("配置文件需要 " + std::string(suffix) + " 后缀。", ErrorCode::InvalidPath);
        }
        if (const auto* hkr = std::get_if<HkrConfig>(&card.config)) {
            if (hkr->width && (!*hkr->width || *hkr->width > max_dimension)) return invalid("图像宽度超出范围。");
            if (hkr->height && (!*hkr->height || *hkr->height > max_dimension)) return invalid("图像高度超出范围。");
            if (hkr->source && (*hkr->source < HkrTriggerSource::Software || *hkr->source > HkrTriggerSource::Line3))
                return invalid("触发源无效。");
            if (hkr->selector && (*hkr->selector < HkrTriggerSelector::FrameBurstStart ||
                                  *hkr->selector > HkrTriggerSelector::LineStart)) return invalid("触发选择器无效。");
        } else if (const auto* dalsa = std::get_if<DalsaConfig>(&card.config)) {
            if (dalsa->buffer_count && (!*dalsa->buffer_count || *dalsa->buffer_count > max_buffers))
                return invalid("缓存张数超出范围。");
        } else {
            const auto& matrox = std::get<MatroxConfig>(card.config);
            const auto outside = [](std::optional<double> value, double low, double high) {
                return value && (!std::isfinite(*value) || *value < low || *value > high);
            };
            if (outside(matrox.frame_rate, min_rate, max_rate)) return invalid("帧率超出范围。");
            if (outside(matrox.exposure_us, min_exposure, max_exposure)) return invalid("曝光时间超出范围。");
            if (outside(matrox.gain, min_gain, max_gain)) return invalid("增益超出范围。");
            if (matrox.gain_mode && (*matrox.gain_mode < MatroxGainMode::Off ||
                                     *matrox.gain_mode > MatroxGainMode::Continuous)) return invalid("增益模式无效。");
        }
    }
    return std::monostate{};
}

Check validate_global_invariants(const Solution& solution)
{
    if (auto ids = validate_frame_grabber_cameras(solution); auto* d = std::get_if<core::Diagnostic>(&ids)) {
        d->location.solution = solution.id;
        return *d;
    }
    if (auto r = validate_send_definitions(solution); failed(r)) return r;
    const auto contextualize = [&](Check checked) {
        if (auto* failure = std::get_if<core::Diagnostic>(&checked)) { failure->location.solution = solution.id; }
        return checked;
    };
    if (!valid_name(solution.name) || solution.format_version == 0 || solution.revision == 0) {
        return contextualize(error(core::ErrorCode::InvalidModel, "Solution requires a valid name, positive format version and revision."));
    }
    if (solution.graph && solution.format_version != solution_graph_manifest_version) {
        return contextualize(error(core::ErrorCode::UnsupportedSolutionFormat, "A solution graph requires manifest version 2."));
    }
    std::set<core::WorkflowId> workflows;
    std::set<core::NodeId> nodes;
    std::set<core::ControlLinkId> links;
    std::set<core::VariableId> variables;
    for (const auto& variable : solution.variables) { variables.insert(variable.id); }
    for (const auto& workflow : solution.workflows) {
        const auto with_workflow = [&](Check checked) {
            if (auto* failure = std::get_if<core::Diagnostic>(&checked)) { failure->location.workflow = workflow.id; }
            return contextualize(std::move(checked));
        };
        if (!workflows.insert(workflow.id).second) { return with_workflow(error(core::ErrorCode::DuplicateIdentity, "Workflow identity is duplicated.")); }
        const auto locals = [&](const auto& definitions) -> Check {
            if (auto checked = core::validate_global_variable_definitions(definitions); failed(checked)) { return checked; }
            for (const auto& local : definitions) {
                if (!variables.insert(local.id).second) {
                    auto invalid = error(core::ErrorCode::DuplicateIdentity, "Variable identities must be unique across global, workflow and Group scopes.");
                    invalid.location.variable = local.id; return invalid;
                }
            }
            return std::monostate{};
        };
        if (auto checked = locals(workflow.local_variables); failed(checked)) { return with_workflow(std::move(checked)); }
        for (const auto& node : workflow.nodes) {
            if (const auto* group = std::get_if<GroupConfiguration>(&node.configuration)) {
                if (auto checked = locals(group->local_variables); failed(checked)) { return with_workflow(std::move(checked)); }
            }
            if (!nodes.insert(node.id).second) {
                auto result = error(core::ErrorCode::DuplicateIdentity, "Node identities must be unique across the solution.");
                result.location.node = node.id; return with_workflow(std::move(result));
            }
        }
        for (const auto& link : workflow.control_links) {
            if (!links.insert(link.id).second) {
                auto result = error(core::ErrorCode::DuplicateIdentity, "Control link identities must be unique across the solution.");
                result.location.control_link = link.id; return with_workflow(std::move(result));
            }
        }
    }
    for (const auto& layout : solution.layouts) {
        const auto* flow = find_workflow(solution, layout.workflow);
        for (const auto& placement : layout.nodes) {
            if (placement.display.empty()) { continue; }
            const auto* owner = flow ? find_node(*flow, placement.node) : nullptr;
            auto checked = owner
                ? validate_module_display(*flow, *owner, placement)
                : Check{error(core::ErrorCode::UnknownTarget, "A module display needs an existing workflow and node.")};
            if (auto* failure = std::get_if<core::Diagnostic>(&checked)) {
                failure->location.workflow = layout.workflow;
                failure->location.node = placement.node;
                return contextualize(std::move(checked));
            }
        }
    }
    if (solution.image_archive) {
        if (solution.image_archive->images_per_file == 0
            || solution.image_archive->images_per_file > ImageArchivePolicy::max_images_per_file) {
            return contextualize(error(core::ErrorCode::InvalidValue, "Image package size must be between 1 and 65536 images."));
        }
        if (auto checked = core::validate_resource_path(solution.image_archive->directory); failed(checked)) {
            return contextualize(std::move(checked));
        }
    }
    for (auto checked : {core::validate_resource_catalog(solution.resources),
        core::validate_global_variable_definitions(solution.variables), core::validate_queue_definitions(solution.queues)}) {
        if (failed(checked)) { return contextualize(std::move(checked)); }
    }
    std::set<core::CommunicationEventId> event_ids;
    std::set<core::ResourceId> route_cameras;
    for (const auto& route : solution.camera_trigger_routes) {
        if (!route_cameras.insert(route.camera).second) {
            auto d = error(core::ErrorCode::DuplicateIdentity, "同一相机只能保存一份硬触发流程顺序。");
            d.location.resource = route.camera; return contextualize(std::move(d));
        }
    }
    std::set<core::CommunicationSignalId> signal_ids;
    for (const auto& rule : solution.communication_signals) {
        if (!signal_ids.insert(rule.id).second) {
            auto d = error(core::ErrorCode::DuplicateIdentity, "通信通知 ID 重复 " + rule.id.to_string());
            d.location.resource = rule.device; return contextualize(std::move(d));
        }
    }
    for (const auto& rule : solution.communication_events) {
        if (!event_ids.insert(rule.id).second) {
            auto d = error(core::ErrorCode::DuplicateIdentity, "通信事件 ID 重复：" + rule.id.to_string());
            d.location.resource = rule.device; return contextualize(std::move(d));
        }
    }
    std::set<core::CoordinateSystemId> coordinates;
    for (const auto& frame : solution.coordinates) {
        if (!coordinates.insert(frame.id).second) { return contextualize(error(core::ErrorCode::DuplicateIdentity, "Coordinate identity is duplicated.")); }
        if (auto checked = core::validate_coordinate_frame(frame); failed(checked)) { return contextualize(std::move(checked)); }
    }
    return std::monostate{};
}

const NodePlacement* find_placement(const Solution& solution, const core::WorkflowId& workflow, const core::NodeId& node) noexcept
{
    const auto layout = std::ranges::find(solution.layouts, workflow, &WorkflowLayout::workflow);
    if (layout == solution.layouts.end()) { return nullptr; }
    const auto placement = std::ranges::find(layout->nodes, node, &NodePlacement::node);
    return placement == layout->nodes.end() ? nullptr : &*placement;
}

Check detail::validate_layouts(const Solution& solution)
{
    std::set<core::WorkflowId> layouts;
    for (const auto& layout : solution.layouts) {
        const auto* workflow = find_workflow(solution, layout.workflow);
        if (!workflow || !layouts.insert(layout.workflow).second) {
            auto result = error(core::ErrorCode::InvalidModel, "Each layout must identify one existing workflow.");
            result.location.solution = solution.id; result.location.workflow = layout.workflow;
            return result;
        }
        std::set<core::NodeId> placements;
        std::set<std::string> parameter_groups;
        for (const auto& placement : layout.nodes) {
            if (!find_node(*workflow, placement.node) || !placements.insert(placement.node).second
                || !std::isfinite(placement.x) || !std::isfinite(placement.y)) {
                auto result = error(core::ErrorCode::InvalidModel, "Placements require unique existing nodes and finite coordinates.");
                result.location.solution = solution.id; result.location.workflow = layout.workflow; result.location.node = placement.node;
                return result;
            }
            std::set<core::ParameterId> parameters;
            std::set<core::OutputId> outputs;
            const auto invalid = [&](const char* message) {
                auto result = error(core::ErrorCode::InvalidModel, message);
                result.location.solution = solution.id;
                result.location.workflow = layout.workflow;
                result.location.node = placement.node;
                return result;
            };
            for (const auto& field : placement.debug.parameters) {
                parameter_groups.insert(field.group);
                if (field.group.find_first_not_of(" \t\r\n") == std::string::npos || parameter_groups.size() > 32
                    || !parameters.insert(field.id).second) {
                    return invalid("Debug parameters require unique IDs per node and up to 32 named groups per workflow.");
                }
            }
            for (const auto& output : placement.debug.outputs) {
                if (!outputs.insert(output.id).second) { return invalid("Duplicate display output on a node."); }
            }
        }
    }
    return std::monostate{};
}

Check validate_model_shape(const Solution& solution)
{
    if (auto checked = validate_global_invariants(solution); failed(checked)) { return checked; }
    for (const auto& route : solution.camera_trigger_routes) {
        if (auto checked = validate_camera_trigger_route_shape(solution, route); failed(checked)) { return checked; }
    }
    for (const auto& rule : solution.communication_signals) {
        if (auto checked = validate_communication_signal_shape(solution, rule); failed(checked)) { return checked; }
    }
    for (const auto& rule : solution.communication_events) {
        if (auto checked = validate_communication_event_shape(solution, rule); failed(checked)) { return checked; }
    }
    for (const auto& workflow : solution.workflows) {
        if (auto checked = detail::validate_workflow_shape(workflow); auto* failure = std::get_if<core::Diagnostic>(&checked)) {
            failure->location.solution = solution.id;
            failure->location.workflow = workflow.id;
            return checked;
        }
    }
    return detail::validate_layouts(solution);
}

} // namespace visionpro::workflow
