#include "production_tool_catalog.hpp"
#include "listen_command.hpp"
#include <visionpro/core/id_factory.hpp>
#include <visionpro/infrastructure/camera.hpp>
#include <visionpro/infrastructure/communication_package.hpp>
#include <visionpro/infrastructure/device_migration.hpp>
#include <visionpro/infrastructure/plc_address.hpp>
#include <visionpro/infrastructure/solution_file.hpp>
#include <visionpro/infrastructure/solution_devices.hpp>
#include <algorithm>
#include <iostream>
#include <stdexcept>

using namespace visionpro;
using namespace core;
using namespace infrastructure;
using namespace workflow;
template<class T> T require(Result<T> result)
{
    if(auto* e=std::get_if<Diagnostic>(&result)) throw std::runtime_error(e->message);
    return std::get<T>(std::move(result));
}
void check(bool ok,const char* message){if(!ok) throw std::runtime_error(message);}
template<class Id> Id fresh(){return require(IdFactory::generate<Id>());}

void configure_sample(Solution& draft,std::string_view mode)
{
    for(auto& resource:draft.resources){
        auto* dev=std::get_if<DeviceResource>(&resource.location);
        if(!dev) continue;
        if(dev->adapter.text()=="visionpro.camera.simulated"){
            check(mode=="sample-camera","Choose the camera acquisition mode explicitly.");
            dev->configuration=require(camera_device_config(require(camera_serial(resource)),require(camera_strobe_channels(resource)),
                CameraAcquisitionSettings{CameraMode::Hardware,std::chrono::milliseconds{1000}},CameraConnectionSettings{},
                require(camera_draft_base_settings(resource))));
            draft.workflows.front().name="等待一次硬触发取帧";
            for(auto& flow:draft.workflows)for(auto& node:flow.nodes){
                if(!std::ranges::any_of(node.resources,[&](const auto& slot){return slot.slot.text()=="camera" && slot.resource.id==resource.id;})) continue;
                std::erase_if(node.bindings,[](const auto& binding){
                    const auto* id=std::get_if<ParameterId>(&binding.target);
                    return id && (id->text()=="mode" || id->text()=="timeout_ms");
                });
            }
        } else {
            auto ep=require(communication_endpoint(resource));
            ep.settings=CommunicationSettings{};
            if(is_byte_communication_adapter(dev->adapter.text())){
                if(mode=="sample-send") ep.receive_mode=TcpReceiveMode::ReadChunk;
                else {ep.receive_mode=TcpReceiveMode::Delimiter;ep.receive_delimiter={{13,10}};}
                std::erase(draft.pending_tcp_send_review,resource.id);
            }
            dev->configuration=require(communication_config(ep));
        }
    }
    if(mode=="sample-send"){
        const auto& config=std::get<ToolConfiguration>(draft.workflows.front().nodes.back().configuration);
        check(config.send_definition.has_value(),"Device send was not migrated to a named definition.");
        auto definition=std::ranges::find(draft.send_definitions,*config.send_definition,&SendDefinition::id);
        check(definition!=draft.send_definitions.end(),"Missing device send definition.");
        definition->name="检验消息";
    }
    DeviceMigrationReport report;
    migrate_camera_devices(draft,report);
    migrate_plc_devices(draft,report);
    require(validate_device_design(draft));
}

