#include "formatting.hpp"
#include "integer_branch.hpp"

#include <visionpro/core/id_factory.hpp>
#include <visionpro/core/runtime_id_factory.hpp>
#include <visionpro/core/schema_id_factory.hpp>
#include <visionpro/workflow/workflow_engine.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <iostream>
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
Rule field(std::string_view id, Scalar type, std::string_view spec)
{
    Rule rule{key<InputId>(id)};
    rule.type = type;
    rule.format = take(parse_spec(spec));
    return rule;
}
Rule literal(std::string_view id, std::string_view text)
{
    auto rule = field(id, Scalar::String, "s");
    rule.constant = take(ConfigValue::string(text));
    return rule;
}
Group group(std::string_view id, std::vector<Rule> rules)
{ return {key<SchemaId>(id), std::string(id), std::move(rules)}; }
std::string render(const Configuration& c, const std::vector<FixedToolInput>& inputs = {})
{ return take(render_format(take(compile_format(c)), inputs)); }
FixedToolInput input(const Rule& r, DataValue v) { return {r.id, DataValue::some(std::move(v))}; }

void scalars()
{
    const auto sn = field("serial", Scalar::String, "s"), verdict = field("result", Scalar::String, "s");
    auto count = field("count", Scalar::Integer, "d"), area = field("area", Scalar::Real, ".3f");
    Configuration c{{group("inspection", {literal("l1","SN="),sn,literal("l2",",RESULT="),verdict,
        literal("l3",",COUNT="),count,literal("l4",",AREA="),area})}};
    c.terminator = Terminator::CRLF;
    check(render(c, {input(sn, take(DataValue::string("000123"))), input(verdict, take(DataValue::string("NG"))),
        input(count, DataValue::integer(3)), input(area, take(DataValue::real(62)))}) == "SN=000123,RESULT=NG,COUNT=3,AREA=62.000\r\n",
        "Mixed inspection message must match byte-for-byte.");
    area.format = take(parse_spec("%10.3f"));
    count.format = take(parse_spec("6d"));
    auto constant = area;
    constant.id = key<InputId>("constant");
    constant.constant = take(ConfigValue::real(1.14));
    auto big = field("big", Scalar::Integer, "3d");
    big.constant = ConfigValue::integer(std::numeric_limits<std::int64_t>::max());
    c = {{group("numbers",{area,literal("divide1","|"),constant,literal("divide2","|"),count,literal("divide3","|"),big})}};
    const std::vector<FixedToolInput> values{input(area, take(DataValue::real(1.14))), input(count, DataValue::integer(-12))};
    check(render(c, values) == "000001.140|000001.140|-00012|9223372036854775807", "Zero padding or Int64 precision changed.");
    c.zero_fill = false;
    check(render(c, values) == "     1.140|     1.140|   -12|9223372036854775807", "Space padding must respect signed width.");
    area.constant = take(ConfigValue::real(62.));
    area.format = take(parse_spec(".1E"));
    auto general = area;
    general.id = key<InputId>("general");
    general.format = take(parse_spec(".3g"));
    c.groups = {group("forms",{area, literal("bar","|"),general})};
    check(render(c) == "6.2E+01|62", "Float formats must use locale-independent significant/exponent rendering.");
    for (auto invalid : {"%*d",".3s","0.0g","1.f","%n","999999999999d","2.3.4f","d%d"}) {
        check(std::holds_alternative<Diagnostic>(parse_spec(invalid)), "Invalid format shorthand was accepted.");
    }
    auto entry = registration();
    entry.descriptor.parameters.clear();
    const auto incomplete = take(ToolExecutionConfiguration::create({fresh<SolutionSessionId>(),
        take(RuntimeIdFactory::from_value<ConfigSnapshotId>(1)),fresh<WorkflowId>(),fresh<NodeId>(),entry.descriptor,{}, {}}));
    check(std::get<Diagnostic>(entry.factory->create(incomplete)).code == ErrorCode::InvalidDescriptor,
          "A direct factory caller with a mismatched descriptor must receive a diagnostic.");
}

