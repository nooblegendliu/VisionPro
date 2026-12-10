#include "vision/blob_analysis_registration.hpp"
#include "vision/threshold.hpp"

#include <visionpro/core/id_factory.hpp>
#include <visionpro/core/runtime_id_factory.hpp>
#include <visionpro/core/schema_id_factory.hpp>
#include <visionpro/infrastructure/region_text.hpp>
#include <visionpro/workflow/workflow_engine.hpp>
#include <visionpro/workflow/threshold_migration.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <iostream>
#include <numbers>
#include <stdexcept>

namespace {
using namespace visionpro::core;
using namespace visionpro::workflow;
using namespace std::chrono_literals;

constexpr auto pixels = MeasurementUnit::Pixel;
constexpr PixelFormat mono{PixelDepth::UInt8, ChannelOrder::Mono};

void check(bool ok, std::string_view message)
{ if (!ok) { throw std::runtime_error(std::string(message)); } }

template<class T> T take(Result<T> value)
{
    if (const auto* issue = std::get_if<Diagnostic>(&value)) { throw std::runtime_error(issue->message); }
    return std::get<T>(std::move(value));
}
template<SchemaIdentity T> T key(std::string_view name) { return take(SchemaIdFactory::parse<T>(name)); }
template<UuidIdentity T> T id(char suffix = '1')
{
    std::string value = "00000000-0000-4000-8000-000000000000";
    value.back() = suffix;
    return take(IdFactory::parse<T>(value));
}

CoordinateSystemId frame() { return key<CoordinateSystemId>("blob.camera"); }
CoordinateFrameDefinition coordinates(CoordinateSystemId name)
{ return {name, CoordinateKind::Image, pixels, {0,0}, {1,0}, {0,-1}, Handedness::LeftHanded}; }
ImageFrame image(ImageLayout layout, std::span<const unsigned char> bytes, CoordinateSystemId space = frame())
{ return {take(ImageHandle::copy(layout, std::as_bytes(bytes), space))}; }
RegionDefinition region(RegionShape shape, char suffix = '1')
{ return {id<RegionId>(suffix), frame(), pixels, RegionPrimitive{frame(), pixels, std::move(shape)}, {}}; }
Binding from_input(std::string_view name)
{
    const auto port = key<InputId>(name);
    return {port, {ScopedInputReference{id<WorkflowId>(), {}, port, {}}}};
}
Binding local_roi(RegionDefinition roi)
{ return {key<ParameterId>("roi"), {ConfigValue::some(take(ConfigValue::region2d(std::move(roi))))}}; }
Binding placement(Transform2D transform)
{ return {key<InputId>("placement"), {ConfigValue::some(take(ConfigValue::transform2d(std::move(transform))))}}; }
Transform2D affine(std::array<double, 9> matrix)
{ return {frame(), frame(), pixels, pixels, TransformModel::Affine, matrix}; }

struct Fixture {
    ToolRegistry registry = take(ToolRegistry::create(std::array{
        visionpro::tools::vision::blob_analysis_registration(visionpro::tools::vision::blob_analysis_descriptor()),
        visionpro::tools::vision::threshold_registration(visionpro::tools::vision::threshold_descriptor())}));
    std::unique_ptr<WorkflowEngine> engine = take(WorkflowEngine::create(registry));
    ToolTypeId tool = key<ToolTypeId>("visionpro.locate.blob_analysis");
    std::uint64_t revision{};

    Binding choice(std::string_view name, std::string_view value) const
    {
        const auto& fields = registry.find_descriptor(tool)->parameters;
        const auto field = std::ranges::find(fields, key<ParameterId>(name), &ParameterDescriptor::id);
        return {field->id, {take(ConfigValue::enumeration(field->type, key<EnumMemberId>(value)))}};
    }

    Node node(char suffix, std::vector<Binding> fields = {}) const
    {
        fields.push_back(from_input("image"));
        fields.push_back(choice("threshold_method", "None"));
        return {id<NodeId>(suffix), "Blob analysis", ToolConfiguration{tool, 1}, std::move(fields), {}};
    }

