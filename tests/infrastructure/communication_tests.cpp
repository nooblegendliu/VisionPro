#include "communication_loopback.hpp"

#include <array>
#include <future>
#include <iostream>

namespace {
using namespace visionpro::test::loopback;
using namespace std::chrono_literals;

template<class T> Diagnostic rejects(Result<T> value, ErrorCode code)
{
    const auto* failure = std::get_if<Diagnostic>(&value);
    check(failure && failure->code == code, "Unexpected diagnostic for communication operation.");
    return *failure;
}

void plc_cancel()
{
    Listener listener;
    const auto resource = listener.resource("visionpro.modbus.tcp");
    auto lease = take(open_communication(resource));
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

void frame_boundaries()
{
    Listener listener;
    const auto resource = listener.resource("visionpro.tcp");
    auto lease = take(open_communication(resource));
    rejects(lease->write_register(0, 0, 1s), ErrorCode::ResourceKindMismatch);
    std::vector<std::uint8_t> payload(65537, 0xab);
    rejects(lease->send_frame(payload, 1s), ErrorCode::SizeOverflow);
    payload.pop_back();
    payload.front() = 0;
    payload.back() = 0;
    auto pending = std::async(std::launch::async, [&] { return lease->send_frame(payload, 2s); });
    const auto peer = listener.accept_client();
    std::array<std::uint8_t, 4> prefix;
    receive(peer, prefix);
    check(prefix == std::array<std::uint8_t, 4>{0, 1, 0, 0}, "64 KiB frame must have a 32-bit big-endian prefix.");
    std::vector<std::uint8_t> actual(payload.size());
    receive(peer, actual);
    take(pending.get());
    check(actual == payload, "Maximum-sized frame changed on the wire.");
}
}

int main()
{
    try {
        rejects(communication_config("localhost", 502, 1), ErrorCode::InvalidResource);
        rejects(communication_config("127.0.0.1", 0, 1), ErrorCode::ConstraintViolation);
        rejects(communication_config("127.0.0.1", 502, 256), ErrorCode::ConstraintViolation);
        WSADATA data{};
        check(WSAStartup(MAKEWORD(2, 2), &data) == 0, "Could not initialize fixture Winsock.");
        struct Cleanup { ~Cleanup() { WSACleanup(); } } cleanup;
        plc_cancel();
        frame_boundaries();
        return 0;
    } catch (const std::exception& ex) { std::cerr << ex.what() << '\n'; return 1; }
}
