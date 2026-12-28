#pragma once

#include <map>
#include <mutex>
#include <string>

namespace visionpro::infrastructure {
class CameraDevice;

namespace mvs_detail {
// A locator may be known before the serial. Keep both names reserved until
// CloseDevice and DestroyHandle have returned, including failed opens.
struct CameraClaim {
    std::string serial, local_ip, camera_ip, producer, interface_id, device_id;

    bool overlaps(const CameraClaim& other) const
    {
        return (!serial.empty() && serial == other.serial) ||
            (!camera_ip.empty() && camera_ip == other.camera_ip && local_ip == other.local_ip) ||
            (!producer.empty() && producer == other.producer && interface_id == other.interface_id && device_id == other.device_id);
    }
};

class CameraReservations {
public:
    bool reserve(const CameraDevice* owner, const CameraClaim& claim)
    {
        std::lock_guard lock(mutex_);
        for (const auto& [device, active] : claims_) {
            if (device != owner && active.overlaps(claim)) { return false; }
        }
        claims_.insert_or_assign(owner, claim);
        return true;
    }

    void release(const CameraDevice* owner)
    {
        std::lock_guard lock(mutex_);
        claims_.erase(owner);
    }

private:
    std::mutex mutex_;
    std::map<const CameraDevice*, CameraClaim> claims_;
};
} // namespace mvs_detail
} // namespace visionpro::infrastructure
