#include "image_fixtures.hpp"
#include "vision/threshold.hpp"

#include <visionpro/core/id_factory.hpp>
#include <visionpro/core/runtime_id_factory.hpp>
#include <visionpro/core/schema_id_factory.hpp>
#include <visionpro/infrastructure/file_resources.hpp>
#include <visionpro/infrastructure/region_text.hpp>
#include <visionpro/infrastructure/solution_file.hpp>
#include <visionpro/workflow/threshold_migration.hpp>
#include <visionpro/workflow/validation.hpp>
#include <visionpro/workflow/workflow_engine.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <numbers>
#include <stdexcept>

namespace {
using namespace visionpro::core;
using namespace visionpro::infrastructure;
using namespace visionpro::workflow;
using namespace std::chrono_literals;
namespace fs = std::filesystem;

constexpr auto pixels = MeasurementUnit::Pixel;
constexpr PixelFormat mono8{PixelDepth::UInt8, ChannelOrder::Mono};

void check(bool passed, std::string_view message)
{
    if (!passed) { throw std::runtime_error(std::string(message)); }
}

std::string error_text(const Diagnostic& diagnostic)
{ return std::string(error_code_name(diagnostic.code)) + ": " + diagnostic.message; }

template<class T> T take(Result<T> result)
{
    if (const auto* failure = std::get_if<Diagnostic>(&result)) { throw std::runtime_error(error_text(*failure)); }
    return std::get<T>(std::move(result));
}

template<SchemaIdentity T> T key(std::string_view spelling) { return take(SchemaIdFactory::parse<T>(spelling)); }

template<UuidIdentity T> T id(char suffix = '1')
{
    std::string value{"00000000-0000-4000-8000-000000000000"};
    value.back() = suffix;
    return take(IdFactory::parse<T>(value));
}

CoordinateSystemId camera() { return key<CoordinateSystemId>("s44.camera"); }

CoordinateFrameDefinition coordinates(const CoordinateSystemId& frame)
{ return {frame, CoordinateKind::Image, pixels, {0, 0}, {1, 0}, {0, -1}, Handedness::LeftHanded}; }

ImageFrame image(ImageLayout layout, std::span<const unsigned char> bytes)
{ return {take(ImageHandle::copy(layout, std::as_bytes(bytes), camera())), {}, {}}; }

RegionDefinition region(const CoordinateSystemId& frame, RegionShape shape, char suffix = '1')
{ return {id<RegionId>(suffix), frame, pixels, RegionPrimitive{frame, pixels, std::move(shape)}, {}}; }

struct Fixture {
    const ToolRegistry registry = take(ToolRegistry::create(std::array{
        visionpro::tools::vision::threshold_registration(visionpro::tools::vision::threshold_descriptor())}));
    const ToolTypeId type = key<ToolTypeId>("visionpro.image.threshold");

    Binding choice(std::string_view name, std::string_view selected) const
    {
        const auto* tool = registry.find_descriptor(type);
        const auto id = key<ParameterId>(name);
        const auto parameter = std::ranges::find(tool->parameters, id, &ParameterDescriptor::id);
        return {id, {take(ConfigValue::enumeration(parameter->type, key<EnumMemberId>(selected)))}};
    }

    Node node(const RegionDefinition& roi, std::int64_t level, std::string_view mode, char suffix = '1') const
    {
        const auto* descriptor = registry.find_descriptor(type);
        check(descriptor, "The production threshold tool is registered.");
        const auto mode_id = key<ParameterId>("mode");
        const auto declaration = std::ranges::find(descriptor->parameters, mode_id, &ParameterDescriptor::id);
        check(declaration != descriptor->parameters.end(), "Threshold declares its mode enum.");
        const auto image_id = key<InputId>("image");
        return {id<NodeId>(suffix), "Threshold", ToolConfiguration{type, 1},
            {{image_id, {ScopedInputReference{id<WorkflowId>(), {}, image_id, {}}}},
                {key<ParameterId>("roi"), {take(ConfigValue::region2d(roi))}},
                {key<ParameterId>("threshold"), {ConfigValue::integer(level)}},
                {mode_id, {take(ConfigValue::enumeration(declaration->type, key<EnumMemberId>(mode)))}}}, {}};
    }

    Solution solution(const ImageFrame& input, std::vector<Node> nodes, std::vector<ControlLink> links = {}) const
    {
        InputDescriptor source{key<InputId>("image"), "Image", DataType::image()};
        source.binding.allowed_sources = {BindingSourceKind::PublicInput};
        const auto entry = nodes.front().id;
        Workflow flow{id<WorkflowId>(), "Real threshold", {key<SchemaId>("s44.test"), 1, {std::move(source)}, {}, {}},
            std::move(nodes), std::move(links), {}, {entry}};
        Solution model{id<SolutionId>(), "Threshold fixture", 1, 1, {std::move(flow)}, {}, {}, {},
            {coordinates(input.image.coordinate_frame())}, {}};
        if (input.image.root_frame() != input.image.coordinate_frame()) { model.coordinates.push_back(coordinates(input.image.root_frame())); }
        return model;
    }