void arrays_and_control_text()
{
    auto array = field("array",Scalar::Integer,"d");
    array.list = true;
    const auto numbers = take(DataValue::list(DataType::integer(), {DataValue::integer(10), DataValue::integer(20), DataValue::integer(30)}));
    for (const auto& [selector, expected] : {std::pair{"*","10,20,30"}, {"2,0,9","30,10"}, {"2,0,2","30,10,30"},
            {"1~99","20,30"},{"~1","10,20"},{"9~",""}}) {
        array.selection = selector;
        check(render({{group("list",{array})}}, {input(array,numbers)}) == expected, "Unexpected list selection.");
    }
    for (auto invalid : {"-1", "2~0", "1,2x", "1,"}) {
        array.selection = invalid;
        check(std::holds_alternative<Diagnostic>(compile_format({{group("list",{array})}})), "Invalid list index was accepted.");
    }
    auto words = field("words", Scalar::String, "2s");
    words.string_split = ",";
    words.array_separator = "/";
    words.selection = "2,0,3,1";
    using namespace std::string_literals;
    const auto raw = "C:\\temp\\part.png\t\0"s;
    auto raw_text = field("raw", Scalar::String, "s");
    Configuration c{{group("split",{words}),group("source",{raw_text})}, false, true, "|", Terminator::LF};
    check(render(c, {input(words,take(DataValue::string("甲,,乙,"))),input(raw_text,take(DataValue::string(raw)))})
          == " 乙/ 甲/  /  |" + raw + "\n", "UTF-8 scalar width, empty split fields, NUL or literal backslashes were changed.");
    array.selection = "*";
    c = {{group("list",{array})}, false,true,"|",Terminator::CRLF};
    check(render(c,{input(array,take(DataValue::list(DataType::integer(),{})))}).empty(), "Empty content must not produce a lone ending.");
    c.groups.push_back(group("tail",{literal("label","x\r\n")}));
    check(render(c,{input(array,take(DataValue::list(DataType::integer(),{})))}) == "|x\r\n\r\n",
        "An empty array is present and explicitly configured duplicate endings remain intact.");
    auto encoded = take(encode_groups(c.groups));
    check(take(encode_groups(take(decode_groups(encoded)))) == encoded, "Typed format groups failed to roundtrip.");
    auto strings = field("strings", Scalar::String, "s");
    strings.list = true;
    strings.array_separator = "/";
    const auto words_list = take(DataValue::list(DataType::string(), {take(DataValue::string("甲,乙")),take(DataValue::string("丙"))}));
    check(render({{group("texts",{strings})}}, {input(strings,words_list)}) == "甲,乙/丙", "String list elements must not be split implicitly.");
    c.groups = {group("empty",{})};
    check(render(c).empty(), "An explicitly configured empty group must not produce a lone terminator.");
}