    ConfigSnapshot capture(std::vector<Node> nodes, bool use_mask = false, std::vector<CoordinateSystemId> spaces = {},
        std::vector<InputDescriptor> inputs = {})
    {
        const auto add_input = [&](std::string_view name) {
            InputDescriptor input{key<InputId>(name), std::string(name), DataType::image()};
            input.binding.allowed_sources = {BindingSourceKind::PublicInput};
            inputs.push_back(std::move(input));
        };
        add_input("image");
        if (use_mask) { add_input("mask_source"); }
        Workflow flow{id<WorkflowId>(), "Blob runtime", {key<SchemaId>("blob.runtime"), 1, inputs}, std::move(nodes),
            {}, {}, {id<NodeId>('1')}};
        if (flow.nodes.size() == 2) { flow.control_links.push_back({id<ControlLinkId>(), id<NodeId>('1'), {}, id<NodeId>('2')}); }
        Solution solution{id<SolutionId>(), "Blob test", 1, 1, {std::move(flow)}, {}, {}, {}, {coordinates(frame())}, {}};
        for (auto s : spaces) { solution.coordinates.push_back(coordinates(s)); }
        return take(ConfigSnapshot::capture(solution, registry.descriptors(),
            {engine->session(), take(RuntimeIdFactory::from_value<ConfigSnapshotId>(++revision))}));
    }

