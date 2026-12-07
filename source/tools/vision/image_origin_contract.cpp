#include "image_origin_contract.hpp"

#include <visionpro/core/schema_id_factory.hpp>

namespace visionpro::tools::vision {
core::Result<std::monostate> validate_file_frame_origin(const core::Point2D& origin)
{
    using namespace core;
    DiagnosticLocation location;
    location.parameter = std::get<ParameterId>(SchemaIdFactory::parse<ParameterId>("frame_origin"));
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

} // namespace visionpro::tools::vision
