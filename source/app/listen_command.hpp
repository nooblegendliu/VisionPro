#pragma once

#include <visionpro/infrastructure/solution_file.hpp>

#include <chrono>

namespace visionpro::app {

// Takes over a published document and closes the session when listening ends.
[[nodiscard]] int listen_for_events(const std::shared_ptr<workflow::WorkflowSession>& session,
    std::shared_ptr<infrastructure::SolutionDevices> devices, infrastructure::SolutionDocument active,
    workflow::ConfigSnapshot capture, const core::ToolRegistry& registry, std::chrono::milliseconds duration);

} // namespace visionpro::app
