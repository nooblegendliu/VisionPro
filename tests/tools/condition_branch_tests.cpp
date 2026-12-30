#include "condition_branch.hpp"
#include "integer_branch.hpp"

#include <visionpro/core/id_factory.hpp>
#include <visionpro/core/runtime_id_factory.hpp>
#include <visionpro/core/schema_id_factory.hpp>
#include <visionpro/workflow/validation.hpp>
#include <visionpro/workflow/workflow_engine.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <iostream>
#include <limits>
#include <stdexcept>

namespace {
using namespace visionpro::core;
using namespace visionpro::workflow;
using namespace std::chrono_literals;
namespace branch = visionpro::tools::condition_branch;
namespace integer = visionpro::tools::integer_branch;

void check(bool ok, std::string_view message)
{ if (!ok) { throw std::runtime_error(std::string(message)); } }
template<class T> T take(Result<T> result)
{
    if (const auto* issue = std::get_if<Diagnostic>(&result)) { throw std::runtime_error(issue->message); }
    return std::get<T>(std::move(result));
}
template<SchemaIdentity T> T key(std::string_view name) { return take(SchemaIdFactory::parse<T>(name)); }
template<UuidIdentity T> T fresh() { return take(IdFactory::generate<T>()); }

struct Fixture {
    ToolRegistry tools = take(ToolRegistry::create(std::array{branch::registration(), integer::registration()}));
    std::unique_ptr<WorkflowEngine> engine = take(WorkflowEngine::create(tools));
    SolutionId solution = fresh<SolutionId>();
    WorkflowId flow = fresh<WorkflowId>();
    NodeId subject = fresh<NodeId>(), a = fresh<NodeId>(), b = fresh<NodeId>();
    InputId count = key<InputId>("count"), area = key<InputId>("area");
    ControlOutputId left = key<ControlOutputId>("left"), right = key<ControlOutputId>("right");
    static constexpr auto limit = std::numeric_limits<std::int64_t>::max();
    static constexpr double endpoint = 1.0000000000000002;
    std::vector<branch::Row> rows{
        {count, "int0", IntegerRange{limit, limit}, true, right},
        {area, "float0", RealRange{-1, endpoint}, true, left}};
    std::uint64_t revision{};

    Solution model() const
    {
        const auto sink = [&](NodeId id) {
            return Node{id, "Sink", ToolConfiguration{key<ToolTypeId>(integer::tool_id), 1},
                {{key<InputId>("value"), {ConfigValue::integer(0)}},
                 {key<ParameterId>("routes"), {take(integer::encode_routes(std::array{integer::Route{left, "End", 0}}))}}}};
        };
        const Node decision{subject, "条件分支", ToolConfiguration{key<ToolTypeId>(branch::tool_id), 1},
            {{key<ParameterId>("outlets"), {take(branch::encode_outlets(std::array{left, right}))}},
             {key<ParameterId>("rows"), {take(branch::encode_rows(rows))}},
             {count, {ScopedInputReference{flow, {}, count, {}}}, BindingCardinality::SingleSource, ConversionKind::WrapOptional},
             {area, {ScopedInputReference{flow, {}, area, {}}}}}};
        const Workflow workflow{flow, "Conditional", {key<SchemaId>("test.conditional"), 1,
            {{count, "Count", DataType::integer()}, {area, "Area", DataType::optional(DataType::real())}}},
            {decision, sink(a), sink(b)}, {{fresh<ControlLinkId>(), subject, left, a},
                                          {fresh<ControlLinkId>(), subject, right, b}}, {}, {subject}};
        return {solution, "Condition branch", 1, 1, {workflow}};
    }

    ConfigSnapshot capture(const Solution& model)
    {
        return take(ConfigSnapshot::capture(model, tools.descriptors(),
            {engine->session(), take(RuntimeIdFactory::from_value<ConfigSnapshotId>(++revision))}));
    }

