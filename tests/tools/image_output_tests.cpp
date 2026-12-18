#include "vision/image_output.hpp"
#include "vision/blob_analysis_registration.hpp"
#include "vision/blob_component_contract.hpp"
#include <algorithm>
#include <fstream>
#include <iostream>
#include <opencv2/core.hpp>
#include <opencv2/imgcodecs.hpp>
#include <stdexcept>
#include <visionpro/core/id_factory.hpp>
#include <visionpro/core/image_archive_writer.hpp>
#include <visionpro/core/runtime_id_factory.hpp>
#include <visionpro/core/schema_id_factory.hpp>
#include <visionpro/infrastructure/solution_file.hpp>
#include <visionpro/infrastructure/subgraph_package.hpp>
#include <visionpro/workflow/tool_execution.hpp>
#include <visionpro/workflow/validation.hpp>
#include <visionpro/workflow/workflow_engine.hpp>

namespace
{
using namespace visionpro::core;
using namespace visionpro::workflow;
using namespace std::chrono_literals;
template <class T> T take(Result<T> result)
{
    if (auto* failure = std::get_if<Diagnostic>(&result)) {
        throw std::runtime_error(failure->message);
    }
    return std::get<T>(std::move(result));
}
template <SchemaIdentity T> T key(std::string_view name)
{
    return take(SchemaIdFactory::parse<T>(name));
}
template <UuidIdentity T> T id()
{
    return take(IdFactory::generate<T>());
}
void check(bool valid, std::string_view message)
{
    if (!valid) {
        throw std::runtime_error(std::string(message));
    }
}

struct Capture : ImageArchiveWriter
{
    ImageSaveOptions options;
    std::vector<ArchiveImage> files;
    bool fail{};
    ImageSaveReport save(const ToolInvocationIdentity&, const ImageSaveOptions& settings,
                         std::vector<ArchiveImage> images, const std::function<bool()>&) override
    {
        options = settings;
        files = std::move(images);
        ImageSaveReport report;
        for (const auto& image : files) {
            const auto name = image.prefix + "-" + options.verdict + "." + image.extension;
            report.images.push_back({image.kind, name, std::filesystem::path(L"D:/capture") / name, {}});
            if (fail) {
                report.failure = Diagnostic{ErrorCode::InvalidPath, Severity::Error, {}, "Injected I/O failure."};
                break;
            }
        }
        return report;
    }
};
struct Provider : InvocationResourceProvider
{
    std::shared_ptr<Capture> archive = std::make_shared<Capture>();
    std::span<const ResourceKind> kinds() const noexcept override
    {
        return {};
    }
    std::shared_ptr<ImageArchiveWriter> image_archive_writer() const override
    {
        return archive;
    }
    Result<std::shared_ptr<const ResourceLease>> acquire(const ToolExecutionConfiguration&,
                                                         const ToolResourceBinding&) override
    {
        throw std::logic_error("A package should not acquire node directories.");
    }
};

class MarkSource final : public ToolInstance
{
  public:
    explicit MarkSource(const ToolExecutionConfiguration& config) : ToolInstance(config) {}
    Result<InvocationStart> begin(std::shared_ptr<const InvocationContext> call, InvocationCompletion) override
    {
        const auto code = *call->data().parameters.at(0).value.as_int64();
        const auto judgement = code == 1   ? ToolJudgement::OK
                               : code == 0 ? ToolJudgement::NG
                                           : ToolJudgement::NotEvaluated;
        const auto frame = call->data().inputs.empty() ? key<CoordinateSystemId>("camera")
            : call->data().inputs.front().value.as_image()->image.coordinate_frame();
        const auto mark = take(DataValue::point2d({frame, MeasurementUnit::Pixel, 20.0 + code * 20, 14.0}));
        const OutputContent content =
            code < 0 ? OutputContent{NotProduced{OutputAbsenceReason::ConditionNotMet}} : OutputContent{mark};
        return InvocationStart{ToolCompletion{
            call->data().identity,
            ToolCompletionStatus::Succeeded,
            judgement,
            {{key<OutputId>("mark"), content},
             {key<OutputId>("caption"), take(DataValue::string("XYZ"))},
             {key<OutputId>("ring"), take(DataValue::circle2d({*mark.as_point2d(), 6.0}))}},
            {}}};
    }
};
class MarkFactory final : public ToolInstanceFactory
{
    Result<std::shared_ptr<ToolInstance>> create(const ToolExecutionConfiguration& config) override
    {
        return std::shared_ptr<ToolInstance>{std::make_shared<MarkSource>(config)};
    }
};
ToolRegistry test_registry()
{
    using namespace visionpro::tools::vision;
    std::vector<ToolRegistration> tools{
        image_output_registration(image_output_descriptor()),
        blob_analysis_registration(blob_analysis_descriptor())};
    auto schema = key<SchemaId>("test.mark_source");
    ToolDescriptor marks{
        key<ToolTypeId>("test.mark_source"),
        "Mark",
        1,
        {schema, 1},
        {{key<ParameterId>("code"), "Code", DataType::integer(), false, ConfigValue::integer(1)}},
        {},
        {{key<OutputId>("mark"), "Mark", DataType::point2d(), {}, false, {OutputAbsenceReason::ConditionNotMet}},
         {key<OutputId>("caption"), "Caption", DataType::string()},
         {key<OutputId>("ring"), "Ring", DataType::circle2d(), {MeasurementUnit::Pixel}, true, {},
          {key<SchemaId>("circles")}}}};
    tools.push_back({marks, {schema, 1, 1}, std::make_shared<MarkFactory>()});
    marks.id = key<ToolTypeId>("test.ring_detector");
    marks.schema.id = key<SchemaId>("test.ring_detector");
    const auto pixels = key<InputId>("pixels");
    marks.inputs.push_back({pixels, "Pixels", DataType::image()});
    marks.inputs.front().binding.allowed_sources = {BindingSourceKind::PublicInput};
    marks.image_formats = {{PixelDepth::UInt8, ChannelOrder::BGR}};
    marks.image_geometry = ImageGeometry{pixels};
    tools.push_back({marks, {marks.schema.id, 1, 1}, std::make_shared<MarkFactory>()});
    marks.id = key<ToolTypeId>("test.untraced_ring_detector");
    marks.schema.id = key<SchemaId>("test.untraced_ring_detector");
    marks.image_geometry.reset();
    tools.push_back({marks, {marks.schema.id, 1, 1}, std::make_shared<MarkFactory>()});
    return take(ToolRegistry::create(tools));
}

struct Fixture
{
    ToolDescriptor tool = visionpro::tools::vision::image_output_descriptor();
    ToolRegistry registry = test_registry();
    std::shared_ptr<Provider> provider = std::make_shared<Provider>();
    WorkflowId flow_id = id<WorkflowId>();
    CoordinateSystemId frame = key<CoordinateSystemId>("camera");
    Node node{id<NodeId>(), "Image output", ToolConfiguration{tool.id, tool.config_version}};
    Workflow flow{flow_id, "Image", {key<SchemaId>("test.image_output"), 1}, {}, {}, {}, {node.id}};
    std::vector<RunInput> values;
    std::vector<Node> upstream;
    std::vector<ResourceDefinition> directories;
    ImageFrame original;