    RunHandle run(const ConfigSnapshot& snapshot, const ImageFrame& input, const ImageFrame* mask = nullptr)
    {
        std::vector<RunInput> inputs{{key<InputId>("image"), take(DataValue::image(input))}};
        if (mask) { inputs.push_back({key<InputId>("mask_source"), take(DataValue::image(*mask))}); }
        const auto request = take(RunRequest::create(snapshot, WorkflowTarget{id<WorkflowId>()}, inputs,
            {TriggerKind::Manual, key<SchemaId>("blob.runtime")}));
        auto submitted = engine->submit(request);
        if (const auto* refused = std::get_if<RunRejected>(&submitted)) { throw std::runtime_error(refused->diagnostic.message); }
        auto run = std::get<RunHandle>(std::move(submitted));
        auto done = take(run.wait(RunWaitTarget::Quiescence, std::chrono::steady_clock::now() + 5s));
        check(done.outcome == RunWaitOutcome::Satisfied && done.progress.quiescent, "The workflow reached quiescence.");
        return run;
    }
};

const RunNodeProgress& call(const RunProgress& progress, char node)
{ return *std::ranges::find(progress.nodes, id<NodeId>(node), &RunNodeProgress::node); }

NodeResult result(const RunHandle& run, char node = '1')
{
    const auto state = take(run.inspect());
    const auto invocation = call(state, node).invocation;
    if (!invocation && !state.diagnostics.empty()) { throw std::runtime_error(state.diagnostics.front().message); }
    check(invocation.has_value(), "The expected node was invoked.");
    auto record = take(run.lookup(*invocation));
    check(record && record->data().identity.run == run.identity(), "Lookup resolves the requested run and call.");
    return *record;
}

const DataValue& output(const NodeResult& result, std::string_view name)
{
    const auto* slot = result.output(key<OutputId>(name));
    const auto* value = slot ? std::get_if<DataValue>(&slot->content) : nullptr;
    if (!value && !result.data().diagnostics.empty()) { throw std::runtime_error(result.data().diagnostics.front().message); }
    check(value != nullptr, std::string("Missing result ") + std::string(name));
    return *value;
}

void expect_pixels(const ImageHandle& image, std::span<const unsigned char> expected)
{ check(std::ranges::equal(image.copy_pixels(), std::as_bytes(expected)), "Pixel data matches the fixed sample."); }

void expect_failure(const RunHandle& run, ErrorCode code, std::string_view input)
{
    const auto state = take(run.inspect());
    const auto found = std::ranges::find(state.diagnostics, code, &Diagnostic::code);
    check(state.status == ExecutionStatus::Failed && found != state.diagnostics.end() && found->location.node == id<NodeId>()
        && found->location.input == key<InputId>(input), "Failure identifies the offending Blob input.");
    if (call(state, '1').invocation) {
        const auto failed = result(run);
        check(*output(failed, "module_status").as_int64() == 0
            && !std::holds_alternative<DataValue>(failed.output(key<OutputId>("items"))->content), "Failure has no valid items.");
    }
}

void transformed_inheritance(Fixture& f)
{
    std::array<unsigned char, 81> gray;
    gray.fill(20);
    const auto input = image({9,9,9,mono}, gray);
    auto primary = region(AxisAlignedRect{1,1,3,1});
    std::get<RegionPrimitive>(primary.source).transform = affine({1,0,1, 0,1,0, 0,0,1});
    const auto first = f.node('1', {local_roi(primary), placement(affine({0,-1,7, 1,0,0, 0,0,1}))});
    auto inherited = region(FullImageRegion{}, '2');
    inherited.source = InheritedRegion{id<WorkflowId>(), first.id, key<OutputId>("effective_roi"), frame(), pixels, 0,
        affine({1,0,1, 0,1,0, 0,0,1})};
    auto second = f.node('2', {local_roi(inherited), placement(affine({1,0,0, 0,1,1, 0,0,1}))});
    const auto run = f.run(f.capture({first,second}), input);
    auto producer = result(run);
    auto consumer = result(run, '2');
    std::array<unsigned char, 81> before{}, after{};
    for (int i = 0; i < 3; ++i) { before[(2 + i) * 9 + 6] = 255; after[(3 + i) * 9 + 7] = 255; }
    expect_pixels(output(producer, "roi_mask").as_raster_mask()->pixels, before);
    expect_pixels(output(consumer, "roi_mask").as_raster_mask()->pixels, after);
    const auto& center = *output(consumer, "centroids").elements()->at(0).as_point2d();
    check(center.coordinate_frame == frame() && center.x == 7 && center.y == 4
        && *output(consumer, "total_area").as_float64() == 3, "Inherited, local and placement transforms each act once.");
    const auto state = take(run.inspect());
    const auto& bindings = call(state, '2').bindings;
    const auto binding = std::ranges::find(bindings, BindingTarget{key<ParameterId>("roi")}, &RunBindingTrace::target);
    check(binding != bindings.end() && binding->regions.size() == 1
        && binding->regions[0].identity == producer.data().identity, "Region trace names the exact upstream call.");
}

void image_roi(Fixture& f)
{
    const unsigned char gray[]{0,4,7,9,11}, mask_bytes[]{1,2,0,7,1};
    const auto source = image({5,1,5,mono}, gray), mask = image({5,1,5,mono}, mask_bytes);
    auto local = region(FullImageRegion{});
    // This inactive primary has no producer. Only its local exclusion is active in image mode.
    local.source = InheritedRegion{id<WorkflowId>(), id<NodeId>('9'), key<OutputId>("effective_roi"), frame(), pixels};
    local.exclusions.push_back(RegionPrimitive{frame(), pixels, AxisAlignedRect{3,0,1,1}});
    auto remote_shields = region(FullImageRegion{}, '2');
    remote_shields.exclusions.push_back(RegionPrimitive{frame(), pixels, AxisAlignedRect{4,0,1,1}});
    const auto shield = take(visionpro::infrastructure::encode_shield_regions(remote_shields));
    auto fields = std::vector<Binding>{f.choice("roi_mode","Image"), from_input("mask_source"),
        {key<InputId>("shield_source"), {take(ConfigValue::string(shield))}},
        {key<ParameterId>("output_mask"), {ConfigValue::boolean(true)}}};
    auto node = f.node('1', fields);
    node.bindings.push_back(local_roi(local));
    auto snapshot = f.capture({node}, true);
    const auto measured = result(f.run(snapshot, source, &mask));
    const unsigned char members[]{255,255,0,0,0}, selected[]{0,255,0,0,0};
    expect_pixels(output(measured, "roi_mask").as_raster_mask()->pixels, members);
    expect_pixels(output(measured, "mask_image").as_image()->image, members);
    expect_pixels(output(measured, "binary_image").as_image()->image, selected);
    expect_pixels(mask.image, mask_bytes);
    check(!measured.output(key<OutputId>("effective_roi")) && *output(measured, "count").as_int64() == 1,
        "An image-mode mask defines membership independently of foreground.");
    const auto small = image({4,1,4,mono}, mask_bytes);
    expect_failure(f.run(snapshot, source, &small), ErrorCode::InvalidMask, "mask_source");
    const unsigned char color[15]{};
    const auto rgb = image({5,1,15,{PixelDepth::UInt8, ChannelOrder::RGB}}, color);
    expect_failure(f.run(snapshot, source, &rgb), ErrorCode::UnsupportedPixelFormat, "mask_source");
    expect_failure(f.run(snapshot, rgb, &mask), ErrorCode::UnsupportedPixelFormat, "image");
    const auto foreign = key<CoordinateSystemId>("blob.foreign");
    const auto wrong_space = image({5,1,5,mono}, mask_bytes, foreign);
    expect_failure(f.run(f.capture({node}, true, {foreign}), source, &wrong_space), ErrorCode::CoordinateMismatch, "mask_source");
    const unsigned char zeros[5]{};
    const auto empty = image({5,1,5,mono}, zeros);
    expect_failure(f.run(snapshot, source, &empty), ErrorCode::EmptyRegion, "mask_source");
    local.empty_policy = EmptyRegionPolicy::ValidEmptyOutput;
    fields.push_back(local_roi(local));
    const auto allowed = result(f.run(f.capture({f.node('1', fields)}, true), source, &empty));
    check(*output(allowed, "count").as_int64() == 0, "Permitted empty ROI returns zero items.");
}

void feature_roi_follows_this_run(Fixture& f)
{
    const auto producer = f.node('1');
    auto roi = region(FullImageRegion{}, '2');
    roi.source = InheritedRegion{id<WorkflowId>(), producer.id, key<OutputId>("items"), frame(), pixels, 0, {},
        {ElementSelection{0}, FieldSelection{key<FieldId>("rotated_box")}}, RegionInterpretation::RotatedBox};
    Node consumer{id<NodeId>('2'), "Threshold within first object",
        ToolConfiguration{key<ToolTypeId>("visionpro.image.threshold"), threshold_config_version},
        {from_input("image"), {key<ParameterId>("roi"), {take(ConfigValue::region2d(roi))}}}, {}};
    const auto snapshot = f.capture({producer, consumer});
    const auto measure = [&](unsigned left, unsigned top, unsigned width, unsigned height, double radians) {
        std::array<unsigned char, 12 * 12> sample{};
        for (unsigned y = top; y < top + height; ++y) {
            for (unsigned x = left; x < left + width; ++x) { sample[y * 12 + x] = 255; }
        }
        const auto run = f.run(snapshot, image({12,12,12,mono}, sample));
        auto measured = result(run, '2');
        const auto& effective = *output(measured, "effective_roi").as_region2d();
        const auto& box = std::get<RotatedRect>(std::get<RegionPrimitive>(effective.source).geometry);
        check(box.center_x == left + (width - 1) / 2.0 && box.center_y == top + (height - 1) / 2.0
            && box.width == std::max(width,height) && box.height == std::min(width,height)
            && std::abs(box.angle_radians - radians) < 1e-12, "Threshold uses this run's feature center, axes and angle.");
        expect_pixels(output(measured, "roi_mask").as_raster_mask()->pixels, sample);
        const auto detected = result(run);
        auto bounds = std::get<InheritedRegion>(roi.source);
        bounds.selector.back() = FieldSelection{key<FieldId>("bounds")};
        bounds.interpretation = RegionInterpretation::Bounds;
        const auto aligned = take(resolve_region_output(output(detected, "items"), bounds, roi));
        check(std::get<AxisAlignedRect>(std::get<RegionPrimitive>(aligned.source).geometry) ==
            AxisAlignedRect{double(left), double(top), double(width), double(height)}, "Pixel bounds retain the published origin and dimensions.");
        const auto progress = take(run.inspect());
        const auto& bindings = call(progress, '2').bindings;
        const auto traced = std::ranges::find(bindings, BindingTarget{key<ParameterId>("roi")}, &RunBindingTrace::target);
        check(traced != bindings.end() && traced->regions.size() == 1
            && traced->regions.front().identity == detected.data().identity, "Feature inheritance retains the exact producer identity.");
    };
    measure(1,2,4,2,0);
    measure(7,4,2,4,-std::numbers::pi / 2);
    const std::array<unsigned char, 12 * 12> empty{};
    const auto absent = take(f.run(snapshot, image({12,12,12,mono}, empty)).inspect());
    check(absent.status == ExecutionStatus::Failed && std::ranges::any_of(absent.diagnostics, [&](const auto& issue) {
        return issue.code == ErrorCode::IndexOutOfRange && issue.location.node == consumer.id && issue.location.region == roi.id;
    }), "A missing feature fails the downstream region instead of retaining a previous box.");
}

void subscribed_placement_requires_a_value(Fixture& f)
{
    const unsigned char gray[]{1,1,1};
    const auto source = image({3,1,3,mono}, gray);
    const auto placement_id = key<InputId>("placement");
    InputDescriptor upstream{placement_id, "This run's transform", DataType::optional(DataType::transform2d()), false,
        ConfigValue::none(DataType::transform2d())};
    upstream.binding.allowed_sources = {BindingSourceKind::PublicInput};
    const auto bound = f.capture({f.node('1', {from_input("placement")})}, false, {}, {upstream});
    expect_failure(f.run(bound, source), ErrorCode::InputUnavailable, "placement");
    const auto missing_debug = RunRequest::create(bound, NodeTarget{id<WorkflowId>(), id<NodeId>()},
        {{key<InputId>("image"), take(DataValue::image(source))}}, {TriggerKind::Debug, key<SchemaId>("blob.runtime")});
    const auto* diagnostic = std::get_if<Diagnostic>(&missing_debug);
    check(diagnostic && diagnostic->code == ErrorCode::InputUnavailable && diagnostic->location.input == placement_id,
        "Independent debugging cannot silently replace a configured missing transform.");
    const auto unbound = f.capture({f.node('1')});
    check(*output(result(f.run(unbound, source)), "total_area").as_float64() == 3, "No placement binding keeps the image frame.");
}

void cropped_stride(Fixture& f)
{
    const unsigned char padded[]{1,2,3,4,99,98,1,0,7,0,97,96,0,8,0,9};
    const auto root = image({4,3,6,mono}, padded);
    const auto crop_frame = key<CoordinateSystemId>("blob.crop");
    ImageFrame crop{take(root.image.crop({1,1,2,2}, crop_frame)), FrameId{id<ResourceId>(), 5},
        std::chrono::sys_time<std::chrono::nanoseconds>{40ns}, ImageAcquisitionInfo{"fixture", "device", 5}};
    const auto measured = result(f.run(f.capture({f.node('1', {{key<ParameterId>("output_mask"), {ConfigValue::boolean(true)}}})},
        false, {crop_frame}), crop));
    check(crop.image.row_stride() == 6, "Input is a padded crop.");
    const std::vector<std::uint8_t> selected{0,255,255,0}, members(4,255);
    for (const std::string prefix : {"binary","blob","mask"}) {
        const auto& published = *output(measured, prefix + "_image").as_image();
        const auto& expected = prefix == "mask" ? members : selected;
        expect_pixels(published.image, expected);
        check(*output(measured, prefix + "_data").as_binary() == expected, "Image byte port contains no padding.");
        check(published.image.coordinate_frame() == crop_frame && published.image.root_frame() == frame()
            && published.image.origin_x() == 1 && published.image.origin_y() == 1 && published.frame == crop.frame
            && published.captured_at == crop.captured_at && published.acquisition == crop.acquisition, "Output retains crop and capture identity.");
    }
    const auto& center = *output(measured, "centroids").elements()->at(0).as_point2d();
    check(center.coordinate_frame == crop_frame && center.x == .5 && center.y == .5, "Centroid is in the input crop frame.");
    const unsigned char original[]{0,7,8,0};
    expect_pixels(crop.image, original);

    const auto other_origin = ImageFrame{take(root.image.crop({0,1,2,2}, crop_frame))};
    const auto snapshot = f.capture({f.node('1', {f.choice("roi_mode","Image"), from_input("mask_source")})}, true, {crop_frame});
    expect_failure(f.run(snapshot, crop, &other_origin), ErrorCode::CoordinateMismatch, "mask_source");
}

void run_isolation_and_retry(Fixture& f)
{
    const auto first = f.node('1');
    const OutputReference first_area{id<WorkflowId>(), first.id, key<OutputId>("items"),
        {ElementSelection{0}, FieldSelection{key<FieldId>("area")}}};
    const auto consumer = f.node('2', {{key<ParameterId>("area_min"), {first_area}}});
    const auto snapshot = f.capture({first, consumer});
    const unsigned char bright[]{0,255,255}, blank[]{0,0,0};
    const auto detected = image({3,1,3,mono}, bright), empty = image({3,1,3,mono}, blank);
    const auto before = f.run(snapshot, detected);
    check(*output(result(before, '2'), "count").as_int64() == 1, "First run can select items[0].area.");
    const auto after = f.run(snapshot, empty);
    const auto trace = take(after.inspect());
    check(trace.status == ExecutionStatus::Failed && std::ranges::any_of(trace.diagnostics, [](const Diagnostic& d) {
        return d.code == ErrorCode::IndexOutOfRange && d.location.node == id<NodeId>('2');
    }), "Empty second run makes items[0] unavailable at the downstream binding.");
    check(output(result(after), "items").elements()->empty() && *output(result(before), "total_area").as_float64() == 2,
        "The empty run and retained first call are independently addressable.");

    auto retry = f.node('1', {f.choice("roi_mode", "Image"), from_input("mask_source")});
    retry.execution_policy.max_retries = 1;
    const auto retried = f.capture({retry}, true);
    const auto short_mask = image({2,1,2,mono}, bright);
    const auto failed = f.run(retried, detected, &short_mask);
    expect_failure(failed, ErrorCode::InvalidMask, "mask_source");
    const auto failure = take(failed.inspect());
    const auto& attempts = call(failure, '1').attempts;
    check(attempts.size() == 2 && attempts[0].attempt != attempts[1].attempt && std::ranges::all_of(attempts,
        [](const auto& attempt) { return attempt.status == ExecutionStatus::Failed; }), "Retry receives a distinct failed attempt identity.");
    const auto recovered = f.run(retried, detected, &detected);
    check(*output(result(recovered), "count").as_int64() == 1, "The next invocation uses the corrected mask.");
}

void timeout_discards_partial_results(Fixture& f)
{
    const unsigned char small[]{255};
    const auto previous = f.run(f.capture({f.node('1')}), image({1,1,1,mono}, small));
    auto node = f.node('1');
    node.execution_policy.timeout_ms = 1;
    constexpr std::size_t side = 2048;
    const std::vector<unsigned char> region(side * side, 255);
    const auto timed = f.run(f.capture({node}), image({side,side,side,mono}, region));
    const auto done = take(timed.inspect());
    const auto record = result(timed);
    check(done.quiescent && done.status == ExecutionStatus::TimedOut && record.data().status == ExecutionStatus::TimedOut
        && record.data().judgement == Judgement::NotEvaluated, "Deadline cancels the real call and waits for physical exit.");
    for (const auto port : {"items","count","binary_image","blob_image","roi_mask"}) {
        const auto* slot = record.output(key<OutputId>(port));
        check(slot && !std::holds_alternative<DataValue>(slot->content), "Timed-out Blob publishes no partial result data.");
    }
    check(*output(result(previous), "total_area").as_float64() == 1, "A timeout preserves the earlier call's separate history.");
}
} // namespace

int main()
{
    try {
        Fixture fixture;
        transformed_inheritance(fixture);
        feature_roi_follows_this_run(fixture);
        image_roi(fixture);
        subscribed_placement_requires_a_value(fixture);
        cropped_stride(fixture);
        run_isolation_and_retry(fixture);
        timeout_discards_partial_results(fixture);
        std::cout << "Real Blob ROI, crop, binding isolation and retry checks passed.\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
