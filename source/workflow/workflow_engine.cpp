#include <visionpro/workflow/workflow_engine.hpp>
#include <visionpro/workflow/shared_data.hpp>
#include <visionpro/workflow/correlation_join.hpp>
#include <visionpro/core/id_factory.hpp>
#include <visionpro/core/runtime_id_factory.hpp>
#include <visionpro/core/schema_id_factory.hpp>
#include <visionpro/workflow/execution_plan.hpp>
#include "scoped_schedule.hpp"
#include "runtime_values.hpp"
#include "loop_execution.hpp"
#include "node_state_service.hpp"
#include "observation_hub.hpp"
#include "solution_run.hpp"

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <list>
#include <map>
#include <mutex>
#include <set>
#include <stdexcept>
#include <thread>
#include <utility>

namespace visionpro::workflow {
namespace {
using namespace core;
using Clock = std::chrono::steady_clock;

Diagnostic error(ErrorCode code, std::string message, const RunRequest& request, std::optional<NodeId> node = {})
{
    DiagnosticLocation location;
    location.solution = request.snapshot().solution().id;
    location.workflow = std::visit([](const auto& target) { return target.workflow; }, request.target());
    location.node = node;
    return {code, Severity::Error, std::move(location), std::move(message)};
}

Diagnostic query_error(ErrorCode code, const RunIdentity& run, const InvocationKey& invocation, std::string message)
{
    DiagnosticLocation location;
    location.workflow = run.workflow;
    location.node = invocation.node;
    return {code, Severity::Error, std::move(location), std::move(message)};
}

Diagnostic call_failure(Diagnostic diagnostic, const RunRequest& request, NodeId node)
{
    diagnostic.location.solution = request.snapshot().solution().id;
    diagnostic.location.workflow = std::visit([](const auto& target) { return target.workflow; }, request.target());
    diagnostic.location.node = node;
    diagnostic.severity = Severity::Error;
    if (!is_valid_diagnostic(diagnostic)) {
        diagnostic.message = "Execution failed with an invalid diagnostic.";
        diagnostic.external.reset();
    }
    return diagnostic;
}

bool terminal(ExecutionStatus status)
{ return status != ExecutionStatus::Pending && status != ExecutionStatus::Running; }

NodeSkipReason stop_reason(ExecutionStatus status)
{
    switch (status) {
    case ExecutionStatus::Cancelled: return NodeSkipReason::RunCancelled;
    case ExecutionStatus::TimedOut: return NodeSkipReason::RunTimedOut;
    default: return NodeSkipReason::FailFast;
    }
}

ControlCloseReason close_reason(ExecutionStatus status)
{
    switch (status) {
    case ExecutionStatus::Cancelled: return ControlCloseReason::Cancelled;
    case ExecutionStatus::TimedOut: return ControlCloseReason::TimedOut;
    default: return ControlCloseReason::Failed;
    }
}

Result<NodeResult> terminal_record(const PreparedInvocation& invocation, ToolCompletionStatus status,
    std::vector<Diagnostic> diagnostics = {})
{
    return checked_node_result(invocation, {invocation.context.data().identity, status,
        ToolJudgement::NotEvaluated, {}, std::move(diagnostics)});
}

struct SchedulerEvents {
    std::mutex mutex;
    std::condition_variable changed;
};

// Each active attempt has one coalescing notification flag. The operation owns
// the progress, so callbacks do not need to allocate event payloads.
class RunWakeup final : public InvocationWakeup {
public:
    explicit RunWakeup(const std::shared_ptr<SchedulerEvents>& events) : events_(events) {}

    void signal(const ToolInvocationIdentity& identity, InvocationWaitTarget) noexcept override
    {
        if (const auto events = events_.lock()) {
            const std::lock_guard lock(events->mutex);
            const auto found = pending_.find(identity);
            if (found != pending_.end()) {
                found->second = true;
                ready_ = true;
                events->changed.notify_one();
            }
        }
    }

    void request() noexcept
    {
        if (const auto events = events_.lock()) {
            const std::lock_guard lock(events->mutex);
            ready_ = true;
            events->changed.notify_one();
        }
    }

    void expect(const ToolInvocationIdentity& identity)
    {
        if (const auto events = events_.lock()) {
            const std::lock_guard lock(events->mutex);
            pending_.emplace(identity, false);
        }
    }

    bool consume(const ToolInvocationIdentity& identity)
    {
        if (const auto events = events_.lock()) {
            const std::lock_guard lock(events->mutex);
            const auto found = pending_.find(identity);
            return found != pending_.end() && std::exchange(found->second, false);
        }
        return false;
    }

    void forget(const ToolInvocationIdentity& identity)
    {
        if (const auto events = events_.lock()) {
            const std::lock_guard lock(events->mutex);
            pending_.erase(identity);
        }
    }

    // The scheduler calls these with the event mutex held.
    bool ready() const noexcept { return ready_; }
    void clear() noexcept { ready_ = false; }
    void schedule() noexcept { ready_ = true; }
private:
    std::weak_ptr<SchedulerEvents> events_;
    std::map<ToolInvocationIdentity, bool> pending_;
    bool ready_{true};
};

enum class CallDecision { Waiting, Advance, Stop, Cancel, Retry };

OutputAbsenceReason terminal_absence(ExecutionStatus status)
{
    if (status == ExecutionStatus::TimedOut) { return OutputAbsenceReason::TimedOut; }
    if (status == ExecutionStatus::Cancelled) { return OutputAbsenceReason::Cancelled; }
    return OutputAbsenceReason::Failed;
}

Result<NodeResult> unsuccessful_record(const RunIdentity& run, const InvocationContextData& context,
    ExecutionStatus status, std::vector<Diagnostic> diagnostics = {})
{
    const auto reason = terminal_absence(status);
    std::vector<OutputSlot> outputs;
    for (const auto& port : context.configuration.data().tool.outputs) {
        outputs.push_back({port.id, port.type, NotProduced{reason}});
    }
    return NodeResult::create({{run, context.identity.invocation, context.identity.attempt}, status,
        Judgement::NotEvaluated, std::move(outputs), std::move(diagnostics)});
}

bool unknown_effect(const Diagnostic& diagnostic)
{ return diagnostic.code == ErrorCode::ExternalEffectUnknown; }

// Preserve the operation key wherever the adapter reported the error, including invalid output slots.
Result<NodeResult> trace_effect(const NodeResult& result, const RunRequest& request,
    const InvocationContextData& context, bool dispatched)
{
    const auto& original = result.data();
    const bool reported = std::ranges::any_of(original.diagnostics, unknown_effect)
        || std::ranges::any_of(original.outputs, [](const OutputSlot& slot) {
            const auto* invalid = std::get_if<InvalidOutput>(&slot.content);
            return invalid && unknown_effect(invalid->diagnostic);
        });
    const bool interrupted = dispatched && context.configuration.data().tool.execution.effects == ToolEffects::External
        && (original.status == ExecutionStatus::TimedOut || original.status == ExecutionStatus::Cancelled);
    if (!reported && !interrupted) { return result; }
    auto data = original;
    const auto key = operation_key(context.identity);
    if (!reported) {
        data.diagnostics.push_back(error(ErrorCode::ExternalEffectUnknown,
            "The external operation may already have taken effect.", request, context.identity.invocation.node));
    }
    for (auto& diagnostic : data.diagnostics) {
        if (unknown_effect(diagnostic)) { diagnostic.operation_key = key; }
    }
    for (auto& slot : data.outputs) {
        if (auto* invalid = std::get_if<InvalidOutput>(&slot.content); invalid && unknown_effect(invalid->diagnostic)) {
            invalid->diagnostic.operation_key = key;
        }
    }
    return NodeResult::create(data);
}

struct GroupExports {
    std::size_t frame;
    std::vector<RunExportTrace> sources;
};

OutputContent project_export(const NodeResult& record, const OutputReference& reference, const ValueSemantics& target)
{
    if (const auto* id = std::get_if<OutputId>(&reference.output)) {
        if (const auto* slot = record.output(*id); slot && !std::holds_alternative<DataValue>(slot->content)) {
            return slot->content;
        }
    }
    auto value = project_output_value(record, reference, target);
    if (auto* failure = std::get_if<Diagnostic>(&value)) { return InvalidOutput{std::move(*failure)}; }
    return std::get<DataValue>(std::move(value));
}

using LocalInitialValues = std::map<std::optional<NodeId>, std::vector<GlobalVariableEntry>>;
Result<LocalInitialValues> local_initial_values(const RunRequest& request, const Workflow& flow)
{
    LocalInitialValues initial;
    const auto origin = ExternalUpdateOrigin{request.snapshot().identity().session,
        std::get<SchemaId>(SchemaIdFactory::parse<SchemaId>("visionpro.local.initial"))};
    const auto add = [&](std::optional<NodeId> owner, const std::vector<GlobalVariableDefinition>& definitions) -> Result<std::monostate> {
        if (definitions.empty()) { return std::monostate{}; }
        auto& entries = initial[owner];
        for (const auto& def : definitions) {
            auto value = detail::materialize_config_value(def.initial_value);
            if (auto* failure = std::get_if<Diagnostic>(&value)) { failure->location.variable = def.id; return *failure; }
            auto& data = std::get<DataValue>(value);
            auto checked = detail::validate_runtime_domain(data, request.snapshot().solution(), {});
            if (auto* failure = std::get_if<Diagnostic>(&checked)) { failure->location.variable = def.id; return *failure; }
            entries.push_back({def.id, std::move(data), 0, origin});
        }
        return std::monostate{};
    };
    auto root = add({}, flow.local_variables);
    if (auto* failure = std::get_if<Diagnostic>(&root)) { return *failure; }
    for (const auto& node : flow.nodes) {
        if (const auto* group = std::get_if<GroupConfiguration>(&node.configuration)) {
            auto body = add(node.id, group->local_variables);
            if (auto* failure = std::get_if<Diagnostic>(&body)) { return *failure; }
        }
    }
    return initial;
}

class EngineRun final : public RunControl {
public:
    EngineRun(const RunRequest& request, WorkflowRunId id, detail::ControlSchedule schedule,
        const std::shared_ptr<SchedulerEvents>& events, const std::shared_ptr<detail::ObservationHub>& observers,
        RunAdmission admission, std::shared_ptr<detail::SolutionWake> solution_wake,
        LocalInitialValues locals, const std::shared_ptr<SharedDataService>& shared,std::shared_ptr<WorkflowActivitySink> activity)
        : RunControl(request, id, admission), wakeup_(std::make_shared<RunWakeup>(events)), observers_(observers),
          solution_wake_(std::move(solution_wake)), schedule_(std::move(schedule)),
          remaining_(schedule_.nodes().size()), eligible_(remaining_), results_(identity().snapshot.session),
          local_initial_(std::move(locals)), shared_(shared), activity_(std::move(activity))
    {
        if (const auto* target = std::get_if<WorkflowTarget>(&request.target())) {
            policy_ = find_workflow(request.snapshot().solution(), target->workflow)->run_policy;
        }
        progress_.nodes.reserve(remaining_);
        progress_.call_order.reserve(remaining_);
        for (const auto& node : schedule_.nodes()) { progress_.nodes.push_back({node}); }
        if (const auto initial = local_initial_.find(std::nullopt); initial != local_initial_.end()) {
            progress_.local_variables = std::move(initial->second);
            local_initial_.erase(initial);
        }
        if (const auto* target = std::get_if<NodeTarget>(&request.target())) {
            const auto& flow = *find_workflow(request.snapshot().solution(), target->workflow);
            const auto parent = std::ranges::find(flow.containment, target->node, &Containment::child);
            if (parent != flow.containment.end()) {
                debug_parent_ = parent->parent;
                open_group_locals(*debug_parent_, schedule_.scope(0).id);
            }
        }
        apply_skips();
    }

    Result<RunProgress> inspect() const override
    {
        const std::lock_guard lock(mutex_);
        return snapshot();
    }

    void report_gate_failure(const char* message)
    {
        auto warning = error(ErrorCode::ExecutionBoundaryFailure, message, request());
        warning.severity = Severity::Warning;
        const std::lock_guard lock(mutex_);
        // Keep a terminal execution failure, if any, as the last diagnostic.
        progress_.diagnostics.insert(progress_.diagnostics.begin(), std::move(warning));
    }

    Result<WorkflowPublicResult> public_result() const override
    {
        const std::lock_guard lock(mutex_);
        if (public_result_) { return *public_result_; }
        if (terminal(progress_.status) && !progress_.diagnostics.empty()) { return progress_.diagnostics.back(); }
        return error(ErrorCode::InputUnavailable, "Workflow outputs become available at logical completion.", request());
    }

    Result<RunWaitResult> wait(RunWaitTarget target, std::chrono::steady_clock::time_point deadline) override
    {
        std::unique_lock lock(mutex_);
        const bool ready = changed_.wait_until(lock, deadline, [&] {
            return target == RunWaitTarget::Completion ? terminal(progress_.status) : progress_.quiescent;
        });
        return RunWaitResult{ready ? RunWaitOutcome::Satisfied : RunWaitOutcome::DeadlineExpired, snapshot()};
    }

    Result<RunCancelDisposition> cancel() override
    {
        {
            const std::lock_guard lock(mutex_);
            if (terminal(progress_.status)) { return RunCancelDisposition::AlreadyCompleted; }
            if (cancel_requested_ || stopping_) { return RunCancelDisposition::AlreadyRequested; }
            cancel_requested_ = true;
        }
        wakeup_->request();
        return RunCancelDisposition::Requested;
    }

    // The scheduler already holds events->mutex. Queue cleanup through the
    // normal worker path without relocking it from RunWakeup::request().
    void cancel_from_scheduler()
    {
        const std::lock_guard lock(mutex_);
        if (!terminal(progress_.status) && !stopping_) {
            cancel_requested_ = true;
            wakeup_->schedule();
        }
    }

    Result<std::optional<NodeResult>> lookup(const InvocationKey& invocation) const override
    {
        const std::lock_guard lock(mutex_);
        return results_.lookup(identity(), invocation);
    }

    // Only the worker mutates this store. Its own binding reads can overlap
    // client reads; publication takes the same lock as lookup and cancellation.
    const ResultStore& results_for_binding() const noexcept { return results_; }
    const std::shared_ptr<RunWakeup>& wakeup() const noexcept { return wakeup_; }
    bool cancelled_before_start() const {
        const std::lock_guard lock(mutex_);
        return cancel_requested_ || stopping_;
    }
    std::span<const NodeId> nodes() const noexcept { return schedule_.nodes(); }

