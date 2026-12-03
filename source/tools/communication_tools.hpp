#pragma once

#include <visionpro/core/tool_registry.hpp>
#include <functional>
#include <stop_token>

namespace visionpro::tools {
[[nodiscard]] std::vector<core::ToolRegistration> communication_registrations();

// Keeps the invocation and its leases alive through cancellation and physical exit.
using CommunicationOperation = std::function<core::Result<std::monostate>(
    const core::InvocationContextData&, std::stop_token, core::ToolCompletion&)>;
[[nodiscard]] core::Result<core::InvocationStart> start_communication_worker(
    std::shared_ptr<const core::InvocationContext> context, core::InvocationCompletion completion,
    CommunicationOperation operation);
}
