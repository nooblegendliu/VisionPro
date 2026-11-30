#include "region_geometry.hpp"

#include <visionpro/core/schema_id_factory.hpp>
#include <visionpro/infrastructure/region_text.hpp>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <numbers>

namespace visionpro::tools::vision::region_geometry {
namespace {
using namespace core;

template<SchemaIdentity Id> Id key(std::string_view name) { return std::get<Id>(SchemaIdFactory::parse<Id>(name)); }
using Check = Result<std::monostate>;
constexpr NotProduced absent{OutputAbsenceReason::ConditionNotMet};
constexpr double degrees = 180 / std::numbers::pi;

DataType record_type(std::string_view tool, std::string_view name, std::vector<FieldSchema> fields)
{
    return std::get<DataType>(DataType::record(key<SchemaId>(std::string(tool) + "." + std::string(name)), 1, fields));
}
DataType box_type(std::string_view tool)
{
    return record_type(tool, "box", {{key<FieldId>("center"), DataType::point2d()},
        {key<FieldId>("center_x"), DataType::real()}, {key<FieldId>("center_y"), DataType::real()},
        {key<FieldId>("width"), DataType::real()}, {key<FieldId>("height"), DataType::real()}, {key<FieldId>("angle"), DataType::real()}});
}
DataType annulus_type(std::string_view tool)
{
    return record_type(tool, "annulus", {{key<FieldId>("center"), DataType::point2d()},
        {key<FieldId>("center_x"), DataType::real()}, {key<FieldId>("center_y"), DataType::real()},
        {key<FieldId>("inner_diameter"), DataType::real()}, {key<FieldId>("outer_diameter"), DataType::real()},
        {key<FieldId>("start_angle"), DataType::real()}, {key<FieldId>("sweep_angle"), DataType::real()}});
}
DataType polygon_type(std::string_view tool)
{
    return record_type(tool, "polygon", {{key<FieldId>("count"), DataType::integer()},
        {key<FieldId>("points"), DataType::list(DataType::point2d())}});
}

Vector2D map_vector(const RegionPrimitive& source, Vector2D vector)
{
    if (!source.transform) { return vector; }
    const auto& a = source.transform->matrix;
    return {a[0] * vector.x + a[1] * vector.y, a[3] * vector.x + a[4] * vector.y};
}
Result<Point2D> mapped(const RegionPrimitive& source, double x, double y)
{
    Point2D point{source.coordinate_frame, source.unit, x, y};
    return source.transform ? map_point(*source.transform, point) : Result<Point2D>{point};
}
Check publish_centered(std::vector<ToolOutput>& outputs, std::string_view id, const DataType& type,
    Result<Point2D> center, std::initializer_list<std::pair<std::string_view, double>> measurements)
{
    if (auto* failure = std::get_if<Diagnostic>(&center)) { return *failure; }
    const auto& point = std::get<Point2D>(center);
    auto center_value = DataValue::point2d(point);
    if (auto* failure = std::get_if<Diagnostic>(&center_value)) { return *failure; }
    std::vector<DataFieldValue> fields{
        {key<FieldId>("center"), std::get<DataValue>(std::move(center_value))},
        {key<FieldId>("center_x"), std::get<DataValue>(DataValue::real(point.x))},
        {key<FieldId>("center_y"), std::get<DataValue>(DataValue::real(point.y))}};
    for (const auto& [name, measurement] : measurements) {
        auto value = DataValue::real(measurement);
        if (auto* failure = std::get_if<Diagnostic>(&value)) { return *failure; }
        fields.push_back({key<FieldId>(name), std::get<DataValue>(std::move(value))});
    }
    auto record = DataValue::record(type, fields);
    if (auto* failure = std::get_if<Diagnostic>(&record)) { return *failure; }
    outputs.push_back({key<OutputId>(id), std::get<DataValue>(std::move(record))});
    return std::monostate{};
}

bool perpendicular(Vector2D a, Vector2D b)
{
    return std::abs(a.x * b.x + a.y * b.y) <= 1e-10 * std::hypot(a.x, a.y) * std::hypot(b.x, b.y);
}

std::optional<RotatedRect> box_of(const RegionPrimitive& source, const ImageHandle& image)
{
    if (const auto* box = std::get_if<RotatedRect>(&source.geometry)) { return *box; }
    if (const auto* box = std::get_if<AxisAlignedRect>(&source.geometry)) {
        return RotatedRect{box->x + box->width / 2, box->y + box->height / 2, box->width, box->height, 0};
    }
    if (std::holds_alternative<FullImageRegion>(source.geometry)) {
        const double w = static_cast<double>(image.width()), h = static_cast<double>(image.height());
        return RotatedRect{w / 2, h / 2, w, h, 0};
    }
    return {};
}

Check publish_box(std::vector<ToolOutput>& outputs, const RegionPrimitive& source, const ImageHandle& image, const DataType& type, bool clip)
{
    if (auto box = box_of(source, image)) {
        const double c = std::cos(box->angle_radians), s = std::sin(box->angle_radians);
        const auto x = map_vector(source, {c, s}), y = map_vector(source, {-s, c});
        // A sheared rectangle has no exact box representation in the target frame.
        if (perpendicular(x, y)) {
            const auto center = mapped(source, box->center_x, box->center_y);
            if (const auto* failure = std::get_if<Diagnostic>(&center)) { return *failure; }
            const auto& point = std::get<Point2D>(center);
            const double dx = (std::abs(x.x) * box->width + std::abs(y.x) * box->height) / 2;
            const double dy = (std::abs(x.y) * box->width + std::abs(y.y) * box->height) / 2;
            if (!clip || (point.x - dx >= 0 && point.y - dy >= 0
                    && point.x + dx <= image.width() && point.y + dy <= image.height())) {
                return publish_centered(outputs, "detection_box", type, center,
                    {{"width", box->width * std::hypot(x.x, x.y)}, {"height", box->height * std::hypot(y.x, y.y)},
                     {"angle", std::atan2(x.y, x.x) * degrees}});
            }
            if ((x.x == 0 || x.y == 0) && (y.x == 0 || y.y == 0)) {
                const double left = std::max(0., point.x - dx), top = std::max(0., point.y - dy);
                const double right = std::min(double(image.width()), point.x + dx);
                const double bottom = std::min(double(image.height()), point.y + dy);
                if (right > left && bottom > top) {
                    return publish_centered(outputs, "detection_box", type,
                        Point2D{point.coordinate_frame, point.unit, (left + right) / 2, (top + bottom) / 2},
                        {{"width", right - left}, {"height", bottom - top}, {"angle", 0}});
                }
            }
        }
    }
    outputs.push_back({key<OutputId>("detection_box"), absent});
    return std::monostate{};
}

Check publish_annulus(std::vector<ToolOutput>& outputs, const RegionPrimitive& source, const DataType& type)
{
    const auto* ring = std::get_if<RingRegion>(&source.geometry);
    const auto* sector = std::get_if<SectorRingRegion>(&source.geometry);
    if (ring || sector) {
        const auto x = map_vector(source, {1, 0}), y = map_vector(source, {0, 1});
        const double scale = std::hypot(x.x, x.y);
        if (perpendicular(x, y) && std::abs(scale - std::hypot(y.x, y.y)) <= 1e-10 * scale) {
            const double start = sector ? sector->start_radians : 0;
            const auto direction = map_vector(source, {std::cos(start), std::sin(start)});
            const double sign = x.x * y.y < x.y * y.x ? -1 : 1;
            return publish_centered(outputs, "roi_annulus", type,
                mapped(source, sector ? sector->center_x : ring->center_x, sector ? sector->center_y : ring->center_y),
                {{"inner_diameter", (sector ? sector->inner_radius : ring->inner_radius) * 2 * scale},
                 {"outer_diameter", (sector ? sector->outer_radius : ring->outer_radius) * 2 * scale},
                 {"start_angle", std::atan2(direction.y, direction.x) * degrees},
                 {"sweep_angle", sign * (sector ? sector->sweep_radians * degrees : 360)}});
        }
    }
    outputs.push_back({key<OutputId>("roi_annulus"), absent});
    return std::monostate{};
}

Result<std::vector<Point2D>> vertices(const RegionPrimitive& source, const PolygonRegion& polygon)
{
    std::vector<Point2D> points;
    for (auto vertex : polygon.vertices) {
        auto point = mapped(source, vertex.x, vertex.y);
        if (auto* failure = std::get_if<Diagnostic>(&point)) { return *failure; }
        points.push_back(std::get<Point2D>(std::move(point)));
    }
    return points;
}

Check publish_polygons(std::vector<ToolOutput>& outputs, const RegionDefinition& region, bool geometric_detection, const DataType& polygon_schema)
{
    const auto& source = std::get<RegionPrimitive>(region.source);
    if (const auto* polygon = std::get_if<PolygonRegion>(&source.geometry); geometric_detection && polygon) {
        auto points = vertices(source, *polygon);
        if (auto* failure = std::get_if<Diagnostic>(&points)) { return *failure; }
        std::string coordinates;
        for (const auto& point : std::get<std::vector<Point2D>>(points)) {
            for (double scalar : {point.x, point.y}) {
                char number[64];
                const auto end = std::to_chars(std::begin(number), std::end(number), scalar);
                if (!coordinates.empty()) { coordinates += ','; }
                coordinates.append(number, end.ptr);
            }
        }
        outputs.push_back({key<OutputId>("polygon_string"), std::get<DataValue>(DataValue::string(coordinates))});
    } else {
        outputs.push_back({key<OutputId>("polygon_string"), absent});
    }
    std::vector<DataValue> polygons;
    for (const auto& exclusion : region.exclusions) {
        const auto& shield = std::get<RegionPrimitive>(exclusion);
        const auto* polygon = std::get_if<PolygonRegion>(&shield.geometry);
        if (!polygon) { continue; }
        auto points = vertices(shield, *polygon);
        if (auto* failure = std::get_if<Diagnostic>(&points)) { return *failure; }
        std::vector<DataValue> values;
        for (const auto& point : std::get<std::vector<Point2D>>(points)) {
            values.push_back(std::get<DataValue>(DataValue::point2d(point)));
        }
        auto record = DataValue::record(polygon_schema, {
            {key<FieldId>("count"), DataValue::integer(static_cast<std::int64_t>(values.size()))},
            {key<FieldId>("points"), std::get<DataValue>(DataValue::list(DataType::point2d(), values))}});
        if (auto* failure = std::get_if<Diagnostic>(&record)) { return *failure; }
        polygons.push_back(std::get<DataValue>(std::move(record)));
    }
    outputs.push_back({key<OutputId>("shield_polygons"), std::get<DataValue>(DataValue::list(polygon_schema, polygons))});
    auto encoded = infrastructure::encode_shield_regions(region);
    if (auto* failure = std::get_if<Diagnostic>(&encoded)) { return *failure; }
    outputs.push_back({key<OutputId>("shield_string"), std::get<DataValue>(DataValue::string(std::get<std::string>(encoded)))});
    return std::monostate{};
}
} // namespace

void declare_outputs(ToolDescriptor& tool)
{
    const auto output = [&](std::string_view id, std::string label, DataType type, bool conditional) {
        OutputDescriptor port{key<OutputId>(id), std::move(label), std::move(type), {}, !conditional};
        if (conditional) { port.allowed_absence = {OutputAbsenceReason::ConditionNotMet}; }
        tool.outputs.push_back(std::move(port));
    };
    output("detection_box", "检测区域", box_type(tool.id.text()), true);
    output("roi_annulus", "ROI圆弧", annulus_type(tool.id.text()), true);
    output("shield_polygons", "屏蔽区多边形", DataType::list(polygon_type(tool.id.text())), false);
    output("polygon_string", "多边形字符串", DataType::string(), true);
    output("shield_string", "屏蔽区字符串", DataType::string(), false);
}

Check publish(std::vector<ToolOutput>& outputs, const RegionDefinition& region, const ImageHandle& image, bool geometric_detection,
    const ToolDescriptor& tool, bool clip_detection_box)
{
    const auto type = [&](std::string_view id) -> const DataType& {
        return std::ranges::find(tool.outputs, key<OutputId>(id), &OutputDescriptor::id)->type;
    };
    if (geometric_detection) {
        const auto& source = std::get<RegionPrimitive>(region.source);
        auto box = publish_box(outputs, source, image, type("detection_box"),
            clip_detection_box && region.boundary_policy == RegionBoundaryPolicy::Intersect);
        if (auto* failure = std::get_if<Diagnostic>(&box)) { return *failure; }
        auto annulus = publish_annulus(outputs, source, type("roi_annulus"));
        if (auto* failure = std::get_if<Diagnostic>(&annulus)) { return *failure; }
    } else {
        outputs.push_back({key<OutputId>("detection_box"), absent});
        outputs.push_back({key<OutputId>("roi_annulus"), absent});
    }
    return publish_polygons(outputs, region, geometric_detection, *type("shield_polygons").element_type());
}

} // namespace visionpro::tools::vision::region_geometry
