#include <visionpro/core/id_factory.hpp>
#include <visionpro/core/runtime_id_factory.hpp>
#include <visionpro/core/schema_id_factory.hpp>
#include <visionpro/workflow/execution_plan.hpp>
#include <visionpro/workflow/workflow_session.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <future>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <string_view>

namespace {
using namespace visionpro::core;
using namespace visionpro::workflow;
using namespace std::chrono_literals;

int checks = 0;

void check(bool passed, std::string_view message)
{
    ++checks;
    if (!passed) { throw std::runtime_error(std::string(message)); }
}

template<class T> T take(Result<T> result)
{
    if (const auto* failure = std::get_if<Diagnostic>(&result)) { throw std::runtime_error(failure->message); }
    return std::get<T>(std::move(result));
}

template<class T> void rejected(const Result<T>& result, ErrorCode code, std::string_view message)
{
    const auto* failure = std::get_if<Diagnostic>(&result);
    check(failure && failure->code == code, message);
}

void rejected(const RunSubmission& submission, ErrorCode code, std::string_view message)
{
    const auto* failure = std::get_if<RunRejected>(&submission);
    check(failure && failure->diagnostic.code == code, message);
}

template<UuidIdentity T> T id(char suffix = '1')
{
    std::string value = "00000000-0000-4000-8000-000000000001";
    value.back() = suffix;
    return take(IdFactory::parse<T>(value));
}

template<SchemaIdentity T> T key(std::string_view text)
{ return take(SchemaIdFactory::parse<T>(text)); }

class ExitGate {
public:
    void enter()
    {
        std::unique_lock lock(mutex_);
        entered_ = true;
        changed_.notify_all();
        changed_.wait(lock, [&] { return released_; });
    }

    void wait_for_entry(std::string_view failure = "The old backend did not enter physical cleanup.")
    {
        std::unique_lock lock(mutex_);
        if (!changed_.wait_for(lock, 5s, [&] { return entered_; })) {
            throw std::runtime_error(std::string(failure));
        }
    }

    void release()
    {
        const std::lock_guard lock(mutex_);
        released_ = true;
        changed_.notify_all();
    }
private:
    std::mutex mutex_;
    std::condition_variable changed_;
    bool entered_{false};
    bool released_{false};
};

struct Call {
    InvocationCompletion token;
    ToolInvocationIdentity identity;
    std::int64_t value;
    std::weak_ptr<const InvocationContext> context;
    std::shared_ptr<ExitGate> exit;
    std::shared_future<void> cancellation;
};

ToolCompletion success(const Call& call)
{
    return {call.identity, ToolCompletionStatus::Succeeded, ToolJudgement::OK,
        {{key<OutputId>("value"), DataValue::integer(call.value)}}, {}};
}

class Driver {
public:
    bool record(const Call& call)
    {
        const std::lock_guard lock(mutex_);
        if (draining_) { return false; }
        calls_.push_back(call);
        changed_.notify_all();
        return true;
    }

    Call await_call(std::size_t index)
    {
        std::unique_lock lock(mutex_);
        if (!changed_.wait_for(lock, 5s, [&] { return calls_.size() > index; })) {
            throw std::runtime_error("The requested session did not start its backend call.");
        }
        return calls_[index];
    }

    static void finish(const Call& call)
    {
        call.exit->release();
        static_cast<void>(call.token.complete({call.identity, ToolCompletionStatus::Cancelled,
            ToolJudgement::NotEvaluated, {}, {}}));
        static_cast<void>(call.token.mark_exited());
    }

    void drain()
    {
        std::vector<Call> calls;
        {
            const std::lock_guard lock(mutex_);
            draining_ = true;
            calls.swap(calls_);
        }
        for (const auto& call : calls) { finish(call); }
    }

    std::atomic<unsigned> live{0};
    std::atomic<unsigned> created{0};
private:
    std::mutex mutex_;
    std::condition_variable changed_;
    std::vector<Call> calls_;
    bool draining_{false};
};

class Control final : public InvocationControl {
public:
    std::promise<void> cancelled;
    void request_cancel() override { cancelled.set_value(); }
};

class TaggedLease final : public ResourceLease {
public:
    TaggedLease(const ResourceReference& reference, std::int64_t value) : ResourceLease(reference), tag(value) {}
    const std::int64_t tag;
};

class TaggedResourceProvider final : public InvocationResourceProvider {
public:
    TaggedResourceProvider(std::uint64_t revision, std::int64_t tag, std::shared_ptr<ExitGate> preflight_gate = {},
        bool unavailable = false)
        : revision_(revision), tag_(tag), preflight_gate_(std::move(preflight_gate)), unavailable_(unavailable) {}

    std::span<const ResourceKind> kinds() const noexcept override
    {
        static constexpr std::array supported{ResourceKind::Binary};
        return supported;
    }

    Result<std::monostate> preflight(const ExecutionPlan& plan) const override
    {
        last_preflight = plan.request().snapshot().identity().snapshot.value();
        if (preflight_gate_ && (!gate_target || std::get<WorkflowTarget>(plan.request().target()).workflow == *gate_target)) {
            preflight_gate_->enter();
        }
        if (unavailable_) {
            return Diagnostic{ErrorCode::ResourceNotFound, Severity::Error, {}, "The test resource is unavailable."};
        }
        return std::monostate{};
    }

    Result<std::shared_ptr<const ResourceLease>> acquire(const ToolExecutionConfiguration&,
        const ToolResourceBinding& binding) override
    {
        if (binding.resource.revision != revision_) {
            return Diagnostic{ErrorCode::ResourceVersionMismatch, Severity::Error, {}, "The test resource revision is mismatched."};
        }
        return std::shared_ptr<const ResourceLease>{std::make_shared<const TaggedLease>(binding.resource, tag_)};
    }

    mutable std::atomic<std::uint64_t> last_preflight{0};
    std::optional<WorkflowId> gate_target;
private:
    const std::uint64_t revision_;
    const std::int64_t tag_;
    const std::shared_ptr<ExitGate> preflight_gate_;
    const bool unavailable_;
};

class InstallationProbe final : public InvocationResourceProvider {
public:
    bool fail{};
    bool fail_release{};
    unsigned attempts{};
    unsigned releases{};
    std::optional<SolutionSessionId> released_session;
    std::shared_ptr<ExitGate> activation_gate;
    void activate_devices(const ConfigSnapshot&) override
    {
        ++attempts;
        if (activation_gate) { activation_gate->enter(); }
        if (fail) { throw std::runtime_error("Simulated device installation failure."); }
    }
    void release_devices(SolutionSessionId session) override
    {
        ++releases;
        released_session = session;
        if (fail_release) { throw std::runtime_error("Simulated device release failure."); }
    }
    std::span<const ResourceKind> kinds() const noexcept override { return {}; }
    Result<std::shared_ptr<const ResourceLease>> acquire(const ToolExecutionConfiguration&, const ToolResourceBinding&) override
    { throw std::logic_error("The installation fixture has no resource bindings."); }
};

class Tool final : public ToolInstance {
public:
    Tool(const ToolExecutionConfiguration& configuration, const std::shared_ptr<Driver>& driver)
        : ToolInstance(configuration), driver_(driver)
    {
        ++driver->live;
        ++driver->created;
    }

