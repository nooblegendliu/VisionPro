#pragma once

#include <visionpro/workflow/workflow_session.hpp>

#include <optional>
#include <utility>

namespace visionpro::workflow::detail {

// A failed capture is a document error. Only a valid capture can produce
// a run-input error. Neither step may install resources or publish the draft.
struct SolutionPreflightError {
    core::Diagnostic diagnostic;
    bool capture_failed;
};

inline std::optional<SolutionPreflightError> preflight_solution_inputs(const Solution& draft,
    std::span<const core::ToolDescriptor> tools, SnapshotIdentity identity,
    std::span<const WorkflowRunInputs> inputs, const RunTrigger& trigger)
{
    auto preview = ConfigSnapshot::capture(draft, tools, identity);
    if (auto* failure = std::get_if<core::Diagnostic>(&preview)) {
        return SolutionPreflightError{std::move(*failure), true};
    }
    auto checked = validate_solution_inputs(std::get<ConfigSnapshot>(preview), inputs, trigger);
    if (auto* failure = std::get_if<core::Diagnostic>(&checked)) {
        return SolutionPreflightError{std::move(*failure), false};
    }
    return std::nullopt;
}

} // namespace visionpro::workflow::detail
