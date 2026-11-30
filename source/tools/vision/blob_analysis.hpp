#pragma once

#include "blob_analysis_algorithm.hpp"

#include <visionpro/core/schema_id_factory.hpp>
#include <visionpro/core/tool_registry.hpp>

namespace visionpro::tools::vision {

core::ToolDescriptor blob_analysis_descriptor();
core::ToolRegistration blob_analysis_registration(core::ToolDescriptor descriptor);

namespace blob_analysis {
inline constexpr std::string_view tool_id = "visionpro.locate.blob_analysis";

template<core::SchemaIdentity Id> Id key(std::string_view name)
{ return std::get<Id>(core::SchemaIdFactory::parse<Id>(name)); }

struct FeatureSetting {
    Feature feature;
    std::string_view id;
    std::string_view label;
    double lower, upper;
    bool filter, judge;
};
inline constexpr FeatureSetting features[] = {
    {Feature::Area, "area", "面积 (px²)", 0, 2147483646, true, true},
    {Feature::Perimeter, "perimeter", "周长 (px)", 0, 8589934584, true, false},
    {Feature::LongAxis, "long_axis", "长轴 (px)", 0, 2147483646, true, true},
    {Feature::ShortAxis, "short_axis", "短轴 (px)", 0, 2147483646, true, true},
    {Feature::RectWidth, "rect_width", "RECT 宽 (px)", 0, 2147483646, true, false},
    {Feature::RectHeight, "rect_height", "RECT 高 (px)", 0, 2147483646, true, false},
    {Feature::Angle, "angle", "主轴角度 (°)", -90, 90, true, false},
    {Feature::Circularity, "circularity", "圆形度", 0, 1, true, true},
    {Feature::Rectangularity, "rectangularity", "矩形度", 0, 1, true, true},
    {Feature::CentroidOffset, "centroid_offset", "质心偏移 (px)", 0, 2147483646, true, false},
    {Feature::AxisRatio, "axis_ratio", "轴比", 0, 1, true, false},
    {Feature::CentroidX, "centroid_x", "质心 X (px)", 0, 2147483646, false, true},
    {Feature::CentroidY, "centroid_y", "质心 Y (px)", 0, 2147483646, false, true}
};

struct ResultTypes {
    core::DataType judgement, contour_mode, ring, contours, bounds, box, item;
};
const ResultTypes& result_types();
struct Criteria {
    std::vector<Range> items;
    std::optional<core::IntegerRange> count;
    bool count_before_limit{true};
    std::optional<core::RealRange> total_area;
};
core::Result<std::monostate> publish_items(core::ToolCompletion& result, const Analysis& analysis,
    const Options& options, const Criteria& criteria, const core::CoordinateSystemId& frame,
    const core::InvocationCompletion& completion);
} // namespace blob_analysis
} // namespace visionpro::tools::vision
