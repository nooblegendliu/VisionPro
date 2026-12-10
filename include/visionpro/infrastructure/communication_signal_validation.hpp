#pragma once

#include <visionpro/workflow/model.hpp>

namespace visionpro::infrastructure {

// Does not open a device. The rule may be an unsaved draft, replacing the one with the same ID.
[[nodiscard]] core::Result<std::monostate> validate_communication_signal(const workflow::Solution& solution,
    const workflow::CommunicationSignalRule& rule);

}
