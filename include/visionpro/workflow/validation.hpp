#pragma once

#include <visionpro/workflow/model.hpp>
#include <set>

namespace visionpro::workflow {

struct DataDependency {
    core::NodeId producer;
    core::NodeId consumer;
    BindingTarget target;
    std::size_t source_index;
    bool inherited_region{false};
    std::optional<std::size_t> selector_step{};
};
struct ScopeDependencies {
    core::WorkflowId workflow;
    std::optional<core::NodeId> group;
    std::vector<core::NodeId> reachable;
    std::vector<ControlLink> control_links;
    std::vector<DataDependency> data;
};
// Detached, derived IDs only. This is not a schedule or proof of runtime availability.
struct ValidationIndex { std::vector<ScopeDependencies> scopes; };

// The primary ROI, local exclusions and shield input share one mask slot.
// Unresolved sources may still consume an existing binding at invocation time.
struct RegionMaskUsage {
    std::optional<core::ResourceReference> resource;
    bool unresolved{};
};
[[nodiscard]] core::Result<RegionMaskUsage> region_mask_usage(const Node& node, const core::ToolDescriptor& tool);

// Producer candidates for an editable target, including branches and public Group outputs.
// Unrelated incomplete targets in the draft are allowed.
[[nodiscard]] std::set<core::NodeId> binding_producers(const Solution& solution, const Workflow& flow,
    core::NodeId consumer, std::span<const core::ToolDescriptor> tools, const AvailabilityPolicy& availability = {});
[[nodiscard]] core::Result<std::monostate> validate_edited_binding(const Solution& solution, const Workflow& flow,
    const Node& consumer, const BindingTarget& target, std::span<const core::ToolDescriptor> tools);

// A camera entry owns its device while delivering frames. Reachable active device
// slots cannot acquire that same camera during the triggered run.
[[nodiscard]] core::Result<std::monostate> validate_camera_trigger_ownership(const Solution& solution,
    const Workflow& workflow, std::span<const core::ToolDescriptor> tools);

// Checks all configured nodes, including disconnected drafts. Reachability comes
// only from each scope's explicit entries; bindings never activate producers.
// Nonempty support enables backend Schema/capability checks. Empty support means
// metadata-only validation, not a claim that an execution backend supports it.
[[nodiscard]] core::Result<ValidationIndex> validate_solution(const Solution& solution,
    std::span<const core::ToolDescriptor> tools,
    std::span<const core::SchemaSupport> support = {});

// Fatal catalog/identity errors use the diagnostic branch. Local issues remain
// editable; the report includes the first issue per workflow and any layout issue.
[[nodiscard]] core::Result<std::vector<core::Diagnostic>> diagnose_solution(const Solution& solution,
    std::span<const core::ToolDescriptor> tools);

// Checks registered and public port/type definitions without requiring every
// caller to have wired its inputs. Used when inserting an editable instance.
[[nodiscard]] core::Result<std::monostate> validate_public_catalog(const Solution& solution,
    std::span<const core::ToolDescriptor> tools);

// Stable public system-result projection, shared with the resolver.
// Elapsed is an Int64 count of nanoseconds. Diagnostics is List<Record>.
[[nodiscard]] core::Result<core::DataType> system_field_type(SystemField field);
[[nodiscard]] core::Result<core::DataType> selected_output_type(const core::DataType& type, const FixedSelector& selector);

} // namespace visionpro::workflow
