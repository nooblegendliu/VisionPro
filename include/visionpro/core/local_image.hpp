#pragma once

#include <visionpro/core/id.hpp>

#include <cstddef>
#include <optional>

namespace visionpro::core {

// Captured by the host, compared before and after decoding. Never serialized.
struct LocalImageVersion {
    std::uint64_t size;
    std::int64_t written;
    std::int64_t changed;
    bool operator==(const LocalImageVersion&) const = default;
};

// A sequence index identifies an occurrence, even for two identical paths.
// A subscribed directory has no resource and uses the absolute member path.
struct LocalImagePick {
    WorkflowId workflow;
    NodeId node;
    std::optional<ResourceId> resource;
    std::size_t index;
    std::string path;
    bool debug;
    std::uint64_t generation{};
    std::uint64_t serial{};
    std::optional<LocalImageVersion> version{};
};

} // namespace visionpro::core
