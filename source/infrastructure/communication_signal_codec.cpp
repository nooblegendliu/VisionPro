#include "communication_signal_codec.hpp"
#include <visionpro/core/text.hpp>
#include <visionpro/workflow/communication_event.hpp>

namespace visionpro::infrastructure::detail {
using namespace core;
using namespace workflow;

Json encode_communication_signal(const CommunicationSignalRule& rule)
{
    Json source, output;
    if (const auto* load = std::get_if<SolutionLoadedSignal>(&rule.source)) {
        source = {{"kind", "solution_loaded"}, {"delay_ms", load->delay_ms}};
    } else if (const auto* flow = std::get_if<WorkflowStateSignal>(&rule.source)) {
        source = {{"kind", flow->state == WorkflowSignalState::Busy ? "workflow_busy" : "workflow_idle"},
            {"workflow", write_id(flow->workflow)}, {"wire_id", flow->wire_id}};
    } else if (const auto* camera = std::get_if<CameraStateSignal>(&rule.source)) {
        source = {{"kind", camera->state == CameraSignalState::Connected ? "camera_connected" : "camera_disconnected"},
            {"camera", write_id(camera->camera)}};
    } else { source = {{"kind", "heartbeat"}, {"interval_ms", std::get<HeartbeatSignal>(rule.source).interval_ms}}; }
    if (const auto* tcp = std::get_if<TcpSignalPayload>(&rule.output)) {
        output = {{"kind", "tcp_raw"}, {"bytes", encode_hex(tcp->bytes)}};
        if (!tcp->separator.empty()) { output["separator"] = encode_hex(tcp->separator); }
        if (!tcp->terminator.empty()) { output["terminator"] = encode_hex(tcp->terminator); }
        if (tcp->alternate) { output["alternate"] = encode_hex(*tcp->alternate); }
    } else {
        const auto& plc = std::get<PlcSignalPayload>(rule.output);
        output = {{"kind", "plc_write_single"}, {"address", write_id(plc.address)}, {"value", plc.value}};
        if(plc.typed_value) output["typed_value"]=*plc.typed_value;
        if(plc.typed_alternate) output["typed_alternate"]=*plc.typed_alternate;
        if (plc.alternate) { output["alternate"] = *plc.alternate; }
    }
    return {{"id", write_id(rule.id)}, {"name", rule.name}, {"enabled", rule.enabled}, {"device", write_id(rule.device)},
        {"source", std::move(source)}, {"output", std::move(output)}};
}

CommunicationSignalRule decode_communication_signal(const Reader& input)
{
    input.object({"id", "name", "enabled", "device", "source", "output"});
    const auto s = input.field("source"), kind = s.field("kind");
    decltype(CommunicationSignalRule::source) source;
    const auto name = kind.text();
    if (name == "solution_loaded") {
        s.object({"kind", "delay_ms"}); source = SolutionLoadedSignal{s.field("delay_ms").u32()};
    } else if (name == "workflow_busy" || name == "workflow_idle") {
        s.object({"kind", "workflow", "wire_id"});
        source = WorkflowStateSignal{name == "workflow_busy" ? WorkflowSignalState::Busy : WorkflowSignalState::Idle,
            read_id<WorkflowId>(s.field("workflow")), s.field("wire_id").u32()};
    } else if (name == "camera_connected" || name == "camera_disconnected") {
        s.object({"kind", "camera", "wire_id"});
        source = CameraStateSignal{name == "camera_connected" ? CameraSignalState::Connected : CameraSignalState::Disconnected,
            read_id<ResourceId>(s.field("camera"))};
        // Legacy .vpcomm packages may carry the source solution's number.
        // A remapped reference always uses the destination solution's number.
        if (s.contains("wire_id")) { (void)s.field("wire_id").u32(); }
    } else if (name == "heartbeat") {
        s.object({"kind", "interval_ms"}); source = HeartbeatSignal{s.field("interval_ms").u32()};
    } else { kind.fail(ErrorCode::UnsupportedSolutionContent, "无法识别的状态通知或心跳条件。"); }

    const auto o = input.field("output"), type = o.field("kind");
    decltype(CommunicationSignalRule::output) output;
    if (type.text() == "tcp_raw") {
        o.object({"kind", "bytes", "separator", "terminator", "alternate"});
        const auto bytes = [&](std::string_view field) {
            const auto value = o.field(field);
            const auto hex = value.text();
            if (hex.size() > 2 * communication_event_max_bytes) { value.fail(ErrorCode::SizeOverflow, "TCP 数据超过 64 KiB。"); }
            auto decoded = decode_hex(hex);
            if (!decoded) { value.fail(ErrorCode::InvalidValue, "TCP 数据需要偶数个十六进制字符。"); }
            return std::move(*decoded);
        };
        TcpSignalPayload data{bytes("bytes")};
        if (o.contains("separator")) { data.separator = bytes("separator"); }
        if (o.contains("terminator")) { data.terminator = bytes("terminator"); }
        if (o.contains("alternate")) { data.alternate = bytes("alternate"); }
        output = std::move(data);
    } else if (type.text() == "plc_write_single") {
        o.object({"kind", "address", "value", "alternate","typed_value","typed_alternate"});
        const auto number = [&](std::string_view field) {
            const auto value = o.field(field);
            const auto n = value.u32();
            if (n > 65535) { value.fail(ErrorCode::ConstraintViolation, "FC06 单寄存器数值必须为 0～65535。"); }
            return static_cast<std::uint16_t>(n);
        };
        PlcSignalPayload data{read_id<PlcAddressId>(o.field("address")), number("value")};
        if(o.contains("typed_value")) data.typed_value=std::string(o.field("typed_value").text());
        if(o.contains("typed_alternate")) data.typed_alternate=std::string(o.field("typed_alternate").text());
        if (o.contains("alternate")) { data.alternate = number("alternate"); }
        output = data;
    } else { type.fail(ErrorCode::UnsupportedSolutionContent, "无法识别的状态通知或心跳发送方式。"); }
    return {read_id<CommunicationSignalId>(input.field("id")), std::string(input.field("name").text()), input.field("enabled").boolean(),
        read_id<ResourceId>(input.field("device")), std::move(source), std::move(output)};
}
}
