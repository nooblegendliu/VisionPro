#include <visionpro/workflow/named_send.hpp>
#include <visionpro/workflow/validation.hpp>
#include <visionpro/workflow/threshold_migration.hpp>
#include <visionpro/workflow/image_output_migration.hpp>
#include <visionpro/core/schema_id_factory.hpp>
#include <visionpro/core/region_feature.hpp>
#include "model_shape.hpp"
#include "image_roi.hpp"
#include "runtime_values.hpp"
#include "validation_scope.hpp"
#include "validation_values.hpp"
#include "tool_configuration.hpp"

#include <algorithm>
#include <deque>
#include <map>
#include <set>
#include <tuple>
#include <type_traits>

namespace visionpro::workflow {
namespace {
using namespace core;
using Check = Result<std::monostate>;
using Scope = std::optional<NodeId>;
using Graph = std::map<NodeId, std::vector<NodeId>>;
using Schemas = std::map<std::pair<SchemaId, std::uint32_t>, DataType>;
Diagnostic error(ErrorCode code, std::string message, DiagnosticLocation where = {})
{ return {code, Severity::Error, std::move(where), std::move(message)}; }
bool failed(const Check& result) { return std::holds_alternative<Diagnostic>(result); }
template<class T> bool contains(const std::vector<T>& values, const T& value)
{ return std::ranges::find(values, value) != values.end(); }
template<class T, class Id> const T* find(const std::vector<T>& values, const Id& id)
{
    const auto it = std::ranges::find(values, id, &T::id);
    return it == values.end() ? nullptr : &*it;
}
template<class Id>
std::set<Id> reachable(const std::map<Id, std::vector<Id>>& graph, std::type_identity_t<std::vector<Id>> pending)
{
    std::set<Id> result;
    while (!pending.empty()) {
        const auto node = pending.back(); pending.pop_back();
        if (!result.insert(node).second) { continue; }
        if (const auto it = graph.find(node); it != graph.end()) {
            pending.insert(pending.end(), it->second.begin(), it->second.end());
        }
    }
    return result;
}
bool path(const Graph& graph, NodeId from, NodeId to)
{ return reachable(graph, {from}).contains(to); }

Check register_type(const DataType& type, Schemas& schemas, DiagnosticLocation where)
{
    if (type.schema_id()) {
        auto [it, inserted] = schemas.emplace(std::pair{*type.schema_id(), type.schema_version()}, type);
        if (!inserted) {
            if (it->second == type) { return std::monostate{}; }
            where.schema = *type.schema_id();
            return error(ErrorCode::InvalidSchema, "One Schema identity/version has conflicting definitions.", where);
        }
    }
    if (const auto* element = type.element_type()) {
        if (auto checked = register_type(*element, schemas, where); failed(checked)) { return checked; }
    }
    for (const auto& field : type.fields()) {
        auto nested = where; nested.path.emplace_back(field.id);
        if (auto checked = register_type(field.type, schemas, nested); failed(checked)) { return checked; }
    }
    return std::monostate{};
}
Check compatible_semantics(const ValueSemantics& source, const ValueSemantics& target)
{
    if ((source.unit != MeasurementUnit::Unspecified && target.unit != MeasurementUnit::Unspecified
            && source.unit != target.unit)
        || (source.coordinate_system && target.coordinate_system
            && source.coordinate_system != target.coordinate_system)) {
        return error(ErrorCode::CoordinateMismatch, "Binding cannot implicitly convert units or coordinate frames.");
    }
    return std::monostate{};
}
struct SourceType { DataType type; ValueSemantics semantics; };
struct PortSchema {
    std::map<InputId, DataType> inputs;
    std::map<ParameterId, DataType> parameters;
    struct Output {
        DataType type;
        bool required;
        std::set<OutputAbsenceReason> allowed_absence;
        bool operator==(const Output&) const = default;
    };
    std::map<OutputId, Output> outputs;
    std::set<ControlOutputId> controls;
    bool operator==(const PortSchema&) const = default;
};
Result<SourceType> select(SourceType source, const Selector& selector)
{
    DiagnosticLocation where;
    for (const auto& step : selector) {
        if (const auto* field = std::get_if<FieldSelection>(&step)) {
            where.path.emplace_back(field->field);
            if (source.type.kind() != TypeKind::Record && source.type.kind() != TypeKind::Point2D) {
                return error(ErrorCode::InvalidSelector, "Field selection requires a Record or Point2D, without implicit Optional unwrapping.", where);
            }
            const auto* member = find(source.type.selectable_fields(), field->field);
            if (!member) { return error(ErrorCode::UnknownField, "Selected field is not declared in the source Schema.", where); }
            source.type = member->type;
        } else {
            if (const auto* fixed = std::get_if<ElementSelection>(&step)) { where.path.emplace_back(DiagnosticElementIndex{fixed->index}); }
            if (source.type.kind() != TypeKind::List) {
                return error(ErrorCode::InvalidSelector, "Element selection requires a List.", where);
            }
            source.type = *source.type.element_type();
        }
    }
    return source;
}

class Validator {
public:
    Validator(const Solution& solution, std::span<const ToolDescriptor> tools,
        std::span<const SchemaSupport> support) : solution_(solution), tools_(tools), support_(support) {}
    Result<ValidationIndex> run();
    Result<std::vector<Diagnostic>> diagnose();
    Check public_catalog();
    void prepare_binding_scope(const Workflow& flow, const Node& consumer);
    Check edited_target(const Node& consumer, const BindingTarget& edited);
    std::set<NodeId> producers(const Node& consumer, const AvailabilityPolicy& availability);
    Result<ValidationIndex> selected(const RunRequest& request);
private:
    Check initialize();
    Check workflow(const Workflow& flow);
    Check selected_workflow(const detail::Parents& ownership);
    Check check_source_entries(Scope root = {}) const;
    Check selected_bodies(const detail::Parents& ownership, std::size_t first_scope);
    Check select_scope(Scope owner, const detail::Parents& ownership, const Graph& candidates,
        std::set<NodeId>& all_selected);
    Check independent_node(const detail::Parents& ownership, const Node& value);
    Check fixed_inputs(std::span<const InputDescriptor> declarations, const Node* target = nullptr);
    void begin_workflow(const Workflow& flow);
    void add_scope(Scope scope);
    Check node_metadata(const Node& node);
    Check check_control_endpoints(const ControlLink& link);
    Check add_control_link(const ControlLink& link);
    Check node(const Node& value);
    Check structural_parameters(const Node& value, const ToolDescriptor& tool);
    Check public_interface(const PublicInterface& interface, DiagnosticLocation where);
    Check exports(const PublicInterface& interface, const std::vector<OutputMapping>& outputs,
        const std::vector<ControlOutputMapping>& controls, Scope scope);
    Check control_outlet(const Node& source, const std::optional<ControlOutputId>& outlet);
    Result<SourceType> output(const OutputReference& ref, Scope scope);
    Result<SourceType> source_type(const BindingSource& source, Scope scope);
    Check binding_dependency(const BindingSource& source, const Node& node, const Binding& binding,
        std::size_t source_index, std::optional<std::size_t> step = {});
    Check index_sources(const Selector& path, const Node& node, const Binding& binding,
        const BindingPolicy& policy, std::size_t source_index);
    Check dependency(NodeId producer, const Node& consumer, const BindingTarget& target,
        std::size_t source_index, bool inherited, std::optional<std::size_t> step = {});
    Check dependency_order(NodeId producer, const Node& consumer);
    template<class Target> Check target(const Node& node, const Target& descriptor);
    Check config(const ConfigValue& value, const Node* consumer, const BindingTarget* target,
        std::size_t source_index, const RegionCapabilities* capabilities, bool snapshot_build,
        const BindingPolicy* policy = nullptr, const AvailabilityPolicy* availability = nullptr);
    Check register_semantics(const ValueSemantics& semantics);
    Check register_ports(SchemaId id, std::uint32_t version, std::span<const InputDescriptor> inputs,
        std::span<const ParameterDescriptor> parameters, std::span<const OutputDescriptor> outputs,
        std::span<const ControlOutputDescriptor> controls, DiagnosticLocation where);
    DiagnosticLocation location(Scope node = {}) const;
    Check contextualize(Check result, DiagnosticLocation where) const;
    Scope parent(NodeId node) const;
    ScopeDependencies& scope_index(Scope scope) { return index_.scopes.at(scopes_.at(scope)); }
    const ToolDescriptor* descriptor(const Node& node) const;
    const NodeTarget* independent_target() const { return request_ ? std::get_if<NodeTarget>(&request_->target()) : nullptr; }
    bool independent_boundary(Scope scope) const {
        const auto* target = independent_target();
        return target && parent(target->node) == scope;
    }
    std::span<const InputDescriptor> inputs(const Node& node) const;
    std::span<const OutputDescriptor> outputs(const Node& node) const;
    std::span<const ControlOutputDescriptor> outlets(const Node& node) const;
    const Solution& solution_;
    std::span<const ToolDescriptor> tools_;
    std::span<const SchemaSupport> support_;
    const Workflow* flow_{nullptr};
    const RunRequest* request_{nullptr};
    std::map<ToolTypeId, const ToolDescriptor*> tools_by_id_;
    mutable std::map<NodeId, ToolDescriptor> specialized_;
    Schemas schemas_;
    std::map<std::pair<SchemaId, std::uint32_t>, PortSchema> port_schemas_;
    ValidationIndex index_;
    detail::Parents parents_;
    std::map<Scope, std::size_t> scopes_;
    Graph control_;
    Graph combined_;
};

DiagnosticLocation Validator::location(Scope node) const
{
    DiagnosticLocation where; where.solution = solution_.id; where.node = node;
    if (flow_) { where.workflow = flow_->id; }
    return where;
}
Check Validator::contextualize(Check result, DiagnosticLocation where) const
{
    if (auto* failure = std::get_if<Diagnostic>(&result)) {
        auto& loc = failure->location;
        loc.solution = solution_.id;
        if (where.workflow) { loc.workflow = where.workflow; }
        if (where.node) { loc.node = where.node; }
        if (where.input) { loc.input = where.input; }
        if (where.parameter) { loc.parameter = where.parameter; }
        if (where.output) { loc.output = where.output; }
        if (where.control_link) { loc.control_link = where.control_link; }
        if (where.tool) { loc.tool = where.tool; }
        if (!loc.schema && where.schema) { loc.schema = where.schema; }
    }
    return result;
}
Scope Validator::parent(NodeId node) const
{
    const auto it = parents_.find(node);
    return it == parents_.end() ? Scope{} : it->second;
}
const ToolDescriptor* Validator::descriptor(const Node& node) const
{
    const auto* tool = std::get_if<ToolConfiguration>(&node.configuration);
    if (!tool) { return nullptr; }
    const auto it = tools_by_id_.find(tool->type);
    if (it == tools_by_id_.end()) { return nullptr; }
    if (!it->second->specialize) { return it->second; }
    auto selected = specialized_.find(node.id);
    if (selected == specialized_.end()) {
        // Full validation and execution already use the projected model.
        selected = specialized_.emplace(node.id, specialize_tool(*it->second, node)).first;
    }
    return &selected->second;
}
std::span<const InputDescriptor> Validator::inputs(const Node& node) const
{
    if (const auto* group = std::get_if<GroupConfiguration>(&node.configuration)) { return group->interface.inputs; }
    return descriptor(node)->inputs;
}
std::span<const OutputDescriptor> Validator::outputs(const Node& node) const
{
    if (const auto* group = std::get_if<GroupConfiguration>(&node.configuration)) { return group->interface.outputs; }
    return descriptor(node)->outputs;
}
std::span<const ControlOutputDescriptor> Validator::outlets(const Node& node) const
{
    if (const auto* group = std::get_if<GroupConfiguration>(&node.configuration)) { return group->interface.control_outputs; }
    return descriptor(node)->control_outputs;
}
Check Validator::register_semantics(const ValueSemantics& semantics)
{
    if (semantics.coordinate_system) {
        const auto* frame = find(solution_.coordinates, *semantics.coordinate_system);
        if (!frame || (semantics.unit != MeasurementUnit::Unspecified && semantics.unit != frame->unit)) {
            return error(ErrorCode::CoordinateMismatch, "Declared coordinate frame is absent or has a different unit.");
        }
    }
    return std::monostate{};
}
Check Validator::public_interface(const PublicInterface& interface, DiagnosticLocation where)
{
    where.schema = interface.id;
    if (auto checked = register_ports(interface.id, interface.version, interface.inputs, {},
        interface.outputs, interface.control_outputs, where); failed(checked)) { return checked; }
    for (const auto& input : interface.inputs) {
        auto loc = where; loc.input = input.id;
        for (auto checked : {register_type(input.type, schemas_, loc), register_semantics(input.semantics)}) {
            if (failed(checked)) { return contextualize(checked, loc); }
        }
        if (input.default_value) {
            for (auto checked : {compatible_semantics(detail::config_value_semantics(*input.default_value), input.semantics),
                config(*input.default_value, nullptr, nullptr, 0, nullptr, true)}) {
                if (failed(checked)) { return contextualize(checked, loc); }
            }
        }
    }
    for (const auto& output : interface.outputs) {
        auto loc = where; loc.output = output.id;
        for (auto checked : {register_type(output.type, schemas_, loc), register_semantics(output.semantics)}) {
            if (failed(checked)) { return contextualize(checked, loc); }
        }
    }
    return std::monostate{};
}

Check Validator::register_ports(SchemaId id, std::uint32_t version, std::span<const InputDescriptor> inputs,
    std::span<const ParameterDescriptor> parameters, std::span<const OutputDescriptor> outputs,
    std::span<const ControlOutputDescriptor> controls, DiagnosticLocation where)
{
    PortSchema shape;
    for (const auto& input : inputs) { shape.inputs.emplace(input.id, input.type); }
    for (const auto& parameter : parameters) { shape.parameters.emplace(parameter.id, parameter.type); }
    for (const auto& output : outputs) {
        shape.outputs.emplace(output.id, PortSchema::Output{output.type, output.required,
            {output.allowed_absence.begin(), output.allowed_absence.end()}});
    }
    for (const auto& control : controls) { shape.controls.insert(control.id); }
    const auto [it, inserted] = port_schemas_.emplace(std::pair{id, version}, shape);
    if (!inserted && it->second != shape) {
        where.schema = id;
        return error(ErrorCode::InvalidSchema, "One port Schema identity/version has conflicting member identities or types.", where);
    }
    return std::monostate{};
}

Check Validator::initialize()
{
    std::set<SchemaId> support_ids;
    for (const auto& support : support_) {
        if (!support_ids.insert(support.id).second || support.minimum_version == 0
            || support.minimum_version > support.maximum_version
            || std::set<CapabilityId>(support.capabilities.begin(), support.capabilities.end()).size() != support.capabilities.size()) {
            return error(ErrorCode::InvalidDescriptor, "Schema support declarations must be valid and unique.", location());
        }
    }
    for (const auto& tool : tools_) {
        auto where = location(); where.tool = tool.id; where.schema = tool.schema.id;
        if (!tools_by_id_.emplace(tool.id, &tool).second) {
            return error(ErrorCode::DuplicateIdentity, "Tool registry contains duplicate identities.", where);
        }
        if (auto checked = contextualize(validate_descriptor(tool), where);
            const auto* failure = std::get_if<Diagnostic>(&checked)) { return *failure; }
        if (auto checked = register_ports(tool.schema.id, tool.schema.version, tool.inputs, tool.parameters,
            tool.outputs, tool.control_outputs, where); const auto* failure = std::get_if<Diagnostic>(&checked)) { return *failure; }
        const auto check_members = [&](const auto& members) -> Check {
            for (const auto& member : members) {
                if (auto checked = register_type(member.type, schemas_, where); failed(checked)) { return checked; }
            }
            return std::monostate{};
        };
        for (auto checked : {check_members(tool.inputs), check_members(tool.parameters), check_members(tool.outputs)}) {
            if (const auto* failure = std::get_if<Diagnostic>(&checked)) { return *failure; }
        }
        if (tool.state) {
            if (auto checked = register_type(tool.state->schema, schemas_, where);
                const auto* failure = std::get_if<Diagnostic>(&checked)) { return *failure; }
        }
    }
    const auto check_variable = [&](const GlobalVariableDefinition& variable) -> Check {
        auto where = location(); where.variable = variable.id;
        for (auto checked : {register_type(variable.type, schemas_, where),
            config(variable.initial_value, nullptr, nullptr, 0, nullptr, true)}) {
            if (auto contextual = contextualize(checked, where); const auto* failure = std::get_if<Diagnostic>(&contextual)) {
                auto result = *failure; result.location.variable = variable.id; return result;
            }
        }
        return std::monostate{};
    };
    for (const auto& variable : solution_.variables) {
        if (auto checked = check_variable(variable); failed(checked)) { return checked; }
    }
    for (const auto& flow : solution_.workflows) {
        for (const auto& variable : flow.local_variables) {
            if (auto checked = check_variable(variable); failed(checked)) { return checked; }
        }
        for (const auto& node : flow.nodes) {
            if (const auto* group = std::get_if<GroupConfiguration>(&node.configuration)) {
                for (const auto& variable : group->local_variables) {
                    if (auto checked = check_variable(variable); failed(checked)) { return checked; }
                }
            }
        }
    }
    for (const auto& queue : solution_.queues) {
        auto where = location(); where.queue = queue.id;
        if (auto checked = register_type(queue.message_schema, schemas_, where);
            const auto* failure = std::get_if<Diagnostic>(&checked)) { return *failure; }
    }
    for (const auto& resource : solution_.resources) {
        if (const auto* device = std::get_if<DeviceResource>(&resource.location)) {
            auto where = location(); where.resource = resource.id;
            for (auto checked : {register_type(device->configuration.type(), schemas_, where),
                config(device->configuration, nullptr, nullptr, 0, nullptr, true)}) {
                if (const auto* failure = std::get_if<Diagnostic>(&checked)) {
                    auto result = *failure; result.location.solution = solution_.id;
                    if (!result.location.resource) { result.location.resource = resource.id; }
                    return result;
                }
            }
        }
    }
    return std::monostate{};
}

Result<ValidationIndex> Validator::run()
{
    if (auto shape = validate_model_shape(solution_); const auto* failure = std::get_if<Diagnostic>(&shape)) { return *failure; }
    if (auto graph = validate_solution_graph(solution_); const auto* failure = std::get_if<Diagnostic>(&graph)) { return *failure; }
    if (auto setup = initialize(); const auto* failure = std::get_if<Diagnostic>(&setup)) { return *failure; }
    for (const auto& flow : solution_.workflows) {
        if (auto checked = workflow(flow); const auto* failure = std::get_if<Diagnostic>(&checked)) { return *failure; }
    }
    return std::move(index_);
}

Result<std::vector<Diagnostic>> Validator::diagnose()
{
    if (auto shape = validate_global_invariants(solution_); const auto* failure = std::get_if<Diagnostic>(&shape)) { return *failure; }
    if (auto setup = initialize(); const auto* failure = std::get_if<Diagnostic>(&setup)) { return *failure; }
    std::vector<Diagnostic> diagnostics;
    for (const auto& route : solution_.camera_trigger_routes) {
        const auto shape = validate_camera_trigger_route_shape(solution_, route);
        if (const auto* failure = std::get_if<Diagnostic>(&shape)) { diagnostics.push_back(*failure); }
    }
    for (const auto& rule : solution_.communication_signals) {
        const auto shape = validate_communication_signal_shape(solution_, rule);
        if (const auto* failure = std::get_if<Diagnostic>(&shape)) { diagnostics.push_back(*failure); }
    }
    for (const auto& rule : solution_.communication_events) {
        const auto shape = validate_communication_event_shape(solution_, rule);
        if (const auto* failure = std::get_if<Diagnostic>(&shape)) { diagnostics.push_back(*failure); }
    }
    if (auto graph = validate_solution_graph(solution_); const auto* failure = std::get_if<Diagnostic>(&graph)) {
        diagnostics.push_back(*failure);
    }
    if (auto layout = detail::validate_layouts(solution_); const auto* failure = std::get_if<Diagnostic>(&layout)) {
        diagnostics.push_back(*failure);
    }
    for (const auto& flow : solution_.workflows) {
        flow_ = &flow;
        if (auto shape = contextualize(detail::validate_workflow_shape(flow), location());
            const auto* failure = std::get_if<Diagnostic>(&shape)) {
            diagnostics.push_back(*failure);
            continue;
        }
        // A failed workflow must not add partially checked types to the report's catalog.
        auto previous_types = schemas_;
        auto previous_ports = port_schemas_;
        if (auto checked = workflow(flow); const auto* failure = std::get_if<Diagnostic>(&checked)) {
            diagnostics.push_back(*failure);
            schemas_ = std::move(previous_types);
            port_schemas_ = std::move(previous_ports);
        }
        index_.scopes.clear();
    }
    return diagnostics;
}

void Validator::begin_workflow(const Workflow& flow)
{
    flow_ = &flow;
    parents_.clear(); scopes_.clear(); control_.clear(); combined_.clear();
    for (const auto& link : flow.containment) { parents_.emplace(link.child, link.parent); }
}

void Validator::add_scope(Scope scope)
{
    scopes_.emplace(scope, index_.scopes.size());
    index_.scopes.push_back({flow_->id, scope, {}, {}, {}});
}

Check Validator::node_metadata(const Node& node)
{
    for (auto row = node.display_styles.begin(); row != node.display_styles.end(); ++row) {
        auto where = location(node.id);
        where.input = row->item;
        if (!row->style.valid()) {
            return error(ErrorCode::ConstraintViolation, "Display styles require #RRGGBB colors, opacity 0..100 and thickness 1..64.", where);
        }
        if (std::find_if(node.display_styles.begin(), row, [&](const auto& previous) {
            return previous.item == row->item && previous.source == row->source;
        }) != row) {
            return error(ErrorCode::DuplicateIdentity, "A source display item can have only one style.", where);
        }
        const auto* tool = descriptor(node);
        const auto* producer = find_node(*flow_, row->source.node);
        if (!tool || !tool->uses_display_item_styles || row->source.workflow != flow_->id || !producer
            || parent(producer->id) != parent(node.id)) {
            return error(ErrorCode::UnknownTarget, "Display style must identify a producer in the drawing node's scope.", where);
        }
        const auto& declared = tools_by_id_.at(tool->id)->inputs;
        const auto port = std::ranges::find(declared, row->item, &InputDescriptor::id);
        if (port == declared.end() || port->binding.cardinality != BindingCardinality::MultipleSources) {
            return error(ErrorCode::UnknownTarget, "Display style must target a declared layer collection.", where);
        }
    }
    if (!node.result_variables.empty() && (std::holds_alternative<GroupConfiguration>(node.configuration) || descriptor(node))) {
        std::set<OutputId> sources;
        std::set<VariableId> destinations;
        const auto ports = outputs(node);
        for (const auto& mapping : node.result_variables) {
            auto where = location(node.id);
            where.output = mapping.output; where.variable = mapping.variable;
            if (!sources.insert(mapping.output).second || !destinations.insert(mapping.variable).second) {
                return error(ErrorCode::DuplicateIdentity, "A node must map distinct results to distinct variables.", where);
            }
            if (mapping.scope != VariableScope::Global && mapping.scope != VariableScope::Local) {
                return error(ErrorCode::InvalidEnumValue, "Unknown result variable scope.", where);
            }
            const auto output = std::ranges::find(ports, mapping.output, &OutputDescriptor::id);
            if (output == ports.end()) { return error(ErrorCode::UnknownTarget, "Mapped result output is not declared.", where); }
            const auto* variable = find(mapping.scope == VariableScope::Local ? local_variable_definitions(*flow_, node.id) : solution_.variables, mapping.variable);
            if (!variable) { return error(ErrorCode::UnknownTarget, "Result variable is not declared in the selected scope.", where); }
            if (!result_variable_compatible(output->type, variable->type)) {
                return error(ErrorCode::TypeMismatch, "Mapped result and variable require compatible types.", where);
            }
        }
    }
    if (const auto* group = std::get_if<GroupConfiguration>(&node.configuration)) {
        return public_interface(group->interface, location(node.id));
    }
    const auto& configured = std::get<ToolConfiguration>(node.configuration);
    const auto* tool = descriptor(node);
    auto where = location(node.id); where.tool = configured.type;
    if (!tool) { return error(ErrorCode::UnknownTool, "Node tool is not registered.", where); }
    if (tool->config_version != configured.config_version) {
        return error(ErrorCode::IncompatibleSchemaVersion, "Node configuration version does not match its tool.", where);
    }
    if (auto checked = validate_node_execution_policy(node.execution_policy, *tool); failed(checked)) {
        return contextualize(std::move(checked), where);
    }
    if (auto checked = validate_shared_targets(*tool, configured.shared_targets); failed(checked)) {
        return contextualize(std::move(checked), where);
    }
    for (std::size_t index = 0; index < configured.shared_targets.size(); ++index) {
        const auto& target = configured.shared_targets[index];
        const auto& required = tool->shared_requirement(index);
        if (const auto* variable = std::get_if<VariableId>(&target)) {
            where.variable = *variable;
            const auto* defined = find(solution_.variables, *variable);
            if (!defined) { return error(ErrorCode::InvalidGlobalVariable, "Shared target variable is not defined.", where); }
            if (defined->type != required.type) { return error(ErrorCode::TypeMismatch, "Shared variable type differs from the tool contract.", where); }
            if (required.writes && std::ranges::any_of(node.result_variables, [&](const auto& mapping) {
                    return mapping.scope == VariableScope::Global && mapping.variable == *variable;
                })) {
                return error(ErrorCode::DuplicateIdentity, "An explicit variable destination cannot also receive a result from the same node.", where);
            }
        } else {
            where.queue = std::get<QueueId>(target);
            const auto* defined = find(solution_.queues, *where.queue);
            if (!defined) { return error(ErrorCode::InvalidQueue, "Shared target queue is not defined.", where); }
            if (defined->message_schema != required.type) { return error(ErrorCode::TypeMismatch, "Queue message schema differs from the tool contract.", where); }
        }
    }
    if (!support_.empty()) {
        const auto it = std::ranges::find(support_, tool->schema.id, &SchemaSupport::id);
        if (it == support_.end()) { return error(ErrorCode::IncompatibleSchemaVersion, "Tool Schema has no backend support declaration.", where); }
        return contextualize(validate_schema_support(*tool, *it), where);
    }
    return std::monostate{};
}

Check Validator::check_control_endpoints(const ControlLink& link)
{
    auto where = location(link.target); where.control_link = link.id;
    if (!find_node(*flow_, link.source) || !find_node(*flow_, link.target)) {
        return error(ErrorCode::InvalidControlLink, "Control endpoints must exist in this workflow.", where);
    }
    if (parent(link.source) != parent(link.target)) {
        return error(ErrorCode::ScopeViolation, "Control links cannot cross a Group boundary.", where);
    }
    return std::monostate{};
}

Check Validator::add_control_link(const ControlLink& link)
{
    const auto& source = *find_node(*flow_, link.source);
    if (!link.output || link.output != source.execution_policy.error_output) {
        auto origin = location(source.id); origin.control_link = link.id;
        if (auto checked = contextualize(control_outlet(source, link.output), origin); failed(checked)) { return checked; }
    }
    if (path(control_, link.target, link.source)) {
        auto where = location(link.target); where.control_link = link.id;
        return error(ErrorCode::ControlCycle, "Ordinary control links cannot form a cycle.", where);
    }
    control_[link.source].push_back(link.target);
    scope_index(parent(link.source)).control_links.push_back(link);
    return std::monostate{};
}

Check Validator::workflow(const Workflow& flow)
{
    begin_workflow(flow);
    if (flow.trigger && flow.trigger->camera) {
        const auto& camera = *flow.trigger->camera;
        auto where = location();
        where.resource = camera.device;
        for (auto check : {validate_resource_reference({camera.device, ResourceKind::Device, {}}, solution_.resources),
                register_semantics({MeasurementUnit::Pixel, camera.coordinate_frame}),
                validate_camera_trigger_ownership(solution_, flow, tools_)}) {
            if (failed(check)) { return contextualize(check, where); }
        }
    }
    add_scope({});
    if (auto checked = public_interface(flow.interface, location()); failed(checked)) { return checked; }
    for (const auto& node : flow.nodes) {
        if (std::holds_alternative<GroupConfiguration>(node.configuration)) { add_scope(node.id); }
        if (auto checked = node_metadata(node); failed(checked)) { return checked; }
    }
    for (const auto& link : flow.control_links) {
        if (auto checked = check_control_endpoints(link); failed(checked)) { return checked; }
        if (auto checked = add_control_link(link); failed(checked)) { return checked; }
    }
    combined_ = control_;
    for (const auto& [scope, index] : scopes_) {
        const auto& entries = scope ? std::get<GroupConfiguration>(find_node(flow, *scope)->configuration).entries : flow.entries;
        const auto nodes = reachable(control_, entries);
        index_.scopes[index].reachable.assign(nodes.begin(), nodes.end());
        for (const auto& link : index_.scopes[index].control_links) {
            if (nodes.contains(link.target) && !nodes.contains(link.source)) {
                auto where = location(link.target); where.control_link = link.id;
                return error(ErrorCode::IncompleteExecutionScope, "Reachable node has a control predecessor outside the explicit entry range.", where);
            }
        }
    }
    if (auto checked = check_source_entries(); failed(checked)) { return checked; }
    for (const auto& value : flow.nodes) {
        if (auto checked = contextualize(node(value), location(value.id)); failed(checked)) { return checked; }
    }
    if (auto checked = exports(flow.interface, flow.outputs, flow.control_exports, {}); failed(checked)) { return checked; }
    for (const auto& value : flow.nodes) {
        if (const auto* group = std::get_if<GroupConfiguration>(&value.configuration)) {
            if (auto checked = exports(group->interface, group->outputs, group->control_exports, value.id); failed(checked)) { return checked; }
        }
    }
    return std::monostate{};
}

Result<ValidationIndex> Validator::selected(const RunRequest& request)
{
    if (auto setup = initialize(); const auto* failure = std::get_if<Diagnostic>(&setup)) { return *failure; }
    request_ = &request;
    const auto id = std::visit([](const auto& target) { return target.workflow; }, request.target());
    const auto& flow = *find_workflow(solution_, id);
    flow_ = &flow;
    const auto ownership = detail::validate_containment(flow);
    if (const auto* failure = std::get_if<Diagnostic>(&ownership)) {
        return std::get<Diagnostic>(contextualize(*failure, location()));
    }
    begin_workflow(flow);
    const auto& parents = std::get<detail::Parents>(ownership);
    auto checked = independent_target() ? independent_node(parents, *find_node(flow, independent_target()->node))
                                 : selected_workflow(parents);
    if (const auto* failure = std::get_if<Diagnostic>(&checked)) { return *failure; }
    return std::move(index_);
}

Check Validator::selected_workflow(const detail::Parents& ownership)
{
    const auto& flow = *flow_;
    if (auto checked = validate_camera_trigger_ownership(solution_, flow, tools_); failed(checked)) { return checked; }
    add_scope({});
    if (auto checked = contextualize(detail::validate_workflow_interface_shape(flow, ownership), location());
        failed(checked)) { return checked; }
    if (flow.entries.empty()) {
        return error(ErrorCode::IncompleteExecutionScope, "A workflow execution plan requires an explicit entry.", location());
    }
    if (auto checked = public_interface(flow.interface, location()); failed(checked)) { return checked; }
    if (auto checked = fixed_inputs(flow.interface.inputs); failed(checked)) { return checked; }

    if (auto checked = selected_bodies(ownership, 0); failed(checked)) { return checked; }
    return exports(flow.interface, flow.outputs, flow.control_exports, {});
}

Check Validator::check_source_entries(Scope root) const
{
    if (!flow_->enabled && !root) { return std::monostate{}; }
    for (const auto& value : flow_->nodes) {
        const auto* config = std::get_if<ToolConfiguration>(&value.configuration);
        if (!value.enabled || !config) { continue; }
        const auto type = tools_by_id_.find(config->type);
        if (type == tools_by_id_.end() || !type->second->requires_entry_reachability) { continue; }
        auto current = value.id;
        bool active = true;
        bool connected = true;
        while (true) {
            const auto owner = parent(current);
            const auto scope = scopes_.find(owner);
            if (scope == scopes_.end() || !contains(index_.scopes[scope->second].reachable, current)) {
                connected = false;
            }
            if (owner == root) { break; }
            if (!owner || !find_node(*flow_, *owner)->enabled) { active = false; break; }
            current = *owner;
        }
        if (active && !connected) {
            return error(ErrorCode::IncompleteExecutionScope,
                "启用的图像源「" + value.name + "」无法从入口到达。请检查本作用域及外层 Group 的执行入口，或禁用该节点。",
                location(value.id));
        }
    }
    return std::monostate{};
}

Check Validator::selected_bodies(const detail::Parents& ownership, std::size_t first_scope)
{
    const auto& flow = *flow_;
    Graph candidates;
    for (const auto& link : flow.control_links) { candidates[link.source].push_back(link.target); }
    std::set<NodeId> all_selected;
    for (std::size_t i = first_scope; i < index_.scopes.size(); ++i) {
        if (auto checked = select_scope(index_.scopes[i].group, ownership, candidates, all_selected); failed(checked)) {
            return checked;
        }
    }
    if (auto checked = check_source_entries(index_.scopes[first_scope].group); failed(checked)) { return checked; }
    combined_ = control_;
    for (const auto& value : flow.nodes) {
        if (!all_selected.contains(value.id)) { continue; }
        if (auto checked = contextualize(node(value), location(value.id)); failed(checked)) { return checked; }
    }
    for (const auto& scope : std::span{index_.scopes}.subspan(first_scope)) {
        if (!scope.group) { continue; }
        const auto& group = std::get<GroupConfiguration>(find_node(flow, *scope.group)->configuration);
        if (auto checked = exports(group.interface, group.outputs, group.control_exports, scope.group); failed(checked)) { return checked; }
    }
    return std::monostate{};
}

Check Validator::select_scope(Scope owner, const detail::Parents& ownership, const Graph& candidates,
    std::set<NodeId>& all_selected)
{
    const auto& flow = *flow_;
    const auto& entries = owner ? std::get<GroupConfiguration>(find_node(flow, *owner)->configuration).entries : flow.entries;
    if (entries.empty()) { return error(ErrorCode::IncompleteExecutionScope, "An executable region requires an explicit entry.", location(owner)); }
    const auto selected_nodes = reachable(candidates, entries);
    auto& ids = scope_index(owner).reachable;
    ids.assign(selected_nodes.begin(), selected_nodes.end());
    all_selected.insert(selected_nodes.begin(), selected_nodes.end());
    std::vector<const ControlLink*> links;
    for (const auto& link : flow.control_links) {
        if (!selected_nodes.contains(link.target)) { continue; }
        if (auto checked = check_control_endpoints(link); failed(checked)) { return checked; }
        if (!selected_nodes.contains(link.source)) {
            auto where = location(link.target); where.control_link = link.id;
            return error(ErrorCode::IncompleteExecutionScope, "Reachable node has a control predecessor outside the explicit entry range.", where);
        }
        links.push_back(&link);
    }
    for (const auto& value : flow.nodes) {
        if (!selected_nodes.contains(value.id)) { continue; }
        const auto where = location(value.id);
        if (value.enabled && std::holds_alternative<GroupConfiguration>(value.configuration)) { add_scope(value.id); }
        if (auto checked = contextualize(detail::validate_node_shape(flow, ownership, value), where);
            failed(checked)) { return checked; }
        if (auto checked = node_metadata(value); failed(checked)) { return checked; }
    }
    for (const auto* link : links) {
        if (auto checked = add_control_link(*link); failed(checked)) { return checked; }
    }
    return std::monostate{};
}

Check Validator::independent_node(const detail::Parents& ownership, const Node& value)
{
    const auto where = location(value.id);
    const auto* group = std::get_if<GroupConfiguration>(&value.configuration);
    if (group && group->loop) { return error(ErrorCode::MissingCapability, "Independent execution requires an ordinary Group or tool.", where); }
    if (auto checked = contextualize(detail::validate_branch_links(*flow_, value.id), where); failed(checked)) { return checked; }
    if (auto checked = contextualize(detail::validate_node_shape(*flow_, ownership, value, true), where);
        failed(checked)) { return checked; }
    if (auto checked = node_metadata(value); failed(checked)) { return checked; }
    add_scope(parent(value.id));
    scope_index(parent(value.id)).reachable.push_back(value.id);
    if (auto checked = fixed_inputs(inputs(value), &value); failed(checked)) { return checked; }
    if (auto checked = contextualize(node(value), where); failed(checked)) { return checked; }
    if (!group) { return std::monostate{}; }
    add_scope(value.id);
    return selected_bodies(ownership, 1);
}

Check Validator::fixed_inputs(std::span<const InputDescriptor> declarations, const Node* target)
{
    for (const auto& declared : declarations) {
        auto where = location(target ? Scope{target->id} : Scope{}); where.input = declared.id;
        const auto& fixed = *request_->input(declared.id);
        for (auto checked : {register_semantics(declared.semantics),
            detail::validate_runtime_domain(fixed.value, solution_, declared.semantics, target ? descriptor(*target) : nullptr)}) {
            if (failed(checked)) { return contextualize(std::move(checked), where); }
        }
    }
    return std::monostate{};
}

Check Validator::control_outlet(const Node& source, const std::optional<ControlOutputId>& outlet)
{
    const auto* tool = descriptor(source);
    if (!outlet && tool && tool->named_success_only) {
        return error(ErrorCode::InvalidControlLink, "Select a named route for this node's success link or export.", location(source.id));
    }
    if (outlet && std::ranges::find(outlets(source), *outlet, &ControlOutputDescriptor::id) == outlets(source).end()) {
        // Invalid route definitions can prevent specialization from publishing any outlets.
        if (tool && tool->named_success_only) {
            if (auto checked = structural_parameters(source, *tool); failed(checked)) { return checked; }
        }
        return error(ErrorCode::InvalidControlLink, "Named control outlet is not declared by its source.");
    }
    return std::monostate{};
}
Result<SourceType> Validator::output(const OutputReference& ref, Scope scope)
{
    if (independent_boundary(scope)) {
        return error(ErrorCode::InputUnavailable, "An independent invocation cannot read an upstream result.");
    }
    if (ref.workflow != flow_->id) { return error(ErrorCode::ScopeViolation, "Ordinary result references cannot cross workflows."); }
    const auto* source = find_node(*flow_, ref.node);
    if (!source) { return error(ErrorCode::UnknownTarget, "Referenced result node does not exist."); }
    if (parent(source->id) != scope) { return error(ErrorCode::ScopeViolation, "Result references must use the immediate scope's public node outputs."); }
    if (request_ && !contains(scope_index(scope).reachable, source->id)) {
        return error(ErrorCode::IncompleteExecutionScope, "A result reference cannot activate a producer outside the control entry range.");
    }
    if (const auto* id = std::get_if<OutputId>(&ref.output)) {
        if (!std::holds_alternative<GroupConfiguration>(source->configuration) && !descriptor(*source)) {
            return error(ErrorCode::UnknownTool, "Referenced producer's tool is unavailable.");
        }
        const auto ports = outputs(*source);
        const auto it = std::ranges::find(ports, *id, &OutputDescriptor::id);
        if (it == ports.end()) {
            auto where = DiagnosticLocation{}; where.output = *id;
            return error(ErrorCode::UnknownTarget, "Referenced output is not declared.", where);
        }
        return select({it->type, it->semantics}, ref.selector);
    }
    auto type = system_field_type(std::get<SystemField>(ref.output));
    if (const auto* failure = std::get_if<Diagnostic>(&type)) { return *failure; }
    return select({std::get<DataType>(type), {}}, ref.selector);
}
Result<SourceType> Validator::source_type(const BindingSource& source, Scope scope)
{
    return std::visit([&](const auto& value) -> Result<SourceType> {
        using T = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<T, ConfigValue>) { return SourceType{value.type(), detail::config_value_semantics(value)}; }
        else if constexpr (std::is_same_v<T, OutputReference>) { return output(value, scope); }
        else if constexpr (std::is_same_v<T, ScopedInputReference>) {
            if (independent_boundary(scope)) {
                return error(ErrorCode::InputUnavailable, "An independent invocation has no enclosing public input values for subscriptions.");
            }
            if (value.workflow != flow_->id || value.group != scope) {
                return error(ErrorCode::ScopeViolation, "Public inputs must come from the immediate enclosing Workflow or Group.");
            }
            const auto& interface = scope ? std::get<GroupConfiguration>(find_node(*flow_, *scope)->configuration).interface : flow_->interface;
            const auto* input = find(interface.inputs, value.input);
            if (!input) { return error(ErrorCode::UnknownTarget, "Referenced public input is not declared."); }
            return select({input->type, input->semantics}, value.selector);
        } else if constexpr (std::is_same_v<T, ResourceReference>) {
            if (auto checked = validate_resource_reference(value, solution_.resources); const auto* failure = std::get_if<Diagnostic>(&checked)) { return *failure; }
            return SourceType{DataType::resource_reference(), {}};
        } else {
            const auto& locals = scope ? std::get<GroupConfiguration>(find_node(*flow_, *scope)->configuration).local_variables : flow_->local_variables;
            const auto* local = find(locals, value.variable);
            const auto* variable = local ? local : find(solution_.variables, value.variable);
            if (!variable) {
                auto where = DiagnosticLocation{}; where.variable = value.variable;
                return error(ErrorCode::UnknownTarget, "Referenced global variable is not declared.", where);
            }
            if (const auto* target = independent_target(); !local && target &&
                std::holds_alternative<GroupConfiguration>(find_node(*flow_, target->node)->configuration)) {
                const auto current = std::ranges::find(request_->globals(), value.variable, &GlobalVariableEntry::variable);
                if (current == request_->globals().end() || (value.required_revision && current->revision != *value.required_revision)) {
                    DiagnosticLocation where; where.variable = value.variable;
                    return error(current == request_->globals().end() ? ErrorCode::GlobalUnavailable : ErrorCode::GlobalRevisionMismatch,
                        "The independent Group host must supply the requested global value and revision.", where);
                }
            }
            return select({variable->type, {}}, value.selector);
        }
    }, source);
}

Check Validator::binding_dependency(const BindingSource& source, const Node& node, const Binding& binding,
    std::size_t source_index, std::optional<std::size_t> step)
{
    const auto* reference = std::get_if<OutputReference>(&source);
    if (!reference) { return std::monostate{}; }
    if (!find_node(*flow_, reference->node)->enabled && !contains(binding.availability.accepted_absence, MissingReason::Disabled)) {
        return error(ErrorCode::InvalidBinding, "Disabled producer needs an explicit accepted absence policy.");
    }
    return dependency(reference->node, node, binding.target, source_index, false, step);
}

Check Validator::index_sources(const Selector& path, const Node& node, const Binding& binding,
    const BindingPolicy& policy, std::size_t source_index)
{
    for (std::size_t i = 0; i < path.size(); ++i) {
        const auto* dynamic = std::get_if<DynamicElementSelection>(&path[i]);
        if (!dynamic) { continue; }
        const auto source = index_binding_source(dynamic->source);
        if (!policy.allow_dynamic_index || !contains(policy.allowed_sources, source_kind(source))) {
            return error(ErrorCode::DisallowedBindingSource, "The target does not accept this dynamic index source.");
        }
        const auto typed = source_type(source, parent(node.id));
        if (const auto* failure = std::get_if<Diagnostic>(&typed)) { return *failure; }
        if (std::get<SourceType>(typed).type != DataType::integer()) {
            return error(ErrorCode::TypeMismatch, "A dynamic index source must produce an exact Int64.");
        }
        if (auto checked = binding_dependency(source, node, binding, source_index, i); failed(checked)) { return checked; }
    }
    return std::monostate{};
}

Check Validator::dependency_order(NodeId producer, const Node& consumer)
{
    auto& scope = scope_index(parent(consumer.id));
    if (contains(scope.reachable, consumer.id) && !contains(scope.reachable, producer)) {
        return error(ErrorCode::IncompleteExecutionScope, "A binding cannot activate a producer outside the control entry range.");
    }
    if (path(control_, consumer.id, producer)) {
        return error(ErrorCode::ControlOrderConflict, "Data dependency reverses explicit control order or references the consumer itself.");
    }
    if (path(combined_, consumer.id, producer)) {
        return error(ErrorCode::DependencyCycle, "Control and data dependencies form a wait cycle.");
    }
    return std::monostate{};
}

Check Validator::dependency(NodeId producer, const Node& consumer, const BindingTarget& target,
    std::size_t source_index, bool inherited, std::optional<std::size_t> step)
{
    if (auto checked = dependency_order(producer, consumer); failed(checked)) { return checked; }
    combined_[producer].push_back(consumer.id);
    scope_index(parent(consumer.id)).data.push_back({producer, consumer.id, target, source_index, inherited, step});
    return std::monostate{};
}
Check Validator::config(const ConfigValue& value, const Node* consumer, const BindingTarget* target,
    std::size_t source_index, const RegionCapabilities* capabilities, bool snapshot_build,
    const BindingPolicy* policy, const AvailabilityPolicy* availability)
{
    return detail::validate_config_references(value, solution_, capabilities, [&](const InheritedRegion& inherited) -> Check {
        if (!consumer || !target || snapshot_build) {
            return error(ErrorCode::DisallowedBindingSource, "Runtime ROI inheritance requires a node binding evaluated before invocation.");
        }
        if (!policy || !contains(policy->allowed_sources, BindingSourceKind::RunOutput)) {
            return error(ErrorCode::DisallowedBindingSource, "Embedded ROI inheritance requires permission to read runtime outputs.");
        }
        auto source = output(region_output_reference(inherited), parent(consumer->id));
        if (const auto* failure = std::get_if<Diagnostic>(&source)) { return *failure; }
        const auto& info = std::get<SourceType>(source);
        if (region_interpretation(info.type) != inherited.interpretation) {
            return error(ErrorCode::TypeMismatch, "Selected output geometry does not match the inherited ROI interpretation.");
        }
        // The resolver verifies the actual frame when the output frame is determined at invocation time.
        const bool pixel_box = inherited.interpretation == RegionInterpretation::RotatedBox
            || inherited.interpretation == RegionInterpretation::Bounds;
        if ((pixel_box && inherited.unit != MeasurementUnit::Pixel)
            || ((inherited.interpretation == RegionInterpretation::Region || info.semantics.unit != MeasurementUnit::Unspecified)
                && info.semantics.unit != inherited.unit)
            || (info.semantics.coordinate_system && info.semantics.coordinate_system != inherited.coordinate_frame)) {
            return error(ErrorCode::CoordinateMismatch, "Inherited ROI declaration must match its output frame and unit before correction.");
        }
        if (!find_node(*flow_, inherited.node)->enabled
            && (!availability || !contains(availability->accepted_absence, MissingReason::Disabled))) {
            return error(ErrorCode::InvalidBinding, "Disabled inherited ROI producer needs an explicit accepted absence policy.");
        }
        return dependency(inherited.node, *consumer, *target, source_index, true);
    });
}

template<class Target> Check Validator::target(const Node& node, const Target& descriptor)
{
    BindingTarget target_id{descriptor.id};
    auto where = location(node.id);
    if constexpr (std::is_same_v<Target, InputDescriptor>) { where.input = descriptor.id; }
    else { where.parameter = descriptor.id; }
    const auto check = [&](Check result) { return contextualize(std::move(result), where); };
    if (auto checked = check(register_semantics(descriptor.semantics)); failed(checked)) { return checked; }
    const auto* tool = this->descriptor(node);
    const auto* capabilities = tool && tool->region_capabilities ? &*tool->region_capabilities : nullptr;
    const bool snapshot_build = descriptor.binding.time == BindingTime::SnapshotBuild;
    const auto it = std::ranges::find(node.bindings, target_id, &Binding::target);
    if (it == node.bindings.end()) {
        if constexpr (std::is_same_v<Target, InputDescriptor>) {
            if (!descriptor.default_value && tool && tool->validate_control_targets) {
                return check(error(ErrorCode::MissingRequiredValue, descriptor.display_name + "：请订阅条件值。"));
            }
        }
        if (!descriptor.default_value) { return check(error(ErrorCode::MissingRequiredValue, "Required target has no binding, even if its value type is Optional.")); }
        if (auto checked = compatible_semantics(detail::config_value_semantics(*descriptor.default_value), descriptor.semantics);
            failed(checked)) { return check(checked); }
        return check(config(*descriptor.default_value, &node, &target_id, 0, capabilities, snapshot_build, &descriptor.binding));
    }
    const auto& binding = *it;
    if (binding.sources.empty()) { return check(validate_binding_shape(binding)); }
    if (binding.cardinality != descriptor.binding.cardinality) {
        return check(error(ErrorCode::InvalidBinding, "Configured source cardinality does not match the target metadata."));
    }
    const auto& expected = binding.cardinality == BindingCardinality::MultipleSources ? *descriptor.type.element_type() : descriptor.type;
    if (const auto& reasons = descriptor.binding.required_absence;
        reasons && !std::ranges::is_permutation(binding.availability.accepted_absence, *reasons)) {
        return check(error(ErrorCode::InvalidBinding, "Accepted absence does not match the target's required missing reasons."));
    }
    if (!binding.availability.accepted_absence.empty() && expected.kind() != TypeKind::Optional
        && binding.cardinality != BindingCardinality::MultipleSources) {
        return check(error(ErrorCode::InvalidBinding, "Accepted absence needs an Optional value or explicit multiple-source collection."));
    }
    if (binding.cardinality == BindingCardinality::MultipleSources && descriptor.constraints.max_length
        && binding.availability.accepted_absence.empty() && binding.sources.size() > *descriptor.constraints.max_length) {
        return check(error(ErrorCode::ConstraintViolation, "Required source count exceeds the target collection length limit."));
    }
    std::vector<ConfigValue> constants;
    for (std::size_t index = 0; index < binding.sources.size(); ++index) {
        const auto& source = binding.sources[index];
        if (snapshot_build && source_kind(source) != BindingSourceKind::Constant) {
            return check(error(ErrorCode::DisallowedBindingSource, "Snapshot-time values must be fixed constants."));
        }
        auto info = source_type(source, parent(node.id));
        if (const auto* failure = std::get_if<Diagnostic>(&info)) { return check(*failure); }
        const auto& typed = std::get<SourceType>(info);
        for (auto checked : {core::validate_binding(descriptor, source_kind(source), typed.type, binding.conversion),
            compatible_semantics(typed.semantics, descriptor.semantics)}) {
            if (failed(checked)) { return check(checked); }
        }
        if (auto checked = binding_dependency(source, node, binding, index); failed(checked)) { return check(checked); }
        if (const auto* path = binding_selector(source)) {
            if (auto checked = index_sources(*path, node, binding, descriptor.binding, index); failed(checked)) { return check(checked); }
        }
        if (const auto* value = std::get_if<ConfigValue>(&source)) {
            if (auto checked = config(*value, &node, &target_id, index, capabilities, snapshot_build,
                &descriptor.binding, &binding.availability); failed(checked)) { return check(checked); }
            switch (binding.conversion) {
            case ConversionKind::Exact: constants.push_back(*value); break;
            case ConversionKind::WrapOptional: constants.push_back(ConfigValue::some(*value)); break;
            case ConversionKind::Int64ToFloat64Explicit:
                constants.push_back(std::get<ConfigValue>(ConfigValue::real(static_cast<double>(*value->as_int64())))); break;
            }
        }
    }
    if (constants.size() == binding.sources.size()) {
        const auto value = binding.cardinality == BindingCardinality::MultipleSources
            ? std::get<ConfigValue>(ConfigValue::list(*descriptor.type.element_type(), constants)) : constants.front();
        const auto checked = [&]() {
            if constexpr (std::is_same_v<Target, InputDescriptor>) { return validate_input_value(descriptor, value); }
            else { return validate_parameter_value(descriptor, value); }
        }();
        if (const auto* failure = std::get_if<Diagnostic>(&checked)) { return check(*failure); }
        if constexpr (std::is_same_v<Target, ParameterDescriptor>) {
            if (descriptor.validate_with_inputs) {
                std::vector<InputId> bound;
                for (const auto& field : node.bindings) {
                    if (const auto* id = std::get_if<InputId>(&field.target)) { bound.push_back(*id); }
                }
                return check(descriptor.validate_with_inputs(value, bound));
            }
        }
    }
    return std::monostate{};
}

Check Validator::structural_parameters(const Node& value, const ToolDescriptor& tool)
{
    for (const auto& parameter : tool.parameters) {
        if (parameter.structural && parameter.validate_value) {
            if (auto checked = target(value, parameter); failed(checked)) { return checked; }
        }
    }
    return std::monostate{};
}

Check Validator::node(const Node& value)
{
    const auto* tool = descriptor(value);
    const bool injected = independent_target() && independent_target()->node == value.id;
    const auto* catalog = tool && tool->specialize ? tools_by_id_.at(tool->id) : tool;
    // Diagnose an invalid port definition before looking up the ports it would generate.
    if (tool) {
        if (auto checked = structural_parameters(value, *tool); failed(checked)) { return checked; }
        if (tool->validate_control_targets) {
            if (auto checked = detail::check_control_targets(*flow_, value, *tool); failed(checked)) { return checked; }
        }
    }
    for (const auto& binding : value.bindings) {
        if (injected && std::holds_alternative<InputId>(binding.target)) { continue; }
        bool known = false;
        auto where = location(value.id);
        if (const auto* id = std::get_if<InputId>(&binding.target)) {
            const auto active = inputs(value);
            known = std::ranges::find(active, *id, &InputDescriptor::id) != active.end()
                || (catalog && catalog != tool && std::ranges::find(catalog->inputs, *id, &InputDescriptor::id) != catalog->inputs.end());
            where.input = *id;
        } else {
            const auto parameter_id = std::get<ParameterId>(binding.target); where.parameter = parameter_id;
            known = catalog && find(catalog->parameters, parameter_id);
        }
        if (!known) { return error(ErrorCode::UnknownTarget, "Binding target is not declared by this node.", where); }
    }
    if (!injected) {
        for (const auto& input : inputs(value)) { if (auto checked = target(value, input); failed(checked)) { return checked; } }
    }
    if (tool) {
        if (tool->state && !tool->state_parameters.initial_value) {
            if (auto checked = config(tool->state->initial_value, nullptr, nullptr, 0, nullptr, true); failed(checked)) {
                auto where = location(value.id); where.tool = tool->id;
                return contextualize(std::move(checked), where);
            }
        }
        for (const auto& parameter : tool->parameters) {
            if (parameter.structural && parameter.validate_value) { continue; }
            if (auto checked = target(value, parameter); failed(checked)) { return checked; }
        }
    }
    for (const auto& output : outputs(value)) {
        auto where = location(value.id); where.output = output.id;
        if (auto checked = contextualize(register_semantics(output.semantics), where); failed(checked)) { return checked; }
    }
    for (const auto& bound : value.resources) {
        const auto requirement = catalog ? std::ranges::find(catalog->resources, bound.slot, &ResourceRequirement::slot)
            : std::vector<ResourceRequirement>::const_iterator{};
        if (!catalog || requirement == catalog->resources.end()) { return error(ErrorCode::UnknownTarget, "Resource slot is not declared by this node."); }
        if (catalog != tool && std::ranges::find(tool->resources, bound.slot, &ResourceRequirement::slot) == tool->resources.end()) { continue; }
        if (bound.resource.kind != requirement->kind) { return error(ErrorCode::ResourceKindMismatch, "Resource does not match the slot's required kind."); }
        if (auto checked = validate_resource_reference(bound.resource, solution_.resources); failed(checked)) { return checked; }
    }
    if (tool) {
        for (const auto& requirement : tool->resources) {
            if (requirement.required && std::ranges::find(value.resources, requirement.slot, &NodeResourceBinding::slot) == value.resources.end()) {
                if (tool->requires_entry_reachability && requirement.kind == ResourceKind::Image) {
                    return error(ErrorCode::MissingRequiredValue,
                        "图像源「" + value.name + "」缺少有效图像，请重新导入本地图像。", location(value.id));
                }
                return error(ErrorCode::MissingRequiredValue, "Required resource slot has no binding.", location(value.id));
            }
        }
        if (const auto& inputs = tool->region_inputs; !injected && inputs && inputs->mask_resource) {
            auto where = location(value.id);
            const auto inspected = region_mask_usage(value, *tool);
            if (const auto* failure = std::get_if<Diagnostic>(&inspected)) { return contextualize(*failure, where); }
            const auto& usage = std::get<RegionMaskUsage>(inspected);
            const auto slot = std::ranges::find(value.resources, *inputs->mask_resource, &NodeResourceBinding::slot);
            if (usage.resource) {
                where.resource = usage.resource->id;
                if (slot == value.resources.end()) {
                    return error(ErrorCode::MissingRequiredValue, "The ROI or its shields require a mask slot binding.", where);
                }
                if (slot->resource.id != usage.resource->id) {
                    return error(ErrorCode::InvalidResource, "The bound mask does not match the ROI or its shields.", where);
                }
                // An unpinned slot takes the definition's revision when preparing the invocation.
                return contextualize(validate_resource_reference(*usage.resource, solution_.resources), where);
            }
            if (!usage.resource && slot != value.resources.end() && inputs->shields && inputs->shield_resources && !usage.unresolved) {
                where.resource = slot->resource.id;
                return error(ErrorCode::InvalidResource, "The bound mask is unused by the ROI and its shields.", where);
            }
        }
    }
    return std::monostate{};
}

Check Validator::exports(const PublicInterface& interface, const std::vector<OutputMapping>& outputs,
    const std::vector<ControlOutputMapping>& controls, Scope scope)
{
    const auto* group = scope ? std::get_if<GroupConfiguration>(&find_node(*flow_, *scope)->configuration) : nullptr;
    const auto* loop = group && group->loop ? &*group->loop : nullptr;
    if (loop && group->entries.empty()) {
        return error(ErrorCode::IncompleteExecutionScope, "A loop body requires an explicit entry.", location(scope));
    }
    if (loop && loop->break_source && !contains(scope_index(scope).reachable, *loop->break_source)) {
        return error(ErrorCode::IncompleteExecutionScope, "Loop break source is outside the body entry range.", location(scope));
    }
    for (const auto& declared : interface.outputs) {
        auto where = location(scope); where.output = declared.id;
        const auto it = std::ranges::find(outputs, declared.id, &OutputMapping::output);
        if (it == outputs.end()) { return error(ErrorCode::MissingRequiredValue, "Public output is missing its internal export mapping.", where); }
        auto source = output(it->source, scope);
        if (const auto* failure = std::get_if<Diagnostic>(&source)) { return contextualize(*failure, where); }
        const auto& info = std::get<SourceType>(source);
        auto expected = declared.type;
        if (loop) {
            const auto item = std::ranges::find(loop->exports, declared.id, &LoopExport::output);
            if (item == loop->exports.end()) { return error(ErrorCode::MissingRequiredValue, "A loop output requires an export mode.", where); }
            if (item->mode == LoopExportMode::Collect || ((item->mode == LoopExportMode::First || item->mode == LoopExportMode::Last)
                    && expected.kind() == TypeKind::Optional && info.type != expected)) {
                expected = *declared.type.element_type();
            }
        }
        if (info.type != expected) { return error(ErrorCode::TypeMismatch, "The exported value does not match the public output type.", where); }
        if (auto checked = contextualize(compatible_semantics(info.semantics, declared.semantics), where); failed(checked)) { return checked; }
        if (!contains(scope_index(scope).reachable, it->source.node)) {
            return error(ErrorCode::IncompleteExecutionScope, "Public output producer is outside the explicit entry range.", where);
        }
    }
    for (const auto& declared : interface.control_outputs) {
        auto where = location(scope);
        const auto it = std::ranges::find(controls, declared.id, &ControlOutputMapping::output);
        if (it == controls.end()) { return error(ErrorCode::MissingRequiredValue, "Public control outlet is missing its internal export mapping.", where); }
        const auto* source = find_node(*flow_, it->source);
        if (!source) { return error(ErrorCode::UnknownTarget, "Control export source does not exist.", where); }
        if (parent(source->id) != scope) { return error(ErrorCode::ScopeViolation, "Control exports must originate in their immediate internal scope.", where); }
        if (!contains(scope_index(scope).reachable, source->id)) {
            return error(ErrorCode::IncompleteExecutionScope, "Control export source is outside the explicit entry range.", where);
        }
        if (auto checked = contextualize(control_outlet(*source, it->source_output), where); failed(checked)) { return checked; }
    }
    return std::monostate{};
}

template<SchemaIdentity T> T key(std::string_view text)
{ return std::get<T>(SchemaIdFactory::parse<T>(text)); }
DataType enumeration(std::string_view schema, std::initializer_list<std::string_view> names)
{
    std::vector<EnumMember> members;
    for (const auto name : names) { members.push_back({key<EnumMemberId>(name), std::string(name)}); }
    return std::get<DataType>(DataType::enumeration(key<SchemaId>(schema), 1, members));
}
} // namespace

