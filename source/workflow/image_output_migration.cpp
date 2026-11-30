#include <visionpro/workflow/image_output_migration.hpp>

#include <algorithm>

namespace visionpro::workflow {
namespace {
using namespace core;

std::optional<Diagnostic> migration_error(const Node& node)
{
    const auto& config = std::get<ToolConfiguration>(node.configuration);
    DiagnosticLocation where;
    where.node = node.id;
    where.tool = config.type;
    if (config.config_version != 1) {
        return Diagnostic{ErrorCode::IncompatibleSchemaVersion, Severity::Error, where,
            "Unsupported image output configuration version " + std::to_string(config.config_version) + "."};
    }
    for (const auto& binding : node.bindings) {
        const auto* port = std::get_if<InputId>(&binding.target);
        if (port && port->text().starts_with("blob_")) {
            where.input = *port;
            return Diagnostic{ErrorCode::UnsupportedSolutionContent, Severity::Error, where,
                "Blob analysis layers require image output configuration v2."};
        }
    }
    return {};
}
} // namespace

bool supports_current_image_output(std::span<const core::ToolDescriptor> tools)
{
    return std::ranges::any_of(tools, [](const auto& tool) {
        return tool.id.text() == image_output_id && tool.config_version == image_output_config_version;
    });
}

bool needs_image_output_migration(const Node& node)
{
    const auto* tool = std::get_if<ToolConfiguration>(&node.configuration);
    return tool && tool->type.text() == image_output_id && tool->config_version != image_output_config_version;
}

core::Result<std::monostate> migrate_image_output(Node& node)
{
    if (needs_image_output_migration(node)) {
        if (auto error = migration_error(node)) { return std::move(*error); }
        std::get<ToolConfiguration>(node.configuration).config_version = image_output_config_version;
    }
    return std::monostate{};
}

core::Result<std::monostate> migrate_image_outputs(Solution& solution)
{
    std::vector<ToolConfiguration*> upgrades;
    for (auto& flow : solution.workflows) {
        for (auto& node : flow.nodes) {
            if (!needs_image_output_migration(node)) { continue; }
            if (auto error = migration_error(node)) {
                error->location.solution = solution.id;
                error->location.workflow = flow.id;
                return std::move(*error);
            }
            upgrades.push_back(&std::get<ToolConfiguration>(node.configuration));
        }
    }
    // v2 only adds four default-empty optional inputs. All v1 bindings and styles retain their meaning.
    for (auto* config : upgrades) { config->config_version = image_output_config_version; }
    return std::monostate{};
}
} // namespace visionpro::workflow
