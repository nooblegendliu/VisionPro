#include <visionpro/workflow/workflow_session.hpp>
#include <visionpro/workflow/tool_execution.hpp>
#include <visionpro/workflow/trigger_control.hpp>
#include <visionpro/core/runtime_id_factory.hpp>
#include <visionpro/workflow/validation.hpp>
#include "solution_run.hpp"
#include "session_device_releases.hpp"

#include <atomic>
#include <limits>
#include <mutex>
#include <set>
#include <thread>
#include <utility>

namespace visionpro::workflow {
namespace {
using namespace core;

Diagnostic error(ErrorCode code, std::string message, std::optional<SolutionId> solution = {},
    std::optional<WorkflowId> workflow = {}, std::optional<NodeId> node = {})
{
    DiagnosticLocation where;
    where.solution = solution;
    where.workflow = workflow;
    where.node = node;
    return {code, Severity::Error, std::move(where), std::move(message)};
}

// A synchronous source may decline delivery, but only the engine can grant it.
// Keep the first commit even if the source throws or reports another result.
template<class Gate, class Commit, class Warn>
RunSubmission guarded_admission(const Gate& gate, SolutionId solution, WorkflowId workflow,
    const Commit& commit, const Warn& warn)
{
    std::optional<RunSubmission> actual;
    std::atomic_flag attempted;
    try {
        auto reported = gate([&](auto... args) -> RunSubmission {
            if (attempted.test_and_set()) {
                return RunRejected{error(ErrorCode::InvalidRunRequest, "Admission was already attempted.", solution, workflow)};
            }
            actual = commit(args...);
            return *actual;
        });
        if (!actual) {
            if (std::holds_alternative<RunRejected>(reported)) { return reported; }
            return RunRejected{error(ErrorCode::InvalidRunRequest,
                "The source reported a run without attempting admission.", solution, workflow)};
        }
        if (const auto* run = std::get_if<RunHandle>(&*actual)) {
            const auto* supplied = std::get_if<RunHandle>(&reported);
            if (!supplied || supplied->identity() != run->identity()) {
                warn("The source reported an inconsistent result after run admission.");
            }
        }
    } catch (...) {
        if (!actual) {
            return RunRejected{error(ErrorCode::ExecutionBoundaryFailure,
                "The admission callback failed before committing a run.", solution, workflow)};
        }
        if (std::holds_alternative<RunHandle>(*actual)) { warn("The source callback failed after run admission."); }
    }
    return std::move(*actual);
}

struct DeviceInstallation {
    enum Phase { Ready, Installing, ActivationFailed, ReleaseFailed } phase{Ready};
    std::size_t failed_releases{};
    std::thread::id installer{};

    static DeviceInstallation begin() noexcept { return {Installing, 0, std::this_thread::get_id()}; }

    // Keep the failing operation and count, never exception text from a provider.
    std::optional<Diagnostic> failure(const ConfigSnapshot& snapshot, std::optional<WorkflowId> workflow = {}) const
    {
        if (phase == Installing) {
            return error(ErrorCode::InvalidState, "Cannot run a capture from its own device installation callback.",
                snapshot.solution().id, workflow);
        }
        if (phase == ReleaseFailed) {
            return error(ErrorCode::ExecutionBoundaryFailure,
                "Could not release devices for " + std::to_string(failed_releases) +
                " previous session resource provider(s). The new capture was not installed.",
                snapshot.solution().id, workflow);
        }
        if (phase == ActivationFailed) {
            return error(ErrorCode::ExecutionBoundaryFailure,
                "Device installation failed. Activate the solution or publish a new capture before running.",
                snapshot.solution().id, workflow);
        }
        return {};
    }
};

Result<std::monostate> validate_candidate(const Solution& candidate, const ToolRegistry& registry)
{
    auto validated = validate_solution(candidate, registry.descriptors());
    if (auto* failure = std::get_if<Diagnostic>(&validated)) { return std::move(*failure); }
    std::set<ToolTypeId> checked;
    for (const auto& flow : candidate.workflows) {
        for (const auto& node : flow.nodes) {
            const auto* tool = std::get_if<ToolConfiguration>(&node.configuration);
            if (!tool || !checked.insert(tool->type).second) { continue; }
            // Model validation has located every referenced descriptor. The
            // backend's support is specific to each tool registration.
            auto supported = registry.validate(*registry.find_descriptor(tool->type));
            if (auto* failure = std::get_if<Diagnostic>(&supported)) {
                failure->location.solution = candidate.id;
                failure->location.workflow = flow.id;
                failure->location.node = node.id;
                return std::move(*failure);
            }
        }
    }
    return std::monostate{};
}
} // namespace

struct WorkflowSession::Impl {
    Impl(const ToolRegistry& tools, std::shared_ptr<InvocationResourceProvider> provider, WorkflowEngineOptions delivery)
        : registry(tools), resources(std::move(provider)), options(delivery) {}