core::Result<std::monostate> validate_solution_graph(const Solution& solution)
{
    if (!solution.graph) { return std::monostate{}; }
    const auto& graph = *solution.graph;
    const auto location = [&](std::optional<WorkflowId> workflow = {}) {
        DiagnosticLocation where;
        where.solution = solution.id;
        where.workflow = workflow;
        return where;
    };
    if (solution.format_version != solution_graph_manifest_version) {
        return error(ErrorCode::UnsupportedSolutionFormat, "A solution graph requires manifest version 2.", location());
    }
    if (graph.entries.empty()) {
        return error(ErrorCode::IncompleteExecutionScope, "The solution graph requires at least one entry workflow.", location());
    }
    std::set<WorkflowId> entries;
    for (const auto id : graph.entries) {
        if (!find_workflow(solution, id)) { return error(ErrorCode::UnknownTarget, "Unknown solution entry workflow.", location(id)); }
        if (!entries.insert(id).second) { return error(ErrorCode::DuplicateIdentity, "Duplicate solution entry workflow.", location(id)); }
    }

    std::map<WorkflowId, std::vector<WorkflowId>> successors;
    std::map<WorkflowId, std::size_t> predecessors;
    for (const auto id : entries) { predecessors.emplace(id, 0); }
    std::set<std::tuple<WorkflowId, WorkflowId, std::optional<ControlOutputId>>> links;
    for (const auto& link : graph.links) {
        const auto* source = find_workflow(solution, link.source);
        if (!source || !find_workflow(solution, link.target)) {
            return error(ErrorCode::UnknownTarget, "Unknown endpoint of a solution control link.", location(source ? link.target : link.source));
        }
        if (link.output && !find(source->interface.control_outputs, *link.output)) {
            return error(ErrorCode::InvalidControlLink, "The solution link uses an undeclared public control outlet.", location(link.source));
        }
        if (link.output && std::ranges::find(source->control_exports, *link.output, &ControlOutputMapping::output) == source->control_exports.end()) {
            return error(ErrorCode::MissingRequiredValue, "The solution link's public control outlet has no export mapping.", location(link.source));
        }
        if (!links.emplace(link.source, link.target, link.output).second) {
            return error(ErrorCode::InvalidControlLink, "Duplicate solution control link.", location(link.target));
        }
        successors[link.source].push_back(link.target);
        predecessors.try_emplace(link.source, 0);
        ++predecessors[link.target];
    }

    std::vector<WorkflowId> ready;
    for (const auto& [id, count] : predecessors) { if (!count) { ready.push_back(id); } }
    auto remaining = predecessors;
    for (std::size_t index = 0; index < ready.size(); ++index) {
        const auto adjacent = successors.find(ready[index]);
        if (adjacent == successors.end()) { continue; }
        for (const auto target : adjacent->second) {
            if (--remaining.at(target) == 0) { ready.push_back(target); }
        }
    }
    if (ready.size() != remaining.size()) {
        const auto blocked = std::ranges::find_if(remaining, [](const auto& item) { return item.second != 0; });
        return error(ErrorCode::ControlCycle, "Solution control links contain a cycle.", location(blocked->first));
    }
    for (const auto& [id, count] : predecessors) {
        if ((count == 0) != entries.contains(id)) {
            return error(ErrorCode::IncompleteExecutionScope, count == 0 ? "A solution control source is unreachable from the entries."
                : "A solution entry also has incoming control links.", location(id));
        }
    }

    std::map<WorkflowId, std::set<WorkflowId>> downstream;
    std::set<std::pair<WorkflowId, InputId>> supplied;
    for (const auto& binding : graph.bindings) {
        const auto* source = find_workflow(solution, binding.source);
        const auto* target = find_workflow(solution, binding.target);
        auto where = location(binding.target);
        where.input = binding.input;
        where.output = binding.output;
        if (!source || !target) {
            return error(ErrorCode::UnknownTarget, "Unknown workflow in a solution port mapping.", where);
        }
        const auto* output = find(source->interface.outputs, binding.output);
        const auto* input = find(target->interface.inputs, binding.input);
        if (!output || !input) { return error(ErrorCode::UnknownTarget, "A solution mapping must connect declared public ports.", where); }
        if (std::ranges::find(source->outputs, binding.output, &OutputMapping::output) == source->outputs.end()) {
            return error(ErrorCode::MissingRequiredValue, "The mapped public output has no export mapping in its source workflow.", where);
        }
        if (!supplied.emplace(binding.target, binding.input).second) {
            return error(ErrorCode::InvalidBinding, "A public input may have only one solution mapping.", where);
        }
        if (output->type != input->type) { return error(ErrorCode::TypeMismatch, "Mapped public port types must match exactly.", where); }
        if (auto checked = compatible_semantics(output->semantics, input->semantics); auto* invalid = std::get_if<Diagnostic>(&checked)) {
            invalid->location = where;
            return checked;
        }
        if (!downstream.contains(binding.source)) { downstream.emplace(binding.source, reachable(successors, {binding.source})); }
        if (binding.source == binding.target || !downstream.at(binding.source).contains(binding.target)) {
            return error(ErrorCode::ControlOrderConflict, "A mapped output must originate in a strict control predecessor.", where);
        }
    }
    for (const auto& [id, count] : predecessors) {
        const auto* flow = find_workflow(solution, id);
        if (count == 0 || !flow->enabled) { continue; } // The caller supplies entry inputs; disabled workflows never run.
        for (const auto& input : flow->interface.inputs) {
            if ((input.required || !input.default_value) && !supplied.contains({id, input.id})) {
                auto where = location(id); where.input = input.id;
                return error(ErrorCode::MissingRequiredValue, "A required downstream input needs a solution mapping or a default.", where);
            }
        }
    }
    return std::monostate{};
}

