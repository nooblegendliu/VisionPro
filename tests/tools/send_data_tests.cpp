#include "../infrastructure/communication_loopback.hpp"
#include "formatting.hpp"
#include "integer_branch.hpp"
#include "send_data.hpp"

#include <visionpro/core/send_pattern.hpp>
#include <visionpro/core/shared_data.hpp>
#include <visionpro/infrastructure/file_resources.hpp>
#include <visionpro/infrastructure/device_migration.hpp>
#include <visionpro/infrastructure/plc_address.hpp>
#include <visionpro/infrastructure/solution_devices.hpp>
#include <visionpro/infrastructure/solution_file.hpp>
#include <visionpro/infrastructure/subgraph_package.hpp>
#include <visionpro/workflow/copy.hpp>
#include <visionpro/workflow/named_send.hpp>
#include <visionpro/workflow/validation.hpp>
#include <visionpro/workflow/workflow_session.hpp>

#include <algorithm>
#include <array>
#include <future>
#include <iostream>
#include <source_location>

namespace {
using namespace visionpro::core;
using namespace visionpro::workflow;
using namespace visionpro::test::loopback;
using namespace std::chrono_literals;
using namespace std::string_literals;
namespace sd = visionpro::tools::send_data;
namespace fmt = visionpro::tools::formatting;
namespace branch = visionpro::tools::integer_branch;
using Bytes = std::vector<std::uint8_t>;

template<class T> T key(std::string_view name) { return take(SchemaIdFactory::parse<T>(name)); }
template<class T> T fresh() { return take(IdFactory::generate<T>()); }
ConfigValue text(std::string_view value) { return take(ConfigValue::string(value)); }
DataValue string(std::string_view value) { return take(DataValue::string(value)); }
Bytes bytes(std::string_view value) { return {value.begin(), value.end()}; }

Node sender(const sd::Configuration& settings, std::vector<BindingSource> sources, std::vector<SharedTargetId> targets = {})
{
    Node node{fresh<NodeId>(), "Send", ToolConfiguration{key<ToolTypeId>(sd::tool_id), 1, std::move(targets)},
        {{key<ParameterId>(sd::settings_id), {take(sd::encode(settings))}}}};
    check(settings.rows.size() == sources.size(), "Test sender row/source count mismatch.");
    for (std::size_t i = 0; i < sources.size(); ++i) {
        node.bindings.push_back({settings.rows[i].id, {std::move(sources[i])}, BindingCardinality::SingleSource,
            ConversionKind::WrapOptional, {sd::accepted_absence(settings.ignore_invalid)}});
    }
    return node;
}

void use_device(Node& node, const ResourceDefinition& device)
{
    node.resources = {{key<SchemaId>("endpoint"), {device.id, ResourceKind::Device, {}}}};
}

Workflow simple(std::string_view name, Node node)
{
    return {fresh<WorkflowId>(), std::string(name), {key<SchemaId>(name), 1}, {node}, {}, {}, {node.id}};
}

struct Fixture {
    const std::array<ToolRegistration, 3> registrations{sd::registration(), fmt::registration(), branch::registration()};
    const ToolRegistry catalog = take(ToolRegistry::create(registrations));
    const std::unique_ptr<WorkflowSession> session = take(WorkflowSession::create(catalog));
    ConfigSnapshot snapshot;
    explicit Fixture(const Solution& model, std::shared_ptr<SolutionDevices> devices={})
        : snapshot(take(session->activate(model, take(FileResourceProvider::create(model, {}, {}, {}, std::move(devices)))))) {}