    Result<ConfigSnapshot> activate(const Solution& candidate, std::shared_ptr<InvocationResourceProvider> provider)
    {
        {
            const std::lock_guard lock(mutex);
            auto begun = begin_operation(SessionOperationKind::Activate);
            if (auto* failure = std::get_if<Diagnostic>(&begun)) { return std::move(*failure); }
        }
        FinishOperation finish{*this};
        auto validated = validate_candidate(candidate, registry);
        if (auto* failure = std::get_if<Diagnostic>(&validated)) { return std::move(*failure); }
        if (!provider) { provider = resources; }
        auto created = WorkflowEngine::create(registry, {}, options);
        if (auto* failure = std::get_if<Diagnostic>(&created)) { return std::move(*failure); }
        std::shared_ptr<WorkflowEngine> replacement = std::get<std::unique_ptr<WorkflowEngine>>(std::move(created));
        const auto version = std::get<ConfigSnapshotId>(RuntimeIdFactory::from_value<ConfigSnapshotId>(1));
        auto captured = ConfigSnapshot::capture(candidate, registry.descriptors(), {replacement->session(), version});
        if (auto* failure = std::get_if<Diagnostic>(&captured)) { return std::move(*failure); }
        const auto snapshot = std::get<ConfigSnapshot>(std::move(captured));
        auto initialized = replacement->publish_shared(snapshot);
        if (auto* failure = std::get_if<Diagnostic>(&initialized)) { return std::move(*failure); }

        {
            const std::lock_guard lock(mutex);
            progress.status = WorkflowSessionStatus::Switching;
        }
        auto drained = drain_engine();
        if (auto* failure = std::get_if<Diagnostic>(&drained)) { return std::move(*failure); }
        std::shared_ptr<WorkflowEngine> retired;
        std::shared_ptr<InvocationResourceProvider> previous;
        auto incoming = provider;
        {
            const std::lock_guard lock(mutex);
            retired = std::exchange(engine, std::move(replacement));
            previous = std::exchange(active_provider, std::move(provider));
            devices = DeviceInstallation::begin();
            last_snapshot = version;
            progress.active = snapshot;
            progress.status = WorkflowSessionStatus::Active;
            round_shutdown = std::stop_source{};
        }
        if (retired) {
            if (const auto failed = device_releases.release(retired->session())) {
                finish.outcome = {DeviceInstallation::ReleaseFailed, failed};
                return *finish.outcome.failure(snapshot);
            }
        }
        if (!finish.install(snapshot, incoming)) { return *finish.outcome.failure(snapshot); }
        return snapshot;
    }

    Result<ConfigSnapshot> publish(const ConfigSnapshot& base, const Solution& draft,
        std::shared_ptr<InvocationResourceProvider> provider)
    {
        auto reserved = begin_publication(base, draft.id, {});
        if (auto* failure = std::get_if<Diagnostic>(&reserved)) { return std::move(*failure); }
        FinishOperation finish{*this};
        auto validated = validate_candidate(draft, registry);
        if (auto* failure = std::get_if<Diagnostic>(&validated)) { return std::move(*failure); }
        auto captured = ConfigSnapshot::capture(draft, registry.descriptors(), std::get<SnapshotIdentity>(reserved));
        if (auto* failure = std::get_if<Diagnostic>(&captured)) { return std::move(*failure); }
        const auto& snapshot = std::get<ConfigSnapshot>(captured);
        std::shared_ptr<InvocationResourceProvider> previous;
        {
            const std::lock_guard lock(mutex);
            auto published = engine->publish_shared(snapshot);
            if (auto* failure = std::get_if<Diagnostic>(&published)) { return std::move(*failure); }
            previous = std::exchange(active_provider, provider);
            devices = DeviceInstallation::begin();
            progress.active = snapshot;
        }
        if (!finish.install(snapshot, provider)) { return *finish.outcome.failure(snapshot); }
        return captured;
    }

