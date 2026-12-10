#pragma once

#include <visionpro/core/result.hpp>

#include <string>
#include <filesystem>
#include <vector>

namespace visionpro::infrastructure {

struct MvsCameraInfo {
    std::string serial;
    std::string model;
    std::string firmware;
    std::string transport;
    std::string interface_id{}, device_id{};
};
struct MvsCameraInventory {
    std::string sdk_version;
    std::vector<MvsCameraInfo> devices;
    std::vector<std::string> interfaces{};
};

// Enumerates the supported transports without opening or reconfiguring a camera.
[[nodiscard]] core::Result<MvsCameraInventory> query_mvs_cameras();
[[nodiscard]] core::Result<std::string> resolve_gentl_producer(const std::string& cti_path,
    const std::filesystem::path& solution_directory);
[[nodiscard]] core::Result<MvsCameraInventory> query_gentl_cameras(const std::string& cti_path,
    const std::filesystem::path& solution_directory = {});

} // namespace visionpro::infrastructure
