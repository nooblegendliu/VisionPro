#include <visionpro/infrastructure/communication.hpp>
#include <visionpro/core/text.hpp>
#include <algorithm>
#include <bit>
#include <charconv>
#include <cmath>
#include <limits>

namespace visionpro::infrastructure
{
namespace
{
using Bytes = std::vector<std::uint8_t>;
core::Diagnostic invalid(std::string message)
{
    return {core::ErrorCode::ConstraintViolation, core::Severity::Error, {}, std::move(message)};
}
void reorder(Bytes &bytes, PlcByteOrder order, bool numeric)
{
    if (order == PlcByteOrder::BADC || order == PlcByteOrder::DCBA)
    {
        for (std::size_t i = 0; i + 1 < bytes.size(); i += 2)
        {
            std::swap(bytes[i], bytes[i + 1]);
        }
    }
    if (numeric && bytes.size() == 4 && (order == PlcByteOrder::CDAB || order == PlcByteOrder::DCBA))
    {
        std::rotate(bytes.begin(), bytes.begin() + 2, bytes.end());
    }
}
std::size_t width(PlcValueType type)
{
    return type == PlcValueType::UInt16 || type == PlcValueType::Int16 ? 2 : 4;
}
} // namespace
std::span<const std::uint8_t> PlcTraceBlock::slice(const PlcAddressItem& item,std::uint8_t default_unit) const
{
    if(item.function!=PlcFunction::ReadHolding || unit!=item.unit.value_or(default_unit) || area!=item.area ||
        mode!=item.serial_mode || item.address<first)return {};
    const auto start=2u*registers_per_address*(item.address-first),length=2u*item.quantity;
    if(start+length>bytes.size())return {};
    return std::span{bytes}.subspan(start,length);
}

core::Result<PlcValue> parse_plc_value(const PlcAddressItem &item, std::string_view text)
{
    if (item.value_type == PlcValueType::String)
    {
        return PlcValue{std::string(text)};
    }
    if (text.empty())
    {
        return invalid("请输入要写入的寄存器值。");
    }
    if (item.value_type == PlcValueType::Float32)
    {
        double value{};
        auto [end, err] = std::from_chars(text.data(), text.data() + text.size(), value);
        if (err == std::errc{} && end == text.data() + text.size() && std::isfinite(value))
        {
            return PlcValue{value};
        }
    }
    else
    {
        std::int64_t value{};
        auto [end, err] = std::from_chars(text.data(), text.data() + text.size(), value);
        if (err == std::errc{} && end == text.data() + text.size())
        {
            return PlcValue{value};
        }
    }
    return invalid("输入值与所选 PLC 地址类型不符。");
}
core::Result<Bytes> encode_plc_value(const PlcAddressItem &item, const PlcValue &value)
{
    const auto size = std::size_t{item.quantity} * 2;
    if (item.value_type == PlcValueType::String)
    {
        const auto *s = std::get_if<std::string>(&value);
        if (!s || !core::is_valid_utf8(*s) ||
            (item.encoding == PlcTextEncoding::Ascii && std::ranges::any_of(*s, [](unsigned char b) { return b > 127; })) ||
            s->size() + item.string_nul > size)
        {
            return invalid("字符串超出地址空间或编码无效。");
        }
        Bytes result(s->begin(), s->end());
        result.resize(size, 0);
        reorder(result, item.order, false);
        return result;
    }
    if (size != width(item.value_type))
    {
        return invalid("寄存器数量与数值位宽不符。");
    }
    std::uint32_t bits{};
    if (item.value_type == PlcValueType::Float32)
    {
        const auto *v = std::get_if<double>(&value);
        if (!v || !std::isfinite(*v) || std::abs(*v) > std::numeric_limits<float>::max())
        {
            return invalid("浮点数超出 Float32 范围。");
        }
        bits = std::bit_cast<std::uint32_t>(static_cast<float>(*v));
    }
    else
    {
        const auto *v = std::get_if<std::int64_t>(&value);
        const bool signed_type = item.value_type == PlcValueType::Int16 || item.value_type == PlcValueType::Int32;
        const auto limit = std::int64_t{1} << (size * 8 - (signed_type ? 1 : 0));
        if (!v || *v < (signed_type ? -limit : 0) || *v >= limit)
        {
            return invalid("整数超出所选地址类型的范围。");
        }
        bits = static_cast<std::uint32_t>(*v);
    }
    Bytes result(size);
    for (std::size_t i = size; i > 0; --i)
    {
        result[i - 1] = static_cast<std::uint8_t>(bits);
        bits >>= 8;
    }
    reorder(result, item.order, true);
    return result;
}
core::Result<PlcValue> decode_plc_value(const PlcAddressItem &item, std::span<const std::uint8_t> data)
{
    if (data.size() != std::size_t{item.quantity} * 2)
    {
        return invalid("寄存器应答字节数与地址定义不符。");
    }
    Bytes bytes(data.begin(), data.end());
    if (item.value_type != PlcValueType::String) reorder(bytes, item.order, true);
    if (item.value_type == PlcValueType::String)
    {
        auto end = item.string_nul ? std::find(bytes.begin(), bytes.end(), 0) : bytes.end();
        while (end != bytes.begin() && end[-1] == 0)
        {
            --end;
        }
        std::string s(bytes.begin(), end);
        if (!core::is_valid_utf8(s) ||
            (item.encoding == PlcTextEncoding::Ascii && std::ranges::any_of(s, [](unsigned char b) { return b > 127; })))
        {
            return invalid("寄存器数据不是有效的 UTF-8 字符串。");
        }
        return PlcValue{std::move(s)};
    }
    if (bytes.size() != width(item.value_type))
    {
        return invalid("块读地址含有多个数值，请使用原始字节或事件切片。");
    }
    std::uint32_t bits{};
    for (auto b : bytes)
    {
        bits = (bits << 8) | b;
    }
    if (item.value_type == PlcValueType::Float32)
    {
        return PlcValue{double(std::bit_cast<float>(bits))};
    }
    if (item.value_type == PlcValueType::Int16)
    {
        return PlcValue{std::int64_t{std::bit_cast<std::int16_t>(static_cast<std::uint16_t>(bits))}};
    }
    if (item.value_type == PlcValueType::Int32)
    {
        return PlcValue{std::int64_t{std::bit_cast<std::int32_t>(bits)}};
    }
    return PlcValue{std::int64_t{bits}};
}
} // namespace visionpro::infrastructure
