#pragma once

#include <visionpro/core/tool_registry.hpp>

namespace visionpro::tools::formatting {

inline constexpr std::string_view tool_id = "visionpro.logic.format";
inline constexpr int max_format_extent = 4096; // Maximum user-specified width or precision.
enum class Scalar { Integer, Real, String };
enum class Terminator { None, CR, LF, CRLF };

struct FormatSpec {
    char conversion{'s'};
    int width{};
    std::optional<int> precision;
};
struct Rule {
    core::InputId id;
    Scalar type{Scalar::String};
    bool list{};
    bool optional{}; // The source's own Optional, inside the branch-availability wrapper.
    std::optional<core::ConfigValue> constant; // Otherwise bind the scalar/list input identified by id.
    FormatSpec format;
    std::string selection{"*"};
    std::string array_separator{","};
    std::optional<std::string> string_split;
};
struct Group {
    core::SchemaId id;
    std::string name;
    std::vector<Rule> rules;
};
struct Configuration {
    std::vector<Group> groups;
    bool format_combine{false};
    bool zero_fill{true};
    std::string group_separator;
    Terminator terminator{Terminator::None};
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

[[nodiscard]] core::Result<FormatSpec> parse_spec(std::string_view text);
[[nodiscard]] std::string spec_text(const FormatSpec& spec);
[[nodiscard]] core::DataType source_type(const Rule& rule);
[[nodiscard]] core::ConfigValue terminator_value(Terminator ending);
[[nodiscard]] core::Result<Terminator> decode_terminator(const core::ConfigValue& value);
[[nodiscard]] core::Result<core::ConfigValue> encode_groups(std::span<const Group> groups);
[[nodiscard]] core::Result<std::vector<Group>> decode_groups(const core::ConfigValue& value);
[[nodiscard]] core::Result<FormatProgram> compile_format(const Configuration& config);
[[nodiscard]] core::Result<std::string> render_format(const FormatProgram& program, std::span<const core::FixedToolInput> inputs);
[[nodiscard]] core::ToolRegistration registration();

} // namespace visionpro::tools::formatting
