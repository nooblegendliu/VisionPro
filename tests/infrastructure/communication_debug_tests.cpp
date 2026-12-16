#include "communication_loopback.hpp"

#include <algorithm>
#include <future>
#include <iostream>
#include <thread>

namespace {
using namespace visionpro::test::loopback;
using namespace std::chrono_literals;
using Bytes = std::vector<std::uint8_t>;
using Kind = CommunicationTraceKind;
template<class T> void fails(const Result<T>& result, ErrorCode code)
{
    const auto* d = std::get_if<Diagnostic>(&result);
    if (!d || d->code != code) { throw std::runtime_error(d ? d->message : "Failure expected."); }
}
bool readable(const Socket& socket, std::chrono::milliseconds time)
{
    fd_set readers; FD_ZERO(&readers); FD_SET(socket.value, &readers);
    const timeval timeout{static_cast<long>(time.count() / 1000), static_cast<long>(time.count() % 1000 * 1000)};
    const int r = select(0, &readers, nullptr, nullptr, &timeout);
    check(r >= 0, "Fixture could not inspect socket."); return r != 0;
}
void put(const Socket& socket, std::span<const std::uint8_t> bytes)
{
    while (!bytes.empty()) {
        const int n = send(socket.value, reinterpret_cast<const char*>(bytes.data()), static_cast<int>(bytes.size()), 0);
        check(n > 0, "Fixture could not send bytes."); bytes = bytes.subspan(n);
    }
}
void expect_bytes(const Socket& socket, const Bytes& expected)
{
    Bytes bytes(expected.size()); receive(socket, bytes); check(bytes == expected, "Unexpected wire payload.");
}
std::vector<Bytes> select_rows(const CommunicationTraceBatch& batch, Kind kind, std::uint64_t epoch)
{
    std::vector<Bytes> result;
    std::uint64_t previous{};
    for (const auto& r : batch.records) {
        check(r->epoch == epoch && r->sequence > previous, "Trace sequence or physical connection incorrect.");
        previous = r->sequence;
        if (r->kind == kind) { result.push_back(r->bytes); }
    }
    return result;
}
Bytes flatten(const std::vector<Bytes>& rows)
{
    Bytes result;
    for (const auto& item : rows) { result.insert(result.end(), item.begin(), item.end()); }
    return result;
}
void tcp()
{
    Listener listener;
    auto def = listener.resource("visionpro.tcp");
    std::get<DeviceResource>(def.location).configuration = take(communication_config("127.0.0.1", ntohs(listener.address.sin_port),
        255, CommunicationSettings{true,false}, {}, Bytes{0x0D,0x0A}));
    const auto owner = take(open_communication(def));
    auto lease = owner->borrow("published");
    const auto monitor = lease->monitor();
    monitor->clear();
    fails(lease->debug_send(0, {0x77}, 1s), ErrorCode::InputUnavailable);
    fails(lease->debug_receive(0, 1s), ErrorCode::InputUnavailable);
    check(monitor->take().records.empty() && !listener.has_client(50ms), "Opening/refreshing the monitor created network traffic.");
    take(owner->connect());
    auto peer = listener.accept_client();
    const auto epoch = lease->output_epoch().id;
    auto inspector = lease->monitor();
    put(peer, Bytes{'a',0,'\r'});
    check(inspector->take().records.empty() && !readable(peer, 30ms), "Passive monitor consumed idle input or sent data.");
    auto stream = take(owner->arm_events());
    fails(lease->debug_receive(epoch, 1s), ErrorCode::QueueConsumerConflict);
    fails(stream->next(40ms), ErrorCode::SourceTimedOut);
    put(peer, Bytes{'\n','b','\r','\n'});
    check(std::get<Bytes>(take(stream->next(1s)).data) == Bytes{'a',0} &&
        std::get<Bytes>(take(stream->next(1s)).data) == Bytes{'b'}, "Production events were stolen or reframed by the monitor.");
    take(lease->debug_send(epoch, {0x10, 0}, 1s));
    take(lease->debug_send(epoch, {'x','\r','\n'}, 1s));
    const Bytes sent{0x10,0,'x','\r','\n'};
    expect_bytes(peer, sent);
    monitor->clear();
    const auto batch = inspector->take();
    const auto pieces = select_rows(batch, Kind::ReceiveBytes, epoch);
    check(pieces.size() >= 2 && flatten(pieces) == Bytes{'a',0,'\r','\n','b','\r','\n'} &&
        select_rows(batch, Kind::ReceiveFrame, epoch) == std::vector<Bytes>{{'a',0},{'b'}} &&
        flatten(select_rows(batch, Kind::SendBytes, epoch)) == sent &&
        select_rows(batch, Kind::SendFrame, epoch) == std::vector<Bytes>{{0x10,0},{'x','\r','\n'}}, "Raw / complete traces did not match physical data.");
    check(monitor->take().records.empty() && !listener.has_client() && !readable(peer, 20ms), "Clearing a cursor touched the socket.");
    stream->stop();
    put(peer, Bytes{'n','\r','\n','m','\r','\n'});
    check(take(lease->receive_frame(1s)) == Bytes{'n'} && take(lease->debug_receive(epoch, 1s)) == Bytes{'m'},
        "Node or explicit read lost its next frame.");
    auto trace = monitor->take();
    check(select_rows(trace, Kind::ReceiveFrame, epoch) == std::vector<Bytes>{{'n'}, {'m'}}, "Ordinary node/explicit reads not observed.");

    // A bounded slow observer can miss display rows, never production data.
    for (int i = 0; i < 280; ++i) { take(lease->send_raw({0x33}, 1s)); }
    expect_bytes(peer, Bytes(280,0x33));
    const auto limited = monitor->take();
    check(limited.dropped == 24 && limited.records.size() == 256, "Monitoring was unbounded or silently lost records.");
    auto node_read = std::async(std::launch::async, [&] { return lease->receive_frame(2s); });
    put(peer, Bytes{'p','\r'});
    bool started = false;
    for (const auto deadline = std::chrono::steady_clock::now() + 1s; !started && std::chrono::steady_clock::now() < deadline;) {
        started = !monitor->take().records.empty();
        if (!started) { std::this_thread::sleep_for(3ms); }
    }
    check(started, "Node did not consume the partial prefix.");
    fails(lease->debug_receive(epoch, 200ms), ErrorCode::QueueConsumerConflict);
    put(peer, Bytes{'\n'});
    check(take(node_read.get()) == Bytes{'p'}, "Explicit read competed with the already-waiting production node.");
    monitor->clear();
    owner->disconnect(); take(owner->connect()); auto next = listener.accept_client();
    fails(lease->debug_send(epoch, {0xEE}, 1s), ErrorCode::ResourceVersionMismatch);
    fails(lease->debug_receive(epoch, 1s), ErrorCode::ResourceVersionMismatch);
    check(!readable(next, 50ms), "A stale console command crossed a reconnect.");
    const auto fresh = lease->output_epoch().id;
    take(lease->debug_send(fresh, {0x88}, 1s)); expect_bytes(next,{0x88});
    check(flatten(select_rows(monitor->take(), Kind::SendBytes, fresh)) == Bytes{0x88}, "New connection epoch was not identified.");
}

Bytes request(const Socket& socket, std::uint8_t fc, std::uint16_t addr, std::uint16_t value)
{
    Bytes request(12); receive(socket, request);
    check(request[2] == 0 && request[3] == 0 && request[4] == 0 && request[5] == 6 && request[6] == 255 &&
        request[7] == fc && ((request[8]<<8)|request[9]) == addr && ((request[10]<<8)|request[11]) == value,
        "Unexpected Modbus register command.");
    return request;
}
Bytes answer(const Socket& socket, const Bytes& req, std::uint16_t value)
{
    Bytes reply{req[0],req[1],0,0,0,5,255,3,2,static_cast<std::uint8_t>(value>>8),static_cast<std::uint8_t>(value)};
    put(socket, reply); return reply;
}
void plc()
{
    Listener listener;
    auto device = listener.resource("visionpro.modbus.tcp", CommunicationSettings{true,false});
    const PlcAddressItem poll{take(IdFactory::generate<PlcAddressId>()), "poll", PlcFunction::ReadHolding, 12, 1500, 250};
    const PlcAddressItem read{take(IdFactory::generate<PlcAddressId>()), "test", PlcFunction::ReadHolding, 19, 500};
    auto write = PlcAddressItem{take(IdFactory::generate<PlcAddressId>()), "command", PlcFunction::WriteSingle, 27, 400};
    std::get<DeviceResource>(device.location).configuration = take(communication_config("127.0.0.1", ntohs(listener.address.sin_port),
        255, CommunicationSettings{true,false}, std::vector{poll,read,write}));
    auto owner = take(open_communication(device));
    const auto lease = owner->borrow("published");
    auto trace = lease->monitor();
    take(owner->connect());
    const auto epoch = lease->output_epoch().id;
    auto peer = listener.accept_client();
    check(!readable(peer, 30ms), "Attaching a monitor caused an FC03 request.");
    const auto polled = request(peer, 3, 12, 1);
    auto hand_read = std::async(std::launch::async, [&] { return lease->debug_register(epoch, read.id, {}, 2s); });
    check(!readable(peer, 30ms), "Console read overlapped the outstanding poll.");
    const auto poll_reply = answer(peer, polled, 111);
    const auto rd = request(peer, 3, 19, 1);
    const auto rd_reply = answer(peer, rd, 333);
    check(take(hand_read.get()) == 333 && lease->poll_status().at(0).value == 111, "Poll and explicit result were confused.");
    owner->configure_polling(std::vector{read,write});
    auto node = std::async(std::launch::async, [&] { return lease->read_register(38, 2s); });
    const auto nr = request(peer, 3, 38, 1); const auto nr_reply = answer(peer, nr, 444);
    check(take(node.get()) == 444, "Ordinary read failed on shared transport.");
    auto hand_write = std::async(std::launch::async, [&] { return lease->debug_register(epoch, write.id, std::uint16_t{71}, 2s); });
    const auto wr = request(peer, 6, 27, 71); put(peer, wr);
    check(take(hand_write.get()) == 71 && !listener.has_client() && !readable(peer, 20ms), "FC06 was repeated or sent on another connection.");
    const auto batch = trace->take();
    check(select_rows(batch, Kind::SendFrame, epoch) == std::vector<Bytes>{polled,rd,nr,wr} &&
        select_rows(batch, Kind::ReceiveFrame, epoch) == std::vector<Bytes>{poll_reply,rd_reply,nr_reply,wr} &&
        flatten(select_rows(batch, Kind::SendBytes, epoch)) == flatten({polled,rd,nr,wr}) &&
        flatten(select_rows(batch, Kind::ReceiveBytes, epoch)) == flatten({poll_reply,rd_reply,nr_reply,wr}), "Modbus traces did not reflect the actual transactions.");
    fails(lease->debug_register(epoch, read.id, std::uint16_t{3}, 1s), ErrorCode::ResourceKindMismatch);
    auto changed = write; ++changed.address;
    owner->configure_polling(std::vector{read,changed});
    fails(lease->debug_register(epoch, write.id, std::uint16_t{7}, 1s), ErrorCode::ResourceVersionMismatch);
    check(!readable(peer, 20ms), "Obsolete address table wrote a register.");
    const auto updated = owner->borrow("new",std::vector{read,changed});
    auto unconfirmed = std::async(std::launch::async, [&] { return updated->debug_register(epoch, changed.id, std::uint16_t{72}, 2s); });
    request(peer, 6, 28, 72);
    shutdown(peer.value, SD_BOTH);
    fails(unconfirmed.get(), ErrorCode::ExternalEffectUnknown);
    owner->disconnect(); take(owner->connect()); auto fresh = listener.accept_client();
    fails(updated->debug_register(epoch, changed.id, std::uint16_t{72}, 1s), ErrorCode::ResourceVersionMismatch);
    check(!readable(fresh, 80ms), "An uncertain write was replayed after reconnect.");
}
}
int main()
{
    WSADATA data{};
    if (WSAStartup(MAKEWORD(2,2), &data)) { return 2; }
    try { tcp(); plc(); }
    catch (const std::exception& e) { std::cerr << e.what() << '\n'; WSACleanup(); return 1; }
    WSACleanup(); return 0;
}
