#include "blob_analysis.hpp"

#include <algorithm>

namespace visionpro::tools::vision::blob_analysis {
namespace {
using namespace core;

DataValue real(double value) { return std::get<DataValue>(DataValue::real(value)); }
DataValue point(const CoordinateSystemId& frame, cv::Point2d p)
{ return std::get<DataValue>(DataValue::point2d({frame, MeasurementUnit::Pixel, p.x, p.y})); }
DataValue list(const DataType& element, const std::vector<DataValue>& values)
{ return std::get<DataValue>(DataValue::list(element, values)); }
DataValue integer_optional(std::optional<int> value)
{ return value ? DataValue::some(DataValue::integer(*value)) : DataValue::none(DataType::integer()); }

DataValue points(const CoordinateSystemId& frame, const std::vector<cv::Point2d>& vertices)
{
    std::vector<DataValue> values;
    values.reserve(vertices.size());
    for (const auto& p : vertices) { values.push_back(point(frame, p)); }
    return list(DataType::point2d(), values);
}

DataValue contours(const CoordinateSystemId& frame, const Item& item, ContourMode mode)
{
    const auto& types = result_types();
    if (mode == ContourMode::None) { return DataValue::none(types.contours); }
    auto boundary = DataValue::none(DataType::list(DataType::point2d()));
    auto rings = DataValue::none(DataType::list(types.ring));
    if (mode == ContourMode::Unordered) {
        boundary = DataValue::some(points(frame, item.points));
    } else {
        std::vector<DataValue> values;
        values.reserve(item.rings.size());
        for (const auto& ring : item.rings) {
            values.push_back(std::get<DataValue>(DataValue::record(types.ring, {
                {key<FieldId>("points"), points(frame, ring.points)}, {key<FieldId>("closed"), DataValue::boolean(true)},
                {key<FieldId>("is_hole"), DataValue::boolean(ring.is_hole)}, {key<FieldId>("parent"), integer_optional(ring.parent)}})));
        }
        rings = DataValue::some(list(types.ring, values));
    }
    const auto kind = key<EnumMemberId>(mode == ContourMode::Ordered ? "Ordered" : "Unordered");
    return DataValue::some(std::get<DataValue>(DataValue::record(types.contours, {
        {key<FieldId>("mode"), std::get<DataValue>(DataValue::enumeration(types.contour_mode, kind))},
        {key<FieldId>("points"), boundary}, {key<FieldId>("rings"), rings}})));
}

std::string_view judgement_name(ToolJudgement judgement)
{
    switch (judgement) {
    case ToolJudgement::OK: return "OK";
    case ToolJudgement::NG: return "NG";
    default: return "NotEvaluated";
    }
}

DataValue record_item(const CoordinateSystemId& frame, const Item& item, std::size_t ordinal,
    ContourMode mode, ToolJudgement judgement, DataValue centroid, DataValue area, DataValue status)
{
    const auto& types = result_types();
    const auto& bounds = item.bounds;
    auto aabb = std::get<DataValue>(DataValue::record(types.bounds, {
        {key<FieldId>("origin"), point(frame, bounds.tl())},
        {key<FieldId>("width"), DataValue::integer(bounds.width)}, {key<FieldId>("height"), DataValue::integer(bounds.height)}}));
    auto box = std::get<DataValue>(DataValue::record(types.box, {
        {key<FieldId>("center"), point(frame, item.box_center)}, {key<FieldId>("width"), real(item.long_axis)},
        {key<FieldId>("height"), real(item.short_axis)}, {key<FieldId>("angle_deg"), real(item.angle_deg)}}));
    auto angle = item.orientation_valid ? DataValue::some(real(item.angle_deg)) : DataValue::none(DataType::real());
    return std::get<DataValue>(DataValue::record(types.item, {
        {key<FieldId>("ordinal"), DataValue::integer(ordinal)}, {key<FieldId>("component_id"), DataValue::integer(item.component_id)},
        {key<FieldId>("item_status"), status}, {key<FieldId>("item_judgement"),
            std::get<DataValue>(DataValue::enumeration(types.judgement, key<EnumMemberId>(judgement_name(judgement))))},
        {key<FieldId>("pixel_count"), DataValue::integer(item.pixel_count)}, {key<FieldId>("area"), area},
        {key<FieldId>("centroid"), centroid}, {key<FieldId>("bounds"), aabb}, {key<FieldId>("rotated_box"), box},
        {key<FieldId>("orientation_valid"), DataValue::boolean(item.orientation_valid)}, {key<FieldId>("major_axis_angle_deg"), angle},
        {key<FieldId>("perimeter"), real(item.perimeter)}, {key<FieldId>("long_axis"), real(item.long_axis)},
        {key<FieldId>("short_axis"), real(item.short_axis)}, {key<FieldId>("circularity"), real(item.circularity)},
        {key<FieldId>("rectangularity"), real(item.rectangularity)}, {key<FieldId>("centroid_offset"), real(item.centroid_offset)},
        {key<FieldId>("axis_ratio"), real(item.axis_ratio)}, {key<FieldId>("gray_min"), real(item.gray_min)},
        {key<FieldId>("gray_max"), real(item.gray_max)}, {key<FieldId>("gray_mean"), real(item.gray_mean)},
        {key<FieldId>("gray_stddev"), real(item.gray_stddev)}, {key<FieldId>("contrast"), real(item.gray_max - item.gray_min)},
        {key<FieldId>("contours"), contours(frame, item, mode)}}));
}
} // namespace

Result<std::monostate> publish_items(ToolCompletion& result, const Analysis& analysis,
    const Options& options, const Criteria& criteria, const CoordinateSystemId& frame, const InvocationCompletion& completion)
{
    std::vector<DataValue> records, areas, centroids, statuses;
    const auto count = static_cast<std::int64_t>(analysis.items.size());
    double total_area = 0, largest = 0;
    bool passed = criteria.items.empty() || count > 0;
    for (const auto& item : analysis.items) {
        if (completion.cancellation_requested()) {
            return Diagnostic{ErrorCode::SourceCancelled, Severity::Info, {}, "Blob analysis cancelled during result publication."};
        }
        const bool ok = std::ranges::all_of(criteria.items, [&](const Range& range) { return matches(item, range); });
        const auto judgement = criteria.items.empty() ? ToolJudgement::NotEvaluated : (ok ? ToolJudgement::OK : ToolJudgement::NG);
        passed &= ok;
        total_area += item.pixel_count;
        largest = std::max(largest, double(item.pixel_count));
        areas.push_back(real(item.pixel_count));
        centroids.push_back(point(frame, item.centroid));
        statuses.push_back(DataValue::integer(ok ? 1 : 0));
        records.push_back(record_item(frame, item, records.size(), options.contour_mode, judgement,
            centroids.back(), areas.back(), statuses.back()));
    }
    if (criteria.count) {
        const auto compared = criteria.count_before_limit ? analysis.eligible_count : count;
        passed &= criteria.count->minimum <= compared && compared <= criteria.count->maximum;
    }
    if (criteria.total_area) {
        passed &= criteria.total_area->minimum <= total_area && total_area <= criteria.total_area->maximum;
    }
    const bool judged = !criteria.items.empty() || criteria.count || criteria.total_area;
    if (judged) { result.judgement = passed ? ToolJudgement::OK : ToolJudgement::NG; }
    const auto put = [&](std::string_view id, DataValue value) {
        result.outputs.push_back({key<OutputId>(id), std::move(value)});
    };
    put("judgement_text", std::get<DataValue>(DataValue::string(judgement_name(result.judgement))));
    put("passed", judged ? DataValue::some(DataValue::boolean(passed)) : DataValue::none(DataType::boolean()));
    put("candidate_count", DataValue::integer(analysis.candidate_count));
    put("eligible_count", DataValue::integer(analysis.eligible_count));
    put("count", DataValue::integer(count));
    put("truncated", DataValue::boolean(count < analysis.eligible_count));
    put("items", list(result_types().item, records));
    put("areas", list(DataType::real(), areas));
    put("centroids", list(DataType::point2d(), centroids));
    put("item_statuses", list(DataType::integer(), statuses));
    put("total_area", real(total_area));
    put("largest_area", count ? DataValue::some(real(largest)) : DataValue::none(DataType::real()));
    put("automatic_threshold", integer_optional(analysis.automatic_threshold));
    auto histogram = DataValue::none(DataType::list(DataType::integer()));
    if (options.output_histogram) {
        std::vector<DataValue> bins;
        for (const auto n : analysis.histogram) { bins.push_back(DataValue::integer(n)); }
        histogram = DataValue::some(list(DataType::integer(), bins));
    }
    put("histogram", std::move(histogram));
    return std::monostate{};
}
} // namespace visionpro::tools::vision::blob_analysis
