#pragma once

#include <visionpro/core/tool_registry.hpp>

namespace visionpro::tools::condition_detection {

inline constexpr std::string_view tool_id = "visionpro.logic.condition_detection";

struct Row {
    core::InputId id;
    std::string name;
    std::string comment;
    std::variant<core::IntegerRange, core::RealRange> range;
};

[[nodiscard]] core::InputId minimum_input(const core::InputId& row);
[[nodiscard]] core::InputId maximum_input(const core::InputId& row);
[[nodiscard]] core::Result<core::ConfigValue> encode_rows(std::span<const Row> rows);
[[nodiscard]] core::Result<std::vector<Row>> decode_rows(const core::ConfigValue& value);
[[nodiscard]] core::Result<std::monostate> validate_rows(std::span<const Row> rows,
    std::span<const core::InputId> bound_inputs = {});
[[nodiscard]] core::ToolRegistration registration();

} // namespace visionpro::tools::condition_detection
