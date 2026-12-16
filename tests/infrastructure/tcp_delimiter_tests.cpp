#include "communication_loopback.hpp"
#include <visionpro/core/runtime_id_factory.hpp>
#include <visionpro/infrastructure/solution_devices.hpp>

#include <array>
#include <future>
#include <iostream>

namespace {
using namespace visionpro::test::loopback;
using namespace std::chrono_literals;
using Bytes = std::vector<std::uint8_t>;

std::shared_ptr<CommunicationLease> device(const Listener& listener, Bytes delimiter,
    CommunicationSettings settings = {true, false})
{
    auto resource = listener.resource("visionpro.tcp");
    std::get<DeviceResource>(resource.location).configuration = take(communication_config("127.0.0.1",
        ntohs(listener.address.sin_port), 255, settings, {}, delimiter));
    check(take(communication_endpoint(resource)).receive_delimiter == delimiter, "Delimiter changed in the device configuration.");
    return take(open_communication(resource));
}

void send_bytes(const Socket& peer, const Bytes& bytes)
{
    std::span<const std::uint8_t> remaining{bytes};
    while (!remaining.empty()) {
        const auto sent = send(peer.value, reinterpret_cast<const char*>(remaining.data()), static_cast<int>(remaining.size()), 0);
        check(sent > 0, "Loopback peer could not send test data.");
        remaining = remaining.subspan(static_cast<std::size_t>(sent));
    }
}

Diagnostic failure(Result<Bytes> result, ErrorCode expected)
{
    const auto* diagnostic = std::get_if<Diagnostic>(&result);
    check(diagnostic && diagnostic->code == expected, "Unexpected outcome for the receiving node.");
    return *diagnostic;
}

void validate_device_delimiter()
{
    Listener listener;
    const Bytes maximum(256, 0xff);
    (void)device(listener, maximum);
    check(!listener.has_client(), "Checking a delimiter unexpectedly opened a transport.");
    for (const auto& invalid : {Bytes{}, Bytes(257, 0xff)}) {
        const auto configured = communication_config("127.0.0.1", ntohs(listener.address.sin_port), 255, {}, {}, invalid);
        const auto* diagnostic = std::get_if<Diagnostic>(&configured);
        check(diagnostic && diagnostic->code == ErrorCode::ConstraintViolation, "Invalid delimiter length was accepted.");
    }
    auto plc = listener.resource("visionpro.modbus.tcp");
    std::get<DeviceResource>(plc.location).configuration = take(communication_config("127.0.0.1",
        ntohs(listener.address.sin_port), 255, CommunicationSettings{}, {}, Bytes{'\n'}));
    check(std::holds_alternative<Diagnostic>(open_communication(plc)), "A TCP stream delimiter was accepted for Modbus.");
}

void raw_reads_follow_socket_reads()
{
    Listener listener;
    auto resource = listener.resource("visionpro.tcp");
    std::get<DeviceResource>(resource.location).configuration = take(communication_config("127.0.0.1",
        ntohs(listener.address.sin_port), 255, CommunicationSettings{true,false}, {}, {}, {}, TcpReceiveMode::ReadChunk));
    check(take(communication_endpoint(resource)).receive_mode == TcpReceiveMode::ReadChunk, "Raw read mode did not roundtrip.");
    const auto owner = take(open_communication(resource));
    take(owner->connect());
    auto peer = listener.accept_client();
    const Bytes scan{'A','B','C',',','2'};
    send_bytes(peer, scan);
    check(take(owner->debug_receive(owner->output_epoch().id, 1s)) == scan, "A bare scanner message required framing.");
    auto stream = take(owner->arm_events());
    // Deliver each segment only after its predecessor was consumed. A TCP send is not a framing marker.
    for (const Bytes& bytes : {Bytes{'A','B'}, Bytes{'C',',','2'}, Bytes{'X',',','1','Y',',','2'}}) {
        send_bytes(peer, bytes);
        auto event = take(stream->next(1s));
        check(std::get<Bytes>(event.data) == bytes, "The current-read mode buffered or split a completed read.");
    }
    auto timeout = stream->next(25ms);
    check(std::get<Diagnostic>(timeout).code == ErrorCode::SourceTimedOut, "Idle socket produced a chunk.");
    shutdown(peer.value, SD_SEND);
    auto closed = stream->next(1s);
    check(std::holds_alternative<Diagnostic>(closed), "Orderly close became an empty event.");
    take(owner->connect());
    auto fresh = listener.accept_client();
    send_bytes(fresh, {'N'});
    check(std::get<Bytes>(take(stream->next(1s)).data) == Bytes{'N'}, "Reconnect delivered an old read.");
}

void fragmented_and_coalesced_messages()
{
    Listener listener;
    const auto owner = device(listener, Bytes{'\r', '\n'});
    take(owner->connect());
    const auto peer = listener.accept_client();
    const auto a = owner->borrow("node A"), b = owner->borrow("node B");
    auto first = std::async(std::launch::async, [&] { return a->receive_frame(2s); });
    send_bytes(peer, {'A', 0, 'a', '\r'});
    check(first.wait_for(40ms) == std::future_status::timeout, "A partial delimiter ended the message.");
    send_bytes(peer, {'\n', 'B', '\r', '\n', '\r', '\n', 'C', '\r', '\n'});
    check(take(first.get()) == Bytes{'A', 0, 'a'}, "Fragmented binary payload or CRLF was decoded incorrectly.");
    check(take(b->receive_frame(1s)) == Bytes{'B'} && take(a->receive_frame(1s)).empty()
        && take(b->receive_frame(1s)) == Bytes{'C'}, "Coalesced messages were lost, duplicated or reordered between nodes.");
    failure(a->receive_frame(40ms), ErrorCode::SourceTimedOut);
    check(a->status().phase == CommunicationPhase::Connected && !listener.has_client(), "A clean timeout replaced the shared connection.");

    take(a->send_frame({0x12}, 1s));
    take(b->send_raw({0x13}, 1s));
    std::array<std::uint8_t, 2> sent{};
    receive(peer, sent);
    check(sent == std::array<std::uint8_t, 2>{0x12, 0x13}, "TCP sends added an implicit header or receive delimiter.");
    owner->disconnect();
    char extra{};
    check(recv(peer.value, &extra, 1, 0) == 0, "Unexpected trailing TCP framing bytes.");
}

void overlap_and_size_limit()
{
    Listener listener;
    const auto owner = device(listener, Bytes{0, 1, 0, 2});
    take(owner->connect());
    const auto peer = listener.accept_client();
    send_bytes(peer, {9, 0, 1, 0, 1, 0, 2});
    check(take(owner->receive_frame(1s)) == Bytes{9, 0, 1}, "Overlapping partial matches lost payload bytes.");

    const Bytes maximum(CommunicationLease::max_payload_size, 0x58);
    auto full = std::async(std::launch::async, [&] { return owner->receive_frame(3s); });
    auto partial = maximum;
    partial.insert(partial.end(), {0, 1, 0});
    send_bytes(peer, partial);
    check(full.wait_for(40ms) == std::future_status::timeout, "Partial delimiter incorrectly counted against the payload limit.");
    send_bytes(peer, {2});
    check(take(full.get()) == maximum, "The largest valid delimited payload was rejected or altered.");

    auto oversize = std::async(std::launch::async, [&] { return owner->receive_frame(3s); });
    send_bytes(peer, Bytes(CommunicationLease::max_payload_size + 1, 3));
    const auto diagnostic = failure(oversize.get(), ErrorCode::ExternalEffectUnknown);
    check(diagnostic.external && diagnostic.external->operation == "tcp.frame_length"
        && diagnostic.external->raw_code == static_cast<std::int64_t>(CommunicationLease::max_payload_size + 1)
        && owner->status().phase == CommunicationPhase::Offline, "An overlong unterminated message was not bounded and diagnosed.");
}

void old_connection_data_is_discarded()
{
    Listener listener;
    const auto owner = device(listener, Bytes{'\n'});
    take(owner->connect());
    const auto old = listener.accept_client();
    const auto a = owner->borrow("consumer A"), b = owner->borrow("consumer B");
    send_bytes(old, {'1', '\n', 'x', '\n', 'p'});
    check(take(a->receive_frame(1s)) == Bytes{'1'}, "Incorrect first message on original connection.");
    owner->disconnect();
    failure(b->receive_frame(30ms), ErrorCode::InputUnavailable);
    take(owner->connect());
    const auto fresh = listener.accept_client();
    send_bytes(fresh, {'2', '\n', 'o', 'l', 'd'});
    check(take(b->receive_frame(1s)) == Bytes{'2'}, "Read-ahead from the disabled connection reached another node.");
    const auto timed_out = failure(a->receive_frame(80ms), ErrorCode::ExternalEffectUnknown);
    check(timed_out.external && timed_out.external->raw_code == static_cast<std::int64_t>(ErrorCode::SourceTimedOut),
        "Timeout after consuming a partial message did not retain the original cause.");
    take(owner->connect());
    const auto after_timeout = listener.accept_client();
    send_bytes(after_timeout, {'3', '\n'});
    check(take(b->receive_frame(1s)) == Bytes{'3'}, "The timed-out partial message carried over into a fresh connection.");
}

void automatic_reconnect_drops_partial_message()
{
    Listener listener;
    const auto owner = device(listener, Bytes{'\r', '\n'}, CommunicationSettings{true, true});
    const auto a = owner->borrow("consumer A"), b = owner->borrow("consumer B");
    owner->activate();
    {
        const auto old = listener.accept_client();
        auto pending = std::async(std::launch::async, [&] { return a->receive_frame(2s); });
        send_bytes(old, {'o', 'l', 'd', '\r'});
        check(shutdown(old.value, SD_SEND) == 0, "Could not simulate an orderly remote disconnect.");
        failure(pending.get(), ErrorCode::ExternalEffectUnknown);
    }
    const auto fresh = listener.accept_client(4s);
    send_bytes(fresh, {'n', 'e', 'w', '\r', '\n'});
    check(take(b->receive_frame(2s)) == Bytes{'n', 'e', 'w'} && !listener.has_client(),
        "Automatic reconnect duplicated the connection or retained the previous partial message.");
}

void legacy_receive_mode_requires_migration()
{
    Listener listener;
    auto legacy = listener.resource("visionpro.tcp");
    auto& config = std::get<DeviceResource>(legacy.location).configuration;
    const auto port = ntohs(listener.address.sin_port);
    for (const auto& unconfirmed : {
            take(communication_config("127.0.0.1", port, 255, CommunicationSettings{})),
            take(communication_config("127.0.0.1", port, 255, {}, {}, Bytes{';'}))}) {
        config = unconfirmed;
        const auto result = open_communication(legacy);
        const auto* issue = std::get_if<Diagnostic>(&result);
        check(issue && issue->code == ErrorCode::InvalidResource && issue->location.resource == legacy.id
            && !listener.has_client(), "An unspecified receive mode or connection policy was implicitly activated.");
    }
    // Opting into delimiter framing keeps length-like prefixes and embedded CRLF as payload.
    const auto owner = device(listener, Bytes{';'});
    take(owner->connect());
    const auto peer = listener.accept_client();
    send_bytes(peer, {0, 0, 0, 4, 'A', '\r', '\n', 'Z', ';', ';'});
    check(take(owner->receive_frame(1s)) == Bytes{0, 0, 0, 4, 'A', '\r', '\n', 'Z'}
        && take(owner->receive_frame(1s)).empty(), "Only the configured delimiter should end a frame.");
}

void changing_delimiter_retires_old_stream()
{
    Listener listener;
    auto definition = listener.resource("visionpro.tcp", CommunicationSettings{});
    auto& config = std::get<DeviceResource>(definition.location).configuration;
    config = take(communication_config("127.0.0.1", ntohs(listener.address.sin_port), 255, CommunicationSettings{}, {}, Bytes{';'}));
    const auto original = definition;
    IdSequence<ConfigSnapshotId> sequence;
    const auto session = take(IdFactory::generate<SolutionSessionId>());
    const visionpro::workflow::SnapshotIdentity first{session, take(sequence.next())}, second{session, take(sequence.next())};
    SolutionDevices manager;
    manager.activate(first, std::array{original});
    auto old = take(manager.communication(original, first));
    const auto old_peer = listener.accept_client();
    send_bytes(old_peer, {'1', ';', 'x', '\n', 'x', ';'});
    check(take(old->receive_frame(1s)) == Bytes{'1'}, "Missing first packet before delimiter edit.");
    config = take(communication_config("127.0.0.1", ntohs(listener.address.sin_port), 255, CommunicationSettings{}, {}, Bytes{'\n'}));
    manager.activate(second, std::array{definition});
    auto fresh = take(manager.communication(definition, second));
    const auto new_peer = listener.accept_client();
    failure(old->receive_frame(1s), ErrorCode::InputUnavailable);
    send_bytes(new_peer, {'2', ';', '\n'});
    check(take(fresh->receive_frame(1s)) == Bytes{'2', ';'}, "A delimiter edit reused old bytes or old framing.");
}
}

int main()
{
    try {
        WSADATA data{};
        check(WSAStartup(MAKEWORD(2, 2), &data) == 0, "Could not initialize fixture Winsock.");
        struct Cleanup { ~Cleanup() { WSACleanup(); } } cleanup;
        validate_device_delimiter();
        raw_reads_follow_socket_reads();
        fragmented_and_coalesced_messages();
        overlap_and_size_limit();
        old_connection_data_is_discarded();
        automatic_reconnect_drops_partial_message();
        legacy_receive_mode_requires_migration();
        changing_delimiter_retires_old_stream();
        return 0;
    } catch (const std::exception& issue) { std::cerr << issue.what() << '\n'; return 1; }
}
