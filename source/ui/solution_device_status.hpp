#pragma once

#include <QString>

namespace visionpro::infrastructure { struct DeviceStatus; }

namespace visionpro::ui {
[[nodiscard]] QString device_state(const infrastructure::DeviceStatus& state);
}
