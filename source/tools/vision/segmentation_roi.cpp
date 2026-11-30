#include "segmentation_roi.hpp"

#include <visionpro/core/id_factory.hpp>
#include <visionpro/core/schema_id_factory.hpp>
#include <visionpro/infrastructure/region_text.hpp>

#include <algorithm>

namespace visionpro::tools::vision {
namespace {
using namespace core;
template<SchemaIdentity Id> Id key(std::string_view name)
{ return std::get<Id>(SchemaIdFactory::parse<Id>(name)); }

// The geometric raster already accounts for every shield. The source image supplies
// membership for this invocation only and may use any nonzero Mono8 value.
Result<std::monostate> apply_image_roi(const ImageHandle& source, RoiEvaluation& region, EmptyRegionPolicy empty)
{
    const auto& shields = region.mask;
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
    std::size_t count = 0;
    for (std::size_t y = 0; y < target.height(); ++y) {
        const auto row = std::get<std::span<const std::byte>>(source.row(y));
        auto members = std::span{pixels}.subspan(y * target.width(), target.width());
        for (std::size_t x = 0; x < members.size(); ++x) {
            if (row[x] == std::byte{0}) { members[x] = std::byte{0}; }
            count += members[x] != std::byte{0};
        }
    }
    if (count == 0 && empty == EmptyRegionPolicy::Error) { return fail(ErrorCode::EmptyRegion, "ROI mask has no unshielded pixels."); }
    auto copied = target.copy_with_pixels({target.width(), target.height(), target.width(), target.format()}, pixels);
    if (auto* failure = std::get_if<Diagnostic>(&copied)) { return std::move(*failure); }
    region.mask.pixels = std::get<ImageHandle>(std::move(copied));
    region.member_count = count;
    return std::monostate{};
}

} // namespace

Result<RoiEvaluation> segmentation_roi(const ImageFrame& image, const InvocationContextData& invocation)
{
    const auto mask_source = std::ranges::find(invocation.inputs, key<InputId>("mask_source"), &FixedToolInput::id);
    const bool image_roi = mask_source != invocation.inputs.end();
    const auto& field = std::ranges::find(invocation.parameters, key<ParameterId>("roi"), &FixedInvocationParameter::id)->value;
    const auto* local = field.type().kind() == TypeKind::Optional ? field.optional_value() : &field;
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
    const auto placement_input = std::ranges::find(invocation.inputs, key<InputId>("placement"), &FixedToolInput::id);
    std::optional<Transform2D> placement;
    if (placement_input != invocation.inputs.end()) {
        if (const auto* bound = placement_input->value.optional_value()) { placement = *bound->as_transform2d(); }
    }
    auto evaluated = evaluate_roi(image.image, configured, ToolValueTarget{key<ParameterId>("roi")},
        invocation.regions, resources, placement);
    if (auto* failure = std::get_if<Diagnostic>(&evaluated)) { return std::move(*failure); }
    auto& region = std::get<RoiEvaluation>(evaluated);
    if (auto* failure = std::get_if<Diagnostic>(&region.effective_region)) { return std::move(*failure); }
    if (image_roi) {
        auto combined = apply_image_roi(mask_source->value.as_image()->image, region, configured.empty_policy);
        if (auto* failure = std::get_if<Diagnostic>(&combined)) { return std::move(*failure); }
    }
    return std::move(region);
}
} // namespace visionpro::tools::vision