    bool state_order_finished(std::span<const NodeId> anchors) const
    {
        const std::lock_guard lock(mutex_);
        if (stopping_ || terminal(progress_.status)) { return true; }
        return std::ranges::any_of(progress_.nodes, [&](const RunNodeProgress& node) {
            return terminal(node.status) && std::ranges::find(anchors, node.node) != anchors.end();
        });
    }

    void begin_step()
    {
        const std::lock_guard lock(mutex_);
        observe_stop();
        if (progress_.status == ExecutionStatus::Pending) {
            progress_.started_at = Clock::now();
            if (policy_.timeout_ms) {
                deadline_ = *progress_.started_at + std::chrono::milliseconds(policy_.timeout_ms);
            }
            progress_.status = ExecutionStatus::Running;
        }
        finish_if_done();
    }

    bool can_continue()
    {
        const std::lock_guard lock(mutex_);
        observe_stop();
        return !closed();
    }

    // Only a hard stop requests cancellation of calls that have already started.
    bool dispatch_closed() const
    {
        const std::lock_guard lock(mutex_);
        return closed();
    }

    std::optional<Clock::time_point> next_deadline() const
    {
        const std::lock_guard lock(mutex_);
        return stopping_ || terminal(progress_.status) ? std::nullopt : deadline_;
    }

    bool stopping() const
    {
        const std::lock_guard lock(mutex_);
        return stopping_.has_value();
    }

    bool finished() const
    {
        const std::lock_guard lock(mutex_);
        return terminal(progress_.status);
    }

    bool has_ready() const
    {
        const std::lock_guard lock(mutex_);
        return !closed() && schedule_.has_ready();
    }

    std::optional<std::size_t> take_ready()
    {
        const std::lock_guard lock(mutex_);
        observe_stop();
        return closed() ? std::nullopt : schedule_.take_ready();
    }

    ResolutionContext context_for(std::size_t index, const InvocationKey& key) const
    {
        const std::lock_guard lock(mutex_);
        const auto globals = request().globals();
        ResolutionContext context{identity(), key, schedule_.ancestry(schedule_.frame_of(index)), {}, {}, {globals.begin(), globals.end()}};
        if (const auto* local = visible_locals(progress_, key.scope)) {
            context.globals.insert(context.globals.end(), local->begin(), local->end());
        }
        for (const auto producer : schedule_.producers(index)) {
            const auto& source = progress_.nodes[producer];
            if (const auto absent = schedule_.source_absence(producer)) {
                context.sources.push_back({source.node, key.scope, *absent});
            } else if (source.invocation) {
                context.sources.push_back({source.node, key.scope, source.invocation->invocation});
            } else {
                context.sources.push_back({source.node, key.scope, AwaitingSource{}});
            }
        }
        return context;
    }

    ExecutionScopeId scope_for(std::size_t slot) const { return schedule_.scope(schedule_.frame_of(slot)).id; }

    std::optional<std::size_t> enter_body(const ExecutionPlan& plan, const InvocationKey& call,
        const GroupConfiguration& group, std::vector<RunInput> inputs, std::size_t slot, ExecutionScopeId id,
        std::optional<std::int64_t> iteration = {})
    {
        const auto& scopes = plan.dependencies().scopes;
        const auto body = std::ranges::find(scopes, std::optional{call.node}, &ScopeDependencies::group);
        if (body == scopes.end()) { throw std::logic_error("Missing validated region body."); }
        const auto& flow = *find_workflow(request().snapshot().solution(), body->workflow);
        detail::ControlSchedule control(*body, flow, group.entries);
        const std::lock_guard lock(mutex_);
        observe_stop();
        if (closed()) { return {}; }
        const auto previous_size = progress_.nodes.size();
        const auto frame = schedule_.enter(std::move(control), {id, call.scope, call.node, std::move(inputs)}, schedule_.frame_of(slot));
        open_group_locals(call.node, id);
        for (const auto node : schedule_.nodes().subspan(previous_size)) {
            RunNodeProgress progress{node};
            progress.scope = id;
            progress_.nodes.push_back(std::move(progress));
        }
        remaining_ += progress_.nodes.size() - previous_size;
        eligible_.resize(progress_.nodes.size());
        if (iteration) {
            frame_trace_indices_.push_back(progress_.iterations.size());
            progress_.iterations.push_back({id, call, *iteration});
        } else {
            frame_trace_indices_.push_back(progress_.groups.size());
            progress_.groups.push_back({id, call});
        }
        apply_skips();
        return frame;
    }
    void record_iteration_exports(std::size_t frame, std::vector<RunExportTrace> traces)
    {
        const std::lock_guard lock(mutex_);
        progress_.iterations.at(frame_trace_indices_.at(frame - 1)).exports = std::move(traces);
    }
    bool body_done(std::size_t frame) const { return schedule_.settled(frame); }
    void retire_body(std::size_t frame) { schedule_.retire(frame); }

    std::optional<NodeResult> body_result(std::size_t frame, NodeId node) const
    {
        const auto at = schedule_.find(frame, node);
        if (!at || !progress_.nodes[*at].invocation) { return {}; }
        auto found = results_.lookup(identity(), *progress_.nodes[*at].invocation);
        if (const auto* value = std::get_if<std::optional<NodeResult>>(&found)) { return *value; }
        return {};
    }

    std::vector<ControlOutputId> exported_controls(std::size_t frame, std::span<const ControlOutputMapping> mappings) const
    {
        std::vector<ControlOutputId> selected;
        for (const auto& mapping : mappings) {
            const auto record = body_result(frame, mapping.source);
            if (!record || record->data().status != ExecutionStatus::Succeeded) { continue; }
            const auto& outlets = record->data().selected_control_outputs;
            if (!mapping.source_output || std::ranges::find(outlets, *mapping.source_output) != outlets.end()) {
                selected.push_back(mapping.output);
            }
        }
        return selected;
    }

    bool start_region(std::size_t slot, const InvocationKey& call, std::vector<RunBindingTrace> traces)
    {
        const std::lock_guard lock(mutex_);
        observe_stop();
        if (closed()) { return false; }
        auto& progress = progress_.nodes[slot];
        progress.bindings = std::move(traces);
        progress.invocation = call;
        progress.status = ExecutionStatus::Running;
        progress_.call_order.push_back(call.node);
        active_regions_.insert(slot);
        return true;
    }

    void finish_region(std::size_t slot, Result<std::vector<OutputSlot>> outputs,
        std::vector<ControlOutputId> outlets = {}, std::optional<GroupExports> exports = {})
    {
        const std::lock_guard lock(mutex_);
        observe_stop();
        if (!active_regions_.contains(slot)) { return; }
        if (auto* values = std::get_if<std::vector<OutputSlot>>(&outputs)) {
            auto failure = commit_region(slot, ExecutionStatus::Succeeded, std::move(*values), {}, outlets);
            if (!failure) {
                if (exports) {
                    progress_.groups.at(frame_trace_indices_.at(exports->frame - 1)).exports = std::move(exports->sources);
                }
                schedule_.source_ready(slot);
                schedule_.complete(slot, outlets);
                apply_skips();
                finish_if_done();
                return;
            }
            outputs = std::move(*failure);
        }
        auto failure = call_failure(std::get<Diagnostic>(std::move(outputs)), request(), progress_.nodes[slot].node);
        terminate_region(slot, ExecutionStatus::Failed, {failure});
        progress_.diagnostics.push_back(std::move(failure));
        stop(ExecutionStatus::Failed);
        finish_if_done();
    }

    void wait_for_data(std::size_t index, std::vector<RunBindingTrace> bindings)
    {
        const std::lock_guard lock(mutex_);
        observe_stop();
        if (closed()) { return; }
        progress_.nodes[index].bindings = std::move(bindings);
        schedule_.wait_for_data(index);
    }

    bool start_call(std::size_t index, const InvocationContext& context, std::vector<RunBindingTrace> bindings)
    {
        const auto& invocation = context.data().identity;
        std::vector<RunResourceTrace> resources;
        resources.reserve(context.data().resources.size());
        for (const auto& resource : context.data().resources) {
            resources.push_back({resource.slot, resource.lease->reference()});
        }
        const std::lock_guard lock(mutex_);
        observe_stop();
        if (closed()) { return false; }
        auto& node = progress_.nodes[index];
        if (node.attempts.empty()) {
            progress_.call_order.push_back(node.node);
            node.bindings = std::move(bindings);
        }
        node.attempts.push_back({invocation.attempt, ExecutionStatus::Running, {}});
        node.resources = std::move(resources);
        node.invocation = invocation.invocation;
        node.status = ExecutionStatus::Running;
        pending_retries_.erase(index);
        eligible_[index] = invocation;
        return true;
    }

    void preparation_failed(std::size_t index, Diagnostic diagnostic, std::vector<RunBindingTrace> bindings = {},
        std::optional<InvocationKey> invocation = {})
    {
        const std::lock_guard lock(mutex_);
        observe_stop();
        if (closed()) { return; }
        progress_.nodes[index].bindings = std::move(bindings);
        // Binding or factory failure can also select a wired recovery branch.
        // No tool was started, so no attempt is added to the execution history.
        if (invocation && recoverable(index, ExecutionStatus::Failed)) {
            diagnostic = call_failure(std::move(diagnostic), request(), invocation->node);
            diagnostic.location.invocation = *invocation;
            const auto first = std::get<AttemptId>(RuntimeIdFactory::from_value<AttemptId>(0));
            auto record = NodeResult::create({{identity(), *invocation, first}, ExecutionStatus::Failed,
                Judgement::NotEvaluated, {}, {diagnostic}});
            if (auto* bad = std::get_if<Diagnostic>(&record)) { fail_step(index, std::move(*bad)); return; }
            const auto& result = std::get<NodeResult>(record);
            auto stored = store_result(result);
            if (auto* bad = std::get_if<Diagnostic>(&stored)) { fail_step(index, std::move(*bad)); return; }
            auto& node = progress_.nodes[index];
            node.invocation = *invocation;
            node.status = ExecutionStatus::Failed;
            node.error_handled = true;
            --remaining_;
            progress_.diagnostics.push_back(std::move(diagnostic));
            publish(RunObservationKind::ResultPublished, node.status, result.data().identity);
            schedule_.source_ready(index);
            schedule_.complete(index, {}, ControlCloseReason::Failed);
            apply_skips();
            finish_if_done();
            return;
        }
        fail_step(index, std::move(diagnostic));
    }

    CallDecision accept_completion(std::size_t index, const InvocationContextData& context,
        detail::InvocationStateLease* state, std::optional<Result<NodeResult>> projected, bool allow_retry = true)
    {
        const std::lock_guard lock(mutex_);
        // Eligibility, cancellation, publication and the successor's control
        // permission change in one critical section.
        const auto& call = context.identity;
        if (eligible_[index] != call) {
            const auto& node = progress_.nodes[index];
            if (node.invocation == call.invocation && terminal(node.status)) { return CallDecision::Stop; }
            return CallDecision::Waiting;
        }
        observe_stop();
        const bool stopped = stopping_.has_value();
        if (stopped) { projected = unsuccessful_record(identity(), context, ExecutionStatus::Cancelled); }
        if (auto prior = pending_retries_.extract(index); !prior.empty() && !stopped && progress_.policy_stop) {
            // A policy can close admission while a retry is waiting for cleanup or a lease.
            projected = std::move(prior.mapped());
            allow_retry = false;
        }
        if (!projected) { return CallDecision::Waiting; }
        const auto& tool = context.configuration.data().tool.execution;
        if (auto* value = std::get_if<NodeResult>(&*projected)) {
            projected = trace_effect(*value, request(), context, allow_retry);
        }
        if (auto* failure = std::get_if<Diagnostic>(&*projected)) {
            if (state) { state->settle(false); }
            fail_step(index, std::move(*failure));
            return CallDecision::Stop;
        }

        const auto& result = std::get<NodeResult>(*projected);
        auto diagnostics = result.data().diagnostics;
        for (const auto& output : result.data().outputs) {
            if (const auto* invalid = std::get_if<InvalidOutput>(&output.content)) {
                diagnostics.push_back(invalid->diagnostic);
            }
        }
        for (auto& diagnostic : diagnostics) {
            diagnostic.location.invocation = call.invocation;
            if (!diagnostic.location.solution) { diagnostic.location.solution = request().snapshot().solution().id; }
            if (!diagnostic.location.workflow) { diagnostic.location.workflow = identity().workflow; }
            if (!diagnostic.location.node) { diagnostic.location.node = progress_.nodes[index].node; }
        }
        const auto status = result.data().status;
        auto& progress = progress_.nodes[index];
        auto& attempt = progress.attempts.back();
        const bool first_decision = attempt.status == ExecutionStatus::Running;
        if (first_decision) {
            attempt.status = status;
            attempt.diagnostics = diagnostics;
        }
        if (allow_retry && !progress_.policy_stop && first_decision && !result.software_trigger_timed_out() &&
            (status == ExecutionStatus::Failed || status == ExecutionStatus::TimedOut)) {
            const auto& flow = *find_workflow(request().snapshot().solution(), identity().workflow);
            const auto& policy = find_node(flow, call.invocation.node)->execution_policy;
            const bool mapped = std::ranges::none_of(diagnostics, [](const Diagnostic& diagnostic) {
                return diagnostic.external && diagnostic.external->mapping == ExternalCodeMapping::Unmapped;
            });
            const bool safe = tool.retry == ToolRetry::ProtocolDeduplicated
                || ((tool.retry == ToolRetry::Idempotent || tool.retry == ToolRetry::StagedState)
                    && std::ranges::none_of(diagnostics, unknown_effect));
            if (mapped && safe && call.attempt.value() < policy.max_retries) {
                if (state) { state->settle(false); }
                pending_retries_.insert_or_assign(index, result);
                return CallDecision::Retry;
            }
        }
        progress_.diagnostics.reserve(progress_.diagnostics.size() + diagnostics.size());
        if (auto committed = store_result(result);
            auto* failure = std::get_if<Diagnostic>(&committed)) {
            if (state) { state->settle(false); }
            fail_step(index, std::move(*failure));
            return CallDecision::Stop;
        }
        if (state) { state->settle(status == ExecutionStatus::Succeeded); }
        if (activity_ && (status == ExecutionStatus::Succeeded || result.software_trigger_timed_out()) &&
            result.data().judgement != Judgement::NotEvaluated)
            activity_->node_judgement(result.data().identity.run,result.data().identity.invocation.node,result.data().judgement);
        for (auto& diagnostic : diagnostics) { progress_.diagnostics.push_back(std::move(diagnostic)); }
        eligible_[index].reset();
        progress.status = status;
        --remaining_;
        publish(RunObservationKind::ResultPublished, status, result.data().identity);
        // The result is now durable. Close dispatch before releasing even a data-only successor.
        check_deadline();
        if (policy_.stop_on_ng && !closed() && status == ExecutionStatus::Succeeded &&
            result.data().judgement == Judgement::NG) {
            close_dispatch({WorkflowStopReason::BusinessNG, identity().workflow, call.invocation});
        }
        const bool advance = !closed() && (status == ExecutionStatus::Succeeded || recoverable(index, status));
        if (advance) { schedule_.source_ready(index); }
        else if (!stopped && status != ExecutionStatus::Succeeded) {
            if (progress_.policy_stop) { if (!drain_failure_) { drain_failure_ = status; } }
            else { stop(status); }
        }
        finish_if_done();
        if (stopped) { return CallDecision::Cancel; }
        return advance ? CallDecision::Advance : CallDecision::Stop;
    }

