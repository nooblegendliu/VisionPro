#include <visionpro/core/send_pattern.hpp>
#include <visionpro/core/schema_id_factory.hpp>
#include <visionpro/core/text.hpp>
#include <algorithm>
#include <charconv>
#include <array>

namespace visionpro::core {
Result<SendPattern> parse_send_pattern(std::string_view text, bool plc)
{
    const auto invalid = [](std::string message) { return Diagnostic{ErrorCode::InvalidValue, Severity::Error, {}, std::move(message)}; };
    if (text.empty()) return invalid("发送格式不能为空。");
    if (!is_valid_utf8(text)) {
        return Diagnostic{ErrorCode::InvalidUtf8, Severity::Error, {}, "发送格式包含无效的 UTF-8 文本。"};
    }
    SendPattern result;
    std::string literal;
    auto flush = [&] { if (!literal.empty()) { result.parts.emplace_back(std::move(literal)); literal.clear(); } };
    for (std::size_t i = 0; i < text.size();) {
        const char c = text[i++];
        if (c == '\\') {
            if (i == text.size()) return invalid("发送格式末尾的转义不完整。");
            const char e = text[i++];
            if (e == 'r') literal += '\r'; else if (e == 'n') literal += '\n';
            else if (e == '\\' || e == '{' || e == '}') literal += e;
            else return invalid("不支持的转义，请使用反斜线、花括号、CR 或 LF。");
            continue;
        }
        if (c != '{') { if (c == '}') return invalid("发送格式中有多余的右花括号。"); literal += c; continue; }
        flush();
        const auto end = text.find('}', i);
        if (end == text.npos) return invalid("发送参数缺少右花括号。");
        const auto token = text.substr(i,end-i); i = end+1;
        const auto split = token.find(':');
        if (split == token.npos) return invalid("请填写 {字段:text}、{字段:int} 或 {字段:fixed2}。");
        auto id = SchemaIdFactory::parse<InputId>(token.substr(0,split));
        if (auto* error = std::get_if<Diagnostic>(&id)) return *error;
        const auto type = token.substr(split+1);
        DataType kind = DataType::string();
        int precision = 0;
        if (type == "bytes") kind = DataType::binary();
        else if (type == "int") kind = DataType::integer();
        else if (type.starts_with("fixed") && type.size() == 6 && type[5] >= '0' && type[5] <= '9') {
            kind = DataType::real();
            precision = type[5] - '0';
        } else if (type != "text") return invalid("发送参数类型支持 text、int 和 fixed0 至 fixed9。");
        auto key = std::get<InputId>(std::move(id));
        auto field = std::ranges::find(result.fields, key, &SendField::id);
        const auto n = static_cast<std::size_t>(field - result.fields.begin());
        if (field == result.fields.end()) result.fields.push_back({std::move(key),kind,precision});
        else if (field->type != kind || field->precision != precision) return invalid("同一发送参数的类型和精度必须一致。");
        result.parts.emplace_back(n);
    }
    flush();
    if (plc && !(result.fields.size() == 1 && result.fields[0].type != DataType::binary() && result.parts.size() == 1))
        return invalid("PLC 地址需要单个与地址类型相符的数值或文本参数。");
    return result;
}

Result<std::string> render_send_pattern(const SendPattern& pattern,
    const std::function<const DataValue*(const InputId&)>& lookup)
{
    std::string result;
    for (const auto& part : pattern.parts) {
        if (const auto* literal = std::get_if<std::string>(&part)) {
            result += *literal;
            continue;
        }
        const auto& field = pattern.fields[std::get<std::size_t>(part)];
        const auto* value = lookup(field.id);
        if (!value || value->type() != field.type) {
            Diagnostic issue{ErrorCode::InputUnavailable,Severity::Error,{},"发送参数缺失或类型不符。"};
            issue.location.input = field.id;
            return issue;
        }
        if (auto s = value->as_string()) result += *s;
        else if (auto n = value->as_int64()) result += std::to_string(*n);
        else if (auto bytes=value->as_binary()) result.append(bytes->begin(),bytes->end());
        else {
            std::array<char, 340> buffer{};
            auto converted = std::to_chars(buffer.data(),buffer.data()+buffer.size(),*value->as_float64(),
                std::chars_format::fixed,field.precision);
            if (converted.ec != std::errc{}) return Diagnostic{ErrorCode::InvalidValue,Severity::Error,{},"无法按指定精度输出小数。"};
            result.append(buffer.data(),converted.ptr);
        }
    }
    return result;
}
}
