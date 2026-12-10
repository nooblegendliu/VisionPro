#pragma once

#include <visionpro/workflow/trigger_control.hpp>
#include <stop_token>

namespace visionpro::infrastructure {

class SolutionDevices;

struct CameraSkippedFrames { std::uint64_t first{},last{}; };
struct CameraStreamStatistics {
    std::uint64_t received{}, accepted{}, rejected{}, missing{}, duplicates{}, all_busy{};
    std::size_t batch_target{1}, collecting{}, ready{};
    std::vector<CameraSkippedFrames> skipped_batches{};
    std::size_t buffer_capacity{},buffer_peak{};
    std::uint64_t capacity_hits{}, reached_capacity{};
    std::optional<std::uint64_t> last_full_frame{};
    std::optional<std::uint64_t> last_capacity_frame{};
};

// Production subscriptions borrow an exclusive stream from the solution's
// device service. next and close run on host workers.
class CameraTriggerStream final {
public:
    static core::Result<std::shared_ptr<CameraTriggerStream>> open(const workflow::Solution& solution,
        core::WorkflowId workflow, std::shared_ptr<workflow::TriggerControl> control,
        std::shared_ptr<SolutionDevices> devices);
    [[nodiscard]] static core::Result<std::shared_ptr<CameraTriggerStream>> open_route(const workflow::Solution&,
        core::ResourceId camera, std::shared_ptr<workflow::WorkflowSession> session, std::shared_ptr<SolutionDevices> devices);
    ~CameraTriggerStream();
    core::Result<workflow::TriggerReceipt> next(std::stop_token stop = {});
    void request_stop();
    [[nodiscard]] core::Result<std::monostate> disarm_candidate(core::WorkflowId);
    [[nodiscard]] std::vector<core::WorkflowId> armed_candidates() const;
    [[nodiscard]] core::Result<workflow::RunWaitOutcome> stop_candidates(workflow::TriggerStopMode,
        workflow::TriggerControl::Clock::time_point deadline, std::optional<core::WorkflowId> candidate = {});
    core::Result<std::monostate> close();
    [[nodiscard]] CameraStreamStatistics statistics() const;
private:
    struct Impl;
    explicit CameraTriggerStream(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};

} // namespace visionpro::infrastructure