core::Result<core::DataType> system_field_type(SystemField field)
{
    switch (field) {
    case SystemField::ExecutionStatus:
        return enumeration("visionpro.execution_status", {"Pending", "Running", "Succeeded", "Failed", "Skipped", "Cancelled", "TimedOut"});
    case SystemField::Judgement: return enumeration("visionpro.judgement", {"NotEvaluated", "OK", "NG"});
    case SystemField::Elapsed: return core::DataType::integer();
    case SystemField::Diagnostics: {
        const auto severity = enumeration("visionpro.severity", {"Info", "Warning", "Error"});
        auto record = core::DataType::record(key<core::SchemaId>("visionpro.diagnostic"), 1, {
            {key<core::FieldId>("code"), core::DataType::integer()},
            {key<core::FieldId>("severity"), severity},
            {key<core::FieldId>("message"), core::DataType::string()}});
        return core::DataType::list(std::get<core::DataType>(record));
    }
    }
    return error(core::ErrorCode::InvalidBinding, "Unknown system result field.");
}
namespace {
template<class Validate>
auto validate_current_model(const Solution& solution, std::span<const core::ToolDescriptor> tools, Validate validate)
    -> decltype(validate(solution))
{
    const bool threshold = supports_current_threshold(tools);
    const bool image_output = supports_current_image_output(tools);
    const auto needs_projection = [&](const Workflow& flow) { return std::ranges::any_of(flow.nodes, [&](const Node& node) {
        const auto* t = std::get_if<ToolConfiguration>(&node.configuration);
        return (t && t->send_definition) || (threshold && is_legacy_threshold(node)) || detail::image_roi_tool(node, tools) ||
               (image_output && needs_image_output_migration(node));
    }); };
    if (!std::ranges::any_of(solution.workflows, needs_projection)) {
        return validate(solution);
    }
    auto candidate = solution;
    if (image_output) {
        auto upgraded = migrate_image_outputs(candidate);
        if (auto* failure = std::get_if<core::Diagnostic>(&upgraded)) { return std::move(*failure); }
    }
    if (threshold) {
        auto converted = migrate_thresholds(candidate);
        if (auto* failure = std::get_if<core::Diagnostic>(&converted)) { return std::move(*failure); }
    }
    auto sends = project_named_sends(candidate);
    if (auto* e = std::get_if<core::Diagnostic>(&sends)) return *e;
    auto projected = detail::project_image_rois(candidate, tools);
    if (auto* failure = std::get_if<core::Diagnostic>(&projected)) { return std::move(*failure); }
    return validate(candidate);
}
} // namespace

