#include <visionpro/infrastructure/device_migration.hpp>
#include <visionpro/infrastructure/camera.hpp>
#include <visionpro/infrastructure/communication.hpp>
#include <visionpro/infrastructure/communication_package.hpp>
#include <visionpro/core/communication_adapter.hpp>
#include <visionpro/core/id_factory.hpp>
#include <visionpro/core/send_data_schema.hpp>
#include <visionpro/core/send_pattern.hpp>
#include <visionpro/infrastructure/plc_address.hpp>
#include <algorithm>
#include <map>
#include <set>

namespace visionpro::infrastructure {
using namespace core;
using namespace workflow;

bool has_solution_devices(const Solution& solution)
{
    return std::ranges::any_of(solution.resources,[](const auto& resource) {
        const auto* device=std::get_if<DeviceResource>(&resource.location);
        return device && (is_communication_adapter(device->adapter) || device->adapter.text().starts_with("visionpro.camera."));
    });
}

Result<std::monostate> migrate_camera_ids(Solution& draft, const LegacyCameraNumbers& legacy, bool require_explicit)
{
    const auto failure = [&](ResourceId id, ErrorCode code, std::string text) {
        Diagnostic issue{code, Severity::Error, {}, std::move(text)};
        issue.location.solution = draft.id;
        issue.location.resource = id;
        return issue;
    };
    const auto label = [&](ResourceId id) {
        const auto it = std::ranges::find(draft.resources, id, &ResourceDefinition::id);
        return (it == draft.resources.end() ? std::string{} : it->name + " ") + "[" + id.to_string() + "]";
    };
    // Collect all claims before assigning any number, including disabled byte rules on other targets.
    std::map<ResourceId, std::set<CameraId>> claims;
    for (const auto& r : draft.resources) {
        if (!is_camera_resource(r)) { continue; }
        if (r.camera_id) { claims[r.id].insert(*r.camera_id); }
        else if (require_explicit) {
            return failure(r.id, ErrorCode::InvalidSolutionManifest, "版本 3 相机 " + label(r.id) + " 缺少 camera_id。");
        }
    }
    for (const auto& rule : draft.communication_signals) {
        const auto* signal = std::get_if<CameraStateSignal>(&rule.source);
        if (!signal || !std::holds_alternative<TcpSignalPayload>(rule.output)) { continue; }
        if (const auto it = legacy.find(rule.id); it != legacy.end()) {
            claims[signal->camera].insert(it->second);
        }
    }
    const auto describe = [&](ResourceId id) {
        auto text = "相机 " + label(id);
        for (const auto number : claims.at(id)) { text += "，ID " + std::to_string(number); }
        for (const auto& rule : draft.communication_signals) {
            const auto* edge = std::get_if<CameraStateSignal>(&rule.source);
            if (!edge || edge->camera != id || !std::holds_alternative<TcpSignalPayload>(rule.output)) { continue; }
            text += "。规则「" + rule.name + "」[" + rule.id.to_string() + "]，目标 " + label(rule.device);
            if (const auto it = legacy.find(rule.id); it != legacy.end()) {
                text += "，旧报文 ID " + std::to_string(it->second);
            }
        }
        return text;
    };
    std::map<CameraId, ResourceId> owners;
    for (const auto& [id, values] : claims) {
        if (values.size() != 1) {
            return failure(id, ErrorCode::DuplicateIdentity, "同一相机存在多个编号。" + describe(id));
        }
        const auto [it, inserted] = owners.emplace(*values.begin(), id);
        if (!inserted) {
            return failure(id, ErrorCode::DuplicateIdentity, "多台相机使用相同编号。" + describe(it->second) + "。" + describe(id));
        }
    }
    for (auto& r : draft.resources) {
        if (auto it = claims.find(r.id); it != claims.end()) { r.camera_id = *it->second.begin(); }
    }
    const auto ids = camera_id_catalog(draft);
    if (const auto* d = std::get_if<Diagnostic>(&ids)) { return *d; }
    const auto& numbers = std::get<CameraIdCatalog>(ids);
    for (auto& r : draft.resources) {
        if (const auto it = numbers.find(r.id); it != numbers.end()) { r.camera_id = it->second; }
    }
    if (!draft.frame_grabber_cameras.empty()) return validate_frame_grabber_cameras(draft);
    return std::monostate{};
}

void migrate_plc_read_order(ResourceDefinition& resource, DeviceMigrationReport& report)
{
    auto* device=std::get_if<DeviceResource>(&resource.location);
    if(!device || !is_plc_communication_adapter(device->adapter.text())) return;
    auto parsed=communication_endpoint(resource);
    auto* ep=std::get_if<CommunicationEndpoint>(&parsed);
    if(!ep || !ep->addresses) return;
    std::vector<std::string> names;
    for(auto& row:*ep->addresses) {
        if(row.function==PlcFunction::ReadHolding && row.value_type==PlcValueType::String && row.order!=PlcByteOrder::ABCD) {
            names.push_back(row.name);
            row.order=PlcByteOrder::ABCD;
        }
    }
    if(names.empty()) return;
    auto updated=communication_config(*ep);
    if(auto* issue=std::get_if<Diagnostic>(&updated)) {
        report.conflicts.push_back({resource.id,resource.name,issue->message});
        return;
    }
    device->configuration=std::get<ConfigValue>(std::move(updated));
    for(const auto& name:names) report.applied.push_back({resource.id,resource.name+" / "+name,"字符串读取按线路顺序，已移除读取侧换序。"});
}

void review_device_settings(const Solution& solution,DeviceMigrationReport& report)
{
    std::map<std::pair<std::string,std::string>,const ResourceDefinition*> physical_cameras;
    std::map<std::string,const ResourceDefinition*> endpoints;
    for(const auto& resource:solution.resources) {
        const auto* device=std::get_if<DeviceResource>(&resource.location);
        if(!device) continue;
        const auto problem=[&](std::string detail){
            for(const auto& f:solution.workflows) for(const auto& n:f.nodes)
                if(std::ranges::any_of(n.resources,[&](const auto& b){return b.resource.id==resource.id;}))
                    detail+="\n"+f.name+" / "+n.name;
            report.conflicts.push_back({resource.id,resource.name,std::move(detail)});
        };
        if(is_communication_adapter(device->adapter)) {
            const auto parsed=communication_endpoint(resource);
            const auto* ep=std::get_if<CommunicationEndpoint>(&parsed);
            if(!ep) {problem(std::get<Diagnostic>(parsed).message); continue;}
            if(ep->transport.kind!=CommunicationTransportKind::SimulatedController) {
                const auto target=communication_import_target(resource);
                auto [it,first]=endpoints.emplace(target,&resource);
                if(!first && it->second->location!=resource.location)
                    problem("与「"+it->second->name+"」("+it->second->id.to_string()+") 共用 "+target+"，连接策略或地址定义不同。请核对后统一引用。");
            }
            if(std::ranges::find(solution.pending_tcp_send_review,resource.id)!=solution.pending_tcp_send_review.end())
                problem("旧发送节点添加四字节长度。请在通信管理确认对端接受纯正文：发送 A，线上从 00 00 00 01 41 变为 41。");
            if(!ep->settings) problem("旧设备首次收发时连接。请在通信管理明确启用及自动重连设置。");
            if(is_byte_communication_adapter(device->adapter.text()) && ep->transport.kind!=CommunicationTransportKind::SimulatedController &&
                ep->receive_mode==TcpReceiveMode::Unspecified)
                problem("旧线路使用四字节大端长度头。例如发送 A 原为 00 00 00 01 41，新线路为 41。请按对端选择结束符或按本次读取。");
            if(ep->transport.kind==CommunicationTransportKind::SimulatedController)
                for(auto issue:controller_issues(ep->transport.controller,&solution)) problem(std::move(issue));
        } else if(device->adapter.text().starts_with("visionpro.camera.")) {
            const auto policy=camera_connection_settings(resource);
            if(const auto* settings=std::get_if<std::optional<CameraConnectionSettings>>(&policy); !settings || !*settings)
                problem("请在相机管理明确启用及自动重连设置。");
            const auto base=camera_draft_base_settings(resource);
            if(const auto* b=std::get_if<std::optional<CameraBaseSettings>>(&base); b && *b &&
               (*b)->setup.profile.locator.role==CameraAccessRole::MulticastMonitor)
                for(const auto& name:camera_monitor_writes(**b)) problem("监听角色要求写入 "+name+"，请修改角色或移除该写项。");
            const auto serial=camera_serial(resource);
            if(const auto* s=std::get_if<std::string>(&serial); s && !s->empty()) {
                auto [it,added]=physical_cameras.emplace(std::pair{std::string(device->adapter.text()),*s},&resource);
                if(!added) problem("与「"+it->second->name+"」指向同一相机序列号 "+*s+"。请将引用关联到同一设备定义。");
            }
        }
    }
}

void migrate_device_sends(Solution& solution,DeviceMigrationReport& report)
{
    using send_data_schema::schema_key;
    for(auto& flow:solution.workflows) for(auto& node:flow.nodes) {
        auto* tool=std::get_if<ToolConfiguration>(&node.configuration);
        if(!tool || tool->type.text()!="visionpro.communication.send_data" || tool->send_definition) continue;
        const auto where=flow.name+" / "+node.name;
        const auto endpoint=std::ranges::find_if(node.resources,[](const auto& r){return r.slot.text()=="endpoint";});
        const std::optional<ResourceId> device=endpoint!=node.resources.end()?std::optional{endpoint->resource.id}:std::nullopt;
        const auto conflict=[&](std::string message){report.conflicts.push_back({device,where,std::move(message)+" 请在节点选择方案发送定义。"});};
        const ConfigValue *settings=nullptr,*format=nullptr;
        bool unsupported=false;
        for(const auto& binding:node.bindings) {
            const auto* p=std::get_if<ParameterId>(&binding.target);
            if(!p || p->text()=="plc_address_id") continue;
            const auto* literal=binding.sources.size()==1?std::get_if<ConfigValue>(&binding.sources.front()):nullptr;
            if(!literal || binding.cardinality!=BindingCardinality::SingleSource || binding.conversion!=ConversionKind::Exact ||
                !binding.availability.accepted_absence.empty()) {unsupported=true;continue;}
            if(p->text()=="settings" && !settings) settings=literal;
            else if(p->text()=="send_pattern" && !format) format=literal;
            else unsupported=true;
        }
        const auto field=[](const ConfigValue& value,std::string_view name)->const ConfigValue& {
            return *value.field(schema_key<FieldId>(name));
        };
        if(settings && settings->type()!=send_data_schema::types().settings) { conflict("无法解释旧发送配置。");continue; }
        if(format && !format->as_string()) {conflict("旧发送格式不是字符串。");continue;}
        const bool has_pattern=format && !format->as_string()->empty();
        if(settings && field(*settings,"destination").as_enum()->text()!="Device" && !has_pattern) continue;
        if(unsupported || tool->config_version!=1) { conflict("旧发送节点含无法等价迁移的参数或动态来源。");continue;}
        if(!device || node.resources.size()!=1) { conflict("未确定唯一目标通信设备。");continue; }
        if(endpoint->resource.revision) {conflict("设备引用固定了旧资源版本。");continue;}
        const auto r=std::ranges::find(solution.resources,*device,&ResourceDefinition::id);
        const auto* target=r==solution.resources.end()?nullptr:std::get_if<DeviceResource>(&r->location);
        if(!target || !is_communication_adapter(target->adapter)) {conflict("目标通信设备不存在。");continue;}
        const bool plc=is_plc_communication_adapter(target->adapter.text());
        auto address=plc_node_address(node);
        const auto* selected=std::get_if<std::optional<PlcAddressId>>(&address);
        if(!selected || plc!=selected->has_value()) {conflict("设备协议与所选 PLC 写地址不一致。");continue;}
        std::string pattern="{data.message:text}";
        std::optional<std::string> separator=plc?std::nullopt:std::optional<std::string>{""};
        unsigned timeout=1000;
        if(has_pattern) {
            pattern=*format->as_string(); separator.reset();
        } else if(settings) {
            if((field(*settings,"device_mode").as_enum()->text()=="ModbusSingleRegister")!=plc) {conflict("旧发送协议与目标设备不符。");continue;}
            const auto& rows=*field(*settings,"rows").elements();
            if(rows.size()!=1 || *field(*settings,"string_hex").as_bool() || *field(*settings,"ignore_invalid").as_bool()) {
                conflict("旧发送依赖多行、十六进制解码或缺值跳过。");continue;
            }
            const auto& row=rows.front();
            const auto id=*field(row,"id").as_string();
            const auto kind=field(row,"type").as_enum()->text(),op=field(row,"processing").as_enum()->text();
            const auto precision=*field(row,"precision").as_int64();
            std::string type;
            if(!*field(row,"optional").as_bool()) {
                if(kind=="String" && (op=="Original" || op=="ToString")) type="text";
                else if(kind=="Binary" && op=="Original") type="bytes";
                else if(kind=="Integer" && (plc?op=="Original":op=="ToString")) type="int";
                else if(kind=="Real" && op=="ToString" && precision>=0 && precision<=9) type="fixed"+std::to_string(precision);
            }
            if(type.empty()) {conflict("输入「"+id+"」的类型、缺值或处理方式 "+std::string(op)+" 无法等价表达。");continue;}
            pattern="{"+id+":"+type+"}";
            timeout=static_cast<unsigned>(*field(*settings,"timeout_ms").as_int64());
        } else if(plc) {conflict("旧节点缺少 PLC 输出类型。");continue;}
        auto parsed=parse_send_pattern(pattern,plc);
        if(const auto* issue=std::get_if<Diagnostic>(&parsed)) {conflict(issue->message);continue;}
        auto existing=std::ranges::find_if(solution.send_definitions,[&](const auto& d){
            return d.device==*device && d.pattern==pattern && d.address==*selected && d.timeout_ms==timeout;
        });
        if(existing==solution.send_definitions.end()) {
            auto id=IdFactory::generate<SendDefinitionId>();
            if(const auto* issue=std::get_if<Diagnostic>(&id)) {conflict(issue->message);continue;}
            solution.send_definitions.push_back({std::get<SendDefinitionId>(id),where,*device,pattern,*selected,separator,timeout});
            existing=std::prev(solution.send_definitions.end());
        }
        tool->send_definition=existing->id;
        node.resources.clear();
        std::erase_if(node.bindings,[](const auto& b){return std::holds_alternative<ParameterId>(b.target);});
        report.applied.push_back({device,where,"已绑定方案发送定义「"+existing->name+"」，保留输入及 "+std::to_string(timeout)+" ms 操作时限。"});
    }
}

Result<std::monostate> validate_device_design(const Solution& solution)
{
    if(!has_solution_devices(solution)) return std::monostate{};
    DeviceMigrationReport report;
    review_device_settings(solution,report);
    auto draft=solution;
    for(auto& resource:draft.resources) migrate_plc_read_order(resource,report);
    migrate_camera_devices(draft,report);
    migrate_plc_devices(draft,report);
    migrate_device_sends(draft,report);
    if(report.conflicts.empty() && report.applied.empty()) return std::monostate{};
    std::string text="设备配置待迁移";
    for(const auto& item:report.conflicts) text+="\n"+item.source+"："+item.detail;
    for(const auto& item:report.applied) text+="\n"+item.source+"：请应用迁移，"+item.detail;
    Diagnostic error{ErrorCode::InvalidResource,Severity::Error,{},std::move(text)};
    error.location.solution=solution.id;
    return error;
}
}