void optional_sources()
{
    auto measurement = field("optional", Scalar::Real, "f");
    measurement.optional = true;
    Configuration c{{group("head",{literal("only","A")}),group("measure",{literal("label","B="),measurement})},
        true,true,";",Terminator::None};
    const DataValue absent = DataValue::none(source_type(measurement));
    check(render(c, {{measurement.id,absent}}) == "A", "Unselected group retained its label or separator.");
    c.groups.erase(c.groups.begin());
    c.terminator = Terminator::CRLF;
    check(render(c, {{measurement.id,absent}}).empty(), "All groups skipped must leave the message empty.");
    const auto program = take(compile_format(c));
    const std::vector<FixedToolInput> none{input(measurement,DataValue::none(DataType::real()))};
    check(std::get<Diagnostic>(render_format(program,none)).code == ErrorCode::InputUnavailable,
          "A present producer with no measurement must fail, even with combine enabled.");
    check(std::get<Diagnostic>(render_format(program,{})).code == ErrorCode::InputUnavailable,
          "Unresolved input in draft preview cannot pass as an unselected branch.");
    check(render(c, {input(measurement,DataValue::some(take(DataValue::real(0))))}) == "B=0.000\r\n",
          "Some(Some(0)) is an actual measurement.");
    auto active = field("active", Scalar::String, "s");
    c.groups.front().rules.push_back(active);
    check(render(c, {{measurement.id,absent}, input(active,take(DataValue::string("present")))}) == "B=present\r\n",
          "A partially selected group retains its configured literal fragments.");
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
    const auto rules_id = key<ParameterId>("groups");
    const auto rules = [&](std::vector<Group> groups) { return Binding{rules_id,{take(encode_groups(groups))}}; };
    const auto first = field("a", Scalar::String,"s"), second = field("b", Scalar::String,"s");
    const auto subscribe = [&](InputId id, NodeId producer) {
        return Binding{id,{OutputReference{flow_id,producer,port,{}}}, BindingCardinality::SingleSource,
            ConversionKind::WrapOptional, {{MissingReason::NotSelected}}};
    };
    const std::vector<branch::Route> routes{{yes,"A",0},{no,"B",1}};
    const Node split{choose,"分支",ToolConfiguration{key<ToolTypeId>(branch::tool_id),1},
        {{flag,{ScopedInputReference{flow_id,{},flag,{}}}}, {key<ParameterId>("mode"),{branch::mode_value(branch::Mode::Bit)}},
         {key<ParameterId>("routes"),{take(branch::encode_routes(routes))}}}};
    const Node left{a,"A",ToolConfiguration{type,1},{rules({group("left",{literal("alpha","A")})})}};
    const Node right{b,"B",ToolConfiguration{type,1},{rules({group("right",{literal("beta","B")})})}};
    Node formatter{merge,"结果",ToolConfiguration{type,1},
        {rules({group("A",{first}),group("B",{second})}), subscribe(first.id,a), subscribe(second.id,b),
         {key<ParameterId>("group_separator"),{take(ConfigValue::string(";"))}}}};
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
    auto strict = capture();
    auto failed = take(run(strict,1).inspect());
    check(failed.status == ExecutionStatus::Failed && std::ranges::any_of(failed.diagnostics,[&](auto& d) {
        return d.code == ErrorCode::InputUnavailable && d.location.input == second.id;
    }),"Without combine the unselected source must be reported.");
    model.workflows.front().nodes.back().bindings.push_back({key<ParameterId>("format_combine"),{ConfigValue::boolean(true)}});
    const auto snapshot = capture();
    for (const auto& [mask,expected] : {std::pair{1,"A"},{2,"B"},{3,"A;B"},{1,"A"}}) {
        const auto handle = run(snapshot,mask);
        const auto done = take(handle.inspect());
        check(done.status == ExecutionStatus::Succeeded, "Combined branch workflow did not succeed.");
        const auto call = std::ranges::find(done.nodes,merge,&RunNodeProgress::node);
        const auto record = *take(handle.lookup(*call->invocation));
        const auto value = [&](std::string_view name) -> const DataValue& { return std::get<DataValue>(record.output(key<OutputId>(name))->content); };
        check(*value("text").as_string() == expected && *value("module_status").as_int64() == 1 &&
              record.data().judgement == Judgement::NotEvaluated && record.data().selected_control_outputs.empty(),
              "Each run must concatenate only its own selected results in configured order.");
        check(record.data().elapsed && *value("elapsed_ms").as_float64() == std::chrono::duration<double,std::milli>(*record.data().elapsed).count(),
              "Output and history durations differ.");
    }
    auto& new_node = model.workflows.front().nodes.back();
    new_node.bindings.clear();
    // A newly inserted formatter has no configured rules. Even a requested CRLF leaves its output empty.
    new_node.bindings.push_back({key<ParameterId>("terminator"),{terminator_value(Terminator::CRLF)}});
    const auto empty_handle = run(capture(),1);
    const auto empty_run = take(empty_handle.inspect());
    check(empty_run.status == ExecutionStatus::Succeeded, "A formatter with default groups must execute.");
    const auto found = std::ranges::find(empty_run.nodes,merge,&RunNodeProgress::node);
    const auto empty_record = *take(empty_handle.lookup(*found->invocation));
    const auto* empty_text = std::get<DataValue>(empty_record.output(port)->content).as_string();
    check(empty_text && empty_text->empty(), "Default rules must emit a zero-byte string.");
}
} // namespace

int main()
{
    try {
        scalars();
        arrays_and_control_text();
        optional_sources();
        branch_runs();
        std::cout << "Formatting scalars, lists, control characters and branch combinations passed.\n";
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