core::Result<ValidationIndex> validate_solution(const Solution& solution,
    std::span<const core::ToolDescriptor> tools, std::span<const core::SchemaSupport> support)
{
    return validate_current_model(solution, tools, [&](const Solution& candidate) {
        return Validator(candidate, tools, support).run();
    });
}

core::Result<std::monostate> validate_camera_trigger_ownership(const Solution& solution,
    const Workflow& flow, std::span<const core::ToolDescriptor> tools)
{
    if (!flow.trigger || !flow.trigger->camera) { return std::monostate{}; }
    const auto device_id = flow.trigger->camera->device;
    const auto* source = find(solution.resources, device_id);
    const auto* device = source ? std::get_if<core::DeviceResource>(&source->location) : nullptr;
    const auto same_camera = [&](const core::ResourceReference& bound) {
        if (bound.id == device_id) { return true; }
        const auto* definition = find(solution.resources, bound.id);
        const auto* other = definition ? std::get_if<core::DeviceResource>(&definition->location) : nullptr;
        if (!device || !other || device->adapter != other->adapter) { return false; }
        static const auto serial = key<core::FieldId>("serial");
        const auto* left = device->configuration.field(serial);
        const auto* right = other->configuration.field(serial);
        return left && right && left->as_string() && !left->as_string()->empty() && *left == *right;
    };
    std::vector<core::NodeId> pending = flow.entries;
    std::set<core::NodeId> visited;
    Graph successors;
    for (const auto& link : flow.control_links) { successors[link.source].push_back(link.target); }
    while (!pending.empty()) {
        const auto id = pending.back();
        pending.pop_back();
        if (!visited.insert(id).second) { continue; }
        const auto* node = find_node(flow, id);
        if (!node) { continue; }
        if (const auto next = successors.find(id); next != successors.end()) {
            pending.insert(pending.end(), next->second.begin(), next->second.end());
        }
        if (!node->enabled) { continue; }
        if (const auto* group = std::get_if<GroupConfiguration>(&node->configuration)) {
            pending.insert(pending.end(), group->entries.begin(), group->entries.end());
            continue;
        }
        if (std::ranges::none_of(node->resources, [](const auto& binding) {
            return binding.resource.kind == core::ResourceKind::Device;
        })) { continue; }
        const auto* configured = std::get_if<ToolConfiguration>(&node->configuration);
        if (!configured) { continue; }
        const auto declared = std::ranges::find(tools, configured->type, &core::ToolDescriptor::id);
        if (declared == tools.end()) { continue; }
        const auto active = specialize_tool(*declared, *node);
        for (const auto& binding : node->resources) {
            if (binding.resource.kind != core::ResourceKind::Device || !same_camera(binding.resource)) { continue; }
            if (std::ranges::find(active.resources, binding.slot, &core::ResourceRequirement::slot) == active.resources.end()) { continue; }
            core::DiagnosticLocation where;
            where.solution = solution.id; where.workflow = flow.id; where.node = id; where.resource = binding.resource.id;
            return error(core::ErrorCode::InvalidResource, "Camera trigger and node '" + node->name
                + "' both acquire the same device. Bind the delivered workflow image or select a different camera.", where);
        }
    }
    return std::monostate{};
}

