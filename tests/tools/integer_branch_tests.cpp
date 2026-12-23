#include "integer_branch.hpp"

#include <visionpro/core/id_factory.hpp>
#include <visionpro/core/runtime_id_factory.hpp>
#include <visionpro/core/schema_id_factory.hpp>
#include <visionpro/workflow/validation.hpp>
#include <visionpro/workflow/workflow_engine.hpp>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <iostream>
#include <limits>
#include <mutex>
#include <stdexcept>

namespace {
using namespace visionpro::core;
using namespace visionpro::workflow;
using namespace std::chrono_literals;
namespace branch = visionpro::tools::integer_branch;

void check(bool ok, std::string_view message)
{ if (!ok) { throw std::runtime_error(std::string(message)); } }
template<class T> T take(Result<T> value)
{
    if (const auto* issue = std::get_if<Diagnostic>(&value)) { throw std::runtime_error(issue->message); }
    return std::get<T>(std::move(value));
}
template<SchemaIdentity T> T key(std::string_view s) { return take(SchemaIdFactory::parse<T>(s)); }
template<UuidIdentity T> T fresh() { return take(IdFactory::generate<T>()); }

// Both run slots must enter this tool before either can reach the branch.
struct Rendezvous { std::mutex mutex; std::condition_variable ready; int arrivals{}; };
class Gate final : public ToolInstance {
public:
    Gate(const ToolExecutionConfiguration& config, std::shared_ptr<Rendezvous> shared)
        : ToolInstance(config), shared_(std::move(shared)) {}
private:
    Result<InvocationStart> begin(std::shared_ptr<const InvocationContext> context, InvocationCompletion) override
    {
        std::unique_lock lock(shared_->mutex);
        ++shared_->arrivals;
        shared_->ready.notify_all();
        if (!shared_->ready.wait_for(lock, 5s, [&] { return shared_->arrivals == 2; })) {
            return Diagnostic{ErrorCode::ExecutionBoundaryFailure, Severity::Error, {}, "Runs did not overlap."};
        }
        return InvocationStart{ToolCompletion{context->data().identity, ToolCompletionStatus::Succeeded, ToolJudgement::NotEvaluated, {}, {}}};
    }
    std::shared_ptr<Rendezvous> shared_;
};
class GateFactory final : public ToolInstanceFactory {
    std::shared_ptr<Rendezvous> shared_ = std::make_shared<Rendezvous>();
    Result<std::shared_ptr<ToolInstance>> create(const ToolExecutionConfiguration& config) override
    { return std::shared_ptr<ToolInstance>{std::make_shared<Gate>(config, shared_)}; }
};

ToolRegistry registry()
{
    std::vector<ToolRegistration> registrations{branch::registration()};
    ToolDescriptor gate{key<ToolTypeId>("test.gate"), "Concurrency gate", 1, {key<SchemaId>("test.gate"), 1}};
    registrations.push_back({gate, {gate.schema.id, 1, 1, {}}, std::make_shared<GateFactory>()});
    return take(ToolRegistry::create(registrations));
}

struct Fixture {
    ToolRegistry tools = registry();
    std::unique_ptr<WorkflowEngine> engine = take(WorkflowEngine::create(tools));
    SolutionId solution = fresh<SolutionId>();
    WorkflowId flow = fresh<WorkflowId>();
    NodeId group = fresh<NodeId>(), choose = fresh<NodeId>(), left = fresh<NodeId>(), right = fresh<NodeId>();
    InputId flags = key<InputId>("flags"), value = key<InputId>("value");
    ControlOutputId a = key<ControlOutputId>("route_first"), b = key<ControlOutputId>("route_second");
    ControlOutputId yes = key<ControlOutputId>("accept"), no = key<ControlOutputId>("review");
    std::vector<branch::Route> routes{{a, "合格", std::numeric_limits<std::int64_t>::max()}, {b, "复核", -1}};
    std::optional<branch::Mode> mode;
    std::uint64_t revision{};

