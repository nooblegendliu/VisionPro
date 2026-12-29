#include <visionpro/workflow/tool_execution.hpp>
#include <visionpro/workflow/camera_strobe.hpp>
#include "runtime_values.hpp"
#include "tool_configuration.hpp"

#include <algorithm>
#include <set>

namespace visionpro::workflow {
namespace {
using namespace core;
using Check = Result<std::monostate>;
void project_display_items(InvocationContextData& data, const Node& node, const BindingTarget& target,
    const ResolvedBinding& resolved)
{
    const auto binding = std::ranges::find(node.bindings, target, &Binding::target);
    if (binding == node.bindings.end()) { return; }
    // A multiple binding may omit absent sources. Raster element indices refer to the compact resolved list.
    std::vector<const ResultTrace*> producers(binding->sources.size());
    std::vector<bool> omitted(binding->sources.size());
    for (const auto& trace : resolved.sources) {
        if (trace.source_index >= producers.size()) { continue; }
        if (trace.accepted_absence) { omitted[trace.source_index] = true; }
        const auto* result = std::get_if<ResultTrace>(&trace.origin);
        const auto* source = std::get_if<OutputReference>(&binding->sources[trace.source_index]);
        if (!trace.selector_step && result && source && result->reference == *source) {
            producers[trace.source_index] = result;
        }
    }
    std::size_t element = 0;
    for (std::size_t i = 0; i < producers.size(); ++i) {
        if (omitted[i]) { continue; }
        if (const auto* producer = producers[i]) {
            const auto verdict = producer->judgement == Judgement::OK ? ToolJudgement::OK
                : producer->judgement == Judgement::NG ? ToolJudgement::NG : ToolJudgement::NotEvaluated;
            const auto style = std::ranges::find_if(node.display_styles, [&](const auto& setting) {
                return target == BindingTarget{setting.item} && setting.source == producer->reference;
            });
            data.display_items.push_back({target, element, verdict,
                style != node.display_styles.end() ? std::optional{style->style} : std::nullopt});
        }
        ++element;
    }
}
Diagnostic error(ErrorCode code, std::string message, const ConfigSnapshot& snapshot,
    WorkflowId workflow, NodeId node)
{
    DiagnosticLocation location;
    location.solution = snapshot.solution().id; location.workflow = workflow; location.node = node;
    return {code, Severity::Error, std::move(location), std::move(message)};
}
Result<ConfigValue> fixed_parameter(const ParameterDescriptor& parameter, const Node& node)
{
    const auto binding = std::ranges::find(node.bindings, BindingTarget{parameter.id}, &Binding::target);
    if (binding == node.bindings.end()) { return validate_parameter_value(parameter, {}); }
    std::vector<ConfigValue> values;
    for (const auto& source : binding->sources) {
        const auto* value = std::get_if<ConfigValue>(&source);
        if (!value) {
            DiagnosticLocation location; location.parameter = parameter.id;
            return Diagnostic{ErrorCode::DisallowedBindingSource, Severity::Error, location,
                "SnapshotBuild parameter cannot be projected from a runtime source."};
        }
        switch (binding->conversion) {
        case ConversionKind::Exact: values.push_back(*value); break;
        case ConversionKind::WrapOptional: values.push_back(ConfigValue::some(*value)); break;
        case ConversionKind::Int64ToFloat64Explicit: {
            if (!value->as_int64()) {
                return Diagnostic{ErrorCode::TypeMismatch, Severity::Error, {}, "Explicit numeric conversion requires Int64."};
            }
            auto converted = ConfigValue::real(static_cast<double>(*value->as_int64()));
            if (const auto* failure = std::get_if<Diagnostic>(&converted)) { return *failure; }
            values.push_back(std::get<ConfigValue>(converted));
            break;
        }
        default: return Diagnostic{ErrorCode::UnsupportedConversion, Severity::Error, {}, "Unknown fixed-parameter conversion."};
        }
    }
    if (values.empty()) { return Diagnostic{ErrorCode::MissingRequiredValue, Severity::Error, {}, "Fixed parameter has no constant source."}; }
    if (binding->cardinality == BindingCardinality::MultipleSources) {
        if (parameter.type.kind() != TypeKind::List) {
            return Diagnostic{ErrorCode::TypeMismatch, Severity::Error, {}, "Multiple fixed sources require a List target."};
        }
        auto combined = ConfigValue::list(*parameter.type.element_type(), values);
        if (const auto* failure = std::get_if<Diagnostic>(&combined)) { return *failure; }
        return validate_parameter_value(parameter, std::get<ConfigValue>(combined));
    }
    return validate_parameter_value(parameter, values.front());
}
ToolInvocationIdentity projected_identity(const ResultIdentity& result)
{ return {result.run.snapshot.session, result.run.snapshot.snapshot, result.invocation, result.attempt}; }

// Delivered images bypass CameraLease. Check the physical source of this
// frame, never the dormant camera slot of a previously edited node.
Check validate_camera_delivery(const InvocationContextData& data, const Solution& solution)
{
    const auto& fixed = data.configuration.data();
    if (fixed.tool.id.text() != "visionpro.image.source" || data.inputs.empty()) return std::monostate{};
    const auto source = std::ranges::find_if(fixed.parameters, [](const auto& p) { return p.id.text() == "source_type"; });
    if (source == fixed.parameters.end() || !source->value.as_enum() || source->value.as_enum()->text() != "Camera")
        return std::monostate{};
    const auto* image = data.inputs.front().value.as_image();
    if (!image || !image->frame) return std::monostate{};
    const auto resource = std::ranges::find(solution.resources, image->frame->source, &ResourceDefinition::id);
    if (resource == solution.resources.end() || !is_camera_resource(*resource)) return std::monostate{};
    auto expected = configured_strobe_channels(std::get<DeviceResource>(resource->location));
    if (auto* issue = std::get_if<Diagnostic>(&expected)) {
        issue->location.resource = resource->id;
        return *issue;
    }
    const auto actual = image->acquisition ? image->acquisition->strobe_channels.size() : 0;
    if (actual == std::get<unsigned>(expected)) return std::monostate{};
    Diagnostic issue{ErrorCode::InvalidImage, Severity::Error, {}, "交付帧的频闪路数与本次相机配置不符。"};
    issue.location.resource = resource->id;
    return issue;
}

void attach_image_archive(InvocationContextData& data, InvocationResourceProvider& provider)
{
    const auto& requirements = data.configuration.data().tool.resources;
    if (std::ranges::find(requirements, ResourceKind::OutputPath, &ResourceRequirement::kind) != requirements.end()) {
        data.image_archive_writer = provider.image_archive_writer();
        data.image_storage_writer = provider.image_storage_writer();
    }
}

Check validate_lease(const ToolResourceBinding& binding, const std::shared_ptr<const ResourceLease>& lease)
{
    DiagnosticLocation location;
    location.resource = binding.resource.id;
    if (!lease) {
        return Diagnostic{ErrorCode::InvalidResource, Severity::Error, location,
            "An invocation lease requires non-null ownership."};
    }
    if (lease->reference() != binding.resource) {
        return Diagnostic{ErrorCode::ResourceVersionMismatch, Severity::Error, location,
            "Invocation lease does not match the fixed resource identity, kind and revision."};
    }
    return std::monostate{};
}

Check validate_leases(const ToolExecutionConfiguration& configuration,
    std::span<const InvocationResourceLease> leases)
{
    std::set<SchemaId> slots;
    for (const auto& bound : leases) {
        const auto configured = std::ranges::find(configuration.data().resources, bound.slot, &ToolResourceBinding::slot);
        if (!slots.insert(bound.slot).second || configured == configuration.data().resources.end()) {
            return Diagnostic{ErrorCode::InvalidResource, Severity::Error, {}, "Invocation leases require unique configured slots."};
        }
        auto checked = validate_lease(*configured, bound.lease);
        if (auto* failure = std::get_if<Diagnostic>(&checked)) { return std::move(*failure); }
    }
    if (slots.size() != configuration.data().resources.size()) {
        return Diagnostic{ErrorCode::MissingRequiredValue, Severity::Error, {}, "Each configured resource slot requires its explicit owning lease."};
    }
    return std::monostate{};
}

Result<std::shared_ptr<const ResourceLease>> acquire_lease(InvocationResourceProvider& provider,
    const ToolExecutionConfiguration& configuration, const ToolResourceBinding& binding)
{
    try {
        return provider.acquire(configuration, binding);
    } catch (...) {
        return Diagnostic{ErrorCode::ExecutionBoundaryFailure, Severity::Error, {},
            "Resource provider threw across its execution boundary."};
    }
}

Result<std::vector<InvocationResourceLease>> acquire_leases(InvocationResourceProvider& provider,
    const ToolExecutionConfiguration& configuration)
{
    std::vector<InvocationResourceLease> leases;
    leases.reserve(configuration.data().resources.size());
    for (const auto& binding : configuration.data().resources) {
        auto acquired = acquire_lease(provider, configuration, binding);
        if (auto* failure = std::get_if<Diagnostic>(&acquired)) {
            if (!failure->location.resource) { failure->location.resource = binding.resource.id; }
            return std::move(*failure);
        }
        auto lease = std::get<std::shared_ptr<const ResourceLease>>(std::move(acquired));
        auto checked = validate_lease(binding, lease);
        if (auto* failure = std::get_if<Diagnostic>(&checked)) { return std::move(*failure); }
        leases.push_back({binding.slot, std::move(lease)});
    }
    return leases;
}
} // namespace

core::Result<std::monostate> detail::validate_selected_resources(const InvocationResourceProvider& provider,
    const Solution& solution, const BindingTarget& target, const core::DataValue& value, std::span<const SourceTrace> sources)
{
    if (std::ranges::none_of(sources, [](const auto& trace) { return trace.selector_step.has_value(); })) {
        return std::monostate{};
    }
    core::Result<std::monostate> checked;
    try { checked = provider.validate_selected_value(solution, value); }
    catch (...) {
        checked = core::Diagnostic{core::ErrorCode::ExecutionBoundaryFailure, core::Severity::Error, {},
            "Resource provider threw while validating the selected value."};
    }
    if (auto* failure = std::get_if<core::Diagnostic>(&checked)) {
        if (const auto* id = std::get_if<core::InputId>(&target)) { failure->location.input = *id; }
        else { failure->location.parameter = std::get<core::ParameterId>(target); }
    }
    return checked;
}

core::Result<PreparedTool> PreparedTool::create(const ConfigSnapshot& snapshot, core::WorkflowId workflow,
    core::NodeId node)
{
    auto resolver = BindingResolver::create(snapshot);
    if (const auto* failure = std::get_if<core::Diagnostic>(&resolver)) { return *failure; }
    return create(std::get<BindingResolver>(std::move(resolver)), workflow, node);
}

core::Result<PreparedTool> PreparedTool::create(BindingResolver resolver, core::WorkflowId workflow,
    core::NodeId node)
{
    const auto& snapshot = resolver.snapshot();
    const auto* flow = find_workflow(snapshot.solution(), workflow);
    const auto* configured = flow ? find_node(*flow, node) : nullptr;
    if (!configured) {
        return error(core::ErrorCode::UnknownTarget, "Tool execution projection requires a declared tool node, not a Group.", snapshot, workflow, node);
    }
    auto projected = detail::project_tool_configuration(snapshot, workflow, *configured);
    if (const auto* failure = std::get_if<core::Diagnostic>(&projected)) { return *failure; }
    return PreparedTool{snapshot, std::move(resolver), std::get<core::ToolExecutionConfiguration>(std::move(projected))};
}

namespace {
Result<std::vector<ControlTarget>> project_control_targets(const Workflow& flow, const Node& node)
{
    std::vector<core::ControlTarget> targets;
    for (const auto& link : flow.control_links) {
        if (link.source != node.id || (link.output && link.output == node.execution_policy.error_output)) { continue; }
        const auto target = std::ranges::find(flow.nodes, link.target, &Node::id);
        if (!link.output || target == flow.nodes.end() || target->id == node.id) {
            core::DiagnosticLocation where;
            where.workflow = flow.id;
            where.node = node.id;
            where.control_link = link.id;
            return core::Diagnostic{core::ErrorCode::InvalidControlLink, core::Severity::Error, where,
                "分支出口必须连接到有效的直接后继。"};
        }
        targets.push_back({*link.output, link.target, static_cast<std::size_t>(target - flow.nodes.begin()) + 1});
    }
    return targets;
}

Result<std::vector<FixedToolParameter>> fixed_parameters(const ToolDescriptor& tool, const Node& node)
{
    std::vector<FixedToolParameter> fixed;
    for (const auto& parameter : tool.parameters) {
        if (parameter.binding.time != BindingTime::SnapshotBuild) { continue; }
        auto value = fixed_parameter(parameter, node);
        if (auto* issue = std::get_if<Diagnostic>(&value)) {
            issue->location.parameter = parameter.id;
            return *issue;
        }
        fixed.push_back({parameter.id, std::get<ConfigValue>(std::move(value))});
    }
    return fixed;
}
} // namespace

core::Result<std::monostate> detail::check_control_targets(
    const Workflow& flow, const Node& node, const core::ToolDescriptor& tool)
{
    auto targets = project_control_targets(flow, node);
    if (const auto* issue = std::get_if<core::Diagnostic>(&targets)) { return *issue; }
    auto fixed = fixed_parameters(tool, node);
    if (const auto* issue = std::get_if<core::Diagnostic>(&fixed)) { return *issue; }
    return core::validate_control_targets(tool, std::get<std::vector<core::FixedToolParameter>>(fixed),
        std::get<std::vector<core::ControlTarget>>(targets));
}

core::Result<core::ToolExecutionConfiguration> detail::project_tool_configuration(
    const ConfigSnapshot& snapshot, core::WorkflowId workflow, const Node& configured)
{
    const auto node = configured.id;
    const auto* tool_config = std::get_if<ToolConfiguration>(&configured.configuration);
    if (!tool_config) {
        return error(core::ErrorCode::UnknownTarget, "Tool execution projection requires a tool node, not a Group.", snapshot, workflow, node);
    }
    const auto* tool = snapshot.find_tool(configured);
    if (!tool) { return error(core::ErrorCode::UnknownTool, "Tool execution metadata is absent from the snapshot.", snapshot, workflow, node); }
    core::ToolExecutionConfigurationData data{snapshot.identity().session, snapshot.identity().snapshot,
        workflow, node, *tool, {}, {}, tool_config->shared_targets, tool_config->send_definition};
    if (tool->validate_control_targets) {
        const auto* flow = find_workflow(snapshot.solution(), workflow);
        if (!flow) { return error(core::ErrorCode::UnknownTarget, "Missing workflow for control targets.", snapshot, workflow, node); }
        auto targets = project_control_targets(*flow, configured);
        if (const auto* issue = std::get_if<core::Diagnostic>(&targets)) { return *issue; }
        data.control_targets = std::get<std::vector<core::ControlTarget>>(std::move(targets));
    }
    auto parameters = fixed_parameters(*tool, configured);
    if (auto* failure = std::get_if<core::Diagnostic>(&parameters)) {
        failure->location.solution = snapshot.solution().id;
        failure->location.workflow = workflow;
        failure->location.node = node;
        return *failure;
    }
    data.parameters = std::get<std::vector<core::FixedToolParameter>>(std::move(parameters));
    for (const auto& resource : configured.resources) {
        if (tool->specialize && std::ranges::find(tool->resources, resource.slot, &core::ResourceRequirement::slot) == tool->resources.end()) { continue; }
        if (auto checked = core::validate_resource_reference(resource.resource, snapshot.solution().resources);
            const auto* failure = std::get_if<core::Diagnostic>(&checked)) { return *failure; }
        auto fixed = resource.resource;
        const auto definition = std::ranges::find(snapshot.solution().resources, fixed.id, &core::ResourceDefinition::id);
        if (const auto* managed = std::get_if<core::ManagedResource>(&definition->location)) { fixed.revision = managed->revision; }
        else if (const auto* external = std::get_if<core::ExternalFileResource>(&definition->location)) { fixed.revision = external->revision; }
        data.resources.push_back({resource.slot, fixed});
    }
    return core::ToolExecutionConfiguration::create(data);
}

InvocationPreparation PreparedTool::prepare(const ResolutionContext& context, core::AttemptId attempt,
    const ResultStore& results, std::span<const core::InvocationResourceLease> leases) const
{
    return prepare(context, attempt, results, leases, nullptr);
}

InvocationPreparation PreparedTool::prepare(const ResolutionContext& context, core::AttemptId attempt,
    const ResultStore& results, InvocationResourceProvider& provider) const
{
    return prepare(context, attempt, results, {}, &provider);
}

InvocationPreparation PreparedTool::prepare(const ResolutionContext& context, core::AttemptId attempt,
    const ResultStore& results, std::span<const core::InvocationResourceLease> leases,
    InvocationResourceProvider* provider, const std::function<bool()>& reserve) const
{
    const auto& fixed = configuration_.data();
    const auto fail = [&](core::ErrorCode code, std::string message) {
        return InvocationFailure{error(code, std::move(message), snapshot_, fixed.workflow, fixed.node), {}};
    };
    if (context.run.snapshot != snapshot_.identity() || context.run.workflow != fixed.workflow
        || context.consumer.node != fixed.node || context.consumer.workflow_run != context.run.run) {
        return fail(core::ErrorCode::ResultIdentityMismatch, "Invocation projection must use the prepared node, snapshot and run.");
    }
    if (auto checked = resolver_.validate_context(context, results); const auto* failure = std::get_if<core::Diagnostic>(&checked)) {
        return InvocationFailure{*failure, {}};
    }
    std::vector<TargetResolution> bindings;
    for (const auto& input : fixed.tool.inputs) { bindings.push_back({input.id, resolver_.resolve(context, input.id, results)}); }
    for (const auto& parameter : fixed.tool.parameters) { bindings.push_back({parameter.id, resolver_.resolve(context, parameter.id, results)}); }
    std::optional<core::Diagnostic> failure;
    bool unavailable = false, pending = false;
    for (const auto& target : bindings) {
        if (const auto* invalid = std::get_if<BindingFailure>(&target.resolution)) {
            if (!failure) { failure = invalid->diagnostic; }
        } else if (std::holds_alternative<UnavailableBinding>(target.resolution)) { unavailable = true; }
        else if (std::holds_alternative<PendingBinding>(target.resolution)) { pending = true; }
    }
    if (failure) { return InvocationFailure{*failure, std::move(bindings)}; }
    if (unavailable) { return UnavailableInvocation{std::move(bindings)}; }
    if (pending) { return PendingInvocation{std::move(bindings)}; }
    core::InvocationContextData data{configuration_, {fixed.session, fixed.snapshot, context.consumer, attempt}, {}, {}, {}, {}};
    const auto* display_node = fixed.tool.uses_display_item_styles
        ? find_node(*find_workflow(snapshot_.solution(), fixed.workflow), fixed.node) : nullptr;
    for (const auto& target : bindings) {
        const auto& resolved = std::get<ResolvedBinding>(target.resolution);
        if (display_node) {
            project_display_items(data, *display_node, target.target, resolved);
        }
        if (const auto* input = std::get_if<core::InputId>(&target.target)) { data.inputs.push_back({*input, resolved.value}); }
        else { data.parameters.push_back({std::get<core::ParameterId>(target.target), resolved.value}); }
        for (const auto& region : resolved.regions) {
            data.regions.push_back({target.target, region.reference, region.value, projected_identity(region.identity),
                region.source_index, region.path, region.provenance});
        }
    }
    const bool filtered = core::message_filtered(fixed.tool, data.parameters);
    if (!filtered && reserve && !reserve()) { return WaitingForAccess{std::move(bindings)}; }
    const auto resource_failure = [&](core::Diagnostic diagnostic) {
        diagnostic.location.solution = snapshot_.solution().id;
        diagnostic.location.workflow = fixed.workflow;
        diagnostic.location.node = fixed.node;
        return InvocationFailure{std::move(diagnostic), std::move(bindings)};
    };
    if (!filtered) {
        auto checked = validate_camera_delivery(data, snapshot_.solution());
        if (auto* d = std::get_if<core::Diagnostic>(&checked)) return resource_failure(std::move(*d));
    }
    if (!filtered && provider) {
        attach_image_archive(data, *provider);
        for (const auto& target : bindings) {
            const auto& resolved = std::get<ResolvedBinding>(target.resolution);
            auto checked = detail::validate_selected_resources(*provider, snapshot_.solution(), target.target, resolved.value, resolved.sources);
            if (auto* invalid = std::get_if<core::Diagnostic>(&checked)) {
                invalid->location.tool = fixed.tool.id;
                return resource_failure(std::move(*invalid));
            }
        }
        auto acquired = acquire_leases(*provider, configuration_);
        if (auto* invalid = std::get_if<core::Diagnostic>(&acquired)) { return resource_failure(std::move(*invalid)); }
        data.resources = std::get<std::vector<core::InvocationResourceLease>>(std::move(acquired));
    } else if (!filtered) {
        auto checked = validate_leases(configuration_, leases);
        if (auto* invalid = std::get_if<core::Diagnostic>(&checked)) { return resource_failure(std::move(*invalid)); }
        data.resources.assign(leases.begin(), leases.end());
    }
    auto invocation = core::InvocationContext::create(data);
    if (const auto* invalid = std::get_if<core::Diagnostic>(&invocation)) { return InvocationFailure{*invalid, std::move(bindings)}; }
    return PreparedInvocation{snapshot_, std::get<core::InvocationContext>(std::move(invocation)), std::move(bindings)};
}

InvocationPreparation PreparedTool::prepare_when_available(const ResolutionContext& context, core::AttemptId attempt,
    const ResultStore& results, InvocationResourceProvider* provider, const std::function<bool()>& reserve) const
{
    return prepare(context, attempt, results, {}, provider, reserve);
}

core::Result<PreparedInvocation> PreparedTool::prepare_retry(core::InvocationContextData fixed,
    InvocationResourceProvider* provider) const
{
    const auto& configured = configuration_.data();
    if (&fixed.configuration.data() != &configured || fixed.state || fixed.shared_data || fixed.correlation_join
        || fixed.image_archive_writer || fixed.image_storage_writer || !fixed.resources.empty()) {
        return error(core::ErrorCode::InvalidRunRequest, "Retry inputs require the original configuration without live attempt leases.",
            snapshot_, configured.workflow, configured.node);
    }
    if (provider) {
        attach_image_archive(fixed, *provider);
        auto acquired = acquire_leases(*provider, configuration_);
        if (auto* failure = std::get_if<core::Diagnostic>(&acquired)) { return std::move(*failure); }
        fixed.resources = std::get<std::vector<core::InvocationResourceLease>>(std::move(acquired));
    }
    auto context = core::InvocationContext::create(fixed);
    if (auto* failure = std::get_if<core::Diagnostic>(&context)) { return std::move(*failure); }
    return PreparedInvocation{snapshot_, std::get<core::InvocationContext>(std::move(context)), {}};
}

core::Result<NodeResult> checked_node_result(const PreparedInvocation& invocation, const core::ToolCompletion& completion)
{
    const auto& context = invocation.context.data();
    const auto& configuration = context.configuration.data();
    const auto fail = [&](std::string message) {
        return error(core::ErrorCode::ResultIdentityMismatch, std::move(message), invocation.snapshot,
            configuration.workflow, configuration.node);
    };
    if (completion.identity != context.identity || invocation.snapshot.identity().session != configuration.session
        || invocation.snapshot.identity().snapshot != configuration.snapshot) {
        return fail("Completion must match the prepared snapshot, node, invocation and attempt exactly.");
    }
    if (auto checked = core::validate_tool_completion(invocation.context, completion);
        auto* invalid = std::get_if<core::Diagnostic>(&checked)) {
        invalid->location.solution = invocation.snapshot.solution().id;
        return std::move(*invalid);
    }
    const RunIdentity run{invocation.snapshot.identity(), configuration.workflow, completion.identity.invocation.workflow_run};
    NodeResultData data{{run, completion.identity.invocation, completion.identity.attempt}, ExecutionStatus::Succeeded,
        Judgement::NotEvaluated, {}, completion.diagnostics, completion.elapsed, completion.selected_control_outputs,
        completion.timings, completion.flow};
    if (completion.status == core::ToolCompletionStatus::Succeeded) {
        data.local_image_index = completion.local_image_index;
    }
    switch (completion.status) {
    case core::ToolCompletionStatus::Succeeded: data.status = ExecutionStatus::Succeeded; break;
    case core::ToolCompletionStatus::Failed: data.status = ExecutionStatus::Failed; break;
    case core::ToolCompletionStatus::Cancelled: data.status = ExecutionStatus::Cancelled; break;
    case core::ToolCompletionStatus::TimedOut: data.status = ExecutionStatus::TimedOut; break;
    default: return error(core::ErrorCode::InvalidNodeResult, "Unknown tool completion status.", invocation.snapshot, configuration.workflow, configuration.node);
    }
    switch (completion.judgement) {
    case core::ToolJudgement::NotEvaluated: data.judgement = Judgement::NotEvaluated; break;
    case core::ToolJudgement::OK: data.judgement = Judgement::OK; break;
    case core::ToolJudgement::NG: data.judgement = Judgement::NG; break;
    default: return error(core::ErrorCode::InvalidNodeResult, "Unknown tool judgement.", invocation.snapshot, configuration.workflow, configuration.node);
    }
    if (data.status == ExecutionStatus::TimedOut && !data.diagnostics.empty() &&
        data.diagnostics.front().software_trigger_timeout) {
        auto& cause = data.diagnostics.front();
        if (configuration.tool.id.text() != "visionpro.image.source" || !completion.outputs.empty() ||
            context.resources.size() != 1 || !context.resources.front().lease ||
            context.resources.front().lease->reference().id != cause.location.resource ||
            cause.location.invocation != completion.identity.invocation)
            return fail("Software trigger timeout must refer to this image source request.");
        cause.location.solution = invocation.snapshot.solution().id;
        data.judgement = Judgement::NG;
    }
    // Attach the producer's reference once, before any binding selects a field
    // or a group exports the value. No result keeps an extra pixel buffer alive.
    std::shared_ptr<const core::ImageProvenance> provenance;
    if (data.status == ExecutionStatus::Succeeded) {
        provenance = core::result_image_provenance(invocation.context, completion);
    }
    for (const auto& output : completion.outputs) {
        const auto declaration = std::ranges::find(configuration.tool.outputs, output.id, &core::OutputDescriptor::id);
        auto& slot = data.outputs.emplace_back(OutputSlot{output.id, declaration->type, output.content});
        if (auto* value = std::get_if<core::DataValue>(&slot.content); provenance && value && !value->as_image()) {
            *value = value->with_image_provenance(provenance);
        }
        if (auto* invalid = std::get_if<InvalidOutput>(&slot.content)) {
            invalid->diagnostic.location.solution = invocation.snapshot.solution().id;
            invalid->diagnostic.location.workflow = configuration.workflow;
            invalid->diagnostic.location.node = configuration.node;
            invalid->diagnostic.location.tool = configuration.tool.id;
            invalid->diagnostic.location.output = output.id;
        }
    }
    if (data.status != ExecutionStatus::Succeeded) {
        const auto reason = data.status == ExecutionStatus::Failed ? OutputAbsenceReason::Failed
            : data.status == ExecutionStatus::Cancelled ? OutputAbsenceReason::Cancelled : OutputAbsenceReason::TimedOut;
        for (const auto& output : configuration.tool.outputs) {
            if (std::ranges::find(completion.outputs, output.id, &core::ToolOutput::id) == completion.outputs.end()) {
                data.outputs.push_back({output.id, output.type, NotProduced{reason}});
            }
        }
    }
    auto result = NodeResult::create(data);
    if (const auto* invalid = std::get_if<core::Diagnostic>(&result)) { return *invalid; }
    ResultStore checked(invocation.snapshot.identity().session);
    if (auto inserted = checked.insert(invocation.snapshot, std::get<NodeResult>(result));
        const auto* invalid = std::get_if<core::Diagnostic>(&inserted)) { return *invalid; }
    return result;
}

} // namespace visionpro::workflow