    RunHandle run(const Workflow& flow, std::vector<RunInput> inputs = {}) const
    {
        auto request = take(RunRequest::create(snapshot, WorkflowTarget{flow.id}, std::move(inputs),
            {TriggerKind::Manual, key<SchemaId>("send.test")}));
        auto submission = session->submit(request);
        if (auto* rejected = std::get_if<RunRejected>(&submission)) { throw std::runtime_error(rejected->diagnostic.message); }
        auto handle = std::get<RunHandle>(std::move(submission));
        check(take(handle.wait(RunWaitTarget::Quiescence, std::chrono::steady_clock::now() + 5s)).outcome == RunWaitOutcome::Satisfied,
            "Send-data workflow did not quiesce.");
        return handle;
    }
};

NodeResult success(const RunHandle& run, NodeId node)
{
    const auto progress = take(run.inspect());
    if (progress.status != ExecutionStatus::Succeeded && !progress.diagnostics.empty()) {
        throw std::runtime_error(progress.diagnostics.front().message);
    }
    check(progress.status == ExecutionStatus::Succeeded, "Expected a successful send.");
    const auto found = std::ranges::find(progress.nodes, node, &RunNodeProgress::node);
    check(found != progress.nodes.end() && found->invocation.has_value(), "Send invocation is missing.");
    return *take(run.lookup(*found->invocation));
}

const DataValue& output(const NodeResult& call, std::string_view name)
{
    const auto* slot = call.output(key<OutputId>(name));
    check(slot && std::holds_alternative<DataValue>(slot->content), "Successful send output is missing.");
    return std::get<DataValue>(slot->content);
}

const DataValue& receipt_field(const NodeResult& call, std::string_view name)
{
    const auto* value = output(call, "receipt").field(key<FieldId>(name));
    check(value != nullptr, "Send receipt field is missing.");
    return *value;
}

void counts(const NodeResult& call, std::int64_t sent, std::int64_t skipped)
{
    check(*output(call, "sent_count").as_int64() == sent && *output(call, "skipped_count").as_int64() == skipped &&
        *output(call, "module_status").as_int64() == 1 && call.data().judgement == Judgement::NotEvaluated,
        "Unexpected send counts, status or judgement.");
    check(call.data().elapsed && *output(call, "elapsed_ms").as_float64() ==
        std::chrono::duration<double, std::milli>(*call.data().elapsed).count(), "Send elapsed time differs from the invocation.");
}

Diagnostic failure(const RunHandle& run, NodeId node, std::optional<ErrorCode> code = {},
    const std::source_location caller=std::source_location::current())
{
    const auto progress = take(run.inspect());
    if(progress.status!=ExecutionStatus::Failed || progress.diagnostics.empty())
        throw std::runtime_error("Expected a failed send workflow at line "+std::to_string(caller.line())+"; status "+
            std::to_string(static_cast<int>(progress.status))+(progress.diagnostics.empty()?"":": "+progress.diagnostics.front().message));
    auto found = std::ranges::find_if(progress.diagnostics, [&](const Diagnostic& item) { return !code || item.code == *code; });
    if (found == progress.diagnostics.end()) { throw std::runtime_error("Unexpected send failure: " + progress.diagnostics.front().message); }
    const auto call = std::ranges::find(progress.nodes, node, &RunNodeProgress::node);
    check(call != progress.nodes.end() && call->attempts.size() <= 1, "Failed send automatically retried.");
    if (call->invocation) {
        const auto result = take(run.lookup(*call->invocation));
        const auto* receipt = result ? result->output(key<OutputId>("receipt")) : nullptr;
        check(!receipt || !std::holds_alternative<DataValue>(receipt->content), "Failed call published a successful receipt.");
    }
    return *found;
}

void no_waiting_client(const Listener& listener)
{
    fd_set ready;
    FD_ZERO(&ready);
    FD_SET(listener.socket.value, &ready);
    const timeval now{};
    check(select(0, &ready, nullptr, nullptr, &now) == 0, "A send unexpectedly opened a TCP connection.");
}

Node formatter(std::string_view content, fmt::Terminator ending = fmt::Terminator::None)
{
    const fmt::Configuration config{{fmt::Row{{std::string(content)}, ending}}};
    return {fresh<NodeId>(), "Format", ToolConfiguration{key<ToolTypeId>(fmt::tool_id), fmt::version},
        {{key<ParameterId>("settings"), {take(fmt::encode(config))}}}};
}

void raw_network()
{
    Listener listener;
    const auto device = listener.resource("visionpro.tcp");
    auto settings = sd::default_configuration();
    const auto formatted = formatter("中文\\path\0NG"s, fmt::Terminator::CRLF);
    const std::string body = "中文\\path\0NG\r\n"s;
    auto raw = simple("send.raw", sender(settings, {text("")}));
    auto& sink = raw.nodes.front();
    sink.bindings.back().sources = {OutputReference{raw.id, formatted.id, key<OutputId>("text"), {}}};
    use_device(sink, device);
    const auto raw_id = sink.id;
    raw.nodes.push_back(formatted);
    raw.entries = {formatted.id};
    raw.control_links = {{fresh<ControlLinkId>(), formatted.id, {}, raw_id}};

    settings.string_hex = true;
    auto hex = simple("send.hex", sender(settings, {text("")}));
    const auto input_id = key<InputId>("message");
    hex.interface.inputs = {{input_id, "Hex", DataType::string()}};
    hex.nodes.front().bindings.back().sources = {ScopedInputReference{hex.id, {}, input_id, {}}};
    use_device(hex.nodes.front(), device);

    Solution model{fresh<SolutionId>(), "TCP", 1, 1, {raw, hex}, {device}};
    DeviceMigrationReport report;
    migrate_device_sends(model,report);
    check(report.applied.size()==1 && report.conflicts.size()==1 &&
        !std::get<ToolConfiguration>(model.workflows[1].nodes.front().configuration).send_definition,
        "Hex conversion was silently replaced by plain text.");
    no_waiting_client(listener);
    model.workflows.pop_back();
    auto session=std::make_unique<Fixture>(model);

    const auto sent = success(session->run(raw), raw_id);
    counts(sent, 1, 0);
    check(*receipt_field(sent, "payload").optional_value()->as_binary() == bytes(body), "Receipt lost raw UTF-8, NUL or CRLF.");
    check(*receipt_field(sent, "bytes_sent").optional_value()->as_int64() == static_cast<std::int64_t>(body.size()),
        "Wrong UTF-8 byte count.");
    const auto peer = listener.accept_client();
    Bytes actual(body.size());
    receive(peer, actual);
    check(actual == bytes(body), "Formatted text arrived with a header, escaping or altered characters.");

    session.reset();
    char trailing;
    check(recv(peer.value, &trailing, 1, 0) == 0, "Extra bytes reached the peer after invalid hex.");
    no_waiting_client(listener);
}

void unnamed_device_requires_definition()
{
    auto settings = sd::default_configuration();
    const auto rejected = [&](DataValue value) {
        const std::array input{FixedToolInput{settings.rows.front().id, DataValue::some(std::move(value))}};
        const auto result = sd::prepare_send(settings, input);
        const auto* issue = std::get_if<Diagnostic>(&result);
        check(issue && issue->code == ErrorCode::InvalidResource, "Device output accepted a missing send definition.");
    };
    rejected(string("message"));
    settings.device_mode = sd::DeviceMode::ModbusSingleRegister;
    settings.rows.front().type = DataType::integer();
    rejected(DataValue::integer(42));
}

void text_processing()
{
    sd::Configuration decimal_format;
    decimal_format.destination = sd::Destination::GlobalVariables;
    decimal_format.rows = {{key<InputId>("decimal"), DataType::real()}};
    auto& number = decimal_format.rows.front();
    number.processing = sd::Processing::ToString;
    number.precision = 4096;
    const std::array input{FixedToolInput{number.id, DataValue::some(take(DataValue::real(1.5)))}};
    const auto prepared = take(sd::prepare_send(decimal_format, input));
    check(*prepared.variables.front()->as_string() == "1.5" + std::string(4095, '0'), "Send precision 4096 was truncated.");
    ++number.precision;
    check(std::holds_alternative<Diagnostic>(sd::prepare_send(decimal_format, input)), "Send precision exceeded 4096.");

    const auto joined = fresh<VariableId>(), decimal = fresh<VariableId>(), part = fresh<VariableId>();
    sd::Configuration settings;
    settings.destination = sd::Destination::GlobalVariables;
    settings.rows = {{key<InputId>("data.list"), DataType::list(DataType::integer())},
        {key<InputId>("data.real"), DataType::real()}, {key<InputId>("data.text")}};
    settings.rows[0].processing = sd::Processing::ToString;
    settings.rows[0].separator = "|";
    settings.rows[1].processing = sd::Processing::ToString;
    settings.rows[2].processing = sd::Processing::Substring;
    settings.rows[2].start = 1;
    settings.rows[2].end = sd::SliceEnd::Marker;
    settings.rows[2].marker = "!";
    const auto list = take(ConfigValue::list(DataType::integer(), {ConfigValue::integer(9007199254740993), ConfigValue::integer(-1)}));
    const auto flow = simple("send.text", sender(settings, {list, take(ConfigValue::real(1.5)), text("甲😀乙!尾")}, {joined, decimal, part}));
    Fixture fixture({fresh<SolutionId>(), "Text processing", 1, 1, {flow}, {},
        {{joined, "Joined", DataType::string(), text("")}, {decimal, "Decimal", DataType::string(), text("")},
         {part, "Part", DataType::string(), text("")}}});
    counts(success(fixture.run(flow), flow.nodes.front().id), 3, 0);
    const auto data = take(fixture.session->shared_preview());
    check(take(data->read(joined)).current_value == string("9007199254740993|-1"), "Integer list lost precision or separator.");
    check(take(data->read(decimal)).current_value == string("1.500"), "Float conversion lost fixed precision.");
    check(take(data->read(part)).current_value == string("😀乙"), "Substring split Unicode or retained the end marker.");
}

void named_copy_and_packages(const std::filesystem::path& directory, const Solution& saved, const ToolRegistry& registry,
    const SolutionDocument& document, Listener& tcp, Listener& plc)
{
    const auto& definition = saved.send_definitions[0];
    auto flow = saved.workflows[1];
    flow.nodes.front().bindings.front().sources = {ConfigValue::integer(1)};
    const std::array selection{flow.nodes.front().id};
    const auto copied = take(clone_subgraph(flow, selection, ExternalReferencePolicy::Preserve));
    check(std::get<ToolConfiguration>(copied.nodes.front().configuration).send_definition == definition.id &&
        copied.report.preserved_references.size() == 1 && copied.report.preserved_references.front().owner == selection.front() &&
        std::get<SendDefinitionId>(copied.report.preserved_references.front().reference) == definition.id,
        "An in-solution copy must retain and report its solution-owned send definition.");
    const auto rejected = clone_subgraph(flow, selection, ExternalReferencePolicy::Reject);
    const auto* refused = std::get_if<Diagnostic>(&rejected);
    check(refused && refused->code == ErrorCode::ExternalReference && refused->location.node == selection.front() &&
        refused->message.find(definition.id.to_string()) != std::string::npos,
        "A strict copy silently accepted an external send definition.");
    const auto whole = take(clone_solution(saved, ExternalReferencePolicy::Reject));
    const auto new_id = whole.identities.send_definitions.at(definition.id);
    check(new_id != definition.id && whole.report.preserved_references.empty() &&
        whole.solution.send_definitions[0].device == whole.identities.resources.at(definition.device) &&
        whole.solution.send_definitions[1].address == saved.send_definitions[1].address &&
        std::get<ToolConfiguration>(whole.solution.workflows[0].nodes[0].configuration).send_definition == new_id &&
        std::get<ToolConfiguration>(whole.solution.workflows[1].nodes[0].configuration).send_definition == new_id,
        "A copied solution must remap owned definitions and continue sharing them between nodes.");

    const auto bundle = directory/"flow";
    take(export_subgraph_package(bundle, saved, flow.id, {}, registry, &document));
    Solution host{fresh<SolutionId>(), "Host", 1, 1, {}, {saved.resources[0]}};
    auto other = definition;
    other.id = fresh<SendDefinitionId>();
    host.send_definitions = {other};
    const auto expect_missing = [&](const Solution& draft) {
        const auto result = import_subgraph_package(bundle, draft, {}, {}, registry);
        const auto* d = std::get_if<Diagnostic>(&result);
        check(d && d->code == ErrorCode::MissingCapability && d->location.resource == definition.device,
            "Import accepted or failed to locate a missing or incompatible external send dependency.");
    };
    expect_missing(host); // Identical name, device and format, different stable identity.
    host.send_definitions = {definition};
    auto changed = host; changed.send_definitions.front().pattern = "Other {part:int}"; expect_missing(changed);
    changed = host; changed.resources.clear(); expect_missing(changed);
    host.send_definitions.front().name = "Local display name";
    const auto imported = take(import_subgraph_package(bundle, host, {}, {}, registry));
    const auto& imported_flow = imported.solution.workflows.front();
    check(imported.workflow == imported_flow.id && imported.workflow != flow.id && imported.solution.resources.size() == 1 &&
        imported.solution.send_definitions.size() == 1 && imported.solution.send_definitions[0].name == "Local display name" &&
        std::get<ToolConfiguration>(imported_flow.nodes[0].configuration).send_definition == definition.id,
        "Import replaced host-owned configuration or changed the node's send definition.");
    const auto plc_bundle = directory/"plc";
    take(export_subgraph_package(plc_bundle, saved, saved.workflows[2].id, {}, registry, &document));
    auto plc_host = host; plc_host.resources = {saved.resources[1]}; plc_host.send_definitions = {saved.send_definitions[1]};
    const auto plc_copy = take(import_subgraph_package(plc_bundle, plc_host, {}, {}, registry));
    check(plc_copy.solution.send_definitions[0].address == saved.send_definitions[1].address,
        "The PLC address identity changed during package import.");
    plc_host.send_definitions[0].address = fresh<PlcAddressId>();
    const auto rejected_address = import_subgraph_package(plc_bundle, plc_host, {}, {}, registry);
    check(std::holds_alternative<Diagnostic>(rejected_address) && std::get<Diagnostic>(rejected_address).code == ErrorCode::MissingCapability,
        "Package import accepted a different FC06 address for the same named definition.");
    no_waiting_client(tcp); no_waiting_client(plc);
    Fixture runtime(imported.solution, std::make_shared<SolutionDevices>());
    const auto call = runtime.run(imported_flow, {{key<InputId>("part"), DataValue::integer(88)}});
    (void)success(call, imported_flow.nodes[0].id);
    auto peer = tcp.accept_client(); Bytes record(7); receive(peer, record);
    check(record == bytes("OK,88\r\n"), "The imported node did not send the expected bytes using the host definition.");
    take(runtime.session->close());
    char extra; check(recv(peer.value, &extra, 1, 0) == 0, "The imported node sent extra bytes.");
}

void invalid_named_send_encoding(Solution draft, const ToolRegistry& registry)
{
    const auto part = key<InputId>("part");
    const auto parameter = key<ParameterId>("send_pattern");
    const auto payload = DataValue::binary({0, 128, 255});
    const auto valid = take(parse_send_pattern("结果,{part:bytes}", false));
    const auto rendered = take(render_send_pattern(valid, [&](const InputId& id) { return id == part ? &payload : nullptr; }));
    check(rendered == "结果,"s + std::string("\0\x80\xff", 3), "Valid UTF-8 text must still allow arbitrary binary field data.");

    auto& flow = draft.workflows.front();
    auto& consumer = flow.nodes.front();
    auto& sibling = flow.nodes.back();
    take(validate_edited_binding(draft, flow, consumer, part, registry.descriptors()));
    auto broken = draft.send_definitions.front();
    broken.id = fresh<SendDefinitionId>();
    broken.pattern += static_cast<char>(0xff);
    draft.send_definitions.push_back(broken);
    std::get<ToolConfiguration>(sibling.configuration).send_definition = broken.id;
    take(validate_edited_binding(draft, flow, consumer, part, registry.descriptors()));

    const auto encoding_error = [](const auto& result) {
        const auto* diagnostic = std::get_if<Diagnostic>(&result);
        check(diagnostic && diagnostic->code == ErrorCode::InvalidUtf8 && is_valid_diagnostic(*diagnostic),
            "Invalid template bytes must return a well-formed UTF-8 diagnostic.");
        return diagnostic->location;
    };
    encoding_error(parse_send_pattern(broken.pattern, false));
    const auto definition = encoding_error(validate_send_definitions(draft));
    check(definition.solution == draft.id && definition.resource == broken.device && definition.parameter == parameter,
        "The invalid definition must identify the solution, device and template parameter.");
    const auto full = encoding_error(validate_solution(draft, registry.descriptors()));
    check(full.workflow == flow.id && full.node == sibling.id && full.parameter == parameter,
        "Full validation must reject and locate the node using the invalid template.");
    std::get<ToolConfiguration>(consumer.configuration).send_definition = broken.id;
    const auto edited = encoding_error(validate_edited_binding(draft, flow, consumer, part, registry.descriptors()));
    check(edited.node == consumer.id && edited.parameter == parameter, "The edited node must diagnose its own invalid template.");
    consumer.bindings.push_back({key<ParameterId>("send_timeout_ms"), {ConfigValue::integer(250)}});
    encoding_error(project_named_send(consumer, draft));
    check(consumer.bindings.size() == 2 && consumer.resources.empty() &&
        std::get<ConfigValue>(consumer.bindings.back().sources.front()) == ConfigValue::integer(250),
        "Failed projection must preserve the editable node's bindings and resources.");
}

void shared_named_send_snapshots()
{
    Listener tcp,plc;
    auto target=tcp.resource("visionpro.tcp"),control=plc.resource("visionpro.modbus.tcp");
    const auto write_id=fresh<PlcAddressId>();
    std::get<DeviceResource>(control.location).configuration=take(communication_config("127.0.0.1",ntohs(plc.address.sin_port),7,CommunicationSettings{},
        std::vector<PlcAddressItem>{{write_id,"确认",PlcFunction::WriteSingle,420}}));
    const auto shared=fresh<SendDefinitionId>(), reg=fresh<SendDefinitionId>();
    const auto part=key<InputId>("part");
    const auto named=[&](std::string_view name,SendDefinitionId definition){
        auto f=simple(name,Node{fresh<NodeId>(),"按定义发送",ToolConfiguration{key<ToolTypeId>(sd::tool_id),1,{},definition}});
        f.interface.inputs={{part,"工件号",DataType::integer(),true}};
        f.nodes[0].bindings={{part,{ScopedInputReference{f.id,{},part,{}}},BindingCardinality::SingleSource,ConversionKind::WrapOptional}};
        return f;
    };
    auto a=named("line.a",shared),b=named("line.b",shared),write=named("line.ack",reg);
    auto direct=simple("direct",sender(sd::default_configuration(),{text("RAW\r\n")}));
    use_device(direct.nodes.front(),target);
    // A real FC06 exchange before A's named node lets the peer pause an already admitted run.
    auto wait=sd::default_configuration();wait.device_mode=sd::DeviceMode::ModbusSingleRegister;
    wait.rows.front().type=DataType::integer();wait.register_address=9;wait.timeout_ms=5000;
    auto gate=sender(wait,{ConfigValue::integer(1)});use_device(gate,control);
    a.entries={gate.id};a.control_links={{fresh<ControlLinkId>(),gate.id,{},a.nodes.front().id}};a.nodes.push_back(gate);
    Solution sol{fresh<SolutionId>(),"命名发送",1,1,{a,b,write,direct},{target,control}};
    sol.send_definitions={{shared,"结果",target.id,R"(OK,{part:int}\r\n)"},{reg,"确认",control.id,"{part:int}",write_id}};
    DeviceMigrationReport migration;
    migrate_plc_devices(sol,migration);migrate_device_sends(sol,migration);
    check(migration.conflicts.empty() && sol.send_definitions.size()==4,"Direct device senders were not migrated.");
    struct Package {
        std::filesystem::path path;
        ~Package() {
            std::error_code ec;
            for (auto name : {"flow", "plc"}) {
                std::filesystem::remove(path/name/subgraph_manifest_name, ec); std::filesystem::remove(path/name, ec);
            }
            std::filesystem::remove(path/"solution.json",ec);std::filesystem::remove(path,ec);
        }
    } package{std::filesystem::temp_directory_path()/("visionpro-named-send-"+sol.id.to_string())};
    check(std::filesystem::create_directory(package.path),"Cannot create isolated named-send fixture.");
    take(write_new_solution(package.path,sol));
    const auto definitions=take(ToolRegistry::create(std::array{sd::registration(),fmt::registration(),branch::registration()}));
    const auto doc=take(load_solution(package.path,definitions));
    check(doc.can_save() && doc.diagnostics().empty(),"Reopening the named-send configuration needs repair.");
    auto& saved=doc.solution();
    invalid_named_send_encoding(saved, definitions);
    {
        auto draft = saved;
        auto& flow = draft.workflows.front();
        auto& consumer = flow.nodes.front();
        // An unfinished sibling must not prevent editing a valid named input.
        std::get<ToolConfiguration>(flow.nodes.back().configuration).send_definition = fresh<SendDefinitionId>();
        take(validate_edited_binding(draft, flow, consumer, part, definitions.descriptors()));
        check(consumer.resources.empty() && consumer.bindings.size() == 1,
            "Binding validation leaked projected parameters into the editable node.");
        std::get<ToolConfiguration>(consumer.configuration).send_definition = fresh<SendDefinitionId>();
        const auto invalid = validate_edited_binding(draft, flow, consumer, part, definitions.descriptors());
        check(std::holds_alternative<Diagnostic>(invalid) && std::get<Diagnostic>(invalid).code == ErrorCode::InvalidResource,
            "The edited node must diagnose its own missing send definition.");
    }
    check(saved.send_definitions.size()==4 && saved.send_definitions[0].id==shared && saved.send_definitions[0].device==target.id &&
        saved.send_definitions[0].pattern==sol.send_definitions[0].pattern && saved.send_definitions[1].address==write_id &&
        std::get<ToolConfiguration>(saved.workflows[0].nodes[0].configuration).send_definition==shared &&
        std::get<ToolConfiguration>(saved.workflows[1].nodes[0].configuration).send_definition==shared &&
        saved.workflows[0].nodes[0].bindings.size()==1 && std::get<InputId>(saved.workflows[0].nodes[0].bindings[0].target)==part &&
        std::get<ToolConfiguration>(saved.workflows[3].nodes[0].configuration).send_definition,
        "Saving lost a migrated definition or its input binding.");
    named_copy_and_packages(package.path, saved, definitions, doc, tcp, plc);
    auto devices=std::make_shared<SolutionDevices>();
    auto suite=std::make_unique<Fixture>(saved,devices);
    const auto read_text=[&](const Socket& peer,std::string_view wanted){
        Bytes actual(wanted.size());receive(peer,actual);
        check(actual==bytes(wanted),"Wire bytes differ from the chosen send definition or its terminator appeared twice.");
    };
    const auto launch=[&](const Workflow& f,int value) {
        auto req=take(RunRequest::create(suite->snapshot,WorkflowTarget{f.id},{{part,DataValue::integer(value)}},
            {TriggerKind::Manual,key<SchemaId>("named.send.test")}));
        auto result=suite->session->submit(req);
        if (const auto* bad=std::get_if<RunRejected>(&result)) {throw std::runtime_error(bad->diagnostic.message);}
        return std::get<RunHandle>(std::move(result));
    };
    const auto complete=[&](const RunHandle& h,NodeId n){
        check(take(h.wait(RunWaitTarget::Quiescence,std::chrono::steady_clock::now()+5s)).outcome==RunWaitOutcome::Satisfied,
            "Named sender did not complete.");
        (void)success(h,n);
    };
    const auto next_fc06=[&](const Socket& peer,unsigned address,unsigned value){
        std::array<std::uint8_t,12> req{};receive(peer,req);
        check(req[2]==0 && req[3]==0 && req[4]==0 && req[5]==6 && req[6]==7 && req[7]==6 &&
            (unsigned(req[8])*256+req[9])==address && (unsigned(req[10])*256+req[11])==value,
            "FC06 register, value, unit or length did not match the named configuration.");
        return req;
    };
    const auto acknowledge=[](const Socket& peer,const std::array<std::uint8_t,12>& req) {
        check(::send(peer.value,reinterpret_cast<const char*>(req.data()),static_cast<int>(req.size()),0)==12,"No FC06 confirmation.");
    };
    auto first=launch(b,101);auto peer=tcp.accept_client();read_text(peer,"OK,101\r\n");complete(first,b.nodes[0].id);
    auto prior=launch(a,102);auto plc_peer=plc.accept_client();auto waiting=next_fc06(plc_peer,9,1);
    const auto old_capture=suite->snapshot.identity();
    sol.send_definitions.front().pattern=R"(NEW,{part:int}\r\n)";++sol.revision;
    suite->snapshot=take(suite->session->publish(suite->snapshot,sol,take(FileResourceProvider::create(sol,{}, {}, {}, devices))));
    auto next=launch(b,103);read_text(peer,"NEW,103\r\n");complete(next,b.nodes[0].id);
    acknowledge(plc_peer,waiting);read_text(peer,"OK,102\r\n");complete(prior,a.nodes[0].id);
    check(prior.identity().snapshot==old_capture && next.identity().snapshot!=old_capture,"Send runs did not retain distinct configuration snapshots.");
    auto current=launch(a,104);acknowledge(plc_peer,next_fc06(plc_peer,9,1));read_text(peer,"NEW,104\r\n");complete(current,a.nodes[0].id);
    auto fc=launch(write,65534);acknowledge(plc_peer,next_fc06(plc_peer,420,65534));complete(fc,write.nodes[0].id);
    counts(success(suite->run(direct),direct.nodes[0].id),1,0);read_text(peer,"RAW\r\n");
    const auto gauge_id=fresh<SendDefinitionId>();
    auto gauge=named("gauge",gauge_id);
    gauge.interface.inputs.clear();
    gauge.nodes.front().bindings={{part,{take(ConfigValue::real(12.375))},BindingCardinality::SingleSource,ConversionKind::WrapOptional}};
    sol.send_definitions.push_back({gauge_id,"按精度发送",target.id,"MEAS,{part:fixed2}"});
    sol.workflows.push_back(gauge);
    ++sol.revision;
    suite->snapshot=take(suite->session->publish(suite->snapshot,sol,take(FileResourceProvider::create(sol,{}, {}, {}, devices))));
    counts(success(suite->run(gauge),gauge.nodes[0].id),1,0);read_text(peer,"MEAS,12.38");
    // Closing the shared connection exposes a trailing CRLF or unintended second send.
    take(suite->session->close());
    char trailing;check(recv(peer.value,&trailing,1,0)==0 && recv(plc_peer.value,&trailing,1,0)==0,"Extra bytes after named/legacy sends.");
    no_waiting_client(tcp);no_waiting_client(plc);
}

void shared_writes()
{
    const auto real = DataType::real(), integer = DataType::integer(), str = DataType::string();
    const auto xid = fresh<VariableId>(), yid = fresh<VariableId>(), okid = fresh<VariableId>();
    const auto first = fresh<QueueId>(), second = fresh<QueueId>();
    const auto x = key<FieldId>("x"), y = key<FieldId>("y"), ok = key<FieldId>("ok");
    const auto schema = take(DataType::record(key<SchemaId>("send.measurement"), 1, {{x, real}, {y, integer}, {ok, str}}));
    sd::Configuration settings;
    settings.destination = sd::Destination::Queue;
    settings.queue_schema = schema;
    settings.rows = {{key<InputId>("data.a"), real, x}, {key<InputId>("data.b"), integer, y}, {key<InputId>("data.c"), str, ok}};
    const std::vector<BindingSource> values{take(ConfigValue::real(2.25)), ConfigValue::integer(0), text("")};
    auto fields = simple("send.fields", sender(settings, values, {first, second}));
    const auto expected = take(DataValue::record(schema, {{x, take(DataValue::real(2.25))}, {y, DataValue::integer(0)}, {ok, string("")}}));

    auto absent = values;
    absent[2] = ConfigValue::none(str);
    settings.rows[2].optional = true;
    settings.ignore_invalid = true;
    auto skipped_queue = simple("send.skipped_queue", sender(settings, absent, {first, second}));

    settings.whole_record = true;
    settings.rows = {{key<InputId>("data.record"), schema}};
    settings.explicit_correlation = true;
    const auto record = take(ConfigValue::record(schema, {{x, take(ConfigValue::real(2.25))}, {y, ConfigValue::integer(0)}, {ok, text("")}}));
    auto whole = simple("send.whole", sender(settings, {record}, {second}));
    whole.nodes.front().bindings.push_back({key<InputId>("correlation"), {text("workpiece-2")}});

    settings = {};
    settings.destination = sd::Destination::GlobalVariables;
    settings.rows = {{key<InputId>("data.x"), real}, {key<InputId>("data.y"), integer}, {key<InputId>("data.ok"), str}};
    const std::vector<SharedTargetId> targets{xid, yid, okid};
    auto globals = simple("send.globals", sender(settings, values, targets));
    settings.rows[2].optional = true;
    auto invalid = simple("send.invalid", sender(settings, absent, targets));
    settings.ignore_invalid = true;
    auto partial = simple("send.some_values", sender(settings, absent, targets));

    Solution model{fresh<SolutionId>(), "Shared", 1, 1, {fields, whole, skipped_queue, globals, invalid, partial}, {},
        {{xid, "X", real, take(ConfigValue::real(-1))}, {yid, "Y", integer, ConfigValue::integer(100)}, {okid, "OK", str, text("initial")}},
        {{first, "First", schema, 3, QueueOverflowPolicy::Reject,
              {EmptyQueuePolicy::Fail, 1, QueueConsumerPolicy::CompetingConsumers, QueueBatchPolicy::RequireExact}},
         {second, "Second", schema, 2, QueueOverflowPolicy::Reject,
              {EmptyQueuePolicy::Fail, 1, QueueConsumerPolicy::CompetingConsumers, QueueBatchPolicy::RequireExact}}}};
    Fixture fixture(model);
    const auto data = take(fixture.session->shared_preview());

    counts(success(fixture.run(skipped_queue), skipped_queue.nodes.front().id), 0, 2);
    check(take(data->preview(first)).enqueued == 0 && take(data->preview(second)).enqueued == 0,
        "A missing required record field must skip all queues.");
    const auto delivered = success(fixture.run(fields), fields.nodes.front().id);
    counts(delivered, 2, 0);
    check(!receipt_field(delivered, "bytes_sent").optional_value() && !receipt_field(delivered, "payload").optional_value(),
        "Queue receipts cannot claim network bytes.");
    const auto left = take(data->preview(first)), right = take(data->preview(second));
    check(left.messages.size() == 1 && right.messages.size() == 1 && left.messages[0].payload == expected &&
        right.messages[0].payload == expected && left.messages[0].correlation == right.messages[0].correlation,
        "A fan-out must enqueue one complete typed record per queue with the same correlation.");
    counts(success(fixture.run(whole), whole.nodes.front().id), 1, 0);
    const auto again = take(data->preview(second));
    check(again.messages.size() == 2 && again.messages[1].payload == expected && again.messages[1].correlation.key() == "workpiece-2",
        "Whole-record subscription lost its payload or explicit correlation key.");
    const auto failed_fanout = failure(fixture.run(fields), fields.nodes.front().id);
    check(take(data->preview(first)).enqueued == 2 && take(data->preview(second)).enqueued == 2 &&
        failed_fanout.message.find("First") != std::string::npos && failed_fanout.message.find("Second") != std::string::npos,
        "Partial fan-out must retain prior delivery and identify both queues.");

    failure(fixture.run(invalid), invalid.nodes.front().id, ErrorCode::InputUnavailable);
    for (auto id : {xid, yid, okid}) { check(take(data->read(id)).revision == 0, "A strict invalid row caused a partial write."); }
    const auto updated = success(fixture.run(globals), globals.nodes.front().id);
    counts(updated, 3, 0);
    const std::array ids{xid, yid, okid};
    const auto entries = take(data->read_many(ids));
    check(entries[0].current_value == *expected.field(x) && entries[1].current_value == *expected.field(y) &&
        entries[2].current_value == *expected.field(ok), "Mixed batch damaged actual zero, empty string or real value.");
    for (const auto& entry : entries) {
        check(entry.revision == 1 && std::get<SessionInvocationKey>(entry.update_origin).key == updated.data().identity.invocation,
            "The batch must write each variable exactly once under this invocation's identity.");
    }
    counts(success(fixture.run(partial), partial.nodes.front().id), 2, 1);
    const auto after = take(data->read_many(ids));
    check(after[0].revision == 2 && after[1].revision == 2 && after[2].revision == 1, "Ignored None wrote the skipped variable.");
}

void migrated_register()
{
    Listener listener;
    auto device = listener.resource("visionpro.modbus.tcp");
    auto settings = sd::default_configuration();
    settings.device_mode = sd::DeviceMode::ModbusSingleRegister;
    settings.register_address = 21;
    settings.rows.front().type = DataType::integer();
    auto send = simple("plc.selected", sender(settings, {ConfigValue::integer(76)}));
    auto tcp = simple("tcp.unbound", sender(sd::default_configuration(), {text("packet")}));
    Solution unbound{fresh<SolutionId>(), "Unbound", 1, 1, {send, tcp}};
    DeviceMigrationReport missing_device;
    migrate_plc_devices(unbound, missing_device);
    check(missing_device.applied.empty() && missing_device.conflicts.size() == 1 && !missing_device.conflicts.front().device &&
        missing_device.conflicts.front().source.find(send.nodes.front().id.to_string()) != std::string::npos,
        "The report failed to distinguish an unbound PLC sender from raw TCP.");
    use_device(send.nodes.front(), device);
    Solution model{fresh<SolutionId>(), "Migrated PLC", 1, 1, {send}, {device}};
    DeviceMigrationReport report;
    migrate_plc_devices(model, report);
    check(report.applied.size() == 1 && report.conflicts.empty(), "The formal send node was not migrated.");
    const auto selected = take(plc_node_address(model.workflows.front().nodes.front()));
    auto endpoint = take(communication_endpoint(model.resources.front()));
    check(selected && endpoint.settings && endpoint.addresses && endpoint.addresses->size() == 1 &&
        endpoint.addresses->front().id == *selected && endpoint.addresses->front().address == 21 &&
        endpoint.addresses->front().function == PlcFunction::WriteSingle && !endpoint.addresses->front().response_timeout_ms,
        "Migration changed the connection or deadline policy, or selected the wrong register.");
    DeviceMigrationReport repeat;
    migrate_plc_devices(model, repeat);
    check(repeat.applied.empty() && repeat.conflicts.empty(), "Running migration again must preserve IDs.");
    migrate_device_sends(model,repeat);
    check(repeat.conflicts.empty() && model.send_definitions.size()==1,"Could not bind the migrated register.");
    auto& config = std::get<DeviceResource>(model.resources.front().location).configuration;
    endpoint.addresses->front().address = 423;
    config = take(communication_config(endpoint.host, endpoint.port, endpoint.unit, endpoint.settings, endpoint.addresses));
    {
        Fixture fixture(model);
        auto updated = std::async(std::launch::async, [&] { return fixture.run(model.workflows.front()); });
        const auto peer = listener.accept_client();
        std::array<std::uint8_t, 12> bytes;
        receive(peer, bytes);
        check(bytes[6] == 255 && bytes[7] == 6 && bytes[8] == 1 && bytes[9] == 167 && bytes[10] == 0 && bytes[11] == 76,
            "The migrated sender fell back to its legacy numeric address.");
        check(::send(peer.value, reinterpret_cast<const char*>(bytes.data()), static_cast<int>(bytes.size()), 0) == 12, "FC06 echo failed.");
        const auto call = success(updated.get(), send.nodes.front().id);
        const auto& items = *receipt_field(call, "items").elements();
        check(items.size() == 1 && items.front().field(key<FieldId>("summary"))->as_string()->find("423") != std::string::npos,
            "FC06 receipt omitted the actual address.");
    }
    endpoint.addresses->clear();
    config = take(communication_config(endpoint.host, endpoint.port, endpoint.unit, endpoint.settings, endpoint.addresses));
    check(std::holds_alternative<Diagnostic>(validate_send_addresses(model)),"Missing write address was accepted.");
    no_waiting_client(listener);
}

void register_and_failures()
{
    Listener listener, refused(false);
    auto plc = listener.resource("visionpro.modbus.tcp",CommunicationSettings{true,false});
    auto settings = sd::default_configuration();
    settings.device_mode = sd::DeviceMode::ModbusSingleRegister;
    settings.rows.front().type = DataType::integer();
    settings.register_address = 16;
    auto write = simple("send.plc", sender(settings, {ConfigValue::integer(0)}));
    const auto port = key<InputId>("value");
    write.interface.inputs = {{port, "Value", DataType::integer()}};
    write.nodes.front().bindings.back().sources = {ScopedInputReference{write.id, {}, port, {}}};
    use_device(write.nodes.front(), plc);
    const auto id = write.nodes.front().id;
    auto tcp = refused.resource("visionpro.tcp",CommunicationSettings{true,false});
    auto refused_settings = sd::default_configuration();
    refused_settings.timeout_ms = 4000;
    auto refused_flow = simple("send.refused", sender(refused_settings, {text("try")}));
    use_device(refused_flow.nodes.front(), tcp);
    Solution model{fresh<SolutionId>(), "Protocol", 1, 1, {write, refused_flow}, {plc, tcp}};
    DeviceMigrationReport migration;
    migrate_plc_devices(model,migration);migrate_device_sends(model,migration);
    check(migration.conflicts.empty(),"PLC/TCP output could not be migrated.");
    auto devices=std::make_shared<SolutionDevices>();
    Fixture fixture(model,devices);
    const auto run = [&](std::int64_t value) { return fixture.run(write, {{port, DataValue::integer(value)}}); };
    failure(run(65536), id);
    auto accepted = std::async(std::launch::async, [&] { return run(65535); });
    {
        const auto peer = listener.accept_client();
        std::array<std::uint8_t, 12> request;
        receive(peer, request);
        check(request[2] == 0 && request[3] == 0 && request[4] == 0 && request[5] == 6 && request[6] == 255 &&
            request[7] == 6 && request[8] == 0 && request[9] == 16 && request[10] == 255 && request[11] == 255,
            "Unexpected Modbus single holding-register write.");
        check(send(peer.value, reinterpret_cast<const char*>(request.data()), static_cast<int>(request.size()), 0) ==
            static_cast<int>(request.size()), "FC06 simulator could not confirm the write.");
        const auto result = success(accepted.get(), id);
        counts(result, 1, 0);
        check(!receipt_field(result, "payload").optional_value(), "FC06 receipt fabricated a TCP payload.");
        accepted = std::async(std::launch::async, [&] { return run(0); });
        receive(peer, request);
        check(request[7] == 6 && request[10] == 0 && request[11] == 0, "FC06 zero value or transaction order changed.");
        // Closing after receiving the entire FC06 request deterministically drops the confirmation.
    }
    const auto unconfirmed = failure(accepted.get(), id, ErrorCode::ExternalEffectUnknown);
    check(unconfirmed.external.has_value(), "An unknown Modbus write lost its cause.");
    no_waiting_client(listener);
    (void)failure(fixture.run(refused_flow), refused_flow.nodes.front().id,ErrorCode::InputUnavailable);
    const auto refused_device=devices->status(tcp);
    // The managed connection attempt has its own one-second deadline. Windows can report
    // the loopback refusal before it expires or leave the connect pending for that entire second.
    check(refused_device.phase==DevicePhase::Offline && refused_device.error &&
        (refused_device.error->code==ErrorCode::SourceTimedOut ||
         (refused_device.error->external && refused_device.error->external->raw_code==WSAECONNREFUSED)),
        "The scheme's offline endpoint lost the reason its own connection attempt failed.");
}

Workflow branched(bool ignore, VariableId a, VariableId b)
{
    auto left = formatter("left"), right = formatter("right");
    const auto first = key<ControlOutputId>("first"), second = key<ControlOutputId>("second");
    const std::vector<branch::Route> routes{{first, "left", 0}, {second, "right", 1}};
    Node split{fresh<NodeId>(), "Branch", ToolConfiguration{key<ToolTypeId>(branch::tool_id), 1},
        {{key<InputId>("value"), {ConfigValue::integer(1)}},
         {key<ParameterId>("mode"), {branch::mode_value(branch::Mode::Bit)}},
         {key<ParameterId>("routes"), {take(branch::encode_routes(routes))}}}};
    const auto flow = fresh<WorkflowId>();
    sd::Configuration settings;
    settings.destination = sd::Destination::GlobalVariables;
    settings.ignore_invalid = ignore;
    settings.rows = {{key<InputId>("data.a")}, {key<InputId>("data.b")}};
    auto merge = sender(settings, {OutputReference{flow, left.id, key<OutputId>("text"), {}},
        OutputReference{flow, right.id, key<OutputId>("text"), {}}}, {a, b});
    const auto name = ignore ? "send.ignore" : "send.strict";
    return {flow, name, {key<SchemaId>(name), 1}, {split, left, right, merge},
        {{fresh<ControlLinkId>(), split.id, first, left.id}, {fresh<ControlLinkId>(), split.id, second, right.id},
         {fresh<ControlLinkId>(), left.id, {}, merge.id}, {fresh<ControlLinkId>(), right.id, {}, merge.id}}, {}, {split.id}};
}

void binding_failures()
{
    const auto a = fresh<VariableId>(), b = fresh<VariableId>();
    const auto strict = branched(false, a, b), ignore = branched(true, a, b);
    sd::Configuration settings;
    settings.destination = sd::Destination::GlobalVariables;
    settings.ignore_invalid = true;
    settings.rows = {{key<InputId>("data.value")}};
    auto index = simple("send.index", sender(settings, {text("")}, {a}));
    const auto list = key<InputId>("list");
    index.interface.inputs = {{list, "Items", DataType::list(DataType::string())}};
    index.nodes.front().bindings.back().sources = {ScopedInputReference{index.id, {}, list, {ElementSelection{2}}}};

    auto upstream = simple("send.upstream_failure", sender(settings, {text("")}, {a}));
    // An unconfigured formatter fails at invocation. Its error route must not send stale text.
    Node producer{fresh<NodeId>(), "Format", ToolConfiguration{key<ToolTypeId>(fmt::tool_id), fmt::version}};
    producer.execution_policy.error_output = key<ControlOutputId>("error");
    upstream.interface.inputs = index.interface.inputs;
    upstream.nodes.front().bindings.back().sources = {OutputReference{upstream.id, producer.id, key<OutputId>("text"), {}}};
    upstream.entries = {producer.id};
    upstream.control_links = {{fresh<ControlLinkId>(), producer.id, producer.execution_policy.error_output, upstream.nodes.front().id}};
    upstream.nodes.push_back(producer);

    Fixture fixture({fresh<SolutionId>(), "Availability", 1, 1, {strict, ignore, index, upstream}, {},
        {{a, "A", DataType::string(), text("initial")}, {b, "B", DataType::string(), text("initial")}}});
    const auto shared = take(fixture.session->shared_preview());
    failure(fixture.run(strict), strict.nodes.back().id, ErrorCode::InputUnavailable);
    check(take(shared->read(a)).revision == 0 && take(shared->read(b)).revision == 0, "Strict branch absence caused a partial write.");
    counts(success(fixture.run(ignore), ignore.nodes.back().id), 1, 1);
    check(take(shared->read(a)).current_value == string("left") && take(shared->read(b)).revision == 0,
        "Ignoring the unselected branch failed to isolate the skipped row.");
    const std::vector<RunInput> empty{{list, take(DataValue::list(DataType::string(), {}))}};
    failure(fixture.run(index, empty), index.nodes.front().id, ErrorCode::IndexOutOfRange);
    failure(fixture.run(upstream, empty), upstream.nodes.front().id, ErrorCode::SourceFailed);
    check(take(shared->read(a)).revision == 1, "An actual binding error was converted to a global write.");
}
} // namespace

int main()
{
    try {
        WSADATA info{};
        check(WSAStartup(MAKEWORD(2, 2), &info) == 0, "Winsock initialization failed.");
        struct Cleanup { ~Cleanup() { WSACleanup(); } } cleanup;
        unnamed_device_requires_definition();
        text_processing();
        raw_network();
        shared_named_send_snapshots();
        shared_writes();
        register_and_failures();
        migrated_register();
        binding_failures();
        std::cout << "K1-K3 send preparation, loopback bytes, typed targets and failure semantics passed.\n";
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
