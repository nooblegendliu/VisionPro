#include "communication_loopback.hpp"
#include "receive_gate.hpp"
#include <visionpro/infrastructure/file_resources.hpp>
#include <visionpro/infrastructure/solution_devices.hpp>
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