core::Result<std::vector<core::Diagnostic>> diagnose_solution(const Solution& solution,
    std::span<const core::ToolDescriptor> tools)
{
    return validate_current_model(solution, tools, [&](const Solution& candidate) {
        return Validator(candidate, tools, {}).diagnose();
    });
}

Check Validator::public_catalog()
{
    if (auto setup = initialize(); failed(setup)) { return setup; }
    for (const auto& flow : solution_.workflows) {
        flow_ = &flow;
        if (auto result = public_interface(flow.interface, location()); failed(result)) { return result; }
        for (const auto& node : flow.nodes) {
            if (const auto* group = std::get_if<GroupConfiguration>(&node.configuration)) {
                if (auto result = public_interface(group->interface, location(node.id)); failed(result)) { return result; }
            }
        }
    }
    return std::monostate{};
}

core::Result<std::monostate> validate_public_catalog(const Solution& solution, std::span<const core::ToolDescriptor> tools)
{ return Validator(solution, tools, {}).public_catalog(); }

// Apply only the selected node's projection. A draft can contain unrelated,
// incomplete nodes that must not prevent editing another binding.
namespace {
Check project_binding_node(const Solution& solution, const Node& node, std::span<const ToolDescriptor> tools,
    std::optional<Node>& copy)
{
    const auto* tool = std::get_if<ToolConfiguration>(&node.configuration);
    if (!tool) { return std::monostate{}; }
    if (tool->send_definition) { return project_named_send(copy.emplace(node), solution); }
    const auto active = detail::image_roi_tool(node, tools);
    if (!active) { return std::monostate{}; }
    return detail::project_image_roi(copy.emplace(node), *active);
}
} // namespace

