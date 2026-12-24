#include "production_tool_catalog.hpp"
#include "condition_detection.hpp"
#include "formatting.hpp"
#include "integer_branch.hpp"
#include "send_data.hpp"

#include <visionpro/core/id_factory.hpp>
#include <visionpro/core/schema_id_factory.hpp>
#include <visionpro/core/shared_data.hpp>
#include <visionpro/infrastructure/solution_file.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <set>
#include <stdexcept>

namespace {
using namespace visionpro::core;
using namespace visionpro::workflow;
using namespace visionpro::infrastructure;
namespace tools = visionpro::tools;
namespace fs = std::filesystem;
using namespace std::chrono_literals;

void check(bool ok, const char* message) { if (!ok) { throw std::runtime_error(message); } }
template<class T> T take(Result<T> result)
{
    if (const auto* error = std::get_if<Diagnostic>(&result)) { throw std::runtime_error(error->message); }
    return std::get<T>(std::move(result));
}
template<class T> T key(std::string_view s) { return take(SchemaIdFactory::parse<T>(s)); }
template<class T> T fresh() { return take(IdFactory::generate<T>()); }

void catalog(const ToolRegistry& registry)
{
    std::set<std::string_view> expected{"visionpro.image.source", "visionpro.communication.send_data",
        "visionpro.logic.condition_detection", "visionpro.logic.condition_branch", "visionpro.logic.branch", "visionpro.logic.format"};
#ifdef VISIONPRO_WITH_OPENCV
    expected.insert({"visionpro.image.output", "visionpro.image.threshold", "visionpro.locate.blob_analysis"});
#endif
    for (const auto& tool : registry.descriptors()) {
        check(expected.erase(tool.id.text()) == 1,
            "Unexpected tool in the production registry.");
        take(registry.validate(tool));
    }
    check(expected.empty(), "A production registration is missing.");
}

struct Scratch {
    fs::path path = fs::temp_directory_path() / ("visionpro-production-" + fresh<MessageId>().to_string());
    Scratch() { check(fs::create_directory(path), "Could not reserve the test directory."); }
    ~Scratch() { std::error_code ignored; fs::remove_all(path, ignored); }
};

NodeResult result(const RunHandle& handle, NodeId id)
{
    const auto report = take(handle.inspect());
    const auto node = std::ranges::find(report.nodes, id, &RunNodeProgress::node);
    check(node != report.nodes.end() && node->invocation.has_value(), "Expected node was never invoked.");
    auto record = take(handle.lookup(*node->invocation));
    check(record.has_value(), "Missing invocation result.");
    return *record;
}

DataValue output(const RunHandle& handle, NodeId id, const char* name)
{
    const auto record = result(handle, id);
    const auto* slot = record.output(key<OutputId>(name));
    check(slot && std::holds_alternative<DataValue>(slot->content), "Missing produced output.");
    return std::get<DataValue>(slot->content);
}

void workflow_smoke(const ToolRegistry& registry)
{
    Scratch scratch;
#ifdef VISIONPRO_WITH_OPENCV
    const fs::path sample = VISIONPRO_BLOB_SAMPLE;
    for (const auto* file : {"parts.png", "solution.json"}) { fs::copy_file(sample / file, scratch.path / file); }
    const auto document = take(load_solution(scratch.path, registry));
    check(document.diagnostics().empty(), "The shipped Blob sample requires an unavailable dependency.");
    auto model = document.solution();
    auto& flow = model.workflows.at(1); // Source -> threshold -> Blob -> archive.
    const auto threshold = flow.nodes.at(1).id, blob = flow.nodes.at(2).id, archive = flow.nodes.at(3).id;
    BindingSource count = OutputReference{flow.id, blob, key<OutputId>("count"), {}};
    const auto previous = archive;
#else
    Solution model{fresh<SolutionId>(), "Independent test", 1, 1,
        {{fresh<WorkflowId>(), "Logic", {key<SchemaId>("production.test"), 1}}}};
    auto& flow = model.workflows.front();
    const auto* source = registry.find_descriptor(key<ToolTypeId>("visionpro.image.source"));
    check(source && !source->inputs.empty(), "Missing image source registration or SDK input.");
    const auto mode = std::ranges::find(source->parameters, key<ParameterId>("source_type"), &ParameterDescriptor::id);
    check(mode != source->parameters.end(), "Image source selector missing.");
    auto image = source->inputs.front();
    image.binding = {};
    flow.interface.inputs.push_back(image);
    const auto previous = fresh<NodeId>();
    flow.nodes.push_back({previous, "SDK frame", ToolConfiguration{source->id, 1},
        {{mode->id, {take(ConfigValue::enumeration(mode->type, key<EnumMemberId>("SDK")))}},
         {image.id, {ScopedInputReference{flow.id, {}, image.id, {}}}}}});
    flow.entries = {previous};
    const auto frame = key<CoordinateSystemId>("sensor");
    model.coordinates.push_back({frame, CoordinateKind::Image, MeasurementUnit::Pixel, {0,0}, {1,0}, {0,-1}, Handedness::LeftHanded});
    const std::array pixels{std::byte{0}, std::byte{20}, std::byte{40}};
    const auto sdk = take(DataValue::image({take(ImageHandle::copy({3, 1, 3, {PixelDepth::UInt8, ChannelOrder::Mono}}, pixels, frame))}));
    BindingSource count = OutputReference{flow.id, previous, key<OutputId>("image_width"), {}};
#endif
    const auto message = key<InputId>("message"), row = key<InputId>("condition_a");
    flow.interface.inputs.push_back({message, "Serial", DataType::optional(DataType::string())});
    const auto variable = fresh<VariableId>();
    model.variables.push_back({variable, "Last serial", DataType::string(), take(ConfigValue::string(""))});
    const auto type = [](std::string_view id) { return ToolConfiguration{key<ToolTypeId>(id), 1}; };
    const auto read = [&](NodeId id, const char* name) { return OutputReference{flow.id, id, key<OutputId>(name), {}}; };
    const auto condition = fresh<NodeId>(), branch = fresh<NodeId>(), format = fresh<NodeId>(), send = fresh<NodeId>();
    const auto route = key<ControlOutputId>("matched");
    const std::array rows{tools::condition_detection::Row{row, "Count", "", IntegerRange{3, 3}}};
    flow.nodes.push_back({condition, "Condition", type(tools::condition_detection::tool_id),
        {{key<ParameterId>("conditions"), {take(tools::condition_detection::encode_rows(rows))}},
         {row, {count}, BindingCardinality::SingleSource, ConversionKind::WrapOptional}}});
    const std::array routes{tools::integer_branch::Route{route, "Pass", 1}};
    flow.nodes.push_back({branch, "Branch", type(tools::integer_branch::tool_id),
        {{key<InputId>("value"), {read(condition, "result_int")}},
         {key<ParameterId>("routes"), {take(tools::integer_branch::encode_routes(routes))}}}});
    namespace fmt = tools::formatting;
    const fmt::Subscription field{key<InputId>("count"), fmt::Scalar::Integer, false, false, "%03d"};
    const fmt::Configuration config{{fmt::Row{{std::string("COUNT="),field}}}};
    const auto format_number = std::to_string(flow.nodes.size() + 1);
    flow.nodes.push_back({format, "Format", ToolConfiguration{key<ToolTypeId>(fmt::tool_id),fmt::version},
        {{key<ParameterId>("settings"), {take(fmt::encode(config))}}, {field.id, {count}}}});
    const auto summary = fresh<VariableId>();
    model.variables.push_back({summary, "Summary", DataType::string(), take(ConfigValue::string(""))});
    tools::send_data::Configuration settings;
    settings.destination = tools::send_data::Destination::GlobalVariables;
    settings.rows = {{key<InputId>("data.summary")}, {key<InputId>("data.serial")}};
    settings.rows.back().optional = true;
    auto target = type(tools::send_data::tool_id);
    target.shared_targets = {summary, variable};
    flow.nodes.push_back({send, "Send", target,
        {{key<ParameterId>("settings"), {take(tools::send_data::encode(settings))}},
         {settings.rows.front().id, {read(format, "text")}, BindingCardinality::SingleSource,
             ConversionKind::WrapOptional, {tools::send_data::accepted_absence(false)}},
         {settings.rows.back().id, {ScopedInputReference{flow.id, {}, message, {}}}, BindingCardinality::SingleSource,
             ConversionKind::WrapOptional, {tools::send_data::accepted_absence(false)}}}});
    flow.control_links.push_back({fresh<ControlLinkId>(), previous, {}, condition});
    flow.control_links.push_back({fresh<ControlLinkId>(), condition, {}, branch});
    flow.control_links.push_back({fresh<ControlLinkId>(), branch, route, format});
    flow.control_links.push_back({fresh<ControlLinkId>(), format, {}, send});
    const auto session = take(WorkflowSession::create(registry));
    const auto resources = take(FileResourceProvider::create(model, scratch.path));
    const auto snapshot = take(session->activate(model, resources));
    const auto run = [&](DataValue serial) {
        std::vector<RunInput> inputs{{message, std::move(serial)}};
#ifndef VISIONPRO_WITH_OPENCV
        inputs.push_back({image.id, sdk});
#endif
        auto request = take(RunRequest::create(snapshot, WorkflowTarget{flow.id}, std::move(inputs),
            {TriggerKind::Manual, key<SchemaId>("production.test")}));
        auto submitted = session->submit(request);
        if (const auto* failed = std::get_if<RunRejected>(&submitted)) { throw std::runtime_error(failed->diagnostic.message); }
        auto handle = std::get<RunHandle>(std::move(submitted));
        check(take(handle.wait(RunWaitTarget::Quiescence, std::chrono::steady_clock::now() + 10s)).outcome
            == RunWaitOutcome::Satisfied, "Workflow did not finish.");
        return handle;
    };
    const auto serial = take(DataValue::string("SN-42"));
    const auto first = run(DataValue::some(serial));
    const auto progress = take(first.inspect());
    if (progress.status != ExecutionStatus::Succeeded && !progress.diagnostics.empty()) {
        throw std::runtime_error(progress.diagnostics.front().message);
    }
    check(progress.status == ExecutionStatus::Succeeded && output(first, branch, "branch_route") == take(DataValue::string(format_number))
        && output(first, send, "sent_count") == DataValue::integer(2), "Formal chain did not select and send the expected value.");
    const auto shared = take(session->shared_preview());
    check(take(shared->read(variable)).current_value == serial && take(shared->read(variable)).revision == 1,
        "Send receipt did not correspond to exactly one actual global write.");
#ifdef VISIONPRO_WITH_OPENCV
    const auto frame = output(first, threshold, "binary");
    const auto pixels = frame.as_image()->image.copy_pixels();
    check(pixels.size() == 1200 && std::ranges::count(pixels, std::byte{255}) == 63
        && output(first, blob, "count") == DataValue::integer(3), "Unexpected binary pixels or eligible Blob count.");
    take(resources->flush_image_archive());
    const auto directory = output(first, archive, "rendered_path");
    const auto filename = output(first, archive, "rendered_name");
    const auto png = fs::u8path(*directory.as_string()) / fs::u8path(*filename.as_string());
    check(png.extension() == ".png" && fs::is_regular_file(png) && fs::file_size(png) > 0,
        "The published PNG is missing at the path named in the archive receipt.");
#endif
    const auto second = run(DataValue::none(DataType::string()));
    const auto failed = take(second.inspect());
    check(failed.status == ExecutionStatus::Failed && std::ranges::any_of(failed.diagnostics, [](const auto& diagnostic) {
        return diagnostic.code == ErrorCode::InputUnavailable;
    }), "A missing serial did not fail the next run.");
    check(take(shared->read(variable)).revision == 1 && take(shared->read(summary)).revision == 1 &&
        take(shared->read(summary)).current_value == take(DataValue::string("COUNT=003")) &&
        output(first, format, "text") == take(DataValue::string("COUNT=003")),
        "A failed run resent the previous value or changed the first invocation's history.");
}
} // namespace

int main(int argc, char** argv)
{
    try {
        const auto registry = take(visionpro::app::make_production_tool_registry());
        check(argc == 2, "Expected catalog or workflow.");
        if (std::string_view(argv[1]) == "catalog") { catalog(registry); }
        else if (std::string_view(argv[1]) == "workflow") { workflow_smoke(registry); }
        else { throw std::runtime_error("Unknown test suite."); }
    } catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
    return 0;
}
