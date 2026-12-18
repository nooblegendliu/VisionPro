#pragma once

#include <visionpro/core/tool_registry.hpp>
#include <visionpro/infrastructure/file_resources.hpp>
#include <visionpro/workflow/model.hpp>

namespace visionpro::app {

[[nodiscard]] core::Result<core::ImageHandle> read_preview_image(const std::filesystem::path& absolute_file,
    const core::CoordinateSystemId& frame, bool grayscale);
[[nodiscard]] core::Result<core::ImageHandle> read_preview_resource(const workflow::Solution& solution,
    const core::ResourceReference& reference, const core::CoordinateSystemId& frame, bool grayscale,
    const std::optional<std::filesystem::path>& solution_directory,
    std::span<const infrastructure::NamedResourceRoot> roots = {});

struct RoiPreview {
    core::RasterMask mask;
    std::optional<core::RegionDefinition> effective_region;
    std::size_t member_count;
    std::optional<core::Diagnostic> outline_issue;
};

// Resolve declared region projections along a shared, aligned file-image chain.
// A detected feature requires the raw port value matched to this image and call.
[[nodiscard]] core::Result<RoiPreview> preview_roi(const core::ImageHandle& image, const workflow::Solution& solution,
    const core::WorkflowId& workflow, const core::ToolRegistry& registry, const core::NodeId& node, const core::ToolValueTarget& target,
    const core::RegionDefinition& region, const std::optional<std::filesystem::path>& solution_directory,
    std::span<const infrastructure::NamedResourceRoot> roots = {}, std::optional<core::DataValue> inherited_output = {});

} // namespace visionpro::app
