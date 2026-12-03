#include "formatting_model.hpp"

#include <visionpro/core/text.hpp>
#include <algorithm>
#include <charconv>
#include <limits>
#include <map>
#include <set>

namespace visionpro::tools::formatting {
using namespace core;
using detail::issue;
namespace {
Diagnostic invalid(std::string message)
{ return issue(ErrorCode::ConstraintViolation, std::move(message)); }

template<class T> std::optional<T> natural(std::string_view digits)
{
    if (digits.empty() || digits.front() < '0' || digits.front() > '9') { return {}; }
    T value{};
    const auto last = digits.data() + digits.size();
    const auto parsed = std::from_chars(digits.data(), last, value);
    if (parsed.ec != std::errc{} || parsed.ptr != last) { return {}; }
    return value;
}

Result<std::monostate> valid_spec(const FormatSpec& spec)
{
    if (std::string_view("sdfgeE").find(spec.conversion) == std::string_view::npos) { return invalid("不支持该格式字母。"); }
    if (spec.width < 0 || spec.width > max_format_extent) { return invalid("宽度超出可用范围。"); }
    if (spec.precision) {
        if (spec.conversion == 's' || spec.conversion == 'd') { return invalid("字符串和整数格式不能设置精度。"); }
        if (*spec.precision < (spec.conversion == 'g' ? 1 : 0) || *spec.precision > max_format_extent) {
            return invalid("精度超出该格式的可用范围。");
        }
    }
    return std::monostate{};
}

struct Indices { std::vector<std::uint64_t> values; };
struct Interval { std::uint64_t first{}; std::optional<std::uint64_t> last; };
using Selection = std::variant<Interval, Indices>; // Unbounded interval starting at zero selects all.

std::string_view trimmed(std::string_view value)
{
    const auto first = value.find_first_not_of(" \t");
    if (first == std::string_view::npos) { return {}; }
    return value.substr(first, value.find_last_not_of(" \t") - first + 1);
}

Result<Selection> parse_selection(std::string_view value)
{
    value = trimmed(value);
    if (value == "*") { return Selection{Interval{}}; }
    const auto split = value.find('~');
    if (split != std::string_view::npos) {
        Interval interval;
        const auto left = trimmed(value.substr(0, split)), right = trimmed(value.substr(split + 1));
        if (left.empty() && right.empty()) { return invalid("选择全部元素请使用 *。"); }
        if (!left.empty()) {
            const auto n = natural<std::uint64_t>(left);
            if (!n) { return invalid("区间起点必须是非负整数。"); }
            interval.first = *n;
        }
        if (!right.empty()) {
            interval.last = natural<std::uint64_t>(right);
            if (!interval.last || *interval.last < interval.first) { return invalid("区间终点必须是大于等于起点的整数。"); }
        }
        return Selection{interval};
    }
    Indices indices;
    for (;;) {
        const auto comma = value.find(',');
        const auto n = natural<std::uint64_t>(trimmed(value.substr(0, comma)));
        if (!n) { return invalid("数组下标必须是以逗号分隔的非负整数。"); }
        indices.values.push_back(*n);
        if (comma == std::string_view::npos) { break; }
        value.remove_prefix(comma + 1);
    }
    return Selection{std::move(indices)};
}

struct CompiledRule {
    Rule rule;
    Selection selection;
    DataType port_type;
    std::optional<DataValue> literal;
    std::chars_format float_format;
    int precision;
};

Result<CompiledRule> compile_rule(const Rule& rule)
{
    const auto& spec = rule.format;
    if (auto checked = valid_spec(spec); auto* error = std::get_if<Diagnostic>(&checked)) { return *error; }
    if ((spec.conversion == 's') != (rule.type == Scalar::String) ||
        (spec.conversion == 'd') != (rule.type == Scalar::Integer)) { return invalid("格式与输入数据类型不符。"); }
    if (rule.string_split && (rule.type != Scalar::String || rule.list || rule.string_split->empty())) {
        return invalid("只有标量字符串可以拆分，拆分符不能为空。");
    }
    if (!rule.list && !rule.string_split && trimmed(rule.selection) != "*") { return invalid("只有数组和已拆分的字符串可以选择下标。"); }
    auto selection = parse_selection(rule.selection);
    if (auto* error = std::get_if<Diagnostic>(&selection)) { return *error; }
    if (!is_valid_utf8(rule.array_separator) || (rule.string_split && !is_valid_utf8(*rule.string_split))) {
        return issue(ErrorCode::InvalidUtf8, "分隔符必须是 UTF-8 文本。");
    }
    std::optional<DataValue> literal;
    if (rule.constant) {
        if (rule.list || rule.optional || rule.constant->type() != source_type(rule)) { return invalid("常量必须与规则的标量类型相符。"); }
        if (const auto* i = rule.constant->as_int64()) { literal = DataValue::integer(*i); }
        else if (const auto* f = rule.constant->as_float64()) { literal = std::get<DataValue>(DataValue::real(*f)); }
        else { literal = std::get<DataValue>(DataValue::string(*rule.constant->as_string())); }
    }
    const auto float_format = spec.conversion == 'f' ? std::chars_format::fixed :
        spec.conversion == 'g' ? std::chars_format::general : std::chars_format::scientific;
    return CompiledRule{rule, std::get<Selection>(std::move(selection)), DataType::optional(source_type(rule)), std::move(literal),
                        float_format, spec.precision.value_or(spec.conversion == 'f' ? 3 : 6)};
}

void append_text(std::string& out, std::string_view value, const FormatSpec& spec)
{
    if (spec.width > 0) {
        // In valid UTF-8 every byte outside 10xxxxxx begins one Unicode scalar.
        const auto count = std::ranges::count_if(value, [](unsigned char c) { return (c & 0xc0) != 0x80; });
        if (count < spec.width) { out.append(static_cast<std::size_t>(spec.width - count), ' '); }
    }
    out.append(value);
}

Result<std::monostate> append_scalar(std::string& out, const DataValue& value, const CompiledRule& compiled, bool zero_fill)
{
    const auto& spec = compiled.rule.format;
    if (const auto* s = value.as_string()) { append_text(out, *s, spec); return std::monostate{}; }
    std::string digits;
    if (const auto* integer = value.as_int64()) {
        char buffer[std::numeric_limits<std::int64_t>::digits10 + 3];
        const auto converted = std::to_chars(std::begin(buffer), std::end(buffer), *integer);
        digits.assign(buffer, converted.ptr);
    } else {
        digits.resize(static_cast<std::size_t>(compiled.precision) + std::numeric_limits<double>::max_exponent10 + 16);
        const auto converted = std::to_chars(digits.data(), digits.data() + digits.size(), *value.as_float64(),
                                             compiled.float_format, compiled.precision);
        if (converted.ec != std::errc{}) { return issue(ErrorCode::InvalidValue, "浮点数格式化失败。"); }
        digits.resize(static_cast<std::size_t>(converted.ptr - digits.data()));
        if (spec.conversion == 'E') { std::ranges::replace(digits, 'e', 'E'); }
    }
    if (digits.size() < static_cast<std::size_t>(spec.width)) {
        const auto padding = static_cast<std::size_t>(spec.width) - digits.size();
        digits.insert(zero_fill && digits.front() == '-' ? 1 : 0, padding, zero_fill ? '0' : ' ');
    }
    out += digits;
    return std::monostate{};
}

template<class Append> Result<std::monostate> append_selected(std::string& out, std::size_t size,
    const CompiledRule& compiled, Append append)
{
    bool first = true;
    const auto one = [&](std::size_t index) {
        if (!first) { out += compiled.rule.array_separator; }
        first = false;
        return append(index);
    };
    if (const auto* indices = std::get_if<Indices>(&compiled.selection)) {
        for (const auto i : indices->values) {
            if (i >= size) { continue; }
            if (auto r = one(static_cast<std::size_t>(i)); auto* error = std::get_if<Diagnostic>(&r)) { return *error; }
        }
    } else {
        const auto& range = std::get<Interval>(compiled.selection);
        const auto end = range.last && *range.last < size ? *range.last + 1 : size;
        for (auto i = range.first; i < end; ++i) {
            if (auto r = one(static_cast<std::size_t>(i)); auto* error = std::get_if<Diagnostic>(&r)) { return *error; }
        }
    }
    return std::monostate{};
}

Result<std::monostate> append_value(std::string& out, const CompiledRule& compiled, const DataValue& value, bool zero_fill)
{
    const auto& rule = compiled.rule;
    if (rule.list) {
        const auto& elements = *value.elements();
        return append_selected(out, elements.size(), compiled, [&](std::size_t i) {
            return append_scalar(out, elements[i], compiled, zero_fill);
        });
    }
    if (!rule.string_split) { return append_scalar(out, value, compiled, zero_fill); }
    std::string_view remaining{*value.as_string()};
    std::vector<std::string_view> elements;
    for (;;) {
        const auto at = remaining.find(*rule.string_split);
        elements.push_back(remaining.substr(0, at));
        if (at == std::string_view::npos) { break; }
        remaining.remove_prefix(at + rule.string_split->size());
    }
    return append_selected(out, elements.size(), compiled, [&](std::size_t i) -> Result<std::monostate> {
        append_text(out, elements[i], rule.format);
        return std::monostate{};
    });
}
} // namespace

struct FormatProgram::Data {
    std::vector<std::vector<CompiledRule>> groups;
    bool combine;
    bool zero_fill;
    std::string separator;
    std::string ending;
};

Result<FormatSpec> parse_spec(std::string_view value)
{
    if (value.starts_with('%')) { value.remove_prefix(1); }
    if (value.empty()) { return invalid("请输入格式字母。"); }
    FormatSpec spec{value.back()};
    value.remove_suffix(1);
    const auto dot = value.find('.');
    const auto width = value.substr(0, dot);
    if (!width.empty()) {
        const auto n = natural<int>(width);
        if (!n) { return invalid("宽度必须是非负整数。"); }
        spec.width = *n;
    }
    if (dot != std::string_view::npos) {
        spec.precision = natural<int>(value.substr(dot + 1));
        if (!spec.precision) { return invalid("小数点后需要填写精度。"); }
    }
    auto checked = valid_spec(spec);
    if (auto* error = std::get_if<Diagnostic>(&checked)) { return *error; }
    return spec;
}
std::string spec_text(const FormatSpec& spec)
{
    std::string value;
    if (spec.width) { value += std::to_string(spec.width); }
    if (spec.precision) { value += "." + std::to_string(*spec.precision); }
    return value + spec.conversion;
}

Result<FormatProgram> compile_format(const Configuration& config)
{
    static constexpr std::string_view endings[]{"", "\r", "\n", "\r\n"};
    if (!is_valid_utf8(config.group_separator)) {
        DiagnosticLocation where; where.parameter = detail::key<ParameterId>("group_separator");
        return Diagnostic{ErrorCode::InvalidUtf8, Severity::Error, std::move(where), "组间分隔符必须是 UTF-8 文本。"};
    }
    auto program = std::make_shared<FormatProgram::Data>();
    program->combine = config.format_combine;
    program->zero_fill = config.zero_fill;
    program->separator = config.group_separator;
    program->ending = endings[static_cast<int>(config.terminator)];
    std::set<SchemaId> group_ids;
    std::set<InputId> rule_ids;
    for (std::size_t g = 0; g < config.groups.size(); ++g) {
        const auto& group = config.groups[g];
        if (!group_ids.insert(group.id).second) { return issue(ErrorCode::DuplicateIdentity, "规则组标识重复。", g, {}, "group_id"); }
        std::vector<CompiledRule> rules;
        for (const auto& rule : group.rules) {
            const auto r = rules.size();
            if (!rule_ids.insert(rule.id).second) { return issue(ErrorCode::DuplicateIdentity, "格式项标识重复。", g, r, "rule_id"); }
            auto compiled = compile_rule(rule);
            if (auto* error = std::get_if<Diagnostic>(&compiled)) { return issue(error->code, std::move(error->message), g, r); }
            rules.push_back(std::get<CompiledRule>(std::move(compiled)));
        }
        program->groups.push_back(std::move(rules));
    }
    return FormatProgram{std::move(program)};
}

Result<std::string> render_format(const FormatProgram& program, std::span<const FixedToolInput> inputs)
{
    const auto& data = *program.data_;
    std::map<InputId, const DataValue*> resolved;
    for (const auto& input : inputs) { resolved.emplace(input.id, &input.value); }
    std::string message;
    bool first_group = true;
    for (std::size_t g = 0; g < data.groups.size(); ++g) {
        const auto& group = data.groups[g];
        std::string fragments;
        bool subscribed = false, present = false;
        for (std::size_t r = 0; r < group.size(); ++r) {
            const auto& compiled = group[r];
            const auto& rule = compiled.rule;
            const DataValue* value;
            if (compiled.literal) {
                value = &*compiled.literal;
            } else {
                subscribed = true;
                const auto failure = [&](ErrorCode code, std::string text) {
                    auto d = issue(code, std::move(text), g, r);
                    d.location.input = rule.id;
                    return d;
                };
                const auto input = resolved.find(rule.id);
                if (input == resolved.end()) { return failure(ErrorCode::InputUnavailable, "等待本轮输入。"); }
                if (input->second->type() != compiled.port_type) { return failure(ErrorCode::TypeMismatch, "本轮输入类型与格式项不一致。"); }
                value = input->second->optional_value();
                if (!value && data.combine) { continue; }
                if (value && rule.optional) { value = value->optional_value(); }
                if (!value) { return failure(ErrorCode::InputUnavailable, "本轮格式项没有可用值。"); }
                present = true;
            }
            auto appended = append_value(fragments, compiled, *value, data.zero_fill);
            if (auto* error = std::get_if<Diagnostic>(&appended)) { return issue(error->code, std::move(error->message), g, r); }
        }
        if (group.empty() || (subscribed && !present)) { continue; }
        if (!first_group) { message += data.separator; }
        first_group = false;
        message += fragments;
    }
    if (!message.empty()) { message += data.ending; }
    return message;
}
} // namespace visionpro::tools::formatting