    void complete_control(std::size_t index, const ToolInvocationIdentity& call)
    {
        const std::lock_guard lock(mutex_);
        observe_stop();
        if (stopping_ || progress_.policy_stop) { return; }
        const auto found = results_.lookup(identity(), call.invocation);
        const auto* record = std::get_if<std::optional<NodeResult>>(&found);
        if (!record || !*record || (*record)->data().identity.attempt != call.attempt) {
            throw std::logic_error("The completed control source has no accepted result.");
        }
        const auto& final = (*record)->data();
        auto& node = progress_.nodes[index];
        node.error_handled = recoverable(index, final.status);
        const auto failure = node.error_handled ? std::optional{close_reason(final.status)} : std::nullopt;
        if (final.flow == InvocationFlow::EndContinuous) { progress_.end_continuous = true; }
        schedule_.complete(index, final.selected_control_outputs, failure, final.flow == InvocationFlow::CloseBranch);
        apply_skips();
        finish_if_done();
    }

    void report_cancellation_error(Diagnostic diagnostic, std::size_t index, const ToolInvocationIdentity& call)
    {
        const std::lock_guard lock(mutex_);
        diagnostic = call_failure(std::move(diagnostic), request(), call.invocation.node);
        diagnostic.location.invocation = call.invocation;
        auto& node = progress_.nodes[index];
        node.attempts.back().diagnostics.push_back(diagnostic);
        if (terminal(node.status) && node.status != ExecutionStatus::Succeeded) {
            progress_.diagnostics.push_back(std::move(diagnostic));
        }
    }

    void unexpected_failure(const char* message = "The workflow worker raised an unexpected exception.")
    {
        const std::lock_guard lock(mutex_);
        observe_stop();
        if (terminal(progress_.status)) { return; }
        progress_.diagnostics.push_back(error(ErrorCode::ExecutionBoundaryFailure, message, request()));
        stop(ExecutionStatus::Failed);
        finish_if_done();
    }

    void blocked()
    {
        const std::lock_guard lock(mutex_);
        observe_stop();
        if (terminal(progress_.status)) { return; }
        progress_.diagnostics.push_back(error(ErrorCode::InvalidResolutionContext,
            "The workflow still has unresolved nodes and no active or ready producers.", request()));
        stop(ExecutionStatus::Failed);
        finish_if_done();
    }

    void mark_quiescent()
    {
        const std::lock_guard lock(mutex_);
        schedule_.release_inputs();
        progress_.quiescent = true;
        publish(RunObservationKind::RunQuiescent, progress_.status);
        changed_.notify_all();
    }

private:
    // These transitions run with mutex_ held, except initialization before
    // the new run is published.
    RunProgress snapshot() const
    {
        auto result = progress_;
        result.control_links = schedule_.links();
        return result;
    }

    std::optional<Diagnostic> commit_region(std::size_t slot, ExecutionStatus status, std::vector<OutputSlot> outputs,
        std::vector<Diagnostic> diagnostics, std::vector<ControlOutputId> outlets = {})
    {
        const auto attempt = std::get<AttemptId>(RuntimeIdFactory::from_value<AttemptId>(0));
        auto& node = progress_.nodes[slot];
        auto result = NodeResult::create({{identity(), *node.invocation, attempt}, status, Judgement::NotEvaluated,
            std::move(outputs), std::move(diagnostics), {}, std::move(outlets)});
        if (auto* bad = std::get_if<Diagnostic>(&result)) { return std::move(*bad); }
        const auto& record = std::get<NodeResult>(result);
        auto inserted = store_result(record);
        if (auto* bad = std::get_if<Diagnostic>(&inserted)) { return std::move(*bad); }
        node.status = status;
        active_regions_.erase(slot);
        --remaining_;
        publish(RunObservationKind::ResultPublished, status, record.data().identity);
        return {};
    }

    void terminate_region(std::size_t slot, ExecutionStatus status, std::vector<Diagnostic> diagnostics)
    {
        // Terminal records have no business outputs or control outlets to validate.
        if (auto invalid = commit_region(slot, status, {}, std::move(diagnostics))) { throw std::logic_error(invalid->message); }
    }

    bool closed() const { return stopping_ || progress_.policy_stop || terminal(progress_.status); }

    bool recovery_started(std::size_t slot) const
    {
        const auto& flow = *find_workflow(request().snapshot().solution(), identity().workflow);
        const auto node = progress_.nodes[slot].node;
        const auto& outlet = find_node(flow, node)->execution_policy.error_output;
        return outlet && std::ranges::any_of(flow.control_links, [&](const auto& edge) {
            if (edge.source != node || edge.output != outlet) { return false; }
            const auto target = schedule_.find(schedule_.frame_of(slot), edge.target);
            return target && progress_.nodes[*target].invocation.has_value();
        });
    }

    void close_dispatch(WorkflowStop cause)
    {
        const bool timeout = cause.reason == WorkflowStopReason::WorkflowTimeout;
        progress_.policy_stop = std::move(cause);
        progress_.end_continuous = true;
        if (solution_wake_) { solution_wake_->stop_dispatch(); }
        schedule_.stop(timeout ? ControlCloseReason::TimedOut : ControlCloseReason::BusinessNG);
        // Interrupted containers have a real start and child traces, but no complete output.
        // Leave all issued tool calls eligible until their actual completion.
        for (std::size_t i = 0; i < progress_.nodes.size(); ++i) {
            auto& node = progress_.nodes[i];
            // A configured error outlet may itself be skipped. Only a recovery
            // that actually started in this scope can account for the failure.
            if (node.status == ExecutionStatus::Failed || node.status == ExecutionStatus::TimedOut) {
                node.error_handled = node.error_handled && recovery_started(i);
                if (!node.error_handled && !drain_failure_) { drain_failure_ = node.status; }
            }
            if (node.status != ExecutionStatus::Pending && !active_regions_.contains(i)) { continue; }
            node.status = ExecutionStatus::Skipped;
            node.skip_reason = timeout ? NodeSkipReason::RunTimedOut : NodeSkipReason::BusinessNG;
            --remaining_;
        }
        active_regions_.clear();
    }

    void check_deadline()
    {
        if (!deadline_ || stopping_ || terminal(progress_.status) || Clock::now() < *deadline_) { return; }
        deadline_.reset(); // Never park on an expired timer while a tool drains.
        WorkflowStop cause{WorkflowStopReason::WorkflowTimeout, identity().workflow, {}, policy_.timeout_ms};
        for (const auto& call : eligible_) {
            if (call) { cause.invocation = call->invocation; break; }
        }
        close_dispatch(std::move(cause));
    }

    void observe_stop()
    {
        if (cancel_requested_) { stop(ExecutionStatus::Cancelled); }
        check_deadline();
        if (stopping_ || progress_.policy_stop) { finish_if_done(); }
    }

    void fail_step(std::size_t index, Diagnostic diagnostic)
    {
        auto& node = progress_.nodes[index];
        progress_.diagnostics.push_back(call_failure(std::move(diagnostic), request(), node.node));
        node.status = ExecutionStatus::Failed;
        eligible_[index].reset();
        --remaining_;
        stop(ExecutionStatus::Failed);
        finish_if_done();
    }

    bool recoverable(std::size_t index, ExecutionStatus status) const
    {
        return !closed() && (status == ExecutionStatus::Failed || status == ExecutionStatus::TimedOut)
            && schedule_.has_error_route(index);
    }

    void apply_skips()
    {
        for (const auto& [index, reason] : schedule_.take_skipped()) {
            auto& node = progress_.nodes[index];
            node.status = ExecutionStatus::Skipped;
            node.skip_reason = reason;
            --remaining_;
        }
    }

    void stop(ExecutionStatus status)
    {
        if (stopping_ || terminal(progress_.status)) { return; }
        stopping_ = status;
        schedule_.stop(close_reason(status));
        while (!active_regions_.empty()) {
            const auto slot = *active_regions_.begin();
            std::vector<Diagnostic> diagnostics;
            if (status == ExecutionStatus::Failed) {
                diagnostics.push_back(error(ErrorCode::SourceFailed, "Region did not complete after a failure in the running workflow.", request(), progress_.nodes[slot].node));
            }
            terminate_region(slot, status, std::move(diagnostics));
        }
        for (auto& node : progress_.nodes) {
            if (node.status != ExecutionStatus::Pending) { continue; }
            node.status = ExecutionStatus::Skipped;
            node.skip_reason = stop_reason(status);
            --remaining_;
        }
    }

    OutputAbsenceReason skipped_export(std::size_t slot) const
    {
        if (const auto absent = schedule_.source_absence(slot)) {
            if (const auto* failed = std::get_if<UpstreamFailure>(&*absent)) {
                return *failed == UpstreamFailure::TimedOut ? OutputAbsenceReason::TimedOut : OutputAbsenceReason::Failed;
            }
        }
        const auto reason = progress_.nodes[slot].skip_reason;
        return reason == NodeSkipReason::Disabled || reason == NodeSkipReason::UpstreamClosed
            ? OutputAbsenceReason::Disabled : OutputAbsenceReason::NotSelected;
    }

    WorkflowPublicResult export_workflow(ExecutionStatus status) const
    {
        const auto& flow = *find_workflow(request().snapshot().solution(), identity().workflow);
        WorkflowPublicResult result;
        for (const auto& port : flow.interface.outputs) {
            OutputContent content = NotProduced{terminal_absence(status)};
            if (status == ExecutionStatus::Succeeded) {
                const auto mapping = std::ranges::find(flow.outputs, port.id, &OutputMapping::output);
                if (mapping == flow.outputs.end()) { throw std::logic_error("Missing validated workflow output mapping."); }
                if (const auto record = body_result(0, mapping->source.node)) {
                    content = project_export(*record, mapping->source, port.semantics);
                    if (auto* invalid = std::get_if<InvalidOutput>(&content)) {
                        auto& location = invalid->diagnostic.location;
                        location.solution = request().snapshot().solution().id;
                        location.workflow = flow.id;
                        location.node = mapping->source.node;
                        location.output = port.id;
                        location.invocation = record->data().identity.invocation;
                    }
                    result.exports.push_back({port.id, mapping->source, record->data().identity});
                } else if (const auto slot = schedule_.find(0, mapping->source.node)) {
                    content = NotProduced{skipped_export(*slot)};
                } else {
                    content = NotProduced{OutputAbsenceReason::NotSelected};
                }
            }
            result.outputs.push_back({port.id, port.type, std::move(content)});
        }
        if (status == ExecutionStatus::Succeeded) { result.selected_control_outputs = exported_controls(0, flow.control_exports); }
        return result;
    }

    void finish_if_done()
    {
        if (remaining_ != 0 || terminal(progress_.status)) { return; }
        check_deadline();
        auto status = stopping_.value_or(drain_failure_.value_or(ExecutionStatus::Succeeded));
        const auto timed_out = [&] {
            return !stopping_ && progress_.policy_stop &&
                progress_.policy_stop->reason == WorkflowStopReason::WorkflowTimeout;
        };
        if (timed_out()) { status = ExecutionStatus::TimedOut; }
        if (std::holds_alternative<WorkflowTarget>(request().target())) {
            try {
                public_result_ = export_workflow(status);
                check_deadline();
                if (timed_out() && status != ExecutionStatus::TimedOut) {
                    status = ExecutionStatus::TimedOut;
                    public_result_ = export_workflow(status);
                }
            } catch (...) {
                status = ExecutionStatus::Failed;
                progress_.diagnostics.push_back(error(ErrorCode::ExecutionBoundaryFailure,
                    "Could not publish the root workflow result.", request()));
            }
        }
        progress_.status = status;
        if (progress_.started_at) {
            progress_.elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - *progress_.started_at);
        }
        if (timed_out()) {
            const auto& cause = *progress_.policy_stop;
            auto message = "Workflow " + cause.workflow.to_string() + " exceeded its " +
                std::to_string(cause.timeout_ms) + " ms limit (elapsed " +
                std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(*progress_.elapsed).count()) + " ms).";
            auto issue = error(ErrorCode::WorkflowTimedOut, std::move(message), request());
            if (cause.invocation) {
                issue.location.node = cause.invocation->node;
                issue.location.invocation = cause.invocation;
            }
            progress_.diagnostics.push_back(std::move(issue));
        }
        publish(RunObservationKind::RunCompleted, progress_.status);
        if (solution_wake_) { solution_wake_->signal(); }
        changed_.notify_all();
    }

    void publish(RunObservationKind kind, ExecutionStatus status, std::optional<ResultIdentity> result = {}) noexcept
    {
        if (const auto observers = observers_.lock()) { observers->publish(identity(), kind, status, result); }
    }

    void open_group_locals(NodeId group, ExecutionScopeId scope)
    {
        if (const auto initial = local_initial_.find(group); initial != local_initial_.end()) {
            progress_.group_local_variables.push_back({scope, group, initial->second});
        }
    }

    template<class Progress> auto visible_locals(Progress& progress, ExecutionScopeId scope) const -> decltype(&progress.local_variables)
    {
        if (scope == schedule_.scope(0).id && !debug_parent_) { return &progress.local_variables; }
        auto& groups = progress.group_local_variables;
        const auto group = std::ranges::find(groups, scope, &GroupLocalVariables::scope);
        return group == groups.end() ? nullptr : &group->variables;
    }

