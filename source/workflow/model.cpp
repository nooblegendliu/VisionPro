#include <visionpro/workflow/model.hpp>
#include <visionpro/core/text.hpp>
#include "model_shape.hpp"

#include <algorithm>
#include <cmath>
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

Check validate_workflow_shape(const Workflow& workflow)
{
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
        if (trigger.mode != TriggerMode::External || camera->timeout_ms == 0 || camera->timeout_ms > 60000) {
            return fail(core::ErrorCode::ConstraintViolation, "Camera entries require external admission and a timeout of 1..60000 ms.");
        }
        switch (camera->mode) {
        case core::CameraMode::Single: case core::CameraMode::Continuous:
        case core::CameraMode::Software: case core::CameraMode::Hardware: break;
        default: return fail(core::ErrorCode::InvalidEnumValue, "Unknown camera acquisition mode.");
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

Check validate_global_invariants(const Solution& solution)
{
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
        for (const auto& placement : layout.nodes) {
            if (!find_node(*workflow, placement.node) || !placements.insert(placement.node).second
                || !std::isfinite(placement.x) || !std::isfinite(placement.y)) {
                auto result = error(core::ErrorCode::InvalidModel, "Placements require unique existing nodes and finite coordinates.");
                result.location.solution = solution.id; result.location.workflow = layout.workflow; result.location.node = placement.node;
                return result;
            }
            if (placement.blob_display) {
                const auto& display = *placement.blob_display;
                const auto& region = display.region;
                const auto layers = {&region.detection, &region.shields, &region.mask, &region.text,
                    &display.bounds, &display.rotated_box, &display.centroid, &display.contours, &display.labels};
                if (region.font_size < 1 || region.font_size > 512 || region.text_x < 0 || region.text_y < 0
                    || !std::ranges::all_of(layers, [](const auto* layer) { return layer->style.valid(); })) {
                    auto result = error(core::ErrorCode::ConstraintViolation, "Invalid Blob overlay style or text placement.");
                    result.location.solution = solution.id;
                    result.location.workflow = layout.workflow;
                    result.location.node = placement.node;
                    return result;
                }
            }
            if (placement.upstream_display) {
                std::set<std::tuple<core::NodeId, core::OutputId, core::SchemaId>> items;
                for (const auto& entry : *placement.upstream_display) {
                    const auto& ref = entry.source;
                    const auto* port = std::get_if<core::OutputId>(&ref.output);
                    if (!port || !ref.selector.empty() || ref.workflow != layout.workflow || ref.node == placement.node
                        || !find_node(*workflow, ref.node) || (entry.style && !entry.style->valid())
                        || !items.emplace(ref.node, *port, entry.item).second) {
                        auto result = error(core::ErrorCode::InvalidModel, "An upstream display item needs a unique source output and a valid style.");
                        result.location.node = placement.node;
                        result.location.workflow = layout.workflow;
                        return result;
                    }
                }
            }
            if (placement.condition_display) {
                const auto& d = *placement.condition_display;
                if (!d.text.style.valid() || d.font_size < 1 || d.font_size > 512
                    || d.text_x < 0 || d.text_y < 0 || !core::is_valid_utf8(d.prefix)) {
                    auto result = error(core::ErrorCode::ConstraintViolation, "Invalid condition display style or text placement.");
                    result.location.solution = solution.id;
                    result.location.workflow = layout.workflow;
                    result.location.node = placement.node;
                    return result;
                }
            }
        }
    }
    return std::monostate{};
}

Check validate_model_shape(const Solution& solution)
{
    if (auto checked = validate_global_invariants(solution); failed(checked)) { return checked; }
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
