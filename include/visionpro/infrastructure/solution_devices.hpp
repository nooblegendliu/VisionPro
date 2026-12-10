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
};

// One owner per running solution. Catalog preparation is offline; publication and
// explicit operator commands are the only management operations with side effects.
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
    [[nodiscard]] core::Result<std::monostate> disconnect(const core::ResourceDefinition& resource, bool* accepted = nullptr);
    [[nodiscard]] bool matches_running_settings(const core::ResourceDefinition& draft) const;
    [[nodiscard]] DeviceStatus status(const core::ResourceDefinition& resource) const;
    [[nodiscard]] std::vector<PlcPollStatus> poll_status(const core::ResourceDefinition& resource) const;
    [[nodiscard]] std::optional<NamedSendRecord> named_send_result(core::ResourceId device, core::SendDefinitionId, bool clear=false) const;
    [[nodiscard]] core::Result<std::shared_ptr<CommunicationEventStream>> arm_events(
        const core::ResourceDefinition& resource, workflow::SnapshotIdentity active);
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace visionpro::infrastructure
