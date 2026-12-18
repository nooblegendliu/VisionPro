#pragma once

#include <visionpro/core/schema_id_factory.hpp>
#include <visionpro/core/geometry_display.hpp>
#include <visionpro/core/tool_descriptor.hpp>

namespace visionpro::tools::vision::descriptor_fields {
using namespace core;

inline constexpr std::uint32_t schema_version = 1;
inline constexpr PixelFormat mono8{PixelDepth::UInt8, ChannelOrder::Mono};
inline constexpr ValueSemantics pixels{MeasurementUnit::Pixel, {}};

template<SchemaIdentity Id>
Id key(std::string_view name)
{ return std::get<Id>(SchemaIdFactory::parse<Id>(name)); }

inline ToolDescriptor descriptor(std::string_view id, std::string name)
{
    return {key<ToolTypeId>(id), std::move(name), 1, {key<SchemaId>(id), schema_version, {}},
        {}, {}, {}, {}, {}, {}, {}, {}, {}, {}};
}

inline ParameterDescriptor fixed_parameter(std::string_view id, DataType type, ValueSemantics semantics = {})
{
    ParameterDescriptor result{key<ParameterId>(id), std::string(id), std::move(type), true, {}, {}, {}, semantics};
    result.binding.time = BindingTime::SnapshotBuild;
    return result;
}

inline ParameterDescriptor subscribable_parameter(std::string_view id, DataType type, ValueSemantics semantics = {})
{
    ParameterDescriptor result{key<ParameterId>(id), std::string(id), std::move(type), true, {}, {}, {}, semantics};
    result.binding.allowed_sources = {BindingSourceKind::Constant, BindingSourceKind::RunOutput, BindingSourceKind::PublicInput};
    result.subscribable = true;
    return result;
}

inline InputDescriptor input(std::string_view id, DataType type, std::vector<BindingSourceKind> sources, ValueSemantics semantics = {})
{
    InputDescriptor result{key<InputId>(id), std::string(id), std::move(type), true, {}, {}, {}, semantics};
    result.binding.allowed_sources = std::move(sources);
    return result;
}

inline OutputDescriptor output(std::string_view id, DataType type, ValueSemantics semantics = {})
{
    OutputDescriptor port{key<OutputId>(id), std::string(id), type, semantics};
    const bool implicit_pixels = semantics.unit == MeasurementUnit::Unspecified
        && (type.kind() == TypeKind::Region2D || type.kind() == TypeKind::RasterMask);
    if (semantics.unit == MeasurementUnit::Pixel || implicit_pixels) {
        const auto item = geometry_display_item(type.kind());
        if (!item.empty()) { port.display_items = {key<SchemaId>(item)}; }
    }
    return port;
}

} // namespace visionpro::tools::vision::descriptor_fields
