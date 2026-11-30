#include <visionpro/workflow/threshold_migration.hpp>
#include <visionpro/core/schema_id_factory.hpp>

#include <algorithm>

namespace visionpro::workflow {
namespace {
using namespace core;
constexpr std::string_view tool_id = "visionpro.image.threshold";

template<SchemaIdentity Id> Id key(std::string_view name)
{ return std::get<Id>(SchemaIdFactory::parse<Id>(name)); }
} // namespace

const core::DataType& threshold_method_type()
{
    static const auto type = std::get<DataType>(DataType::enumeration(
        key<SchemaId>("visionpro.image.threshold.method"), 1,
        {{key<EnumMemberId>("Hard"), "硬阈值二值化"}, {key<EnumMemberId>("Mean"), "均值二值化"},
         {key<EnumMemberId>("Gaussian"), "高斯二值化"}, {key<EnumMemberId>("Sauvola"), "Sauvola二值化"},
         {key<EnumMemberId>("Auto"), "自动"}, {key<EnumMemberId>("Legacy"), "旧版单阈值"}}));
    return type;
}

bool is_legacy_threshold(const Node& node) noexcept
{
    const auto* tool = std::get_if<ToolConfiguration>(&node.configuration);
    return tool && (tool->config_version == 1 || tool->config_version == 2) && tool->type.text() == tool_id;
}

bool supports_current_threshold(std::span<const ToolDescriptor> tools)
{
    return std::ranges::any_of(tools, [](const ToolDescriptor& tool) {
        return tool.id.text() == tool_id && tool.config_version == threshold_config_version;
    });
}

bool uses_image_roi(const Node& node)
{
    const auto* tool = std::get_if<ToolConfiguration>(&node.configuration);
    if (!tool) { return false; }
    const bool threshold = tool->type.text() == tool_id && tool->config_version == threshold_config_version;
    const bool blob = tool->type.text() == "visionpro.locate.blob_analysis" && tool->config_version == 1;
    if (!threshold && !blob) { return false; }
    const auto choice = [&](std::string_view id) -> std::string_view {
        const auto found = std::ranges::find(node.bindings, BindingTarget{key<ParameterId>(id)}, &Binding::target);
        if (found == node.bindings.end() || found->sources.size() != 1) { return {}; }
        const auto* value = std::get_if<ConfigValue>(&found->sources.front());
        return value && value->as_enum() ? value->as_enum()->text() : std::string_view{};
    };
    return choice("method") != "Legacy" && choice("roi_mode") == "Image";
}

namespace {
Result<std::monostate> project_image_roi(Node& node)
{
    if (!uses_image_roi(node)) { return std::monostate{}; }
    const auto roi = std::ranges::find(node.bindings, BindingTarget{key<ParameterId>("roi")}, &Binding::target);
    bool uses_mask_file = false;
    if (roi != node.bindings.end()) {
        const auto* value = roi->sources.size() == 1 ? std::get_if<ConfigValue>(&roi->sources.front()) : nullptr;
        if (value && value->type().kind() == TypeKind::Optional) { value = value->optional_value(); }
        if (value && !value->as_region2d()) {
            DiagnosticLocation where;
            where.node = node.id;
            where.parameter = key<ParameterId>("roi");
            return Diagnostic{ErrorCode::TypeMismatch, Severity::Error, std::move(where),
                "Image ROI shielding requires local Region2D geometry."};
        }
        if (value) {
            auto local = *value->as_region2d();
            local.source = RegionPrimitive{local.coordinate_frame, local.unit, FullImageRegion{}};
            uses_mask_file = std::ranges::any_of(local.exclusions, [](const RegionSource& source) {
                const auto* primitive = std::get_if<RegionPrimitive>(&source);
                return primitive && std::holds_alternative<MaskConfig>(primitive->geometry);
            });
            auto checked = ConfigValue::region2d(std::move(local));
            if (auto* failure = std::get_if<Diagnostic>(&checked)) { return std::move(*failure); }
            *roi = Binding{roi->target, {ConfigValue::some(std::get<ConfigValue>(std::move(checked)))}};
        } else {
            // A subscribed geometric primary is inactive. A shield subscription has its own input.
            node.bindings.erase(roi);
        }
    }
    // A shield string can itself carry a file-mask exclusion.
    const auto shields = std::ranges::find(node.bindings, BindingTarget{key<InputId>("shield_source")}, &Binding::target);
    if (shields != node.bindings.end()) {
        for (const auto& source : shields->sources) {
            const auto* value = std::get_if<ConfigValue>(&source);
            if (!value || !value->as_string() || !value->as_string()->empty()) { uses_mask_file = true; }
        }
    }
    if (!uses_mask_file) {
        std::erase_if(node.resources, [](const NodeResourceBinding& binding) { return binding.slot.text() == "mask"; });
    }
    return std::monostate{};
}

std::optional<Diagnostic> incompatible_binding(const Node& node)
{
    const auto& tool = std::get<ToolConfiguration>(node.configuration);
    for (const auto& binding : node.bindings) {
        DiagnosticLocation where;
        if (const auto* input = std::get_if<InputId>(&binding.target)) {
            if (input->text() == "image" || (tool.config_version == 2 && input->text() == "shield_source")) { continue; }
            where.input = *input;
        } else {
            const auto& parameter = std::get<ParameterId>(binding.target);
            if (tool.config_version == 2 && parameter.text() != "sauvola_width" && parameter.text() != "sauvola_height"
                && parameter.text() != "roi_mode" && parameter.text() != "output_mask") { continue; }
            if (parameter.text() == "threshold" || parameter.text() == "mode" || parameter.text() == "roi") { continue; }
            where.parameter = parameter;
        }
        where.node = node.id;
        where.tool = tool.type;
        return Diagnostic{ErrorCode::UnsupportedSolutionContent, Severity::Error, std::move(where),
            "The legacy threshold node contains a binding target outside its original schema."};
    }
    return {};
}

void upgrade(Node& node)
{
    auto& tool = std::get<ToolConfiguration>(node.configuration);
    if (tool.config_version == 1) {
        static const auto method = key<ParameterId>("method");
        static const auto legacy = std::get<ConfigValue>(ConfigValue::enumeration(threshold_method_type(), key<EnumMemberId>("Legacy")));
        node.bindings.push_back({method, {legacy}});
    } else {
        // v2 shared the mean window with Sauvola, including live subscriptions.
        for (const auto& [old_name, new_name] : {std::pair{"kernel_width", "sauvola_width"},
                std::pair{"kernel_height", "sauvola_height"}}) {
            const auto old = std::ranges::find(node.bindings, BindingTarget{key<ParameterId>(old_name)}, &Binding::target);
            if (old != node.bindings.end()) {
                auto copy = *old;
                copy.target = key<ParameterId>(new_name);
                node.bindings.push_back(std::move(copy));
            }
        }
    }
    tool.config_version = threshold_config_version;
}
} // namespace

Result<std::monostate> project_image_rois(Solution& solution)
{
    for (auto& workflow : solution.workflows) {
        for (auto& node : workflow.nodes) {
            auto projected = project_image_roi(node);
            if (auto* failure = std::get_if<Diagnostic>(&projected)) { return std::move(*failure); }
        }
    }
    return std::monostate{};
}

Result<std::monostate> migrate_threshold(Node& node)
{
    if (is_legacy_threshold(node)) {
        if (auto failure = incompatible_binding(node)) { return std::move(*failure); }
        upgrade(node);
    }
    return std::monostate{};
}

Result<std::monostate> migrate_thresholds(Solution& solution)
{
    std::vector<Node*> legacy;
    for (auto& flow : solution.workflows) {
        for (auto& node : flow.nodes) {
            if (!is_legacy_threshold(node)) { continue; }
            if (auto failure = incompatible_binding(node)) {
                failure->location.solution = solution.id;
                failure->location.workflow = flow.id;
                return std::move(*failure);
            }
            legacy.push_back(&node);
        }
    }
    for (auto* node : legacy) { upgrade(*node); }
    return std::monostate{};
}

} // namespace visionpro::workflow
