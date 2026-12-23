#pragma once

#include <visionpro/workflow/run_handle.hpp>

namespace visionpro::ui {

// Preview resolves a source in the selected call, without dispatching any tool.
[[nodiscard]] std::optional<core::DataValue> condition_source_value(const workflow::RunHandle& run,
    const core::InvocationKey& call, const workflow::BindingSource& source);

// Independent execution receives only the measurements and the subscribed limits.
[[nodiscard]] core::Result<std::vector<workflow::RunInput>> condition_debug_inputs(
    const workflow::Node& node, const std::optional<workflow::RunHandle>& run,
    const std::optional<core::InvocationKey>& call);

} // namespace visionpro::ui
