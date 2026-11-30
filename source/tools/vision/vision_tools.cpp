#include "vision_tools.hpp"
#include "blob.hpp"
#include "blob_analysis.hpp"
#include "calibration.hpp"
#include "class_map_tool.hpp"
#include "inspection.hpp"
#include "integer_range.hpp"
#include "image_output.hpp"
#include "read_file.hpp"
#include "threshold.hpp"
#include "region_geometry.hpp"

#include <visionpro/core/schema_id_factory.hpp>
#include <visionpro/workflow/threshold_migration.hpp>

#include <algorithm>
#include <array>

namespace visionpro::tools::vision {
namespace {
using namespace core;
using Check = Result<std::monostate>;

constexpr std::uint32_t schema_version = 1;
constexpr PixelFormat mono8{PixelDepth::UInt8, ChannelOrder::Mono};
constexpr ValueSemantics pixels{MeasurementUnit::Pixel, {}};

template<SchemaIdentity Id>
Id key(std::string_view name)
{ return std::get<Id>(SchemaIdFactory::parse<Id>(name)); }

ToolDescriptor descriptor(std::string_view id, std::string name)
{
    return {key<ToolTypeId>(id), std::move(name), 1, {key<SchemaId>(id), schema_version, {}},
        {}, {}, {}, {}, {}, {}, {}, {}, {}, {}};
}

ParameterDescriptor fixed_parameter(std::string_view id, DataType type, ValueSemantics semantics = {})
{
    ParameterDescriptor result{key<ParameterId>(id), std::string(id), std::move(type), true, {}, {}, {}, semantics};
    result.binding.time = BindingTime::SnapshotBuild;
    return result;
}

ParameterDescriptor subscribable_parameter(std::string_view id, DataType type, ValueSemantics semantics = {})
{
    ParameterDescriptor result{key<ParameterId>(id), std::string(id), std::move(type), true, {}, {}, {}, semantics};
    result.binding.allowed_sources = {BindingSourceKind::Constant, BindingSourceKind::RunOutput, BindingSourceKind::PublicInput};
    result.subscribable = true;
    return result;
}

InputDescriptor input(std::string_view id, DataType type, std::vector<BindingSourceKind> sources, ValueSemantics semantics = {})
{
    InputDescriptor result{key<InputId>(id), std::string(id), std::move(type), true, {}, {}, {}, semantics};
    result.binding.allowed_sources = std::move(sources);
    return result;
}

OutputDescriptor output(std::string_view id, DataType type, ValueSemantics semantics = {})
{
    OutputDescriptor port{key<OutputId>(id), std::string(id), type, semantics};
    if (type == DataType::raster_mask()) { port.display_items = {key<SchemaId>("masks")}; }
    if (type == DataType::region2d()) { port.display_items = {key<SchemaId>("regions")}; }
    if (type == DataType::point2d() && semantics.unit == MeasurementUnit::Pixel) { port.display_items = {key<SchemaId>("points")}; }
    return port;
}

} // namespace

const core::RegionCapabilities& vision_region_capabilities()
{
    static const RegionCapabilities capabilities{
        {RegionShapeKind::FullImage, RegionShapeKind::Empty, RegionShapeKind::AxisAlignedRect,
            RegionShapeKind::RotatedRect, RegionShapeKind::Circle, RegionShapeKind::Ring,
            RegionShapeKind::SectorRing, RegionShapeKind::Polygon, RegionShapeKind::RasterMask},
        {RegionBoundaryPolicy::Reject, RegionBoundaryPolicy::Intersect},
        GeometryMaskPolicy::Combine, true, true, true, {PixelDepth::UInt8}};
    return capabilities;
}

namespace {
ToolDescriptor read_file_descriptor()
{
    auto tool = descriptor("visionpro.image.read_file", "Read image file");
    const auto mode = std::get<DataType>(DataType::enumeration(key<SchemaId>("visionpro.image.read_file.decode_mode"),
        schema_version, {{key<EnumMemberId>("Gray8"), "Gray8"}, {key<EnumMemberId>("Native8"), "Native8"}}));
    tool.parameters = {fixed_parameter("decode_mode", mode), fixed_parameter("frame_origin", DataType::point2d(), pixels)};
    tool.resources = {{key<SchemaId>("source"), ResourceKind::Image}};
    tool.outputs = {output("image", DataType::image(), pixels)};
    tool.image_formats = {mono8, {PixelDepth::UInt8, ChannelOrder::BGR}};
    return tool;
}

ToolDescriptor threshold_descriptor()
{
    auto tool = descriptor("visionpro.image.threshold", "图像二值化");
    tool.config_version = workflow::threshold_config_version;
    tool.schema.version = workflow::threshold_config_version;
    const auto mode = std::get<DataType>(DataType::enumeration(key<SchemaId>("visionpro.image.threshold.mode"), schema_version,
        {{key<EnumMemberId>("Binary"), "Binary"}, {key<EnumMemberId>("BinaryInverse"), "Binary inverse"}}));
    auto threshold = subscribable_parameter("threshold", DataType::integer());
    threshold.constraints.integer_range = IntegerRange{0, 255};
    tool.parameters = {subscribable_parameter("roi", DataType::region2d(), pixels),
        std::move(threshold), fixed_parameter("mode", mode)};
    tool.parameters[0].display_name = "检测区域";
    tool.parameters[1].display_name = "旧版阈值";
    tool.parameters[2].display_name = "旧版方向";
    const auto setting = [&](std::string_view id, std::string label, ConfigValue initial, bool numeric = false) -> ParameterDescriptor& {
        auto p = numeric ? subscribable_parameter(id, initial.type()) : fixed_parameter(id, initial.type());
        p.display_name = std::move(label);
        p.required = false;
        p.default_value = std::move(initial);
        return tool.parameters.emplace_back(std::move(p));
    };
    const auto choice = [&](std::string_view name, std::string label,
        std::initializer_list<std::pair<std::string_view, std::string>> values) -> ParameterDescriptor& {
        std::vector<EnumMember> members;
        for (const auto& [id, text] : values) { members.push_back({key<EnumMemberId>(id), text}); }
        auto type = std::get<DataType>(DataType::enumeration(key<SchemaId>("visionpro.image.threshold." + std::string(name)), 1, members));
        return setting(name, std::move(label), std::get<ConfigValue>(ConfigValue::enumeration(type, members.front().id)));
    };
    const auto integer = [&](std::string_view id, std::string label, int value, int low, int high) {
        setting(id, std::move(label), ConfigValue::integer(value), true).constraints.integer_range = IntegerRange{low, high};
    };
    setting("method", "二值化类型", std::get<ConfigValue>(ConfigValue::enumeration(workflow::threshold_method_type(),
        key<EnumMemberId>("Hard")))).structural = true;
    choice("roi_mode", "ROI区域类型", {{"Geometry", "图形类型"}, {"Image", "图像类型"}}).structural = true;
    setting("output_mask", "输出掩膜", ConfigValue::boolean(true)).structural = true;
    choice("outside", "ROI外处理", {{"Black", "黑色"}, {"Original", "原图"}});
    integer("low_threshold", "低阈值", 128, 0, 255);
    integer("high_threshold", "高阈值", 255, 0, 255);
    integer("kernel_width", "滤波核宽度", 15, 1, 255);
    integer("kernel_height", "滤波核高度", 15, 1, 255);
    integer("sauvola_width", "滤波核宽度", 15, 1, 255);
    integer("sauvola_height", "滤波核高度", 15, 1, 255);
    integer("gaussian_kernel", "高斯滤波核", 5, 1, 255);
    setting("sigma", "高斯标准差", std::get<ConfigValue>(ConfigValue::real(1)), true);
    choice("comparison", "比较类型", {{"GreaterEqual", "≥"}, {"LessEqual", "≤"}, {"Equal", "="}, {"NotEqual", "≠"}});
    integer("offset", "阈值偏移量", 0, -255, 255);
    setting("k", "校正系数", std::get<ConfigValue>(ConfigValue::real(0.2)), true);
    setting("r", "动态范围", std::get<ConfigValue>(ConfigValue::real(128)), true);
    choice("polarity", "分割类型", {{"Bright", "亮于背景"}, {"Dark", "暗于背景"}});
    tool.specialize = [](ToolDescriptor& selected, std::span<const FixedToolParameter> fixed, std::span<const ToolResourceBinding>) {
        const auto found = std::ranges::find(fixed, key<ParameterId>("method"), &FixedToolParameter::id);
        const auto* member = found == fixed.end() ? nullptr : found->value.as_enum();
        const std::string_view method = member ? member->text() : "Hard";
        const auto roi = std::ranges::find(fixed, key<ParameterId>("roi_mode"), &FixedToolParameter::id);
        const bool image_roi = method != "Legacy" && roi != fixed.end() && roi->value.as_enum()
            && roi->value.as_enum()->text() == "Image";
        const auto toggle = std::ranges::find(fixed, key<ParameterId>("output_mask"), &FixedToolParameter::id);
        const bool publish_mask = toggle == fixed.end() || !toggle->value.as_bool() || *toggle->value.as_bool();
        std::erase_if(selected.parameters, [&](const auto& p) {
            const auto name = p.id.text();
            if (name == "roi" || name == "method") { return false; }
            if (name == "mode" || name == "threshold") { return method != "Legacy"; }
            if (name == "outside" || name == "roi_mode" || name == "output_mask") { return method == "Legacy"; }
            if (name == "low_threshold" || name == "high_threshold") { return method != "Hard"; }
            if (name == "kernel_width" || name == "kernel_height") { return method != "Mean"; }
            if (name == "comparison" || name == "offset") { return method != "Mean" && method != "Gaussian"; }
            if (name == "gaussian_kernel" || name == "sigma") { return method != "Gaussian"; }
            return method != "Sauvola";
        });
        if (!image_roi) {
            std::erase_if(selected.inputs, [](const auto& p) { return p.id.text() == "mask_source"; });
        } else {
            auto& roi_field = *std::ranges::find(selected.parameters, key<ParameterId>("roi"), &ParameterDescriptor::id);
            roi_field.type = DataType::optional(DataType::region2d());
            roi_field.required = false;
            roi_field.default_value = ConfigValue::none(DataType::region2d());
            std::erase_if(selected.outputs, [](const auto& p) { return p.id.text() == "effective_roi"; });
        }
        if (!publish_mask) {
            std::erase_if(selected.outputs, [](const auto& p) { return p.id.text().starts_with("mask_"); });
        }
        if (method == "Legacy") {
            std::erase_if(selected.inputs, [](const auto& p) { return p.id.text() == "shield_source"; });
            std::erase_if(selected.outputs, [](const auto& p) {
                return p.id.text() != "binary" && p.id.text() != "roi_mask" && p.id.text() != "effective_roi";
            });
            selected.module_status_output.reset();
        }
    };
    tool.inputs = {input("image", DataType::image(), {BindingSourceKind::RunOutput, BindingSourceKind::PublicInput}, pixels)};
    auto mask_source = input("mask_source", DataType::image(), {BindingSourceKind::RunOutput, BindingSourceKind::PublicInput}, pixels);
    mask_source.display_name = "掩膜图像";
    tool.inputs.push_back(std::move(mask_source));
    auto shields = input("shield_source", DataType::string(),
        {BindingSourceKind::Constant, BindingSourceKind::RunOutput, BindingSourceKind::PublicInput});
    shields.display_name = "屏蔽区来源";
    shields.required = false;
    shields.default_value = std::get<ConfigValue>(ConfigValue::string(""));
    tool.inputs.push_back(std::move(shields));
    tool.outputs = {output("binary", DataType::image(), pixels), output("effective_roi", DataType::region2d(), pixels),
        output("roi_mask", DataType::raster_mask(), pixels)};
    tool.outputs[0].display_name = "输出图像";
    tool.outputs[1].display_name = "有效检测区域";
    tool.outputs[2].display_name = "区域掩膜";
    const auto port = [&](std::string_view id, std::string label, DataType type, ValueSemantics unit = {}) {
        auto result = output(id, type, unit);
        result.display_name = std::move(label);
        tool.outputs.push_back(std::move(result));
    };
    port("mask_image", "输出掩膜图像", DataType::image(), pixels);
    port("image_data", "输出图像数据", DataType::binary());
    port("image_width", "输出图像宽度", DataType::integer());
    port("image_height", "输出图像高度", DataType::integer());
    port("pixel_format", "输出图像像素格式", DataType::integer());
    port("mask_width", "输出掩膜宽度", DataType::integer());
    port("mask_height", "输出掩膜高度", DataType::integer());
    port("mask_pixel_format", "输出掩膜像素格式", DataType::integer());
    port("elapsed_ms", "耗时（ms）", DataType::real());
    port("module_status", "模块状态", DataType::integer());
    tool.module_status_output = key<OutputId>("module_status");
    region_geometry::declare_outputs(tool);
    tool.resources = {{key<SchemaId>("mask"), ResourceKind::Mask, false}};
    tool.region_capabilities = vision_region_capabilities();
    tool.image_formats = {mono8};
    return tool;
}

} // namespace

core::DataType blob_component_type()
{
    const auto integer = DataType::integer();
    const auto point = DataType::point2d();
    const auto bounds = std::get<DataType>(DataType::record(key<SchemaId>("visionpro.image.blob.bounds"), schema_version,
        {{key<FieldId>("origin"), point}, {key<FieldId>("width"), integer}, {key<FieldId>("height"), integer}}));
    return std::get<DataType>(DataType::record(key<SchemaId>("visionpro.image.blob.component"), schema_version,
        {{key<FieldId>("area_pixels"), integer}, {key<FieldId>("centroid"), point}, {key<FieldId>("bounds"), bounds}}));
}

namespace {
ToolDescriptor blob_descriptor()
{
    auto tool = descriptor("visionpro.image.blob", "Measure blobs");
    const auto integer = DataType::integer();
    const auto region = DataType::region2d();
    auto roi = subscribable_parameter("roi", DataType::optional(region), pixels);
    roi.required = false;
    roi.default_value = ConfigValue::none(region);
    auto connectivity = fixed_parameter("connectivity", integer);
    connectivity.constraints.allowed_values = {ConfigValue::integer(4), ConfigValue::integer(8)};
    tool.parameters = {std::move(connectivity), std::move(roi)};
    tool.inputs = {input("binary", DataType::image(), {BindingSourceKind::RunOutput, BindingSourceKind::PublicInput}, pixels)};
    tool.outputs = {output("count", integer), output("components", DataType::list(blob_component_type())),
        output("total_area_pixels", integer), output("largest_area_pixels", DataType::optional(integer))};
    tool.outputs[1].display_items = {key<SchemaId>("bounds"), key<SchemaId>("centroids")};
    tool.resources = {{key<SchemaId>("mask"), ResourceKind::Mask, false}};
    tool.region_capabilities = vision_region_capabilities();
    tool.image_formats = {mono8};
    return tool;
}

bool supports_transform(const std::optional<Transform2D>& transform)
{
    return !transform || ((transform->model == TransformModel::Similarity || transform->model == TransformModel::Affine)
        && !transform->calibration && !transform->valid_domain);
}

constexpr ValueSemantics millimetres{MeasurementUnit::Millimetre, {}};
const std::vector<BindingSourceKind> measurement_sources{BindingSourceKind::Constant, BindingSourceKind::RunOutput,
    BindingSourceKind::PublicInput};

ToolDescriptor fit_descriptor()
{
    auto tool = descriptor("visionpro.calibration.fit", "N-point planar calibration");
    tool.execution.retry = ToolRetry::Idempotent;
    tool.resources = {{key<SchemaId>("calibration"), ResourceKind::Calibration}};
    tool.outputs = {output("transform", DataType::transform2d()), output("rms_error_mm", DataType::real(), millimetres),
        output("source", DataType::resource_reference())};
    return tool;
}

ToolDescriptor map_point_descriptor()
{
    auto tool = descriptor("visionpro.geometry.map_point", "Convert pixel point to millimetres");
    tool.execution.retry = ToolRetry::Idempotent;
    tool.inputs = {input("transform", DataType::transform2d(), measurement_sources),
        input("point", DataType::point2d(), measurement_sources, pixels)};
    tool.outputs = {output("point", DataType::point2d(), millimetres)};
    return tool;
}

ToolDescriptor distance_descriptor()
{
    auto tool = descriptor("visionpro.measure.distance", "Measure two-point distance");
    tool.execution.retry = ToolRetry::Idempotent;
    tool.inputs = {input("first", DataType::point2d(), measurement_sources, millimetres),
        input("second", DataType::point2d(), measurement_sources, millimetres)};
    tool.outputs = {output("distance_mm", DataType::real(), millimetres)};
    return tool;
}

ToolDescriptor locate_descriptor()
{
    auto tool = descriptor("visionpro.locate.template_translation", "Locate template by translation");
    tool.execution.retry = ToolRetry::Idempotent;
    auto score = fixed_parameter("minimum_score", DataType::real());
    score.required = false;
    score.constraints.real_range = RealRange{0, 1};
    score.default_value = std::get<ConfigValue>(ConfigValue::real(0.95));
    tool.parameters = {fixed_parameter("reference_origin", DataType::point2d(), pixels), std::move(score)};
    tool.inputs = {input("image", DataType::image(), {BindingSourceKind::RunOutput, BindingSourceKind::PublicInput}, pixels)};
    tool.resources = {{key<SchemaId>("template"), ResourceKind::Template}};
    auto position = output("position", DataType::point2d(), pixels);
    auto transform = output("transform", DataType::transform2d());
    for (auto* port : {&position, &transform}) {
        port->required = false;
        port->allowed_absence = {OutputAbsenceReason::ConditionNotMet};
    }
    tool.outputs = {output("matched", DataType::boolean()), output("score", DataType::real()),
        std::move(position), std::move(transform)};
    tool.control_outputs = {{key<ControlOutputId>("matched"), "Matched"}, {key<ControlOutputId>("unmatched"), "Unmatched"}};
    tool.image_formats = {mono8, {PixelDepth::UInt8, ChannelOrder::BGR}, {PixelDepth::UInt8, ChannelOrder::RGB}};
    return tool;
}

ToolDescriptor color_mean_descriptor()
{
    auto tool = descriptor("visionpro.measure.color_mean", "Measure ROI color");
    tool.execution.retry = ToolRetry::Idempotent;
    tool.parameters = {subscribable_parameter("roi", DataType::region2d(), pixels)};
    tool.inputs = {input("image", DataType::image(), {BindingSourceKind::RunOutput, BindingSourceKind::PublicInput}, pixels),
        input("placement", DataType::transform2d(), measurement_sources)};
    tool.outputs = {output("blue", DataType::real()), output("green", DataType::real()), output("red", DataType::real()),
        output("effective_roi", DataType::region2d(), pixels), output("roi_mask", DataType::raster_mask(), pixels)};
    tool.resources = {{key<SchemaId>("mask"), ResourceKind::Mask, false}};
    tool.region_capabilities = vision_region_capabilities();
    tool.region_capabilities->valid_empty_output = false;
    tool.image_formats = {{PixelDepth::UInt8, ChannelOrder::BGR}, {PixelDepth::UInt8, ChannelOrder::RGB}};
    return tool;
}
} // namespace

std::span<const core::ToolDescriptor> tool_descriptors()
{
    static const std::array descriptors{read_file_descriptor(), threshold_descriptor(), blob_descriptor(), blob_analysis_descriptor(), integer_range_descriptor(),
        fit_descriptor(), map_point_descriptor(), distance_descriptor(), locate_descriptor(), color_mean_descriptor(),
        float_range_descriptor(), class_map_descriptor(), image_output_descriptor()};
    return descriptors;
}

std::vector<core::ToolRegistration> registrations()
{
    return {read_file_registration(read_file_descriptor()), threshold_registration(threshold_descriptor()),
        blob_registration(blob_descriptor()), blob_analysis_registration(blob_analysis_descriptor()), integer_range_registration(integer_range_descriptor()),
        fit_registration(fit_descriptor()), map_point_registration(map_point_descriptor()), distance_registration(distance_descriptor()),
        locate_registration(locate_descriptor()), color_mean_registration(color_mean_descriptor()),
        float_range_registration(float_range_descriptor()), class_map_registration(class_map_descriptor()),
        image_output_registration(image_output_descriptor())};
}

core::Result<std::monostate> validate_file_frame_origin(const core::Point2D& origin)
{
    DiagnosticLocation location;
    location.parameter = key<ParameterId>("frame_origin");
    if (auto checked = validate_point(origin); auto* failure = std::get_if<Diagnostic>(&checked)) {
        failure->location = location;
        return checked;
    }
    if (origin.unit != MeasurementUnit::Pixel) {
        return Diagnostic{ErrorCode::CoordinateMismatch, Severity::Error, location, "File image origin requires a Pixel coordinate frame."};
    }
    if (origin.x != 0 || origin.y != 0) {
        return Diagnostic{ErrorCode::ConstraintViolation, Severity::Error, location, "File image origin must be (0, 0)."};
    }
    return std::monostate{};
}

core::Result<std::monostate> validate_region_support(const core::RegionDefinition& region)
{
    if (auto checked = validate_region(region, vision_region_capabilities()); std::holds_alternative<Diagnostic>(checked)) {
        return checked;
    }
    DiagnosticLocation location;
    location.region = region.id;
    const auto unsupported = [&](std::string message) -> Check {
        return Diagnostic{ErrorCode::UnsupportedRegion, Severity::Error, location, std::move(message)};
    };
    const auto validate_source = [&](const RegionSource& source) -> Check {
        const auto& correction = std::visit([](const auto& item) -> const auto& { return item.transform; }, source);
        if (!supports_transform(correction)) {
            return unsupported("ROI correction requires an unbounded, uncalibrated Similarity or Affine transform.");
        }
        const auto* primitive = std::get_if<RegionPrimitive>(&source);
        const auto* mask = primitive ? std::get_if<MaskConfig>(&primitive->geometry) : nullptr;
        if (mask && (mask->mapping.sampling == MaskSampling::Linear || !supports_transform(mask->mapping.transform))) {
            return unsupported("ROI masks require direct mapping or Nearest sampling with an unbounded, uncalibrated Similarity or Affine transform.");
        }
        return std::monostate{};
    };
    if (auto checked = validate_source(region.source); std::holds_alternative<Diagnostic>(checked)) { return checked; }
    for (const auto& exclusion : region.exclusions) {
        if (std::holds_alternative<InheritedRegion>(exclusion)) {
            return unsupported("ROI exclusions require a local region primitive.");
        }
        if (auto checked = validate_source(exclusion); std::holds_alternative<Diagnostic>(checked)) { return checked; }
    }
    return std::monostate{};
}

} // namespace visionpro::tools::vision
