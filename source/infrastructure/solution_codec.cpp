#include <visionpro/infrastructure/device_migration.hpp>
#include <algorithm>
#include <visionpro/infrastructure/plc_address.hpp>
#include "solution_codec.hpp"
#include "communication_signal_codec.hpp"
#include <visionpro/infrastructure/communication_signal_validation.hpp>
#include <visionpro/infrastructure/camera_trigger_route.hpp>
#include <visionpro/core/text.hpp>
#include <visionpro/core/send_pattern.hpp>
#include <visionpro/infrastructure/communication_event_validation.hpp>
#include "solution_image_source.hpp"
#include <visionpro/infrastructure/solution_file.hpp>
#include <visionpro/workflow/threshold_migration.hpp>
#include <visionpro/workflow/image_output_migration.hpp>
#include "resource_codec.hpp"
#include "value_codec.hpp"
#include "geometry_codec.hpp"

#include <array>
#include <limits>
#include <type_traits>

namespace visionpro::infrastructure::detail {

template<> struct EnumNames<core::BindingSourceKind> {
    static constexpr auto values = std::to_array<std::string_view>({
        "constant", "run_output", "public_input", "resource", "global_read"});
};
template<> struct EnumNames<core::BindingCardinality> {
    static constexpr auto values = std::to_array<std::string_view>({
        "single_source", "multiple_sources", "collection_source"});
};
template<> struct EnumNames<core::BindingTime> {
    static constexpr auto values = std::to_array<std::string_view>({"snapshot_build", "before_invocation"});
};
template<> struct EnumNames<core::ConversionKind> {
    static constexpr auto values = std::to_array<std::string_view>({
        "exact", "wrap_optional", "int64_to_float64_explicit"});
};
template<> struct EnumNames<core::OutputAbsenceReason> {
    static constexpr auto values = std::to_array<std::string_view>({
        "not_selected", "disabled", "tool_did_not_produce", "failed", "cancelled", "timed_out", "condition_not_met"});
};
template<> struct EnumNames<workflow::SystemField> {
    static constexpr auto values = std::to_array<std::string_view>({"execution_status", "judgement", "diagnostics", "elapsed"});
};
template<> struct EnumNames<workflow::MissingReason> {
    static constexpr auto values = std::to_array<std::string_view>({
        "not_selected", "disabled", "tool_did_not_produce", "condition_not_met"});
};
template<> struct EnumNames<workflow::JoinPolicy> {
    static constexpr auto values = std::to_array<std::string_view>({"all_activated"});
};
template<> struct EnumNames<workflow::VariableScope> {
    static constexpr auto values = std::to_array<std::string_view>({"global", "local"});
};
template<> struct EnumNames<workflow::AdmissionOverflow> {
    static constexpr auto values = std::to_array<std::string_view>({"busy", "reject"});
};
template<> struct EnumNames<workflow::TriggerMode> {
    static constexpr auto values = std::to_array<std::string_view>({"continuous", "external"});
};
template<> struct EnumNames<core::CameraMode> {
    static constexpr auto values = std::to_array<std::string_view>({"single", "continuous", "software", "hardware"});
};
template<> struct EnumNames<workflow::HkrTriggerSource> {
    static constexpr auto values = std::to_array<std::string_view>({"software", "line0", "line1", "line2", "line3"});
};
template<> struct EnumNames<workflow::HkrTriggerSelector> {
    static constexpr auto values = std::to_array<std::string_view>({"frame_burst_start", "line_start"});
};
template<> struct EnumNames<workflow::MatroxGainMode> {
    static constexpr auto values = std::to_array<std::string_view>({"off", "once", "continuous"});
};
template<> struct EnumNames<workflow::LoopExportMode> {
    static constexpr auto values = std::to_array<std::string_view>({"first", "last", "collect", "sum"});
};
template<> struct EnumNames<core::QueueOverflowPolicy> {
    static constexpr auto values = std::to_array<std::string_view>({"wait", "reject", "drop_oldest"});
};
template<> struct EnumNames<core::EmptyQueuePolicy> {
    static constexpr auto values = std::to_array<std::string_view>({"wait", "return_empty", "fail"});
};
template<> struct EnumNames<core::QueueConsumerPolicy> {
    static constexpr auto values = std::to_array<std::string_view>({"single_consumer", "competing_consumers"});
};
template<> struct EnumNames<core::QueueBatchPolicy> {
    static constexpr auto values = std::to_array<std::string_view>({"up_to_limit", "require_exact"});
};

namespace {

using namespace core;
using namespace workflow;

constexpr std::string_view solution_format = "visionpro.solution";
constexpr std::uint32_t frame_grabber_version = 1;

Json encode_frame_grabber_camera(const FrameGrabberCamera& camera)
{
    Json item{{"id", write_id(camera.id)}, {"camera_id", camera.camera_id}, {"name", camera.name},
        {"order", camera.order}, {"file", write_optional(camera.file, encode_path)}};
    const auto number = [](auto value) { return value; };
    if (const auto* hkr = std::get_if<HkrConfig>(&camera.config)) {
        item["type"] = "hkr";
        item["config"] = {{"width", write_optional(hkr->width, number)}, {"height", write_optional(hkr->height, number)},
            {"trigger_enabled", hkr->trigger_enabled}, {"source", write_optional(hkr->source, write_enum<HkrTriggerSource>)},
            {"selector", write_optional(hkr->selector, write_enum<HkrTriggerSelector>)}};
    } else if (const auto* dalsa = std::get_if<DalsaConfig>(&camera.config)) {
        item["type"] = "dalsa";
        item["config"] = {{"buffer_count", write_optional(dalsa->buffer_count, number)}};
    } else {
        const auto& matrox = std::get<MatroxConfig>(camera.config);
        item["type"] = "matrox";
        item["config"] = {{"frame_rate", write_optional(matrox.frame_rate, number)},
            {"exposure_us", write_optional(matrox.exposure_us, number)}, {"gain", write_optional(matrox.gain, number)},
            {"gain_mode", write_optional(matrox.gain_mode, write_enum<MatroxGainMode>)}};
    }
    return item;
}

FrameGrabberCamera decode_frame_grabber_camera(const Reader& item)
{
    item.object({"id", "camera_id", "name", "order", "file", "type", "config"});
    FrameGrabberCamera camera{read_id<FrameGrabberCameraId>(item.field("id")), item.field("camera_id").u32(),
        std::string(item.field("name").text()), item.field("order").u32(), read_optional<ResourcePath>(item.field("file"), decode_path)};
    const auto type = item.field("type");
    const auto config = item.field("config");
    if (type.text() == "hkr") {
        config.object({"width", "height", "trigger_enabled", "source", "selector"});
        camera.config = HkrConfig{read_optional<std::uint32_t>(config.field("width"), &Reader::u32),
            read_optional<std::uint32_t>(config.field("height"), &Reader::u32), config.field("trigger_enabled").boolean(),
            read_optional<HkrTriggerSource>(config.field("source"), read_enum<HkrTriggerSource>),
            read_optional<HkrTriggerSelector>(config.field("selector"), read_enum<HkrTriggerSelector>)};
    } else if (type.text() == "dalsa") {
        config.object({"buffer_count"});
        camera.config = DalsaConfig{read_optional<std::uint32_t>(config.field("buffer_count"), &Reader::u32)};
    } else if (type.text() == "matrox") {
        config.object({"frame_rate", "exposure_us", "gain", "gain_mode"});
        camera.config = MatroxConfig{read_optional<double>(config.field("frame_rate"), &Reader::number),
            read_optional<double>(config.field("exposure_us"), &Reader::number),
            read_optional<double>(config.field("gain"), &Reader::number),
            read_optional<MatroxGainMode>(config.field("gain_mode"), read_enum<MatroxGainMode>)};
    } else {
        type.fail(ErrorCode::UnsupportedSolutionContent, "未知采集卡相机类型。");
    }
    return camera;
}

Json encode_binding_source(const BindingSource& source);
IndexSource decode_index_source(const Reader& reader);

Json encode_selection(const SelectionStep& step)
{
    if (const auto* field = std::get_if<FieldSelection>(&step)) {
        return encode_fixed_selection(*field);
    }
    if (const auto* element = std::get_if<ElementSelection>(&step)) {
        return encode_fixed_selection(*element);
    }
    return {{"kind", "dynamic_element"}, {"source", encode_binding_source(index_binding_source(std::get<DynamicElementSelection>(step).source))}};
}

template<class Step> Step decode_selection(const Reader& reader)
{
    const auto kind = reader.field("kind");
    if constexpr (std::is_same_v<Step, SelectionStep>) {
        if (kind.text() == "dynamic_element") {
            reader.object({"kind", "source"});
            return DynamicElementSelection{decode_index_source(reader.field("source"))};
        }
    }
    return std::visit([](const auto& step) -> Step { return step; }, decode_fixed_selection(reader));
}

Json encode_output_reference(const OutputReference& reference)
{
    const auto* port = std::get_if<OutputId>(&reference.output);
    const auto output = port ? Json{{"kind", "port"}, {"id", write_id(*port)}}
        : Json{{"kind", "system"}, {"field", write_enum(std::get<SystemField>(reference.output))}};
    return {{"workflow", write_id(reference.workflow)}, {"node", write_id(reference.node)}, {"output", output},
        {"selector", write_array(reference.selector, encode_selection)}};
}

std::variant<OutputId, SystemField> decode_output_slot(const Reader& reader)
{
    const auto kind = reader.field("kind");
    if (kind.text() == "port") {
        reader.object({"kind", "id"});
        return read_id<OutputId>(reader.field("id"));
    }
    if (kind.text() == "system") {
        reader.object({"kind", "field"});
        return read_enum<SystemField>(reader.field("field"));
    }
    kind.fail(ErrorCode::UnsupportedSolutionContent, "Unknown output reference kind.");
}

template<class Step = SelectionStep> OutputReferenceWith<std::vector<Step>> decode_output_reference(const Reader& reader)
{
    reader.object({"workflow", "node", "output", "selector"});
    return {read_id<WorkflowId>(reader.field("workflow")), read_id<NodeId>(reader.field("node")),
        decode_output_slot(reader.field("output")), read_array<Step>(reader.field("selector"), decode_selection<Step>)};
}

Json encode_scoped_input(const ScopedInputReference& reference)
{
    return {{"workflow", write_id(reference.workflow)}, {"group", write_optional(reference.group, write_id<NodeId>)},
        {"input", write_id(reference.input)}, {"selector", write_array(reference.selector, encode_selection)}};
}

template<class Step = SelectionStep> ScopedInputReferenceWith<std::vector<Step>> decode_scoped_input(const Reader& reader)
{
    reader.object({"workflow", "group", "input", "selector"});
    return {read_id<WorkflowId>(reader.field("workflow")), read_optional<NodeId>(reader.field("group"), read_id<NodeId>),
        read_id<InputId>(reader.field("input")), read_array<Step>(reader.field("selector"), decode_selection<Step>)};
}

Json encode_global_reference(const GlobalReference& reference)
{
    return {{"variable", write_id(reference.variable)},
        {"required_revision", write_optional(reference.required_revision, [](std::uint64_t value) { return std::to_string(value); })},
        {"selector", write_array(reference.selector, encode_selection)}};
}

template<class Step = SelectionStep> GlobalReferenceWith<std::vector<Step>> decode_global_reference(const Reader& reader)
{
    reader.object({"variable", "required_revision", "selector"});
    return {read_id<VariableId>(reader.field("variable")),
        read_optional<std::uint64_t>(reader.field("required_revision"), [](const Reader& revision) { return revision.u64(); }),
        read_array<Step>(reader.field("selector"), decode_selection<Step>)};
}

IndexSource decode_index_source(const Reader& reader)
{
    reader.object({"kind", "value"});
    const auto kind = reader.field("kind");
    const auto value = reader.field("value");
    switch (read_enum<BindingSourceKind>(kind)) {
    case BindingSourceKind::RunOutput: return decode_output_reference<FixedSelectionStep>(value);
    case BindingSourceKind::PublicInput: return decode_scoped_input<FixedSelectionStep>(value);
    case BindingSourceKind::GlobalRead: return decode_global_reference<FixedSelectionStep>(value);
    default: kind.fail(ErrorCode::InvalidBinding, "Dynamic index requires an output, public input or global reference.");
    }
}

Json encode_binding_source(const BindingSource& source)
{
    auto value = std::visit([](const auto& item) -> Json {
        using T = std::decay_t<decltype(item)>;
        if constexpr (std::is_same_v<T, ConfigValue>) { return encode_value(item); }
        else if constexpr (std::is_same_v<T, OutputReference>) { return encode_output_reference(item); }
        else if constexpr (std::is_same_v<T, ScopedInputReference>) { return encode_scoped_input(item); }
        else if constexpr (std::is_same_v<T, ResourceReference>) { return encode_resource_reference(item); }
        else { return encode_global_reference(item); }
    }, source);
    return {{"kind", write_enum(source_kind(source))}, {"value", std::move(value)}};
}

BindingSource decode_binding_source(const Reader& reader)
{
    reader.object({"kind", "value"});
    const auto kind = read_enum<BindingSourceKind>(reader.field("kind"));
    const auto value = reader.field("value");
    switch (kind) {
    case BindingSourceKind::Constant: return decode_value(value);
    case BindingSourceKind::RunOutput: return decode_output_reference(value);
    case BindingSourceKind::PublicInput: return decode_scoped_input(value);
    case BindingSourceKind::Resource: return decode_resource_reference(value);
    case BindingSourceKind::GlobalRead: return decode_global_reference(value);
    }
    reader.fail(ErrorCode::UnsupportedSolutionContent, "Unknown binding source kind.");
}

Json encode_binding_target(const BindingTarget& target)
{
    if (const auto* input = std::get_if<InputId>(&target)) {
        return {{"kind", "input"}, {"id", write_id(*input)}};
    }
    return {{"kind", "parameter"}, {"id", write_id(std::get<ParameterId>(target))}};
}

BindingTarget decode_binding_target(const Reader& reader)
{
    reader.object({"kind", "id"});
    const auto kind = reader.field("kind");
    if (kind.text() == "input") { return read_id<InputId>(reader.field("id")); }
    if (kind.text() == "parameter") { return read_id<ParameterId>(reader.field("id")); }
    kind.fail(ErrorCode::UnsupportedSolutionContent, "Unknown binding target kind.");
}

Json encode_binding(const Binding& binding)
{
    return {{"target", encode_binding_target(binding.target)}, {"sources", write_array(binding.sources, encode_binding_source)},
        {"cardinality", write_enum(binding.cardinality)}, {"conversion", write_enum(binding.conversion)},
        {"accepted_absence", write_array(binding.availability.accepted_absence, write_enum<MissingReason>)}};
}

Binding decode_binding(const Reader& reader)
{
    reader.object({"target", "sources", "cardinality", "conversion", "accepted_absence"});
    return {decode_binding_target(reader.field("target")), read_array<BindingSource>(reader.field("sources"), decode_binding_source),
        read_enum<BindingCardinality>(reader.field("cardinality")), read_enum<ConversionKind>(reader.field("conversion")),
        {read_array<MissingReason>(reader.field("accepted_absence"), read_enum<MissingReason>)}};
}

Json encode_binding_policy(const BindingPolicy& policy)
{
    Json result{{"allowed_sources", write_array(policy.allowed_sources, write_enum<BindingSourceKind>)},
        {"cardinality", write_enum(policy.cardinality)}, {"time", write_enum(policy.time)},
        {"allowed_conversions", write_array(policy.allowed_conversions, write_enum<ConversionKind>)}};
    if (policy.allow_dynamic_index) { result["allow_dynamic_index"] = true; }
    if (!policy.allow_bound_none) { result["allow_bound_none"] = false; }
    if (policy.required_absence) {
        if (policy.required_absence->size() == 1) {
            result["required_absence_reason"] = write_enum(policy.required_absence->front());
        } else {
            result["required_absence"] = write_array(*policy.required_absence, write_enum<MissingReason>);
        }
    }
    return result;
}

BindingPolicy decode_binding_policy(const Reader& reader)
{
    reader.object({"allowed_sources", "cardinality", "time", "allowed_conversions", "allow_dynamic_index", "allow_bound_none",
        "required_absence_reason", "required_absence"});
    std::optional<std::vector<MissingReason>> reasons;
    if (reader.contains("required_absence")) {
        if (reader.contains("required_absence_reason")) { reader.fail(ErrorCode::InvalidBinding, "Conflicting required absence policies."); }
        reasons = read_array<MissingReason>(reader.field("required_absence"), read_enum<MissingReason>);
    } else if (reader.contains("required_absence_reason")) {
        reasons = std::vector{read_enum<MissingReason>(reader.field("required_absence_reason"))};
    }
    return {read_array<BindingSourceKind>(reader.field("allowed_sources"), read_enum<BindingSourceKind>),
        read_enum<BindingCardinality>(reader.field("cardinality")), read_enum<BindingTime>(reader.field("time")),
        read_array<ConversionKind>(reader.field("allowed_conversions"), read_enum<ConversionKind>),
        reader.contains("allow_dynamic_index") && reader.field("allow_dynamic_index").boolean(),
        !reader.contains("allow_bound_none") || reader.field("allow_bound_none").boolean(),
        std::move(reasons)};
}

Json encode_constraints(const ValueConstraints& constraints)
{
    const auto integer_range = write_optional(constraints.integer_range, [](const IntegerRange& range) {
        return Json{{"minimum", std::to_string(range.minimum)}, {"maximum", std::to_string(range.maximum)}};
    });
    const auto real_range = write_optional(constraints.real_range, [](const RealRange& range) {
        return Json{{"minimum", range.minimum}, {"maximum", range.maximum}};
    });
    return {{"integer_range", integer_range}, {"real_range", real_range},
        {"allowed_values", write_array(constraints.allowed_values, encode_value)},
        {"max_length", write_optional(constraints.max_length, [](std::size_t length) { return std::to_string(length); })}};
}

ValueConstraints decode_constraints(const Reader& reader)
{
    reader.object({"integer_range", "real_range", "allowed_values", "max_length"});
    return {read_optional<IntegerRange>(reader.field("integer_range"), [](const Reader& range) {
            range.object({"minimum", "maximum"});
            return IntegerRange{range.field("minimum").i64(), range.field("maximum").i64()};
        }),
        read_optional<RealRange>(reader.field("real_range"), [](const Reader& range) {
            range.object({"minimum", "maximum"});
            return RealRange{range.field("minimum").number(), range.field("maximum").number()};
        }),
        read_array<ConfigValue>(reader.field("allowed_values"), decode_value),
        read_optional<std::size_t>(reader.field("max_length"), [](const Reader& length) { return length.size_value(); })};
}

Json encode_input(const InputDescriptor& input)
{
    return {{"id", write_id(input.id)}, {"display_name", input.display_name}, {"type", encode_type(input.type)},
        {"required", input.required}, {"default_value", write_optional(input.default_value, encode_value)},
        {"constraints", encode_constraints(input.constraints)}, {"binding", encode_binding_policy(input.binding)},
        {"semantics", encode_semantics(input.semantics)}};
}

InputDescriptor decode_input(const Reader& reader)
{
    reader.object({"id", "display_name", "type", "required", "default_value", "constraints", "binding", "semantics"});
    return {read_id<InputId>(reader.field("id")), std::string{reader.field("display_name").text()},
        decode_type(reader.field("type")), reader.field("required").boolean(),
        read_optional<ConfigValue>(reader.field("default_value"), decode_value),
        decode_constraints(reader.field("constraints")), decode_binding_policy(reader.field("binding")),
        decode_semantics(reader.field("semantics"))};
}

Json encode_output(const OutputDescriptor& output)
{
    Json encoded{{"id", write_id(output.id)}, {"display_name", output.display_name}, {"type", encode_type(output.type)},
        {"semantics", encode_semantics(output.semantics)}, {"required", output.required},
        {"allowed_absence", write_array(output.allowed_absence, write_enum<OutputAbsenceReason>)}};
    if (!output.display_items.empty()) { encoded["display_items"] = write_array(output.display_items, write_id<SchemaId>); }
    return encoded;
}

OutputDescriptor decode_output(const Reader& reader)
{
    reader.object({"id", "display_name", "type", "semantics", "required", "allowed_absence", "display_items"});
    return {read_id<OutputId>(reader.field("id")), std::string{reader.field("display_name").text()},
        decode_type(reader.field("type")), decode_semantics(reader.field("semantics")), reader.field("required").boolean(),
        read_array<OutputAbsenceReason>(reader.field("allowed_absence"), read_enum<OutputAbsenceReason>),
        reader.contains("display_items") ? read_array<SchemaId>(reader.field("display_items"), read_id<SchemaId>)
                                         : std::vector<SchemaId>{}};
}

Json encode_control_output(const ControlOutputDescriptor& output)
{
    return {{"id", write_id(output.id)}, {"display_name", output.display_name}};
}

ControlOutputDescriptor decode_control_output(const Reader& reader)
{
    reader.object({"id", "display_name"});
    return {read_id<ControlOutputId>(reader.field("id")), std::string{reader.field("display_name").text()}};
}

Json encode_interface(const PublicInterface& interface)
{
    return {{"id", write_id(interface.id)}, {"version", interface.version},
        {"inputs", write_array(interface.inputs, encode_input)}, {"outputs", write_array(interface.outputs, encode_output)},
        {"control_outputs", write_array(interface.control_outputs, encode_control_output)}};
}

PublicInterface decode_interface(const Reader& reader)
{
    reader.object({"id", "version", "inputs", "outputs", "control_outputs"});
    return {read_id<SchemaId>(reader.field("id")), reader.field("version").u32(),
        read_array<InputDescriptor>(reader.field("inputs"), decode_input),
        read_array<OutputDescriptor>(reader.field("outputs"), decode_output),
        read_array<ControlOutputDescriptor>(reader.field("control_outputs"), decode_control_output)};
}

Json encode_output_mapping(const OutputMapping& mapping)
{
    return {{"output", write_id(mapping.output)}, {"source", encode_output_reference(mapping.source)}};
}

OutputMapping decode_output_mapping(const Reader& reader)
{
    reader.object({"output", "source"});
    return {read_id<OutputId>(reader.field("output")), decode_output_reference(reader.field("source"))};
}

Json encode_control_mapping(const ControlOutputMapping& mapping)
{
    return {{"output", write_id(mapping.output)}, {"source", write_id(mapping.source)},
        {"source_output", write_optional(mapping.source_output, write_id<ControlOutputId>)}};
}

ControlOutputMapping decode_control_mapping(const Reader& reader)
{
    reader.object({"output", "source", "source_output"});
    return {read_id<ControlOutputId>(reader.field("output")), read_id<NodeId>(reader.field("source")),
        read_optional<ControlOutputId>(reader.field("source_output"), read_id<ControlOutputId>)};
}

Json encode_loop_export(const LoopExport& item)
{
    return {{"output", write_id(item.output)}, {"mode", write_enum(item.mode)},
        {"initial", write_optional(item.initial, encode_value)}};
}

LoopExport decode_loop_export(const Reader& reader)
{
    reader.object({"output", "mode", "initial"});
    return {read_id<OutputId>(reader.field("output")), read_enum<LoopExportMode>(reader.field("mode")),
        read_optional<ConfigValue>(reader.field("initial"), decode_value)};
}

Json encode_loop(const LoopConfiguration& loop)
{
    return {{"step", std::to_string(loop.step)}, {"inclusive_end", loop.inclusive_end},
        {"interval_ms", std::to_string(loop.interval_ms)}, {"exports", write_array(loop.exports, encode_loop_export)},
        {"break_source", write_optional(loop.break_source, write_id<NodeId>)}};
}

LoopConfiguration decode_loop(const Reader& reader)
{
    reader.object({"step", "inclusive_end", "interval_ms", "exports", "break_source"});
    return {reader.field("step").i64(), reader.field("inclusive_end").boolean(), reader.field("interval_ms").i64(),
        read_array<LoopExport>(reader.field("exports"), decode_loop_export),
        read_optional<NodeId>(reader.field("break_source"), read_id<NodeId>)};
}

Json encode_variable(const GlobalVariableDefinition& variable);
GlobalVariableDefinition decode_variable(const Reader& reader);

std::vector<GlobalVariableDefinition> read_locals(const Reader& reader)
{
    return reader.contains("local_variables") ? read_array<GlobalVariableDefinition>(reader.field("local_variables"), decode_variable)
                                              : std::vector<GlobalVariableDefinition>{};
}

constexpr std::string_view condition_detection_type = "visionpro.logic.condition_detection";
constexpr std::uint32_t condition_status_version = 2;

Json encode_configuration(const std::variant<ToolConfiguration, GroupConfiguration>& configuration)
{
    if (const auto* tool = std::get_if<ToolConfiguration>(&configuration)) {
        Json result{{"kind", "tool"}, {"type", write_id(tool->type)}, {"config_version", tool->config_version}};
        if (tool->type.text() == condition_detection_type) { result["condition_status_version"] = condition_status_version; }
        if (tool->send_definition) result["send_definition"] = write_id(*tool->send_definition);
        if (!tool->shared_targets.empty()) {
            result["shared_targets"] = write_array(tool->shared_targets, [](const SharedTargetId& target) {
                return Json{{"kind", std::holds_alternative<VariableId>(target) ? "variable" : "queue"},
                    {"id", std::visit([](const auto& id) { return write_id(id); }, target)}};
            });
        }
        return result;
    }
    const auto& group = std::get<GroupConfiguration>(configuration);
    Json result{{"kind", group.loop ? "loop" : "group"}, {"interface", encode_interface(group.interface)},
        {"entries", write_array(group.entries, write_id<NodeId>)},
        {"outputs", write_array(group.outputs, encode_output_mapping)},
        {"control_exports", write_array(group.control_exports, encode_control_mapping)}};
    if (group.loop) { result["loop"] = encode_loop(*group.loop); }
    if (!group.local_variables.empty()) { result["local_variables"] = write_array(group.local_variables, encode_variable); }
    return result;
}

std::variant<ToolConfiguration, GroupConfiguration> decode_configuration(const Reader& reader, std::string_view node_name)
{
    const auto kind = reader.field("kind");
    if (kind.text() == "tool") {
        reader.object({"kind", "type", "config_version", "shared_targets", "send_definition", "condition_status_version"});
        ToolConfiguration tool{read_id<ToolTypeId>(reader.field("type")), reader.field("config_version").u32()};
        if (tool.type.text() == "visionpro.logic.format" && tool.config_version != 2) {
            reader.field("config_version").fail(ErrorCode::UnsupportedSolutionContent,
                "格式化节点「" + std::string(node_name) + "」不支持配置版本 " + std::to_string(tool.config_version) + "，请重新配置。");
        }
        if (reader.contains("condition_status_version") &&
            (tool.type.text() != condition_detection_type || reader.field("condition_status_version").u32() != condition_status_version)) {
            reader.field("condition_status_version").fail(ErrorCode::UnsupportedSolutionContent, "不支持此工具的条件检测模块状态版本。");
        }
        if (reader.contains("send_definition")) tool.send_definition = read_id<SendDefinitionId>(reader.field("send_definition"));
        if (reader.contains("shared_targets")) {
            tool.shared_targets = read_array<SharedTargetId>(reader.field("shared_targets"), [](const Reader& item) -> SharedTargetId {
                item.object({"kind", "id"});
                const auto kind = item.field("kind");
                if (kind.text() == "variable") { return read_id<VariableId>(item.field("id")); }
                if (kind.text() == "queue") { return read_id<QueueId>(item.field("id")); }
                kind.fail(ErrorCode::UnsupportedSolutionContent, "Unknown shared target kind.");
            });
        }
        return tool;
    }
    if (kind.text() == "group" || kind.text() == "loop") {
        std::optional<LoopConfiguration> loop;
        if (kind.text() == "loop") {
            reader.object({"kind", "interface", "entries", "outputs", "control_exports", "loop", "local_variables"});
            loop = decode_loop(reader.field("loop"));
        } else {
            reader.object({"kind", "interface", "entries", "outputs", "control_exports", "local_variables"});
        }
        return GroupConfiguration{decode_interface(reader.field("interface")),
            read_array<NodeId>(reader.field("entries"), read_id<NodeId>),
            read_array<OutputMapping>(reader.field("outputs"), decode_output_mapping),
            read_array<ControlOutputMapping>(reader.field("control_exports"), decode_control_mapping), std::move(loop), read_locals(reader)};
    }
    kind.fail(ErrorCode::UnsupportedSolutionContent, "Unknown node configuration kind.");
}

Json encode_node_resource(const NodeResourceBinding& binding)
{
    return {{"slot", write_id(binding.slot)}, {"resource", encode_resource_reference(binding.resource)}};
}

NodeResourceBinding decode_node_resource(const Reader& reader)
{
    reader.object({"slot", "resource"});
    return {read_id<SchemaId>(reader.field("slot")), decode_resource_reference(reader.field("resource"))};
}

Json encode_node(const Node& original)
{
    std::optional<Node> migrated;
    if (const auto kind = legacy_image_source(original)) {
        migrated = original;
        migrate_image_source(*migrated, *kind);
    } else if (is_legacy_threshold(original)) {
        migrated = original;
        auto converted = migrate_threshold(*migrated);
        if (auto* failure = std::get_if<Diagnostic>(&converted)) { throw CodecError{std::move(*failure)}; }
    } else if (needs_image_output_migration(original)) {
        migrated = original;
        auto converted = migrate_image_output(*migrated);
        if (auto* failure = std::get_if<Diagnostic>(&converted)) { throw CodecError{std::move(*failure)}; }
    }
    const auto& node = migrated ? *migrated : original;
    Json result{{"id", write_id(node.id)}, {"name", node.name}, {"configuration", encode_configuration(node.configuration)},
        {"bindings", write_array(node.bindings, encode_binding)}, {"resources", write_array(node.resources, encode_node_resource)},
        {"enabled", node.enabled}, {"join", write_enum(node.join)}};
    if (node.execution_policy != NodeExecutionPolicy{}) {
        const auto& policy = node.execution_policy;
        result["execution_policy"] = {{"timeout_ms", policy.timeout_ms}, {"max_retries", policy.max_retries},
            {"error_output", write_optional(policy.error_output, write_id<ControlOutputId>)}};
    }
    if (!node.result_variables.empty()) {
        result["result_variables"] = write_array(node.result_variables, [](const ResultVariableBinding& mapping) {
            return Json{{"output", write_id(mapping.output)}, {"scope", write_enum(mapping.scope)}, {"variable", write_id(mapping.variable)}};
        });
    }
    if (!node.display_styles.empty()) {
        result["display_styles"] = write_array(node.display_styles, [](const ResultDisplayStyle& value) {
            return Json{{"item", write_id(value.item)}, {"source", encode_output_reference(value.source)},
                {"color", value.style.color}, {"ok_color", value.style.ok_color}, {"ng_color", value.style.ng_color},
                {"opacity", value.style.opacity}, {"thickness", value.style.thickness}};
        });
    }
    return result;
}

Node decode_node(const Reader& reader)
{
    reader.object({"id", "name", "configuration", "bindings", "resources", "enabled", "join", "execution_policy", "result_variables", "display_styles"});
    std::vector<ResultDisplayStyle> styles;
    if (reader.contains("display_styles")) {
        styles = read_array<ResultDisplayStyle>(reader.field("display_styles"), [](const Reader& row) {
            row.object({"item", "source", "color", "ok_color", "ng_color", "opacity", "thickness"});
            const auto opacity = row.field("opacity").u32();
            const auto thickness = row.field("thickness").u32();
            if (opacity > 100 || thickness < 1 || thickness > 64) {
                row.fail(ErrorCode::ConstraintViolation, "Display opacity must be 0..100 and thickness must be 1..64.");
            }
            return ResultDisplayStyle{read_id<InputId>(row.field("item")), decode_output_reference(row.field("source")),
                {std::string(row.field("ok_color").text()), std::string(row.field("ng_color").text()),
                 static_cast<int>(opacity), static_cast<int>(thickness), std::string(row.field("color").text())}};
        });
    }
    std::vector<ResultVariableBinding> mappings;
    if (reader.contains("result_variables")) {
        mappings = read_array<ResultVariableBinding>(reader.field("result_variables"), [](const Reader& item) {
            item.object({"output","scope","variable"});
            return ResultVariableBinding{read_id<OutputId>(item.field("output")),read_enum<VariableScope>(item.field("scope")),read_id<VariableId>(item.field("variable"))};
        });
    }
    NodeExecutionPolicy policy;
    if (reader.contains("execution_policy")) {
        const auto object = reader.field("execution_policy");
        object.object({"timeout_ms", "max_retries", "error_output"});
        policy = {object.field("timeout_ms").u32(), object.field("max_retries").u32(),
            read_optional<ControlOutputId>(object.field("error_output"), read_id<ControlOutputId>)};
    }
    return {read_id<NodeId>(reader.field("id")), std::string{reader.field("name").text()}, decode_configuration(reader.field("configuration"), reader.field("name").text()),
        read_array<Binding>(reader.field("bindings"), decode_binding), read_array<NodeResourceBinding>(reader.field("resources"), decode_node_resource),
        reader.field("enabled").boolean(), read_enum<JoinPolicy>(reader.field("join")), std::move(policy), std::move(mappings), std::move(styles)};
}

Json encode_control_link(const ControlLink& link)
{
    return {{"id", write_id(link.id)}, {"source", write_id(link.source)},
        {"output", write_optional(link.output, write_id<ControlOutputId>)}, {"target", write_id(link.target)}};
}

ControlLink decode_control_link(const Reader& reader)
{
    reader.object({"id", "source", "output", "target"});
    return {read_id<ControlLinkId>(reader.field("id")), read_id<NodeId>(reader.field("source")),
        read_optional<ControlOutputId>(reader.field("output"), read_id<ControlOutputId>), read_id<NodeId>(reader.field("target"))};
}

Json encode_containment(const Containment& relationship)
{
    return {{"parent", write_id(relationship.parent)}, {"child", write_id(relationship.child)}};
}

Containment decode_containment(const Reader& reader)
{
    reader.object({"parent", "child"});
    return {read_id<NodeId>(reader.field("parent")), read_id<NodeId>(reader.field("child"))};
}

Json encode_workflow(const Workflow& flow)
{
    Json result{{"id", write_id(flow.id)}, {"name", flow.name}, {"interface", encode_interface(flow.interface)},
        {"nodes", write_array(flow.nodes, encode_node)}, {"control_links", write_array(flow.control_links, encode_control_link)},
        {"containment", write_array(flow.containment, encode_containment)}, {"entries", write_array(flow.entries, write_id<NodeId>)},
        {"outputs", write_array(flow.outputs, encode_output_mapping)}, {"enabled", flow.enabled},
        {"control_exports", write_array(flow.control_exports, encode_control_mapping)}};
    if (flow.admission != WorkflowAdmission{}) {
        result["admission"] = {{"max_in_flight", flow.admission.max_in_flight}, {"queue_capacity", flow.admission.queue_capacity},
            {"overflow", write_enum(flow.admission.overflow)}};
    }
    if (const auto& policy = flow.run_policy; policy != WorkflowRunPolicy{}) {
        result["run_policy"] = {{"interval_ms", policy.interval_ms}, {"stop_on_ng", policy.stop_on_ng},
            {"timeout_ms", policy.timeout_ms}};
    }
    if (!flow.local_variables.empty()) { result["local_variables"] = write_array(flow.local_variables, encode_variable); }
    if (flow.trigger) {
        const auto& trigger = *flow.trigger;
        result["trigger"] = {{"mode", write_enum(trigger.mode)}, {"source", write_id(trigger.source)},
            {"frame_input", write_id(trigger.frame_input)}, {"interval_ms", trigger.interval_ms}};
        if (const auto& camera = trigger.camera) {
            auto& binding = result["trigger"]["camera"];
            binding = {{"device", write_id(camera->device)}, {"image_input", write_id(camera->image_input)},
                {"coordinate_frame", write_id(camera->coordinate_frame)}};
            if (camera->settings_from_device) { binding["settings_source"] = "device"; }
            else { binding["mode"] = write_enum(camera->mode); binding["timeout_ms"] = camera->timeout_ms; }
        }
    }
    return result;
}

Workflow decode_workflow(const Reader& reader, LegacyToolNodes* legacy_conditions)
{
    reader.object({"id", "name", "interface", "nodes", "control_links", "containment", "entries", "outputs", "enabled",
        "control_exports", "admission", "trigger", "local_variables", "run_policy"});
    WorkflowAdmission admission;
    if (reader.contains("admission")) {
        const auto policy = reader.field("admission");
        policy.object({"max_in_flight", "queue_capacity", "overflow"});
        admission = {policy.field("max_in_flight").u32(), policy.field("queue_capacity").u32(),
            read_enum<AdmissionOverflow>(policy.field("overflow"))};
    }
    WorkflowRunPolicy run_policy;
    if (reader.contains("run_policy")) {
        const auto policy = reader.field("run_policy");
        policy.object({"interval_ms", "stop_on_ng", "timeout_ms"});
        const auto milliseconds = [](const Reader& field) {
            const auto value = field.u32();
            if (value > WorkflowRunPolicy::max_ms) {
                field.fail(ErrorCode::ConstraintViolation, "Workflow duration exceeds the supported millisecond range.");
            }
            return value;
        };
        run_policy = {milliseconds(policy.field("interval_ms")), policy.field("stop_on_ng").boolean(),
            milliseconds(policy.field("timeout_ms"))};
    }
    std::optional<WorkflowTrigger> trigger;
    if (reader.contains("trigger")) {
        const auto config = reader.field("trigger");
        config.object({"mode", "source", "frame_input", "interval_ms", "camera"});
        trigger = WorkflowTrigger{read_enum<TriggerMode>(config.field("mode")), read_id<SchemaId>(config.field("source")),
            read_id<InputId>(config.field("frame_input")), config.field("interval_ms").u32()};
        if (config.contains("camera")) {
            const auto camera = config.field("camera");
            camera.object({"device", "image_input", "coordinate_frame", "mode", "timeout_ms", "settings_source"});
            const bool shared = camera.contains("settings_source");
            if (shared && (camera.field("settings_source").text() != "device" || camera.contains("mode") || camera.contains("timeout_ms"))) {
                camera.fail(ErrorCode::UnsupportedSolutionContent, "Camera entry must use either its own acquisition settings or the device settings.");
            }
            trigger->camera = CameraTriggerBinding{read_id<ResourceId>(camera.field("device")), read_id<InputId>(camera.field("image_input")),
                read_id<CoordinateSystemId>(camera.field("coordinate_frame")), shared ? CameraMode::Single : read_enum<CameraMode>(camera.field("mode")),
                shared ? 1000u : camera.field("timeout_ms").u32(), shared};
        }
    }
    const auto workflow_id = read_id<WorkflowId>(reader.field("id"));
    const auto read_node = [&](const Reader& entry) {
        auto node = decode_node(entry);
        const auto* tool = std::get_if<ToolConfiguration>(&node.configuration);
        if (legacy_conditions && tool && tool->type.text() == condition_detection_type &&
            !entry.field("configuration").contains("condition_status_version")) {
            legacy_conditions->emplace(std::pair{workflow_id, node.id}, node.name);
        }
        return node;
    };
    return {workflow_id, std::string{reader.field("name").text()}, decode_interface(reader.field("interface")),
        read_array<Node>(reader.field("nodes"), read_node), read_array<ControlLink>(reader.field("control_links"), decode_control_link),
        read_array<Containment>(reader.field("containment"), decode_containment), read_array<NodeId>(reader.field("entries"), read_id<NodeId>),
        read_array<OutputMapping>(reader.field("outputs"), decode_output_mapping), reader.field("enabled").boolean(),
        read_array<ControlOutputMapping>(reader.field("control_exports"), decode_control_mapping), admission, trigger,
        read_locals(reader), run_policy};
}

Json encode_variable(const GlobalVariableDefinition& variable)
{
    return {{"id", write_id(variable.id)}, {"name", variable.name}, {"type", encode_type(variable.type)},
        {"initial_value", encode_value(variable.initial_value)}};
}

GlobalVariableDefinition decode_variable(const Reader& reader)
{
    reader.object({"id", "name", "type", "initial_value"});
    return {read_id<VariableId>(reader.field("id")), std::string{reader.field("name").text()},
        decode_type(reader.field("type")), decode_value(reader.field("initial_value"))};
}

Json encode_queue(const DataQueueDefinition& queue)
{
    return {{"id", write_id(queue.id)}, {"name", queue.name}, {"message_schema", encode_type(queue.message_schema)},
        {"capacity", std::to_string(queue.capacity)}, {"overflow", write_enum(queue.overflow)},
        {"receive", Json{{"empty", write_enum(queue.receive.empty)}, {"maximum_batch_size", std::to_string(queue.receive.maximum_batch_size)},
            {"consumers", write_enum(queue.receive.consumers)}, {"batch", write_enum(queue.receive.batch)}}}};
}

DataQueueDefinition decode_queue(const Reader& reader)
{
    reader.object({"id", "name", "message_schema", "capacity", "overflow", "receive"});
    const auto receive = reader.field("receive");
    receive.object({"empty", "maximum_batch_size", "consumers", "batch"});
    return {read_id<QueueId>(reader.field("id")), std::string{reader.field("name").text()},
        decode_type(reader.field("message_schema")), reader.field("capacity").size_value(),
        read_enum<QueueOverflowPolicy>(reader.field("overflow")),
        {read_enum<EmptyQueuePolicy>(receive.field("empty")), receive.field("maximum_batch_size").size_value(),
            read_enum<QueueConsumerPolicy>(receive.field("consumers")), read_enum<QueueBatchPolicy>(receive.field("batch"))}};
}

Json encode_display_style(const DisplayItemStyle& style)
{
    return {{"color", style.color}, {"ok_color", style.ok_color},
        {"ng_color", style.ng_color}, {"opacity", style.opacity}, {"thickness", style.thickness}};
}

Json encode_layer(const OverlayLayer& entry)
{
    auto layer = encode_display_style(entry.style);
    layer["visible"] = entry.visible;
    return layer;
}

Json encode_module_display(const ModuleDisplayConfig& display)
{
    const auto graphics = write_array(display.graphics, [](const GraphicDisplayItem& entry) {
        return Json{{"item", write_id(entry.item)}, {"layer", encode_layer(entry.layer)}};
    });
    const auto texts = write_array(display.texts, [](const TextDisplayItem& entry) {
        Json row{{"item", write_id(entry.item)}, {"layer", encode_layer(entry.layer)}, {"caption", entry.caption},
            {"font_size", entry.font_size}, {"text_x", entry.text_x}, {"text_y", entry.text_y},
            {"append_judgement", entry.append_judgement}};
        const auto source = [&](const char* name, const std::optional<IndexOutputReference>& reference) {
            if (reference) { row[name] = encode_output_reference(std::get<OutputReference>(index_binding_source(*reference))); }
        };
        source("text_x_source", entry.text_x_source);
        source("text_y_source", entry.text_y_source);
        source("caption_source", entry.caption_source);
        if (!entry.fields.empty()) {
            row["fields"] = write_array(entry.fields, [](const DisplayTextField& field) {
                return Json{{"token", field.token},
                    {"source", encode_output_reference(std::get<OutputReference>(index_binding_source(field.source)))}};
            });
        }
        return row;
    });
    const auto upstream = write_array(display.upstream, [](const UpstreamDisplayItem& entry) {
        Json row{{"source", encode_output_reference(std::get<OutputReference>(index_binding_source(entry.source)))},
            {"item", write_id(entry.item)}, {"visible", entry.visible}};
        if (entry.style) { row["style"] = encode_display_style(*entry.style); }
        return row;
    });
    return {{"version", module_display_version}, {"graphics", graphics}, {"texts", texts}, {"upstream", upstream}};
}

int display_integer(const Reader& field)
{
    const auto value = field.u32();
    if (value > static_cast<std::uint32_t>(std::numeric_limits<int>::max())) {
        field.fail(ErrorCode::ConstraintViolation, "Display value exceeds the integer range.");
    }
    return static_cast<int>(value);
}

DisplayItemStyle decode_display_style(const Reader& row)
{
    return {std::string(row.field("ok_color").text()), std::string(row.field("ng_color").text()),
        display_integer(row.field("opacity")), display_integer(row.field("thickness")), std::string(row.field("color").text())};
}

OverlayLayer decode_layer(const Reader& row)
{
    row.object({"visible", "color", "ok_color", "ng_color", "opacity", "thickness"});
    return OverlayLayer{row.field("visible").boolean(), decode_display_style(row)};
}

ModuleDisplayConfig decode_module_display(const Reader& reader)
{
    reader.object({"version", "graphics", "texts", "upstream"});
    const auto version = reader.field("version");
    if (version.u32() != module_display_version) {
        version.fail(ErrorCode::UnsupportedSolutionContent, "Unsupported module display version. Expected version 2.");
    }
    ModuleDisplayConfig display;
    display.graphics = read_array<GraphicDisplayItem>(reader.field("graphics"), [](const Reader& row) {
        row.object({"item", "layer"});
        return GraphicDisplayItem{read_id<SchemaId>(row.field("item")), decode_layer(row.field("layer"))};
    });
    display.texts = read_array<TextDisplayItem>(reader.field("texts"), [](const Reader& row) {
        row.object({"item", "layer", "caption", "font_size", "text_x", "text_y",
            "text_x_source", "text_y_source", "caption_source", "append_judgement", "fields"});
        TextDisplayItem entry{read_id<SchemaId>(row.field("item")), decode_layer(row.field("layer")),
            std::string{row.field("caption").text()}, display_integer(row.field("font_size")),
            row.field("text_x").i32(), row.field("text_y").i32()};
        const auto source = [&](const char* name, std::optional<IndexOutputReference>& reference) {
            if (row.contains(name)) { reference = decode_output_reference<FixedSelectionStep>(row.field(name)); }
        };
        source("text_x_source", entry.text_x_source);
        source("text_y_source", entry.text_y_source);
        source("caption_source", entry.caption_source);
        entry.append_judgement = row.field("append_judgement").boolean();
        if (row.contains("fields")) {
            entry.fields = read_array<DisplayTextField>(row.field("fields"), [](const Reader& item) {
                item.object({"token", "source"});
                return DisplayTextField{std::string{item.field("token").text()},
                    decode_output_reference<FixedSelectionStep>(item.field("source"))};
            });
        }
        return entry;
    });
    display.upstream = read_array<UpstreamDisplayItem>(reader.field("upstream"), [](const Reader& row) {
        row.object({"source", "item", "visible", "style"});
        UpstreamDisplayItem entry{decode_output_reference<FixedSelectionStep>(row.field("source")),
            read_id<SchemaId>(row.field("item")), row.field("visible").boolean()};
        if (row.contains("style")) {
            const auto style = row.field("style");
            style.object({"color", "ok_color", "ng_color", "opacity", "thickness"});
            entry.style = decode_display_style(style);
        }
        return entry;
    });
    return display;
}

Json encode_placement(const NodePlacement& placement)
{
    Json result{{"node", write_id(placement.node)}, {"x", placement.x}, {"y", placement.y}};
    if (!placement.display.empty()) { result["display"] = encode_module_display(placement.display); }
    if (!placement.debug.parameters.empty() || !placement.debug.outputs.empty()) {
        result["debug"] = {{"version", 1},
            {"parameters", write_array(placement.debug.parameters, [](const DebugParameter& p) {
                return Json{{"id", write_id(p.id)}, {"group", p.group}, {"label", p.label}};
            })},
            {"outputs", write_array(placement.debug.outputs, [](const DebugOutput& out) {
                return Json{{"id", write_id(out.id)}, {"include_node_name", out.include_node_name}};
            })}};
    }
    if (!placement.class_palette.empty()) {
        auto entries = Json::array();
        for (const auto& [id, rgb] : placement.class_palette) {
            entries.push_back({{"id", id}, {"rgb", Json::array({rgb.red, rgb.green, rgb.blue})}});
        }
        result["class_palette"] = std::move(entries);
    }
    return result;
}

NodePlacement decode_placement(const Reader& reader)
{
    for (const auto* legacy : {"threshold_display", "blob_display", "condition_display", "upstream_display"}) {
        if (reader.contains(legacy)) {
            reader.field(legacy).fail(ErrorCode::UnsupportedSolutionContent, "Legacy display settings are unsupported. Expected display version 2.");
        }
    }
    reader.object({"node", "x", "y", "class_palette", "display", "debug"});
    NodePlacement placement{read_id<NodeId>(reader.field("node")), reader.field("x").number(), reader.field("y").number()};
    if (reader.contains("display")) { placement.display = decode_module_display(reader.field("display")); }
    if (reader.contains("debug")) {
        const auto debug = reader.field("debug");
        debug.object({"version", "parameters", "outputs"});
        if (debug.field("version").u32() != 1) {
            debug.fail(ErrorCode::UnsupportedSolutionContent, "Unsupported debug presentation version.");
        }
        placement.debug.parameters = read_array<DebugParameter>(debug.field("parameters"), [](const Reader& p) {
            p.object({"id", "group", "label"});
            return DebugParameter{read_id<ParameterId>(p.field("id")), std::string(p.field("group").text()), std::string(p.field("label").text())};
        });
        placement.debug.outputs = read_array<DebugOutput>(debug.field("outputs"), [](const Reader& item) {
            item.object({"id", "include_node_name"});
            return DebugOutput{read_id<OutputId>(item.field("id")), item.field("include_node_name").boolean()};
        });
    }
    if (reader.contains("class_palette")) {
        const auto entries = reader.field("class_palette");
        const auto byte = [](const Reader& field) {
            const auto value = field.u32();
            if (value > 255) { field.fail(ErrorCode::InvalidSolutionManifest, "Expected an integer from 0 to 255."); }
            return static_cast<std::uint8_t>(value);
        };
        for (std::size_t i = 0; i < entries.size(); ++i) {
            const auto entry = entries.at(i);
            entry.object({"id", "rgb"});
            const auto rgb = entry.field("rgb");
            if (rgb.size() != 3) { rgb.fail(ErrorCode::InvalidSolutionManifest, "A display color needs three RGB components."); }
            if (!placement.class_palette.emplace(byte(entry.field("id")), DisplayColor{byte(rgb.at(0)), byte(rgb.at(1)), byte(rgb.at(2))}).second) {
                entry.fail(ErrorCode::InvalidSolutionManifest, "A class ID occurs twice in the display palette.");
            }
        }
    }
    return placement;
}

Json encode_layout(const WorkflowLayout& layout)
{
    return {{"workflow", write_id(layout.workflow)}, {"nodes", write_array(layout.nodes, encode_placement)}};
}

WorkflowLayout decode_layout(const Reader& reader)
{
    reader.object({"workflow", "nodes"});
    return {read_id<WorkflowId>(reader.field("workflow")), read_array<NodePlacement>(reader.field("nodes"), decode_placement)};
}

Json encode_graph(const SolutionGraph& graph)
{
    return {{"entries", write_array(graph.entries, write_id<WorkflowId>)},
        {"links", write_array(graph.links, [](const WorkflowControlLink& link) {
            return Json{{"source", write_id(link.source)}, {"target", write_id(link.target)},
                {"output", write_optional(link.output, write_id<ControlOutputId>)}};
        })},
        {"bindings", write_array(graph.bindings, [](const WorkflowPortBinding& binding) {
            return Json{{"source", write_id(binding.source)}, {"output", write_id(binding.output)},
                {"target", write_id(binding.target)}, {"input", write_id(binding.input)}};
        })}};
}

SolutionGraph decode_graph(const Reader& reader)
{
    reader.object({"entries", "links", "bindings"});
    return {read_array<WorkflowId>(reader.field("entries"), read_id<WorkflowId>),
        read_array<WorkflowControlLink>(reader.field("links"), [](const Reader& link) {
            link.object({"source", "target", "output"});
            return WorkflowControlLink{read_id<WorkflowId>(link.field("source")), read_id<WorkflowId>(link.field("target")),
                link.contains("output") ? read_optional<ControlOutputId>(link.field("output"), read_id<ControlOutputId>) : std::nullopt};
        }),
        read_array<WorkflowPortBinding>(reader.field("bindings"), [](const Reader& binding) {
            binding.object({"source", "output", "target", "input"});
            return WorkflowPortBinding{read_id<WorkflowId>(binding.field("source")), read_id<OutputId>(binding.field("output")),
                read_id<WorkflowId>(binding.field("target")), read_id<InputId>(binding.field("input"))};
        })};
}

} // namespace

static constexpr std::array<std::string_view,5> comparison_names{"equal","not_equal","rising","falling","changed_to"};
static constexpr std::array<std::string_view,3> input_formats{"text","bytes","hex_text"};
static constexpr std::array<std::string_view,3> string_matches{"exact","contains","any"};

template<class Enum, std::size_t N>
static Enum event_enum(const Reader& r,const std::array<std::string_view,N>& names)
{
    const auto it=std::ranges::find(names,r.text());
    if(it==names.end()) r.fail(ErrorCode::UnsupportedSolutionContent,"无法识别的通信选项。");
    return static_cast<Enum>(it-names.begin());
}
static Json encode_match_options(const EventMatchOptions& options)
{
    Json out{{"format",input_formats.at(static_cast<unsigned>(options.format))},{"any",options.match_any}};
    if(options.length) out["length"]=*options.length;
    return out;
}
static EventMatchOptions decode_match_options(const Reader& r)
{
    r.object({"format","any","length"});
    return {event_enum<EventInputFormat>(r.field("format"),input_formats),
        r.contains("length")?std::optional{r.field("length").u32()}:std::nullopt,r.field("any").boolean()};
}
static Json encode_event_column(const EventColumn& col)
{
    Json out{{"id",write_id(col.id)},{"name",col.name},{"type",col.type==EventColumnType::Text?"text":col.type==EventColumnType::Int64?"int64":col.type==EventColumnType::Bytes?"bytes":"float64"}};
    if(col.comparison!=EventComparison::Equal) out["compare"]=comparison_names.at(static_cast<unsigned>(col.comparison));
    if (col.slice) {
        const auto& s=*col.slice;
        out["slice"]={{"offset",s.offset},{"size",s.size}};
        if(col.type!=EventColumnType::Bytes) {
            out["slice"]["swap_bytes"]=s.swap_bytes;
            out["slice"]["reverse_words"]=s.reverse_words;
        }
    }
    if (col.condition) {
        std::visit([&](const auto& c){
            using T=std::decay_t<decltype(c)>;
            if constexpr (std::is_same_v<T,std::string>) out["condition"]={{"equals",c}};
            else out["condition"]={{"min",c.min},{"max",c.max}};
        },*col.condition);
    }
    return out;
}

static EventColumn decode_event_column(const Reader& r,std::vector<std::string>& normalized)
{
    r.object({"id","name","type","condition","slice","compare"});
    const auto t=r.field("type");
    const auto type=t.text();
    if (type!="text" && type!="int64" && type!="float64" && type!="bytes") t.fail(ErrorCode::UnsupportedSolutionContent,"不支持的字段类型。");
    EventColumn col{read_id<FieldId>(r.field("id")),std::string(r.field("name").text()),
        type=="text"?EventColumnType::Text:type=="int64"?EventColumnType::Int64:type=="bytes"?EventColumnType::Bytes:EventColumnType::Float64};
    if(r.contains("compare")) col.comparison=event_enum<EventComparison>(r.field("compare"),comparison_names);
    if (r.contains("slice")) {
        const auto s=r.field("slice"); s.object({"offset","size","swap_bytes","reverse_words"});
        const bool swap=s.contains("swap_bytes") && s.field("swap_bytes").boolean();
        const bool reverse=s.contains("reverse_words") && s.field("reverse_words").boolean();
        if(col.type==EventColumnType::Bytes && (swap || reverse))
            normalized.push_back(col.name);
        col.slice=PlcByteSlice{s.field("offset").u32(),s.field("size").u32(),
            col.type!=EventColumnType::Bytes && swap, col.type!=EventColumnType::Bytes && reverse};
    }
    if (r.contains("condition")) {
        const auto c=r.field("condition");
        if (col.type==EventColumnType::Text || col.type==EventColumnType::Bytes) { c.object({"equals"}); col.condition=std::string(c.field("equals").text()); }
        else {
            c.object({"min","max"});
            if (col.type==EventColumnType::Int64) col.condition=EventIntegerBounds{c.field("min").event_integer_bound(),c.field("max").event_integer_bound()};
            else col.condition=EventRealBounds{c.field("min").number(),c.field("max").number()};
        }
    }
    return col;
}

Json encode_communication_event(const CommunicationEventRule& rule)
{
    Json source;
    if (const auto* tcp = std::get_if<TcpFrameEvent>(&rule.source)) {
        source = {{"kind", "tcp_frame"}};
        if (tcp->uploaded) source["uploaded"]=string_matches.at(static_cast<unsigned>(*tcp->uploaded));
        if (tcp->equals) { source["equals"] = encode_hex(*tcp->equals); }
        if (tcp->parser) {
            const bool extended=std::ranges::any_of(tcp->parser->columns,[](const auto& c){
                return c.type==EventColumnType::Float64 || c.condition.has_value();
            });
            const bool binary=tcp->parser->options!=EventMatchOptions{} || std::ranges::any_of(tcp->parser->columns,[](const auto& c){
                return c.type==EventColumnType::Bytes || c.slice || c.comparison!=EventComparison::Equal;
            });
            source["parser"]={{"version",binary?3:extended?2:1},{"delimiter",tcp->parser->delimiter},{"columns",write_array(tcp->parser->columns,encode_event_column)}};
            if(tcp->parser->options!=EventMatchOptions{}) source["parser"]["options"]=encode_match_options(tcp->parser->options);
        }
    } else {
        const auto& plc = std::get<PlcPollEvent>(rule.source);
        source = {{"kind", "plc_poll"}, {"address", write_id(plc.address)}};
        if (plc.equals) { source["equals"] = *plc.equals; }
        if(plc.options!=EventMatchOptions{EventInputFormat::Bytes}) source["options"]=encode_match_options(plc.options);
        if (!plc.columns.empty()) source["columns"]=write_array(plc.columns,encode_event_column);
    }
    Json out{{"id", write_id(rule.id)}, {"name", rule.name}, {"enabled", rule.enabled},
        {"device", write_id(rule.device)}, {"source", std::move(source)}, {"targets", write_array(rule.targets, [](const CommunicationEventTarget& target) {
            Json data{{"workflow", write_id(target.workflow)}};
            if(target.reset_state) data["reset_state"]=true;
            if(target.node) data["node"]=write_id(*target.node);
            if (target.input) { data["input"] = write_id(*target.input); }
            if (!target.fields.empty()) { data["fields"]=write_array(target.fields,[](const EventFieldMapping& m) {
                return Json{{"field",write_id(m.field)},{"input",write_id(m.input)}};
            }); }
            return data;
        })}};
    if(rule.all_workflows) out["all_workflows"]=true;
    if(rule.switch_solution) out["switch_solution"]=*rule.switch_solution;
    if (rule.reply) {
        if (const auto* tcp = std::get_if<TcpEventReply>(&*rule.reply)) {
            if (tcp->pattern) out["reply"]={{"kind","tcp_fields"},{"pattern",*tcp->pattern}};
            else out["reply"]={{"kind","tcp_raw"},{"bytes",encode_hex(tcp->bytes)}};
        }
        else {
            const auto& plc = std::get<PlcEventReply>(*rule.reply);
            out["reply"] = {{"kind", "plc_write_single"}, {"address", write_id(plc.address)}, {"value", plc.value}};
            if(plc.typed_value) out["reply"]["typed_value"]=*plc.typed_value;
        }
    }
    return out;
}

CommunicationEventRule decode_communication_event(const Reader& r)
{
    std::vector<std::string> normalized;
    const auto read_column=[&](const Reader& row){return decode_event_column(row,normalized);};
    r.object({"id", "name", "enabled", "device", "source", "targets", "reply","all_workflows","switch_solution"});
    const auto bytes = [](const Reader& input) {
        const auto hex = input.text();
        if (hex.size() > 2 * communication_event_max_bytes) { input.fail(ErrorCode::SizeOverflow, "通信事件正文超过 64 KiB。"); }
        auto data = decode_hex(hex);
        if (!data) { input.fail(ErrorCode::InvalidValue, "通信事件的二进制正文需要偶数个十六进制字符。"); }
        return std::move(*data);
    };
    const auto u16 = [](const Reader& input) {
        const auto value = input.u32();
        if (value > 65535) { input.fail(ErrorCode::ConstraintViolation, "PLC 单寄存器数值必须为 0～65535。"); }
        return static_cast<std::uint16_t>(value);
    };
    const auto s = r.field("source"), kind = s.field("kind");
    std::variant<TcpFrameEvent, PlcPollEvent> source;
    if (kind.text() == "tcp_frame") {
        s.object({"kind", "equals", "parser","uploaded"});
        TcpFrameEvent frame{s.contains("equals") ? std::optional{bytes(s.field("equals"))} : std::nullopt};
        if(s.contains("uploaded")) frame.uploaded=event_enum<TcpFrameEvent::StringMatch>(s.field("uploaded"),string_matches);
        if (s.contains("parser")) {
            const auto parser=s.field("parser"); parser.object({"version","delimiter","columns","options"});
            const auto version=parser.field("version").u32();
            if (version<1 || version>3) parser.fail(ErrorCode::UnsupportedSolutionContent,"不支持的通信字段解析版本。");
            frame.parser=DelimitedEventText{std::string(parser.field("delimiter").text()),read_array<EventColumn>(parser.field("columns"),read_column)};
            if(parser.contains("options")) frame.parser->options=decode_match_options(parser.field("options"));
        }
        source=std::move(frame);
    } else if (kind.text() == "plc_poll") {
        s.object({"kind", "address", "equals","columns","options"});
        source = PlcPollEvent{read_id<PlcAddressId>(s.field("address")), s.contains("equals") ? std::optional{u16(s.field("equals"))} : std::nullopt,
            s.contains("columns")?read_array<EventColumn>(s.field("columns"),read_column):std::vector<EventColumn>{}};
        if(s.contains("options")) std::get<PlcPollEvent>(source).options=decode_match_options(s.field("options"));
    } else { kind.fail(ErrorCode::UnsupportedSolutionContent, "无法识别的通信事件来源。"); }
    CommunicationEventRule rule{read_id<CommunicationEventId>(r.field("id")), std::string(r.field("name").text()), r.field("enabled").boolean(),
        read_id<ResourceId>(r.field("device")), std::move(source), read_array<CommunicationEventTarget>(r.field("targets"), [](const Reader& target) {
            target.object({"workflow", "input", "fields","node","reset_state"});
            return CommunicationEventTarget{read_id<WorkflowId>(target.field("workflow")),
                target.contains("input") ? std::optional{read_id<InputId>(target.field("input"))} : std::nullopt,
                target.contains("fields") ? read_array<EventFieldMapping>(target.field("fields"),[](const Reader& m) {
                    m.object({"field","input"}); return EventFieldMapping{read_id<FieldId>(m.field("field")),read_id<InputId>(m.field("input"))};
                }) : std::vector<EventFieldMapping>{},target.contains("node")?std::optional{read_id<NodeId>(target.field("node"))}:std::nullopt,target.contains("reset_state") && target.field("reset_state").boolean()};
        })};
    if(r.contains("all_workflows")) rule.all_workflows=r.field("all_workflows").boolean();
    if(r.contains("switch_solution")) rule.switch_solution=std::string(r.field("switch_solution").text());
    if (r.contains("reply")) {
        const auto reply = r.field("reply"), type = reply.field("kind");
        if (type.text() == "tcp_raw") { reply.object({"kind", "bytes"}); rule.reply = TcpEventReply{bytes(reply.field("bytes"))}; }
        else if (type.text() == "tcp_fields") {
            reply.object({"kind","pattern"}); rule.reply=TcpEventReply{{},std::string(reply.field("pattern").text())};
        }
        else if (type.text() == "plc_write_single") {
            reply.object({"kind", "address", "value","typed_value"}); rule.reply = PlcEventReply{read_id<PlcAddressId>(reply.field("address")), u16(reply.field("value")),reply.contains("typed_value")?std::optional{std::string(reply.field("typed_value").text())}:std::nullopt};
        } else { type.fail(ErrorCode::UnsupportedSolutionContent, "无法识别的通信事件回复方式。"); }
    }
    if(!normalized.empty()) {
        std::string detail="事件「"+rule.name+"」已清除 byte 字段旧换序，按收到的原始顺序交付";
        for(const auto& name:normalized) detail+="「"+name+"」";
        if(rule.reply) detail+="；该事件带有接收后回复";
        if(rule.all_workflows) detail+="；触发所有启用流程";
        for(const auto& target:rule.targets) detail+="；触发流程 "+target.workflow.to_string();
        r.migration_note(std::move(detail));
    }
    return rule;
}

Json encode_send_definition(const SendDefinition& d)
{
    Json row{{"id",write_id(d.id)},{"name",d.name},{"device",write_id(d.device)},{"pattern",d.pattern},
        {"output_mode",d.address?"plc":d.direct_separator?"direct":"assembled"}};
    if (d.address) row["address"] = write_id(*d.address);
    if (d.direct_separator) row["direct_separator"]=*d.direct_separator;
    row["timeout_ms"]=d.timeout_ms;
    return row;
}

SendDefinition decode_send_definition(const Reader& r)
{
    r.object({"id","name","device","pattern","address","output_mode","direct_separator","timeout_ms"});
    SendDefinition definition{read_id<SendDefinitionId>(r.field("id")),std::string(r.field("name").text()),
        read_id<ResourceId>(r.field("device")),std::string(r.field("pattern").text()),
        r.contains("address") ? std::optional{read_id<PlcAddressId>(r.field("address"))} : std::nullopt,
        r.contains("direct_separator") ? std::optional{std::string(r.field("direct_separator").text())} : std::nullopt};
    if(r.contains("output_mode")) {
        const auto mode=r.field("output_mode");
        if(mode.text()!=(definition.address?"plc":definition.direct_separator?"direct":"assembled"))
            mode.fail(ErrorCode::InvalidValue,"发送模式与地址或分隔符定义不一致。");
    } else if(!definition.address && !definition.direct_separator) {
        const auto parsed=parse_send_pattern(definition.pattern,false);
        const auto* pattern=std::get_if<SendPattern>(&parsed);
        if(pattern && pattern->parts.size()==pattern->fields.size() && !pattern->fields.empty() &&
            std::ranges::all_of(pattern->parts,[](const auto& p){return std::holds_alternative<std::size_t>(p);}))
            definition.direct_separator="";
    }
    if(r.contains("timeout_ms")) definition.timeout_ms=r.field("timeout_ms").u32();
    return definition;
}

Json encode_solution(const workflow::Solution& solution)
{
    const auto ids = camera_id_catalog(solution);
    if (const auto* failure = std::get_if<Diagnostic>(&ids)) { throw CodecError{*failure}; }
    const auto& numbers = std::get<CameraIdCatalog>(ids);
    const auto resource = [&](const ResourceDefinition& r) {
        auto json = encode_resource(r);
        if (const auto it = numbers.find(r.id); it != numbers.end()) { json["camera_id"] = it->second; }
        return json;
    };
    Json result{{"format", solution_format}, {"format_version", solution.format_version},
        {"id", write_id(solution.id)}, {"name", solution.name}, {"revision", std::to_string(solution.revision)},
        {"workflows", write_array(solution.workflows, encode_workflow)}, {"resources", write_array(solution.resources, resource)},
        {"variables", write_array(solution.variables, encode_variable)}, {"queues", write_array(solution.queues, encode_queue)},
        {"coordinates", write_array(solution.coordinates, encode_coordinate)}, {"layouts", write_array(solution.layouts, encode_layout)}};
    if (!solution.frame_grabber_cameras.empty()) {
        auto valid = validate_frame_grabber_cameras(solution);
        if (auto* issue = std::get_if<Diagnostic>(&valid)) { throw CodecError{std::move(*issue)}; }
        result["frame_grabber_cameras"] = {{"version", frame_grabber_version},
            {"items", write_array(solution.frame_grabber_cameras, encode_frame_grabber_camera)}};
    }
    if (has_solution_devices(solution)) {
        if(auto valid=validate_device_design(solution); auto* issue=std::get_if<Diagnostic>(&valid)) throw CodecError{*issue};
        result["device_format_version"] = numbers.empty() ? 2 : 3;
    }
    if (solution.graph) { result["graph"] = encode_graph(*solution.graph); }
    if (!solution.camera_trigger_routes.empty()) {
        result["camera_trigger_routes"] = write_array(solution.camera_trigger_routes, [&](const CameraTriggerRoute& route) {
            auto checked = validate_camera_trigger_route(solution, route);
            if (auto* d = std::get_if<Diagnostic>(&checked)) { throw CodecError{std::move(*d)}; }
            return Json{{"camera", write_id(route.camera)}, {"workflows", write_array(route.workflows, write_id<WorkflowId>)}};
        });
    }
    if (!solution.communication_signals.empty()) {
        for (const auto& rule : solution.communication_signals) {
            auto valid = validate_communication_signal(solution, rule);
            if (auto* d = std::get_if<Diagnostic>(&valid)) { throw CodecError{std::move(*d)}; }
        }
        result["communication_signals"] = write_array(solution.communication_signals, encode_communication_signal);
    }
    if (auto valid=validate_send_addresses(solution); auto* e=std::get_if<Diagnostic>(&valid)) throw CodecError{std::move(*e)};
    if (!solution.send_definitions.empty()) result["send_definitions"] = write_array(solution.send_definitions, encode_send_definition);
    if (!solution.communication_events.empty()) {
        for (const auto& rule : solution.communication_events) {
            auto valid = validate_communication_event(solution, rule);
            if (auto* d = std::get_if<Diagnostic>(&valid)) { throw CodecError{std::move(*d)}; }
        }
        result["communication_events"] = write_array(solution.communication_events, encode_communication_event);
    }
    if (solution.image_archive) {
        result["image_archive"] = {{"directory", encode_path(solution.image_archive->directory)},
            {"images_per_file", solution.image_archive->images_per_file}};
    }
    return result;
}

workflow::Solution decode_solution(const Reader& reader, LegacyToolNodes* legacy_conditions,
    LegacyCameraNumbers* deferred_camera_numbers)
{
    reader.object({"format", "format_version", "device_format_version", "id", "name", "revision", "workflows", "resources", "variables", "queues", "coordinates", "layouts", "graph", "image_archive", "communication_events", "communication_signals", "camera_trigger_routes", "send_definitions", "frame_grabber_cameras"});
    const auto devices = reader.contains("device_format_version") ? reader.field("device_format_version").u32() : 0u;
    if(reader.contains("device_format_version") && devices != 2 && devices != 3)
        reader.field("device_format_version").fail(ErrorCode::UnsupportedSolutionFormat,"未知设备配置版本。");
    const auto format = reader.field("format");
    if (format.text() != solution_format) {
        format.fail(core::ErrorCode::UnsupportedSolutionFormat, "Unknown solution manifest format.");
    }
    const auto version = reader.field("format_version");
    const auto number = version.u32();
    if (!supports_solution_format(number)) {
        version.fail(core::ErrorCode::UnsupportedSolutionFormat, "Unsupported solution manifest version.");
    }
    workflow::Solution solution{read_id<core::SolutionId>(reader.field("id")), std::string{reader.field("name").text()}, number, reader.field("revision").u64(),
        read_array<workflow::Workflow>(reader.field("workflows"), [legacy_conditions](const Reader& flow) {
            return decode_workflow(flow, legacy_conditions);
        }),
        read_array<core::ResourceDefinition>(reader.field("resources"), decode_resource),
        read_array<core::GlobalVariableDefinition>(reader.field("variables"), decode_variable),
        read_array<core::DataQueueDefinition>(reader.field("queues"), decode_queue),
        read_array<core::CoordinateFrameDefinition>(reader.field("coordinates"), decode_coordinate),
        read_array<workflow::WorkflowLayout>(reader.field("layouts"), decode_layout)};
    if (reader.contains("frame_grabber_cameras")) {
        const auto cameras = reader.field("frame_grabber_cameras");
        cameras.object({"version", "items"});
        const auto schema = cameras.field("version");
        if (schema.u32() != frame_grabber_version) {
            schema.fail(ErrorCode::UnsupportedSolutionFormat, "未知采集卡配置版本。");
        }
        solution.frame_grabber_cameras = read_array<FrameGrabberCamera>(cameras.field("items"), decode_frame_grabber_camera);
    }
    if (reader.contains("graph")) {
        const auto graph = reader.field("graph");
        if (number != solution_graph_format_version) {
            graph.fail(core::ErrorCode::UnsupportedSolutionFormat, "A solution graph requires manifest version 2.");
        }
        solution.graph = decode_graph(graph);
    }
    if (reader.contains("image_archive")) {
        const auto archive = reader.field("image_archive");
        archive.object({"directory", "images_per_file"});
        solution.image_archive = ImageArchivePolicy{decode_path(archive.field("directory")), archive.field("images_per_file").u32()};
    }
    if (reader.contains("send_definitions")) solution.send_definitions = read_array<SendDefinition>(reader.field("send_definitions"), decode_send_definition);
    if (reader.contains("communication_events")) {
        solution.communication_events = read_array<CommunicationEventRule>(reader.field("communication_events"), decode_communication_event);
    }
    if (reader.contains("camera_trigger_routes")) {
        solution.camera_trigger_routes = read_array<CameraTriggerRoute>(reader.field("camera_trigger_routes"), [](const Reader& row) {
            row.object({"camera", "workflows"});
            return CameraTriggerRoute{read_id<ResourceId>(row.field("camera")), read_array<WorkflowId>(row.field("workflows"), read_id<WorkflowId>)};
        });
    }
    LegacyCameraNumbers legacy;
    if (reader.contains("communication_signals")) {
        solution.communication_signals = read_array<CommunicationSignalRule>(reader.field("communication_signals"), [&](const Reader& row) {
            auto rule = decode_communication_signal(row);
            const auto source = row.field("source");
            if (std::holds_alternative<CameraStateSignal>(rule.source) && source.contains("wire_id")) {
                legacy.emplace(rule.id, source.field("wire_id").u32());
            }
            return rule;
        });
    }
    // Full document loads reconcile aliases and migrate old devices before resolving IDs.
    if (deferred_camera_numbers) { *deferred_camera_numbers = std::move(legacy); }
    else { (void)reader.checked(migrate_camera_ids(solution, legacy, devices == 3)); }
    return solution;
}

} // namespace visionpro::infrastructure::detail
