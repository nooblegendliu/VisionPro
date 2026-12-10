#include <visionpro/infrastructure/device_migration.hpp>
#include <visionpro/infrastructure/plc_address.hpp>
#include <visionpro/core/id_factory.hpp>
#include <visionpro/core/schema_id_factory.hpp>
#include <visionpro/core/send_data_schema.hpp>
#include <visionpro/core/send_pattern.hpp>

#include <algorithm>
#include <array>

namespace visionpro::infrastructure {
namespace {
using namespace core;
using namespace workflow;
constexpr std::string_view selection = "plc_address_id", reader = "visionpro.plc.read", writer = "visionpro.plc.write",
    sender = "visionpro.communication.send_data";
template<class Id> Id key(std::string_view text) { return std::get<Id>(SchemaIdFactory::parse<Id>(text)); }
Diagnostic issue(std::string message) { return {ErrorCode::InvalidBinding, Severity::Error, {}, std::move(message)}; }

bool parameter(const Binding& binding, std::string_view name)
{
    const auto id = std::get_if<ParameterId>(&binding.target);
    return id && id->text() == name;
}
std::string source_names(const Binding& binding)
{
    std::string text;
    for (const auto& source : binding.sources) {
        if (!text.empty()) { text += ", "; }
        if (auto p = std::get_if<OutputReference>(&source)) {
            const auto output = std::get_if<OutputId>(&p->output);
            text += "流程 " + p->workflow.to_string() + " / 节点 " + p->node.to_string() + " / " +
                (output ? std::string(output->text()) : "系统输出");
        }
        else if (auto p = std::get_if<ScopedInputReference>(&source)) {
            text += "流程 " + p->workflow.to_string() + (p->group ? " / 组 " + p->group->to_string() : "")
                + " / 输入 " + std::string(p->input.text());
        }
        else if (auto p = std::get_if<GlobalReference>(&source)) { text += "变量 " + p->variable.to_string(); }
        else if (auto p = std::get_if<ResourceReference>(&source)) { text += "资源 " + p->id.to_string(); }
        else if (auto i = std::get<ConfigValue>(source).as_int64()) { text += std::to_string(*i); }
        else { text += "常量"; }
    }
    return text;
}
Result<const ConfigValue*> literal(const Node& node, std::string_view name)
{
    const ConfigValue* value{};
    for (const auto& binding : node.bindings) {
        if (!parameter(binding, name)) { continue; }
        if (value || binding.cardinality != BindingCardinality::SingleSource || binding.conversion != ConversionKind::Exact
            || !binding.availability.accepted_absence.empty() || binding.sources.size() != 1
            || !(value = std::get_if<ConfigValue>(&binding.sources.front()))) {
            return issue("参数 " + std::string(name) + " 含动态来源、重复绑定或特殊取值规则，保留原值。来源：" + source_names(binding));
        }
    }
    return value;
}
Result<std::optional<PlcAddressId>> parse_selection(const ConfigValue* value)
{
    if (!value) { return std::optional<PlcAddressId>{}; }
    auto text = value->as_string();
    if (!text) { return issue("PLC 地址项 ID 必须为字符串。"); }
    if (text->empty()) { return std::optional<PlcAddressId>{}; }
    auto id = IdFactory::parse<PlcAddressId>(*text);
    if (auto error = std::get_if<Diagnostic>(&id)) { return *error; }
    return std::optional{std::get<PlcAddressId>(id)};
}
struct LegacyAddress { PlcFunction function; std::int64_t address, timeout; };
using MaybeAddress = std::optional<LegacyAddress>;
Result<MaybeAddress> legacy(const Node& node, const ToolConfiguration& tool)
{
    if (tool.config_version != 1) { return issue("未知工具配置版本 " + std::to_string(tool.config_version) + "，保留原节点。"); }
    const bool send = tool.type.text() == sender;
    for (const auto& b : node.bindings) {
        const auto p = std::get_if<ParameterId>(&b.target);
        if (p && p->text() != selection && !(send ? p->text() == "settings" : (p->text() == "address" || p->text() == "timeout_ms"))) {
            return issue("未知参数 " + std::string(p->text()) + "，保留原节点。");
        }
    }
    LegacyAddress address{tool.type.text() == reader ? PlcFunction::ReadHolding : PlcFunction::WriteSingle, 0, 1000};
    if (send) {
        const auto settings = literal(node, "settings");
        if (auto error = std::get_if<Diagnostic>(&settings)) { return *error; }
        const auto value = std::get<const ConfigValue*>(settings);
        if (!value) { return MaybeAddress{}; } // The default destination sends raw TCP.
        if (value->type() != send_data_schema::types().settings) { return issue("发送配置版本或字段未知，无法确认寄存器地址。"); }
        const auto field = [&](std::string_view id) { return value->field(key<FieldId>(id)); };
        if (field("destination")->as_enum()->text() != "Device" || field("device_mode")->as_enum()->text() != "ModbusSingleRegister") {
            return MaybeAddress{};
        }
        address.address = *field("register_address")->as_int64();
        address.timeout = *field("timeout_ms")->as_int64();
    } else {
        const auto integer = [&](std::string_view name, std::int64_t fallback) -> Result<std::int64_t> {
            auto found = literal(node, name);
            if (auto error = std::get_if<Diagnostic>(&found)) { return *error; }
            const auto* value = std::get<const ConfigValue*>(found);
            if (!value) { return fallback; }
            if (auto i = value->as_int64()) { return *i; }
            return issue(std::string(name) + " 并非整数，保留原绑定。");
        };
        auto reg = integer("address", 0), timeout = integer("timeout_ms", 1000);
        if (auto error = std::get_if<Diagnostic>(&reg)) { return *error; }
        if (auto error = std::get_if<Diagnostic>(&timeout)) { return *error; }
        address.address = std::get<std::int64_t>(reg);
        address.timeout = std::get<std::int64_t>(timeout);
    }
    if (address.address < 0 || address.address > 65535 || address.timeout < 1 || address.timeout > 60000) {
        return issue("地址 " + std::to_string(address.address) + " 或节点总时限 " + std::to_string(address.timeout) + " ms 超出范围。");
    }
    return MaybeAddress{address};
}
}

Result<std::monostate> validate_send_addresses(const Solution& solution)
{
    for (const auto& flow : solution.workflows) {
        for (const auto& node : flow.nodes) {
            const auto* tool = std::get_if<ToolConfiguration>(&node.configuration);
            if (!tool || tool->type.text() != reader) { continue; }
            auto parsed = plc_node_address(node);
            const auto* selected = std::get_if<std::optional<PlcAddressId>>(&parsed);
            if (!selected || !*selected) { continue; }
            const auto slot = std::ranges::find_if(node.resources, [](const auto& s) { return s.slot.text() == "endpoint"; });
            if (slot == node.resources.end()) { continue; }
            const auto resource = std::ranges::find(solution.resources, slot->resource.id, &ResourceDefinition::id);
            if (resource == solution.resources.end()) { continue; }
            auto endpoint = communication_endpoint(*resource);
            const auto* ep = std::get_if<CommunicationEndpoint>(&endpoint);
            if (!ep || !ep->addresses) { continue; }
            const auto row = std::ranges::find(*ep->addresses, **selected, &PlcAddressItem::id);
            if (row != ep->addresses->end() && (row->quantity != 1 ||
                (row->value_type!=PlcValueType::UInt16 && row->value_type!=PlcValueType::Int16))) {
                auto failure = issue("单值节点「" + flow.name + " / " + node.name + "」要求 16 位单值整数，当前地址「" + row->name + "」，请改绑单值地址。");
                failure.location.resource = resource->id;
                failure.location.node = node.id;
                return failure;
            }
        }
    }
    for (const auto& d : solution.send_definitions) {
        if (!d.address) continue;
        auto r=std::ranges::find(solution.resources,d.device,&ResourceDefinition::id);
        if(r!=solution.resources.end()) {
            auto ep=communication_endpoint(*r);
            if(auto* e=std::get_if<Diagnostic>(&ep)) return *e;
            const auto& table=std::get<CommunicationEndpoint>(ep).addresses;
            if (table) {
                auto row=std::ranges::find(*table,*d.address,&PlcAddressItem::id);
                if(row!=table->end() && row->function!=PlcFunction::ReadHolding) {
                    auto parsed=parse_send_pattern(d.pattern,true);
                    if(auto* error=std::get_if<Diagnostic>(&parsed))return *error;
                    auto type=row->value_type==PlcValueType::String ? DataType::string() :
                        row->value_type==PlcValueType::Float32 ? DataType::real() : DataType::integer();
                    if(std::get<SendPattern>(parsed).fields.front().type==type) continue;
                    auto mismatch=issue("发送定义「"+d.name+"」的参数类型与地址「"+row->name+"」的数据类型不同。");
                    mismatch.location.resource=d.device;return mismatch;
                }
            }
        }
        Diagnostic e{ErrorCode::InvalidResource,Severity::Error,{},"发送定义「"+d.name+"」引用的 PLC 地址不存在或不可写。"};
        e.location.resource=d.device; return e;
    }
    return std::monostate{};
}

ParameterDescriptor plc_address_parameter()
{
    auto empty = std::get<ConfigValue>(ConfigValue::string(""));
    ParameterDescriptor p{key<ParameterId>(selection), "PLC 地址项 ID", DataType::string(), false, empty, {}, {}, {}};
    p.binding.time = BindingTime::SnapshotBuild;
    p.validate_value = [](const ConfigValue& value) -> Result<std::monostate> {
        auto id = parse_selection(&value);
        if (auto error = std::get_if<Diagnostic>(&id)) { return *error; }
        return std::monostate{};
    };
    return p;
}
Result<std::optional<PlcAddressId>> plc_address_selection(std::span<const FixedToolParameter> parameters)
{
    auto p = std::ranges::find(parameters, key<ParameterId>(selection), &FixedToolParameter::id);
    return parse_selection(p == parameters.end() ? nullptr : &p->value);
}
Result<std::optional<PlcAddressId>> plc_node_address(const Node& node)
{
    auto bound = literal(node, selection);
    if (auto error = std::get_if<Diagnostic>(&bound)) { return *error; }
    return parse_selection(std::get<const ConfigValue*>(bound));
}
void set_plc_node_address(Node& node, PlcAddressId id)
{
    const auto* tool = std::get_if<ToolConfiguration>(&node.configuration);
    const bool remove_number = tool && (tool->type.text() == reader || tool->type.text() == writer);
    std::erase_if(node.bindings, [&](const Binding& b) { return parameter(b, selection) || (remove_number && parameter(b, "address")); });
    node.bindings.push_back({key<ParameterId>(selection), {std::get<ConfigValue>(ConfigValue::string(id.to_string()))}});
}

void migrate_plc_devices(Solution& draft, DeviceMigrationReport& report)
{
    for (auto& flow : draft.workflows) {
        for (auto& node : flow.nodes) {
            const auto* tool = std::get_if<ToolConfiguration>(&node.configuration);
            if (!tool || (tool->type.text() != reader && tool->type.text() != writer && tool->type.text() != sender)) { continue; }
            if(tool->type.text()==sender && (tool->send_definition ||
                std::ranges::any_of(node.bindings,[](const Binding& b){return parameter(b,"send_pattern");}))) continue;
            const auto endpoint_slot = [](const NodeResourceBinding& r) { return r.slot.text() == "endpoint"; };
            const auto binding = std::ranges::find_if(node.resources, endpoint_slot);
            const auto source = flow.name + " (" + flow.id.to_string() + ") / " + node.name + " (" + node.id.to_string() + ")";
            auto old = legacy(node, *tool);
            if (binding == node.resources.end()) {
                // A send-to-queue, a variable update and a raw TCP send have no PLC address.
                bool plc = tool->type.text() != sender;
                if (!plc) {
                    auto settings = literal(node, "settings");
                    auto p = std::get_if<const ConfigValue*>(&settings);
                    plc = p && *p && (*p)->type() == send_data_schema::types().settings &&
                        (*p)->field(key<FieldId>("destination"))->as_enum()->text() == "Device" &&
                        (*p)->field(key<FieldId>("device_mode"))->as_enum()->text() == "ModbusSingleRegister";
                }
                if (plc) {
                    report.conflicts.push_back({{}, source, "该寄存器操作尚未关联 PLC 设备，无法把地址归入设备地址表；原配置已保留。"});
                }
                continue;
            }
            const auto id = binding->resource.id;
            const auto conflict = [&](std::string detail) { report.conflicts.push_back({id, source, std::move(detail)}); };
            if (auto error = std::get_if<Diagnostic>(&old)) { conflict(error->message); continue; }
            if (!std::get<MaybeAddress>(old)) { continue; }
            const auto request = *std::get<MaybeAddress>(old);
            auto resource = std::ranges::find(draft.resources, id, &ResourceDefinition::id);
            if (node.resources.size() != 1 || resource == draft.resources.end() || binding->resource.revision
                || std::ranges::count(draft.resources, id, &ResourceDefinition::id) != 1 || binding->resource.kind != ResourceKind::Device) {
                conflict("无法唯一确定关联 PLC 设备，保留原节点。"); continue;
            }
            auto parsed = communication_endpoint(*resource);
            if (auto error = std::get_if<Diagnostic>(&parsed)) { conflict(error->message); continue; }
            auto& device = std::get<DeviceResource>(resource->location);
            auto endpoint = std::get<CommunicationEndpoint>(std::move(parsed));
            auto& table = endpoint.addresses ? *endpoint.addresses : endpoint.addresses.emplace();
            auto selected = plc_node_address(node);
            if (auto error = std::get_if<Diagnostic>(&selected)) { conflict(error->message); continue; }
            if (const auto& choice = std::get<std::optional<PlcAddressId>>(selected)) {
                auto found = std::ranges::find(table, *choice, &PlcAddressItem::id);
                if (found == table.end() || found->function != request.function || found->quantity != 1) { conflict("已选地址项不存在或功能码不匹配：" + choice->to_string()); }
                continue;
            }
            if (device.adapter.text() != "visionpro.modbus.tcp") { conflict("旧数字地址的设备不是 Modbus TCP，无法自动确定等价地址。"); continue; }
            const auto match = [&](const PlcAddressItem& item) { return item.function == request.function && item.address == request.address; };
            const auto equivalent = [&](const PlcAddressItem& item) {
                return match(item) && item.quantity==1 && !item.response_timeout_ms && item.unit.value_or(endpoint.unit)==endpoint.unit &&
                    item.value_type==PlcValueType::UInt16 && item.order==PlcByteOrder::ABCD && item.area.empty();
            };
            const auto same = std::ranges::count_if(table, equivalent);
            const auto label = std::string(request.function == PlcFunction::ReadHolding ? "FC03" : "FC06") + " UInt16 " + std::to_string(request.address);
            if (same > 1 || (same == 0 && std::ranges::any_of(table, match))) {
                std::string detail = "单元 " + std::to_string(endpoint.unit) + "，" + label + "。旧节点仅有总时限 "
                    + std::to_string(request.timeout) + " ms，未单设应答超时。请核对下列同地址项目后选择：";
                for (const auto& candidate : table) {
                    if (!match(candidate)) { continue; }
                    detail += "\n" + candidate.name + "（" + candidate.id.to_string() + "），站号 " + std::to_string(candidate.unit.value_or(endpoint.unit)) + "，类型 " +
                        std::string(std::array{"UInt16","Int16","UInt32","Int32","Float32","String"}.at(static_cast<unsigned>(candidate.value_type))) +
                        "，字序 " + std::array{"ABCD","BADC","CDAB","DCBA"}.at(static_cast<unsigned>(candidate.order)) +
                        "，寄存器数 " + std::to_string(candidate.quantity) + "，应答超时"
                        + (candidate.response_timeout_ms ? " " + std::to_string(*candidate.response_timeout_ms) + " ms" : "未单设") + "。";
                }
                conflict(std::move(detail)); continue;
            }
            auto item = std::ranges::find_if(table, equivalent);
            if (item == table.end()) {
                auto new_id = IdFactory::generate<PlcAddressId>();
                if (auto error = std::get_if<Diagnostic>(&new_id)) { conflict(error->message); continue; }
                table.push_back({std::get<PlcAddressId>(new_id), label, request.function, static_cast<std::uint16_t>(request.address)});
                item = std::prev(table.end());
            }
            auto config = communication_config(endpoint);
            if (auto error = std::get_if<Diagnostic>(&config)) { conflict(error->message); continue; }
            set_plc_node_address(node, item->id);
            device.configuration = std::get<ConfigValue>(std::move(config));
            report.applied.push_back({id, source, "关联单元 " + std::to_string(endpoint.unit) + " 的 " + label
                + "；节点总时限保留 " + std::to_string(request.timeout) + " ms。"});
        }
    }
}
} // namespace visionpro::infrastructure
