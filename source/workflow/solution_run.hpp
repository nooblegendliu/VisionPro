#pragma once

#include <visionpro/workflow/workflow_session.hpp>

#include <atomic>
#include <condition_variable>
#include <mutex>

namespace visionpro::workflow::detail {

// A level-triggered wakeup. Child handles retain the actual completion records.
class SolutionWake {
public:
    // A child has stopped on policy. Wake the coordinator but leave other
    // admitted children running until they publish their own terminal state.
    void stop_dispatch()
    {
        dispatch_stopped_.store(true);
        signal();
    }
    [[nodiscard]] bool dispatch_stopped() const { return dispatch_stopped_.load(); }
    void signal()
    {
        const std::lock_guard lock(mutex_);
        ready_ = true;
        changed_.notify_one();
    }
    void wait(std::optional<std::chrono::steady_clock::time_point> deadline)
    {
        std::unique_lock lock(mutex_);
        if (deadline) { changed_.wait_until(lock, *deadline, [&] { return ready_; }); }
        else { changed_.wait(lock, [&] { return ready_; }); }
        ready_ = false;
    }
private:
    std::atomic<bool> dispatch_stopped_{};
    std::mutex mutex_;
    std::condition_variable changed_;
    bool ready_{};
};

// No submission if a policy stop closed this round during resource preparation.
using SubmitChild = std::function<std::optional<RunSubmission>(const RunRequest&)>;
[[nodiscard]] core::Result<SolutionRunReport> coordinate_solution(const ConfigSnapshot& snapshot,
    std::uint64_t sequence, std::span<const WorkflowRunInputs> inputs, RunTrigger trigger, std::stop_token stop,
    SolutionWake& wake, const SubmitChild& submit, std::optional<core::CorrelationId> correlation,
    SolutionSeriesTiming* timing);

} // namespace visionpro::workflow::detail
