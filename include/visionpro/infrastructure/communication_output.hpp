#pragma once

#include <visionpro/infrastructure/communication.hpp>
#include <visionpro/workflow/communication_signal.hpp>
#include <visionpro/workflow/snapshot.hpp>
#include <map>

namespace visionpro::infrastructure {
struct CommunicationOutputStatus {
    std::uint64_t sent{}, failed{}, skipped{};
    std::optional<core::Diagnostic> last_error{};
};

class CommunicationOutput final {
public:
    using Targets = std::map<core::ResourceId, std::shared_ptr<const CommunicationLease>>;
    CommunicationOutput();
    ~CommunicationOutput();
    void publish(workflow::SnapshotIdentity, const std::vector<workflow::CommunicationSignalRule>&, const Targets&,
        std::stop_token lifetime = {}, std::span<const core::ResourceDefinition> resources = {});
    void solution_loaded(workflow::SnapshotIdentity);
    void workflow_state(core::SolutionSessionId, core::WorkflowId, bool busy);
    void camera_state(core::SolutionSessionId, core::ResourceId, bool connected);
    void cancel(core::SolutionSessionId) noexcept;
    void clear();
    [[nodiscard]] CommunicationOutputStatus status() const;
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
}