    ~Tool() override
    {
        if (armed_) { exit_->enter(); }
        if (const auto driver = driver_.lock()) { --driver->live; }
    }
private:
    Result<InvocationStart> begin(std::shared_ptr<const InvocationContext> context, InvocationCompletion token) override
    {
        const auto driver = driver_.lock();
        if (!driver) { throw std::runtime_error("The test backend is absent."); }
        auto value = *context->data().inputs.front().value.as_int64();
        if (!context->data().resources.empty()) {
            const auto* lease = dynamic_cast<const TaggedLease*>(context->data().resources.front().lease.get());
            if (!lease) { throw std::runtime_error("The test backend expects a tagged lease."); }
            value += lease->tag;
        }
        auto control = std::make_shared<Control>();
        const Call call{token, context->data().identity, value, context, exit_, control->cancelled.get_future().share()};
        take(token.register_control(control));
        armed_ = driver->record(call);
        if (!armed_) { Driver::finish(call); }
        return InvocationStart{AsynchronousInvocation{std::move(control)}};
    }
    const std::weak_ptr<Driver> driver_;
    const std::shared_ptr<ExitGate> exit_{std::make_shared<ExitGate>()};
    bool armed_{false};
};

class Factory final : public ToolInstanceFactory {
public:
    explicit Factory(std::shared_ptr<Driver> driver) : driver_(std::move(driver)) {}
private:
    Result<std::shared_ptr<ToolInstance>> create(const ToolExecutionConfiguration& configuration) override
    { return std::shared_ptr<ToolInstance>{std::make_shared<Tool>(configuration, driver_)}; }
    const std::shared_ptr<Driver> driver_;
};

ToolRegistry registry_for(const std::shared_ptr<Driver>& driver)
{
    InputDescriptor input{key<InputId>("value"), "Input", DataType::integer()};
    input.binding.allowed_sources = {BindingSourceKind::Constant};
    ToolDescriptor descriptor{key<ToolTypeId>("test.session.read"), "Read", 1,
        {key<SchemaId>("test.session.read.schema"), 1}, {}, {input},
        {{key<OutputId>("value"), "Output", DataType::integer()}}};
    descriptor.execution.mode = ToolExecutionMode::Asynchronous;
    auto unsupported = descriptor;
    unsupported.id = key<ToolTypeId>("test.session.new.version");
    unsupported.schema.version = 2;
    auto resource = descriptor;
    resource.id = key<ToolTypeId>("test.session.resource");
    resource.resources = {{key<SchemaId>("test.session.binary"), ResourceKind::Binary}};
    auto branch = descriptor;
    branch.id = key<ToolTypeId>("test.session.branch");
    branch.schema.id = key<SchemaId>("test.session.branch.schema");
    branch.control_outputs = {{key<ControlOutputId>("left"), "Left"}, {key<ControlOutputId>("right"), "Right"}};
    branch.execution.cancellation = ToolCancellation::Cooperative;
    const auto factory = std::make_shared<Factory>(driver);
    const SchemaSupport support{descriptor.schema.id, 1, 1, {}};
    const std::array registrations{ToolRegistration{descriptor, support, factory},
        ToolRegistration{unsupported, support, factory}, ToolRegistration{resource, support, factory},
        ToolRegistration{branch, {branch.schema.id, 1, 1, {}}, factory}};
    return take(ToolRegistry::create(registrations));
}

Solution solution(std::uint64_t revision, std::int64_t value)
{
    Workflow flow{id<WorkflowId>(), "Session flow", {key<SchemaId>("test.session.flow"), 1},
        {{id<NodeId>(), "Read", ToolConfiguration{key<ToolTypeId>("test.session.read"), 1},
            {{key<InputId>("value"), {ConfigValue::integer(value)}}}}}, {}, {}, {id<NodeId>()}};
    return {id<SolutionId>(), "Session fixture", 1, revision, {std::move(flow)}};
}

Solution resource_solution()
{
    const auto resource = id<ResourceId>();
    const auto resource_node = [&](char suffix, std::int64_t value) {
        return Node{id<NodeId>(suffix), "Read resource", ToolConfiguration{key<ToolTypeId>("test.session.resource"), 1},
            {{key<InputId>("value"), {ConfigValue::integer(value)}}},
            {{key<SchemaId>("test.session.binary"), {resource, ResourceKind::Binary, {}}}}};
    };
    auto result = solution(1, 11);
    auto& chain = result.workflows.front();
    chain.nodes = {resource_node('1', 11), resource_node('2', 13)};
    chain.control_links = {{id<ControlLinkId>(), id<NodeId>(), {}, id<NodeId>('2')}};
    result.workflows.push_back({id<WorkflowId>('2'), "Separate flow", {key<SchemaId>("test.session.other-flow"), 1},
        {resource_node('3', 31)}, {}, {}, {id<NodeId>('3')}});
    result.resources = {{resource, "Binary fixture", ResourceKind::Binary,
        ManagedResource{{PathBase::SolutionDirectory, "resource-1.bin", {}}, 1, std::string(64, 'a')}}};
    return result;
}

struct Fixture {
    Fixture() : session(take(WorkflowSession::create(registry))) {}
    ~Fixture() { driver->drain(); }