    Result<std::monostate> store_result(const NodeResult& result)
    {
        const auto& data = result.data();
        const auto& call = data.identity.invocation;
        const auto& flow = *find_workflow(request().snapshot().solution(), identity().workflow);
        const auto& bindings = find_node(flow, call.node)->result_variables;
        if (bindings.empty() || !module_completion_code(data.status) || data.flow == InvocationFlow::CloseBranch) {
            return results_.insert(request().snapshot(), result);
        }
        return results_.insert(request().snapshot(), result, [&]() -> Result<std::monostate> {
            // The accepted record includes engine-derived status even when preparation or I/O failed.
            auto lookup = results_.lookup(data.identity.run, call);
            if (auto* bad = std::get_if<Diagnostic>(&lookup)) { return *bad; }
            const auto& accepted = *std::get<std::optional<NodeResult>>(lookup);
            std::vector<GlobalWrite> globals;
            const auto origin = SessionInvocationKey{identity().snapshot.session, call};
            std::optional<std::vector<GlobalVariableEntry>> local_updates;
            auto* locals = visible_locals(progress_, call.scope);
            const auto shared = shared_.lock();
            for (const auto& binding : bindings) {
                const auto* slot = accepted.output(binding.output);
                const auto* value = slot ? std::get_if<DataValue>(&slot->content) : nullptr;
                if (!value) { continue; }
                if (binding.scope == VariableScope::Global) {
                    const auto* def = shared ? shared->variable_definition(binding.variable) : nullptr;
                    if (!def) { return error(ErrorCode::UnknownTarget, "The mapped global variable is unavailable.", request(), call.node); }
                    globals.push_back({binding.variable, def->type == value->type() ? *value : DataValue::some(*value)});
                } else {
                    if (!locals) { return error(ErrorCode::ScopeViolation, "The mapped local scope is unavailable.", request(), call.node); }
                    if (!local_updates) { local_updates = *locals; }
                    auto item = std::ranges::find(*local_updates, binding.variable, &GlobalVariableEntry::variable);
                    if (item == local_updates->end()) { return error(ErrorCode::UnknownTarget, "The mapped local variable is unavailable.", request(), call.node); }
                    if (item->revision == UINT64_MAX) { return error(ErrorCode::IdentityExhausted, "The local variable revision cannot wrap.", request(), call.node); }
                    item->current_value = item->current_value.type() == value->type() ? *value : DataValue::some(*value);
                    ++item->revision;
                    item->update_origin = origin;
                }
            }
            if (!globals.empty()) {
                auto written = shared->write_many(globals, origin);
                if (auto* bad = std::get_if<Diagnostic>(&written)) { return *bad; }
            }
            if (local_updates) { locals->swap(*local_updates); }
            return std::monostate{};
        });
    }

    std::shared_ptr<WorkflowActivitySink> activity_;
    mutable std::mutex mutex_;
    std::condition_variable changed_;
    const std::shared_ptr<RunWakeup> wakeup_;
    const std::weak_ptr<detail::ObservationHub> observers_;
    const std::shared_ptr<detail::SolutionWake> solution_wake_;
    detail::ScopedSchedule schedule_;
    std::set<std::size_t> active_regions_;
    std::vector<std::size_t> frame_trace_indices_;
    RunProgress progress_;
    std::optional<WorkflowPublicResult> public_result_;
    WorkflowRunPolicy policy_{};
    std::optional<Clock::time_point> deadline_;
    std::optional<ExecutionStatus> drain_failure_;
    std::map<std::size_t, NodeResult> pending_retries_;
    bool cancel_requested_{false};
    std::optional<ExecutionStatus> stopping_;
    std::size_t remaining_;
    std::vector<std::optional<ToolInvocationIdentity>> eligible_;
    ResultStore results_;
    LocalInitialValues local_initial_;
    std::optional<NodeId> debug_parent_;
    std::weak_ptr<SharedDataService> shared_;
};

void record_numeric_value(RunBindingTrace& trace, const DataValue& value)
{
    if (const auto* integer = value.as_int64()) { trace.numeric_value = *integer; }
    else if (const auto* real = value.as_float64()) { trace.numeric_value = *real; }
}

std::vector<RunBindingTrace> trace_bindings(const InvocationPreparation& preparation)
{
    const auto& bindings = std::visit([](const auto& value) -> const std::vector<TargetResolution>& {
        return value.bindings;
    }, preparation);
    std::vector<RunBindingTrace> traces;
    traces.reserve(bindings.size());
    for (const auto& binding : bindings) {
        RunBindingTrace trace{binding.target, std::visit([](const auto& value) { return value.sources; }, binding.resolution)};
        if (const auto* resolved = std::get_if<ResolvedBinding>(&binding.resolution)) {
            trace.regions = resolved->regions;
            record_numeric_value(trace, resolved->value);
        }
        traces.push_back(std::move(trace));
    }
    return traces;
}

Diagnostic preparation_error(const InvocationPreparation& preparation, const RunRequest& request, NodeId node)
{
    if (const auto* failure = std::get_if<InvocationFailure>(&preparation)) { return failure->diagnostic; }
    if (const auto* unavailable = std::get_if<UnavailableInvocation>(&preparation)) {
        for (const auto& binding : unavailable->bindings) {
            if (const auto* source = std::get_if<UnavailableBinding>(&binding.resolution)) { return source->diagnostic; }
        }
    }
    return error(ErrorCode::InvalidResolutionContext, "Invocation preparation produced an unexpected state.", request, node);
}

Result<NodeResult> failed_call(const RunRequest& request, const PreparedInvocation& invocation, Diagnostic diagnostic)
{
    const auto node = invocation.context.data().identity.invocation.node;
    return terminal_record(invocation, ToolCompletionStatus::Failed, {call_failure(std::move(diagnostic), request, node)});
}

// Tickets are ordered only against earlier conflicting uses. A multi-resource
// request holds all its claims or none, including its serialized state domain.
class CallArbiter {
    using StateKey = std::pair<std::uint64_t, std::optional<WorkflowRunId>>;
    using Key = std::variant<ResourceId, StateKey>;
    using Claims = std::map<Key, bool>; // true for exclusive access.
public:
    class Ticket {
        friend class CallArbiter;
    public:
        ~Ticket() { if (owner_) { owner_->release(*this); } }
        bool granted() const noexcept { return granted_.load(); }
        Ticket(const Ticket&) = delete;
        Ticket& operator=(const Ticket&) = delete;
    private:
        Ticket(Claims claims, std::shared_ptr<RunWakeup> wakeup) : claims_(std::move(claims)), wakeup_(std::move(wakeup)) {}
        CallArbiter* owner_{};
        Claims claims_;
        std::shared_ptr<RunWakeup> wakeup_;
        std::atomic<bool> granted_{false};
    };

    std::shared_ptr<Ticket> request(const ToolExecutionConfiguration& configuration, const detail::RunStateBindings& states,
        WorkflowRunId run, const std::shared_ptr<RunWakeup>& wakeup)
    {
        const auto& fixed = configuration.data();
        Claims claims;
        for (const auto& binding : fixed.resources) {
            const auto& slot = *std::ranges::find(fixed.tool.resources, binding.slot, &ResourceRequirement::slot);
            auto& exclusive = claims[binding.resource.id];
            exclusive |= slot.exclusive || slot.kind == ResourceKind::Device;
        }
        if (const auto generation = detail::serialized_state_generation(states, fixed.node)) {
            claims.emplace(StateKey{*generation, configuration.effective_state()->scope == StateScope::WorkflowRun
                ? std::optional{run} : std::nullopt}, true);
        }
        if (claims.empty()) { return {}; }

        auto ticket = std::shared_ptr<Ticket>(new Ticket(std::move(claims), wakeup));
        const std::lock_guard lock(mutex_);
        const auto entry = requests_.insert(requests_.end(), ticket.get());
        ticket->owner_ = this;
        ticket->granted_ = available(entry);
        return ticket;
    }
private:
    using Requests = std::list<Ticket*>;
    bool available(Requests::const_iterator current) const
    {
        const auto& claims = (*current)->claims_;
        for (auto it = requests_.begin(); it != current; ++it) {
            for (const auto& [key, exclusive] : (*it)->claims_) {
                const auto other = claims.find(key);
                if (other != claims.end() && (exclusive || other->second)) { return false; }
            }
        }
        return true;
    }

    void release(Ticket& ticket) noexcept
    {
        const std::lock_guard lock(mutex_);
        requests_.remove(&ticket);
        for (auto it = requests_.begin(); it != requests_.end(); ++it) {
            if (!(*it)->granted_ && available(it)) {
                (*it)->granted_ = true;
                // Publication takes only the scheduler event lock. The scheduler
                // never enters this arbiter while holding that lock.
                (*it)->wakeup_->request();
            }
        }
    }
    std::mutex mutex_;
    Requests requests_;
};

struct ActiveCall {
    // Destroy after the operation, tool state lease and prepared resource leases.
    std::shared_ptr<CallArbiter::Ticket> access;
    PreparedInvocation invocation;
    std::shared_ptr<detail::InvocationStateLease> state{};
    std::optional<InvocationOperation> operation{};
    CallDecision decision{CallDecision::Waiting};
    std::optional<Clock::time_point> deadline{};
    std::jthread begin_worker{};
    std::jthread cancel_worker{};
};

struct GroupBody {
    const GroupConfiguration* configuration;
    std::size_t frame;
};

struct PinnedStateCatalog {
    std::optional<detail::StateCatalog> retired;
};

struct SharedServices {
    ConfigSnapshot snapshot;
    std::shared_ptr<SharedDataService> data;
    std::shared_ptr<CorrelationJoinService> joins;
    std::weak_ptr<PinnedStateCatalog> pins{};
};

Result<std::shared_ptr<SharedServices>> shared_services(const ConfigSnapshot& snapshot,
    const std::shared_ptr<SharedServices>& previous)
{
    if (previous && previous->snapshot.same_capture(snapshot)) { return previous; }
    const bool same_solution = previous && previous->snapshot.solution().id == snapshot.solution().id;
    auto data = SharedDataService::create(snapshot, same_solution ? previous->data : nullptr);
    if (auto* failure = std::get_if<Diagnostic>(&data)) { return std::move(*failure); }
    return std::make_shared<SharedServices>(SharedServices{snapshot, std::get<std::shared_ptr<SharedDataService>>(std::move(data)),
        same_solution ? previous->joins : std::make_shared<CorrelationJoinService>()});
}

struct Work {
    Work(ExecutionPlan configured, std::shared_ptr<EngineRun> backend,
        std::shared_ptr<InvocationResourceProvider> provider, std::shared_ptr<SharedServices> shared)
        : resources(std::move(provider)), services(std::move(shared)), plan(std::move(configured)), run(std::move(backend)),
          issued(run->nodes().size()) {
        const auto& flow = *find_workflow(plan.request().snapshot().solution(), run->identity().workflow);
        timed = (flow.run_policy.timeout_ms && std::holds_alternative<WorkflowTarget>(plan.request().target())) ||
            std::ranges::any_of(flow.nodes, [&](const Node& node) {
                return node.execution_policy.timeout_ms != 0 && plan.tool(node.id);
            });
    }

    const std::shared_ptr<InvocationResourceProvider> resources;
    const std::shared_ptr<SharedServices> services;
    ExecutionPlan plan;
    std::shared_ptr<EngineRun> run;
    IdSequence<InvocationId> calls;
    IdSequence<ExecutionScopeId> scopes{std::get<ExecutionScopeId>(RuntimeIdFactory::from_value<ExecutionScopeId>(1))};
    std::map<std::size_t, detail::LoopExecution> loops;
    std::map<std::size_t, GroupBody> groups;
    std::optional<std::chrono::steady_clock::time_point> timer;
    std::vector<std::optional<InvocationId>> issued;
    std::map<std::size_t, ActiveCall> active_calls;
    std::map<std::size_t, InvocationContextData> retries; // Frozen input and parameter values, with no live leases.
    bool timed{};
    std::map<std::size_t, std::shared_ptr<CallArbiter::Ticket>> waiting_access;
    detail::RunStateBindings state_bindings;
    detail::RunStateCells run_states;
};

enum class WorkStep { Parked, Ready, Finished };

bool settle_call(Work& work, std::size_t index, ActiveCall& call)
{
    auto& run = *work.run;
    const auto& context = call.invocation.context.data();
    bool timed_out = false;
    if (call.decision == CallDecision::Waiting || (call.decision == CallDecision::Retry && run.dispatch_closed())) {
        std::optional<Result<NodeResult>> projected;
        if (call.operation && !run.stopping() && call.decision != CallDecision::Retry) {
            const auto now = Clock::now();
            const auto progress = call.operation->poll();
            timed_out = call.deadline && (progress.completed_at
                ? *progress.completed_at > *call.deadline : now >= *call.deadline);
            if (timed_out) {
                projected = unsuccessful_record(run.identity(), context, ExecutionStatus::TimedOut,
                    {error(ErrorCode::SourceTimedOut, "The tool attempt exceeded its execution timeout.", run.request(), context.identity.invocation.node)});
            } else if (progress.completion) {
                auto result = checked_node_result(call.invocation, *progress.completion);
                if (auto* failure = std::get_if<Diagnostic>(&result)) {
                    result = failed_call(run.request(), call.invocation, std::move(*failure));
                }
                projected = std::move(result);
            }
        }
        call.decision = run.accept_completion(index, context, call.state.get(), std::move(projected));
    }
    if (timed_out || call.decision == CallDecision::Cancel) {
        if (call.decision == CallDecision::Cancel) { call.decision = CallDecision::Stop; }
        const auto& policy = context.configuration.data().tool.execution;
        if (call.operation && policy.cancellation == ToolCancellation::Cooperative && !call.cancel_worker.joinable()) {
            const auto cancel = [run = work.run, operation = *call.operation, index, identity = context.identity] {
                auto result = operation.request_cancel();
                if (auto* failure = std::get_if<Diagnostic>(&result)) {
                    run->report_cancellation_error(std::move(*failure), index, identity);
                }
            };
            if (work.timed) {
                // Adapter cancellation can block. Keep other deadlines live and join this
                // callback before releasing the attempt's ticket or entering its retry.
                try { call.cancel_worker = std::jthread(cancel); }
                catch (const std::system_error&) {
                    run.report_cancellation_error(error(ErrorCode::ExecutionBoundaryFailure,
                        "Could not dispatch cooperative cancellation.", run.request(), context.identity.invocation.node), index, context.identity);
                }
            } else {
                cancel();
            }
        }
    }
    return !call.operation || (call.decision != CallDecision::Waiting && call.operation->physically_exited());
}

