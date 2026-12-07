#pragma once

#include <visionpro/core/tool_execution.hpp>

#include <functional>
#include <stop_token>

namespace visionpro::tools {

using CommunicationOperation = std::function<core::Result<std::monostate>(
    const core::InvocationContextData&, std::stop_token, core::ToolCompletion&)>;
// Registers cooperative cancellation before starting the operation, and reports its physical exit.
[[nodiscard]] core::Result<core::InvocationStart> start_communication_worker(
    std::shared_ptr<const core::InvocationContext> context, core::InvocationCompletion completion,
    CommunicationOperation operation);
} // namespace visionpro::tools
