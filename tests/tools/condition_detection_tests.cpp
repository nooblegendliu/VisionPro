#include "condition_detection.hpp"

#include <visionpro/core/id_factory.hpp>
#include <visionpro/core/runtime_id_factory.hpp>
#include <visionpro/core/schema_id_factory.hpp>
#include <visionpro/workflow/result_store.hpp>
#include <visionpro/workflow/validation.hpp>
#include <visionpro/workflow/workflow_engine.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <iostream>
#include <limits>
#include <stdexcept>

namespace {
using namespace visionpro::core;
using namespace visionpro::workflow;
namespace detection = visionpro::tools::condition_detection;
using namespace std::chrono_literals;

void check(bool condition, std::string_view message)
{ if (!condition) { throw std::runtime_error(std::string(message)); } }

template<class T> T take(Result<T> result)
{
    if (const auto* issue = std::get_if<Diagnostic>(&result)) { throw std::runtime_error(issue->message); }
    return std::get<T>(std::move(result));
}
template<SchemaIdentity T> T key(std::string_view s) { return take(SchemaIdFactory::parse<T>(s)); }
template<UuidIdentity T> T id() { return take(IdFactory::generate<T>()); }

struct Fixture {
    ToolRegistration entry = detection::registration();
    ToolRegistry registry = take(ToolRegistry::create(std::span{&entry, 1}));
    std::unique_ptr<WorkflowEngine> engine = take(WorkflowEngine::create(registry));
    WorkflowId workflow = id<WorkflowId>();
    NodeId node = id<NodeId>();
    SolutionId solution = id<SolutionId>();
    SchemaId schema = key<SchemaId>("condition.fixture");
    InputId count = key<InputId>("count"), area = key<InputId>("area");
    InputId row1 = key<InputId>("condition_a"), row2 = key<InputId>("condition_b");
    static constexpr auto exact = std::numeric_limits<std::int64_t>::max();
    static constexpr double endpoint = 1.0000000000000002;
    std::vector<detection::Row> rows{
        {row1, "Int0", "数量", IntegerRange{exact, exact}}, {row2, "Float0", "面积", RealRange{-1, endpoint}}};
    std::uint64_t revision{};

    Result<ConfigSnapshot> capture(bool all, std::vector<Binding> limits = {})
    {
        const auto mode = std::ranges::find(entry.descriptor.parameters, key<ParameterId>("judge_mode"), &ParameterDescriptor::id);
        std::vector<Binding> bindings{
            {mode->id, {take(ConfigValue::enumeration(mode->type, key<EnumMemberId>(all ? "All" : "Any")))}},
            {key<ParameterId>("conditions"), {take(detection::encode_rows(rows))}},
            {row1, {ScopedInputReference{workflow, {}, count, {}}}, BindingCardinality::SingleSource, ConversionKind::WrapOptional},
            {row2, {ScopedInputReference{workflow, {}, area, {}}}}};
        bindings.insert(bindings.end(), limits.begin(), limits.end());
        InputDescriptor count_port{count, "Count", DataType::integer(), true, {}, {}, {}, {}};
        InputDescriptor area_port{area, "Area", DataType::optional(DataType::real()), true, {}, {}, {}, {}};
        const Node subject{node, "Condition detection", ToolConfiguration{entry.descriptor.id, 1}, std::move(bindings)};
        const Workflow flow{workflow, "Detection", {schema, 1, {count_port, area_port}}, {subject}, {}, {}, {node}};
        const Solution model{solution, "Condition test", 1, 1, {flow}};
        return ConfigSnapshot::capture(model, registry.descriptors(),
            {engine->session(), take(RuntimeIdFactory::from_value<ConfigSnapshotId>(++revision))});
    }

