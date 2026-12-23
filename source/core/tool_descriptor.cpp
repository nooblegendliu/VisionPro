#include <visionpro/core/tool_descriptor.hpp>
#include <visionpro/core/geometry_display.hpp>
#include <visionpro/core/region_inputs.hpp>
#include <visionpro/core/text.hpp>

#include <algorithm>
#include <cmath>
#include <map>
#include <set>
#include <type_traits>
#include <utility>

namespace visionpro::core {
bool DisplayItemStyle::valid() const noexcept
{
    const auto valid_color = [](std::string_view value) {
        return value.empty() || (value.size() == 7 && value.front() == '#' &&
            value.find_first_not_of("0123456789ABCDEFabcdef", 1) == std::string_view::npos);
    };
    return valid_color(color) && valid_color(ok_color) && valid_color(ng_color)
        && opacity >= 0 && opacity <= 100 && thickness >= 1 && thickness <= 64;
}

namespace {

using Check = Result<std::monostate>;
using SchemaDefinitions = std::map<std::pair<SchemaId, std::uint32_t>, DataType>;

Diagnostic error(ErrorCode code, std::string message, DiagnosticLocation location = {})
{
    return {code, Severity::Error, std::move(location), std::move(message)};
}

Check consistent_schema(const DataType& type, SchemaDefinitions& definitions, DiagnosticLocation where)
{
    if (type.schema_id()) {
        const auto [entry, inserted] = definitions.emplace(
            std::pair{*type.schema_id(), type.schema_version()}, type);
        if (!inserted) {
            if (entry->second != type) {
                where.schema = *type.schema_id();
                return error(ErrorCode::InvalidSchema,
                    "One Schema identity/version cannot describe different type structures in the same tool.", std::move(where));
            }
            // An identical definition and all of its nested types were already checked.
            return std::monostate{};
        }
    }
    if (const auto* element = type.element_type()) {
        if (auto checked = consistent_schema(*element, definitions, where); std::holds_alternative<Diagnostic>(checked)) {
            return checked;
        }
    }
    for (const auto& field : type.fields()) {
        auto field_location = where;
        field_location.path.emplace_back(field.id);
        if (auto checked = consistent_schema(field.type, definitions, std::move(field_location)); std::holds_alternative<Diagnostic>(checked)) {
            return checked;
        }
    }
    return std::monostate{};
}

template <class T>
bool contains(const std::vector<T>& values, const T& item)
{
    return std::find(values.begin(), values.end(), item) != values.end();
}

template <class T>
bool duplicates(const std::vector<T>& values)
{
    return std::set<T>(values.begin(), values.end()).size() != values.size();
}

bool valid(BindingSourceKind source)
{
    switch (source) {
    case BindingSourceKind::Constant:
    case BindingSourceKind::RunOutput:
    case BindingSourceKind::PublicInput:
    case BindingSourceKind::Resource:
    case BindingSourceKind::GlobalRead: return true;
    }
    return false;
}

bool valid(ConversionKind conversion)
{
    switch (conversion) {
    case ConversionKind::Exact:
    case ConversionKind::WrapOptional:
    case ConversionKind::Int64ToFloat64Explicit: return true;
    }
    return false;
}

Check semantics(const ValueSemantics& value)
{
    switch (value.unit) {
    case MeasurementUnit::Unspecified:
    case MeasurementUnit::Dimensionless:
    case MeasurementUnit::Pixel:
    case MeasurementUnit::Millimetre:
    case MeasurementUnit::Second:
    case MeasurementUnit::Radian:
    case MeasurementUnit::Degree: return std::monostate{};
    }
    return error(ErrorCode::InvalidDescriptor, "Unrecognized measurement unit.");
}

bool supports_display_item(const OutputDescriptor& output, std::string_view item)
{
    const auto kind = output.type.kind();
    if (item == "text") { return kind == TypeKind::String; }
    const auto layer = std::ranges::find(geometry_display_items, item, &GeometryDisplayItem::id);
    if (layer != std::end(geometry_display_items)) {
        const auto unit = output.semantics.unit;
        return kind == layer->kind && (unit == MeasurementUnit::Unspecified || unit == MeasurementUnit::Pixel);
    }
    if (item == "bounds" || item == "centroids" || item == "blob_centroids" || item == "blob_aabbs"
        || item == "blob_boxes" || item == "blob_contours") {
        // Legacy components and Blob analysis items have distinct schemas owned by their consumers.
        return kind == TypeKind::List && output.type.element_type()->kind() == TypeKind::Record;
    }
    return true; // Producer-specific extensions are not standard image layers.
}

Check label(const std::string& text)
{
    if (!is_valid_utf8(text)) {
        return error(ErrorCode::InvalidDescriptor, "Display text must be valid UTF-8.");
    }
    return std::monostate{};
}

const DataType& unwrapped(const DataType& type)
{
    const DataType* current = &type;
    while (current->kind() == TypeKind::Optional) {
        current = current->element_type();
    }
    return *current;
}

const ConfigValue* unwrapped(const ConfigValue& value)
{
    const ConfigValue* current = &value;
    while (current && current->type().kind() == TypeKind::Optional) {
        current = current->optional_value();
    }
    return current;
}

Check bounds(const ConfigValue& value, const ValueConstraints& limits)
{
    // None has no numeric/length payload. An explicit allowed_values set may still exclude it.
    if (const auto* payload = unwrapped(value)) {
        if (limits.integer_range) {
            const auto* number = payload->as_int64();
            if (!number || *number < limits.integer_range->minimum || *number > limits.integer_range->maximum) {
                return error(ErrorCode::ConstraintViolation, "Integer is outside the declared inclusive range.");
            }
        }
        if (limits.real_range) {
            const auto* number = payload->as_float64();
            if (!number || !std::isfinite(*number) || *number < limits.real_range->minimum || *number > limits.real_range->maximum) {
                return error(ErrorCode::ConstraintViolation, "Float64 is outside the declared finite inclusive range.");
            }
        }
        if (limits.max_length) {
            std::size_t length = 0;
            if (const auto* text = payload->as_string()) { length = text->size(); }
            else if (const auto* bytes = payload->as_binary()) { length = bytes->size(); }
            else if (const auto* elements = payload->elements()) { length = elements->size(); }
            else { return error(ErrorCode::InvalidDescriptor, "Length constraints require String, Binary or List."); }
            if (length > *limits.max_length) {
                return error(ErrorCode::ConstraintViolation, "Value exceeds the declared maximum length; it was not truncated.");
            }
        }
    }
    return std::monostate{};
}

Check constraint_schema(const DataType& type, const ValueConstraints& limits)
{
    const auto kind = unwrapped(type).kind();
    if (limits.integer_range && (kind != TypeKind::Int64 || limits.integer_range->minimum > limits.integer_range->maximum)) {
        return error(ErrorCode::InvalidDescriptor, "Integer range requires Int64 and minimum <= maximum.");
    }
    if (limits.real_range && (kind != TypeKind::Float64 || !std::isfinite(limits.real_range->minimum)
        || !std::isfinite(limits.real_range->maximum) || limits.real_range->minimum > limits.real_range->maximum)) {
        return error(ErrorCode::InvalidDescriptor, "Real range requires Float64 and finite ordered bounds.");
    }
    if (limits.max_length && kind != TypeKind::String && kind != TypeKind::Binary && kind != TypeKind::List) {
        return error(ErrorCode::InvalidDescriptor, "Length constraints require String, Binary or List.");
    }
    for (std::size_t index = 0; index < limits.allowed_values.size(); ++index) {
        const auto& allowed = limits.allowed_values[index];
        if (allowed.type() != type) {
            return error(ErrorCode::InvalidDescriptor, "Allowed values must have the exact declared type.");
        }
        if (const auto result = bounds(allowed, limits); std::holds_alternative<Diagnostic>(result)) {
            return error(ErrorCode::InvalidDescriptor, "An allowed value violates another declared constraint.");
        }
        for (std::size_t previous = 0; previous < index; ++previous) {
            if (allowed == limits.allowed_values[previous]) {
                return error(ErrorCode::InvalidDescriptor, "Allowed values must not contain duplicates.");
            }
        }
    }
    return std::monostate{};
}

Check value_check(const DataType& type, const ValueConstraints& limits, const ConfigValue& value)
{
    if (value.type() != type) {
        return error(ErrorCode::TypeMismatch, "Configured value must match the exact target type.");
    }
    if (auto checked = bounds(value, limits); std::holds_alternative<Diagnostic>(checked)) { return checked; }
    if (!limits.allowed_values.empty() && !contains(limits.allowed_values, value)) {
        return error(ErrorCode::ConstraintViolation, "Value is not one of the explicitly allowed values.");
    }
    return std::monostate{};
}

Check policy_check(const DataType& type, const BindingPolicy& policy)
{
    if (policy.required_absence && (policy.time != BindingTime::BeforeInvocation ||
        (policy.cardinality != BindingCardinality::MultipleSources && type.kind() != TypeKind::Optional))) {
        return error(ErrorCode::InvalidDescriptor, "A required absence policy needs a runtime Optional or multiple-source input.");
    }
    if (policy.required_absence && (duplicates(*policy.required_absence)
        || std::ranges::any_of(*policy.required_absence, [](MissingReason reason) {
            return reason != MissingReason::NotSelected && reason != MissingReason::Disabled
                && reason != MissingReason::ToolDidNotProduce && reason != MissingReason::ConditionNotMet;
        }))) {
        return error(ErrorCode::InvalidDescriptor, "Required absence reasons must be known and unique.");
    }
    if (policy.allowed_sources.empty() || duplicates(policy.allowed_sources)
        || !std::all_of(policy.allowed_sources.begin(), policy.allowed_sources.end(), [](auto value) { return valid(value); })) {
        return error(ErrorCode::InvalidDescriptor, "Binding sources must be nonempty, known and unique.");
    }
    if (policy.allowed_conversions.empty() || duplicates(policy.allowed_conversions)
        || !std::all_of(policy.allowed_conversions.begin(), policy.allowed_conversions.end(), [](auto value) { return valid(value); })) {
        return error(ErrorCode::InvalidDescriptor, "Conversion policies must be nonempty, known and unique.");
    }
    switch (policy.cardinality) {
    case BindingCardinality::SingleSource: break;
    case BindingCardinality::MultipleSources:
    case BindingCardinality::CollectionSource:
        if (type.kind() != TypeKind::List) {
            return error(ErrorCode::InvalidDescriptor, "Multiple/collection sources require a List target.");
        }
        break;
    default: return error(ErrorCode::InvalidDescriptor, "Unrecognized binding cardinality.");
    }
    switch (policy.time) {
    case BindingTime::SnapshotBuild:
        if (policy.allow_dynamic_index || policy.allowed_sources != std::vector{BindingSourceKind::Constant}) {
            return error(ErrorCode::InvalidDescriptor, "Snapshot-time values must be constant.");
        }
        break;
    case BindingTime::BeforeInvocation: break;
    default: return error(ErrorCode::InvalidDescriptor, "Unrecognized binding time.");
    }
    return std::monostate{};
}

DiagnosticLocation location(const ParameterDescriptor& descriptor)
{
    DiagnosticLocation result;
    result.parameter = descriptor.id;
    return result;
}

DiagnosticLocation location(const InputDescriptor& descriptor)
{
    DiagnosticLocation result;
    result.input = descriptor.id;
    return result;
}

Check parameter_flags(const InputDescriptor&) { return std::monostate{}; }
Check parameter_flags(const ParameterDescriptor& descriptor)
{
    switch (descriptor.role) {
    case ParameterRole::Unspecified:
    case ParameterRole::Algorithm:
    case ParameterRole::Region:
    case ParameterRole::Judgement: break;
    default: return error(ErrorCode::InvalidDescriptor, "Unknown parameter role.");
    }
    if ((!descriptor.subscribable || descriptor.structural)
        && descriptor.binding.allowed_sources != std::vector{BindingSourceKind::Constant}) {
        return error(ErrorCode::InvalidDescriptor, "Non-subscribable and structural parameters accept only constants.");
    }
    if (descriptor.structural && descriptor.binding.time != BindingTime::SnapshotBuild) {
        return error(ErrorCode::InvalidDescriptor, "Structural parameters must be fixed while building the snapshot.");
    }
    if (descriptor.validate_value && descriptor.binding.time != BindingTime::SnapshotBuild) {
        return error(ErrorCode::InvalidDescriptor, "A configuration value validator requires a snapshot-time parameter.");
    }
    if (descriptor.validate_with_inputs && (!descriptor.structural || !descriptor.required)) {
        return error(ErrorCode::InvalidDescriptor, "Input-aware validation requires a mandatory structural parameter.");
    }
    return std::monostate{};
}

template <class Target>
Check check_target_value(const Target& descriptor, const ConfigValue& value)
{
    auto checked = value_check(descriptor.type, descriptor.constraints, value);
    if constexpr (std::is_same_v<Target, ParameterDescriptor>) {
        if (std::holds_alternative<std::monostate>(checked) && descriptor.validate_value) {
            checked = descriptor.validate_value(value);
        }
    }
    if (auto* diagnostic = std::get_if<Diagnostic>(&checked)) {
        if constexpr (std::is_same_v<Target, ParameterDescriptor>) { diagnostic->location.parameter = descriptor.id; }
        else { diagnostic->location.input = descriptor.id; }
    }
    return checked;
}

template <class Target>
Check target_check(const Target& descriptor)
{
    for (auto result : {label(descriptor.display_name), semantics(descriptor.semantics),
        constraint_schema(descriptor.type, descriptor.constraints), policy_check(descriptor.type, descriptor.binding), parameter_flags(descriptor)}) {
        if (auto* diagnostic = std::get_if<Diagnostic>(&result)) {
            diagnostic->location = location(descriptor);
            return result;
        }
    }
    if (descriptor.required == descriptor.default_value.has_value()) {
        return error(ErrorCode::InvalidDescriptor, "Required targets must not have defaults; non-required targets must declare defaults.", location(descriptor));
    }
    if (descriptor.default_value) {
        return check_target_value(descriptor, *descriptor.default_value);
    }
    return std::monostate{};
}

template <class Target>
Result<ConfigValue> configured_value(const Target& descriptor, const std::optional<ConfigValue>& configured)
{
    if (auto checked = target_check(descriptor); const auto* failure = std::get_if<Diagnostic>(&checked)) { return *failure; }
    const auto& selected = configured ? configured : descriptor.default_value;
    if (!selected) {
        return error(ErrorCode::MissingRequiredValue, "Target has no configured source; Optional type does not make its binding optional.", location(descriptor));
    }
    if (auto checked = check_target_value(descriptor, *selected); auto* failure = std::get_if<Diagnostic>(&checked)) {
        return *failure;
    }
    if (configured && !descriptor.binding.allow_bound_none && selected->type().kind() == TypeKind::Optional && !selected->optional_value()) {
        return error(ErrorCode::InputUnavailable, "The configured binding requires a value.", location(descriptor));
    }
    return *selected;
}

template <class Target>
Result<ConfigValue> resolved_value(const Target& descriptor, const std::optional<Result<ConfigValue>>& source)
{
    if (!source) { return configured_value(descriptor, std::nullopt); }
    if (const auto* failure = std::get_if<Diagnostic>(&*source)) { return *failure; }
    return configured_value(descriptor, std::get<ConfigValue>(*source));
}

template <class Target>
Check binding_check(const Target& target, BindingSourceKind source, const DataType& source_type, ConversionKind conversion)
{
    if (auto checked = target_check(target); std::holds_alternative<Diagnostic>(checked)) { return checked; }
    if (!valid(source) || !contains(target.binding.allowed_sources, source)) {
        return error(ErrorCode::DisallowedBindingSource, "This source kind is not permitted by the target.", location(target));
    }
    if (!valid(conversion) || !contains(target.binding.allowed_conversions, conversion)) {
        return error(ErrorCode::UnsupportedConversion, "This conversion was not permitted by the target.", location(target));
    }
    const DataType& expected = target.binding.cardinality == BindingCardinality::MultipleSources
        ? *target.type.element_type() : target.type;
    bool compatible = false;
    switch (conversion) {
    case ConversionKind::Exact: compatible = source_type == expected; break;
    case ConversionKind::WrapOptional:
        compatible = expected.kind() == TypeKind::Optional && source_type == *expected.element_type();
        break;
    case ConversionKind::Int64ToFloat64Explicit:
        compatible = source_type.kind() == TypeKind::Int64 && expected.kind() == TypeKind::Float64;
        break;
    }
    if (!compatible) {
        return error(ErrorCode::UnsupportedConversion, "Source and target types do not satisfy the selected conversion.", location(target));
    }
    return std::monostate{};
}

Check validate_state_parameters(const ToolDescriptor& tool)
{
    const auto& projection = tool.state_parameters;
    if (!projection.initial_value && !projection.policy) { return std::monostate{}; }
    const auto fail = [](ParameterId id, std::string message) {
        DiagnosticLocation where;
        where.parameter = id;
        return error(ErrorCode::InvalidDescriptor, std::move(message), std::move(where));
    };
    if (!tool.state) {
        const auto id = projection.initial_value ? *projection.initial_value : projection.policy->id;
        return fail(id, "A state parameter requires a declared state definition.");
    }
    const auto fixed = [&](const ParameterId& id) -> const ParameterDescriptor* {
        const auto found = std::ranges::find(tool.parameters, id, &ParameterDescriptor::id);
        return found != tool.parameters.end() && found->binding.time == BindingTime::SnapshotBuild ? &*found : nullptr;
    };
    if (projection.initial_value) {
        const auto* initial = fixed(*projection.initial_value);
        if (!initial || initial->type != tool.state->schema) {
            return fail(*projection.initial_value, "State initial value requires a SnapshotBuild parameter of the exact state type.");
        }
    }
    if (!projection.policy) { return std::monostate{}; }
    const auto& policy = *projection.policy;
    const auto* parameter = fixed(policy.id);
    if (!parameter || parameter->type.kind() != TypeKind::Enum) {
        return fail(policy.id, "State policy requires a SnapshotBuild Enum parameter.");
    }
    const auto& allowed = parameter->constraints.allowed_values;
    std::set<EnumMemberId> unmapped;
    if (allowed.empty()) {
        for (const auto& member : parameter->type.enum_members()) { unmapped.insert(member.id); }
    } else {
        for (const auto& value : allowed) { unmapped.insert(*value.as_enum()); }
    }
    for (const auto& choice : policy.choices) {
        if (unmapped.erase(choice.choice) == 0) {
            return fail(policy.id, "State policy mappings must name unique selectable Enum members.");
        }
        auto effective = *tool.state;
        effective.scope = choice.scope;
        effective.reset = choice.reset;
        if (std::holds_alternative<Diagnostic>(validate_node_state_definition(effective))) {
            return fail(policy.id, "A mapped scope or reset policy is incompatible with the declared state definition.");
        }
    }
    if (!unmapped.empty()) {
        return fail(policy.id, "State policy requires a mapping for every selectable Enum member.");
    }
    return std::monostate{};
}

} // namespace

Result<std::monostate> validate_input_descriptor(const InputDescriptor& descriptor)
{ return target_check(descriptor); }

Result<std::monostate> validate_output_descriptor(const OutputDescriptor& descriptor)
{
    for (auto checked : {label(descriptor.display_name), semantics(descriptor.semantics)}) {
        if (auto* failure = std::get_if<Diagnostic>(&checked)) {
            failure->location.output = descriptor.id;
            return checked;
        }
    }
    DiagnosticLocation location;
    location.output = descriptor.id;
    if (duplicates(descriptor.display_items)) {
        return error(ErrorCode::InvalidDescriptor, "Result display items must have unique identifiers.", location);
    }
    for (const auto& item : descriptor.display_items) {
        if (!supports_display_item(descriptor, item.text())) {
            return error(ErrorCode::InvalidDescriptor, "Output type or unit is incompatible with display item '"
                + std::string(item.text()) + "'.", location);
        }
    }
    const bool may_omit = !descriptor.allowed_absence.empty();
    if (descriptor.required == may_omit) {
        return error(ErrorCode::InvalidDescriptor, "Required outputs cannot allow omissions; non-required outputs must declare a reason.", location);
    }
    std::set<OutputAbsenceReason> reasons;
    for (const auto reason : descriptor.allowed_absence) {
        if (!is_tool_output_absence(reason) || !reasons.insert(reason).second) {
            return error(ErrorCode::InvalidDescriptor, "Output omission reasons must be recognized, unique tool omissions.", location);
        }
    }
    return std::monostate{};
}

bool allows_output_absence(const OutputDescriptor& descriptor, OutputAbsenceReason reason)
{
    return !descriptor.required && is_tool_output_absence(reason)
        && std::ranges::find(descriptor.allowed_absence, reason) != descriptor.allowed_absence.end();
}

Result<std::monostate> validate_shared_targets(const ToolDescriptor& descriptor, std::span<const SharedTargetId> targets)
{
    if (!descriptor.has_shared_targets() && targets.empty()) { return std::monostate{}; }
    if (descriptor.shared_target ? targets.empty() || (!descriptor.shared_target->multiple && targets.size() != 1)
        : targets.size() != descriptor.shared_target_specs.size()) {
        return error(ErrorCode::InvalidBinding, "The configured shared targets do not match the tool's required cardinality.");
    }
    std::set<SharedTargetId> seen;
    for (std::size_t index = 0; index < targets.size(); ++index) {
        const auto& target = targets[index];
        if ((descriptor.shared_requirement(index).kind == SharedTargetKind::Variable) != std::holds_alternative<VariableId>(target)) {
            return error(ErrorCode::TypeMismatch, "The shared target kind does not match the tool.");
        }
        if (!seen.insert(target).second) { return error(ErrorCode::DuplicateIdentity, "A shared target is configured more than once."); }
    }
    return std::monostate{};
}

Result<std::monostate> validate_image_roi_projection(const ToolDescriptor& active)
{
    const auto& inputs = active.region_inputs;
    if (!inputs || !inputs->mask_image) { return std::monostate{}; }
    DiagnosticLocation where;
    where.tool = active.id;
    where.schema = active.schema.id;
    where.input = inputs->mask_image;
    where.parameter = inputs->region;
    const auto mask = std::ranges::find(active.inputs, *inputs->mask_image, &InputDescriptor::id);
    if (mask == active.inputs.end() || mask->type != DataType::image()) {
        return error(ErrorCode::InvalidDescriptor, "Image ROI requires an active mask image input.", where);
    }
    const auto field = std::ranges::find(active.parameters, inputs->region, &ParameterDescriptor::id);
    // Projection stores Some(local shields) as a single constant, without a producer or absence policy.
    if (field == active.parameters.end() || (field->binding.required_absence && !field->binding.required_absence->empty())
        || std::holds_alternative<Diagnostic>(validate_binding(*field, BindingSourceKind::Constant,
            DataType::optional(DataType::region2d()), ConversionKind::Exact))) {
        return error(ErrorCode::InvalidDescriptor,
            "Image ROI requires an exact Optional<Region2D> constant for local shields without an absence policy.", where);
    }
    if (active.region_capabilities && !contains(active.region_capabilities->shapes, RegionShapeKind::FullImage)) {
        return error(ErrorCode::InvalidDescriptor, "Image ROI requires a full-image base for local shields.", where);
    }
    return std::monostate{};
}

Result<std::monostate> validate_control_targets(const ToolDescriptor& descriptor,
    std::span<const FixedToolParameter> parameters, std::span<const ControlTarget> targets)
{
    if (!descriptor.validate_control_targets) {
        if (!targets.empty()) { return error(ErrorCode::InvalidControlLink, "Tool does not accept direct control targets."); }
        return std::monostate{};
    }
    std::set<ControlOutputId> outlets;
    std::set<NodeId> nodes;
    std::set<std::size_t> numbers;
    for (const auto& target : targets) {
        if (std::ranges::find(descriptor.control_outputs, target.outlet, &ControlOutputDescriptor::id)
                == descriptor.control_outputs.end()
            || !outlets.insert(target.outlet).second || !nodes.insert(target.node).second
            || !target.number || !numbers.insert(target.number).second) {
            return error(ErrorCode::InvalidControlLink, "每个命名出口只能对应一个直接后继，同一目标不可重复接线。");
        }
    }
    return descriptor.validate_control_targets(parameters, targets);
}

Result<std::monostate> validate_descriptor(const ToolDescriptor& descriptor)
{
    if (descriptor.validate_control_targets && !descriptor.named_success_only) {
        return error(ErrorCode::InvalidDescriptor, "Direct control targets require named success outlets.");
    }
    if (const auto& filter = descriptor.message_filter) {
        const auto input = std::ranges::find(descriptor.parameters, filter->input, &ParameterDescriptor::id);
        const auto expected = std::ranges::find(descriptor.parameters, filter->expected, &ParameterDescriptor::id);
        if (input == descriptor.parameters.end() || input->type != DataType::optional(DataType::string())
            || expected == descriptor.parameters.end() || expected->type != DataType::string()) {
            return error(ErrorCode::InvalidDescriptor, "Message filtering requires an optional string input and a string match parameter.");
        }
    }
    const auto valid_requirement = [](const SharedTargetRequirement& required) {
        return required.kind == SharedTargetKind::Variable
            || (required.kind == SharedTargetKind::Queue && required.type.kind() == TypeKind::Record);
    };
    if ((descriptor.shared_target && (!descriptor.shared_target_specs.empty() || !valid_requirement(*descriptor.shared_target)))
        || std::ranges::any_of(descriptor.shared_target_specs, [&](const auto& spec) { return spec.multiple || !valid_requirement(spec); })) {
        return error(ErrorCode::InvalidDescriptor, "Shared targets require one common contract or ordered single-target contracts with valid types.");
    }
    DiagnosticLocation tool_location;
    tool_location.tool = descriptor.id;
    tool_location.schema = descriptor.schema.id;
    const auto& execution = descriptor.execution;
    if (descriptor.state_in_admission_order && (!descriptor.state
        || descriptor.state->concurrency != StateConcurrencyPolicy::Serialized)) {
        return error(ErrorCode::InvalidDescriptor, "Admission ordering requires serialized node state.", tool_location);
    }
    if ((execution.mode != ToolExecutionMode::Synchronous && execution.mode != ToolExecutionMode::Asynchronous)
        || (execution.lifetime != ToolInstanceLifetime::Invocation && execution.lifetime != ToolInstanceLifetime::WorkflowRun
            && execution.lifetime != ToolInstanceLifetime::SolutionSession)
        || (execution.reentrancy != ToolReentrancy::Serialized && execution.reentrancy != ToolReentrancy::Reentrant)
        || (execution.effects != ToolEffects::None && execution.effects != ToolEffects::State && execution.effects != ToolEffects::External)
        || (execution.cancellation != ToolCancellation::Unsupported && execution.cancellation != ToolCancellation::Cooperative)
        || (execution.retry != ToolRetry::Never && execution.retry != ToolRetry::Idempotent
            && execution.retry != ToolRetry::ProtocolDeduplicated && execution.retry != ToolRetry::StagedState)) {
        return error(ErrorCode::InvalidDescriptor, "Tool execution policy contains an unknown capability.", tool_location);
    }
    if (execution.retry == ToolRetry::StagedState) {
        if (!descriptor.state || execution.effects != ToolEffects::State || descriptor.has_shared_targets()
            || descriptor.requires_correlation_join || descriptor.state->mutation != StateMutationTiming::OnResultAccepted
            || descriptor.state->concurrency != StateConcurrencyPolicy::Serialized) {
            return error(ErrorCode::InvalidDescriptor, "State retry requires serialized, commit-on-accept state without external effects.", tool_location);
        }
    } else if (execution.retry != ToolRetry::Never
        && (descriptor.state || descriptor.has_shared_targets() || descriptor.requires_correlation_join
            || (execution.retry == ToolRetry::Idempotent && execution.effects != ToolEffects::None)
            || (execution.retry == ToolRetry::ProtocolDeduplicated && execution.effects != ToolEffects::External))) {
        return error(ErrorCode::InvalidDescriptor,
            "Automatic retry requires pure computation or a deduplicating external protocol without mutable state, shared targets or correlation joins.",
            tool_location);
    }
    const auto contextualize = [&](Diagnostic diagnostic) -> Check {
        diagnostic.location.tool = descriptor.id;
        diagnostic.location.schema = descriptor.schema.id;
        return diagnostic;
    };
    if (descriptor.config_version == 0 || descriptor.schema.version == 0) {
        return error(ErrorCode::InvalidDescriptor, "Tool configuration and Schema versions must both be nonzero.", tool_location);
    }
    if (!descriptor.schema.complete) {
        return error(ErrorCode::IncompleteSchema, "The complete declared Schema is required; omitted outputs cannot be silently discarded.", tool_location);
    }
    if (duplicates(descriptor.schema.required_capabilities)) {
        return error(ErrorCode::InvalidDescriptor, "Required capabilities must be unique.", tool_location);
    }
    if (const auto checked = label(descriptor.display_name); const auto* failure = std::get_if<Diagnostic>(&checked)) {
        return contextualize(*failure);
    }
    SchemaDefinitions definitions;
    if (descriptor.state) {
        if (const auto checked = validate_node_state_definition(*descriptor.state);
            const auto* failure = std::get_if<Diagnostic>(&checked)) { return contextualize(*failure); }
        if (auto checked = consistent_schema(descriptor.state->schema, definitions, tool_location);
            std::holds_alternative<Diagnostic>(checked)) { return checked; }
    }
    std::set<SchemaId> resource_slots;
    for (const auto& requirement : descriptor.resources) {
        if (!resource_slots.insert(requirement.slot).second) {
            return error(ErrorCode::InvalidDescriptor, "Resource requirement slots must be unique.", tool_location);
        }
        if (const auto checked = validate_resource_requirement(requirement);
            const auto* failure = std::get_if<Diagnostic>(&checked)) { return contextualize(*failure); }
    }
    if (descriptor.region_capabilities) {
        if (const auto checked = validate_region_capabilities(*descriptor.region_capabilities);
            const auto* failure = std::get_if<Diagnostic>(&checked)) { return contextualize(*failure); }
    }
    for (std::size_t index = 0; index < descriptor.image_formats.size(); ++index) {
        if (const auto checked = bytes_per_pixel(descriptor.image_formats[index]);
            const auto* failure = std::get_if<Diagnostic>(&checked)) { return contextualize(*failure); }
        if (std::find(descriptor.image_formats.begin(), descriptor.image_formats.begin() + static_cast<std::ptrdiff_t>(index),
            descriptor.image_formats[index]) != descriptor.image_formats.begin() + static_cast<std::ptrdiff_t>(index)) {
            return error(ErrorCode::InvalidDescriptor, "Image format declarations must be unique.", tool_location);
        }
    }
    const auto check_targets = [&](const auto& targets) -> Check {
        using Id = decltype(targets.front().id);
        std::set<Id> ids;
        for (const auto& target : targets) {
            if (!ids.insert(target.id).second) {
                return contextualize(error(ErrorCode::InvalidDescriptor, "Duplicate target identity in a tool Schema.", location(target)));
            }
            if (const auto checked = target_check(target); const auto* failure = std::get_if<Diagnostic>(&checked)) {
                return contextualize(*failure);
            }
            auto target_location = location(target);
            target_location.tool = descriptor.id;
            target_location.schema = descriptor.schema.id;
            if (auto checked = consistent_schema(target.type, definitions, std::move(target_location)); std::holds_alternative<Diagnostic>(checked)) {
                return checked;
            }
        }
        return std::monostate{};
    };
    if (auto checked = check_targets(descriptor.parameters); std::holds_alternative<Diagnostic>(checked)) { return checked; }
    if (auto checked = validate_state_parameters(descriptor); const auto* failure = std::get_if<Diagnostic>(&checked)) {
        return contextualize(*failure);
    }
    if (auto checked = check_targets(descriptor.inputs); std::holds_alternative<Diagnostic>(checked)) { return checked; }
    if (const auto& region = descriptor.region_inputs) {
        const auto field = std::ranges::find(descriptor.parameters, region->region, &ParameterDescriptor::id);
        if (field == descriptor.parameters.end() || (field->type != DataType::region2d()
                && field->type != DataType::optional(DataType::region2d())) || field->role == ParameterRole::Algorithm) {
            auto where = tool_location;
            where.parameter = region->region;
            return error(ErrorCode::InvalidDescriptor, "Region inputs require a region parameter outside the algorithm reset group.", where);
        }
        const auto accepts = [&](const InputId& id, const DataType& type) {
            const auto port = std::ranges::find(descriptor.inputs, id, &InputDescriptor::id);
            return port != descriptor.inputs.end() && port->type == type;
        };
        if ((region->mask_image && !accepts(*region->mask_image, DataType::image()))
            || (region->shields && !accepts(*region->shields, DataType::string()))
            || (region->placement && !accepts(*region->placement, DataType::optional(DataType::transform2d())))) {
            return error(ErrorCode::InvalidDescriptor, "Region inputs must reference declared mask, shield and placement ports of the correct type.", tool_location);
        }
        if (region->mask_resource && std::ranges::none_of(descriptor.resources, [&](const auto& resource) {
                return resource.slot == *region->mask_resource && resource.kind == ResourceKind::Mask;
            })) {
            return error(ErrorCode::InvalidDescriptor, "Region mask resource must reference a declared mask slot.", tool_location);
        }
        if (!descriptor.specialize) {
            if (auto checked = validate_image_roi_projection(descriptor); std::holds_alternative<Diagnostic>(checked)) { return checked; }
        }
    }
    std::set<OutputId> outputs;
    if (descriptor.module_status_output) {
        const auto port = std::ranges::find(descriptor.outputs, *descriptor.module_status_output, &OutputDescriptor::id);
        if (port == descriptor.outputs.end() || !port->required || port->type != DataType::integer()) {
            return error(ErrorCode::InvalidDescriptor, "Module status requires a declared, required integer output.", tool_location);
        }
    }
    for (const auto& output : descriptor.outputs) {
        DiagnosticLocation output_location = tool_location;
        output_location.output = output.id;
        if (!outputs.insert(output.id).second) {
            return error(ErrorCode::InvalidDescriptor, "Duplicate data output identity.", output_location);
        }
        if (auto checked = validate_output_descriptor(output); auto* failure = std::get_if<Diagnostic>(&checked)) {
            failure->location = output_location;
            return checked;
        }
        if (auto checked = consistent_schema(output.type, definitions, output_location); std::holds_alternative<Diagnostic>(checked)) {
            return checked;
        }
    }
    if (const auto& geometry = descriptor.image_geometry) {
        const auto output_kind = [&](const OutputId& id) -> std::optional<TypeKind> {
            const auto port = std::ranges::find(descriptor.outputs, id, &OutputDescriptor::id);
            if (port == descriptor.outputs.end()) { return {}; }
            return port->type.kind();
        };
        std::set<OutputId> seen;
        if (const auto* id = std::get_if<InputId>(&geometry->reference)) {
            const auto input = std::ranges::find(descriptor.inputs, *id, &InputDescriptor::id);
            if (input == descriptor.inputs.end() || input->type.kind() != TypeKind::Image) {
                auto where = tool_location;
                where.input = *id;
                return error(ErrorCode::InvalidDescriptor, "Image geometry requires a declared image input.", where);
            }
        } else {
            const auto& primary = std::get<OutputId>(geometry->reference);
            if (output_kind(primary) != TypeKind::Image) {
                auto where = tool_location;
                where.output = primary;
                return error(ErrorCode::InvalidDescriptor, "Image geometry requires a declared primary image output.", where);
            }
            seen.insert(primary);
        }
        for (const auto& id : geometry->aligned_outputs) {
            const auto kind = output_kind(id);
            if (!seen.insert(id).second || (kind != TypeKind::Image && kind != TypeKind::RasterMask)) {
                auto where = tool_location;
                where.output = id;
                return error(ErrorCode::InvalidDescriptor, "Aligned outputs must be distinct derived images or raster masks.", where);
            }
        }
        if (const auto& region = geometry->region) {
            const auto field = std::ranges::find(descriptor.parameters, region->parameter, &ParameterDescriptor::id);
            if (field == descriptor.parameters.end() || (field->type != DataType::region2d()
                    && field->type != DataType::optional(DataType::region2d()))
                || output_kind(region->output) != TypeKind::Region2D) {
                auto where = tool_location;
                where.parameter = region->parameter;
                where.output = region->output;
                return error(ErrorCode::InvalidDescriptor, "Region projection requires a region parameter and region output.", where);
            }
        }
    }
    std::set<ControlOutputId> controls;
    for (const auto& output : descriptor.control_outputs) {
        if (!controls.insert(output.id).second) {
            return error(ErrorCode::InvalidDescriptor, "Duplicate control output identity.", tool_location);
        }
        if (const auto checked = label(output.display_name); const auto* failure = std::get_if<Diagnostic>(&checked)) {
            return contextualize(*failure);
        }
    }
    return std::monostate{};
}

Result<std::monostate> validate_schema_support(const ToolDescriptor& descriptor, const SchemaSupport& support)
{
    if (auto checked = validate_descriptor(descriptor); std::holds_alternative<Diagnostic>(checked)) { return checked; }
    DiagnosticLocation where;
    where.tool = descriptor.id;
    where.schema = descriptor.schema.id;
    if (support.minimum_version == 0 || support.minimum_version > support.maximum_version || duplicates(support.capabilities)) {
        return error(ErrorCode::InvalidDescriptor, "Schema support requires a nonzero ordered version range and unique capabilities.", where);
    }
    if (support.id != descriptor.schema.id || descriptor.schema.version < support.minimum_version
        || descriptor.schema.version > support.maximum_version) {
        return error(ErrorCode::IncompatibleSchemaVersion, "Schema identity/version is not supported.", where);
    }
    for (const auto& required : descriptor.schema.required_capabilities) {
        if (!contains(support.capabilities, required)) {
            return error(ErrorCode::MissingCapability, "A declared Schema capability is unavailable: " + std::string(required.text()), where);
        }
    }
    return std::monostate{};
}

Result<std::monostate> validate_image_support(const ToolDescriptor& descriptor, const ImageHandle& image)
{
    if (auto checked = validate_descriptor(descriptor); std::holds_alternative<Diagnostic>(checked)) { return checked; }
    if (!contains(descriptor.image_formats, image.format())) {
        DiagnosticLocation where;
        where.tool = descriptor.id;
        return error(ErrorCode::UnsupportedPixelFormat, "Tool has not declared support for this image format.", where);
    }
    return std::monostate{};
}

Result<ConfigValue> validate_parameter_value(const ParameterDescriptor& target, const std::optional<ConfigValue>& configured)
{ return configured_value(target, configured); }
Result<ConfigValue> validate_input_value(const InputDescriptor& target, const std::optional<ConfigValue>& configured)
{ return configured_value(target, configured); }
Result<ConfigValue> resolve_parameter_value(const ParameterDescriptor& target, const std::optional<Result<ConfigValue>>& source)
{ return resolved_value(target, source); }
Result<ConfigValue> resolve_input_value(const InputDescriptor& target, const std::optional<Result<ConfigValue>>& source)
{ return resolved_value(target, source); }
Result<std::monostate> validate_binding(const ParameterDescriptor& target, BindingSourceKind source, const DataType& source_type, ConversionKind conversion)
{ return binding_check(target, source, source_type, conversion); }
Result<std::monostate> validate_binding(const InputDescriptor& target, BindingSourceKind source, const DataType& source_type, ConversionKind conversion)
{ return binding_check(target, source, source_type, conversion); }

} // namespace visionpro::core
