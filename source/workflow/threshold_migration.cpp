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

namespace {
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