    RunHandle run(const ConfigSnapshot& snapshot, std::int64_t n, std::optional<double> value)
    {
        const auto actual = value ? DataValue::some(take(DataValue::real(*value))) : DataValue::none(DataType::real());
        auto request = take(RunRequest::create(snapshot, WorkflowTarget{workflow},
            {{count, DataValue::integer(n)}, {area, actual}}, {TriggerKind::Manual, schema}));
        auto submitted = engine->submit(request);
        if (const auto* refused = std::get_if<RunRejected>(&submitted)) { throw std::runtime_error(refused->diagnostic.message); }
        auto handle = std::get<RunHandle>(submitted);
        check(take(handle.wait(RunWaitTarget::Quiescence, std::chrono::steady_clock::now() + 5s)).outcome ==
              RunWaitOutcome::Satisfied, "Condition run did not finish.");
        return handle;
    }
};

const DataValue& output(const NodeResult& record, std::string_view id)
{ return std::get<DataValue>(record.output(key<OutputId>(id))->content); }

NodeResult result(const RunHandle& handle)
{
    const auto progress = take(handle.inspect());
    if (!progress.diagnostics.empty()) { throw std::runtime_error(progress.diagnostics.front().message); }
    check(progress.status == ExecutionStatus::Succeeded && progress.nodes.front().invocation, "Detection was not invoked.");
    return *take(handle.lookup(*progress.nodes.front().invocation));
}

void expect(const NodeResult& record, bool overall, bool first, bool second)
{
    check(record.data().status == ExecutionStatus::Succeeded && record.data().judgement == (overall ? Judgement::OK : Judgement::NG),
          "Detection judgement and execution status must remain distinct.");
    check(*output(record, "module_status").as_int64() == (overall ? 1 : 0)
          && *output(record, "result_int").as_int64() == (overall ? 1 : 0)
          && *output(record, "result_text").as_string() == (overall ? "OK" : "NG"), "Overall output disagreement.");
    const auto& statuses = *output(record, "condition_statuses").elements();
    const auto& results = *output(record, "condition_results").elements();
    const auto& details = *output(record, "details").elements();
    check(statuses.size() == 2 && results.size() == 2 && details.size() == 2, "All rows must publish even after a decisive row.");
    std::size_t index = 0;
    for (bool row : {first, second}) {
        check(*statuses[index].as_int64() == (row ? 1 : 0) && *results[index].as_string() == (row ? "OK" : "NG")
              && *details[index].field(key<FieldId>("result")) == results[index]
              && *details[index].field(key<FieldId>("index"))->as_int64() == static_cast<std::int64_t>(index),
              "Per-row result alignment is incorrect.");
        ++index;
    }
    check(record.data().elapsed && *output(record, "elapsed_ms").as_float64() ==
          std::chrono::duration<double, std::milli>(*record.data().elapsed).count(), "Elapsed output differs from run history.");
    check(record.data().selected_control_outputs.empty(), "Detection unexpectedly chose a route.");
}

void stop_on_real_detection()
{
    Fixture f;
    auto draft = take(f.capture(true)).solution();
    auto& flow = draft.workflows.front();
    auto successor = flow.nodes.front();
    successor.id = id<NodeId>();
    successor.name = "Downstream";
    flow.nodes.push_back(successor);
    flow.control_links.push_back({id<ControlLinkId>(), f.node, {}, successor.id});
    for (const bool stop : {false, true}) {
        flow.run_policy.stop_on_ng = stop;
        const auto snapshot = take(ConfigSnapshot::capture(draft, f.registry.descriptors(),
            {f.engine->session(), take(RuntimeIdFactory::from_value<ConfigSnapshotId>(++f.revision))}));
        const auto handle = f.run(snapshot, 0, f.endpoint);
        const auto trace = take(handle.inspect());
        expect(result(handle), false, false, true);
        check(trace.quiescent && trace.policy_stop.has_value() == stop && trace.end_continuous == stop &&
            trace.call_order.size() == (stop ? 1 : 2), "A real NG can stop new dispatch without losing valid results.");
        if (stop) {
            check(trace.policy_stop->invocation == trace.nodes.front().invocation &&
                trace.policy_stop->workflow == f.workflow && !trace.nodes.back().invocation &&
                trace.nodes.back().skip_reason == NodeSkipReason::BusinessNG &&
                trace.control_links.front().close_reason == ControlCloseReason::BusinessNG,
                "An unstarted successor cannot inherit a result from a previous run.");
        }
    }
}

void numeric_and_history(Fixture& f)
{
    const auto all = take(f.capture(true));
    const auto any = take(f.capture(false));
    const auto old_handle = f.run(all, f.exact, f.endpoint);
    expect(result(old_handle), true, true, true);
    const auto outside = std::nextafter(f.endpoint, 2.);
    struct Case { std::int64_t integer; double real; bool first, second, all_ok, any_ok; };
    const Case truth_table[]{
        {f.exact, f.endpoint, true, true, true, true},
        {f.exact, outside, true, false, false, true},
        {f.exact - 1, -1., false, true, false, true},
        {f.exact - 1, -2., false, false, false, false}
    };
    for (const auto& c : truth_table) {
        expect(result(f.run(all, c.integer, c.real)), c.all_ok, c.first, c.second);
        expect(result(f.run(any, c.integer, c.real)), c.any_ok, c.first, c.second);
    }
    const auto absent = f.run(any, f.exact, {});
    const auto missing = take(absent.inspect());
    check(missing.status == ExecutionStatus::Failed && std::ranges::any_of(missing.diagnostics, [&](const auto& d) {
        return d.code == ErrorCode::InputUnavailable && d.location.input == f.row2;
    }), "Any must reject a missing second value even when the first row passed.");
    check(missing.call_order.empty() && !missing.nodes.front().invocation,
          "A missing required input must not dispatch the detection.");
    auto call = result(old_handle).data().identity.invocation;
    const auto wrong_run = absent.lookup(call);
    check(std::get<Diagnostic>(wrong_run).code == ErrorCode::ResultIdentityMismatch, "A failed run exposed an older call.");
    call.workflow_run = absent.identity().run;
    check(!take(absent.lookup(call)), "The failed round unexpectedly published a detection result.");

    f.rows.front().range = IntegerRange{0, 0};
    f.rows.front().comment = "更改";
    std::ranges::reverse(f.rows);
    const auto current = result(f.run(take(f.capture(true)), f.exact, f.endpoint));
    expect(current, false, true, false);
    const auto retained = result(old_handle);
    const auto& int_detail = output(retained, "details").elements()->at(0);
    const auto& real_detail = output(retained, "details").elements()->at(1);
    const auto* numbers = int_detail.field(key<FieldId>("integer_values"))->optional_value();
    check(numbers && *numbers->field(key<FieldId>("actual"))->as_int64() == f.exact
          && *numbers->field(key<FieldId>("minimum"))->as_int64() == f.exact
          && *int_detail.field(key<FieldId>("condition_id"))->as_string() == f.row1.text()
          && *int_detail.field(key<FieldId>("comment"))->as_string() == "数量"
          && !int_detail.field(key<FieldId>("real_values"))->optional_value(), "History lost its integer configuration or identity.");
    const auto* reals = real_detail.field(key<FieldId>("real_values"))->optional_value();
    check(reals && *reals->field(key<FieldId>("actual"))->as_float64() == f.endpoint
          && !real_detail.field(key<FieldId>("integer_values"))->optional_value(), "Real history lost precision.");
}

void dynamic_limits()
{
    Fixture f;
    const auto lower = detection::minimum_input(f.row1), upper = detection::maximum_input(f.row2);
    const auto absent = take(f.capture(false, {{lower, {ConfigValue::none(DataType::integer())}}}));
    const auto unavailable = validate_solution(absent.solution(), f.registry.descriptors());
    const auto* issue = std::get_if<Diagnostic>(&unavailable);
    check(issue && issue->code == ErrorCode::InputUnavailable && issue->location.input == lower,
          "A bound but absent lower limit must not fall back to a passing manual value.");

    const std::vector<RunInput> measurements{
        {f.row1, DataValue::some(DataValue::integer(f.exact))},
        {f.row2, DataValue::some(take(DataValue::real(f.endpoint)))}};
    const auto debug = [&](const ConfigSnapshot& snapshot) {
        return RunRequest::create(snapshot, NodeTarget{f.workflow, f.node}, measurements, {TriggerKind::Manual, f.schema});
    };
    const std::vector<Binding> limits{
        {lower, {ScopedInputReference{f.workflow, {}, f.count, {}}}, BindingCardinality::SingleSource, ConversionKind::WrapOptional},
        {upper, {ScopedInputReference{f.workflow, {}, f.area, {}}}}};
    check(std::holds_alternative<RunRequest>(debug(take(f.capture(true))))
          && std::get<Diagnostic>(debug(take(f.capture(true, limits)))).code == ErrorCode::InputUnavailable,
          "Independent runs may omit only unsubscribed endpoints.");
    f.rows[0].range = IntegerRange{f.exact, f.exact - 1};
    f.rows[1].range = RealRange{1., -1.};
    const auto snapshot = take(f.capture(false, limits));
    const auto initial = f.run(snapshot, f.exact - 1, f.endpoint);
    const auto retained = result(initial);
    expect(retained, true, true, true);
    const auto& rows = *output(retained, "details").elements();
    const auto* integers = rows.front().field(key<FieldId>("integer_values"))->optional_value();
    const auto* reals = rows.back().field(key<FieldId>("real_values"))->optional_value();
    check(*integers->field(key<FieldId>("minimum"))->as_int64() == f.exact - 1
          && *integers->field(key<FieldId>("maximum"))->as_int64() == f.exact - 1
          && *reals->field(key<FieldId>("minimum"))->as_float64() == 1.
          && *reals->field(key<FieldId>("maximum"))->as_float64() == f.endpoint,
          "Run details must retain the exact effective limits for this invocation.");

    for (const auto terminal : {ExecutionStatus::Cancelled, ExecutionStatus::TimedOut}) {
        ResultStore store(snapshot.identity().session);
        const auto& id = retained.data().identity;
        take(store.insert(snapshot, take(NodeResult::create({id, terminal, Judgement::NotEvaluated, {}, {}}))));
        const auto record = take(store.lookup(id.run, id.invocation));
        check(record && !record->output(key<OutputId>("module_status")),
              "Cancellation or timeout must not synthesize a condition judgement.");
    }

    const auto inverted = [&](std::int64_t n, double area, InputId id) {
        const auto handle = f.run(snapshot, n, area);
        const auto progress = take(handle.inspect());
        check(progress.status == ExecutionStatus::Failed && std::ranges::any_of(progress.diagnostics, [&](const auto& d) {
            return d.code == ErrorCode::ConstraintViolation && d.location.input == id;
        }), "Invalid effective limits must fail at the subscribed endpoint, including in Any mode.");
        if (const auto& invocation = progress.nodes.front().invocation) {
            const auto record = take(handle.lookup(*invocation));
            check(record && record->data().judgement == Judgement::NotEvaluated
                  && std::ranges::none_of(record->data().outputs, [](const auto& slot) {
                      return std::holds_alternative<DataValue>(slot.content);
                  }), "A failed comparison must not publish module status or partial results.");
        }
    };
    inverted(f.exact, f.endpoint, lower);
    inverted(f.exact - 1, std::nextafter(1., 0.), upper);
    expect(result(f.run(snapshot, f.exact - 2, 1.)), true, true, true);
    check(output(result(initial), "details") == output(retained, "details"), "Later runs changed recorded limits.");

    std::ranges::reverse(f.rows);
    expect(result(f.run(take(f.capture(true, limits)), f.exact - 1, f.endpoint)), true, true, true);
    check(std::holds_alternative<Diagnostic>(validate_solution(take(f.capture(true)).solution(), f.registry.descriptors())),
          "Removing subscriptions must reactivate validation of the retained manual limits.");
}

void invalid_configuration(Fixture& f)
{
    const auto field = std::ranges::find(f.entry.descriptor.parameters, key<ParameterId>("conditions"), &ParameterDescriptor::id);
    const auto encoded = take(detection::encode_rows(f.rows));
    const auto decoded = take(detection::decode_rows(encoded));
    check(take(detection::encode_rows(decoded)) == encoded, "Condition definitions must round trip exactly.");
    auto empty = validate_parameter_value(*field, take(detection::encode_rows({})));
    check(std::get<Diagnostic>(empty).code == ErrorCode::MissingRequiredValue, "No conditions must fail preflight.");
    f.rows.front().range = RealRange{3., -1.};
    const auto inverted = validate_solution(take(f.capture(true)).solution(), f.registry.descriptors());
    const auto* issue = std::get_if<Diagnostic>(&inverted);
    check(issue && issue->code == ErrorCode::ConstraintViolation && issue->location.parameter == field->id
          && !issue->location.path.empty() && std::get<DiagnosticElementIndex>(issue->location.path.front()).value == 0,
          "Inverted range was not diagnosed against the configured row before execution.");
    auto duplicate = take(ConfigValue::list(*encoded.type().element_type(), {encoded.elements()->front(), encoded.elements()->front()}));
    const auto invalid = validate_parameter_value(*field, duplicate);
    check(std::get<Diagnostic>(invalid).code == ErrorCode::DuplicateIdentity, "Duplicate IDs must fail validation.");
    auto fields = *encoded.elements()->front().fields();
    auto real = std::ranges::find(fields, key<FieldId>("real_range"), &ConfigFieldValue::id);
    real->value = ConfigValue::none(*real->value.type().element_type());
    const auto malformed = take(ConfigValue::record(*encoded.type().element_type(), fields));
    auto wrong_branch = validate_parameter_value(*field, take(ConfigValue::list(malformed.type(), {malformed})));
    check(std::get<Diagnostic>(wrong_branch).code == ErrorCode::InvalidValue, "Real rows must carry real limits.");
    f.rows[0].id = key<InputId>(std::string(128, 'a'));
    const auto longest = take(detection::decode_rows(take(detection::encode_rows(f.rows))));
    check(detection::minimum_input(longest.front().id) != detection::maximum_input(longest.front().id),
          "Maximum-length legacy keys must still support independent endpoints.");
    f.rows[1].id = detection::minimum_input(f.rows[0].id);
    check(std::get<Diagnostic>(detection::encode_rows(f.rows)).code == ErrorCode::DuplicateIdentity,
          "A measurement key cannot shadow a generated endpoint.");
}
} // namespace

int main()
{
    try {
        Fixture f;
        numeric_and_history(f);
        stop_on_real_detection();
        invalid_configuration(f);
        dynamic_limits();
        std::cout << "Condition detection ranges, bindings, validation and history passed.\n";
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