void settle_notified(Work& work)
{
    auto& run = *work.run;
    const auto& wakeup = run.wakeup();
    for (auto next = work.active_calls.begin(); next != work.active_calls.end();) {
        const auto current = next++;
        auto& [index, call] = *current;
        const auto identity = call.invocation.context.data().identity;
        const bool notified = wakeup->consume(identity);
        const bool due = call.decision == CallDecision::Waiting && call.deadline && Clock::now() >= *call.deadline;
        const bool interrupted = (call.decision == CallDecision::Waiting && run.stopping()) ||
            (call.decision == CallDecision::Retry && run.dispatch_closed());
        if (call.operation && !notified && !due && !interrupted) { continue; }
        if (!settle_call(work, index, call)) { continue; }
        const auto source = index;
        const bool advance = call.decision == CallDecision::Advance;
        if (call.decision == CallDecision::Retry) {
            auto fixed = call.invocation.context.data();
            fixed.resources.clear();
            fixed.image_archive_writer.reset();
            fixed.image_storage_writer.reset();
            fixed.state.reset();
            fixed.shared_data.reset();
            fixed.correlation_join.reset();
            work.retries.emplace(index, std::move(fixed));
            work.waiting_access.try_emplace(index);
        }
        wakeup->forget(identity);
        work.active_calls.erase(current); // Releases the prepared inputs and leases.
        if (advance) { run.complete_control(source, identity); }
    }
}

Result<std::monostate> prepare_call(ActiveCall& call, ToolInstance& instance,
    detail::NodeStateService& states, Work& work)
{
    auto& invocation = call.invocation;
    const auto& configuration = invocation.context.data().configuration.data();
    auto acquired = states.acquire(invocation.context, instance, work.state_bindings, work.run_states);
    if (auto* failure = std::get_if<Diagnostic>(&acquired)) { return std::move(*failure); }
    call.state = std::get<std::shared_ptr<detail::InvocationStateLease>>(std::move(acquired));
    const auto& changes = work.plan.request().trigger().directories;
    const auto change = std::ranges::find(changes, configuration.node, &DirectoryChange::node);
    const bool external = configuration.tool.execution.effects == ToolEffects::External;
    if (external || call.state || configuration.tool.has_shared_targets() || configuration.tool.requires_correlation_join || change != changes.end()) {
        auto data = invocation.context.data();
        data.state = call.state;
        if (external) {
            data.still_enabled = [request = work.plan.request()] { return request.still_enabled(); };
        }
        if (change != changes.end()) {
            data.changed_image_files = change->changed_files;
            data.directory_version = change->version;
        }
        const auto& picks = work.plan.request().trigger().local_images;
        const auto pick = std::ranges::find_if(picks, [&](const core::LocalImagePick& item) {
            return item.workflow == configuration.workflow && item.node == configuration.node;
        });
        if (pick != picks.end()) { data.local_image = *pick; }
        if (configuration.tool.has_shared_targets()) { data.shared_data = work.services->data; }
        if (configuration.tool.requires_correlation_join) { data.correlation_join = work.services->joins; }
        auto fixed = InvocationContext::create(data);
        if (auto* failure = std::get_if<Diagnostic>(&fixed)) { return std::move(*failure); }
        invocation.context = std::get<InvocationContext>(std::move(fixed));
    }
    return std::monostate{};
}

Result<InvocationOperation> launch_call(ActiveCall& call, std::shared_ptr<ToolInstance> instance, Work& work)
{
    auto& invocation = call.invocation;
    const auto& flow = *find_workflow(work.plan.request().snapshot().solution(), work.run->identity().workflow);
    const auto timeout = find_node(flow, invocation.context.data().identity.invocation.node)->execution_policy.timeout_ms;
    if (timeout) { call.deadline = Clock::now() + std::chrono::milliseconds(timeout); }
    // A blocking begin (including a sibling on this run) must leave the scheduler
    // free to observe the deadline and publish a logical timeout before physical exit.
    return InvocationOperation::start(std::move(instance), invocation.context, work.timed ? &call.begin_worker : nullptr);
}

void start_region(Work& work, std::size_t slot, const ResolutionContext& context)
{
    auto& run = *work.run;
    const auto& flow = *find_workflow(run.request().snapshot().solution(), run.identity().workflow);
    const auto& group = std::get<GroupConfiguration>(find_node(flow, context.consumer.node)->configuration);
    std::vector<RunBindingTrace> traces;
    std::vector<RunInput> inputs;
    for (const auto& port : group.interface.inputs) {
        if (group.loop && port.id.text() == "index") { continue; }
        auto resolution = work.plan.resolver().resolve(context, port.id, run.results_for_binding());
        traces.push_back({port.id, std::visit([](const auto& value) { return value.sources; }, resolution)});
        if (auto* fixed = std::get_if<ResolvedBinding>(&resolution)) {
            traces.back().regions = std::move(fixed->regions);
            record_numeric_value(traces.back(), fixed->value);
            inputs.push_back({port.id, std::move(fixed->value)});
        } else if (std::holds_alternative<PendingBinding>(resolution)) {
            run.wait_for_data(slot, std::move(traces));
            return;
        } else {
            auto diagnostic = std::holds_alternative<BindingFailure>(resolution)
                ? std::get<BindingFailure>(resolution).diagnostic : std::get<UnavailableBinding>(resolution).diagnostic;
            run.preparation_failed(slot, std::move(diagnostic), std::move(traces));
            return;
        }
    }
    if (work.resources) {
        for (std::size_t i = 0; i < inputs.size(); ++i) {
            auto checked = detail::validate_selected_resources(*work.resources, run.request().snapshot().solution(),
                inputs[i].id, inputs[i].value, traces[i].sources);
            if (auto* failure = std::get_if<Diagnostic>(&checked)) {
                run.preparation_failed(slot, std::move(*failure), std::move(traces));
                return;
            }
        }
    }
    if (!group.loop) {
        const auto id = work.scopes.next();
        if (const auto* failure = std::get_if<Diagnostic>(&id)) {
            run.preparation_failed(slot, *failure, std::move(traces));
            return;
        }
        if (run.start_region(slot, context.consumer, std::move(traces))) {
            auto frame = run.enter_body(work.plan, context.consumer, group, std::move(inputs), slot, std::get<ExecutionScopeId>(id));
            if (frame) { work.groups.emplace(slot, GroupBody{&group, *frame}); }
        }
        return;
    }
    auto created = detail::LoopExecution::create(group, context.consumer, std::move(inputs));
    if (auto* bad = std::get_if<Diagnostic>(&created)) {
        run.preparation_failed(slot, *bad, std::move(traces));
        return;
    }
    if (run.start_region(slot, context.consumer, std::move(traces))) {
        work.loops.emplace(slot, std::get<detail::LoopExecution>(std::move(created)));
    }
}

Result<bool> collect_iteration(EngineRun& run, detail::LoopExecution& loop)
{
    std::vector<RunLoopExportTrace> traces;
    for (const auto& spec : loop.group->loop->exports) {
        const auto& source = std::ranges::find(loop.group->outputs, spec.output, &OutputMapping::output)->source;
        const auto record = run.body_result(*loop.frame, source.node);
        if (!record) { return error(ErrorCode::InputUnavailable, "Loop export has no invocation in this iteration.", run.request(), source.node); }
        const auto port = std::ranges::find(loop.group->interface.outputs, spec.output, &OutputDescriptor::id);
        auto value = project_output_value(*record, source, port->semantics);
        if (const auto* bad = std::get_if<Diagnostic>(&value)) { return *bad; }
        traces.push_back({spec.output, source, record->data().identity});
        auto saved = loop.collect(spec, std::get<DataValue>(value));
        if (const auto* bad = std::get_if<Diagnostic>(&saved)) { return *bad; }
    }
    run.record_iteration_exports(*loop.frame, std::move(traces));
    if (const auto target = loop.group->loop->break_source) {
        const auto record = run.body_result(*loop.frame, *target);
        if (record && record->data().status == ExecutionStatus::Succeeded) { return false; }
    }
    return loop.advance();
}

std::chrono::steady_clock::time_point interval_deadline(std::int64_t milliseconds)
{
    using Clock = std::chrono::steady_clock;
    const auto now = Clock::now();
    const auto available = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::time_point::max() - now);
    return milliseconds >= available.count() ? Clock::time_point::max() : now + std::chrono::milliseconds(milliseconds);
}

Result<std::vector<OutputSlot>> group_outputs(EngineRun& run, const GroupBody& group, std::vector<RunExportTrace>& traces)
{
    std::vector<OutputSlot> outputs;
    for (const auto& mapping : group.configuration->outputs) {
        const auto& port = *std::ranges::find(group.configuration->interface.outputs, mapping.output, &OutputDescriptor::id);
        const auto record = run.body_result(group.frame, mapping.source.node);
        if (!record) {
            auto failure = error(ErrorCode::InputUnavailable, "Group output producer did not run in this call.", run.request(), mapping.source.node);
            failure.location.output = port.id;
            return failure;
        }
        traces.push_back({port.id, mapping.source, record->data().identity});
        auto value = project_export(*record, mapping.source, port.semantics);
        if (const auto* absent = std::get_if<NotProduced>(&value); absent && !allows_output_absence(port, absent->reason)) {
            auto failure = error(ErrorCode::InputUnavailable, "Group output producer did not produce a required value.", run.request(), mapping.source.node);
            failure.location.output = port.id;
            return failure;
        }
        if (auto* invalid = std::get_if<InvalidOutput>(&value)) {
            invalid->diagnostic.location.output = port.id;
            return std::move(invalid->diagnostic);
        }
        outputs.push_back({port.id, port.type, std::move(value)});
    }
    return outputs;
}

bool finish_groups(Work& work)
{
    auto& run = *work.run;
    bool changed = false;
    for (auto current = work.groups.begin(); current != work.groups.end() && run.can_continue();) {
        const auto& [slot, group] = *current;
        if (!run.body_done(group.frame)) { ++current; continue; }
        std::vector<RunExportTrace> traces;
        auto outputs = group_outputs(run, group, traces);
        auto selected = run.exported_controls(group.frame, group.configuration->control_exports);
        run.retire_body(group.frame);
        run.finish_region(slot, std::move(outputs), std::move(selected), GroupExports{group.frame, std::move(traces)});
        current = work.groups.erase(current);
        changed = true;
    }
    return changed;
}

bool advance_loops(Work& work)
{
    auto& run = *work.run;
    bool changed = false;
    work.timer.reset();
    for (auto it = work.loops.begin(); it != work.loops.end() && run.can_continue();) {
        auto current = it++;
        const auto slot = current->first;
        auto& loop = current->second;
        if (loop.frame) {
            if (!run.body_done(*loop.frame)) { continue; }
            const auto more = collect_iteration(run, loop);
            run.retire_body(*loop.frame);
            loop.frame.reset();
            changed = true;
            if (const auto* bad = std::get_if<Diagnostic>(&more)) {
                run.finish_region(slot, *bad);
                work.loops.erase(current);
                continue;
            }
            if (!std::get<bool>(more)) {
                run.finish_region(slot, loop.outputs());
                work.loops.erase(current);
                continue;
            }
            loop.due = interval_deadline(loop.group->loop->interval_ms);
        }
        if (!loop.in_range()) {
            run.finish_region(slot, loop.outputs());
            work.loops.erase(current);
            changed = true;
        } else if (std::chrono::steady_clock::now() < loop.due) {
            if (!work.timer || loop.due < *work.timer) { work.timer = loop.due; }
        } else {
            const auto id = work.scopes.next();
            if (const auto* bad = std::get_if<Diagnostic>(&id)) {
                run.finish_region(slot, *bad);
                work.loops.erase(current);
            } else {
                loop.frame = run.enter_body(work.plan, loop.call, *loop.group, loop.body_inputs(), slot, std::get<ExecutionScopeId>(id), loop.index);
            }
            changed = true;
        }
    }
    return changed;
}

void finish_pending_retry(Work& work, std::size_t index, std::optional<Diagnostic> failure = {})
{
    const auto retry = work.retries.extract(index);
    const auto& fixed = retry.mapped();
    auto& run = *work.run;
    std::optional<Result<NodeResult>> result;
    if (failure) {
        result = unsuccessful_record(run.identity(), fixed, ExecutionStatus::Failed,
            {call_failure(std::move(*failure), run.request(), fixed.identity.invocation.node)});
    }
    // During cleanup or arbiter wait the last attempt has already ended.
    // End the logical call without inventing a new dispatched attempt.
    if (run.accept_completion(index, fixed, nullptr, std::move(result), false) == CallDecision::Advance) {
        run.complete_control(index, fixed.identity);
    }
}

