#pragma once

#include "descriptor_fields.hpp"
#include "region_geometry.hpp"
#include "region_support.hpp"

#include <algorithm>
#include <initializer_list>
#include <span>
#include <string>
#include <utility>

namespace visionpro::tools::vision::segmentation_fields {
using namespace descriptor_fields;

struct Parameters {
    ToolDescriptor& tool;

    ParameterDescriptor& add(std::string_view id, std::string label, ConfigValue initial, bool dynamic = false) const
    {
        auto field = dynamic ? subscribable_parameter(id, initial.type()) : fixed_parameter(id, initial.type());
        field.display_name = std::move(label);
        field.required = false;
        field.default_value = std::move(initial);
        return tool.parameters.emplace_back(std::move(field));
    }

    void choice(std::string_view id, std::string label,
        std::initializer_list<std::pair<std::string_view, std::string>> values, bool structural = false) const
    {
        std::vector<EnumMember> members;
        for (const auto& [name, text] : values) { members.push_back({key<EnumMemberId>(name), text}); }
        const auto schema = key<SchemaId>(std::string(tool.id.text()) + "." + std::string(id));
        const auto type = std::get<DataType>(DataType::enumeration(schema, 1, members));
        add(id, std::move(label), std::get<ConfigValue>(ConfigValue::enumeration(type, members.front().id))).structural = structural;
    }

    void integer(std::string_view id, std::string label, int initial, int low, int high) const
    {
        add(id, std::move(label), ConfigValue::integer(initial), true).constraints.integer_range = IntegerRange{low, high};
    }

    void toggle(std::string_view id, std::string label, bool initial, bool structural = true) const
    {
        add(id, std::move(label), ConfigValue::boolean(initial)).structural = structural;
    }

    void roi_mode(std::string label, std::string geometry, std::string image) const
    {
        choice("roi_mode", std::move(label), {{"Geometry", std::move(geometry)}, {"Image", std::move(image)}}, true);
    }
};

inline void optional_roi(ParameterDescriptor& field)
{
    field.type = DataType::optional(DataType::region2d());
    field.required = false;
    field.default_value = ConfigValue::none(DataType::region2d());
}

inline ParameterDescriptor roi(bool required)
{
    auto field = subscribable_parameter("roi", DataType::region2d(), pixels);
    field.display_name = "检测区域";
    if (!required) { optional_roi(field); }
    return field;
}

inline void declare_inputs(ToolDescriptor& tool, std::string image_label, std::string shield_label)
{
    const std::vector image_sources{BindingSourceKind::RunOutput, BindingSourceKind::PublicInput};
    auto image = input("image", DataType::image(), image_sources, pixels);
    image.display_name = std::move(image_label);
    auto mask = input("mask_source", DataType::image(), image_sources, pixels);
    mask.display_name = "掩膜图像";
    auto shields = input("shield_source", DataType::string(),
        {BindingSourceKind::Constant, BindingSourceKind::RunOutput, BindingSourceKind::PublicInput});
    shields.display_name = std::move(shield_label);
    shields.required = false;
    shields.default_value = std::get<ConfigValue>(ConfigValue::string(""));
    tool.inputs.push_back(std::move(image));
    tool.inputs.push_back(std::move(mask));
    tool.inputs.push_back(std::move(shields));
}

inline OutputDescriptor effective_roi()
{
    auto port = output("effective_roi", DataType::region2d(), pixels);
    port.display_name = "有效检测区域";
    return port;
}

inline OutputDescriptor roi_mask(std::string label)
{
    auto port = output("roi_mask", DataType::raster_mask(), pixels);
    port.display_name = std::move(label);
    return port;
}

inline void declare_region_support(ToolDescriptor& tool)
{
    region_geometry::declare_outputs(tool);
    tool.resources.push_back({key<SchemaId>("mask"), ResourceKind::Mask, false});
    tool.region_capabilities = vision_region_capabilities();
    tool.image_formats = {mono8};
}

struct FixedSettings {
    std::span<const FixedToolParameter> fixed;

    const ConfigValue* value(std::string_view name) const
    {
        const auto field = std::ranges::find(fixed, key<ParameterId>(name), &FixedToolParameter::id);
        return field == fixed.end() ? nullptr : &field->value;
    }
    std::string_view choice(std::string_view name, std::string_view fallback) const
    {
        const auto* item = value(name);
        return item && item->as_enum() ? item->as_enum()->text() : fallback;
    }
    bool enabled(std::string_view name, bool fallback = false) const
    {
        const auto* item = value(name);
        return item && item->as_bool() ? *item->as_bool() : fallback;
    }
};

// Image ROI uses the mask for detection and retains optional geometric exclusions.
// roi_mask (membership) stays available even when mask_image publication is disabled.
inline void specialize_roi(ToolDescriptor& tool, const FixedSettings& settings, bool image_roi)
{
    const auto mask = std::ranges::find(tool.parameters, key<ParameterId>("output_mask"), &ParameterDescriptor::id);
    const auto* initial = mask != tool.parameters.end() && mask->default_value ? mask->default_value->as_bool() : nullptr;
    const bool publish = settings.enabled("output_mask", initial && *initial);
    std::erase_if(tool.inputs, [&](const auto& input) {
        return input.id.text() == (image_roi ? "placement" : "mask_source");
    });
    if (image_roi) {
        const auto field = std::ranges::find(tool.parameters, key<ParameterId>("roi"), &ParameterDescriptor::id);
        if (field != tool.parameters.end() && field->required) { optional_roi(*field); }
    }
    std::erase_if(tool.outputs, [&](const auto& port) {
        const auto id = port.id.text();
        return (image_roi && id == "effective_roi") || (!publish && id.starts_with("mask_"));
    });
}

} // namespace visionpro::tools::vision::segmentation_fields