void Validator::prepare_binding_scope(const Workflow& flow, const Node& consumer)
{
    begin_workflow(flow);
    for (const auto& tool : tools_) { tools_by_id_.emplace(tool.id, &tool); }
    const auto owner = parent(consumer.id);
    add_scope(owner);
    const auto* container = owner ? find_node(flow, *owner) : nullptr;
    const auto* group = container ? std::get_if<GroupConfiguration>(&container->configuration) : nullptr;
    for (const auto& edge : flow.control_links) {
        if (parent(edge.source) == owner && parent(edge.target) == owner) { control_[edge.source].push_back(edge.target); }
    }
    combined_ = control_;
    const auto active = reachable(control_, group ? group->entries : flow.entries);
    scope_index(owner).reachable.assign(active.begin(), active.end());
    // Only binding edits use an unprojected draft. Resolve each affected sibling once
    // before following references, including references to nodes later in the file.
    std::deque<Node> copies;
    std::vector<const Node*> siblings;
    (void)descriptor(consumer);
    for (const auto& original : flow.nodes) {
        if (original.id == consumer.id || parent(original.id) != owner) { continue; }
        std::optional<Node> projected;
        if (failed(project_binding_node(solution_, original, tools_, projected))) { continue; }
        const auto& node = projected ? copies.emplace_back(std::move(*projected)) : original;
        if (projected) { (void)descriptor(node); }
        siblings.push_back(&node);
    }
    for (const auto* sibling : siblings) {
        const auto& node = *sibling;
        const auto* tool = descriptor(node);
        if (!tool && !std::holds_alternative<GroupConfiguration>(node.configuration)) { continue; }
        const auto collect = [&](const auto& field) {
            const auto bound = std::ranges::find(node.bindings, BindingTarget{field.id}, &Binding::target);
            if (bound != node.bindings.end() && !failed(validate_binding_shape(*bound))) { (void)target(node, field); }
        };
        for (const auto& input : inputs(node)) { collect(input); }
        if (tool) { for (const auto& parameter : tool->parameters) { collect(parameter); } }
    }
}