    Solution model(bool gate = false) const
    {
        InputDescriptor list{flags, "Flags", DataType::list(DataType::integer())};
        list.binding.allowed_sources = {BindingSourceKind::PublicInput};
        Node decision{choose, "按值分支", ToolConfiguration{key<ToolTypeId>(branch::tool_id), 1},
            {{key<ParameterId>("routes"), {take(branch::encode_routes(routes))}},
             {value, {ScopedInputReference{flow, group, flags, {ElementSelection{0}}}}}}};
        if (mode) { decision.bindings.push_back({key<ParameterId>("mode"), {branch::mode_value(*mode)}}); }
        GroupConfiguration body{{key<SchemaId>("test.group"), 1, {list}, {}, {{yes, "Accept"}, {no, "Review"}}},
            {choose}, {}, {{yes, choose, a}, {no, choose, b}}};
        Node parent{group, "Group", body, {{flags, {ScopedInputReference{flow, {}, flags, {}}}}}};
        const auto downstream = [&](NodeId id, std::int64_t flag) {
            return Node{id, "Downstream branch", ToolConfiguration{key<ToolTypeId>(branch::tool_id), 1},
                {{value, {ConfigValue::integer(flag)}},
                 {key<ParameterId>("routes"), {take(branch::encode_routes(routes))}}}};
        };
        Workflow workflow{flow, "Workflow", {key<SchemaId>("test.flow"), 1, {list}},
            {parent, decision, downstream(left, 10), downstream(right, 90)},
            {{fresh<ControlLinkId>(), group, yes, left}, {fresh<ControlLinkId>(), group, no, right}}, {{group, choose}}, {group}};
        if (gate) {
            const auto entry = fresh<NodeId>();
            workflow.nodes.push_back({entry, "Gate", ToolConfiguration{key<ToolTypeId>("test.gate"), 1}});
            workflow.control_links.push_back({fresh<ControlLinkId>(), entry, {}, group});
            workflow.entries = {entry};
            workflow.admission.max_in_flight = 2;
        }
        return {solution, "Branch tests", 1, 1, {std::move(workflow)}};
    }

    Solution direct_model() const
    {
        auto configured = model();
        auto& workflow = configured.workflows.front();
        workflow.control_links = {{fresh<ControlLinkId>(), choose, a, left}, {fresh<ControlLinkId>(), choose, b, right}};
        workflow.containment.push_back({group, left});
        workflow.containment.push_back({group, right});
        for (const auto& route : routes) {
            if (route.id == a || route.id == b) { continue; }
            auto target = workflow.nodes.back();
            target.id = fresh<NodeId>();
            workflow.control_links.push_back({fresh<ControlLinkId>(), choose, route.id, target.id});
            workflow.containment.push_back({group, target.id});
            workflow.nodes.push_back(std::move(target));
        }
        return configured;
    }

    ConfigSnapshot capture(const Solution& configured)
    {
        return take(ConfigSnapshot::capture(configured, tools.descriptors(),
            {engine->session(), take(RuntimeIdFactory::from_value<ConfigSnapshotId>(++revision))}));
    }

