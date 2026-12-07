#include "communication_worker.hpp"

#include <algorithm>
#include <chrono>
#include <thread>

namespace visionpro::tools {
namespace {
using namespace core;
using Clock = std::chrono::steady_clock;

class CommunicationControl final : public InvocationControl {
public:
    void request_cancel() override { stop.request_stop(); }
    std::stop_source stop;
};

void run_operation(CommunicationOperation operation, std::shared_ptr<const InvocationContext> context, InvocationCompletion completion,
    std::stop_token stop)
{
    const auto& call = context->data();
    ToolCompletion result{call.identity, ToolCompletionStatus::Succeeded, ToolJudgement::NotEvaluated, {}, {}};
    const auto started = Clock::now();
    const bool has_effect = call.configuration.data().tool.execution.effects == ToolEffects::External;
    try {
        auto output = operation(call, stop, result);
        if (auto* failure = std::get_if<Diagnostic>(&output)) {
            if (has_effect) { failure->operation_key = operation_key(call.identity); }
            const bool cancelled = failure->code == ErrorCode::SourceCancelled
                || (failure->code == ErrorCode::ExternalEffectUnknown && stop.stop_requested());
            result.status = failure->code == ErrorCode::SourceTimedOut ? ToolCompletionStatus::TimedOut
                : cancelled ? ToolCompletionStatus::Cancelled : ToolCompletionStatus::Failed;
            result.diagnostics.push_back(std::move(*failure));
            result.outputs.clear();
        }
    } catch (...) {
        result.status = ToolCompletionStatus::Failed;
        result.outputs.clear();
        if (!has_effect) {
            result.diagnostics = {{ErrorCode::ExecutionBoundaryFailure, Severity::Error, {}, "Communication worker failed during the read."}};
        } else {
            result.diagnostics = {{ErrorCode::ExternalEffectUnknown, Severity::Error, {},
                "Communication worker failed before it could report the outcome.", {}, operation_key(call.identity)}};
        }
    }
    if (!result.elapsed) { result.elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - started); }
    context.reset();
    if (auto accepted = completion.complete(result); auto* failure = std::get_if<Diagnostic>(&accepted)) {
        result.status = ToolCompletionStatus::Failed;
        result.outputs.clear();
        result.timings.clear();
        std::erase_if(result.diagnostics, [](const Diagnostic& d) { return !is_valid_diagnostic(d); });
        result.diagnostics.push_back(std::move(*failure));
        static_cast<void>(completion.complete(result));
    }
    static_cast<void>(completion.mark_exited());
}

} // namespace

Result<InvocationStart> start_communication_worker(std::shared_ptr<const InvocationContext> context,
    InvocationCompletion completion, CommunicationOperation operation)
{
    auto control = std::make_shared<CommunicationControl>();
    auto registered = completion.register_control(control);
    if (auto* failure = std::get_if<Diagnostic>(&registered)) { return std::move(*failure); }
    try {
        std::jthread worker(run_operation, std::move(operation), context, completion, control->stop.get_token());
        try { worker.detach(); } catch (...) { control->request_cancel(); }
    } catch (...) {
        ToolCompletion failed{context->data().identity, ToolCompletionStatus::Failed, ToolJudgement::NotEvaluated, {},
            {{ErrorCode::ExecutionBoundaryFailure, Severity::Error, {}, "Could not start the communication worker."}}};
        static_cast<void>(completion.complete(failed));
        static_cast<void>(completion.mark_exited());
    }
    return InvocationStart{AsynchronousInvocation{std::move(control)}};
}
} // namespace visionpro::tools