    RunSubmission publish_and_submit(const ConfigSnapshot& base, const Solution& draft, const RunArguments& arguments,
        std::shared_ptr<InvocationResourceProvider> provider)
    {
        const auto workflow = std::visit([](const auto& target) { return target.workflow; }, arguments.target);
        auto reserved = begin_publication(base, draft.id, workflow);
        if (auto* failure = std::get_if<Diagnostic>(&reserved)) { return RunRejected{std::move(*failure)}; }
        FinishOperation finish{*this};

        auto captured = ConfigSnapshot::capture(draft, registry.descriptors(), std::get<SnapshotIdentity>(reserved));
        if (auto* failure = std::get_if<Diagnostic>(&captured)) { return RunRejected{std::move(*failure)}; }
        const auto& snapshot = std::get<ConfigSnapshot>(captured);
        auto request = RunRequest::create(snapshot, arguments.target, arguments.inputs, arguments.trigger,
            arguments.correlation, arguments.debug_state, arguments.globals);
        if (auto* failure = std::get_if<Diagnostic>(&request)) { return RunRejected{std::move(*failure)}; }

        // The management reservation protects the engine while validation and
        // provider preflight run without the session lock.
        auto prepared = engine->prepare(std::get<RunRequest>(request), provider);
        if (auto* failure = std::get_if<RunRejected>(&prepared)) { return std::move(*failure); }
        if (const auto* busy = std::get_if<RunBusy>(&prepared)) { return *busy; }

        std::shared_ptr<InvocationResourceProvider> previous;
        auto submitted = [&] {
            const std::lock_guard lock(mutex);
            // Reserve the slot first. An accepted publication must install its
            // device definitions before the worker can start or report busy.
            auto result = engine->admit(std::get<0>(prepared), static_cast<bool>(provider));
            if (std::holds_alternative<RunHandle>(result)) {
                previous = std::exchange(active_provider, provider);
                devices = DeviceInstallation::begin();
                progress.active = snapshot;
            }
            return result;
        }();
        if (const auto* run = std::get_if<RunHandle>(&submitted)) {
            const bool installed = finish.install(snapshot, provider);
            if (provider) { engine->begin_published_run(run->identity(), !installed); }
        }
        return submitted;
    }

    RunSubmission submit(const RunRequest& request, WorkflowId workflow, const AdmissionGate* gate)
    {
        std::shared_ptr<WorkflowEngine> selected;
        std::shared_ptr<InvocationResourceProvider> provider;
        {
            std::unique_lock lock(mutex);
            wait_for_devices(lock);
            if (auto refusal = check_capture(request.snapshot(), workflow)) { return std::move(*refusal); }
            selected = engine;
            provider = active_provider;
        }
        auto prepared = selected->prepare(request, std::move(provider));
        if (auto* failure = std::get_if<RunRejected>(&prepared)) { return std::move(*failure); }
        if (const auto* busy = std::get_if<RunBusy>(&prepared)) { return *busy; }

        const auto& work = std::get<0>(prepared);
        const auto admit = [&]() -> RunSubmission {
            // A source can hold its revocation lock here. A new installation
            // supersedes this capture, so reject it without waiting on devices.
            const std::lock_guard lock(mutex);
            if (auto refusal = check_capture(request.snapshot(), workflow, selected.get())) { return std::move(*refusal); }
            return selected->admit(work);
        };
        if (!gate) { return admit(); }
        {
            const std::lock_guard lock(mutex);
            if (auto refusal = check_capture(request.snapshot(), workflow, selected.get())) { return std::move(*refusal); }
        }
        return guarded_admission(*gate, request.snapshot().solution().id, workflow, admit,
            [&](const char* issue) noexcept { WorkflowEngine::report_gate_failure(*work, issue); });
    }

