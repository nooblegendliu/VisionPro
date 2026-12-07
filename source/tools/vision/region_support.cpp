#include "region_support.hpp"

namespace visionpro::tools::vision {
namespace {
using namespace core;
using Check = Result<std::monostate>;

bool supports_transform(const std::optional<Transform2D>& transform)
{
    return !transform || ((transform->model == TransformModel::Similarity || transform->model == TransformModel::Affine)
        && !transform->calibration && !transform->valid_domain);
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