    RunHandle start(const ConfigSnapshot& snapshot, std::optional<std::int64_t> flag)
    {
        std::vector<DataValue> elements;
        if (flag) { elements.push_back(DataValue::integer(*flag)); }
        auto request = take(RunRequest::create(snapshot, WorkflowTarget{flow},
            {{flags, take(DataValue::list(DataType::integer(), elements))}}, {TriggerKind::Manual, key<SchemaId>("test.manual")}));
        auto submitted = engine->submit(request);
        if (const auto* issue = std::get_if<RunRejected>(&submitted)) { throw std::runtime_error(issue->diagnostic.message); }
        check(std::holds_alternative<RunHandle>(submitted), "Unexpected branch run admission failure.");
        return std::get<RunHandle>(std::move(submitted));
    }
};

RunProgress wait(const RunHandle& run)
{
    auto done = take(run.wait(RunWaitTarget::Quiescence, std::chrono::steady_clock::now() + 10s));
    check(done.outcome == RunWaitOutcome::Satisfied, "Run failed to quiesce.");
    return std::move(done.progress);
}

const RunNodeProgress& node(const RunProgress& progress, NodeId id)
{
    const auto found = std::ranges::find(progress.nodes, id, &RunNodeProgress::node);
    check(found != progress.nodes.end(), "Node missing from run progress.");
    return *found;
}
const DataValue& output(const NodeResult& record, std::string_view name)
{ return std::get<DataValue>(record.output(key<OutputId>(name))->content); }

void verify(const Fixture& f, const RunHandle& run, std::int64_t expected, const branch::Route* route)
{
    const auto progress = wait(run);
    if (!progress.diagnostics.empty()) { throw std::runtime_error(progress.diagnostics.front().message); }
    check(progress.status == ExecutionStatus::Succeeded && progress.groups.size() == 1, "Grouped branch did not finish.");
    const auto& decision = node(progress, f.choose);
    check(decision.invocation.has_value(), "Expected a branch invocation.");
    const auto record = *take(run.lookup(*decision.invocation));
    const auto selected = route ? std::vector{route->id} : std::vector<ControlOutputId>{};
    check(record.data().identity.run == run.identity() && record.data().selected_control_outputs == selected
          && record.data().judgement == Judgement::NotEvaluated && record.data().status == ExecutionStatus::Succeeded,
          "Branch status or selected control output differs from this call.");
    check(*output(record, "transfer_flag").as_int64() == expected && *output(record, "module_status").as_int64() == 1
          && output(record, "branch_route").as_string()->empty(),
          "A Group export without a direct target must not report a local module number.");
    check(record.data().elapsed && *output(record, "elapsed_ms").as_float64() ==
          std::chrono::duration<double, std::milli>(*record.data().elapsed).count(), "Elapsed output mismatch.");
    for (auto target : {f.left, f.right}) {
        const bool hit = route && ((target == f.left && route->id == f.a) || (target == f.right && route->id == f.b));
        const auto& downstream = node(progress, target);
        check(downstream.status == (hit ? ExecutionStatus::Succeeded : ExecutionStatus::Skipped),
              "An incorrect downstream node ran through a Group control export.");
        if (hit) {
            const auto post = *take(run.lookup(*downstream.invocation));
            check(*output(post, "transfer_flag").as_int64() == (target == f.left ? 10 : 90), "Unexpected downstream result.");
        }
    }
}

void execution(Fixture& f)
{
    const auto snapshot = f.capture(f.model());
    const auto previous = f.routes.front();
    auto first = f.start(snapshot, previous.value);
    verify(f, first, previous.value, &previous);
    verify(f, f.start(snapshot, previous.value - 1), previous.value - 1, nullptr);
    const auto failed = wait(f.start(snapshot, {}));
    check(failed.status == ExecutionStatus::Failed && !node(failed, f.choose).invocation &&
          std::ranges::any_of(failed.diagnostics, [&](const auto& d) {
              return d.code == ErrorCode::IndexOutOfRange && d.location.input == f.value && d.location.node == f.choose;
          }), "Unavailable runtime data must fail preparation without publishing a branch.");
    check(node(failed, f.left).status == ExecutionStatus::Skipped && node(failed, f.right).status == ExecutionStatus::Skipped,
          "Downstream node ran after a missing value.");

    std::ranges::reverse(f.routes);
    f.routes.back().name = "已复验合格";
    const auto concurrent = f.capture(f.model(true));
    auto second = f.start(concurrent, f.routes.front().value);
    auto third = f.start(concurrent, previous.value);
    verify(f, second, f.routes.front().value, &f.routes.front());
    verify(f, third, previous.value, &f.routes.back());
    verify(f, first, previous.value, &previous);
}

void config_contract(const Fixture& f)
{
    const auto& tool = *f.tools.find_descriptor(key<ToolTypeId>(branch::tool_id));
    const auto& configuration = *std::ranges::find(tool.parameters, key<ParameterId>("routes"), &ParameterDescriptor::id);
    const auto& mode = *std::ranges::find(tool.parameters, key<ParameterId>("mode"), &ParameterDescriptor::id);
    check(mode.binding.time == BindingTime::SnapshotBuild && mode.default_value &&
          take(branch::decode_mode(*mode.default_value)) == branch::Mode::Value, "A missing mode must use value indexing.");
    const auto config = take(branch::encode_routes(f.routes));
    check(take(branch::decode_routes(config)) == f.routes, "Typed routes lost identity, names or Int64 values.");
    check(tool.named_success_only && tool.inputs.front().type == DataType::integer() && tool.inputs.front().required
          && !tool.inputs.front().default_value, "Branch must require a scalar integer.");
    for (const auto& wrong : {DataType::real(), DataType::boolean(), DataType::string(), DataType::list(DataType::integer()),
                              DataType::optional(DataType::integer())}) {
        check(std::holds_alternative<Diagnostic>(validate_binding(tool.inputs.front(), BindingSourceKind::RunOutput, wrong,
              ConversionKind::Exact)), "Non-integer input was accepted.");
    }
    auto routes = f.routes;
    routes.back().value = 0;
    routes.back().configured = false;
    const auto partial = take(branch::encode_routes(routes));
    check(take(branch::decode_routes(partial)) == routes, "An unconfigured row became a configured zero.");
    const auto missing = validate_parameter_value(configuration, partial);
    const auto& issue = std::get<Diagnostic>(missing);
    check(issue.code == ErrorCode::MissingRequiredValue && issue.location.path ==
          std::vector<DiagnosticPathStep>{DiagnosticElementIndex{1}, key<FieldId>("value")}, "An empty value must identify its row.");
    check(std::get<Diagnostic>(validate_parameter_value(configuration, take(branch::encode_routes({})))).code ==
          ErrorCode::MissingRequiredValue, "Empty route table must be diagnosed.");
    const auto repeated = take(ConfigValue::list(*config.type().element_type(), {config.elements()->front(), config.elements()->front()}));
    check(std::get<Diagnostic>(validate_parameter_value(configuration, repeated)).code == ErrorCode::DuplicateIdentity,
          "Duplicate outlet IDs were accepted.");
    auto invalid = f.model();
    std::get<GroupConfiguration>(invalid.workflows.front().nodes.front().configuration).control_exports.front().source_output.reset();
    check(std::get<Diagnostic>(validate_solution(invalid, f.tools.descriptors())).code == ErrorCode::InvalidControlLink,
          "Unnamed Group success export bypassed chosen-only branch routing.");
    invalid = f.direct_model();
    auto& links = invalid.workflows.front().control_links;
    links.back().target = f.left;
    check(std::get<Diagnostic>(validate_solution(invalid, f.tools.descriptors())).code == ErrorCode::InvalidControlLink,
          "Multiple connections to the same direct target were accepted.");
    links.back().target = f.right;
    links.back().output = f.a;
    check(std::get<Diagnostic>(validate_solution(invalid, f.tools.descriptors())).code == ErrorCode::InvalidControlLink,
          "A single outlet cannot represent multiple rows after migration.");
}

void shared_setting()
{
    Fixture f;
    f.routes = {{f.b, "尺寸", 0}, {f.a, "外观", 0}};
    const auto verify_both = [&](const RunHandle& run, std::string_view numbers) {
        const auto progress = wait(run);
        check(progress.status == ExecutionStatus::Succeeded && node(progress, f.left).invocation &&
              node(progress, f.right).invocation, "Equal settings must activate both direct successors.");
        const auto decision = *take(run.lookup(*node(progress, f.choose).invocation));
        check(decision.data().selected_control_outputs == std::vector{f.b, f.a} &&
              *output(decision, "branch_route").as_string() == numbers, "Route numbers must follow row order in the run snapshot.");
    };
    const auto first = f.start(f.capture(f.direct_model()), 0);
    verify_both(first, "4,3");
    f.mode = branch::Mode::Bit;
    auto renumbered = f.direct_model();
    auto& nodes = renumbered.workflows.front().nodes;
    std::swap(nodes[2], nodes[3]);
    verify_both(f.start(f.capture(renumbered), 1), "3,4");
    verify_both(first, "4,3");
}

void indexing_modes()
{
    Fixture f;
    f.routes = {{f.a, "通过", 1}, {f.b, "复核", 0}};
    f.mode = branch::Mode::Value;
    const auto value = f.capture(f.model());
    verify(f, f.start(value, 1), 1, &f.routes[0]);
    verify(f, f.start(value, 0), 0, &f.routes[1]);
    verify(f, f.start(value, 2), 2, nullptr);

    f.mode = branch::Mode::Bit;
    const auto bit1 = key<ControlOutputId>("route_bit1"), sign = key<ControlOutputId>("route_sign");
    f.routes = {{f.b, "位二", 2}, {f.a, "位零", 0}, {bit1, "位一", 1}, {sign, "符号位", 63}};
    const auto bits = f.capture(f.direct_model());
    const auto expect = [&](std::int64_t flag, std::vector<ControlOutputId> selected, std::string_view summary) {
        const auto run = f.start(bits, flag);
        const auto finished = wait(run);
        check(finished.status == ExecutionStatus::Succeeded && node(finished, f.choose).invocation,
              "Bit indexing failed to run.");
        const auto result = *take(run.lookup(*node(finished, f.choose).invocation));
        check(result.data().selected_control_outputs == selected && *output(result, "branch_route").as_string() == summary,
              "Bit indexing must return all configured hits in table order.");
        check(*output(result, "transfer_flag").as_int64() == flag && *output(result, "module_status").as_int64() == 1 &&
              result.data().judgement == Judgement::NotEvaluated, "Bit indexing changed the input flag or completion semantics.");
    };
    expect(0, {}, "");
    expect(1, {f.a}, "3");
    expect(2, {bit1}, "5");
    expect(5, {f.b, f.a}, "4,3");
    expect(7, {f.b, f.a, bit1}, "4,3,5");
    expect(8, {}, "");
    expect(std::numeric_limits<std::int64_t>::min(), {sign}, "6");
    expect(-1, {f.b, f.a, bit1, sign}, "4,3,5,6");
    const auto failure = wait(f.start(bits, {}));
    check(failure.status == ExecutionStatus::Failed && !node(failure, f.choose).invocation,
          "A missing bit mask must not be treated as zero.");

    for (int index : {-1, 64}) {
        f.routes.front().value = index;
        const auto invalid = validate_solution(f.model(), f.tools.descriptors());
        const auto* diagnostic = std::get_if<Diagnostic>(&invalid);
        check(diagnostic && diagnostic->code == ErrorCode::ConstraintViolation &&
              diagnostic->location.parameter == key<ParameterId>("routes") && diagnostic->location.path ==
              std::vector<DiagnosticPathStep>{DiagnosticElementIndex{0}, key<FieldId>("value")},
              "An out-of-range bit index must identify its setting before execution.");
    }
    // A direct factory caller may supply the base descriptor and reorder the fixed parameters.
    const auto registration = branch::registration();
    const auto fixed = take(ToolExecutionConfiguration::create({bits.identity().session, bits.identity().snapshot,
        f.flow, f.choose, registration.descriptor,
        {{key<ParameterId>("routes"), take(branch::encode_routes(f.routes))}, {key<ParameterId>("mode"), branch::mode_value(*f.mode)}}, {}}));
    const auto instance = registration.factory->create(fixed);
    const auto* rejected = std::get_if<Diagnostic>(&instance);
    check(rejected && rejected->code == ErrorCode::ConstraintViolation && rejected->location.parameter == key<ParameterId>("routes"),
          "The factory must reject an invalid bit index independently of specialized descriptor validation.");
}
} // namespace

int main()
{
    try {
        Fixture f;
        config_contract(f);
        execution(f);
        shared_setting();
        indexing_modes();
        std::cout << "Integer branch value and bit selection, Group exports and run isolation passed.\n";
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
