#include "communication_loopback.hpp"

#include <array>
#include <future>
#include <iostream>
#include <thread>

namespace {
using namespace visionpro::test::loopback;
using namespace std::chrono_literals;
using Bytes = std::vector<std::uint8_t>;
template<class T> void fails(Result<T> r, ErrorCode expected)
{
    const auto d = std::get_if<Diagnostic>(&r);
    if (!d || d->code != expected) { throw std::runtime_error(d ? d->message : "Expected operation to fail."); }
}
void put(const Socket& socket, std::span<const std::uint8_t> bytes)
{
    while (!bytes.empty()) {
        const int n = send(socket.value, reinterpret_cast<const char*>(bytes.data()), static_cast<int>(bytes.size()), 0);
        check(n > 0, "Couldn't send from fixture.");
        bytes = bytes.subspan(n);
    }
}
void compare(const Socket& peer, const Bytes& expected)
{
    Bytes received(expected.size());
    receive(peer, received);
    check(received == expected, "Unexpected bytes sent by the device.");
}
template<class P> void wait_for(P ready)
{
    const auto limit = std::chrono::steady_clock::now() + 2s;
    while (!ready() && std::chrono::steady_clock::now() < limit) { std::this_thread::sleep_for(3ms); }
    check(ready(), "Timed out waiting for the requested device state.");
}

void tcp_events()
{
    Listener listener;
    auto device = listener.resource("visionpro.tcp", CommunicationSettings{true,true});
    std::get<DeviceResource>(device.location).configuration = take(communication_config("127.0.0.1",
        ntohs(listener.address.sin_port), 255, CommunicationSettings{}, {}, Bytes{'\r','\n'}));
    const auto lease = take(open_communication(device));
    const auto stream = take(lease->arm_events());
    const auto a = take(IdFactory::generate<CommunicationEventId>()), b = take(IdFactory::generate<CommunicationEventId>());
    fails(lease->arm_events(), ErrorCode::QueueConsumerConflict);
    fails(lease->receive_frame(10ms), ErrorCode::QueueConsumerConflict);
    std::optional<CommunicationEvent> first;
    {
        auto peer = listener.accept_client();
        put(peer, Bytes{'a', 0, '\r'});
        fails(stream->next(45ms), ErrorCode::SourceTimedOut);
        take(lease->send_raw({0x31}, 500ms));
        compare(peer, {0x31}); // A partial incoming frame cannot block an ordinary sender.
        put(peer, Bytes{'\n','b','\r','\n','\r','\n'});
        first = take(stream->next(1s));
        const auto second = take(stream->next(1s)), third = take(stream->next(1s));
        check(first->device == device.id && first->generation == second.generation && first->sequence + 1 == second.sequence &&
            second.sequence + 1 == third.sequence && std::get<Bytes>(first->data) == Bytes{'a',0} &&
            std::get<Bytes>(second.data) == Bytes{'b'} && std::get<Bytes>(third.data).empty(), "Received events were lost, misframed or out of order.");
        int admitted{};
        check(stream->while_current(*first, [&] { ++admitted; }) && admitted == 1, "A current event could not be admitted.");
        auto copied = *first;
        take(stream->respond_raw(copied, a, {17,18}, 1s));
        fails(stream->respond_raw(*first, a, {19}, 1s), ErrorCode::DuplicateResult);
        take(stream->respond_raw(*first, b, {20}, 1s));
        compare(peer, {17,18,20});
        // An entire stale frame and half of a following frame must not survive a transport loss.
        put(peer, Bytes{'x','\r','\n','p','\r'});
    }
    wait_for([&] { return lease->status().phase == CommunicationPhase::Reconnecting; });
    check(!stream->current(*first), "A lost connection kept its receipt live.");
    auto loss = stream->next(30ms);
    const auto issue = std::get_if<Diagnostic>(&loss);
    check(issue && issue->location.resource == device.id, "Physical loss was not reported ahead of stale data.");
    {
        auto peer = listener.accept_client(4s);
        put(peer, Bytes{'n','\r','\n'});
        const auto fresh = take(stream->next(2s));
        check(fresh.generation > first->generation && fresh.sequence > first->sequence && std::get<Bytes>(fresh.data) == Bytes{'n'},
            "A previous frame or partial delimiter crossed reconnection.");
        fails(stream->respond_raw(*first, b, {91}, 1s), ErrorCode::ResourceVersionMismatch);
        lease->disconnect();
        fails(stream->next(0ms), ErrorCode::InputUnavailable);
        fails(stream->next(40ms), ErrorCode::SourceTimedOut);
        int late{};
        check(!stream->while_current(fresh, [&] { ++late; }) && late == 0 && !listener.has_client(),
            "A disabled source admitted work or reconnected.");
    }
    take(lease->connect());
    auto peer = listener.accept_client();
    put(peer, Bytes{'z','\r','\n','o','l','d','\r'});
    const auto last = take(stream->next(1s));
    check(std::get<Bytes>(last.data) == Bytes{'z'}, "Armed source did not continue after explicit reconnect.");
    fails(stream->next(40ms), ErrorCode::SourceTimedOut); // The next frame is still incomplete at disarm.
    auto waiting = std::async(std::launch::async, [&] { return stream->next(5s); });
    std::promise<void> entered, release;
    auto admitting = entered.get_future(), released = release.get_future();
    auto admission = std::async(std::launch::async, [&] { return stream->while_current(last, [&] { entered.set_value(); released.wait(); }); });
    admitting.wait();
    auto closing = std::async(std::launch::async, [&] { stream->stop(); });
    const bool waited = closing.wait_for(30ms) == std::future_status::timeout;
    release.set_value();
    closing.get();
    check(waited && admission.get(), "Stop did not serialize with the final admission.");
    fails(waiting.get(), ErrorCode::SourceCancelled);
    fails(stream->respond_raw(last, a, {92}, 1s), ErrorCode::ResourceVersionMismatch);
    put(peer, Bytes{'\n','u','\r','\n','v','\r','\n'});
    check(take(lease->receive_frame(1s)) == Bytes{'u'} && take(lease->receive_frame(1s)) == Bytes{'v'},
        "Disarming the event reader did not restore ordinary consumptive node reads.");
}

void delimited_capacity()
{
    Listener l;
    auto device = l.resource("visionpro.tcp");
    std::get<DeviceResource>(device.location).configuration = take(communication_config("127.0.0.1",
        ntohs(l.address.sin_port), 255, CommunicationSettings{true,false}, {}, Bytes{'\r','\n'}));
    const auto lease = take(open_communication(device));
    lease->disconnect();
    auto stream = take(lease->arm_events());
    fails(stream->next(0ms), ErrorCode::InputUnavailable);
    check(!l.has_client(60ms), "Arming reenabled a manually disabled endpoint.");
    take(lease->connect());
    auto peer = l.accept_client();
    Bytes burst;
    for (unsigned i = 0; i < 160; ++i) {
        burst.insert(burst.end(), 32, static_cast<std::uint8_t>(i));
        burst.insert(burst.end(), {'\r','\n'});
    }
    put(peer, burst);
    // Enough frames to fill the queue twice and cross a read block while the consumer is idle.
    std::this_thread::sleep_for(150ms);
    take(lease->send_raw({77}, 500ms));
    compare(peer, {77}); // A full receive queue must not hold the socket or block outgoing data.
    for (unsigned i = 0; i < 160; ++i) {
        const auto event = take(stream->next(1s));
        check(event.sequence == i + 1 && std::get<Bytes>(event.data) == Bytes(32, static_cast<std::uint8_t>(i)),
            "A slow consumer lost or reordered TCP input.");
    }
    fails(stream->next(60ms), ErrorCode::SourceTimedOut);
    put(peer, Bytes{'\r','\n'});
    check(std::get<Bytes>(take(stream->next(1s)).data).empty(), "Delimited empty frame disappeared.");
    stream->stop();

    // Queue all bytes before arming so a single small loopback read has two old frames and
    // an incomplete delimiter left in its read-ahead block when the queue reaches capacity.
    Bytes held;
    for (int i = 0; i < 66; ++i) { held.insert(held.end(), {42,'\r','\n'}); }
    held.insert(held.end(), {43,'\r'});
    put(peer, held);
    stream = take(lease->arm_events());
    std::this_thread::sleep_for(100ms);
    stream->stop();
    auto replacement = take(lease->arm_events());
    put(peer, Bytes{'\n',44,'\r','\n'});
    check(std::get<Bytes>(take(replacement->next(1s)).data) == Bytes{44},
        "Disarming a full TCP queue leaked an old complete frame or partial delimiter into the next subscription.");
    replacement->stop();
    auto direct = std::async(std::launch::async, [&] { return lease->receive_frame(2s); });
    put(peer, Bytes{9,'\r'});
    std::this_thread::sleep_for(60ms);
    fails(lease->arm_events(), ErrorCode::QueueConsumerConflict);
    put(peer, Bytes{'\n'});
    check(take(direct.get()) == Bytes{9}, "Arming stole a frame from an in-flight node.");
}

void plc_capacity()
{
    Listener l;
    auto dev = l.resource("visionpro.modbus.tcp");
    const PlcAddressItem row{take(IdFactory::generate<PlcAddressId>()),"read",PlcFunction::ReadHolding,7,2000,1,false};
    std::get<DeviceResource>(dev.location).configuration = take(communication_config("127.0.0.1", ntohs(l.address.sin_port),
        255, CommunicationSettings{true,false}, std::vector{row}));
    const auto lease = take(open_communication(dev));
    const auto stream = take(lease->arm_events());
    const auto peer = l.accept_client();
    auto sample = [&](std::uint8_t value) {
        std::array<std::uint8_t,12> req{};
        receive(peer, req);
        check(req[7] == 3 && req[9] == 7, "Expected a PLC poll during source overload.");
        put(peer, std::array<std::uint8_t,11>{req[0],req[1],0,0,0,5,255,3,2,0,value});
    };
    for (unsigned i = 0; i < 67; ++i) { sample(static_cast<std::uint8_t>(i)); }
    wait_for([&] { return lease->poll_status().front().updates == 67; });
    auto overflow = stream->next(0ms);
    const auto loss = std::get_if<Diagnostic>(&overflow);
    check(loss && loss->code == ErrorCode::QueueFull && loss->message.find(" 3 ") != std::string::npos,
        "PLC overflow did not report the three newer updates omitted while polling continued.");
    for (unsigned i = 0; i < 64; ++i) {
        const auto event = take(stream->next(0ms));
        check(event.sequence == i + 1 && std::get<PlcPollUpdate>(event.data).value == i, "PLC overflow overwrote an accepted update.");
    }
    sample(67);
    check(take(stream->next(1s)).sequence == 68, "PLC events did not resume after the overload.");
}

void plc_events()
{
    Listener l;
    auto dev = l.resource("visionpro.modbus.tcp");
    PlcAddressItem read{take(IdFactory::generate<PlcAddressId>()),"read",PlcFunction::ReadHolding,7,600,200,true};
    PlcAddressItem write{take(IdFactory::generate<PlcAddressId>()),"write",PlcFunction::WriteSingle,9};
    std::get<DeviceResource>(dev.location).configuration = take(communication_config("127.0.0.1", ntohs(l.address.sin_port),
        255, CommunicationSettings{true,false}, std::vector{read,write}));
    const auto lease = take(open_communication(dev));
    check(!l.has_client(20ms), "Dormant device opened a connection.");
    auto stream = take(lease->arm_events());
    auto peer = l.accept_client(); // Explicit arm initiates this otherwise-lazy connection.
    auto sample = [&](std::uint8_t value) {
        std::array<std::uint8_t,12> req{};
        receive(peer, req);
        check(req[6] == 255 && req[7] == 3 && req[9] == 7, "Unexpected poll transaction.");
        put(peer, std::array<std::uint8_t,11>{req[0],req[1],0,0,0,5,255,3,2,0,value});
    };
    sample(4);
    const auto first = take(stream->next(1s));
    check(std::get<PlcPollUpdate>(first.data).address == read.id && std::get<PlcPollUpdate>(first.data).value == 4, "Invalid PLC event identity/value.");
    sample(4);
    fails(stream->next(20ms), ErrorCode::SourceTimedOut);
    sample(8);
    const auto changed = take(stream->next(1s));
    check(changed.sequence == first.sequence + 1 && std::get<PlcPollUpdate>(changed.data).value == 8, "A deduplicated PLC poll became an event.");
    const auto rule = take(IdFactory::generate<CommunicationEventId>());
    auto confirmation = std::async(std::launch::async, [&] { return stream->respond_register(changed, rule, 9, 0x1234, 1s); });
    std::array<std::uint8_t,12> req{};
    receive(peer, req);
    check(req[7] == 6 && req[9] == 9 && req[10] == 0x12 && req[11] == 0x34, "PLC event response sent the wrong command.");
    put(peer, req);
    take(confirmation.get());
    fails(stream->respond_register(changed, rule, 9, 0x1234, 1s), ErrorCode::DuplicateResult);
    auto other_rule = take(IdFactory::generate<CommunicationEventId>());
    auto lost = std::async(std::launch::async, [&] { return stream->respond_register(changed, other_rule, 9, 99, 1s); });
    receive(peer, req);
    check(req[7] == 6 && req[11] == 99, "The deliberate unconfirmed response did not reach the PLC.");
    lease->disconnect();
    fails(lost.get(), ErrorCode::ExternalEffectUnknown);
    take(lease->connect());
    const auto new_peer = l.accept_client();
    fails(stream->respond_register(changed, other_rule, 9, 99, 1s), ErrorCode::ResourceVersionMismatch);
    receive(new_peer, req);
    check(req[7] == 3 && req[9] == 7, "An unconfirmed FC06 was replayed after reconnect.");
}
}

int main()
{
    try {
        WSADATA d{};
        check(WSAStartup(MAKEWORD(2,2),&d) == 0, "Winsock unavailable.");
        struct Cleanup { ~Cleanup() { WSACleanup(); } } cleanup;
        tcp_events();
        delimited_capacity();
        plc_events();
        plc_capacity();
    } catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
    return 0;
}
