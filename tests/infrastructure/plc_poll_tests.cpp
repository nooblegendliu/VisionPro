#include "communication_loopback.hpp"
#include <visionpro/core/runtime_id_factory.hpp>
#include <visionpro/infrastructure/solution_devices.hpp>

#include <algorithm>
#include <array>
#include <future>
#include <set>
#include <iostream>
#include <thread>

namespace {
using namespace visionpro::test::loopback;
using namespace std::chrono_literals;
using Request = std::array<std::uint8_t,12>;

template<class Predicate> void until(Predicate ready, const char* failure)
{
    const auto end = std::chrono::steady_clock::now() + 2s;
    while (!ready() && std::chrono::steady_clock::now() < end) { std::this_thread::sleep_for(3ms); }
    check(ready(), failure);
}
bool readable(const Socket& socket, long milliseconds)
{
    fd_set readers;
    FD_ZERO(&readers);
    FD_SET(socket.value, &readers);
    timeval timeout{milliseconds / 1000, milliseconds % 1000 * 1000};
    auto result = select(0, &readers, nullptr, nullptr, &timeout);
    check(result >= 0, "Loopback select failed.");
    return result != 0;
}
Request request(const Socket& socket, std::uint8_t function, std::uint16_t address, std::uint16_t count_or_value = 1)
{
    Request bytes{};
    receive(socket, bytes);
    check(bytes[2] == 0 && bytes[3] == 0 && bytes[4] == 0 && bytes[5] == 6 && bytes[6] == 255 &&
        bytes[7] == function && ((bytes[8] << 8) | bytes[9]) == address && ((bytes[10] << 8) | bytes[11]) == count_or_value,
        "Unexpected Modbus function, unit, address or value.");
    return bytes;
}
template<std::size_t N> void reply(const Socket& socket, const std::array<std::uint8_t,N>& bytes)
{
    check(send(socket.value, reinterpret_cast<const char*>(bytes.data()), static_cast<int>(N), 0) == static_cast<int>(N),
        "Loopback PLC could not reply.");
}
void answer(const Socket& socket, const Request& req, std::uint16_t value)
{
    reply(socket, std::array<std::uint8_t,11>{req[0], req[1], 0, 0, 0, 5, 255, 3, 2,
        static_cast<std::uint8_t>(value >> 8), static_cast<std::uint8_t>(value)});
}
PlcAddressItem row(std::uint16_t address, std::optional<std::uint32_t> interval, bool dedup = false)
{
    return {take(IdFactory::generate<PlcAddressId>()), "row", PlcFunction::ReadHolding, address, 1200, interval, dedup};
}
void configure(ResourceDefinition& definition, std::vector<PlcAddressItem> entries)
{
    auto endpoint = take(communication_endpoint(definition));
    std::get<DeviceResource>(definition.location).configuration = take(communication_config(
        endpoint.host, endpoint.port, endpoint.unit, endpoint.settings, std::move(entries)));
}
PlcPollStatus sample(const CommunicationLease& lease, PlcAddressId id)
{
    const auto rows = lease.poll_status();
    auto item = std::ranges::find(rows, id, &PlcPollStatus::id);
    check(item != rows.end(), "Configured polling item was not present.");
    return *item;
}

void contiguous_blocks()
{
    Listener peer;
    auto polled = row(65490, 170, true);
    polled.quantity = 2;
    auto manual = row(7, {});
    manual.quantity = 2;
    auto device = peer.resource("visionpro.modbus.tcp");
    configure(device, {polled, manual});
    auto endpoint = take(communication_endpoint(device));
    check(endpoint.addresses && endpoint.addresses->front().quantity == 2, "Register count did not roundtrip.");
    auto lease = take(open_communication(device));
    take(lease->connect());
    auto first = peer.accept_client();
    auto stream = take(lease->arm_events());
    const auto serve = [](const Socket& socket, std::uint16_t address, std::uint8_t suffix) {
        const auto req = request(socket, 3, address, 2);
        reply(socket, std::array<std::uint8_t,13>{req[0],req[1],0,0,0,7,255,3,4,0,0x5c,0x41,suffix});
    };
    auto monitor = lease->monitor();
    auto debug = std::async(std::launch::async, [&] { return lease->debug_read_block(lease->output_epoch().id, manual.id, 1s); });
    serve(first, manual.address, 0x44);
    using Bytes = std::vector<std::uint8_t>;
    check(take(debug.get()) == Bytes{0,0x5c,0x41,0x44}, "Manual read lost the second register.");
    const auto captured = monitor->take();
    const auto response = std::ranges::find_if(captured.records, [](const auto& record) {
        return record->kind == CommunicationTraceKind::ReceiveFrame;
    });
    check(response != captured.records.end() && (*response)->first_register == manual.address && (*response)->bytes.size() == 13,
        "The captured FC03 response could not be associated with its actual register address.");
    serve(first, polled.address, 0x44);
    const auto ev = take(stream->next(1s));
    const auto& data = std::get<PlcPollUpdate>(ev.data);
    check(!data.value && data.bytes == Bytes{0,0x5c,0x41,0x44}, "Group event truncated to a scalar.");
    serve(first, polled.address, 0x44);
    serve(first, polled.address, 0x45);
    const auto changed = take(stream->next(1s));
    check(std::get<PlcPollUpdate>(changed.data).bytes == Bytes{0,0x5c,0x41,0x45} &&
        changed.sequence == ev.sequence + 1 && sample(*lease, polled.id).reads == 3 && sample(*lease, polled.id).sampled_at,
        "Block dedup must compare all registers and count identical poll responses as reads.");
    lease->disconnect();
    check(sample(*lease, polled.id).bytes.empty() && !sample(*lease, polled.id).sampled_at, "Stopped device showed an old sample.");
    check(std::holds_alternative<Diagnostic>(stream->next(100ms)), "Disable produced an old block event.");
    take(lease->connect());
    auto fresh = peer.accept_client();
    serve(fresh, polled.address, 0x45);
    const auto initial = take(stream->next(1s));
    check(initial.generation != ev.generation && std::get<PlcPollUpdate>(initial.data).bytes == Bytes{0,0x5c,0x41,0x45},
        "An identical first sample after reconnect was suppressed.");
    const auto bad = request(fresh, 3, polled.address, 2);
    answer(fresh, bad, 92); // Valid one-register answer, invalid for a two-register request.
    check(std::holds_alternative<Diagnostic>(stream->next(1s)) && sample(*lease, polled.id).bytes.empty(),
        "A short answer published the first half of a block.");
}

void shared_polling()
{
    Listener peer;
    auto device = peer.resource("visionpro.modbus.tcp", CommunicationSettings{});
    auto polled = row(10, 75, true), untouched = row(40, {}), write = row(80, {});
    write.function = PlcFunction::WriteSingle;
    configure(device, {polled, untouched, write});
    SolutionDevices manager;
    IdSequence<ConfigSnapshotId> snapshots;
    const auto session = take(IdFactory::generate<SolutionSessionId>());
    const visionpro::workflow::SnapshotIdentity first{session, take(snapshots.next())};
    manager.activate(first, std::array{device});
    auto node = take(manager.communication(device, first));
    check(node->poll_status().size() == 1, "Unselected/FC06 address was scheduled.");
    auto revised = device;
    auto changed = polled;
    changed.address = 11;
    changed.suppress_duplicates = false;
    configure(revised, {changed, untouched, write});
    const visionpro::workflow::SnapshotIdentity second{session, take(snapshots.next())};
    {
        auto socket = peer.accept_client();
        for (const auto value : {8, 8, 13}) { answer(socket, request(socket, 3, 10), static_cast<std::uint16_t>(value)); }
        until([&] { return sample(*node, polled.id).reads == 3; }, "PLC poll results did not arrive.");
        const auto counts = sample(*node, polled.id);
        check(counts.value == 13 && counts.updates == 2 && !counts.error, "Deduplication changed the read count or lost a changed value.");

        const auto pending = request(socket, 3, 10);
        std::promise<void> started;
        auto submitting = started.get_future();
        auto foreground = std::async(std::launch::async, [&] { started.set_value(); return node->write_register(80, 76, 2s); });
        submitting.wait();
        check(!readable(socket, 25) && !peer.has_client(), "Foreground FC06 overlapped the pending FC03 or opened another socket.");
        answer(socket, pending, 13);
        reply(socket, request(socket, 6, 80, 76));
        take(foreground.get());

        const auto rejected = request(socket, 3, 10);
        reply(socket, std::array<std::uint8_t,9>{rejected[0],rejected[1],0,0,0,3,255,0x83,2});
        until([&] { return sample(*node, polled.id).error.has_value(); }, "Modbus exception diagnostic missing.");
        const auto rejected_status = sample(*node, polled.id);
        check(!rejected_status.value && rejected_status.error->location.resource == device.id &&
            rejected_status.error->external && rejected_status.error->external->raw_code == 2 &&
            node->status().phase == CommunicationPhase::Connected, "A valid exception was mistaken for a disconnect or left a stale value.");

        const auto old_request = request(socket, 3, 10);
        manager.activate(second, std::array{revised});
        auto current = take(manager.communication(revised, second));
        check(take(node->resolve_address(polled.id, PlcFunction::ReadHolding)).address == 10 &&
            take(current->resolve_address(polled.id, PlcFunction::ReadHolding)).address == 11, "Publication changed a borrower's pinned address.");
        answer(socket, old_request, 999);
        const auto new_request = request(socket, 3, 11);
        const auto initial = sample(*current, polled.id);
        check(!initial.value && !initial.error && initial.reads == 0 && !peer.has_client(),
            "An obsolete response reached the replacement item or publication reopened the socket.");
        answer(socket, new_request, 22);
        answer(socket, request(socket, 3, 11), 22);
        until([&] { return sample(*current, polled.id).reads == 2; }, "Replacement item did not produce both samples.");
        check(sample(*current, polled.id).updates == 2, "Disabling deduplication still suppressed a repeated value.");
    }
    until([&] { return node->status().phase == CommunicationPhase::Reconnecting; }, "Poller did not detect the peer disconnect.");
    check(!sample(*node, polled.id).value && sample(*node, polled.id).error, "An offline device still reported a valid PLC value.");
    {
        auto restored = peer.accept_client(4s);
        const auto fresh = request(restored, 3, 11);
        check(!sample(*node, polled.id).value, "Reconnect exposed an old reading before the PLC responded.");
        answer(restored, fresh, 22);
        until([&] { return sample(*node, polled.id).reads == 3; }, "Polling did not resume after reconnect.");
        (void)request(restored, 3, 11);
        take(manager.disconnect(revised));
        check(node->status().phase == CommunicationPhase::Disabled && !sample(*node, polled.id).value &&
            !peer.has_client(100ms), "Manual disable allowed polling to reconnect or left a stale reading.");
    }
    take(manager.connect(revised));
    auto manual = peer.accept_client();
    (void)request(manual, 3, 11);
    manager.close();
    char byte{};
    check(recv(manual.value, &byte, 1, 0) == 0 && !sample(*node, polled.id).value, "Solution close did not cancel and release the polling socket.");
}

void manual_connection_and_timeouts()
{
    Listener peer;
    auto device = peer.resource("visionpro.modbus.tcp", CommunicationSettings{false, false});
    auto polled = row(4, 30, true);
    polled.response_timeout_ms = 100;
    auto legacy = peer.resource("visionpro.modbus.tcp", std::nullopt);
    configure(legacy, {polled});
    const auto unconfirmed = open_communication(legacy);
    check(std::holds_alternative<Diagnostic>(unconfirmed) && std::get<Diagnostic>(unconfirmed).code == ErrorCode::InvalidResource,
        "An unconfirmed legacy endpoint was opened without a connection policy.");
    configure(device, {polled});
    const auto lease = take(open_communication(device));
    lease->activate();
    const auto check_unavailable = [&] {
        const auto result = lease->read_register(9, 1s);
        check(std::holds_alternative<Diagnostic>(result) && std::get<Diagnostic>(result).code == ErrorCode::InputUnavailable &&
            !peer.has_client(150ms), "Polling or foreground I/O connected without an explicit request.");
    };
    check_unavailable();
    take(lease->connect());
    auto read = std::async(std::launch::async, [&] { return lease->read_register(9, 1s); });
    auto socket = peer.accept_client();
    answer(socket, request(socket, 3, 9), 40);
    check(take(read.get()) == 40, "The first explicit read did not use the managed connection.");
    answer(socket, request(socket, 3, 4), 12);
    (void)request(socket, 3, 4); // Withhold the response to this poll.
    until([&] { return lease->status().phase == CommunicationPhase::Offline; }, "The address response timeout was ignored.");
    const auto expired = sample(*lease, polled.id);
    check(expired.error && expired.error->code == ErrorCode::SourceTimedOut && !expired.value &&
        expired.reads == 1 && !peer.has_client(150ms), "Invalid PLC timeout counts/diagnostic or unsolicited recovery.");
    check_unavailable();
    take(lease->connect());
    auto next = std::async(std::launch::async, [&] { return lease->read_register(9, 1s); });
    auto manual = peer.accept_client();
    answer(manual, request(manual, 3, 9), 41);
    check(take(next.get()) == 41, "Explicit read after manual reconnect failed.");
    answer(manual, request(manual, 3, 4), 12);
    until([&] { return sample(*lease, polled.id).reads == 2; }, "Polling did not resume after manual reconnect.");
    check(sample(*lease, polled.id).updates == 2, "Deduplication incorrectly compared across two connections.");
    const auto retiring = request(manual, 3, 4);
    lease->configure_polling({});
    answer(manual, retiring, 88);
    check(lease->poll_status().empty() && !readable(manual, 100), "Disabled polling continued to issue queries.");
}

void typed_addresses()
{
    Listener peer;
    auto device=peer.resource("visionpro.modbus.tcp",CommunicationSettings{});
    auto one=row(10,150,true),two=row(11,150,true),alias=row(11,{},true),remote=row(20,{}),write=row(30,{});
    one.unit=std::uint8_t{2};two.unit=std::uint8_t{2};one.auto_group=two.auto_group=true;
    alias.unit=std::uint8_t{2};alias.follows=two.id;alias.upload=true;
    remote.unit=std::uint8_t{9};
    write.unit=std::uint8_t{9};write.function=PlcFunction::WriteMultiple;write.value_type=PlcValueType::UInt32;write.order=PlcByteOrder::CDAB;write.quantity=2;
    configure(device,{one,two,alias,remote,write});
    const auto parsed=take(communication_endpoint(device));
    check(parsed.addresses.value()==std::vector{one,two,alias,remote,write},"Typed PLC definitions did not roundtrip");
    auto invalid=alias;invalid.unit=std::uint8_t{9};
    check(std::holds_alternative<Diagnostic>(communication_config("127.0.0.1",7000,255,{},std::vector{two,invalid})),
        "A follow address on a different station was accepted");
    auto lease=take(open_communication(device));
    auto second=lease->borrow("node 2",parsed.addresses);
    auto monitor=lease->monitor();
    auto stream=take(lease->arm_events());take(lease->connect());
    auto client=peer.accept_client();
    auto sample_group=[&](std::uint8_t value){
        Request req;receive(client,req);
        check(req[6]==2&&req[7]==3&&req[8]==0&&req[9]==10&&req[11]==2,"Expected one grouped FC03 on station 2");
        reply(client,std::array<std::uint8_t,13>{req[0],req[1],0,0,0,7,2,3,4,0,9,0,value});
    };
    sample_group(1);
    for(int i=0;i<3;++i)take(stream->next(1s));
    bool traced_group=false;
    for(const auto& record:monitor->take().records){
        if(!record->plc_data)continue;
        traced_group=record->bytes.size()==13 && std::ranges::equal(record->plc_data->slice(one,parsed.unit),std::array{0,9}) &&
            std::ranges::equal(record->plc_data->slice(alias,parsed.unit),std::array{0,1}) && record->plc_data->slice(remote,parsed.unit).empty();
    }
    check(traced_group,"Grouped PLC trace did not preserve raw frame, station and follower slices");
    auto upload_change=one;upload_change.upload=true;
    lease->configure_polling(std::vector{upload_change,two,alias,remote,write});
    check(sample(*lease,one.id).reads==1,"Changing only upload reset the PLC sampling history");
    sample_group(2);
    std::set<PlcAddressId> changed;
    for(int i=0;i<2;++i){
        auto event=take(stream->next(1s));changed.insert(std::get<PlcPollUpdate>(event.data).address);
    }
    check(changed==std::set<PlcAddressId>{two.id,alias.id} && sample(*lease,one.id).updates==1,"Per-address deduplication failed after grouped read");
    auto reading=std::async(std::launch::async,[&]{return second->read_register(remote,1s);});
    Request rr;receive(client,rr);check(rr[6]==9&&rr[7]==3&&rr[9]==20,"Address-level station was lost by a second lease");
    reply(client,std::array<std::uint8_t,11>{rr[0],rr[1],0,0,0,5,9,3,2,0,7});
    check(take(reading.get())==7,"Read on shared connection failed");
    auto writing=std::async(std::launch::async,[&]{return second->write_plc(write,std::int64_t{0x12345678},1s);});
    std::array<std::uint8_t,17> w{};receive(client,w);
    check(w[5]==11&&w[6]==9&&w[7]==16&&w[9]==30&&w[11]==2&&w[12]==4&&
        w[13]==0x56&&w[14]==0x78&&w[15]==0x12&&w[16]==0x34,"FC16 address, byte count or CDAB encoding changed");
    reply(client,std::array<std::uint8_t,12>{w[0],w[1],0,0,0,6,9,16,0,30,0,2});take(writing.get());
    auto string_item=write;string_item.value_type=PlcValueType::String;string_item.string_nul=true;string_item.order=PlcByteOrder::BADC;
    check(take(encode_plc_value(string_item,std::string("ABC")))==std::vector<std::uint8_t>{'B','A',0,'C'},"Odd text/NUL swap corrupted PLC data");
    check(!peer.has_client() && lease->shares_connection(*second),"PLC node opened a second physical connection");
    auto lost=std::async(std::launch::async,[&]{return second->write_plc(write,std::int64_t{42},1s);});
    receive(client,w);check(w[7]==16,"Expected one FC16 before disconnect");shutdown(client.value,SD_BOTH);
    auto outcome=lost.get();check(std::get<Diagnostic>(outcome).code==ErrorCode::ExternalEffectUnknown,"Lost FC16 acknowledgement was reported as a definite write failure");
    lease->disconnect();take(lease->connect());auto recovered=peer.accept_client();auto stale=stream->next(30ms);
    check(std::holds_alternative<Diagnostic>(stale),"Old poll event replayed after reconnect");
    Request next;receive(recovered,next);check(next[7]==3,"Unconfirmed FC16 was replayed after reconnect");lease->disconnect();
}
void multiple_addresses()
{
    Listener peer;
    auto device = peer.resource("visionpro.modbus.tcp", CommunicationSettings{});
    const auto a = row(17, 40, true), b = row(18, 40, false);
    configure(device, {a, b});
    const auto lease = take(open_communication(device));
    lease->activate();
    auto socket = peer.accept_client();
    for (int i = 0; i < 4; ++i) {
        Request req{};
        receive(socket, req);
        check(req[6] == 255 && req[7] == 3 && req[8] == 0 && (req[9] == 17 || req[9] == 18) && req[10] == 0 && req[11] == 1,
            "Independent addresses must issue individual single-register reads.");
        answer(socket, req, 7);
    }
    until([&] { return sample(*lease, a.id).reads + sample(*lease, b.id).reads == 4; }, "Multiple-address poll results missing.");
    check(sample(*lease, a.id).reads == 2 && sample(*lease, a.id).updates == 1 &&
        sample(*lease, b.id).reads == 2 && sample(*lease, b.id).updates == 2 && !peer.has_client(),
        "Address-local values, deduplication preferences or connection sharing were mixed.");
    lease->disconnect();
    auto unpolled = take(open_communication(peer.resource("visionpro.modbus.tcp")));
    unpolled->activate();
    auto idle = peer.accept_client();
    check(unpolled->poll_status().empty() && !readable(idle, 120), "An endpoint began polling with no selected addresses.");
}
} // namespace

int main()
{
    try {
        WSADATA data{};
        check(WSAStartup(MAKEWORD(2, 2), &data) == 0, "Fixture Winsock startup failed.");
        struct Cleanup { ~Cleanup() { WSACleanup(); } } cleanup;
        typed_addresses();
        contiguous_blocks();
        shared_polling();
        manual_connection_and_timeouts();
        multiple_addresses();
        return 0;
    } catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
}
