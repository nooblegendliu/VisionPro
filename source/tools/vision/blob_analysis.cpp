#include "blob_analysis.hpp"
#include "opencv_image.hpp"
#include "region_geometry.hpp"
#include "segmentation_roi.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>

namespace visionpro::tools::vision {
namespace {
using namespace core;
using namespace blob_analysis;

struct Settings {
    Options algorithm;
    Criteria criteria;
    bool output_mask;
};

Result<Settings> read_settings(const InvocationContextData& call)
{
    const auto value = [&](std::string_view name) -> const DataValue& {
        return std::ranges::find(call.parameters, key<ParameterId>(name), &FixedInvocationParameter::id)->value;
    };
    const auto integer = [&](std::string_view name) { return *value(name).as_int64(); };
    const auto real = [&](std::string_view name) { return *value(name).as_float64(); };
    const auto enabled = [&](std::string_view name) { return *value(name).as_bool(); };
    const auto choice = [&](std::string_view name) { return value(name).as_enum()->text(); };
    const auto inverted = [&](const std::string& prefix) {
        DiagnosticLocation where;
        where.parameter = key<ParameterId>(prefix + "_max");
        return Diagnostic{ErrorCode::ConstraintViolation, Severity::Error, where, "Range maximum is below minimum: " + prefix};
    };

    Settings settings{{}, {}, enabled("output_mask")};
    auto& options = settings.algorithm;
    const auto method = choice("threshold_method");
    if (method == "None") { options.method = Method::None; }
    if (method == "Dual") { options.method = Method::Dual; }
    if (method == "Otsu") { options.method = Method::Otsu; }
    if (method == "Single" || method == "Otsu") { options.bright = choice("polarity") == "Bright"; }
    if (method == "Single" || method == "Dual") { options.low_threshold = static_cast<int>(integer("low_threshold")); }
    if (method == "Dual") { options.high_threshold = static_cast<int>(integer("high_threshold")); }
    options.connectivity = choice("connectivity") == "Four" ? 4 : 8;
    options.hole_fill_max_area = integer("hole_fill_max_area");
    options.max_results = static_cast<int>(integer("max_results"));
    constexpr std::pair<std::string_view, SortKey> sort_keys[] = {{"Area", SortKey::Area}, {"Perimeter", SortKey::Perimeter},
        {"CentroidX", SortKey::CentroidX}, {"CentroidY", SortKey::CentroidY}, {"LongAxis", SortKey::LongAxis},
        {"ShortAxis", SortKey::ShortAxis}, {"Circularity", SortKey::Circularity}, {"ScanOrder", SortKey::ScanOrder}};
    const auto sort = choice("sort_key");
    options.sort_key = std::ranges::find_if(sort_keys, [sort](auto entry) { return entry.first == sort; })->second;
    options.descending = options.sort_key != SortKey::ScanOrder && choice("sort_direction") == "Descending";
    const auto contour = choice("contour_mode");
    if (contour == "Ordered") { options.contour_mode = ContourMode::Ordered; }
    if (contour == "Unordered") { options.contour_mode = ContourMode::Unordered; }
    options.output_binary = enabled("output_binary");
    options.output_blob_image = enabled("output_blob_image");
    options.output_histogram = enabled("output_histogram");

    auto& criteria = settings.criteria;
    const auto interval = [&](const std::string& id) { return RealRange{real(id + "_min"), real(id + "_max")}; };
    for (const auto& feature : features) {
        const std::string name(feature.id);
        const auto judge = "judge_" + name;
        if (feature.filter && enabled(name + "_filter_enabled")) {
            const auto bounds = interval(name);
            if (bounds.minimum > bounds.maximum) { return inverted(name); }
            options.filters.push_back({feature.feature, bounds.minimum, bounds.maximum});
        }
        if (feature.judge && enabled(judge + "_enabled")) {
            const auto bounds = interval(judge);
            if (bounds.minimum > bounds.maximum) { return inverted(judge); }
            criteria.items.push_back({feature.feature, bounds.minimum, bounds.maximum});
        }
    }
    if (enabled("judge_count_enabled")) {
        criteria.count_before_limit = choice("judge_count_source") == "Eligible";
        criteria.count = IntegerRange{integer("judge_count_min"), integer("judge_count_max")};
        if (criteria.count->minimum > criteria.count->maximum) { return inverted("judge_count"); }
    }
    if (enabled("judge_total_area_enabled")) {
        criteria.total_area = interval("judge_total_area");
        if (criteria.total_area->minimum > criteria.total_area->maximum) { return inverted("judge_total_area"); }
    }
    return settings;
}

void publish_image(ToolCompletion& result, const std::string& prefix, const ImageFrame& image)
{
    const auto& handle = image.image;
    const auto put = [&](const char* suffix, DataValue value) {
        result.outputs.push_back({key<OutputId>(prefix + suffix), std::move(value)});
    };
    std::vector<std::uint8_t> packed(handle.width() * handle.height());
    for (std::size_t y = 0; y < handle.height(); ++y) {
        const auto row = std::get<std::span<const std::byte>>(handle.row(y));
        std::memcpy(packed.data() + y * handle.width(), row.data(), row.size());
    }
    put("_image", std::get<DataValue>(DataValue::image(image)));
    put("_data", DataValue::binary(packed));
    put("_width", DataValue::integer(handle.width()));
    put("_height", DataValue::integer(handle.height()));
    put("_pixel_format", DataValue::integer(17301505)); // Mono8 (PFNC)
}

class BlobAnalysisTool final : public ToolInstance {
public:
    explicit BlobAnalysisTool(const ToolExecutionConfiguration& config) : ToolInstance(config) {}
private:
    Result<InvocationStart> begin(std::shared_ptr<const InvocationContext> context, InvocationCompletion completion) override
    {
        const auto started = std::chrono::steady_clock::now();
        const auto& call = context->data();
        const auto& descriptor = call.configuration.data().tool;
        const auto& image = *std::ranges::find(call.inputs, key<InputId>("image"), &FixedToolInput::id)->value.as_image();
        const auto& handle = image.image;
        DiagnosticLocation input;
        input.input = key<InputId>("image");
        if (handle.format() != PixelFormat{PixelDepth::UInt8, ChannelOrder::Mono}) {
            return Diagnostic{ErrorCode::UnsupportedPixelFormat, Severity::Error, input, "Blob analysis requires a Mono8 image. Select the source's Mono8 output."};
        }
        auto settings_result = read_settings(call);
        if (auto* error = std::get_if<Diagnostic>(&settings_result)) { return std::move(*error); }
        const auto& settings = std::get<Settings>(settings_result);
        const auto& options = settings.algorithm;
        // Each enabled image publishes packed bytes as well as the image. mask_image shares roi_mask storage.
        constexpr std::size_t max_image_pixels = 64ull * 1024 * 1024;
        constexpr std::size_t publication_budget = 256ull * 1024 * 1024;
        const auto bytes_per_pixel = 1 + 2 * (int(options.output_binary) + int(options.output_blob_image)) + int(settings.output_mask);
        const auto pixel_limit = std::min(max_image_pixels, publication_budget / bytes_per_pixel);
        if (handle.width() > pixel_limit / handle.height()) {
            return Diagnostic{ErrorCode::SizeOverflow, Severity::Error, input, "Blob image exceeds the label or output byte budget."};
        }
        const auto cancelled = [&] { return completion.cancellation_requested(); };
        const auto stopped = [&]() -> InvocationStart {
            return ToolCompletion{call.identity, ToolCompletionStatus::Cancelled, ToolJudgement::NotEvaluated, {}, {}};
        };
        if (cancelled()) { return stopped(); }
        auto roi = segmentation_roi(image, call);
        if (auto* error = std::get_if<Diagnostic>(&roi)) { return std::move(*error); }
        const auto& region = std::get<RoiEvaluation>(roi);
        auto source = to_cv_mat(handle);
        if (auto* error = std::get_if<Diagnostic>(&source)) { return std::move(*error); }
        auto members = to_cv_mat(region.mask.pixels);
        if (auto* error = std::get_if<Diagnostic>(&members)) { return std::move(*error); }
        auto analyzed = analyze(std::get<cv::Mat>(source), std::get<cv::Mat>(members), options, cancelled);
        if (cancelled()) { return stopped(); }
        if (auto* error = std::get_if<Diagnostic>(&analyzed)) { return std::move(*error); }
        const auto& analysis = std::get<Analysis>(analyzed);
        ToolCompletion result{call.identity, ToolCompletionStatus::Succeeded, ToolJudgement::NotEvaluated, {}, {}};
        auto items = publish_items(result, analysis, options, settings.criteria, handle.coordinate_frame(), completion);
        if (cancelled()) { return stopped(); }
        if (auto* error = std::get_if<Diagnostic>(&items)) { return std::move(*error); }
        const bool geometry = std::ranges::none_of(call.inputs, [](const auto& i) { return i.id.text() == "mask_source"; });
        const auto& effective = std::get<RegionDefinition>(region.effective_region);
        auto projected = region_geometry::publish(result.outputs, effective, handle, geometry, descriptor, true);
        if (auto* error = std::get_if<Diagnostic>(&projected)) { return std::move(*error); }
        const auto put = [&](std::string_view id, DataValue value) { result.outputs.push_back({key<OutputId>(id), std::move(value)}); };
        if (geometry) { put("effective_roi", std::get<DataValue>(DataValue::region2d(effective))); }
        put("roi_mask", std::get<DataValue>(DataValue::raster_mask(region.mask)));
        if (settings.output_mask) {
            publish_image(result, "mask", {region.mask.pixels, image.frame, image.captured_at, image.acquisition});
        }
        for (const auto& [prefix, matrix] : {std::pair{"binary", &analysis.binary_image}, {"blob", &analysis.blob_image}}) {
            if (matrix->empty()) { continue; }
            auto copied = copy_from_cv_mat(*matrix, handle.format(), image);
            if (auto* error = std::get_if<Diagnostic>(&copied)) { return std::move(*error); }
            auto& frame = std::get<ImageFrame>(copied);
            frame.acquisition = image.acquisition;
            publish_image(result, prefix, frame);
        }
        if (cancelled()) { return stopped(); }
        result.elapsed = std::chrono::steady_clock::now() - started;
        put("module_status", DataValue::integer(1));
        put("elapsed_ms", std::get<DataValue>(DataValue::real(std::chrono::duration<double, std::milli>(*result.elapsed).count())));
        return InvocationStart{std::move(result)};
    }
};

class BlobAnalysisFactory final : public ToolInstanceFactory {
    Result<std::shared_ptr<ToolInstance>> create(const ToolExecutionConfiguration& config) override
    { return std::shared_ptr<ToolInstance>{std::make_shared<BlobAnalysisTool>(config)}; }
};
} // namespace

core::ToolRegistration blob_analysis_registration(core::ToolDescriptor descriptor)
{
    const auto schema = descriptor.schema.id;
    return {std::move(descriptor), {schema, 1, 1, {}}, std::make_shared<BlobAnalysisFactory>()};
}
} // namespace visionpro::tools::vision
