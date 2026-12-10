#pragma once

#include "json_codec.hpp"
#include <visionpro/workflow/communication_signal.hpp>

namespace visionpro::infrastructure::detail {
[[nodiscard]] Json encode_communication_signal(const workflow::CommunicationSignalRule& rule);
[[nodiscard]] workflow::CommunicationSignalRule decode_communication_signal(const Reader& input);
}