void start_node(Work& work, std::size_t index, detail::NodeStateService& states, CallArbiter& arbitration,
    const auto& state_turn)
{
    auto& run = *work.run;
    const auto& request = work.plan.request();
    const auto node = run.nodes()[index];
    const auto scope = run.scope_for(index);
    const auto attempt = std::get<AttemptId>(RuntimeIdFactory::from_value<AttemptId>(0));
    work.issued.resize(run.nodes().size());
    auto& issued = work.issued[index];
    if (!issued) {
        auto next = work.calls.next();
        if (auto* failure = std::get_if<Diagnostic>(&next)) {
            run.preparation_failed(index, std::move(*failure));
            return;
        }
        issued = std::get<InvocationId>(next);
    }
    const auto context = run.context_for(index, {run.identity().run, node, scope, *issued});
    const auto* prepared_tool = work.plan.tool(node);
    if (!prepared_tool) {
        start_region(work, index, context);
        return;
    }
    const auto& tool = *prepared_tool;
    auto waiting = work.waiting_access.extract(index);
    auto access = waiting.empty() ? std::shared_ptr<CallArbiter::Ticket>{} : std::move(waiting.mapped());
    const auto reserve = [&] {
        if (tool.configuration().data().tool.state_in_admission_order && !state_turn(node)) { return false; }
        if (!access) { access = arbitration.request(tool.configuration(), work.state_bindings, run.identity().run, run.wakeup()); }
        return !access || access->granted();
    };
    const auto retry = work.retries.find(index);
    const auto prepare = [&]() -> InvocationPreparation {
        if (retry == work.retries.end()) {
            return tool.prepare_when_available(context, attempt, run.results_for_binding(), work.resources.get(), reserve);
        }
        if (!reserve()) { return WaitingForAccess{}; }
        auto fixed = retry->second;
        auto next = RuntimeIdFactory::next(fixed.identity.attempt);
        if (auto* failure = std::get_if<Diagnostic>(&next)) { return InvocationFailure{std::move(*failure)}; }
        fixed.identity.attempt = std::get<AttemptId>(next);
        auto prepared = tool.prepare_retry(std::move(fixed), work.resources.get());
        if (auto* failure = std::get_if<Diagnostic>(&prepared)) { return InvocationFailure{std::move(*failure)}; }
        return std::get<PreparedInvocation>(std::move(prepared));
    };
    auto prepared = prepare();
    if (!run.can_continue()) { return; }
    if (std::holds_alternative<WaitingForAccess>(prepared)) {
        work.waiting_access.emplace(index, std::move(access));
        return;
    }
    auto trace = trace_bindings(prepared);
    if (std::holds_alternative<PendingInvocation>(prepared)) {
        run.wait_for_data(index, std::move(trace));
        return;
    }
    auto* invocation = std::get_if<PreparedInvocation>(&prepared);
    if (!invocation) {
        auto failure = preparation_error(prepared, request, node);
        if (retry != work.retries.end()) { finish_pending_retry(work, index, std::move(failure)); }
        else { run.preparation_failed(index, std::move(failure), std::move(trace), context.consumer); }
        return;
    }
    if (!run.can_continue()) { return; }
    auto created = work.plan.create_instance(node);
    if (auto* failure = std::get_if<Diagnostic>(&created)) {
        if (retry != work.retries.end()) { finish_pending_retry(work, index, std::move(*failure)); }
        else { run.preparation_failed(index, std::move(*failure), std::move(trace), context.consumer); }
        return;
    }
    const auto [entry, inserted] = work.active_calls.emplace(index, ActiveCall{access, std::move(*invocation)});
    if (!inserted) { throw std::logic_error("The node already owns an active invocation."); }
    auto& call = entry->second;
    const auto identity = call.invocation.context.data().identity;
    auto instance = std::get<std::shared_ptr<ToolInstance>>(std::move(created));
    auto setup = prepare_call(call, *instance, states, work);
    const auto& wakeup = run.wakeup();
    wakeup->expect(identity);
    if (!run.start_call(index, call.invocation.context, std::move(trace))) {
        if (call.state) { call.state->settle(false); }
        wakeup->forget(identity);
        work.active_calls.erase(entry);
        return;
    }
    if (retry != work.retries.end()) { work.retries.erase(retry); }
    auto started = std::holds_alternative<Diagnostic>(setup)
        ? Result<InvocationOperation>{std::get<Diagnostic>(std::move(setup))}
        : launch_call(call, std::move(instance), work);
    if (auto* failure = std::get_if<Diagnostic>(&started)) {
        auto result = failed_call(request, call.invocation, std::move(*failure));
        call.decision = run.accept_completion(index, call.invocation.context.data(), call.state.get(), std::move(result), false);
        wakeup->signal(identity, InvocationWaitTarget::PhysicalExit);
        return;
    }
    call.operation = std::get<InvocationOperation>(std::move(started));
    // Register exit first so logical publication failures still leave a way
    // to observe physical cleanup. Already reached events signal immediately.
    const auto exit = call.operation->notify_when(InvocationWaitTarget::PhysicalExit, wakeup);
    const auto completion = call.operation->notify_when(InvocationWaitTarget::LogicalCompletion, wakeup);
    const auto* failure = std::get_if<Diagnostic>(&exit);
    if (!failure) { failure = std::get_if<Diagnostic>(&completion); }
    if (failure) {
        call.decision = run.accept_completion(index, call.invocation.context.data(), call.state.get(),
            failed_call(request, call.invocation, *failure), false);
        wakeup->signal(identity, InvocationWaitTarget::LogicalCompletion);
    }
}

WorkStep execute_step(Work& work, detail::NodeStateService& states, CallArbiter& arbitration,
    const auto& state_turn, const auto& release_state_turns)
{
    auto& run = *work.run;
    run.begin_step();
    settle_notified(work);
    const bool group_progress = finish_groups(work);
    const bool loop_progress = advance_loops(work);
    // Downstream begin() may block. Publish released turns before entering it.
    release_state_turns();
    const auto granted = [&](const auto& entry) {
        return entry.second ? entry.second->granted() : state_turn(run.nodes()[entry.first]);
    };
    std::optional<std::size_t> ready;
    if (run.can_continue()) {
        const auto retry = std::ranges::find_if(work.waiting_access, granted);
        ready = retry != work.waiting_access.end() ? std::optional{retry->first} : run.take_ready();
        if (ready) { start_node(work, *ready, states, arbitration, state_turn); }
    }
    if (run.dispatch_closed()) {
        work.timer.reset();
        work.waiting_access.clear();
        while (!work.retries.empty()) { finish_pending_retry(work, work.retries.begin()->first); }
    }
    for (const auto& [index, call] : work.active_calls) {
        if (call.decision == CallDecision::Waiting && call.deadline && (!work.timer || *call.deadline < *work.timer)) {
            work.timer = call.deadline;
        }
    }
    if (std::ranges::any_of(work.waiting_access, granted)
        || ((!work.loops.empty() || !work.groups.empty()) && !run.dispatch_closed() && (ready || loop_progress || group_progress))
        || run.has_ready() || (run.dispatch_closed() && std::ranges::any_of(work.active_calls, [&](const auto& entry) {
            return entry.second.decision == CallDecision::Retry ||
                (entry.second.decision == CallDecision::Waiting && run.stopping());
        }))) {
        return WorkStep::Ready;
    }
    if (!work.active_calls.empty() || !work.waiting_access.empty() || (!run.stopping() && work.timer)) {
        // Only merge the workflow deadline when there is real work to await.
        // An unresolved graph must still fail immediately through blocked().
        if (const auto deadline = run.next_deadline(); deadline && (!work.timer || *deadline < *work.timer)) {
            work.timer = deadline;
        }
        return WorkStep::Parked;
    }
    if (!run.finished()) { run.blocked(); }
    return WorkStep::Finished;
}
} // namespace

struct WorkflowEngine::SolutionCapture {
    std::shared_ptr<SharedServices> services;
    std::shared_ptr<PinnedStateCatalog> states;
    std::shared_ptr<detail::SolutionWake> wake;
};

struct WorkflowEngine::PreparedSubmission {
    PreparedSubmission(const ExecutionPlan& configured, WorkflowId target,
        std::shared_ptr<InvocationResourceProvider> provider)
        : plan(configured), workflow(target), resources(std::move(provider)),
          activity(resources && std::holds_alternative<WorkflowTarget>(plan.request().target()) ? resources->activity_sink() : nullptr),
          schedule(plan) {}

    const ExecutionPlan plan;
    const WorkflowId workflow;
    const std::shared_ptr<InvocationResourceProvider> resources;
    const std::shared_ptr<WorkflowActivitySink> activity;
    detail::ControlSchedule schedule;
    std::shared_ptr<SharedServices> previous_services, candidate_services, run_services;
    LocalInitialValues locals;
    bool consumed{false}; // Protected by the originating engine's scheduler mutex.
    std::shared_ptr<EngineRun> admitted; // The gate may outlive retention in the session history.
    std::shared_ptr<SolutionCapture> pinned{};
};

struct WorkflowEngine::Impl {
    Impl(SolutionSessionId id, const ToolRegistry& tools, std::shared_ptr<InvocationResourceProvider> provider,
        WorkflowEngineOptions options)
        : session(id), registry(tools), default_resources(std::move(provider)),
          default_capabilities(profile(default_resources.get())),
          history(options.completed_run_limit) {}

    ~Impl() { static_cast<void>(close()); }

    bool on_worker_thread() const noexcept
    { return worker_engine == this || InvocationOperation::on_backend_thread(session); }

    // A provider can call another engine which calls back into this one.
    // Keep the stack on this thread so independent callers can still wait.
    struct DeviceCallback {
        explicit DeviceCallback(const Impl* engine) noexcept : owner(engine), previous(std::exchange(current, this)) {}
        ~DeviceCallback() { current = previous; }

        static bool active(const Impl* engine) noexcept
        {
            for (auto* call = current; call; call = call->previous) {
                if (call->owner == engine) { return true; }
            }
            return false;
        }
        const Impl* owner;
        const DeviceCallback* previous;
        inline static thread_local const DeviceCallback* current{};
    };

    Result<std::monostate> close()
    {
        if (DeviceCallback::active(this)) {
            return Diagnostic{ErrorCode::InvalidState, Severity::Error, {},
                "Cannot close a workflow engine from its own device callback."};
        }
        if (on_worker_thread()) {
            return Diagnostic{ErrorCode::InvalidState, Severity::Error, {}, "Cannot wait for session closure on its workflow worker."};
        }
        {
            const std::lock_guard lock(events->mutex);
            if (!stopping) {
                stopping = true;
                if (services) { services->data->stop_waits(); }
                for (const auto& entry : admitted) {
                    if (entry.work) { entry.work->services->data->stop_waits(); }
                }
                observers->close();
                events->changed.notify_all();
            }
        }
        std::call_once(joined, [this] {
            for (auto& worker : workers) { worker.join(); }
            states.clear();
            std::vector<std::shared_ptr<EngineRun>> retained;
            std::shared_ptr<InvocationResourceProvider> released;
            {
                const std::lock_guard lock(events->mutex);
                retained.swap(history);
                released.swap(default_resources);
            }
            // Only a standalone engine has a default provider. Once it has
            // admitted work, even a throwing activation may have opened devices.
            if (released && last_admitted) {
                const DeviceCallback callback{this};
                try { released->release_devices(session); }
                catch (...) { device_release_failed = true; }
            }
        });
        if (device_release_failed) {
            return Diagnostic{ErrorCode::ExecutionBoundaryFailure, Severity::Error, {},
                "Could not release devices for the standalone workflow session."};
        }
        return std::monostate{};
    }

    Preparation prepare(const RunRequest& request,
        std::optional<std::shared_ptr<InvocationResourceProvider>> supplied = std::nullopt,
        const std::shared_ptr<SolutionCapture>& pinned = {}, bool camera_candidate = false)
    {
        try {
            if (request.snapshot().identity().session != session) {
                return RunRejected{error(ErrorCode::ResultIdentityMismatch, "The request snapshot belongs to another session.", request)};
            }
            const auto workflow = std::visit([](const auto& target) { return target.workflow; }, request.target());
            std::shared_ptr<InvocationResourceProvider> provider;
            std::shared_ptr<SharedServices> previous;
            {
                const std::lock_guard lock(events->mutex);
                // Route candidates can change from busy to idle during preflight. Decide together at commit.
                if (!camera_candidate) {
                    if (auto refusal = check_slot<Preparation>(request, workflow, static_cast<bool>(pinned))) { return std::move(*refusal); }
                }
                provider = supplied ? std::move(*supplied) : default_resources;
                previous = pinned ? pinned->services : services;
            }
            auto proposed = shared_services(request.snapshot(), previous);
            if (auto* bad = std::get_if<Diagnostic>(&proposed)) { return RunRejected{std::move(*bad)}; }
            auto candidate = std::get<std::shared_ptr<SharedServices>>(std::move(proposed));
            auto scoped = candidate;
            const bool isolated = request.debug_state() && request.debug_state() != DebugStatePolicy::Active;
            if (isolated) {
                auto separate = shared_services(request.snapshot(), {});
                if (auto* bad = std::get_if<Diagnostic>(&separate)) { return RunRejected{std::move(*bad)}; }
                scoped = std::get<std::shared_ptr<SharedServices>>(std::move(separate));
            }
            auto fixed = request;
            // An explicit host supplies the detached debug scope. Normal runs
            // capture a consistent service snapshot before planning and preflight.
            if (!isolated && request.globals().empty() && !request.snapshot().solution().variables.empty()) {
                auto entries = scoped->data->read_all();
                if (auto* bad = std::get_if<Diagnostic>(&entries)) { return RunRejected{std::move(*bad)}; }
                auto captured = request.with_global_snapshot(std::get<std::vector<GlobalVariableEntry>>(entries));
                if (auto* bad = std::get_if<Diagnostic>(&captured)) { return RunRejected{std::move(*bad)}; }
                fixed = std::get<RunRequest>(std::move(captured));
            }
            const auto capabilities = supplied ? profile(provider.get()) : default_capabilities;
            auto planned = ExecutionPlan::create(fixed, registry, capabilities);
            if (auto* failure = std::get_if<Diagnostic>(&planned)) { return RunRejected{std::move(*failure)}; }
            const auto& plan = std::get<ExecutionPlan>(planned);
            if (provider) {
                auto checked = provider->preflight(plan);
                if (auto* failure = std::get_if<Diagnostic>(&checked)) { return RunRejected{std::move(*failure)}; }
            }
            auto prepared = std::make_shared<PreparedSubmission>(plan, workflow, std::move(provider));
            auto locals = local_initial_values(fixed, *find_workflow(fixed.snapshot().solution(), workflow));
            if (auto* bad = std::get_if<Diagnostic>(&locals)) { return RunRejected{std::move(*bad)}; }
            prepared->locals = std::get<LocalInitialValues>(std::move(locals));
            prepared->previous_services = std::move(previous);
            prepared->candidate_services = std::move(candidate);
            prepared->run_services = std::move(scoped);
            prepared->pinned = pinned;
            return prepared;
        } catch (...) {
            return RunRejected{error(ErrorCode::ExecutionBoundaryFailure, "Workflow preparation raised an unexpected exception.", request)};
        }
    }

    RunSubmission admit(PreparedSubmission& prepared, bool await_publication)
    {
        const std::lock_guard lock(events->mutex);
        return admit_locked(prepared, await_publication);
    }

    RunSubmission admit_standalone(PreparedSubmission& prepared)
    {
        // Admission can still refuse a preflighted request. Hold accepted work
        // until the standalone provider is ready, outside the scheduler lock.
        auto result = admit(prepared, static_cast<bool>(prepared.resources));
        if (const auto* run = std::get_if<RunHandle>(&result); run && prepared.resources) {
            bool activation_failed = false;
            try {
                std::call_once(devices_activated, [&] {
                    const DeviceCallback callback{this};
                    prepared.resources->activate_devices(run->request().snapshot());
                });
            } catch (...) { activation_failed = true; }
            begin_published_run(run->identity(), activation_failed);
        }
        return result;
    }

