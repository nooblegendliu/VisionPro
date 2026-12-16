#include "communication_loopback.hpp"
#include "receive_gate.hpp"
#include <visionpro/core/runtime_id_factory.hpp>
#include <visionpro/infrastructure/file_resources.hpp>
#include <visionpro/infrastructure/solution_devices.hpp>
#include <visionpro/infrastructure/solution_file.hpp>
#include <visionpro/workflow/workflow_session.hpp>
#include <array>
#include <iostream>

namespace {
using namespace visionpro::test::loopback;
using namespace visionpro::workflow;
using namespace std::chrono_literals;
template<class Id> Id id() { return take(IdFactory::generate<Id>()); }
template<class Id> Id key(std::string_view name) { return take(SchemaIdFactory::parse<Id>(name)); }
RunHandle admitted(RunSubmission result)
{
    if (auto error = std::get_if<RunRejected>(&result)) { throw std::runtime_error(error->diagnostic.message); }
    check(std::holds_alternative<RunHandle>(result), "Expected workflow to be admitted.");
    return std::get<RunHandle>(std::move(result));
}
void expect(const Socket& socket, char state)
{
    std::array<std::uint8_t,5> bytes{};
    receive(socket, bytes);
    check(bytes == std::array<std::uint8_t,5>{static_cast<std::uint8_t>(state),':','1','7',10},
        "Incorrect workflow state, object number, order or line ending.");
}
void quiet(const Socket& peer)
{
    fd_set ready;
    FD_ZERO(&ready); FD_SET(peer.value, &ready);
    const timeval wait{0, 100000};
    check(select(0, &ready, nullptr, nullptr, &wait) == 0, "Extra workflow status bytes or unexpected disconnect.");
}
void wait_for(const RunHandle& run, ExecutionStatus status)
{
    const auto result = take(run.wait(RunWaitTarget::Quiescence, std::chrono::steady_clock::now()+3s));
    check(result.outcome == RunWaitOutcome::Satisfied && result.progress.status == status,
        "Unexpected workflow result or deadline.");
}
void send_frame(const Socket& peer)
{
    const char frame[4]{};
    check(send(peer.value, frame, sizeof(frame), 0) == sizeof(frame), "Failed to deliver legacy length frame.");
}
void complete(const Socket& peer, const RunHandle& run)
{
    send_frame(peer);
    wait_for(run, ExecutionStatus::Succeeded);
}
void scoped_execution(const ToolRegistry& registry, Solution solution, Listener& outputs, Listener& inputs)
{
    solution.communication_signals = {{id<CommunicationSignalId>(), "loaded", true, solution.resources.front().id,
        SolutionLoadedSignal{}, TcpSignalPayload{{'L'}}}};
    struct Package {
        std::filesystem::path path = std::filesystem::temp_directory_path() / id<MessageId>().to_string();
        ~Package() { std::error_code ec; std::filesystem::remove_all(path, ec); }
    } package;
    take(write_new_solution(package.path, solution));
    const auto document = take(load_solution(package.path, registry));
    auto scoped = take(open_solution_execution(document, registry));
    check(!outputs.has_client(150ms) && !inputs.has_client(), "Opening a standalone execution activated a device.");
    const auto request = take(RunRequest::create(scoped.snapshot, WorkflowTarget{solution.workflows.front().id}, {},
        {TriggerKind::Manual, key<SchemaId>("test.signal")}));
    const auto first = admitted(scoped.engine->submit(request));
    auto receiver = outputs.accept_client();
    auto peer = inputs.accept_client();
    std::array<std::uint8_t, 1> loaded{};
    receive(receiver, loaded);
    check(loaded.front() == 'L', "The first accepted submission did not publish the load notification.");
    complete(peer, first);
    complete(peer, admitted(scoped.engine->submit(request)));
    quiet(receiver);
    check(!outputs.has_client() && !inputs.has_client(), "Repeated submissions reopened the standalone devices.");
    take(scoped.engine->close());
}
void external_provider_lifetime(const ToolRegistry& registry, Solution solution, Listener& outputs, Listener& inputs)
{
    solution.communication_signals.clear();
    auto devices = std::make_shared<SolutionDevices>();
    auto files = take(FileResourceProvider::create(solution, std::filesystem::temp_directory_path(), {}, {}, devices));
    for (int cycle = 0; cycle < 2; ++cycle) {
        auto engine = take(WorkflowEngine::create(registry, files));
        auto capture = [&](std::uint64_t revision) {
            return take(ConfigSnapshot::capture(solution, registry.descriptors(),
                {engine->session(), take(RuntimeIdFactory::from_value<ConfigSnapshotId>(revision))}));
        };
        auto submit = [&](const ConfigSnapshot& snapshot) {
            return admitted(engine->submit(take(RunRequest::create(snapshot, WorkflowTarget{solution.workflows.front().id},
                {}, {TriggerKind::Manual, key<SchemaId>("test.signal")}))));
        };
        const auto first = capture(1);
        const auto newer = capture(2);
        const auto run = submit(first);
        auto receiver = outputs.accept_client();
        auto peer = inputs.accept_client();
        complete(peer, run);
        complete(peer, submit(newer));
        complete(peer, submit(first));
        take(devices->communication(solution.resources.back(), newer.identity()));
        check(!outputs.has_client() && !inputs.has_client(), "Borrowing an unchanged device opened a second connection.");
        take(engine->close());
        char byte{};
        check(recv(receiver.value, &byte, 1, 0) == 0 && recv(peer.value, &byte, 1, 0) == 0,
            "Standalone close left an externally owned provider's TCP connection open.");
        for (const auto& resource : solution.resources) {
            check(devices->status(resource).phase == DevicePhase::Unpublished,
                "The closed standalone session still owns the shared manager's devices.");
        }
    }
}
void session_provider_lifetime(const ToolRegistry& registry, Solution solution, Listener& outputs, Listener& inputs)
{
    solution.communication_signals.clear();
    auto files = [&] {
        return take(FileResourceProvider::create(solution, std::filesystem::temp_directory_path()));
    };
    auto disconnected = [](const Socket& peer) {
        char byte{};
        check(recv(peer.value, &byte, 1, 0) == 0, "Session close left an old provider's connection open.");
    };
    // A pinned run must keep its connection even after a new manager is published.
    auto session = take(WorkflowSession::create(registry));
    auto a = files();
    auto snapshot = take(session->activate(solution, a));
    auto first = outputs.accept_client();
    auto gate = inputs.accept_client();
    auto old_run = admitted(session->submit(take(RunRequest::create(snapshot,
        WorkflowTarget{solution.workflows.front().id}, {}, {TriggerKind::Manual, key<SchemaId>("test.signal")}))));
    auto b = files();
    snapshot = take(session->publish(snapshot, solution, b));
    auto second = outputs.accept_client();
    auto second_gate = inputs.accept_client();
    complete(gate, old_run);
    auto retained_manager = b->device_manager();
    std::weak_ptr<FileResourceProvider> weak = b;
    auto c = files();
    snapshot = take(session->publish(snapshot, solution, c));
    b.reset();
    check(weak.expired(), "Historical file storage was retained after publication.");
    auto third = outputs.accept_client();
    auto third_gate = inputs.accept_client();
    snapshot = take(session->publish(snapshot, solution, files()->with_devices(c->device_manager())));
    check(!outputs.has_client() && !inputs.has_client(), "Publishing a shared manager opened a duplicate connection.");
    take(session->publish(snapshot, solution, nullptr));
    take(session->close());
    take(session->close());
    for (const auto* socket : {&first, &gate, &second, &second_gate, &third, &third_gate}) { disconnected(*socket); }
    for (const auto& manager : {a->device_manager(), retained_manager, c->device_manager()}) {
        check(manager->status(solution.resources.front()).phase == DevicePhase::Unpublished,
            "The ended session left an externally owned manager active.");
    }
}
void exercise()
{
    Listener outputs, inputs;
    auto device = outputs.resource("visionpro.tcp", CommunicationSettings{true, true});
    auto gate = inputs.resource("visionpro.tcp");
    Node n{id<NodeId>(), "wait for peer", ToolConfiguration{key<ToolTypeId>(receive_gate_type), 1}};
    n.resources.push_back({key<SchemaId>("endpoint"), {gate.id, ResourceKind::Device, {}}});
    Workflow f{id<WorkflowId>(), "inspection", {key<SchemaId>("test.signal.input"), 1}, {n}, {}, {}, {n.id}};
    f.admission = {1, 1, AdmissionOverflow::Busy};
    Solution sol{id<SolutionId>(), "actual workflow state", 1, 1, {f}, {device, gate}};
    for (auto state : {WorkflowSignalState::Busy, WorkflowSignalState::Idle}) {
        sol.communication_signals.push_back({id<CommunicationSignalId>(), state == WorkflowSignalState::Busy ? "start" : "finish",
            true, device.id, WorkflowStateSignal{state, f.id, 17},
            TcpSignalPayload{{static_cast<std::uint8_t>(state == WorkflowSignalState::Busy ? 'B' : 'I')}, {':'}, {10}}});
    }
    auto registry = take(ToolRegistry::create(std::array{receive_gate_registration()}));
    scoped_execution(registry, sol, outputs, inputs);
    external_provider_lifetime(registry, sol, outputs, inputs);
    session_provider_lifetime(registry, sol, outputs, inputs);
    auto devices = std::make_shared<SolutionDevices>();
    auto files = take(FileResourceProvider::create(sol, std::filesystem::temp_directory_path(), {}, {}, devices));
    auto session = take(WorkflowSession::create(registry));
    auto snapshot = take(session->activate(sol, files));
    auto receiver = outputs.accept_client();
    quiet(receiver); // Loading an idle workflow is not a transition to idle.
    const RunTrigger manual{TriggerKind::Manual, key<SchemaId>("test.signal")};
    auto submit = [&] { return session->submit(take(RunRequest::create(snapshot, WorkflowTarget{f.id}, {}, manual))); };
    auto first = admitted(submit()); expect(receiver, 'B');
    auto peer = inputs.accept_client();
    auto cancelled = admitted(submit()); take(cancelled.cancel());
    wait_for(cancelled, ExecutionStatus::Cancelled); quiet(receiver);
    auto second = admitted(submit());
    check(std::holds_alternative<RunBusy>(submit()), "Expected full FIFO to reject another run as busy.");
    quiet(receiver);
    complete(peer, first); quiet(receiver); // Second run inherits the occupied slot.
    complete(peer, second); expect(receiver, 'I'); quiet(receiver);

    auto debug = admitted(session->submit(take(RunRequest::create(snapshot, NodeTarget{f.id,n.id}, {},
        {TriggerKind::Debug, key<SchemaId>("test.signal")}, {}, DebugStatePolicy::Active))));
    quiet(receiver); complete(peer, debug); quiet(receiver);

    std::get<TcpSignalPayload>(sol.communication_signals.front().output).bytes = {'N'};
    sol.workflows.front().admission.max_in_flight = 2;
    auto updated = take(FileResourceProvider::create(sol, std::filesystem::temp_directory_path(), {}, {}, devices));
    auto after_edit = admitted(session->publish_and_submit(snapshot, sol, {WorkflowTarget{f.id}, {}, manual}, updated));
    expect(receiver, 'N');
    snapshot = *session->inspect().active;
    auto parallel = admitted(submit()); quiet(receiver);
    send_frame(peer); quiet(receiver); // One overlapping run still holds a position.
    send_frame(peer);
    wait_for(after_edit, ExecutionStatus::Succeeded); wait_for(parallel, ExecutionStatus::Succeeded);
    expect(receiver, 'I'); quiet(receiver);
    auto stopped = admitted(submit()); expect(receiver, 'N');
    take(stopped.cancel()); wait_for(stopped, ExecutionStatus::Cancelled); expect(receiver, 'I'); quiet(receiver);
    check(!outputs.has_client() && !inputs.has_client(), "State rules or a draft edit opened a second connection.");
    take(session->close());
}
}
int main()
{
    try {
        WSADATA data{}; check(WSAStartup(MAKEWORD(2,2), &data) == 0, "Winsock unavailable.");
        struct Cleanup { ~Cleanup() { WSACleanup(); } } cleanup;
        exercise(); return 0;
    } catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
}
