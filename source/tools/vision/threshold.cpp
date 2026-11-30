#include "threshold.hpp"

#include "opencv_image.hpp"
#include "roi.hpp"
#include "threshold_geometry.hpp"

#include <visionpro/core/schema_id_factory.hpp>
#include <visionpro/core/id_factory.hpp>
#include <visionpro/infrastructure/region_text.hpp>

#include <opencv2/imgproc.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>

namespace visionpro::tools::vision {
namespace {
using namespace core;

template<SchemaIdentity Id> Id key(std::string_view spelling)
{ return std::get<Id>(SchemaIdFactory::parse<Id>(spelling)); }

struct Settings {
    const InvocationContextData& invocation;

    const DataValue& value(std::string_view name) const
    { return std::ranges::find(invocation.parameters, key<ParameterId>(name), &FixedInvocationParameter::id)->value; }
    int integer(std::string_view name) const { return static_cast<int>(*value(name).as_int64()); }
    double real(std::string_view name) const { return *value(name).as_float64(); }
    std::string_view choice(std::string_view name) const { return value(name).as_enum()->text(); }
};

Diagnostic invalid_parameter(std::string_view id, std::string message)
{
    DiagnosticLocation where;
    where.parameter = key<ParameterId>(id);
    return {ErrorCode::ConstraintViolation, Severity::Error, std::move(where), std::move(message)};
}

// The geometric raster already accounts for every shield. The source image supplies
// membership for this invocation only and may use any nonzero Mono8 value.
Result<RasterMask> apply_image_roi(const ImageHandle& source, const RasterMask& shields, EmptyRegionPolicy empty)
{
    const auto& target = shields.pixels;
    const auto fail = [](ErrorCode code, std::string message) {
        DiagnosticLocation where;
        where.input = key<InputId>("mask_source");
        return Diagnostic{code, Severity::Error, std::move(where), std::move(message)};
    };
    if (source.format() != PixelFormat{PixelDepth::UInt8, ChannelOrder::Mono}) {
        return fail(ErrorCode::UnsupportedPixelFormat, "ROI mask image must be Mono8.");
    }
    if (source.width() != target.width() || source.height() != target.height()) {
        return fail(ErrorCode::InvalidMask, "ROI mask image dimensions must match the input image.");
    }
    if (source.coordinate_frame() != target.coordinate_frame() || source.root_frame() != target.root_frame()
        || source.origin_x() != target.origin_x() || source.origin_y() != target.origin_y()) {
        return fail(ErrorCode::CoordinateMismatch, "ROI mask image must share the input image's pixel coordinates and origin.");
    }
    auto pixels = target.copy_pixels();
    bool any = false;
    for (std::size_t y = 0; y < target.height(); ++y) {
        const auto row = std::get<std::span<const std::byte>>(source.row(y));
        auto members = std::span{pixels}.subspan(y * target.width(), target.width());
        for (std::size_t x = 0; x < members.size(); ++x) {
            if (row[x] == std::byte{0}) { members[x] = std::byte{0}; }
            any |= members[x] != std::byte{0};
        }
    }
    if (!any && empty == EmptyRegionPolicy::Error) { return fail(ErrorCode::EmptyRegion, "ROI mask has no unshielded pixels."); }
    auto copied = target.copy_with_pixels({target.width(), target.height(), target.width(), target.format()}, pixels);
    if (auto* failure = std::get_if<Diagnostic>(&copied)) { return std::move(*failure); }
    return RasterMask{std::get<ImageHandle>(std::move(copied)), shields.mapping, shields.valid_pixels};
}

// Excluded samples do not influence the threshold. The first maximum wins ties.
int otsu_cutoff(const cv::Mat& input, const cv::Mat& members)
{
    std::array<std::uint64_t, 256> counts{};
    std::uint64_t samples = 0;
    double sum = 0;
    for (int y = 0; y < input.rows; ++y) {
        const auto* row = input.ptr<uchar>(y);
        const auto* mask = members.ptr<uchar>(y);
        for (int x = 0; x < input.cols; ++x) {
            if (mask[x]) {
                ++counts[row[x]];
                ++samples;
                sum += row[x];
            }
        }
    }
    int cutoff = 0;
    double best = -1;
    double lower_sum = 0;
    std::uint64_t lower_count = 0;
    for (int level = 0; level < 255; ++level) {
        lower_count += counts[level];
        if (lower_count == samples) { break; }
        if (!lower_count) { continue; }
        lower_sum += static_cast<double>(counts[level]) * level;
        const auto upper_count = static_cast<double>(samples - lower_count);
        const double delta = lower_sum / static_cast<double>(lower_count) - (sum - lower_sum) / upper_count;
        const double variance = static_cast<double>(lower_count) * upper_count * delta * delta;
        if (variance > best) { best = variance; cutoff = level; }
    }
    return cutoff;
}

Result<cv::Mat> local_binary(const cv::Mat& input, const cv::Mat& membership, const Settings& parameters,
    std::string_view method)
{
    const bool gaussian = method == "Gaussian";
    const bool sauvola = method == "Sauvola";
    const int width = parameters.integer(gaussian ? "gaussian_kernel" : (sauvola ? "sauvola_width" : "kernel_width"));
    const int height = gaussian ? width : parameters.integer(sauvola ? "sauvola_height" : "kernel_height");
    const double sigma = gaussian ? parameters.real("sigma") : 0;
    if (gaussian && width % 2 == 0) { return invalid_parameter("gaussian_kernel", "The Gaussian kernel must be odd."); }
    if (gaussian && sigma <= 0) { return invalid_parameter("sigma", "Gaussian standard deviation must be positive."); }
    if (sauvola && parameters.real("r") <= 0) { return invalid_parameter("r", "Sauvola dynamic range must be positive."); }

    cv::Mat weights, signal;
    membership.convertTo(weights, CV_64F, 1.0 / 255);
    input.convertTo(signal, CV_64F);
    const cv::Size size{width, height};
    const auto filter = [&](const cv::Mat& samples) {
        cv::Mat filtered;
        if (gaussian) { cv::GaussianBlur(samples, filtered, size, sigma, sigma, cv::BORDER_REFLECT_101); }
        else { cv::boxFilter(samples, filtered, CV_64F, size, {-1, -1}, false, cv::BORDER_REFLECT_101); }
        return filtered;
    };
    cv::Mat denominator = filter(weights);
    denominator.setTo(1, denominator == 0); // Empty windows only occur outside the effective ROI.
    const cv::Mat weighted = signal.mul(weights);
    const cv::Mat mean = filter(weighted) / denominator;
    cv::Mat result;
    if (sauvola) {
        cv::Mat variance = filter(weighted.mul(signal)) / denominator - mean.mul(mean);
        cv::max(variance, 0, variance);
        cv::sqrt(variance, variance);
        const cv::Mat cutoff = mean.mul(1 + parameters.real("k") * (variance / parameters.real("r") - 1));
        cv::compare(signal, cutoff, result, parameters.choice("polarity") == "Bright" ? cv::CMP_GT : cv::CMP_LT);
    } else {
        cv::Mat background, difference;
        mean.convertTo(background, CV_8U);
        cv::subtract(input, background, difference, cv::noArray(), CV_16S);
        const auto compare = parameters.choice("comparison");
        const int op = compare == "GreaterEqual" ? cv::CMP_GE : compare == "LessEqual" ? cv::CMP_LE
            : compare == "Equal" ? cv::CMP_EQ : cv::CMP_NE;
        cv::compare(difference, parameters.integer("offset"), result, op);
    }
    return result;
}

Result<ImageFrame> threshold_image(const ImageFrame& image, const RasterMask& mask, const Settings& parameters)
{
    auto source = to_cv_mat(image.image);
    if (auto* failure = std::get_if<Diagnostic>(&source)) { return std::move(*failure); }
    auto membership = to_cv_mat(mask.pixels);
    if (auto* failure = std::get_if<Diagnostic>(&membership)) { return std::move(*failure); }
    const auto& input = std::get<cv::Mat>(source);
    const auto& members = std::get<cv::Mat>(membership);
    const auto method = parameters.choice("method");
    cv::Mat classified;
    try {
        if (method == "Legacy") {
            cv::threshold(input, classified, parameters.integer("threshold"), 255,
                parameters.choice("mode") == "Binary" ? cv::THRESH_BINARY : cv::THRESH_BINARY_INV);
        } else if (method == "Hard") {
            const int low = parameters.integer("low_threshold"), high = parameters.integer("high_threshold");
            cv::inRange(input, std::min(low, high), std::max(low, high), classified);
            if (low > high) { cv::bitwise_not(classified, classified); }
        } else if (method == "Auto") {
            cv::threshold(input, classified, otsu_cutoff(input, members), 255, cv::THRESH_BINARY);
        } else {
            auto local = local_binary(input, members, parameters, method);
            if (auto* failure = std::get_if<Diagnostic>(&local)) { return std::move(*failure); }
            classified = std::get<cv::Mat>(std::move(local));
        }
        if (method != "Legacy" && parameters.choice("outside") == "Original") {
            input.copyTo(classified, members == 0);
        } else {
            cv::bitwise_and(classified, members, classified);
        }
        return copy_from_cv_mat(classified, image.image.format(), image);
    } catch (const cv::Exception& failure) {
        return opencv_error(ErrorCode::ExecutionBoundaryFailure, "threshold", failure);
    }
}

class ThresholdTool final : public ToolInstance {
public:
    explicit ThresholdTool(const ToolExecutionConfiguration& configuration) : ToolInstance(configuration) {}

private:
    Result<InvocationStart> begin(std::shared_ptr<const InvocationContext> context, InvocationCompletion) override
    {
        const auto start = std::chrono::steady_clock::now();
        const auto& invocation = context->data();
        const auto& input = *std::ranges::find(invocation.inputs, key<InputId>("image"), &FixedToolInput::id);
        const auto& image = *input.value.as_image();
        if (auto checked = validate_image_support(invocation.configuration.data().tool, image.image);
            auto* failure = std::get_if<Diagnostic>(&checked)) {
            failure->location.input = input.id;
            return std::move(*failure);
        }
        const Settings parameters{invocation};
        const auto mask_source = std::ranges::find(invocation.inputs, key<InputId>("mask_source"), &FixedToolInput::id);
        const bool image_roi = mask_source != invocation.inputs.end();
        const auto& field = parameters.value("roi");
        const auto* local = image_roi ? field.optional_value() : &field;
        const auto& coordinates = image.image.coordinate_frame();
        auto configured = local ? *local->as_region2d() : RegionDefinition{
            std::get<RegionId>(IdFactory::parse<RegionId>(invocation.identity.invocation.node.to_string())),
            coordinates, MeasurementUnit::Pixel, RegionPrimitive{coordinates, MeasurementUnit::Pixel, FullImageRegion{}}, {}};
        if (image_roi) {
            if (configured.exclusions.empty()) {
                configured.coordinate_frame = coordinates;
                configured.unit = MeasurementUnit::Pixel;
            }
            configured.source = RegionPrimitive{configured.coordinate_frame, configured.unit, FullImageRegion{}};
        }
        const auto shields = std::ranges::find(invocation.inputs, key<InputId>("shield_source"), &FixedToolInput::id);
        if (shields != invocation.inputs.end() && !shields->value.as_string()->empty()) {
            auto decoded = infrastructure::append_shield_regions(*shields->value.as_string(), configured);
            if (auto* failure = std::get_if<Diagnostic>(&decoded)) {
                failure->location.input = shields->id;
                return std::move(*failure);
            }
        }
        std::span<const InvocationResourceLease> resources = invocation.resources;
        if (image_roi && std::ranges::none_of(configured.exclusions, [](const RegionSource& source) {
            const auto* primitive = std::get_if<RegionPrimitive>(&source);
            return primitive && std::holds_alternative<MaskConfig>(primitive->geometry);
        })) { resources = {}; }
        auto evaluated = evaluate_roi(image.image, configured, ToolValueTarget{key<ParameterId>("roi")},
            invocation.regions, resources);
        if (auto* failure = std::get_if<Diagnostic>(&evaluated)) { return std::move(*failure); }
        auto& region = std::get<RoiEvaluation>(evaluated);
        if (auto* failure = std::get_if<Diagnostic>(&region.effective_region)) { return std::move(*failure); }
        const auto& effective = std::get<RegionDefinition>(region.effective_region);
        if (image_roi) {
            auto combined = apply_image_roi(mask_source->value.as_image()->image, region.mask, configured.empty_policy);
            if (auto* failure = std::get_if<Diagnostic>(&combined)) { return std::move(*failure); }
            region.mask = std::get<RasterMask>(std::move(combined));
        }
        auto thresholded = threshold_image(image, region.mask, parameters);
        if (auto* failure = std::get_if<Diagnostic>(&thresholded)) { return std::move(*failure); }
        auto& frame = std::get<ImageFrame>(thresholded);
        frame.acquisition = image.acquisition;
        ToolCompletion result{invocation.identity, ToolCompletionStatus::Succeeded, ToolJudgement::NotEvaluated, {}, {}};
        const auto put = [&](std::string_view id, DataValue value) {
            result.outputs.push_back({key<OutputId>(id), std::move(value)});
        };
        put("binary", std::get<DataValue>(DataValue::image(frame)));
        if (!image_roi) { put("effective_roi", std::get<DataValue>(DataValue::region2d(effective))); }
        put("roi_mask", std::get<DataValue>(DataValue::raster_mask(region.mask)));
        if (parameters.choice("method") == "Legacy") { return InvocationStart{std::move(result)}; }

        const auto width = static_cast<std::int64_t>(frame.image.width()), height = static_cast<std::int64_t>(frame.image.height());
        std::vector<std::uint8_t> packed(frame.image.width() * frame.image.height());
        for (std::size_t y = 0; y < frame.image.height(); ++y) {
            const auto row = std::get<std::span<const std::byte>>(frame.image.row(y));
            std::memcpy(packed.data() + y * frame.image.width(), row.data(), row.size());
        }
        put("image_data", DataValue::binary(packed));
        put("image_width", DataValue::integer(width));
        put("image_height", DataValue::integer(height));
        put("pixel_format", DataValue::integer(17301505));
        if (*parameters.value("output_mask").as_bool()) {
            put("mask_image", std::get<DataValue>(DataValue::image({region.mask.pixels, image.frame, image.captured_at, image.acquisition})));
            put("mask_width", DataValue::integer(width));
            put("mask_height", DataValue::integer(height));
            put("mask_pixel_format", DataValue::integer(17301505));
        }
        auto geometry = threshold_geometry::publish(result.outputs, effective, image.image, !image_roi);
        if (auto* failure = std::get_if<Diagnostic>(&geometry)) { return std::move(*failure); }
        put("module_status", DataValue::integer(1));
        const auto elapsed = std::chrono::steady_clock::now() - start;
        result.elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed);
        put("elapsed_ms", std::get<DataValue>(DataValue::real(std::chrono::duration<double, std::milli>(elapsed).count())));
        return InvocationStart{std::move(result)};
    }
};

class ThresholdFactory final : public ToolInstanceFactory {
    Result<std::shared_ptr<ToolInstance>> create(const ToolExecutionConfiguration& configuration) override
    { return std::shared_ptr<ToolInstance>{std::make_shared<ThresholdTool>(configuration)}; }
};
} // namespace

core::ToolRegistration threshold_registration(core::ToolDescriptor descriptor)
{
    const auto schema = descriptor.schema.id;
    const auto version = descriptor.schema.version;
    return {std::move(descriptor), {schema, version, version, {}}, std::make_shared<ThresholdFactory>()};
}

} // namespace visionpro::tools::vision
