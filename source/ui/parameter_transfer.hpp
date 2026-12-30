#pragma once

#include <visionpro/core/tool_registry.hpp>
#include <visionpro/workflow/model.hpp>

namespace visionpro::ui {

// Only transferable values and matching keys survive a copy. No node, input
// subscription or result is retained, even for composite parameter records.
struct ParameterSnapshot {
    template<class T> struct Limits {
        std::optional<T> minimum, maximum;
    };
    struct Condition {
        core::InputId id;
        std::string name;
        std::variant<Limits<std::int64_t>, Limits<double>> limits;
    };
    struct Separators {
        std::string separator, array_separator;
    };
    using Constants = std::vector<core::FixedToolParameter>;
    using Conditions = std::vector<Condition>;

    core::ToolTypeId type;
    std::uint32_t config_version;
    std::optional<core::EnumMemberId> mode;
    std::variant<Constants, Conditions, Separators> values;
};

struct ParameterPaste {
    std::vector<core::FixedToolParameter> changes;
    std::vector<std::string> subscriptions;
};

[[nodiscard]] std::optional<ParameterSnapshot> capture_parameters(
    const workflow::Node& node, const core::ToolRegistry& registry);
// nullopt means no compatible field. An empty change list means equal values.
[[nodiscard]] std::optional<ParameterPaste> plan_parameter_paste(const ParameterSnapshot& snapshot,
    const workflow::Node& target, const core::ToolRegistry& registry);
[[nodiscard]] core::Result<std::monostate> apply_parameter_paste(const ParameterPaste& paste,
    const workflow::Solution& solution, const workflow::Workflow& flow,
    workflow::Node& target, const core::ToolRegistry& registry);

} // namespace visionpro::ui