    CameraFrameAdmission camera_admission(const ConfigSnapshot& capture, std::span<const WorkflowId> candidates) const
    {
        CameraFrameAdmission result{capture.identity(), {}, {}};
        result.generations.reserve(candidates.size());
        result.idle.reserve(candidates.size());
        // Match admit_first_idle, including queued work and physical cleanup.
        const std::lock_guard lock(events->mutex);
        for (const auto id : candidates) {
            const auto generation = capture.workflow_generation(id);
            result.generations.push_back(generation);
            result.idle.push_back((generation & 1u) && !slots.contains(id));
        }
        return result;
    }

    RunSubmission admit_first_idle(const std::vector<std::shared_ptr<PreparedSubmission>>& candidates,
        std::span<const std::uint8_t> armed)
    {
        const std::lock_guard lock(events->mutex);
        std::optional<RunBusy> busy;
        for (std::size_t i = 0; i < candidates.size(); ++i) {
            if (!armed[i]) { continue; }
            auto& candidate = *candidates[i];
            if (!candidate.plan.request().still_enabled()) { continue; }
            // A physical frame must not queue behind either a running or a retiring instance.
            if (!slots.contains(candidate.workflow)) { return admit_locked(candidate, false); }
            if (!busy) {
                const auto held = std::ranges::find_if(admitted, [&](const auto& e) {
                    return e.run->identity().workflow == candidate.workflow;
                });
                if (held != admitted.end()) { busy.emplace(held->run->identity()); }
            }
        }
        if (busy) { return *busy; }
        return RunRejected{error(ErrorCode::SourceCancelled, "当前没有可接收此帧的已启用流程。", candidates.front()->plan.request())};
    }

    RunSubmission admit_locked(PreparedSubmission& prepared, bool await_publication)
    {
        const auto& request = prepared.plan.request();
        const auto workflow = prepared.workflow;
        try {
            if (request.snapshot().identity().session != session) {
                return RunRejected{error(ErrorCode::ResultIdentityMismatch, "The prepared run belongs to another session.", request)};
            }
            if (std::exchange(prepared.consumed, true)) {
                return RunRejected{error(ErrorCode::InvalidRunRequest, "The prepared run has already been consumed.", request)};
            }
            // Planning does not reserve a slot. Another submit may have won it.
            if (prepared.pinned && prepared.pinned->wake->dispatch_stopped()) {
                return RunRejected{error(ErrorCode::SourceCancelled, "The solution round has stopped dispatching.", request)};
            }
            if (auto refusal = check_slot<RunSubmission>(request, workflow, static_cast<bool>(prepared.pinned))) { return std::move(*refusal); }
            if (!prepared.pinned && services != prepared.previous_services && services != prepared.candidate_services) {
                // Another workflow was admitted during preflight. Reuse its
                // compatible cells without changing this request's frozen inputs.
                auto updated = shared_services(request.snapshot(), services);
                if (auto* failure = std::get_if<Diagnostic>(&updated)) { return RunRejected{std::move(*failure)}; }
                auto current = std::get<std::shared_ptr<SharedServices>>(std::move(updated));
                if (prepared.run_services == prepared.candidate_services) { prepared.run_services = current; }
                prepared.candidate_services = std::move(current);
            }
            const auto next = last_admitted ? RuntimeIdFactory::next(*last_admitted)
                                            : RuntimeIdFactory::from_value<WorkflowRunId>(1);
            if (const auto* failure = std::get_if<Diagnostic>(&next)) { return RunRejected{*failure}; }
            const auto policy = admission_policy(request, workflow, static_cast<bool>(prepared.pinned));
            const auto current = slots.find(workflow);
            const auto occupied = current == slots.end() ? WorkflowSlots{} : current->second;
            const auto free = free_slots(occupied, policy);
            const auto ahead = occupied.waiting - occupied.cleaning;
            const auto admission = ahead < free ? RunAdmission::Immediate : RunAdmission::Queued;
            auto run = std::make_shared<EngineRun>(request, std::get<WorkflowRunId>(next),
                std::move(prepared.schedule), events, observers, admission, prepared.pinned ? prepared.pinned->wake : nullptr,
                std::move(prepared.locals), prepared.run_services->data,prepared.activity);
            auto handle = RunHandle::from_accepted(run);
            if (auto* failure = std::get_if<Diagnostic>(&handle)) { return RunRejected{std::move(*failure)}; }
            auto accepted = std::get<RunHandle>(std::move(handle));

            WorkList staged;
            staged.push_back({run, std::make_unique<Work>(prepared.plan, run, prepared.resources, prepared.run_services)});
            staged.back().whole_workflow = std::holds_alternative<WorkflowTarget>(request.target());
            staged.back().await_publication = await_publication;
            staged.back().activity = prepared.activity;
            // Synchronous tool calls may block. Keep one worker per occupied
            // slot, plus a worker able to retire cancelled FIFO entries.
            const auto promoted = std::min(free, ahead + 1);
            const auto needed = total_in_flight + promoted + cleaning_waiters
                + (admission == RunAdmission::Queued || any_waiting() ? 1 : 0);
            while (workers.size() < needed) { workers.emplace_back([this] { work_loop(); }); }
            auto [slot, inserted] = slots.try_emplace(workflow);
            try {
                const bool retired = prepared.pinned && services != prepared.candidate_services;
                if (!prepared.pinned) { retain_states_before_publication(prepared.candidate_services); }
                auto bound = states.bind(prepared.plan, retired ? &prepared.pinned->states->retired.value() : nullptr);
                if (auto* failure = std::get_if<Diagnostic>(&bound)) {
                    if (inserted) { slots.erase(slot); }
                    return RunRejected{std::move(*failure)};
                }
                staged.back().work->state_bindings = std::get<detail::RunStateBindings>(std::move(bound));
                register_ordered_states(staged.back());
            } catch (...) {
                if (inserted) { slots.erase(slot); }
                throw;
            }
            // Before promotion, the only event a queued run can receive is
            // cancellation. Clear its initial scheduling flag to distinguish it.
            run->wakeup()->clear();
            admitted.splice(admitted.end(), staged);
            slot->second.policy = policy;
            ++slot->second.waiting;
            const bool was_busy = slot->second.whole_in_flight != 0;
            promote(workflow, slot->second);
            report_activity(workflow, slot->second, was_busy);
            last_admitted = run->identity().run;
            prepared.admitted = run;
            if (!prepared.pinned) { services = prepared.candidate_services; }
            events->changed.notify_all();
            return accepted;
        } catch (...) {
            return RunRejected{error(ErrorCode::ExecutionBoundaryFailure, "Workflow admission raised an unexpected exception.", request)};
        }
    }

    Result<std::monostate> reset_node_state(const NodeTarget& target)
    {
        const std::lock_guard lock(events->mutex);
        if (stopping || slots.contains(target.workflow)) {
            DiagnosticLocation location;
            location.workflow = target.workflow;
            location.node = target.node;
            return Diagnostic{ErrorCode::InvalidState, Severity::Error, std::move(location),
                "State reset requires an idle workflow slot."};
        }
        return states.reset(target.workflow, target.node);
    }

    Result<std::optional<NodeResult>> lookup_result(const RunIdentity& run, const InvocationKey& invocation) const
    {
        const auto mismatch = [&] {
            return query_error(ErrorCode::ResultIdentityMismatch, run, invocation,
                "Result lookup requires an exact run and invocation from this session.");
        };
        if (run.snapshot.session != session || invocation.workflow_run != run.run) { return mismatch(); }
        std::shared_ptr<EngineRun> backend;
        {
            const std::lock_guard lock(events->mutex);
            const auto in_flight = std::ranges::find_if(admitted, [&](const auto& entry) {
                return entry.run->identity().run == run.run;
            });
            if (in_flight != admitted.end()) {
                backend = in_flight->run;
            } else if (const auto retained = std::ranges::find_if(history, [&](const auto& item) {
                return item && item->identity().run == run.run;
            }); retained != history.end()) {
                backend = *retained;
            } else if (last_admitted && run.run <= *last_admitted) {
                return query_error(ErrorCode::ResultRetired, run, invocation, "Run results are outside the session history.");
            }
        }
        if (!backend || backend->identity() != run) { return mismatch(); }
        return std::get<RunHandle>(RunHandle::from_accepted(std::move(backend))).lookup(invocation);
    }

    Result<RunObservation> observe(std::size_t capacity) { return observers->subscribe(capacity); }

    const SolutionSessionId session;
    const ToolRegistry registry;
    std::shared_ptr<SharedServices> services; // Published under the scheduler mutex.

    Result<std::shared_ptr<SolutionCapture>> pin_solution(const ConfigSnapshot& snapshot, std::shared_ptr<detail::SolutionWake> wake)
    {
        const std::lock_guard lock(events->mutex);
        if (stopping || !services || !services->snapshot.same_capture(snapshot)) {
            return Diagnostic{ErrorCode::ResultIdentityMismatch, Severity::Error, {}, "Solution capture is no longer active."};
        }
        auto pin = services->pins.lock();
        if (!pin) {
            auto prepared = states.prepare_solution(snapshot);
            if (const auto* failure = std::get_if<Diagnostic>(&prepared)) { return *failure; }
            pin = std::make_shared<PinnedStateCatalog>();
            services->pins = pin;
        }
        return std::make_shared<SolutionCapture>(SolutionCapture{services, std::move(pin), std::move(wake)});
    }

    void retain_states_before_publication(const std::shared_ptr<SharedServices>& next)
    {
        if (services && services != next) {
            if (auto pin = services->pins.lock()) { pin->retired = states.capture(); }
        }
    }

    Result<std::monostate> publish_shared(const ConfigSnapshot& snapshot)
    {
        const std::lock_guard lock(events->mutex);
        auto created = shared_services(snapshot, services);
        if (auto* bad = std::get_if<Diagnostic>(&created)) { return std::move(*bad); }
        auto next = std::get<std::shared_ptr<SharedServices>>(std::move(created));
        retain_states_before_publication(next);
        services = std::move(next);
        return std::monostate{};
    }

    Result<std::shared_ptr<const SharedData>> shared_preview() const
    {
        const std::lock_guard lock(events->mutex);
        if (stopping || !services) { return Diagnostic{ErrorCode::InvalidState, Severity::Error, {}, "No active shared data view."}; }
        return std::shared_ptr<const SharedData>{services->data};
    }
    Result<std::shared_ptr<const CorrelationJoinAccess>> correlation_preview() const
    {
        const std::lock_guard lock(events->mutex);
        if (stopping || !services) { return Diagnostic{ErrorCode::InvalidState, Severity::Error, {}, "No active correlation joins."}; }
        return std::shared_ptr<const CorrelationJoinAccess>{services->joins};
    }

private:
    struct OrderedState {
        std::uint64_t generation;
        std::vector<NodeId> anchors;
    };
    struct Entry {
        std::shared_ptr<EngineRun> run;
        std::unique_ptr<Work> work;
        bool has_slot{};
        bool executing{};
        std::map<NodeId, OrderedState> ordered;
        std::set<std::uint64_t> waiting_for_state;
        bool whole_workflow{};
        bool counted_activity{};
        bool await_publication{};
        bool activation_failed{};
        std::shared_ptr<WorkflowActivitySink> activity{};
    };
    using WorkList = std::list<Entry>;

    static void register_ordered_states(Entry& entry)
    {
        const auto& work = *entry.work;
        const auto& flow = *find_workflow(work.plan.request().snapshot().solution(), entry.run->identity().workflow);
        const auto roots = entry.run->nodes();
        for (const auto& tool : work.plan.tools()) {
            const auto& config = tool.configuration();
            const auto node = config.data().node;
            if (!config.data().tool.state_in_admission_order || config.effective_state()->scope != StateScope::SolutionSession) { continue; }
            const auto generation = detail::serialized_state_generation(work.state_bindings, node);
            if (!generation) { continue; }
            OrderedState order{*generation, {node}};
            auto current = node;
            while (std::ranges::find(roots, current) == roots.end()) {
                const auto parent = std::ranges::find(flow.containment, current, &Containment::child);
                if (parent == flow.containment.end()) { break; }
                current = parent->parent;
                const auto& group = std::get<GroupConfiguration>(find_node(flow, current)->configuration);
                // A loop may still reach this node in a later iteration. Only its own
                // completion (or a skipped ancestor) ends this run's turn.
                if (group.loop) { order.anchors.clear(); }
                order.anchors.push_back(current);
            }
            entry.ordered.emplace(node, std::move(order));
        }
    }

    bool has_state_turn(WorkList::iterator entry, NodeId node)
    {
        const auto current = entry->ordered.find(node);
        if (current == entry->ordered.end()) { return true; }
        const auto generation = current->second.generation;
        const std::lock_guard lock(events->mutex);
        for (auto earlier = admitted.begin(); earlier != entry; ++earlier) {
            const auto other = earlier->ordered.find(node);
            if (other != earlier->ordered.end() && other->second.generation == generation) {
                entry->waiting_for_state.insert(generation);
                return false;
            }
        }
        return true;
    }

    void release_finished_state_turns(WorkList::iterator entry, bool retiring)
    {
        for (auto next = entry->ordered.begin(); next != entry->ordered.end();) {
            const auto state = next++;
            if (!retiring && !entry->run->state_order_finished(state->second.anchors)) { continue; }
            const auto generation = state->second.generation;
            const std::lock_guard lock(events->mutex);
            entry->ordered.erase(state);
            for (auto later = std::next(entry); later != admitted.end(); ++later) {
                if (later->waiting_for_state.erase(generation)) { later->run->wakeup()->schedule(); }
            }
            events->changed.notify_all();
        }
    }
    struct WorkflowSlots {
        WorkflowAdmission policy;
        std::size_t in_flight{};
        std::size_t waiting{};
        std::size_t cleaning{}; // Cancelled FIFO entries still releasing their prepared work.
        std::size_t whole_in_flight{};
        std::shared_ptr<WorkflowActivitySink> activity{};
    };
    void report_activity(WorkflowId workflow, const WorkflowSlots& flow, bool was_busy) const noexcept
    {
        const bool busy = flow.whole_in_flight != 0;
        if (busy != was_busy && flow.activity) { flow.activity->workflow_state(session, workflow, busy); }
    }
    static std::size_t free_slots(const WorkflowSlots& slots, const WorkflowAdmission& policy)
    { return policy.max_in_flight - std::min<std::size_t>(policy.max_in_flight, slots.in_flight); }

    bool any_waiting() const
    { return std::ranges::any_of(slots, [](const auto& item) { return item.second.waiting > item.second.cleaning; }); }

