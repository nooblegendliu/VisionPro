#include <visionpro/core/communication_adapter.hpp>
#include <visionpro/workflow/model.hpp>
#include <visionpro/core/text.hpp>
#include <algorithm>

namespace visionpro::workflow {

core::Result<std::monostate> validate_communication_signal_shape(const Solution& solution, const CommunicationSignalRule& rule)
{
    using namespace core;
    const auto fail = [&](ErrorCode code, std::string message) {
        Diagnostic d{code, Severity::Error, {}, "通信通知 " + rule.name + " [" + rule.id.to_string() + "] " + message};
        d.location.solution = solution.id; d.location.resource = rule.device;
        return d;
    };
    if (rule.name.empty() || rule.name.find('\0') != std::string::npos || !is_valid_utf8(rule.name)) {
        return fail(ErrorCode::InvalidModel, "需要有效的通知名称。");
    }
    const auto device = [&](ResourceId id) -> const DeviceResource* {
        const auto it = std::ranges::find(solution.resources, id, &ResourceDefinition::id);
        return it != solution.resources.end() && it->kind == ResourceKind::Device ? std::get_if<DeviceResource>(&it->location) : nullptr;
    };
    const auto* destination = device(rule.device);
    if (!destination) { return fail(ErrorCode::ResourceNotFound, "发送目标必须是方案内的通信设备。"); }
    const auto* tcp = std::get_if<TcpSignalPayload>(&rule.output);
    if (!(tcp ? is_byte_communication_adapter(destination->adapter.text()) : is_plc_communication_adapter(destination->adapter.text()))) {
        return fail(ErrorCode::ResourceKindMismatch, "发送方式与目标设备协议不符。");
    }
    const auto* flow = std::get_if<WorkflowStateSignal>(&rule.source);
    const auto* camera = std::get_if<CameraStateSignal>(&rule.source);
    const auto* heartbeat = std::get_if<HeartbeatSignal>(&rule.source);
    if (flow && (!find_workflow(solution, flow->workflow) ||
        (flow->state != WorkflowSignalState::Busy && flow->state != WorkflowSignalState::Idle))) {
        auto d = fail(ErrorCode::UnknownTarget, "流程不存在或选择的忙闲状态无效。");
        d.location.workflow = flow->workflow; return d;
    }
    if (camera) {
        const auto* src = device(camera->camera);
        if (!src || (src->adapter.text() != "visionpro.camera.simulated" && src->adapter.text() != "visionpro.camera.mvs") ||
            (camera->state != CameraSignalState::Connected && camera->state != CameraSignalState::Disconnected)) {
            auto d = fail(ErrorCode::InvalidResource, "相机不存在或连接状态无效，来源 " + camera->camera.to_string());
            return d;
        }
    }
    if (heartbeat && !heartbeat->interval_ms) { return fail(ErrorCode::ConstraintViolation, "心跳周期必须大于 0 ms。"); }
    if (tcp) {
        if ((!flow && !camera && !tcp->separator.empty()) || ((heartbeat || camera) && !tcp->terminator.empty()) || (!heartbeat && tcp->alternate)) {
            return fail(ErrorCode::InvalidModel, "分隔符仅用于状态编号。独立结束符仅用于方案加载和流程状态。仅心跳可交替发送两组原始数据。");
        }
        const auto limit = communication_event_max_bytes;
        if (tcp->bytes.size() > limit || tcp->separator.size() > limit || tcp->terminator.size() > limit) {
            return fail(ErrorCode::SizeOverflow, "TCP 发送数据超过 64 KiB。");
        }
        const auto count = tcp->bytes.size() + tcp->separator.size() + tcp->terminator.size()
            + (flow ? std::to_string(flow->wire_id).size() : camera ? std::to_string(camera->wire_id).size() : 0);
        if (count == 0 || count > limit || (tcp->alternate && (tcp->alternate->empty() || tcp->alternate->size() > limit))) {
            return fail(ErrorCode::ConstraintViolation, "每条完整 TCP 数据必须为 1～65536 字节，包括编号和附加字符。");
        }
    } else if (!heartbeat && (std::get<PlcSignalPayload>(rule.output).alternate || std::get<PlcSignalPayload>(rule.output).typed_alternate)) {
        return fail(ErrorCode::InvalidModel, "仅心跳可交替写入两组寄存器数值。");
    }
    for (const auto& other : solution.communication_signals) {
        if (other.id == rule.id || other.device != rule.device) { continue; }
        if (heartbeat && std::holds_alternative<HeartbeatSignal>(other.source)) {
            const auto* first = std::get_if<PlcSignalPayload>(&rule.output), *second = std::get_if<PlcSignalPayload>(&other.output);
            if ((tcp && !second) || (first && second && first->address == second->address)) {
                return fail(ErrorCode::DuplicateIdentity, "该设备或 PLC 地址已配置心跳 " + other.name + "。");
            }
        }
        if (!tcp || !std::holds_alternative<TcpSignalPayload>(other.output)) { continue; }
        const auto* f = std::get_if<WorkflowStateSignal>(&other.source);
        const auto* c = std::get_if<CameraStateSignal>(&other.source);
        if ((flow && f && ((f->workflow == flow->workflow) != (f->wire_id == flow->wire_id))) ||
            (camera && c && ((c->camera == camera->camera) != (c->wire_id == camera->wire_id)))) {
            return fail(ErrorCode::DuplicateIdentity, "同一 TCP 目的设备的同类状态报文中，每个来源应对应独立且一致的数字 ID。冲突规则 " + other.name);
        }
    }
    return std::monostate{};
}

} // namespace visionpro::workflow
