#include "run_summary.hpp"

#include <visionpro/core/id_factory.hpp>
#include <visionpro/core/runtime_id_factory.hpp>
#include <visionpro/core/schema_id_factory.hpp>
#include <visionpro/workflow/workflow_engine.hpp>

#include <algorithm>
#include <array>
#include <iostream>
#include <stdexcept>

namespace {
using namespace visionpro::core;
using namespace visionpro::workflow;
using nlohmann::json;

template<class T> T take(Result<T> result)
{
    if (const auto* failure = std::get_if<Diagnostic>(&result)) { throw std::runtime_error(failure->message); }
    return std::get<T>(std::move(result));
}

template<SchemaIdentity Id> Id key(std::string_view value) { return take(SchemaIdFactory::parse<Id>(value)); }
template<UuidIdentity Id> Id id() { return take(IdFactory::generate<Id>()); }

const json& find_entry(const json& entries, const char* field, std::string_view expected)
{
    const auto found = std::ranges::find_if(entries, [&](const json& entry) {
        return entry.at(field).get_ref<const std::string&>() == expected;
    });
    if (found == entries.end()) { throw std::runtime_error("Missing summary entry: " + std::string(expected)); }
    return *found;
}

const json& produced_value(const json& node, std::string_view output)
{
    const auto& summary = find_entry(node.at("outputs"), "id", output);
    if (summary.at("status") != "Produced") { throw std::runtime_error("Unexpected output summary: " + summary.dump()); }
    return summary.at("value");
}

json execute_summary(WorkflowEngine& engine, const RunRequest& request)
{
    const auto started = engine.submit(request);
    if (const auto* rejected = std::get_if<RunRejected>(&started)) { throw std::runtime_error(rejected->diagnostic.message); }
    const auto& run = std::get<RunHandle>(started);
    const auto finished = take(run.wait(RunWaitTarget::Quiescence, std::chrono::steady_clock::now() + std::chrono::seconds(10)));
    if (finished.outcome != RunWaitOutcome::Satisfied || !finished.progress.quiescent) {
        throw std::runtime_error("The workflow did not reach quiescence.");
    }
    return take(visionpro::app::summarize_run(run, finished.progress, {}));
}

class SummaryFixtureTool final : public ToolInstance {
public:
    SummaryFixtureTool(const ToolExecutionConfiguration& configuration, const std::vector<ToolOutput>& outputs)
        : ToolInstance(configuration), outputs_(outputs) {}

private:
    Result<InvocationStart> begin(std::shared_ptr<const InvocationContext> context, InvocationCompletion) override
    {
        return InvocationStart{ToolCompletion{context->data().identity, ToolCompletionStatus::Succeeded,
            ToolJudgement::NotEvaluated, outputs_, {}}};
    }

    const std::vector<ToolOutput> outputs_;
};

class SummaryFixtureFactory final : public ToolInstanceFactory {
public:
    explicit SummaryFixtureFactory(std::vector<ToolOutput> outputs) : outputs_(std::move(outputs)) {}

private:
    Result<std::shared_ptr<ToolInstance>> create(const ToolExecutionConfiguration& configuration) override
    {
        return std::static_pointer_cast<ToolInstance>(std::make_shared<SummaryFixtureTool>(configuration, outputs_));
    }

