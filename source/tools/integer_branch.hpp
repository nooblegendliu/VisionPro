#pragma once

#include <visionpro/core/tool_registry.hpp>

namespace visionpro::tools::integer_branch {

inline constexpr std::string_view tool_id = "visionpro.logic.branch";
enum class Mode { Value, Bit };
struct Route {
    core::ControlOutputId id;
    std::string name;
    std::int64_t value;
    bool configured{true};
    bool operator==(const Route&) const = default;
};

[[nodiscard]] core::ConfigValue mode_value(Mode mode);
[[nodiscard]] core::Result<Mode> decode_mode(const core::ConfigValue& value);
[[nodiscard]] core::Result<core::ConfigValue> encode_routes(std::span<const Route> routes);
[[nodiscard]] core::Result<std::vector<Route>> decode_routes(const core::ConfigValue& value);
[[nodiscard]] core::ToolRegistration registration();

} // namespace visionpro::tools::integer_branch
