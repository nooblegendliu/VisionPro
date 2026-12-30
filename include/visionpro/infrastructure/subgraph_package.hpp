#pragma once

#include <visionpro/infrastructure/solution_file.hpp>

#include <memory>
#include <optional>
#include <utility>

namespace visionpro::infrastructure {

inline constexpr std::string_view subgraph_manifest_name = "subgraph.json";

struct SubgraphHostCapabilities {
    bool node_state{true};
    bool file_leases{true};
    bool shared_data{true};
};

enum class SubgraphKind { Workflow, Group };
struct SubgraphImportOptions {
    std::optional<SubgraphKind> expected_kind;
    bool defer_publication{};
};

namespace detail { class PackageAssets; }

struct SubgraphImport {
    SubgraphImport(workflow::Solution model, core::WorkflowId id, std::optional<core::NodeId> root = {})
        : solution(std::move(model)), workflow(id), group(root) {}

    workflow::Solution solution;
    core::WorkflowId workflow;
    std::optional<core::NodeId> group;

    // With deferred publication, call this after the host accepts the edit.
    // Dropping the last unconfirmed result rolls back only this import's files.
    void confirm_publication() noexcept;

private:
    friend core::Result<SubgraphImport> import_subgraph_package(const std::filesystem::path&,
        const workflow::Solution&, std::optional<core::WorkflowId>, std::optional<core::NodeId>,
        const core::ToolRegistry&, const SolutionDocument*, SubgraphHostCapabilities, SubgraphImportOptions);
    std::shared_ptr<detail::PackageAssets> pending_assets_;
};

// Exports the public definition. Parent control connections and input bindings
// belong to the calling host, including solution-level workflow links and port
// mappings. Importing never enrolls the copied workflow in a host graph.
// Regular files are copied into the package.
[[nodiscard]] core::Result<std::monostate> export_subgraph_package(const std::filesystem::path& directory,
    const workflow::Solution& draft, core::WorkflowId workflow, std::optional<core::NodeId> group,
    const core::ToolRegistry& registry, const SolutionDocument* source = nullptr);

// Returns a detached edit after all validation and file staging succeeds.
// File-backed imports require a host document for the destination asset base.
[[nodiscard]] core::Result<SubgraphImport> import_subgraph_package(const std::filesystem::path& directory,
    const workflow::Solution& draft, std::optional<core::WorkflowId> target_workflow,
    std::optional<core::NodeId> parent, const core::ToolRegistry& registry, const SolutionDocument* host = nullptr,
    SubgraphHostCapabilities capabilities = {}, SubgraphImportOptions options = {});

} // namespace visionpro::infrastructure
