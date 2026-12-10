#include "communication_loopback.hpp"
#include <visionpro/core/runtime_id_factory.hpp>
#include <visionpro/infrastructure/solution_devices.hpp>
#include <visionpro/infrastructure/device_migration.hpp>
#include <visionpro/infrastructure/plc_address.hpp>

#include <array>
#include <future>
#include <iostream>
#include <thread>

namespace {
using namespace visionpro::test::loopback;
using namespace std::chrono_literals;

template<class T> Diagnostic rejects(Result<T> value, ErrorCode code)
{
    const auto* failure = std::get_if<Diagnostic>(&value);
    check(failure && failure->code == code, "Unexpected diagnostic for communication operation.");
    return *failure;
}

void plc_address_migration()
{
    using namespace visionpro::workflow;
    const auto protocol = take(SchemaIdFactory::parse<SchemaId>("visionpro.modbus.tcp"));
    const auto slot = take(SchemaIdFactory::parse<SchemaId>("endpoint"));
    const auto address = take(SchemaIdFactory::parse<ParameterId>("address"));
    const auto timeout = take(SchemaIdFactory::parse<ParameterId>("timeout_ms"));
    ResourceDefinition resource{take(IdFactory::generate<ResourceId>()), "PLC", ResourceKind::Device,
        DeviceResource{protocol, take(communication_config("127.0.0.1", 502, 17, std::nullopt))}};
    const auto make = [&](std::string_view tool, std::int64_t total) {
        return Node{take(IdFactory::generate<NodeId>()), std::string(tool), ToolConfiguration{take(SchemaIdFactory::parse<ToolTypeId>(tool)), 1},
            {{address, {ConfigValue::integer(8)}}, {timeout, {ConfigValue::integer(total)}}},
            {{slot, {resource.id, ResourceKind::Device, {}}}}};
    };
    auto reader = make("visionpro.plc.read", 150), other = make("visionpro.plc.read", 400), writer = make("visionpro.plc.write", 200);
    auto dynamic = make("visionpro.plc.read", 300), unknown = make("visionpro.plc.write", 400);
    const auto variable = take(IdFactory::generate<VariableId>());
    dynamic.bindings.front().sources = {GlobalReference{variable, {}, {}}};
    std::get<ToolConfiguration>(unknown.configuration).config_version = 77;
    Workflow flow{take(IdFactory::generate<WorkflowId>()), "Line", {slot, 1}, {reader, other, writer, dynamic, unknown}};
    Solution draft{take(IdFactory::generate<SolutionId>()), "Plant", 1, 1, {flow}, {resource}};
    DeviceMigrationReport report;
    migrate_plc_devices(draft, report);
    auto& nodes = draft.workflows.front().nodes;
    auto endpoint = take(communication_endpoint(draft.resources.front()));
    check(report.applied.size() == 3 && report.conflicts.size() == 2 && !endpoint.settings &&
        endpoint.addresses && endpoint.addresses->size() == 2 && endpoint.unit == 17, "Wrong conversion or conflict count.");
    auto read_id = *take(plc_node_address(nodes[0])), write_id = *take(plc_node_address(nodes[2]));
    check(read_id != write_id && *take(plc_node_address(nodes[1])) == read_id && !take(plc_node_address(nodes[3])) &&
        !take(plc_node_address(nodes[4])), "Migration did not preserve FC03/FC06 identity or unresolved bindings.");
    check(report.conflicts[0].source.find(dynamic.id.to_string()) != std::string::npos &&
        report.conflicts[0].detail.find(variable.to_string()) != std::string::npos &&
        report.conflicts[1].detail.find("77") != std::string::npos, "Migration lost the source of a conflict.");
    check(*std::get<ConfigValue>(nodes[0].bindings.front().sources.front()).as_int64() == 150 &&
        *std::get<ConfigValue>(nodes[1].bindings.front().sources.front()).as_int64() == 400, "Different node deadlines were merged.");
    auto table = *endpoint.addresses;
    table[0].response_timeout_ms = 30;
    auto policy = CommunicationSettings{false, false};
    auto& config = std::get<DeviceResource>(draft.resources.front().location).configuration;
    config = take(communication_config(endpoint.host, endpoint.port, endpoint.unit, policy, table));
    const auto lease = take(open_communication(draft.resources.front()));
    check(take(lease->resolve_address(read_id, PlcFunction::ReadHolding)).response_timeout_ms == 30 &&
        lease->status().phase == CommunicationPhase::Disabled, "Configured response timeout or enable policy was lost.");
    rejects(lease->resolve_address(read_id, PlcFunction::WriteSingle), ErrorCode::ResourceKindMismatch);
    rejects(lease->resolve_address(take(IdFactory::generate<PlcAddressId>()), PlcFunction::ReadHolding), ErrorCode::ResourceNotFound);
    table.push_back(table.front());
    rejects(communication_config(endpoint.host, endpoint.port, endpoint.unit, policy, table), ErrorCode::DuplicateIdentity);
    table.pop_back();
    table.back().response_timeout_ms = 0;
    rejects(communication_config(endpoint.host, endpoint.port, endpoint.unit, policy, table), ErrorCode::ConstraintViolation);
    nodes = {reader};
    DeviceMigrationReport conflict;
    migrate_plc_devices(draft, conflict);
    check(conflict.applied.empty() && conflict.conflicts.size() == 1 && !take(plc_node_address(nodes.front())) &&
        conflict.conflicts.front().detail.find("FC03") != std::string::npos && conflict.conflicts.front().detail.find("30 ms") != std::string::npos &&
        conflict.conflicts.front().detail.find("150 ms") != std::string::npos && conflict.conflicts.front().detail.find(read_id.to_string()) != std::string::npos,
        "A numeric address with no separate response limit was silently bound to a different policy.");
    for(int mismatch=0;mismatch<3;++mismatch){
        auto incompatible=endpoint.addresses->front();
        if(mismatch==0)incompatible.unit=std::uint8_t{2};
        else if(mismatch==1)incompatible.value_type=PlcValueType::Int16;
        else incompatible.order=PlcByteOrder::BADC;
        config=take(communication_config(endpoint.host,endpoint.port,endpoint.unit,policy,std::vector{incompatible}));
        const auto original=config;
        DeviceMigrationReport audit;migrate_plc_devices(draft,audit);
        check(audit.applied.empty() && audit.conflicts.size()==1 && config==original && !take(plc_node_address(nodes.front())),
            "Old unsigned numeric node was rebound to a different station, type or byte order");
    }
}

void plc_cancel()
{
    Listener listener;
    const auto resource = listener.resource("visionpro.modbus.tcp");
    auto lease = take(open_communication(resource));
    lease->activate();
    std::stop_source stop;
    auto write = std::async(std::launch::async, [&] { return lease->write_register(65535, 0, 3s, stop.get_token()); });
    const auto peer = listener.accept_client();
    std::array<std::uint8_t, 12> request;
    receive(peer, request);
    check(request[6] == 255 && request[7] == 6 && request[8] == 255 && request[9] == 255 && request[10] == 0
        && request[11] == 0, "Unexpected FC06 request for the configured unit, address and zero value.");

    // The first write still owns this transaction. A concurrent command expires before it can send anything.
    const auto waiting = rejects(lease->read_register(1, 40ms), ErrorCode::SourceTimedOut);
    check(waiting.location.resource == resource.id, "Queued timeout lost its resource identity.");
    stop.request_stop();
    const auto interrupted = rejects(write.get(), ErrorCode::ExternalEffectUnknown);
    check(interrupted.location.resource == resource.id && interrupted.external && interrupted.external->provider_domain
        && interrupted.external->provider_domain->text() == "visionpro.communication.runtime"
        && interrupted.external->raw_code == static_cast<std::int64_t>(ErrorCode::SourceCancelled),
        "An unconfirmed FC06 cancelled after transmission must retain the cancellation cause.");
    char excess;
    check(recv(peer.value, &excess, 1, 0) == 0, "A queued operation or an implicit write replay reached the old connection.");

    take(lease->connect());
    auto next = std::async(std::launch::async, [&] { return lease->read_register(65535, 2s); });
    const auto reopened = listener.accept_client();
    std::array<std::uint8_t, 12> read;
    receive(reopened, read);
    check(read[7] == 3 && read[10] == 0 && read[11] == 1 && (read[0] != request[0] || read[1] != request[1]),
        "The next explicit transaction must issue a fresh single-register FC03.");
    const std::array<std::uint8_t, 11> reply{read[0], read[1], 0, 0, 0, 5, 255, 3, 2, 0xff, 0xff};
    check(send(reopened.value, reinterpret_cast<const char*>(reply.data()), static_cast<int>(reply.size()), 0) == static_cast<int>(reply.size()),
        "Loopback reply failed.");
    check(take(next.get()) == 65535, "FC03 lost the unsigned register value on a fresh connection.");
}

void plc_response_deadline()
{
    Listener peer;
    const auto lease = take(open_communication(peer.resource("visionpro.modbus.tcp")));
    lease->activate();
    auto first = std::async(std::launch::async, [&] { return lease->read_register(1, 2s); });
    const auto socket = peer.accept_client();
    std::array<std::uint8_t, 12> req{};
    receive(socket, req);
    auto second = std::async(std::launch::async, [&] { return lease->write_register(2, 55, 2s, {}, 90); });
    check(second.wait_for(180ms) == std::future_status::timeout, "Address response timer started before the request reached the wire.");
    const std::array<std::uint8_t, 11> reply{req[0], req[1], 0, 0, 0, 5, 255, 3, 2, 0, 1};
    check(send(socket.value, reinterpret_cast<const char*>(reply.data()), static_cast<int>(reply.size()), 0) == 11, "FC03 reply failed.");
    check(take(first.get()) == 1, "Queued transaction disturbed the current request.");
    receive(socket, req);
    check(req[7] == 6 && req[9] == 2, "FC06 did not proceed after waiting for the shared resource.");
    check(second.wait_for(800ms) == std::future_status::ready, "The per-address reply deadline was ignored.");
    auto failure = rejects(second.get(), ErrorCode::ExternalEffectUnknown);
    check(failure.external && failure.external->raw_code == static_cast<std::int64_t>(ErrorCode::SourceTimedOut),
        "FC06 did not retain the cause of its unknown outcome.");
    take(lease->connect());
    auto short_total = std::async(std::launch::async, [&] { return lease->read_register(2, 200ms, {}, 2000); });
    const auto fresh = peer.accept_client();
    receive(fresh, req);
    check(short_total.wait_for(800ms) == std::future_status::ready, "A long address timeout extended the node's total deadline.");
    rejects(short_total.get(), ErrorCode::SourceTimedOut);
}

void frame_boundaries()
{
    Listener listener;
    const auto resource = listener.resource("visionpro.tcp");
    auto lease = take(open_communication(resource));
    lease->activate();
    rejects(lease->write_register(0, 0, 1s), ErrorCode::ResourceKindMismatch);
    std::vector<std::uint8_t> payload(65537, 0xab);
    rejects(lease->send_frame(payload, 1s), ErrorCode::SizeOverflow);
    payload.pop_back();
    payload.front() = 0;
    payload.back() = 0;
    auto pending = std::async(std::launch::async, [&] { return lease->send_frame(payload, 2s); });
    const auto peer = listener.accept_client();
    std::vector<std::uint8_t> actual(payload.size());
    receive(peer, actual);
    take(pending.get());
    check(actual == payload, "Maximum-sized frame changed on the wire.");
}

void await_phase(const CommunicationLease& lease, CommunicationPhase phase)
{
    const auto end = std::chrono::steady_clock::now() + 2s;
    while (lease.status().phase != phase && std::chrono::steady_clock::now() < end) {
        std::this_thread::sleep_for(5ms);
    }
    check(lease.status().phase == phase, "Unexpected communication connection state.");
}

void managed_tcp()
{
    Listener peer;
    const auto definition = peer.resource("visionpro.tcp", CommunicationSettings{true, true});
    SolutionDevices owner;
    IdSequence<ConfigSnapshotId> revisions;
    const auto session = take(IdFactory::generate<SolutionSessionId>());
    const visionpro::workflow::SnapshotIdentity initial{session, take(revisions.next())};
    const auto definitions = std::array{definition};
    check(!peer.has_client() && owner.status(definition).phase == DevicePhase::Unpublished, "Inspection opened a connection.");
    owner.activate(initial, definitions);
    auto first = take(owner.communication(definition, initial));
    auto renamed = definition;
    renamed.name += " (renamed)";
    const auto published = std::array{renamed};
    const visionpro::workflow::SnapshotIdentity next{session, take(revisions.next())};
    owner.activate(next, published);
    auto second = take(owner.communication(renamed, next));
    check(second->display_name() == renamed.name && first->display_name() == definition.name,
        "The shared endpoint must retain each invocation's published name.");
    {
        auto connection = peer.accept_client();
        await_phase(*first, CommunicationPhase::Connected);
        take(first->send_frame({42}, 1s));
        take(second->send_raw({43}, 1s));
        std::array<std::uint8_t, 2> bytes{};
        receive(connection, bytes);
        check(bytes == std::array<std::uint8_t, 2>{42,43} && !peer.has_client(),
            "Two operations did not share the original connection and wire encodings.");
    }
    // The peer drops an otherwise idle connection. No node is running to provoke a reconnect.
    auto recovered = peer.accept_client(4s);
    await_phase(*first, CommunicationPhase::Connected);
    check(first->status().reconnect_attempts == 1, "The shared endpoint scheduled duplicate recoveries.");
    take(second->send_raw({99}, 1s));
    std::array<std::uint8_t, 1> fresh{};
    receive(recovered, fresh);
    check(fresh[0] == 99 && !peer.has_client(), "New operation did not use the recovered connection.");

    auto waiting = std::async(std::launch::async, [&] { return first->receive_frame(5s); });
    check(waiting.wait_for(40ms) == std::future_status::timeout, "Receiver did not wait on the shared stream.");
    take(owner.disconnect(renamed));
    rejects(waiting.get(), ErrorCode::SourceCancelled);
    auto disabled = renamed;
    std::get<DeviceResource>(disabled.location).configuration =
        take(communication_config("127.0.0.1", ntohs(peer.address.sin_port), 255, CommunicationSettings{false, true},{},{},{},TcpReceiveMode::ReadChunk));
    owner.activate({session, take(revisions.next())}, std::array{disabled});
    rejects(first->send_frame({7}, 200ms), ErrorCode::InputUnavailable);
    check(second->status().phase == CommunicationPhase::Disabled && !peer.has_client(), "A node re-enabled a manually stopped device.");
    char tail{};
    check(recv(recovered.value, &tail, 1, 0) == 0, "Manual disconnect did not close the existing peer socket.");
    take(owner.connect(disabled));
    auto manual = peer.accept_client();
    owner.activate({session, take(revisions.next())}, published);
    check(owner.status(renamed).phase == DevicePhase::Connected && !peer.has_client(),
        "Saving an enable switch replaced the active connection.");
    take(first->send_raw({100}, 1s));
    receive(manual, fresh);
    check(fresh[0] == 100 && !peer.has_client(), "Both nodes must see a manual reconnect.");
    owner.activate({session, take(revisions.next())}, {});
    rejects(first->send_raw({101}, 200ms), ErrorCode::InputUnavailable);
    rejects(owner.communication(definition, initial), ErrorCode::ResourceVersionMismatch);
    owner.activate({session, take(revisions.next())}, published);
    rejects(owner.communication(renamed, next), ErrorCode::ResourceVersionMismatch);
    owner.release(session);
    owner.activate(initial, definitions);
    rejects(owner.communication(definition, initial), ErrorCode::ResourceVersionMismatch);
    owner.close();
    owner.activate(initial, definitions);
    rejects(owner.communication(definition, initial), ErrorCode::InvalidResource);
}

void managed_modbus()
{
    Listener peer;
    auto definition = peer.resource("visionpro.modbus.tcp", CommunicationSettings{false, false});
    SolutionDevices owner;
    const visionpro::workflow::SnapshotIdentity revision{take(IdFactory::generate<SolutionSessionId>()),
        take(RuntimeIdFactory::from_value<ConfigSnapshotId>(1))};
    owner.activate(revision, std::array{definition});
    const auto writer = take(owner.communication(definition, revision));
    const auto reader = take(owner.communication(definition, revision));
    rejects(reader->read_register(8, 1s), ErrorCode::InputUnavailable);
    check(!peer.has_client(), "A disabled saved configuration connected on activation.");
    take(owner.connect(definition));
    {
        const auto socket = peer.accept_client();
        const auto item = take(IdFactory::generate<PlcAddressId>());
        auto catalog = definition;
        auto update = [&](std::uint16_t address, std::uint64_t version) {
            const auto saved = take(communication_endpoint(definition));
            std::get<DeviceResource>(catalog.location).configuration = take(communication_config(saved.host, saved.port,
                saved.unit, saved.settings, std::vector<PlcAddressItem>{{item, "R", PlcFunction::ReadHolding, address}}));
            const visionpro::workflow::SnapshotIdentity next{revision.session, take(RuntimeIdFactory::from_value<ConfigSnapshotId>(version))};
            owner.activate(next, std::array{catalog});
            return take(owner.communication(catalog, next));
        };
        auto first_book = update(16, 2);
        auto second_book = update(17, 3);
        check(take(first_book->resolve_address(item, PlcFunction::ReadHolding)).address == 16 &&
            take(second_book->resolve_address(item, PlcFunction::ReadHolding)).address == 17 &&
            owner.status(catalog).phase == DevicePhase::Connected && !peer.has_client(),
            "An address table edit must preserve the live socket and each run's own register selection.");
        auto write = std::async(std::launch::async, [&] { return writer->write_register(8, 123, 1s); });
        std::array<std::uint8_t,12> req{};
        receive(socket, req);
        check(req[5] == 6 && req[6] == 255 && req[7] == 6 && req[9] == 8 && req[11] == 123, "Wrong managed FC06.");
        check(send(socket.value, reinterpret_cast<const char*>(req.data()), static_cast<int>(req.size()), 0) == 12, "FC06 reply failed.");
        take(write.get());
        auto read = std::async(std::launch::async, [&] { return reader->read_register(8, 1s); });
        receive(socket, req);
        check(req[7] == 3 && !peer.has_client(), "Shared Modbus read used a second connection.");
        const std::array<std::uint8_t,11> reply{req[0], req[1], 0, 0, 0, 5, 255, 3, 2, 0, 123};
        check(send(socket.value, reinterpret_cast<const char*>(reply.data()), static_cast<int>(reply.size()), 0) == 11, "FC03 reply failed.");
        check(take(read.get()) == 123, "Shared Modbus read lost the confirmed value.");
        auto unconfirmed = std::async(std::launch::async, [&] { return writer->write_register(9, 77, 5s); });
        receive(socket, req);
        check(req[7] == 6, "Missing deliberate unconfirmed write.");
        take(owner.disconnect(definition));
        rejects(unconfirmed.get(), ErrorCode::ExternalEffectUnknown);
    }
    rejects(writer->write_register(9, 77, 100ms), ErrorCode::InputUnavailable);
    take(owner.connect(definition));
    {
        auto restarted = peer.accept_client();
        auto fresh = std::async(std::launch::async, [&] { return reader->read_register(9, 1s); });
        std::array<std::uint8_t,12> req{};
        receive(restarted, req);
        check(req[7] == 3 && req[9] == 9, "Connection restore replayed a previous write.");
        const std::array<std::uint8_t,11> reply{req[0], req[1], 0, 0, 0, 5, 255, 3, 2, 0, 77};
        check(send(restarted.value, reinterpret_cast<const char*>(reply.data()), static_cast<int>(reply.size()), 0) == 11, "FC03 reply failed.");
        check(take(fresh.get()) == 77, "Unconfirmed value could not be checked by a separate explicit read.");
    }
    await_phase(*reader, CommunicationPhase::Offline);
    rejects(reader->read_register(9, 200ms), ErrorCode::InputUnavailable);
    check(!peer.has_client(), "An operation connected despite auto-reconnect being off.");
}

void managed_plc_lost_acknowledgement()
{
    Listener peer;
    const auto definition = peer.resource("visionpro.modbus.tcp", CommunicationSettings{true, true});
    const auto lease = take(open_communication(definition));
    lease->activate();
    std::future<Result<std::monostate>> write;
    std::future<Result<std::uint16_t>> queued;
    {
        const auto socket = peer.accept_client();
        write = std::async(std::launch::async, [&] { return lease->write_register(4, 77, 4s); });
        std::array<std::uint8_t,12> req{};
        receive(socket, req);
        check(req[7] == 6 && req[9] == 4 && req[11] == 77, "Missing original FC06.");
        std::promise<void> started;
        auto ready = started.get_future();
        queued = std::async(std::launch::async, [&lease, signal = std::move(started)]() mutable {
            signal.set_value();
            return lease->read_register(4, 4s);
        });
        ready.wait();
        check(queued.wait_for(60ms) == std::future_status::timeout, "Read did not wait behind the in-flight write.");
        // The PLC applies the write but loses the response.
    }
    rejects(write.get(), ErrorCode::ExternalEffectUnknown);
    rejects(queued.get(), ErrorCode::SourceCancelled);
    const auto recovered = peer.accept_client(4s);
    auto fresh = std::async(std::launch::async, [&] { return lease->read_register(4, 2s); });
    std::array<std::uint8_t,12> req{};
    receive(recovered, req);
    check(req[7] == 3 && req[9] == 4, "Automatic recovery replayed an unconfirmed write.");
    const std::array<std::uint8_t,11> reply{req[0], req[1], 0, 0, 0, 5, 255, 3, 2, 0, 77};
    check(send(recovered.value, reinterpret_cast<const char*>(reply.data()), static_cast<int>(reply.size()), 0) == 11,
        "FC03 readback reply failed.");
    check(take(fresh.get()) == 77, "An explicit read could not verify the PLC after automatic recovery.");
}

void managed_backoff()
{
    // Keep ownership of the ephemeral port but do not listen, as when a PLC is powered off.
    Listener peer(false);
    const auto lease = take(open_communication(peer.resource("visionpro.modbus.tcp", CommunicationSettings{})));
    lease->activate();
    const auto failed = [&](std::size_t expected) {
        const auto limit = std::chrono::steady_clock::now() + 8s;
        while (std::chrono::steady_clock::now() < limit) {
            const auto state = lease->status();
            if (state.phase == CommunicationPhase::Reconnecting && state.reconnect_attempts == expected && state.last_error) {
                return std::chrono::steady_clock::now();
            }
            std::this_thread::sleep_for(10ms);
        }
        throw std::runtime_error("Expected managed endpoint to report a failed connection attempt.");
    };
    const auto initial = failed(0);
    const auto first = failed(1);
    const auto second = failed(2);
    check(first - initial >= 900ms && second - first >= 1900ms, "Retries bypassed the 1 and 2 second waits.");
    check(listen(peer.socket.value, 2) == 0, "Could not bring back the simulated PLC.");
    const auto restored = peer.accept_client(7s);
    check(std::chrono::steady_clock::now() - second >= 4900ms, "Recovery bypassed the 5 second wait.");
    await_phase(*lease, CommunicationPhase::Connected);
    check(lease->status().reconnect_attempts == 3 && !peer.has_client(), "Duplicate reconnect attempts were scheduled.");
}
}

int main(int argc, char** argv)
{
    try {
        rejects(communication_config("localhost", 502, 1), ErrorCode::InvalidResource);
        rejects(communication_config("127.0.0.1", 0, 1), ErrorCode::ConstraintViolation);
        rejects(communication_config("127.0.0.1", 502, 256), ErrorCode::ConstraintViolation);
        plc_address_migration();
        WSADATA data{};
        check(WSAStartup(MAKEWORD(2, 2), &data) == 0, "Could not initialize fixture Winsock.");
        struct Cleanup { ~Cleanup() { WSACleanup(); } } cleanup;
        if (argc == 2 && std::string_view(argv[1]) == "backoff") { managed_backoff(); return 0; }
        plc_cancel();
        plc_response_deadline();
        frame_boundaries();
        managed_tcp();
        managed_modbus();
        managed_plc_lost_acknowledgement();
        return 0;
    } catch (const std::exception& ex) { std::cerr << ex.what() << '\n'; return 1; }
}
