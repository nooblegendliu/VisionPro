#pragma once

#include <visionpro/workflow/model.hpp>

namespace visionpro::infrastructure {

struct DeviceMigrationItem {
    std::optional<core::ResourceId> device;
    std::string source;
    std::string detail;
};
struct DeviceMigrationReport {
    std::vector<DeviceMigrationItem> applied;
    std::vector<DeviceMigrationItem> conflicts;
};

[[nodiscard]] bool has_solution_devices(const workflow::Solution&);
using LegacyCameraNumbers = std::map<core::CommunicationSignalId, core::CameraId>;
[[nodiscard]] core::Result<std::monostate> migrate_camera_ids(workflow::Solution& draft,
    const LegacyCameraNumbers& legacy = {}, bool require_explicit = false);
void migrate_plc_read_order(core::ResourceDefinition&, DeviceMigrationReport&);
void review_device_settings(const workflow::Solution&, DeviceMigrationReport&);
[[nodiscard]] core::Result<std::monostate> validate_device_design(const workflow::Solution&);

// Operate on an editable copy only. Neither function opens a device, publishes a
// snapshot or writes a solution file. Conflicting definitions keep their values.
void migrate_camera_devices(workflow::Solution& draft, DeviceMigrationReport& report);
void migrate_plc_devices(workflow::Solution& draft, DeviceMigrationReport& report);
void migrate_device_sends(workflow::Solution&,DeviceMigrationReport&);

} // namespace visionpro::infrastructure