    const std::vector<ToolOutput> outputs_;
};

void software_timeout_summary()
{
    const auto camera = id<ResourceId>();
    Diagnostic timeout{ErrorCode::SourceTimedOut, Severity::Error, {}, "Frame unavailable",
        ExternalDiagnostic{key<SchemaId>("test.camera"), "Receive", ExternalStatusDomain::Call, 1002}};
    timeout.location.resource = camera;
    timeout.software_trigger_timeout = SoftwareTriggerFrameTimeout{std::chrono::milliseconds{1250}};
    timeout.related.push_back({ErrorCode::InvalidResource, Severity::Error, {}, "Stop failed"});
    const auto item = visionpro::app::diagnostics_json(std::span{&timeout, 1}).at(0);
    if (item.at("code") != "SourceTimedOut" || item.at("reason") != "SoftwareTriggerFrameTimeout" ||
        item.at("timeout_ms") != 1250 || item.at("external").at("raw_code") != "1002" ||
        item.at("location").at("resource") != camera.to_string() ||
        item.at("related").at(0).at("message") != "Stop failed")
        throw std::runtime_error("CLI lost software-trigger primary or cleanup diagnostics.");
    timeout.software_trigger_timeout.reset();
    if (visionpro::app::diagnostics_json(std::span{&timeout, 1}).at(0).contains("reason"))
        throw std::runtime_error("An ordinary timeout acquired a frame-timeout reason.");
}

void scalar_and_mask_summary()
{
    const auto enum_schema = key<SchemaId>("test.summary.mode");
    const auto member = key<EnumMemberId>("Selected");
    const auto mode = take(DataType::enumeration(enum_schema, 2, {{member, "Display name"}}));
    const auto choices = take(DataValue::list(DataType::optional(mode),
        {DataValue::some(take(DataValue::enumeration(mode, member))), DataValue::none(mode)}));
    const auto number = key<FieldId>("number");
    const auto label = key<FieldId>("label");
    const auto modes = key<FieldId>("modes");
    const auto record = take(DataType::record(key<SchemaId>("test.summary.payload"), 1,
        {{number, DataType::real()}, {label, DataType::string()}, {modes, choices.type()}}));
    const std::string text = "图像 摘要\n";
    const auto value = take(DataValue::record(record,
        {{number, take(DataValue::real(-1.25))}, {label, take(DataValue::string(text))}, {modes, choices}}));

    constexpr std::array<unsigned char, 6> samples{127, 129, 0, 255, 64, 200};
    const auto frame = key<CoordinateSystemId>("camera");
    constexpr auto pixels = MeasurementUnit::Pixel;
    const auto image = take(ImageHandle::copy({2, 2, 4, {PixelDepth::UInt8, ChannelOrder::Mono}},
        std::as_bytes(std::span(samples)), frame));
    const MaskValueRule rule{MaskValueMode::AtLeastThreshold, 129.5};
    const Transform2D shift{frame, frame, pixels, pixels, TransformModel::Affine, {1, 0, 1, 0, 1, 0, 0, 0, 1}};
    const auto direct = take(DataValue::raster_mask({image, {frame, 2, 2, {}, MaskSampling::None}, rule}));
    const auto mapped = take(DataValue::raster_mask({image, {frame, 3, 2, shift, MaskSampling::Nearest}, rule}));
    const auto value_out = key<OutputId>("payload");
    const auto direct_out = key<OutputId>("direct");
    const auto mapped_out = key<OutputId>("mapped");
    const auto type = key<ToolTypeId>("test.summary");
    const ToolDescriptor tool{type, "Summary fixture", 1, {key<SchemaId>("test.summary.tool"), 1}, {}, {},
        {{value_out, "Payload", record}, {direct_out, "Direct mask", direct.type()}, {mapped_out, "Mapped mask", mapped.type()}}};
    const auto factory = std::make_shared<SummaryFixtureFactory>(std::vector<ToolOutput>{
        {value_out, value}, {direct_out, direct}, {mapped_out, mapped}});
    const std::array catalog{ToolRegistration{tool, {tool.schema.id, 1, 1, {}}, factory}};
    const auto registry = take(ToolRegistry::create(catalog));
    const Node node{id<NodeId>(), "Summary fixture", ToolConfiguration{type, 1}};
    const Workflow flow{id<WorkflowId>(), "Summary types", {key<SchemaId>("test.summary.flow"), 1, {}, {}, {}},
        {node}, {}, {}, {node.id}};
    const CoordinateFrameDefinition coordinates{frame, CoordinateKind::Image, pixels, {0, 0}, {1, 0}, {0, -1}, Handedness::LeftHanded};
    const Solution solution{id<SolutionId>(), "Summary types", 1, 1, {flow}, {}, {}, {}, {coordinates}, {}};
    const auto engine = take(WorkflowEngine::create(registry));
    const auto revision = take(RuntimeIdFactory::from_value<ConfigSnapshotId>(1));
    const auto snapshot = take(ConfigSnapshot::capture(solution, registry.descriptors(), {engine->session(), revision}));
    const auto request = take(RunRequest::create(snapshot, WorkflowTarget{flow.id}, {},
        {TriggerKind::Manual, key<SchemaId>("test.summary")}));
    const auto summary = json::parse(execute_summary(*engine, request).dump());
    if (summary.at("status") != "Succeeded") {
        throw std::runtime_error("The scalar and mask workflow failed: " + summary.at("diagnostics").dump());
    }

    const auto& result = find_entry(summary.at("nodes"), "id", node.id.to_string());
    const json expected_modes = json::array({{{"schema", "test.summary.mode"}, {"version", 2}, {"member", "Selected"}}, nullptr});
    const auto& payload = produced_value(result, "payload");
    if (!payload.at("number").is_number_float()
        || payload != json{{"number", -1.25}, {"label", text}, {"modes", expected_modes}}) {
        throw std::runtime_error("Unexpected scalar or nested Enum summary: " + payload.dump());
    }

    const json expected_samples{{"minimum", 64}, {"maximum", 200}, {"nonzero_count", 4}};
    const auto& direct_mask = produced_value(result, "direct");
    const auto& mapped_mask = produced_value(result, "mapped");
    if (direct_mask.at("pixels").at("samples") != expected_samples || direct_mask.at("member_count") != 1
        || direct_mask.at("valid_pixels").at("threshold") != 129.5
        || mapped_mask.at("pixels").at("samples") != expected_samples || mapped_mask.contains("member_count")
        || mapped_mask.at("mapping").at("transform").at("matrix") != json(shift.matrix)) {
        throw std::runtime_error("Unexpected padded or transformed mask summary.");
    }
}
} // namespace

int main()
{
    try {
        software_timeout_summary();
        scalar_and_mask_summary();
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
