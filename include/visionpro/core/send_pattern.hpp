#pragma once
#include <visionpro/core/value.hpp>
#include <functional>

namespace visionpro::core {
struct SendField {
    InputId id;
    DataType type;
    int precision{};
};
struct SendPattern {
    std::vector<SendField> fields;
    std::vector<std::variant<std::string, std::size_t>> parts;
};
[[nodiscard]] Result<std::string> render_send_pattern(const SendPattern& pattern,
    const std::function<const DataValue*(const InputId&)>& lookup);
[[nodiscard]] Result<SendPattern> parse_send_pattern(std::string_view text, bool plc);
}
