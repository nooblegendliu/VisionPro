#include "vision/descriptor_fields.hpp"
#include "vision/image_origin_contract.hpp"
#include "vision/image_output.hpp"
#include "vision/region_support.hpp"

#include <visionpro/core/id_factory.hpp>
#include <visionpro/core/schema_id_factory.hpp>

#include <algorithm>
#include <iostream>
#include <stdexcept>

namespace {
using namespace visionpro::core;
namespace vision = visionpro::tools::vision;

void check(bool condition, std::string_view message)
{
    if (!condition) { throw std::runtime_error(std::string(message)); }
}

template<class T>
T take(Result<T> result)
{
    if (const auto* failure = std::get_if<Diagnostic>(&result)) { throw std::runtime_error(failure->message); }
    return std::get<T>(std::move(result));
}

template<class T>
Diagnostic rejects(const Result<T>& result, ErrorCode expected)
{
    const auto* diagnostic = std::get_if<Diagnostic>(&result);
    check(diagnostic && diagnostic->code == expected, "Expected validation to report " + std::string(error_code_name(expected)));
    return *diagnostic;
}

template<UuidIdentity T>
T id() { return take(IdFactory::parse<T>("10000000-0000-4000-8000-000000000001")); }

void display_contracts()
{
    const auto consumer = vision::image_output_descriptor();
    for (const auto& type : {DataType::point2d(), DataType::line2d(), DataType::circle2d(),
                             DataType::region2d(), DataType::raster_mask()}) {
        const auto port = vision::descriptor_fields::output("measurement", type, vision::descriptor_fields::pixels);
        take(validate_output_descriptor(port));
        check(port.display_items.size() == 1, "A pixel overlay should declare one standard display item.");
        const auto target = take(SchemaIdFactory::parse<InputId>(port.display_items.front().text()));
        const auto field = std::ranges::find(consumer.inputs, target, &InputDescriptor::id);
        check(field != consumer.inputs.end() && field->binding.cardinality == BindingCardinality::MultipleSources
            && field->type == DataType::list(type), "Generated layers must bind directly to image output.");
    }
    for (const auto& type : {DataType::point2d(), DataType::line2d(), DataType::circle2d()}) {
        check(vision::descriptor_fields::output("measurement", type).display_items.empty()
            && vision::descriptor_fields::output("measurement", type, {MeasurementUnit::Millimetre, {}}).display_items.empty(),
            "Geometry without explicit pixel semantics should not opt into overlays.");
    }
}

void adapter_limits()
{
    const auto frame = take(SchemaIdFactory::parse<CoordinateSystemId>("camera"));
    const auto pixels = MeasurementUnit::Pixel;
    take(vision::validate_file_frame_origin({frame, pixels, 0, 0}));
    const auto invalid_origin = rejects(vision::validate_file_frame_origin({frame, pixels, 1, 0}), ErrorCode::ConstraintViolation);
    check(invalid_origin.location.parameter && invalid_origin.location.parameter->text() == "frame_origin", "File origin failure locates the parameter.");
    rejects(vision::validate_file_frame_origin({frame, MeasurementUnit::Millimetre, 0, 0}), ErrorCode::CoordinateMismatch);

    const Transform2D correction{frame, frame, pixels, pixels};
    const RegionDefinition rectangle{id<RegionId>(), frame, pixels, RegionPrimitive{frame, pixels, RotatedRect{2, 2, 3, 2, 0.5}, 0, correction}, {}};
    const auto unsupported = [&](const RegionDefinition& region) {
        const auto failure = rejects(vision::validate_region_support(region), ErrorCode::UnsupportedRegion);
        check(failure.location.region == region.id, "Unsupported geometry locates its region.");
    };
    take(vision::validate_region_support(rectangle));
    auto changed = rectangle;
    auto& source = std::get<RegionPrimitive>(changed.source);
    source.transform->model = TransformModel::Projective;
    unsupported(changed);
    source.transform = correction;
    source.transform->valid_domain = TransformDomain{0, 0, 3, 3};
    unsupported(changed);
    source.transform = correction;
    source.geometry = CircleRegion{2, 2, 1};
    take(vision::validate_region_support(changed));

    changed = rectangle;
    changed.boundary_policy = RegionBoundaryPolicy::Fill;
    changed.fill = RegionFill{RegionFillMode::Constant, 0};
    unsupported(changed);

    const InheritedRegion inherited{id<WorkflowId>(), id<NodeId>(), take(SchemaIdFactory::parse<OutputId>("effective_roi")), frame, pixels};
    auto inherited_region = rectangle;
    inherited_region.source = inherited;
    take(vision::validate_region_support(inherited_region));
    inherited_region.exclusions.push_back(inherited);
    unsupported(inherited_region);

    const ResourceReference resource{id<ResourceId>(), ResourceKind::Mask, {}};
    MaskConfig mask{resource, frame, 4, 4, {PixelDepth::UInt8, ChannelOrder::Mono}, {frame, 4, 4, correction, MaskSampling::Nearest}, {}};
    changed = rectangle;
    changed.exclusions.emplace_back(RegionPrimitive{frame, pixels, mask});
    take(vision::validate_region_support(changed));
    auto& mask_region = std::get<MaskConfig>(std::get<RegionPrimitive>(changed.exclusions.front()).geometry);
    mask_region.mapping.sampling = MaskSampling::Linear;
    unsupported(changed);
    mask_region.mapping.sampling = MaskSampling::Nearest;
    mask_region.format.depth = PixelDepth::UInt16;
    unsupported(changed);
}
} // namespace

int main()
{
    try {
        adapter_limits();
        display_contracts();
        std::cout << "Vision coordinate, region and display contracts passed\n";
        return 0;
    } catch (const std::exception& failure) {
        std::cerr << failure.what() << '\n';
        return 1;
    }
}
