#include "communication_loopback.hpp"
#include "integer_branch.hpp"
#include <visionpro/infrastructure/camera.hpp>
#include <visionpro/infrastructure/communication_automation.hpp>
#include <visionpro/infrastructure/communication_package.hpp>
#include <visionpro/infrastructure/file_resources.hpp>
#include <visionpro/infrastructure/solution_file.hpp>
#include <array>
#include <iostream>

namespace {
using namespace visionpro::test::loopback;
using namespace visionpro::workflow;
using namespace std::chrono_literals;
template<class Id> Id id() {return take(IdFactory::generate<Id>());}
template<class Id> Id key(std::string_view v) {return take(SchemaIdFactory::parse<Id>(v));}
Workflow flow(InputId input)
{
    namespace branch = visionpro::tools::integer_branch;
    const std::array routes{branch::Route{key<ControlOutputId>("ok"),"OK",1}};
    Node node{id<NodeId>(),"inspection",ToolConfiguration{key<ToolTypeId>(branch::tool_id),1},
        {{key<InputId>("value"),{ConfigValue::integer(1)}},{key<ParameterId>("routes"),{take(branch::encode_routes(routes))}}}};
    return {id<WorkflowId>(),"inspection",{key<SchemaId>("test.package.input"),1,{{input,"message",DataType::binary(),true}}},
        {node},{},{},{node.id}};
}
void controller_binding()
{
    auto a=flow(key<InputId>("a")), b=flow(key<InputId>("b"));
    CommunicationEndpoint endpoint{"127.0.0.1",9000,1,CommunicationSettings{}};
    endpoint.transport.kind=CommunicationTransportKind::SimulatedController;
    endpoint.transport.controller.model="VC4000";
    auto& channel=endpoint.transport.controller.channels[0];channel.condition=OutputCondition::Ok;
    channel.source_node=controller_node_key(a.id,a.nodes.front().id);
    ResourceDefinition io{id<ResourceId>(),"IO",ResourceKind::Device,DeviceResource{key<SchemaId>("visionpro.controller.simulated"),take(communication_config(endpoint))}};
    Solution original{id<SolutionId>(),"A",1,1,{a},{io}}, host{id<SolutionId>(),"B",1,1,{b},{}};
    auto package=take(read_communication_package(take(export_communication_package(original))));
    CommunicationImportChoices choices;
    choices.flows.emplace(a.id,b.id);
    check(!preview_communication_import(host,package,choices).ready(),"Controller output silently lost its source module.");
    choices.nodes.emplace(std::pair{a.id,a.nodes.front().id},b.nodes.front().id);
    auto imported=preview_communication_import(host,package,choices);
    check(imported.ready() && imported.draft.resources.size()==1 &&
        take(communication_endpoint(imported.draft.resources.front())).transport.controller.channels[0].source_node==controller_node_key(b.id,b.nodes.front().id),
        "Controller output was not rebound to the selected module.");
}
void trigger_bindings()
{
    Listener server;
    auto device=server.resource("visionpro.tcp");
    auto a=flow(key<InputId>("original")), b=flow(key<InputId>("target"));
    const auto serial=key<FieldId>("serial");
    CommunicationEventRule rule{id<CommunicationEventId>(),"part",true,device.id,
        TcpFrameEvent{{},DelimitedEventText{",",{{serial,"序号",EventColumnType::Text}}}},
        {{a.id,{},{{serial,key<InputId>("text")}},a.nodes.front().id}}};
    rule.switch_solution="..\\A";
    Solution source{id<SolutionId>(),"A",1,1,{a},{device}}, host{id<SolutionId>(),"B",1,1,{b},{}};
    source.communication_events.push_back(rule);
    const auto package=take(read_communication_package(take(export_communication_package(source))));
    CommunicationImportChoices choices;
    choices.flows.emplace(a.id,b.id);
    check(!preview_communication_import(host,package,choices).ready(),"Unbound target module was accepted.");
    choices.nodes.emplace(std::pair{a.id,a.nodes.front().id},b.nodes.front().id);
    choices.solution_paths.emplace(rule.id,"../B");
    const auto preview=preview_communication_import(host,package,choices);
    check(preview.ready(),"Explicit module and switch path did not resolve the imported rule.");
    const auto& target=preview.draft.communication_events.front().targets.front();
    check(target.workflow==b.id && target.node==b.nodes.front().id && target.fields==rule.targets.front().fields &&
        preview.draft.communication_events.front().switch_solution=="../B","Imported module inputs or target path changed.");
}

void verify_import()
{
    Listener original,production;
    auto device=original.resource("visionpro.tcp",CommunicationSettings{});
    auto plc=original.resource("visionpro.modbus.tcp");
    plc.name="工位 PLC";
    const auto address=id<PlcAddressId>();
    std::get<DeviceResource>(plc.location).configuration=take(communication_config("127.0.0.1",502,1,CommunicationSettings{false,false},
        std::vector<PlcAddressItem>{{address,"inspection block",PlcFunction::ReadHolding,22,{},1000,true,2}}));
    auto camera=ResourceDefinition{id<ResourceId>(),"camera",ResourceKind::Device,
        DeviceResource{key<SchemaId>("visionpro.camera.simulated"),take(camera_device_config("SIM-001",0,{},CameraConnectionSettings{false,false}))},19};
    const auto old_input=key<InputId>("packet"),new_input=key<InputId>("payload");
    auto old_flow=flow(old_input),new_flow=flow(new_input);
    Solution source{id<SolutionId>(),"line A",1,1,{old_flow},{device,plc,camera}};
    source.communication_events.push_back({id<CommunicationEventId>(),"read",true,device.id,TcpFrameEvent{},
        {{old_flow.id,old_input}},TcpEventReply{{'A','C','K'}}});
    source.communication_signals.push_back({id<CommunicationSignalId>(),"camera status",true,device.id,
        CameraStateSignal{CameraSignalState::Connected,camera.id},TcpSignalPayload{{'C'},{','}}});
    source.communication_signals.push_back({id<CommunicationSignalId>(),"heartbeat",true,device.id,
        HeartbeatSignal{1000},TcpSignalPayload{{'H'}}});
    source.send_definitions.push_back({id<SendDefinitionId>(),"inspection result",device.id,"OK"});
    const auto encoded=take(export_communication_package(source));
    check(encoded.find("\"wire_id\"")!=std::string::npos,"Version 2 package lost its derived legacy camera number.");
    const auto package=take(read_communication_package(encoded));
    check(package.devices.size()==2 && package.cameras.size()==1 && package.flows.size()==1 &&
        package.flows[0].inputs.size()==1 && package.notifications==source.communication_signals,"Incomplete export or exported unrelated resources.");
    auto receiver=production.resource("visionpro.tcp",CommunicationSettings{});
    receiver.id=device.id; // Same stable ID, different peer.
    auto dest_camera=camera;
    dest_camera.id=id<ResourceId>();
    dest_camera.camera_id=3;
    Solution host{id<SolutionId>(),"line B",1,1,{new_flow},{receiver,dest_camera}};
    auto conflict=preview_communication_import(host,package);
    check(!conflict.ready() && host.resources.size()==2 && host.communication_events.empty(),"Preview overwrote the host.");
    const auto row=std::ranges::find(conflict.rows,"device/"+device.id.to_string(),&CommunicationImportRow::key);
    check(row!=conflict.rows.end() && row->state==CommunicationImportState::Conflict && !row->detail.empty(),"Missing device difference.");
    CommunicationImportChoices choices;
    choices.devices.emplace(device.id,receiver.id);
    choices.flows.emplace(old_flow.id,new_flow.id);
    choices.cameras.emplace(camera.id,dest_camera.id);
    auto missing=preview_communication_import(host,package,choices);
    check(!missing.ready(),"Missing public input was matched by name.");
    new_flow.interface.inputs[0].type=DataType::string();
    auto wrong=host; wrong.workflows[0]=new_flow;
    choices.inputs.emplace(CommunicationInputKey{old_flow.id,old_input},new_input);
    check(!preview_communication_import(wrong,package,choices).ready(),"Wrong public input type was accepted.");
    CommunicationImportChoices skip;
    skip.skipped.insert("device/"+device.id.to_string());
    auto skipped=preview_communication_import(host,package,skip);
    for(const auto& item:skipped.rows)
        if(item.state==CommunicationImportState::Conflict || item.state==CommunicationImportState::Unbound)
            throw std::runtime_error("Unresolved after skip: "+item.name+" "+item.detail);
    check(skipped.draft.communication_signals.empty() && skipped.draft.communication_events.empty() &&
        skipped.draft.send_definitions.empty(),"Skipped device left active dependants.");
    auto merged=preview_communication_import(host,package,choices);
    const auto number=std::ranges::find(merged.rows,"camera/"+camera.id.to_string(),&CommunicationImportRow::key);
    check(number!=merged.rows.end() && number->detail.find("3 camera")!=std::string::npos &&
        take(resolve_camera_id(merged.draft,dest_camera.id))==3,"Camera import did not preview the destination number.");
    check(merged.ready() && merged.changed() && merged.draft.communication_events[0].targets[0].input==new_input &&
        std::get<CameraStateSignal>(merged.draft.communication_signals[0].source).camera==dest_camera.id,"Explicit mappings did not take effect.");
    const auto repeated=preview_communication_import(merged.draft,package,choices);
    check(repeated.ready() && !repeated.changed() && repeated.draft.communication_events.size()==1,"Repeated import duplicated definitions.");
    // A different site's PLC table uses different stable IDs and register numbers.
    const auto write_at_A=id<PlcAddressId>(),write_at_B=id<PlcAddressId>();
    auto plc_target=production.resource("visionpro.modbus.tcp");
    plc_target.name=plc.name;
    auto write_table=[&](ResourceDefinition& dest,PlcAddressId address_id,std::uint16_t reg){
        std::get<DeviceResource>(dest.location).configuration=take(communication_config("127.0.0.1",
            dest.id==plc.id?ntohs(original.address.sin_port):ntohs(production.address.sin_port),1,CommunicationSettings{},std::vector<PlcAddressItem>{{address_id,"result",PlcFunction::WriteSingle,reg}}));
    };
    write_table(plc,write_at_A,25); write_table(plc_target,write_at_B,48);
    auto plc_src=Solution{id<SolutionId>(),"writer",1,1,{},{plc}};
    plc_src.send_definitions.push_back({id<SendDefinitionId>(),"result",plc.id,"{value:int}",write_at_A});
    auto plc_dst=Solution{id<SolutionId>(),"other station",1,1,{},{plc_target}};
    auto plc_package=take(read_communication_package(take(export_communication_package(plc_src))));
    CommunicationImportChoices plc_choices;
    auto pending=preview_communication_import(plc_dst,plc_package);
    check(!pending.ready() && !original.has_client() && !production.has_client(),"Same-name PLC ports were silently merged.");
    plc_choices.new_devices.emplace(plc.id,std::pair{plc.id,std::string{"备用 PLC"}});
    auto separate=preview_communication_import(plc_dst,plc_package,plc_choices);
    check(separate.ready() && separate.draft.resources.size()==2 && separate.draft.send_definitions.front().device==plc.id,"Explicit second PLC lost its definitions.");
    plc_choices.new_devices.clear();
    plc_choices.devices.emplace(plc.id,plc_target.id);
    check(!preview_communication_import(plc_dst,plc_package,plc_choices).ready(),"Guessed a PLC address by name.");
    plc_choices.addresses.emplace(CommunicationAddressKey{plc.id,write_at_A},write_at_B);
    auto plc_import=preview_communication_import(plc_dst,plc_package,plc_choices);
    check(plc_import.ready() && plc_import.draft.send_definitions.front().address==write_at_B,"FC06 definition lost explicit register mapping.");
    check(!original.has_client() && !production.has_client(),"Import connected to a device before activation.");
    const auto directory=std::filesystem::temp_directory_path()/("visionpro-package-"+host.id.to_string());
    check(std::filesystem::create_directory(directory),"Temporary directory unavailable.");
    struct Clean {std::filesystem::path path; ~Clean(){std::error_code ec;std::filesystem::remove_all(path,ec);}} clean{directory};
    auto registry=take(ToolRegistry::create(std::array{visionpro::tools::integer_branch::registration()}));
    take(write_new_solution(directory,merged.draft));
    const auto document=take(load_solution(directory,registry));
    check(document.can_save() && document.solution().communication_events==merged.draft.communication_events,"Saved import did not round trip.");
    auto manager=std::make_shared<SolutionDevices>();
    std::shared_ptr<WorkflowSession> session=take(WorkflowSession::create(registry));
    auto files=take(FileResourceProvider::create(document.solution(),directory,{},{},manager));
    auto snapshot=take(session->activate(document.solution(),files));
    auto listen=take(CommunicationAutomation::start(session,manager,snapshot));
    auto peer=production.accept_client();
    // accept() can precede the publication of the connected output epoch.
    // Use the imported heartbeat as a readiness barrier before raising a camera edge.
    std::array<std::uint8_t,1> heartbeat{};
    receive(peer,heartbeat);
    check(heartbeat.front()=='H',"The imported heartbeat did not reach the new receiver.");
    // A separately imported heartbeat shares this socket and can arrive before
    // either reply while the test machine is busy. It cannot split a message.
    const auto read_reply = [&] {
        std::array<std::uint8_t,3> bytes{};
        for (int i=0; i<4; ++i) {
            receive(peer,std::span{bytes}.first(1));
            if (bytes.front() == 'H') { continue; }
            receive(peer,std::span{bytes}.subspan(1));
            return bytes;
        }
        throw std::runtime_error("Only heartbeats arrived from the destination.");
    };
    take(manager->connect(*std::ranges::find(document.solution().resources,dest_camera.id,&ResourceDefinition::id)));
    const auto notice=read_reply();
    check(notice==std::array<std::uint8_t,3>{'C',',','3'},"Imported notification used the package's camera number.");
    const std::array<char,1> request{'X'};
    check(send(peer.value,request.data(),1,0)==1,"Failed to send test packet.");
    const auto response=read_reply();
    check(response==std::array<std::uint8_t,3>{'A','C','K'} && !original.has_client(),"Imported rule replied on wrong device or with wrong bytes.");
    listen.reset(); (void)session->close();
}
}
int main()
{
    try {
        WSADATA data{};
        check(WSAStartup(MAKEWORD(2,2),&data)==0,"Winsock unavailable.");
        struct Cleanup {~Cleanup(){WSACleanup();}} cleanup;
        verify_import();controller_binding();trigger_bindings();
    } catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}
    return 0;
}
