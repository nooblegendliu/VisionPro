#include "production_tool_catalog.hpp"
#include "../tools/image_fixtures.hpp"

#include <visionpro/core/id_factory.hpp>
#include <visionpro/core/schema_id_factory.hpp>
#include <visionpro/infrastructure/camera.hpp>
#include <visionpro/infrastructure/camera_trigger_route.hpp>
#include <visionpro/infrastructure/file_resources.hpp>
#include <visionpro/infrastructure/image_directory_trigger.hpp>
#include <visionpro/infrastructure/solution_file.hpp>
#include <visionpro/workflow/trigger_control.hpp>

#include <algorithm>
#include <array>
#include <fstream>
#include <iostream>
#include <stdexcept>

namespace {
using namespace visionpro::core;
using namespace visionpro::workflow;
using namespace visionpro::infrastructure;
using namespace std::chrono_literals;
namespace fs = std::filesystem;
using Clock = TriggerControl::Clock;

void check(bool pass, const char* why) { if (!pass) { throw std::runtime_error(why); } }
template<class T> T take(Result<T> result)
{
    if (const auto* failure = std::get_if<Diagnostic>(&result)) { throw std::runtime_error(failure->message); }
    return std::get<T>(std::move(result));
}
template<class Id> Id key(std::string_view id) { return take(SchemaIdFactory::parse<Id>(id)); }
template<class Id> Id fresh() { return take(IdFactory::generate<Id>()); }
Binding set(std::string_view id, ConfigValue value) { return {key<ParameterId>(id), {std::move(value)}}; }

struct Scratch {
    fs::path path = fs::temp_directory_path() / ("vp-image-entry-" + fresh<MessageId>().to_string());
    Scratch() { check(fs::create_directory(path), "Cannot create temporary image directory."); }
    ~Scratch() { std::error_code unused; fs::remove_all(path, unused); }
    void add(const char* name) const {
        const auto& bytes = visionpro::test_fixtures::png;
        std::ofstream file(path / name, std::ios::binary);
        file.write(reinterpret_cast<const char*>(bytes), sizeof(bytes));
        file.close();
        check(file.good(), "Cannot create test image.");
    }
};

Solution fixture()
{
    const Node node{fresh<NodeId>(), "Source", ToolConfiguration{key<ToolTypeId>("visionpro.image.source"), 1}, {}, {}};
    const Workflow flow{fresh<WorkflowId>(), "Input", {key<SchemaId>("source.test"), 1}, {node}, {}, {}, {node.id}, {}};
    return {fresh<SolutionId>(), "Image entry", 1, 1, {flow}, {}, {}, {},
        {{key<CoordinateSystemId>("sensor"), CoordinateKind::Image, MeasurementUnit::Pixel, {0,0}, {1,0}, {0,-1}, Handedness::LeftHanded}}};
}

NodeResult finish(RunSubmission submission)
{
    if (const auto* bad = std::get_if<RunRejected>(&submission)) { throw std::runtime_error(bad->diagnostic.message); }
    const auto& run = std::get<RunHandle>(submission);
    const auto terminal = take(run.wait(RunWaitTarget::Quiescence, Clock::now() + 5s));
    if (terminal.progress.status != ExecutionStatus::Succeeded && !terminal.progress.diagnostics.empty()) {
        throw std::runtime_error(terminal.progress.diagnostics.front().message);
    }
    check(terminal.outcome == RunWaitOutcome::Satisfied && terminal.progress.status == ExecutionStatus::Succeeded
        && terminal.progress.nodes.size() == 1 && terminal.progress.nodes.front().invocation,
        "Each accepted delivery must finish its one configured node.");
    return take(run.lookup(*terminal.progress.nodes.front().invocation)).value();
}

const DataValue& output(const NodeResult& result, std::string_view id)
{
    const auto* slot = result.output(key<OutputId>(id));
    check(slot && std::holds_alternative<DataValue>(slot->content), "Expected a produced image-source output.");
    return std::get<DataValue>(slot->content);
}

void rejected(const TriggerReceipt& receipt, ErrorCode code)
{
    const auto* error = std::get_if<RunRejected>(&receipt.submission);
    check(error && error->diagnostic.code == code, "Delivery must be rejected with its specific reason.");
}

void migrate_default_image_source_name(const ToolRegistry& registry)
{
    const Scratch scratch;
    scratch.add("first.png");
    auto model = fixture();
    auto& flow = model.workflows.front();
    auto& source = flow.nodes.front();
    source.name = "图像元";
    const auto id = source.id;
    const auto sequence = fresh<ResourceId>();
    const auto format = model.format_version;
    const auto config = std::get<ToolConfiguration>(source.configuration);
    model.resources.push_back({sequence, "图像元序列 · " + id.to_string(), ResourceKind::DirectorySequence,
        ImageSequenceResource{std::vector<ResourcePath>{{PathBase::SolutionDirectory, "first.png", {}}},
            SequenceSort::ExplicitOrder, SequenceAdvance::PerInvocation, SequenceRepeat::Loop, SequenceMissing::Fail,
            SequenceTrigger::Manual, 0}});
    source.resources = {{key<SchemaId>("sequence"), {sequence, ResourceKind::DirectorySequence, {}}}};
    source.bindings = {set("frame_origin", take(ConfigValue::point2d({model.coordinates.front().id, MeasurementUnit::Pixel, 0, 0})))};
    auto custom = source;
    custom.id = fresh<NodeId>();
    custom.name = "工位 A 的图像元";
    flow.nodes.push_back(custom);
    const auto other_id = fresh<NodeId>();
    const auto* formatter = registry.find_descriptor(key<ToolTypeId>("visionpro.logic.format"));
    check(formatter && formatter->config_version == 2, "Expected the current formatter in the production catalog.");
    flow.nodes.push_back({other_id, "图像元", ToolConfiguration{formatter->id, formatter->config_version}, {}, {}});
    take(write_new_solution(scratch.path, model));
    const auto loaded = take(load_solution(scratch.path, registry));
    const auto& migrated = loaded.solution().workflows.front();
    const auto* named = find_node(migrated, id);
    check(named && named->name == "图像源" && loaded.solution().format_version == format
        && std::get<ToolConfiguration>(named->configuration).type == config.type
        && std::get<ToolConfiguration>(named->configuration).config_version == config.config_version,
        "Loading a default source name must preserve node identity and configuration version.");
    check(find_node(migrated, custom.id)->name == custom.name && find_node(migrated, other_id)->name == "图像元",
        "Custom source names and unrelated nodes must survive a display-name upgrade.");
    check(loaded.solution().resources.empty() && named->resources.empty() && find_node(migrated, custom.id)->resources.empty(),
        "With embedding off the list must stay inactive even when the original path is readable.");
}

void switch_source_with_bound_consumer(const ToolRegistry& registry)
{
    const Scratch scratch;
    scratch.add("first.png");
    auto model = fixture();
    auto& flow = model.workflows.front();
    const auto source = flow.nodes.front().id;
    const auto consumer = fresh<NodeId>();
    const auto& tool = *registry.find_descriptor(key<ToolTypeId>("visionpro.image.source"));
    const auto kind = std::ranges::find(tool.parameters, key<ParameterId>("source_type"), &ParameterDescriptor::id);
    const auto source_type = [&](std::string_view name) {
        return set("source_type", take(ConfigValue::enumeration(kind->type, key<EnumMemberId>(name))));
    };
    const auto input = key<InputId>("image");
    const auto main = key<OutputId>("image");
    const auto coords = model.coordinates.front().id;
    const auto file = fresh<ResourceId>(), device = fresh<ResourceId>();
    model.resources = {{file, "Local PNG", ResourceKind::Image,
            ExternalFileResource{{PathBase::SolutionDirectory, "first.png", {}}, ResourceReadPolicy::PerInvocation}},
        {device, "Camera", ResourceKind::Device, DeviceResource{key<SchemaId>("visionpro.camera.simulated"),
            take(camera_device_config("SIM-001"))}}};
    flow.interface.inputs = {{input, "External frame", DataType::image(), true, {}, {}, {}, {MeasurementUnit::Pixel,{}}}};
    flow.nodes.push_back({consumer, "Bound consumer", ToolConfiguration{tool.id, 1},
        {source_type("SDK"), {input, {OutputReference{flow.id, source, main, {}}}}}, {}});
    flow.control_links.push_back({fresh<ControlLinkId>(), source, {}, consumer});
    const auto renderer = fresh<NodeId>();
    const auto& image_output = *registry.find_descriptor(key<ToolTypeId>("visionpro.image.output"));
    const auto pixels = std::ranges::find(image_output.parameters, key<ParameterId>("pixel_mode"), &ParameterDescriptor::id);
    flow.nodes.push_back({renderer, "Output image", ToolConfiguration{image_output.id, 1},
        {{input, {OutputReference{flow.id, source, main, {}}}},
         set("pixel_mode", take(ConfigValue::enumeration(pixels->type, key<EnumMemberId>("Mono8"))))}, {}});
    flow.control_links.push_back({fresh<ControlLinkId>(), consumer, {}, renderer});
    auto& producer = flow.nodes.front();
    producer.resources = {{key<SchemaId>("source"), {file, ResourceKind::Image, {}}},
        {key<SchemaId>("camera"), {device, ResourceKind::Device, {}}}};
    producer.bindings = {source_type("Local"), set("frame_origin", take(ConfigValue::point2d({coords, MeasurementUnit::Pixel, 0, 0}))),
        {input, {ScopedInputReference{flow.id, {}, input, {}}}}};
    const auto provider = take(FileResourceProvider::create(model, scratch.path));
    auto session = take(WorkflowSession::create(registry));
    auto active = take(session->activate(model, provider));
    const std::array sdk_pixels{std::byte{17}, std::byte{51}, std::byte{93}};
    ImageFrame external{take(ImageHandle::copy({3, 1, 3, {PixelDepth::UInt8, ChannelOrder::Mono}}, sdk_pixels, coords)), {}, {}};
    const std::vector<RunInput> inputs{{input, take(DataValue::image(external))}};
    for (const std::string_view mode : {"Local", "Camera", "SDK"}) {
        if (mode != "Local") {
            producer.bindings.front() = source_type(mode);
            active = take(session->publish(active, model, provider));
        }
        const auto request = take(RunRequest::create(active, WorkflowTarget{flow.id}, inputs,
            {TriggerKind::Manual, key<SchemaId>("test.source.switch")}));
        auto submitted = session->submit(request);
        if (const auto* error = std::get_if<RunRejected>(&submitted)) { throw std::runtime_error(error->diagnostic.message); }
        const auto& run = std::get<RunHandle>(submitted);
        const auto progress = take(run.wait(RunWaitTarget::Quiescence, Clock::now() + 5s)).progress;
        check(progress.status == ExecutionStatus::Succeeded && progress.nodes.size() == 3
            && progress.nodes[0].node == source && progress.nodes[1].node == consumer
            && progress.nodes[2].node == renderer && progress.nodes[0].invocation && progress.nodes[1].invocation
            && progress.nodes[2].invocation, "All three bound nodes must execute after a source switch.");
        const auto produced = take(run.lookup(*progress.nodes[0].invocation)).value();
        const auto consumed = take(run.lookup(*progress.nodes[1].invocation)).value();
        const auto& frame = *output(produced, "image").as_image();
        check(frame.image.shares_storage_with(output(consumed, "image").as_image()->image),
            "The original downstream binding must receive the producer's current image.");
        const auto rendered = take(run.lookup(*progress.nodes[2].invocation)).value();
        const auto& result = *output(rendered, "image").as_image();
        check(result.image.copy_pixels() == frame.image.copy_pixels() && result.frame == frame.frame
            && *output(rendered, "pixel_format").as_int64() == 17301505,
            "Image output publishes the selected local, simulated camera or SDK frame with its original provenance.");
        if (mode == "Local") {
            check(*output(produced, "file_name").as_string() == "first.png"
                && frame.image.copy_pixels() == std::vector{std::byte{0}, std::byte{128}, std::byte{129}, std::byte{255}},
                "Local must deliver the selected file.");
        } else if (mode == "Camera") {
            check(frame.frame && frame.frame->source == device && *output(produced, "serial").as_string() == "SIM-001",
                "Camera must deliver a physical acquisition from the selected simulator.");
        } else {
            check(frame.image.shares_storage_with(external.image), "SDK must deliver the frame supplied for this run.");
        }
    }
}

void implicit_sdk_input(const ToolRegistry& registry)
{
    auto draft = fixture();
    auto& flow = draft.workflows.front();
    auto& source = flow.nodes.front();
    const auto* tool = registry.find_descriptor(std::get<ToolConfiguration>(source.configuration).type);
    const auto kind = std::ranges::find(tool->parameters, key<ParameterId>("source_type"), &ParameterDescriptor::id);
    source.bindings.push_back(set("source_type", take(ConfigValue::enumeration(kind->type, key<EnumMemberId>("SDK")))));
    auto installed = draft;
    take(derive_camera_triggers(installed, registry));
    take(derive_camera_triggers(installed, registry));
    const auto& inputs = installed.workflows.front().interface.inputs;
    check(inputs.size() == 1 && inputs.front().required && inputs.front().type == DataType::image()
        && flow.interface.inputs.empty(), "SDK injection is idempotent and never edits the draft");
    std::shared_ptr<WorkflowSession> session = take(WorkflowSession::create(registry));
    const auto active = take(session->activate(installed));
    auto sdk = take(TriggerControl::start_sdk(session, active.identity(), flow.id, inputs.front().id, key<SchemaId>("sdk.host")));
    const std::array bytes{std::byte{77}};
    const auto frame = take(ImageHandle::copy({1,1,1,{PixelDepth::UInt8,ChannelOrder::Mono}},bytes,draft.coordinates.front().id));
    check(output(finish(sdk->sdk_frame(1, {frame, {}, {}}).submission), "image").as_image()->image.copy_pixels().front()
        == bytes[0], "Only the SDK supplied pixels reach the source");
    take(sdk->stop(TriggerStopMode::Drain, Clock::now() + 5s));
    auto nested = draft;
    auto& work = nested.workflows.front();
    const auto parent = fresh<NodeId>();
    work.nodes.push_back({parent, "Group", GroupConfiguration{{key<SchemaId>("test.sdk.group"),1}, {source.id}}});
    work.containment.push_back({parent,source.id});
    work.entries = {parent};
    take(derive_camera_triggers(nested, registry));
    const auto& projected = nested.workflows.front();
    check(projected.interface.inputs.size() == 1 &&
        std::get<GroupConfiguration>(projected.nodes.back().configuration).interface.inputs.size() == 1,
        "SDK nested input forwarded through the Group");
    take(take(WorkflowSession::create(registry))->activate(nested));
    source.bindings.clear();
    take(derive_camera_triggers(draft, registry));
    check(draft.workflows.front().interface.inputs.empty(), "Switching away cannot leave a derived SDK requirement");
}

void stored_images(const ToolRegistry& registry)
{
    Scratch scratch;
    scratch.add("first.png");
    const auto path = (scratch.path / "first.png").generic_u8string();
    const auto file = ResourcePath{PathBase::Absolute, {path.begin(), path.end()}, {}};
    auto model = fixture();
    auto& node = model.workflows.front().nodes.front();
    const auto id = fresh<ResourceId>();
    model.resources.push_back({id, "Input", ResourceKind::DirectorySequence,
        ImageSequenceResource{std::vector<ResourcePath>{file}, SequenceSort::ExplicitOrder, SequenceAdvance::PerInvocation,
            SequenceRepeat::Loop, SequenceMissing::Fail, SequenceTrigger::Manual, 0}});
    node.resources = {{key<SchemaId>("sequence"), {id,ResourceKind::DirectorySequence,{}}}};
    node.bindings = {set("frame_origin", take(ConfigValue::point2d({model.coordinates.front().id, MeasurementUnit::Pixel,0,0})))};
    const auto folder = scratch.path / "path-only";
    const auto saved = take(transfer_solution(folder, model, SolutionTransfer::SaveAs));
    check(saved.solution.resources.size() == 1 && fs::exists(scratch.path / "first.png"), "Saving preserves the live list");
    const auto reopened = take(reload_saved_solution(folder, saved.solution, registry));
    const auto& inactive = reopened.solution().workflows.front().nodes.front();
    const auto hint = std::ranges::find(inactive.bindings, BindingTarget{key<ParameterId>("import_paths")}, &Binding::target);
    check(reopened.solution().resources.empty() && inactive.resources.empty() && hint != inactive.bindings.end()
        && *std::get<ConfigValue>(hint->sources.front()).elements()->front().as_string() == file.path,
        "A path hint is not an executable input");
    auto& list = std::get<std::vector<ResourcePath>>(std::get<ImageSequenceResource>(model.resources.front().location).selection);
    node.bindings.push_back(set("embed_images", ConfigValue::boolean(true)));
    list.resize(121, file);
    check(std::holds_alternative<Diagnostic>(write_new_solution(scratch.path / "over", model)), "Reject 121, never truncate");
    list.pop_back();
    const auto packed = scratch.path / "stored";
    take(write_new_solution(packed, model));
    fs::rename(scratch.path / "first.png", scratch.path / "moved.png");
    const auto loaded = take(load_solution(packed, registry));
    check(std::get<ImageSequenceResource>(loaded.solution().resources.front().location).embedded_sha256.size() == 120,
        "Restore all 120 occurrences without original files");
    auto live = loaded.solution();
    live.workflows.front().nodes.front().bindings.at(1) = set("embed_images", ConfigValue::boolean(false));
    const auto off = take(save_solution(loaded, live));
    check(!off.solution.resources.empty() && take(load_solution(packed, registry)).solution().resources.empty(),
        "Turning embedding off takes effect at next open, not during save");
}

void sdk_delivery(const ToolRegistry& registry)
{
    auto model = fixture();
    auto& flow = model.workflows.front();
    auto& node = flow.nodes.front();
    const auto* tool = registry.find_descriptor(std::get<ToolConfiguration>(node.configuration).type);
    check(tool, "The production catalog must register the unified source.");
    const auto kind = std::ranges::find(tool->parameters, key<ParameterId>("source_type"), &ParameterDescriptor::id);
    node.bindings.push_back(set("source_type", take(ConfigValue::enumeration(kind->type, key<EnumMemberId>("SDK")))));
    const auto port = key<InputId>("pixels"), ticket = key<InputId>("ticket"), message = key<InputId>("command");
    flow.interface.inputs = {{port, "Pixels", DataType::image(), true, {}, {}, {}, {MeasurementUnit::Pixel,{}}},
        {ticket, "Ticket", DataType::integer()}, {message, "Command", DataType::string()}};
    node.bindings.push_back({key<InputId>("image"), {ScopedInputReference{flow.id, {}, port, {}}}});
    node.bindings.push_back(set("filter_enabled", ConfigValue::boolean(true)));
    node.bindings.push_back(set("trigger_text", take(ConfigValue::string("START"))));
    node.bindings.push_back({key<ParameterId>("message"), {ScopedInputReference{flow.id, {}, message, {}}},
        BindingCardinality::SingleSource, ConversionKind::WrapOptional});
    std::shared_ptr<WorkflowSession> session = take(WorkflowSession::create(registry));
    const auto active = take(session->activate(model));
    const auto sender = key<SchemaId>("sdk.sender");
    auto sdk = take(TriggerControl::start_sdk(session, active.identity(), flow.id, port, sender));
    const auto duplicate = TriggerControl::start_sdk(session, active.identity(), flow.id, port, sender);
    const auto* repeated = std::get_if<Diagnostic>(&duplicate);
    check(repeated && repeated->code == ErrorCode::DuplicateIdentity, "A sender cannot arm twice for the same live input.");
    auto observation = take(session->observe(10));
    std::array<std::byte,2> bytes{std::byte{7}, std::byte{11}};
    const auto capture = [&] {
        return ImageFrame{take(ImageHandle::copy({2,1,2,{PixelDepth::UInt8,ChannelOrder::Mono}}, bytes, model.coordinates.front().id)), {}, {}};
    };
    const auto first = capture();
    const std::array inputs{RunInput{ticket, DataValue::integer(65)}, RunInput{message, take(DataValue::string("START"))}};
    const std::array mismatch{inputs.front(), RunInput{message, take(DataValue::string("STOP"))}};
    rejected(sdk->sdk_frame(4, first), ErrorCode::MissingRequiredValue);
    rejected(sdk->sdk_frame(4, first, {}, mismatch), ErrorCode::InputUnavailable);
    check(!observation.wait(Clock::now()).event, "A rejected SDK command cannot publish a run or a frame.");
    const auto coordinates = model.coordinates.front().id;
    rejected(sdk->sdk_frame(4, {2,1,1,{PixelDepth::UInt8,ChannelOrder::Mono}}, bytes, coordinates, {}, {}, {}, inputs),
        ErrorCode::InvalidImage);
    std::array borrowed{std::byte{7}, std::byte{255}, std::byte{11}};
    const auto pending = sdk->sdk_frame(4, {1,2,2,{PixelDepth::UInt8,ChannelOrder::Mono}}, borrowed,
        coordinates, {}, {}, {}, inputs);
    borrowed.fill(std::byte{29});
    bytes.fill(std::byte{29});
    const auto result = finish(pending.submission);
    check(*output(result, "sn").as_int64() == 1, "Rejected inputs and filtered commands cannot consume the initial SN.");
    const auto& held = output(result, "image").as_image()->image;
    check(held.copy_pixels() == std::vector{std::byte{7}, std::byte{11}}, "Caller buffer reuse cannot change an accepted SDK frame.");
    rejected(sdk->sdk_frame(4, capture(), {}, inputs), ErrorCode::DuplicateIdentity);
    const auto second = finish(sdk->sdk_frame(8, capture(), {}, inputs).submission);
    check(output(second,"image").as_image()->image.copy_pixels() == std::vector{std::byte{29},std::byte{29}}
        && *output(second,"sn").as_int64() == *output(result,"sn").as_int64() + 1, "Only accepted deliveries advance the SDK node.");
    model.name = "Republished source";
    const auto published = take(session->publish(active, model, {}));
    rejected(sdk->sdk_frame(9, capture(), {}, inputs), ErrorCode::InvalidRunRequest);
    check(std::holds_alternative<Diagnostic>(TriggerControl::start_sdk(session, active.identity(), flow.id, port, sender)),
        "A new callback cannot be armed with a stale snapshot identity.");
    auto replacement = take(TriggerControl::start_sdk(session, published.identity(), flow.id, port, sender));
    finish(replacement->sdk_frame(1, capture(), {}, inputs).submission);
    check(take(replacement->stop(TriggerStopMode::Drain, Clock::now() + 5s)) == RunWaitOutcome::Satisfied,
        "Draining SDK callbacks must wait for physical completion.");
    rejected(replacement->sdk_frame(2, capture(), {}, inputs), ErrorCode::InvalidState);
    check(held.copy_pixels().front() == std::byte{7}, "Republishing and stopping keeps the first result readable.");
}

void continuous_sequence(const ToolRegistry& registry)
{
    const Scratch scratch;
    std::vector<ResourcePath> files;
    for (const char* name : {"A.png", "B.png", "C.png"}) {
        scratch.add(name);
        files.push_back({PathBase::SolutionDirectory, name, {}});
    }
    auto model = fixture();
    auto& flow = model.workflows.front();
    auto& node = flow.nodes.front();
    model.resources.push_back({fresh<ResourceId>(), "Sequence", ResourceKind::DirectorySequence,
        ImageSequenceResource{files, SequenceSort::ExplicitOrder, SequenceAdvance::PerInvocation,
            SequenceRepeat::Stop, SequenceMissing::Fail, SequenceTrigger::Manual, 0}});
    node.resources = {{key<SchemaId>("sequence"), {model.resources.front().id, ResourceKind::DirectorySequence, {}}}};
    node.bindings = {set("frame_origin", take(ConfigValue::point2d({model.coordinates.front().id, MeasurementUnit::Pixel,0,0}))),
        set("auto_next", ConfigValue::boolean(true)), set("stop_at_end", ConfigValue::boolean(true)),
        set("selected_only", ConfigValue::boolean(true)), set("selected_indices", take(ConfigValue::list(DataType::integer(),
            {ConfigValue::integer(0), ConfigValue::integer(2)})))};
    auto provider = take(FileResourceProvider::create(model, scratch.path));
    std::shared_ptr<WorkflowSession> session = take(WorkflowSession::create(registry));
    const auto active = take(session->activate(model, provider));
    const auto epoch = Clock::time_point{};
    auto ticks = take(TriggerControl::start_local(session, active.identity(), flow.id, 10, epoch));
    check(!ticks->tick(epoch + 9ms), "Local continuous acquisition must observe its interval.");
    const auto first = finish(ticks->tick(epoch + 10ms).value().submission);
    check(*output(first,"file_name").as_string() == "A.png", "Production starts with the first selected file.");
    const auto debug = [&] {
        auto request = take(RunRequest::create(active, NodeTarget{flow.id,node.id}, {}, {TriggerKind::Debug,key<SchemaId>("source.debug")},
            {}, DebugStatePolicy::IsolatedSession));
        return finish(session->submit(request));
    };
    const auto debug_a = debug(), debug_c = debug();
    check(*output(debug_a,"file_name").as_string() == "A.png" && *output(debug_c,"file_name").as_string() == "C.png"
        && *output(debug_a,"sn").as_int64() == *output(first,"sn").as_int64(), "Independent debugging has its own cursor and SN.");
    const auto last = finish(ticks->tick(epoch + 20ms).value().submission);
    check(*output(last,"file_name").as_string() == "C.png" && *output(last,"sn").as_int64() == *output(first,"sn").as_int64()+1,
        "Debugging must not consume the last production image.");
    check(!ticks->tick(epoch + 30ms) && !ticks->accepting(), "The local subscription closes only after publishing its last selected frame.");
    take(ticks->stop(TriggerStopMode::Drain, Clock::now() + 5s));
}

void directory_events(const ToolRegistry& registry)
{
    const Scratch scratch;
    scratch.add("A.png");
    auto model = fixture();
    auto& flow = model.workflows.front();
    const auto directory = scratch.path.generic_u8string();
    flow.nodes.front().bindings = {
        set("frame_origin", take(ConfigValue::point2d({model.coordinates.front().id, MeasurementUnit::Pixel, 0, 0}))),
        set("subscribe_folder", ConfigValue::boolean(true)), set("trigger_flow", ConfigValue::boolean(true)),
        set("folder_path", take(ConfigValue::string(std::string(directory.begin(), directory.end()))))};
    std::shared_ptr<WorkflowSession> session = take(WorkflowSession::create(registry));
    take(session->activate(model, take(FileResourceProvider::create(model, scratch.path))));
    const auto watch = take(ImageDirectoryTrigger::open(session, flow.id));
    check(!take(watch->poll()), "Arming a directory retains its initial contents as a baseline.");
    scratch.add("B.png");
    check(!take(watch->poll()), "An unstable new directory listing cannot start a run.");
    const auto change = finish(take(watch->poll()).value().submission);
    check(*output(change, "file_name").as_string() == "B.png", "A directory change delivers the new file, even when an older name sorts first.");
    check(!take(watch->poll()), "Repeated scans of the same file do not retransmit its image.");
    check(fs::remove(scratch.path / "B.png"), "Cannot remove the test input.");
    check(!take(watch->poll()), "A deletion batch also waits for a stable scan.");
    const auto deletion = finish(take(watch->poll()).value().submission);
    const auto* image = deletion.output(key<OutputId>("image"));
    check(image && !std::holds_alternative<DataValue>(image->content), "A deletion event must not republish the old file or fall back to A.");
    std::ofstream(scratch.path / "0.png", std::ios::binary).close();
    scratch.add("E.png");
    scratch.add("D.png");
    check(!take(watch->poll()), "Every new file must first stabilize");
    const auto first = finish(take(watch->poll()).value().submission);
    check(*output(first,"file_name").as_string() == "D.png", "An empty file cannot hold up ready members");
    scratch.add("F.png");
    const auto second = finish(take(watch->poll()).value().submission);
    check(*output(second,"file_name").as_string() == "E.png", "The remaining ready member is delivered before a new batch");
    const auto third = finish(take(watch->poll()).value().submission);
    check(*output(third,"file_name").as_string() == "F.png", "New files remain independently eligible");
    scratch.add("0.png");
    check(!take(watch->poll()), "The completed write must stabilize");
    const auto fourth = finish(take(watch->poll()).value().submission);
    check(*output(fourth,"file_name").as_string() == "0.png" && *output(fourth,"sn").as_int64() == 5
        && !take(watch->poll()), "The completed write is consumed once and deletion did not consume an SN");
    scratch.add("G.png");
    scratch.add("H.png");
    check(!take(watch->poll()), "A pending batch cannot run on its first scan");
    const auto head = finish(take(watch->poll()).value().submission);
    check(*output(head, "file_name").as_string() == "G.png", "The ready batch is sorted");
    scratch.add("H.png");
    fs::last_write_time(scratch.path / "H.png", fs::file_time_type::clock::now() + 3s);
    check(!take(watch->poll()), "A changed pending version cannot be dispatched without stabilizing");
    const auto updated = finish(take(watch->poll()).value().submission);
    check(*output(updated, "file_name").as_string() == "H.png" && *output(updated, "sn").as_int64() == 7
        && !take(watch->poll()), "Only the new version of the pending member may be delivered");
    take(watch->control()->stop(TriggerStopMode::Drain, Clock::now() + 5s));
    scratch.add("C.png");
    check(!take(watch->poll()) && !take(watch->poll()), "Changes after stop cannot trigger a new run.");
}
}

int main()
{
    try {
        const auto registry = take(visionpro::app::make_production_tool_registry());
        migrate_default_image_source_name(registry);
        switch_source_with_bound_consumer(registry);
        sdk_delivery(registry);
        implicit_sdk_input(registry);
        stored_images(registry);
        continuous_sequence(registry);
        directory_events(registry);
    } catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
}
