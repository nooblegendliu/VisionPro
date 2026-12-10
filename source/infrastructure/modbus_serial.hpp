#pragma once
#include <visionpro/infrastructure/communication.hpp>
#include <algorithm>

namespace visionpro::infrastructure::detail
{
using SerialBytes = std::vector<std::uint8_t>;
struct RtuTiming
{
    std::chrono::microseconds character_gap, frame_gap;
};
inline RtuTiming rtu_timing(const SerialPortSettings &port)
{
    if (port.baud > 19200)
    {
        return {std::chrono::microseconds{750}, std::chrono::microseconds{1750}};
    }
    const auto bits = 1 + port.data_bits + port.stop_bits + (port.parity != 'N');
    auto gap = [&](std::int64_t half_characters) {
        return std::chrono::microseconds{(bits * half_characters * 500000 + port.baud - 1) / port.baud};
    };
    return {gap(3), gap(7)};
}
class RtuReceiver
{
  public:
    using Time = std::chrono::steady_clock::time_point;
    explicit RtuReceiver(RtuTiming timing) : timing_(timing)
    {
    }
    bool append(std::span<const std::uint8_t> bytes, Time when)
    {
        if ((last_ && when - *last_ > timing_.character_gap) || frame_.size() + bytes.size() > 256)
        {
            return false;
        }
        frame_.insert(frame_.end(), bytes.begin(), bytes.end());
        last_ = when;
        return true;
    }
    bool complete(Time when) const
    {
        return last_ && when - *last_ >= timing_.frame_gap;
    }
    SerialBytes take()
    {
        return std::move(frame_);
    }

  private:
    RtuTiming timing_;
    std::optional<Time> last_;
    SerialBytes frame_;
};

inline std::uint16_t modbus_crc(std::span<const std::uint8_t> bytes)
{
    std::uint16_t crc = 0xffff;
    for (const auto b : bytes)
    {
        crc ^= b;
        for (int bit = 0; bit < 8; ++bit)
        {
            crc = (crc >> 1) ^ ((crc & 1) ? 0xa001 : 0);
        }
    }
    return crc;
}
inline SerialBytes encode_serial_modbus(std::span<const std::uint8_t> payload, PlcSerialMode mode)
{
    if (mode == PlcSerialMode::Rtu)
    {
        SerialBytes out(payload.begin(), payload.end());
        const auto crc = modbus_crc(payload);
        out.push_back(static_cast<std::uint8_t>(crc));
        out.push_back(static_cast<std::uint8_t>(crc >> 8));
        return out;
    }
    constexpr char hex[] = "0123456789ABCDEF";
    SerialBytes out{':'};
    auto append = [&](std::uint8_t v) {
        out.push_back(hex[v >> 4]);
        out.push_back(hex[v & 15]);
    };
    std::uint8_t lrc{};
    for (const auto b : payload)
    {
        append(b);
        lrc -= b;
    }
    append(lrc);
    out.push_back('\r');
    out.push_back('\n');
    return out;
}
inline core::Result<SerialBytes> decode_serial_modbus(std::span<const std::uint8_t> frame, PlcSerialMode mode)
{
    const core::Diagnostic bad{
        core::ErrorCode::InvalidValue, core::Severity::Error, {}, "串行 Modbus 帧长度、字符或校验无效。"};
    if (mode == PlcSerialMode::Rtu)
    {
        if (frame.size() < 5 || frame.size() > 256 || modbus_crc(frame) != 0)
        {
            return bad;
        }
        return SerialBytes(frame.begin(), frame.end() - 2);
    }
    if (frame.size() < 9 || frame.size() > 513 || frame.size() % 2 == 0 || frame.front() != ':' ||
        frame[frame.size() - 2] != '\r' || frame.back() != '\n')
    {
        return bad;
    }
    auto nibble = [](std::uint8_t c) -> int {
        if (c >= '0' && c <= '9')
        {
            return c - '0';
        }
        if (c >= 'A' && c <= 'F')
        {
            return c - 'A' + 10;
        }
        return -1;
    };
    SerialBytes decoded;
    std::uint8_t sum{};
    for (std::size_t i = 1; i < frame.size() - 2; i += 2)
    {
        const int high = nibble(frame[i]), low = nibble(frame[i + 1]);
        if (high < 0 || low < 0)
        {
            return bad;
        }
        const auto b = static_cast<std::uint8_t>((high << 4) | low);
        decoded.push_back(b);
        sum += b;
    }
    if (sum != 0)
    {
        return bad;
    }
    decoded.pop_back();
    return decoded;
}
} // namespace visionpro::infrastructure::detail