    RunHandle run(const ConfigSnapshot& snapshot, std::int64_t n, std::optional<double> value)
    {
        const auto area_value = value ? DataValue::some(take(DataValue::real(*value))) : DataValue::none(DataType::real());
        auto request = take(RunRequest::create(snapshot, WorkflowTarget{flow},
            {{count, DataValue::integer(n)}, {area, area_value}}, {TriggerKind::Manual, key<SchemaId>("test.manual")}));
        auto submitted = engine->submit(request);
        if (const auto* refused = std::get_if<RunRejected>(&submitted)) { throw std::runtime_error(refused->diagnostic.message); }
        auto handle = std::get<RunHandle>(submitted);
        check(take(handle.wait(RunWaitTarget::Quiescence, std::chrono::steady_clock::now() + 5s)).outcome ==
              RunWaitOutcome::Satisfied, "Condition branch did not finish.");
        return handle;
    }
};

const RunNodeProgress& node(const RunProgress& progress, NodeId id)
{
    const auto it = std::ranges::find(progress.nodes, id, &RunNodeProgress::node);
    check(it != progress.nodes.end(), "Missing node in workflow progress.");
    return *it;
}

void expect(const Fixture& f, const RunHandle& run, const std::vector<ControlOutputId>& selected, std::string_view route)
{
    const auto progress = take(run.inspect());
    if (!progress.diagnostics.empty()) { throw std::runtime_error(progress.diagnostics.front().message); }
    const auto& invocation = node(progress, f.subject).invocation;
    check(progress.status == ExecutionStatus::Succeeded && invocation, "Branch not invoked.");
    const auto record = *take(run.lookup(*invocation));
    const auto output = [&](std::string_view name) -> const DataValue& {
        const auto* slot = record.output(key<OutputId>(name));
        check(slot != nullptr, "Missing condition branch output.");
        return std::get<DataValue>(slot->content);
    };
    check(record.data().judgement == Judgement::NotEvaluated && *output("module_status").as_int64() == 1,
          "Valid evaluation must report success even with no hits.");
    check(record.data().selected_control_outputs == selected && *output("branch_route").as_string() == route,
          "Selection must use stable outlets; route text must use this snapshot's target numbers in first-hit order.");
    check(record.data().elapsed && *output("elapsed_ms").as_float64() ==
          std::chrono::duration<double, std::milli>(*record.data().elapsed).count(), "Elapsed time mismatch.");
    for (const auto& link : {std::pair{f.left, f.a}, std::pair{f.right, f.b}}) {
        const bool hit = std::ranges::find(selected, link.first) != selected.end();
        check(node(progress, link.second).status == (hit ? ExecutionStatus::Succeeded : ExecutionStatus::Skipped),
              "Unexpected downstream execution.");
    }
}

void routes()
{
    Fixture f;
    const auto snapshot = f.capture(f.model());
    const auto both = f.run(snapshot, f.limit, f.endpoint);
    expect(f, both, {f.right, f.left}, "3,2");
    const auto above = std::nextafter(f.endpoint, 2.);
    expect(f, f.run(snapshot, f.limit - 1, above), {}, "");
    expect(f, f.run(snapshot, f.limit, above), {f.right}, "3");
    expect(f, f.run(snapshot, f.limit - 1, -1.), {f.left}, "2");

    f.rows.back().on_ok = false;
    auto reordered = f.model();
    reordered.workflows.front().run_policy.stop_on_ng = true;
    std::swap(reordered.workflows.front().nodes[1], reordered.workflows.front().nodes[2]);
    const auto ng = f.capture(reordered);
    const auto negative_route = f.run(ng, f.limit, above);
    expect(f, negative_route, {f.right, f.left}, "2,3");
    check(!take(negative_route.inspect()).policy_stop, "An NG route and integer zero do not constitute a judgement.");
    const auto failed = f.run(ng, f.limit, {});
    const auto missing = take(failed.inspect());
    check(missing.status == ExecutionStatus::Failed && std::ranges::any_of(missing.diagnostics, [&](const auto& issue) {
        return issue.code == ErrorCode::InputUnavailable && issue.location.input == f.area;
    }) && node(missing, f.a).status == ExecutionStatus::Skipped && node(missing, f.b).status == ExecutionStatus::Skipped,
          "Missing data is neither NG nor a partial selection.");
    const auto& invocation = node(missing, f.subject).invocation;
    check(invocation.has_value(), "An explicitly absent measurement must yield a failed call.");
    const auto record = *take(failed.lookup(*invocation));
    const auto* status = record.output(key<OutputId>("module_status"));
    const auto* route = record.output(key<OutputId>("branch_route"));
    check(status && *std::get<DataValue>(status->content).as_int64() == 0 &&
          record.data().selected_control_outputs.empty() && route &&
          std::get<NotProduced>(route->content).reason == OutputAbsenceReason::Failed,
          "Failure must publish status 0 without any business route.");
    f.rows.back().outlet = f.right;
    const auto duplicate = f.capture(f.model());
    expect(f, f.run(duplicate, f.limit, above), {f.right}, "3");
    expect(f, f.run(duplicate, f.limit - 1, above), {f.right}, "3");
    expect(f, both, {f.right, f.left}, "3,2");
}

void invalid_rows()
{
    Fixture f;
    auto check_row = [&](const Solution& model, ErrorCode code, std::string_view field) {
        const auto result = validate_solution(model, f.tools.descriptors());
        const auto* issue = std::get_if<Diagnostic>(&result);
        check(issue && issue->code == code && issue->location.parameter == key<ParameterId>("rows") &&
              issue->location.path == std::vector<DiagnosticPathStep>{DiagnosticElementIndex{1}, key<FieldId>(field)},
              "The invalid row and field should be diagnosed before running.");
    };
    f.rows.back().outlet = key<ControlOutputId>("disconnected");
    check_row(f.model(), ErrorCode::InvalidControlLink, "outlet");
    f.rows.back().outlet.reset();
    check_row(f.model(), ErrorCode::MissingRequiredValue, "outlet");
    f.rows.back().outlet = f.left;
    f.rows.back().range = RealRange{1, -1};
    check_row(f.model(), ErrorCode::ConstraintViolation, "real_range");
    f.rows.back().range = RealRange{0, std::numeric_limits<double>::infinity()};
    check(std::get<Diagnostic>(branch::encode_rows(f.rows)).code == ErrorCode::InvalidValue,
          "Non-finite endpoints accepted.");
    f.rows.clear();
    check(std::get<Diagnostic>(validate_solution(f.model(), f.tools.descriptors())).code == ErrorCode::MissingRequiredValue,
          "Empty condition table accepted.");
}

void invalid_links()
{
    Fixture f;
    const auto reject = [&](const Solution& model) {
        const auto result = validate_solution(model, f.tools.descriptors());
        const auto* issue = std::get_if<Diagnostic>(&result);
        check(issue && issue->code == ErrorCode::InvalidControlLink, "Invalid direct link accepted.");
    };
    auto model = f.model();
    auto& links = model.workflows.front().control_links;
    links.back().output = f.left;
    reject(model); // One outlet cannot select two different targets.
    links.back().output = f.right;
    links.back().target = f.a;
    reject(model); // Two outlets cannot refer to one target.
    links.back().target = f.b;
    links.back().output.reset();
    reject(model); // An unnamed success link would bypass all conditions.
}
} // namespace

int main()
{
    try {
        routes();
        invalid_rows();
        invalid_links();
        std::cout << "Condition branch routing, validation and history passed.\n";
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
