#include "vendor_plc.hpp"
#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstring>
#include <limits>

namespace visionpro::infrastructure::detail
{
namespace
{
using namespace core;
using Bytes = PlcBytes;
struct Failure
{
    Diagnostic diagnostic;
};
[[noreturn]] void fail(std::string message, ErrorCode code = ErrorCode::InvalidValue)
{
    throw Failure{{code, Severity::Error, {}, std::move(message)}};
}
template <class T> T checked(Result<T> value)
{
    if (auto *d = std::get_if<Diagnostic>(&value))
    {
        throw Failure{std::move(*d)};
    }
    return std::get<T>(std::move(value));
}
constexpr char hex_chars[] = "0123456789ABCDEF";
std::string digits(unsigned value, std::size_t width, unsigned radix = 16)
{
    std::string out(width, '0');
    for (std::size_t i = width; i > 0; --i)
    {
        out[i - 1] = hex_chars[value % radix];
        value /= radix;
    }
    if (value)
    {
        fail("PLC 地址、数量或站号超出协议字段范围。", ErrorCode::ConstraintViolation);
    }
    return out;
}
unsigned parse_hex(std::string_view text)
{
    unsigned value{};
    const auto [p, ec] = std::from_chars(text.data(), text.data() + text.size(), value, 16);
    if (ec != std::errc{} || p != text.data() + text.size())
    {
        fail("PLC 应答含无效的十六进制字符。");
    }
    return value;
}
Bytes text_bytes(std::string_view text)
{
    return {text.begin(), text.end()};
}
std::string as_text(std::span<const std::uint8_t> bytes)
{
    return {bytes.begin(), bytes.end()};
}
Bytes unhex(std::string_view s)
{
    if (s.size() % 2)
    {
        fail("PLC 应答十六进制位数无效。");
    }
    Bytes out;
    for (std::size_t i = 0; i < s.size(); i += 2)
    {
        out.push_back(static_cast<std::uint8_t>(parse_hex(s.substr(i, 2))));
    }
    return out;
}
std::string hex_text(std::span<const std::uint8_t> bytes)
{
    std::string s;
    for (auto v : bytes)
    {
        s.push_back(hex_chars[v >> 4]);
        s.push_back(hex_chars[v & 15]);
    }
    return s;
}
void le16(Bytes &b, unsigned v)
{
    b.push_back(static_cast<std::uint8_t>(v));
    b.push_back(static_cast<std::uint8_t>(v >> 8));
}
void be16(Bytes &b, unsigned v)
{
    b.push_back(static_cast<std::uint8_t>(v >> 8));
    b.push_back(static_cast<std::uint8_t>(v));
}
void le32(Bytes &b, std::uint32_t v)
{
    le16(b, v & 65535);
    le16(b, v >> 16);
}
void be32(Bytes &b, std::uint32_t v)
{
    be16(b, v >> 16);
    be16(b, v & 65535);
}
unsigned u16(std::span<const std::uint8_t> b, std::size_t at, bool little = false)
{
    if (at + 2 > b.size())
    {
        fail("PLC 应答长度不足。");
    }
    return little ? b[at] + 256u * b[at + 1] : 256u * b[at] + b[at + 1];
}
std::uint32_t u32(std::span<const std::uint8_t> b, std::size_t at, bool little = false)
{
    return little ? (u16(b, at + 2, true) << 16) | u16(b, at, true) : (u16(b, at) << 16) | u16(b, at + 2);
}
Bytes swap_words(Bytes b)
{
    for (std::size_t i = 0; i + 1 < b.size(); i += 2)
    {
        std::swap(b[i], b[i + 1]);
    }
    return b;
}
Bytes read_bytes(VendorIo &io, std::size_t count)
{
    if (count > 8192)
    {
        fail("PLC 应答超出请求允许的长度。");
    }
    Bytes out(count);
    if (count)
    {
        checked(io.read(out));
    }
    return out;
}
std::string read_until(VendorIo &io, std::uint8_t delimiter)
{
    std::string s;
    while (s.size() < 4096)
    {
        std::array<std::uint8_t, 1> ch;
        checked(io.read(ch));
        s.push_back(static_cast<char>(ch[0]));
        if (ch[0] == delimiter)
        {
            return s;
        }
    }
    fail("PLC 文本应答缺少结束符或超长。");
}
std::uint8_t checksum(std::string_view s, bool xor_mode = false)
{
    std::uint8_t c{};
    for (unsigned char ch : s)
    {
        c = xor_mode ? (c ^ ch) : static_cast<std::uint8_t>(c + ch);
    }
    return c;
}
void response_code(VendorIo &io, unsigned code)
{
    if (code)
    {
        io.valid_response = true;
        fail("PLC 返回错误码 0x" + digits(code, 4) + "。", ErrorCode::ExecutionBoundaryFailure);
    }
}
Bytes validate_data(Bytes data, bool writing, unsigned count)
{
    if (data.size() != (writing ? 0 : 2u * count))
    {
        fail("PLC 应答数据量与请求不一致。");
    }
    return data;
}
std::string mc_ascii_body(const PlcAddressItem &a, std::span<const std::uint8_t> write)
{
    if (!a.area.empty() && a.area != "D" && a.area != "M")
    {
        fail("MC 地址区限 D 或 M。");
    }
    const bool bit = a.area == "M";
    auto body = std::string(write.empty() ? "0401" : "1401") + (bit ? "0001" : "0000") + (bit ? "M*" : "D*") +
                digits(a.address, 6, 10) + digits(a.quantity, 4);
    if (bit)
    {
        for (std::size_t i = 0; i < write.size(); i += 2)
        {
            unsigned v = u16(write, i);
            if (v > 1)
            {
                fail("M 点只接受 0 或 1。");
            }
            body.push_back(static_cast<char>('0' + v));
        }
    }
    else
    {
        body += hex_text(write);
    }
    return body;
}
Bytes mc_binary_body(const PlcAddressItem &a, std::span<const std::uint8_t> write)
{
    if (!a.area.empty() && a.area != "D" && a.area != "M")
    {
        fail("MC 地址区限 D 或 M。");
    }
    const bool bit = a.area == "M";
    Bytes b;
    le16(b, write.empty() ? 0x0401 : 0x1401);
    le16(b, bit ? 1 : 0);
    le16(b, a.address);
    b.push_back(0);
    b.push_back(bit ? 0x90 : 0xa8);
    le16(b, a.quantity);
    if (bit)
    {
        for (std::size_t i = 0; i < write.size(); i += 2)
        {
            unsigned v = u16(write, i);
            if (v > 1)
            {
                fail("M 点只接受 0 或 1。");
            }
            if (i % 4 == 0)
            {
                b.push_back(static_cast<std::uint8_t>(v << 4));
            }
            else
            {
                b.back() |= static_cast<std::uint8_t>(v);
            }
        }
    }
    else
    {
        auto data = swap_words(Bytes(write.begin(), write.end()));
        b.insert(b.end(), data.begin(), data.end());
    }
    return b;
}
Bytes mc_data(std::span<const std::uint8_t> body, bool ascii, const PlcAddressItem &a, bool writing)
{
    if (writing)
    {
        return validate_data(Bytes(body.begin(), body.end()), true, a.quantity);
    }
    if (a.area != "M")
    {
        return validate_data(ascii ? unhex(as_text(body)) : swap_words(Bytes(body.begin(), body.end())), false, a.quantity);
    }
    if (body.size() != (ascii ? a.quantity : (a.quantity + 1u) / 2))
    {
        fail("MC 位数据长度不符。");
    }
    Bytes out;
    for (unsigned i = 0; i < a.quantity; ++i)
    {
        unsigned bit = ascii ? body[i] - '0' : (i % 2 ? body[i / 2] & 15 : body[i / 2] >> 4);
        if (bit > 1)
        {
            fail("MC 位状态无效。");
        }
        be16(out, bit);
    }
    return out;
}
Bytes melsec_net(VendorIo &io, std::string_view adapter, const PlcAddressItem &a, std::span<const std::uint8_t> write)
{
    const bool ascii = adapter.find(".ascii.") != std::string_view::npos, udp = adapter.ends_with(".udp");
    Bytes header, data;
    if (ascii)
    {
        auto command = "0010" + mc_ascii_body(a, write);
        const std::string route = "00FF03FF00";
        checked(io.send(text_bytes("5000" + route + digits(static_cast<unsigned>(command.size()), 4) + command)));
        if (udp)
        {
            data = checked(io.datagram());
            if (data.size() < 18)
            {
                fail("MC 3E 应答头不完整。");
            }
            header.assign(data.begin(), data.begin() + 18);
            data.erase(data.begin(), data.begin() + 18);
        }
        else
        {
            header = read_bytes(io, 18);
        }
        auto h = as_text(header);
        if (!h.starts_with("D000" + route))
        {
            fail("MC 3E 应答路由错误。");
        }
        auto n = parse_hex(h.substr(14, 4));
        if (!udp)
        {
            data = read_bytes(io, n);
        }
        if (data.size() != n || n < 4)
        {
            fail("MC 3E 应答长度不符。");
        }
        response_code(io, parse_hex(as_text(std::span{data}.first(4))));
        return mc_data(std::span{data}.subspan(4), true, a, !write.empty());
    }
    const Bytes route{0, 0xff, 0xff, 3, 0};
    Bytes req{0x50, 0};
    req.insert(req.end(), route.begin(), route.end());
    auto body = mc_binary_body(a, write);
    le16(req, static_cast<unsigned>(body.size() + 2));
    le16(req, 0x10);
    req.insert(req.end(), body.begin(), body.end());
    checked(io.send(req));
    if (udp)
    {
        data = checked(io.datagram());
        if (data.size() < 9)
        {
            fail("MC 3E 应答头不完整。");
        }
        header.assign(data.begin(), data.begin() + 9);
        data.erase(data.begin(), data.begin() + 9);
    }
    else
    {
        header = read_bytes(io, 9);
    }
    if (header[0] != 0xd0 || header[1] != 0 || !std::equal(route.begin(), route.end(), header.begin() + 2))
    {
        fail("MC 3E 应答路由错误。");
    }
    auto n = u16(header, 7, true);
    if (!udp)
    {
        data = read_bytes(io, n);
    }
    if (n != data.size() || n < 2)
    {
        fail("MC 3E 应答长度错误。");
    }
    response_code(io, u16(data, 0, true));
    return mc_data(std::span{data}.subspan(2), false, a, !write.empty());
}
Bytes fx_serial(VendorIo &io, bool crlf, const PlcAddressItem &a, unsigned station, std::span<const std::uint8_t> write)
{
    if ((!a.area.empty() && a.area != "D") || a.quantity > 64)
    {
        fail("FX 专用串口支持 D 区连续 1～64 个字。");
    }
    const auto route = digits(station, 2) + "FF";
    const auto tail = crlf ? "\r\n" : "";
    auto body =
        route + (write.empty() ? "WR0" : "WW0") + "D" + digits(a.address, 4, 10) + digits(a.quantity, 2) + hex_text(write);
    checked(io.send(text_bytes('\x05' + body + digits(checksum(body), 2) + tail)));
    const auto control = read_bytes(io, 1)[0];
    if (as_text(read_bytes(io, 4)) != route)
    {
        fail("FX 返回站号与请求不符。");
    }
    if (control == 0x15)
    {
        auto reason = parse_hex(as_text(read_bytes(io, 2)));
        if (crlf && as_text(read_bytes(io, 2)) != "\r\n")
        {
            fail("FX 错误应答结束符不正确。");
        }
        response_code(io, reason);
        fail("FX 错误应答。");
    }
    if (!write.empty())
    {
        if (control != 6 || (crlf && as_text(read_bytes(io, 2)) != "\r\n"))
        {
            fail("缺少 FX 写入确认。");
        }
        return {};
    }
    if (control != 2)
    {
        fail("缺少 FX 读应答 STX。");
    }
    auto data = read_until(io, 3);
    if (checksum(route + data) != parse_hex(as_text(read_bytes(io, 2))))
    {
        fail("FX 应答和校验错误。");
    }
    if (crlf && as_text(read_bytes(io, 2)) != "\r\n")
    {
        fail("FX 应答结束符错误。");
    }
    data.pop_back();
    auto result = validate_data(unhex(data), false, a.quantity);
    if (io.before_read_ack) { io.before_read_ack(result); }
    checked(io.send(text_bytes('\x06' + route + tail)));
    return result;
}
Bytes mc_serial(VendorIo &io, bool binary, const PlcAddressItem &a, unsigned station, std::span<const std::uint8_t> write)
{
    if (station > 31)
    {
        fail("MC 串口站号范围为 0 至 31。");
    }
    if (!binary)
    {
        auto route = std::string("F9") + digits(station, 2) + "00FF00";
        auto body = route + mc_ascii_body(a, write) + '\x03';
        checked(io.send(text_bytes('\x02' + body + digits(checksum(body), 2))));
        if (read_bytes(io, 1)[0] != 2)
        {
            fail("MC 3C 应答起始错误。");
        }
        auto data = read_until(io, 3);
        if (!data.starts_with(route))
        {
            fail("MC 3C 应答路由错误。");
        }
        auto content = std::string_view(data).substr(route.size());
        content.remove_suffix(1);
        if (content.starts_with("QNAK"))
        {
            response_code(io, parse_hex(content.substr(4)));
            fail("MC 否定应答。");
        }
        if (!content.starts_with("QACK"))
        {
            fail("MC 3C 缺少确认。");
        }
        content.remove_prefix(4);
        if (!content.empty() && parse_hex(as_text(read_bytes(io, 2))) != checksum(data))
        {
            fail("MC 3C 和校验错误。");
        }
        return mc_data(text_bytes(content), true, a, !write.empty());
    }
    Bytes route{0xf8, static_cast<std::uint8_t>(station), 0, 0xff, 0xff, 3, 0, 0};
    auto body = route;
    auto command = mc_binary_body(a, write);
    body.insert(body.end(), command.begin(), command.end());
    Bytes len;
    le16(len, static_cast<unsigned>(body.size()));
    auto sum = static_cast<unsigned>(len[0] + len[1]);
    Bytes frame{0x10, 2};
    auto stuff = [&](std::uint8_t c) {
        frame.push_back(c);
        if (c == 0x10)
        {
            frame.push_back(c);
        }
    };
    for (auto b : len)
    {
        stuff(b);
    }
    for (auto b : body)
    {
        sum += b;
        stuff(b);
    }
    frame.insert(frame.end(), {0x10, 3});
    // MC protocol reference, format 5 example: the binary frame ends in two ASCII sum digits.
    const auto check_text = digits(sum & 255, 2);
    frame.insert(frame.end(), check_text.begin(), check_text.end());
    checked(io.send(frame));
    if (read_bytes(io, 2) != Bytes{0x10, 2})
    {
        fail("MC 4C 应答头错误。");
    }
    auto unstuff = [&] {
        const auto b = read_bytes(io, 1)[0];
        if (b == 0x10 && read_bytes(io, 1)[0] != 0x10)
        {
            fail("MC 4C 无效转义。");
        }
        return b;
    };
    Bytes size{unstuff(), unstuff()};
    const auto n = u16(size, 0, true);
    if (n > 4096 || n < 12)
    {
        fail("MC 4C 应答长度无效。");
    }
    unsigned check = size[0] + size[1];
    Bytes payload;
    for (unsigned i = 0; i < n; ++i)
    {
        auto b = unstuff();
        check += b;
        payload.push_back(b);
    }
    if (read_bytes(io, 2) != Bytes{0x10, 3} || parse_hex(as_text(read_bytes(io, 2))) != (check & 255))
    {
        fail("MC 4C 和校验或结束符错误。");
    }
    if (!std::equal(route.begin(), route.end(), payload.begin()) || u16(payload, 8, true) != 65535)
    {
        fail("MC 4C 应答路由或标识错误。");
    }
    response_code(io, u16(payload, 10, true));
    return mc_data(std::span{payload}.subspan(12), false, a, !write.empty());
}
Bytes host_link(VendorIo &io, const PlcAddressItem &a, unsigned station, std::span<const std::uint8_t> write)
{
    // C-mode single-frame commands leave room for the data and FCS in a 131-character frame.
    if ((!a.area.empty() && a.area != "DM") || a.quantity > 29 || station > 31)
    {
        fail("Host Link C 模式使用 0～31 站和 DM 区，单帧最多 29 个字。");
    }
    auto prefix = "@" + digits(station, 2, 10) + (write.empty() ? "RD" : "WD");
    auto req = prefix + digits(a.address, 4, 10) + (write.empty() ? digits(a.quantity, 4, 10) : hex_text(write));
    checked(io.send(text_bytes(req + digits(checksum(req, true), 2) + "*\r")));
    auto ack = read_until(io, '\r');
    if (!ack.starts_with(prefix) || !ack.ends_with("*\r") || ack.size() < 11)
    {
        fail("Host Link 应答格式或站号不符。");
    }
    auto body = std::string_view(ack).substr(0, ack.size() - 4);
    if (parse_hex(std::string_view(ack).substr(ack.size() - 4, 2)) != checksum(body, true))
    {
        fail("Host Link FCS 错误。");
    }
    response_code(io, parse_hex(body.substr(5, 2)));
    return validate_data(unhex(body.substr(7)), !write.empty(), a.quantity);
}
Bytes mewtocol(VendorIo &io, const PlcAddressItem &a, unsigned station, std::span<const std::uint8_t> write)
{
    if ((!a.area.empty() && a.area != "D" && a.area != "DT") || !station || station > 99)
    {
        fail("MEWTOCOL-COM 使用 DT 数据区和 1～99 站号。");
    }
    const auto prefix = "%" + digits(station, 2, 10);
    const auto op = write.empty() ? "RD" : "WD";
    auto body = prefix + "#" + op + "D" + digits(a.address, 5, 10) + digits(a.address + a.quantity - 1, 5, 10);
    if (!write.empty())
    {
        body += hex_text(swap_words(Bytes(write.begin(), write.end())));
    }
    if (body.size() + 3 > 118 || 9 + 4 * a.quantity > 118)
    {
        fail("MEWTOCOL 单帧命令超长，应缩短地址块。");
    }
    checked(io.send(text_bytes(body + digits(checksum(body, true), 2) + "\r")));
    auto msg = read_until(io, '\r');
    if (msg.size() < 9 || !msg.starts_with(prefix))
    {
        fail("MEWTOCOL-COM 应答缺少站号或校验。");
    }
    auto s = std::string_view(msg).substr(0, msg.size() - 3);
    if (parse_hex(std::string_view(msg).substr(msg.size() - 3, 2)) != checksum(s, true))
    {
        fail("MEWTOCOL-COM 应答 BCC 错误。");
    }
    if (s[3] == '!')
    {
        response_code(io, parse_hex(s.substr(4, 2)));
        fail("MEWTOCOL 错误应答。");
    }
    if (!s.starts_with(prefix + "$" + op))
    {
        fail("MEWTOCOL 应答命令不符。");
    }
    return validate_data(swap_words(unhex(s.substr(6))), !write.empty(), a.quantity);
}
Bytes yokogawa(VendorIo &io, bool binary, const PlcAddressItem &a, unsigned station, std::span<const std::uint8_t> write)
{
    if ((!a.area.empty() && a.area != "D") || station < 1 || station > 4 || a.quantity > 64 || a.address == 0)
    {
        fail("PC Link 要求 CPU 1～4、D 区从 1 开始、每次 1～64 个字。");
    }
    if (!binary)
    {
        auto cmd = digits(station, 2, 10) + (write.empty() ? "WRD" : "WWR") + "D" + digits(a.address, 5, 10) + "," +
                   digits(a.quantity, 2, 10);
        if (!write.empty())
        {
            cmd += "," + hex_text(write);
        }
        checked(io.send(text_bytes(cmd + "\r\n")));
        auto resp = read_until(io, '\n');
        if (!resp.ends_with("\r\n") || !resp.starts_with("1" + digits(station, 1)))
        {
            fail("PC Link 应答 CPU 或结束符错误。");
        }
        if (resp.substr(2, 2) != "OK")
        {
            io.valid_response = true;
            fail("PC Link 错误应答 " + resp.substr(2));
        }
        return validate_data(unhex(std::string_view(resp).substr(4, resp.size() - 6)), !write.empty(), a.quantity);
    }
    const auto cmd = static_cast<std::uint8_t>(write.empty() ? 0x11 : 0x12);
    Bytes req{cmd, static_cast<std::uint8_t>(station)};
    be16(req, static_cast<unsigned>(8 + write.size()));
    be16(req, 4);
    be32(req, a.address);
    be16(req, a.quantity);
    req.insert(req.end(), write.begin(), write.end());
    checked(io.send(req));
    auto header = read_bytes(io, 4);
    if (header[0] != (cmd | 0x80))
    {
        fail("PC Link 响应码与命令不符。");
    }
    auto data = read_bytes(io, u16(header, 2));
    response_code(io, header[1]);
    return validate_data(std::move(data), !write.empty(), a.quantity);
}
Bytes fins_packet(VendorIo &io, std::span<const std::uint8_t> request, unsigned command)
{
    auto frame = text_bytes("FINS");
    be32(frame, static_cast<unsigned>(8 + request.size()));
    be32(frame, command);
    be32(frame, 0);
    frame.insert(frame.end(), request.begin(), request.end());
    checked(io.send(frame));
    auto header = read_bytes(io, 16);
    if (as_text(std::span{header}.first(4)) != "FINS" || u32(header, 4) < 8)
    {
        fail("FINS/TCP 应答长度或标识错误。");
    }
    auto body = read_bytes(io, u32(header, 4) - 8);
    if (u32(header, 12))
    {
        fail("FINS/TCP 会话错误。");
    }
    if (u32(header, 8) != (command == 0 ? 1u : 2u))
    {
        fail("FINS/TCP 命令返回错误。");
    }
    return body;
}
Bytes fins(VendorIo &io, VendorSession &session, bool tcp, std::uint8_t sid, std::uint8_t station, std::uint8_t local,
           const PlcAddressItem &a, std::span<const std::uint8_t> write)
{
    if (!a.area.empty() && a.area != "DM" && a.area != "WR")
    {
        fail("FINS 当前支持 DM、WR 区。");
    }
    if (tcp && !session.fins_client)
    {
        io.establishing_session = true;
        const auto nodes = fins_packet(io, Bytes(4), 0);
        if (nodes.size() != 8 || u32(nodes, 0) > 254 || u32(nodes, 4) > 254 || !nodes[3] || !nodes[7])
        {
            fail("FINS/TCP 节点协商失败。");
        }
        session.fins_client = nodes[3];
        session.fins_server = nodes[7];
        io.establishing_session = false;
    }
    const auto source = tcp ? session.fins_client : local;
    const auto dest = tcp && !a.unit ? session.fins_server : station;
    if (!source || source > 254 || !dest || dest > 254)
    {
        fail("FINS 节点号范围为 1～254，UDP 本机地址的末段用作源节点号。");
    }
    Bytes req{0x80,
              0,
              2,
              0,
              dest,
              0,
              0,
              source,
              0,
              sid,
              1,
              static_cast<std::uint8_t>(write.empty() ? 1 : 2),
              static_cast<std::uint8_t>(a.area == "WR" ? 0xb1 : 0x82)};
    be16(req, a.address);
    req.push_back(0);
    be16(req, a.quantity);
    req.insert(req.end(), write.begin(), write.end());
    Bytes ack;
    if (tcp)
    {
        ack = fins_packet(io, req, 2);
    }
    else
    {
        checked(io.send(req));
        ack = checked(io.datagram());
    }
    if (ack.size() < 14 || !(ack[0] & 0x40) || ack[4] != source || ack[7] != dest || ack[9] != sid || ack[10] != 1 ||
        ack[11] != req[11])
    {
        fail("FINS 应答与本次请求不匹配。");
    }
    response_code(io, u16(ack, 12));
    return validate_data(Bytes(ack.begin() + 14, ack.end()), !write.empty(), a.quantity);
}
Bytes cip_packet(VendorIo &io, unsigned code, std::uint32_t session, std::uint16_t sequence, std::span<const std::uint8_t> data,
                 std::uint32_t &returned_session)
{
    Bytes header;
    le16(header, code);
    le16(header, static_cast<unsigned>(data.size()));
    le32(header, session);
    le32(header, 0);
    le32(header, sequence);
    le32(header, 0);
    le32(header, 0);
    auto packet = header;
    packet.insert(packet.end(), data.begin(), data.end());
    checked(io.send(packet));
    auto ack = read_bytes(io, 24);
    if (u16(ack, 0, true) != code || !std::equal(header.begin() + 12, header.begin() + 20, ack.begin() + 12) ||
        u32(ack, 8, true) != 0 || (session && u32(ack, 4, true) != session))
    {
        fail("EtherNet/IP 应答会话或上下文错误。");
    }
    returned_session = u32(ack, 4, true);
    return read_bytes(io, u16(ack, 2, true));
}
Bytes logix(VendorIo &io, VendorSession &session, std::uint16_t sequence, const PlcAddressItem &a,
            std::span<const std::uint8_t> write)
{
    if (a.area.empty() || a.area.size() > 120 || std::ranges::any_of(a.area, [](unsigned char c) {
            return !(c == '_' || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'));
        }))
    {
        fail("请输入直接连接控制器上的原子标签名。");
    }
    // Direct, unconnected symbolic access. RegisterSession is scoped to the TCP connection.
    if (!session.cip_session)
    {
        std::uint32_t id{};
        io.establishing_session = true;
        auto ack = cip_packet(io, 0x65, 0, sequence, Bytes{1, 0, 0, 0}, id);
        if (!id || ack != Bytes{1, 0, 0, 0})
        {
            fail("EtherNet/IP 注册会话失败。");
        }
        session.cip_session = id;
        io.establishing_session = false;
    }
    std::uint16_t type{};
    switch (a.value_type)
    {
    case PlcValueType::Int16:
        type = 0xc3;
        break;
    case PlcValueType::UInt16:
        type = 0xc7;
        break;
    case PlcValueType::Int32:
        type = 0xc4;
        break;
    case PlcValueType::UInt32:
        type = 0xc8;
        break;
    case PlcValueType::Float32:
        type = 0xca;
        break;
    default:
        fail("此 Logix 适配器支持 INT、UINT、DINT、UDINT、REAL 原子标签。");
    }
    const unsigned size = (type == 0xc3 || type == 0xc7) ? 2 : 4;
    if (2u * a.quantity % size || (!write.empty() && write.size() != size))
    {
        fail("Logix 标签大小或元素数量不正确。");
    }
    Bytes path{0x91, static_cast<std::uint8_t>(a.area.size())};
    path.insert(path.end(), a.area.begin(), a.area.end());
    if (path.size() % 2)
    {
        path.push_back(0);
    }
    if (a.address)
    {
        path.insert(path.end(), {0x29, 0});
        le16(path, a.address);
    }
    Bytes cip{static_cast<std::uint8_t>(write.empty() ? 0x4c : 0x4d), static_cast<std::uint8_t>(path.size() / 2)};
    cip.insert(cip.end(), path.begin(), path.end());
    if (!write.empty())
    {
        le16(cip, type);
    }
    le16(cip, 2u * a.quantity / size);
    if (!write.empty())
    {
        cip.insert(cip.end(), write.rbegin(), write.rend());
    }
    Bytes cpf{0, 0, 0, 0, 0, 0, 2, 0, 0, 0, 0, 0, 0xb2, 0};
    le16(cpf, static_cast<unsigned>(cip.size()));
    cpf.insert(cpf.end(), cip.begin(), cip.end());
    std::uint32_t ignored{};
    auto ack = cip_packet(io, 0x6f, session.cip_session, sequence, cpf, ignored);
    if (ack.size() < 20 || u16(ack, 6, true) != 2 || u16(ack, 8, true) != 0 || u16(ack, 10, true) != 0 ||
        u16(ack, 12, true) != 0xb2 || u16(ack, 14, true) != ack.size() - 16 || ack[16] != (cip[0] | 0x80))
    {
        fail("Logix CPF 长度或标签应答错误。");
    }
    response_code(io, ack[18]);
    const auto pos = 20u + 2u * ack[19];
    if (pos > ack.size())
    {
        fail("Logix 附加状态长度不符。");
    }
    if (!write.empty())
    {
        return validate_data(Bytes(ack.begin() + pos, ack.end()), true, a.quantity);
    }
    if (u16(ack, pos, true) != type)
    {
        fail("Logix 标签实际数据类型与配置不同。");
    }
    Bytes bytes(ack.begin() + pos + 2, ack.end());
    if (bytes.size() != 2u * a.quantity)
    {
        fail("Logix 应答长度不符。");
    }
    for (std::size_t i = 0; i < bytes.size(); i += size)
    {
        std::reverse(bytes.begin() + i, bytes.begin() + i + size);
    }
    return bytes;
}
} // namespace
core::Result<PlcBytes> vendor_plc_transaction(VendorIo &io, VendorSession &session, std::string_view adapter,
                                              std::uint16_t sequence, std::uint8_t station, const PlcAddressItem &item,
                                              std::span<const std::uint8_t> write, std::uint8_t client_node)
{
    try
    {
        if (adapter.starts_with("visionpro.melsec.3e."))
        {
            return melsec_net(io, adapter, item, write);
        }
        if (adapter == "visionpro.melsec.3c.serial" || adapter == "visionpro.melsec.4c.serial")
        {
            return mc_serial(io, adapter == "visionpro.melsec.4c.serial", item, station, write);
        }
        if (adapter.starts_with("visionpro.melsec.fx"))
        {
            return fx_serial(io, adapter == "visionpro.melsec.fx4.serial", item, station, write);
        }
        if (adapter == "visionpro.omron.hostlink.serial")
        {
            return host_link(io, item, station, write);
        }
        if (adapter == "visionpro.panasonic.mewtocol.serial")
        {
            return mewtocol(io, item, station, write);
        }
        if (adapter.starts_with("visionpro.yokogawa.pclink."))
        {
            return yokogawa(io, adapter == "visionpro.yokogawa.pclink.binary.tcp", item, station, write);
        }
        if (adapter.starts_with("visionpro.omron.fins."))
        {
            return fins(io, session, adapter.ends_with(".tcp"), static_cast<std::uint8_t>(sequence), station, client_node, item,
                        write);
        }
        if (adapter == "visionpro.logix.cip.tcp")
        {
            return logix(io, session, sequence, item, write);
        }
        fail("未配置这种 PLC 的驱动。", core::ErrorCode::MissingCapability);
    }
    catch (Failure &failure)
    {
        return std::move(failure.diagnostic);
    }
}
} // namespace visionpro::infrastructure::detail
