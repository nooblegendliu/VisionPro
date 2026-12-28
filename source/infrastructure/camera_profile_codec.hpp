#pragma once
#include <visionpro/infrastructure/camera_profile.hpp>
#include <visionpro/core/value.hpp>
namespace visionpro::infrastructure {
const core::DataType& camera_profile_type(bool controls);
core::Result<core::ConfigValue> encode_camera_profile(const CameraProfile&);
core::Result<CameraProfile> decode_camera_profile(const core::ConfigValue&);
std::optional<unsigned> camera_ip_number(std::string_view);
std::vector<CameraFeature> simulated_camera_features();
}
