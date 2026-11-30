#pragma once

#include <visionpro/core/tool_execution.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <numbers>

namespace visionpro::tools::vision {

// These accessors read the versioned BlobItem schema after its type has been matched.
inline const core::DataValue& blob_field(const core::DataValue& record, std::string_view name)
{
    return std::ranges::find(*record.fields(), name, [](const auto& field) { return field.id.text(); })->value;
}

struct BlobOverlay {
    const core::DataValue& item;

    const core::Point2D& centroid() const { return *blob_field(item, "centroid").as_point2d(); }
    const core::DataValue& bounds() const { return blob_field(item, "bounds"); }
    const core::DataValue* contours() const { return blob_field(item, "contours").optional_value(); }

    core::ToolJudgement judgement() const
    {
        const auto verdict = blob_field(item, "item_judgement").as_enum()->text();
        if (verdict == "OK") { return core::ToolJudgement::OK; }
        if (verdict == "NG") { return core::ToolJudgement::NG; }
        return core::ToolJudgement::NotEvaluated;
    }

    std::array<core::Point2D, 4> corners() const
    {
        const auto& box = blob_field(item, "rotated_box");
        const auto& center = *blob_field(box, "center").as_point2d();
        const auto angle = *blob_field(box, "angle_deg").as_float64() * (std::numbers::pi / 180.0);
        const auto w = *blob_field(box, "width").as_float64() * 0.5;
        const auto h = *blob_field(box, "height").as_float64() * 0.5;
        const auto c = std::cos(angle), s = std::sin(angle);
        const auto corner = [&](double x, double y) {
            return core::Point2D{center.coordinate_frame, center.unit, center.x + c*x - s*y, center.y + s*x + c*y};
        };
        return {corner(-w,-h), corner(w,-h), corner(w,h), corner(-w,h)};
    }
};

template<class Draw>
core::Result<std::monostate> visit_blob_contours(const core::DataValue* contours, Draw&& draw)
{
    if (!contours) { return std::monostate{}; }
    const bool ordered = blob_field(*contours, "mode").as_enum()->text() == "Ordered";
    const auto* data = blob_field(*contours, ordered ? "rings" : "points").optional_value();
    if (!data) {
        return core::Diagnostic{core::ErrorCode::MissingField, core::Severity::Error, {},
            "Blob contour data is absent for the selected contour mode."};
    }
    if (!ordered) { return draw(*data->elements(), false, false); }
    for (const auto& ring : *data->elements()) {
        auto result = draw(*blob_field(ring, "points").elements(), true, *blob_field(ring, "closed").as_bool());
        if (auto* error = std::get_if<core::Diagnostic>(&result)) { return std::move(*error); }
    }
    return std::monostate{};
}

} // namespace visionpro::tools::vision
