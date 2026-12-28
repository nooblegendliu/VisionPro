#pragma once
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace visionpro::infrastructure {
enum class CameraConnectionMethod { Enumerate, Ip, GenTL };
enum class CameraAccessRole { Exclusive, MulticastControl, MulticastMonitor };
enum class BayerQuality { Quick, Balance, Optimal, OptimalPlus };
enum class CameraCategory { Area, Smart, Line };
enum class CameraLineMode { Input, Strobe };
enum class CameraOutputSource { Off, SoftwareTrigger };
enum class CameraLightMode { Strobe, Constant };
struct CameraLineSettings {
    std::string id;
    std::optional<CameraLineMode> mode{};
    std::optional<CameraOutputSource> source{};
    std::optional<bool> inverted{};
    bool operator==(const CameraLineSettings&) const = default;
};
struct CameraLightSettings {
    std::optional<bool> enabled{};
    std::optional<CameraLightMode> mode{};
    std::optional<double> delay_us{}, duration_us{}, advance_us{};
    bool operator==(const CameraLightSettings&) const = default;
};
struct CameraDeviceControls {
    std::vector<CameraLineSettings> lines;
    std::optional<bool> active_high{};
    std::optional<std::string> active_line{};
    CameraLightSettings light{};
    bool operator==(const CameraDeviceControls&) const = default;
};
struct CameraLocator {
    CameraConnectionMethod method{};
    std::string local_ip, camera_ip, cti_path, interface_id, device_id;
    CameraAccessRole role{};
    std::string multicast_ip;
    unsigned multicast_port{};
    bool operator==(const CameraLocator&) const = default;
};
struct CameraFavoriteGroup {
    std::string name;
    std::vector<std::string> features;
    bool operator==(const CameraFavoriteGroup&) const = default;
};
using CameraFeatureValue = std::variant<bool,double,std::string>;
struct CameraFeatureSetting {
    std::string key;
    CameraFeatureValue value;
    bool operator==(const CameraFeatureSetting&) const = default;
};
struct CameraFeature {
    std::string key, label, unit;
    CameraFeatureValue current;
    bool writable{};
    std::optional<double> minimum{}, maximum{};
    std::vector<std::string> choices{};
    bool integral{};
    double increment{};
    std::string category{};
    bool readable{true};
    bool operator==(const CameraFeature&) const = default;
};
struct CameraProfile {
    CameraLocator locator;
    BayerQuality bayer{BayerQuality::Balance};
    unsigned buffer_capacity{}, load_wait_ms{};
    std::vector<CameraFavoriteGroup> favorites;
    std::vector<CameraFeatureSetting> settings;
    CameraCategory category{CameraCategory::Area};
    CameraDeviceControls controls{};
    bool operator==(const CameraProfile&) const = default;
};
}