    Result<SolutionRunReport> run_solution(const ConfigSnapshot& snapshot, std::span<const WorkflowRunInputs> inputs,
        RunTrigger trigger, std::stop_token caller, std::optional<CorrelationId> correlation, SolutionSeriesTiming* timing)
    {
        const auto& solution = snapshot.solution();
        if (!solution.graph) { return error(ErrorCode::InvalidRunRequest, "No explicit solution graph is configured.", solution.id); }
        auto valid = validate_solution_graph(solution);
        if (auto* failure = std::get_if<Diagnostic>(&valid)) { return std::move(*failure); }
        auto wake = std::make_shared<detail::SolutionWake>();
        std::shared_ptr<WorkflowEngine> selected;
        std::shared_ptr<WorkflowEngine::SolutionCapture> pinned;
        std::shared_ptr<InvocationResourceProvider> provider;
        std::stop_token shutdown;
        std::uint64_t sequence;
        {
            std::unique_lock lock(mutex);
            wait_for_devices(lock);
            if (progress.status != WorkflowSessionStatus::Active || !snapshot.same_capture(*progress.active)) {
                return error(ErrorCode::ResultIdentityMismatch, "Solution run requires the current active capture.", solution.id);
            }
            if (auto failure = devices.failure(snapshot)) { return std::move(*failure); }
            if (coordinating == this || engine->on_worker_thread()) {
                return error(ErrorCode::InvalidState, "A solution run cannot wait on its own coordinator or worker.", solution.id);
            }
            if (last_round == std::numeric_limits<std::uint64_t>::max()) {
                return error(ErrorCode::IdentityExhausted, "Solution run identities are exhausted.", solution.id);
            }
            auto capture = engine->pin_solution(snapshot, wake);
            if (auto* failure = std::get_if<Diagnostic>(&capture)) { return std::move(*failure); }
            pinned = std::get<std::shared_ptr<WorkflowEngine::SolutionCapture>>(std::move(capture));
            selected = engine;
            provider = active_provider;
            sequence = ++last_round;
            shutdown = round_shutdown.get_token();
            active_rounds.insert(wake);
        }
        struct ReleaseRound {
            Impl& owner;
            const std::shared_ptr<detail::SolutionWake>& wake;
            const Impl* previous;
            ~ReleaseRound() {
                coordinating = previous;
                const std::lock_guard lock(owner.mutex);
                owner.active_rounds.erase(wake);
                owner.rounds_changed.notify_all();
            }
        } release{*this, wake, std::exchange(coordinating, this)};
        std::stop_source stopping;
        const auto cancel = [&] { stopping.request_stop(); };
        std::stop_callback user_cancel(caller, cancel);
        std::stop_callback session_cancel(shutdown, cancel);
        const auto submit_child = [&](const RunRequest& request) -> std::optional<RunSubmission> {
            if (wake->dispatch_stopped()) { return std::nullopt; }
            auto prepared = selected->prepare(request, provider, pinned);
            const std::lock_guard lock(mutex);
            if (wake->dispatch_stopped()) { return std::nullopt; }
            if (auto* failure = std::get_if<RunRejected>(&prepared)) { return std::move(*failure); }
            if (auto* busy = std::get_if<RunBusy>(&prepared)) { return *busy; }
            if (stopping.stop_requested() || progress.status != WorkflowSessionStatus::Active || engine != selected) {
                return RunRejected{error(ErrorCode::SourceCancelled, "Solution run stopped before child admission.", solution.id)};
            }
            auto admission = selected->admit(std::get<0>(std::move(prepared)));
            if (const auto* refusal = std::get_if<RunRejected>(&admission);
                refusal && refusal->diagnostic.code == ErrorCode::SourceCancelled && wake->dispatch_stopped()) {
                return std::nullopt;
            }
            return admission;
        };
        return detail::coordinate_solution(snapshot, sequence, inputs, std::move(trigger), stopping.get_token(), *wake,
            submit_child, std::move(correlation), timing);
    }

    Result<std::monostate> close()
    {
        {
            const std::lock_guard lock(mutex);
            if (progress.status == WorkflowSessionStatus::Closed) { return std::monostate{}; }
            auto begun = begin_operation(SessionOperationKind::Close);
            if (auto* failure = std::get_if<Diagnostic>(&begun)) { return std::move(*failure); }
            progress.status = WorkflowSessionStatus::Closing;
        }
        const FinishOperation finish{*this};
        auto drained = drain_engine();
        if (auto* failure = std::get_if<Diagnostic>(&drained)) { return std::move(*failure); }
        std::shared_ptr<WorkflowEngine> retired;
        std::shared_ptr<InvocationResourceProvider> previous;
        std::shared_ptr<InvocationResourceProvider> default_provider;
        {
            const std::lock_guard lock(mutex);
            retired = std::move(engine);
            previous = std::move(active_provider);
            default_provider = std::move(resources);
            progress.active.reset();
            progress.status = WorkflowSessionStatus::Closed;
        }
        if (retired) { return release_session_devices(retired->session()); }
        return std::monostate{};
    }