    const std::shared_ptr<Driver> driver{std::make_shared<Driver>()};
    const ToolRegistry registry{registry_for(driver)};
    const std::unique_ptr<WorkflowSession> session;
};

struct DrainOnExit {
    Driver& driver;
    ~DrainOnExit() { driver.drain(); }
};

struct CancelOnExit {
    std::stop_source& stop;
    ~CancelOnExit() { stop.request_stop(); }
};

struct ReleaseOnExit {
    ExitGate& gate;
    ~ReleaseOnExit() { gate.release(); }
};

RunArguments arguments(WorkflowId workflow = id<WorkflowId>())
{ return {WorkflowTarget{workflow}, {}, {TriggerKind::Manual, key<SchemaId>("test.session.manual")}}; }

RunRequest request(const ConfigSnapshot& snapshot, WorkflowId workflow = id<WorkflowId>())
{
    const auto run = arguments(workflow);
    return take(RunRequest::create(snapshot, run.target, run.inputs, run.trigger));
}

RunHandle accepted(RunSubmission submission)
{
    if (const auto* failure = std::get_if<RunRejected>(&submission)) { throw std::runtime_error(failure->diagnostic.message); }
    check(std::holds_alternative<RunHandle>(submission), "The active capture is admitted.");
    return std::get<RunHandle>(std::move(submission));
}

void wait_for(const RunHandle& run, RunWaitTarget target)
{
    const auto waited = take(run.wait(target, std::chrono::steady_clock::now() + 5s));
    check(waited.outcome == RunWaitOutcome::Satisfied && waited.progress.status == ExecutionStatus::Succeeded,
        "The run reaches the requested successful terminal state.");
}

NodeResult lookup(const RunHandle& run, const Call& call)
{
    auto found = take(run.lookup(call.identity.invocation));
    check(found && found->data().identity.run == run.identity() && found->data().identity.attempt == call.identity.attempt,
        "The held run can read its exact accepted invocation.");
    return std::move(*found);
}

void value_is(const NodeResult& result, std::int64_t expected)
{
    const auto* output = result.output(key<OutputId>("value"));
    const auto* value = output ? std::get_if<DataValue>(&output->content) : nullptr;
    check(value && *value == DataValue::integer(expected), "The exact snapshot's result remains readable.");
}

void revision_is(const RunHandle& run, NodeId node, std::uint64_t revision)
{
    const auto progress = take(run.inspect());
    const auto entry = std::ranges::find(progress.nodes, node, &RunNodeProgress::node);
    check(entry != progress.nodes.end() && entry->resources.size() == 1
        && entry->resources.front().reference.revision == revision, "The node trace reports its run's resource revision.");
}

void complete_successfully(const Call& call)
{
    take(call.token.complete(success(call)));
    call.exit->release();
    take(call.token.mark_exited());
}

void complete_ng(const Call& call)
{
    auto result = success(call);
    result.judgement = ToolJudgement::NG;
    take(call.token.complete(std::move(result)));
    call.exit->release();
    take(call.token.mark_exited());
}

ExecutionStatus await_completion(const RunObservation& events, WorkflowId workflow)
{
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (const auto event = events.wait(deadline).event) {
        if (event->kind == RunObservationKind::RunCompleted && event->run.workflow == workflow) { return event->status; }
    }
    throw std::runtime_error("The expected workflow did not publish its terminal status.");
}

void observation_closed(const RunObservation& observation)
{
    const auto read = observation.wait(std::chrono::steady_clock::now() + 5s);
    check(read.closed && !read.event, "The session revoked the optional observation channel.");
}

void guarded_admission()
{
    Fixture fixture;
    auto& session = *fixture.session;
    const auto active = take(session.activate(solution(1, 11)));
    const auto current = request(active);
    const auto revoked = []() -> RunSubmission {
        return RunRejected{{ErrorCode::SourceCancelled, Severity::Error, {}, "Source revoked."}};
    };
    rejected(session.submit_guarded(current, [](const auto&) -> RunSubmission {
        throw std::runtime_error("fixture before admission");
    }), ErrorCode::ExecutionBoundaryFailure, "A gate throwing before admission must reject the request.");
    rejected(session.submit_guarded(current, [&](const auto&) { return revoked(); }), ErrorCode::SourceCancelled,
        "A gate may revoke delivery without admitting the request.");
    check(fixture.driver->created == 0, "Rejected deliveries must not start the backend.");

    std::optional<RunSubmission> original;
    const auto submitted = session.submit_guarded(current, [&](const auto& admit) -> RunSubmission {
        original = admit();
        throw std::runtime_error("private fixture exception");
    });
    const auto first = accepted(original.value());
    const auto call = fixture.driver->await_call(0);
    complete_successfully(call);
    wait_for(first, RunWaitTarget::Quiescence);
    value_is(lookup(first, call), 11);
    const auto* reported = std::get_if<RunHandle>(&submitted);
    check(reported && reported->identity() == first.identity() && first.identity().run.value() == 1,
        "A gate throwing after admission lost the exact run that already executed.");
    const auto progress = take(reported->inspect());
    check(std::ranges::any_of(progress.diagnostics, [](const Diagnostic& d) {
        return d.code == ErrorCode::ExecutionBoundaryFailure && d.severity == Severity::Warning &&
            d.message.find("private fixture") == std::string::npos;
    }), "An accepted run needs a sanitized warning when its admission gate throws.");
    rejected(session.submit_guarded(current, [&](const auto&) -> RunSubmission { return first; }),
        ErrorCode::InvalidRunRequest, "A gate cannot report a different run without using admission.");

    std::optional<RunSubmission> repeated;
    bool inspected = false;
    const auto next = accepted(session.submit_guarded(current, [&](const auto& admit) {
        inspected = session.inspect().active->same_capture(active);
        original = admit();
        repeated = admit();
        return revoked();
    }));
    check(inspected && next.identity() == accepted(original.value()).identity() && next.identity().run.value() == 2,
        "A gate may inspect the session but cannot replace an accepted result with a rejection.");
    rejected(repeated.value(), ErrorCode::InvalidRunRequest, "Repeated admission must not reserve a second slot.");
    complete_successfully(fixture.driver->await_call(1));
    wait_for(next, RunWaitTarget::Quiescence);
    check(fixture.driver->created == 2 && fixture.driver->live == 0, "Each delivery must execute and clean up once.");
}

void guarded_admission_races()
{
    Fixture fixture;
    auto& session = *fixture.session;
    const auto original = take(session.activate(solution(1, 11)));
    const auto installer = std::make_shared<InstallationProbe>();
    installer->activation_gate = std::make_shared<ExitGate>();
    ExitGate publishing, closing;
    std::future<RunSubmission> delivery;
    std::future<Result<ConfigSnapshot>> publication;
    std::future<Result<std::monostate>> shutdown;
    const DrainOnExit drain{*fixture.driver};
    const ReleaseOnExit release_install{*installer->activation_gate}, release_publish{publishing}, release_close{closing};
    const auto submit = [&](ConfigSnapshot snapshot, ExitGate& source) {
        return std::async(std::launch::async, [&, snapshot] {
            return session.submit_guarded(request(snapshot), [&](const auto& admit) {
                source.enter();
                return admit();
            });
        });
    };
    delivery = submit(original, publishing);
    publishing.wait_for_entry("The source did not enter its admission gate before publication.");
    publication = std::async(std::launch::async, [&] { return session.publish(original, solution(2, 22), installer); });
    installer->activation_gate->wait_for_entry("Publication could not enter installation while the source was held.");
    publishing.release();
    check(delivery.wait_for(3s) == std::future_status::ready,
        "Final admission under the source lock waited on a superseding installation.");
    rejected(delivery.get(), ErrorCode::ResultIdentityMismatch, "The superseded capture must not enter a slot.");
    installer->activation_gate->release();
    const auto current = take(publication.get());

    bool inspected = false;
    const auto reset = session.reset_node_state({id<WorkflowId>(), id<NodeId>()}, current, [&](const auto& commit) {
        inspected = session.inspect().active->same_capture(current);
        take(session.publish(current, solution(3, 33), {}));
        commit();
        return true;
    });
    rejected(reset, ErrorCode::ResourceVersionMismatch, "A communication reset must recheck the capture at commit.");
    check(inspected, "A communication source must be able to inspect the session before resetting state.");

    delivery = submit(*session.inspect().active, closing);
    closing.wait_for_entry("The source did not enter its admission gate before closing.");
    shutdown = std::async(std::launch::async, [&] { return session.close(); });
    check(shutdown.wait_for(3s) == std::future_status::ready, "Closing waited on an uncommitted source callback.");
    take(shutdown.get());
    closing.release();
    rejected(delivery.get(), ErrorCode::InvalidRunRequest, "A delayed gate must not admit work after close.");
    check(fixture.driver->created == 0, "Stale and closed gates must not execute any work.");
}

void failed_device_installation()
{
    Fixture fixture;
    auto& session = *fixture.session;
    auto draft = solution(1, 11);
    draft.format_version = 2;
    draft.graph = SolutionGraph{{id<WorkflowId>()}, {}, {}};
    const auto provider = std::make_shared<InstallationProbe>();
    provider->fail = true;
    rejected(session.activate(draft, provider), ErrorCode::ExecutionBoundaryFailure,
        "An activation exception must be reported to the caller.");
    const auto failed = session.inspect().active.value();
    rejected(session.submit(request(failed)), ErrorCode::ExecutionBoundaryFailure,
        "A failed initial installation must not admit work.");
    bool entered_gate = false;
    rejected(session.submit_guarded(request(failed), [&](const auto& admit) {
        entered_gate = true;
        return admit();
    }), ErrorCode::ExecutionBoundaryFailure, "Guarded requests must also reject a failed installation.");
    check(!entered_gate, "The admission gate must not run for a failed installation.");
    rejected(session.run_solution(failed, {}, arguments().trigger), ErrorCode::ExecutionBoundaryFailure,
        "Solution rounds must not run a capture whose devices failed to install.");

    provider->fail = false;
    const auto active = take(session.activate(draft, provider));
    check(provider->releases == 1 && provider->released_session == failed.identity().session,
        "Retiring a failed activation must clean up any partially installed devices.");
    const auto first = accepted(session.submit(request(active)));
    complete_successfully(fixture.driver->await_call(0));
    wait_for(first, RunWaitTarget::Quiescence);

    provider->fail = true;
    rejected(session.publish(active, draft, provider), ErrorCode::ExecutionBoundaryFailure,
        "A publication exception must be reported to the caller.");
    const auto broken = session.inspect().active.value();
    rejected(session.submit(request(broken)), ErrorCode::ExecutionBoundaryFailure,
        "A failed publication must not admit work.");
    provider->fail = false;
    const auto repaired = take(session.publish(broken, draft, provider));
    const auto next = accepted(session.submit(request(repaired)));
    complete_successfully(fixture.driver->await_call(1));
    wait_for(next, RunWaitTarget::Quiescence);
    check(provider->attempts == 4 && fixture.driver->created == 2,
        "Only explicit activation or publication may retry device installation.");

    provider->fail_release = true;
    const auto replacement = std::make_shared<InstallationProbe>();
    const auto switching = session.activate(draft, replacement);
    rejected(switching, ErrorCode::ExecutionBoundaryFailure,
        "A release failure during a switch must be reported.");
    const auto interrupted = session.inspect().active.value();
    check(provider->releases == 2 && provider->released_session == repaired.identity().session,
        "The old session must release its repeatedly published provider once.");
    const auto blocked = session.submit(request(interrupted));
    rejected(blocked, ErrorCode::ExecutionBoundaryFailure,
        "A switch interrupted during retirement cannot admit work before installing the replacement.");
    const auto& release = std::get<Diagnostic>(switching);
    check(release.message == std::get<RunRejected>(blocked).diagnostic.message &&
        release.message.find("release") != std::string::npos && release.message.find("Simulated") == std::string::npos,
        "Later requests must retain the prior release failure without exposing the provider's exception.");
    check(replacement->attempts == 0, "The new provider must not install over a failed retirement.");
    take(session.publish(interrupted, draft, replacement));
    check(replacement->attempts == 1, "Explicit publication must recover an interrupted installation.");
}

void waiting_submissions_reject_failed_installation()
{
    Fixture fixture;
    auto& session = *fixture.session;
    const auto draft = solution(1, 11);
    const auto provider = std::make_shared<InstallationProbe>();
    provider->activation_gate = std::make_shared<ExitGate>();
    provider->fail = true;
    std::atomic<unsigned> gate_calls{};
    std::array<std::promise<void>, 2> started;
    std::array<std::future<RunSubmission>, 2> pending;
    auto activating = std::async(std::launch::async, [&] { return session.activate(draft, provider); });
    const ReleaseOnExit release{*provider->activation_gate};
    provider->activation_gate->wait_for_entry("Session activation did not enter the device callback.");
    const auto current = request(session.inspect().active.value());
    for (std::size_t i = 0; i < pending.size(); ++i) {
        pending[i] = std::async(std::launch::async, [&, i, current] {
            started[i].set_value();
            return session.submit_guarded(current, [&](const auto& admit) {
                ++gate_calls;
                return admit();
            });
        });
    }
    for (auto& signal : started) {
        check(signal.get_future().wait_for(5s) == std::future_status::ready, "A submitter did not start.");
    }
    for (auto& submission : pending) {
        check(submission.wait_for(20ms) == std::future_status::timeout,
            "A request must wait for the installing capture before deciding admission.");
    }
    provider->activation_gate->release();
    const auto result = activating.get();
    rejected(result, ErrorCode::ExecutionBoundaryFailure, "The blocked activation must report its exception.");
    const auto& cause = std::get<Diagnostic>(result);
    check(cause.message.find("installation") != std::string::npos && cause.message.find("Simulated") == std::string::npos,
        "Installation diagnostics must identify the failing operation without disclosing callback text.");
    for (auto& submission : pending) {
        check(submission.wait_for(5s) == std::future_status::ready, "An installation failure left a submitter blocked.");
        const auto refusal = submission.get();
        rejected(refusal, ErrorCode::ExecutionBoundaryFailure, "Every waiting request must reject the failed capture.");
        const auto& issue = std::get<RunRejected>(refusal).diagnostic;
        check(issue.message == cause.message && issue.location.solution == draft.id && issue.location.workflow == id<WorkflowId>(),
            "Each waiting request must report the same cause with its own workflow context.");
    }
    check(!gate_calls && !fixture.driver->created && provider->attempts == 1,
        "Waiting submissions must not enter the gate, instantiate tools or retry installation.");
}

void retired_device_owners()
{
    for (bool fail_release : {false, true}) {
        Fixture fixture;
        auto& session = *fixture.session;
        const auto draft = solution(1, 11);
        const auto a = std::make_shared<InstallationProbe>();
        const auto b = std::make_shared<InstallationProbe>();
        const auto initial = take(session.activate(draft, a));
        const auto run = accepted(session.publish_and_submit(initial, draft, arguments(), b));
        complete_successfully(fixture.driver->await_call(0));
        wait_for(run, RunWaitTarget::Quiescence);
        const auto again = take(session.publish(run.request().snapshot(), draft, a));
        take(session.publish(again, draft, {}));
        check(a->attempts == 2 && b->attempts == 1 && !a->releases && !b->releases,
            "Changing a publication must not retire the active session's device owners.");
        a->fail_release = fail_release;
        if (fail_release) {
            rejected(session.close(), ErrorCode::ExecutionBoundaryFailure, "Release exceptions must be reported.");
        } else { take(session.close()); }
        take(session.close());
        check(a->releases == 1 && b->releases == 1 &&
            a->released_session == initial.identity().session && b->released_session == initial.identity().session,
            "All live device owners must be released once even with a null final provider or a failing owner.");
    }
}

void failed_admitted_publication()
{
    Fixture fixture;
    auto& session = *fixture.session;
    const auto draft = solution(1, 11);
    const auto provider = std::make_shared<InstallationProbe>();
    const auto base = take(session.activate(draft, provider));
    provider->fail = true;
    const auto run = accepted(session.publish_and_submit(base, draft, arguments(), provider));
    const auto waited = take(run.wait(RunWaitTarget::Quiescence, std::chrono::steady_clock::now() + 5s));
    check(waited.outcome == RunWaitOutcome::Satisfied && waited.progress.status == ExecutionStatus::Failed &&
        !waited.progress.diagnostics.empty() && waited.progress.diagnostics.front().code == ErrorCode::ExecutionBoundaryFailure,
        "An admitted device installation failure must reach Failed with a boundary diagnostic.");
    check(fixture.driver->created == 0, "No tool may start before a successful device installation.");
    const auto broken = session.inspect().active.value();
    rejected(session.submit(request(broken)), ErrorCode::ExecutionBoundaryFailure,
        "The failed publication cannot be resubmitted without installing its devices.");
    provider->fail = false;
    const auto next = accepted(session.publish_and_submit(broken, draft, arguments(), provider));
    complete_successfully(fixture.driver->await_call(0));
    wait_for(next, RunWaitTarget::Quiescence);
    check(provider->attempts == 3 && fixture.driver->created == 1,
        "A successful publication recovers the session and frees the failed admission slot.");
}

void bad_candidate_keeps_active()
{
    Fixture fixture;
    auto& session = *fixture.session;
    check(session.inspect().status == WorkflowSessionStatus::Empty, "A new coordinator has no active solution.");
    const auto original = solution(1, 11);
    const auto snapshot = take(session.activate(original));
    auto observer = take(session.observe());
    const auto published = session.inspect();
    check(published.active && published.active->same_capture(snapshot), "Activation publishes the validated immutable capture.");

    const auto forged = take(ConfigSnapshot::capture(solution(2, 99), fixture.registry.descriptors(), snapshot.identity()));
    rejected(session.submit(request(forged)), ErrorCode::ResultIdentityMismatch,
        "Equal numeric snapshot identities do not authorize another capture.");
    const auto run = accepted(session.submit(request(snapshot)));
    const auto call = fixture.driver->await_call(0);

    auto unknown = solution(2, 22);
    std::get<ToolConfiguration>(unknown.workflows.front().nodes.front().configuration).type =
        key<ToolTypeId>("test.session.missing");
    rejected(session.activate(unknown), ErrorCode::UnknownTool, "An invalid model cannot replace the active candidate.");
    auto unsupported = solution(3, 33);
    std::get<ToolConfiguration>(unsupported.workflows.front().nodes.front().configuration).type =
        key<ToolTypeId>("test.session.new.version");
    rejected(session.activate(unsupported), ErrorCode::IncompatibleSchemaVersion,
        "A candidate with unsupported backend Schema cannot replace the active session.");
    const auto active = session.inspect();
    check(active.status == WorkflowSessionStatus::Active && active.active && active.active->same_capture(snapshot) && !active.operation,
        "Rejected candidates preserve the exact previous configuration and clear the operation.");
    const auto busy = session.submit(request(snapshot));
    const auto* occupied = std::get_if<RunBusy>(&busy);
    check(occupied && occupied->active == run.identity() && fixture.driver->created == 1,
        "Candidate validation has no factory or execution side effects.");

    take(call.token.complete(success(call)));
    call.exit->release();
    take(call.token.mark_exited());
    wait_for(run, RunWaitTarget::Quiescence);
    const auto event = observer.wait(std::chrono::steady_clock::now() + 5s);
    check(event.event && !event.closed && event.event->run == run.identity()
        && event.event->kind == RunObservationKind::ResultPublished,
        "The existing observer still receives the original run's result event.");
    auto retained = take(session.lookup_result(run.identity(), call.identity.invocation));
    check(retained.has_value(), "The active session can look up the indexed result.");
    value_is(*retained, 11);
}

void switch_and_close()
{
    Fixture fixture;
    auto& session = *fixture.session;
    const auto first = take(session.activate(solution(1, 41)));
    const auto first_request = request(first);
    auto old_observer = take(session.observe());
    const auto old_run = accepted(session.submit(first_request));
    const auto old_call = fixture.driver->await_call(0);
    const auto replacement = solution(2, 72);

    std::future<Result<ConfigSnapshot>> replacing;
    std::future<Result<std::monostate>> exiting;
    std::future<Result<std::monostate>> closing;
    const DrainOnExit unblock{*fixture.driver};
    replacing = std::async(std::launch::async, [&] { return session.activate(replacement); });
    observation_closed(old_observer);
    const auto switching = session.inspect();
    check(switching.status == WorkflowSessionStatus::Switching && switching.active && switching.active->same_capture(first)
        && switching.operation && switching.operation->kind == SessionOperationKind::Activate,
        "Switching exposes the old capture and a separate activation operation.");
    rejected(session.submit(first_request), ErrorCode::InvalidRunRequest, "Switching refuses new runs.");
    rejected(session.publish_and_submit(first, replacement, arguments(), {}), ErrorCode::InvalidState,
        "Switching refuses a draft publication.");
    rejected(session.observe(), ErrorCode::InvalidState, "Switching refuses new observers.");
    rejected(session.close(), ErrorCode::InvalidState, "Concurrent management is rejected during a switch.");
    rejected(session.reset_node_state({id<WorkflowId>(), id<NodeId>()}), ErrorCode::InvalidState,
        "Switching refuses mutations of the old session.");

    take(old_call.token.complete(success(old_call)));
    wait_for(old_run, RunWaitTarget::Completion);
    const auto held_result = lookup(old_run, old_call);
    exiting = std::async(std::launch::async, [&] { return old_call.token.mark_exited(); });
    old_call.exit->wait_for_entry();
    check(!take(old_run.inspect()).quiescent && !old_call.context.expired() && fixture.driver->live == 1,
        "In-progress physical cleanup retains the old context.");
    check(replacing.wait_for(0ms) == std::future_status::timeout && fixture.driver->created == 1,
        "The replacement cannot publish or start a tool during old backend cleanup.");
    old_call.exit->release();
    take(exiting.get());
    const auto second = take(replacing.get());
    wait_for(old_run, RunWaitTarget::Quiescence);
    const auto active = session.inspect();
    check(active.status == WorkflowSessionStatus::Active && active.active && active.active->same_capture(second) && !active.operation
        && first.identity().session != second.identity().session && fixture.driver->live == 0,
        "The replacement publishes a new session only after the old call drains.");
    rejected(session.submit(first_request), ErrorCode::ResultIdentityMismatch, "The previous session capture is stale.");
    rejected(session.publish_and_submit(first, replacement, arguments(), {}), ErrorCode::ResultIdentityMismatch,
        "Activation of the same solution identity still invalidates the previous base capture.");
    rejected(session.lookup_result(old_run.identity(), old_call.identity.invocation), ErrorCode::ResultIdentityMismatch,
        "The active index never resolves a previous session's identity.");
    value_is(held_result, 41);
    value_is(lookup(old_run, old_call), 41);

    auto new_observer = take(session.observe());
    const auto second_request = request(second);
    const auto new_run = accepted(session.submit(second_request));
    const auto new_call = fixture.driver->await_call(1);
    check(new_run.identity().run == old_run.identity().run && new_call.identity.invocation == old_call.identity.invocation,
        "The new session can reuse numeric identifiers without sharing identity.");
    rejected(old_call.token.complete(success(old_call)), ErrorCode::InvalidState, "The old backend cannot publish twice.");
    rejected(old_call.token.mark_exited(), ErrorCode::InvalidState, "The old backend cannot exit twice.");
    rejected(new_call.token.complete(success(old_call)), ErrorCode::InvalidValue,
        "An old completion cannot match the new invocation token.");
    const auto no_old_event = new_observer.wait(std::chrono::steady_clock::now());
    check(!no_old_event.closed && !no_old_event.event, "No old session completion reached the new observer.");

    take(new_call.token.complete(success(new_call)));
    wait_for(new_run, RunWaitTarget::Completion);
    const auto new_event = new_observer.wait(std::chrono::steady_clock::now() + 5s);
    check(new_event.event && new_event.event->run == new_run.identity()
        && new_event.event->kind == RunObservationKind::ResultPublished,
        "The new observer receives its own session's result.");
    // Completion already published to the original queue. An empty queue
    // signals the close boundary before we check that pending event was cleared.
    const auto close_observer = take(session.observe());
    closing = std::async(std::launch::async, [&] { return session.close(); });
    observation_closed(close_observer);
    observation_closed(new_observer);
    const auto closing_progress = session.inspect();
    check(closing_progress.status == WorkflowSessionStatus::Closing && closing_progress.operation
        && closing_progress.operation->kind == SessionOperationKind::Close
        && closing_progress.operation->id > switching.operation->id,
        "Close has a distinct management identity while waiting for exit.");
    rejected(session.submit(second_request), ErrorCode::InvalidRunRequest, "Close stops admission before cleanup.");
    rejected(session.publish_and_submit(second, replacement, arguments(), {}), ErrorCode::InvalidState,
        "Close refuses a draft publication.");
    rejected(session.observe(), ErrorCode::InvalidState, "Close stops observation before cleanup.");
    rejected(session.activate(replacement), ErrorCode::InvalidState, "Close cannot overlap another activation.");
    check(closing.wait_for(0ms) == std::future_status::timeout && !new_call.context.expired(),
        "Logical completion alone does not let close release the active backend.");
    new_call.exit->release();
    take(new_call.token.mark_exited());
    take(closing.get());
    wait_for(new_run, RunWaitTarget::Quiescence);
    const auto closed = session.inspect();
    check(closed.status == WorkflowSessionStatus::Closed && !closed.active && !closed.operation
        && fixture.driver->live == 0 && new_call.context.expired(),
        "Close returns after releasing the active configuration and backend.");
    rejected(session.submit(second_request), ErrorCode::InvalidRunRequest, "A closed coordinator cannot admit work.");
    take(session.close());
    value_is(lookup(new_run, new_call), 72);
}

void publication_pins_running_resources()
{
    Fixture fixture;
    auto& session = *fixture.session;
    const auto original = resource_solution();
    auto old_provider = std::make_shared<TaggedResourceProvider>(1, 100);
    const std::weak_ptr<const InvocationResourceProvider> old_lifetime{old_provider};
    const auto base = take(session.activate(original, old_provider));
    const auto old_run = accepted(session.submit(request(base)));
    const auto first = fixture.driver->await_call(0);
    old_provider.reset();
    check(first.value == 111, "The first call receives the old binding and provider.");

    auto draft = original;
    auto& resource = std::get<ManagedResource>(draft.resources.front().location);
    resource.path.path = "resource-2.bin";
    resource.revision = 2;
    draft.workflows.front().nodes.back().bindings.front().sources = {ConfigValue::integer(77)};
    draft.workflows.back().nodes.front().bindings.front().sources = {ConfigValue::integer(41)};
    const auto run = arguments(draft.workflows.back().id);
    const auto gate = std::make_shared<ExitGate>();
    auto provider = std::make_shared<TaggedResourceProvider>(2, 200, gate);

    std::future<RunSubmission> publishing;
    std::future<Result<std::monostate>> exiting;
    const DrainOnExit drain{*fixture.driver};
    const ReleaseOnExit release{*gate};
    publishing = std::async(std::launch::async, [&] { return session.publish_and_submit(base, draft, run, provider); });
    gate->wait_for_entry("The new provider did not enter preflight.");
    const auto preparing = session.inspect();
    check(preparing.status == WorkflowSessionStatus::Active && preparing.active && preparing.active->same_capture(base)
        && preparing.operation && preparing.operation->kind == SessionOperationKind::Publish,
        "A pending publication leaves the old capture active during resource preflight.");
    rejected(session.activate(original), ErrorCode::InvalidState, "A switch cannot overtake publication.");
    rejected(session.close(), ErrorCode::InvalidState, "A close cannot overtake publication.");
    rejected(session.publish_and_submit(base, draft, run, provider), ErrorCode::InvalidState,
        "A second publication cannot overtake the first.");
    take(first.token.complete(success(first)));
    gate->release();

    const auto new_run = accepted(publishing.get());
    const auto new_call = fixture.driver->await_call(1);
    const auto active = session.inspect();
    check(active.active && active.active->same_capture(new_run.request().snapshot()) && !active.operation
        && new_run.identity().snapshot.session == base.identity().session
        && new_run.identity().snapshot.snapshot > base.identity().snapshot
        && provider->last_preflight == new_run.identity().snapshot.snapshot.value()
        && new_run.request().snapshot().solution().revision == base.solution().revision,
        "The accepted unsaved draft becomes active with the preflighted identity in the original session.");
    check(old_run.request().snapshot().same_capture(base) && !old_lifetime.expired() && new_call.value == 241,
        "An old run retains its capture and provider while a new run uses the new configuration.");
    rejected(session.submit(request(base)), ErrorCode::ResultIdentityMismatch, "New submissions cannot select the superseded capture.");

    first.exit->release();
    take(first.token.mark_exited());
    const auto successor = fixture.driver->await_call(2);
    check(successor.identity.invocation.node == id<NodeId>('2') && successor.value == 113,
        "The successor started after publication still uses the old binding and resource provider.");
    revision_is(old_run, id<NodeId>('2'), 1);
    revision_is(new_run, id<NodeId>('3'), 2);
    take(successor.token.complete(success(successor)));
    wait_for(old_run, RunWaitTarget::Completion);
    exiting = std::async(std::launch::async, [&] { return successor.token.mark_exited(); });
    successor.exit->wait_for_entry();
    check(!old_lifetime.expired() && !take(old_run.inspect()).quiescent,
        "An old provider survives logical completion and backend cleanup.");
    successor.exit->release();
    take(exiting.get());
    wait_for(old_run, RunWaitTarget::Quiescence);
    check(old_lifetime.expired(), "Neither a completed run handle nor the session history retains its retired provider.");
    const auto held = take(session.lookup_result(old_run.identity(), successor.identity.invocation));
    check(held.has_value(), "The old run remains indexed in the publishing session.");
    value_is(*held, 113);

    complete_successfully(new_call);
    wait_for(new_run, RunWaitTarget::Quiescence);
    value_is(lookup(new_run, new_call), 241);
    const auto followup = accepted(session.submit(request(*active.active, draft.workflows.back().id)));
    const auto followup_call = fixture.driver->await_call(3);
    complete_successfully(followup_call);
    wait_for(followup, RunWaitTarget::Quiescence);
    value_is(lookup(followup, followup_call), 241);
}

void failed_publication_keeps_active()
{
    Fixture fixture;
    auto& session = *fixture.session;
    const auto original = resource_solution();
    auto provider = std::make_shared<TaggedResourceProvider>(1, 100);
    const auto base = take(session.activate(original, provider));
    const auto forged = take(ConfigSnapshot::capture(original, fixture.registry.descriptors(), base.identity()));
    const auto run = arguments(original.workflows.back().id);
    rejected(session.publish_and_submit(forged, original, run, provider), ErrorCode::ResultIdentityMismatch,
        "A numerically equal base from a different capture cannot authorize publication.");
    auto different = original;
    different.id = id<SolutionId>('2');
    rejected(session.publish_and_submit(base, different, run, provider), ErrorCode::ResultIdentityMismatch,
        "A draft with another solution identity requires activation.");

    auto draft = original;
    draft.workflows.back().nodes.front().bindings.front().sources = {ConfigValue::integer(45)};
    const auto old_run = accepted(session.submit(request(base, original.workflows.back().id)));
    const auto old_call = fixture.driver->await_call(0);
    const auto occupied = session.publish_and_submit(base, draft, run, provider);
    const auto* busy = std::get_if<RunBusy>(&occupied);
    check(busy && busy->active == old_run.identity(), "Busy preserves the original run's exact identity.");
    complete_successfully(old_call);
    wait_for(old_run, RunWaitTarget::Quiescence);

    auto duplicate = draft;
    duplicate.workflows.back().id = draft.workflows.front().id;
    rejected(session.publish_and_submit(base, duplicate, run, provider), ErrorCode::DuplicateIdentity,
        "Publication checks global identities before admitting a selected scope.");
    auto invalid = draft;
    std::get<ToolConfiguration>(invalid.workflows.back().nodes.front().configuration).type =
        key<ToolTypeId>("test.session.missing");
    rejected(session.publish_and_submit(base, invalid, run, provider), ErrorCode::UnknownTool,
        "An invalid tool in the selected scope rejects the draft.");
    rejected(session.publish_and_submit(base, draft, run, {}), ErrorCode::MissingCapability,
        "A null provider does not borrow the currently active provider.");
    auto unavailable = std::make_shared<TaggedResourceProvider>(1, 500, nullptr, true);
    rejected(session.publish_and_submit(base, draft, run, unavailable), ErrorCode::ResourceNotFound,
        "Failed preflight reports the new provider's diagnostic.");
    const auto retained = session.inspect();
    check(retained.active && retained.active->same_capture(base) && !retained.operation && fixture.driver->created == 1,
        "Busy, validation and preflight failures retain the old capture without starting a replacement run.");
    value_is(lookup(old_run, old_call), 131);

    const auto failed_snapshot = unavailable->last_preflight.load();
    // Diagnosable drafts in unselected workflows do not block the selected run.
    std::get<ToolConfiguration>(draft.workflows.front().nodes.front().configuration).type =
        key<ToolTypeId>("test.session.missing");
    const auto published = accepted(session.publish_and_submit(base, draft, run, provider));
    const auto call = fixture.driver->await_call(1);
    complete_successfully(call);
    wait_for(published, RunWaitTarget::Quiescence);
    check(failed_snapshot > base.identity().snapshot.value()
        && published.identity().snapshot.snapshot.value() > failed_snapshot
        && published.identity().run.value() == old_run.identity().run.value() + 1,
        "Unpublished snapshot identities are not reused and rejected submissions consume no run ID.");
    value_is(lookup(published, call), 145);
}

void submission_rechecks_capture_after_preflight()
{
    Fixture fixture;
    auto& session = *fixture.session;
    const auto original = resource_solution();
    const auto gate = std::make_shared<ExitGate>();
    auto old_provider = std::make_shared<TaggedResourceProvider>(1, 100, gate);
    const auto base = take(session.activate(original, old_provider));
    std::future<RunSubmission> submitting;
    const DrainOnExit drain{*fixture.driver};
    const ReleaseOnExit release{*gate};
    submitting = std::async(std::launch::async, [&] { return session.submit(request(base)); });
    gate->wait_for_entry("The old submission did not enter preflight.");

    auto draft = original;
    draft.workflows.back().nodes.front().bindings.front().sources = {ConfigValue::integer(55)};
    const auto current = accepted(session.publish_and_submit(base, draft, arguments(draft.workflows.back().id),
        std::make_shared<TaggedResourceProvider>(1, 300)));
    const auto call = fixture.driver->await_call(0);
    gate->release();
    rejected(submitting.get(), ErrorCode::ResultIdentityMismatch,
        "A submission prepared before publication cannot admit the superseded capture.");
    complete_successfully(call);
    wait_for(current, RunWaitTarget::Quiescence);
    check(fixture.driver->created == 1, "Only the publication starts a run across the admission race.");
    value_is(lookup(current, call), 355);
}

void solution_round_pins_later_children()
{
    Fixture fixture;
    auto candidate = resource_solution();
    candidate.format_version = 2;
    auto& first = candidate.workflows.front();
    first.nodes.pop_back();
    first.control_links.clear();
    const auto second = candidate.workflows.back().id;
    candidate.graph = SolutionGraph{{first.id}, {{first.id, second}}, {}};
    const auto initial = take(fixture.session->activate(candidate, std::make_shared<TaggedResourceProvider>(1, 100)));
    const auto workpiece = take(RuntimeIdFactory::correlation(key<CorrelationDomainId>("line.fixture"), "part-17"));
    std::future<Result<SolutionRunReport>> running;
    const DrainOnExit drain{*fixture.driver};
    const auto start = [&](ConfigSnapshot snapshot) {
        return std::async(std::launch::async, [&, snapshot] {
            return fixture.session->run_solution(snapshot, {}, arguments().trigger, {}, workpiece);
        });
    };
    running = start(initial);
    const auto a = fixture.driver->await_call(0);
    auto edited = candidate;
    std::get<ManagedResource>(edited.resources.front().location).revision = 2;
    edited.workflows.back().nodes.front().bindings.front().sources = {ConfigValue::integer(41)};
    const auto current = take(fixture.session->publish(initial, edited, std::make_shared<TaggedResourceProvider>(2, 200)));
    rejected(fixture.session->submit(request(initial, second)), ErrorCode::ResultIdentityMismatch,
        "Publishing rejects new external requests for the old capture.");
    complete_successfully(a);
    const auto b = fixture.driver->await_call(1);
    check(b.identity.snapshot == initial.identity().snapshot && b.value == 131,
        "The admitted round starts its later child against the original resource lease and configuration.");
    complete_successfully(b);
    const auto previous = take(running.get());
    check(previous.status == ExecutionStatus::Succeeded && previous.runs.size() == 2
        && previous.runs.back().identity().workflow == second, "The published change did not interrupt the old round.");
    check(std::ranges::all_of(previous.runs, [&](const RunHandle& child) {
        return child.request().correlation() == workpiece;
    }), "Each child receives the exact workpiece key submitted with the solution round.");
    for (const auto& child : previous.runs) { wait_for(child, RunWaitTarget::Quiescence); }
    revision_is(previous.runs.back(), id<NodeId>('3'), 1);

    running = start(current);
    complete_successfully(fixture.driver->await_call(2));
    const auto next = fixture.driver->await_call(3);
    complete_successfully(next);
    const auto subsequent = take(running.get());
    check(subsequent.sequence > previous.sequence && subsequent.snapshot == current.identity() && next.value == 241,
        "The next round uses the published input and new resource.");
    revision_is(subsequent.runs.back(), id<NodeId>('3'), 2);
}

Solution branching_solution()
{
    auto candidate = solution(1, 11);
    candidate.format_version = 2;
    const auto left = key<ControlOutputId>("left");
    const auto right = key<ControlOutputId>("right");
    for (char suffix : {'2', '3', '4'}) {
        auto flow = candidate.workflows.front();
        flow.id = id<WorkflowId>(suffix);
        flow.nodes.front().id = id<NodeId>(suffix);
        flow.entries = {flow.nodes.front().id};
        candidate.workflows.push_back(std::move(flow));
    }
    auto& first = candidate.workflows.front();
    std::get<ToolConfiguration>(first.nodes.front().configuration).type = key<ToolTypeId>("test.session.branch");
    first.interface.id = key<SchemaId>("test.session.branch-flow");
    first.interface.control_outputs = {{left, "Left"}, {right, "Right"}};
    first.control_exports = {{left, id<NodeId>(), left}, {right, id<NodeId>(), right}};
    const auto a = first.id, b = id<WorkflowId>('2'), c = id<WorkflowId>('3'), d = id<WorkflowId>('4');
    candidate.graph = SolutionGraph{{a}, {{a, b, left}, {a, c, right}, {b, d}, {c, d}}, {}};
    return candidate;
}

Solution independent_entries()
{
    auto candidate = solution(1, 11);
    candidate.format_version = 2;
    auto other = candidate.workflows.front();
    other.id = id<WorkflowId>('2');
    other.nodes.front().id = id<NodeId>('2');
    other.entries = {other.nodes.front().id};
    candidate.workflows.push_back(std::move(other));
    candidate.graph = SolutionGraph{{id<WorkflowId>(), id<WorkflowId>('2')}, {}, {}};
    return candidate;
}

void solution_series_tracks_actual_child_starts()
{
    Fixture fixture;
    auto candidate = independent_entries();
    candidate.workflows.front().run_policy.interval_ms = 300;
    candidate.workflows.back().run_policy.interval_ms = 50;
    const auto snapshot = take(fixture.session->activate(candidate));
    const auto a = id<WorkflowId>(), b = id<WorkflowId>('2');
    SolutionSeriesTiming series;
    std::future<Result<SolutionRunReport>> running;
    const DrainOnExit drain{*fixture.driver};
    const auto start = [&] {
        return std::async(std::launch::async, [&] {
            return fixture.session->run_solution(snapshot, {}, arguments().trigger, {}, {}, &series);
        });
    };
    running = start();
    complete_successfully(fixture.driver->await_call(0));
    complete_successfully(fixture.driver->await_call(1));
    const auto first = take(running.get());
    check(first.runs.size() == 2 && series.starts.size() == 2, "Both entries start on the first round.");
    for (const auto& child : first.runs) {
        wait_for(child, RunWaitTarget::Quiescence);
        check(take(child.inspect()).started_at == series.starts.at(child.identity().workflow),
            "The series uses the engine's actual start, not admission or completion time.");
    }

    const auto previous = series.starts;
    running = start();
    const auto next = fixture.driver->await_call(2);
    complete_successfully(next);
    const auto last = fixture.driver->await_call(3);
    complete_successfully(last);
    const auto second = take(running.get());
    check(second.status == ExecutionStatus::Succeeded && second.runs.size() == 2
        && second.runs.front().identity().workflow == b && next.identity.invocation.node == id<NodeId>('2')
        && last.identity.invocation.node == id<NodeId>(), "The shorter period entry runs before the deferred first entry.");
    check(series.starts.at(a) >= previous.at(a) + 300ms && series.starts.at(b) >= previous.at(b) + 50ms,
        "Each participating workflow observes its own start-to-start interval.");
    for (const auto& child : second.runs) { wait_for(child, RunWaitTarget::Quiescence); }
}

void solution_series_can_wake_deferred_entries()
{
    for (bool disable : {false, true}) {
        Fixture fixture;
        auto candidate = independent_entries();
        candidate.workflows.front().run_policy.interval_ms = WorkflowRunPolicy::max_ms;
        const auto snapshot = take(fixture.session->activate(candidate));
        const auto a = id<WorkflowId>();
        const auto previous = std::chrono::steady_clock::now();
        SolutionSeriesTiming series;
        series.starts.emplace(a, previous);
        std::stop_source stop;
        auto running = std::async(std::launch::async, [&] {
            return fixture.session->run_solution(snapshot, {}, arguments().trigger, stop.get_token(), {}, &series);
        });
        const DrainOnExit drain{*fixture.driver};
        const CancelOnExit cancel{stop};
        const auto sibling = fixture.driver->await_call(0);
        check(sibling.identity.invocation.node == id<NodeId>('2'), "A deferred entry leaves other entries runnable.");
        const auto manual = accepted(fixture.session->submit(request(snapshot, a)));
        complete_successfully(fixture.driver->await_call(1));
        wait_for(manual, RunWaitTarget::Quiescence);
        complete_successfully(sibling);
        check(running.wait_for(20ms) == std::future_status::timeout, "The long interval holds the current round open.");
        if (disable) { take(fixture.session->set_workflow_enabled(snapshot, a, false)); }
        else { stop.request_stop(); }
        check(running.wait_for(5s) == std::future_status::ready, "Cancellation or disabling wakes the waiting round.");
        const auto report = take(running.get());
        check(report.status == (disable ? ExecutionStatus::Succeeded : ExecutionStatus::Cancelled)
            && report.skipped == std::vector<WorkflowId>{a} && report.runs.size() == 1 && series.starts.at(a) == previous,
            "The waiting entry never reserved a slot or changed its last start.");
        wait_for(report.runs.front(), RunWaitTarget::Quiescence);
    }
}

Solution mapped_join()
{
    auto candidate = independent_entries();
    auto& producer = candidate.workflows.front();
    auto consumer = candidate.workflows.back();
    consumer.id = id<WorkflowId>('3');
    consumer.nodes.front().id = id<NodeId>('3');
    consumer.entries = {consumer.nodes.front().id};
    const auto value = key<OutputId>("value");
    producer.interface.id = key<SchemaId>("test.producer");
    producer.interface.outputs = {{value, "Value", DataType::integer()}};
    producer.outputs = {{value, {producer.id, producer.nodes.front().id, value, {}}}};
    const auto input = key<InputId>("mapped");
    consumer.interface.id = key<SchemaId>("test.consumer");
    consumer.interface.inputs = {{input, "Mapped value", DataType::integer(), false, ConfigValue::integer(9)}};
    candidate.graph->links = {{producer.id, consumer.id}, {candidate.workflows.back().id, consumer.id}};
    candidate.graph->bindings = {{producer.id, value, consumer.id, input}};
    candidate.workflows.push_back(std::move(consumer));
    return candidate;
}

void solution_policy_closes_mapped_join()
{
    for (bool timeout : {false, true}) {
        Fixture fixture;
        auto candidate = mapped_join();
        const auto source = id<WorkflowId>(), join = id<WorkflowId>('3');
        auto& policy = candidate.workflows.front().run_policy;
        policy.stop_on_ng = true;
        policy.timeout_ms = timeout ? 100 : 0;
        const auto snapshot = take(fixture.session->activate(candidate));
        const auto events = take(fixture.session->observe());
        SolutionSeriesTiming series;
        std::stop_source stop;
        std::future<Result<SolutionRunReport>> running;
        const DrainOnExit drain{*fixture.driver};
        const CancelOnExit cancel{stop};
        running = std::async(std::launch::async, [&] {
            return fixture.session->run_solution(snapshot, {}, arguments().trigger, stop.get_token(), {},
                timeout ? &series : nullptr);
        });
        auto first = fixture.driver->await_call(0);
        auto peer = fixture.driver->await_call(1);
        if (first.identity.invocation.node != id<NodeId>()) { std::swap(first, peer); }

        // The new capture disables this policy, but cannot change an admitted round.
        policy = {};
        const auto published = take(fixture.session->publish(snapshot, candidate, {}));
        if (timeout) {
            check(first.cancellation.wait_for(100ms) == std::future_status::timeout && !first.token.cancellation_requested(),
                "Crossing the workflow deadline does not cancel an issued call.");
        }
        complete_ng(first);
        const auto expected = timeout ? ExecutionStatus::TimedOut : ExecutionStatus::Succeeded;
        check(await_completion(events, source) == expected && !peer.token.cancellation_requested()
            && running.wait_for(0ms) == std::future_status::timeout,
            "The stopped child publishes its real status while the admitted peer continues.");
        complete_successfully(peer);
        check(running.wait_for(5s) == std::future_status::ready, "A late peer cannot reopen a stopped join.");
        const auto report = take(running.get());
        check(report.status == expected && report.policy_stop && report.policy_stop->workflow == source
            && report.policy_stop->reason == (timeout ? WorkflowStopReason::WorkflowTimeout : WorkflowStopReason::BusinessNG)
            && (timeout || report.policy_stop->invocation == first.identity.invocation),
            "The round reports a structured policy stop from the original capture.");
        check(report.runs.size() == 2 && report.skipped == std::vector<WorkflowId>{join} && report.deliveries.empty()
            && report.links.size() == 2 && std::ranges::all_of(report.links, [&](const SolutionLinkProgress& link) {
                return link.status == ControlLinkStatus::Closed && link.close_reason ==
                    (timeout ? ControlCloseReason::TimedOut : ControlCloseReason::BusinessNG);
            }), "Neither the stopping child nor its late peer can deliver to an unstarted target.");
        check(timeout ? std::ranges::any_of(report.diagnostics, [&](const Diagnostic& issue) {
                return issue.code == ErrorCode::WorkflowTimedOut && issue.location.workflow == source;
            }) : report.diagnostics.empty(), "Only a timeout adds an error to the round.");
        for (const auto& run : report.runs) {
            const auto done = take(run.wait(RunWaitTarget::Quiescence, std::chrono::steady_clock::now() + 5s));
            const bool producer = run.identity().workflow == source;
            check(done.outcome == RunWaitOutcome::Satisfied
                && done.progress.status == (producer ? expected : ExecutionStatus::Succeeded),
                "Both accepted runs reach physical cleanup with their own status.");
            const auto result = lookup(run, producer ? first : peer);
            check(result.data().judgement == (producer ? Judgement::NG : Judgement::OK),
                "The recorded tool judgements survive solution-level closure.");
            value_is(result, 11);
        }

        // A fresh single run of the new capture has no inherited stop or old mapped value.
        running = std::async(std::launch::async, [&, published] {
            return fixture.session->run_solution(published, {}, arguments().trigger, stop.get_token());
        });
        for (std::size_t index : {2u, 3u}) { complete_ng(fixture.driver->await_call(index)); }
        complete_successfully(fixture.driver->await_call(4));
        const auto next = take(running.get());
        check(next.status == ExecutionStatus::Succeeded && !next.policy_stop && next.runs.size() == 3
            && next.skipped.empty() && next.deliveries.size() == 1 && next.deliveries.front().source.snapshot == published.identity(),
            "The next capture uses the edited policy and delivers only this round's producer.");
        for (const auto& run : next.runs) { wait_for(run, RunWaitTarget::Quiescence); }
    }
}

void solution_policy_rechecks_after_preflight()
{
    Fixture fixture;
    auto candidate = independent_entries();
    candidate.workflows.front().run_policy.stop_on_ng = true;
    const auto gate = std::make_shared<ExitGate>();
    auto provider = std::make_shared<TaggedResourceProvider>(1, 0, gate);
    provider->gate_target = candidate.workflows.back().id;
    const auto snapshot = take(fixture.session->activate(candidate, provider));
    const auto events = take(fixture.session->observe());
    auto running = std::async(std::launch::async, [&] {
        return fixture.session->run_solution(snapshot, {}, arguments().trigger);
    });
    const DrainOnExit drain{*fixture.driver};
    const ReleaseOnExit release{*gate};
    gate->wait_for_entry("The second child did not enter resource preparation.");
    complete_ng(fixture.driver->await_call(0));
    check(await_completion(events, id<WorkflowId>()) == ExecutionStatus::Succeeded,
        "The NG source is technically successful before its peer finishes preflight.");
    gate->release();
    check(running.wait_for(5s) == std::future_status::ready, "The preparing child must not start after NG.");
    const auto report = take(running.get());
    check(report.status == ExecutionStatus::Succeeded && report.policy_stop && report.diagnostics.empty()
        && report.runs.size() == 1 && report.skipped == std::vector<WorkflowId>{candidate.workflows.back().id}
        && fixture.driver->created == 1, "A policy stop during preparation skips admission without a synthetic failure.");
}

void solution_round_branches_and_joins()
{
    Fixture fixture;
    auto candidate = branching_solution();
    candidate.workflows[1].run_policy.interval_ms = WorkflowRunPolicy::max_ms;
    const auto snapshot = take(fixture.session->activate(candidate));
    SolutionSeriesTiming series;
    const auto previous = std::chrono::steady_clock::now();
    series.starts.emplace(id<WorkflowId>('2'), previous);
    std::stop_source stop;
    std::future<Result<SolutionRunReport>> running;
    const DrainOnExit drain{*fixture.driver};
    const CancelOnExit cancel{stop};
    std::size_t next_call = 0;
    for (const int selected : {2, 1, 0}) {
        running = std::async(std::launch::async, [&, selected] {
            return fixture.session->run_solution(snapshot, {}, arguments().trigger, stop.get_token(), {},
                selected == 2 ? nullptr : &series);
        });
        const auto a = fixture.driver->await_call(next_call++);
        auto result = success(a);
        if (selected == 2) { result.selected_control_outputs.push_back(key<ControlOutputId>("left")); }
        if (selected > 0) { result.selected_control_outputs.push_back(key<ControlOutputId>("right")); }
        take(a.token.complete(std::move(result)));
        a.exit->release();
        take(a.token.mark_exited());
        std::vector<Call> branches;
        for (int i = 0; i < selected; ++i) { branches.push_back(fixture.driver->await_call(next_call++)); }
        if (selected == 2) {
            check(branches[0].identity.invocation.node != branches[1].identity.invocation.node,
                "Both selected workflows can be in flight before either branch completes.");
        } else if (selected == 1) {
            check(branches.front().identity.invocation.node == id<NodeId>('3'), "Only the selected right workflow was dispatched.");
        }
        for (const auto& branch : branches) { complete_successfully(branch); }
        if (selected > 0) {
            const auto join = fixture.driver->await_call(next_call++);
            check(join.identity.invocation.node == id<NodeId>('4'), "The join follows the active branches.");
            complete_successfully(join);
        }
        check(running.wait_for(5s) == std::future_status::ready && series.starts.at(id<WorkflowId>('2')) == previous,
            "An unselected branch does not wait for its interval or update its start. A manual round ignores the series.");
        const auto report = take(running.get());
        const auto expected_runs = selected == 2 ? 4u : selected == 1 ? 3u : 1u;
        check(report.status == ExecutionStatus::Succeeded && report.runs.size() == expected_runs
            && report.skipped.size() == 4 - expected_runs, "Closed branches skip cleanly and a shared successor runs at most once.");
        check(report.links.size() == 4 && std::ranges::none_of(report.links, [](const SolutionLinkProgress& link) {
            return link.status == ControlLinkStatus::Pending;
        }), "All graph control edges reach a terminal disposition.");
        for (const auto& child : report.runs) { wait_for(child, RunWaitTarget::Quiescence); }
    }
}

void solution_join_requires_a_current_mapped_value()
{
    Fixture fixture;
    auto candidate = branching_solution();
    auto& producer = candidate.workflows[1];
    const auto value = key<OutputId>("value");
    producer.interface.id = key<SchemaId>("test.producer");
    producer.interface.outputs = {{value, "Value", DataType::integer()}};
    producer.outputs = {{value, {producer.id, producer.nodes.front().id, value, {}}}};
    auto& consumer = candidate.workflows.back();
    const auto input = key<InputId>("mapped");
    consumer.interface.id = key<SchemaId>("test.consumer");
    consumer.interface.inputs = {{input, "Mapped value", DataType::integer(), false, ConfigValue::integer(9)}};
    candidate.graph->bindings = {{producer.id, value, consumer.id, input}};
    const auto snapshot = take(fixture.session->activate(candidate));
    std::future<Result<SolutionRunReport>> running;
    const DrainOnExit drain{*fixture.driver};
    std::size_t index = 0;
    for (bool produce : {true, false}) {
        running = std::async(std::launch::async, [&] { return fixture.session->run_solution(snapshot, {}, arguments().trigger); });
        const auto entry = fixture.driver->await_call(index++);
        auto branch = success(entry);
        branch.selected_control_outputs = {key<ControlOutputId>(produce ? "left" : "right")};
        take(entry.token.complete(std::move(branch)));
        entry.exit->release();
        take(entry.token.mark_exited());
        complete_successfully(fixture.driver->await_call(index++));
        if (produce) { complete_successfully(fixture.driver->await_call(index++)); }
        check(running.wait_for(5s) == std::future_status::ready, "An unavailable mapping must settle without starting a consumer.");
        const auto report = take(running.get());
        if (produce) {
            check(report.status == ExecutionStatus::Succeeded && report.deliveries.size() == 1,
                "The first round delivers the producer's value to the join.");
        } else {
            check(report.runs.size() == 2 && report.deliveries.empty() && report.status == ExecutionStatus::Failed
                && std::ranges::any_of(report.diagnostics, [&](const Diagnostic& issue) {
                    return issue.code == ErrorCode::InputUnavailable && issue.location.workflow == consumer.id && issue.location.input == input;
                }), "An active control path cannot use a previous round's value or the mapped input's default.");
        }
        for (const auto& run : report.runs) { wait_for(run, RunWaitTarget::Quiescence); }
    }
}

void solution_round_cancels_active_children()
{
    Fixture fixture;
    const auto snapshot = take(fixture.session->activate(branching_solution()));
    std::stop_source stop;
    std::future<Result<SolutionRunReport>> running;
    const DrainOnExit drain{*fixture.driver};
    running = std::async(std::launch::async, [&] { return fixture.session->run_solution(snapshot, {}, arguments().trigger, stop.get_token()); });
    const auto call = fixture.driver->await_call(0);
    stop.request_stop();
    check(call.cancellation.wait_for(5s) == std::future_status::ready && call.token.cancellation_requested(),
        "Stopping the solution reaches the live cooperative tool.");
    Driver::finish(call);
    const auto report = take(running.get());
    const auto cleanup = take(report.runs.at(0).wait(RunWaitTarget::Quiescence, std::chrono::steady_clock::now() + 5s));
    check(report.status == ExecutionStatus::Cancelled && report.runs.size() == 1 && report.skipped.size() == 3
        && fixture.driver->created == 1 && cleanup.outcome == RunWaitOutcome::Satisfied
        && cleanup.progress.status == ExecutionStatus::Cancelled && cleanup.progress.quiescent,
        "A cancelled round drains the accepted child and admits no successors.");
}
} // namespace

