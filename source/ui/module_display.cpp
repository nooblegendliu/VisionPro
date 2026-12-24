#include "module_display.hpp"
#include "image_source_fields.hpp"
#include <visionpro/core/geometry_display.hpp>

#include <algorithm>

namespace visionpro::ui::module_display {
using namespace workflow;

const Graphic detection{"detection", "检测区域", "thresholdDetection", {true, {{}, {}, 100, 2, "#FFD155"}}};
const Graphic shields{"shields", "屏蔽区", "thresholdShields", {true, {{}, {}, 100, 2, "#FB7C87"}}};
const Graphic mask{"mask", "区域掩膜", "thresholdMask", {true, {{}, {}, 39, 1, "#10D3A6"}}, false};
const Graphic bounds{"bounds", "轴对齐框", "blobBounds", {true, {{}, {}, 100, 1, "#7BC2FF"}}};
const Graphic rotated_box{"rotated_box", "旋转框", "blobRotatedBox", {false, {{}, {}, 100, 1, "#FFD155"}}};
const Graphic centroid{"centroid", "质心", "blobCentroid", {true, {{}, {}, 100, 2, "#7BC2FF"}}};
const Graphic contours{"contours", "轮廓（依赖轮廓输出）", "blobContours", {true, {{}, {}, 100, 1, "#10D3A6"}}};
const Text region_text{"text", "文本", "threshold", "thresholdCaption", "内容", "",
    {true, {{}, {}, 100, 1, "#FFFFFF"}}, ""};
const Text blob_text{"text", "文本", "threshold", "thresholdCaption", "总览模板", "支持 {count}、{total_area}、{judgement}",
    region_text.initial, ""};
const Text labels{"labels", "逐体文字", "blob", "blobLabelTemplate", "逐体模板", "支持 {ordinal}、{area}",
    {false, {{}, {}, 100, 1, "#FFFFFF"}}, "{ordinal} · {area} px²", false, true};
const Text condition_text{"text", "综合结果", "condition", "conditionPrefix", "文本内容", "",
    {true, {"#66FF00", "#FF0000", 100, 1, {}}}, "结果：", true};
const Text format_text{"text", "文本", "format", "formatCaption", "内容", "使用 {格式化结果} 引用本次格式化结果",
    {true, {"#88FF3B", "#FF0000", 100, 1, {}}}, "格式化结果:{格式化结果}"};

const Text* result_text(const Node* node)
{
    if (is_condition_detection(node)) { return &condition_text; }
    if (is_formatting(node)) { return &format_text; }
    return nullptr;
}

const Graphic* output_graphic(const core::SchemaId& item)
{
    using core::TypeKind;
    using core::geometry_display_item;
    static const Graphic layers[] = {
        {geometry_display_item(TypeKind::Point2D), "检测点", "resultPoints", centroid.initial},
        {geometry_display_item(TypeKind::Line2D), "检测线", "resultLines", {true, {{}, {}, 100, 2, "#10D3A6"}}},
        {geometry_display_item(TypeKind::Circle2D), "检测圆", "resultCircles", {true, {{}, {}, 100, 2, "#FFD155"}}},
        {geometry_display_item(TypeKind::Region2D), "检测区域", "resultRegions", detection.initial},
        {geometry_display_item(TypeKind::RasterMask), "区域掩膜", "resultMasks", mask.initial, false}
    };
    const auto found = std::ranges::find(layers, item.text(), &Graphic::id);
    return found == std::end(layers) ? nullptr : found;
}

bool has_output_graphics(const core::ToolDescriptor& tool)
{
    return tool.image_geometry && std::ranges::any_of(tool.outputs, [](const auto& port) {
        return std::ranges::any_of(port.display_items, output_graphic);
    });
}

Definition definition(const Node& node, const core::ToolDescriptor& tool)
{
    if (const auto* result = result_text(&node)) { return {{}, {result}}; }
    const bool blob = is_blob_analysis(&node);
    Definition display;
    if (!blob && !is_image_threshold(&node)) {
        if (!tool.image_geometry) { return display; }
        for (const auto& port : tool.outputs) {
            for (const auto& item : port.display_items) {
                const auto* spec = output_graphic(item);
                if (spec && std::ranges::find(display.graphics, spec) == display.graphics.end()) {
                    display.graphics.push_back(spec);
                }
            }
        }
        return display;
    }
    const bool geometry = source_enum(node, "roi_mode", "Geometry") != "Image";
    if (geometry) { display.graphics.push_back(&detection); }
    if (geometry || blob) { display.graphics.push_back(&shields); }
    display.graphics.push_back(&mask);
    if (blob) {
        display.graphics.insert(display.graphics.end(), {&bounds, &rotated_box, &centroid, &contours});
        display.texts = {&blob_text, &labels};
        display.collapsible = true;
    } else { display.texts = {&region_text}; }
    return display;
}

core::DisplayItemStyle upstream_style(const NodePlacement* placement, const Node* producer, const core::SchemaId& item)
{
    const auto& display = config(placement);
    if (item.text() == "blob_boxes") { return layer(display, rotated_box).style; }
    if (item.text() == "blob_centroids" || item.text() == "centroids") {
        return layer(display, centroid).style;
    }
    if (item.text() == "blob_aabbs" || item.text() == "bounds") { return layer(display, bounds).style; }
    if (item.text() == "blob_contours") { return layer(display, contours).style; }
    if (is_image_threshold(producer) || is_blob_analysis(producer)) {
        if (item.text() == "masks") { return layer(display, mask).style; }
        if (item.text() == "regions") { return layer(display, detection).style; }
        if (item.text() == "points") { return layer(display, centroid).style; }
    }
    if (const auto* spec = output_graphic(item)) { return layer(display, *spec).style; }
    const auto* result = result_text(producer);
    return text(display, result ? *result : region_text).layer.style;
}

const ModuleDisplayConfig& config(const NodePlacement* placement)
{
    static const ModuleDisplayConfig empty;
    return placement ? placement->display : empty;
}

namespace {
auto find_item(auto& items, std::string_view id)
{
    return std::ranges::find(items, id, [](const auto& entry) { return entry.item.text(); });
}

TextDisplayItem initial_text(const Text& spec)
{
    TextDisplayItem item{source_key<core::SchemaId>(spec.id), spec.initial, spec.caption};
    item.append_judgement = spec.append_judgement;
    if (&spec == &condition_text) {
        item.font_size = 26;
        item.text_x = 12;
        item.text_y = 10;
    } else if (&spec == &format_text) {
        item.text_x = 14;
        item.text_y = 12;
    }
    return item;
}
} // namespace

OverlayLayer layer(const ModuleDisplayConfig& display, const Graphic& spec)
{
    const auto found = find_item(display.graphics, spec.id);
    return found != display.graphics.end() ? found->layer : spec.initial;
}

TextDisplayItem text(const ModuleDisplayConfig& display, const Text& spec)
{
    const auto found = find_item(display.texts, spec.id);
    return found != display.texts.end() ? *found : initial_text(spec);
}

OverlayLayer& edit_layer(ModuleDisplayConfig& display, const Graphic& spec)
{
    const auto found = find_item(display.graphics, spec.id);
    if (found != display.graphics.end()) { return found->layer; }
    display.graphics.push_back({source_key<core::SchemaId>(spec.id), spec.initial});
    return display.graphics.back().layer;
}

TextDisplayItem& edit_text(ModuleDisplayConfig& display, const Text& spec)
{
    const auto found = find_item(display.texts, spec.id);
    if (found != display.texts.end()) { return *found; }
    display.texts.push_back(initial_text(spec));
    return display.texts.back();
}

RegionOverlay region_overlay(const ModuleDisplayConfig& display)
{
    return {layer(display, detection), layer(display, shields), layer(display, mask), text(display, region_text)};
}

BlobOverlay blob_overlay(const ModuleDisplayConfig& display)
{
    return {layer(display, bounds), layer(display, rotated_box), layer(display, centroid),
        layer(display, contours), text(display, labels)};
}

} // namespace visionpro::ui::module_display
