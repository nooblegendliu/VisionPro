#include <visionpro/infrastructure/device_migration.hpp>
#include <visionpro/core/communication_adapter.hpp>
#include <visionpro/infrastructure/communication_package.hpp>
#include <visionpro/infrastructure/communication.hpp>
#include <visionpro/infrastructure/communication_event_validation.hpp>
#include <visionpro/infrastructure/communication_signal_validation.hpp>
#include <visionpro/infrastructure/plc_address.hpp>
#include <visionpro/workflow/named_send.hpp>
#include "communication_signal_codec.hpp"
#include "resource_codec.hpp"
#include "solution_codec.hpp"
#include "value_codec.hpp"

namespace visionpro::infrastructure {
using namespace core;
using namespace workflow;
using namespace detail;
namespace {
bool endpoint(const ResourceDefinition& resource)
{
    const auto* device=std::get_if<DeviceResource>(&resource.location);
    return device && (is_byte_communication_adapter(device->adapter.text()) || is_plc_communication_adapter(device->adapter.text()));
}
bool camera(const ResourceDefinition& resource)
{
    return is_camera_resource(resource);
}
template<class T, class Id>
const T* lookup(const std::vector<T>& items, const Id& id)
{
    const auto it=std::ranges::find(items,id,&T::id);
    return it==items.end()?nullptr:&*it;
}
Diagnostic problem(std::string text)
{
    return {ErrorCode::InvalidResource,Severity::Error,{},std::move(text)};
}
void check(Result<std::monostate> result)
{
    if (auto* error=std::get_if<Diagnostic>(&result)) throw CodecError{std::move(*error)};
}
Result<std::monostate> validate_package_sends(const Solution& host,std::span<const SendDefinition> definitions)
{
    // A portable send definition depends on its endpoint, not on unrelated nodes in the editing draft.
    Solution config{host.id,host.name,host.format_version,host.revision};
    for(const auto& resource:host.resources) if(endpoint(resource)) config.resources.push_back(resource);
    config.send_definitions.assign(definitions.begin(),definitions.end());
    auto valid=validate_send_definitions(config);
    if(auto* d=std::get_if<Diagnostic>(&valid)) return *d;
    return validate_send_addresses(config);
}
template<class T, class ReaderFn>
std::vector<T> read_unique(const Reader& reader,ReaderFn decode)
{
    auto rows=read_array<T>(reader,decode);
    std::set<decltype(T::id)> ids;
    for (const auto& row:rows) if (!ids.insert(row.id).second)
        reader.fail(ErrorCode::InvalidSolutionManifest,"通信配置包含重复标识。");
    return rows;
}
template<class Id>
Id remapped(const std::map<Id,Id>& choices,const Id& id)
{
    const auto it=choices.find(id);
    return it==choices.end()?id:it->second;
}
template<class T>
std::string difference(const T& source,const T& dest,auto encode)
{
    const auto from=encode(source), to=encode(dest);
    std::string msg;
    for (const auto& [key,value]:from.items()) {
        if (!to.contains(key) || to.at(key)!=value)
            msg+=key+"  包内 "+value.dump()+"  当前 "+(to.contains(key)?to.at(key).dump():"—")+"\n";
    }
    for (const auto& [key,value]:to.items())
        if (!from.contains(key)) msg+=key+"  包内 —  当前 "+value.dump()+"\n";
    return msg;
}
}

std::string communication_import_target(const ResourceDefinition& resource)
{
    const auto result = communication_endpoint(resource);
    const auto* ep = std::get_if<CommunicationEndpoint>(&result);
    if (!ep) return resource.name;
    const auto& t = ep->transport;
    const auto remote = ep->host + ":" + std::to_string(ep->port);
    const auto local = t.local_host + ":" + std::to_string(t.local_port);
    std::string target;
    switch (t.kind) {
    case CommunicationTransportKind::TcpClient: target = remote; break;
    case CommunicationTransportKind::TcpServer: target = local + " → " + t.server_target + ":" + std::to_string(t.server_target_port); break;
    case CommunicationTransportKind::Udp: target = local + " → " + remote; break;
    case CommunicationTransportKind::Serial: target = t.serial.port; break;
    case CommunicationTransportKind::SimulatedController: target = resource.name+" / "+t.controller.model; break;
    }
    const auto adapter = std::get<DeviceResource>(resource.location).adapter.text();
    if (is_plc_communication_adapter(adapter)) target += " / 站 " + std::to_string(ep->unit);
    return std::string(adapter) + " " + target;
}

bool compatible_import_device(const ResourceDefinition& source,const ResourceDefinition& dest)
{
    if (!endpoint(source) || !endpoint(dest) || std::get<DeviceResource>(source.location).adapter !=
        std::get<DeviceResource>(dest.location).adapter) return false;
    const auto a=communication_endpoint(source), b=communication_endpoint(dest);
    const auto* left=std::get_if<CommunicationEndpoint>(&a);
    const auto* right=std::get_if<CommunicationEndpoint>(&b);
    return left && right && left->transport.kind==right->transport.kind;
}

std::string communication_node_contract(const Node& node)
{
    if (const auto* tool = std::get_if<ToolConfiguration>(&node.configuration)) {
        return std::string(tool->type.text()) + "/" + std::to_string(tool->config_version);
    }
    const auto& group = std::get<GroupConfiguration>(node.configuration);
    Json inputs = Json::array();
    for (const auto& input : group.interface.inputs) {
        inputs.push_back({write_id(input.id), encode_type(input.type), input.required});
    }
    return "group/" + std::string(group.interface.id.text()) + "/" + std::to_string(group.interface.version) + "/" + inputs.dump();
}

Result<std::string> export_communication_package(const Solution& solution)
{
    try {
        Solution hardware{solution.id,solution.name,solution.format_version,solution.revision};
        hardware.workflows=solution.workflows;
        hardware.pending_tcp_send_review=solution.pending_tcp_send_review;
        for(const auto& r:solution.resources) if(endpoint(r)) hardware.resources.push_back(r);
        DeviceMigrationReport policy;
        review_device_settings(hardware,policy);
        if(!policy.conflicts.empty()) return problem(policy.conflicts.front().source+"："+policy.conflicts.front().detail);
        Json devices=Json::array(), flows=Json::array(), cameras=Json::array();
        std::map<WorkflowId,std::set<InputId>> required;
        std::map<WorkflowId,std::set<NodeId>> nodes;
        std::set<ResourceId> camera_ids;
        for (const auto& device:solution.resources) if (endpoint(device)) {
            auto parsed=communication_endpoint(device);
            if (auto* error=std::get_if<Diagnostic>(&parsed)) return *error;
            const auto& controller=std::get<CommunicationEndpoint>(parsed).transport;
            if(controller.kind==CommunicationTransportKind::SimulatedController) for(const auto& channel:controller.controller.channels){
                if(channel.source_node.empty())continue;
                bool found=false;
                for(const auto& flow:solution.workflows)for(const auto& node:flow.nodes){
                    if(controller_node_key(flow.id,node.id)!=channel.source_node)continue;
                    required.try_emplace(flow.id);nodes[flow.id].insert(node.id);found=true;
                }
                if(!found)return problem("控制器「"+device.name+"」的输出引用了已移除的模块。");
            }
            devices.push_back(encode_resource(device));
        }
        for (const auto& event:solution.communication_events) {
            check(validate_communication_event(solution,event));
            for (const auto& target:event.targets) {
                auto& inputs=required[target.workflow];
                if (target.node) { nodes[target.workflow].insert(*target.node); continue; }
                if (target.input) inputs.insert(*target.input);
                for (const auto& field:target.fields) inputs.insert(field.input);
            }
        }
        for (const auto& signal:solution.communication_signals) {
            check(validate_communication_signal(solution,signal));
            if (const auto* ref=std::get_if<WorkflowStateSignal>(&signal.source)) required.try_emplace(ref->workflow);
            if (const auto* ref=std::get_if<CameraStateSignal>(&signal.source)) camera_ids.insert(ref->camera);
        }
        check(validate_package_sends(solution,solution.send_definitions));
        for (const auto& [id,ids]:required) {
            const auto* flow=lookup(solution.workflows,id);
            if (!flow) return problem("找不到通信配置引用的流程 "+id.to_string());
            Json inputs=Json::array();
            for (const auto& input_id:ids) {
                const auto* input=lookup(flow->interface.inputs,input_id);
                if (!input) return problem("找不到流程公开输入 "+std::string(input_id.text()));
                inputs.push_back({{"id",write_id(input_id)},{"name",input->display_name},{"type",encode_type(input->type)}});
            }
            Json descriptor{{"id",write_id(id)},{"name",flow->name},{"inputs",std::move(inputs)}};
            for (auto node_id : nodes[id]) {
                const auto* node = find_node(*flow, node_id);
                if (!node) { return problem("找不到触发的目标模块 " + node_id.to_string()); }
                descriptor["nodes"].push_back({{"id",write_id(node_id)},{"name",node->name},{"contract",communication_node_contract(*node)}});
            }
            flows.push_back(std::move(descriptor));
        }
        for (const auto& id:camera_ids) {
            const auto* item=lookup(solution.resources,id);
            if (!item || !camera(*item)) return problem("找不到通信通知引用的相机 "+id.to_string());
            cameras.push_back({{"id",write_id(id)},{"name",item->name}});
        }
        const auto export_signal = [&](const CommunicationSignalRule& rule) {
            auto result = encode_communication_signal(rule);
            if (const auto* edge = std::get_if<CameraStateSignal>(&rule.source)) {
                const auto id = resolve_camera_id(solution, edge->camera);
                if (const auto* d = std::get_if<Diagnostic>(&id)) { throw CodecError{*d}; }
                result["source"]["wire_id"] = std::get<CameraId>(id); // Compatibility with version 1/2 readers.
            }
            return result;
        };
        return serialize_manifest(Json{{"format","visionpro.communication"},{"version",2},{"devices",std::move(devices)},
            {"flows",std::move(flows)},{"cameras",std::move(cameras)},
            {"events",write_array(solution.communication_events,encode_communication_event)},
            {"signals",write_array(solution.communication_signals,export_signal)},
            {"sends",write_array(solution.send_definitions,encode_send_definition)}});
    } catch (const CodecError& error) { return error.diagnostic; }
      catch (const Json::exception& error) { return problem(error.what()); }
}

Result<CommunicationPackage> read_communication_package(std::string_view text)
{
    try {
        const Json json=parse_manifest(text);
        std::vector<Diagnostic> unknown;
        Reader r(json,unknown);
        r.object({"format","version","devices","events","signals","sends","flows","cameras"});
        if(r.field("format").text()!="visionpro.communication" || (r.field("version").u32()!=1 && r.field("version").u32()!=2))
            return problem("当前版本无法读取此通信配置包。");
        CommunicationPackage p{
            read_unique<ResourceDefinition>(r.field("devices"),decode_resource),
            read_unique<CommunicationEventRule>(r.field("events"),decode_communication_event),
            read_unique<CommunicationSignalRule>(r.field("signals"),decode_communication_signal),
            read_unique<SendDefinition>(r.field("sends"),decode_send_definition),
            read_unique<CommunicationFlowReference>(r.field("flows"),[](const Reader& f) {
                f.object({"id","name","inputs","nodes"});
                CommunicationFlowReference flow{read_id<WorkflowId>(f.field("id")),std::string(f.field("name").text()),
                    read_unique<CommunicationInputReference>(f.field("inputs"),[](const Reader& i){
                        i.object({"id","name","type"});
                        return CommunicationInputReference{read_id<InputId>(i.field("id")),std::string(i.field("name").text()),decode_type(i.field("type"))};
                    })};
                if (f.contains("nodes")) flow.nodes=read_unique<CommunicationNodeReference>(f.field("nodes"),[](const Reader& n){
                    n.object({"id","name","contract"});return CommunicationNodeReference{read_id<NodeId>(n.field("id")),
                        std::string(n.field("name").text()),std::string(n.field("contract").text())};
                });
                return flow;
            }),
            read_unique<CommunicationCameraReference>(r.field("cameras"),[](const Reader& c){
                c.object({"id","name"}); return CommunicationCameraReference{read_id<ResourceId>(c.field("id")),std::string(c.field("name").text())};
            })};
        for(const auto& issue:unknown) {
            if(issue.severity!=Severity::Info) return issue;
            p.migration_notes.push_back(issue.message);
        }
        if(r.field("version").u32()==1) {
            DeviceMigrationReport report;
            for(auto& resource:p.devices) migrate_plc_read_order(resource,report);
            for(const auto& item:report.applied) p.migration_notes.push_back(item.source+"："+item.detail);
            if(!report.conflicts.empty()) return problem(report.conflicts.front().detail);
        }
        for(const auto& rsrc:p.devices) {
            if(!endpoint(rsrc)) return problem("配置包中含有不支持的通信设备 "+rsrc.name);
            auto parsed=communication_endpoint(rsrc);
            if(auto* d=std::get_if<Diagnostic>(&parsed)) return *d;
        }
        return p;
    } catch (const CodecError& error) { return error.diagnostic; }
      catch (const Json::exception& error) { return problem(std::string("通信配置文件格式无效：")+error.what()); }
}

bool CommunicationImportPreview::ready() const
{
    return std::ranges::none_of(rows,[](const auto& row){ return row.state==CommunicationImportState::Conflict || row.state==CommunicationImportState::Unbound; });
}
bool CommunicationImportPreview::changed() const
{
    return std::ranges::any_of(rows,[](const auto& row){ return row.state==CommunicationImportState::Add; });
}

CommunicationImportPreview preview_communication_import(const Solution& host,const CommunicationPackage& p,const CommunicationImportChoices& choices)
{
    using State=CommunicationImportState;
    CommunicationImportPreview preview{host,{}};
    auto& draft=preview.draft;
    auto device_ids=choices.devices;
    for (const auto& [source,creation]:choices.new_devices) device_ids.insert_or_assign(source,creation.first);
    std::map<std::string,State> states;
    const auto record=[&](std::string key,std::string name,State state,std::string message) {
        states.emplace(key,state);
        preview.rows.push_back({std::move(key),std::move(name),std::move(message),state});
    };
    for(std::size_t i=0;i<p.migration_notes.size();++i)
        record("note/"+std::to_string(i),"迁移说明",State::Reuse,p.migration_notes[i]);
    const auto dependency=[&](const std::string& key, State& state,std::string& reason) {
        const auto it=states.find(key);
        if(it!=states.end() && it->second==State::Skip) { state=State::Skip; reason="依赖项已跳过："+key; }
        else if(state!=State::Skip && (it==states.end() || it->second==State::Unbound || it->second==State::Conflict))
            { state=State::Unbound; reason="请先处理引用："+key; }
    };
    const auto address_key=[](ResourceId device,PlcAddressId address) {
        return "address/"+device.to_string()+"/"+address.to_string();
    };
    std::set<CommunicationAddressKey> referenced;
    for(const auto& d:p.sends) if(d.address) referenced.emplace(d.device,*d.address);
    for(const auto& e:p.events) {
        if(const auto* read=std::get_if<PlcPollEvent>(&e.source)) referenced.emplace(e.device,read->address);
        if(e.reply) if(const auto* write=std::get_if<PlcEventReply>(&*e.reply)) referenced.emplace(e.device,write->address);
    }
    for(const auto& s:p.notifications) if(const auto* out=std::get_if<PlcSignalPayload>(&s.output))
        referenced.emplace(s.device,out->address);
    std::set<std::string> used_references;
    for(auto src:p.devices) {
        const auto key="device/"+src.id.to_string();
        auto parsed_device = std::get<CommunicationEndpoint>(communication_endpoint(src));
        if(parsed_device.transport.kind==CommunicationTransportKind::SimulatedController && !choices.skipped.contains(key)){
            State state=State::Add;
            for(auto& channel:parsed_device.transport.controller.channels){
                if(channel.source_node.empty())continue;
                bool found=false;
                for(const auto& flow:p.flows)for(const auto& node:flow.nodes){
                    if(controller_node_key(flow.id,node.id)!=channel.source_node)continue;
                    const auto flow_key="flow/"+flow.id.to_string(), node_key="node/"+channel.source_node;
                    if(choices.skipped.contains(flow_key) || choices.skipped.contains(node_key)){state=State::Skip;break;}
                    used_references.insert(flow_key);used_references.insert(node_key);
                    const auto* dest=lookup(host.workflows,remapped(choices.flows,flow.id));
                    const auto mapped=choices.nodes.find({flow.id,node.id});
                    const auto* target=dest?find_node(*dest,mapped==choices.nodes.end()?node.id:mapped->second):nullptr;
                    if(target && communication_node_contract(*target)==node.contract){
                        channel.source_node=controller_node_key(dest->id,target->id);found=true;
                    }
                }
                if(state==State::Skip)break;
                if(!found)state=State::Unbound;
            }
            if(state!=State::Add){
                record(key,src.name,state,state==State::Skip?"已跳过控制器输出引用的模块":"请为控制器的 OK／NG 输出选择目标方案中的模块");
                continue;
            }
            auto config=communication_config(parsed_device);
            if(const auto* issue=std::get_if<Diagnostic>(&config)){record(key,src.name,State::Conflict,issue->message);continue;}
            std::get<DeviceResource>(src.location).configuration=std::get<ConfigValue>(std::move(config));
        }
        if (parsed_device.transport.kind == CommunicationTransportKind::Serial) {
            const auto port = choices.serial_ports.find(src.id);
            if (port != choices.serial_ports.end() && !choices.devices.contains(src.id) && !choices.skipped.contains(key)) {
                parsed_device.transport.serial.port = port->second;
                auto configured = communication_config(parsed_device);
                if (const auto* issue = std::get_if<Diagnostic>(&configured)) {
                    record("serial/"+src.id.to_string(),src.name+" / 串口",State::Conflict,port->second);
                    record(key,src.name,State::Conflict,issue->message);
                    continue;
                }
                std::get<DeviceResource>(src.location).configuration = std::get<ConfigValue>(std::move(configured));
            }
            record("serial/"+src.id.to_string(),src.name+" / 串口",State::Reuse,parsed_device.transport.serial.port);
        }
        const auto* dest=lookup(host.resources,remapped(choices.devices,src.id));
        const auto describe=[](const auto& resource) {
            return resource.name+" ["+resource.id.to_string()+"] "+communication_import_target(resource);
        };
        std::string detail="包内 "+describe(src);
        if (dest) detail+="\n本机 "+describe(*dest);
        State state=State::Add;
        if(choices.skipped.contains(key)) { state=State::Skip; detail+="\n连同依赖规则跳过"; }
        else if(const auto added=choices.new_devices.find(src.id); added!=choices.new_devices.end()) {
            const auto& [id,name]=added->second;
            if(name.empty() || lookup(draft.resources,id) || std::ranges::any_of(draft.resources,[&](const auto& r){return r.name==name;})) {
                state=State::Conflict; detail+="\n请指定可区分的设备名称及空闲标识";
            } else {
                auto copy=src; copy.id=id; copy.name=name;
                detail+="\n另建 "+describe(copy); draft.resources.push_back(std::move(copy));
            }
        } else if(choices.devices.contains(src.id))
            state=dest && compatible_import_device(src,*dest)?State::Reuse:State::Unbound;
        else if(dest) {
            if(src.name==dest->name && src.kind==dest->kind && src.location==dest->location) state=State::Reuse;
            else {state=State::Conflict; detail+="\n"+difference(src,*dest,encode_resource);}
        } else {
            for(const auto& other:draft.resources) {
                if(!endpoint(other) || other.name!=src.name) continue;
                detail+="\n本机 "+describe(other);
                if(communication_import_target(other)!=communication_import_target(src)) state=State::Conflict;
            }
            if(state==State::Add) draft.resources.push_back(src);
        }
        if(state==State::Reuse && dest && choices.devices.contains(src.id) &&
           parsed_device.transport.kind==CommunicationTransportKind::SimulatedController) {
            const auto selected=std::get<CommunicationEndpoint>(communication_endpoint(*dest)).transport.controller;
            const auto& original=parsed_device.transport.controller;
            for(std::size_t index=0;index<original.output_count && index<original.channels.size();++index) {
                const auto& output=original.channels[index];
                if(output.condition==OutputCondition::Manual) continue;
                if(index>=selected.output_count || index>=selected.channels.size() || selected.channels[index].condition!=output.condition ||
                   selected.channels[index].source_node!=output.source_node) {
                    state=State::Conflict;
                    detail+="\nIO"+std::to_string(index+1)+" 的判定条件或来源不一致。请选择已绑定的模块、另建或跳过。";
                }
            }
        }
        if(state==State::Add || state==State::Reuse) {
            Solution selected{host.id,host.name,host.format_version,host.revision};
            selected.workflows=host.workflows;
            const auto* r=lookup(draft.resources,remapped(device_ids,src.id));
            if(r) selected.resources.push_back(*r);
            DeviceMigrationReport policy;
            review_device_settings(selected,policy);
            for(const auto& issue:policy.conflicts) {state=State::Conflict; detail+="\n"+issue.detail;}
        }
        for(const auto& d:p.sends) if(d.device==src.id) detail+="\n发送："+d.name;
        for(const auto& e:p.events) if(e.device==src.id) detail+="\n事件："+e.name;
        for(const auto& n:p.notifications) if(n.device==src.id) detail+="\n通知："+n.name;
        if(parsed_device.addresses) for(const auto& a:*parsed_device.addresses) detail+="\n地址："+a.name;
        record(key,src.name,state,std::move(detail));
        const auto from=std::get<CommunicationEndpoint>(communication_endpoint(src));
        if(!from.addresses) continue;
        const auto* selected=lookup(draft.resources,remapped(device_ids,src.id));
        PlcAddressTable target_table;
        if(selected) {
            const auto parsed=communication_endpoint(*selected);
            if(const auto* ep=std::get_if<CommunicationEndpoint>(&parsed)) target_table=ep->addresses;
        }
        for(const auto& addr:*from.addresses) {
            if(!referenced.contains({src.id,addr.id})) continue;
            const auto address_row=address_key(src.id,addr.id);
            const auto mapped=choices.addresses.find({src.id,addr.id});
            const auto* to=target_table?lookup(*target_table,mapped==choices.addresses.end()?addr.id:mapped->second):nullptr;
            State state=State::Reuse;
            std::string why;
            dependency(key,state,why);
            if(choices.skipped.contains(address_row)) state=State::Skip;
            if(state==State::Reuse) {
                if(!to || to->function!=addr.function || to->quantity!=addr.quantity || to->value_type!=addr.value_type) {
                    state=State::Unbound; why="需要关联相同读写功能和寄存器数的地址";
                } else {
                    why="包内 "+addr.name+" @"+std::to_string(addr.address)+"，当前 "+to->name+" @"+std::to_string(to->address);
                    if(mapped==choices.addresses.end() && addr!=*to) state=State::Conflict;
                }
            }
            record(address_row,src.name+" / "+addr.name,state,std::move(why));
        }
    }
    for(const auto& ref:p.cameras) {
        const auto key="camera/"+ref.id.to_string();
        const auto* dest=lookup(host.resources,remapped(choices.cameras,ref.id));
        record(key,ref.name,choices.skipped.contains(key)?State::Skip:dest && camera(*dest)?State::Reuse:State::Unbound,
            dest && camera(*dest)?"当前相机 "+camera_display_name(host,*dest):"需要关联当前方案中的相机");
    }
    for(const auto& ref:p.flows) {
        const auto key="flow/"+ref.id.to_string();
        const auto* dest=lookup(host.workflows,remapped(choices.flows,ref.id));
        record(key,ref.name,choices.skipped.contains(key)?State::Skip:dest?State::Reuse:State::Unbound,
            dest?"当前流程 "+dest->name:"需要关联当前方案中的流程");
        for(const auto& input:ref.inputs) {
            const auto input_key=key+"/"+std::string(input.id.text());
            const auto selected=choices.inputs.find({ref.id,input.id});
            const auto* target=dest?lookup(dest->interface.inputs,selected==choices.inputs.end()?input.id:selected->second):nullptr;
            const bool matched=target && target->type==input.type;
            State state=matched?State::Reuse:State::Unbound;
            if(choices.skipped.contains(input_key) || states.at(key)==State::Skip) state=State::Skip;
            record(input_key,ref.name+" / "+input.name,state,matched?"当前输入 "+target->display_name:"需要关联同类型的公开输入");
        }
        for (const auto& node : ref.nodes) {
            const auto row = "node/"+ref.id.to_string()+"/"+node.id.to_string();
            const auto mapped = choices.nodes.find({ref.id,node.id});
            const auto* selected = dest ? find_node(*dest,mapped==choices.nodes.end()?node.id:mapped->second) : nullptr;
            const bool matched = selected && communication_node_contract(*selected)==node.contract;
            const auto state = choices.skipped.contains(row) || states.at(key)==State::Skip ? State::Skip : matched ? State::Reuse : State::Unbound;
            record(row,ref.name+" / "+node.name,state,matched?"当前模块 "+selected->name:"请关联工具和输入接口相同的模块");
        }
    }
    const auto merge=[&](auto src,auto& items,const std::string& key,auto encode,auto bind,auto validate) {
        State state=State::Add;
        std::string reason;
        std::vector<std::string> references;
        const auto need=[&](std::string ref) {
            dependency(ref,state,reason);
            references.push_back(std::move(ref));
        };
        dependency("device/"+src.device.to_string(),state,reason);
        const auto address=[&](PlcAddressId& id){
            need(address_key(src.device,id));
            const auto it=choices.addresses.find({src.device,id});
            if(it!=choices.addresses.end()) id=it->second;
        };
        using Row=decltype(src);
        if constexpr(std::same_as<Row,SendDefinition>) { if(src.address) address(*src.address); }
        else if constexpr(std::same_as<Row,CommunicationEventRule>) {
            if(auto* read=std::get_if<PlcPollEvent>(&src.source)) address(read->address);
            if(src.reply) if(auto* write=std::get_if<PlcEventReply>(&*src.reply)) address(write->address);
        } else if(auto* output=std::get_if<PlcSignalPayload>(&src.output)) address(output->address);
        src.device=remapped(device_ids,src.device);
        bind(src,need);
        if(choices.skipped.contains(key)) {state=State::Skip; reason="已选择跳过";}
        if(state!=State::Skip) used_references.insert(references.begin(),references.end());
        if(state==State::Add) {
            if(const auto* old=lookup(items,src.id)) {
                reason=difference(src,*old,encode);
                state=reason.empty()?State::Reuse:State::Conflict;
            } else {
                items.push_back(src);
                auto result=validate(src);
                if(auto* error=std::get_if<Diagnostic>(&result)) {items.pop_back();state=State::Unbound;reason=error->message;}
            }
        }
        record(key,src.name,state,std::move(reason));
    };
    const auto direct=[](auto&,const auto&){};
    for(const auto& s:p.sends) merge(s,draft.send_definitions,"send/"+s.id.to_string(),encode_send_definition,direct,
        [&](const auto& d){return validate_package_sends(draft,{&d,1});});
    for(auto e:p.events) {
        const auto path_row = "path/"+e.id.to_string();
        if (e.switch_solution) {
            if (const auto chosen=choices.solution_paths.find(e.id); chosen!=choices.solution_paths.end()) e.switch_solution=chosen->second;
            record(path_row,e.name+" / 切换目标",State::Reuse,*e.switch_solution);
        }
        merge(e,draft.communication_events,"event/"+e.id.to_string(),encode_communication_event,
        [&](auto& rule,const auto& need){
            for(auto& t:rule.targets) {
                const auto flow=t.workflow;
                const auto key="flow/"+flow.to_string();
                need(key);
                t.workflow=remapped(choices.flows,flow);
                if(t.node) {
                    need("node/"+flow.to_string()+"/"+t.node->to_string());
                    const auto it=choices.nodes.find({flow,*t.node}); if(it!=choices.nodes.end())t.node=it->second;
                    continue;
                }
                const auto map_input=[&](InputId& id){
                    need(key+"/"+std::string(id.text()));
                    const auto it=choices.inputs.find({flow,id}); if(it!=choices.inputs.end()) id=it->second;
                };
                if(t.input) map_input(*t.input);
                for(auto& mapping:t.fields) map_input(mapping.input);
            }
        },[&](const auto& rule){return validate_communication_event(draft,rule);});
    }
    for(const auto& s:p.notifications) merge(s,draft.communication_signals,"signal/"+s.id.to_string(),encode_communication_signal,
        [&](auto& rule,const auto& need) {
            if(auto* f=std::get_if<WorkflowStateSignal>(&rule.source)) {
                need("flow/"+f->workflow.to_string()); f->workflow=remapped(choices.flows,f->workflow);
            } else if(auto* c=std::get_if<CameraStateSignal>(&rule.source)) {
                need("camera/"+c->camera.to_string()); c->camera=remapped(choices.cameras,c->camera);
            }
        },[&](const auto& rule){ return validate_communication_signal(draft,rule); });
    for(auto& row:preview.rows) {
        if((row.key.starts_with("flow/") || row.key.starts_with("node/") || row.key.starts_with("camera/") || row.key.starts_with("address/")) &&
            !used_references.contains(row.key) && row.state!=State::Skip) {
            row.state=State::Skip;
            row.detail="使用这项引用的规则均已跳过";
        }
    }
    return preview;
}
} // namespace visionpro::infrastructure
