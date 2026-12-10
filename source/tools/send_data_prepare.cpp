#include "send_data.hpp"

#include <visionpro/core/runtime_id_factory.hpp>
#include <visionpro/core/schema_id_factory.hpp>
#include <visionpro/infrastructure/communication.hpp>

#include <algorithm>
#include <charconv>
#include <limits>
#include <map>

namespace visionpro::tools::send_data {
namespace {
using namespace core;

Diagnostic error(ErrorCode code, std::string message)
{ return {code, Severity::Error, {}, std::move(message)}; }

Result<std::string> scalar_text(const DataValue& value, int precision)
{
    if (const auto* s = value.as_string()) { return *s; }
    if (const auto* integer = value.as_int64()) { return std::to_string(*integer); }
    if (const auto* real = value.as_float64()) {
        // Enough for the sign, decimal point and integer portion of any finite double.
        std::string digits(std::numeric_limits<double>::max_exponent10 + 4 + precision, '\0');
        const auto converted = std::to_chars(digits.data(), digits.data() + digits.size(), *real,
            std::chars_format::fixed, precision);
        if (converted.ec == std::errc{}) {
            digits.resize(static_cast<std::size_t>(converted.ptr - digits.data()));
            return digits;
        }
    }
    return error(ErrorCode::TypeMismatch, "发送项无法按所选精度转换为文本。");
}

// DataValue strings are valid UTF-8. Continue through all bytes of each scalar.
std::size_t advance_scalars(std::string_view value, std::size_t pos, std::int64_t count)
{
    while (count-- > 0 && pos < value.size()) {
        ++pos;
        while (pos < value.size() && (static_cast<unsigned char>(value[pos]) & 0xc0) == 0x80) { ++pos; }
    }
    return pos;
}

Result<DataValue> process(const Row& row, const DataValue& value)
{
    switch (row.processing) {
    case Processing::Original: return value;
    case Processing::ToReal:
        if (const auto* integer = value.as_int64()) { return DataValue::real(static_cast<double>(*integer)); }
        break;
    case Processing::Substring:
        if (const auto* s = value.as_string()) {
            const auto first = advance_scalars(*s, 0, row.start);
            auto last = s->size();
            if (row.end == SliceEnd::Count) { last = advance_scalars(*s, first, row.count); }
            if (row.end == SliceEnd::Marker) { last = std::min(s->find(row.marker, first), last); }
            return DataValue::string(std::string_view(*s).substr(first, last - first));
        }
        break;
    case Processing::ToString: {
        std::string joined;
        if (const auto* elements = value.elements()) {
            bool first = true;
            for (const auto& item : *elements) {
                auto rendered = scalar_text(item, row.precision);
                if (auto* failure = std::get_if<Diagnostic>(&rendered)) { return *failure; }
                if (!first) { joined += row.separator; }
                first = false;
                joined += std::get<std::string>(rendered);
            }
        } else {
            auto rendered = scalar_text(value, row.precision);
            if (auto* failure = std::get_if<Diagnostic>(&rendered)) { return *failure; }
            joined = std::get<std::string>(std::move(rendered));
        }
        return DataValue::string(joined);
    }
    }
    return error(ErrorCode::TypeMismatch, "发送项的来源类型与处理方式不符。");
}

int nibble(char c)
{
    if (c >= '0' && c <= '9') { return c - '0'; }
    if (c >= 'a' && c <= 'f') { return c - 'a' + 10; }
    if (c >= 'A' && c <= 'F') { return c - 'A' + 10; }
    return -1;
}

Result<DataValue> tcp_payload(const DataValue& value, bool hex)
{
    constexpr auto limit = infrastructure::CommunicationLease::max_payload_size;
    const auto over_limit = [] { return error(ErrorCode::SizeOverflow, "TCP 正文超过 64 KiB。"); };
    if (const auto* binary = value.as_binary(); binary && !hex) {
        if (binary->size() > limit) { return over_limit(); }
        return value;
    }
    const auto* source = value.as_string();
    if (!source) { return error(ErrorCode::TypeMismatch, "TCP 正文需要文本或原始字节。"); }
    if (!hex) {
        if (source->size() > limit) { return over_limit(); }
        return DataValue::binary({source->begin(), source->end()});
    }
    std::vector<std::uint8_t> bytes;
    int high = -1;
    for (const auto c : *source) {
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') { continue; }
        const auto digit = nibble(c);
        if (digit < 0) { return error(ErrorCode::InvalidValue, "十六进制正文含有无效字符。"); }
        if (high < 0) { high = digit; continue; }
        if (bytes.size() == limit) { return over_limit(); }
        bytes.push_back(static_cast<std::uint8_t>(high * 16 + digit));
        high = -1;
    }
    if (high >= 0) { return error(ErrorCode::InvalidValue, "十六进制正文需要成对的数字。"); }
    return DataValue::binary(bytes);
}
} // namespace

core::Result<PreparedSend> prepare_send(const Configuration& settings, std::span<const FixedToolInput> inputs)
{
    if (settings.named_pattern) {
        const auto& pattern = *settings.named_pattern;
        PreparedSend result;
        const auto lookup = [&](const InputId& id) -> const DataValue* {
            auto it = std::ranges::find(inputs,id,&FixedToolInput::id);
            return it == inputs.end() ? nullptr : it->value.optional_value();
        };
        if (settings.device_mode == DeviceMode::ModbusSingleRegister) {
            const auto* value = lookup(pattern.fields.front().id);
            if (!value || value->type()!=pattern.fields.front().type) return error(ErrorCode::InputUnavailable,"PLC 发送参数缺失或类型不符。");

            result.message=*value;
        } else {
            auto rendered = render_send_pattern(pattern,lookup);
            if (auto* issue = std::get_if<Diagnostic>(&rendered)) return *issue;
            const auto& bytes = std::get<std::string>(rendered);
            result.message = DataValue::binary(std::vector<std::uint8_t>(bytes.begin(),bytes.end()));
        }
        return result;
    }
    if (auto checked = validate_configuration(settings); auto* issue = std::get_if<Diagnostic>(&checked)) { return *issue; }
    PreparedSend prepared;
    std::map<InputId, const DataValue*> resolved;
    for (const auto& input : inputs) { resolved.emplace(input.id, &input.value); }
    bool missing_field = false;
    std::vector<DataFieldValue> fields;
    for (const auto& row : settings.rows) {
        const auto fail = [&](Diagnostic issue) { issue.location.input = row.id; return issue; };
        const auto found = resolved.find(row.id);
        if (found == resolved.end()) { return fail(error(ErrorCode::InputUnavailable, "等待本轮输入。")); }
        const auto source_type = row.optional ? DataType::optional(row.type) : row.type;
        if (found->second->type() != DataType::optional(source_type)) {
            return fail(error(ErrorCode::TypeMismatch, "本轮输入与声明的发送项类型不符。"));
        }
        const auto* source = found->second->optional_value();
        if (source && row.optional) { source = source->optional_value(); }
        if (!source) {
            if (!settings.ignore_invalid) { return fail(error(ErrorCode::InputUnavailable, "本轮发送项没有可用值。")); }
            if (settings.destination == Destination::GlobalVariables) { prepared.variables.emplace_back(); }
            missing_field = true;
            continue;
        }
        auto converted = process(row, *source);
        if (auto* issue = std::get_if<Diagnostic>(&converted)) { return fail(*issue); }
        auto value = std::get<DataValue>(std::move(converted));
        if (settings.destination == Destination::GlobalVariables) { prepared.variables.push_back(std::move(value)); }
        else if (settings.destination == Destination::Queue) {
            if (settings.whole_record) { prepared.message = std::move(value); }
            else { fields.push_back({*row.field, std::move(value)}); }
        } else if (settings.device_mode == DeviceMode::TcpRaw) {
            auto bytes = tcp_payload(value, settings.string_hex);
            if (auto* issue = std::get_if<Diagnostic>(&bytes)) { return fail(*issue); }
            prepared.message = std::get<DataValue>(std::move(bytes));
        } else {
            const auto* word = value.as_int64();
            if (!word || *word < 0 || *word > 65535) {
                return fail(error(ErrorCode::ConstraintViolation, "单个保持寄存器的值必须是 0 至 65535 的整数。"));
            }
            prepared.message = std::move(value);
        }
    }
    if (settings.destination == Destination::Queue) {
        if (settings.explicit_correlation) {
            const auto id = std::get<InputId>(SchemaIdFactory::parse<InputId>("correlation"));
            const auto found = resolved.find(id);
            if (found == resolved.end() || !found->second->as_string()) {
                auto issue = found == resolved.end() ? error(ErrorCode::InputUnavailable, "等待业务关联键。")
                    : error(ErrorCode::TypeMismatch, "业务关联键必须是字符串。");
                issue.location.input = id;
                return issue;
            }
            auto checked = RuntimeIdFactory::correlation(std::get<CorrelationDomainId>(
                SchemaIdFactory::parse<CorrelationDomainId>("visionpro.workpiece")), *found->second->as_string());
            if (auto* issue = std::get_if<Diagnostic>(&checked)) { issue->location.input = id; return *issue; }
            prepared.correlation = std::get<CorrelationId>(std::move(checked));
        }
        if (!missing_field && !settings.whole_record) {
            auto record = DataValue::record(*settings.queue_schema, fields);
            if (auto* issue = std::get_if<Diagnostic>(&record)) { return *issue; }
            prepared.message = std::get<DataValue>(std::move(record));
        }
    }
    return prepared;
}
} // namespace visionpro::tools::send_data
