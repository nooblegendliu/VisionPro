#include "formatting.hpp"
#include "integer_branch.hpp"
#include "condition_detection.hpp"
#include <visionpro/infrastructure/solution_file.hpp>

#include <visionpro/core/id_factory.hpp>
#include <visionpro/core/runtime_id_factory.hpp>
#include <visionpro/core/schema_id_factory.hpp>
#include <visionpro/workflow/workflow_engine.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <iostream>
#include <iomanip>
#include <sstream>
#include <limits>
#include <stdexcept>

namespace {
using namespace visionpro::core;
using namespace visionpro::workflow;
using namespace visionpro::tools::formatting;
namespace branch = visionpro::tools::integer_branch;
using namespace std::chrono_literals;

void check(bool value, std::string_view message) { if (!value) { throw std::runtime_error(std::string(message)); } }
template<class T> T take(Result<T> result)
{
    if (const auto* error = std::get_if<Diagnostic>(&result)) { throw std::runtime_error(error->message); }
    return std::get<T>(std::move(result));
}
template<SchemaIdentity T> T key(std::string_view id) { return take(SchemaIdFactory::parse<T>(id)); }
template<UuidIdentity T> T fresh() { return take(IdFactory::generate<T>()); }

std::string render(const Configuration& config, const std::vector<FixedToolInput>& inputs = {})
{ return take(render_format(take(compile_format(config)),inputs)); }

void scalars()
{
    const Subscription count{key<InputId>("count"),Scalar::Integer,false,false,"%03d"};
    const Subscription area{key<InputId>("area"),Scalar::Real,false,false,"%08.3f"};
    Configuration config{{Row{{count}},Row{{area},Terminator::CRLF},Row{{std::string("C")},Terminator::CR}},","};
    std::vector<FixedToolInput> inputs{{count.id,DataValue::integer(-7)},{area.id,take(DataValue::real(12.5))}};
    check(render(config,inputs)=="-07,0012.500\r\nC\r","Signed padding or control characters.");
    inputs.front().value=DataValue::integer(7);
    check(render(config,inputs)=="007,0012.500\r\nC\r","Integer padding.");
    auto& number = std::get<Subscription>(config.rows[0].parts[0]);
    number.format="%3d";
    check(render(config,inputs).starts_with("  7,"),"Space padding.");
    inputs.front().value=DataValue::integer(std::numeric_limits<std::int64_t>::min());
    check(render(config,inputs).starts_with("-9223372036854775808,"),"Integer precision lost.");
    for (auto bad : {"%e","%g","%1.13f","%100.2f","%d","%1.-3f","%f","%.3f+"}) {
        check(!valid_format(Scalar::Real,bad),"Invalid real format accepted.");
    }
    check(!valid_format(Scalar::Integer,"%s") && !valid_format(Scalar::String,"%4s") &&
          valid_format(Scalar::Real,"%09.12f"),"Format type check.");
    number.format="%s";
    const auto invalid = encode(config);
    const auto* failure = std::get_if<Diagnostic>(&invalid);
    check(failure && failure->location.path.size() == 4 && failure->location.parameter == key<ParameterId>("settings") &&
          std::get<DiagnosticElementIndex>(failure->location.path.front()).value == 0 &&
          std::get<DiagnosticElementIndex>(failure->location.path[2]).value == 0, "Invalid format not localized.");
    config.rows[0].parts={std::string("A")};
    config.rows[1].parts={std::string("B")};
    check(render(config)=="A,B\r\nC\r","Separator override.");
    config.rows[1].end=Terminator::None;
    check(render(config)=="A,B,C\r","Separator restoration.");
    config.separator="";
    config.rows.front().parts={std::string("中文\\n")};
    check(render(config)=="中文\\nBC\r","Literal escape sequence changed.");
    check(std::holds_alternative<Diagnostic>(render_format(take(compile_format({})),{})),"Empty draft executed.");
}

DataValue reals(std::initializer_list<double> input)
{
    std::vector<DataValue> values;
    for (auto n : input) { values.push_back(take(DataValue::real(n))); }
    return take(DataValue::list(DataType::real(),values));
}
void arrays_and_control_text()
{
    const Subscription status{key<InputId>("status"),Scalar::Integer,false,false,"%0d"};
    const Subscription score{key<InputId>("score"),Scalar::Real,true,false,"%1.3f"};
    const Subscription x{key<InputId>("x"),Scalar::Real,true,false,"%1.3f"};
    const Subscription y{key<InputId>("y"),Scalar::Real,true,false,"%1.3f"};
    const auto ix=key<InputId>("ix");
    Configuration config{{Row{{std::string("匹配结果："),status}},
        Row{{std::string("匹配分数："),score},Terminator::CRLF},
        Row{{std::string("匹配点："),Array{{x,y}}},Terminator::CR}}};
    std::vector<FixedToolInput> values{{status.id,DataValue::integer(1)},{score.id,reals({1.0,0.98})},
        {x.id,reals({1733.151,571.757})},{y.id,reals({1007.865,1001.634})},{ix,DataValue::integer(1)}};
    auto& array=std::get<Array>(config.rows.back().parts.back());
    const std::string header="匹配结果：1;匹配分数：1.000\r\n匹配点：";
    const std::string a="(1733.151;1007.865)", b="(571.757;1001.634)";
    const auto compare_bytes = [&](std::string_view test, const std::string& actual, const std::string& expected,
                                   std::size_t size) {
        const auto hex = [](const std::string& bytes) {
            std::ostringstream out;
            out << std::hex << std::setfill('0');
            for (unsigned char byte : bytes) { out << std::setw(2) << static_cast<unsigned>(byte); }
            return out.str();
        };
        std::cout << test << " bytes=" << actual.size() << "\nexpected=" << hex(expected) << "\nactual=" << hex(actual) << '\n';
        check(actual == expected && actual.size() == size, test);
    };
    compare_bytes("A03 all groups", render(config, values), header + a + b + "\r", 89);
    array.index=0u;
    compare_bytes("A05 fixed index 0", render(config, values), header + a + "\r", 71);
    array.index=ix;
    check(take(decode(take(encode(config))))==config,"Typed settings roundtrip.");
    const auto program=take(compile_format(config));
    compare_bytes("A05 subscribed index 1", take(render_format(program, values)), header + b + "\r", 70);
    for (auto bad : {DataValue::integer(-1), DataValue::integer(2), reals({1})}) {
        values.back().value=bad;
        check(std::holds_alternative<Diagnostic>(render_format(program,values)),"Invalid dynamic index accepted.");
    }
    values.pop_back();
    check(std::holds_alternative<Diagnostic>(render_format(program,values)),"Reused missing dynamic index.");
    values.push_back({ix,DataValue::integer(0)});
    values[3].value=reals({1007.865});
    for (const Index& pick : {Index{},Index{0u},Index{ix}}) {
        array.index=pick;
        const auto result=render_format(take(compile_format(config)),values);
        const auto* error=std::get_if<Diagnostic>(&result);
        check(error && error->location.input==y.id && error->message.find("第 2 行")!=std::string::npos &&
              error->message.find("2 项")!=std::string::npos && error->message.find("1 项")!=std::string::npos,"Unequal arrays.");
    }
    values[3].value=reals({1007.865,1001.634});
    array.index=std::monostate{};
    check(render(config,values)==header+a+b+"\r","Recovery after failed render.");
    values[2].value=values[3].value=reals({});
    check(render(config,values)==header+"\r","Empty arrays should produce zero groups.");
    array.index=0u;
    check(std::holds_alternative<Diagnostic>(render_format(take(compile_format(config)),values)),"Empty array indexed.");
    array.items.clear();
    check(std::holds_alternative<Diagnostic>(compile_format(config)),"Empty array configuration.");
    array.items={x,x};
    check(std::holds_alternative<Diagnostic>(compile_format(config)),"Duplicate source identity.");
    const Subscription optional{key<InputId>("label"),Scalar::String,false,true,"%s"};
    const Configuration repeated{{Row{{Array{{std::string("值"),optional,x},":"}}}},"","|"};
    values.push_back({optional.id,DataValue::some(take(DataValue::string("NG")))});
    values[2].value=reals({1,2});
    check(render(repeated,values)=="值:NG:1.000|值:NG:2.000","Repeat literal and scalar for each group.");
    values.back().value=DataValue::none(DataType::string());
    check(std::holds_alternative<Diagnostic>(render_format(take(compile_format(repeated)),values)),"Missing optional measurement.");
}
void paired_bindings()
{
    namespace conditions = visionpro::tools::condition_detection;
    namespace files = visionpro::infrastructure;
    namespace fs = std::filesystem;
    const auto registry = take(ToolRegistry::create(std::array{registration(), conditions::registration()}));
    const auto engine = take(WorkflowEngine::create(registry));
    const auto flow = fresh<WorkflowId>();
    const auto x = fresh<NodeId>(), y = fresh<NodeId>(), first = fresh<NodeId>(), second = fresh<NodeId>();
    const auto producer = [](NodeId id, bool both, bool shorten = false) {
        std::vector<conditions::Row> checks{{key<InputId>("one"), "One", {}, IntegerRange{0, 1}},
                                            {key<InputId>("two"), "Two", {}, IntegerRange{0, 1}}};
        if (shorten) { checks.pop_back(); }
        Node node{id, both ? "Y" : "X", ToolConfiguration{key<ToolTypeId>(conditions::tool_id), 1},
            {{key<ParameterId>("conditions"), {take(conditions::encode_rows(checks))}}}};
        for (const auto& row : checks) {
            node.bindings.push_back({row.id, {ConfigValue::integer(both || row.id == checks.front().id ? 1 : 2)},
                BindingCardinality::SingleSource, ConversionKind::WrapOptional});
        }
        return node;
    };
    const Subscription a{key<InputId>("a"), Scalar::Integer, true};
    const Subscription b{key<InputId>("b"), Scalar::Integer, true};
    const auto index = key<InputId>("which");
    const auto formatter = [&](NodeId id, NodeId selector) {
        const Configuration config{{Row{{Array{{a, b}, ";", index}}}}};
        const auto ref = [&](NodeId origin, const char* port) { return OutputReference{flow, origin, key<OutputId>(port), {}}; };
        return Node{id, id == first ? "First" : "Second", ToolConfiguration{key<ToolTypeId>(tool_id), version},
            {{key<ParameterId>("settings"), {take(encode(config))}}, {a.id, {ref(x, "condition_statuses")}},
             {b.id, {ref(y, "condition_statuses")}}, {index, {ref(selector, "result_int")}}}};
    };
    Workflow test{flow, "Paired", {key<SchemaId>("format.paired"), 1},
        {producer(x, false), producer(y, true), formatter(first, x), formatter(second, y)},
        {{fresh<ControlLinkId>(), x, {}, y}, {fresh<ControlLinkId>(), y, {}, first},
         {fresh<ControlLinkId>(), first, {}, second}}, {}, {x}};
    Solution model{fresh<SolutionId>(), "Paired", files::solution_format_version, 1, {test}};
    std::uint64_t revision{};
    const auto run = [&](const Solution& config, bool mismatch = false) {
        const auto snapshot = take(ConfigSnapshot::capture(config, registry.descriptors(),
            {engine->session(), take(RuntimeIdFactory::from_value<ConfigSnapshotId>(++revision))}));
        const auto request = take(RunRequest::create(snapshot, WorkflowTarget{flow}, {},
            {TriggerKind::Manual, key<SchemaId>("format.paired")}));
        auto submitted = engine->submit(request);
        if (const auto* rejected = std::get_if<RunRejected>(&submitted)) { throw std::runtime_error(rejected->diagnostic.message); }
        const auto handle = std::get<RunHandle>(submitted);
        const auto done = take(handle.wait(RunWaitTarget::Quiescence, std::chrono::steady_clock::now() + 5s)).progress;
        const auto result = [&](NodeId id) {
            const auto found = std::ranges::find(done.nodes, id, &RunNodeProgress::node);
            check(found != done.nodes.end() && found->invocation, "Expected formatting invocation.");
            return take(handle.lookup(*found->invocation)).value();
        };
        if (mismatch) {
            const auto failed = result(first);
            const auto* text = failed.output(key<OutputId>("text"));
            check(done.status == ExecutionStatus::Failed && (!text || !std::holds_alternative<DataValue>(text->content)),
                  "Failed array published old text.");
            check(std::ranges::find(done.nodes, second, &RunNodeProgress::node)->invocation == std::nullopt,
                  "Failure did not stop the downstream node.");
            return;
        }
        check(done.status == ExecutionStatus::Succeeded, "Paired sources failed.");
        for (const auto& [id, expected] : {std::pair{first, "(1;1)"}, std::pair{second, "(0;1)"}}) {
            const auto record = result(id);
            check(*std::get<DataValue>(record.output(key<OutputId>("text"))->content).as_string() == expected,
                  "Dynamic index or array was bound to a different source.");
        }
    };
    run(model);
    auto& nodes = model.workflows.front().nodes;
    nodes[1] = producer(y, true, true);
    run(model, true);
    nodes[1] = producer(y, true);
    for (auto& node : nodes) { node.name += " renamed"; }
    std::ranges::reverse(nodes);
    struct Scratch {
        fs::path path = fs::temp_directory_path() / ("visionpro-format-" + fresh<MessageId>().to_string());
        ~Scratch() { std::error_code ignored; fs::remove_all(path, ignored); }
    } scratch;
    take(files::write_new_solution(scratch.path, model));
    const auto reopened = take(files::load_solution(scratch.path, registry));
    check(reopened.diagnostics().empty(), "Reopened format failed validation.");
    run(reopened.solution());
}

void branch_runs()
{
    const auto registry = take(ToolRegistry::create(std::array{registration(), branch::registration()}));
    const auto engine = take(WorkflowEngine::create(registry));
    const auto flow_id = fresh<WorkflowId>();
    const auto choose = fresh<NodeId>(), a = fresh<NodeId>(), b = fresh<NodeId>(), merge = fresh<NodeId>();
    const auto flag = key<InputId>("value");
    const auto port = key<OutputId>("text");
    const auto yes = key<ControlOutputId>("first"), no = key<ControlOutputId>("second");
    const auto type = key<ToolTypeId>(tool_id);
    const auto rules = [&](Row row) { return Binding{key<ParameterId>("settings"),{take(encode(Configuration{{row}}))}}; };
    const Subscription first{key<InputId>("a")},second{key<InputId>("b")};
    const auto subscribe = [&](InputId id, NodeId producer) {
        return Binding{id,{OutputReference{flow_id,producer,port,{}}}};
    };
    const std::vector<branch::Route> routes{{yes,"A",0},{no,"B",1}};
    const Node split{choose,"分支",ToolConfiguration{key<ToolTypeId>(branch::tool_id),1},
        {{flag,{ScopedInputReference{flow_id,{},flag,{}}}}, {key<ParameterId>("mode"),{branch::mode_value(branch::Mode::Bit)}},
         {key<ParameterId>("routes"),{take(branch::encode_routes(routes))}}}};
    const Node left{a,"A",ToolConfiguration{type,version},{rules(Row{{std::string("NG")}})}};
    const Node right{b,"B",ToolConfiguration{type,version},{rules(Row{{std::string("B")}})}};
    Node formatter{merge,"结果",ToolConfiguration{type,version},
        {rules(Row{{first,std::string(";"),second}}), subscribe(first.id,a), subscribe(second.id,b)}};
    InputDescriptor parameter{flag,"flag",DataType::integer()};
    Workflow flow{flow_id,"合并",{key<SchemaId>("format.test"),1,{parameter}},{split,left,right,formatter},
        {{fresh<ControlLinkId>(),choose,yes,a},{fresh<ControlLinkId>(),choose,no,b},
         {fresh<ControlLinkId>(),a,{},merge},{fresh<ControlLinkId>(),b,{},merge}}, {},{choose}};
    Solution model{fresh<SolutionId>(),"消息",1,1,{flow}};
    std::uint64_t revision{};
    const auto capture = [&] {
        return take(ConfigSnapshot::capture(model,registry.descriptors(),{engine->session(),take(RuntimeIdFactory::from_value<ConfigSnapshotId>(++revision))}));
    };
    const auto run = [&](const ConfigSnapshot& snapshot, int mask) {
        auto request = take(RunRequest::create(snapshot,WorkflowTarget{flow_id},{{flag,DataValue::integer(mask)}},
                                               {TriggerKind::Manual,key<SchemaId>("format.test")}));
        auto submitted = engine->submit(request);
        if (const auto* e = std::get_if<RunRejected>(&submitted)) { throw std::runtime_error(e->diagnostic.message); }
        auto handle = std::get<RunHandle>(std::move(submitted));
        check(take(handle.wait(RunWaitTarget::Quiescence,std::chrono::steady_clock::now()+5s)).outcome == RunWaitOutcome::Satisfied,
              "Formatting run did not finish.");
        return handle;
    };
    const auto snapshot = capture();
    for (int mask : {3,1,2,3}) {
        const auto handle=run(snapshot,mask);
        const auto done=take(handle.inspect());
        if (mask!=3) {
            const auto missing=mask==1?second.id:first.id;
            check(done.status==ExecutionStatus::Failed && std::ranges::any_of(done.diagnostics,[&](const auto& d){
                return d.code==ErrorCode::InputUnavailable && d.location.input==missing;
            }),"Missing subscription did not fail the current invocation.");
            continue;
        }
        const std::string expected="NG;B";
        const auto business = *take(handle.lookup(*std::ranges::find(done.nodes,a,&RunNodeProgress::node)->invocation));
        check(*std::get<DataValue>(business.output(key<OutputId>("module_status"))->content).as_int64() == 1 &&
              *std::get<DataValue>(business.output(key<OutputId>("elapsed_ms"))->content).as_float64() >= 0, "NG is valid business text.");
        check(done.status==ExecutionStatus::Succeeded,"Both sources should be available.");
        const auto call = std::ranges::find(done.nodes,merge,&RunNodeProgress::node);
        const auto record = *take(handle.lookup(*call->invocation));
        const auto value = [&](std::string_view name) -> const DataValue& { return std::get<DataValue>(record.output(key<OutputId>(name))->content); };
        check(*value("text").as_string() == expected && *value("module_status").as_int64() == 1 &&
              record.data().judgement == Judgement::NotEvaluated && record.data().selected_control_outputs.empty(),
              "Each run must concatenate only its own selected results in configured order.");
        check(record.data().elapsed && *value("elapsed_ms").as_float64() == std::chrono::duration<double,std::milli>(*record.data().elapsed).count(),
              "Output and history durations differ.");
    }
}
} // namespace

int main()
{
    try {
        scalars();
        arrays_and_control_text();
        paired_bindings();
        branch_runs();
        std::cout << "Formatting scalars, lists, control characters and strict subscriptions passed.\n";
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
