#pragma once

#include <visionpro/core/tool_registry.hpp>

namespace visionpro::tools::condition_branch {

inline constexpr std::string_view tool_id = "visionpro.logic.condition_branch";

struct Row {
    core::InputId id;
    std::string name;
    std::variant<core::IntegerRange, core::RealRange> range;
    bool on_ok{true};
    std::optional<core::ControlOutputId> outlet;
};

[[nodiscard]] core::Result<core::ConfigValue> encode_rows(std::span<const Row> rows);
[[nodiscard]] core::Result<std::vector<Row>> decode_rows(const core::ConfigValue& value);
[[nodiscard]] core::Result<core::ConfigValue> encode_outlets(std::span<const core::ControlOutputId> outlets);
[[nodiscard]] core::Result<std::vector<core::ControlOutputId>> decode_outlets(const core::ConfigValue& value);
[[nodiscard]] core::ToolRegistration registration();

} // namespace visionpro::tools::condition_branch
