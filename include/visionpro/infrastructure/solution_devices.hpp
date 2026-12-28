#pragma once

#include <visionpro/infrastructure/camera.hpp>
#include <visionpro/infrastructure/communication.hpp>
#include <visionpro/infrastructure/communication_output.hpp>
#include <visionpro/workflow/snapshot.hpp>

namespace visionpro::workflow { class WorkflowActivitySink; }

namespace visionpro::infrastructure {

class CommunicationEventStream;
[[nodiscard]] bool same_camera_capture_config(const core::ResourceDefinition&,const core::ResourceDefinition&);

enum class DevicePhase { Offline, Disabled, Connecting, Connected, Reconnecting, Unpublished, InitializationFailed };
struct DeviceStatus {
    DevicePhase phase{DevicePhase::Offline};
    std::size_t retries{};
    std::optional<core::Diagnostic> error{};
    std::optional<CommunicationTransportKind> transport{};
    std::size_t peers{};
    std::optional<CameraLoadProgress> camera_loading{};
    std::uint64_t camera_generation{};
    bool acquisition_enabled{}, manual_acquisition{};
};

// Prepared on a worker. Dropping an uncommitted transaction preserves the original
// catalog and leaves the setup sessions with the caller for further editing.
class CameraSetupCommit final {
public:
    ~CameraSetupCommit();
    CameraSetupCommit(const CameraSetupCommit&) = delete;
    CameraSetupCommit& operator=(const CameraSetupCommit&) = delete;
    void commit(); // Synchronous ownership transfer only, after the draft edit succeeds.
    [[nodiscard]] core::Result<std::monostate> cleanup(); // Worker only, reports retirement errors.
private:
    friend class SolutionDevices;
    struct State;
    explicit CameraSetupCommit(std::unique_ptr<State>);
    std::unique_ptr<State> state_;
};

// One owner per document. Setup is separate from the published execution catalog.
class SolutionDevices final {
public:
    explicit SolutionDevices(std::stop_token document_lifetime = {});
    ~SolutionDevices();
    void activate(workflow::SnapshotIdentity identity, std::span<const core::ResourceDefinition> definitions,
        const std::vector<workflow::CommunicationSignalRule>& rules = {}, std::stop_token lifetime = {},
        const std::filesystem::path& solution_directory = {});
    void solution_loaded(workflow::SnapshotIdentity identity);
    [[nodiscard]] std::shared_ptr<workflow::WorkflowActivitySink> activity_sink() const noexcept;
    [[nodiscard]] CommunicationOutputStatus output_status() const;
    void release(core::SolutionSessionId session);
    void close();
    // Blocking device I/O. Invoke on a worker and cancel pending opens via stop.
    [[nodiscard]] core::Result<std::shared_ptr<CameraSetupSession>> begin_camera_setup(
        const core::ResourceDefinition& definition, const std::filesystem::path& directory,
        std::uint64_t document_generation, std::stop_token stop = {}, bool borrow_only = false);
    [[nodiscard]] core::Result<std::monostate> commit_camera_setup(
        const std::shared_ptr<CameraSetupSession>& setup, std::uint64_t document_generation);
    [[nodiscard]] core::Result<std::shared_ptr<CameraSetupCommit>> prepare_camera_setups(
        std::span<const std::shared_ptr<CameraSetupSession>> sessions,
        std::span<const core::ResourceDefinition> definitions, std::uint64_t document_generation);
    [[nodiscard]] core::Result<std::monostate> reconcile_camera_setups(
        std::span<const core::ResourceDefinition> definitions, std::uint64_t document_generation,
        const std::filesystem::path& directory = {}, bool include_pending = true, std::stop_token superseded = {});
    [[nodiscard]] core::Result<std::shared_ptr<CameraLease>> camera(const core::ResourceDefinition& resource,
        std::optional<workflow::SnapshotIdentity> identity = {});
    [[nodiscard]] core::Result<std::shared_ptr<CameraLease>> camera_stream(const core::ResourceDefinition& resource,
        std::optional<workflow::SnapshotIdentity> active = {});
    [[nodiscard]] core::Result<std::shared_ptr<CameraDebugSession>> camera_debug(const core::ResourceDefinition& resource);
    [[nodiscard]] std::optional<CameraCapabilities> camera_capabilities(const core::ResourceDefinition& resource) const;
    [[nodiscard]] core::Result<std::shared_ptr<const CommunicationLease>> communication(const core::ResourceDefinition& resource,
        std::optional<workflow::SnapshotIdentity> identity = {});
    // accepted distinguishes a valid change of intent from a stale definition,
    // including when the requested physical connection subsequently fails.
    [[nodiscard]] core::Result<std::monostate> connect(const core::ResourceDefinition& resource, bool* accepted = nullptr);
    [[nodiscard]] core::Result<std::monostate> disconnect(const core::ResourceDefinition& resource, bool* accepted = nullptr,
        bool require_idle = false);
    [[nodiscard]] core::Result<std::monostate> stop_camera_acquisition(const core::ResourceDefinition& resource);
    [[nodiscard]] bool matches_running_settings(const core::ResourceDefinition& draft) const;
    [[nodiscard]] DeviceStatus status(const core::ResourceDefinition& resource) const;
    [[nodiscard]] std::vector<PlcPollStatus> poll_status(const core::ResourceDefinition& resource) const;
    [[nodiscard]] std::optional<NamedSendRecord> named_send_result(core::ResourceId device, core::SendDefinitionId, bool clear=false) const;
    [[nodiscard]] core::Result<std::shared_ptr<CommunicationEventStream>> arm_events(
        const core::ResourceDefinition& resource, workflow::SnapshotIdentity active);
private:
    friend class CameraSetupCommit;
    [[nodiscard]] core::Result<std::shared_ptr<CameraSetupCommit>> stage_camera_setups(
        std::span<const std::shared_ptr<CameraSetupSession>>, std::span<const core::ResourceDefinition>,
        std::uint64_t document_generation, bool complete_catalog);
    struct Impl;
    std::shared_ptr<Impl> impl_;
};

} // namespace visionpro::infrastructure