    const ToolRegistry registry;
    std::shared_ptr<InvocationResourceProvider> resources;
    const WorkflowEngineOptions options;
    mutable std::mutex mutex;
    // An accepted capture can be inspected while its device service is installing.
    // Concurrent submitters must not run it against the preceding device rules.
    DeviceInstallation devices;
    std::condition_variable devices_ready;
    void wait_for_devices(std::unique_lock<std::mutex>& lock)
    {
        // The installer cannot wait for itself. Its submission will see
        // Installing under the same lock and receive an InvalidState diagnostic.
        devices_ready.wait(lock, [&] {
            return devices.phase != DeviceInstallation::Installing || devices.installer == std::this_thread::get_id();
        });
    }
    using SenderKey = std::tuple<SnapshotIdentity, WorkflowId, InputId, SchemaId>;
    std::map<SenderKey, std::weak_ptr<TriggerControl>> sdk_senders;
    WorkflowSessionProgress progress;
    std::shared_ptr<InvocationResourceProvider> active_provider;
    std::shared_ptr<WorkflowEngine> engine;
    // A deferred workflow has no engine slot to wake when its switch changes.
    std::set<std::shared_ptr<detail::SolutionWake>> active_rounds;

private:
    detail::SessionDeviceReleases device_releases;

    Result<std::monostate> release_session_devices(SolutionSessionId session)
    {
        const auto failed = device_releases.release(session);
        if (failed) {
            return error(ErrorCode::ExecutionBoundaryFailure,
                "Could not release devices for " + std::to_string(failed) + " session resource provider(s).");
        }
        return std::monostate{};
    }

    struct FinishOperation {
        Impl& owner;
        DeviceInstallation outcome{DeviceInstallation::ActivationFailed};

        bool install(const ConfigSnapshot& snapshot, const std::shared_ptr<InvocationResourceProvider>& provider) noexcept
        {
            try { if (provider) { owner.device_releases.activate(provider, snapshot); } }
            catch (...) { return false; }
            outcome = {DeviceInstallation::Ready};
            return true;
        }

        ~FinishOperation()
        {
            const std::lock_guard lock(owner.mutex);
            auto& current = owner.progress;
            // Only a committed capture changes readiness. Failure while retiring
            // its predecessor also leaves the new capture unavailable for runs.
            if (owner.devices.phase == DeviceInstallation::Installing) { owner.devices = outcome; }
            owner.devices_ready.notify_all();
            current.operation.reset();
            if (current.status == WorkflowSessionStatus::Switching || current.status == WorkflowSessionStatus::Closing) {
                current.status = current.active ? WorkflowSessionStatus::Active : WorkflowSessionStatus::Empty;
            }
        }
    };

    Result<std::monostate> begin_operation(SessionOperationKind kind)
    {
        if (progress.operation) { return error(ErrorCode::InvalidState, "A session management operation is already in progress."); }
        if (kind != SessionOperationKind::Publish && (coordinating == this || (engine && engine->on_worker_thread()))) {
            return error(ErrorCode::InvalidState, "Cannot drain a session from its own coordinator or worker.");
        }
        if (progress.status == WorkflowSessionStatus::Closed) {
            return error(ErrorCode::InvalidState, "The workflow session has been closed.");
        }
        if (last_operation == std::numeric_limits<std::uint64_t>::max()) {
            return error(ErrorCode::IdentityExhausted, "Session management operation identities are exhausted.");
        }
        progress.operation = SessionOperation{{++last_operation}, kind};
        return std::monostate{};
    }

    Result<SnapshotIdentity> begin_publication(const ConfigSnapshot& base, SolutionId solution, std::optional<WorkflowId> workflow)
    {
        const std::lock_guard lock(mutex);
        if (progress.status != WorkflowSessionStatus::Active) {
            return error(ErrorCode::InvalidState, "Publishing requires an active workflow session.", solution, workflow);
        }
        if (!base.same_capture(*progress.active) || solution != base.solution().id) {
            return error(ErrorCode::ResultIdentityMismatch, "The draft does not match the active solution and base capture.",
                solution, workflow);
        }
        auto next = RuntimeIdFactory::next(*last_snapshot);
        if (auto* failure = std::get_if<Diagnostic>(&next)) { return std::move(*failure); }
        auto begun = begin_operation(SessionOperationKind::Publish);
        if (auto* failure = std::get_if<Diagnostic>(&begun)) { return std::move(*failure); }
        // Preflight can see the candidate's identity even when admission fails.
        last_snapshot = std::get<ConfigSnapshotId>(next);
        return SnapshotIdentity{base.identity().session, *last_snapshot};
    }

    std::optional<RunRejected> check_capture(const ConfigSnapshot& snapshot, WorkflowId workflow,
        const WorkflowEngine* selected = nullptr) const
    {
        const auto solution = snapshot.solution().id;
        if (progress.status != WorkflowSessionStatus::Active) {
            return RunRejected{error(ErrorCode::InvalidRunRequest, "Run submission requires an active workflow session.", solution, workflow)};
        }
        if ((selected && selected != engine.get()) || !snapshot.same_capture(*progress.active)) {
            return RunRejected{error(ErrorCode::ResultIdentityMismatch, "Run request does not belong to the active configuration capture.", solution, workflow)};
        }
        if (auto failure = devices.failure(snapshot, workflow)) { return RunRejected{std::move(*failure)}; }
        return std::nullopt;
    }

