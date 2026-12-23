#pragma once

#include <visionpro/core/schema_id_factory.hpp>
#include <visionpro/workflow/model.hpp>
#include <visionpro/workflow/threshold_migration.hpp>

#include <algorithm>
#include <array>

namespace visionpro::ui {

inline constexpr std::array<std::string_view, 6> camera_diagnostic_outputs{
    "frame_number", "serial", "timestamp_source", "device_ticks", "tick_frequency_hz", "device_frame_number"};

inline bool is_image_source(const workflow::Node* node)
{
    const auto* tool = node ? std::get_if<workflow::ToolConfiguration>(&node->configuration) : nullptr;
    return tool && tool->type.text() == "visionpro.image.source";
}

inline bool is_image_output(const workflow::Node* node)
{
    const auto* tool = node ? std::get_if<workflow::ToolConfiguration>(&node->configuration) : nullptr;
    return tool && tool->type.text() == "visionpro.image.output";
}

inline bool is_blob_analysis(const workflow::ToolConfiguration* tool)
{
    return tool && tool->type.text() == "visionpro.locate.blob_analysis" && tool->config_version == 1;
}

inline bool is_blob_analysis(const workflow::Node* node)
{
    return node && is_blob_analysis(std::get_if<workflow::ToolConfiguration>(&node->configuration));
}

inline bool is_condition_detection(const workflow::Node* node)
{
    const auto* tool = node ? std::get_if<workflow::ToolConfiguration>(&node->configuration) : nullptr;
    return tool && tool->type.text() == "visionpro.logic.condition_detection" && tool->config_version == 1;
}

inline bool is_formatting(const workflow::Node* node)
{
    const auto* tool = node ? std::get_if<workflow::ToolConfiguration>(&node->configuration) : nullptr;
    return tool && tool->type.text() == "visionpro.logic.format" && tool->config_version == 1;
}

inline bool is_send_data(const workflow::Node* node)
{
    const auto* tool = node ? std::get_if<workflow::ToolConfiguration>(&node->configuration) : nullptr;
    return tool && tool->type.text() == "visionpro.communication.send_data" && tool->config_version == 1;
}

inline bool is_condition_branch(const workflow::Node* node)
{
    const auto* tool = node ? std::get_if<workflow::ToolConfiguration>(&node->configuration) : nullptr;
    return tool && tool->type.text() == "visionpro.logic.condition_branch" && tool->config_version == 1;
}

inline bool is_integer_branch(const workflow::Node* node)
{
    const auto* tool = node ? std::get_if<workflow::ToolConfiguration>(&node->configuration) : nullptr;
    return tool && tool->type.text() == "visionpro.logic.branch" && tool->config_version == 1;
}

inline bool is_image_threshold(const workflow::ToolConfiguration* tool)
{
    return tool && tool->type.text() == "visionpro.image.threshold"
        && tool->config_version >= 1 && tool->config_version <= workflow::threshold_config_version;
}

inline bool is_image_threshold(const workflow::Node* node)
{
    return node && is_image_threshold(std::get_if<workflow::ToolConfiguration>(&node->configuration));
}

template<class Id>
Id source_key(std::string_view text)
{
    return std::get<Id>(core::SchemaIdFactory::parse<Id>(text));
}

inline const core::ConfigValue* source_value(const workflow::Node& node, std::string_view name)
{
    const workflow::BindingTarget target{source_key<core::ParameterId>(name)};
    const auto it = std::ranges::find(node.bindings, target, &workflow::Binding::target);
    if (it == node.bindings.end() || it->sources.size() != 1) { return nullptr; }
    return std::get_if<core::ConfigValue>(&it->sources.front());
}

inline bool source_flag(const workflow::Node& node, std::string_view name, bool fallback = false)
{
    const auto* value = source_value(node, name);
    return value && value->as_bool() ? *value->as_bool() : fallback;
}

inline std::string_view source_enum(const workflow::Node& node, std::string_view name, std::string_view fallback)
{
    const auto* value = source_value(node, name);
    return value && value->as_enum() ? value->as_enum()->text() : fallback;
}

inline void set_source_value(workflow::Node& node, std::string_view name, core::ConfigValue value)
{
    const workflow::BindingTarget target{source_key<core::ParameterId>(name)};
    auto it = std::ranges::find(node.bindings, target, &workflow::Binding::target);
    workflow::Binding next{target, {std::move(value)}};
    if (it == node.bindings.end()) { node.bindings.push_back(std::move(next)); }
    else { *it = std::move(next); }
}

inline core::CoordinateSystemId suggested_image_frame(const workflow::Solution& solution, const workflow::Node& node)
{
    const auto existing = std::ranges::find_if(solution.coordinates, [](const auto& frame) {
        return frame.kind == core::CoordinateKind::Image && frame.unit == core::MeasurementUnit::Pixel;
    });
    if (existing != solution.coordinates.end()) { return existing->id; }
    return source_key<core::CoordinateSystemId>("image." + node.id.to_string());
}

inline void ensure_image_frame(workflow::Solution& solution, const core::CoordinateSystemId& id)
{
    if (std::ranges::find(solution.coordinates, id, &core::CoordinateFrameDefinition::id) == solution.coordinates.end()) {
        solution.coordinates.push_back({id, core::CoordinateKind::Image, core::MeasurementUnit::Pixel,
            {0,0}, {1,0}, {0,-1}, core::Handedness::LeftHanded});
    }
}

inline core::CoordinateSystemId default_image_frame(workflow::Solution& solution, const workflow::Node& node)
{
    const auto id = suggested_image_frame(solution, node);
    ensure_image_frame(solution, id);
    return id;
}

inline core::Result<std::monostate> ensure_source_frame(workflow::Solution& solution, workflow::Node& node, bool stitch)
{
    const auto field = stitch ? "stitch_origin" : "frame_origin";
    if (source_value(node, field)) { return std::monostate{}; }
    const auto* original = source_value(node, "frame_origin");
    const auto* original_point = original ? original->as_point2d() : nullptr;
    const auto id = stitch ? source_key<core::CoordinateSystemId>("stitched." + node.id.to_string())
        : suggested_image_frame(solution, node);
    if (stitch && original_point && original_point->coordinate_frame == id) {
        return core::Diagnostic{core::ErrorCode::InvalidCoordinate, core::Severity::Error, {}, "Stitched and source coordinate systems must differ."};
    }
    ensure_image_frame(solution, id);
    auto point = core::ConfigValue::point2d({id, core::MeasurementUnit::Pixel, 0, 0});
    if (const auto* failure = std::get_if<core::Diagnostic>(&point)) { return *failure; }
    set_source_value(node, field, std::get<core::ConfigValue>(std::move(point)));
    return std::monostate{};
}

} // namespace visionpro::ui
