#pragma once

#include <visionpro/core/resource_reference.hpp>
#include <visionpro/core/value.hpp>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <variant>
#include <vector>

namespace visionpro::core {

struct ResourceRequirement {
    SchemaId slot;
    ResourceKind kind;
    bool required{true};
    // Exclusive slots conflict with readers and writers of the same ResourceId.
    // Device slots always require exclusive access through physical exit.
    bool exclusive{false};
};

enum class PathBase { SolutionDirectory, NamedRoot, Absolute };
struct ResourcePath {
    PathBase base;
    std::string path; // UTF-8; no process working-directory interpretation.
    std::optional<SchemaId> named_root;
    bool operator==(const ResourcePath&) const = default;
};
enum class ResourceReadPolicy { SnapshotLocked, PerInvocation };
struct ManagedResource {
    ResourcePath path;
    std::uint64_t revision;
    std::string sha256;
    bool operator==(const ManagedResource&) const = default;
};
struct ExternalFileResource {
    ResourcePath path;
    ResourceReadPolicy read_policy;
    std::optional<std::string> expected_sha256;
    std::optional<std::uint64_t> revision;
    bool operator==(const ExternalFileResource&) const = default;
};
struct DirectorySelection { ResourcePath directory; std::string filename_pattern; bool operator==(const DirectorySelection&) const = default; };
enum class SequenceSort { NameAscending, NameDescending, ExplicitOrder };
enum class SequenceAdvance { PerInvocation, ExplicitCommand };
enum class SequenceRepeat { Stop, Loop };
enum class SequenceMissing { Fail, Skip };
enum class SequenceTrigger { Manual, External };
struct ImageSequenceResource {
    std::variant<DirectorySelection, std::vector<ResourcePath>> selection;
    SequenceSort sort;
    SequenceAdvance advance;
    SequenceRepeat repeat;
    SequenceMissing missing;
    SequenceTrigger trigger;
    std::size_t initial_index;
    std::vector<std::string> embedded_sha256{}; // One immutable package digest per explicit member, in list order.
    bool operator==(const ImageSequenceResource&) const = default;
    // The current cursor belongs to runtime state, not this definition.
};
struct DeviceResource { SchemaId adapter; ConfigValue configuration; bool operator==(const DeviceResource&) const = default; };
enum class OutputNaming { FixedName, SequenceNumber, CorrelationKey };
enum class OutputOverwrite { Fail, Replace, UniqueSuffix };
struct OutputPathResource {
    ResourcePath directory;
    // Persisted for compatibility. The image output tool uses its own naming and format settings.
    OutputNaming naming;
    std::string stem;
    std::string extension;
    OutputOverwrite overwrite;
    std::uint64_t capacity_bytes;
    bool operator==(const OutputPathResource&) const = default;
};
using ResourceLocation = std::variant<ManagedResource, ExternalFileResource,
    ImageSequenceResource, DeviceResource, OutputPathResource>;
// Stable solution-local number displayed to operators and emitted on byte channels.
// ResourceId remains the identity used by all internal bindings.
using CameraId = std::uint32_t;
struct ResourceDefinition {
    ResourceId id;
    std::string name;
    ResourceKind kind;
    ResourceLocation location;
    std::optional<CameraId> camera_id{};
};

[[nodiscard]] Result<std::monostate> validate_resource_path(const ResourcePath& path, bool confined = false);
[[nodiscard]] Result<std::monostate> validate_resource_requirement(const ResourceRequirement& requirement);
[[nodiscard]] Result<std::monostate> validate_resource_definition(const ResourceDefinition& definition);
[[nodiscard]] Result<std::monostate> validate_resource_catalog(std::span<const ResourceDefinition> definitions);
[[nodiscard]] Result<std::monostate> validate_resource_reference(
    const ResourceReference& reference, std::span<const ResourceDefinition> definitions);

} // namespace visionpro::core