    Result<std::monostate> drain_engine()
    {
        // Only the reserved management operation can change the engine while
        // the session is Switching or Closing. Waiting never holds this lock.
        round_shutdown.request_stop();
        if (engine) {
            auto drained = engine->close();
            if (auto* failure = std::get_if<Diagnostic>(&drained)) { return std::move(*failure); }
        }
        std::unique_lock lock(mutex);
        rounds_changed.wait(lock, [&] { return active_rounds.empty(); });
        return std::monostate{};
    }

    std::uint64_t last_operation{0};
    inline static thread_local const Impl* coordinating{};
    std::uint64_t last_round{0};
    std::condition_variable rounds_changed;
    std::stop_source round_shutdown;
    std::optional<ConfigSnapshotId> last_snapshot;
};

WorkflowSession::WorkflowSession(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
WorkflowSession::~WorkflowSession() { static_cast<void>(close()); }

core::Result<std::unique_ptr<WorkflowSession>> WorkflowSession::create(const ToolRegistry& registry,
    std::shared_ptr<InvocationResourceProvider> resources, WorkflowEngineOptions options)
{
    try {
        return std::unique_ptr<WorkflowSession>{new WorkflowSession(std::make_unique<Impl>(registry, std::move(resources), options))};
    } catch (...) {
        return error(ErrorCode::ExecutionBoundaryFailure, "Could not create a workflow session.");
    }
}

const ToolRegistry& WorkflowSession::registry() const noexcept { return impl_->registry; }

bool WorkflowSession::workflow_enabled(WorkflowId workflow) const
{
    const std::lock_guard lock(impl_->mutex);
    return impl_->progress.status == WorkflowSessionStatus::Active &&
        impl_->progress.active->workflow_enabled(workflow);
}

Result<std::monostate> WorkflowSession::set_workflow_enabled(const ConfigSnapshot& capture,
    WorkflowId workflow, bool enabled)
{
    const std::lock_guard lock(impl_->mutex);
    if (impl_->progress.status != WorkflowSessionStatus::Active ||
        !capture.same_capture(*impl_->progress.active)) {
        return error(ErrorCode::ResultIdentityMismatch, "流程开关不属于当前生效的方案。", capture.solution().id, workflow);
    }
    if (auto issue = impl_->devices.failure(capture, workflow)) { return *issue; }
    if (impl_->progress.operation || !find_workflow(capture.solution(), workflow)) {
        return error(ErrorCode::InvalidState, "当前方案正在切换或目标流程不存在。", capture.solution().id, workflow);
    }
    if (capture.workflow_enabled(workflow) == enabled) { return std::monostate{}; }
    if (enabled && capture.solution().graph) {
        // Validate only the installed graph, never unpublished editor changes.
        auto check = capture.solution();
        for (auto& flow : check.workflows) {
            flow.enabled = flow.id == workflow || capture.workflow_enabled(flow.id);
        }
        auto result = validate_solution_graph(check);
        if (auto* invalid = std::get_if<Diagnostic>(&result)) { return *invalid; }
    }
    impl_->engine->set_workflow_enabled(capture, workflow, enabled);
    for (const auto& wake : impl_->active_rounds) { wake->signal(); }
    return std::monostate{};
}

core::Result<ConfigSnapshot> WorkflowSession::activate(const Solution& candidate)
{
    return activate(candidate, {});
}

core::Result<ConfigSnapshot> WorkflowSession::activate(const Solution& candidate,
    std::shared_ptr<InvocationResourceProvider> provider)
{
    try { return impl_->activate(candidate, std::move(provider)); }
    catch (...) { return error(ErrorCode::ExecutionBoundaryFailure, "Could not prepare or activate the solution candidate.", candidate.id); }
}

core::Result<ConfigSnapshot> WorkflowSession::publish(const ConfigSnapshot& base, const Solution& draft,
    std::shared_ptr<InvocationResourceProvider> provider)
{
    try { return impl_->publish(base, draft, std::move(provider)); }
    catch (...) { return error(ErrorCode::ExecutionBoundaryFailure, "Could not publish the solution draft.", draft.id); }
}

RunSubmission WorkflowSession::publish_and_submit(const ConfigSnapshot& base, const Solution& draft,
    const RunArguments& run, std::shared_ptr<InvocationResourceProvider> provider)
{
    try { return impl_->publish_and_submit(base, draft, run, std::move(provider)); }
    catch (...) {
        const auto workflow = std::visit([](const auto& target) { return target.workflow; }, run.target);
        return RunRejected{error(ErrorCode::ExecutionBoundaryFailure, "Could not publish the draft for execution.", draft.id, workflow)};
    }
}

WorkflowSessionProgress WorkflowSession::inspect() const
{
    const std::lock_guard lock(impl_->mutex);
    return impl_->progress;
}

core::Result<std::shared_ptr<const core::SharedData>> WorkflowSession::shared_preview() const
{
    const std::lock_guard lock(impl_->mutex);
    if (impl_->progress.status != WorkflowSessionStatus::Active) {
        return error(ErrorCode::InvalidState, "Shared data preview requires an active solution session.");
    }
    return impl_->engine->shared_preview();
}

core::Result<std::shared_ptr<const core::CorrelationJoinAccess>> WorkflowSession::correlation_preview() const
{
    const std::lock_guard lock(impl_->mutex);
    if (impl_->progress.status != WorkflowSessionStatus::Active) {
        return error(ErrorCode::InvalidState, "Correlation preview requires an active solution session.");
    }
    return impl_->engine->correlation_preview();
}

RunSubmission WorkflowSession::submit(const RunRequest& request)
{ return submit_guarded(request, nullptr); }

core::Result<SolutionRunReport> WorkflowSession::run_solution(const ConfigSnapshot& snapshot,
    std::span<const WorkflowRunInputs> inputs, RunTrigger trigger, std::stop_token stop, std::optional<CorrelationId> correlation,
    SolutionSeriesTiming* timing)
{
    try { return impl_->run_solution(snapshot, inputs, std::move(trigger), stop, std::move(correlation), timing); }
    catch (...) { return error(ErrorCode::ExecutionBoundaryFailure, "Solution execution failed unexpectedly.", snapshot.solution().id); }
}

RunSubmission WorkflowSession::submit_guarded(const RunRequest& request, const AdmissionGate* gate)
{
    const auto workflow = std::visit([](const auto& target) { return target.workflow; }, request.target());
    try { return impl_->submit(request, workflow, gate); }
    catch (...) {
        return RunRejected{error(ErrorCode::ExecutionBoundaryFailure, "Session run submission failed.", request.snapshot().solution().id, workflow)};
    }
}

std::optional<CameraFrameAdmission> WorkflowSession::camera_admission(core::SolutionSessionId session,
    std::span<const core::WorkflowId> candidates) const
{
    const std::lock_guard lock(impl_->mutex);
    const auto& progress = impl_->progress;
    if (progress.status != WorkflowSessionStatus::Active || !progress.active ||
        progress.active->identity().session != session) { return {}; }
    return impl_->engine->camera_admission(*progress.active, candidates);
}

RunSubmission WorkflowSession::submit_camera_candidates(const std::vector<RunRequest>& requests, const CameraGate& gate)
{
    const auto& base = requests.front().snapshot();
    const auto flow = std::get<WorkflowTarget>(requests.front().target()).workflow;
    std::shared_ptr<WorkflowEngine> selected;
    std::shared_ptr<InvocationResourceProvider> provider;
    auto check = [&]() -> std::optional<RunRejected> {
        if (impl_->progress.status != WorkflowSessionStatus::Active || (selected && selected != impl_->engine)
            || !base.same_capture(*impl_->progress.active)) {
            return RunRejected{error(ErrorCode::ResultIdentityMismatch, "Camera route snapshot is no longer active.", base.solution().id, flow)};
        }
        if (auto failure = impl_->devices.failure(base, flow)) { return RunRejected{std::move(*failure)}; }
        return {};
    };
    {
        std::unique_lock lock(impl_->mutex);
        impl_->wait_for_devices(lock);
        if (auto refusal = check()) { return *refusal; }
        selected = impl_->engine;
        provider = impl_->active_provider;
    }
    std::vector<std::shared_ptr<WorkflowEngine::PreparedSubmission>> candidates;
    candidates.reserve(requests.size());
    for (const auto& request : requests) {
        auto prepared = selected->prepare_camera(request, provider);
        if (auto* bad = std::get_if<RunRejected>(&prepared)) { return *bad; }
        candidates.push_back(std::get<0>(std::move(prepared)));
    }
    {
        const std::lock_guard lock(impl_->mutex);
        if (auto refusal = check()) { return *refusal; }
    }
    const auto admit = [&](std::span<const std::uint8_t> armed) -> RunSubmission {
        const std::lock_guard lock(impl_->mutex);
        if (auto refusal = check()) { return *refusal; }
        return selected->admit_first_idle(candidates, armed);
    };
    return guarded_admission(gate, base.solution().id, flow, admit, [&](const char* issue) noexcept {
        for (const auto& candidate : candidates) { WorkflowEngine::report_gate_failure(*candidate, issue); }
    });
}

Result<std::monostate> WorkflowSession::register_sdk_sender(const SnapshotIdentity& target,
    WorkflowId workflow, InputId input, SchemaId sender, const std::shared_ptr<TriggerControl>& subscription)
{
    const std::lock_guard lock(impl_->mutex);
    if (impl_->progress.status != WorkflowSessionStatus::Active || !impl_->progress.active
        || impl_->progress.active->identity() != target) {
        return error(ErrorCode::ResultIdentityMismatch, "SDK sender refers to an inactive snapshot.", {}, workflow);
    }
    std::erase_if(impl_->sdk_senders, [&](const auto& item) {
        return std::get<0>(item.first) != target || item.second.expired();
    });
    auto& slot = impl_->sdk_senders[{target, workflow, std::move(input), std::move(sender)}];
    if (const auto active = slot.lock(); active && active->accepting()) {
        return error(ErrorCode::DuplicateIdentity, "SDK sender already has an armed subscription for this input.", {}, workflow);
    }
    slot = subscription;
    return std::monostate{};
}

core::Result<std::shared_ptr<const InvocationResourceProvider>> WorkflowSession::resource_provider(
    const ConfigSnapshot& capture) const
{
    const std::lock_guard lock(impl_->mutex);
    if (impl_->progress.status != WorkflowSessionStatus::Active || !impl_->progress.active
        || !capture.same_capture(*impl_->progress.active)) {
        return error(ErrorCode::ResultIdentityMismatch, "The resource view does not belong to the active capture.", capture.solution().id);
    }
    return std::shared_ptr<const InvocationResourceProvider>{impl_->active_provider};
}

core::Result<RunObservation> WorkflowSession::observe(std::size_t capacity)
{
    const std::lock_guard lock(impl_->mutex);
    if (impl_->progress.status != WorkflowSessionStatus::Active) {
        return error(ErrorCode::InvalidState, "Observation requires an active workflow session.");
    }
    return impl_->engine->observe(capacity);
}

core::Result<std::optional<NodeResult>> WorkflowSession::lookup_result(const RunIdentity& run,
    const InvocationKey& invocation) const
{
    const std::lock_guard lock(impl_->mutex);
    if (impl_->progress.status != WorkflowSessionStatus::Active) {
        return error(ErrorCode::InvalidState, "Session result lookup requires an active workflow session.", {}, run.workflow, invocation.node);
    }
    return impl_->engine->lookup_result(run, invocation);
}

core::Result<std::monostate> WorkflowSession::reset_node_state(const NodeTarget& target)
{
    const std::lock_guard lock(impl_->mutex);
    if (impl_->progress.status != WorkflowSessionStatus::Active) {
        return error(ErrorCode::InvalidState, "Node state reset requires an active workflow session.", {}, target.workflow, target.node);
    }
    return impl_->engine->reset_node_state(target);
}

core::Result<std::monostate> WorkflowSession::reset_node_state(const NodeTarget& target, const ConfigSnapshot& capture,
    const std::function<bool(const std::function<void()>&)>& while_current)
{
    // Match event submission's lock order: source, session, then engine.
    std::optional<core::Result<std::monostate>> result;
    try {
        while_current([&] {
            const std::lock_guard lock(impl_->mutex);
            if (result) { return; }
            if (impl_->progress.status != WorkflowSessionStatus::Active || !impl_->progress.active ||
                !capture.same_capture(*impl_->progress.active)) {
                result = error(ErrorCode::ResourceVersionMismatch, "模块重置请求所属的方案已更换。", {}, target.workflow, target.node);
                return;
            }
            result = impl_->engine->reset_node_state(target);
        });
    } catch (...) {
        if (!result) { return error(ErrorCode::ExecutionBoundaryFailure, "模块重置准入回调异常。", {}, target.workflow, target.node); }
    }
    if (result) { return std::move(*result); }
    return error(ErrorCode::SourceCancelled, "来源设备已停用或重连，已取消模块重置。", {}, target.workflow, target.node);
}

core::Result<std::monostate> WorkflowSession::close()
{
    try { return impl_->close(); }
    catch (...) { return error(ErrorCode::ExecutionBoundaryFailure, "Workflow session close failed."); }
}

} // namespace visionpro::workflow
