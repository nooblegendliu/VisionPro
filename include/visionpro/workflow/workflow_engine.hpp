#pragma once

#include <visionpro/core/tool_registry.hpp>
#include <visionpro/workflow/run_handle.hpp>
#include <visionpro/workflow/run_observation.hpp>

#include <cstddef>
#include <memory>
#include <variant>

namespace visionpro::workflow {
namespace detail { class SolutionWake; }

class InvocationResourceProvider;

// A camera frame retains the enable generation of each route member. Only
// the arrival check uses the idle bits. Dispatch rechecks the scheduler.
struct CameraFrameAdmission {
    SnapshotIdentity snapshot;
    std::vector<std::uint64_t> generations;
    std::vector<std::uint8_t> idle;
};

struct WorkflowEngineOptions {
    // Count of quiescent runs indexed by the session. Zero keeps only active
    // runs in the index. RunHandles and records own their data independently.
    std::size_t completed_run_limit{16};
};

// Session-local submitter for acyclic workflows and independent tool calls.
// Each workflow has bounded admission. Independent slots can progress in parallel
// and remain occupied through physical cleanup.
class WorkflowEngine final : public RunSubmitter {
public:
    [[nodiscard]] static core::Result<std::unique_ptr<WorkflowEngine>> create(const core::ToolRegistry& registry,
        std::shared_ptr<InvocationResourceProvider> resources = {}, WorkflowEngineOptions options = {});
    // Drains accepted work and joins the worker. RunHandles retain their records.
    ~WorkflowEngine() override;
    WorkflowEngine(const WorkflowEngine&) = delete;
    WorkflowEngine& operator=(const WorkflowEngine&) = delete;
    [[nodiscard]] core::SolutionSessionId session() const noexcept;
    [[nodiscard]] RunSubmission submit(const RunRequest& request) override;
    // Restore the initialized session state's configured value while the
    // workflow is idle. The state definition must allow explicit reset.
    [[nodiscard]] core::Result<std::monostate> reset_node_state(const NodeTarget& target);
    // Looks up an exact active or retained run. Evicted run IDs report ResultRetired.
    [[nodiscard]] core::Result<std::optional<NodeResult>> lookup_result(
        const RunIdentity& run, const core::InvocationKey& invocation) const;
    [[nodiscard]] core::Result<RunObservation> observe(std::size_t capacity = 32);
    // Control-plane operation. Stops admission and observations, drains
    // accepted calls through physical exit, and releases session-owned state.
    [[nodiscard]] core::Result<std::monostate> close();
private:
    friend class WorkflowSession;
    void set_workflow_enabled(const ConfigSnapshot& capture, core::WorkflowId workflow, bool enabled);
    [[nodiscard]] bool on_worker_thread() const noexcept;
    struct SolutionCapture;
    [[nodiscard]] core::Result<std::shared_ptr<SolutionCapture>> pin_solution(const ConfigSnapshot& capture,
        std::shared_ptr<detail::SolutionWake> wake);
    [[nodiscard]] core::Result<std::monostate> publish_shared(const ConfigSnapshot& capture);
    [[nodiscard]] core::Result<std::shared_ptr<const core::SharedData>> shared_preview() const;
    [[nodiscard]] core::Result<std::shared_ptr<const core::CorrelationJoinAccess>> correlation_preview() const;
    struct PreparedSubmission;
    using Preparation = std::variant<std::shared_ptr<PreparedSubmission>, RunRejected, RunBusy>;
    // Preparation runs with an explicit provider (which can be null) and
    // reserves no slot. Admission consumes one preparation after rechecking
    // the slot, without calling back into the provider.
    [[nodiscard]] Preparation prepare(const RunRequest& request,
        std::shared_ptr<InvocationResourceProvider> provider, std::shared_ptr<SolutionCapture> pinned = {});
    [[nodiscard]] RunSubmission admit(std::shared_ptr<PreparedSubmission> prepared, bool await_publication = false);
    [[nodiscard]] Preparation prepare_camera(const RunRequest& request, std::shared_ptr<InvocationResourceProvider> provider);
    [[nodiscard]] CameraFrameAdmission camera_admission(const ConfigSnapshot& capture,
        std::span<const core::WorkflowId> candidates) const;
    [[nodiscard]] RunSubmission admit_first_idle(const std::vector<std::shared_ptr<PreparedSubmission>>& prepared,
        std::span<const std::uint8_t> armed);
    static void report_gate_failure(const PreparedSubmission& prepared, const char* message) noexcept;
    void begin_published_run(const RunIdentity& run, bool activation_failed);

    struct Impl;
    explicit WorkflowEngine(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

} // namespace visionpro::workflow
