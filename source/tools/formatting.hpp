#pragma once

#include <visionpro/core/tool_registry.hpp>

namespace visionpro::tools::formatting {

inline constexpr std::string_view tool_id = "visionpro.logic.format";
inline constexpr int version = 2;
enum class Scalar { Integer, Real, String };
enum class Terminator { None, CR, LF, CRLF };

struct Subscription {
    core::InputId id;
    Scalar type{Scalar::String};
    bool list{};
    bool optional{};
    std::string format;
    std::uint32_t index{}; // Only used outside array groups.
    bool operator==(const Subscription&) const = default;
};
using Item = std::variant<std::string, Subscription>;
using Index = std::variant<std::monostate, std::uint32_t, core::InputId>; // All, fixed or subscribed.
struct Array {
    std::vector<Item> items;
    std::string separator{";"};
    Index index;
    bool operator==(const Array&) const = default;
};
using Part = std::variant<std::string, Subscription, Array>;
struct Row {
    std::vector<Part> parts;
    Terminator end{Terminator::None};
    bool operator==(const Row&) const = default;
};
struct Configuration {
    std::vector<Row> rows;
    std::string separator{";"};
    std::string array_separator{"()"};
    bool operator==(const Configuration&) const = default;
};

class FormatProgram {
public:
    struct Data;
private:
    explicit FormatProgram(std::shared_ptr<const Data> data) : data_(std::move(data)) {}
    std::shared_ptr<const Data> data_;
    friend core::Result<FormatProgram> compile_format(const Configuration&);
    friend core::Result<std::string> render_format(const FormatProgram&, std::span<const core::FixedToolInput>);
};

[[nodiscard]] core::DataType source_type(const Subscription& sub);
[[nodiscard]] std::optional<Scalar> scalar_type(const core::DataType& type);
[[nodiscard]] std::string default_format(Scalar type);
[[nodiscard]] bool valid_format(Scalar type, std::string_view format);
[[nodiscard]] core::Result<core::ConfigValue> encode(const Configuration& config);
[[nodiscard]] core::Result<Configuration> decode(const core::ConfigValue& value);
[[nodiscard]] core::Result<FormatProgram> compile_format(const Configuration& config);
[[nodiscard]] core::Result<std::string> render_format(const FormatProgram& program, std::span<const core::FixedToolInput> inputs);
[[nodiscard]] core::ToolRegistration registration();

} // namespace visionpro::tools::formatting
