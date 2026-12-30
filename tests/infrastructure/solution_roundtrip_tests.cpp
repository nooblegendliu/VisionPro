#include <visionpro/core/id_factory.hpp>
#include <visionpro/core/runtime_id_factory.hpp>
#include <visionpro/core/schema_id_factory.hpp>
#include <visionpro/infrastructure/solution_file.hpp>
#include <visionpro/infrastructure/communication.hpp>
#include <visionpro/infrastructure/communication_event_validation.hpp>
#include <visionpro/infrastructure/communication_signal_validation.hpp>
#include <visionpro/infrastructure/camera.hpp>
#include <visionpro/infrastructure/camera_trigger_route.hpp>
#include <visionpro/infrastructure/device_migration.hpp>
#include <visionpro/infrastructure/subgraph_package.hpp>
#include <visionpro/workflow/copy.hpp>
#include <visionpro/workflow/threshold_migration.hpp>
#include <visionpro/workflow/tool_execution.hpp>

#include <nlohmann/json.hpp>
#include <algorithm>
#include <array>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <limits>
#include <stdexcept>
#include <string_view>

namespace {

using namespace visionpro::core;
using namespace visionpro::infrastructure;
using namespace visionpro::workflow;
namespace fs = std::filesystem;

int checks = 0;

void check(bool condition, std::string_view message)
{
    ++checks;
    if (!condition) { throw std::runtime_error(std::string(message)); }
}

template<class T> T take(Result<T> result)
{
    if (const auto* failure = std::get_if<Diagnostic>(&result)) { throw std::runtime_error(failure->message); }
    return std::get<T>(std::move(result));
}

template<UuidIdentity T> T uuid(char suffix = '1')
{
    std::string text = "00000000-0000-4000-8000-000000000000";
    text.back() = suffix;
    return take(IdFactory::parse<T>(text));
}

template<SchemaIdentity T> T key(std::string_view text)
{ return take(SchemaIdFactory::parse<T>(text)); }

class PackageDirectories final {
public:
    PackageDirectories()
        : root_(fs::current_path() / ("s37-roundtrip-" + take(IdFactory::generate<MessageId>()).to_string()))
    {
        if (!fs::create_directory(root_)) { throw std::runtime_error("Fixture directory already exists."); }
    }
    PackageDirectories(const PackageDirectories&) = delete;
    PackageDirectories& operator=(const PackageDirectories&) = delete;
    ~PackageDirectories()
    {
        std::error_code ignored;
        fs::remove_all(root_, ignored);
    }
    [[nodiscard]] fs::path package(std::u8string_view name) const
    {
        auto directory = root_ / fs::path(name);
        fs::create_directory(directory);
        return directory;
    }
private:
    const fs::path root_;
};

class UnusedFactory final : public ToolInstanceFactory {
public:
    unsigned calls{0};
    Result<std::shared_ptr<ToolInstance>> create(const ToolExecutionConfiguration&) override
    {
        ++calls;
        return Diagnostic{ErrorCode::InvalidState, Severity::Error, {}, "Configuration checks must not create an instance."};
    }
};

constexpr auto lowest = std::numeric_limits<std::int64_t>::min();
constexpr auto highest = std::numeric_limits<std::int64_t>::max();
constexpr std::uint64_t solution_revision = 9007199254740993ULL;

InputDescriptor integer_input(std::string_view id, std::int64_t fallback)
{
    InputDescriptor input{key<InputId>(id), std::string(id), DataType::integer(), false, ConfigValue::integer(fallback)};
    input.constraints.integer_range = IntegerRange{lowest, highest};
    input.binding.allowed_sources = {BindingSourceKind::Constant, BindingSourceKind::RunOutput,
        BindingSourceKind::PublicInput, BindingSourceKind::GlobalRead};
    return input;
}

DataType measurement_type()
{
    return take(DataType::record(key<SchemaId>("roundtrip.measurement"), 2,
        {{key<FieldId>("items"), DataType::list(DataType::integer())}, {key<FieldId>("data"), DataType::binary()}}));
}

ToolDescriptor counter_tool()
{
    const auto per_run = key<EnumMemberId>("per-run");
    const auto session = key<EnumMemberId>("session");
    const auto policy = take(DataType::enumeration(key<SchemaId>("roundtrip.state-policy"), 2,
        {{per_run, "每轮初始化"}, {session, "会话累计"}}));
    ParameterDescriptor initial{key<ParameterId>("initial"), "初值", DataType::integer(), false, ConfigValue::integer(1)};
    initial.binding.time = BindingTime::SnapshotBuild;
    ParameterDescriptor mode{key<ParameterId>("mode"), "策略", policy, false, take(ConfigValue::enumeration(policy, session))};
    mode.binding.time = BindingTime::SnapshotBuild;
    InputDescriptor resource{key<InputId>("reference"), "外部引用", DataType::optional(DataType::resource_reference()),
        false, ConfigValue::none(DataType::resource_reference())};
    resource.binding.allowed_sources = {BindingSourceKind::Constant, BindingSourceKind::Resource};
    ToolDescriptor tool{key<ToolTypeId>("roundtrip.counter"), "计数器", 3,
        {key<SchemaId>("roundtrip.counter.schema"), 4}, {initial, mode},
        {integer_input("offset", 3), integer_input("elapsed", 0), integer_input("global", 0), resource},
        {{key<OutputId>("measurement"), "测量结果", measurement_type()}},
        {{key<ControlOutputId>("done"), "完成"}}};
    tool.state = NodeStateDefinition{DataType::integer(), ConfigValue::integer(0), StateScope::Invocation,
        StateResetPolicy::DomainStart, StateCompatibilityPolicy::PreserveCompatible, StateMutationTiming::OnResultAccepted,
        StateConcurrencyPolicy::Serialized};
    tool.state_parameters = {initial.id, StatePolicyParameter{mode.id,
        {{per_run, StateScope::WorkflowRun, StateResetPolicy::DomainStart},
         {session, StateScope::SolutionSession, StateResetPolicy::DomainStartAndExplicit}}}};
    tool.resources = {{key<SchemaId>("counter.data"), ResourceKind::Binary, true}};
    return tool;
}

Workflow configured_workflow(const ToolDescriptor& tool)
{
    const auto flow = uuid<WorkflowId>();
    const auto group_id = uuid<NodeId>('1');
    const auto child_id = uuid<NodeId>('2');
    const auto consumer_id = uuid<NodeId>('3');
    const auto done = key<ControlOutputId>("done");
    const auto total = key<OutputId>("total");
    const auto measurement = [&](NodeId id) {
        return OutputReference{flow, id, key<OutputId>("measurement"), {FieldSelection{key<FieldId>("items")}, ElementSelection{0}}};
    };
    GroupConfiguration group_ports{{key<SchemaId>("roundtrip.group"), 2, {integer_input("seed", 7)},
        {{total, "总数", DataType::integer()}}, {{done, "完成"}}}, {child_id},
        {{total, measurement(child_id)}}, {{done, child_id, done}}};
    Node group{group_id, "组合", group_ports,
        {{key<InputId>("seed"), {ScopedInputReference{flow, {}, key<InputId>("start"), {}}}}}};

    const auto& mode = tool.parameters[1];
    const auto state_policy = [&](std::string_view selected) {
        return take(ConfigValue::enumeration(mode.type, key<EnumMemberId>(selected)));
    };
    const auto slot = key<SchemaId>("counter.data");
    const ResourceReference external{uuid<ResourceId>('2'), ResourceKind::Binary, {}};
    Node child{child_id, "每轮", ToolConfiguration{tool.id, tool.config_version},
        {{key<InputId>("offset"), {ScopedInputReference{flow, group_id, key<InputId>("seed"), {}}}},
         {tool.parameters[0].id, {ConfigValue::integer(-5)}}, {mode.id, {state_policy("per-run")}}},
        {{slot, {uuid<ResourceId>('1'), ResourceKind::Binary, 7}}}};
    Node consumer{consumer_id, "跨轮", ToolConfiguration{tool.id, tool.config_version},
        {{key<InputId>("offset"), {OutputReference{flow, group_id, total, {}}}},
         {key<InputId>("elapsed"), {OutputReference{flow, group_id, SystemField::Elapsed, {}}}},
         {key<InputId>("global"), {GlobalReference{uuid<VariableId>('1'), 0, {}}}},
         {key<InputId>("reference"), {external}, BindingCardinality::SingleSource, ConversionKind::WrapOptional},
         {tool.parameters[0].id, {ConfigValue::integer(42)}}, {mode.id, {state_policy("session")}}},
        {{slot, external}}};
    const auto final = key<OutputId>("final");
    const auto finished = key<ControlOutputId>("finished");
    auto start = integer_input("start", 2);
    start.constraints.allowed_values = {ConfigValue::integer(2), ConfigValue::integer(5)};
    return {flow, "视觉流程", {key<SchemaId>("roundtrip.workflow"), 3, {start},
            {{final, "最终计数", DataType::integer()}}, {{finished, "完成"}}},
        {group, child, consumer}, {{uuid<ControlLinkId>(), group_id, done, consumer_id}},
        {{group_id, child_id}}, {group_id}, {{final, measurement(consumer_id)}}, true, {{finished, consumer_id, done}}};
}

ResourcePath relative(std::string path)
{ return {PathBase::SolutionDirectory, std::move(path), {}}; }

std::vector<ResourceDefinition> configured_resources(const ConfigValue& device)
{
    return {
        {uuid<ResourceId>('1'), "模板字节", ResourceKind::Binary,
            ManagedResource{relative("resources/模板.bin"), 7, std::string(64, 'a')}},
        {uuid<ResourceId>('2'), "外部字节", ResourceKind::Binary,
            ExternalFileResource{relative("../外部/采样.bin"), ResourceReadPolicy::PerInvocation, {}, {}}},
        {uuid<ResourceId>('3'), "掩膜", ResourceKind::Mask,
            ManagedResource{relative("resources/掩膜.bin"), 8, std::string(64, 'b')}},
        {uuid<ResourceId>('4'), "序列目录", ResourceKind::DirectorySequence,
            ImageSequenceResource{DirectorySelection{{PathBase::NamedRoot, "采集", key<SchemaId>("station")}, "*.png"},
                SequenceSort::NameDescending, SequenceAdvance::ExplicitCommand, SequenceRepeat::Loop, SequenceMissing::Skip,
                SequenceTrigger::External, 0}},
        {uuid<ResourceId>('5'), "明确顺序", ResourceKind::DirectorySequence,
            ImageSequenceResource{std::vector<ResourcePath>{relative("二.png"), relative("一.png")}, SequenceSort::ExplicitOrder,
                SequenceAdvance::PerInvocation, SequenceRepeat::Stop, SequenceMissing::Fail, SequenceTrigger::Manual, 1}},
        {uuid<ResourceId>('6'), "相机", ResourceKind::Device, DeviceResource{key<SchemaId>("roundtrip.adapter"), device}},
        {uuid<ResourceId>('7'), "结果目录", ResourceKind::OutputPath,
            OutputPathResource{relative("结果"), OutputNaming::CorrelationKey, "判定", "png", OutputOverwrite::UniqueSuffix, 8192}},
    };
}

GlobalVariableDefinition variable(char suffix, std::string name, const ConfigValue& value)
{ return {uuid<VariableId>(suffix), std::move(name), value.type(), value}; }

Solution configured_solution(const ToolDescriptor& tool)
{
    const auto frame = key<CoordinateSystemId>("roundtrip.image");
    const auto unit = MeasurementUnit::Pixel;
    const Transform2D transform{frame, frame, unit, unit, TransformModel::Affine, {1, 0, 1.25, 0, 1, -0.5, 0, 0, 1},
        {}, TransformDomain{0, 0, 64, 32}};
    const MaskConfig mask{{uuid<ResourceId>('3'), ResourceKind::Mask, 8}, frame, 64, 32,
        {PixelDepth::UInt8, ChannelOrder::Mono}, {frame, 64, 32, {}, MaskSampling::None}, {MaskValueMode::NonZero}};
    const auto region = take(ConfigValue::region2d({uuid<RegionId>(), frame, unit,
        RegionPrimitive{frame, unit, RotatedRect{8, 5, 4, 3, 0.25}, 0.125, transform},
        {RegionPrimitive{frame, unit, mask}}, RegionBoundaryPolicy::Fill, RegionFill{RegionFillMode::Constant, 0.5},
        EmptyRegionPolicy::ValidEmptyOutput}));
    const auto device_field = key<FieldId>("address");
    const auto device_schema = take(DataType::record(key<SchemaId>("roundtrip.device"), 2, {{device_field, DataType::string()}}));
    const auto device = take(ConfigValue::record(device_schema, {{device_field, take(ConfigValue::string("相机 A"))}}));
    const auto flow = configured_workflow(tool);
    return {uuid<SolutionId>(), "检测方案", 1, solution_revision, {flow}, configured_resources(device),
        {variable('1', "最小", ConfigValue::integer(lowest)), variable('2', "最大", ConfigValue::integer(highest)),
         variable('3', "空列表", take(ConfigValue::list(DataType::integer(), {}))),
         variable('4', "无值", ConfigValue::none(DataType::image())),
         variable('5', "嵌套可选", ConfigValue::some(ConfigValue::none(DataType::binary()))),
         variable('6', "二进制", ConfigValue::binary({0, 1, 0x80, 0xff})), variable('7', "测量区域", region)},
        {{uuid<QueueId>(), "测量队列", measurement_type(), 9, QueueOverflowPolicy::DropOldest,
            {EmptyQueuePolicy::ReturnEmpty, 3, QueueConsumerPolicy::CompetingConsumers, QueueBatchPolicy::RequireExact}}},
        {{frame, CoordinateKind::Image, unit, {0, 0}, {1, 0}, {0, -1}, Handedness::LeftHanded}},
        {{flow.id, {{flow.nodes[0].id, -2.5, 1.125}, {flow.nodes[1].id, 11, 21}, {flow.nodes[2].id, 24, 16}}}}};
}

std::string read_manifest(const fs::path& directory)
{
    std::ifstream stream(directory / "solution.json", std::ios::binary);
    if (!stream) { throw std::runtime_error("Fixture manifest was not written."); }
    return {std::istreambuf_iterator<char>(stream), std::istreambuf_iterator<char>()};
}

void check_relations(const Solution& solution)
{
    const auto& flow = solution.workflows.at(0);
    check(solution.id == uuid<SolutionId>() && solution.revision == solution_revision && solution.format_version == 1
        && solution.name == "检测方案" && flow.id == uuid<WorkflowId>() && flow.name == "视觉流程",
        "Solution identity, revision, format version and UTF-8 names survive.");
    const auto& group = std::get<GroupConfiguration>(flow.nodes.at(0).configuration);
    const auto& link = flow.control_links.at(0);
    const auto& ownership = flow.containment.at(0);
    check(link.id == uuid<ControlLinkId>() && link.source == flow.nodes.at(0).id && link.target == flow.nodes.at(2).id
        && link.output == key<ControlOutputId>("done") && ownership.parent == link.source && ownership.child == flow.nodes.at(1).id,
        "Named control links and Group containment preserve their independent stable references.");
    const auto& child_scope = std::get<ScopedInputReference>(flow.nodes.at(1).bindings.at(0).sources.at(0));
    const auto& output = group.outputs.at(0).source;
    const auto& system = std::get<OutputReference>(flow.nodes.at(2).bindings.at(1).sources.at(0));
    check(child_scope.group == ownership.parent && child_scope.input == key<InputId>("seed")
        && output.node == ownership.child && output.selector == Selector{FieldSelection{key<FieldId>("items")}, ElementSelection{0}}
        && std::get<SystemField>(system.output) == SystemField::Elapsed && system.node == ownership.parent,
        "Scoped input, field/element selection and system-field data references round-trip.");
    const auto& root_input = flow.interface.inputs.at(0);
    const auto& group_control = group.control_exports.at(0);
    check(flow.interface.version == 3 && root_input.default_value == ConfigValue::integer(2)
        && root_input.constraints.integer_range->minimum == lowest && root_input.constraints.integer_range->maximum == highest
        && root_input.constraints.allowed_values == std::vector{ConfigValue::integer(2), ConfigValue::integer(5)}
        && group.interface.version == 2 && group_control.source == ownership.child && group_control.source_output == link.output,
        "Public schema versions, constraints, defaults and control exports round-trip.");
    const auto& layout = solution.layouts.at(0);
    check(layout.workflow == flow.id && layout.nodes.size() == 3 && layout.nodes.at(0).node == ownership.parent
        && layout.nodes.at(0).x == -2.5 && layout.nodes.at(0).y == 1.125,
        "Layout coordinates are preserved separately from execution relationships.");
}

void check_values(const Solution& actual, const Solution& original)
{
    check(actual.variables.size() == original.variables.size(), "All configured variable definitions survive.");
    for (std::size_t index = 0; index < original.variables.size(); ++index) {
        const auto& variable = actual.variables.at(index);
        const auto& expected = original.variables.at(index);
        check(variable.id == expected.id && variable.name == expected.name && variable.type == expected.type
            && variable.initial_value == expected.initial_value, "Variable ID, schema and explicit typed initial value round-trip.");
    }
    const auto& queue = actual.queues.at(0);
    check(queue.id == uuid<QueueId>() && queue.message_schema == measurement_type() && queue.capacity == 9
        && queue.overflow == QueueOverflowPolicy::DropOldest && queue.receive.empty == EmptyQueuePolicy::ReturnEmpty
        && queue.receive.maximum_batch_size == 3 && queue.receive.consumers == QueueConsumerPolicy::CompetingConsumers
        && queue.receive.batch == QueueBatchPolicy::RequireExact, "Queue record schema, capacity and receive policies survive.");
    check(actual.coordinates == original.coordinates, "Coordinate frame convention is retained.");
    const auto& managed = std::get<ManagedResource>(actual.resources.at(0).location);
    const auto& external = std::get<ExternalFileResource>(actual.resources.at(1).location);
    const auto& sequence = std::get<ImageSequenceResource>(actual.resources.at(3).location);
    check(actual.resources.size() == 7 && managed.path.path == "resources/模板.bin" && managed.revision == 7
        && managed.sha256 == std::string(64, 'a') && external.path.path == "../外部/采样.bin"
        && external.read_policy == ResourceReadPolicy::PerInvocation
        && std::get<DirectorySelection>(sequence.selection).directory.named_root == key<SchemaId>("station"),
        "Managed revisions and digests, external UTF-8 paths and named roots remain configured.");
}

void check_state_projection(const Solution& solution, const ToolRegistry& registry)
{
    const auto snapshot = take(ConfigSnapshot::capture(solution, registry.descriptors(),
        {uuid<SolutionSessionId>(), take(RuntimeIdFactory::from_value<ConfigSnapshotId>(1))}));
    const auto first = take(PreparedTool::create(snapshot, uuid<WorkflowId>(), uuid<NodeId>('2')));
    const auto second = take(PreparedTool::create(snapshot, uuid<WorkflowId>(), uuid<NodeId>('3')));
    const auto& local = first.configuration().effective_state();
    const auto& shared = second.configuration().effective_state();
    check(local && local->initial_value == ConfigValue::integer(-5) && local->scope == StateScope::WorkflowRun
        && local->reset == StateResetPolicy::DomainStart && shared && shared->initial_value == ConfigValue::integer(42)
        && shared->scope == StateScope::SolutionSession && shared->reset == StateResetPolicy::DomainStartAndExplicit,
        "The same tool type projects two independent initial values and reset policies after reload.");
    const auto& node = solution.workflows.at(0).nodes.at(1);
    check(std::get<ToolConfiguration>(node.configuration).config_version == 3
        && node.resources.at(0).resource == ResourceReference{uuid<ResourceId>('1'), ResourceKind::Binary, 7},
        "Tool configuration version and node slot reference stay independent of the file version.");
}

void loop_roundtrip(Solution draft, const ToolRegistry& registry, const PackageDirectories& directories)
{
    auto& flow = draft.workflows.front();
    auto& region = std::get<GroupConfiguration>(flow.nodes.front().configuration);
    const auto child = region.entries.front();
    region.interface.inputs.insert(region.interface.inputs.end(),
        {integer_input("start", 9), integer_input("end", 1), integer_input("index", 0)});
    region.interface.control_outputs.clear();
    region.control_exports.clear();
    flow.control_links.front().output.reset();
    region.loop = LoopConfiguration{-2, true, 7,
        {{region.outputs.front().output, LoopExportMode::Sum, ConfigValue::integer(lowest)}}, child};
    take(validate_solution(draft, registry.descriptors()));
    const auto directory = directories.package(u8"循环方案");
    take(write_new_solution(directory, draft));
    const auto document = take(load_solution(directory, registry));
    const auto& loaded = std::get<GroupConfiguration>(document.solution().workflows.front().nodes.front().configuration);
    check(document.can_save() && loaded.loop && loaded.loop->step == -2 && loaded.loop->inclusive_end
        && loaded.loop->interval_ms == 7 && loaded.loop->break_source == child
        && loaded.loop->exports.front().mode == LoopExportMode::Sum
        && loaded.loop->exports.front().initial == ConfigValue::integer(lowest)
        && loaded.outputs.front().source == region.outputs.front().source,
        "Loop settings, a full-width seed, break source and selected body output survive a file round trip.");
    const auto copy = take(clone_solution(document.solution(), ExternalReferencePolicy::Preserve));
    const auto& copied = std::get<GroupConfiguration>(copy.solution.workflows.front().nodes.front().configuration);
    check(copied.loop->break_source == copy.identities.nodes.at(child) && copied.loop->break_source != child
        && copied.outputs.front().source.node == copied.loop->break_source,
        "A copied loop refers only to its own break source and export producer.");

    const auto original = read_manifest(directory);
    auto extended = original;
    extended.insert(extended.find("\"inclusive_end\""), "\"new_loop_policy\":true,");
    {
        std::ofstream out(directory / "solution.json", std::ios::binary | std::ios::trunc);
        out << extended;
    }
    const auto unknown = take(load_solution(directory, registry));
    check(!unknown.can_save() && std::holds_alternative<Diagnostic>(save_solution(unknown, unknown.solution()))
        && read_manifest(directory) == extended, "An unrecognized loop field prevents lossy overwrite.");
    auto unsupported = original;
    unsupported.replace(unsupported.find("\"sum\""), 5, "\"future_reduce\"");
    {
        std::ofstream out(directory / "solution.json", std::ios::binary | std::ios::trunc);
        out << unsupported;
    }
    const auto refused = load_solution(directory, registry);
    const auto* diagnostic = std::get_if<Diagnostic>(&refused);
    check(diagnostic && diagnostic->code == ErrorCode::UnsupportedSolutionContent
        && read_manifest(directory) == unsupported, "An unknown reduction cannot be interpreted or overwrite the manifest.");
}

void communication_event_roundtrip(const ToolRegistry& registry, const PackageDirectories& directories)
{
    const auto tcp = uuid<ResourceId>('a'), plc = uuid<ResourceId>('b');
    const auto read = uuid<PlcAddressId>('c'), write = uuid<PlcAddressId>('d');
    const auto flow_a = uuid<WorkflowId>('a'), flow_b = uuid<WorkflowId>('b'), no_input = uuid<WorkflowId>('c');
    const auto data = key<InputId>("data");
    const std::vector<PlcAddressItem> rows{
        {read, "count", PlcFunction::ReadHolding, 33, {}, 1000, true},
        {write, "ack", PlcFunction::WriteSingle, 34}};
    Solution draft{uuid<SolutionId>(), "事件往返", 1, 1,
        {{flow_a, "bytes", {key<SchemaId>("event.bytes"), 1, {{data, "报文", DataType::binary()}}}},
         {flow_b, "count", {key<SchemaId>("event.plc"), 1, {integer_input("data", 0)}}},
         {no_input, "start", {key<SchemaId>("event.start"), 1}}},
        {{tcp, "TCP", ResourceKind::Device, DeviceResource{key<SchemaId>("visionpro.tcp"),
            take(communication_config("127.0.0.1", 1111, 1, CommunicationSettings{}, {}, {}, {}, TcpReceiveMode::ReadChunk))}},
         {plc, "PLC", ResourceKind::Device, DeviceResource{key<SchemaId>("visionpro.modbus.tcp"),
            take(communication_config("127.0.0.1", 2222, 1, CommunicationSettings{}, rows))}}}};
    const auto directory = directories.package(u8"通信事件");
    take(write_new_solution(directory, draft));
    const auto base = take(load_solution(directory, registry));
    check(base.solution().communication_events.empty() && !nlohmann::json::parse(read_manifest(directory)).contains("communication_events"),
        "Legacy manifests must keep their original representation and create no receive events.");
    draft.communication_events = {
        {uuid<CommunicationEventId>('1'), "启动两条流程", true, tcp, TcpFrameEvent{}, {{flow_a, data}, {no_input}}, TcpEventReply{{0, 65, 0xff}}},
        {uuid<CommunicationEventId>('2'), "仅匹配空报文", false, tcp, TcpFrameEvent{std::vector<std::uint8_t>{}}, {}, TcpEventReply{{0}}},
        {uuid<CommunicationEventId>('3'), "阈值回复", true, plc, PlcPollEvent{read, 65535}, {{flow_b, data}}, PlcEventReply{write, 0}},
        {uuid<CommunicationEventId>('4'), "只触发", false, plc, PlcPollEvent{read}, {{no_input}}}};
    const auto sequence=key<FieldId>("column.sequence");
    draft.communication_events.push_back({uuid<CommunicationEventId>('5'),"分隔整数",true,tcp,
        TcpFrameEvent{{},DelimitedEventText{",",{{key<FieldId>("column.code"),"代号",EventColumnType::Text},
            {sequence,"序号",EventColumnType::Int64}}}},{{flow_b,{},{{sequence,data}}},{no_input}}});
    take(save_solution(base, draft));
    const auto loaded = take(load_solution(directory, registry));
    check(loaded.can_save() && loaded.diagnostics().empty() && loaded.solution().communication_events == draft.communication_events,
        "Match-all, exact-empty frames, multiple targets, disabled rules and typed replies must all survive reopening.");
    const auto cloned = take(clone_solution(loaded.solution(), ExternalReferencePolicy::Reject));
    const auto& copied_fields=cloned.solution.communication_events.back();
    const auto& original_fields=draft.communication_events.back();
    check(copied_fields.id!=original_fields.id && copied_fields.device==cloned.identities.resources.at(tcp) &&
        copied_fields.source==original_fields.source && copied_fields.targets[0].workflow==cloned.identities.workflows.at(flow_b) &&
        copied_fields.targets[1].workflow==cloned.identities.workflows.at(no_input) &&
        copied_fields.targets[0].fields==original_fields.targets[0].fields &&
        std::holds_alternative<std::monostate>(validate_communication_event(cloned.solution,copied_fields)),
        "Cloning must remap the flow and device but retain the field schema and its input associations.");
    const auto& remapped = cloned.solution.communication_events[2];
    check(remapped.id != draft.communication_events[2].id && remapped.device == cloned.identities.resources.at(plc)
        && remapped.targets[0].workflow == cloned.identities.workflows.at(flow_b)
        && std::get<PlcPollEvent>(remapped.source).address == read
        && std::holds_alternative<std::monostate>(validate_communication_event(cloned.solution, remapped)),
        "A copied event must address the copied device, its local address table and copied workflows.");
    const auto reject = [&](const CommunicationEventRule& rule, ErrorCode code) {
        const auto result = validate_communication_event(draft, rule);
        const auto* failure = std::get_if<Diagnostic>(&result);
        check(failure && failure->code == code && failure->location.resource == rule.device, "Expected a located event validation diagnostic.");
    };
    auto bad = draft.communication_events[0];
    auto broken_fields=draft.communication_events.back();
    auto& mappings=broken_fields.targets[0].fields;
    mappings.push_back(mappings.front()); reject(broken_fields,ErrorCode::DuplicateIdentity);
    mappings.pop_back(); mappings[0].field=key<FieldId>("unknown"); reject(broken_fields,ErrorCode::UnknownTarget);
    mappings[0].field=key<FieldId>("column.code"); reject(broken_fields,ErrorCode::TypeMismatch);
    bad.targets.push_back(bad.targets.front()); reject(bad, ErrorCode::DuplicateIdentity);
    bad.targets = {{flow_b, data}}; reject(bad, ErrorCode::TypeMismatch);
    bad.targets = {{flow_a}}; reject(bad, ErrorCode::MissingRequiredValue);
    bad.targets = {{no_input, data}}; reject(bad, ErrorCode::UnknownTarget);
    bad.targets.clear(); bad.reply.reset();
    check(std::holds_alternative<std::monostate>(validate_communication_event(draft, bad)),
        "An observation-only event may omit workflow targets and replies.");
    bad.reply = PlcEventReply{write, 1}; reject(bad, ErrorCode::ResourceKindMismatch);
    bad.reply = TcpEventReply{}; reject(bad, ErrorCode::ConstraintViolation);
    bad = draft.communication_events[2];
    bad.reply = PlcEventReply{read, 1}; reject(bad, ErrorCode::ResourceKindMismatch);
    bad.source = PlcPollEvent{uuid<PlcAddressId>('f')}; reject(bad, ErrorCode::ResourceNotFound);
    auto duplicate = draft;
    duplicate.communication_events.back().id = bad.id;
    check(std::get<Diagnostic>(validate_model_shape(duplicate)).code == ErrorCode::DuplicateIdentity,
        "A reused communication event identity must be rejected.");
    auto disabled_poll = rows;
    disabled_poll[0].poll_interval_ms.reset();
    disabled_poll[0].suppress_duplicates = false;
    std::get<DeviceResource>(draft.resources.back().location).configuration =
        take(communication_config("127.0.0.1", 2222, 1, CommunicationSettings{}, disabled_poll));
    reject(draft.communication_events[2], ErrorCode::InvalidResource);

    const auto original = nlohmann::json::parse(read_manifest(directory));
    auto dangling = original;
    dangling["communication_events"][0]["device"] = uuid<ResourceId>('f').to_string();
    { std::ofstream(directory / "solution.json", std::ios::binary | std::ios::trunc) << dangling.dump(); }
    const auto repairable = take(load_solution(directory, registry));
    check(std::ranges::any_of(repairable.diagnostics(), [](const Diagnostic& d) { return d.code == ErrorCode::ResourceNotFound; })
        && std::holds_alternative<Diagnostic>(save_solution(repairable, repairable.solution())),
        "A missing referenced device should remain visible for repair and never be silently resaved.");
    auto unknown = original;
    unknown["communication_events"][0]["future_action"] = "leave intact";
    { std::ofstream(directory / "solution.json", std::ios::binary | std::ios::trunc) << unknown.dump(); }
    const auto unsupported = take(load_solution(directory, registry));
    check(!unsupported.can_save() && std::holds_alternative<Diagnostic>(save_solution(unsupported, unsupported.solution())),
        "Unknown rule fields must block lossy writes.");
    auto bad_value = original;
    bad_value["communication_events"][2]["reply"]["value"] = 65536;
    { std::ofstream(directory / "solution.json", std::ios::binary | std::ios::trunc) << bad_value.dump(); }
    check(std::get<Diagnostic>(load_solution(directory, registry)).code == ErrorCode::ConstraintViolation,
        "An out-of-range PLC reply in the manifest must not wrap to zero.");
}

void communication_signal_roundtrip(const ToolRegistry& registry, const PackageDirectories& directories)
{
    const auto tcp = uuid<ResourceId>('1'), plc = uuid<ResourceId>('2'), camera = uuid<ResourceId>('3');
    const auto write = uuid<PlcAddressId>('a'), read = uuid<PlcAddressId>('b'), alias = uuid<PlcAddressId>('c'),
        separate = uuid<PlcAddressId>('d');
    const auto flow = uuid<WorkflowId>('5'), flow2 = uuid<WorkflowId>('6');
    const std::vector<PlcAddressItem> rows{{write, "灯", PlcFunction::WriteSingle, 9}, {read, "值", PlcFunction::ReadHolding, 8},
        {alias, "同一寄存器", PlcFunction::WriteSingle, 9}, {separate, "另一寄存器", PlcFunction::WriteSingle, 10}};
    Solution draft{uuid<SolutionId>(), "状态通知与心跳", 1, 1,
        {{flow, "检测", {key<SchemaId>("notify.inspect"), 1}}, {flow2, "测量", {key<SchemaId>("notify.measure"), 1}}},
        {{tcp, "TCP", ResourceKind::Device, DeviceResource{key<SchemaId>("visionpro.tcp"),
            take(communication_config("127.0.0.1", 1111, 1, CommunicationSettings{}, {}, {}, {}, TcpReceiveMode::ReadChunk))}},
         {plc, "PLC", ResourceKind::Device, DeviceResource{key<SchemaId>("visionpro.modbus.tcp"),
            take(communication_config("127.0.0.1", 2222, 1, CommunicationSettings{}, rows))}},
         {camera, "模拟相机", ResourceKind::Device, DeviceResource{key<SchemaId>("visionpro.camera.simulated"), take(camera_device_config("SIM-0001"))},4294967295u}}};
    const auto directory = directories.package(u8"状态通知与心跳");
    take(write_new_solution(directory, draft));
    const auto base = take(load_solution(directory, registry));
    check(base.solution().communication_signals.empty() && !nlohmann::json::parse(read_manifest(directory)).contains("communication_signals"),
        "Legacy manifests must keep their representation and must not opt in to notifications or heartbeat.");
    const auto id = [](char digit) { return uuid<CommunicationSignalId>(digit); };
    draft.communication_signals = {
        {id('1'), "已加载", true, tcp, SolutionLoadedSignal{1250}, TcpSignalPayload{{}, {}, {'\r', '\n'}}},
        {id('2'), "忙", true, tcp, WorkflowStateSignal{WorkflowSignalState::Busy, flow, 0}, TcpSignalPayload{{0xff}, {'|'}, {'\r', '\n'}}},
        {id('3'), "闲", true, tcp, WorkflowStateSignal{WorkflowSignalState::Idle, flow, 0}, TcpSignalPayload{{'I'}, {':'}}},
        {id('4'), "上线", false, tcp, CameraStateSignal{CameraSignalState::Connected, camera}, TcpSignalPayload{{'+'}}},
        {id('5'), "掉线", true, plc, CameraStateSignal{CameraSignalState::Disconnected, camera}, PlcSignalPayload{write, 65535}},
        {id('6'), "TCP心跳", true, tcp, HeartbeatSignal{}, TcpSignalPayload{{0}, {}, {}, std::vector<std::uint8_t>{0, 0xff}}},
        {id('7'), "PLC心跳", false, plc, HeartbeatSignal{40}, PlcSignalPayload{write, 0, 65535}},
        {id('9'), "单值心跳", true, plc, HeartbeatSignal{1000}, PlcSignalPayload{separate, 17}}};
    take(save_solution(base, draft));
    const auto loaded = take(load_solution(directory, registry));
    check(loaded.can_save() && loaded.diagnostics().empty() && loaded.solution().communication_signals == draft.communication_signals,
        "All six signal conditions, intervals, disabled signals, wire IDs, separators, terminators and alternating outputs must round trip.");
    const auto cloned = take(clone_solution(loaded.solution(), ExternalReferencePolicy::Reject));
    const auto& copied = cloned.solution.communication_signals;
    check(copied[1].id == cloned.identities.communication_signals.at(id('2')) && copied[1].id != id('2') &&
        copied[1].device == cloned.identities.resources.at(tcp) &&
        std::get<WorkflowStateSignal>(copied[1].source).workflow == cloned.identities.workflows.at(flow) &&
        std::get<WorkflowStateSignal>(copied[1].source).wire_id == 0 &&
        std::get<CameraStateSignal>(copied[3].source).camera == cloned.identities.resources.at(camera) &&
        take(resolve_camera_id(cloned.solution, cloned.identities.resources.at(camera))) == 4294967295u &&
        std::get<PlcSignalPayload>(copied[6].output).address == write &&
        std::holds_alternative<std::monostate>(validate_communication_signal(cloned.solution, copied[6])),
        "Copies must remap source, target and rule identities without changing the external numeric IDs or register selection.");
    const auto reject = [&](const CommunicationSignalRule& rule, ErrorCode code) {
        const auto checked = validate_communication_signal(draft, rule);
        const auto* d = std::get_if<Diagnostic>(&checked);
        check(d && d->code == code && d->location.resource == rule.device, rule.name + " expected " +
            std::string(error_code_name(code)) + ", got " + (d ? std::string(error_code_name(d->code)) + ": " + d->message : "success"));
    };
    auto bad = draft.communication_signals[6];
    bad.id = id('8'); reject(bad, ErrorCode::DuplicateIdentity);
    bad.output = PlcSignalPayload{alias, 9}; reject(bad, ErrorCode::DuplicateIdentity);
    bad.output = PlcSignalPayload{read, 9}; reject(bad, ErrorCode::ResourceKindMismatch);
    bad.output = PlcSignalPayload{uuid<PlcAddressId>('f'), 9}; reject(bad, ErrorCode::ResourceNotFound);
    bad = draft.communication_signals[5];
    bad.id = id('8'); reject(bad, ErrorCode::DuplicateIdentity);
    bad.id = id('6'); bad.source = HeartbeatSignal{0}; reject(bad, ErrorCode::ConstraintViolation);
    bad = draft.communication_signals[1];
    bad.source = WorkflowStateSignal{WorkflowSignalState::Busy, flow2, 0}; reject(bad, ErrorCode::DuplicateIdentity);
    bad.source = WorkflowStateSignal{WorkflowSignalState::Busy, flow, 123}; reject(bad, ErrorCode::DuplicateIdentity);
    bad.source = CameraStateSignal{CameraSignalState::Connected, tcp}; reject(bad, ErrorCode::InvalidResource);
    bad = draft.communication_signals[3];
    std::get<TcpSignalPayload>(bad.output).terminator = {'\n'}; reject(bad, ErrorCode::InvalidModel);
    bad = draft.communication_signals[0]; bad.output = TcpSignalPayload{{}, {}, {}}; reject(bad, ErrorCode::ConstraintViolation);
    bad.output = PlcSignalPayload{write, 1}; reject(bad, ErrorCode::ResourceKindMismatch);
    bad = draft.communication_signals[1]; bad.output = TcpSignalPayload{std::vector<std::uint8_t>(65535, 0)};
    check(std::holds_alternative<std::monostate>(validate_communication_signal(draft, bad)), "Payload plus ASCII ID at the byte limit should fit.");
    std::get<TcpSignalPayload>(bad.output).terminator = {'\n'}; reject(bad, ErrorCode::ConstraintViolation);
    bad = draft.communication_signals[3];
    bad.output = TcpSignalPayload{std::vector<std::uint8_t>(65526, 0)};
    take(validate_communication_signal(draft, bad));
    std::get<TcpSignalPayload>(bad.output).separator = {','}; reject(bad, ErrorCode::ConstraintViolation);
    const auto wire = nlohmann::json::parse(read_manifest(directory));
    check(wire.at("device_format_version") == 3 && wire.at("resources")[2].at("camera_id") == 4294967295u &&
        !wire.at("communication_signals")[3].at("source").contains("wire_id") &&
        !wire.at("communication_signals")[4].at("source").contains("wire_id"), "Camera numbers must be persisted only on cameras.");
    auto unknown = wire;
    unknown["communication_signals"][0]["source"]["unknown_option"] = true;
    { std::ofstream(directory / "solution.json", std::ios::binary | std::ios::trunc) << unknown.dump(); }
    const auto protected_doc = take(load_solution(directory, registry));
    check(!protected_doc.can_save() && std::holds_alternative<Diagnostic>(save_solution(protected_doc, protected_doc.solution())),
        "Unknown notification settings must block lossy writes.");
    auto bad_number = wire;
    bad_number["communication_signals"][6]["output"]["alternate"] = 65536;
    { std::ofstream(directory / "solution.json", std::ios::binary | std::ios::trunc) << bad_number.dump(); }
    check(std::get<Diagnostic>(load_solution(directory, registry)).code == ErrorCode::ConstraintViolation,
        "Overrange heartbeat values must not truncate.");
}

void camera_id_migration(const ToolRegistry& registry, const PackageDirectories& directories)
{
    const auto tcp = uuid<ResourceId>('1'), other = uuid<ResourceId>('2'), plc = uuid<ResourceId>('3');
    const auto a = uuid<ResourceId>('4'), b = uuid<ResourceId>('5'), c = uuid<ResourceId>('6');
    const auto write = uuid<PlcAddressId>();
    const auto camera = [&](ResourceId resource, std::string serial) {
        return ResourceDefinition{resource, serial, ResourceKind::Device, DeviceResource{key<SchemaId>("visionpro.camera.simulated"),
            take(camera_device_config(serial, 0, {}, CameraConnectionSettings{false, false}))}};
    };
    Solution draft{uuid<SolutionId>(), "camera numbers", 1, 1, {},
        {{tcp, "A", ResourceKind::Device, DeviceResource{key<SchemaId>("visionpro.tcp"),
            take(communication_config("127.0.0.1", 1111, 1, CommunicationSettings{}, {}, {}, {}, TcpReceiveMode::ReadChunk))}},
         {other, "B", ResourceKind::Device, DeviceResource{key<SchemaId>("visionpro.tcp"),
            take(communication_config("127.0.0.1", 1112, 1, CommunicationSettings{}, {}, {}, {}, TcpReceiveMode::ReadChunk))}},
         {plc, "PLC", ResourceKind::Device, DeviceResource{key<SchemaId>("visionpro.modbus.tcp"),
            take(communication_config("127.0.0.1", 2222, 1, CommunicationSettings{}, std::vector<PlcAddressItem>{{write, "lamp", PlcFunction::WriteSingle, 9}}))}},
         camera(c, "SIM-003"), camera(a, "SIM-001"), camera(b, "SIM-002")}};
    draft.communication_signals = {
        {uuid<CommunicationSignalId>('1'), "ON", false, tcp, CameraStateSignal{CameraSignalState::Connected, a}, TcpSignalPayload{{'+'}}},
        {uuid<CommunicationSignalId>('2'), "OFF", true, other, CameraStateSignal{CameraSignalState::Disconnected, a}, TcpSignalPayload{{'-'}}},
        {uuid<CommunicationSignalId>('3'), "ZERO", true, tcp, CameraStateSignal{CameraSignalState::Connected, b}, TcpSignalPayload{{'Z'}}},
        {uuid<CommunicationSignalId>('4'), "PLC", true, plc, CameraStateSignal{CameraSignalState::Disconnected, a}, PlcSignalPayload{write, 19}}};
    const auto directory = directories.package(u8"相机编号兼容");
    take(write_new_solution(directory, draft));
    const auto current = nlohmann::json::parse(read_manifest(directory));
    const auto write_manifest = [&](const auto& json) {
        std::ofstream(directory / "solution.json", std::ios::binary | std::ios::trunc) << json.dump();
    };
    auto legacy = current;
    legacy["device_format_version"] = 2;
    for (auto& row : legacy["resources"]) row.erase("camera_id");
    for (std::size_t i=0; i<4; ++i) legacy["communication_signals"][i]["source"]["wire_id"] = i<2 ? 4294967295u : 0u;
    for (const bool unmarked : {false, true}) {
        auto old = legacy;
        if (unmarked) old.erase("device_format_version");
        write_manifest(old);
        auto loaded = take(load_solution(directory, registry));
        const auto& model = loaded.solution();
        check(read_manifest(directory) == old.dump() && take(resolve_camera_id(model,a)) == 4294967295u &&
            take(resolve_camera_id(model,b)) == 0 && take(resolve_camera_id(model,c)) == 1,
            "Legacy IDs, disabled rules and PLC placeholders must migrate without overwriting the manifest.");
        check(take(allocate_camera_id(model, std::array<CameraId,2>{2,4})) == 3, "Reserved draft IDs were reused.");
        take(save_solution(loaded, model));
        auto reopened = take(load_solution(directory, registry));
        check(take(resolve_camera_id(reopened.solution(),a)) == 4294967295u && take(resolve_camera_id(reopened.solution(),b)) == 0 &&
            nlohmann::json::parse(read_manifest(directory))["device_format_version"] == 3, "Saved migration changed the wire number.");
    }
    auto reserve = legacy;
    reserve["communication_signals"][0]["source"]["wire_id"] = 1;
    reserve["communication_signals"][1]["source"]["wire_id"] = 1;
    write_manifest(reserve);
    auto after = take(load_solution(directory, registry)).solution();
    check(take(resolve_camera_id(after,c)) == 2, "An earlier unnumbered camera stole a later reserved wire ID.");
    after.resources.erase(after.resources.begin() + 3);
    std::ranges::reverse(after.resources);
    check(take(resolve_camera_id(after,a)) == 1 && take(resolve_camera_id(after,b)) == 0, "Reordering or deletion renumbered another camera.");
    const auto reject = [&](auto json, ErrorCode code, std::string_view detail) {
        write_manifest(json);
        auto loaded = load_solution(directory, registry);
        const auto* d = std::get_if<Diagnostic>(&loaded);
        check(d && d->code == code && d->message.find(detail) != std::string::npos &&
            read_manifest(directory) == json.dump(), "Bad camera identity must reject the load with precise diagnostics and preserve the file.");
    };
    auto conflict = legacy;
    conflict["communication_signals"][1]["source"]["wire_id"] = 5;
    reject(conflict, ErrorCode::DuplicateIdentity, "OFF");
    conflict = legacy;
    conflict["communication_signals"][2]["source"]["wire_id"] = 4294967295u;
    reject(conflict, ErrorCode::DuplicateIdentity, "ZERO");
    conflict.erase("device_format_version");
    conflict["resources"][5]["location"] = conflict["resources"][4]["location"];
    reject(conflict, ErrorCode::DuplicateIdentity, "ZERO");
    conflict = current;
    conflict["resources"][5]["camera_id"] = conflict["resources"][4]["camera_id"];
    reject(conflict, ErrorCode::DuplicateIdentity, "SIM-002");
    conflict = current;
    conflict["device_format_version"] = 4;
    reject(conflict, ErrorCode::UnsupportedSolutionFormat, "device_format_version");
    conflict = current;
    conflict["resources"][3].erase("camera_id");
    reject(conflict, ErrorCode::InvalidSolutionManifest, "camera_id");
    conflict = current;
    conflict["communication_signals"][0]["source"]["wire_id"] = 99;
    reject(conflict, ErrorCode::DuplicateIdentity, "99");
    conflict = current;
    conflict["resources"][0]["camera_id"] = 42;
    reject(conflict, ErrorCode::ResourceKindMismatch, "A");
}

void camera_controls_roundtrip(const ToolRegistry& registry, const PackageDirectories& directories)
{
    const CameraConnectionSettings connection{false, false, std::chrono::milliseconds{500}};
    const CameraAcquisitionSettings acquisition{CameraMode::Software, std::chrono::milliseconds{731}};
    const auto config = [&](const CameraBaseSettings& base) {
        return camera_device_config("SIM-001", 0, acquisition, connection, base);
    };
    CameraBaseSettings smart;
    smart.setup.width = 640;
    auto& profile = smart.setup.profile;
    profile.category = CameraCategory::Smart;
    profile.settings = {{"GammaEnable", false}};
    profile.favorites = {{"校准", {"GammaEnable"}}};
    auto& controls = profile.controls;
    controls.lines = {{"Line2", CameraLineMode::Strobe, CameraOutputSource::SoftwareTrigger, false},
                      {"Line0", CameraLineMode::Input}, {"OutputB", {}, CameraOutputSource::Off, true}};
    controls.active_high = false;
    controls.active_line = "Line0";
    controls.light = {false, CameraLightMode::Strobe, 0.0, 42.5, 1.25};
    CameraBaseSettings legacy;
    legacy.setup.profile.settings = {{"LineMode", std::string{"Strobe"}}, {"ActiveHigh", false}};
    const auto adapter = key<SchemaId>("visionpro.camera.simulated");
    Solution draft{uuid<SolutionId>(), "设备控制", 1, 1, {}, {
        {uuid<ResourceId>('1'), "智能相机", ResourceKind::Device, DeviceResource{adapter, take(config(smart))}},
        {uuid<ResourceId>('2'), "历史相机", ResourceKind::Device, DeviceResource{adapter,
            take(camera_device_config("SIM-002", 0, {}, connection, legacy))}}}};
    const auto directory = directories.package(u8"设备控制");
    take(write_new_solution(directory, draft));
    auto loaded = take(load_solution(directory, registry));
    take(save_solution(loaded, loaded.solution()));
    const auto reopened = take(load_solution(directory, registry));
    const auto& first = reopened.solution().resources.at(0);
    const auto& second = reopened.solution().resources.at(1);
    const auto& current = std::get<DeviceResource>(first.location).configuration;
    const auto& previous = std::get<DeviceResource>(second.location).configuration;
    const auto profile_id = key<FieldId>("profile");
    check(current.type().schema_version() == 8 && current.field(profile_id)->type().schema_version() == 2 &&
        take(camera_base_settings(first)) == smart && take(camera_connection_settings(first)) == connection &&
        take(camera_acquisition_settings(first)) == acquisition,
        "Camera controls must preserve per-line settings, explicit false/zero, global light and existing camera parameters.");
    check(previous.type().schema_version() == 7 && previous.field(profile_id)->type().schema_version() == 1 &&
        take(camera_base_settings(second)) == legacy && !previous.field(profile_id)->field(key<FieldId>("lines")),
        "A legacy setting without a line must keep its original value and schema without inventing a selector.");
    auto changed = first;
    const auto roundtrip = [&](const CameraBaseSettings& base) {
        std::get<DeviceResource>(changed.location).configuration = take(config(base));
        return take(camera_base_settings(changed)) == base;
    };
    CameraBaseSettings line;
    line.setup.profile.category = CameraCategory::Line;
    check(roundtrip(line), "Changing the camera category alone must persist.");
    line.setup.profile.controls.light = controls.light;
    check(roundtrip(line), "Switching away from Smart must preserve stored light settings.");
    CameraBaseSettings area;
    area.setup.profile.controls.active_high = true;
    area.setup.profile.controls.active_line = "InputA";
    check(roundtrip(area), "A line-bound polarity does not require changing the line mode or output source.");

    const auto reject = [&](auto mutate, const char* reason) {
        auto invalid = smart;
        mutate(invalid.setup.profile);
        check(std::holds_alternative<Diagnostic>(config(invalid)), reason);
    };
    reject([](auto& p) { p.controls.lines[1].id = "Line2"; }, "Duplicate camera lines must be rejected.");
    reject([](auto& p) { p.controls.lines[0].id = " "; }, "An empty selector is not a line identity.");
    reject([](auto& p) { p.controls.active_high.reset(); }, "A line alone cannot define active polarity.");
    reject([](auto& p) { p.controls.active_line.reset(); }, "Polarity without a target line must not be saved.");
    reject([](auto& p) { p.controls.light.duration_us = -1.0; }, "Negative light duration must be rejected.");
    reject([](auto& p) { p.controls.light.advance_us = std::numeric_limits<double>::infinity(); },
        "Nonfinite light timing must fail before numeric encoding.");
    reject([](auto& p) { p.settings.push_back({"LineTriggerSoftware", true}); }, "A pulse command cannot be persisted.");

    const auto manifest = read_manifest(directory);
    const auto replace = [](const ConfigValue& record, const FieldId& id, ConfigValue value) {
        auto fields = *record.fields();
        for (auto& field : fields) if (field.id == id) field.value = value;
        return take(ConfigValue::record(record.type(), fields));
    };
    auto broken = reopened.solution();
    const auto orphan = replace(*current.field(profile_id), key<FieldId>("active_line"), ConfigValue::none(DataType::string()));
    std::get<DeviceResource>(broken.resources.front().location).configuration = replace(current, profile_id, orphan);
    check(std::holds_alternative<Diagnostic>(save_solution(reopened, broken)) && read_manifest(directory) == manifest,
        "A malformed typed record must not overwrite a valid solution.");
    const auto payload = [](nlohmann::json& record, const char* name) -> nlohmann::json& {
        for (auto& field : record.at("value")) if (field.at("id") == name) return field.at("value").at("value");
        throw std::runtime_error("Camera fixture field missing.");
    };
    const auto corrupt = [&](auto mutate) {
        auto wire = nlohmann::json::parse(manifest);
        auto& device = wire["resources"][0]["location"]["configuration"];
        for (auto& field : device.at("value")) if (field.at("id") == "profile") mutate(field.at("value"));
        { std::ofstream(directory / "solution.json", std::ios::binary | std::ios::trunc) << wire.dump(); }
        const auto result = load_solution(directory, registry);
        const auto* error = std::get_if<Diagnostic>(&result);
        check(error && error->code == ErrorCode::ConstraintViolation && error->location.resource == first.id,
            "A malformed v8 camera record must fail to load with the affected resource identity.");
    };
    corrupt([&](auto& p) { payload(p, "active_line") = nullptr; });
    corrupt([&](auto& p) { payload(payload(p, "lines").at(1), "id") = "Line2"; });
    corrupt([&](auto& p) { payload(payload(p, "lines").at(0), "source").at("value") = "4294967297"; });
    corrupt([&](auto& p) { payload(p, "category") = "-1"; });
    auto future = nlohmann::json::parse(manifest);
    future["resources"][0]["location"]["configuration"]["type"]["version"] = 9;
    { std::ofstream(directory / "solution.json", std::ios::binary | std::ios::trunc) << future.dump(); }
    const auto result = load_solution(directory, registry);
    const auto* unsupported = std::get_if<Diagnostic>(&result);
    check(unsupported && unsupported->code == ErrorCode::IncompatibleSchemaVersion &&
        unsupported->location.resource == first.id, "Unrecognized camera device versions must not open as editable records.");
}

void frame_grabber_roundtrip(const ToolRegistry& registry, const PackageDirectories& directories)
{
    const auto directory = directories.package(u8"采集卡 混排");
    const auto external = (directory / u8"外部 相机.dcf").generic_u8string();
    const std::vector<FrameGrabberCamera> cards{
        {uuid<FrameGrabberCameraId>('4'), 1, "HKR 线阵", 0, ResourcePath{PathBase::SolutionDirectory, "参数/行 相机.HCF", {}},
            HkrConfig{4096, {}, true, HkrTriggerSource::Line3, HkrTriggerSelector::LineStart}},
        {uuid<FrameGrabberCameraId>('2'), 8, "Dalsa", 1, ResourcePath{PathBase::NamedRoot, "未安装.ccf", key<SchemaId>("station")},
            DalsaConfig{25}},
        {uuid<FrameGrabberCameraId>('3'), 2, "Matrox", 2, ResourcePath{PathBase::Absolute, {external.begin(), external.end()}, {}},
            MatroxConfig{12.75, 425.5, 0.0, MatroxGainMode::Off}},
        {uuid<FrameGrabberCameraId>('1'), 9, "HKR 未配置", 3, {}, HkrConfig{}}};
    for (const auto version : {1u, 2u}) {
        const auto package = directories.package(version == 1 ? u8"独立表单旧格式 1" : u8"独立表单旧格式 2");
        const Solution legacy{uuid<SolutionId>(), "无设备旧方案", version, 1, {}};
        take(write_new_solution(package, legacy));
        const auto source = take(load_solution(package, registry));
        check(source.solution().frame_grabber_cameras.empty() &&
            !nlohmann::json::parse(read_manifest(package)).contains("frame_grabber_cameras"),
            "An old solution acquired a frame-grabber section.");
        auto edited = source.solution();
        edited.frame_grabber_cameras = cards;
        take(save_solution(source, edited));
        const auto saved = take(load_solution(package, registry));
        const auto wire = nlohmann::json::parse(read_manifest(package));
        const auto& section = wire.at("frame_grabber_cameras");
        const auto& rows = section.at("items");
        check(saved.can_save() && !saved.offline_device_draft() && saved.solution().format_version == version &&
            saved.solution().frame_grabber_cameras == cards && saved.solution().resources.empty() &&
            !has_solution_devices(saved.solution()) && !wire.contains("device_format_version") &&
            section.at("version") == 1 && rows.size() == 4 && rows[0]["config"]["height"].is_null() &&
            rows[2]["config"]["gain"] == 0.0 && rows[3]["file"].is_null(),
            "Offline forms changed type, order, file reference, unset/zero fields or device migration state.");
        auto cleared = saved.solution();
        cleared.frame_grabber_cameras.clear();
        take(save_solution(saved, cleared));
        const auto clean = nlohmann::json::parse(read_manifest(package));
        check(!clean.contains("frame_grabber_cameras") && !clean.contains("device_format_version") &&
            take(load_solution(package, registry)).solution().frame_grabber_cameras.empty(),
            "Removing every form must remove the section without introducing a device marker.");
    }

    const auto camera = uuid<ResourceId>('8');
    Solution mixed{uuid<SolutionId>(), "混排设备", 2, 1, {}, {
        {camera, "全局相机", ResourceKind::Device, DeviceResource{key<SchemaId>("visionpro.camera.simulated"),
            take(camera_device_config("SIM-001", 0, {}, CameraConnectionSettings{false, false}))}, 77}}};
    mixed.frame_grabber_cameras = cards;
    ++mixed.frame_grabber_cameras[2].order;
    ++mixed.frame_grabber_cameras[3].order;
    take(write_new_solution(directory, mixed));
    const auto current = nlohmann::json::parse(read_manifest(directory));
    const auto initial = take(load_solution(directory, registry));
    const auto& model = initial.solution();
    check(model.frame_grabber_cameras == mixed.frame_grabber_cameras && model.resources.size() == 1 &&
        take(camera_id_catalog(model)).size() == 1 && take(resolve_camera_id(model, camera)) == 77 &&
        take(allocate_camera_id(model)) == 3 && current.at("device_format_version") == 3,
        "Mixed forms must reserve camera numbers without creating runtime camera resources.");
    auto reduced = model;
    reduced.frame_grabber_cameras.erase(reduced.frame_grabber_cameras.begin());
    for (auto& card : reduced.frame_grabber_cameras) --card.order;
    take(save_solution(initial, reduced));
    const auto removed = take(load_solution(directory, registry));
    check(take(resolve_camera_id(removed.solution(), camera)) == 77 &&
        removed.solution().frame_grabber_cameras == reduced.frame_grabber_cameras,
        "Removing an interleaved card changed the global camera number or other form data.");

    const auto write_manifest = [&](const nlohmann::json& wire) {
        std::ofstream(directory / "solution.json", std::ios::binary | std::ios::trunc) << wire.dump();
    };
    auto old = current;
    old["device_format_version"] = 2;
    old["resources"][0].erase("camera_id");
    write_manifest(old);
    const auto migrated = take(load_solution(directory, registry));
    check(take(resolve_camera_id(migrated.solution(), camera)) == 3 &&
        migrated.solution().frame_grabber_cameras == model.frame_grabber_cameras,
        "Legacy global camera numbering failed to reserve form IDs.");
    take(save_solution(migrated, migrated.solution()));
    const auto upgraded = nlohmann::json::parse(read_manifest(directory));
    check(upgraded.at("device_format_version") == 3 && upgraded["resources"][0]["camera_id"] == 3,
        "Saving a migrated global camera did not persist its non-conflicting number.");

    const auto reject = [&](auto mutate, ErrorCode code) {
        auto wire = current;
        mutate(wire.at("frame_grabber_cameras"));
        write_manifest(wire);
        const auto result = load_solution(directory, registry);
        const auto* failure = std::get_if<Diagnostic>(&result);
        if (!failure || failure->code != code) throw std::runtime_error(failure ? failure->message : "Invalid form accepted.");
        check(!failure->message.empty() && read_manifest(directory) == wire.dump(),
            "Rejected camera forms require a diagnostic and an unchanged manifest.");
    };
    reject([](auto& s) { s["version"] = 2; }, ErrorCode::UnsupportedSolutionFormat);
    reject([](auto& s) { s["items"][1]["type"] = "other"; }, ErrorCode::UnsupportedSolutionContent);
    reject([](auto& s) { s["items"][1]["id"] = s["items"][0]["id"]; }, ErrorCode::DuplicateIdentity);
    reject([](auto& s) { s["items"][1]["camera_id"] = 1; }, ErrorCode::DuplicateIdentity);
    reject([](auto& s) { s["items"][1]["camera_id"] = 77; }, ErrorCode::DuplicateIdentity);
    reject([](auto& s) { s["items"][1]["order"] = 0; }, ErrorCode::ConstraintViolation);
    reject([](auto& s) { s["items"][1]["file"]["path"] = "wrong.dcf"; }, ErrorCode::InvalidPath);
    reject([](auto& s) { s["items"][1]["file"]["path"] = "config/.ccf"; }, ErrorCode::InvalidPath);
    reject([](auto& s) { s["items"][0]["config"]["selector"] = "unknown"; }, ErrorCode::UnsupportedSolutionContent);
    reject([](auto& s) { s["items"][0]["config"]["width"] = 131073; }, ErrorCode::ConstraintViolation);
    reject([](auto& s) { s["items"][1]["config"]["buffer_count"] = 0; }, ErrorCode::ConstraintViolation);
    reject([](auto& s) { s["items"][2]["config"]["gain"] = -1.; }, ErrorCode::ConstraintViolation);
    auto extension = current;
    extension["frame_grabber_cameras"]["items"][0]["config"]["future_setting"] = true;
    write_manifest(extension);
    const auto protected_doc = take(load_solution(directory, registry));
    check(!protected_doc.can_save() && protected_doc.solution().frame_grabber_cameras == model.frame_grabber_cameras &&
        std::holds_alternative<Diagnostic>(save_solution(protected_doc, protected_doc.solution())) &&
        read_manifest(directory) == extension.dump(), "An unknown form member was silently discarded on save.");
}

void camera_route_roundtrip(const ToolRegistry& registry, const PackageDirectories& directories)
{
    const auto camera = uuid<ResourceId>('c'), other = uuid<ResourceId>('d');
    const auto pixel = key<CoordinateSystemId>("camera");
    const auto a = uuid<WorkflowId>('a'), b = uuid<WorkflowId>('b');
    const auto config = take(camera_device_config("SIM-001", 0, CameraAcquisitionSettings{CameraMode::Hardware, std::chrono::milliseconds{250}}));
    const auto flow = [&](WorkflowId id, const char* schema, const char* p) {
        const auto frame = key<InputId>(p), image = key<InputId>(std::string(p) + "_image");
        Workflow value{id, schema, {key<SchemaId>(schema), 1, {{frame, "帧号", DataType::integer()}, {image, "图像", DataType::image()}}}};
        value.trigger = WorkflowTrigger{TriggerMode::External, key<SchemaId>(std::string(schema) + ".trigger"), frame, 0,
            CameraTriggerBinding{camera, image, pixel, CameraMode::Single, 1000, true}};
        return value;
    };
    Solution draft{uuid<SolutionId>(), "硬触发分派", 1, 1,
        {flow(a, "route.first", "a"), flow(b, "route.second", "b")},
        {{camera, "触发相机", ResourceKind::Device, DeviceResource{key<SchemaId>("visionpro.camera.simulated"), config}}}};
    draft.coordinates = {{pixel, CoordinateKind::Image, MeasurementUnit::Pixel, {0, 0}, {1, 0}, {0, -1}, Handedness::LeftHanded}};
    const CameraTriggerRoute order{camera, {b, a}};
    draft.camera_trigger_routes = {order};
    const auto directory = directories.package(u8"硬触发分派");
    take(write_new_solution(directory, draft));
    auto legacy_manifest = nlohmann::json::parse(read_manifest(directory));
    legacy_manifest.erase("device_format_version");
    legacy_manifest.erase("camera_trigger_routes");
    auto& old_entry = legacy_manifest["workflows"][1]["trigger"]["camera"];
    old_entry.erase("settings_source");
    old_entry["mode"] = "hardware";
    old_entry["timeout_ms"] = 250;
    { std::ofstream(directory / "solution.json", std::ios::binary | std::ios::trunc) << legacy_manifest.dump(); }

    const auto legacy = take(load_solution(directory, registry));
    check(legacy.offline_device_draft() && legacy.solution().camera_trigger_routes.empty()
        && legacy.solution().workflows[1].trigger->camera->settings_from_device && read_manifest(directory)==legacy_manifest.dump(),
        "Equivalent acquisition settings should migrate in memory without a saved candidate order.");
    auto conflict = legacy.solution();
    auto& mismatch = *conflict.workflows[1].trigger->camera;
    mismatch.settings_from_device = false;
    mismatch.mode = CameraMode::Hardware;
    mismatch.timeout_ms = 251;
    const auto rejected = save_solution(legacy, conflict);
    check(std::get_if<Diagnostic>(&rejected) && std::get<Diagnostic>(rejected).code == ErrorCode::InvalidResource
        && read_manifest(directory) == legacy_manifest.dump(), "A real acquisition conflict must still protect the legacy file.");

    take(save_solution(legacy, legacy.solution()));
    const auto automatic = take(load_solution(directory, registry));
    auto execution = automatic.solution();
    take(derive_camera_triggers(execution, registry));
    check(!automatic.offline_device_draft() && automatic.solution().camera_trigger_routes.empty() &&
        execution.camera_trigger_routes == std::vector<CameraTriggerRoute>{{camera,{a,b}}},
        "A new save should derive the shared order without a persisted route.");
    auto confirmed = automatic.solution();
    confirmed.camera_trigger_routes = {order};
    take(validate_camera_trigger_route(confirmed, order));
    take(save_solution(automatic, confirmed));
    const auto loaded = take(load_solution(directory, registry));
    check(!loaded.offline_device_draft() && loaded.diagnostics().size()==1 &&
        loaded.diagnostics().front().severity==Severity::Warning && loaded.diagnostics().front().location.resource==camera &&
        loaded.solution().camera_trigger_routes == draft.camera_trigger_routes &&
        loaded.solution().workflows[0].trigger == draft.workflows[0].trigger && loaded.solution().workflows[1].trigger == draft.workflows[1].trigger,
        "Legacy B-before-A order must remain editable and report its changed execution priority.");
    const auto cloned = take(clone_solution(loaded.solution(), ExternalReferencePolicy::Reject));
    check(cloned.solution.camera_trigger_routes == std::vector<CameraTriggerRoute>{{cloned.identities.resources.at(camera),
        {cloned.identities.workflows.at(b), cloned.identities.workflows.at(a)}}}, "Copy lost the physical device, explicit priority or candidate remap.");
    const auto reject = [&](const Solution& candidate, const CameraTriggerRoute& route, ErrorCode code) {
        const auto checked = validate_camera_trigger_route(candidate, route);
        const auto* d = std::get_if<Diagnostic>(&checked);
        check(d && d->code == code, std::string{"Expected route diagnostic "} + std::string(error_code_name(code)));
    };
    reject(draft, {camera, {a, a}}, ErrorCode::DuplicateIdentity);
    reject(draft, {camera, {}}, ErrorCode::MissingRequiredValue);
    reject(draft, {camera, {uuid<WorkflowId>('f')}}, ErrorCode::UnknownTarget);
    auto invalid = draft;
    invalid.workflows[1].trigger->camera->device = other;
    reject(invalid, order, ErrorCode::InvalidResource);
    invalid = draft; invalid.workflows[1].trigger->camera->coordinate_frame = key<CoordinateSystemId>("other");
    reject(invalid, order, ErrorCode::CoordinateMismatch);
    invalid = draft;
    auto& local = *invalid.workflows[1].trigger->camera;
    local.settings_from_device = false;
    local.mode = CameraMode::Hardware;
    local.timeout_ms = 30;
    reject(invalid, order, ErrorCode::ConstraintViolation);
    invalid = draft;
    std::get<DeviceResource>(invalid.resources[0].location).configuration = take(camera_device_config("SIM-001", 0,
        CameraAcquisitionSettings{CameraMode::Software, std::chrono::milliseconds{250}}));
    reject(invalid, order, ErrorCode::ConstraintViolation);
    invalid = draft; invalid.camera_trigger_routes.push_back({camera, {a}});
    check(std::get<Diagnostic>(validate_model_shape(invalid)).code == ErrorCode::DuplicateIdentity,
        "A camera must not acquire two priority lists.");
}

void trigger_roundtrip(const ToolRegistry& registry, const PackageDirectories& directories)
{
    Solution draft{uuid<SolutionId>(), "受控源", 1, 1,
        {{uuid<WorkflowId>(), "帧号", {key<SchemaId>("station.inputs"), 1, {integer_input("frame", 1)}, {}, {}}}}};
    auto& flow = draft.workflows.front();
    flow.trigger = WorkflowTrigger{TriggerMode::External, key<SchemaId>("station.events"), flow.interface.inputs.front().id, 0};
    const auto directory = directories.package(u8"触发入口");
    take(write_new_solution(directory, draft));
    const auto external = take(load_solution(directory, registry));
    check(external.can_save() && external.solution().workflows.front().trigger == flow.trigger,
        "Reopening restores the external source, mode and public frame input.");
    flow.trigger->mode = TriggerMode::Continuous;
    flow.trigger->interval_ms = 25;
    take(save_solution(external, draft));
    const auto periodic = take(load_solution(directory, registry));
    const auto cloned = take(clone_solution(periodic.solution(), ExternalReferencePolicy::Preserve));
    check(periodic.can_save() && periodic.solution().workflows.front().trigger == flow.trigger &&
        cloned.solution.workflows.front().trigger == flow.trigger, "The continuous source and interval survive saving and copying.");
    auto unknown = read_manifest(directory);
    const auto token = unknown.find("\"continuous\"");
    check(token != std::string::npos, "The continuous mode has a stable wire name.");
    unknown.replace(token, std::string_view("\"continuous\"").size(), "\"future_mode\"");
    { std::ofstream out(directory / "solution.json", std::ios::binary | std::ios::trunc); out << unknown; }
    const auto refused = load_solution(directory, registry);
    const auto* failure = std::get_if<Diagnostic>(&refused);
    check(failure && failure->code == ErrorCode::UnsupportedSolutionContent && read_manifest(directory) == unknown,
        "Unknown trigger modes protect the manifest against reinterpretation or overwrite.");
}

void run_policy_roundtrip(const ToolRegistry& registry, const PackageDirectories& directories)
{
    Solution draft{uuid<SolutionId>(), "运行策略", 1, 1,
        {{uuid<WorkflowId>(), "手动", {key<SchemaId>("policy.manual"), 1}},
         {uuid<WorkflowId>('2'), "定时", {key<SchemaId>("policy.clock"), 1, {integer_input("frame", 1)}}}}};
    auto& manual = draft.workflows.front();
    auto& periodic = draft.workflows.back();
    manual.run_policy = {0, true, 0};
    periodic.trigger = WorkflowTrigger{TriggerMode::Continuous, key<SchemaId>("policy.events"), key<InputId>("frame"), 25};
    periodic.run_policy = {WorkflowRunPolicy::max_ms, false, 1};
    const auto directory = directories.package(u8"流程运行策略");
    take(write_new_solution(directory, draft));
    const auto loaded = take(load_solution(directory, registry));
    const auto& flows = loaded.solution().workflows;
    check(loaded.can_save() && flows.front().run_policy == manual.run_policy && !flows.front().trigger
        && flows.front().interface.inputs.empty() && flows.back().run_policy == periodic.run_policy
        && flows.back().trigger == periodic.trigger, "Workflow policies are independent of public inputs and trigger periods.");
    const auto cloned = take(clone_solution(loaded.solution(), ExternalReferencePolicy::Preserve));
    check(cloned.solution.workflows.front().run_policy == manual.run_policy
        && cloned.solution.workflows.back().run_policy == periodic.run_policy, "Independent copies preserve both policies.");
    const auto wire = nlohmann::json::parse(read_manifest(directory));
    check(wire.at("workflows").front().at("run_policy") == nlohmann::json{
        {"interval_ms", 0}, {"stop_on_ng", true}, {"timeout_ms", 0}}, "A non-default policy writes all three fields.");

    manual.run_policy = {};
    periodic.run_policy = {1, true, WorkflowRunPolicy::max_ms};
    take(save_solution(loaded, draft));
    const auto reopened = take(load_solution(directory, registry));
    const auto manifest = read_manifest(directory);
    const auto saved = nlohmann::json::parse(manifest);
    check(!saved.at("workflows").front().contains("run_policy") && reopened.solution().workflows.front().run_policy == WorkflowRunPolicy{}
        && reopened.solution().workflows.back().run_policy == periodic.run_policy,
        "Saving omits only default policies and preserves the maximum allowed timeout.");
    auto invalid = reopened.solution();
    invalid.workflows.front().run_policy.timeout_ms = WorkflowRunPolicy::max_ms + 1u;
    const auto refused = save_solution(reopened, invalid);
    const auto* issue = std::get_if<Diagnostic>(&refused);
    check(issue && issue->code == ErrorCode::ConstraintViolation && read_manifest(directory) == manifest,
        "Out-of-range workflow policies cannot replace a valid solution.");

    const auto write_policy = [&](const nlohmann::json& policy) {
        auto edited = saved;
        edited.at("workflows").back()["run_policy"] = policy;
        const auto bytes = edited.dump();
        std::ofstream(directory / solution_manifest_name, std::ios::binary | std::ios::trunc) << bytes;
        return bytes;
    };
    const auto rejected = [&](const nlohmann::json& policy, ErrorCode expected = ErrorCode::InvalidSolutionManifest) {
        const auto bytes = write_policy(policy);
        const auto result = load_solution(directory, registry);
        const auto* failure = std::get_if<Diagnostic>(&result);
        check(failure && failure->code == expected && failure->message.find("/workflows/1/run_policy") != std::string::npos
            && read_manifest(directory) == bytes, "Malformed workflow policies require a diagnostic at the bad field.");
    };
    rejected(nullptr);
    const auto policy = saved.at("workflows").back().at("run_policy");
    for (const auto* key : {"interval_ms", "stop_on_ng", "timeout_ms"}) {
        auto missing = policy;
        missing.erase(key);
        rejected(missing);
    }
    for (const auto* key : {"interval_ms", "timeout_ms"}) {
        auto broken = policy;
        broken[key] = -1;
        rejected(broken);
        broken[key] = 1.5;
        rejected(broken);
        broken[key] = "10";
        rejected(broken);
        broken[key] = WorkflowRunPolicy::max_ms + 1u;
        rejected(broken, ErrorCode::ConstraintViolation);
    }
    auto edited = policy;
    edited["stop_on_ng"] = 1;
    rejected(edited);
    edited = policy;
    edited["future_stop"] = true;
    const auto bytes = write_policy(edited);
    const auto future = take(load_solution(directory, registry));
    check(!future.can_save() && std::holds_alternative<Diagnostic>(save_solution(future, future.solution()))
        && read_manifest(directory) == bytes, "Unknown workflow policy options prevent a lossy save.");
}

void solution_graph_roundtrip(const Solution& original, const ToolRegistry& registry, const PackageDirectories& directories)
{
    auto draft = original;
    const auto source = draft.workflows.front().id;
    const auto target = uuid<WorkflowId>('2');
    const auto input = key<InputId>("count");
    const auto output = key<OutputId>("final");
    draft.workflows.push_back({target, "Receiver", {key<SchemaId>("roundtrip.receiver"), 1,
        {integer_input("count", 0)}}});
    draft.format_version = solution_graph_format_version;
    draft.graph = SolutionGraph{{source}, {{source, target, key<ControlOutputId>("finished")}}, {{source, output, target, input}}};
    take(validate_solution(draft, registry.descriptors()));
    const auto directory = directories.package(u8"方案编排");
    take(write_new_solution(directory, draft));
    const auto loaded = take(load_solution(directory, registry));
    check(loaded.can_save() && loaded.solution().format_version == 2 && loaded.solution().graph == draft.graph,
        "V2 graph entries, conditional control outlets and public port mappings round-trip.");
    const auto clone = take(clone_solution(loaded.solution(), ExternalReferencePolicy::Reject));
    const auto& ids = clone.identities.workflows;
    const SolutionGraph expected{{ids.at(source)}, {{ids.at(source), ids.at(target), key<ControlOutputId>("finished")}},
        {{ids.at(source), output, ids.at(target), input}}};
    check(clone.solution.graph == expected && ids.at(source) != source && ids.at(target) != target,
        "Independent copying remaps both endpoints and entries while retaining their public Schema member IDs.");
    take(validate_solution(clone.solution, registry.descriptors()));

    const auto package = directories.package(u8"编排内的单流程");
    take(export_subgraph_package(package, draft, target, {}, registry));
    const auto imported = take(import_subgraph_package(package, draft, {}, {}, registry));
    check(imported.solution.graph == draft.graph && imported.workflow != target,
        "Detaching a workflow exports its public definition. A new host controls its orchestration.");

    const auto upgrade_directory = directories.package(u8"从旧方案升级");
    Solution simple{original.id, "Host", solution_format_version, 1, {draft.workflows.back()}};
    take(write_new_solution(upgrade_directory, simple));
    const auto previous = take(load_solution(upgrade_directory, registry));
    simple.format_version = solution_graph_format_version;
    simple.graph = SolutionGraph{{target}, {}, {}};
    take(save_solution(previous, simple));
    const auto upgraded = take(load_solution(upgrade_directory, registry));
    check(upgraded.solution().format_version == 2 && upgraded.solution().graph == simple.graph
        && upgraded.solution().revision == previous.solution().revision + 1, "Explicit v1 to v2 upgrade commits in one save.");
    const auto invalid = [&](auto edit, ErrorCode expected_code) {
        auto changed = draft;
        edit(changed);
        const auto result = validate_solution(changed, registry.descriptors());
        const auto* failure = std::get_if<Diagnostic>(&result);
        check(failure && failure->code == expected_code && failure->location.solution == draft.id,
            "Invalid solution graphs must be diagnosed before execution.");
    };
    invalid([](auto& s) { s.format_version = 1; }, ErrorCode::UnsupportedSolutionFormat);
    invalid([](auto& s) { s.graph->bindings.push_back(s.graph->bindings.front()); }, ErrorCode::InvalidBinding);
    invalid([&](auto& s) { s.graph->links.push_back({target, source}); }, ErrorCode::ControlCycle);
    invalid([&](auto& s) { s.graph->links.clear(); s.graph->entries = {source, target}; }, ErrorCode::ControlOrderConflict);
    invalid([](auto& s) { s.graph->entries = {uuid<WorkflowId>('3')}; }, ErrorCode::UnknownTarget);
    invalid([](auto& s) { s.graph->bindings.front().output = key<OutputId>("private_child_result"); }, ErrorCode::UnknownTarget);
    invalid([](auto& s) { s.graph->links.front().output = key<ControlOutputId>("private_child_outlet"); }, ErrorCode::InvalidControlLink);
    invalid([](auto& s) { s.workflows.front().control_exports.clear(); }, ErrorCode::MissingRequiredValue);
    invalid([](auto& s) {
        auto& input_descriptor = s.workflows.back().interface.inputs.front();
        input_descriptor = {input_descriptor.id, "Text", DataType::string()};
    }, ErrorCode::TypeMismatch);
    invalid([](auto& s) {
        s.workflows.front().interface.outputs.front().semantics.unit = MeasurementUnit::Pixel;
        s.workflows.back().interface.inputs.front().semantics.unit = MeasurementUnit::Millimetre;
    }, ErrorCode::CoordinateMismatch);
    invalid([](auto& s) {
        auto& port = s.workflows.back().interface.inputs.front();
        port.required = true; port.default_value.reset();
        s.graph->bindings.clear();
    }, ErrorCode::MissingRequiredValue);
    auto disabled_target = draft;
    disabled_target.workflows.back().enabled = false;
    disabled_target.workflows.back().interface.inputs.front().required = true;
    disabled_target.workflows.back().interface.inputs.front().default_value.reset();
    disabled_target.graph->bindings.clear();
    take(validate_solution(disabled_target, registry.descriptors()));

    auto extended = read_manifest(directory);
    const auto position = extended.find('{', extended.find("\"graph\""));
    check(position != std::string::npos, "V2 encodes the solution graph as a named object.");
    extended.insert(position + 1, "\"unknown_dispatch_rule\":true,");
    { std::ofstream out(directory / "solution.json", std::ios::binary | std::ios::trunc); out << extended; }
    const auto unknown = take(load_solution(directory, registry));
    check(!unknown.can_save() && std::holds_alternative<Diagnostic>(save_solution(unknown, unknown.solution()))
        && read_manifest(directory) == extended, "Unrecognized solution graph fields protect the source from overwrite.");
}

void threshold_migration_roundtrip(const PackageDirectories& directories)
{
    const auto cutoff = key<ParameterId>("threshold");
    const auto method = key<ParameterId>("method");
    ParameterDescriptor threshold{cutoff, "Threshold", DataType::integer(), true};
    threshold.subscribable = true;
    threshold.binding.allowed_sources = {BindingSourceKind::Constant, BindingSourceKind::PublicInput};
    ParameterDescriptor selector{method, "Method", threshold_method_type(), true};
    selector.binding.time = BindingTime::SnapshotBuild;
    const auto mode = key<ParameterId>("mode");
    const auto mode_type = take(DataType::enumeration(key<SchemaId>("visionpro.image.threshold.mode"), 1,
        {{key<EnumMemberId>("Binary"), "Binary"}, {key<EnumMemberId>("BinaryInverse"), "Binary inverse"}}));
    ParameterDescriptor direction{mode, "Direction", mode_type, true};
    direction.binding.time = BindingTime::SnapshotBuild;
    ToolDescriptor tool{key<ToolTypeId>("visionpro.image.threshold"), "Threshold", threshold_config_version,
        {key<SchemaId>("visionpro.image.threshold"), threshold_config_version}, {selector, threshold, direction}};
    const std::array registrations{ToolRegistration{tool, {tool.schema.id, threshold_config_version, threshold_config_version, {}},
        std::make_shared<UnusedFactory>()}};
    const auto registry = take(ToolRegistry::create(registrations));
    const auto flow = uuid<WorkflowId>();
    const auto group = uuid<NodeId>('1');
    const auto child = uuid<NodeId>('2');
    const auto level = key<InputId>("level");
    const Node owner{group, "Group", GroupConfiguration{{key<SchemaId>("legacy.group"), 1,
        {integer_input("level", 127)}}, {child}}};
    const Node old{child, "Old threshold", ToolConfiguration{tool.id, 1}, {
        {cutoff, {ScopedInputReference{flow, group, level, {}}}},
        {mode, {take(ConfigValue::enumeration(mode_type, key<EnumMemberId>("BinaryInverse")))}}}};
    const auto width = key<ParameterId>("kernel_width"), height = key<ParameterId>("kernel_height");
    const auto x = key<ParameterId>("sauvola_width"), y = key<ParameterId>("sauvola_height");
    const ScopedInputReference window{flow, group, level, {}};
    Node v2{child, "Shared window", ToolConfiguration{tool.id, 2}, {
        {width, {window}}, {height, {ConfigValue::integer(17)}}}};
    take(migrate_threshold(v2));
    take(migrate_threshold(v2));
    const auto binding_at = [&](ParameterId id) -> const Binding& {
        const auto found = std::ranges::find(v2.bindings, BindingTarget{id}, &Binding::target);
        check(found != v2.bindings.end(), "Both independent window bindings exist.");
        return *found;
    };
    check(std::get<ToolConfiguration>(v2.configuration).config_version == threshold_config_version
        && v2.bindings.size() == 4 && std::get<ScopedInputReference>(binding_at(x).sources.at(0)) == window
        && std::get<ConfigValue>(binding_at(y).sources.at(0)).as_int64()
        && *std::get<ConfigValue>(binding_at(y).sources.at(0)).as_int64() == 17
        && std::get<ScopedInputReference>(binding_at(width).sources.at(0)) == window,
        "Migrating v2 preserves shared window values and live bindings once for both methods.");
    const Solution draft{uuid<SolutionId>(), "Old threshold", 1, 1, {{flow, "Flow", {key<SchemaId>("legacy.flow"), 1},
        {owner, old}, {}, {{group, child}}, {group}}}};
    auto invalid = draft;
    auto conflicting = old;
    conflicting.id = uuid<NodeId>('3');
    conflicting.bindings.push_back({method, {ConfigValue::integer(9)}});
    invalid.workflows.front().nodes.push_back(std::move(conflicting));
    const auto refused = migrate_thresholds(invalid);
    check(std::holds_alternative<Diagnostic>(refused) && std::get<Diagnostic>(refused).location.parameter == method
        && is_legacy_threshold(invalid.workflows.front().nodes[1]), "A malformed v1 binding leaves every node unmodified.");
    const auto shield = key<InputId>("shield_source");
    auto& malformed = invalid.workflows.front().nodes.back();
    malformed.bindings.back().target = shield;
    const auto bad_input = migrate_thresholds(invalid);
    const auto* diagnostic = std::get_if<Diagnostic>(&bad_input);
    check(diagnostic && diagnostic->code == ErrorCode::UnsupportedSolutionContent && diagnostic->location.solution == invalid.id
        && diagnostic->location.workflow == flow && diagnostic->location.node == malformed.id && diagnostic->location.tool == tool.id
        && diagnostic->location.input == shield && !diagnostic->location.parameter
        && is_legacy_threshold(malformed) && is_legacy_threshold(invalid.workflows.front().nodes[1])
        && invalid.workflows.front().nodes[1].bindings.size() == old.bindings.size()
        && malformed.bindings.back().target == BindingTarget{shield},
        "A v2-only input is diagnosed at the original v1 input without changing either node or discarding the binding.");

    // Produce real v1 manifests, including pre-upgrade subgraph files. Writers always emit the current form.
    const auto restore_old_wire = [](const fs::path& file, bool package) {
        nlohmann::json encoded;
        { std::ifstream input(file, std::ios::binary); input >> encoded; }
        auto& model = package ? encoded.at("model") : encoded;
        for (auto& node : model.at("workflows").at(0).at("nodes")) {
            auto& config = node.at("configuration");
            if (config.value("type", "") != "visionpro.image.threshold") { continue; }
            check(config.at("config_version") == threshold_config_version, "Writing a legacy threshold emits the current configuration.");
            config["config_version"] = 1;
            auto& bindings = node.at("bindings");
            const auto entry = std::find_if(bindings.begin(), bindings.end(), [](const nlohmann::json& binding) {
                return binding.at("target").at("id") == "method";
            });
            check(entry != bindings.end(), "The writer encodes the compatibility method.");
            bindings.erase(entry);
        }
        std::ofstream output(file, std::ios::binary | std::ios::trunc);
        output << encoded;
    };
    const auto check_node = [&](const Node& migrated, WorkflowId expected_flow, std::optional<NodeId> expected_group) {
        check(std::get<ToolConfiguration>(migrated.configuration).config_version == threshold_config_version && migrated.bindings.size() == 3,
            "Threshold migration is idempotent and preserves its old parameters.");
        const auto binding = [&](ParameterId id) -> const BindingSource& {
            const auto found = std::ranges::find(migrated.bindings, BindingTarget{id}, &Binding::target);
            check(found != migrated.bindings.end() && found->sources.size() == 1, "Expected migrated binding is present.");
            return found->sources.front();
        };
        check(std::get<ConfigValue>(binding(method)).as_enum()->text() == "Legacy"
            && std::get<ConfigValue>(binding(mode)).as_enum()->text() == "BinaryInverse"
            && std::get<ScopedInputReference>(binding(cutoff)) == ScopedInputReference{expected_flow, expected_group, level, {}},
            "The migrated cutoff is still a live input in its own scope and keeps its inverse direction.");
    };
    take(validate_solution(draft, registry.descriptors()));
    const auto directory = directories.package(u8"legacy threshold");
    take(write_new_solution(directory, draft));
    restore_old_wire(directory / solution_manifest_name, false);
    const auto loaded = take(load_solution(directory, registry));
    check(loaded.diagnostics().empty(), "A valid old threshold loads without editing diagnostics.");
    check_node(*find_node(loaded.solution().workflows.front(), child), flow, group);
    take(save_solution(loaded, loaded.solution()));
    const auto reopened = take(load_solution(directory, registry));
    check_node(*find_node(reopened.solution().workflows.front(), child), flow, group);

    for (const bool standalone_group : {false, true}) {
        const auto package = directories.package(standalone_group ? u8"legacy group" : u8"legacy workflow");
        take(export_subgraph_package(package, draft, flow, standalone_group ? std::optional{group} : std::nullopt, registry));
        restore_old_wire(package / subgraph_manifest_name, true);
        const auto imported = take(import_subgraph_package(package, reopened.solution(),
            standalone_group ? std::optional{flow} : std::nullopt, {}, registry));
        const auto* copy = find_workflow(imported.solution, imported.workflow);
        const auto new_child = std::ranges::find_if(copy->nodes, [&](const Node& node) {
            const auto* config = std::get_if<ToolConfiguration>(&node.configuration);
            return config && config->type == tool.id && node.id != child;
        });
        check(new_child != copy->nodes.end(), "Import retains the legacy threshold under a fresh node identity.");
        const auto parent = std::ranges::find(copy->containment, new_child->id, &Containment::child);
        check(parent != copy->containment.end(), "The copied threshold remains inside its Group.");
        check_node(*new_child, copy->id, parent->parent);
    }
}

void module_display_roundtrip(Solution draft, const ToolRegistry& registry, const PackageDirectories& directories)
{
    const auto directory = directories.package(u8"模块显示");
    const auto& flow = draft.workflows.front();
    auto& placement = draft.layouts.front().nodes.back();
    const IndexOutputReference input{flow.id, flow.nodes.front().id, key<OutputId>("total"), {}};
    const IndexOutputReference own{flow.id, placement.node, key<OutputId>("measurement"),
        {FieldSelection{key<FieldId>("items")}, ElementSelection{3}}};
    const IndexOutputReference label{flow.id, placement.node, SystemField::Judgement, {}};
    const DisplayItemStyle style{"#00CC00", "#CC0000", 65, 3, "#0000CC"};
    auto& display = placement.display;
    display.graphics.push_back({key<SchemaId>("custom.contours"), {false, style}});
    display.texts.push_back({key<SchemaId>("title"), {true, style}, "检测", 22, 0, 42, own, input, label, true});
    display.texts.push_back({key<SchemaId>("secondary"), {}, "附注 {本模块} {上游} {上游}"});
    display.texts.back().fields = {{"{本模块}", own}, {"{上游}", input}};
    display.upstream.push_back({input, key<SchemaId>("text"), false, style});
    take(write_new_solution(directory, draft));
    const auto manifest = read_manifest(directory);
    const auto json = nlohmann::json::parse(manifest);
    const auto& rows = json.at("layouts").at(0).at("nodes");
    check(!rows.front().contains("display") && rows.back().at("display").at("version") == 2,
        "Only configured modules write a version 2 display block.");
    const auto loaded = take(load_solution(directory, registry));
    check(loaded.can_save() && loaded.solution().layouts.front().nodes.back().display == display,
        "Custom layers, text sources, fixed selectors and upstream styles round-trip without a renderer.");
    const auto copy = take(clone_solution(loaded.solution(), ExternalReferencePolicy::Reject));
    const auto& copied = copy.solution.layouts.front().nodes.back().display;
    const auto copied_flow = copy.identities.workflows.at(flow.id);
    const auto remapped = [&](IndexOutputReference source) {
        source.workflow = copied_flow;
        source.node = copy.identities.nodes.at(source.node);
        return source;
    };
    const auto& title = copied.texts.front();
    check(title.text_x_source == remapped(own) && title.text_y_source == remapped(input)
        && title.caption_source == remapped(label) && copied.upstream.front().source == remapped(input),
        "Copy rebases every display source while retaining selector steps.");
    check(copied.texts.back().fields.at(0).source == remapped(own) && copied.texts.back().fields.at(1).source == remapped(input),
        "Mixed text templates rebase both local and upstream references on copy.");
    auto invalid = loaded.solution();
    invalid.layouts.front().nodes.back().display.texts.front().font_size = 513;
    const auto failed_save = save_solution(loaded, invalid);
    const auto* issue = std::get_if<Diagnostic>(&failed_save);
    check(issue && issue->code == ErrorCode::ConstraintViolation && read_manifest(directory) == manifest,
        "Display validation prevents an unreadable manifest replacing the existing solution.");

    const auto rejected = [&](auto change, ErrorCode code, std::string_view reason) {
        auto candidate = json;
        change(candidate.at("layouts").at(0).at("nodes").back());
        const auto bytes = candidate.dump();
        { std::ofstream out(directory / solution_manifest_name, std::ios::binary | std::ios::trunc); out << bytes; }
        const auto opened = load_solution(directory, registry);
        const auto* failure = std::get_if<Diagnostic>(&opened);
        check(failure && failure->code == code && read_manifest(directory) == bytes, reason);
    };
    for (const auto* legacy : {"threshold_display", "blob_display", "condition_display", "upstream_display"}) {
        rejected([&](auto& row) { row[legacy] = nullptr; }, ErrorCode::UnsupportedSolutionContent,
            "A legacy display field cannot be mixed with version 2.");
    }
    rejected([](auto& row) { row["display"]["version"] = 3; }, ErrorCode::UnsupportedSolutionContent,
        "Unknown display versions are rejected.");
    rejected([](auto& row) { row["display"]["texts"][0]["font_size"] = 513; }, ErrorCode::ConstraintViolation,
        "Loading enforces the same font size limit as saving.");
    rejected([](auto& row) { row["display"]["texts"][0]["text_x"] = 2147483648U; }, ErrorCode::ConstraintViolation,
        "An oversized coordinate cannot wrap into a negative display position.");
    rejected([](auto& row) { row["display"]["texts"][0]["text_y"] = -2147483649LL; }, ErrorCode::ConstraintViolation,
        "An undersized coordinate cannot wrap into a positive display position.");
    rejected([](auto& row) { row["display"]["texts"][0]["text_x"] = std::numeric_limits<std::uint64_t>::max(); },
        ErrorCode::ConstraintViolation, "Unsigned coordinates are range checked before signed conversion.");
    rejected([](auto& row) { row["display"]["texts"][0]["text_y"] = 1.5; }, ErrorCode::InvalidSolutionManifest,
        "A fractional coordinate is not an integer in the manifest.");
    rejected([](auto& row) { row["display"]["texts"][1]["fields"][0]["token"] = "{上游}"; }, ErrorCode::ConstraintViolation,
        "A placeholder cannot refer to two different fields.");
    rejected([](auto& row) { row["display"]["graphics"][0]["item"] = "title"; }, ErrorCode::DuplicateIdentity,
        "Loading rejects repeated local layer IDs.");
    rejected([](auto& row) { row["display"]["upstream"][0]["style"]["opacity"] = 101; }, ErrorCode::ConstraintViolation,
        "Upstream override opacity is validated on load.");
}

void roundtrip()
{
    auto tool = counter_tool();
    tool.inputs.front().binding.allow_dynamic_index = true;
    const auto factory = std::make_shared<UnusedFactory>();
    const std::array registrations{ToolRegistration{tool, {tool.schema.id, 4, 4, {}}, factory}};
    const auto registry = take(ToolRegistry::create(registrations));
    threshold_migration_roundtrip(PackageDirectories{});
    const auto original = configured_solution(tool);
    take(validate_solution(original, registry.descriptors()));

    const PackageDirectories directories;
    module_display_roundtrip(original, registry, directories);
    const auto first = directories.package(u8"第一份方案");
    const auto second = directories.package(u8"第二份方案");
    take(write_new_solution(first, original));
    const auto manifest = read_manifest(first);
    const auto loaded = take(load_solution(first, registry));
    check(loaded.can_save() && fs::equivalent(first, loaded.directory()),
        "A recognized manifest under a Unicode package directory remains saveable.");
    check(manifest.find("\"admission\"") == std::string::npos && loaded.solution().workflows.front().admission == WorkflowAdmission{},
        "A v1 workflow without admission settings retains one slot, no waiting and Busy on overflow.");
    check(!loaded.solution().workflows.front().trigger,
        "Loading a pre-trigger workflow leaves its entry manual.");
    check(manifest.find("\"run_policy\"") == std::string::npos && loaded.solution().workflows.front().run_policy == WorkflowRunPolicy{},
        "Older workflows retain the default cadence, NG handling and unlimited run duration.");
    check(!loaded.solution().graph && manifest.find("\"graph\"") == std::string::npos,
        "Older manifests retain their original format and do not acquire an implicit solution graph.");
    check(manifest.find("\"execution_policy\"") == std::string::npos
        && loaded.solution().workflows.front().nodes.front().execution_policy == NodeExecutionPolicy{},
        "Existing manifests keep disabled timeouts and retries and an absent recovery outlet.");
    check_relations(loaded.solution());
    check_values(loaded.solution(), original);
    check_state_projection(loaded.solution(), registry);
    take(write_new_solution(second, loaded, loaded.solution()));
    check(read_manifest(second) == manifest,
        "Writing the decoded package to a new destination produces identical manifest bytes.");
    const auto reopened = take(load_solution(second, registry));
    check(reopened.solution().variables.at(0).initial_value == ConfigValue::integer(lowest)
        && reopened.solution().variables.at(1).initial_value == ConfigValue::integer(highest) && factory->calls == 0,
        "Both Int64 boundaries reopen exactly and configuration handling leaves the tool factory unused.");
    loop_roundtrip(original, registry, directories);
    trigger_roundtrip(registry, directories);
    run_policy_roundtrip(registry, directories);
    camera_controls_roundtrip(registry, directories);
    frame_grabber_roundtrip(registry, directories);
    camera_route_roundtrip(registry, directories);
    communication_event_roundtrip(registry, directories);
    communication_signal_roundtrip(registry, directories);
    camera_id_migration(registry, directories);
    solution_graph_roundtrip(original, registry, directories);
    auto timed = original;
    auto& timed_node = timed.workflows.front().nodes.at(1);
    timed_node.execution_policy = {350, 0, key<ControlOutputId>("fault")};
    const auto policy_directory = directories.package(u8"超时策略");
    take(write_new_solution(policy_directory, timed));
    const auto recovered = take(load_solution(policy_directory, registry));
    check(recovered.can_save() && recovered.solution().workflows.front().nodes.at(1).execution_policy == timed_node.execution_policy,
        "A stateful tool keeps its timeout and recovery outlet across a package round trip.");
    auto future = read_manifest(policy_directory);
    const auto field = future.find("\"timeout_ms\"");
    check(field != std::string::npos, "Timeouts have a stable protocol field.");
    future.insert(field, "\"future_retry_rule\": true, ");
    { std::ofstream out(policy_directory / "solution.json", std::ios::binary | std::ios::trunc); out << future; }
    const auto protected_draft = take(load_solution(policy_directory, registry));
    check(!protected_draft.can_save() && std::holds_alternative<Diagnostic>(save_solution(protected_draft, protected_draft.solution()))
        && read_manifest(policy_directory) == future, "An unknown failure-policy member prevents a lossy resave.");
    auto admitting = original;
    const WorkflowAdmission limits{2, 1, AdmissionOverflow::Reject};
    admitting.workflows.front().admission = limits;
    const auto with_admission = directories.package(u8"流程重入");
    take(write_new_solution(with_admission, admitting));
    const auto configured = take(load_solution(with_admission, registry));
    const auto cloned = take(clone_solution(configured.solution(), ExternalReferencePolicy::Preserve));
    check(configured.can_save() && configured.solution().workflows.front().admission == limits &&
        cloned.solution.workflows.front().admission == limits, "Workflow admission settings survive save, reload and independent copy.");
    auto future_policy = read_manifest(with_admission);
    future_policy.replace(future_policy.find("\"reject\"", future_policy.find("\"admission\"")), 8, "\"future_overflow\"");
    { std::ofstream out(with_admission / "solution.json", std::ios::binary | std::ios::trunc); out << future_policy; }
    const auto refused_policy = load_solution(with_admission, registry);
    const auto* issue = std::get_if<Diagnostic>(&refused_policy);
    check(issue && issue->code == ErrorCode::UnsupportedSolutionContent && read_manifest(with_admission) == future_policy,
        "An unknown future workflow overflow response prevents interpretation and preserves the source file.");
    auto dynamic = original;
    auto& flow = dynamic.workflows.front();
    flow.interface.inputs.front().binding.allow_dynamic_index = true;
    const auto group = flow.nodes.front().id;
    const auto index = IndexOutputReference{flow.id, group, key<OutputId>("total"), {}};
    const GlobalReference selected{uuid<VariableId>('3'), 0, {DynamicElementSelection{index}}};
    flow.nodes.back().bindings.front().sources = {selected};
    const auto with_index = directories.package(u8"索引选择");
    take(write_new_solution(with_index, dynamic));
    const auto reloaded = take(load_solution(with_index, registry));
    const auto& reopened_flow = reloaded.solution().workflows.front();
    check(reloaded.can_save() && reopened_flow.interface.inputs.front().binding.allow_dynamic_index
        && !reopened.solution().workflows.front().interface.inputs.front().binding.allow_dynamic_index
        && std::get<GlobalReference>(reopened_flow.nodes.back().bindings.front().sources.front()) == selected,
        "Dynamic index opt-in and the index producer round-trip. An older v1 declaration retains the default policy.");
    const auto correct = read_manifest(with_index);
    auto newer = correct;
    newer.insert(newer.find("\"dynamic_element\"") + std::string("\"dynamic_element\"").size(), ",\"new_index_rule\":true");
    { std::ofstream out(with_index / "solution.json", std::ios::binary | std::ios::trunc); out << newer; }
    const auto unknown = take(load_solution(with_index, registry));
    check(!unknown.can_save() && std::holds_alternative<Diagnostic>(save_solution(unknown, unknown.solution()))
        && read_manifest(with_index) == newer, "An unrecognized dynamic index policy is retained and protected from overwrite.");
}

} // namespace

int main()
{
    try {
        roundtrip();
        std::cout << checks << " checks passed\n";
        return 0;
    } catch (const std::exception& failure) {
        std::cerr << "Failed after " << checks << " checks: " << failure.what() << '\n';
        return 1;
    }
}