    RunSubmission execute(const Solution& model, const ImageFrame& input,
        std::shared_ptr<InvocationResourceProvider> files = {}, const ImageFrame* mask = nullptr,
        std::optional<std::string_view> shields = {}) const
    {
        const auto engine = take(WorkflowEngine::create(registry, std::move(files)));
        const auto snapshot_id = take(RuntimeIdFactory::from_value<ConfigSnapshotId>(1));
        const auto snapshot = take(ConfigSnapshot::capture(model, registry.descriptors(), {engine->session(), snapshot_id}));
        std::vector<RunInput> inputs{{key<InputId>("image"), take(DataValue::image(input))}};
        if (mask) { inputs.push_back({key<InputId>("mask_source"), take(DataValue::image(*mask))}); }
        if (shields) { inputs.push_back({key<InputId>("shield_source"), take(DataValue::string(*shields))}); }
        const auto request = take(RunRequest::create(snapshot, WorkflowTarget{id<WorkflowId>()},
            inputs, {TriggerKind::Manual, key<SchemaId>("s44.test")}));
        auto submission = engine->submit(request);
        if (const auto* run = std::get_if<RunHandle>(&submission)) {
            const auto waited = take(run->wait(RunWaitTarget::Quiescence, std::chrono::steady_clock::now() + 5s));
            check(waited.outcome == RunWaitOutcome::Satisfied && waited.progress.quiescent, "Threshold workflow reaches quiescence.");
        }
        return submission;
    }
};

RunHandle accepted(RunSubmission submission)
{
    if (const auto* rejection = std::get_if<RunRejected>(&submission)) { throw std::runtime_error(error_text(rejection->diagnostic)); }
    check(std::holds_alternative<RunHandle>(submission), "Threshold workflow is admitted.");
    return std::get<RunHandle>(std::move(submission));
}

const RunNodeProgress& progress_of(const RunProgress& progress, char suffix)
{
    const auto found = std::ranges::find(progress.nodes, id<NodeId>(suffix), &RunNodeProgress::node);
    check(found != progress.nodes.end(), "The requested threshold node is in the run.");
    return *found;
}

NodeResult result_of(const RunHandle& run, const RunNodeProgress& node)
{
    check(node.invocation.has_value(), "A dispatched threshold has an invocation identity.");
    const auto found = take(run.lookup(*node.invocation));
    check(found.has_value() && found->data().identity.run == run.identity(), "The result belongs to this invocation and run.");
    return *found;
}

void expect_code(const RunProgress& progress, ErrorCode code, NodeId node, const auto& identity)
{
    const auto found = std::ranges::find(progress.diagnostics, code, &Diagnostic::code);
    if (found == progress.diagnostics.end()) {
        throw std::runtime_error("Expected " + std::string(error_code_name(code)) + ", got "
            + (progress.diagnostics.empty() ? "no diagnostic" : error_text(progress.diagnostics.front())));
    }
    check(found->location.node == node && identity(found->location), "The error identifies the node and the invalid input.");
}

const DataValue& produced(const NodeResult& result, std::string_view name)
{
    const auto* slot = result.output(key<OutputId>(name));
    const auto* value = slot ? std::get_if<DataValue>(&slot->content) : nullptr;
    if (!value) {
        if (!result.data().diagnostics.empty()) { throw std::runtime_error(error_text(result.data().diagnostics.front())); }
        throw std::runtime_error("Expected threshold output: " + std::string(name));
    }
    return *value;
}

void expect_pixels(const ImageHandle& image, std::span<const unsigned char> expected)
{ check(std::ranges::equal(image.copy_pixels(), std::as_bytes(expected)), "Image pixels match the fixed expectation."); }

const RegionDefinition& verify_outputs(const NodeResult& result, const ImageFrame& input, RegionId region_id,
    std::span<const unsigned char> binary_pixels, std::span<const unsigned char> mask_pixels)
{
    if (!result.data().diagnostics.empty()) { throw std::runtime_error(error_text(result.data().diagnostics.front())); }
    check(result.data().status == ExecutionStatus::Succeeded && result.data().outputs.size() == 3,
        "Threshold publishes its three required outputs as one successful result.");
    const auto* binary = produced(result, "binary").as_image();
    const auto* effective = produced(result, "effective_roi").as_region2d();
    const auto* mask = produced(result, "roi_mask").as_raster_mask();
    check(binary && effective && mask, "Threshold outputs are typed as Image, Region2D and RasterMask.");
    const auto& source = input.image;
    for (const auto* derived : {&binary->image, &mask->pixels}) {
        check(derived->width() == source.width() && derived->height() == source.height() && derived->format() == mono8,
            "Both output images keep the input dimensions and have Mono8 format.");
        check(derived->coordinate_frame() == source.coordinate_frame() && derived->root_frame() == source.root_frame()
            && derived->origin_x() == source.origin_x() && derived->origin_y() == source.origin_y(),
            "Both output images keep the full input coordinate mapping.");
        check(!derived->shares_storage_with(source), "Derived pixels have independent storage.");
    }
    check(binary->frame == input.frame && binary->captured_at == input.captured_at, "The binary frame retains acquisition metadata.");
    take(validate_raster_mask(*mask, source));
    check(mask->mapping.sampling == MaskSampling::None && !mask->mapping.transform && mask->valid_pixels == MaskValueRule{},
        "The output mask directly addresses target pixels using NonZero.");
    check(effective->id == region_id && effective->coordinate_frame == source.coordinate_frame() && effective->unit == pixels
        && std::holds_alternative<RegionPrimitive>(effective->source)
        && std::ranges::all_of(effective->exclusions, [](const RegionSource& item) { return std::holds_alternative<RegionPrimitive>(item); }),
        "The effective ROI owns the configured identity and a resolved symbolic expression.");
    expect_pixels(binary->image, binary_pixels);
    expect_pixels(mask->pixels, mask_pixels);
    return *effective;
}

void single_result(const Fixture& fixture, const ImageFrame& input, const RegionDefinition& roi, std::int64_t level,
    std::string_view mode, std::span<const unsigned char> binary, std::span<const unsigned char> mask)
{
    const auto run = accepted(fixture.execute(fixture.solution(input, {fixture.node(roi, level, mode)}), input));
    const auto progress = take(run.inspect());
    if (!progress.diagnostics.empty()) { throw std::runtime_error(error_text(progress.diagnostics.front())); }
    const auto result = result_of(run, progress_of(progress, '1'));
    check(progress.status == ExecutionStatus::Succeeded && verify_outputs(result, input, roi.id, binary, mask) == roi,
        "Local ROI geometry and policies remain explicit in the successful output.");
}

void threshold_edges(const Fixture& fixture)
{
    constexpr unsigned char source[]{0, 127, 128, 129, 255};
    const auto input = image({5, 1, 5, mono8}, source);
    const auto roi = region(camera(), FullImageRegion{});
    constexpr unsigned char full[]{255, 255, 255, 255, 255};
    struct Case { std::int64_t threshold; std::array<unsigned char, 5> normal, inverse; };
    constexpr Case cases[]{
        {0, {0, 255, 255, 255, 255}, {255, 0, 0, 0, 0}},
        {128, {0, 0, 0, 255, 255}, {255, 255, 255, 0, 0}},
        {255, {0, 0, 0, 0, 0}, {255, 255, 255, 255, 255}},
    };
    for (const auto& test : cases) {
        single_result(fixture, input, roi, test.threshold, "Binary", test.normal, full);
        single_result(fixture, input, roi, test.threshold, "BinaryInverse", test.inverse, full);
    }

    const auto clipped = region(camera(), AxisAlignedRect{1, 0, 3, 1});
    constexpr unsigned char normal[]{0, 0, 0, 255, 0};
    constexpr unsigned char inverse[]{0, 255, 255, 0, 0};
    constexpr unsigned char inside[]{0, 255, 255, 255, 0};
    single_result(fixture, input, clipped, 128, "Binary", normal, inside);
    single_result(fixture, input, clipped, 128, "BinaryInverse", inverse, inside);
    single_result(fixture, input, clipped, 255, "BinaryInverse", inside, inside);
    expect_pixels(input.image, source);
}

void cropped_source(const Fixture& fixture)
{
    constexpr unsigned char padded[]{1, 2, 3, 4, 99, 98, 11, 12, 13, 14, 97, 96, 21, 22, 23, 24};
    const auto source = image({4, 3, 6, mono8}, padded);
    const auto crop_frame = key<CoordinateSystemId>("s44.crop");
    const ImageFrame cropped{take(source.image.crop({1, 1, 3, 2}, crop_frame)), FrameId{id<ResourceId>(), 3},
        std::chrono::sys_time<std::chrono::nanoseconds>{20ns}};
    check(cropped.image.row_stride() == 6, "The input crop preserves its parent stride.");
    constexpr unsigned char binary[]{0, 0, 255, 255, 255, 255};
    constexpr unsigned char mask[]{255, 255, 255, 255, 255, 255};
    single_result(fixture, cropped, region(crop_frame, FullImageRegion{}), 13, "Binary", binary, mask);
    constexpr unsigned char intact_crop[]{12, 13, 14, 22, 23, 24};
    constexpr unsigned char intact_root[]{1, 2, 3, 4, 11, 12, 13, 14, 21, 22, 23, 24};
    expect_pixels(cropped.image, intact_crop);
    expect_pixels(source.image, intact_root);
}

void rejected_inputs_and_empty_roi(const Fixture& fixture)
{
    constexpr unsigned char source[]{127, 128};
    const auto input = image({2, 1, 2, mono8}, source);
    auto roi = region(camera(), FullImageRegion{});
    const auto level = key<ParameterId>("threshold");
    for (std::int64_t invalid : {-1, 256}) {
        const auto rejected = fixture.execute(fixture.solution(input, {fixture.node(roi, invalid, "Binary")}), input);
        const auto* refusal = std::get_if<RunRejected>(&rejected);
        check(refusal && refusal->diagnostic.code == ErrorCode::ConstraintViolation
            && refusal->diagnostic.location.parameter == level, "Out-of-range thresholds are rejected at admission with parameter identity.");
    }

    constexpr unsigned char color[]{10, 20, 30};
    constexpr unsigned char depth[]{0, 1};
    const auto bgr = image({1, 1, 3, {PixelDepth::UInt8, ChannelOrder::BGR}}, color);
    const auto mono16 = image({1, 1, 2, {PixelDepth::UInt16, ChannelOrder::Mono}}, depth);
    for (const auto* unsupported : {&bgr, &mono16}) {
        const auto run = accepted(fixture.execute(fixture.solution(*unsupported, {fixture.node(roi, 128, "Binary")}), *unsupported));
        const auto progress = take(run.inspect());
        check(progress.status == ExecutionStatus::Failed && progress.call_order.empty(), "Unsupported input formats fail before tool dispatch.");
        expect_code(progress, ErrorCode::UnsupportedPixelFormat, id<NodeId>(), [](const DiagnosticLocation& location) {
            return location.input == key<InputId>("image");
        });
    }

    roi.exclusions.push_back(RegionPrimitive{camera(), pixels, FullImageRegion{}});
    const auto run = accepted(fixture.execute(fixture.solution(input, {fixture.node(roi, 128, "BinaryInverse")}), input));
    const auto progress = take(run.inspect());
    check(progress.status == ExecutionStatus::Failed && progress.call_order.size() == 1, "An empty required ROI fails during evaluation.");
    expect_code(progress, ErrorCode::EmptyRegion, id<NodeId>(), [&](const DiagnosticLocation& location) { return location.region == roi.id; });
    const auto failed = result_of(run, progress_of(progress, '1'));
    check(std::ranges::none_of(failed.data().outputs, [](const OutputSlot& slot) { return std::holds_alternative<DataValue>(slot.content); }),
        "A failed threshold does not publish partial produced outputs.");

    roi.empty_policy = EmptyRegionPolicy::ValidEmptyOutput;
    constexpr unsigned char empty[]{0, 0};
    single_result(fixture, input, roi, 128, "BinaryInverse", empty, empty);
}

using Site = std::array<std::size_t, 2>;

std::array<unsigned char, 81> selected_pixels(std::initializer_list<Site> selected)
{
    std::array<unsigned char, 81> output{};
    for (const auto& [x, y] : selected) { output[y * 9 + x] = 255; }
    return output;
}

void frozen_inheritance(const Fixture& fixture)
{
    std::array<unsigned char, 81> all{};
    all.fill(255);
    const auto input = image({9, 9, 9, mono8}, all);
    const auto source = region(camera(), RotatedRect{4, 4, 4, 2, std::numbers::pi / 4});
    const Transform2D shift{camera(), camera(), pixels, pixels, TransformModel::Affine, {1, 0, 1, 0, 1, 0, 0, 0, 1}};
    const InheritedRegion reference{id<WorkflowId>(), id<NodeId>(), key<OutputId>("effective_roi"), camera(), pixels, 0, shift};
    const RegionDefinition destination{id<RegionId>('2'), camera(), pixels, reference,
        {RegionPrimitive{camera(), pixels, AxisAlignedRect{5, 4, 1, 1}}}};
    auto model = fixture.solution(input, {fixture.node(source, 128, "Binary"), fixture.node(destination, 128, "Binary", '2')},
        {{id<ControlLinkId>(), id<NodeId>(), {}, id<NodeId>('2')}});
    const auto run = accepted(fixture.execute(model, input));
    const auto progress = take(run.inspect());
    if (!progress.diagnostics.empty()) { throw std::runtime_error(error_text(progress.diagnostics.front())); }
    check(progress.status == ExecutionStatus::Succeeded && progress.call_order == std::vector{id<NodeId>(), id<NodeId>('2')},
        "The real producer publishes before the real consumer evaluates its ROI.");
    const auto first = result_of(run, progress_of(progress, '1'));
    const auto& consumer = progress_of(progress, '2');
    const auto second = result_of(run, consumer);
    const auto seven = selected_pixels({{3, 3}, {4, 3}, {3, 4}, {4, 4}, {5, 4}, {4, 5}, {5, 5}});
    const auto six = selected_pixels({{4, 3}, {5, 3}, {4, 4}, {6, 4}, {5, 5}, {6, 5}});
    const auto& upstream_roi = verify_outputs(first, input, source.id, seven, seven);
    const auto& inherited_roi = verify_outputs(second, input, destination.id, six, six);
    check(inherited_roi.exclusions == destination.exclusions && std::get<RegionPrimitive>(inherited_roi.source).transform == shift,
        "The downstream Region2D preserves the inherited transform and the local exclusion.");
    const auto trace = std::ranges::find(consumer.bindings, BindingTarget{key<ParameterId>("roi")}, &RunBindingTrace::target);
    check(trace != consumer.bindings.end() && trace->regions.size() == 1 && trace->regions.front().reference == reference
        && trace->regions.front().identity == first.data().identity && trace->regions.front().value == upstream_roi,
        "The consumer uses the frozen Region2D output from the real producer invocation.");

    const auto wrong_frame = key<CoordinateSystemId>("s44.other");
    auto wrong_reference = reference;
    wrong_reference.coordinate_frame = wrong_frame;
    wrong_reference.transform->from = wrong_frame;
    auto wrong_region = destination;
    wrong_region.source = wrong_reference;
    model.coordinates.push_back(coordinates(wrong_frame));
    model.workflows.front().nodes.back() = fixture.node(wrong_region, 128, "Binary", '2');
    const auto failed = accepted(fixture.execute(model, input));
    const auto failed_progress = take(failed.inspect());
    check(failed_progress.status == ExecutionStatus::Failed && failed_progress.call_order == std::vector{id<NodeId>()}
        && result_of(failed, progress_of(failed_progress, '1')).data().status == ExecutionStatus::Succeeded,
        "The actual upstream frame mismatch fails before the consumer runs.");
    expect_code(failed_progress, ErrorCode::CoordinateMismatch, id<NodeId>('2'), [&](const DiagnosticLocation& location) {
        return location.parameter == key<ParameterId>("roi") && location.region == wrong_region.id
            && location.path == std::vector<DiagnosticPathStep>{key<FieldId>("source")};
    });
    expect_pixels(input.image, all);
}

struct MaskFile {
    const fs::path directory = fs::current_path();
    const fs::path name = fs::path{u8"掩膜 "} += take(IdFactory::generate<MessageId>()).to_string() + ".png";
    ~MaskFile()
    {
        std::error_code ignored;
        fs::remove(directory / name, ignored);
    }
};

void fixed_mask(const Fixture& fixture)
{
    const MaskFile file;
    {
        const auto& png = visionpro::test_fixtures::png;
        std::ofstream output(file.directory / file.name, std::ios::binary | std::ios::trunc);
        output.write(reinterpret_cast<const char*>(png), sizeof png);
        output.close();
        check(output.good(), "The fixed PNG mask file is written.");
    }
    constexpr unsigned char source[]{255, 0, 128, 129};
    const auto input = image({2, 2, 2, mono8}, source);
    const ResourceReference reference{id<ResourceId>(), ResourceKind::Mask, {}};
    const MaskConfig mask{reference, camera(), 2, 2, mono8, {camera(), 2, 2, {}, MaskSampling::None},
        {MaskValueMode::AtLeastThreshold, 129}};
    const auto roi = region(camera(), mask);
    auto node = fixture.node(roi, 128, "BinaryInverse");
    const auto slot = key<SchemaId>("mask");
    node.resources.push_back({slot, reference});
    auto model = fixture.solution(input, {std::move(node)});
    const auto path = file.name.generic_u8string();
    model.resources.push_back({reference.id, "Mask PNG", ResourceKind::Mask, ExternalFileResource{
        {PathBase::SolutionDirectory, {path.begin(), path.end()}, {}}, ResourceReadPolicy::PerInvocation, {}, {}}});

    const auto files = take(FileResourceProvider::create(model, file.directory));
    const auto run = accepted(fixture.execute(model, input, files));
    const auto progress = take(run.inspect());
    if (!progress.diagnostics.empty()) { throw std::runtime_error(error_text(progress.diagnostics.front())); }
    const auto& call = progress_of(progress, '1');
    check(progress.status == ExecutionStatus::Succeeded && call.resources.size() == 1
        && call.resources.front().slot == slot && call.resources.front().reference == reference,
        "Threshold uses the real file lease recorded in the run.");
    constexpr unsigned char binary[]{0, 0, 255, 0};
    constexpr unsigned char members[]{0, 0, 255, 255};
    const auto result = result_of(run, call);
    check(verify_outputs(result, input, roi.id, binary, members) == roi, "The effective ROI retains the fixed mask configuration.");

    // The descriptor owns the external slot name. The same PNG must reach the ROI evaluator in either case.
    for (const auto name : {"mask", "stencil"}) {
        const auto declared = key<SchemaId>(name);
        auto tool = visionpro::tools::vision::threshold_descriptor();
        tool.id = key<ToolTypeId>("test.file_segmenter");
        const auto image_id = key<InputId>("image");
        const auto roi_id = key<ParameterId>("roi");
        Node segmenter{id<NodeId>(), "File ROI", ToolConfiguration{tool.id, tool.config_version},
            {{image_id, {ScopedInputReference{id<WorkflowId>(), {}, image_id, {}}}},
             {roi_id, {take(ConfigValue::region2d(roi))}}}, {{declared, reference}}};
        auto requirement = std::ranges::find(tool.resources, *tool.region_inputs->mask_resource, &ResourceRequirement::slot);
        check(requirement != tool.resources.end(), "The temporary segmenter declares a file mask.");
        requirement->slot = declared;
        tool.region_inputs->mask_resource = declared;
        const std::array registrations{visionpro::tools::vision::threshold_registration(tool)};
        const Fixture custom{take(ToolRegistry::create(registrations)), tool.id};
        auto draft = custom.solution(input, {segmenter});
        draft.resources = model.resources;
        const auto& flow = draft.workflows.front();
        take(validate_edited_binding(draft, flow, flow.nodes.front(), roi_id, custom.registry.descriptors()));
        take(validate_solution(draft, custom.registry.descriptors()));
        const auto invoked = accepted(custom.execute(draft, input, take(FileResourceProvider::create(draft, file.directory))));
        const auto completed = take(invoked.inspect());
        const auto& recorded = progress_of(completed, '1');
        check(completed.status == ExecutionStatus::Succeeded && recorded.resources.size() == 1
            && recorded.resources.front().slot == declared && recorded.resources.front().reference == reference,
            "A file ROI must execute and trace the resource under its declared slot.");
        expect_pixels(produced(result_of(invoked, recorded), "roi_mask").as_raster_mask()->pixels, members);
    }

    // A retained mask slot must work for each value of a subscribed shield input.
    const auto shield = key<InputId>("shield_source");
    const auto port = key<InputId>("image");
    auto full = region(camera(), FullImageRegion{});
    const auto producer = fixture.node(full, 128, "Binary", '2');
    const RegionDefinition inherited{id<RegionId>('2'), camera(), pixels,
        InheritedRegion{id<WorkflowId>(), producer.id, key<OutputId>("effective_roi"), camera(), pixels}, {}};
    Node consumer{id<NodeId>(), "Shield consumer", ToolConfiguration{fixture.type, threshold_config_version},
        {{port, {ScopedInputReference{id<WorkflowId>(), {}, port, {}}}},
         {key<ParameterId>("roi"), {take(ConfigValue::region2d(inherited))}},
         {shield, {ScopedInputReference{id<WorkflowId>(), {}, shield, {}}}}}};
    consumer.resources.push_back({slot, reference});
    auto dynamic = fixture.solution(input, {producer, consumer}, {{id<ControlLinkId>(), producer.id, {}, consumer.id}});
    dynamic.resources = model.resources;
    auto& ports = dynamic.workflows.front().interface.inputs;
    ports.push_back({shield, "Shields", DataType::string()});
    ports.back().binding.allowed_sources = {BindingSourceKind::PublicInput};
    const auto provider = take(FileResourceProvider::create(dynamic, file.directory));
    const auto verify_shield = [&](const RegionDefinition& definition, std::span<const unsigned char> expected) {
        const auto text = take(encode_shield_regions(definition));
        const auto invocation = accepted(fixture.execute(dynamic, input, provider, nullptr, text));
        const auto completed = take(invocation.inspect());
        check(completed.status == ExecutionStatus::Succeeded, "The shield subscription consumes a file only when needed.");
        const auto output = result_of(invocation, progress_of(completed, '1'));
        expect_pixels(produced(output, "roi_mask").as_raster_mask()->pixels, expected);
    };
    constexpr unsigned char none[]{255, 255, 255, 255}, geometry[]{0, 255, 255, 255}, file_members[]{255, 255, 0, 0};
    verify_shield(full, none);
    full.exclusions.push_back(RegionPrimitive{camera(), pixels, AxisAlignedRect{0, 0, 1, 1}});
    verify_shield(full, geometry);
    full.exclusions.front() = roi.source;
    verify_shield(full, file_members);
}

Binding integer(std::string_view name, int value)
{ return {key<ParameterId>(name), {ConfigValue::integer(value)}}; }

Binding real(std::string_view name, double value)
{ return {key<ParameterId>(name), {take(ConfigValue::real(value))}}; }

RunHandle run_binarization(const Fixture& fixture, const ImageFrame& input, const RegionDefinition& roi,
    std::string_view method, std::vector<Binding> settings, const ImageFrame* mask, std::uint32_t version)
{
    const auto port = key<InputId>("image");
    settings.push_back({port, {ScopedInputReference{id<WorkflowId>(), {}, port, {}}}});
    const BindingTarget roi_target{key<ParameterId>("roi")};
    if (std::ranges::find(settings, roi_target, &Binding::target) == settings.end()) {
        settings.push_back({roi_target, {take(ConfigValue::region2d(roi))}});
    }
    settings.push_back(fixture.choice("method", method));
    const auto mask_port = key<InputId>("mask_source");
    if (mask) {
        settings.push_back(fixture.choice("roi_mode", "Image"));
        settings.push_back({mask_port, {ScopedInputReference{id<WorkflowId>(), {}, mask_port, {}}}});
    }
    Node node{id<NodeId>(), "Binarization", ToolConfiguration{fixture.type, version}, std::move(settings), {}};
    auto model = fixture.solution(input, {std::move(node)});
    if (mask) {
        auto declaration = model.workflows.front().interface.inputs.front();
        declaration.id = mask_port;
        model.workflows.front().interface.inputs.push_back(std::move(declaration));
        if (mask->image.coordinate_frame() != input.image.coordinate_frame()) {
            model.coordinates.push_back(coordinates(mask->image.coordinate_frame()));
        }
        if (const auto* primary = std::get_if<RegionPrimitive>(&roi.source)) {
            if (const auto* file = std::get_if<MaskConfig>(&primary->geometry)) {
                model.workflows.front().nodes.front().resources.push_back({key<SchemaId>("mask"), file->resource});
                model.resources.push_back({file->resource.id, "Inactive geometric mask", ResourceKind::Mask, ExternalFileResource{
                    {PathBase::SolutionDirectory, "missing-geometric-mask.png", {}}, ResourceReadPolicy::PerInvocation, {}, {}}});
            }
        }
    }
    return accepted(fixture.execute(model, input, {}, mask));
}

NodeResult binarize(const Fixture& fixture, const ImageFrame& input, const RegionDefinition& roi,
    std::string_view method, std::vector<Binding> settings = {}, const ImageFrame* mask = nullptr,
    std::uint32_t version = threshold_config_version)
{
    const auto run = run_binarization(fixture, input, roi, method, std::move(settings), mask, version);
    const auto progress = take(run.inspect());
    const auto& node_progress = progress_of(progress, '1');
    if (!node_progress.invocation && !progress.diagnostics.empty()) {
        throw std::runtime_error(std::string(method) + ": " + error_text(progress.diagnostics.front()));
    }
    return result_of(run, node_progress);
}

void interval_and_masks(const Fixture& fixture)
{
    constexpr unsigned char source[]{20, 49, 50, 100, 150, 151, 220, 17};
    auto input = image({8, 1, 8, mono8}, source);
    input.frame = FrameId{id<ResourceId>(), 37};
    input.acquisition = ImageAcquisitionInfo{"camera-A", "device", 37};
    auto roi = region(camera(), AxisAlignedRect{1, 0, 6, 1});
    roi.exclusions.push_back(RegionPrimitive{camera(), MeasurementUnit::Pixel, AxisAlignedRect{3, 0, 1, 1}});
    const auto result = binarize(fixture, input, roi, "Hard", {integer("low_threshold", 50), integer("high_threshold", 150),
        fixture.choice("outside", "Original")});
    constexpr unsigned char expected[]{20, 0, 255, 100, 255, 0, 0, 17}, membership[]{0, 255, 255, 0, 255, 255, 255, 0};
    expect_pixels(produced(result, "binary").as_image()->image, expected);
    expect_pixels(produced(result, "mask_image").as_image()->image, membership);
    check(produced(result, "binary").as_image()->acquisition == input.acquisition
        && produced(result, "mask_image").as_image()->acquisition == input.acquisition,
        "Both result images preserve the source frame acquisition metadata.");
    expect_pixels(input.image, source);
    check(std::ranges::equal(*produced(result, "image_data").as_binary(), expected), "Image bytes match the composed image.");
    check(*produced(result, "image_width").as_int64() == 8 && *produced(result, "mask_height").as_int64() == 1
        && *produced(result, "pixel_format").as_int64() == 17301505 && *produced(result, "module_status").as_int64() == 1
        && *produced(result, "elapsed_ms").as_float64() >= 0, "Image metadata and per-invocation status are published.");
    const auto inverse = binarize(fixture, input, roi, "Hard", {integer("low_threshold", 150), integer("high_threshold", 50)});
    constexpr unsigned char inverted[]{0, 255, 0, 0, 0, 255, 255, 0};
    expect_pixels(produced(inverse, "binary").as_image()->image, inverted);
    const auto equal = binarize(fixture, input, region(camera(), FullImageRegion{}), "Hard",
        {integer("low_threshold", 100), integer("high_threshold", 100)});
    constexpr unsigned char single[]{0, 0, 0, 255, 0, 0, 0, 0};
    expect_pixels(produced(equal, "binary").as_image()->image, single);
}

void local_and_automatic(const Fixture& fixture)
{
    constexpr unsigned char flat[]{80, 80, 255, 80, 80};
    const auto input = image({5, 1, 5, mono8}, flat);
    auto roi = region(camera(), FullImageRegion{});
    roi.exclusions.push_back(RegionPrimitive{camera(), pixels, AxisAlignedRect{2, 0, 1, 1}});
    constexpr unsigned char white[]{255, 255, 0, 255, 255}, black[]{0, 0, 0, 0, 0};
    for (auto method : {"Mean", "Gaussian"}) {
        for (std::string_view compare : {"GreaterEqual", "LessEqual", "Equal", "NotEqual"}) {
            std::vector<Binding> parameters{fixture.choice("comparison", compare)};
            if (std::string_view(method) == "Mean") {
                parameters.push_back(integer("kernel_width", 15));
                parameters.push_back(integer("kernel_height", 16));
            }
            const auto result = binarize(fixture, input, roi, method, parameters);
            expect_pixels(produced(result, "binary").as_image()->image, compare == "NotEqual" ? std::span{black} : std::span{white});
        }
        constexpr unsigned char point[]{100, 100, 100, 100, 10, 100, 100, 100, 100};
        const auto point_image = image({3, 3, 3, mono8}, point);
        const auto result = binarize(fixture, point_image, region(camera(), FullImageRegion{}), method,
            {fixture.choice("comparison", "LessEqual"), integer("offset", -50)});
        constexpr unsigned char point_mask[]{0, 0, 0, 0, 255, 0, 0, 0, 0};
        expect_pixels(produced(result, "binary").as_image()->image, point_mask);
    }
    constexpr unsigned char otsu[]{10, 11, 12, 13, 255, 255, 255, 255};
    const auto auto_result = binarize(fixture, image({8, 1, 8, mono8}, otsu),
        region(camera(), AxisAlignedRect{0, 0, 4, 1}), "Auto");
    constexpr unsigned char split[]{0, 0, 255, 255, 0, 0, 0, 0};
    expect_pixels(produced(auto_result, "binary").as_image()->image, split);
    const auto bad = binarize(fixture, input, roi, "Gaussian", {integer("gaussian_kernel", 4)});
    const auto* absent = bad.output(key<OutputId>("binary"));
    check(bad.data().status == ExecutionStatus::Failed && *produced(bad, "module_status").as_int64() == 0
        && (!absent || !std::holds_alternative<DataValue>(absent->content)),
        "Invalid Gaussian parameters report failure with no stale image.");
}

void dynamic_mask(const Fixture& fixture)
{
    constexpr unsigned char gray[]{20, 100, 200, 120, 170}, mask_bytes[]{1, 255, 0, 2, 255};
    const auto input = image({5, 1, 5, mono8}, gray);
    const auto mask = image({5, 1, 5, mono8}, mask_bytes);
    auto roi = region(camera(), AxisAlignedRect{0, 0, 1, 1});
    roi.exclusions.push_back(RegionPrimitive{camera(), pixels, AxisAlignedRect{3, 0, 1, 1}});
    const std::vector<Binding> settings{integer("low_threshold", 50), integer("high_threshold", 180),
        fixture.choice("outside", "Original"), {key<ParameterId>("output_mask"), {ConfigValue::boolean(false)}}};
    const auto result = binarize(fixture, input, roi, "Hard", settings, &mask);
    constexpr unsigned char output[]{0, 255, 200, 120, 255}, members[]{255, 255, 0, 0, 255};
    expect_pixels(produced(result, "binary").as_image()->image, output);
    expect_pixels(produced(result, "roi_mask").as_raster_mask()->pixels, members);
    expect_pixels(mask.image, mask_bytes);
    for (const auto field : {"mask_image", "mask_width", "mask_height", "mask_pixel_format", "effective_roi"}) {
        check(!result.output(key<OutputId>(field)), "Disabled mask outputs and unrepresentable geometry are not published.");
    }
    check(std::holds_alternative<NotProduced>(result.output(key<OutputId>("detection_box"))->content)
        && !produced(result, "shield_string").as_string()->empty(), "Image ROI keeps shield geometry and has no synthetic detection box.");
    auto stale = roi;
    stale.source = InheritedRegion{id<WorkflowId>(), id<NodeId>('9'), key<OutputId>("effective_roi"), camera(), pixels};
    const auto roi_id = key<ParameterId>("roi");
    Node draft{id<NodeId>(), "Image ROI", ToolConfiguration{fixture.type, threshold_config_version},
        {fixture.choice("roi_mode", "Image"), {roi_id, {take(ConfigValue::region2d(stale))}}}};
    auto partial = fixture.solution(input, {draft});
    auto& flow = partial.workflows.front();
    auto& edited = flow.nodes.front();
    take(validate_edited_binding(partial, flow, edited, roi_id, fixture.registry.descriptors()));
    check(std::get<ConfigValue>(edited.bindings.back().sources.front()).as_region2d() != nullptr,
        "Checking shields preserves the draft's unwrapped geometric ROI.");
    edited.bindings.front() = fixture.choice("roi_mode", "Geometry");
    check(std::holds_alternative<Diagnostic>(validate_edited_binding(partial, flow, edited, roi_id, fixture.registry.descriptors())),
        "Switching back to geometry must check the original inherited source.");
    const auto missing_primary = binarize(fixture, input, stale, "Hard", settings, &mask);
    expect_pixels(produced(missing_primary, "binary").as_image()->image, output);
    check(std::holds_alternative<InheritedRegion>(stale.source),
        "The inactive geometric source is preserved in the draft and never resolved as a dependency.");
    auto whole_region = settings;
    whole_region.push_back({key<ParameterId>("roi"), {
        OutputReference{id<WorkflowId>(), id<NodeId>('9'), key<OutputId>("effective_roi"), {}}}});
    const auto unavailable = binarize(fixture, input, roi, "Hard", whole_region, &mask);
    constexpr unsigned char unshielded[]{0, 255, 200, 255, 255};
    expect_pixels(produced(unavailable, "binary").as_image()->image, unshielded);
    const ResourceReference file{id<ResourceId>('8'), ResourceKind::Mask, {}};
    stale.source = RegionPrimitive{camera(), pixels,
        MaskConfig{file, camera(), 5, 1, mono8, {camera(), 5, 1, {}, MaskSampling::None}, {}}};
    const auto missing_file = binarize(fixture, input, stale, "Hard", settings, &mask);
    expect_pixels(produced(missing_file, "binary").as_image()->image, output);
    auto geometric_shields = settings;
    geometric_shields.push_back({key<InputId>("shield_source"), {take(ConfigValue::string(take(encode_shield_regions(roi))))}});
    const auto dormant_file = binarize(fixture, input, stale, "Hard", geometric_shields, &mask);
    expect_pixels(produced(dormant_file, "binary").as_image()->image, output);

    const auto rejects_mask = [&](const ImageFrame& invalid, ErrorCode expected) {
        const auto run = run_binarization(fixture, input, roi, "Hard", {}, &invalid, threshold_config_version);
        const auto progress = take(run.inspect());
        const auto& node = progress_of(progress, '1');
        check(progress.status == ExecutionStatus::Failed, "An invalid mask fails the workflow.");
        expect_code(progress, expected, id<NodeId>(), [](const DiagnosticLocation& location) {
            return location.input == key<InputId>("mask_source");
        });
        if (expected == ErrorCode::UnsupportedPixelFormat) {
            check(!node.invocation && progress.call_order.empty(), "Unsupported mask formats fail at binding before dispatch.");
        } else {
            const auto failed = result_of(run, node);
            check(failed.data().status == ExecutionStatus::Failed && *produced(failed, "module_status").as_int64() == 0,
                "Mask size, coordinates and empty-policy errors yield a failed invocation.");
        }
    };
    rejects_mask(image({4, 1, 4, mono8}, mask_bytes), ErrorCode::InvalidMask);
    const auto foreign = key<CoordinateSystemId>("s44.other");
    rejects_mask({take(ImageHandle::copy({5, 1, 5, mono8}, std::as_bytes(std::span{mask_bytes}), foreign))},
        ErrorCode::CoordinateMismatch);
    constexpr unsigned char rgb[15]{}, empty[5]{};
    rejects_mask(image({5, 1, 15, {PixelDepth::UInt8, ChannelOrder::RGB}}, rgb), ErrorCode::UnsupportedPixelFormat);
    const auto blank = image({5, 1, 5, mono8}, empty);
    rejects_mask(blank, ErrorCode::EmptyRegion);
    roi.empty_policy = EmptyRegionPolicy::ValidEmptyOutput;
    const auto permitted = binarize(fixture, input, roi, "Hard", settings, &blank);
    expect_pixels(produced(permitted, "binary").as_image()->image, gray);
}

void image_roi_by_descriptor()
{
    auto tool = visionpro::tools::vision::threshold_descriptor();
    tool.id = key<ToolTypeId>("test.segmentation");
    const std::array registrations{visionpro::tools::vision::threshold_registration(tool)};
    const Fixture fixture{take(ToolRegistry::create(registrations)), tool.id};

    constexpr unsigned char bytes[]{255, 0, 255, 255};
    const auto input = image({4, 1, 4, mono8}, bytes);
    auto roi = region(camera(), FullImageRegion{});
    roi.source = InheritedRegion{id<WorkflowId>(), id<NodeId>('9'), key<OutputId>("effective_roi"), camera(), pixels};
    roi.exclusions.push_back(RegionPrimitive{camera(), pixels, AxisAlignedRect{2, 0, 1, 1}});
    const auto original = take(ConfigValue::region2d(roi));
    const auto target = key<ParameterId>("roi");
    const ScopedInputReference source{id<WorkflowId>(), {}, key<InputId>("image"), {}};
    Node node{id<NodeId>(), "Test segmenter", ToolConfiguration{tool.id, tool.config_version},
        {fixture.choice("roi_mode", "Image"), {source.input, {source}}, {key<InputId>("mask_source"), {source}},
            {target, {original}}}};
    const auto draft = fixture.solution(input, {node});
    const auto& flow = draft.workflows.front();
    take(validate_edited_binding(draft, flow, flow.nodes.front(), target, fixture.registry.descriptors()));
    take(validate_solution(draft, fixture.registry.descriptors()));

    // The full template lists both modes. Only a selected image mode has to accept projected shields.
    auto active = specialize_tool(tool, node);
    active.specialize = nullptr;
    take(validate_descriptor(active));
    take(validate_edited_binding(draft, flow, node, target, std::span{&active, 1}));
    take(validate_solution(draft, std::span{&active, 1}));
    auto broken = tool;
    broken.specialize = [](ToolDescriptor&, std::span<const FixedToolParameter>, std::span<const ToolResourceBinding>) {};
    take(validate_descriptor(broken));
    const auto invalid = std::span{&broken, 1};
    const auto rejects_projection = [&](const auto& checked) {
        const auto* error = std::get_if<Diagnostic>(&checked);
        check(error && error->code == ErrorCode::InvalidDescriptor && error->location.node == node.id
            && error->location.tool == tool.id && error->location.parameter == target
            && error->location.input == tool.region_inputs->mask_image,
            "An incompatible active image ROI must identify the descriptor, node, parameter and mask port before conversion.");
    };
    rejects_projection(validate_edited_binding(draft, flow, node, target, invalid));
    rejects_projection(validate_solution(draft, invalid));
    const SnapshotIdentity identity{id<SolutionSessionId>(), take(RuntimeIdFactory::from_value<ConfigSnapshotId>(1))};
    rejects_projection(ConfigSnapshot::capture(draft, invalid, identity));
    rejects_projection(ToolExecutionConfiguration::create({identity.session, identity.snapshot, flow.id, node.id, broken, {}, {}}));
    active.region_capabilities->shapes = {RegionShapeKind::AxisAlignedRect};
    const auto restricted = validate_descriptor(active);
    const auto* error = std::get_if<Diagnostic>(&restricted);
    check(error && error->code == ErrorCode::InvalidDescriptor && error->location.parameter == target,
        "The active ROI must support the full-image base used to retain local shields.");
    check(std::get<ConfigValue>(flow.nodes.front().bindings.back().sources.front()) == original,
        "Rejected projection must leave the stored geometry and shields intact.");

    // Matching field names alone must leave the inherited source active.
    const ToolDescriptor plain{tool.id, tool.display_name, tool.config_version, tool.schema,
        tool.parameters, tool.inputs, tool.outputs};
    const auto unprojected = validate_edited_binding(draft, flow, flow.nodes.front(), target, std::span{&plain, 1});
    const auto* missing = std::get_if<Diagnostic>(&unprojected);
    check(missing && missing->code == ErrorCode::UnknownTarget, "A tool without image ROI must validate its geometric source.");

    const auto directory = fs::temp_directory_path() / ("vp-roi-" + take(IdFactory::generate<MessageId>()).to_string());
    check(fs::create_directory(directory), "Create an isolated ROI solution directory.");
    struct Cleanup {
        fs::path path;
        ~Cleanup() { std::error_code ignored; fs::remove_all(path, ignored); }
    } cleanup{directory};
    take(write_new_solution(directory, draft));
    auto reopened = take(load_solution(directory, fixture.registry)).solution();
    const auto run = accepted(fixture.execute(reopened, input));
    const auto progress = take(run.inspect());
    check(progress.status == ExecutionStatus::Succeeded, "Image ROI ignores the unavailable geometric source.");
    const auto result = result_of(run, progress_of(progress, '1'));
    constexpr unsigned char members[]{255, 0, 0, 255};
    expect_pixels(produced(result, "roi_mask").as_raster_mask()->pixels, members);

    auto& restored = reopened.workflows.front();
    auto& edited = restored.nodes.front();
    const auto saved = std::ranges::find(edited.bindings, BindingTarget{target}, &Binding::target);
    check(saved != edited.bindings.end() && saved->sources == std::vector<BindingSource>{original},
        "Save, reload and execution preserve the inactive geometric source and its shield.");
    const auto requires_primary = [&] {
        const auto checked = validate_edited_binding(reopened, restored, edited, target, fixture.registry.descriptors());
        const auto* issue = std::get_if<Diagnostic>(&checked);
        return issue && issue->code == ErrorCode::UnknownTarget;
    };
    edited.bindings.push_back(fixture.choice("method", "Legacy"));
    check(requires_primary(), "Legacy mode ignores a dormant image ROI choice.");
    edited.bindings.pop_back();
    const auto geometry = fixture.choice("roi_mode", "Geometry");
    const auto mode = std::ranges::find(edited.bindings, geometry.target, &Binding::target);
    check(mode != edited.bindings.end(), "Reload preserves the image ROI choice.");
    *mode = geometry;
    check(requires_primary(), "Geometry mode must resolve the original source again.");
}

void image_roi_none(const Fixture& fixture)
{
    constexpr unsigned char full[]{255, 255, 255, 255}, shielded[]{0, 255, 255, 255};
    const auto input = image({2, 2, 2, mono8}, full);
    auto tool = visionpro::tools::vision::threshold_descriptor();
    tool.id = key<ToolTypeId>("test.optional_segmenter");
    const ScopedInputReference source{id<WorkflowId>(), {}, key<InputId>("image"), {}};
    Node node{id<NodeId>(), "Optional ROI", ToolConfiguration{tool.id, tool.config_version},
        {fixture.choice("roi_mode", "Image"), {source.input, {source}}, {key<InputId>("mask_source"), {source}}}};
    tool = specialize_tool(tool, node);
    tool.specialize = nullptr;
    const auto target = tool.region_inputs->region;
    const auto field = std::ranges::find(tool.parameters, target, &ParameterDescriptor::id);
    check(field != tool.parameters.end() && field->type == DataType::optional(DataType::region2d()),
        "The image ROI receives optional local shields.");
    auto local = region(camera(), FullImageRegion{});
    local.exclusions.push_back(RegionPrimitive{camera(), pixels, AxisAlignedRect{0, 0, 1, 1}});
    field->default_value = ConfigValue::some(take(ConfigValue::region2d(local)));
    const auto unbound = fixture.solution(input, {node});
    const auto none = ConfigValue::none(DataType::region2d());
    node.bindings.push_back({target, {none}});
    const auto cleared = fixture.solution(input, {node});
    const auto verify = [&](bool explicit_none, std::span<const unsigned char> expected) {
        const auto& draft = explicit_none ? cleared : unbound;
        const std::array registrations{visionpro::tools::vision::threshold_registration(tool)};
        const Fixture custom{take(ToolRegistry::create(registrations)), tool.id};
        const auto& flow = draft.workflows.front();
        take(validate_edited_binding(draft, flow, flow.nodes.front(), target, custom.registry.descriptors()));
        take(validate_solution(draft, custom.registry.descriptors()));
        const auto run = accepted(custom.execute(draft, input));
        if (explicit_none) {
            const auto& saved = run.request().snapshot().solution().workflows.front().nodes.front();
            const auto binding = std::ranges::find(saved.bindings, BindingTarget{target}, &Binding::target);
            check(binding != saved.bindings.end() && binding->sources == std::vector<BindingSource>{none},
                "Projection must preserve an explicit None in the execution snapshot.");
        }
        const auto progress = take(run.inspect());
        check(progress.status == ExecutionStatus::Succeeded, "The active image ROI executes with its selected shields.");
        const auto result = result_of(run, progress_of(progress, '1'));
        expect_pixels(produced(result, "roi_mask").as_raster_mask()->pixels, expected);
    };
    verify(false, shielded);
    verify(true, full);
    auto invalid = cleared;
    auto& sources = invalid.workflows.front().nodes.front().bindings.back().sources;
    sources.clear();
    const auto rejects_sources = [&] {
        const auto result = validate_solution(invalid, std::span{&tool, 1});
        const auto* failure = std::get_if<Diagnostic>(&result);
        return failure && failure->code == ErrorCode::InvalidBinding && failure->location.parameter == target;
    };
    check(rejects_sources(), "An empty source list must not silently use the default ROI.");
    sources = {none, none};
    check(rejects_sources(), "Multiple sources must not silently use the default ROI.");
    field->binding.allow_bound_none = false;
    const auto forbidden = validate_solution(cleared, std::span{&tool, 1});
    const auto* rejected = std::get_if<Diagnostic>(&forbidden);
    check(rejected && rejected->code == ErrorCode::InputUnavailable && rejected->location.parameter == target,
        "A forbidden explicit None cannot silently fall back to the default shields.");
    field->binding.allow_bound_none = true;
    field->required = true;
    field->default_value.reset();
    verify(true, full);
    const auto missing = validate_solution(unbound, std::span{&tool, 1});
    const auto* absent = std::get_if<Diagnostic>(&missing);
    check(absent && absent->code == ErrorCode::MissingRequiredValue && absent->location.parameter == target,
        "A required optional ROI still needs a binding.");
}

void sauvola_and_geometry(const Fixture& fixture)
{
    const auto full = region(camera(), FullImageRegion{});
    const auto center = [&](std::span<const unsigned char> source, std::string_view polarity) {
        const auto result = binarize(fixture, image({3, 3, 3, mono8}, source), full, "Sauvola",
            {integer("sauvola_width", 3), integer("sauvola_height", 3), real("k", .2), real("r", 100),
             fixture.choice("polarity", polarity)});
        return produced(result, "image_data").as_binary()->at(4);
    };
    constexpr unsigned char dark[]{70,70,70,100,70,130,130,130,130}, bright[]{70,70,70,100,130,70,130,130,130};
    constexpr unsigned char zero[9]{};
    check(center(dark, "Bright") == 0 && center(bright, "Bright") == 255
        && center(dark, "Dark") == 255 && center(bright, "Dark") == 0
        && center(zero, "Dark") == 0 && center(zero, "Bright") == 0, "Sauvola uses both strict polarities.");
    const auto sample = image({3, 3, 3, mono8}, dark);
    const auto old = binarize(fixture, sample, full, "Sauvola",
        {integer("kernel_width", 3), integer("kernel_height", 3), real("r", 100)}, nullptr, 2);
    const auto independent = binarize(fixture, sample, full, "Sauvola",
        {integer("kernel_width", 1), integer("kernel_height", 1), integer("sauvola_width", 3), integer("sauvola_height", 3),
         real("r", 100)});
    check(*produced(old, "image_data").as_binary() == *produced(independent, "image_data").as_binary()
        && produced(independent, "image_data").as_binary()->at(4) == 0, "v2 windows migrate and new mean settings do not alter Sauvola.");

    std::array<unsigned char, 81> ones{};
    ones.fill(255);
    const auto input = image({9, 9, 9, mono8}, ones);
    auto box = region(camera(), RotatedRect{4, 4, 3, 2, std::numbers::pi / 6});
    box.exclusions.push_back(RegionPrimitive{camera(), pixels, PolygonRegion{{{3,3}, {4,3}, {4,4}}}});
    const auto result = binarize(fixture, input, box, "Auto");
    const auto& rectangle = produced(result, "detection_box");
    check(std::abs(*rectangle.field(key<FieldId>("angle"))->as_float64() - 30) < 1e-9
        && *rectangle.field(key<FieldId>("width"))->as_float64() == 3, "Box angle is clockwise degrees.");
    const auto& polygon = produced(result, "shield_polygons").elements()->at(0);
    check(polygon.type().schema_id() == key<SchemaId>("visionpro.image.threshold.polygon")
        && polygon.type().schema_version() == 1, "Shield polygon records keep their published schema identity.");
    check(*polygon.field(key<FieldId>("count"))->as_int64() == 3
        && polygon.field(key<FieldId>("points"))->elements()->at(2).as_point2d()->x == 4, "Shield vertices preserve drawing order.");
    auto polygon_roi = region(camera(), PolygonRegion{{{1,1}, {7,1}, {7,7}, {1,7}}});
    polygon_roi.exclusions.push_back(RegionPrimitive{camera(), pixels, AxisAlignedRect{1, 1, 1, 1}});
    const auto polygon_result = binarize(fixture, input, polygon_roi, "Hard",
        {{key<InputId>("shield_source"), {take(ConfigValue::string(*produced(result, "shield_string").as_string()))}}});
    auto both = polygon_roi.exclusions;
    both.insert(both.end(), box.exclusions.begin(), box.exclusions.end());
    check(*produced(polygon_result, "polygon_string").as_string() == "1,1,7,1,7,7,1,7"
        && produced(polygon_result, "effective_roi").as_region2d()->exclusions == both,
        "A downstream node combines its local shield with the inherited shield in the original image frame.");
    const auto shield_id = key<InputId>("shield_source");
    const std::string_view mismatch = R"({"version":1,"coordinate_frame":"other","unit":"pixel","exclusions":[]})";
    for (auto text : {std::string_view{"invalid shield"}, mismatch}) {
        const auto failed = binarize(fixture, input, polygon_roi, "Hard", {{shield_id, {take(ConfigValue::string(text))}}});
        check(failed.data().status == ExecutionStatus::Failed
            && std::ranges::any_of(failed.data().diagnostics, [&](const auto& issue) {
                return issue.location.input == shield_id && (text != mismatch || issue.code == ErrorCode::CoordinateMismatch);
            }), "Malformed and foreign-frame shields fail at the shield_source input.");
    }
    const auto ring_result = binarize(fixture, input, region(camera(), SectorRingRegion{4, 4, 1, 3, 0, std::numbers::pi}), "Auto");
    const auto& annulus = produced(ring_result, "roi_annulus");
    check(*annulus.field(key<FieldId>("inner_diameter"))->as_float64() == 2
        && *annulus.field(key<FieldId>("outer_diameter"))->as_float64() == 6
        && *annulus.field(key<FieldId>("sweep_angle"))->as_float64() == 180, "Annulus exports diameters and degrees.");
}

void geometry_across_runs(const Fixture& fixture)
{
    constexpr std::array<unsigned char, 32 * 32> black{};
    const auto input = image({32, 32, 32, mono8}, black);
    const auto image_id = key<InputId>("image"), shape_id = key<InputId>("shape");
    const auto flow = id<WorkflowId>();
    const Binding image_binding{image_id, {ScopedInputReference{flow, {}, image_id, {}}}};
    const auto roi = key<ParameterId>("roi");
    const ToolConfiguration config{fixture.type, threshold_config_version};
    const Node producer{id<NodeId>(), "Measure ROI", config,
        {image_binding, {roi, {ScopedInputReference{flow, {}, shape_id, {}}}}}, {}};
    const OutputReference width{flow, producer.id, key<OutputId>("detection_box"), {FieldSelection{key<FieldId>("width")}}};
    const RegionDefinition inherited{id<RegionId>('2'), camera(), pixels,
        InheritedRegion{flow, producer.id, key<OutputId>("effective_roi"), camera(), pixels}, {}};
    const auto sigma = key<ParameterId>("sigma");
    const Node consumer{id<NodeId>('2'), "Use ROI and box width", config,
        {image_binding, {roi, {take(ConfigValue::region2d(inherited))}}, fixture.choice("method", "Gaussian"), {sigma, {width}}}, {}};
    auto model = fixture.solution(input, {producer, consumer}, {{id<ControlLinkId>(), producer.id, {}, consumer.id}});
    InputDescriptor shape{shape_id, "Shape", DataType::region2d()};
    shape.binding.allowed_sources = {BindingSourceKind::PublicInput};
    shape.semantics = {pixels, camera()};
    model.workflows.front().interface.inputs.push_back(shape);
    const auto engine = take(WorkflowEngine::create(fixture.registry));
    const auto snapshot = take(ConfigSnapshot::capture(model, fixture.registry.descriptors(),
        {engine->session(), take(RuntimeIdFactory::from_value<ConfigSnapshotId>(1))}));
    const auto submit = [&](const RegionDefinition& shape_value) {
        const auto request = take(RunRequest::create(snapshot, WorkflowTarget{flow},
            {{image_id, take(DataValue::image(input))}, {shape_id, take(DataValue::region2d(shape_value))}},
            {TriggerKind::Manual, key<SchemaId>("geometry.test")}));
        const auto run = accepted(engine->submit(request));
        const auto settled = take(run.wait(RunWaitTarget::Quiescence, std::chrono::steady_clock::now() + 5s));
        check(settled.outcome == RunWaitOutcome::Satisfied, "Geometry workflow reaches quiescence.");
        return run;
    };

    auto rectangle = region(camera(), AxisAlignedRect{1, 1, 2, 4});
    auto& correction = std::get<RegionPrimitive>(rectangle.source).transform;
    correction = Transform2D{camera(), camera(), pixels, pixels, TransformModel::Affine, {0, -1, 10, 1, 0, 20, 0, 0, 1}};
    const auto first = submit(rectangle);
    const auto before = take(first.inspect());
    if (!before.diagnostics.empty()) { throw std::runtime_error(error_text(before.diagnostics.front())); }
    check(before.status == ExecutionStatus::Succeeded, "Both geometry producer and subscriber succeed.");
    const auto original = result_of(first, progress_of(before, '1'));
    const auto copied = result_of(first, progress_of(before, '2'));
    const auto& box = produced(original, "detection_box");
    check(box.type().schema_id() == key<SchemaId>("visionpro.image.threshold.box") && box.type().schema_version() == 1
        && *box.field(key<FieldId>("center"))->as_point2d() == Point2D{camera(), pixels, 7, 22}
        && std::abs(*box.field(key<FieldId>("angle"))->as_float64() - 90) < 1e-9
        && produced(copied, "detection_box") == box, "Inherited box retains its once-transformed center, frame, units and angle.");
    expect_pixels(produced(original, "binary").as_image()->image, black);
    check(*produced(original, "module_status").as_int64() == 1 && original.data().judgement == Judgement::NotEvaluated,
        "All-black pixels and a successful invocation have independent meanings.");

    correction->matrix = {1, 1, 0, 0, 1, 0, 0, 0, 1};
    const auto second = submit(rectangle);
    const auto after = take(second.inspect());
    const auto sheared = result_of(second, progress_of(after, '1'));
    check(sheared.data().status == ExecutionStatus::Succeeded && sheared.data().identity.run != original.data().identity.run
        && std::get<NotProduced>(sheared.output(key<OutputId>("detection_box"))->content).reason == OutputAbsenceReason::ConditionNotMet,
        "A shear leaves the image operation valid and makes the rotated-box record unavailable in this run.");
    check(after.status == ExecutionStatus::Failed && !progress_of(after, '2').invocation,
        "The subscriber does not run with the previous box width.");
    expect_code(after, ErrorCode::InputUnavailable, consumer.id, [&](const DiagnosticLocation& l) { return l.parameter == sigma; });
    const auto archived = result_of(first, progress_of(before, '1'));
    check(*take(project_output_value(archived, width)).as_float64() == 2, "The first run still resolves its own nested width.");
}

void annulus_representation(const Fixture& fixture)
{
    constexpr std::array<unsigned char, 16 * 16> gray{};
    const auto input = image({16, 16, 16, mono8}, gray);
    auto roi = region(camera(), SectorRingRegion{5, 5, 2, 5, std::numbers::pi / 2, std::numbers::pi});
    auto& placement = std::get<RegionPrimitive>(roi.source).transform;
    placement = Transform2D{camera(), camera(), pixels, pixels, TransformModel::Affine, {1, 0, 0, 0, -1, 14, 0, 0, 1}};
    const auto reflected = binarize(fixture, input, roi, "Hard");
    const auto& ring = produced(reflected, "roi_annulus");
    check(ring.type().schema_id() == key<SchemaId>("visionpro.image.threshold.annulus") && ring.type().schema_version() == 1
        && *ring.field(key<FieldId>("center"))->as_point2d() == Point2D{camera(), pixels, 5, 9}
        && *ring.field(key<FieldId>("inner_diameter"))->as_float64() == 4
        && *ring.field(key<FieldId>("outer_diameter"))->as_float64() == 10
        && std::abs(*ring.field(key<FieldId>("start_angle"))->as_float64() + 90) < 1e-9
        && std::abs(*ring.field(key<FieldId>("sweep_angle"))->as_float64() + 180) < 1e-9,
        "A reflected sector exports diameters in pixels and reverses its sweep in degrees.");
    placement->matrix = {1.5, 0, 0, 0, 1, 0, 0, 0, 1};
    const auto elliptical = binarize(fixture, input, roi, "Hard");
    check(elliptical.data().status == ExecutionStatus::Succeeded
        && std::get<NotProduced>(elliptical.output(key<OutputId>("roi_annulus"))->content).reason == OutputAbsenceReason::ConditionNotMet,
        "A nonuniformly scaled annulus has valid mask pixels but no exact annulus record.");
}
} // namespace

int main(int argc, char** argv)
{
    try {
        const Fixture fixture;
        if (argc == 2 && std::string_view{argv[1]} == "geometry") {
            geometry_across_runs(fixture);
            annulus_representation(fixture);
            return 0;
        }
        if (argc != 1) { throw std::runtime_error("Unknown threshold test group."); }
        threshold_edges(fixture);
        cropped_source(fixture);
        rejected_inputs_and_empty_roi(fixture);
        frozen_inheritance(fixture);
        fixed_mask(fixture);
        interval_and_masks(fixture);
        dynamic_mask(fixture);
        image_roi_by_descriptor();
        image_roi_none(fixture);
        local_and_automatic(fixture);
        sauvola_and_geometry(fixture);
        std::cout << "Real threshold workflow pixel, ROI, ownership and failure checks passed.\n";
        return 0;
    } catch (const std::exception& failure) {
        std::cerr << failure.what() << '\n';
        return 1;
    }
}
