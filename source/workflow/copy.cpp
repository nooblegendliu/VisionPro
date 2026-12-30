#include <visionpro/workflow/copy.hpp>
#include <visionpro/workflow/named_send.hpp>
#include "model_shape.hpp"
#include <visionpro/core/id_factory.hpp>

#include <algorithm>
#include <set>
#include <type_traits>
#include <utility>

namespace visionpro::workflow {
namespace {
using namespace core;

Diagnostic error(ErrorCode code, std::string message)
{ return {code, Severity::Error, {}, std::move(message)}; }

bool valid(ExternalReferencePolicy policy)
{ return policy == ExternalReferencePolicy::Preserve || policy == ExternalReferencePolicy::Reject; }

class Copier {
public:
    explicit Copier(ExternalReferencePolicy policy) : policy_(policy) {}
    IdentityRemap identities;
    CopyReport report;
    std::optional<Diagnostic> failure;
    std::map<NodeId, WorkflowId> node_owners;
    std::set<RegionId> region_ids;
    std::set<VariableId> variable_ids;

    template <PersistentId Id>
    void assign(const Id& old, std::map<Id, Id>& mapping, std::set<Id>& reserved)
    {
        if (failure || mapping.contains(old)) { return; }
        for (int attempt = 0; attempt < 64; ++attempt) {
            auto generated = IdFactory::generate<Id>();
            if (const auto* invalid = std::get_if<Diagnostic>(&generated)) { failure = *invalid; return; }
            const auto replacement = std::get<Id>(generated);
            if (reserved.insert(replacement).second) { mapping.emplace(old, replacement); return; }
        }
        failure = error(ErrorCode::IdGenerationFailed, "Unable to allocate a collision-free copy identity.");
    }

    void collect(const ConfigValue& value)
    {
        if (const auto* region = value.as_region2d()) { region_ids.insert(region->id); }
        if (const auto* fields = value.fields()) { for (const auto& field : *fields) { collect(field.value); } }
        if (const auto* elements = value.elements()) { for (const auto& element : *elements) { collect(element); } }
        if (const auto* item = value.optional_value()) { collect(*item); }
    }
    void collect(const PublicInterface& interface)
    {
        for (const auto& input : interface.inputs) {
            if (input.default_value) { collect(*input.default_value); }
            for (const auto& value : input.constraints.allowed_values) { collect(value); }
        }
    }
    void collect(std::span<const GlobalVariableDefinition> variables)
    {
        for (const auto& variable : variables) {
            if (!variable_ids.insert(variable.id).second) {
                failure = error(ErrorCode::DuplicateIdentity, "Copy source repeats a variable identity.");
                return;
            }
            collect(variable.initial_value);
        }
    }
    void collect(const Node& node)
    {
        for (const auto& binding : node.bindings) {
            for (const auto& source : binding.sources) {
                if (const auto* value = std::get_if<ConfigValue>(&source)) { collect(*value); }
            }
        }
        if (const auto* group = std::get_if<GroupConfiguration>(&node.configuration)) {
            collect(group->interface);
            collect(group->local_variables);
            if (group->loop) {
                for (const auto& item : group->loop->exports) { if (item.initial) { collect(*item.initial); } }
            }
        }
    }
    template<PersistentId Id>
    void allocate(const std::set<Id>& owned, std::map<Id, Id>& remap, std::set<Id> reserved)
    {
        for (const auto& id : owned) { assign(id, remap, reserved); }
    }

