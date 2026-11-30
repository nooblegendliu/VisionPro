#pragma once

#include <visionpro/workflow/model.hpp>

namespace visionpro::workflow {
class InvocationResourceProvider;
struct SourceTrace;
}

namespace visionpro::workflow::detail {

[[nodiscard]] core::Result<std::monostate> validate_selected_resources(const InvocationResourceProvider& provider,
    const Solution& solution, const BindingTarget& target, const core::DataValue& value, std::span<const SourceTrace> sources);

// Pure exact materialization: no lookup, conversion, resource loading or execution.
[[nodiscard]] core::Result<core::DataValue> materialize_config_value(const core::ConfigValue& value);
[[nodiscard]] core::Result<std::monostate> validate_runtime_semantics(
    const core::ValueSemantics& actual, const core::ValueSemantics& expected);
[[nodiscard]] core::Result<std::monostate> validate_runtime_value(const core::DataType& type,
    const core::ValueConstraints& constraints, const core::DataValue& value);
[[nodiscard]] core::Result<std::monostate> validate_global_read_snapshot(const Solution& solution,
    const core::SolutionSessionId& session, std::span<const core::GlobalVariableEntry> globals,
    std::span<const core::GlobalVariableDefinition> locals = {}, const core::InvocationKey* consumer = nullptr);

// Checks actual payload domains and nested references without interpreting ROI geometry.
// Source runtime values must be self-contained. Only configuration expressions whose
// inherited inputs are separately frozen by the resolver may opt into inherited regions.
// Semantics apply to the value/Optional payload, not to unrelated Record/List members.
[[nodiscard]] core::Result<std::monostate> validate_runtime_domain(const core::DataValue& value,
    const Solution& solution, const core::ValueSemantics& semantics,
    const core::ToolDescriptor* tool = nullptr, bool allow_inherited_regions = false);

} // namespace visionpro::workflow::detail
