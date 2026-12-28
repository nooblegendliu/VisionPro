#include <visionpro/workflow/named_send.hpp>
#include <visionpro/workflow/snapshot.hpp>
#include <visionpro/workflow/threshold_migration.hpp>
#include <visionpro/workflow/image_output_migration.hpp>
#include "image_roi.hpp"

#include <algorithm>
#include <atomic>
#include <set>

namespace visionpro::workflow {

struct ConfigSnapshot::Storage {
    Solution solution;
    std::vector<core::ToolDescriptor> tools;
    SnapshotIdentity identity;
    std::map<core::NodeId, core::ToolDescriptor> specializations;
    mutable std::map<core::WorkflowId, std::atomic<std::uint64_t>> admission;
};

core::Result<ConfigSnapshot> ConfigSnapshot::capture(const Solution& solution,
    std::span<const core::ToolDescriptor> tools, SnapshotIdentity identity)
{
    if (const auto checked = validate_global_invariants(solution);
        const auto* failure = std::get_if<core::Diagnostic>(&checked)) { return *failure; }
    std::set<core::ToolTypeId> types;
    for (const auto& tool : tools) {
        if (!types.insert(tool.id).second) {
            core::Diagnostic result{core::ErrorCode::InvalidSnapshot, core::Severity::Error, {},
                "Snapshot tool metadata contains duplicate type identities."};
            result.location.solution = solution.id;
            result.location.tool = tool.id;
            return result;
        }
        if (const auto checked = core::validate_descriptor(tool);
            const auto* failure = std::get_if<core::Diagnostic>(&checked)) { return *failure; }
    }
    // Copy mutable containers even for rvalue arguments. Shared ConfigValue nodes
    // already enforce read-only ownership, so their payloads need no further copy.
    Storage storage{solution, std::vector<core::ToolDescriptor>(tools.begin(), tools.end()), identity, {}, {}};
    if (!storage.solution.frame_grabber_cameras.empty()) {
        // Preserve legacy implicit numbers before removing editor-only rows.
        const auto ids = camera_id_catalog(solution);
        if (const auto* d = std::get_if<core::Diagnostic>(&ids)) return *d;
        const auto& catalog = std::get<CameraIdCatalog>(ids);
        for (auto& r : storage.solution.resources) {
            if (auto it = catalog.find(r.id); it != catalog.end()) r.camera_id = it->second;
        }
        storage.solution.frame_grabber_cameras.clear();
    }
    if (supports_current_image_output(tools)) {
        auto upgraded = migrate_image_outputs(storage.solution);
        if (auto* failure = std::get_if<core::Diagnostic>(&upgraded)) { return std::move(*failure); }
    }
    if (supports_current_threshold(tools)) {
        auto converted = migrate_thresholds(storage.solution);
        if (auto* failure = std::get_if<core::Diagnostic>(&converted)) { return std::move(*failure); }
    }
    auto sends = project_named_sends(storage.solution);
    if (auto* e = std::get_if<core::Diagnostic>(&sends)) return *e;
    auto projected = detail::project_image_rois(storage.solution, tools);
    if (auto* failure = std::get_if<core::Diagnostic>(&projected)) { return std::move(*failure); }
    for (const auto& flow : storage.solution.workflows) {
        storage.admission.try_emplace(flow.id, flow.enabled ? 1u : 0u);
        for (const auto& node : flow.nodes) {
            const auto* config = std::get_if<ToolConfiguration>(&node.configuration);
            if (!config) { continue; }
            auto tool = std::ranges::find(tools, config->type, &core::ToolDescriptor::id);
            if (tool != tools.end() && tool->specialize) {
                storage.specializations.emplace(node.id, specialize_tool(*tool, node));
            }
        }
    }
    return ConfigSnapshot{std::make_shared<const Storage>(std::move(storage))};
}

const SnapshotIdentity& ConfigSnapshot::identity() const noexcept { return storage_->identity; }
const Solution& ConfigSnapshot::solution() const noexcept { return storage_->solution; }
std::uint64_t ConfigSnapshot::workflow_generation(core::WorkflowId workflow) const noexcept
{
    const auto found = storage_->admission.find(workflow);
    return found == storage_->admission.end() ? 0 : found->second.load();
}
bool ConfigSnapshot::workflow_enabled(core::WorkflowId workflow) const noexcept
{ return (workflow_generation(workflow) & 1u) != 0; }

void ConfigSnapshot::change_admission(core::WorkflowId workflow, bool enabled) const
{
    // Serialized with engine admission. Readers never edit the configuration.
    if (workflow_enabled(workflow) != enabled) { ++storage_->admission.at(workflow); }
}
std::span<const core::ToolDescriptor> ConfigSnapshot::tools() const noexcept { return storage_->tools; }
const core::ToolDescriptor* ConfigSnapshot::find_tool(const core::ToolTypeId& type) const noexcept
{
    const auto found = std::ranges::find(storage_->tools, type, &core::ToolDescriptor::id);
    return found == storage_->tools.end() ? nullptr : &*found;
}

const core::ToolDescriptor* ConfigSnapshot::find_tool(const Node& node) const noexcept
{
    if (const auto found = storage_->specializations.find(node.id); found != storage_->specializations.end()) {
        return &found->second;
    }
    const auto* config = std::get_if<ToolConfiguration>(&node.configuration);
    return config ? find_tool(config->type) : nullptr;
}

} // namespace visionpro::workflow