    template <class Reference>
    void external(const Reference& reference)
    {
        if (failure) { return; }
        if (policy_ == ExternalReferencePolicy::Reject) {
            auto invalid = error(ErrorCode::ExternalReference, "Copy contains a reference outside the copied ownership boundary.");
            if constexpr (std::same_as<Reference, SendDefinitionId>) {
                invalid.message = "复制的节点引用方案级发送定义 " + reference.to_string() + "，当前复制策略不允许保留外部引用。";
            }
            invalid.location.node = owner_;
            failure = std::move(invalid);
        } else { report.preserved_references.push_back({owner_, reference}); }
    }
    ResourceReference resource(ResourceReference reference)
    {
        if (const auto mapped = identities.resources.find(reference.id); mapped != identities.resources.end()) {
            reference.id = mapped->second;
        } else { external(reference); }
        return reference;
    }
    bool internal(const WorkflowId& workflow, const NodeId& node) const
    {
        const auto owner = node_owners.find(node);
        return owner != node_owners.end() && owner->second == workflow && identities.nodes.contains(node);
    }
    void remap_selector(Selector& selector)
    {
        for (auto& step : selector) {
            if (auto* dynamic = std::get_if<DynamicElementSelection>(&step)) {
                // The input has a fixed path. Copying only remaps persistent identities.
                auto mapped = source(index_binding_source(dynamic->source));
                dynamic->source = std::get<IndexSource>(make_index_source(mapped));
            }
        }
    }
    OutputReference output(OutputReference reference)
    {
        remap_selector(reference.selector);
        if (internal(reference.workflow, reference.node)) {
            reference.node = identities.nodes.at(reference.node);
            if (const auto workflow = identities.workflows.find(reference.workflow); workflow != identities.workflows.end()) {
                reference.workflow = workflow->second;
            }
        } else { external(reference); }
        return reference;
    }
    ScopedInputReference scoped_input(ScopedInputReference reference)
    {
        remap_selector(reference.selector);
        const bool owned = reference.group ? internal(reference.workflow, *reference.group)
            : identities.workflows.contains(reference.workflow);
        if (!owned) { external(reference); return reference; }
        if (reference.group) { reference.group = identities.nodes.at(*reference.group); }
        if (const auto workflow = identities.workflows.find(reference.workflow); workflow != identities.workflows.end()) {
            reference.workflow = workflow->second;
        }
        return reference;
    }
    GlobalReference global(GlobalReference reference)
    {
        remap_selector(reference.selector);
        if (const auto mapped = identities.variables.find(reference.variable); mapped != identities.variables.end()) {
            reference.variable = mapped->second;
        } else { external(reference); }
        return reference;
    }
    ControlOutputMapping control_export(ControlOutputMapping mapping, const WorkflowId& workflow)
    {
        if (internal(workflow, mapping.source)) { mapping.source = identities.nodes.at(mapping.source); }
        else { external(ControlExportReference{workflow, mapping}); }
        return mapping;
    }
    Transform2D transform(Transform2D value)
    {
        if (value.calibration) { value.calibration = resource(*value.calibration); }
        return value;
    }
    RegionSource region_source(RegionSource source)
    {
        std::visit([&](auto& item) {
            using T = std::decay_t<decltype(item)>;
            if constexpr (std::same_as<T, InheritedRegion>) {
                const auto mapped = output({item.workflow, item.node, item.output, {}});
                item.workflow = mapped.workflow;
                item.node = mapped.node;
            } else if (auto* mask = std::get_if<MaskConfig>(&item.geometry)) {
                mask->resource = resource(mask->resource);
                if (mask->mapping.transform) { mask->mapping.transform = transform(*mask->mapping.transform); }
            }
            if (item.transform) { item.transform = transform(*item.transform); }
        }, source);
        return source;
    }
    ConfigValue value(const ConfigValue& original)
    {
        const auto unpack = [&](Result<ConfigValue> result) {
            if (const auto* invalid = std::get_if<Diagnostic>(&result)) {
                if (!failure) { failure = *invalid; }
                return original;
            }
            return std::get<ConfigValue>(std::move(result));
        };
        switch (original.type().kind()) {
        case TypeKind::ResourceReference: return unpack(ConfigValue::resource_reference(resource(*original.as_resource_reference())));
        case TypeKind::Transform2D: return unpack(ConfigValue::transform2d(transform(*original.as_transform2d())));
        case TypeKind::Region2D: {
            auto region = *original.as_region2d();
            region.id = identities.regions.at(region.id);
            region.source = region_source(region.source);
            for (auto& exclusion : region.exclusions) { exclusion = region_source(exclusion); }
            return unpack(ConfigValue::region2d(region));
        }
        case TypeKind::Record: {
            auto fields = *original.fields();
            for (auto& field : fields) { field.value = value(field.value); }
            return unpack(ConfigValue::record(original.type(), fields));
        }
        case TypeKind::List: {
            auto elements = *original.elements();
            for (auto& element : elements) { element = value(element); }
            return unpack(ConfigValue::list(*original.type().element_type(), elements));
        }
        case TypeKind::Optional:
            return original.optional_value() ? ConfigValue::some(value(*original.optional_value())) : original;
        default: return original; // Other immutable payloads have no persistent references.
        }
    }
    PublicInterface public_interface(PublicInterface interface)
    {
        for (auto& input : interface.inputs) {
            if (input.default_value) { input.default_value = value(*input.default_value); }
            for (auto& allowed : input.constraints.allowed_values) { allowed = value(allowed); }
        }
        return interface;
    }
    void remap_variables(std::vector<GlobalVariableDefinition>& variables)
    {
        for (auto& variable : variables) {
            variable.id = identities.variables.at(variable.id);
            variable.initial_value = value(variable.initial_value);
        }
    }
    BindingSource source(const BindingSource& source)
    {
        return std::visit([&](const auto& item) -> BindingSource {
            using T = std::decay_t<decltype(item)>;
            if constexpr (std::same_as<T, ConfigValue>) { return value(item); }
            else if constexpr (std::same_as<T, OutputReference>) { return output(item); }
            else if constexpr (std::same_as<T, ScopedInputReference>) { return scoped_input(item); }
            else if constexpr (std::same_as<T, ResourceReference>) { return resource(item); }
            else { return global(item); }
        }, source);
    }
    Node node(const Node& original)
    {
        owner_ = original.id;
        auto result = original;
        result.id = identities.nodes.at(original.id);
        for (auto& binding : result.bindings) {
            for (auto& item : binding.sources) { item = source(item); }
        }
        for (auto& binding : result.resources) { binding.resource = resource(binding.resource); }
        for (auto& style : result.display_styles) { style.source = output(style.source); }
        for (auto& mapping : result.result_variables) {
            mapping.variable = global({mapping.variable, {}, {}}).variable;
        }
        if (auto* tool = std::get_if<ToolConfiguration>(&result.configuration)) {
            if (tool->send_definition) {
                auto it = identities.send_definitions.find(*tool->send_definition);
                if (it != identities.send_definitions.end()) { tool->send_definition = it->second; }
                else { external(*tool->send_definition); }
            }
            for (auto& target : tool->shared_targets) {
                if (auto* variable = std::get_if<VariableId>(&target)) {
                    *variable = global(GlobalReference{*variable, {}, {}}).variable;
                } else {
                    auto& queue = std::get<QueueId>(target);
                    const auto mapped = identities.queues.find(queue);
                    if (mapped != identities.queues.end()) { queue = mapped->second; }
                    else { external(queue); }
                }
            }
        }
        if (auto* group = std::get_if<GroupConfiguration>(&result.configuration)) {
            group->interface = public_interface(group->interface);
            remap_variables(group->local_variables);
            for (auto& entry : group->entries) {
                if (const auto found = identities.nodes.find(entry); found != identities.nodes.end()) { entry = found->second; }
                else { failure = error(ErrorCode::InvalidContainment, "A copied Group entry is not contained in its copied subtree."); }
            }
            for (auto& mapping : group->outputs) { mapping.source = output(mapping.source); }
            for (auto& mapping : group->control_exports) {
                mapping = control_export(mapping, node_owners.at(original.id));
            }
            if (group->loop) {
                for (auto& item : group->loop->exports) { if (item.initial) { item.initial = value(*item.initial); } }
                if (auto& source = group->loop->break_source; source) {
                    const auto found = identities.nodes.find(*source);
                    if (found == identities.nodes.end()) {
                        failure = error(ErrorCode::InvalidContainment, "A loop break source must be inside its copied subtree.");
                    } else { source = found->second; }
                }
            }
        }
        owner_.reset();
        return result;
    }
private:
    ExternalReferencePolicy policy_;
    std::optional<NodeId> owner_;
};

template <class Id>
bool collect_unique(const Id& id, std::set<Id>& identities)
{ return identities.insert(id).second; }

} // namespace

Result<SubgraphCopy> clone_subgraph(const Workflow& workflow, std::span<const NodeId> selected,
    ExternalReferencePolicy external_policy)
{
    if (!valid(external_policy) || selected.empty()) {
        return error(ErrorCode::InvalidModel, "Copy requires a nonempty selection and an explicit recognized external-reference policy.");
    }
    Copier copier(external_policy);
    std::set<NodeId> reserved_nodes;
    std::set<ControlLinkId> reserved_links;
    copier.collect(workflow.interface);
    copier.collect(workflow.local_variables);
    for (const auto& node : workflow.nodes) {
        if (!collect_unique(node.id, reserved_nodes)) { return error(ErrorCode::DuplicateIdentity, "Copy source repeats a node identity."); }
        copier.node_owners.emplace(node.id, workflow.id);
        copier.collect(node); // Reserve region IDs in unselected nodes too.
    }
    for (const auto& link : workflow.control_links) {
        if (!collect_unique(link.id, reserved_links)) { return error(ErrorCode::DuplicateIdentity, "Copy source repeats a control-link identity."); }
    }
    if (auto checked = detail::validate_branch_links(workflow); const auto* invalid = std::get_if<Diagnostic>(&checked)) {
        return *invalid;
    }
    // Validate containment through the hierarchy API before expanding any Group.
    if (const auto roots = children(workflow); const auto* invalid = std::get_if<Diagnostic>(&roots)) { return *invalid; }
    std::set<NodeId> selection;
    for (const auto& id : selected) {
        const auto* node = find_node(workflow, id);
        if (!node) { return error(ErrorCode::UnknownTarget, "Copy selection names an absent node."); }
        selection.insert(id);
        if (std::holds_alternative<GroupConfiguration>(node->configuration)) {
            const auto nested = descendants(workflow, id);
            if (const auto* invalid = std::get_if<Diagnostic>(&nested)) { return *invalid; }
            for (const auto& child : std::get<std::vector<NodeId>>(nested)) { selection.insert(child); }
        }
    }
    for (const auto& id : selection) { copier.assign(id, copier.identities.nodes, reserved_nodes); }
    // Unselected definitions remain in the original workflow. Reserve their IDs without rebasing references to them.
    auto reserved_regions = std::exchange(copier.region_ids, {});
    auto reserved_variables = std::exchange(copier.variable_ids, {});
    for (const auto& node : workflow.nodes) { if (selection.contains(node.id)) { copier.collect(node); } }
    copier.allocate(copier.region_ids, copier.identities.regions, std::move(reserved_regions));
    copier.allocate(copier.variable_ids, copier.identities.variables, std::move(reserved_variables));
    if (copier.failure) { return *copier.failure; }
    SubgraphCopy result{workflow.id, {}, {}, {}, {}, {}};
    for (const auto& node : workflow.nodes) { if (selection.contains(node.id)) { result.nodes.push_back(copier.node(node)); } }
    for (const auto& link : workflow.control_links) {
        const bool source = selection.contains(link.source), target = selection.contains(link.target);
        if (source && target) {
            copier.assign(link.id, copier.identities.control_links, reserved_links);
            if (copier.failure) { return *copier.failure; }
            result.control_links.push_back({copier.identities.control_links.at(link.id), copier.identities.nodes.at(link.source),
                link.output, copier.identities.nodes.at(link.target)});
        } else if (source || target) { copier.report.omitted_control_links.push_back(link); }
    }
    for (const auto& edge : workflow.containment) {
        if (!selection.contains(edge.child)) { continue; }
        const auto parent = copier.identities.nodes.find(edge.parent);
        if (parent == copier.identities.nodes.end()) {
            copier.external(edge);
            result.containment.push_back({edge.parent, copier.identities.nodes.at(edge.child)});
        } else { result.containment.push_back({parent->second, copier.identities.nodes.at(edge.child)}); }
    }
    if (copier.failure) { return *copier.failure; }
    result.identities = std::move(copier.identities);
    result.report = std::move(copier.report);
    return result;
}

Result<SolutionCopy> clone_solution(const Solution& solution, ExternalReferencePolicy external_policy,
    std::optional<WorkflowId> destination_workflow)
{
    if (!valid(external_policy)) { return error(ErrorCode::InvalidModel, "Copy requires a recognized external-reference policy."); }
    if (destination_workflow && solution.workflows.size() != 1) {
        return error(ErrorCode::InvalidModel, "Rebasing a copied scope requires exactly one source workflow.");
    }
    std::set<SendDefinitionId> send_ids;
    for (const auto& d : solution.send_definitions) { send_ids.insert(d.id); }
    // A detached package body has no host declarations. Validate its local shape,
    // then let Copier::node apply the caller's external-reference policy to the
    // original links. Owned definitions and invalid tool types are still checked.
    std::optional<Solution> local_shape;
    for (std::size_t w = 0; w < solution.workflows.size(); ++w) {
        const auto& flow = solution.workflows[w];
        for (std::size_t n = 0; n < flow.nodes.size(); ++n) {
            const auto* t = std::get_if<ToolConfiguration>(&flow.nodes[n].configuration);
            if (t && t->send_definition && !send_ids.contains(*t->send_definition) &&
                t->type.text() == "visionpro.communication.send_data") {
                if (!local_shape) { local_shape = solution; }
                std::get<ToolConfiguration>(local_shape->workflows[w].nodes[n].configuration).send_definition.reset();
            }
        }
    }
    if (auto checked = validate_model_shape(local_shape ? *local_shape : solution);
        const auto* invalid = std::get_if<Diagnostic>(&checked)) { return *invalid; }
    if (auto checked = validate_solution_graph(solution); const auto* invalid = std::get_if<Diagnostic>(&checked)) { return *invalid; }
    Copier copier(external_policy);
    std::set<SolutionId> solution_ids{solution.id};
    std::set<CommunicationEventId> event_ids;
    std::set<CommunicationSignalId> signal_ids;
    std::set<FrameGrabberCameraId> grabber_ids;
    for (const auto& camera : solution.frame_grabber_cameras) { grabber_ids.insert(camera.id); }
    for (const auto& rule : solution.communication_signals) { signal_ids.insert(rule.id); }
    for (const auto& rule : solution.communication_events) { event_ids.insert(rule.id); }
    std::set<WorkflowId> workflow_ids;
    std::set<NodeId> node_ids;
    std::set<ControlLinkId> link_ids;
    std::set<ResourceId> resource_ids;
    std::set<QueueId> queue_ids;
    for (const auto& workflow : solution.workflows) {
        workflow_ids.insert(workflow.id);
        copier.collect(workflow.interface);
        copier.collect(workflow.local_variables);
        for (const auto& node : workflow.nodes) {
            node_ids.insert(node.id);
            copier.node_owners.emplace(node.id, workflow.id);
            copier.collect(node);
        }
        for (const auto& link : workflow.control_links) {
            if (!find_node(workflow, link.source) || !find_node(workflow, link.target)) {
                auto invalid = error(ErrorCode::InvalidModel, "A copied control link must connect nodes owned by its workflow.");
                invalid.location.workflow = workflow.id;
                invalid.location.control_link = link.id;
                return invalid;
            }
            link_ids.insert(link.id);
        }
    }
    for (const auto& resource : solution.resources) {
        resource_ids.insert(resource.id);
        if (const auto* device = std::get_if<DeviceResource>(&resource.location)) { copier.collect(device->configuration); }
    }
    copier.collect(solution.variables);
    for (const auto& queue : solution.queues) { queue_ids.insert(queue.id); }
    copier.assign(solution.id, copier.identities.solutions, solution_ids);
    copier.allocate(send_ids, copier.identities.send_definitions, send_ids);
    copier.allocate(event_ids, copier.identities.communication_events, event_ids);
    copier.allocate(signal_ids, copier.identities.communication_signals, signal_ids);
    copier.allocate(grabber_ids, copier.identities.frame_grabber_cameras, grabber_ids);
    for (const auto& workflow : solution.workflows) {
        if (destination_workflow) { copier.identities.workflows.emplace(workflow.id, *destination_workflow); }
        else { copier.assign(workflow.id, copier.identities.workflows, workflow_ids); }
        for (const auto& node : workflow.nodes) { copier.assign(node.id, copier.identities.nodes, node_ids); }
        for (const auto& link : workflow.control_links) { copier.assign(link.id, copier.identities.control_links, link_ids); }
    }
    for (const auto& resource : solution.resources) { copier.assign(resource.id, copier.identities.resources, resource_ids); }
    copier.allocate(copier.variable_ids, copier.identities.variables, copier.variable_ids);
    for (const auto& queue : solution.queues) { copier.assign(queue.id, copier.identities.queues, queue_ids); }
    copier.allocate(copier.region_ids, copier.identities.regions, copier.region_ids);
    if (copier.failure) { return *copier.failure; }
    auto result = solution;
    result.id = copier.identities.solutions.at(solution.id);
    for (auto& route : result.camera_trigger_routes) {
        route.camera = copier.identities.resources.at(route.camera);
        for (auto& flow : route.workflows) { flow = copier.identities.workflows.at(flow); }
    }
    for (auto& rule : result.communication_signals) {
        rule.id = copier.identities.communication_signals.at(rule.id);
        rule.device = copier.identities.resources.at(rule.device);
        if (auto* f = std::get_if<WorkflowStateSignal>(&rule.source)) { f->workflow = copier.identities.workflows.at(f->workflow); }
        if (auto* c = std::get_if<CameraStateSignal>(&rule.source)) { c->camera = copier.identities.resources.at(c->camera); }
    }
    for (auto& d : result.send_definitions) {
        d.id = copier.identities.send_definitions.at(d.id);
        d.device = copier.identities.resources.at(d.device);
    }
    for (auto& rule : result.communication_events) {
        rule.id = copier.identities.communication_events.at(rule.id);
        rule.device = copier.identities.resources.at(rule.device);
        for (auto& target : rule.targets) {
            target.workflow = copier.identities.workflows.at(target.workflow);
            if (target.node) { target.node = copier.identities.nodes.at(*target.node); }
        }
    }
    if (result.graph) {
        const auto& ids = copier.identities.workflows;
        for (auto& entry : result.graph->entries) { entry = ids.at(entry); }
        for (auto& link : result.graph->links) {
            link.source = ids.at(link.source);
            link.target = ids.at(link.target);
        }
        for (auto& binding : result.graph->bindings) {
            binding.source = ids.at(binding.source);
            binding.target = ids.at(binding.target);
        }
    }
    for (auto& workflow : result.workflows) {
        const auto original_workflow = workflow.id;
        workflow.id = copier.identities.workflows.at(workflow.id);
        workflow.interface = copier.public_interface(workflow.interface);
        copier.remap_variables(workflow.local_variables);
        if (workflow.trigger && workflow.trigger->camera) {
            auto& device = workflow.trigger->camera->device;
            device = copier.resource({device, ResourceKind::Device, {}}).id;
        }
        for (auto& node : workflow.nodes) { node = copier.node(node); }
        for (auto& link : workflow.control_links) {
            link.id = copier.identities.control_links.at(link.id);
            link.source = copier.identities.nodes.at(link.source);
            link.target = copier.identities.nodes.at(link.target);
        }
        for (auto& edge : workflow.containment) {
            edge.parent = copier.identities.nodes.at(edge.parent);
            edge.child = copier.identities.nodes.at(edge.child);
        }
        for (auto& entry : workflow.entries) { entry = copier.identities.nodes.at(entry); }
        for (auto& mapping : workflow.outputs) { mapping.source = copier.output(mapping.source); }
        for (auto& mapping : workflow.control_exports) { mapping = copier.control_export(mapping, original_workflow); }
    }
    for (auto& camera : result.frame_grabber_cameras) {
        camera.id = copier.identities.frame_grabber_cameras.at(camera.id);
    }
    const auto numbers = camera_id_catalog(solution);
    if (const auto* d = std::get_if<Diagnostic>(&numbers)) { return *d; }
    for (auto& resource : result.resources) {
        if (is_camera_resource(resource)) { resource.camera_id = std::get<CameraIdCatalog>(numbers).at(resource.id); }
        resource.id = copier.identities.resources.at(resource.id);
        if (auto* device = std::get_if<DeviceResource>(&resource.location)) { device->configuration = copier.value(device->configuration); }
    }
    copier.remap_variables(result.variables);
    for (auto& queue : result.queues) { queue.id = copier.identities.queues.at(queue.id); }
    for (auto& layout : result.layouts) {
        layout.workflow = copier.identities.workflows.at(layout.workflow);
        for (auto& placement : layout.nodes) {
            placement.node = copier.identities.nodes.at(placement.node);
            visit_display_references(placement, [&](IndexOutputReference& source) {
                const auto mapped = copier.output(std::get<OutputReference>(index_binding_source(source)));
                source.workflow = mapped.workflow;
                source.node = mapped.node;
            });
        }
    }
    if (copier.failure) { return *copier.failure; }
    return SolutionCopy{std::move(result), std::move(copier.identities), std::move(copier.report)};
}

Result<WorkflowCopy> clone_workflow(const Solution& solution, WorkflowId source)
{
    const auto* original = find_workflow(solution, source);
    if (!original) { return error(ErrorCode::UnknownTarget, "要拷贝的流程已不存在。"); }

    // Leave the host catalogs and orchestration outside the ownership boundary.
    // The copier then reports every retained dependency, including nested values.
    Solution body{solution.id, solution.name, solution.format_version, solution.revision, {*original}, {}, {}, {}, {}, {}};
    for (const auto& layout : solution.layouts) {
        if (layout.workflow == source) { body.layouts.push_back(layout); }
    }
    auto copy = clone_solution(body, ExternalReferencePolicy::Preserve);
    if (const auto* failure = std::get_if<Diagnostic>(&copy)) { return *failure; }
    auto& result = std::get<SolutionCopy>(copy);
    bool checked_sends = false;
    for (const auto& dependency : result.report.preserved_references) {
        const auto& ref = dependency.reference;
        Result<std::monostate> checked;
        if (const auto* resource = std::get_if<ResourceReference>(&ref)) {
            checked = validate_resource_reference(*resource, solution.resources);
        } else if (const auto* variable = std::get_if<GlobalReference>(&ref)) {
            const auto found = std::ranges::find(solution.variables, variable->variable, &GlobalVariableDefinition::id);
            if (found == solution.variables.end()) {
                auto issue = error(ErrorCode::InvalidGlobalVariable, "流程引用的全局变量不存在或超出作用域。");
                issue.location.variable = variable->variable;
                checked = std::move(issue);
            } else { checked = validate_global_variable_definition(*found); }
        } else if (const auto* queue = std::get_if<QueueId>(&ref)) {
            const auto found = std::ranges::find(solution.queues, *queue, &DataQueueDefinition::id);
            if (found == solution.queues.end()) {
                auto issue = error(ErrorCode::InvalidQueue, "流程引用的数据队列不存在。");
                issue.location.queue = *queue;
                checked = std::move(issue);
            } else { checked = validate_queue_definition(*found); }
        } else if (std::holds_alternative<SendDefinitionId>(ref)) {
            if (checked_sends) { continue; }
            checked = validate_send_definitions(solution);
            checked_sends = true;
        } else {
            checked = error(ErrorCode::ExternalReference, "流程含有无法保留的外部节点、端口或作用域引用。");
        }
        if (auto* issue = std::get_if<Diagnostic>(&checked)) {
            issue->location.solution = solution.id;
            if (!issue->location.workflow) { issue->location.workflow = source; }
            if (!issue->location.node) { issue->location.node = dependency.owner; }
            return *issue;
        }
    }

    auto& duplicate = result.solution.workflows.front();
    duplicate.enabled = false;
    duplicate.trigger.reset();
    const auto base = original->name + "_副本";
    duplicate.name = base;
    for (std::size_t suffix = 2; std::ranges::find(solution.workflows, duplicate.name, &Workflow::name) != solution.workflows.end(); ++suffix) {
        duplicate.name = base + std::to_string(suffix);
    }
    WorkflowCopy detached{std::move(duplicate), {}};
    if (!result.solution.layouts.empty()) { detached.layout = std::move(result.solution.layouts.front()); }
    return detached;
}

} // namespace visionpro::workflow