    void promote(WorkflowId workflow, WorkflowSlots& flow)
    {
        for (auto& entry : admitted) {
            if (!flow.waiting || !free_slots(flow, flow.policy)) { break; }
            if (entry.has_slot || entry.executing || entry.run->identity().workflow != workflow) { continue; }
            entry.has_slot = true;
            if (!entry.await_publication) { start_entry(entry, flow); }
            --flow.waiting;
            ++flow.in_flight;
            ++total_in_flight;
        }
    }
    static void start_entry(Entry& entry, WorkflowSlots& flow)
    {
        if (entry.whole_workflow && !entry.activation_failed && !entry.run->cancelled_before_start()) {
            entry.counted_activity = true;
            ++flow.whole_in_flight;
            if (entry.activity) { flow.activity = entry.activity; }
        }
        entry.run->wakeup()->schedule();
    }
public:
    void set_workflow_enabled(const ConfigSnapshot& capture, WorkflowId workflow, bool enabled)
    {
        const std::lock_guard lock(events->mutex);
        capture.change_admission(workflow, enabled);
        if (enabled) { return; }
        for (const auto& entry : admitted) {
            if (entry.run->identity().workflow == workflow) { entry.run->cancel_from_scheduler(); }
        }
        events->changed.notify_all();
    }

    void begin_published_run(const RunIdentity& id, bool activation_failed)
    {
        const std::lock_guard lock(events->mutex);
        auto entry = std::ranges::find_if(admitted, [&](const Entry& e) { return e.run->identity() == id; });
        if (entry == admitted.end() || !entry->await_publication) { return; }
        entry->await_publication = false;
        entry->activation_failed = activation_failed;
        if (entry->has_slot) {
            auto& flow = slots.at(id.workflow);
            const bool was_busy = flow.whole_in_flight != 0;
            start_entry(*entry, flow);
            report_activity(id.workflow, flow, was_busy);
        }
        events->changed.notify_all();
    }

private:
    static ExecutionCapabilities profile(const InvocationResourceProvider* provider)
    {
        ExecutionCapabilities supported;
        supported.asynchronous = true;
        supported.control_graph = true;
        supported.structured_loops = true;
        supported.composite_groups = true;
        supported.node_state = true;
        supported.shared_data = true;
        if (provider) {
            const auto kinds = provider->kinds();
            supported.resource_leases.assign(kinds.begin(), kinds.end());
        }
        return supported;
    }

    WorkflowAdmission admission_policy(const RunRequest& request, WorkflowId workflow, bool pinned) const
    {
        // All revisions compete for the same FIFO and physical slots. An older
        // round must not restore its capacity after a new policy was published.
        if (pinned && services) {
            if (const auto* current = find_workflow(services->snapshot.solution(), workflow)) { return current->admission; }
        }
        return find_workflow(request.snapshot().solution(), workflow)->admission;
    }

    template<class Outcome>
    std::optional<Outcome> check_slot(const RunRequest& request, WorkflowId workflow, bool pinned) const
    {
        if (!request.still_enabled() || (pinned && services && !services->snapshot.workflow_enabled(workflow))) {
            return RunRejected{error(ErrorCode::SourceCancelled, "流程已禁用或请求所属的启用周期已结束。", request)};
        }
        if (stopping) {
            return RunRejected{error(ErrorCode::InvalidRunRequest, "The workflow engine is draining accepted work.", request)};
        }
        const auto slot = slots.find(workflow);
        if (slot != slots.end()) {
            const auto& flow = slot->second;
            const auto policy = admission_policy(request, workflow, pinned);
            const auto free = free_slots(flow, policy);
            if (flow.waiting - flow.cleaning >= free && flow.waiting - free >= policy.queue_capacity) {
                if (policy.overflow == AdmissionOverflow::Reject) {
                    return RunRejected{error(ErrorCode::RunQueueFull, "Workflow in-flight slots and waiting queue are full.", request)};
                }
                const auto first = std::ranges::find_if(admitted, [&](const Entry& entry) {
                    return entry.has_slot && entry.run->identity().workflow == workflow;
                });
                return RunBusy{first->run->identity()};
            }
        }
        return std::nullopt;
    }

    std::optional<WorkList::iterator> take_ready()
    {
        std::unique_lock lock(events->mutex);
        for (;;) {
            const auto now = std::chrono::steady_clock::now();
            if (stopping && admitted.empty()) { return std::nullopt; }
            std::optional<std::chrono::steady_clock::time_point> deadline;
            for (auto entry = admitted.begin(); entry != admitted.end(); ++entry) {
                if (entry->executing || entry->await_publication) { continue; }
                const auto timer = entry->work->timer;
                if (entry->run->wakeup()->ready() || (timer && *timer <= now)) {
                    // A cancelled waiter has no runtime slot, but destruction
                    // of its captured provider may block. Reserve the workers
                    // needed to keep occupied slots independently runnable.
                    if (!entry->has_slot) {
                        if (total_in_flight + cleaning_waiters >= workers.size()) { continue; }
                        ++slots.at(entry->run->identity().workflow).cleaning;
                        ++cleaning_waiters;
                    }
                    entry->executing = true;
                    entry->run->wakeup()->clear();
                    return entry;
                }
                if (timer && (!deadline || *timer < *deadline)) { deadline = timer; }
            }
            if (deadline) { events->changed.wait_until(lock, *deadline); }
            else { events->changed.wait(lock); }
        }
    }

    void retire(WorkList::iterator entry)
    {
        const auto run = entry->run;
        std::unique_ptr<Work> finished;
        {
            const std::lock_guard lock(events->mutex);
            finished = std::move(entry->work);
        }
        finished.reset(); // Destruction and backend cleanup stay outside scheduler locks.
        std::shared_ptr<EngineRun> evicted;
        {
            const std::lock_guard lock(events->mutex);
            if (!history.empty()) {
                evicted = std::exchange(history[history_cursor], run);
                if (++history_cursor == history.size()) { history_cursor = 0; }
            }
            const auto workflow = run->identity().workflow;
            auto slot = slots.find(workflow);
            const bool was_busy = slot->second.whole_in_flight != 0;
            if (entry->has_slot) {
                --slot->second.in_flight; --total_in_flight;
                if (entry->counted_activity) { --slot->second.whole_in_flight; }
            }
            else {
                --slot->second.waiting;
                --slot->second.cleaning;
                --cleaning_waiters;
            }
            admitted.erase(entry);
            promote(workflow, slot->second);
            report_activity(workflow, slot->second, was_busy);
            if (!slot->second.in_flight && !slot->second.waiting) { slots.erase(slot); }
            run->mark_quiescent();
            events->changed.notify_all();
        }
    }

    void work_loop()
    {
        worker_engine = this;
        while (const auto ready = take_ready()) {
            const auto entry = *ready;
            auto& work = *entry->work;
            auto next = WorkStep::Finished;
            const auto state_turn = [&](NodeId node) { return has_state_turn(entry, node); };
            const auto release_turns = [&] { release_finished_state_turns(entry, false); };
            try {
                if (entry->activation_failed) { work.run->unexpected_failure("Could not activate devices for the admitted run."); }
                else { next = execute_step(work, states, arbitration, state_turn, release_turns); }
            }
            catch (...) {
                work.run->unexpected_failure();
                if (!work.active_calls.empty()) {
                    // Keep in-flight operations until their exit notifications
                    // and recheck any progress already consumed by this step.
                    for (const auto& item : work.active_calls) {
                        work.run->wakeup()->signal(item.second.invocation.context.data().identity,
                            InvocationWaitTarget::PhysicalExit);
                    }
                    next = WorkStep::Ready;
                }
            }
            release_finished_state_turns(entry, next == WorkStep::Finished);
            if (next == WorkStep::Finished) { retire(entry); }
            else {
                const std::lock_guard lock(events->mutex);
                entry->executing = false;
                if (next == WorkStep::Ready) { entry->run->wakeup()->schedule(); }
                // A completion notification may have arrived while this
                // entry was running; recheck newly available work and timers.
                events->changed.notify_all();
            }
        }
    }

    inline static thread_local const Impl* worker_engine{nullptr};
    std::shared_ptr<InvocationResourceProvider> default_resources;
    const ExecutionCapabilities default_capabilities;
    const std::shared_ptr<SchedulerEvents> events{std::make_shared<SchedulerEvents>()};
    const std::shared_ptr<detail::ObservationHub> observers{std::make_shared<detail::ObservationHub>()};
    bool stopping{false};
    std::optional<WorkflowRunId> last_admitted;
    std::map<WorkflowId, WorkflowSlots> slots;
    std::size_t total_in_flight{};
    std::size_t cleaning_waiters{};
    WorkList admitted;
    CallArbiter arbitration;
    detail::NodeStateService states;
    std::vector<std::shared_ptr<EngineRun>> history;
    std::size_t history_cursor{0};
    std::once_flag devices_activated;
    std::once_flag joined;
    bool device_release_failed{};
    std::vector<std::thread> workers;
};

WorkflowEngine::WorkflowEngine(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
WorkflowEngine::~WorkflowEngine() = default;

void WorkflowEngine::set_workflow_enabled(const ConfigSnapshot& capture, core::WorkflowId workflow, bool enabled)
{ impl_->set_workflow_enabled(capture, workflow, enabled); }

core::Result<std::monostate> WorkflowEngine::publish_shared(const ConfigSnapshot& snapshot)
{ return impl_->publish_shared(snapshot); }

core::Result<std::shared_ptr<WorkflowEngine::SolutionCapture>> WorkflowEngine::pin_solution(const ConfigSnapshot& capture,
    std::shared_ptr<detail::SolutionWake> wake)
{ return impl_->pin_solution(capture, std::move(wake)); }

core::Result<std::shared_ptr<const core::SharedData>> WorkflowEngine::shared_preview() const
{ return impl_->shared_preview(); }
core::Result<std::shared_ptr<const core::CorrelationJoinAccess>> WorkflowEngine::correlation_preview() const
{ return impl_->correlation_preview(); }

core::Result<std::unique_ptr<WorkflowEngine>> WorkflowEngine::create(const core::ToolRegistry& registry,
    std::shared_ptr<InvocationResourceProvider> resources, WorkflowEngineOptions options)
{
    try {
        auto session = IdFactory::generate<SolutionSessionId>();
        if (const auto* failure = std::get_if<Diagnostic>(&session)) { return *failure; }
        return std::unique_ptr<WorkflowEngine>{new WorkflowEngine(std::make_unique<Impl>(
            std::get<SolutionSessionId>(session), registry, std::move(resources), options))};
    } catch (...) {
        return Diagnostic{ErrorCode::ExecutionBoundaryFailure, Severity::Error, {}, "Could not start the workflow worker."};
    }
}

core::SolutionSessionId WorkflowEngine::session() const noexcept { return impl_->session; }
bool WorkflowEngine::on_worker_thread() const noexcept { return impl_->on_worker_thread(); }

RunSubmission WorkflowEngine::submit(const RunRequest& request)
{
    if (Impl::DeviceCallback::active(impl_.get())) {
        return RunRejected{error(ErrorCode::InvalidState, "Cannot submit work from the same engine's device callback.", request)};
    }
    auto preparation = impl_->prepare(request);
    if (auto* prepared = std::get_if<std::shared_ptr<PreparedSubmission>>(&preparation)) {
        return impl_->admit_standalone(**prepared);
    }
    if (auto* failure = std::get_if<RunRejected>(&preparation)) { return std::move(*failure); }
    return std::get<RunBusy>(preparation);
}

WorkflowEngine::Preparation WorkflowEngine::prepare(const RunRequest& request,
    std::shared_ptr<InvocationResourceProvider> provider, std::shared_ptr<SolutionCapture> pinned)
{
    return impl_->prepare(request, std::move(provider), pinned);
}

RunSubmission WorkflowEngine::admit(std::shared_ptr<PreparedSubmission> prepared, bool await_publication)
{
    if (!prepared) {
        return RunRejected{Diagnostic{ErrorCode::InvalidRunRequest, Severity::Error, {}, "The prepared run is missing."}};
    }
    return impl_->admit(*prepared, await_publication);
}
WorkflowEngine::Preparation WorkflowEngine::prepare_camera(const RunRequest& request, std::shared_ptr<InvocationResourceProvider> provider)
{ return impl_->prepare(request, std::move(provider), {}, true); }
CameraFrameAdmission WorkflowEngine::camera_admission(const ConfigSnapshot& capture,
    std::span<const core::WorkflowId> candidates) const
{ return impl_->camera_admission(capture, candidates); }

RunSubmission WorkflowEngine::admit_first_idle(const std::vector<std::shared_ptr<PreparedSubmission>>& candidates,
    std::span<const std::uint8_t> armed)
{ return impl_->admit_first_idle(candidates, armed); }
void WorkflowEngine::report_gate_failure(const PreparedSubmission& prepared, const char* message) noexcept
{
    if (!prepared.admitted) { return; }
    try { prepared.admitted->report_gate_failure(message); }
    catch (...) { /* A warning must never replace an already accepted run. */ }
}
void WorkflowEngine::begin_published_run(const RunIdentity& id, bool activation_failed)
{ impl_->begin_published_run(id, activation_failed); }

core::Result<std::monostate> WorkflowEngine::reset_node_state(const NodeTarget& target)
{
    try {
        return impl_->reset_node_state(target);
    } catch (...) {
        DiagnosticLocation location;
        location.workflow = target.workflow;
        location.node = target.node;
        return Diagnostic{ErrorCode::ExecutionBoundaryFailure, Severity::Error, std::move(location),
            "Node state reset raised an unexpected exception."};
    }
}

core::Result<std::optional<NodeResult>> WorkflowEngine::lookup_result(
    const RunIdentity& run, const InvocationKey& invocation) const
{
    try {
        return impl_->lookup_result(run, invocation);
    } catch (...) {
        return query_error(ErrorCode::ExecutionBoundaryFailure, run, invocation, "Session result lookup raised an unexpected exception.");
    }
}

core::Result<RunObservation> WorkflowEngine::observe(std::size_t capacity)
{
    try {
        return impl_->observe(capacity);
    } catch (...) {
        return Diagnostic{ErrorCode::ExecutionBoundaryFailure, Severity::Error, {}, "Could not create a run observation subscription."};
    }
}

core::Result<std::monostate> WorkflowEngine::close()
{
    try {
        return impl_->close();
    } catch (...) {
        return Diagnostic{ErrorCode::ExecutionBoundaryFailure, Severity::Error, {}, "Could not drain and close the workflow engine."};
    }
}

} // namespace visionpro::workflow
