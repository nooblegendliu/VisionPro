#pragma once

#include <visionpro/workflow/tool_execution.hpp>

#include <cstddef>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <vector>

namespace visionpro::infrastructure {

class ImageArchivePool;
class SolutionDevices;

struct NamedResourceRoot {
    core::SchemaId id;
    std::filesystem::path directory;
};

class FileResourceLease final : public core::ResourceLease {
public:
    // A provenance path. Consumers use the owned bytes for this invocation.
    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }
    [[nodiscard]] std::span<const std::byte> bytes() const noexcept { return *bytes_; }
private:
    friend class FileResourceProvider;
    struct FilePin;
    FileResourceLease(core::ResourceReference reference, std::filesystem::path path,
        std::shared_ptr<const std::vector<std::byte>> bytes, bool managed);
    std::filesystem::path path_;
    std::shared_ptr<const std::vector<std::byte>> bytes_;
    std::shared_ptr<const FilePin> pin_;
};

class FileSequenceLease final : public core::ResourceLease {
public:
    FileSequenceLease(core::ResourceReference reference, std::vector<std::filesystem::path> files, std::size_t initial,
        std::vector<std::string> digests)
        : ResourceLease(std::move(reference)), files_(std::move(files)), initial_(initial), digests_(std::move(digests)) {}
    [[nodiscard]] std::span<const std::filesystem::path> files() const noexcept { return files_; }
    [[nodiscard]] std::size_t initial_index() const noexcept { return initial_; }
    // Selection, initial index and aliases refer to the configured list, even after skipping files.
    [[nodiscard]] std::size_t configured_count() const noexcept { return configured_count_; }
    [[nodiscard]] std::size_t configured_index(std::size_t index) const {
        return positions_.empty() ? index : positions_.at(index);
    }
    [[nodiscard]] std::optional<std::string_view> digest(std::size_t index) const {
        return digests_.empty() ? std::nullopt : std::optional<std::string_view>{digests_.at(index)};
    }
private:
    friend class FileResourceProvider;
    std::vector<std::filesystem::path> files_;
    std::size_t initial_;
    std::vector<std::string> digests_;
    std::size_t configured_count_{files_.size()};
    std::vector<std::size_t> positions_;
};

// Resolve an explicitly bound directory using the same wildcard and ordering as catalog sequences.
[[nodiscard]] core::Result<std::vector<std::filesystem::path>> image_directory_files(const std::filesystem::path& directory);
[[nodiscard]] std::optional<core::LocalImageVersion> local_image_version(const std::filesystem::path& file);

class FileResourceProvider final : public workflow::InvocationResourceProvider {
public:
    // Lock fixed file contents and record per-resource dependency failures.
    // Supplied directories must be absolute. An unsaved draft can resolve
    // absolute and named-root resources without a solution directory.
    [[nodiscard]] static core::Result<std::shared_ptr<FileResourceProvider>> create(
        const workflow::Solution& solution, const std::optional<std::filesystem::path>& solution_directory,
        std::span<const NamedResourceRoot> roots = {}, std::shared_ptr<ImageArchivePool> archives = {},
        std::shared_ptr<SolutionDevices> devices = {}, bool editing_draft = false);
    [[nodiscard]] std::shared_ptr<FileResourceProvider> with_devices(std::shared_ptr<SolutionDevices> devices, std::stop_token lifetime = {}) const;
    [[nodiscard]] std::shared_ptr<workflow::WorkflowActivitySink> activity_sink() const noexcept override;
    [[nodiscard]] std::shared_ptr<SolutionDevices> device_manager() const { return devices_; }
    void activate_devices(const workflow::ConfigSnapshot& snapshot) override;
    void release_devices(core::SolutionSessionId session) override;
    // Read one catalog file with the same path, revision and content checks as execution.
    [[nodiscard]] static core::Result<std::shared_ptr<const FileResourceLease>> read_resource(
        const workflow::Solution& solution, const core::ResourceReference& reference,
        const std::optional<std::filesystem::path>& solution_directory,
        std::span<const NamedResourceRoot> roots = {});
    [[nodiscard]] std::span<const core::Diagnostic> diagnostics() const noexcept;
    [[nodiscard]] std::span<const core::ResourceKind> kinds() const noexcept override;
    [[nodiscard]] std::shared_ptr<core::ImageArchiveWriter> image_archive_writer() const override;
    [[nodiscard]] std::shared_ptr<core::ImageArchiveWriter> image_storage_writer() const override;
    [[nodiscard]] core::Result<std::monostate> flush_image_archive() const;
    [[nodiscard]] core::Result<std::monostate> preflight(const workflow::ExecutionPlan& plan) const override;
    [[nodiscard]] core::Result<std::monostate> validate_selected_value(
        const workflow::Solution& snapshot, const core::DataValue& value) const override;
    [[nodiscard]] core::Result<std::shared_ptr<const core::ResourceLease>> acquire(
        const core::ToolExecutionConfiguration& configuration, const core::ToolResourceBinding& binding) override;
private:
    friend class SolutionDocument;
    bool track_device_owner(workflow::detail::SessionDeviceReleases&) const override;
    struct Storage;
    FileResourceProvider(std::shared_ptr<const Storage> storage, std::shared_ptr<SolutionDevices> devices, std::stop_token lifetime = {});
    std::stop_token lifetime_;
    std::shared_ptr<const Storage> storage_;
    std::shared_ptr<SolutionDevices> devices_;
    bool notify_loaded_on_activation_{};
};

[[nodiscard]] core::Result<std::shared_ptr<const std::vector<std::byte>>> read_file_bytes(
    const std::filesystem::path& absolute_file, std::optional<std::string_view> digest = {});

} // namespace visionpro::infrastructure
