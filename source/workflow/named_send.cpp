#include <visionpro/core/communication_adapter.hpp>
#include <visionpro/workflow/named_send.hpp>
#include <visionpro/core/schema_id_factory.hpp>
#include <visionpro/core/send_pattern.hpp>
#include <algorithm>
#include <set>

namespace visionpro::workflow {
using namespace core;
namespace {
Diagnostic issue(std::string msg) { return {ErrorCode::InvalidResource, Severity::Error, {}, std::move(msg)}; }
template<class Id> Id key(std::string_view s) { return std::get<Id>(SchemaIdFactory::parse<Id>(s)); }

Diagnostic parameter_issue(Diagnostic diagnostic, const Solution& solution, const SendDefinition& definition,
    std::string_view parameter, std::optional<NodeId> node = {})
{
    diagnostic.location.solution = solution.id;
    diagnostic.location.resource = definition.device;
    diagnostic.location.node = node;
    diagnostic.location.parameter = key<ParameterId>(parameter);
    diagnostic.message = "发送定义 " + definition.id.to_string() + "：" + diagnostic.message;
    return diagnostic;
}
}
Result<std::monostate> validate_send_definitions(const Solution& s)
{
    std::set<SendDefinitionId> ids;
    for (const auto& d : s.send_definitions) {
        auto it = std::ranges::find(s.resources,d.device,&ResourceDefinition::id);
        const auto* device = it == s.resources.end() ? nullptr : std::get_if<DeviceResource>(&it->location);
        if (!device || !(d.address ? is_plc_communication_adapter(device->adapter.text()) : is_byte_communication_adapter(device->adapter.text())))
            return issue("发送定义「"+d.name+"」的目标设备或协议不匹配。");
        if (d.name.empty() || !ids.insert(d.id).second) return issue("发送定义缺少名称或标识重复。");
        if(d.timeout_ms==0 || d.timeout_ms>60000) return issue("发送定义的操作超时应为 1 至 60000 ms。");
        auto parsed = parse_send_pattern(d.pattern, d.address.has_value());
        if (auto* e = std::get_if<Diagnostic>(&parsed)) return parameter_issue(std::move(*e), s, d, "send_pattern");
        if(d.direct_separator) {
            const auto& pattern=std::get<SendPattern>(parsed);
            const bool separated=!d.direct_separator->empty();
            const auto count=pattern.fields.size();
            if(d.address || !count || pattern.parts.size()!=count+(separated?count-1:0))
                return issue("直接输出「"+d.name+"」的参数顺序或分隔符与发送格式不符。");
            for(std::size_t i=0;i<count;++i) {
                const auto index=separated?2*i:i;
                const auto* field=std::get_if<std::size_t>(&pattern.parts[index]);
                const auto* between=(separated && i)?std::get_if<std::string>(&pattern.parts[index-1]):nullptr;
                if(!field || *field!=i || (separated && i && (!between || *between!=*d.direct_separator)))
                    return issue("直接输出「"+d.name+"」的参数顺序或分隔符与发送格式不符。");
            }
        }
    }
    for (const auto& f : s.workflows) for (const auto& n : f.nodes) {
        auto* t=std::get_if<ToolConfiguration>(&n.configuration);
        if (t && t->send_definition && (t->type.text()!="visionpro.communication.send_data" || !ids.contains(*t->send_definition))) {
            auto e=issue("发送节点「"+f.name+" / "+n.name+"」引用的定义不存在或不适用。");
            e.location.workflow=f.id; e.location.node=n.id; return e;
        }
    }
    return std::monostate{};
}
Result<std::monostate> project_named_send(Node& n, const Solution& s)
{
    const auto* tool = std::get_if<ToolConfiguration>(&n.configuration);
    if (!tool || !tool->send_definition) return std::monostate{};
    auto it = std::ranges::find(s.send_definitions,*tool->send_definition,&SendDefinition::id);
    if (tool->type.text() != "visionpro.communication.send_data" || it == s.send_definitions.end()) {
        auto e = issue("节点「"+n.name+"」引用的发送定义无效。"); e.location.node=n.id; return e;
    }
    const auto& d = *it;
    // Binding edits can project a single node before the draft has been
    // validated. Check all text before changing the node's editable fields.
    auto pattern = ConfigValue::string(d.pattern);
    if (auto* e = std::get_if<Diagnostic>(&pattern)) return parameter_issue(std::move(*e), s, d, "send_pattern", n.id);
    std::optional<ConfigValue> address;
    if (d.address) {
        auto value = ConfigValue::string(d.address->to_string());
        if (auto* e = std::get_if<Diagnostic>(&value)) return parameter_issue(std::move(*e), s, d, "plc_address_id", n.id);
        address = std::get<ConfigValue>(std::move(value));
    }
    std::erase_if(n.bindings,[](const Binding& b) { return std::holds_alternative<ParameterId>(b.target); });
    n.resources = {{key<SchemaId>("endpoint"), {d.device,ResourceKind::Device}}};
    n.bindings.push_back({key<ParameterId>("send_pattern"), {std::get<ConfigValue>(std::move(pattern))}});
    n.bindings.push_back({key<ParameterId>("send_timeout_ms"),{ConfigValue::integer(d.timeout_ms)}});
    if (address) n.bindings.push_back({key<ParameterId>("plc_address_id"), {std::move(*address)}});
    return std::monostate{};
}
Result<std::monostate> project_named_sends(Solution& s)
{
    for (auto& flow : s.workflows) for (auto& node : flow.nodes) {
        auto res = project_named_send(node,s);
        if (auto* err = std::get_if<Diagnostic>(&res)) {
            err->location.workflow = flow.id;
            return std::move(*err);
        }
    }
    return std::monostate{};
}
}