std::set<NodeId> Validator::producers(const Node& consumer, const AvailabilityPolicy& availability)
{
    std::set<NodeId> result;
    for (const auto& node : flow_->nodes) {
        if (parent(node.id) == parent(consumer.id)
            && (node.enabled || contains(availability.accepted_absence, MissingReason::Disabled))
            && !failed(dependency_order(node.id, consumer))) { result.insert(node.id); }
    }
    return result;
}

Check Validator::edited_target(const Node& consumer, const BindingTarget& edited)
{
    const auto* tool = descriptor(consumer);
    if (const auto* id = std::get_if<InputId>(&edited); id && (tool || std::holds_alternative<GroupConfiguration>(consumer.configuration))) {
        const auto active = inputs(consumer);
        if (const auto field = std::ranges::find(active, *id, &InputDescriptor::id); field != active.end()) { return target(consumer, *field); }
    } else if (tool && std::holds_alternative<ParameterId>(edited)) {
        if (const auto* field = find(tool->parameters, std::get<ParameterId>(edited))) { return target(consumer, *field); }
    }
    return error(ErrorCode::UnknownTarget, "The selected target is not active.");
}

std::set<NodeId> binding_producers(const Solution& solution, const Workflow& flow, NodeId consumer,
    std::span<const ToolDescriptor> tools, const AvailabilityPolicy& availability)
{
    const auto* node = find_node(flow, consumer);
    if (!node) { return {}; }
    Validator validator(solution, tools, {});
    validator.prepare_binding_scope(flow, *node);
    return validator.producers(*node, availability);
}

