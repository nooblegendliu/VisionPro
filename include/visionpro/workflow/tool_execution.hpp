#pragma once

#include <visionpro/core/tool_execution.hpp>
#include <visionpro/workflow/resolver.hpp>
#include <functional>

namespace visionpro::workflow {

class ExecutionPlan;
namespace detail { class SessionDeviceReleases; }

struct TargetResolution { BindingTarget target; BindingResolution resolution; };
struct PreparedInvocation {
    ConfigSnapshot snapshot;
    core::InvocationContext context;
    std::vector<TargetResolution> bindings;
};
struct PendingInvocation { std::vector<TargetResolution> bindings; };
struct WaitingForAccess { std::vector<TargetResolution> bindings; };
struct UnavailableInvocation { std::vector<TargetResolution> bindings; };
struct InvocationFailure {
    core::Diagnostic diagnostic;
    std::vector<TargetResolution> bindings;
};
using InvocationPreparation = std::variant<PreparedInvocation, PendingInvocation,
    UnavailableInvocation, InvocationFailure, WaitingForAccess>;

// Called at physical slot transitions under the scheduler lock. Implementations
// may enqueue a notification, but must not do I/O or call back into the engine.
class WorkflowActivitySink {
public:
    virtual ~WorkflowActivitySink() = default;
    virtual void node_judgement(const RunIdentity&,core::NodeId,Judgement) noexcept {}
    virtual void workflow_state(core::SolutionSessionId session, core::WorkflowId workflow, bool busy) noexcept = 0;
};

class InvocationResourceProvider {
public:
    virtual ~InvocationResourceProvider() = default;
    // Called on session publication or the first standalone admission, outside
    // the scheduler lock and before work starts. A later standalone admission
    // retries if activation threw.
    virtual void activate_devices(const ConfigSnapshot&) {}
    // The owning session releases its devices after draining work. A standalone
    // engine releases once if activation was attempted, even if it threw.
    virtual void release_devices(core::SolutionSessionId) {}
    [[nodiscard]] virtual std::shared_ptr<WorkflowActivitySink> activity_sink() const noexcept { return {}; }
    // Concurrent runs may share a provider. Exclusive slots are arbitrated by
    // resource identity before acquire; accesses to other resources may overlap.
    // Resource kinds available to the execution planner.
    [[nodiscard]] virtual std::span<const core::ResourceKind> kinds() const noexcept = 0;
    // A solution-wide package writer supersedes the node's configured output directories.
    [[nodiscard]] virtual std::shared_ptr<core::ImageArchiveWriter> image_archive_writer() const { return {}; }
    // Ordinary image storage also serves FTP-only nodes without a bound local directory.
    [[nodiscard]] virtual std::shared_ptr<core::ImageArchiveWriter> image_storage_writer() const { return {}; }
    // Read-only checks for the selected execution scope, before admission.
    [[nodiscard]] virtual core::Result<std::monostate> preflight(const ExecutionPlan&) const
    { return std::monostate{}; }
    // Check resources inside the actual value when a binding uses a runtime index.
    [[nodiscard]] virtual core::Result<std::monostate> validate_selected_value(const Solution&, const core::DataValue&) const
    { return std::monostate{}; }
    // Called once per configured slot after all bindings resolve.
    [[nodiscard]] virtual core::Result<std::shared_ptr<const core::ResourceLease>> acquire(
        const core::ToolExecutionConfiguration& configuration, const core::ToolResourceBinding& binding) = 0;
private:
    friend class detail::SessionDeviceReleases;
    // Providers that share an independently owned device service register that
    // service instead of retaining a complete file catalog for every publication.
    virtual bool track_device_owner(detail::SessionDeviceReleases&) const { return false; }
};

// Snapshot-to-core projection only. It owns the workflow snapshot, but creates no
// instance, reserves no run identity and never starts or schedules an operation.
class PreparedTool final {
public:
    [[nodiscard]] static core::Result<PreparedTool> create(const ConfigSnapshot& snapshot,
        core::WorkflowId workflow, core::NodeId node);
    [[nodiscard]] const ConfigSnapshot& snapshot() const noexcept { return snapshot_; }
    [[nodiscard]] const core::ToolExecutionConfiguration& configuration() const noexcept { return configuration_; }
    // Resolve data first. Leases are required/checked only when all targets are
    // ready, so waiting for producers never requires acquiring device access.
    // The empty root takes public inputs from the fixed request. A loop-body
    // tool receives its current iteration inputs and ancestor scope chain.
    [[nodiscard]] InvocationPreparation prepare(const ResolutionContext& context, core::AttemptId attempt,
        const ResultStore& results, std::span<const core::InvocationResourceLease> leases = {}) const;
    [[nodiscard]] InvocationPreparation prepare(const ResolutionContext& context, core::AttemptId attempt,
        const ResultStore& results, InvocationResourceProvider& provider) const;
    // Called after bindings resolve and before acquiring leases. A false
    // reservation parks the call without invoking the resource provider.
    [[nodiscard]] InvocationPreparation prepare_when_available(const ResolutionContext& context, core::AttemptId attempt,
        const ResultStore& results, InvocationResourceProvider* provider, const std::function<bool()>& reserve) const;
    // The engine retains the resolved values, but never a previous attempt's resource or state lease.
    [[nodiscard]] core::Result<PreparedInvocation> prepare_retry(core::InvocationContextData fixed,
        InvocationResourceProvider* provider) const;
private:
    friend class ExecutionPlan;
    [[nodiscard]] static core::Result<PreparedTool> create(BindingResolver resolver,
        core::WorkflowId workflow, core::NodeId node);
    [[nodiscard]] InvocationPreparation prepare(const ResolutionContext& context, core::AttemptId attempt,
        const ResultStore& results, std::span<const core::InvocationResourceLease> leases,
        InvocationResourceProvider* provider, const std::function<bool()>& reserve = {}) const;
    PreparedTool(ConfigSnapshot snapshot, BindingResolver resolver, core::ToolExecutionConfiguration configuration)
        : snapshot_(std::move(snapshot)), resolver_(std::move(resolver)), configuration_(std::move(configuration)) {}
    ConfigSnapshot snapshot_;
    BindingResolver resolver_;
    core::ToolExecutionConfiguration configuration_;
};

// Converts one matching tool completion, checking the snapshot's output contract.
// It does not commit the returned record or arbitrate retries/cancellation.
[[nodiscard]] core::Result<NodeResult> checked_node_result(const PreparedInvocation& invocation,
    const core::ToolCompletion& completion);

} // namespace visionpro::workflow
