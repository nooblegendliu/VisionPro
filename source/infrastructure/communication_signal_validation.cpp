#include <visionpro/infrastructure/communication_signal_validation.hpp>
#include <visionpro/infrastructure/camera.hpp>
#include <visionpro/infrastructure/communication.hpp>
#include <algorithm>

namespace visionpro::infrastructure {

core::Result<std::monostate> validate_communication_signal(const workflow::Solution& solution,
    const workflow::CommunicationSignalRule& rule)
{
    using namespace core;
    using namespace workflow;
    if (auto shape = validate_communication_signal_shape(solution, rule); std::holds_alternative<Diagnostic>(shape)) { return shape; }
    if (const auto* camera = std::get_if<CameraStateSignal>(&rule.source)) {
        const auto source = std::ranges::find(solution.resources, camera->camera, &ResourceDefinition::id);
        const auto serial = camera_serial(*source);
        if (const auto* d = std::get_if<Diagnostic>(&serial)) { return *d; }
    }
    const auto device = std::ranges::find(solution.resources, rule.device, &ResourceDefinition::id);
    const auto endpoint = communication_endpoint(*device);
    if (const auto* d = std::get_if<Diagnostic>(&endpoint)) { return *d; }
    const auto* plc = std::get_if<PlcSignalPayload>(&rule.output);
    if (!plc) { return std::monostate{}; }
    const auto fail = [&](ErrorCode code, std::string reason) {
        Diagnostic d{code, Severity::Error, {}, "通信通知 " + rule.name + " 的 PLC 目标地址 " + plc->address.to_string() + " " + reason};
        d.location.solution = solution.id; d.location.resource = rule.device;
        return d;
    };
    const auto& rows = std::get<CommunicationEndpoint>(endpoint).addresses;
    if (!rows) { return fail(ErrorCode::ResourceNotFound, "所在设备未定义地址表。"); }
    const auto row = std::ranges::find(*rows, plc->address, &PlcAddressItem::id);
    if (row == rows->end()) { return fail(ErrorCode::ResourceNotFound, "不在目标设备的地址表中。"); }
    if (row->function == PlcFunction::ReadHolding) { return fail(ErrorCode::ResourceKindMismatch, "需要选择可写地址。"); }
    std::vector<std::string> values{plc->typed_value.value_or(std::to_string(plc->value))};
    if(plc->typed_alternate) values.push_back(*plc->typed_alternate);
    else if(plc->alternate) values.push_back(std::to_string(*plc->alternate));
    for(const auto& value:values) {
        auto typed=parse_plc_value(*row,value);
        if(auto* d=std::get_if<Diagnostic>(&typed)) return *d;
        auto encoded=encode_plc_value(*row,std::get<PlcValue>(typed));
        if(auto* d=std::get_if<Diagnostic>(&encoded)) return *d;
    }
    if (std::holds_alternative<HeartbeatSignal>(rule.source)) {
        for (const auto& other : solution.communication_signals) {
            const auto* dest = std::get_if<PlcSignalPayload>(&other.output);
            if (other.id == rule.id || other.device != rule.device || !dest || !std::holds_alternative<HeartbeatSignal>(other.source)) { continue; }
            const auto alias = std::ranges::find(*rows, dest->address, &PlcAddressItem::id);
            if (alias != rows->end() && alias->unit.value_or(std::get<CommunicationEndpoint>(endpoint).unit)==row->unit.value_or(std::get<CommunicationEndpoint>(endpoint).unit) && alias->area == row->area && alias->address < row->address + row->quantity && row->address < alias->address + alias->quantity) {
                return fail(ErrorCode::DuplicateIdentity, "与已有心跳写入同一寄存器，冲突规则 " + other.name);
            }
        }
    }
    return std::monostate{};
}

}