int main(int argc, char* argv[])
{
    try {
        const std::string_view test = argc > 1 ? argv[1] : "lifecycle";
        if (test == "lifecycle") {
            bad_candidate_keeps_active();
            switch_and_close();
            failed_device_installation();
            waiting_submissions_reject_failed_installation();
        } else if (test == "guarded-admission") {
            auto tests = std::async(std::launch::async, [] { guarded_admission(); guarded_admission_races(); });
            if (tests.wait_for(20s) != std::future_status::ready) {
                std::cerr << "FAIL: admission callback did not return within 20 seconds.\n";
                std::_Exit(EXIT_FAILURE);
            }
            tests.get();
        } else if (test == "publication") {
            publication_pins_running_resources();
            failed_publication_keeps_active();
            submission_rechecks_capture_after_preflight();
            failed_admitted_publication();
            retired_device_owners();
        } else if (test == "solution-graph") {
            solution_round_pins_later_children();
            solution_series_tracks_actual_child_starts();
            solution_series_can_wake_deferred_entries();
            solution_policy_closes_mapped_join();
            solution_policy_rechecks_after_preflight();
            solution_round_branches_and_joins();
            solution_join_requires_a_current_mapped_value();
            solution_round_cancels_active_children();
        } else {
            throw std::runtime_error("Unknown session test case.");
        }
    } catch (const std::exception& failure) {
        std::cerr << "FAIL after " << checks << " checks: " << failure.what() << '\n';
        return 1;
    }
    std::cout << checks << " checks passed\n";
    return 0;
}
