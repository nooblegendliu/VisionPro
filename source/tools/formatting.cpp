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
struct Format {
    bool zero{};
    unsigned width{};
    std::optional<unsigned> precision;
};

std::optional<Format> parse(Scalar type, std::string_view fmt)
{
    if (type != Scalar::Integer && type != Scalar::Real && type != Scalar::String) { return {}; }
    if (fmt.empty()) { return Format{}; }
    if (type == Scalar::String) { return fmt == "%s" ? std::optional{Format{}} : std::nullopt; }
    if (fmt.size() < 2 || fmt.front() != '%' || fmt.back() != (type == Scalar::Integer ? 'd' : 'f')) { return {}; }
    fmt.remove_prefix(1);
    fmt.remove_suffix(1);
    Format result;
    result.zero = fmt.starts_with('0');
    if (result.zero) { fmt.remove_prefix(1); }
    const auto number = [](std::string_view s, unsigned& value) {
        if (s.empty() || s.size() > 2) { return false; }
        const auto end = s.data() + s.size();
        const auto r = std::from_chars(s.data(), end, value);
        return r.ec == std::errc{} && r.ptr == end;
    };
    if (type == Scalar::Real) {
        const auto dot = fmt.find('.');
        unsigned digits{};
        if (dot == fmt.npos || !number(fmt.substr(dot + 1), digits) || digits > 12) { return {}; }
        result.precision = digits;
        fmt = fmt.substr(0, dot);
    }
    if (!fmt.empty() && !number(fmt, result.width)) { return {}; }
    return result;
}

struct Field {
    Subscription source;
    Format format;
    DataType type;
};
using Column = std::variant<std::string, Field>;
struct Segment {
    std::vector<Column> columns;
    std::string separator;
    std::optional<Index> index;
};
struct Line {
    std::vector<Segment> segments;
    std::string tail;
};

std::pair<std::string, std::string> wrapping(std::string_view separator)
{
    constexpr std::pair<std::string_view,std::string_view> pairs[]{
        {"(",")"}, {"[","]"}, {"{","}"}, {"<",">"}, {"（","）"}, {"【","】"}, {"「","」"}, {"《","》"}, {"\"","\""}, {"'","'"}};
    for (const auto& [left,right] : pairs) {
        if (separator.starts_with(left) && separator.substr(left.size()) == right) {
            return {std::string(left), std::string(right)};
        }
    }
    return {};
}

void append_scalar(std::string& out, const DataValue& value, const Format& fmt)
{
    if (const auto* text = value.as_string()) { out += *text; return; }
    // Enough for a sign, the entire integral part of DBL_MAX, point and up to 12 decimals.
    char buffer[std::numeric_limits<double>::max_exponent10 + 32];
    auto* end = std::end(buffer);
    auto result = value.as_int64() ? std::to_chars(buffer, end, *value.as_int64()) :
        fmt.precision ? std::to_chars(buffer, end, *value.as_float64(), std::chars_format::fixed, static_cast<int>(*fmt.precision)) :
                        std::to_chars(buffer, end, *value.as_float64(), std::chars_format::fixed);
    std::string_view digits(buffer, static_cast<std::size_t>(result.ptr - buffer));
    if (digits.size() < fmt.width) {
        const auto padding = fmt.width - digits.size();
        if (fmt.zero && digits.starts_with('-')) { out += '-'; digits.remove_prefix(1); }
        out.append(padding, fmt.zero ? '0' : ' ');
    }
    out += digits;
}
} // namespace

struct FormatProgram::Data {
    std::vector<Line> lines;
    std::string separator;
    std::pair<std::string, std::string> wrap;
    bool has_content{};
};

std::string default_format(Scalar type)
{
    return type == Scalar::Integer ? "%0d" : type == Scalar::Real ? "%1.3f" : "%s";
}
bool valid_format(Scalar type, std::string_view format) { return parse(type, format).has_value(); }

Result<FormatProgram> compile_format(const Configuration& config)
{
    if (!is_valid_utf8(config.separator) || !is_valid_utf8(config.array_separator)) {
        return issue(ErrorCode::InvalidUtf8, "分隔符必须是有效的 UTF-8 文本。");
    }
    auto program = std::make_shared<FormatProgram::Data>();
    program->wrap = wrapping(config.array_separator);
    if (program->wrap.first.empty()) { program->separator = config.array_separator; }
    std::set<InputId> ids;
    constexpr std::string_view endings[]{"", "\r", "\n", "\r\n"};
    constexpr auto limit = std::numeric_limits<std::int32_t>::max();
    for (const auto& row : config.rows) {
        const auto i = program->lines.size();
        Line line;
        if (static_cast<unsigned>(row.end) >= std::size(endings)) { return issue(ErrorCode::InvalidValue,"结束符无效。",i); }
        program->has_content |= !row.parts.empty() || row.end != Terminator::None;
        if (row.end != Terminator::None) { line.tail = endings[static_cast<int>(row.end)]; }
        else if (i + 1 < config.rows.size()) { line.tail = config.separator; }
        for (const auto& part : row.parts) {
            const auto j = line.segments.size();
            Segment segment;
            const auto add = [&](const auto& item) -> std::optional<Diagnostic> {
                if (const auto* literal = std::get_if<std::string>(&item)) {
                    if (literal->empty() || !is_valid_utf8(*literal)) { return issue(ErrorCode::InvalidValue, "请输入有效文本。",i,j); }
                    segment.columns.emplace_back(*literal);
                } else {
                    const auto& sub = std::get<Subscription>(item);
                    const auto fmt = parse(sub.type, sub.format);
                    if (!fmt) { return issue(ErrorCode::InvalidValue, "数据格式与订阅类型不符。",i,j,"format"); }
                    if (!ids.insert(sub.id).second) { return issue(ErrorCode::DuplicateIdentity,"订阅标识重复。",i,j); }
                    if (sub.index > limit || (sub.index && (segment.index || !sub.list))) {
                        return issue(ErrorCode::InvalidValue,"订阅下标无效。",i,j,"index");
                    }
                    segment.columns.emplace_back(Field{sub, *fmt, source_type(sub)});
                }
                return {};
            };
            if (const auto* array = std::get_if<Array>(&part)) {
                if (array->items.empty()) { return issue(ErrorCode::InvalidValue,"请添加数组内容。",i,j); }
                if (!is_valid_utf8(array->separator)) { return issue(ErrorCode::InvalidUtf8,"数组分隔符无效。",i,j); }
                if (const auto* id = std::get_if<InputId>(&array->index); id && !ids.insert(*id).second) {
                    return issue(ErrorCode::DuplicateIdentity,"下标订阅标识重复。",i,j);
                }
                if (const auto* n = std::get_if<std::uint32_t>(&array->index); n && *n > limit) {
                    return issue(ErrorCode::InvalidValue,"数组下标超出范围。",i,j);
                }
                segment.index = array->index;
                segment.separator = array->separator;
                for (const auto& item : array->items) { if (auto error = add(item)) { return *error; } }
            } else if (auto error = add(part)) { return *error; }
            line.segments.push_back(std::move(segment));
        }
        program->lines.push_back(std::move(line));
    }
    return FormatProgram{std::move(program)};
}

