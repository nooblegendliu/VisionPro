#pragma once

#include <visionpro/infrastructure/solution_devices.hpp>
#include <visionpro/workflow/workflow_session.hpp>

namespace visionpro::infrastructure {

struct CommunicationSolutionSwitch {
    std::string path;
    std::function<bool()> current;
};

struct CommunicationAutomationStatus {
    bool listening{};
    std::uint64_t received{}, matches{}, accepted{}, replies{}, omitted_history{};
    std::optional<core::Diagnostic> last_error{};
};

struct EventObservation {
    CommunicationEvent event;
    std::vector<core::DataFieldValue> fields;
    std::vector<std::optional<bool>> comparisons; // An empty item means no condition on this field.
    bool matched;
    std::string diagnostic;
};

// Explicitly armed against a published solution. One sequential consumer per device.
class CommunicationAutomation final {
public:
    // Validate the requested listener without publishing a solution or touching its devices.
    [[nodiscard]] static core::Result<std::monostate> validate_rules(const workflow::Solution& solution);
    [[nodiscard]] static core::Result<std::shared_ptr<CommunicationAutomation>> start(
        std::shared_ptr<workflow::WorkflowSession> session, std::shared_ptr<SolutionDevices> devices,
        const workflow::ConfigSnapshot& snapshot, std::stop_token lifetime = {});
    ~CommunicationAutomation();
    CommunicationAutomation(const CommunicationAutomation&) = delete;
    CommunicationAutomation& operator=(const CommunicationAutomation&) = delete;
    // Admission is sealed immediately. Destruction joins the workers off the GUI thread.
    void request_stop();
    [[nodiscard]] CommunicationAutomationStatus status() const;
    [[nodiscard]] std::optional<EventObservation> observation(core::CommunicationEventId) const;
    void clear_observation(core::CommunicationEventId);
    [[nodiscard]] std::vector<workflow::RunHandle> take_runs();
    [[nodiscard]] std::optional<CommunicationSolutionSwitch> take_solution_switch();
private:
    struct Impl;
    explicit CommunicationAutomation(std::unique_ptr<Impl>);
    std::unique_ptr<Impl> impl_;
};
}
