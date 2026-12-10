#include "communication_loopback.hpp"
#include <visionpro/core/runtime_id_factory.hpp>
#include <visionpro/infrastructure/solution_devices.hpp>
#include <array>
#include <chrono>
#include <iostream>
#include <thread>

namespace {
using namespace visionpro::test::loopback;
using namespace visionpro::workflow;
using namespace std::chrono_literals;

template<class Predicate> void await(Predicate predicate, const char* message)
{
    const auto until = std::chrono::steady_clock::now() + 3s;
    while (!predicate() && std::chrono::steady_clock::now() < until) { std::this_thread::sleep_for(5ms); }
    check(predicate(), message);
}

void expect_state(const Socket& receiver, char state)
{
    std::array<std::uint8_t, 3> payload{};
    receive(receiver, payload);
    check(payload == std::array<std::uint8_t, 3>{static_cast<std::uint8_t>(state), '|', '0'},
        "Wire message did not contain exactly the selected camera state, separator and configured numeric ID.");
}

void expect_silence(const Socket& peer)
{
    fd_set ready;
    FD_ZERO(&ready); FD_SET(peer.value, &ready);
    const timeval wait{0, 150000};
    check(select(0, &ready, nullptr, nullptr, &wait) == 0,
        "An unexpected notification, terminator or transport close reached the loopback receiver.");
}

void camera_connection_edges()
{
    const auto sim = simulated_camera();
    sim->set_connected(true);
    struct Restore { ~Restore() { simulated_camera()->set_connected(true); } } restore;
    const auto before = sim->connection_counts();
    const auto camera = ResourceDefinition{take(IdFactory::generate<ResourceId>()), "测试相机", ResourceKind::Device,
        DeviceResource{take(SchemaIdFactory::parse<SchemaId>("visionpro.camera.simulated")),
            take(camera_device_config("SIM-001", 0, {}, CameraConnectionSettings{false, true, 5s}))}};
    Listener listener;
    const auto target = listener.resource("visionpro.tcp", CommunicationSettings{true, false});
    const auto make = [&](CameraSignalState state, std::uint8_t prefix) {
        return CommunicationSignalRule{take(IdFactory::generate<CommunicationSignalId>()), "camera", true, target.id,
            CameraStateSignal{state, camera.id, 0}, TcpSignalPayload{{prefix}, {'|'}}};
    };
    const std::vector rules{make(CameraSignalState::Connected, '+'), make(CameraSignalState::Disconnected, '-')};
    SolutionDevices owner;
    const SnapshotIdentity snapshot{take(IdFactory::generate<SolutionSessionId>()), take(RuntimeIdFactory::from_value<ConfigSnapshotId>(1))};
    owner.activate(snapshot, std::array{camera, target}, rules);
    const auto first = listener.accept_client();
    await([&] { return owner.status(target).phase == DevicePhase::Connected; }, "TCP destination did not reach Connected.");
    expect_silence(first);
    take(owner.connect(camera));
    expect_state(first, '+');
    take(owner.connect(camera)); // Already physically connected.
    const auto pixels = take(SchemaIdFactory::parse<CoordinateSystemId>("camera.pixels"));
    for (int node = 0; node < 3; ++node) {
        const auto borrowed = take(owner.camera(camera, snapshot));
        (void)take(borrowed->capture(pixels, CameraMode::Single, 500ms));
        take(borrowed->finish());
    }
    expect_silence(first);
    const auto after_nodes = sim->connection_counts();
    check(after_nodes.opens == before.opens + 1 && after_nodes.closes == before.closes,
        "Three captures caused an extra physical camera reconnect or release.");
    sim->set_connected(false);
    expect_state(first, '-');
    sim->set_connected(true);
    expect_state(first, '+');
    expect_silence(first);

    take(owner.disconnect(target));
    const auto skipped = owner.output_status().skipped;
    sim->set_connected(false);
    await([&] { return owner.status(camera).phase == DevicePhase::Reconnecting && owner.output_status().skipped > skipped; },
        "The disconnected camera edge was not skipped while its TCP target was disabled.");
    sim->set_connected(true);
    await([&] { return owner.status(camera).phase == DevicePhase::Connected && owner.output_status().skipped == skipped + 2; },
        "The restored camera edge was not skipped while its TCP target was disabled.");
    check(!listener.has_client(), "A camera edge re-enabled its disabled TCP destination.");

    take(owner.connect(target));
    const auto fresh = listener.accept_client();
    expect_silence(fresh); // No old disconnect/connect notifications or initial-state replay.
    sim->set_connected(false);
    expect_state(fresh, '-');
    sim->set_connected(true);
    expect_state(fresh, '+');
    expect_silence(fresh);
    await([&] { return owner.output_status().sent == 5; }, "Expected exactly five live physical camera notifications.");
    check(!listener.has_client(), "Camera nodes opened duplicate TCP connections.");
    owner.close();
}
}

int main()
{
    try {
        WSADATA data{};
        check(WSAStartup(MAKEWORD(2, 2), &data) == 0, "Could not initialize fixture Winsock.");
        struct Cleanup { ~Cleanup() { WSACleanup(); } } cleanup;
        camera_connection_edges();
        return 0;
    } catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
}