Result<DataType> selected_output_type(const DataType& type, const FixedSelector& selector)
{
    auto result = select({type, {}}, expand_selector(selector));
    if (const auto* failure = std::get_if<Diagnostic>(&result)) { return *failure; }
    return std::get<SourceType>(result).type;
}

Check validate_edited_binding(const Solution& solution, const Workflow& flow, const Node& consumer,
    const BindingTarget& target, std::span<const ToolDescriptor> tools)
{
    // Check the original field before projecting dynamic inputs. Other draft fields may be incomplete.
    const auto bound = std::ranges::find(consumer.bindings, target, &Binding::target);
    if (bound != consumer.bindings.end()) {
        auto checked = validate_binding_shape(*bound);
        if (auto* failure = std::get_if<Diagnostic>(&checked)) {
            failure->location.solution = solution.id;
            failure->location.workflow = flow.id;
            failure->location.node = consumer.id;
            return checked;
        }
        if (std::ranges::find(bound + 1, consumer.bindings.end(), target, &Binding::target) != consumer.bindings.end()) {
            DiagnosticLocation where{solution.id, flow.id, consumer.id};
            if (const auto* id = std::get_if<InputId>(&target)) { where.input = *id; }
            else { where.parameter = std::get<ParameterId>(target); }
            return error(ErrorCode::InvalidBinding, "The same target cannot have more than one binding.", where);
        }
    }
    std::optional<Node> projected;
    if (auto checked = project_binding_node(solution, consumer, tools, projected); failed(checked)) { return checked; }
    const auto& active = projected ? *projected : consumer;
    Validator validator(solution, tools, {});
    validator.prepare_binding_scope(flow, active);
    return validator.edited_target(active, target);
}

core::Result<ValidationIndex> detail::validate_execution_scope(const RunRequest& request)
{ return Validator(request.snapshot().solution(), request.snapshot().tools(), {}).selected(request); }

} // namespace visionpro::workflow
