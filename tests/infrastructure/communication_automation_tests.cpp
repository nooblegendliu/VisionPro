#include "communication_loopback.hpp"
#include "condition_detection.hpp"
#include "formatting.hpp"
#include "integer_branch.hpp"
#include "receive_gate.hpp"
#include "send_data.hpp"
#include <visionpro/infrastructure/communication_automation.hpp>
#include <visionpro/infrastructure/communication_event_validation.hpp>
#include <visionpro/infrastructure/file_resources.hpp>
#include <visionpro/infrastructure/solution_file.hpp>
#include <array>
#include <iostream>
#include <fstream>
#include <nlohmann/json.hpp>
#include <thread>

namespace {
using namespace visionpro::test::loopback;
using namespace visionpro::workflow;
using namespace std::chrono_literals;
using Bytes = std::vector<std::uint8_t>;
using Clock = std::chrono::steady_clock;
template<class Id> Id id() { return take(IdFactory::generate<Id>()); }
template<class Id> Id key(std::string_view s) { return take(SchemaIdFactory::parse<Id>(s)); }
const auto input = key<InputId>("message");
void send_bytes(const Socket& s, const Bytes& data)
{ check(send(s.value, reinterpret_cast<const char*>(data.data()), static_cast<int>(data.size()), 0) == static_cast<int>(data.size()), "Loopback send failed."); }
void expect(const Socket& s, const Bytes& wanted)
{ Bytes got(wanted.size()); receive(s, got); check(got == wanted, "Unexpected response bytes or response order."); }
void until(const auto& predicate)
{
    const auto end = Clock::now() + 4s;
    while (!predicate()) {
        check(Clock::now() < end, "Timed out waiting for communication automation.");
        std::this_thread::sleep_for(5ms);
    }
}
Workflow flow(std::string name, DataType type, const ResourceDefinition* blocker = nullptr)
{
    namespace format = visionpro::tools::formatting;
    Node node{id<NodeId>(), "step", ToolConfiguration{key<ToolTypeId>(blocker ? receive_gate_type : format::tool_id), blocker ? 1u : format::version}};
    if (blocker) {
        node.resources.push_back({key<SchemaId>("endpoint"), {blocker->id, ResourceKind::Device, {}}});
    } else {
        const format::Configuration config{{format::Row{{std::string("ok")}}}};
        node.bindings.push_back({key<ParameterId>("settings"), {take(format::encode(config))}});
    }
    return {id<WorkflowId>(), std::move(name), {key<SchemaId>("test.event.input"), 1, {{input, "data", type, true}}},
        {node}, {}, {}, {node.id}};
}
struct Host {
    struct Fixture {
        std::filesystem::path directory;
        explicit Fixture(SolutionId project) : directory(std::filesystem::temp_directory_path() / ("visionpro-event-" + project.to_string())) {
            check(std::filesystem::create_directory(directory), "Could not create isolated project directory.");
        }
        ~Fixture() {
            std::error_code ignored;
            std::filesystem::remove(directory / "solution.json", ignored);
            std::filesystem::remove(directory, ignored);
        }
    } fixture;
    std::shared_ptr<SolutionDevices> devices = std::make_shared<SolutionDevices>();
    std::shared_ptr<WorkflowSession> session;
    std::shared_ptr<CommunicationAutomation> automation;
    static ToolRegistry registry_for_events() {
        return take(ToolRegistry::create(std::array{receive_gate_registration(), visionpro::tools::send_data::registration(),
            visionpro::tools::formatting::registration(), visionpro::tools::condition_detection::registration(),
            visionpro::tools::integer_branch::registration()}));
    }
    explicit Host(const Solution& draft,const std::function<void(const std::filesystem::path&)>& alter_file={}) : fixture(draft.id) {
        auto registry = registry_for_events();
        session = take(WorkflowSession::create(registry));
        take(write_new_solution(fixture.directory, draft));
        if(alter_file) alter_file(fixture.directory/solution_manifest_name);
        auto document = take(load_solution(fixture.directory, registry));
        if(alter_file) {
            check(document.offline_device_draft(),"Older device settings were accepted directly into production.");
            auto saved=take(save_solution(document,document.solution()));
            document=take(reload_saved_solution(fixture.directory,saved.solution,registry));
            check(!document.offline_device_draft(),"Saved device migration still required conversion.");
        }
        check(document.can_save() && draft.communication_events == document.solution().communication_events, "Saved rule changed on reload.");
        auto files = take(FileResourceProvider::create(document.solution(), fixture.directory, {}, {}, devices));
        auto capture = take(session->activate(document.solution(), files));
        automation = take(CommunicationAutomation::start(session, devices, capture));
    }
    ~Host() { automation.reset(); if (session) { (void)session->close(); } }
    std::vector<RunHandle> runs(std::uint64_t total, std::size_t count)
    {
        try { until([&] { return automation->status().accepted >= total; }); }
        catch (...) {
            const auto s = automation->status();
            throw std::runtime_error("Expected " + std::to_string(total) + " accepted runs, got " + std::to_string(s.accepted) +
                " from " + std::to_string(s.matches) + " matches. " + (s.last_error ? s.last_error->message : "No diagnostic."));
        }
        auto accepted = automation->take_runs();
        check(accepted.size() == count, "Incorrect number of admitted workflows.");
        for (const auto& run : accepted) {
            auto result = take(run.wait(RunWaitTarget::Quiescence, Clock::now() + 4s));
            check(result.outcome == RunWaitOutcome::Satisfied && result.progress.status == ExecutionStatus::Succeeded &&
                run.request().trigger().kind == TriggerKind::Communication && run.request().trigger().communication_event,
                "Communication event did not execute a real workflow to completion.");
        }
        return accepted;
    }
};
ResourceDefinition delimited(const Listener& l)
{
    auto r = l.resource("visionpro.tcp");
    std::get<DeviceResource>(r.location).configuration = take(communication_config("127.0.0.1", ntohs(l.address.sin_port),
        255, CommunicationSettings{}, {}, Bytes{13, 10}));
    return r;
}
void upload_switches_without_rearming()
{
    Listener server;
    auto source=delimited(server);
    auto receiver=flow("uploaded",DataType::binary());
    Solution draft{id<SolutionId>(),"upload switch",1,1,{receiver},{source}};
    draft.communication_events.push_back({id<CommunicationEventId>(),"ordinary",true,source.id,TcpFrameEvent{},
        {},TcpEventReply{{'K'}}});
    TcpFrameEvent text;
    text.uploaded=TcpFrameEvent::StringMatch::Contains;
    text.equals=Bytes{'o','k'};
    draft.communication_events.push_back({id<CommunicationEventId>(),"substring",true,source.id,text,{{receiver.id,input}}});
    Host host(draft);
    auto peer=server.accept_client();
    const auto deliver=[&] {send_bytes(peer,{'[','o','k',']',13,10});expect(peer,{'K'});};
    const auto publish=[&](bool enabled) {
        auto endpoint=take(communication_endpoint(draft.resources.front()));
        endpoint.transport.upload=enabled;
        std::get<DeviceResource>(draft.resources.front().location).configuration=take(communication_config(endpoint));
        auto files=take(FileResourceProvider::create(draft,host.fixture.directory,{},{},host.devices));
        take(host.session->publish(*host.session->inspect().active,draft,files));
    };
    deliver();
    publish(true);
    deliver();
    check(*host.runs(1,1).front().request().input(input)->value.as_binary()==Bytes{'[','o','k',']'},
        "Uploaded substring did not use the complete received message.");
    publish(false);
    deliver();
    until([&]{return host.automation->status().replies==3;});
    check(host.automation->status().listening && host.automation->status().matches==4 &&
        host.automation->status().received==3 && !server.has_client(100ms),
        "Changing upload restarted the socket or altered ordinary event delivery.");
}

void station_switch_precedes_solution_events()
{
    Listener server;
    auto source = delimited(server);
    auto receiver = flow("old workflow", DataType::binary());
    Solution draft{id<SolutionId>(), "station", 1, 1, {receiver}, {source}};
    draft.communication_events.push_back({id<CommunicationEventId>(), "legacy", true, source.id,
        TcpFrameEvent{}, {{receiver.id, input}}, TcpEventReply{{'K'}}});
    Host host(draft);
    auto peer = server.accept_client();
    host.automation.reset();
    MachineSwitchPolicy policy{{{source.id, "乙2", "target", "rowB"}, {source.id, "A", "other", "rowA"}}};
    host.automation = take(CommunicationAutomation::start(host.session, host.devices, *host.session->inspect().active, {}, policy));
    // A split UTF-8 command and its duplicate consume both frames. They must
    // neither run the old workflow nor solicit its ordinary acknowledgement.
    send_bytes(peer, {0xe4, 0xb9});
    send_bytes(peer, {0x99, '2', 13, 10, 0xe4, 0xb9, 0x99, '2', 13, 10, 'A', 13, 10});
    until([&] { return host.automation->status().matches == 3; });
    auto request = host.automation->take_solution_switch();
    check(request && request->current() && request->machine_rule == "rowB" && request->path == "target" &&
        !request->source.empty() && !host.automation->take_solution_switch(), "Station switch failed to coalesce or reject concurrent targets.");
    const auto matched = host.automation->status();
    check(!matched.accepted && !matched.replies && matched.last_error, "Machine switch escaped into the old solution.");
    // A prefix must not match. Non-command frames keep their previous behavior.
    send_bytes(peer, {'A', '1', 13, 10});
    expect(peer, {'K'});
    check(*host.runs(1, 1).front().request().input(input)->value.as_binary() == Bytes{'A', '1'},
        "The station consumed a partial match.");
    request.reset();
    send_bytes(peer, {'A', 13, 10});
    until([&] { request = host.automation->take_solution_switch(); return request.has_value(); });
    check(request->machine_rule == "rowA", "A completed reservation blocked the next command.");
    check(host.automation->set_machine_switches({}) && !request->current(), "Disabling the station failed to revoke an old command.");
    send_bytes(peer, {'A', 13, 10});
    expect(peer, {'K'});
    host.runs(2, 1);
    check(host.automation->set_machine_switches(policy.rules), "Could not reuse the active reader.");
    send_bytes(peer, {'A', 13, 10});
    until([&] { request = host.automation->take_solution_switch(); return request.has_value(); });
    take(host.devices->disconnect(source));
    check(!request->current(), "A disconnected station request remained valid.");
}

void observed_barcode()
{
    Listener server;
    auto device=delimited(server);
    const auto a=key<InputId>("a"),b=key<InputId>("b");
    const auto first=key<FieldId>("first"),second=key<FieldId>("second");
    auto f=flow("装配线",DataType::integer());
    const auto definition=id<SendDefinitionId>();
    auto& node=f.nodes.front();
    node.configuration=ToolConfiguration{key<ToolTypeId>("visionpro.communication.send_data"),1,{},definition};
    f.interface.inputs={{a,"第一项",DataType::integer(),true},{b,"第二项",DataType::integer(),true}};
    node.bindings.clear();
    for(auto field:{a,b}) node.bindings.push_back({field,{ScopedInputReference{f.id,{},field,{}}},
        BindingCardinality::SingleSource,ConversionKind::WrapOptional});
    Solution sol{id<SolutionId>(),"条码",1,1,{f},{device}};
    sol.send_definitions.push_back({definition,"回送",device.id,"{a:int},{b:int}",{},","});
    const auto rule=id<CommunicationEventId>();
    DelimitedEventText parser{",",{{first,"一",EventColumnType::Int64,EventIntegerBounds{12,12}},
        {second,"二",EventColumnType::Int64,EventIntegerBounds{34,34}}}};
    sol.communication_events.push_back({rule,"工件",true,device.id,TcpFrameEvent{{},parser}});
    auto other=sol.communication_events.front();other.id=id<CommunicationEventId>();other.name="其他";
    std::get<TcpFrameEvent>(other.source).parser->columns[1].condition=EventIntegerBounds{9,9};
    sol.communication_events.push_back(other);
    Host host(sol);
    check(host.session->inspect().active->solution().send_definitions.front().direct_separator==",","Lost direct separator on save/reload.");
    auto peer=server.accept_client();
    const Bytes frame{'1','2',',','3','4',13,10}, body{'1','2',',','3','4'};
    const auto observe=[&](const Socket& client) {
        send_bytes(client,frame);
        until([&]{return host.automation->observation(other.id).has_value();});
        auto pass=host.automation->observation(rule),fail=host.automation->observation(other.id);
        check(pass && pass->matched && fail && !fail->matched && fail->comparisons.size()==2 &&
            fail->comparisons[0]==true && fail->comparisons[1]==false,"Per-rule/field results were overwritten.");
    };
    const auto rearm=[&] {
        host.automation.reset();
        ++sol.revision;
        auto files=take(FileResourceProvider::create(sol,host.fixture.directory,{},{},host.devices));
        auto capture=take(host.session->publish(*host.session->inspect().active,sol,files));
        host.automation=take(CommunicationAutomation::start(host.session,host.devices,capture));
    };
    observe(peer);
    check(host.automation->take_runs().empty() && !host.devices->named_send_result(device.id,definition),"Observer triggered production.");
    sol.communication_events.front().targets={{f.id,{},{{first,a},{second,b}}}};
    rearm();observe(peer);
    expect(peer,body);
    auto run=host.runs(1,1).front();
    auto result=host.devices->named_send_result(device.id,definition);
    Bytes written;
    if(result) for(const auto& segment:result->writes) written.insert(written.end(),segment.begin(),segment.end());
    check(result && !result->failure && result->workflow==f.id && result->invocation.invocation.node==node.id &&
        result->body==body && written==body,"Named sender's actual bytes or invocation did not match the peer.");
    sol.communication_events.front().targets.clear();
    rearm();observe(peer);
    check(host.automation->take_runs().empty(),"Unbound event executed a workflow.");
    take(host.devices->disconnect(device));
    check(!host.automation->observation(rule),"Disabled device retained a live event.");
    take(host.devices->connect(device));
    auto fresh=server.accept_client();
    check(!host.automation->observation(rule),"Old event replayed on reconnect.");
    check(!host.devices->named_send_result(device.id,definition),"Previous connection send record appeared on the new link.");
    observe(fresh);
    check(host.automation->status().accepted==0,"Reconnected observer executed a workflow.");
}
void tcp_policy_stop()
{
    namespace condition = visionpro::tools::condition_detection;
    Listener server, work;
    const auto source = delimited(server), gate = work.resource("visionpro.tcp");
    auto inspection = flow("inspection", DataType::binary());
    auto waiting = flow("waiting", DataType::binary(), &gate);
    const auto field = key<InputId>("condition_a");
    const std::array rows{condition::Row{field, "Count", "", IntegerRange{1,1}}};
    inspection.nodes.front().configuration = ToolConfiguration{key<ToolTypeId>(condition::tool_id), 1};
    inspection.nodes.front().bindings = {
        {key<ParameterId>("conditions"), {take(condition::encode_rows(rows))}},
        {field, {ConfigValue::integer(0)}, BindingCardinality::SingleSource, ConversionKind::WrapOptional}};
    inspection.run_policy = {WorkflowRunPolicy::max_ms, true, 0};
    waiting.run_policy = {WorkflowRunPolicy::max_ms, false, 150};
    Solution sol{id<SolutionId>(), "policy", 1, 1, {inspection, waiting}, {source, gate}};
    sol.communication_events.push_back({id<CommunicationEventId>(), "ordered", true, source.id, TcpFrameEvent{},
        {{inspection.id,input}, {waiting.id,input}}, TcpEventReply{{'!'}}});
    Host host(sol);
    auto tcp = server.accept_client();
    send_bytes(tcp, {'1',13,10});
    expect(tcp, {'!'});
    auto peer = work.accept_client();
    until([&] { return host.automation->status().accepted == 2; });
    const auto first = host.automation->take_runs();
    check(first.size() == 2 && first.front().identity().workflow == inspection.id &&
        first.back().identity().workflow == waiting.id, "An NG event interrupted the next communication destination.");
    const auto ng = take(first.front().wait(RunWaitTarget::Quiescence, Clock::now() + 4s));
    check(ng.outcome == RunWaitOutcome::Satisfied && ng.progress.policy_stop &&
        ng.progress.policy_stop->reason == WorkflowStopReason::BusinessNG &&
        ng.progress.status == ExecutionStatus::Succeeded, "The inspection did not stop on a real business NG.");
    until([&] { return take(first.back().inspect()).started_at.has_value(); });
    const auto started = take(first.back().inspect()).started_at.value();
    check(take(first.back().wait(RunWaitTarget::Completion, started + 150ms)).outcome == RunWaitOutcome::DeadlineExpired,
        "The waiting communication module did not retain its outstanding request.");
    send_bytes(peer, {'Y'});
    const auto timed = take(first.back().wait(RunWaitTarget::Quiescence, Clock::now() + 4s));
    check(timed.outcome == RunWaitOutcome::Satisfied && timed.progress.status == ExecutionStatus::TimedOut &&
        timed.progress.policy_stop && timed.progress.policy_stop->reason == WorkflowStopReason::WorkflowTimeout,
        "The first communication event lost its workflow timeout.");
    send_bytes(tcp, {'2',13,10});
    expect(tcp, {'!'});
    send_bytes(peer, {'Y'});
    const auto next = host.runs(4,2);
    check(next.front().identity().workflow == inspection.id && next.back().identity().workflow == waiting.id &&
        *next.back().request().input(input)->value.as_binary() == Bytes{'2'} && host.automation->status().replies == 2,
        "Policy stops must preserve the next communication frame, connections and exactly one reply per event.");
}

void tcp_order()
{
    tcp_policy_stop();
    Listener server;
    auto source = delimited(server);
    auto a = flow("A", DataType::binary()), b = flow("B", DataType::binary());
    Solution sol{id<SolutionId>(), "ordered", 1, 1, {a,b}, {source}};
    sol.communication_events.push_back({id<CommunicationEventId>(), "all", true, source.id, TcpFrameEvent{}, {{a.id,input},{b.id,input}}, TcpEventReply{{'+'}}});
    sol.communication_events.push_back({id<CommunicationEventId>(), "only B", true, source.id, TcpFrameEvent{Bytes{'B'}}, {}, TcpEventReply{{'b'}}});
    Host host(sol);
    {
        auto tcp = server.accept_client();
        send_bytes(tcp, {'A',0,13});
        std::this_thread::sleep_for(50ms);
        check(host.automation->status().received == 0, "Partial delimiter generated an event.");
        send_bytes(tcp, {10,'B',13,10,'C',13,10,'x',13});
        expect(tcp, {'+', '+', 'b', '+'});
        auto accepted = host.runs(6,6);
        std::array<Bytes,3> messages{Bytes{'A',0}, Bytes{'B'}, Bytes{'C'}};
        for (std::size_t i=0; i<accepted.size(); ++i) {
            const auto& run = accepted[i];
            check(run.identity().workflow == (i%2 ? b.id : a.id) &&
                *run.request().input(input)->value.as_binary() == messages[i/2], "Wrong workflow, frame order or binary input.");
            check(run.request().correlation().has_value() && (i == 0 ||
                (run.request().correlation() == accepted[i-1].request().correlation()) == bool(i%2)), "Sibling workflows lost their workpiece identity.");
        }
    }
    auto fresh = server.accept_client(5s);
    send_bytes(fresh, {'D',13,10}); expect(fresh, {'+'});
    for (const auto& run : host.runs(8,2)) { check(*run.request().input(input)->value.as_binary() == Bytes{'D'}, "Replayed old TCP event."); }
    check(host.automation->status().replies == 5 && !server.has_client(), "Responses duplicated after reconnect.");
}

Solution transferred(const Solution& draft, SolutionTransfer mode)
{
    Host::Fixture output(id<SolutionId>());
    const auto saved = take(transfer_solution(output.directory, draft, mode));
    const auto reopened = take(load_solution(output.directory, Host::registry_for_events()));
    check(reopened.can_save() && reopened.solution().communication_events == saved.solution.communication_events,
        "Transferred communication events must reopen unchanged.");
    return reopened.solution();
}

void event_transfer_matrix()
{
    Listener peer;
    auto endpoint = delimited(peer);
    auto a = flow("station A", DataType::integer()), b = flow("station B", DataType::integer());
    a.interface.inputs.clear();
    b.interface.inputs.clear();
    Solution draft{id<SolutionId>(), "events", 1, 1, {a,b}, {endpoint}};
    for (const auto action : {0, 1, 2}) {
        CommunicationEventTarget target{a.id};
        if (action) { target.node = a.nodes.front().id; }
        target.reset_state = action == 2;
        draft.communication_events = {{id<CommunicationEventId>(), "transfer", true, endpoint.id,
            TcpFrameEvent{}, {target, {b.id}}}};
        for (const auto mode : {SolutionTransfer::SaveAs, SolutionTransfer::IndependentCopy}) {
            const auto copy = transferred(draft, mode);
            const auto& event = copy.communication_events.front();
            const auto& mapped = event.targets.front();
            const bool independent = mode == SolutionTransfer::IndependentCopy;
            check((copy.id != draft.id) == independent && (mapped.workflow != a.id) == independent
                && mapped.workflow == copy.workflows.front().id && mapped.reset_state == target.reset_state
                && mapped.node.has_value() == target.node.has_value() && event.device == copy.resources.front().id
                && (!mapped.node || (*mapped.node == copy.workflows.front().nodes.front().id
                    && (*mapped.node != *target.node) == independent))
                && event.targets.back().workflow == copy.workflows.back().id && !event.targets.back().node,
                "An event must retain its action and point to the transferred workflow and node.");
            if (independent && target.reset_state) {
                // A stateless node reports the exact reset target. The second
                // workflow acts as a barrier after dispatch of the first action.
                Host host(copy);
                auto socket = peer.accept_client();
                send_bytes(socket, {'r', 13, 10});
                const auto runs = host.runs(1, 1);
                const auto failure = host.automation->status().last_error;
                check(runs.front().identity().workflow == copy.workflows.back().id
                    && failure && failure->code == ErrorCode::InvalidState
                    && failure->location.workflow == mapped.workflow && failure->location.node == mapped.node,
                    "Reset must address the copied node without scheduling it as a run.");
            }
        }
    }
    draft.communication_events.front().targets.front().node = b.nodes.front().id;
    Host::Fixture output(id<SolutionId>());
    const auto rejected = transfer_solution(output.directory, draft, SolutionTransfer::IndependentCopy);
    const auto* error = std::get_if<Diagnostic>(&rejected);
    check(error && error->code == ErrorCode::UnknownTarget && error->location.workflow == a.id
        && error->location.node == b.nodes.front().id && error->location.resource == endpoint.id
        && error->message.find(draft.communication_events.front().id.to_string()) != std::string::npos
        && !std::filesystem::exists(output.directory/solution_manifest_name),
        "A node belonging to another workflow must not be published.");
}

void mapped_node_and_switch_generation(bool independent = false)
{
    Listener peer;
    auto endpoint=delimited(peer);
    auto f=flow("station",DataType::integer());
    auto g=flow("second",DataType::integer()), disabled=flow("disabled",DataType::integer());
    f.interface.inputs.clear();g.interface.inputs.clear();disabled.interface.inputs.clear();disabled.enabled=false;
    auto field=key<FieldId>("serial");
    const auto mapped = key<InputId>("value");
    namespace branch = visionpro::tools::integer_branch;
    const std::array routes{branch::Route{key<ControlOutputId>("accept"), "Accept", 7}};
    auto& target = f.nodes.front();
    target.configuration = ToolConfiguration{key<ToolTypeId>(branch::tool_id), 1};
    target.bindings = {{key<ParameterId>("routes"), {take(branch::encode_routes(routes))}},
        {mapped, {ConfigValue::integer(0)}}};
    DelimitedEventText parser{",",{{field,"序号",EventColumnType::Int64,EventIntegerBounds{7,7}}}};
    Solution solution{id<SolutionId>(),"single module",1,1,{f,g,disabled},{endpoint}};
    CommunicationEventTarget node{f.id,{},{{field,mapped}},f.nodes.front().id};
    CommunicationEventRule rule{id<CommunicationEventId>(),"module input",true,endpoint.id,TcpFrameEvent{{},parser},{node}};
    rule.switch_solution="../lineB/solution.json";
    solution.communication_events.push_back(rule);
    CommunicationEventRule all{id<CommunicationEventId>(),"all enabled",true,endpoint.id,TcpFrameEvent{Bytes{'a'}}};
    all.all_workflows=true;
    solution.communication_events.push_back(all);
    if (independent) {
        solution = transferred(solution, SolutionTransfer::IndependentCopy);
        endpoint = solution.resources.front();
        f = solution.workflows[0];
        g = solution.workflows[1];
    }
    Host host(solution);
    auto socket=peer.accept_client();
    send_bytes(socket,{'7',13,10});
    auto runs=host.runs(1,1);
    check(std::holds_alternative<NodeTarget>(runs.front().request().target()) &&
        std::get<NodeTarget>(runs.front().request().target()).node == f.nodes.front().id &&
        runs.front().identity().workflow == f.id &&
        *runs.front().request().input(mapped)->value.as_int64()==7,"Single-module field mapping lost the event's input.");
    auto request=host.automation->take_solution_switch();
    check(request && request->current() && request->path==*rule.switch_solution,"Missing live scheme switch.");
    send_bytes(socket,{'a',13,10});
    const auto ordered=host.runs(3,2);
    check(ordered[0].identity().workflow==f.id && ordered[1].identity().workflow==g.id,
        "All-workflows trigger duplicated a target, ran a disabled workflow, or changed configured order.");
    take(host.devices->disconnect(endpoint));
    check(!request->current(),"Disconnected source could install its old scheme switch.");
}
void edge_rules()
{
    Listener server;
    auto source=delimited(server);
    Solution sol{id<SolutionId>(),"edge",1,1,{flow("unused",DataType::binary())},{source}};
    for (const auto& [comparison,reply]:std::array{std::pair{EventComparison::Rising,'R'},std::pair{EventComparison::Falling,'F'}}) {
        EventColumn col{key<FieldId>("value"),"值",EventColumnType::Int64,{}, {},comparison};
        DelimitedEventText parser{",",{col},{EventInputFormat::Text,1}};
        sol.communication_events.push_back({id<CommunicationEventId>(),std::string(1,reply),true,source.id,TcpFrameEvent{{},parser},{},TcpEventReply{Bytes{static_cast<std::uint8_t>(reply)}}});
    }
    Host host(sol);
    {
        auto tcp=server.accept_client();
        send_bytes(tcp,{'2',13,10,'1',13,10,'1',13,10,'2',13,10});
        expect(tcp,{'R','F'});
        send_bytes(tcp,{'X',13,10});
        until([&]{const auto event=host.automation->observation(sol.communication_events.back().id);
            return event && !event->diagnostic.empty() && event->fields.empty() && !event->matched;});
        check(host.automation->status().matches==2,"Repeated levels or a malformed value retriggered an edge.");
    }
    auto fresh=server.accept_client(5s);
    send_bytes(fresh,{'1',13,10,'2',13,10});
    expect(fresh,{'F'});
    until([&]{return host.automation->status().replies==3;});
    check(host.automation->status().matches==3,"The new TCP connection reused the previous edge baseline.");
    auto col=EventColumn{key<FieldId>("a"),"a",EventColumnType::Int64,EventIntegerBounds{1,1},PlcByteSlice{0,1}};
    auto raw=EventColumn{key<FieldId>("b"),"b",EventColumnType::Bytes,std::string("00ff"),PlcByteSlice{1,2}};
    DelimitedEventText hex{"",{col,raw},{EventInputFormat::HexText,3,true}};
    const auto fields=take(parse_event_message(hex,Bytes{'0','0','0','0','F','F'}));
    check(!unmatched_event_field(hex.columns,fields,true) && unmatched_event_field(hex.columns,fields,false) &&
        take(event_reply_bytes(TcpEventReply{{},"{b:bytes}"},fields))==Bytes{0,255},"AND/OR or hex-to-raw reply changed the wire bytes.");
}

void controller_pulses(bool independent = false)
{
    auto f=flow("IO4",DataType::integer());
    namespace condition = visionpro::tools::condition_detection;
    const auto field=key<InputId>("condition_a");
    const std::array rows{condition::Row{field, "IO4", "", IntegerRange{1,1}}};
    f.nodes.front().configuration=ToolConfiguration{key<ToolTypeId>(condition::tool_id),1};
    f.nodes.front().bindings={{key<ParameterId>("conditions"),{take(condition::encode_rows(rows))}},
        {field,{ScopedInputReference{f.id,{},input,{}}},BindingCardinality::SingleSource,ConversionKind::WrapOptional}};
    ControllerSettings settings;
    settings.model="VC4000";
    settings.poll_us=200;
    auto& out=settings.channels[3];out.condition=OutputCondition::Ok;out.duration_ms=2;
    out.interval_ms=2;out.brightness=50;out.light_duration_ms=2;out.source_node=controller_node_key(f.id,f.nodes.front().id);
    CommunicationEndpoint endpoint{"127.0.0.1",9000,1,CommunicationSettings{}};
    endpoint.transport.kind=CommunicationTransportKind::SimulatedController;
    endpoint.transport.controller=settings;
    ResourceDefinition source{id<ResourceId>(),"IO4",ResourceKind::Device,DeviceResource{key<SchemaId>("visionpro.controller.simulated"),take(communication_config(endpoint))}};
    Solution sol{id<SolutionId>(),"controller",1,1,{f},{source}};
    EventColumn input4{key<FieldId>("channel4"),"IO4",EventColumnType::Int64,{},PlcByteSlice{3,1},EventComparison::Rising};
    DelimitedEventText parser{",",{input4},{EventInputFormat::Bytes,4}};
    sol.communication_events.push_back({id<CommunicationEventId>(),"IO4 上升",true,source.id,TcpFrameEvent{{},parser},{{f.id,{},{{input4.id,input}}}}});
    if (independent) {
        sol = transferred(sol, SolutionTransfer::IndependentCopy);
        source = sol.resources.front();
        f = sol.workflows.front();
    }
    Host host(sol);
    auto lease=take(host.devices->communication(source));
    auto controller=lease->simulated_controller();
    until([&]{return host.automation->status().received>=1;});
    controller->inspection_result(true,controller_node_key(f.id,id<NodeId>()));
    check(controller->transitions().empty(),"An unrelated judgement module drove IO4.");
    for(unsigned i=0;i<2;++i) {
        check(controller->set_input(4,true),"Could not pulse IO4.");
        const auto before=controller->input_levels();
        (void)host.runs(i+1,1);
        const auto reopened=controller->input_levels();
        check(before && before==reopened && reopened->at(3)==1,"Reopening the controller console lost the current IO4 level.");
        check(controller->set_input(4,false),"Could not release IO4.");
        until([&]{return host.automation->status().received>=3+i*2;});
    }
    until([&]{return controller->transitions().size()==8;});
    auto transitions=controller->transitions();
    check(std::ranges::all_of(transitions,[](const auto& edge){return edge.channel==4;}) &&
        std::ranges::count_if(transitions,[](const auto& edge){return !edge.light && edge.value==1;})==2 &&
        std::ranges::count_if(transitions,[](const auto& edge){return edge.light && edge.value==50;})==2,
        "The IO4 result emitted the wrong light or output pulses.");
    take(host.devices->disconnect(source));
    check(!controller->set_input(4,true) && !controller->input_levels(),"Disabled controller accepted or reported a live input.");
    take(host.devices->connect(source));
    until([&]{return host.automation->status().received>=6;});
    check(host.automation->status().accepted==2 && controller->transitions().empty(),"Reconnection replayed an old IO edge or output.");
}

void disable_with_pending_work()
{
    Listener server, work;
    auto source = delimited(server), other = work.resource("visionpro.tcp");
    auto f = flow("waiting inspection",DataType::binary(), &other);
    Solution sol{id<SolutionId>(), "disable", 1, 1, {f}, {source, other}};
    sol.communication_events.push_back({id<CommunicationEventId>(), "event", true, source.id, TcpFrameEvent{}, {{f.id,input}}, TcpEventReply{{'!'}}});
    Host host(sol);
    auto old = server.accept_client();
    send_bytes(old, {'1',13,10,'2',13,10,'3',13,10});
    expect(old, {'!'});
    until([&] {
        const auto status = host.automation->status();
        if (status.last_error) { throw std::runtime_error(status.last_error->message); }
        return status.accepted == 1;
    });
    auto gate = work.accept_client();
    take(host.devices->disconnect(source));
    send_bytes(gate, {'Y'});
    (void)host.runs(1,1);
    check(!server.has_client(150ms) && host.automation->status().accepted == 1 && host.automation->status().replies == 1,
        "Queued events triggered or replied after manual disable.");
    take(host.devices->connect(source));
    auto fresh = server.accept_client();
    send_bytes(fresh, {'4',13,10}); expect(fresh, {'!'}); send_bytes(gate, {'Y'});
    auto accepted = host.runs(2,1);
    check(*accepted.front().request().input(input)->value.as_binary() == Bytes{'4'} && host.automation->status().replies == 2,
        "Manual reconnect replayed an event from before disable.");
    host.automation->request_stop();
    send_bytes(fresh, {'5',13,10});
    std::this_thread::sleep_for(80ms);
    check(host.automation->status().accepted == 2, "A stopped rule admitted another run.");
}
void fields_across_workflows()
{
    Listener source_peer,blocker;
    const auto source=delimited(source_peer),gate=blocker.resource("visionpro.tcp");
    const auto code=key<FieldId>("part_key"),seq=key<FieldId>("sequence");
    const auto number=key<InputId>("order");
    const DelimitedEventText parser{",",{{code,"代号",EventColumnType::Text},{seq,"序号",EventColumnType::Int64}}};
    const auto preview=take(parse_event_fields(parser,"ABC,2"));
    check(*preview[0].value.as_string()=="ABC" && *preview[1].value.as_int64()==2,"Wrong preview values.");
    for(const auto& bad:std::vector<std::string>{"ABC","ABC,2,more","ABC,9223372036854775808",std::string("\xff,1",3)}) {
        check(std::holds_alternative<Diagnostic>(parse_event_fields(parser,bad)),"Accepted malformed input, excess fields or invalid UTF-8.");
    }
    auto a=flow("快速",DataType::string()),b=flow("延后处理",DataType::string(),&gate);
    for (auto* f:{&a,&b}) {f->interface.inputs.push_back({number,"序号",DataType::integer(),true});}
    // Capture the public event column using the production shared-variable writer.
    namespace send_data = visionpro::tools::send_data;
    const auto captured = id<VariableId>();
    send_data::Configuration settings;
    settings.destination = send_data::Destination::GlobalVariables;
    settings.rows = {{key<InputId>("data.part")}};
    ToolConfiguration sender{key<ToolTypeId>(send_data::tool_id),1};
    sender.shared_targets = {captured};
    a.nodes.front().configuration = sender;
    a.nodes.front().bindings={{key<ParameterId>("settings"),{take(send_data::encode(settings))}},
        {settings.rows.front().id,{ScopedInputReference{a.id,{},input,{}}},BindingCardinality::SingleSource,ConversionKind::WrapOptional,
            {send_data::accepted_absence(false)}}};
    Solution sol{id<SolutionId>(),"按列接收",1,1,{a,b},{source,gate}};
    sol.variables.push_back({captured,"Captured",DataType::string(),take(ConfigValue::string(""))});
    sol.communication_events.push_back({id<CommunicationEventId>(),"两流程",true,source.id,TcpFrameEvent{{},parser},
        {{a.id,{},{{seq,number},{code,input}}},{b.id,{},{{code,input},{seq,number}}}},TcpEventReply{{'+'}}});
    // The file is actually saved, loaded and revalidated by Host before arming.
    Host host(sol);auto tcp=source_peer.accept_client();
    const std::string batch="ABC,2\r\nINVALID,bad\r\nDEF,3\r\n";
    send_bytes(tcp,Bytes(batch.begin(),batch.end()));
    expect(tcp,{'+'});auto delayed=blocker.accept_client();send_bytes(delayed,{'Y'});
    expect(tcp,{'+'});send_bytes(delayed,{'Y'});
    auto runs=host.runs(4,4);
    const auto stats=host.automation->status();
    check(stats.matches==2 && stats.replies==2 && stats.received==3 && stats.last_error &&
        stats.last_error->message.find("序号")!=std::string::npos && stats.last_error->message.find("报文")!=std::string::npos,
        "Malformed event caused a success reply, run, or lost its field diagnostic.");
    for (std::size_t i=0;i<runs.size();++i) {
        const auto& run=runs[i];const auto& req=run.request();const std::string expected=i<2?"ABC":"DEF";
        check(run.identity().workflow==(i%2?b.id:a.id) && *req.input(input)->value.as_string()==expected &&
            *req.input(number)->value.as_int64()==(i<2?2:3),"A workflow consumed stale or transposed field data.");
        check(req.correlation() && (!i || (req.correlation()==runs[i-1].request().correlation())==bool(i%2)),
            "Sibling workflows must have one common correlation per complete message.");
        if (i%2==0) {
            const auto progress=take(run.inspect());
            const auto result=take(run.lookup(*progress.nodes.front().invocation)).value();
            const auto& receipt=std::get<DataValue>(result.output(key<OutputId>("receipt"))->content);
            const auto& item=receipt.field(key<FieldId>("items"))->elements()->at(0);
            check(*item.field(key<FieldId>("summary"))->as_string()==expected,"The tool did not consume its own captured public input.");
        }
    }
}
void gauge_reply()
{
    Listener server;
    auto source=delimited(server);
    auto f=flow("量具",DataType::string());
    const auto reading=key<InputId>("reading");
    f.interface.inputs.push_back({reading,"尺寸",DataType::real(),true});
    const auto cmd=key<FieldId>("command"),size=key<FieldId>("size"),serial=key<FieldId>("serial");
    const DelimitedEventText parser{",",{{cmd,"指令",EventColumnType::Text,std::string("START")},
        {size,"尺寸",EventColumnType::Float64,EventRealBounds{12.,12.5}}, {serial,"工件号",EventColumnType::Text}}};
    Solution sol{id<SolutionId>(),"量具",1,1,{f},{source}};
    sol.communication_events.push_back({id<CommunicationEventId>(),"测量",true,source.id,TcpFrameEvent{{},parser},
        {{f.id,{},{{serial,input},{size,reading}}}},TcpEventReply{{},R"(ACK,{serial:text},{size:fixed2}\r\n)"}});
    Host host(sol);
    auto peer=server.accept_client();
    const std::string batch="START,12.35,SN007\r\nSTART,12.50001,NG1\r\nSTOP,12.1,NG2\r\nSTART,NaN,NG3\r\nSTART,12.5,SN008\r\n";
    send_bytes(peer,Bytes(batch.begin(),batch.end()));
    const std::string replies="ACK,SN007,12.35\r\nACK,SN008,12.50\r\n";
    expect(peer,Bytes(replies.begin(),replies.end()));
    const auto runs=host.runs(2,2);
    check(*runs[0].request().input(input)->value.as_string()=="SN007" && *runs[0].request().input(reading)->value.as_float64()==12.35 &&
          *runs[1].request().input(input)->value.as_string()=="SN008" && *runs[1].request().input(reading)->value.as_float64()==12.5,
          "Per-frame gauge values were lost or crossed.");
    const auto stats=host.automation->status();
    check(stats.matches==2 && stats.received==5 && stats.replies==2,"Conditions or malformed floats generated incorrect receipt acknowledgements.");
}

void plc_block_fields()
{
    Listener server;
    auto r=server.resource("visionpro.modbus.tcp");
    PlcAddressItem read{id<PlcAddressId>(),"一次读工件和值",PlcFunction::ReadHolding,16,1000,600,true};
    read.quantity=2;read.value_type=PlcValueType::String;read.order=PlcByteOrder::BADC;
    PlcAddressItem write{id<PlcAddressId>(),"写工件号",PlcFunction::WriteMultiple,24};
    write.quantity=2;write.value_type=PlcValueType::String;write.order=PlcByteOrder::BADC;write.string_nul=true;
    std::get<DeviceResource>(r.location).configuration=take(communication_config("127.0.0.1",ntohs(server.address.sin_port),
        255,CommunicationSettings{},std::vector{read,write}));
    const auto n=key<FieldId>("value"),code=key<FieldId>("code");
    const auto serial=key<InputId>("serial");
    auto f=flow("PLC",DataType::integer());
    f.interface.inputs.push_back({serial,"代号",DataType::string(),true});
    const auto send=id<SendDefinitionId>();
    f.nodes.front().configuration=ToolConfiguration{key<ToolTypeId>("visionpro.communication.send_data"),1,{},send};
    f.nodes.front().bindings={{key<InputId>("part"),{take(ConfigValue::string("ABC"))},BindingCardinality::SingleSource,ConversionKind::WrapOptional}};
    const std::vector<EventColumn> cols{{n,"数值",EventColumnType::Int64,{},PlcByteSlice{0,2}},
        {code,"代号",EventColumnType::Text,{},PlcByteSlice{2,2}},
        {key<FieldId>("raw"),"前三个原始字节",EventColumnType::Bytes,{},PlcByteSlice{0,3}}};
    Solution sol{id<SolutionId>(),"PLC 块",1,1,{f},{r}};
    sol.send_definitions.push_back({send,"工件号",r.id,"{part:text}",write.id});
    sol.communication_events.push_back({id<CommunicationEventId>(),"块",true,r.id,PlcPollEvent{read.id,{},cols},{{f.id,{},{{n,input},{code,serial}}}}});
    Host host(sol,[&](const auto& path){
        nlohmann::json manifest;
        {std::ifstream in(path);in>>manifest;}
        manifest.erase("device_format_version");
        auto field=[](nlohmann::json& record,std::string_view id)->nlohmann::json& {
            for(auto& item:record.at("value")) if(item.at("id").get_ref<const std::string&>()==id) return item.at("value");
            throw std::runtime_error("Missing saved field "+std::string(id));
        };
        auto& config=manifest.at("resources").at(0).at("location").at("configuration");
        auto& read=field(config,"addresses").at("value").at("value").at(0);
        field(read,"order").at("value")=std::to_string(int(PlcByteOrder::BADC));
        auto& slice=manifest.at("communication_events").at(0).at("source").at("columns").at(2).at("slice");
        slice["swap_bytes"]=true;slice["reverse_words"]=true;
        auto& legacy_node=manifest.at("workflows").at(0).at("nodes").at(0);
        legacy_node.at("configuration").erase("send_definition");
        legacy_node.at("resources").push_back({{"slot","endpoint"},{"resource",{{"id",r.id.to_string()},{"kind","device"},{"revision",nullptr}}}});
        const auto parameter=[&](std::string key,std::string value){
            legacy_node.at("bindings").push_back({{"target",{{"kind","parameter"},{"id",std::move(key)}}},
                {"sources",nlohmann::json::array({{{"kind","constant"},{"value",{{"type",{{"kind","string"}}},{"value",std::move(value)}}}}})},
                {"cardinality","single_source"},{"conversion","exact"},{"accepted_absence",nlohmann::json::array()}});
        };
        parameter("send_pattern","{part:text}");parameter("plc_address_id",write.id.to_string());
        std::ofstream out(path);out<<manifest;
    });
    auto peer=server.accept_client();
    auto deliver=[&](std::uint8_t last){
        std::array<std::uint8_t,12> req{};receive(peer,req);
        check(req[7]==3 && req[8]==0 && req[9]==16 && req[10]==0 && req[11]==2,"PLC pair did not use one FC03 request.");
        send_bytes(peer,{req[0],req[1],0,0,0,7,255,3,4,'A','B','C',last});
    };
    const Bytes register_data{'B','A',0,'C'};
    const auto ack_write=[&]{
        Bytes request(17);
        receive(peer,request);
        check(request[7]==16 && request[9]==24 && request[11]==2 && request[12]==4 &&
            std::equal(register_data.begin(),register_data.end(),request.begin()+13),"FC16 did not deliver the swapped string.");
        send_bytes(peer,{request[0],request[1],0,0,0,6,255,16,0,24,0,2});
        return request;
    };
    deliver('D');ack_write();deliver('D');
    until([&]{return host.automation->observation(sol.communication_events.front().id).has_value();});
    const auto observed=host.automation->observation(sol.communication_events.front().id);
    auto sampled=host.devices->poll_status(r);
    check(!sampled.empty() && std::get<std::string>(take(decode_plc_value(read,sampled.front().bytes)))=="ABCD" &&
        *observed->fields.at(2).value.as_binary()==Bytes{'A','B','C'},"String read or migrated odd-width byte field was reordered.");
    deliver('E');const auto wire=ack_write();
    auto runs=host.runs(2,2);
    const auto sent=host.devices->named_send_result(r.id,send);
    Bytes writes;
    if(sent) for(const auto& chunk:sent->writes) writes.insert(writes.end(),chunk.begin(),chunk.end());
    check(sent && !sent->failure && sent->plc && sent->body==register_data && writes==wire,"PLC confirmation did not identify the bytes written for this definition.");
    check(*runs[0].request().input(input)->value.as_int64()==0x4142 && *runs[0].request().input(serial)->value.as_string()=="CD" &&
        *runs[1].request().input(serial)->value.as_string()=="CE","Block read was torn, truncated or deduplicated on only the first word.");
    auto permuted=take(parse_plc_event_fields({{n,"字序",EventColumnType::Int64,{},PlcByteSlice{0,4,false,true}}},Bytes{0,1,0,2}));
    check(*permuted.front().value.as_int64()==131073,"Wrong order for low word first.");
    const auto decode=[&](EventColumnType type,PlcByteSlice slice,const Bytes& bytes){
        return parse_plc_event_fields({{n,"字段",type,{},slice}},bytes);
    };
    check(std::holds_alternative<Diagnostic>(decode(EventColumnType::Int64,{3,2},{0,92,65,68})) &&
        std::holds_alternative<Diagnostic>(decode(EventColumnType::Text,{0,1},{255})) &&
        std::holds_alternative<Diagnostic>(decode(EventColumnType::Float64,{0,4},{0x7f,0x80,0,0})),
        "Out-of-range slices, non-ASCII or infinite PLC values were accepted.");
    auto sample=take(decode(EventColumnType::Float64,{0,4,true,false},{0x48,0x41,0,0}));
    check(*sample.front().value.as_float64()==12.5,"Swapped IEEE-754 single-precision field decoded incorrectly.");
}
void plc_updates()
{
    Listener server;
    auto r = server.resource("visionpro.modbus.tcp");
    PlcAddressItem read{id<PlcAddressId>(), "read", PlcFunction::ReadHolding, 16, 800, 90, true};
    PlcAddressItem write{id<PlcAddressId>(), "reply", PlcFunction::WriteSingle, 22};
    std::get<DeviceResource>(r.location).configuration = take(communication_config("127.0.0.1", ntohs(server.address.sin_port),
        255, CommunicationSettings{}, std::vector{read,write}));
    auto f = flow("values", DataType::integer());
    Solution sol{id<SolutionId>(), "PLC", 1, 1, {f}, {r}};
    sol.communication_events.push_back({id<CommunicationEventId>(), "update", true, r.id, PlcPollEvent{read.id}, {{f.id,input}}, PlcEventReply{write.id,55}});
    Host host(sol);
    const auto exchange = [](const Socket& peer, std::uint8_t v, bool should_reply) {
        std::array<std::uint8_t,12> req{};
        receive(peer, req);
        check(req[6] == 255 && req[7] == 3 && req[8] == 0 && req[9] == 16, "Unexpected poll or duplicate reply.");
        send_bytes(peer, {req[0],req[1],0,0,0,5,255,3,2,0,v});
        if (should_reply) {
            receive(peer, req);
            check(req[6] == 255 && req[7] == 6 && req[8] == 0 && req[9] == 22 && req[10] == 0 && req[11] == 55, "Incorrect FC06 automatic response.");
            send_bytes(peer, Bytes(req.begin(),req.end()));
        }
    };
    {
        auto peer = server.accept_client();
        exchange(peer,0,true); exchange(peer,0,false); exchange(peer,7,true);
        auto runs = host.runs(2,2);
        check(*runs[0].request().input(input)->value.as_int64() == 0 && *runs[1].request().input(input)->value.as_int64() == 7,
            "Deduplicated runs did not receive actual polled values.");
    }
    auto fresh = server.accept_client(5s);
    exchange(fresh,7,true);
    check(*host.runs(3,1)[0].request().input(input)->value.as_int64() == 7 && host.automation->status().replies == 3,
        "Fresh first PLC update was lost or old events were replayed.");
    take(host.devices->disconnect(r));
    check(!server.has_client(150ms) && host.automation->status().accepted == 3, "A disabled PLC triggered again.");
}
}
int main(int argc, char** argv)
{
    try {
        WSADATA data{}; check(WSAStartup(MAKEWORD(2,2),&data) == 0, "Winsock unavailable.");
        struct Cleanup { ~Cleanup() { WSACleanup(); } } cleanup;
        if (argc != 2) { return 2; }
        const std::string_view test = argv[1];
        if (test == "tcp") { observed_barcode(); tcp_order(); fields_across_workflows(); gauge_reply(); upload_switches_without_rearming(); } else if (test == "disable") { disable_with_pending_work(); }
        else if(test=="rules") {edge_rules();controller_pulses();mapped_node_and_switch_generation();station_switch_precedes_solution_events();}
        else if(test=="transfer") {event_transfer_matrix();mapped_node_and_switch_generation(true);}
        else if(test=="controller-copy") {controller_pulses(true);}
        else if (test == "plc") { plc_updates(); plc_block_fields(); } else { return 2; }
        return 0;
    } catch (const std::exception& ex) { std::cerr << ex.what() << '\n'; return 1; }
}
