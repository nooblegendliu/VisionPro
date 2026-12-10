#pragma once
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace visionpro::infrastructure {
enum class CameraConnectionMethod { Enumerate, Ip, GenTL };
enum class CameraAccessRole { Exclusive, MulticastControl, MulticastMonitor };
enum class BayerQuality { Quick, Balance, Optimal, OptimalPlus };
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
    bool operator==(const CameraFeature&) const = default;
};
struct CameraProfile {
    CameraLocator locator;
    BayerQuality bayer{BayerQuality::Balance};
    unsigned buffer_capacity{}, load_wait_ms{};
    std::vector<CameraFavoriteGroup> favorites;
    std::vector<CameraFeatureSetting> settings;
    bool operator==(const CameraProfile&) const = default;
};
}