    Fixture() : original(make_image())
    {
        bind("image", "image", take(DataValue::image(original)), false);
    }
    ImageFrame make_image() const
    {
        // Pixel (0,0) is red in the input's native BGR order.
        std::vector<std::byte> bytes(1000 * 32 * 3);
        bytes[2] = std::byte{255};
        return {
            take(ImageHandle::copy({1000, 32, 3000, {PixelDepth::UInt8, ChannelOrder::BGR}}, bytes, frame)), {}, {}};
    }
    void bind(std::string_view port, std::string_view name, DataValue value, bool multiple)
    {
        const auto input = key<InputId>(name);
        InputDescriptor source{input, std::string(name), value.type()};
        source.binding.allowed_sources = {BindingSourceKind::PublicInput};
        flow.interface.inputs.push_back(source);
        values.push_back({input, value});
        const BindingTarget target = key<InputId>(port);
        auto bound = std::ranges::find(node.bindings, target, &Binding::target);
        const BindingSource ref = ScopedInputReference{flow_id, {}, input, {}};
        if (bound != node.bindings.end()) {
            bound->sources.push_back(ref);
        }
        else {
            node.bindings.push_back(
                {target, {ref}, multiple ? BindingCardinality::MultipleSources : BindingCardinality::SingleSource});
        }
    }
    void set(std::string_view name, ConfigValue value)
    {
        const BindingTarget target = key<ParameterId>(name);
        std::erase_if(node.bindings, [&](auto& b) { return b.target == target; });
        node.bindings.push_back({target, {std::move(value)}});
    }
    void choice(std::string_view name, std::string_view value)
    {
        const auto p = std::ranges::find(tool.parameters, key<ParameterId>(name), &ParameterDescriptor::id);
        set(name, take(ConfigValue::enumeration(p->type, key<EnumMemberId>(value))));
    }
    void point(std::string_view name, int x, int y)
    {
        bind("points", name,
             take(DataValue::point2d({frame, MeasurementUnit::Pixel, static_cast<double>(x), static_cast<double>(y)})),
             true);
    }
    Solution configuration()
    {
        flow.nodes = upstream;
        flow.nodes.push_back(node);
        return Solution{
            id<SolutionId>(),
            "Result images",
            1,
            1,
            {flow},
            directories,
            {},
            {},
            {{frame, CoordinateKind::Image, MeasurementUnit::Pixel, {0, 0}, {1, 0}, {0, -1}, Handedness::LeftHanded}},
            {}};
    }
    NodeResult execute(std::shared_ptr<InvocationResourceProvider> resources = {}, const Solution* loaded = nullptr)
    {
        const auto solution = loaded ? *loaded : configuration();
        auto engine = take(WorkflowEngine::create(registry, resources ? resources : provider));
        auto snapshot =
            take(ConfigSnapshot::capture(solution, registry.descriptors(),
                                         {engine->session(), take(RuntimeIdFactory::from_value<ConfigSnapshotId>(1))}));
        auto submission = engine->submit(take(RunRequest::create(snapshot, WorkflowTarget{flow_id}, values,
                                                                 {TriggerKind::Manual, key<SchemaId>("test.output")})));
        if (auto* rejected = std::get_if<RunRejected>(&submission)) {
            throw std::runtime_error(rejected->diagnostic.message);
        }
        auto handle = std::get<RunHandle>(std::move(submission));
        auto progress = take(handle.wait(RunWaitTarget::Quiescence, std::chrono::steady_clock::now() + 5s)).progress;
        const auto output = std::ranges::find(progress.nodes, node.id, &RunNodeProgress::node);
        if (output == progress.nodes.end() || !output->invocation) {
            throw std::runtime_error(progress.diagnostics.empty() ? "Output tool was not dispatched."
                                                                  : progress.diagnostics.front().message);
        }
        return *take(handle.lookup(*output->invocation));
    }
    void expect_archive_failure(ErrorCode code, std::string_view message, const Solution* loaded = nullptr)
    {
        provider->archive->files.clear();
        const auto result = execute({}, loaded);
        check(result.data().status == ExecutionStatus::Failed && provider->archive->files.empty() &&
                  std::ranges::any_of(result.data().diagnostics, [code](const auto& issue) { return issue.code == code; }),
              message);
    }
    void storage(std::string_view verdict)
    {
        for (auto name : {"save_enabled", "trigger_enabled", "save_original", "save_rendered"}) {
            set(name, ConfigValue::boolean(true));
        }
        set("original_prefix", take(ConfigValue::string("raw")));
        set("rendered_prefix", take(ConfigValue::string("marked")));
        const auto type = take(system_field_type(SystemField::Judgement));
        bind("trigger", "inspection", take(DataValue::enumeration(type, key<EnumMemberId>(verdict))), false);
    }
};
const DataValue& value(const NodeResult& r, std::string_view field)
{
    if (r.data().status != ExecutionStatus::Succeeded) {
        throw std::runtime_error(r.data().diagnostics.front().message);
    }
    return std::get<DataValue>(r.output(key<OutputId>(field))->content);
}
bool missing(const NodeResult& r, std::string_view field)
{
    return std::holds_alternative<NotProduced>(r.output(key<OutputId>(field))->content);
}
bool marked(const ImageHandle& image, int x, int y)
{
    return take(image.row(y))[3 * x + 1] != std::byte{};
}

struct TestDirectory
{
    std::filesystem::path path =
        std::filesystem::temp_directory_path() / ("visionpro-marks-" + id<NodeId>().to_string());
    TestDirectory()
    {
        std::filesystem::create_directory(path);
    }
    ~TestDirectory()
    {
        std::error_code error;
        std::filesystem::remove_all(path, error);
    }
};

std::string read_text(const std::filesystem::path& path)
{
    std::ifstream input(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(input), {});
}

std::string write_legacy_version(const std::filesystem::path& path, char version)
{
    auto text = read_text(path);
    constexpr std::string_view marker = "\"config_version\": 2";
    const auto index = text.find(marker);
    check(index != std::string::npos && text.find(marker, index + 1) == std::string::npos,
          "The fixture contains exactly one image output v2 node.");
    text[index + marker.size() - 1] = version;
    std::ofstream(path, std::ios::binary) << text;
    return text;
}

void source_style_roundtrip(bool legacy_file = false)
{
    namespace infra = visionpro::infrastructure;
    Fixture f;
    const auto marks = key<InputId>("points");
    const auto code = key<ParameterId>("code");
    const auto source_type = key<ToolTypeId>("test.mark_source");
    const auto mark = key<OutputId>("mark");
    std::vector<BindingSource> subscribed;
    for (int judgement : {-1, 1, 0, 2}) {
        Node producer{
            id<NodeId>(), "Source", ToolConfiguration{source_type, 1}, {{code, {ConfigValue::integer(judgement)}}}};
        if (f.upstream.empty()) {
            f.flow.entries = {producer.id};
        }
        else {
            f.flow.control_links.push_back({id<ControlLinkId>(), f.upstream.back().id, {}, producer.id});
        }
        const OutputReference source{f.flow_id, producer.id, mark, {}};
        subscribed.push_back(source);
        f.node.display_styles.push_back(
            {marks, source, {"#FF0000", "#0000FF", judgement == 0 ? 50 : 100, judgement == 0 ? 3 : 1, "#FFFF00"}});
        f.upstream.push_back(std::move(producer));
    }
    f.flow.control_links.push_back({id<ControlLinkId>(), f.upstream.back().id, {}, f.node.id});
    f.node.bindings.push_back({marks,
                               subscribed,
                               BindingCardinality::MultipleSources,
                               ConversionKind::Exact,
                               {{MissingReason::ConditionNotMet}}});
    f.node.bindings.push_back(
        {key<ParameterId>("text"), {OutputReference{f.flow_id, f.upstream[2].id, key<OutputId>("caption"), {}}}});
    f.set("text_color", take(ConfigValue::string("#00FF00")));
    f.set("text_ng_color", take(ConfigValue::string("#00FFFF")));
    f.set("text_x", ConfigValue::integer(100));
    f.set("text_opacity", ConfigValue::integer(50));
    f.set("text_thickness", ConfigValue::integer(3));

    TestDirectory temp;
    const auto manifest = temp.path / infra::solution_manifest_name;
    if (legacy_file) {
        f.set("save_enabled", ConfigValue::boolean(true));
        f.set("save_original", ConfigValue::boolean(true));
        f.set("original_prefix", take(ConfigValue::string("raw")));
        const auto resource = id<ResourceId>();
        f.directories.push_back({resource, "Raw images", ResourceKind::OutputPath,
            OutputPathResource{{PathBase::SolutionDirectory, "raw-images", {}}, OutputNaming::SequenceNumber,
                               "raw", "png", OutputOverwrite::UniqueSuffix, 1024 * 1024}});
        f.node.resources.push_back({key<SchemaId>("original_path"), {resource, ResourceKind::OutputPath}});
        std::filesystem::create_directory(temp.path / "raw-images");
    }
    take(infra::write_new_solution(temp.path, f.configuration()));
    const auto on_disk = legacy_file ? write_legacy_version(manifest, '1') : read_text(manifest);
    const auto doc = take(infra::load_solution(temp.path, f.registry));
    const auto& restored = doc.solution().workflows.front().nodes.back();
    if (legacy_file) {
        check(std::get<ToolConfiguration>(restored.configuration).config_version == 2 && restored.id == f.node.id &&
              restored.resources.front().resource.id == f.node.resources.front().resource.id &&
              restored.bindings.size() == f.node.bindings.size() && read_text(manifest) == on_disk,
              "Loading v1 normalizes only the in-memory version and preserves the old file, ports and resource.");
        take(infra::save_solution(doc, doc.solution()));
        check(read_text(manifest).find("\"config_version\": 2") != std::string::npos,
              "An explicit save publishes image output v2.");
        write_legacy_version(manifest, '9');
        const auto rejected = infra::load_solution(temp.path, f.registry);
        const auto* error = std::get_if<Diagnostic>(&rejected);
        check(error && error->code == ErrorCode::IncompatibleSchemaVersion && error->location.node == f.node.id,
              "An unknown output version is rejected with the exact node identity.");
    }
    check(restored.display_styles == f.node.display_styles,
          "Source references and their exact independent styles round-trip.");
    const auto disk = legacy_file ? take(infra::FileResourceProvider::create(doc.solution(), temp.path)) : nullptr;
    const auto result = f.execute(disk, &doc.solution());
    if (legacy_file) {
        const auto filename = *value(result, "original_name").as_string();
        check(std::filesystem::is_regular_file(temp.path / "raw-images" / filename),
              "The migrated production binding writes to the original directory.");
    }
    const auto& image = value(result, "image").as_image()->image;
    const auto row = take(image.row(14));
    const auto rgb = [&](int x, int r, int g, int b) {
        return row[x * 3] == std::byte(r) && row[x * 3 + 1] == std::byte(g) && row[x * 3 + 2] == std::byte(b);
    };
    check(rgb(40, 255, 0, 0) && rgb(20, 0, 0, 128) && rgb(25, 0, 0, 128) && rgb(60, 255, 255, 0),
          "OK, NG and unclassified geometry use their own source judgement, width, opacity and RGB.");
    const auto text_pixels = [&](const ImageHandle& image) {
        std::size_t count{};
        for (std::size_t y = 0; y < image.height(); ++y) {
            const auto bytes = take(image.row(y));
            for (int x = 100; x < 180; ++x) {
                const auto green = bytes[x * 3 + 1];
                if (green != std::byte{}) {
                    check(bytes[x * 3] == std::byte{} && green == bytes[x * 3 + 2] && green <= std::byte{128},
                          "Bound text uses its own NG cyan and opacity.");
                    ++count;
                }
            }
        }
        return count;
    };
    const auto thick = text_pixels(image);
    f.set("text_thickness", ConfigValue::integer(1));
    auto thin_config = f.configuration();
    thin_config.id = doc.solution().id;
    const auto thin = f.execute(disk, &thin_config);
    check(thick > text_pixels(value(thin, "image").as_image()->image) && thick > 0,
          "Text thickness expands glyph pixels.");
}

void typed_trigger_directories()
{
    namespace infra = visionpro::infrastructure;
    TestDirectory temp;
    const auto exercise = [&](std::string_view type, std::optional<DataValue> trigger, std::string_view condition,
                              std::string_view expected, bool invalid = false) {
        Fixture f;
        for (auto id : {"save_enabled", "trigger_enabled", "save_original"}) {
            f.set(id, ConfigValue::boolean(true));
        }
        f.set("original_prefix", take(ConfigValue::string("camera")));
        f.choice("trigger_source_type", type);
        f.choice("save_condition", condition);
        if (trigger) {
            f.bind("trigger", "verdict", *trigger, false);
        }
        for (const auto [slot, directory] :
             {std::pair{"original_path", "plain"}, {"original_ok_path", "ok"}, {"original_ng_path", "ng"}}) {
            const auto resource = id<ResourceId>();
            f.directories.push_back({resource, directory, ResourceKind::OutputPath,
                                     OutputPathResource{{PathBase::SolutionDirectory, directory, {}},
                                                        OutputNaming::SequenceNumber,
                                                        "camera",
                                                        "png",
                                                        OutputOverwrite::UniqueSuffix,
                                                        1024 * 1024}});
            f.node.resources.push_back({key<SchemaId>(slot), {resource, ResourceKind::OutputPath, {}}});
            std::filesystem::create_directories(temp.path / directory);
        }
        const auto config = f.configuration();
        const auto resources = take(infra::FileResourceProvider::create(config, temp.path));
        const auto result = f.execute(resources, &config);
        if (invalid) {
            check(result.data().status == ExecutionStatus::Failed &&
                      result.data().diagnostics.front().message.find("1/0") != std::string::npos,
                  "Restrictive conditions diagnose unrecognized trigger values.");
        }
        else if (expected.empty()) {
            check(missing(result, "original_name"), "A valid but nonmatching trigger skips saving.");
        }
        else {
            const auto path_value = [&](std::string_view field) {
                const auto& text = *value(result, field).as_string();
                return std::filesystem::path(std::u8string(text.begin(), text.end()));
            };
            const auto path = path_value("original_path");
            const auto name = path_value("original_name");
            check(std::filesystem::equivalent(path, temp.path / expected) &&
                      std::filesystem::is_regular_file(path / name),
                  "Image committed to the directory selected by its resolved trigger value.");
        }
    };
    exercise("Judgement", {}, "All", "plain");
    const auto type = take(system_field_type(SystemField::Judgement));
    exercise("Judgement", take(DataValue::enumeration(type, key<EnumMemberId>("NotEvaluated"))), "All", "plain");
    exercise("Integer", DataValue::integer(0), "All", "ng");
    exercise("Integer", DataValue::integer(1), "OK", "ok");
    exercise("Integer", DataValue::integer(2), "NG", "", true);
    exercise("String", take(DataValue::string("OK")), "NG", "");
    exercise("String", take(DataValue::string("NG")), "NG", "ng");
    exercise("String", take(DataValue::string("unknown")), "All", "plain");
}

void legacy_package_migration()
{
    namespace infra = visionpro::infrastructure;
    for (bool grouped : {false, true}) {
        TestDirectory temp;
        Fixture f;
        auto solution = f.configuration();
        auto& flow = solution.workflows.front();
        std::optional<NodeId> group;
        if (grouped) {
            group = id<NodeId>();
            auto& image_source = std::get<ScopedInputReference>(flow.nodes.front().bindings.front().sources.front());
            auto group_binding = flow.nodes.front().bindings.front();
            image_source.group = group;
            auto ports = flow.interface;
            ports.id = key<SchemaId>("test.group_image");
            flow.nodes.push_back({*group, "Archive group", GroupConfiguration{ports, flow.entries}, {group_binding}});
            flow.entries = {*group};
            flow.containment.push_back({*group, f.node.id});
        }
        const auto directory = temp.path / "package";
        take(infra::export_subgraph_package(directory, solution, flow.id, group, f.registry));
        const auto file = directory / infra::subgraph_manifest_name;
        const auto previous = write_legacy_version(file, '1');
        const auto imported = take(infra::import_subgraph_package(directory, solution,
            grouped ? std::optional{flow.id} : std::nullopt, {}, f.registry));
        const auto& imported_flow = *std::ranges::find(imported.solution.workflows, imported.workflow, &Workflow::id);
        const auto current = std::ranges::find_if(imported_flow.nodes, [&](const Node& node) {
            const auto* config = std::get_if<ToolConfiguration>(&node.configuration);
            return config && config->type == f.tool.id && node.id != f.node.id;
        });
        check(current != imported_flow.nodes.end() && std::get<ToolConfiguration>(current->configuration).config_version == 2
              && read_text(file) == previous, "Import migrates the copied output inside a workflow or Group package.");
    }
}

void render_and_publish()
{
    Fixture f;
    f.point("a", 61, 13);
    f.point("b", 775, 17);
    const auto input_pixels = f.original.image.copy_pixels();
    auto result = f.execute();
    const auto& image = value(result, "image").as_image()->image;
    check(image.format().order == ChannelOrder::RGB && take(image.row(0))[0] == std::byte{255},
          "BGR converted to RGB without swapping displayed red.");
    check(marked(image, 61, 13) && marked(image, 775, 17) && !marked(image, 62, 14),
          "Both selected typed point sources render at their positions.");
    check(*value(result, "image_width").as_int64() == 1000 && *value(result, "image_height").as_int64() == 32 &&
              *value(result, "pixel_format").as_int64() == 35127316 && *value(result, "module_status").as_int64() == 1,
          "Result dimensions, format and own status.");
    check(missing(result, "original_path") && f.provider->archive->files.empty(),
          "Pure render makes no archive request.");
    check(f.original.image.copy_pixels() == input_pixels, "Rendering preserves source bytes.");
    f.choice("scale_mode", "Display");
    auto scaled = f.execute();
    check(marked(value(scaled, "image").as_image()->image, 62, 14), "1000 px display mode doubles stroke width.");
    f.choice("pixel_mode", "Mono8");
    auto mono = f.execute();
    check(*value(mono, "pixel_format").as_int64() == 17301505 &&
              take(value(mono, "image").as_image()->image.row(0))[0] == std::byte{76},
          "Mono8 uses defined red luminance.");
    f.choice("scale_mode", "Custom");
    f.set("line_scale", take(ConfigValue::real(3)));
    f.choice("line_type", "Antialias");
    f.set("text", take(ConfigValue::string("检测 OK")));
    f.set("text_x", ConfigValue::integer(180));
    f.set("text_y", ConfigValue::integer(3));
    auto annotated = f.execute();
    bool text_drawn = false;
    auto text_image = value(annotated, "image").as_image()->image;
    for (std::size_t y = 3; y < 32; ++y) {
        const auto row = take(text_image.row(y));
        text_drawn = text_drawn || std::ranges::any_of(row.subspan(180, 100), [](auto b) { return b != std::byte{}; });
    }
    check(text_drawn, "UTF-8 annotation draws into the actual result image on the headless runtime.");
}
void line_styles_and_placement()
{
    Fixture f;
    const Line2D diagonal{{f.frame, MeasurementUnit::Pixel, 30, 2}, {f.frame, MeasurementUnit::Pixel, 40, 12}};
    f.bind("lines", "diagonal", take(DataValue::line2d(diagonal)), true);
    const auto eight = f.execute();
    check(!marked(value(eight, "image").as_image()->image, 31, 2),
          "Eight-connected diagonal keeps corner neighbors apart.");
    f.choice("line_type", "Four");
    const auto four = f.execute();
    const auto& pixels = value(four, "image").as_image()->image;
    check(marked(pixels, 31, 2) || marked(pixels, 30, 3), "Four-connected diagonal bridges the corner.");
    f.choice("line_type", "Antialias");
    const auto smooth = f.execute();
    const auto row = take(value(smooth, "image").as_image()->image.row(6));
    check(std::ranges::any_of(row.subspan(29 * 3, 15 * 3),
                              [](auto b) { return b != std::byte{} && b != std::byte{255}; }),
          "Antialiased diagonal creates partial coverage pixels.");
}

void independent_circle_archive()
{
    Fixture f;
    const Node producer{id<NodeId>(), "Ring source", ToolConfiguration{key<ToolTypeId>("test.mark_source"), 1}};
    f.upstream.push_back(producer);
    f.flow.entries = {producer.id};
    f.flow.control_links.push_back({id<ControlLinkId>(), producer.id, {}, f.node.id});
    const OutputReference ring{f.flow_id, producer.id, key<OutputId>("ring"), {}};
    const auto circles = key<InputId>("circles");
    f.node.bindings.push_back({circles, {ring}, BindingCardinality::MultipleSources});
    f.node.display_styles.push_back({circles, ring, {"#FF8000", "#FF0000", 100, 1, "#00FF00"}});
    f.storage("OK");
    auto solution = f.configuration();
    NodePlacement placement{producer.id, 0, 0};
    placement.display.graphics.push_back({key<SchemaId>("circles"), {false, {{}, {}, 50, 3, "#0000FF"}}});
    solution.layouts.push_back({f.flow_id, {placement}});

    const auto hidden = value(f.execute({}, &solution), "image").as_image()->image;
    const auto row = take(hidden.row(14));
    check(row[46 * 3] == std::byte{255} && row[46 * 3 + 1] == std::byte{128} && row[46 * 3 + 2] == std::byte{} &&
              !marked(hidden, 40, 14),
          "The hidden source ring still reaches the rendered RGB image with its own archive style.");
    const auto& files = f.provider->archive->files;
    check(files.size() == 2 && files[0].kind == ArchiveKind::Original && files[1].kind == ArchiveKind::Rendered,
          "The writer receives separate original and rendered images.");
    const auto raw = cv::imdecode(files[0].bytes, cv::IMREAD_COLOR);
    const auto annotated = cv::imdecode(files[1].bytes, cv::IMREAD_COLOR);
    check(!raw.empty() && !annotated.empty() && raw.at<cv::Vec3b>(14, 46) == cv::Vec3b(0, 0, 0) &&
              annotated.at<cv::Vec3b>(14, 46) == cv::Vec3b(0, 128, 255),
          "Only the rendered PNG contains the orange circle.");

    solution.layouts.front().nodes.front().display.graphics.front().layer.visible = true;
    f.provider->archive->files.clear();
    const auto shown = value(f.execute({}, &solution), "image").as_image()->image;
    check(shown.copy_pixels() == hidden.copy_pixels() && files.size() == 2 &&
              cv::norm(raw, cv::imdecode(files[0].bytes, cv::IMREAD_COLOR), cv::NORM_INF) == 0 &&
              cv::norm(annotated, cv::imdecode(files[1].bytes, cv::IMREAD_COLOR), cv::NORM_INF) == 0,
          "Showing a blue source ring does not alter downstream output pixels or archive styling.");

    auto other = solution.coordinates.front();
    other.id = key<CoordinateSystemId>("other_camera");
    solution.coordinates.push_back(other);
    const auto& image = f.original.image;
    const ImageLayout layout{image.width(), image.height(), image.row_stride(), image.format()};
    const auto foreign = take(ImageHandle::copy(layout, image.copy_pixels(), other.id));
    f.values.front().value = take(DataValue::image(ImageFrame{foreign}));
    f.expect_archive_failure(ErrorCode::CoordinateMismatch,
        "A circle in unrelated coordinates stops rendering before the writer receives any images.", &solution);
}

void bind_ring_detector(Fixture& f, std::string_view type)
{
    f.storage("OK");
    const auto pixels = key<InputId>("detector_input");
    f.flow.interface.inputs.push_back({pixels, "Detector input", DataType::image()});
    Node detector{id<NodeId>(), "Ring detector", ToolConfiguration{key<ToolTypeId>(type), 1}};
    detector.bindings.push_back({key<InputId>("pixels"), {ScopedInputReference{f.flow_id, {}, pixels, {}}}});
    f.upstream.push_back(detector);
    f.flow.entries = {detector.id};
    f.flow.control_links.push_back({id<ControlLinkId>(), detector.id, {}, f.node.id});
    f.bind("circles", "guide", take(DataValue::circle2d({{f.frame, MeasurementUnit::Pixel, 80, 14}, 6})), true);
    f.node.bindings.back().sources.push_back(OutputReference{f.flow_id, detector.id, key<OutputId>("ring"), {}});
    f.values.push_back({pixels, take(DataValue::image(f.original))});
}

void traced_circle_archive()
{
    Fixture f;
    bind_ring_detector(f, "test.ring_detector");
    const auto image = value(f.execute(), "image").as_image()->image;
    check(marked(image, 86, 14) && marked(image, 46, 14) && f.provider->archive->files.size() == 2,
          "A static guide and a detection from the same unnumbered image can be archived together.");

    f.values.back().value = take(DataValue::image(ImageFrame{take(f.original.image.clone())}));
    f.expect_archive_failure(ErrorCode::ResultIdentityMismatch,
        "A second ring from an unrelated unnumbered image blocks both archive writes.");
    f.set("output_enabled", ConfigValue::boolean(false));
    f.expect_archive_failure(ErrorCode::ResultIdentityMismatch,
        "Saving rendered files still checks the detection origin when image publication is disabled.");
    f.set("save_rendered", ConfigValue::boolean(false));
    const auto original_only = f.execute();
    check(original_only.data().status == ExecutionStatus::Succeeded && f.provider->archive->files.size() == 1 &&
              f.provider->archive->files.front().kind == ArchiveKind::Original,
          "Saving only the original does not consume unused annotation inputs.");
}

void cropped_circle_archive()
{
    Fixture f;
    bind_ring_detector(f, "test.ring_detector");
    auto solution = f.configuration();
    auto crop = solution.coordinates.front();
    crop.id = key<CoordinateSystemId>("crop");
    solution.coordinates.push_back(crop);
    const FrameId frame{id<ResourceId>(), 20};
    const auto view = [&](PixelRect rect) {
        return take(DataValue::image(ImageFrame{take(f.original.image.crop(rect, crop.id)), frame}));
    };
    f.values.front().value = view({10, 4, 100, 24});
    f.values.back().value = view({10, 4, 100, 24});
    const auto result = f.execute({}, &solution);
    const auto& files = f.provider->archive->files;
    check(result.data().status == ExecutionStatus::Succeeded && files.size() == 2,
          "Independently created views of the same pixel grid permit both archive writes.");
    const auto annotated = cv::imdecode(files.back().bytes, cv::IMREAD_COLOR);
    check(annotated.cols == 100 && annotated.rows == 24 &&
              annotated.at<cv::Vec3b>(14, 46) == cv::Vec3b(0, 255, 0) &&
              annotated.at<cv::Vec3b>(10, 76) == cv::Vec3b(0, 255, 0),
          "The rendered PNG uses local detection coordinates and translates the static root-frame guide.");

    for (const auto rect : {PixelRect{20, 4, 100, 24}, PixelRect{10, 5, 100, 24}, PixelRect{10, 4, 99, 24}}) {
        f.values.back().value = view(rect);
        f.expect_archive_failure(ErrorCode::CoordinateMismatch,
            "Local marks from a different crop offset or extent cannot reuse the same named pixel grid.", &solution);
    }
}

void untraced_circle_archive()
{
    Fixture f;
    bind_ring_detector(f, "test.untraced_ring_detector");
    const auto camera = id<ResourceId>();
    f.values.front().value = take(DataValue::image(ImageFrame{f.original.image, FrameId{camera, 20}}));
    f.values.back().value = take(DataValue::image(ImageFrame{f.original.image, FrameId{camera, 21}}));
    f.expect_archive_failure(ErrorCode::ResultIdentityMismatch,
        "Omitting the detector reference cannot bypass frame checks or turn the detection into a static guide.");
    f.values.back().value = f.values.front().value;
    f.expect_archive_failure(ErrorCode::ResultIdentityMismatch,
        "Even matching input frames do not establish which image an undeclared detector used.");
    f.values.front().value = take(DataValue::image(f.original));
    f.values.back().value = take(DataValue::image(ImageFrame{take(f.original.image.clone())}));
    f.expect_archive_failure(ErrorCode::ResultIdentityMismatch,
        "An undeclared detection from a different unnumbered image cannot annotate the original.");
}

void selectable_blob_items()
{
    Fixture f;
    const auto bounds_type = take(DataType::record(key<SchemaId>("visionpro.image.blob.bounds"), 1,
        {{key<FieldId>("height"), DataType::integer()}, {key<FieldId>("origin"), DataType::point2d()},
         {key<FieldId>("width"), DataType::integer()}}));
    const auto component_type = take(DataType::record(key<SchemaId>("visionpro.image.blob.component"), 1,
        {{key<FieldId>("area_pixels"), DataType::integer()}, {key<FieldId>("bounds"), bounds_type},
         {key<FieldId>("centroid"), DataType::point2d()}}));
    check(component_type == visionpro::tools::vision::blob_component_type(),
          "The output renderer accepts the persisted v1 component and bounds schemas.");
    const auto make_point = [&](double x, double y) {
        return take(DataValue::point2d({f.frame, MeasurementUnit::Pixel, x, y}));
    };
    const auto box = take(DataValue::record(bounds_type, {{key<FieldId>("origin"), make_point(20, 6)},
                                                          {key<FieldId>("width"), DataValue::integer(30)},
                                                          {key<FieldId>("height"), DataValue::integer(20)}}));
    const auto component =
        take(DataValue::record(component_type, {{key<FieldId>("bounds"), box},
                                                {key<FieldId>("centroid"), make_point(35, 16)},
                                                {key<FieldId>("area_pixels"), DataValue::integer(600)}}));
    const auto components = take(DataValue::list(component_type, {component}));
    f.bind("bounds", "region_features", components, true);
    f.bind("centroids", "center_features", components, true);
    auto both = f.execute();
    const auto& combined = value(both, "image").as_image()->image;
    check(marked(combined, 20, 6) && marked(combined, 35, 16), "Box and centroid can be selected together.");
    std::erase_if(f.node.bindings,
                  [](const auto& binding) { return binding.target == BindingTarget{key<InputId>("bounds")}; });
    auto centers = f.execute();
    const auto& center_only = value(centers, "image").as_image()->image;
    check(!marked(center_only, 20, 6) && marked(center_only, 35, 16), "Disabling bounds preserves the centroid.");
    f.node.bindings.erase(
        std::ranges::find(f.node.bindings, BindingTarget{key<InputId>("centroids")}, &Binding::target));
    f.node.bindings.push_back({key<InputId>("bounds"),
                               {ScopedInputReference{f.flow_id, {}, key<InputId>("region_features"), {}}},
                               BindingCardinality::MultipleSources});
    auto bounds = f.execute();
    const auto& box_only = value(bounds, "image").as_image()->image;
    check(marked(box_only, 20, 6) && !marked(box_only, 35, 16), "Disabling centroid preserves the box.");
}

void analysis_blob_layers()
{
    Fixture f;
    const auto& blob = *f.registry.find_descriptor(key<ToolTypeId>("visionpro.locate.blob_analysis"));
    Node producer{id<NodeId>(), "Blob analysis", ToolConfiguration{blob.id, blob.config_version}};
    const auto setting = [&](std::string_view name, ConfigValue value) {
        producer.bindings.push_back({key<ParameterId>(name), {std::move(value)}});
    };
    const auto choice = [&](std::string_view name, std::string_view value) {
        const auto it = std::ranges::find(blob.parameters, key<ParameterId>(name), &ParameterDescriptor::id);
        return take(ConfigValue::enumeration(it->type, key<EnumMemberId>(value)));
    };
    const auto input = key<InputId>("features");
    f.flow.interface.inputs.push_back({input, "Features", DataType::image()});
    std::vector<std::byte> members(1000 * 32);
    for (int y = 8; y <= 16; ++y) {
        for (int x = 25; x <= 33; ++x) {
            if (!(x >= 28 && x <= 30 && y >= 11 && y <= 13)) { members[y * 1000 + x] = std::byte{255}; }
        }
    }
    for (int i = 0; i < 12; ++i) { members[(8+i) * 1000 + 60+i] = std::byte{255}; }
    const ImageLayout layout{1000, 32, 1000, {PixelDepth::UInt8, ChannelOrder::Mono}};
    ImageFrame binary{take(f.original.image.copy_with_pixels(layout, members))};
    f.values.push_back({input, take(DataValue::image(binary))});
    producer.bindings.push_back({key<InputId>("image"), {ScopedInputReference{f.flow_id, {}, input, {}}}});
    setting("threshold_method", choice("threshold_method", "None"));
    setting("judge_area_enabled", ConfigValue::boolean(true));
    setting("judge_area_min", take(ConfigValue::real(20)));
    setting("contour_mode", choice("contour_mode", "Ordered"));
    f.flow.entries = {producer.id};
    f.flow.control_links.push_back({id<ControlLinkId>(), producer.id, {}, f.node.id});
    f.upstream.push_back(producer);
    const OutputReference items{f.flow_id, producer.id, key<OutputId>("items"), {}};
    auto incompatible = f.configuration();
    incompatible.workflows.front().nodes.back().bindings.push_back({
        key<InputId>("bounds"), {items}, BindingCardinality::MultipleSources});
    check(std::holds_alternative<Diagnostic>(validate_solution(incompatible, f.registry.descriptors())),
          "Legacy component layers reject the versioned BlobItem list.");
    const auto select = [&](std::string_view layer) {
        const auto target = key<InputId>(layer);
        std::erase_if(f.node.bindings, [](const Binding& b) {
            const auto* input = std::get_if<InputId>(&b.target);
            return input && input->text().starts_with("blob_");
        });
        f.node.bindings.push_back({target, {items}, BindingCardinality::MultipleSources});
        f.node.display_styles = {{target, items, {"#00FF00", "#FF0000", 100, 1, "#0000FF"}}};
    };
    select("blob_aabbs");
    const auto box = value(f.execute(), "image").as_image()->image;
    check(marked(box, 25, 8) && !marked(box, 29, 12) && take(box.row(8))[71*3] == std::byte{255},
          "AABB outlines both accepted and individually NG components.");
    select("blob_boxes");
    const auto rotated = value(f.execute(), "image").as_image()->image;
    check(take(rotated.row(8))[71*3] == std::byte{} && take(rotated.row(13))[64*3] == std::byte{255},
          "The diagonal Blob's long-axis box is rendered at its measured angle.");
    select("blob_contours");
    const auto rings = value(f.execute(), "image").as_image()->image;
    check(marked(rings, 29, 11) && !marked(rings, 29, 12), "An ordered inner ring surrounds the hole.");
    auto& mode = *std::ranges::find(f.upstream.front().bindings, BindingTarget{key<ParameterId>("contour_mode")}, &Binding::target);
    mode.sources = {choice("contour_mode", "Unordered")};
    const auto dots = value(f.execute(), "image").as_image()->image;
    check(marked(dots, 29, 11) && !marked(dots, 27, 9), "Unordered vertices do not connect across the interior.");
    mode.sources = {choice("contour_mode", "None")};
    const auto absent = value(f.execute(), "image").as_image()->image;
    check(!marked(absent, 29, 11) && !marked(absent, 25, 8), "Disabled contours draw nothing.");

    select("blob_aabbs");
    f.storage("OK");
    auto& features = std::ranges::find(f.values, input, &RunInput::id)->value;
    features = take(DataValue::image(ImageFrame{take(ImageHandle::copy(layout, members, f.frame))}));
    f.expect_archive_failure(ErrorCode::ResultIdentityMismatch,
        "An independent Blob input with the same coordinates and dimensions cannot annotate the base image.");

    const auto camera = id<ResourceId>();
    f.original.frame = FrameId{camera, 20};
    f.values.front().value = take(DataValue::image(f.original));
    binary.frame = FrameId{camera, 21};
    features = take(DataValue::image(binary));
    f.expect_archive_failure(ErrorCode::ResultIdentityMismatch,
        "Blob marks from a different sequence cannot be archived even with the same origin and pixel grid.");

    // A selected value must keep the identity of the list that produced it.
    auto selected = f.configuration();
    auto& output = selected.workflows.front().nodes.back();
    auto& boxes = *std::ranges::find(output.bindings, BindingTarget{key<InputId>("blob_aabbs")}, &Binding::target);
    boxes.target = key<InputId>("points");
    std::get<OutputReference>(boxes.sources.front()).selector =
        {ElementSelection{0}, FieldSelection{key<FieldId>("centroid")}};
    output.display_styles.clear();
    f.expect_archive_failure(ErrorCode::ResultIdentityMismatch,
        "A point selected from a Blob record still identifies the originating frame.", &selected);

    binary.frame = f.original.frame;
    features = take(DataValue::image(binary));
    check(marked(value(f.execute({}, &selected), "image").as_image()->image, 29, 12),
          "A selected Blob centroid on its own frame is renderable.");
    const auto same_frame = f.execute();
    const auto& archives = f.provider->archive->files;
    check(same_frame.data().status == ExecutionStatus::Succeeded && archives.size() == 2 &&
              cv::imdecode(archives[0].bytes, cv::IMREAD_COLOR).at<cv::Vec3b>(8, 25) == cv::Vec3b(0, 0, 0) &&
              cv::imdecode(archives[1].bytes, cv::IMREAD_COLOR).at<cv::Vec3b>(8, 25) == cv::Vec3b(0, 255, 0),
          "A same-frame detection draws the box edge in the rendered PNG only.");

    select("blob_centroids");
    const auto original = f.original.image.copy_pixels();
    const auto rendered = f.execute();
    const auto& output_frame = *value(rendered, "image").as_image();
    check(output_frame.frame == f.original.frame && f.provider->archive->files.size() == 2,
          "A derived Blob input from the same frame permits both archives and preserves frame identity.");
    const auto& centers = output_frame.image;
    check(marked(centers, 29, 12) && take(centers.row(14))[66*3] == std::byte{255} && !marked(centers, 25, 8),
          "Single-item OK and NG colors are independent of the overall NG judgement.");
    const auto& files = f.provider->archive->files;
    const auto raw = cv::imdecode(files[0].bytes, cv::IMREAD_COLOR);
    const auto annotated = cv::imdecode(files[1].bytes, cv::IMREAD_COLOR);
    check(raw.at<cv::Vec3b>(12, 29) == cv::Vec3b(0,0,0) && annotated.at<cv::Vec3b>(12, 29) == cv::Vec3b(0,255,0) &&
          original == f.original.image.copy_pixels(), "Only the independently encoded rendered PNG contains the marks.");
    f.choice("pixel_mode", "Mono8");
    f.node.display_styles.front().style.opacity = 50;
    const auto mono = value(f.execute(), "image").as_image()->image;
    check(take(mono.row(14))[66] == std::byte{38}, "Mono8 converts red to luminance and applies source opacity.");

    const auto crop_frame = key<CoordinateSystemId>("crop");
    const auto cropped = take(f.original.image.crop({10, 4, 100, 24}, crop_frame));
    f.values.front().value = take(DataValue::image(ImageFrame{cropped, f.original.frame}));
    auto solution = f.configuration();
    auto crop_definition = solution.coordinates.front();
    crop_definition.id = crop_frame;
    solution.coordinates.push_back(crop_definition);
    const auto translated = value(f.execute({}, &solution), "image").as_image()->image;
    check(translated.root_frame() == f.frame && take(translated.row(10))[56] == std::byte{38},
          "Blob root-frame geometry is translated to the crop's pixel origin for archival.");
}

cv::Rect text_bounds(const ImageHandle& image)
{
    int left = static_cast<int>(image.width()), right = -1, top = static_cast<int>(image.height()), bottom = -1;
    for (int y = 0; y < static_cast<int>(image.height()); ++y) {
        const auto row = take(image.row(y));
        for (int x = 0; x < static_cast<int>(image.width()); ++x) {
            if (row[3 * x + 1] == std::byte{}) {
                continue;
            }
            left = std::min(left, x);
            right = std::max(right, x);
            top = std::min(top, y);
            bottom = std::max(bottom, y);
        }
    }
    check(right >= left && bottom >= top, "Text must render nonempty glyphs.");
    return {left, top, right - left + 1, bottom - top + 1};
}

void font_scale_and_position()
{
    Fixture f;
    f.set("font_size", ConfigValue::integer(9));
    f.set("text", take(ConfigValue::string("AB")));
    f.set("text_x", ConfigValue::integer(180));
    const auto original = text_bounds(value(f.execute(), "image").as_image()->image);
    check(original.x >= 180 && original.y >= 0, "Text starts at the configured origin.");
    f.set("text_x", ConfigValue::integer(217));
    f.set("text_y", ConfigValue::integer(4));
    const auto placed = text_bounds(value(f.execute(), "image").as_image()->image);
    check(placed.x - original.x == 37 && placed.y - original.y == 4 && placed.size() == original.size(),
          "Changing text X/Y translates the glyphs exactly without resizing.");
    f.choice("scale_mode", "Display");
    const auto display = text_bounds(value(f.execute(), "image").as_image()->image);
    check(display.width > placed.width && display.height > placed.height,
          "1000 px image increases the stored font size with the display multiplier.");
    f.choice("scale_mode", "Custom");
    f.set("text_scale", take(ConfigValue::real(2)));
    const auto custom = text_bounds(value(f.execute(), "image").as_image()->image);
    check(custom.width == 2 * placed.width && custom.height == placed.height,
          "The custom font width multiplier stretches the glyphs horizontally and preserves their original height.");
    f.set("text", take(ConfigValue::string("")));
    f.point("center", 40, 16);
    f.set("line_scale", take(ConfigValue::real(3)));
    const auto enlarged = f.execute();
    check(marked(value(enlarged, "image").as_image()->image, 42, 17),
          "Custom stroke multiplier increases actual pixel coverage.");
}

void region_and_mask()
{
    Fixture f;
    const auto shift = Transform2D{f.frame,
                                   f.frame,
                                   MeasurementUnit::Pixel,
                                   MeasurementUnit::Pixel,
                                   TransformModel::Affine,
                                   {1, 0, 8, 0, 1, 0, 0, 0, 1}};
    RegionDefinition region{id<RegionId>(),
                            f.frame,
                            MeasurementUnit::Pixel,
                            RegionPrimitive{f.frame, MeasurementUnit::Pixel, AxisAlignedRect{8, 6, 22, 20}, 0, shift},
                            {RegionPrimitive{f.frame, MeasurementUnit::Pixel, AxisAlignedRect{20, 10, 10, 8}}}};
    f.bind("regions", "effective_roi", take(DataValue::region2d(region)), true);
    const auto outline = f.execute();
    const auto& pixels = value(outline, "image").as_image()->image;
    check(marked(pixels, 16, 6) && marked(pixels, 37, 25) && !marked(pixels, 8, 6),
          "ROI outlines use the upstream affine placement and exact included pixel footprint.");
    check(marked(pixels, 20, 10) && marked(pixels, 29, 17) && !marked(pixels, 24, 13) && !marked(pixels, 18, 12),
          "ROI exclusion contour is visible while exclusion and inclusion interiors remain unchanged.");
    std::vector<std::byte> bytes(1000 * 32);
    bytes[12 * 1000 + 18] = std::byte{255};
    RasterMask mask{take(ImageHandle::copy({1000, 32, 1000, {PixelDepth::UInt8, ChannelOrder::Mono}}, bytes, f.frame)),
                    {f.frame, 1000, 32, {}, MaskSampling::None},
                    {}};
    f.bind("masks", "roi_mask", take(DataValue::raster_mask(mask)), true);
    auto combined = f.execute();
    const auto mask_row = take(value(combined, "image").as_image()->image.row(12));
    check(mask_row[18 * 3 + 1] == std::byte{89} && mask_row[17 * 3 + 1] == std::byte{},
          "An unstyled mask blends exactly 35 percent and leaves the adjacent pixel unchanged.");
}

void cropped_mask_archive()
{
    Fixture f;
    f.storage("OK");
    const auto crop = key<CoordinateSystemId>("crop");
    const auto base = take(f.original.image.crop({10, 4, 100, 24}, crop));
    f.values.front().value = take(DataValue::image(ImageFrame{base}));
    std::vector<std::byte> bytes(100 * 24);
    bytes[12 * 100 + 18] = std::byte{255};
    const auto mask = [&](const ImageHandle& view) {
        const auto pixels = take(view.copy_with_pixels({100, 24, 100, {PixelDepth::UInt8, ChannelOrder::Mono}}, bytes));
        return take(DataValue::raster_mask({pixels, {crop, 100, 24, {}, MaskSampling::None}, {}}));
    };
    f.bind("masks", "selection", mask(base), true);
    auto solution = f.configuration();
    auto coordinates = solution.coordinates.front();
    coordinates.id = crop;
    solution.coordinates.push_back(coordinates);
    const auto image = value(f.execute({}, &solution), "image").as_image()->image;
    check(marked(image, 18, 12) && !marked(image, 17, 12) && f.provider->archive->files.size() == 2,
          "An aligned mask shares the crop's pixel origin and marks the expected pixel.");

    f.values.back().value = mask(take(f.original.image.crop({11, 4, 100, 24}, crop)));
    f.expect_archive_failure(ErrorCode::CoordinateMismatch,
        "A mask from a sibling crop shifted one column cannot be archived on the same named grid.", &solution);
}

void jpeg_and_naming()
{
    Fixture f;
    f.storage("OK");
    f.choice("file_format", "JPEG");
    std::vector<std::byte> texture(1000 * 32 * 3);
    for (std::size_t i = 0; i < texture.size(); ++i) {
        texture[i] = static_cast<std::byte>((i * 113 + (i / 19) * 71) % 256);
    }
    f.original = {
        take(ImageHandle::copy({1000, 32, 3000, {PixelDepth::UInt8, ChannelOrder::BGR}}, texture, f.frame)), {}, {}};
    f.values.front().value = take(DataValue::image(f.original));
    f.set("save_rendered", ConfigValue::boolean(false));
    f.set("jpeg_quality", ConfigValue::integer(15));
    f.choice("original_suffix", "Time");
    auto first = f.execute();
    const auto low = f.provider->archive->files.at(0).bytes;
    check(!missing(first, "original_name") && f.provider->archive->files.at(0).suffix == ArchiveSuffix::Time,
          "Time suffix propagates with the JPEG image.");
    f.set("jpeg_quality", ConfigValue::integer(95));
    f.choice("original_suffix", "None");
    f.execute();
    const auto& high = f.provider->archive->files.at(0).bytes;
    check(high.size() > low.size() && !cv::imdecode(high, cv::IMREAD_COLOR).empty() &&
              !cv::imdecode(low, cv::IMREAD_COLOR).empty(),
          "JPEG quality 95 preserves more encoded detail than quality 15 for the fixed textured image.");
    check(f.provider->archive->files.at(0).suffix == ArchiveSuffix::None, "No suffix reaches the writer explicitly.");
    f.choice("original_suffix", "Sequence");
    f.execute();
    check(f.provider->archive->files.at(0).suffix == ArchiveSuffix::Sequence,
          "Sequence suffix reaches the writer explicitly.");
}

void storage_modes()
{
    for (auto condition : {"All", "OK", "NG", "None"}) {
        for (auto verdict : {"OK", "NG"}) {
            Fixture f;
            f.storage(verdict);
            f.choice("save_condition", condition);
            f.point("a", 10, 10);
            const auto result = f.execute();
            check(*value(result, "module_status").as_int64() == 1, "Own success independent of inspection judgement.");
            const bool saved = std::string_view(condition) == "All" || std::string_view(condition) == verdict;
            check(f.provider->archive->files.size() == (saved ? 2u : 0u), "Filtering counts.");
            check(missing(result, "original_name") == !saved && missing(result, "rendered_path") == !saved,
                  "Conditional archive output slots.");
            if (saved) {
                const auto& files = f.provider->archive->files;
                check(f.provider->archive->options.verdict == verdict, "Archive receives correct OK/NG.");
                const auto raw = cv::imdecode(files[0].bytes, cv::IMREAD_COLOR);
                const auto marked = cv::imdecode(files[1].bytes, cv::IMREAD_COLOR);
                check(raw.at<cv::Vec3b>(10, 10)[1] == 0 && marked.at<cv::Vec3b>(10, 10)[1] == 255,
                      "Separately encoded original/rendered pixels.");
            }
        }
    }
    for (auto format : {"BMP", "JPEG", "PNG"}) {
        Fixture f;
        f.storage("OK");
        f.choice("file_format", format);
        f.set("jpeg_quality", ConfigValue::integer(50));
        f.set("output_enabled", ConfigValue::boolean(false));
        f.set("save_rendered", ConfigValue::boolean(false));
        const auto result = f.execute();
        check(missing(result, "image") && !missing(result, "original_path") && missing(result, "rendered_path"),
              "Save without publishing image.");
        check(std::get<NotProduced>(result.output(key<OutputId>("rendered_path"))->content).reason ==
                  OutputAbsenceReason::ConditionNotMet,
              "Disabled rendered storage has a conditional absence.");
        check(!cv::imdecode(f.provider->archive->files.at(0).bytes, cv::IMREAD_COLOR).empty(),
              "Encoded format can be decoded.");
    }
    Fixture capacity;
    capacity.storage("OK");
    capacity.set("min_free", ConfigValue::integer(2));
    capacity.set("retention_days", ConfigValue::integer(500));
    for (const auto& [unit, expected] :
         {std::pair{"MB", std::uint64_t{2} << 20}, std::pair{"GB", std::uint64_t{2} << 30}}) {
        capacity.choice("space_unit", unit);
        const auto stored = capacity.execute();
        const auto& options = capacity.provider->archive->options;
        check(!missing(stored, "original_name") && options.minimum_free_bytes == expected &&
                  options.retention_days == 500,
              "The 500-day setting and minimum free space in MB or GB reach the writer in the correct units.");
    }
    Fixture failure;
    failure.storage("NG");
    failure.provider->archive->fail = true;
    const auto result = failure.execute();
    check(result.data().status == ExecutionStatus::Failed && !result.data().diagnostics.empty() &&
              result.data().diagnostics.front().message.find("Committed:") != std::string::npos,
          "Partial external effects are reported with the committed artifact.");
}
} // namespace
int main(int argc, char** argv)
{
    try {
        if (argc == 2 && std::string_view(argv[1]) == "migration") {
            source_style_roundtrip(true);
            legacy_package_migration();
            return 0;
        }
        if (argc == 2 && std::string_view(argv[1]) == "blob_analysis") {
            analysis_blob_layers();
            return 0;
        }
        render_and_publish();
        line_styles_and_placement();
        independent_circle_archive();
        traced_circle_archive();
        cropped_circle_archive();
        untraced_circle_archive();
        selectable_blob_items();
        font_scale_and_position();
        region_and_mask();
        cropped_mask_archive();
        jpeg_and_naming();
        storage_modes();
        source_style_roundtrip();
        typed_trigger_directories();
    }
    catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
