#include <visionpro/core/region_feature.hpp>
#include <visionpro/core/schema_id_factory.hpp>

#include <numbers>

namespace visionpro::core {
namespace {
template<SchemaIdentity Id> Id key(std::string_view name)
{ return std::get<Id>(SchemaIdFactory::parse<Id>(name)); }
} // namespace

const DataType& rotated_box_record_type()
{
    static const auto type = std::get<DataType>(DataType::record(key<SchemaId>("visionpro.locate.blob_analysis.rotated_box"), 1,
        {{key<FieldId>("center"), DataType::point2d()}, {key<FieldId>("width"), DataType::real()},
         {key<FieldId>("height"), DataType::real()}, {key<FieldId>("angle_deg"), DataType::real()}}));
    return type;
}

const DataType& pixel_bounds_record_type()
{
    static const auto type = std::get<DataType>(DataType::record(key<SchemaId>("visionpro.locate.blob_analysis.bounds"), 1,
        {{key<FieldId>("origin"), DataType::point2d()}, {key<FieldId>("width"), DataType::integer()},
         {key<FieldId>("height"), DataType::integer()}}));
    return type;
}

std::optional<RegionInterpretation> region_interpretation(const DataType& type)
{
    if (type.kind() == TypeKind::Region2D) { return RegionInterpretation::Region; }
    if (type.kind() == TypeKind::Circle2D) { return RegionInterpretation::Circle; }
    if (type == rotated_box_record_type()) { return RegionInterpretation::RotatedBox; }
    if (type == pixel_bounds_record_type()) { return RegionInterpretation::Bounds; }
    return {};
}

Result<RegionDefinition> adapt_region_feature(const DataValue& value, const InheritedRegion& reference,
    const RegionDefinition& consumer)
{
    if (region_interpretation(value.type()) != reference.interpretation) {
        return Diagnostic{ErrorCode::TypeMismatch, Severity::Error, {}, "The selected output does not declare the configured region geometry."};
    }
    const auto coordinates = [&reference](const CoordinateSystemId& frame, MeasurementUnit unit) {
        return frame == reference.coordinate_frame && unit == reference.unit;
    };
    const Diagnostic mismatch{ErrorCode::CoordinateMismatch, Severity::Error, {},
        "Inherited geometry has different coordinates before correction."};
    if (const auto* region = value.as_region2d()) {
        if (!coordinates(region->coordinate_frame, region->unit)) { return mismatch; }
        return *region;
    }
    const auto field = [&](std::string_view name) { return value.field(key<FieldId>(name)); };
    const Point2D* point;
    RegionShape shape;
    if (const auto* circle = value.as_circle2d()) {
        point = &circle->center;
        shape = CircleRegion{point->x, point->y, circle->radius};
    } else if (reference.interpretation == RegionInterpretation::RotatedBox) {
        point = field("center")->as_point2d();
        shape = RotatedRect{point->x, point->y, *field("width")->as_float64(), *field("height")->as_float64(),
            *field("angle_deg")->as_float64() * (std::numbers::pi / 180.0)};
    } else {
        point = field("origin")->as_point2d();
        shape = AxisAlignedRect{point->x, point->y, static_cast<double>(*field("width")->as_int64()),
            static_cast<double>(*field("height")->as_int64())};
    }
    if (!coordinates(point->coordinate_frame, point->unit)) { return mismatch; }
    RegionDefinition result{consumer.id, point->coordinate_frame, point->unit,
        RegionPrimitive{point->coordinate_frame, point->unit, std::move(shape)}, {},
        consumer.boundary_policy, consumer.fill, consumer.empty_policy};
    if (auto valid = validate_region(result); const auto* failure = std::get_if<Diagnostic>(&valid)) { return *failure; }
    return result;
}

} // namespace visionpro::core
