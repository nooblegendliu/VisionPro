#include "../infrastructure/communication_loopback.hpp"
#include "formatting.hpp"
#include "integer_branch.hpp"
#include "send_data.hpp"

#include <visionpro/core/shared_data.hpp>
#include <visionpro/infrastructure/file_resources.hpp>
#include <visionpro/workflow/workflow_session.hpp>

#include <algorithm>
#include <array>
#include <future>
#include <iostream>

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
    explicit Fixture(const Solution& model)
        : snapshot(take(session->activate(model, take(FileResourceProvider::create(model, {}))))) {}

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

Diagnostic failure(const RunHandle& run, NodeId node, std::optional<ErrorCode> code = {})
{
    const auto progress = take(run.inspect());
    check(progress.status == ExecutionStatus::Failed && !progress.diagnostics.empty(), "Expected a failed send workflow.");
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
    fmt::Rule literal{key<InputId>("literal")};
    literal.constant = text(content);
    const std::vector groups{fmt::Group{key<SchemaId>("group"), "Text", {literal}}};
    return {fresh<NodeId>(), "Format", ToolConfiguration{key<ToolTypeId>(fmt::tool_id), 1},
        {{key<ParameterId>("groups"), {take(fmt::encode_groups(groups))}},
         {key<ParameterId>("terminator"), {fmt::terminator_value(ending)}}}};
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
    const auto hex_id = hex.nodes.front().id;

    auto session = std::make_unique<Fixture>(Solution{fresh<SolutionId>(), "TCP", 1, 1, {raw, hex}, {device}});
    const auto hex_run = [&](std::string_view value) { return session->run(hex, {{input_id, string(value)}}); };
    failure(hex_run("ABC"), hex_id);
    const auto empty = success(hex_run(" \t"), hex_id);
    counts(empty, 0, 0);
    check(*receipt_field(empty, "bytes_sent").optional_value()->as_int64() == 0, "Empty payload must report zero network bytes.");
    no_waiting_client(listener);

    const auto sent = success(session->run(raw), raw_id);
    counts(sent, 1, 0);
    check(*receipt_field(sent, "payload").optional_value()->as_binary() == bytes(body), "Receipt lost raw UTF-8, NUL or CRLF.");
    check(*receipt_field(sent, "bytes_sent").optional_value()->as_int64() == static_cast<std::int64_t>(body.size()),
        "Wrong UTF-8 byte count.");
    const auto peer = listener.accept_client();
    Bytes actual(body.size());
    receive(peer, actual);
    check(actual == bytes(body), "Formatted text arrived with a header, escaping or altered characters.");

    const auto encoded = success(hex_run("4F\t4B 0d\r\n0A"), hex_id);
    counts(encoded, 1, 0);
    actual.resize(4);
    receive(peer, actual);
    check(actual == bytes("OK\r\n") && actual == *receipt_field(encoded, "payload").optional_value()->as_binary(),
        "Hex decoding changed the bytes delivered on the wire.");
    failure(hex_run("0x4F"), hex_id);
    session.reset();
    char trailing;
    check(recv(peer.value, &trailing, 1, 0) == 0, "Extra bytes reached the peer after invalid hex.");
    no_waiting_client(listener);
}

void text_processing()
{
    auto settings = sd::default_configuration();
    auto& row = settings.rows.front();
    const auto prepare = [&](DataValue value) {
        const std::array input{FixedToolInput{row.id, DataValue::some(std::move(value))}};
        return *take(sd::prepare_send(settings, input)).message->as_binary();
    };
    row.type = DataType::list(DataType::integer());
    row.processing = sd::Processing::ToString;
    row.separator = "|";
    const auto array = take(DataValue::list(DataType::integer(), {DataValue::integer(9007199254740993), DataValue::integer(-1)}));
    check(prepare(array) == bytes("9007199254740993|-1"), "Integer list lost precision or separator.");
    row.type = DataType::real();
    check(prepare(take(DataValue::real(1.5))) == bytes("1.500"), "Float conversion lost fixed precision.");
    row.type = DataType::string();
    row.processing = sd::Processing::Substring;
    row.start = 1;
    row.end = sd::SliceEnd::Marker;
    row.marker = "!";
    check(prepare(string("甲😀乙!尾")) == bytes("😀乙"), "Substring split Unicode or retained the end marker.");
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

void register_and_failures()
{
    Listener listener, refused(false);
    auto plc = listener.resource("visionpro.modbus.tcp");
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
    auto tcp = refused.resource("visionpro.tcp");
    auto refused_settings = sd::default_configuration();
    refused_settings.timeout_ms = 4000;
    auto refused_flow = simple("send.refused", sender(refused_settings, {text("try")}));
    use_device(refused_flow.nodes.front(), tcp);
    Fixture fixture({fresh<SolutionId>(), "Protocol", 1, 1, {write, refused_flow}, {plc, tcp}});
    const auto run = [&](std::int64_t value) { return fixture.run(write, {{port, DataValue::integer(value)}}); };
    failure(run(65536), id);
    no_waiting_client(listener);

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
    const auto rejection = failure(fixture.run(refused_flow), refused_flow.nodes.front().id);
    check(rejection.external && rejection.external->raw_code == WSAECONNREFUSED, "The send hid the actual Winsock refusal.");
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
    auto producer = formatter("");
    fmt::Rule dynamic{key<InputId>("value")};
    const std::vector groups{fmt::Group{key<SchemaId>("group"), "Text", {dynamic}}};
    producer.bindings = {{key<ParameterId>("groups"), {take(fmt::encode_groups(groups))}},
        {dynamic.id, {ScopedInputReference{upstream.id, {}, list, {ElementSelection{2}}}}, BindingCardinality::SingleSource,
            ConversionKind::WrapOptional, {{MissingReason::NotSelected}}}};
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
        text_processing();
        raw_network();
        shared_writes();
        register_and_failures();
        binding_failures();
        std::cout << "K1-K3 send preparation, loopback bytes, typed targets and failure semantics passed.\n";
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
