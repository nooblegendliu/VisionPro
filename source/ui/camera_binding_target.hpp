#pragma once

#include <visionpro/core/id.hpp>
#include <visionpro/core/schema_id.hpp>
#include <optional>

namespace visionpro::ui {

// A request from the image source belongs to one slot, even if the selection changes.
struct CameraBindingTarget {
    core::WorkflowId workflow;
    core::NodeId node;
    core::SchemaId slot;
    std::optional<core::ResourceId> original;
};

} // namespace visionpro::ui
