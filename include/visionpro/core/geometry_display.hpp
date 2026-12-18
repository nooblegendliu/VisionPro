#pragma once

#include <visionpro/core/value.hpp>

#include <string_view>

namespace visionpro::core {

// Stable IDs shared by output declarations, saved layouts and image-output inputs.
struct GeometryDisplayItem {
    TypeKind kind;
    std::string_view id;
};

inline constexpr GeometryDisplayItem geometry_display_items[]{
    {TypeKind::Point2D, "points"},
    {TypeKind::Line2D, "lines"},
    {TypeKind::Circle2D, "circles"},
    {TypeKind::Region2D, "regions"},
    {TypeKind::RasterMask, "masks"}
};

[[nodiscard]] constexpr std::string_view geometry_display_item(TypeKind kind) noexcept
{
    for (const auto& layer : geometry_display_items) {
        if (layer.kind == kind) { return layer.id; }
    }
    return {};
}

} // namespace visionpro::core
