#include "vision_tools.hpp"
#include "blob.hpp"
#include "blob_analysis_registration.hpp"
#include "blob_component_contract.hpp"
#include "calibration.hpp"
#include "class_map_tool.hpp"
#include "descriptor_fields.hpp"
#include "image_output.hpp"
#include "inspection.hpp"
#include "integer_range.hpp"
#include "read_file.hpp"
#include "region_support.hpp"
#include "threshold.hpp"

#include <array>

namespace visionpro::tools::vision {
namespace {
using namespace descriptor_fields;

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

} // namespace visionpro::tools::vision
