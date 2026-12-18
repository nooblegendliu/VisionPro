#pragma once

#include <visionpro/workflow/model.hpp>
#include <string_view>
#include <vector>

namespace visionpro::ui::module_display {

// Widget names are separate from the stable item IDs stored in a solution.
struct Graphic {
    std::string_view id;
    const char* title;
    const char* widget;
    workflow::OverlayLayer initial;
    bool line_width{true};
};
struct Text {
    const char* id;
    const char* title;
    const char* prefix;
    const char* caption_widget;
    const char* caption_title;
    const char* hint;
    workflow::OverlayLayer initial;
    const char* caption{""};
    bool append_judgement{};
    bool per_object{};
};
struct Definition {
    std::vector<const Graphic*> graphics;
    std::vector<const Text*> texts;
    bool collapsible{};
};

extern const Graphic detection, shields, mask, bounds, rotated_box, centroid, contours;
extern const Text region_text, blob_text, labels, condition_text, format_text;

const Graphic* output_graphic(const core::SchemaId& item);
bool has_output_graphics(const core::ToolDescriptor& tool);
Definition definition(const workflow::Node& node, const core::ToolDescriptor& tool);
const Text* result_text(const workflow::Node* node);
core::DisplayItemStyle upstream_style(const workflow::NodePlacement* placement, const workflow::Node* producer,
    const core::SchemaId& item);
const workflow::ModuleDisplayConfig& config(const workflow::NodePlacement* placement);
workflow::OverlayLayer layer(const workflow::ModuleDisplayConfig& display, const Graphic& spec);
workflow::TextDisplayItem text(const workflow::ModuleDisplayConfig& display, const Text& spec);
workflow::OverlayLayer& edit_layer(workflow::ModuleDisplayConfig& display, const Graphic& spec);
workflow::TextDisplayItem& edit_text(workflow::ModuleDisplayConfig& display, const Text& spec);

// Resolved drawing values only. No layout or editable model is retained by the view.
struct RegionOverlay {
    workflow::OverlayLayer detection, shields, mask;
    workflow::TextDisplayItem text;
};
struct BlobOverlay {
    workflow::OverlayLayer bounds, rotated_box, centroid, contours;
    workflow::TextDisplayItem labels;
};
RegionOverlay region_overlay(const workflow::ModuleDisplayConfig& display = {});
BlobOverlay blob_overlay(const workflow::ModuleDisplayConfig& display = {});

} // namespace visionpro::ui::module_display
