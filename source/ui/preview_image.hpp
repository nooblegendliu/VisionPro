#pragma once

#include <visionpro/core/value.hpp>

namespace visionpro::ui {

// Display accepts a single Optional wrapper. This does not change the type
// used by the binding resolver or the geometry reference contract.
inline core::TypeKind preview_kind(const core::DataType& type)
{
    return type.kind() == core::TypeKind::Optional ? type.element_type()->kind() : type.kind();
}

inline bool is_preview_channel(const core::DataType& type)
{
    const auto kind = preview_kind(type);
    return kind == core::TypeKind::Image || kind == core::TypeKind::RasterMask;
}

inline const core::DataValue* preview_value(const core::DataValue& value)
{
    return value.type().kind() == core::TypeKind::Optional ? value.optional_value() : &value;
}

inline const core::ImageHandle* preview_pixels(const core::DataValue& value)
{
    const auto* data = preview_value(value);
    if (!data) { return nullptr; }
    if (const auto* image = data->as_image()) { return &image->image; }
    if (const auto* mask = data->as_raster_mask()) { return &mask->pixels; }
    return nullptr;
}

} // namespace visionpro::ui
