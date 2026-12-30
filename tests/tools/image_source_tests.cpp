#include "image_source.hpp"
#include "condition_detection.hpp"
#include "image_fixtures.hpp"
#include <visionpro/core/id_factory.hpp>
#include <visionpro/core/schema_id_factory.hpp>
#include <visionpro/core/shared_data.hpp>
#include <visionpro/infrastructure/camera.hpp>
#include <visionpro/infrastructure/device_migration.hpp>
#include <visionpro/infrastructure/file_resources.hpp>
#include <visionpro/infrastructure/solution_file.hpp>
#include <visionpro/workflow/workflow_session.hpp>
#include <visionpro/workflow/validation.hpp>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <source_location>
#include <stdexcept>

namespace {
using namespace visionpro::core;
using namespace visionpro::workflow;
using namespace visionpro::infrastructure;
using namespace std::chrono_literals;
namespace fs = std::filesystem;
template<class T> T take(Result<T> value) {
    if (auto* issue = std::get_if<Diagnostic>(&value)) { throw std::runtime_error(issue->message); }
    return std::get<T>(std::move(value));
}
template<class T> T key(std::string_view name) { return take(SchemaIdFactory::parse<T>(name)); }
template<class T> T fresh() { return take(IdFactory::generate<T>()); }
void check(bool passed, const char* label) { if (!passed) { throw std::runtime_error(label); } }

struct Fixture {
    const ToolRegistration tool = visionpro::tools::image_source_registration();
    const ToolRegistry registry = take(ToolRegistry::create(std::span{&tool, 1}));
    const CoordinateSystemId raw = key<CoordinateSystemId>("raw"), joined = key<CoordinateSystemId>("joined");
    const NodeId id = fresh<NodeId>();
    const WorkflowId fid = fresh<WorkflowId>();
    Node node{id, "Source", ToolConfiguration{tool.descriptor.id, 1}};
    Workflow flow{fid, "Acquire", {key<SchemaId>("test.flow"),1}, {}, {}, {}, {id}};
    std::vector<ResourceDefinition> resources;
    std::vector<GlobalVariableDefinition> variables;
    void set(std::string_view field, ConfigValue value) { node.bindings.push_back({key<ParameterId>(field), {std::move(value)}}); }
    void select(std::string_view field, std::string_view name) {
        const auto item = std::ranges::find(tool.descriptor.parameters, key<ParameterId>(field), &ParameterDescriptor::id);
        set(field, take(ConfigValue::enumeration(item->type, key<EnumMemberId>(name))));
    }
    void image_input() {
        auto input = tool.descriptor.inputs.front();
        input.binding = {};
        flow.interface.inputs.push_back(input);
        node.bindings.push_back({input.id, {ScopedInputReference{fid, {}, input.id, {}}}});
    }
    void coordinate(std::string_view field, CoordinateSystemId frame) {
        set(field, take(ConfigValue::point2d({frame, MeasurementUnit::Pixel, 0, 0})));
    }
    std::shared_ptr<WorkflowSession> activate(const ToolRegistry* available = nullptr, std::vector<Workflow> other_flows = {}) {
        const auto frame = [](CoordinateSystemId name) {
            return CoordinateFrameDefinition{name, CoordinateKind::Image, MeasurementUnit::Pixel, {0,0},{1,0},{0,-1},Handedness::LeftHanded};
        };
        flow.nodes.push_back(node);
        other_flows.push_back(flow);
        Solution solution{fresh<SolutionId>(), "Image source test", 1, 1, std::move(other_flows), resources, variables, {}, {frame(raw), frame(joined)}, {}};
        const auto provider = take(FileResourceProvider::create(solution, {}));
        auto session = take(WorkflowSession::create(available ? *available : registry, provider));
        take(session->activate(solution));
        return session;
    }
    NodeResult run(WorkflowSession& session, const std::vector<RunInput>& inputs = {},
        ExecutionStatus expected = ExecutionStatus::Succeeded,
        const std::source_location& caller = std::source_location::current()) const {
        auto request = take(RunRequest::create(*session.inspect().active, WorkflowTarget{fid}, inputs,
            {TriggerKind::Manual, key<SchemaId>("test")}));
        auto submitted = session.submit(request);
        if (const auto* bad = std::get_if<RunRejected>(&submitted)) { throw std::runtime_error(bad->diagnostic.message); }
        auto handle = std::get<RunHandle>(submitted);
        auto waited = take(handle.wait(RunWaitTarget::Quiescence, std::chrono::steady_clock::now() + 5s));
        if (waited.progress.status != expected) {
            std::string why = "Image source test at line " + std::to_string(caller.line()) + ", expected status " +
                std::to_string(static_cast<int>(expected)) + ", got " + std::to_string(static_cast<int>(waited.progress.status));
            for (const auto& diagnostic : waited.progress.diagnostics) why += "\n" + diagnostic.message;
            for (const auto& step : waited.progress.nodes) {
                for (const auto& attempt : step.attempts) {
                    for (const auto& diagnostic : attempt.diagnostics) why += "\n" + diagnostic.message;
                }
            }
            throw std::runtime_error(why);
        }
        return *take(handle.lookup(*waited.progress.nodes.front().invocation));
    }
};
const DataValue& output(const NodeResult& result, std::string_view name) {
    const auto* field = result.output(key<OutputId>(name));
    const auto* value = field ? std::get_if<DataValue>(&field->content) : nullptr;
    if (!value) { throw std::runtime_error("Expected a produced output: " + std::string(name)); }
    return *value;
}
bool absent(const NodeResult& result, std::string_view name) {
    return std::holds_alternative<NotProduced>(result.output(key<OutputId>(name))->content);
}
void source_contract() {
    Fixture f;
    const auto& desc = f.tool.descriptor;
    const auto flag = [&](std::string_view name) {
        const auto p = std::ranges::find(desc.parameters, key<ParameterId>(name), &ParameterDescriptor::id);
        check(p != desc.parameters.end() && p->default_value && p->default_value->as_bool(), "Missing Boolean default");
        return *p->default_value->as_bool();
    };
    check(flag("auto_next") && !flag("stop_at_end") && !flag("embed_images"), "New local sources wrap by default");
    std::size_t fields = 0;
    const auto expect = [&](std::string_view name, const DataType& type) {
        const auto field = std::ranges::find(desc.outputs, key<OutputId>(name), &OutputDescriptor::id);
        check(field != desc.outputs.end() && field->type == type, "Incorrect image result port or type");
        ++fields;
    };
    expect("elapsed_ms", DataType::real());
    for (const std::string name : {"image", "image_1", "image_2", "image_3", "gray_image"}) {
        expect(name, DataType::image());
        expect(name + "_width", DataType::integer());
        expect(name + "_height", DataType::integer());
        expect(name == "image" ? "pixel_format" : name + "_pixel_format", DataType::integer());
    }
    for (const auto name : {"file_path", "file_name"}) { expect(name, DataType::string()); }
    for (const auto name : {"sn", "camera_frame_number", "lost_packets", "lost_frames", "acquire_failures"}) {
        expect(name, DataType::integer());
    }
    check(fields == 28, "The user-facing result contract excludes diagnostic ports");
}

NodeId add_order_loop(Fixture& f);

void required_source_subscriptions() {
    for (const bool filter : {true, false}) {
        Fixture f;
        f.select("source_type", "SDK");
        f.image_input();
        if (filter) { f.set("filter_enabled", ConfigValue::boolean(true)); }
        else {
            f.set("stitch", ConfigValue::boolean(true));
            f.coordinate("stitch_origin", f.joined);
            f.set("clear_on_trigger", ConfigValue::boolean(true));
        }
        f.flow.nodes.push_back(f.node);
        Solution model{fresh<SolutionId>(), "Source subscriptions", 1, 1, {f.flow}, {}, {}, {},
            {{f.joined, CoordinateKind::Image, MeasurementUnit::Pixel, {0,0},{1,0},{0,-1},Handedness::LeftHanded}}};
        const auto result = validate_solution(model, f.registry.descriptors());
        const auto* issue = std::get_if<Diagnostic>(&result);
        check(issue && issue->location.parameter == key<ParameterId>(filter ? "message" : "clear_value"),
            "Active trigger controls must specify their subscription");
    }
}

void multiple_sources(bool nested) {
    Fixture f;
    f.select("source_type", "SDK");
    f.image_input();
    std::optional<NodeId> group;
    if (nested) {
        group = add_order_loop(f);
        f.flow.entries = {*group};
    }
    auto second = f.node;
    second.id = fresh<NodeId>();
    second.name = "Second";
    second.bindings.back().sources = {OutputReference{f.fid, f.id, key<OutputId>("image"), {}}};
    if (group) { f.flow.containment.push_back({*group, second.id}); }
    f.flow.nodes.push_back(second);
    f.flow.nodes.push_back(f.node);
    Solution model{fresh<SolutionId>(), "Sources", 1, 1, {f.flow}};
    auto& flow = model.workflows.front();
    auto& entries = nested ? std::get<GroupConfiguration>(flow.nodes.front().configuration).entries : flow.entries;
    const auto validate = [&] { return validate_solution(model, f.registry.descriptors()); };
    const auto missing = validate();
    const auto* d = std::get_if<Diagnostic>(&missing);
    check(d && d->code == ErrorCode::IncompleteExecutionScope && d->location.node == second.id,
        "Subscription alone cannot activate a second image source");
    entries.push_back(second.id);
    const auto index = take(validate());
    check(index.scopes.back().reachable.size() == 2 && index.scopes.back().data.size() == 1,
        "Two explicit sources share one scope, the subscription only orders their data");
    flow.nodes.back().bindings.back().sources = {OutputReference{f.fid, second.id, key<OutputId>("image"), {}}};
    const auto cycle = validate();
    check(std::holds_alternative<Diagnostic>(cycle) && std::get<Diagnostic>(cycle).code == ErrorCode::DependencyCycle,
        "Parallel sources cannot wait on each other");
}

struct DelayedRun {
    std::atomic<unsigned> calls{};
    bool close_first_branch{};
    std::promise<void> first_started, second_started, release;
    std::shared_future<void> proceed = release.get_future().share();
};
class Upstream final : public ToolInstance {
public:
    Upstream(const ToolExecutionConfiguration& configuration, std::shared_ptr<DelayedRun> gate)
        : ToolInstance(configuration), gate_(std::move(gate)) {}
private:
    Result<InvocationStart> begin(std::shared_ptr<const InvocationContext> context, InvocationCompletion) override {
        const bool first = gate_->calls.fetch_add(1) == 0;
        if (first) {
            gate_->first_started.set_value();
            if (gate_->proceed.wait_for(5s) != std::future_status::ready) {
                return Diagnostic{ErrorCode::SourceFailed, Severity::Error, {}, "Upstream test gate timed out."};
            }
        } else { gate_->second_started.set_value(); }
        ToolCompletion completed{context->data().identity,ToolCompletionStatus::Succeeded,ToolJudgement::NotEvaluated,{},{}};
        if (first && gate_->close_first_branch) { completed.flow = InvocationFlow::CloseBranch; }
        return InvocationStart{std::move(completed)};
    }
    std::shared_ptr<DelayedRun> gate_;
};
class UpstreamFactory final : public ToolInstanceFactory {
public:
    std::shared_ptr<DelayedRun> gate = std::make_shared<DelayedRun>();
    Result<std::shared_ptr<ToolInstance>> create(const ToolExecutionConfiguration& config) override {
        return std::shared_ptr<ToolInstance>{std::make_shared<Upstream>(config,gate)};
    }
};
NodeId add_order_loop(Fixture& f) {
    const auto loop = fresh<NodeId>();
    const auto port = [](std::string_view name, std::int64_t value) {
        return InputDescriptor{key<InputId>(name),std::string(name),DataType::integer(),false,ConfigValue::integer(value)};
    };
    const auto numbers = key<OutputId>("numbers");
    const auto image = key<InputId>("image");
    auto group_image = f.flow.interface.inputs.front();
    group_image.binding.allowed_sources = {BindingSourceKind::PublicInput};
    GroupConfiguration body{{key<SchemaId>("test.image.loop"),1,
        {port("start",0),port("end",2),port("index",0),group_image},
        {{numbers,"Numbers",DataType::list(DataType::integer())}},{}},{f.id},
        {{numbers,{f.fid,f.id,key<OutputId>("sn"),{}}}}, {}, LoopConfiguration{1,false,50,{{numbers,LoopExportMode::Collect}}}};
    f.node.bindings.back().sources = {ScopedInputReference{f.fid,loop,image,{}}};
    f.flow.nodes.push_back({loop,"Repeat acquisition",body,{{image,{ScopedInputReference{f.fid,{},image,{}}}}}});
    f.flow.containment.push_back({loop,f.id});
    return loop;
}
enum class FirstRun { Complete, Cancel, CloseBranch, Loop };
void ordered(Fixture& f, std::vector<RunInput> inputs, FirstRun first_action = FirstRun::Complete) {
    const auto factory = std::make_shared<UpstreamFactory>();
    factory->gate->close_first_branch = first_action == FirstRun::CloseBranch;
    const auto gate_id = fresh<NodeId>();
    const auto type = key<ToolTypeId>("test.upstream");
    const auto schema = key<SchemaId>("test.upstream");
    ToolDescriptor descriptor{type, "Upstream", 1, {schema,1,{}}, {},{},{},{},{},{},{},{},{},{}};
    const auto registry = take(ToolRegistry::create(std::array{ToolRegistration{descriptor,{schema,1,1,{}},factory},f.tool}));
    auto unrelated = f.flow;
    unrelated.id = fresh<WorkflowId>();
    auto other_source = f.node;
    other_source.id = fresh<NodeId>();
    for (auto& binding : other_source.bindings) {
        for (auto& source : binding.sources) {
            if (auto* port = std::get_if<ScopedInputReference>(&source)) { port->workflow = unrelated.id; }
        }
    }
    unrelated.nodes = {other_source};
    unrelated.entries = {other_source.id};
    const auto mapped_sn = fresh<VariableId>(), mapped_width = fresh<VariableId>();
    if (first_action != FirstRun::Loop) {
        f.variables.push_back({mapped_sn,"Last SN",DataType::integer(),ConfigValue::integer(0)});
        f.flow.local_variables.push_back({mapped_width,"Width",DataType::integer(),ConfigValue::integer(0)});
        f.node.result_variables = {{key<OutputId>("sn"),VariableScope::Global,mapped_sn},
                                   {key<OutputId>("image_width"),VariableScope::Local,mapped_width}};
    }
    const auto target = first_action == FirstRun::Loop ? add_order_loop(f) : f.id;
    f.flow.nodes.push_back({gate_id,"Delay",ToolConfiguration{type,1}});
    f.flow.control_links.push_back({fresh<ControlLinkId>(),gate_id,{},target});
    f.flow.entries = {gate_id};
    f.flow.admission.max_in_flight = 3;
    auto session = f.activate(&registry,{unrelated});
    const auto snapshot = *session->inspect().active;
    const auto submit = [&](RunTarget target, std::optional<DebugStatePolicy> debug = {}) {
        auto request = take(RunRequest::create(snapshot,target,inputs,
            {debug ? TriggerKind::Debug : TriggerKind::Manual,key<SchemaId>("test")},{},debug));
        auto submitted = session->submit(request);
        if (auto* reason = std::get_if<RunRejected>(&submitted)) { throw std::runtime_error(reason->diagnostic.message); }
        check(std::holds_alternative<RunHandle>(submitted), "Concurrent run was admitted");
        return std::get<RunHandle>(std::move(submitted));
    };
    const auto result = [](RunHandle handle, NodeId node) {
        const auto waited = take(handle.wait(RunWaitTarget::Quiescence,std::chrono::steady_clock::now()+2s));
        check(waited.outcome == RunWaitOutcome::Satisfied && waited.progress.status == ExecutionStatus::Succeeded,
            "The independent or ordered run completed before its deadline");
        const auto progress = std::ranges::find(waited.progress.nodes,node,&RunNodeProgress::node);
        return *take(handle.lookup(*progress->invocation));
    };
    const auto first = submit(WorkflowTarget{f.fid});
    check(factory->gate->first_started.get_future().wait_for(2s) == std::future_status::ready, "Earlier run reached upstream gate");
    const auto second = submit(WorkflowTarget{f.fid});
    check(factory->gate->second_started.get_future().wait_for(2s) == std::future_status::ready, "Later run overtook upstream");
    const auto independent = result(submit(WorkflowTarget{unrelated.id}),other_source.id);
    const auto isolated = result(submit(NodeTarget{f.fid,f.id},DebugStatePolicy::Isolated),f.id);
    check(*output(independent,"sn").as_int64() == 1 && *output(isolated,"sn").as_int64() == 1,
        "Another node and an isolated state generation progress while the production source is waiting");
    check(take(second.wait(RunWaitTarget::Completion,std::chrono::steady_clock::now()+50ms)).outcome == RunWaitOutcome::DeadlineExpired,
        "A later run may finish upstream first but cannot publish this image source out of admission order");
    if (first_action == FirstRun::Cancel) { (void)take(first.cancel()); }
    factory->gate->release.set_value();
    if (first_action == FirstRun::Loop) {
        const auto first_loop = result(first,target), second_loop = result(second,target);
        const auto expected = [](std::int64_t n) { return take(DataValue::list(DataType::integer(),{DataValue::integer(n),DataValue::integer(n+1)})); };
        check(output(first_loop,"numbers") == expected(1) && output(second_loop,"numbers") == expected(3),
            "A loop retains its turn through its last iteration and the next run starts with SN 3");
        return;
    }
    if (first_action != FirstRun::Complete) {
        const auto stopped = take(first.wait(RunWaitTarget::Quiescence,std::chrono::steady_clock::now()+2s));
        const auto expected = first_action == FirstRun::Cancel ? ExecutionStatus::Cancelled : ExecutionStatus::Succeeded;
        check(stopped.outcome == RunWaitOutcome::Satisfied && stopped.progress.status == expected,
            "The earlier cancelled or skipped call terminates");
        const auto next = result(second,f.id);
        check(*output(next,"sn").as_int64() == 1,"The next admission proceeds after a skipped or cancelled source, without a gap");
        check(take(take(session->shared_preview())->read(mapped_sn)).revision == 1 && stopped.progress.local_variables.front().revision == 0,
            "Cancelled or skipped runs commit neither local nor global mappings");
        return;
    }
    const auto a = result(first,f.id), b = result(second,f.id);
    check(*output(a,"sn").as_int64() == 1 && *output(b,"sn").as_int64() == 2,"Image SN follows admission order");
    check(take(take(session->shared_preview())->read(mapped_sn)).revision == 2
        && take(first.inspect()).local_variables.front().revision == 1 && take(second.inspect()).local_variables.front().revision == 1,
        "Concurrent runs retain independent local revisions while global revisions advance once per accepted image");
    if (inputs.empty()) {
        check(*output(a,"file_name").as_string() == "a.bmp" && *output(b,"file_name").as_string() == "b.png",
            "File sequence cursor follows the same admission order as SN");
    }
}
void sdk_order() {
    for (const auto outcome : {FirstRun::Complete,FirstRun::Cancel,FirstRun::CloseBranch,FirstRun::Loop}) {
        Fixture f;
        f.select("source_type","SDK"); f.image_input();
        std::array pixel{std::byte{1}};
        auto image = take(ImageHandle::copy({1,1,1,{PixelDepth::UInt8,ChannelOrder::Mono}},pixel,f.raw));
        ordered(f,{{key<InputId>("image"),take(DataValue::image({image,{},{}}))}},outcome);
    }
}
RunProgress mapped_run(WorkflowSession& session, const Fixture& f, const DataValue& image, bool debug = false) {
    const RunTarget target = debug ? RunTarget{NodeTarget{f.fid,f.id}} : RunTarget{WorkflowTarget{f.fid}};
    const auto request = take(RunRequest::create(*session.inspect().active,target,{{key<InputId>("image"),image}},
        {debug ? TriggerKind::Debug : TriggerKind::Manual,key<SchemaId>("test")}));
    auto submitted = session.submit(request);
    if (const auto* bad = std::get_if<RunRejected>(&submitted)) { throw std::runtime_error(bad->diagnostic.message); }
    auto result = take(std::get<RunHandle>(submitted).wait(RunWaitTarget::Quiescence,std::chrono::steady_clock::now()+5s));
    if (result.progress.status != ExecutionStatus::Succeeded && !result.progress.diagnostics.empty()) {
        throw std::runtime_error(result.progress.diagnostics.front().message);
    }
    check(result.progress.status == ExecutionStatus::Succeeded,"Result variable run completed");
    return std::move(result.progress);
}
Solution saved_variables(const Fixture& f, const WorkflowSession& session) {
    const auto directory = fs::temp_directory_path() / ("vp-result-bindings-" + fresh<MessageId>().to_string());
    struct Cleanup { fs::path path; ~Cleanup() { std::error_code io; fs::remove_all(path,io); } } cleanup{directory};
    take(write_new_solution(directory,session.inspect().active->solution()));
    const auto loaded = take(load_solution(directory,f.registry));
    check(loaded.can_save(),"Reloaded variable declarations and mappings validate");
    return loaded.solution();
}
void result_variables() {
    Fixture f;
    f.select("source_type","Camera"); f.select("camera_input","Delivered"); f.image_input();
    const auto pixels = fresh<VariableId>(), serial = fresh<VariableId>(), elapsed = fresh<VariableId>();
    const auto sn = fresh<VariableId>(), message = fresh<VariableId>();
    const auto optional_image = DataType::optional(DataType::image());
    const auto optional_text = DataType::optional(DataType::string());
    f.variables = {{pixels,"Picture",optional_image,ConfigValue::none(DataType::image())},
        {serial,"Camera",DataType::string(),take(ConfigValue::string(""))},{elapsed,"Elapsed",DataType::real(),take(ConfigValue::real(0))}};
    f.flow.local_variables = {{sn,"SN",DataType::integer(),ConfigValue::integer(-1)},
        {message,"Clock",optional_text,ConfigValue::none(DataType::string())}};
    f.node.result_variables = {{key<OutputId>("image"),VariableScope::Global,pixels},{key<OutputId>("serial"),VariableScope::Global,serial},
        {key<OutputId>("elapsed_ms"),VariableScope::Global,elapsed},{key<OutputId>("sn"),VariableScope::Local,sn},
        {key<OutputId>("timestamp_source"),VariableScope::Local,message}};
    auto reader = f.node;
    reader.id = fresh<NodeId>();
    reader.result_variables.clear();
    const auto received = fresh<VariableId>();
    const auto reader_time = fresh<VariableId>();
    f.flow.local_variables.push_back({received,"Read back",DataType::integer(),ConfigValue::integer(-1)});
    f.flow.local_variables.push_back({reader_time,"Read time",DataType::real(),take(ConfigValue::real(0))});
    reader.result_variables.push_back({key<OutputId>("sn"),VariableScope::Local,received});
    reader.result_variables.push_back({key<OutputId>("elapsed_ms"),VariableScope::Local,reader_time});
    reader.bindings.push_back({key<ParameterId>("filter_enabled"),{ConfigValue::boolean(true)}});
    reader.bindings.push_back({key<ParameterId>("trigger_text"),{take(ConfigValue::string("device"))}});
    reader.bindings.push_back({key<ParameterId>("message"),{GlobalReference{message,{},{}}}});
    f.flow.nodes.push_back(reader);
    f.flow.control_links.push_back({fresh<ControlLinkId>(),f.id,{},reader.id});
    auto session = f.activate();
    const std::array sample{std::byte{23}};
    const auto camera = fresh<ResourceId>();
    auto buffer = take(ImageHandle::copy({1,1,1,{PixelDepth::UInt8,ChannelOrder::Mono}},sample,f.raw));
    auto frame = take(DataValue::image({buffer,FrameId{camera,1},{},ImageAcquisitionInfo{"SIM","device"}}));
    const auto first = mapped_run(*session,f,frame);
    const auto locals = [](const RunProgress& p, VariableId id) -> const GlobalVariableEntry& {
        const auto found = std::ranges::find(p.local_variables,id,&GlobalVariableEntry::variable);
        check(found != p.local_variables.end(),"Run-local variable is available"); return *found;
    };
    check(locals(first,sn).revision == 1 && *locals(first,sn).current_value.as_int64() == 1
        && locals(first,received).revision == 1,"A later node reads the value that this run just wrote");
    auto globals = take(session->shared_preview());
    check(take(globals->read(pixels)).current_value.optional_value()->as_image()->image.shares_storage_with(buffer)
        && *take(globals->read(serial)).current_value.as_string() == "SIM"
        && *take(globals->read(elapsed)).current_value.as_float64() >= 0,"Integer, string, real and immutable image mappings reach typed variables");
    const auto second = mapped_run(*session,f,take(DataValue::image({buffer,FrameId{camera,2},{}})));
    check(take(globals->read(serial)).revision == 1 && take(globals->read(pixels)).revision == 2
        && locals(second,sn).revision == 1 && *locals(second,sn).current_value.as_int64() == 2
        && locals(second,received).revision == 0 && locals(second,reader_time).revision == 0,
        "Absent fields keep global revisions and a filtered call does not write its elapsed time to variables");
    (void)mapped_run(*session,f,frame,true);
    check(take(globals->read(pixels)).revision == 2,"Isolated node debugging does not write production globals");

    const auto restored = saved_variables(f,*session);
    const auto& saved = restored.workflows.front();
    check(saved.local_variables.size() == 4 && find_node(saved,f.id)->result_variables == f.node.result_variables,
        "Saving and loading preserve variable declarations and result mappings");
}
void group_result_variables() {
    Fixture f;
    f.select("source_type","SDK"); f.image_input();
    const auto loop = add_order_loop(f);
    f.flow.entries = {loop};
    const auto local = fresh<VariableId>(), outer = fresh<VariableId>(), numbers = fresh<VariableId>();
    auto& group = std::get<GroupConfiguration>(f.flow.nodes.front().configuration);
    group.local_variables = {{local,"SN",DataType::integer(),ConfigValue::integer(-1)}};
    f.node.result_variables = {{key<OutputId>("sn"),VariableScope::Local,local}};
    f.flow.local_variables = {{outer,"SN",DataType::integer(),ConfigValue::integer(100)},
        {numbers,"Loop output",DataType::list(DataType::integer()),take(ConfigValue::list(DataType::integer(),{}))}};
    f.flow.nodes.front().result_variables = {{key<OutputId>("numbers"),VariableScope::Local,numbers}};
    auto session = f.activate();
    const std::array sample{std::byte{8}};
    const auto frame = take(DataValue::image({take(ImageHandle::copy({1,1,1,{PixelDepth::UInt8,ChannelOrder::Mono}},sample,f.raw)),{},{}}));
    const auto run = mapped_run(*session,f,frame);
    check(run.group_local_variables.size() == 2 && run.group_local_variables.front().scope != run.group_local_variables.back().scope
        && run.group_local_variables[0].variables.front().revision == 1 && run.group_local_variables[1].variables.front().revision == 1
        && *run.group_local_variables[0].variables.front().current_value.as_int64() == 1
        && *run.group_local_variables[1].variables.front().current_value.as_int64() == 2 && run.local_variables.front().revision == 0,
        "Each loop body owns its own initial values and cannot overwrite its enclosing workflow");
    check(run.local_variables[1].revision == 1 && run.local_variables[1].current_value ==
        take(DataValue::list(DataType::integer(),{DataValue::integer(1),DataValue::integer(2)})),
        "The Group's exported result is mapped in the immediate enclosing workflow");
    const auto restored = saved_variables(f,*session);
    const auto& locals = local_variable_definitions(restored.workflows.front(),f.id);
    check(locals.size() == 1 && locals.front().id == local,"Saved Group local definitions retain ownership and identity");
    const auto debug = mapped_run(*session,f,frame,true);
    check(debug.group_local_variables.size() == 1 && debug.group_local_variables.front().group == loop
        && *debug.group_local_variables.front().variables.front().current_value.as_int64() == 1,"Nested independent debugging uses the immediate Group's isolated locals");
    const auto snapshot = *session->inspect().active;
    auto bad = snapshot.solution();
    auto& nodes = bad.workflows.front().nodes;
    auto writer = std::ranges::find(nodes,f.id,&Node::id);
    writer->result_variables.front().variable = outer;
    const auto rejected = session->publish(snapshot,bad,{});
    check(std::holds_alternative<Diagnostic>(rejected),"Group writers cannot bypass their Group to write a flow-local variable");
}
void sdk() {
    Fixture f;
    f.select("source_type", "SDK"); f.image_input();
    f.set("sn_initial", ConfigValue::integer(7));
    f.set("output_mono8", ConfigValue::boolean(true));
    f.set("stitch", ConfigValue::boolean(true)); f.coordinate("stitch_origin", f.joined);
    f.set("stitch_height", ConfigValue::integer(1));
    f.set("filter_enabled", ConfigValue::boolean(true)); f.set("trigger_text", take(ConfigValue::string("GO")));
    const auto msg = key<InputId>("message");
    f.flow.interface.inputs.push_back({msg, "message", DataType::optional(DataType::string()), false, ConfigValue::none(DataType::string())});
    f.node.bindings.push_back({key<ParameterId>("message"), {ScopedInputReference{f.fid, {}, msg, {}}}});
    auto session = f.activate();
    const auto run = [&](std::array<unsigned char,3> bytes, std::string_view message) {
        const auto image = take(ImageHandle::copy({1,1,3,{PixelDepth::UInt8,ChannelOrder::RGB}}, std::as_bytes(std::span{bytes}), f.raw));
        return f.run(*session, {{key<InputId>("image"), take(DataValue::image({image, {}, {}}))},
            {msg, DataValue::some(take(DataValue::string(message)))}});
    };
    const auto first = run({255,0,0}, "GO");
    check(*output(first,"sn").as_int64() == 7 && *output(first,"image_height").as_int64() == 2, "First SN and composite height");
    check(output(first,"gray_image").as_image()->image.copy_pixels() == std::vector{std::byte{0},std::byte{76}}
        && *output(first,"gray_image_height").as_int64() == 2 && *output(first,"gray_image_pixel_format").as_int64() == 17301505,
        "First stitched gap, red luminance and grayscale output metadata");
    const auto filtered = run({0,255,0}, "skip");
    check(absent(filtered,"image") && absent(filtered,"sn"), "Filtered invocation publishes no pixels or SN");
    const auto second = run({0,0,255}, "GO");
    check(*output(second,"sn").as_int64() == 8, "Filtered image did not advance SN");
    check(output(second,"gray_image").as_image()->image.copy_pixels() == std::vector{std::byte{76},std::byte{29}},
        "Second stitched frame uses previous accepted unstitched pixels");
    check(output(second,"image").as_image()->image.coordinate_frame() == f.joined, "Composite uses its own pixel coordinate system");
}
void strobe_frames() {
    Fixture source;
    SimulatedCamera camera(true);
    take(camera.connect());
    check(camera.capabilities().strobe_counts == std::vector<unsigned>{1, 2}, "Offered an indivisible light count");
    CameraCaptureRequest request{fresh<ResourceId>(), source.raw, CameraMode::Software, 500ms, {}, 3};
    const auto before = camera.connection_counts();
    const auto bad_height = camera.capture(request, {});
    check(std::get_if<Diagnostic>(&bad_height) && std::get<Diagnostic>(bad_height).code == ErrorCode::InvalidImage &&
        camera.connection_counts().software_triggers == before.software_triggers,
        "Reject indivisible strobe heights before triggering");
    CameraBaseSettings base;
    base.setup.height = 6;
    take(camera.apply_base(base));
    check(camera.capabilities().strobe_counts == std::vector<unsigned>{1, 2, 3}, "Missing simulated light counts");
    auto delivered = Fixture{};
    delivered.select("source_type", "Camera");
    delivered.select("camera_input", "Delivered");
    delivered.image_input();
    auto session = delivered.activate();
    for (unsigned count : {1u, 3u}) {
        request.strobe_channels = count;
        const auto captured = take(camera.capture(request, {}));
        auto main = captured.image;
        main.acquisition = ImageAcquisitionInfo{"SIM-002", captured.timestamp_source};
        check(captured.strobe_images.size() == count && main.image.height() == 6, "Strobe camera lost sensor rows");
        for (unsigned i = 0; i < count; ++i) {
            const auto& plane = captured.strobe_images[i];
            check(plane.frame == main.frame && plane.captured_at == main.captured_at &&
                plane.image.height() == 6 / count && !plane.image.shares_storage_with(main.image),
                "Strobe exposure metadata or ownership changed");
            for (unsigned row = 0; row < plane.image.height(); ++row) {
                check(std::ranges::equal(take(plane.image.row(row)), take(main.image.row(row * count + i))),
                    "Incorrect simulated strobe line order");
            }
            main.acquisition->strobe_channels.push_back(plane.image);
        }
        const auto run = [&](ExecutionStatus expected) {
            return delivered.run(*session, {{key<InputId>("image"), take(DataValue::image(main))}}, expected);
        };
        const auto result = run(ExecutionStatus::Succeeded);
        check(output(result, "image").as_image()->image.shares_storage_with(main.image) &&
            (count == 1 ? absent(result, "image_2") : *output(result, "image_3_height").as_int64() == 2),
            "Strobe output count or raw image changed");
        if (count == 3) {
            auto& planes = main.acquisition->strobe_channels;
            planes[2] = planes[1];
            check(absent(run(ExecutionStatus::Failed), "image_1"), "Duplicate exposure storage was accepted");
            planes.pop_back();
            check(absent(run(ExecutionStatus::Failed), "image"), "Incomplete strobe set published a stale main image");
        }
    }
    take(camera.finish());
}

void camera() {
    Fixture f;
    // Adapter construction is lazy. Only the device's actual readback can
    // establish whether a connected MVS camera supports a given mapping.
    auto adapter = open_camera({fresh<ResourceId>(),"MVS",ResourceKind::Device,
        DeviceResource{key<SchemaId>("visionpro.camera.mvs"),take(camera_device_config("MISSING", 2))}});
    if (auto* unsupported = std::get_if<Diagnostic>(&adapter)) {
        check(unsupported->code == ErrorCode::MissingCapability, "MVS-disabled builds must report the missing capability");
    } else {
        take(std::get<std::shared_ptr<CameraLease>>(adapter)->finish());
    }
    f.select("source_type","Camera"); f.coordinate("frame_origin", f.raw);
    const auto device = fresh<ResourceId>();
    simulated_camera()->set_periodic_hardware_pulses(false);
    f.resources.push_back({device,"Simulated camera",ResourceKind::Device,
        DeviceResource{key<SchemaId>("visionpro.camera.simulated"),
            take(camera_device_config("SIM-001", 2, CameraAcquisitionSettings{CameraMode::Software, 1200ms}))}});
    f.node.resources.push_back({key<SchemaId>("camera"),{device,ResourceKind::Device,{}}});
    f.set("control_exposure", ConfigValue::boolean(true)); f.set("exposure_us", take(ConfigValue::real(2000)));
    // Conflicting legacy values require an explicit device migration before activation.
    auto legacy = f;
    legacy.select("mode", "Hardware");
    legacy.set("timeout_ms", ConfigValue::integer(10));
    legacy.flow.nodes.push_back(legacy.node);
    const auto conflict = validate_device_design({fresh<SolutionId>(), "Legacy camera", 1, 1, {legacy.flow}, legacy.resources});
    const auto* issue = std::get_if<Diagnostic>(&conflict);
    check(issue && issue->code == ErrorCode::InvalidResource, "Conflicting legacy camera settings must block activation");
    const auto before = simulated_camera()->connection_counts();
    auto session = f.activate();
    const auto capture = f.run(*session);
    // A legacy per-node hardware trigger would time out without a pulse.
    simulated_camera()->set_periodic_hardware_pulses(true);
    const auto frame = *output(capture,"image").as_image();
    auto invalid = frame;
    invalid.acquisition->strobe_channels.resize(4, frame.image);
    const auto excess = DataValue::image(invalid);
    check(std::get_if<Diagnostic>(&excess) && std::get<Diagnostic>(excess).code == ErrorCode::InvalidImage,
        "An external frame cannot silently drop excess strobe channels");
    const std::array padded{std::byte{1}, std::byte{0}};
    invalid.acquisition->strobe_channels = {take(ImageHandle::copy({1,1,2,{PixelDepth::UInt16,ChannelOrder::Mono}},padded,f.raw))};
    const auto depth = DataValue::image(invalid);
    check(std::get_if<Diagnostic>(&depth) && std::get<Diagnostic>(depth).code == ErrorCode::UnsupportedPixelFormat,
        "An external frame must declare supported strobe formats");
    invalid.acquisition->strobe_channels = {take(ImageHandle::copy({1,1,1,{PixelDepth::UInt8,ChannelOrder::Mono}},padded,f.joined))};
    const auto coordinates = DataValue::image(invalid);
    check(std::get_if<Diagnostic>(&coordinates) && std::get<Diagnostic>(coordinates).code == ErrorCode::CoordinateMismatch,
        "An external frame cannot combine strobe exposures from unrelated coordinate systems");
    const auto level = frame.image.copy_pixels().front();
    check(frame.frame && frame.frame->source == device && (level == std::byte{14} || level == std::byte{62}),
        "Simulated acquisition applies per-node exposure and preserves physical source");
    check(*output(capture,"serial").as_string() == "SIM-001" && absent(capture,"lost_packets")
        && *output(capture,"acquire_failures").as_int64() == 0, "Unavailable telemetry remains distinct from an observed zero");
    check(!absent(capture,"image_1") && !absent(capture,"image_2") && absent(capture,"image_3")
        && *output(capture,"image_1_width").as_int64() == 2 && *output(capture,"image_2_pixel_format").as_int64() == 17301505
        && output(capture,"image_1").as_image()->image.copy_pixels() != output(capture,"image_2").as_image()->image.copy_pixels(),
        "Strobe channels correspond to independently simulated exposures");
    const auto& first = *output(capture, "image_1").as_image();
    const auto& second = *output(capture, "image_2").as_image();
    check(frame.image.height() == 2 && first.image.height() == 1 && second.image.height() == 1 &&
        first.frame == frame.frame && second.captured_at == frame.captured_at &&
        !first.image.shares_storage_with(second.image) && !second.image.shares_storage_with(frame.image) &&
        std::ranges::equal(take(frame.image.row(0)), take(first.image.row(0))) &&
        std::ranges::equal(take(frame.image.row(1)), take(second.image.row(0))),
        "Acquisition must retain the raw image and return ordered independent planes from the same capture");
    Fixture d;
    d.select("source_type","Camera"); d.select("camera_input","Delivered"); d.image_input();
    const auto delivered_sn = fresh<VariableId>();
    d.variables = {{delivered_sn,"Delivered SN",DataType::integer(),ConfigValue::integer(0)}};
    d.node.result_variables = {{key<OutputId>("sn"),VariableScope::Global,delivered_sn}};
    d.node.execution_policy.max_retries = 1;
    auto delivery = d.activate();
    const auto received = d.run(*delivery, {{key<InputId>("image"),take(DataValue::image(frame))}});
    const auto& copy = *output(received,"image").as_image();
    check(copy.image.shares_storage_with(frame.image) && copy.frame == frame.frame
        && output(received,"serial") == output(capture,"serial") && output(received,"device_ticks") == output(capture,"device_ticks")
        && output(received,"image_2").as_image()->image.shares_storage_with(output(capture,"image_2").as_image()->image),
        "Receiving node publishes the same frame without a new device lease");
    const auto bare = d.run(*delivery, {{key<InputId>("image"),take(DataValue::image({frame.image, frame.frame, frame.captured_at}))}});
    check(absent(bare,"serial") && absent(bare,"image_1"), "An external frame without device metadata does not invent camera metrics");
    const auto bad_input = take(DataValue::image({frame.image,{},{}}));
    const auto request = take(RunRequest::create(*delivery->inspect().active,WorkflowTarget{d.fid},{{key<InputId>("image"),bad_input}},
        {TriggerKind::Manual,key<SchemaId>("test")}));
    auto attempt = delivery->submit(request);
    check(std::holds_alternative<RunHandle>(attempt),"An invalid delivered frame can be diagnosed by the node");
    const auto exhausted = take(std::get<RunHandle>(attempt).wait(RunWaitTarget::Quiescence,std::chrono::steady_clock::now()+5s));
    check(exhausted.progress.status == ExecutionStatus::Failed && exhausted.progress.nodes.front().attempts.size() == 2
        && take(take(delivery->shared_preview())->read(delivered_sn)).revision == 2,"Failed retries never publish mapped variable writes");
    Fixture gray;
    gray.select("source_type","Camera"); gray.select("camera_input","Delivered"); gray.image_input();
    gray.set("output_mono8", ConfigValue::boolean(true));
    auto grayscale = gray.activate();
    const auto one = gray.run(*grayscale, {{key<InputId>("image"),take(DataValue::image(frame))}});
    check(output(one,"image").as_image()->image.format().order == ChannelOrder::Mono
        && output(one,"image").as_image()->acquisition->strobe_channels.empty()
        && absent(one,"gray_image") && absent(one,"image_1") && absent(one,"image_2_width"),
        "Mono8 output on a strobe camera publishes only the monochrome main image");
    simulated_camera()->fail_next(1002);
    const auto timeout = f.run(*session, {}, ExecutionStatus::TimedOut);
    const auto& failed = timeout.data();
    check(timeout.software_trigger_timed_out() && failed.judgement == Judgement::NG &&
        failed.selected_control_outputs.empty() && failed.outputs.size() == f.tool.descriptor.outputs.size() &&
        std::ranges::all_of(failed.outputs, [](const OutputSlot& slot) {
            if (slot.module_completion) return *std::get<DataValue>(slot.content).as_int64() == 0;
            const auto* missing = std::get_if<NotProduced>(&slot.content);
            return missing && missing->reason == OutputAbsenceReason::TimedOut;
        }), "A missing software-trigger frame must report NG without pixels, channels or frame metadata");
    const auto& primary = failed.diagnostics.front();
    check(primary.code == ErrorCode::SourceTimedOut && primary.software_trigger_timeout &&
        primary.software_trigger_timeout->timeout == 1200ms && primary.location.resource == device &&
        primary.location.node == f.id && primary.location.invocation == failed.identity.invocation &&
        primary.external && primary.external->raw_code == 1002, "Keep the device, request, timeout and SDK failure");
    const auto status = take(project_output_value(timeout, {f.fid, f.id, SystemField::ExecutionStatus, {}}));
    const auto verdict = take(project_output_value(timeout, {f.fid, f.id, SystemField::Judgement, {}}));
    const auto missing_image = project_output_value(timeout, {f.fid, f.id, key<OutputId>("image"), {}});
    check(status.as_enum() && status.as_enum()->text() == "TimedOut" && verdict.as_enum() &&
        verdict.as_enum()->text() == "NG" && std::holds_alternative<Diagnostic>(missing_image),
        "Consumers can inspect the current failed judgement without acquiring a historical frame");
    const auto invalid_timeout = [](const NodeResultData& data) {
        return std::holds_alternative<Diagnostic>(NodeResult::create(data));
    };
    auto forged = failed;
    forged.diagnostics.front().software_trigger_timeout.reset();
    check(invalid_timeout(forged), "An ordinary timeout cannot claim an inspection verdict");
    forged = failed;
    forged.diagnostics.front().location.invocation = capture.data().identity.invocation;
    check(invalid_timeout(forged), "A different request's timeout cannot justify NG");
    forged = failed;
    forged.outputs.front().content = InvalidOutput{primary};
    check(invalid_timeout(forged), "Timeout slots must be explicitly NotProduced, not invalid or historical values");
    forged = failed;
    forged.selected_control_outputs.push_back(key<ControlOutputId>("success"));
    check(invalid_timeout(forged), "An acquisition timeout cannot take a normal control outlet");
    const auto recovered = f.run(*session);
    check(*output(recovered,"acquire_failures").as_int64() == 1
        && *output(recovered,"sn").as_int64() == *output(capture,"sn").as_int64() + 1,
        "The next physical frame reports the intervening failure without consuming an image SN");
    check(output(capture, "image").as_image()->image.copy_pixels() != output(recovered, "image").as_image()->image.copy_pixels()
        && absent(timeout, "image") && absent(timeout, "gray_image") && absent(timeout, "image_2_width"),
        "A late frame cannot alter the failed call or replace the next requested image");
    const auto after = simulated_camera()->connection_counts();
    check(after.software_triggers == before.software_triggers + 3 &&
        after.discarded_software_frames == before.discarded_software_frames + 1,
        "Three requests issue exactly three commands and discard the late frame once");
    check(after.opens == before.opens + 1 && after.closes == before.closes,
        "Delivered frames and recovery from a single timeout must not open or close the active source's camera");
    simulated_camera()->fail_next_software_command(1002);
    const auto command = f.run(*session, {}, ExecutionStatus::Failed);
    check(command.data().judgement == Judgement::NotEvaluated && !command.software_trigger_timed_out() &&
        !command.data().diagnostics.front().software_trigger_timeout &&
        command.data().diagnostics.front().external &&
        command.data().diagnostics.front().external->operation == "TriggerSoftware",
        "Even a native timeout during command submission is not a frame timeout");
    session.reset();
    check(simulated_camera()->connection_counts().closes == before.closes + 1,
        "The active source's session must close its physical camera exactly once on exit");
}
void camera_inspection_result()
{
    namespace detection = visionpro::tools::condition_detection;
    Fixture f;
    f.select("source_type", "Camera");
    f.coordinate("frame_origin", f.raw);
    const auto resource = fresh<ResourceId>();
    f.resources.push_back({resource, "Test camera", ResourceKind::Device,
        DeviceResource{key<SchemaId>("visionpro.camera.simulated"),
            take(camera_device_config("SIM-001", 0, CameraAcquisitionSettings{CameraMode::Software, 1s}))}});
    f.node.resources.push_back({key<SchemaId>("camera"), {resource, ResourceKind::Device, {}}});
    const auto detector = detection::registration();
    const auto registry = take(ToolRegistry::create(std::array{f.tool, detector}));
    const auto check_id = fresh<NodeId>();
    const auto input = key<InputId>("condition_a");
    const std::array checks{detection::Row{input, "Int0", "First image", IntegerRange{1, 1}}};
    f.flow.nodes.push_back({check_id, "Check image SN", ToolConfiguration{detector.descriptor.id, 1},
        {{key<ParameterId>("conditions"), {take(detection::encode_rows(checks))}},
         {input, {OutputReference{f.fid, f.id, key<OutputId>("sn"), {}}},
            BindingCardinality::SingleSource, ConversionKind::WrapOptional}}});
    f.flow.control_links.push_back({fresh<ControlLinkId>(), f.id, {}, check_id});
    f.flow.run_policy.stop_on_ng = true;
    auto session = f.activate(&registry);
    for (const auto verdict : {Judgement::OK, Judgement::NotEvaluated, Judgement::NG}) {
        if (verdict == Judgement::NotEvaluated) simulated_camera()->fail_next(1002);
        const auto request = take(RunRequest::create(*session->inspect().active, WorkflowTarget{f.fid}, {},
            {TriggerKind::Manual, key<SchemaId>("test")}));
        auto submitted = session->submit(request);
        if (const auto* rejected = std::get_if<RunRejected>(&submitted)) throw std::runtime_error(rejected->diagnostic.message);
        const auto run = std::get<RunHandle>(submitted);
        const auto progress = take(run.wait(RunWaitTarget::Quiescence, std::chrono::steady_clock::now() + 5s)).progress;
        const auto source = std::ranges::find(progress.nodes, f.id, &RunNodeProgress::node);
        const auto inspection = std::ranges::find(progress.nodes, check_id, &RunNodeProgress::node);
        check(source != progress.nodes.end() && source->invocation && inspection != progress.nodes.end(), "Missing camera flow calls");
        const auto result = take(run.lookup(*source->invocation));
        if (verdict == Judgement::NotEvaluated) {
            check(progress.status == ExecutionStatus::TimedOut && !progress.policy_stop && result && result->software_trigger_timed_out() &&
                !inspection->invocation && inspection->status == ExecutionStatus::Skipped,
                "Frame timeout must not execute the detector with the last successful image");
        } else {
            check(progress.status == ExecutionStatus::Succeeded && result && output(*result, "image").as_image() &&
                inspection->invocation && take(run.lookup(*inspection->invocation))->data().judgement == verdict,
                "Only a fresh frame may reach inspection and a normal NG keeps its valid source image");
            check(progress.policy_stop.has_value() == (verdict == Judgement::NG) &&
                (!progress.policy_stop || (progress.policy_stop->reason == WorkflowStopReason::BusinessNG &&
                 progress.policy_stop->invocation == inspection->invocation)), "Only the successful detector can stop this flow on NG.");
        }
    }
}

void camera_failure_boundaries()
{
    const auto device = simulated_camera();
    const auto acquire = [&](CameraMode mode, int failure, ExecutionStatus expected, bool fail_stop = false) {
        Fixture source;
        source.select("source_type", "Camera");
        source.coordinate("frame_origin", source.raw);
        const auto resource = fresh<ResourceId>();
        source.resources.push_back({resource, "Camera fault fixture", ResourceKind::Device,
            DeviceResource{key<SchemaId>("visionpro.camera.simulated"),
                take(camera_device_config("SIM-001", 0, CameraAcquisitionSettings{mode, 500ms}))}});
        source.node.resources.push_back({key<SchemaId>("camera"), {resource, ResourceKind::Device, {}}});
        auto session = source.activate();
        device->fail_next(failure);
        if (fail_stop) device->fail_next_restore(9911);
        return source.run(*session, {}, expected);
    };
    for (const auto& record : {acquire(CameraMode::Hardware, 1002, ExecutionStatus::TimedOut),
             acquire(CameraMode::Software, 1003, ExecutionStatus::Cancelled),
             acquire(CameraMode::Software, 1001, ExecutionStatus::Failed)}) {
        check(record.data().judgement == Judgement::NotEvaluated && !record.software_trigger_timed_out() &&
            !record.data().diagnostics.front().software_trigger_timeout,
            "Hardware waits, cancellation and disconnects do not imply a software-trigger NG");
    }
    const auto both = acquire(CameraMode::Software, 1002, ExecutionStatus::TimedOut, true);
    const auto& errors = both.data().diagnostics;
    check(both.software_trigger_timed_out() && errors.size() >= 2 && errors.front().software_trigger_timeout &&
        errors.front().external && errors.front().external->raw_code == 1002 &&
        errors[1].external && errors[1].external->raw_code == 9911,
        "A cleanup failure must retain the camera timeout as the primary cause");
}
#ifdef VISIONPRO_WITH_OPENCV
struct Files {
    fs::path directory = fs::temp_directory_path() / ("vp-image-source-" + fresh<MessageId>().to_string());
    Files() { fs::create_directory(directory); }
    ~Files() { std::error_code io; fs::remove_all(directory, io); }
    template<std::size_t N> fs::path write(std::string_view name, const unsigned char (&bytes)[N]) {
        const auto path = directory / name;
        std::ofstream out(path, std::ios::binary);
        out.write(reinterpret_cast<const char*>(bytes), N);
        if (!out) { throw std::runtime_error("Could not write sequence fixture"); }
        return path;
    }
};
void selected_source_invocation() {
    Files files;
    const auto path = [](const fs::path& file) {
        const auto name = file.generic_u8string();
        return ResourcePath{PathBase::Absolute, {name.begin(), name.end()}, {}};
    };
    const auto a = path(files.write("A.png", visionpro::test_fixtures::png));
    const auto b = path(files.write("B.png", visionpro::test_fixtures::png));
    const auto c = path(files.write("C.png", visionpro::test_fixtures::png));
    Fixture f;
    const auto id = fresh<ResourceId>();
    const auto variable = fresh<VariableId>();
    f.variables = {{variable, "production", DataType::integer(), ConfigValue::integer(-1)}};
    f.node.result_variables = {{key<OutputId>("sn"), VariableScope::Global, variable}};
    f.coordinate("frame_origin", f.raw);
    f.set("sn_initial", ConfigValue::integer(7));
    f.set("stop_at_end", ConfigValue::boolean(true));
    f.set("selected_only", ConfigValue::boolean(true));
    f.set("selected_indices", take(ConfigValue::list(DataType::integer(), {ConfigValue::integer(0), ConfigValue::integer(2)})));
    f.resources.push_back({id, "Picked images", ResourceKind::DirectorySequence, ImageSequenceResource{
        std::vector{a,b,c,a}, SequenceSort::ExplicitOrder, SequenceAdvance::PerInvocation, SequenceRepeat::Stop,
        SequenceMissing::Skip, SequenceTrigger::Manual, 0}});
    f.node.resources.push_back({key<SchemaId>("sequence"), {id, ResourceKind::DirectorySequence, {}}});
    auto session = f.activate();
    const auto pick = [&](std::size_t index, const ResourcePath& member, bool debug, bool success,
                          std::optional<LocalImageVersion> version = {}) {
        RunTrigger trigger{debug ? TriggerKind::Debug : TriggerKind::Manual, key<SchemaId>("test.image.pick")};
        trigger.local_images.push_back({f.fid, f.id, id, index, member.path, debug});
        trigger.local_images.back().version = version;
        const RunTarget target = debug ? RunTarget{NodeTarget{f.fid,f.id}} : RunTarget{WorkflowTarget{f.fid}};
        const auto request = take(RunRequest::create(*session->inspect().active, target, {}, trigger, {},
            debug ? std::optional{DebugStatePolicy::IsolatedSession} : std::nullopt));
        auto submission = session->submit(request);
        if (const auto* rejected = std::get_if<RunRejected>(&submission)) { throw std::runtime_error(rejected->diagnostic.message); }
        const auto run = std::get<RunHandle>(submission);
        const auto result = take(run.wait(RunWaitTarget::Quiescence, std::chrono::steady_clock::now() + 5s));
        check(result.progress.status == (success ? ExecutionStatus::Succeeded : ExecutionStatus::Failed)
            && result.progress.nodes.size() == 1 && !result.progress.end_continuous, "A pick runs one node, never ends traversal");
        const auto record = take(run.lookup(*result.progress.nodes.front().invocation)).value();
        if (success) {
            check(record.data().local_image_index == index && *output(record,"file_name").as_string()
                == fs::path(member.path).filename().string(), "A pick uses the requested occurrence");
        } else {
            check(absent(record, "image") && absent(record, "sn") && !record.data().local_image_index,
                "An invalid pick must not fall back to another image");
        }
        return record;
    };
    check(f.run(*session).data().local_image_index == 0, "Production begins at the configured selection");
    const auto globals = take(session->shared_preview());
    const auto first = pick(1, b, true, true);
    pick(2, b, true, false);
    const auto repeat = pick(3, a, true, true);
    check(*output(first, "sn").as_int64() == 7 && *output(repeat, "sn").as_int64() == 8
        && take(globals->read(variable)).revision == 1, "Debug SN is independent; failed picks and debug variables do not leak");
    const auto last = f.run(*session);
    check(last.data().local_image_index == 2 && *output(last,"sn").as_int64() == 8
        && last.data().flow == InvocationFlow::EndContinuous, "Manual picks must not consume the production cursor or SN");
    const auto snapshot = *session->inspect().active;
    auto fixed = snapshot.solution();
    fixed.workflows.front().nodes.front().bindings.push_back({key<ParameterId>("auto_next"), {ConfigValue::boolean(false)}});
    take(session->publish(snapshot, fixed, take(FileResourceProvider::create(fixed, {}))));
    pick(1,b,false,false);
    const auto pinned = pick(2,c,false,true);
    check(*output(pinned,"sn").as_int64() == 7, "An unchecked fixed item cannot advance SN");
    const auto captured = local_image_version(files.directory / "C.png");
    check(captured.has_value(), "The selected file must have a version");
    fs::remove(files.directory / "C.png");
    pick(2,c,false,false);
    files.write("C.png", visionpro::test_fixtures::png);
    fs::last_write_time(files.directory / "C.png", fs::file_time_type::clock::now() + 3s);
    pick(2,c,false,false,captured);
    check(*output(pick(0,a,false,true),"sn").as_int64() == 8, "A deleted fixed item cannot select the following item");
    const auto refreshed = local_image_version(files.directory / "C.png");
    check(*output(pick(2,c,false,true,refreshed),"sn").as_int64() == 9,
        "Only a fresh choice accepts a replacement at the same path");
}
void sparse_sequence() {
    Files files;
    const auto path = [](const fs::path& file) {
        const auto name = file.generic_u8string();
        return ResourcePath{PathBase::Absolute, {name.begin(), name.end()}, {}};
    };
    const auto bmp = path(files.write("B.bmp", visionpro::test_fixtures::bmp));
    const auto png = path(files.write("D.png", visionpro::test_fixtures::png));
    const std::vector<ResourcePath> paths{path(files.directory/"A.bmp"), bmp, path(files.directory/"C.bmp"), png, bmp};
    const auto id = fresh<ResourceId>();
    Fixture f;
    f.coordinate("frame_origin", f.raw);
    f.select("decode_mode", "Native8");
    f.set("cache_size", ConfigValue::integer(3));
    f.set("stop_at_end", ConfigValue::boolean(true));
    f.set("selected_only", ConfigValue::boolean(true));
    f.set("selected_indices", take(ConfigValue::list(DataType::integer(), {ConfigValue::integer(0),
        ConfigValue::integer(1), ConfigValue::integer(3), ConfigValue::integer(4)})));
    std::vector<ConfigValue> names;
    for (const auto* name : {"A", "B", "C", "D", "second-B"}) { names.push_back(take(ConfigValue::string(name))); }
    f.set("source_names", take(ConfigValue::list(DataType::string(), names)));
    f.resources.push_back({id, "Sparse", ResourceKind::DirectorySequence, ImageSequenceResource{paths,
        SequenceSort::ExplicitOrder, SequenceAdvance::PerInvocation, SequenceRepeat::Loop, SequenceMissing::Skip,
        SequenceTrigger::Manual, 0}});
    f.node.resources.push_back({key<SchemaId>("sequence"), {id, ResourceKind::DirectorySequence, {}}});
    auto session = f.activate();
    const auto verify = [&](const ResourcePath& file, std::string_view alias, std::byte pixel, bool last) {
        const auto frame = f.run(*session);
        check(*output(frame, "file_name").as_string() == alias, "Original name must follow the selected occurrence");
        const auto native_path = [](const std::string& value) { return fs::path(std::u8string(value.begin(), value.end())); };
        const auto actual = native_path(*output(frame, "file_path").as_string());
        const auto expected = native_path(file.path);
        check(actual.filename() == expected.filename() && fs::equivalent(actual, expected),
            "Missing files must not shift the selected path");
        check(output(frame, "image").as_image()->image.copy_pixels().front() == pixel, "Expected the selected file's first native pixel");
        check((frame.data().flow == InvocationFlow::EndContinuous) == last, "Only the last selected image ends the sequence");
    };
    verify(bmp, "B", std::byte{255}, false);
    // The next invocation rebuilds the lease. Restoring an earlier entry
    // must not change which occurrence was prefetched or repeat B.
    const auto restored = path(files.write("A.bmp", visionpro::test_fixtures::bmp));
    verify(png, "D", std::byte{0}, false);
    verify(bmp, "second-B", std::byte{255}, true);
    verify(restored, "A", std::byte{255}, false);
    verify(bmp, "B", std::byte{255}, false);
    fs::remove(files.directory / "A.bmp");
    verify(png, "D", std::byte{0}, false);
    verify(bmp, "second-B", std::byte{255}, true);
    files.write("A.bmp", visionpro::test_fixtures::bmp);
    verify(restored, "A", std::byte{255}, false);
}
void sequence() {
    Files files;
    Fixture f;
    f.set("stop_at_end", ConfigValue::boolean(true));
    f.coordinate("frame_origin", f.raw); f.select("decode_mode","RGB24");
    f.set("output_mono8",ConfigValue::boolean(true)); f.set("cache_size", ConfigValue::integer(2));
    const auto to_path = [](const fs::path& file) { const auto text = file.generic_u8string();
        return ResourcePath{PathBase::Absolute,{text.begin(), text.end()}, {}}; };
    std::vector<ResourcePath> paths{to_path(files.write("a.bmp",visionpro::test_fixtures::bmp)),
        to_path(files.write("b.png",visionpro::test_fixtures::png))};
    const auto id = fresh<ResourceId>();
    f.resources.push_back({id,"Fixture sequence",ResourceKind::DirectorySequence,ImageSequenceResource{paths,SequenceSort::ExplicitOrder,
        SequenceAdvance::PerInvocation, SequenceRepeat::Stop, SequenceMissing::Fail, SequenceTrigger::Manual,0}});
    f.node.resources.push_back({key<SchemaId>("sequence"), {id,ResourceKind::DirectorySequence,{}}});
    f.set("sn_subscription", ConfigValue::some(ConfigValue::integer(40)));
    auto session = f.activate();
    const auto a = f.run(*session), b = f.run(*session), again = f.run(*session);
    check(*output(a,"file_name").as_string() == "a.bmp" && *output(b,"file_name").as_string() == "b.png"
        && b.data().flow == InvocationFlow::EndContinuous && *output(again,"file_name").as_string() == "a.bmp",
        "The last file stops continuous acquisition and a later manual call starts a new pass");
    const auto& image = output(a,"image").as_image()->image;
    check(image.format().order == ChannelOrder::RGB && image.copy_pixels()[2] == std::byte{255}
        && output(a,"gray_image").as_image()->image.copy_pixels()[0] == std::byte{29}, "RGB bytes and same-frame gray are correct");
    check(*output(a,"sn").as_int64() == 41 && *output(b,"sn").as_int64() == 41, "Subscribed SN uses input plus one per accepted frame");
    Fixture wrap;
    wrap.coordinate("frame_origin", wrap.raw);
    wrap.resources = f.resources;
    wrap.node.resources = f.node.resources;
    auto wrapping = wrap.activate();
    const auto first = wrap.run(*wrapping);
    const auto last = wrap.run(*wrapping);
    const auto next = wrap.run(*wrapping);
    check(last.data().flow == InvocationFlow::Continue &&
        *output(first,"file_name").as_string() == *output(next,"file_name").as_string() &&
        *output(next,"sn").as_int64() == *output(first,"sn").as_int64() + 2,
        "Default final-frame behaviour wraps without resetting the production counter");
    wrap.set("sn_subscription", ConfigValue::some(ConfigValue::integer(INT64_MAX)));
    wrap.flow.nodes.clear(); // Fixture::activate inserts the updated node for the next session.
    auto overflow = wrap.activate();
    const auto rejected = wrap.run(*overflow, {}, ExecutionStatus::Failed);
    check(!rejected.output(key<OutputId>("image")) ||
        !std::holds_alternative<DataValue>(rejected.output(key<OutputId>("image"))->content),
        "An overflowing subscribed SN cannot publish an image");
    Fixture legacy;
    legacy.coordinate("frame_origin", legacy.raw); legacy.select("decode_mode","Native8");
    legacy.resources = f.resources;
    legacy.node.resources = f.node.resources;
    const auto original_names = take(ConfigValue::list(DataType::string(),
        {take(ConfigValue::string("original.bmp")), take(ConfigValue::string("original.png"))}));
    legacy.set("source_names", original_names);
    auto native_session = legacy.activate();
    const auto native = legacy.run(*native_session);
    check(*output(native, "file_name").as_string() == "original.bmp", "An imported sequence preserves the original filename");
    Fixture subscribed;
    subscribed.coordinate("frame_origin", subscribed.raw);
    subscribed.set("source_names", original_names);
    subscribed.set("subscribe_folder", ConfigValue::boolean(true));
    subscribed.set("folder_path", take(ConfigValue::string(to_path(files.directory).path)));
    auto folder_session = subscribed.activate();
    const auto current = subscribed.run(*folder_session);
    check(*output(current, "file_name").as_string() == "a.bmp"
        && *output(current, "file_path").as_string() == paths.front().path,
        "Subscribed files report their actual names and paths even with a saved local list");
    const auto& pixels = output(native,"image").as_image()->image;
    check(pixels.format().order == ChannelOrder::BGR && pixels.copy_pixels().front() == std::byte{255}
        && *output(native,"pixel_format").as_int64() == 35127317, "Legacy Native8 retains the decoder's BGR byte order");
    Fixture bad_origin;
    bad_origin.resources = f.resources;
    bad_origin.node.resources = f.node.resources;
    bad_origin.set("frame_origin", take(ConfigValue::point2d({bad_origin.raw, MeasurementUnit::Pixel, 1, 0})));
    auto invalid_session = bad_origin.activate();
    auto request = take(RunRequest::create(*invalid_session->inspect().active, WorkflowTarget{bad_origin.fid}, {},
        {TriggerKind::Manual, key<SchemaId>("test")}));
    auto submitted = invalid_session->submit(request);
    auto& handle = std::get<RunHandle>(submitted);
    const auto failed = take(handle.wait(RunWaitTarget::Quiescence, std::chrono::steady_clock::now() + 5s));
    check(failed.progress.status == ExecutionStatus::Failed
        && std::ranges::any_of(failed.progress.diagnostics, [](const Diagnostic& d) {
            return d.code == ErrorCode::CoordinateMismatch && !d.location.parameter;
        }), "The production source keeps its runtime coordinate-mismatch diagnostic for a nonzero origin.");
    Fixture concurrent;
    concurrent.coordinate("frame_origin", concurrent.raw);
    concurrent.resources = f.resources;
    concurrent.node.resources = f.node.resources;
    ordered(concurrent,{});
}
#endif
}
int main() {
    try {
        source_contract(); required_source_subscriptions(); multiple_sources(false); multiple_sources(true);
        sdk(); strobe_frames(); camera(); camera_inspection_result(); camera_failure_boundaries(); sdk_order(); result_variables(); group_result_variables();
#ifdef VISIONPRO_WITH_OPENCV
        sequence();
        selected_source_invocation();
        sparse_sequence();
#endif
        return 0;
    } catch (const std::exception& failure) { std::cerr << failure.what() << '\n'; return 1; }
}