Result<std::string> render_format(const FormatProgram& program, std::span<const FixedToolInput> inputs)
{
    const auto& data = *program.data_;
    if (!data.has_content) { return issue(ErrorCode::InvalidValue,"请先添加数据。"); }
    std::map<InputId, const DataValue*> values;
    for (const auto& input : inputs) {
        if (!values.emplace(input.id, &input.value).second) { return issue(ErrorCode::DuplicateIdentity,"输入标识重复。"); }
    }
    std::string out;
    for (std::size_t i = 0; i < data.lines.size(); ++i) {
        const auto& line = data.lines[i];
        for (std::size_t j = 0; j < line.segments.size(); ++j) {
            const auto& segment = line.segments[j];
            auto fail = [&](ErrorCode code, std::string message, std::optional<InputId> id = {}) {
                auto error = issue(code, std::move(message), i, j);
                error.location.input = id;
                return error;
            };
            std::vector<const DataValue*> resolved;
            std::optional<std::size_t> length;
            std::size_t first_column{};
            std::optional<std::size_t> pick;
            // Check the complete set of columns even when only one group is requested.
            for (const auto& column : segment.columns) {
                const auto* field = std::get_if<Field>(&column);
                if (!field) { resolved.push_back(nullptr); continue; }
                const auto& sub = field->source;
                auto it = values.find(sub.id);
                if (it == values.end()) { return fail(ErrorCode::InputUnavailable,"前序模块尚无本次结果。",sub.id); }
                const auto* value = it->second;
                if (value->type() != field->type) { return fail(ErrorCode::TypeMismatch,"订阅值类型错误。",sub.id); }
                if (sub.optional) { value = value->optional_value(); }
                if (!value) { return fail(ErrorCode::InputUnavailable,"订阅值为空。",sub.id); }
                if (sub.list) {
                    const auto n = value->elements()->size();
                    if (length && *length != n) {
                        return fail(ErrorCode::InvalidValue,"数组长度不一致，第 " + std::to_string(first_column) + " 列有 " +
                            std::to_string(*length) + " 项，第 " + std::to_string(resolved.size()) + " 列有 " +
                            std::to_string(n) + " 项。",sub.id);
                    }
                    if (!length) { first_column = resolved.size(); length = n; }
                    if (!segment.index) { pick = sub.index; }
                }
                resolved.push_back(value);
            }
            if (segment.index) {
                if (const auto* id = std::get_if<InputId>(&*segment.index)) {
                    const auto it = values.find(*id);
                    if (it == values.end()) { return fail(ErrorCode::InputUnavailable,"下标来源尚无本次结果。",*id); }
                    const auto* number = it->second->as_int64();
                    if (!number) { return fail(ErrorCode::TypeMismatch,"下标必须订阅 int 单值。",*id); }
                    if (*number < 0 || *number > std::numeric_limits<std::int32_t>::max()) {
                        return fail(ErrorCode::IndexOutOfRange,"下标必须是有效的非负整数。",*id);
                    }
                    pick = static_cast<std::size_t>(*number);
                } else if (const auto* number = std::get_if<std::uint32_t>(&*segment.index)) { pick = *number; }
            }
            const auto count = length.value_or(1);
            if (pick && *pick >= count) {
                return fail(ErrorCode::IndexOutOfRange,"下标 " + std::to_string(*pick) + " 越界，共 " + std::to_string(count) + " 项。");
            }
            const auto begin = pick.value_or(0);
            for (std::size_t k = begin; k < (pick ? begin + 1 : count); ++k) {
                if (k != begin) { out += data.separator; }
                if (segment.index) { out += data.wrap.first; }
                for (std::size_t c=0; c<segment.columns.size(); ++c) {
                    if (c) { out += segment.separator; }
                    const auto& column = segment.columns[c];
                    if (const auto* s = std::get_if<std::string>(&column)) { out += *s; continue; }
                    const auto* value = resolved[c];
                    if (const auto* list = value->elements()) { value = &(*list)[k]; }
                    append_scalar(out, *value, std::get<Field>(column).format);
                }
                if (segment.index) { out += data.wrap.second; }
            }
        }
        out += line.tail;
    }
    return out;
}
} // namespace visionpro::tools::formatting
