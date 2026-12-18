#include "image_roi.hpp"
#include <visionpro/core/region_inputs.hpp>
#include <visionpro/workflow/validation.hpp>

#include <algorithm>

namespace visionpro::workflow {
using namespace core;

Result<RegionMaskUsage> region_mask_usage(const Node& node, const ToolDescriptor& tool)
{
    RegionMaskUsage usage;
    if (!tool.region_inputs || !tool.region_inputs->mask_resource) { return usage; }
    const auto& inputs = *tool.region_inputs;
    const auto constant = [&](const auto& fields, const auto& id) -> const ConfigValue* {
        const auto binding = std::ranges::find(node.bindings, BindingTarget{id}, &Binding::target);
        if (binding == node.bindings.end()) {
            const auto field = std::ranges::find_if(fields, [&](const auto& item) { return item.id == id; });
            return field != fields.end() && field->default_value ? &*field->default_value : nullptr;
        }
        const auto* value = binding->sources.size() == 1 ? std::get_if<ConfigValue>(&binding->sources.front()) : nullptr;
        if (!value) { usage.unresolved = true; }
        return value;
    };
    const auto merge = [&](const ResourceReference& reference) -> std::optional<Diagnostic> {
        auto& file = usage.resource;
        const bool different = file && file->id != reference.id;
        if (different || (file && file->revision && reference.revision && file->revision != reference.revision)) {
            DiagnosticLocation where;
            where.node = node.id;
            where.resource = reference.id;
            return Diagnostic{different ? ErrorCode::InvalidResource : ErrorCode::ResourceVersionMismatch,
                Severity::Error, std::move(where), "ROI and shield masks must share a resource and revision."};
        }
        if (!file || reference.revision) { file = reference; }
        return {};
    };
    const auto collect = [&](const RegionSource& source) -> std::optional<Diagnostic> {
        const auto* primitive = std::get_if<RegionPrimitive>(&source);
        if (!primitive) { usage.unresolved = true; return {}; }
        const auto* config = std::get_if<MaskConfig>(&primitive->geometry);
        return config ? merge(config->resource) : std::nullopt;
    };
    const auto* value = constant(tool.parameters, inputs.region);
    if (value && value->type().kind() == TypeKind::Optional) { value = value->optional_value(); }
    if (const auto* region = value ? value->as_region2d() : nullptr) {
        if (auto failure = collect(region->source)) { return *failure; }
        for (const auto& exclusion : region->exclusions) {
            if (auto failure = collect(exclusion)) { return *failure; }
        }
    }
    const auto* shields = inputs.shields ? constant(tool.inputs, *inputs.shields) : nullptr;
    if (shields && shields->as_string() && !shields->as_string()->empty()) {
        if (!inputs.shield_resources) { usage.unresolved = true; return usage; }
        const auto decoded = inputs.shield_resources(*shields->as_string());
        // Leave malformed input diagnostics to the tool's normal shield decoder.
        const auto* references = std::get_if<std::vector<ResourceReference>>(&decoded);
        if (!references) { usage.unresolved = true; return usage; }
        for (const auto& reference : *references) {
            if (auto failure = merge(reference)) { failure->location.input = inputs.shields; return *failure; }
        }
    }
    return usage;
}

namespace detail {
std::optional<ToolDescriptor> image_roi_tool(const Node& node, std::span<const ToolDescriptor> tools)
{
    const auto* config = std::get_if<ToolConfiguration>(&node.configuration);
    if (!config) { return {}; }
    const auto tool = std::ranges::find(tools, config->type, &ToolDescriptor::id);
    if (tool == tools.end() || tool->config_version != config->config_version || !tool->region_inputs) { return {}; }
    // The tool's specialization owns mode selection, including dormant legacy options.
    auto active = specialize_tool(*tool, node);
    if (!active.region_inputs || !active.region_inputs->mask_image) { return {}; }
    return active;
}

Result<std::monostate> project_image_roi(Node& node, const ToolDescriptor& tool)
{
    auto contract = validate_image_roi_projection(tool);
    if (auto* failure = std::get_if<Diagnostic>(&contract)) {
        failure->location.node = node.id;
        return contract;
    }
    const auto& inputs = *tool.region_inputs;
    const auto roi = std::ranges::find(node.bindings, BindingTarget{inputs.region}, &Binding::target);
    if (roi != node.bindings.end()) {
        if (roi->cardinality != BindingCardinality::SingleSource || roi->sources.size() != 1) {
            DiagnosticLocation where;
            where.node = node.id;
            where.parameter = inputs.region;
            return Diagnostic{ErrorCode::InvalidBinding, Severity::Error, std::move(where),
                "An image ROI binding must declare exactly one source."};
        }
        const auto* constant = std::get_if<ConfigValue>(&roi->sources.front());
        const auto* value = constant && constant->type() == DataType::optional(DataType::region2d())
            ? constant->optional_value() : constant;
        if (value && !value->as_region2d()) {
            DiagnosticLocation where;
            where.node = node.id;
            where.parameter = inputs.region;
            return Diagnostic{ErrorCode::TypeMismatch, Severity::Error, std::move(where),
                "Image ROI shielding requires local Region2D geometry."};
        }
        if (value) {
            auto local = *value->as_region2d();
            local.source = RegionPrimitive{local.coordinate_frame, local.unit, FullImageRegion{}};
            auto checked = ConfigValue::region2d(std::move(local));
            if (auto* failure = std::get_if<Diagnostic>(&checked)) { return std::move(*failure); }
            *roi = Binding{roi->target, {ConfigValue::some(std::get<ConfigValue>(std::move(checked)))}};
        } else if (!constant) {
            // A subscribed geometric primary is inactive. A shield subscription has its own input.
            node.bindings.erase(roi);
        }
        // Explicit None remains a binding. It overrides the default and must
        // still pass the active field's conversion and allow_bound_none checks.
    }
    const auto inspected = region_mask_usage(node, tool);
    if (const auto* failure = std::get_if<Diagnostic>(&inspected)) { return *failure; }
    const auto& usage = std::get<RegionMaskUsage>(inspected);
    if (!usage.resource && !usage.unresolved && inputs.mask_resource) {
        std::erase_if(node.resources, [&](const NodeResourceBinding& binding) { return binding.slot == *inputs.mask_resource; });
    }
    return std::monostate{};
}

Result<std::monostate> project_image_rois(Solution& solution, std::span<const ToolDescriptor> tools)
{
    for (auto& workflow : solution.workflows) {
        for (auto& node : workflow.nodes) {
            const auto tool = image_roi_tool(node, tools);
            if (!tool) { continue; }
            auto projected = project_image_roi(node, *tool);
            if (auto* failure = std::get_if<Diagnostic>(&projected)) { return std::move(*failure); }
        }
    }
    return std::monostate{};
}

} // namespace detail
} // namespace visionpro::workflow
