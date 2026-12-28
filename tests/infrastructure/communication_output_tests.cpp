#include "communication_loopback.hpp"
#include "../../source/infrastructure/communication_heartbeat.hpp"
#include <visionpro/core/runtime_id_factory.hpp>
#include <visionpro/infrastructure/camera.hpp>
#include <visionpro/infrastructure/communication_output.hpp>
#include <array>
#include <future>
#include <iostream>
#include <thread>

namespace {
using namespace visionpro::test::loopback;
using namespace visionpro::workflow;
using namespace std::chrono_literals;
using Bytes = std::vector<std::uint8_t>;
using Clock = std::chrono::steady_clock;
template<class T> T id() { return take(IdFactory::generate<T>()); }
ResourceDefinition source_camera(ResourceId resource, CameraId number) {
    return {resource, "camera", ResourceKind::Device,
        DeviceResource{take(SchemaIdFactory::parse<SchemaId>("visionpro.camera.simulated")),
            take(camera_device_config("SIM-001"))}, number};
}
SnapshotIdentity initial() { return {id<SolutionSessionId>(), take(RuntimeIdFactory::from_value<ConfigSnapshotId>(1))}; }
bool readable(const Socket& s, std::chrono::milliseconds timeout) {
    fd_set set; FD_ZERO(&set); FD_SET(s.value, &set);
    const timeval wait{static_cast<long>(timeout.count()/1000), static_cast<long>((timeout.count()%1000)*1000)};
    const auto result = select(0, &set, nullptr, nullptr, &wait);
    check(result >= 0, "Could not inspect loopback output."); return result != 0;
}
void expect(const Socket& s, const Bytes& wanted) {
    Bytes actual(wanted.size()); receive(s, actual);
    for (std::size_t i=0; i<wanted.size(); ++i) {
        if (actual[i]!=wanted[i]) { throw std::runtime_error("Unexpected output byte at " + std::to_string(i) +
            ": got " + std::to_string(actual[i]) + ", expected " + std::to_string(wanted[i])); }
    }
}
void until(const auto& predicate) {
    const auto end = Clock::now() + 4s;
    while (!predicate()) { check(Clock::now() < end, "Timed out waiting for output state."); std::this_thread::sleep_for(2ms); }
}
void ticks() {
    visionpro::infrastructure::detail::HeartbeatClock clock;
    const Clock::time_point t{};
    check(!clock.tick(t, 9, 100ms) && !clock.tick(t+99ms, 9, 100ms), "Heartbeat sent early.");
    check(clock.tick(t+100ms, 9, 100ms) == false && clock.tick(t+890ms, 9, 100ms) == true &&
        !clock.tick(t+891ms, 9, 100ms), "Missed periods were replayed or did not alternate.");
    check(!clock.tick(t+1s, 0, 100ms) && !clock.tick(t+2s, 10, 100ms) &&
        clock.tick(t+2100ms, 10, 100ms) == false, "New connection did not start a fresh full heartbeat period.");
}
void tcp() {
    Listener server;
    const auto dev = server.resource("visionpro.tcp");
    const auto lease = take(open_communication(dev));
    const auto identity = initial();
    const auto flow = id<WorkflowId>(); const auto camera = id<ResourceId>();
    const std::array cameras{source_camera(camera, 0)};
    std::vector<CommunicationSignalRule> rules{
        {id<CommunicationSignalId>(), "loaded", true, dev.id, SolutionLoadedSignal{50}, TcpSignalPayload{{'L'},{},{'\r','\n'}}},
        {id<CommunicationSignalId>(), "busy", true, dev.id, WorkflowStateSignal{WorkflowSignalState::Busy,flow,370},
            TcpSignalPayload{{'B',0},{':'},{'\n'}}},
        {id<CommunicationSignalId>(), "camera", true, dev.id, CameraStateSignal{CameraSignalState::Connected,camera},
            TcpSignalPayload{{'C'},{'/'}}}};
    CommunicationOutput out;
    CommunicationOutput::Targets targets{{dev.id, lease}};
    out.publish(identity, rules, targets, {}, cameras);
    check(!server.has_client(60ms), "Publishing output rules connected an unactivated device.");
    lease->activate(); // SolutionDevices activates the destination after publishing its rules.
    out.solution_loaded(identity); out.solution_loaded(identity); // Initial connection may still be preparing.
    const auto peer = server.accept_client();
    expect(peer, {'L','\r','\n'});
    out.workflow_state(identity.session, flow, false);
    out.workflow_state(identity.session, id<WorkflowId>(), true);
    out.workflow_state(identity.session, flow, true); out.camera_state(identity.session, camera, true);
    expect(peer, {'B',0,':','3','7','0','\n','C','/','0'});
    const auto old_epoch = lease->output_epoch().id;
    lease->disconnect();
    out.workflow_state(identity.session, flow, true);
    out.publish(identity, rules, targets, {}, cameras); // A draft publication cannot reopen an operator-disabled device.
    check(!server.has_client(60ms), "Publishing old rules opened a disabled device.");
    take(lease->connect());
    const auto after = server.accept_client();
    check(!readable(after, 80ms), "An offline notification was replayed after reconnect.");
    const auto stale = lease->output_raw(old_epoch, {99});
    check(std::get<Diagnostic>(stale).code == ErrorCode::ResourceVersionMismatch, "A stale output crossed connections.");
    rules.push_back({id<CommunicationSignalId>(), "heartbeat", true, dev.id, HeartbeatSignal{80},
        TcpSignalPayload{{0x81},{},{},Bytes{0x82}}});
    out.publish(identity, rules, targets, {}, cameras);
    expect(after, {0x81});
    const auto revision = SnapshotIdentity{identity.session, take(RuntimeIdFactory::from_value<ConfigSnapshotId>(2))};
    targets[dev.id] = lease->borrow("renamed");
    rules.back().name="renamed heartbeat";
    out.publish(revision, rules, targets, {}, cameras);
    expect(after, {0x82});
    lease->disconnect(); take(lease->connect());
    const auto third = server.accept_client();
    check(!readable(third, 35ms), "Heartbeat was replayed immediately on reconnect.");
    expect(third, {0x81});
    out.cancel(identity.session); out.publish(revision, rules, targets, {}, cameras);
    out.workflow_state(identity.session, flow, true);
    check(!readable(third, 160ms), "Cancelled session restarted output.");
}
void camera_numbers() {
    Listener first, second;
    const auto a = first.resource("visionpro.tcp"), b = second.resource("visionpro.tcp");
    const auto sender = take(open_communication(a)), receiver = take(open_communication(b));
    const auto identity = initial();
    const auto source = id<ResourceId>(), replacement = id<ResourceId>();
    const std::array cameras{source_camera(source, 2), source_camera(replacement, 3)};
    std::vector<CommunicationSignalRule> rules{
        {id<CommunicationSignalId>(), "online", true, a.id, CameraStateSignal{CameraSignalState::Connected, source},
            TcpSignalPayload{{'O','N'},{','}}},
        {id<CommunicationSignalId>(), "offline", true, b.id, CameraStateSignal{CameraSignalState::Disconnected, source},
            TcpSignalPayload{{'O','F','F'},{','}}}};
    CommunicationOutput output;
    const CommunicationOutput::Targets targets{{a.id,sender},{b.id,receiver}};
    output.publish(identity, rules, targets, {}, cameras);
    take(sender->connect()); take(receiver->connect());
    const auto on = first.accept_client(), off = second.accept_client();
    output.camera_state(identity.session, source, true);
    output.camera_state(identity.session, source, false);
    expect(on, {'O','N',',','2'}); expect(off, {'O','F','F',',','2'});
    for (auto& rule : rules) { std::get<CameraStateSignal>(rule.source).camera = replacement; }
    output.publish({identity.session, take(RuntimeIdFactory::from_value<ConfigSnapshotId>(2))}, rules, targets, {}, cameras);
    for (const auto camera : {source, replacement}) {
        output.camera_state(identity.session, camera, true);
        output.camera_state(identity.session, camera, false);
    }
    expect(on, {'O','N',',','3'}); expect(off, {'O','F','F',',','3'});
    until([&] { return output.status().sent == 4; });
}
void delayed() {
    Listener server;
    const auto dev = server.resource("visionpro.tcp");
    const auto lease = take(open_communication(dev)); take(lease->connect());
    const auto first = server.accept_client();
    const auto identity = initial();
    const CommunicationSignalRule rule{id<CommunicationSignalId>(),"load",true,dev.id,SolutionLoadedSignal{250},TcpSignalPayload{{17}}};
    CommunicationOutput out;
    out.publish(identity,{rule},{{dev.id,lease}});
    out.solution_loaded(identity);
    lease->disconnect(); take(lease->connect());
    const auto second = server.accept_client();
    check(!readable(second, 350ms), "A delayed load notification ran on the replacement connection.");
    until([&] { return out.status().skipped > 0; });
    out.clear();
    const auto next = initial();
    std::stop_source stop;
    out.publish(next,{rule},{{dev.id,lease}},stop.get_token());
    check(out.status().skipped==0 && !out.status().last_error,
        "New solution session inherited the old connection's diagnostic.");
    out.solution_loaded(next); stop.request_stop();
    check(!readable(second, 350ms), "Delayed work survived cancellation of its solution lifetime.");
}
void failed_first_connection() {
    Listener server(false); // Bound port, no listening server for the authorized initial attempt.
    const auto dev = server.resource("visionpro.tcp", CommunicationSettings{true,true});
    const auto lease = take(open_communication(dev));
    lease->activate();
    const auto identity = initial();
    const CommunicationSignalRule rule{id<CommunicationSignalId>(),"initial",true,dev.id,
        SolutionLoadedSignal{80},TcpSignalPayload{{71}}};
    CommunicationOutput out;
    out.publish(identity,{rule},{{dev.id,lease}}); out.solution_loaded(identity);
    until([&] { return lease->status().phase == CommunicationPhase::Reconnecting; });
    check(listen(server.socket.value, 2)==0,"Could not enable delayed loopback server.");
    const auto recovered = server.accept_client(4s);
    check(!readable(recovered,200ms),"A failed first connection replayed the load notification on a retry.");
    until([&] { return out.status().skipped != 0; });
}
void plc() {
    Listener l, tcp_server;
    auto dev = l.resource("visionpro.modbus.tcp");
    const PlcAddressItem address{id<PlcAddressId>(),"ack",PlcFunction::WriteSingle,17,1000};
    std::get<DeviceResource>(dev.location).configuration = take(communication_config("127.0.0.1",ntohs(l.address.sin_port),
        21, CommunicationSettings{true, false}, std::vector{address}));
    const auto lease = take(open_communication(dev));
    const auto identity = initial();
    const auto camera = id<ResourceId>();
    const CommunicationSignalRule rule{id<CommunicationSignalId>(),"camera",true,dev.id,
        CameraStateSignal{CameraSignalState::Disconnected,camera},PlcSignalPayload{address.id,0x1234}};
    const auto tcp_device=tcp_server.resource("visionpro.tcp");
    const auto tcp=take(open_communication(tcp_device));
    const auto workflow=id<WorkflowId>();
    const CommunicationSignalRule busy{id<CommunicationSignalId>(),"busy",true,tcp_device.id,
        WorkflowStateSignal{WorkflowSignalState::Busy,workflow,1},TcpSignalPayload{{'B'}}};
    CommunicationOutput out;
    CommunicationOutput::Targets targets{{dev.id,lease},{tcp_device.id,tcp}};
    out.publish(identity, {rule,busy},targets, {}, std::array{source_camera(camera, 42)});
    lease->activate();
    tcp->activate();
    const auto peer = l.accept_client(); until([&] { return lease->output_epoch().id >= 2; });
    const auto other=tcp_server.accept_client(); until([&] { return tcp->output_epoch().id >= 2; });
    auto req = [&](std::uint16_t addr) {
        std::array<std::uint8_t,12> p{}; receive(peer,p);
        check(p[2]==0 && p[3]==0 && p[4]==0 && p[5]==6 && p[6]==21 && p[7]==6 && p[8]==addr/256 &&
              p[9]==addr%256 && p[10]==0x12 && p[11]==0x34, "Unexpected Modbus FC06 notification or address.");
        return p;
    };
    out.camera_state(identity.session,camera,false);
    auto first = req(17);
    check(send(peer.value, reinterpret_cast<const char*>(first.data()),12,0)==12,"PLC echo failed.");
    until([&] { return out.status().sent==1; });
    // The same channel and rule are reused, but the resolved camera number changed.
    // Hold the transport behind a foreground read so that a stale job cannot have been sent yet.
    auto blocked = std::async(std::launch::async, [&] { return lease->read_register(76, 2s); });
    std::array<std::uint8_t,12> foreground{};
    receive(peer, foreground);
    check(foreground[7]==3 && foreground[9]==76, "Could not hold the PLC transport.");
    out.camera_state(identity.session, camera, false);
    out.publish(identity, {rule,busy}, targets, {}, std::array{source_camera(camera, 43)});
    const std::array<std::uint8_t,11> done{foreground[0],foreground[1],0,0,0,5,21,3,2,0,8};
    check(send(peer.value,reinterpret_cast<const char*>(done.data()),11,0)==11 && take(blocked.get())==8 &&
        !readable(peer,150ms), "A queued response survived a change of camera number.");
    auto occupied = std::async(std::launch::async,[&] { return lease->read_register(77,2s); });
    std::array<std::uint8_t,12> read{}; receive(peer,read);
    check(read[7]==3 && read[9]==77,"Foreground node did not reserve the same PLC connection.");
    out.camera_state(identity.session,camera,false); // Old FC06 is now waiting behind the node.
    auto changed = address; changed.address=32;
    targets[dev.id]=lease->borrow("same PLC",std::vector{changed});
    out.publish(identity,{rule,busy},targets, {}, std::array{source_camera(camera, 43)});
    const std::array<std::uint8_t,11> reply{read[0],read[1],0,0,0,5,21,3,2,0,9};
    check(send(peer.value,reinterpret_cast<const char*>(reply.data()),11,0)==11 && take(occupied.get())==9,
        "Republishing the write address disturbed the foreground read.");
    out.camera_state(identity.session,camera,false); (void)req(32);
    out.workflow_state(identity.session,workflow,true);
    check(readable(other,500ms), "An unacknowledged PLC write blocked an independent TCP output.");
    expect(other,{'B','1'});
    // The wire write was seen, but no acknowledgement reached VisionPro.
    until([&] { return out.status().failed==1; });
    check(out.status().last_error->code==ErrorCode::ExternalEffectUnknown, "An unconfirmed PLC write was hidden.");
    take(lease->connect()); const auto replacement=l.accept_client();
    check(!readable(replacement,100ms), "Unconfirmed FC06 was replayed on reconnect.");
}
void typed_notification() {
    Listener server;
    auto device=server.resource("visionpro.modbus.tcp");
    PlcAddressItem address{id<PlcAddressId>(),"结果",PlcFunction::WriteMultiple,0x1234};
    address.quantity=2;address.unit=std::uint8_t{5};address.value_type=PlcValueType::Float32;address.order=PlcByteOrder::CDAB;
    std::get<DeviceResource>(device.location).configuration=take(communication_config("127.0.0.1",ntohs(server.address.sin_port),
        7,CommunicationSettings{true,false},std::vector{address}));
    auto lease=take(open_communication(device));
    const auto snapshot=initial();
    const auto camera=id<ResourceId>();
    CommunicationSignalRule rule{id<CommunicationSignalId>(),"类型通知",true,device.id,
        CameraStateSignal{CameraSignalState::Connected,camera},PlcSignalPayload{address.id,0,{},"1.5"}};
    CommunicationOutput out;
    out.publish(snapshot,{rule},{{device.id,lease}}, {}, std::array{source_camera(camera, 1)});
    lease->activate();
    const auto peer=server.accept_client();until([&]{return lease->output_epoch().id>=2;});
    out.camera_state(snapshot.session,camera,true);
    std::array<std::uint8_t,17> request{};receive(peer,request);
    check(std::ranges::equal(std::span{request}.subspan(2),Bytes{0,0,0,11,5,16,0x12,0x34,0,2,4,0,0,0x3f,0xc0}),
        "Typed notification sent a different function, unit, byte order, or address.");
    request[5]=6;
    check(send(peer.value,reinterpret_cast<const char*>(request.data()),12,0)==12,"Could not acknowledge typed notification.");
    until([&]{return out.status().sent==1;});
}

void plc_heartbeat() {
    Listener server;
    auto dev=server.resource("visionpro.modbus.tcp");
    const PlcAddressItem alternating{id<PlcAddressId>(),"alternating",PlcFunction::WriteSingle,24,1500};
    const PlcAddressItem fixed{id<PlcAddressId>(),"fixed",PlcFunction::WriteSingle,25,1500};
    std::get<DeviceResource>(dev.location).configuration=take(communication_config("127.0.0.1",ntohs(server.address.sin_port),
        7,CommunicationSettings{true,true},std::vector{alternating,fixed}));
    const auto lease=take(open_communication(dev)); lease->activate();
    const auto identity=initial();
    const std::vector<CommunicationSignalRule> rules{
        {id<CommunicationSignalId>(),"two values",true,dev.id,HeartbeatSignal{180},PlcSignalPayload{alternating.id,1,std::uint16_t{2}}},
        {id<CommunicationSignalId>(),"constant",true,dev.id,HeartbeatSignal{180},PlcSignalPayload{fixed.id,0xbeef}}};
    CommunicationOutput out; out.publish(identity,rules,{{dev.id,lease}});
    auto round=[](const Socket& peer, std::uint16_t value) {
        bool saw_alternating=false, saw_fixed=false;
        for (int i=0;i<2;++i) {
            std::array<std::uint8_t,12> p{}; receive(peer,p);
            check(p[2]==0 && p[3]==0 && p[4]==0 && p[5]==6 && p[6]==7 && p[7]==6 && p[8]==0,
                "PLC heartbeat was not a single FC06 on the selected unit.");
            const auto word=static_cast<std::uint16_t>(p[10]*256+p[11]);
            if (p[9]==24 && !saw_alternating && word==value) { saw_alternating=true; }
            else if (p[9]==25 && !saw_fixed && word==0xbeef) { saw_fixed=true; }
            else { throw std::runtime_error("PLC heartbeat duplicated or used the wrong address or value."); }
            check(send(peer.value,reinterpret_cast<const char*>(p.data()),12,0)==12,"Heartbeat FC06 acknowledgement failed.");
        }
        check(saw_alternating && saw_fixed,"One independently configured PLC heartbeat was missing.");
    };
    const auto first=server.accept_client();
    round(first,1); round(first,2);
    until([&] { return out.status().sent==4; });
    lease->disconnect();
    check(!server.has_client(400ms),"A PLC heartbeat reopened a manually disabled target.");
    char byte{};
    check(recv(first.value,&byte,1,0)<=0 && out.status().sent==4,"Another heartbeat was written while disabled.");
    const auto start=Clock::now();
    take(lease->connect()); const auto second=server.accept_client();
    const auto remaining=std::chrono::duration_cast<std::chrono::milliseconds>(start+100ms-Clock::now());
    check(remaining<=0ms || !readable(second,remaining),"A missed FC06 heartbeat was replayed immediately at reconnect.");
    round(second,1);
    check(Clock::now()>=start+180ms,"The PLC heartbeat restarted before its configured full interval.");
    check(!readable(second,50ms),"A burst of missed PLC heartbeat writes followed reconnect.");
    round(second,2);
    until([&] { return out.status().sent==8; });
}
}
int main() {
    try {
        WSADATA d{}; check(WSAStartup(MAKEWORD(2,2),&d)==0,"Winsock initialization failed.");
        struct Finish { ~Finish() { WSACleanup(); } } finish;
        const std::pair<const char*,void(*)()> checks[]={{"clock",ticks},{"TCP",tcp},{"delay",delayed},{"connection",failed_first_connection},
            {"camera IDs",camera_numbers},{"FC06",plc},{"typed FC16",typed_notification},{"PLC heartbeat",plc_heartbeat}};
        for(const auto& [name,test]:checks)try{test();}catch(const std::exception& e){throw std::runtime_error(std::string(name)+": "+e.what());}
    } catch (const std::exception& e) { std::cerr<<e.what()<<'\n'; return 1; }
    return 0;
}