Solution prepare_plc(Solution draft,unsigned short other_port,bool fresh_project)
{
    auto& local=draft.resources.at(0);
    auto& dev=std::get<DeviceResource>(local.location);
    const auto loaded=require(communication_endpoint(local));
    CommunicationEndpoint ep{loaded.host,loaded.port,loaded.unit,CommunicationSettings{}};
    if(fresh_project){
        draft.id=fresh<SolutionId>();
        draft.name="New PLC project";local.id=fresh<ResourceId>();
        PlcAddressItem write{fresh<PlcAddressId>(),"setpoint",PlcFunction::WriteSingle,16};
        PlcAddressItem read{fresh<PlcAddressId>(),"readback",PlcFunction::ReadHolding,16};
        ep.addresses={{write,read}};
        auto& nodes=draft.workflows.at(0).nodes;
        nodes.at(0).resources.at(0).resource.id=nodes.at(1).resources.at(0).resource.id=local.id;
        set_plc_node_address(nodes.at(0),write.id);
        set_plc_node_address(nodes.at(1),read.id);
        dev.configuration=require(communication_config(ep));
        return draft;
    }
    check(std::holds_alternative<Diagnostic>(validate_device_design(draft)),"Unresolved legacy PLC was publishable.");
    ep.addresses=loaded.addresses;
    dev.configuration=require(communication_config(ep));
    auto incoming=local;
    incoming.id=fresh<ResourceId>();
    ep.port=other_port;
    const PlcAddressItem remote_write{fresh<PlcAddressId>(),"foreign setpoint",PlcFunction::WriteSingle,208};
    ep.addresses={{remote_write}};
    std::get<DeviceResource>(incoming.location).configuration=require(communication_config(ep));
    CommunicationPackage package{{incoming}};
    const SendDefinition send{fresh<SendDefinitionId>(),"Set inspection value",incoming.id,"{setpoint:int}",remote_write.id};
    package.sends.push_back(send);
    const auto conflict=preview_communication_import(draft,package);
    check(!conflict.ready() && std::ranges::any_of(conflict.rows,[](const auto& row){return row.state==CommunicationImportState::Conflict;}),
        "Silent reuse of a same-name PLC on a different port.");
    CommunicationImportChoices choice;
    choice.devices.emplace(incoming.id,local.id);
    check(!preview_communication_import(draft,package,choice).ready(),"A missing write address was silently matched.");
    const auto& addresses=loaded.addresses.value();
    const auto local_write=std::ranges::find(addresses,PlcFunction::WriteSingle,&PlcAddressItem::function);
    check(local_write!=addresses.end(),"Local FC06 address missing.");
    choice.addresses.emplace(CommunicationAddressKey{incoming.id,remote_write.id},local_write->id);
    auto selected=preview_communication_import(draft,package,choice);
    if(!selected.ready()){
        for(const auto& row:selected.rows)std::cerr<<row.detail<<'\n';
        throw std::runtime_error("Explicit local PLC binding was rejected.");
    }
    const auto binding=std::ranges::find(selected.draft.send_definitions,send.id,&SendDefinition::id);
    check(binding!=selected.draft.send_definitions.end() && binding->device==local.id && binding->address==local_write->id,
        "The imported send definition did not receive both selected bindings.");
    auto& writer=selected.draft.workflows.at(0).nodes.at(0);
    writer.resources.at(0).resource.id=binding->device;
    set_plc_node_address(writer,binding->address.value());
    return std::move(selected.draft);
}

// Exercise the command after a real snapshot replacement. The old provider
// releases its loopback connection, then reports a failure retiring the device.
class FailingRetirement final : public InvocationResourceProvider {
public:
    std::shared_ptr<SolutionDevices> devices = std::make_shared<SolutionDevices>();
    unsigned releases{};
    void activate_devices(const ConfigSnapshot& capture) override
    { devices->activate(capture.identity(), capture.solution().resources); }
    void release_devices(SolutionSessionId owner) override
    {
        ++releases;
        devices->release(owner);
        throw std::runtime_error("fixture retirement failure");
    }
    std::span<const ResourceKind> kinds() const noexcept override { return {}; }
    Result<std::shared_ptr<const ResourceLease>> acquire(const ToolExecutionConfiguration&, const ToolResourceBinding&) override
    { throw std::logic_error("The switch fixture cannot run tools."); }
};

int main(int argc,char** argv)
{
    try{
        const bool fail_switch = argc == 3 && std::string_view(argv[2]) == "listen-release-failure";
        if(!fail_switch && argc!=4 && argc!=5)return 2;
        auto registry=require(app::make_production_tool_registry());
        auto source=require(load_solution(std::filesystem::absolute(argv[1]),registry));
        check(source.can_save(),"Fixture contains unknown configuration.");
        if (fail_switch) {
            auto provider = std::make_shared<FailingRetirement>();
            std::shared_ptr<WorkflowSession> session = require(WorkflowSession::create(registry));
            auto capture = require(session->activate(source.solution(), provider));
            const auto status = app::listen_for_events(session, provider->devices, std::move(source), std::move(capture),
                registry, std::chrono::seconds{30});
            check(session->inspect().status == WorkflowSessionStatus::Closed && provider->releases == 1,
                "Switch failure did not close the session and release the old devices once.");
            return status;
        }
        auto draft=source.solution();
        const std::string_view mode=argv[3];
        if(mode=="sample-camera" || mode=="sample-communication" || mode=="sample-send" || mode=="tcp-crlf")
            configure_sample(draft,mode);
        else if(argc==5 && (mode=="bind-plc" || mode=="new-plc")){
            check(source.offline_device_draft(),"The migration input must be an offline draft.");
            draft=prepare_plc(std::move(draft),static_cast<unsigned short>(std::stoul(argv[4])),mode=="new-plc");
        } else return 2;
        require(validate_device_design(draft));
        const auto output=std::filesystem::absolute(argv[2]);
        require(transfer_solution(output,draft,SolutionTransfer::SaveAs,mode=="new-plc"?nullptr:&source));
        const auto reloaded=require(load_solution(output,registry));
        check(!reloaded.offline_device_draft(),"Saved target reopened as a migration draft.");
        require(validate_device_design(reloaded.solution()));
        return 0;
    } catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}
}
