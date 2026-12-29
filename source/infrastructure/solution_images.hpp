#pragma once

#include "package_assets.hpp"
#include <visionpro/workflow/model.hpp>
#include <set>

namespace visionpro::infrastructure::detail {

[[nodiscard]] bool sequence_in_use(const workflow::Solution& solution, const core::ResourceId& id);
void prepare_image_imports(workflow::Solution& model);
[[nodiscard]] workflow::Solution persisted_image_sources(workflow::Solution model);
[[nodiscard]] std::set<core::ResourceId> embedded_image_resources(const workflow::Solution& model);
// Stages immutable copies in the destination. The caller commits assets only after its manifest is published.
[[nodiscard]] core::Result<std::monostate> stage_image_resource(core::ResourceDefinition& resource,
    const ResourcePaths& from, const std::filesystem::path& destination, PackageAssets& transaction, bool relocate);

// Validate the existing package before copying new members. The editor commits the
// staged files only after its undoable command has accepted the complete sequence.
[[nodiscard]] core::Result<core::ImageSequenceResource> stage_image_append(core::ResourceDefinition current,
    std::vector<core::ResourcePath> additions, const ResourcePaths& from, PackageAssets& transaction);

} // namespace visionpro::infrastructure::detail
