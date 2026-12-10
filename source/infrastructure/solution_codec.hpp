#pragma once

#include "json_codec.hpp"

#include <visionpro/workflow/model.hpp>

namespace visionpro::infrastructure::detail {

[[nodiscard]] Json encode_solution(const workflow::Solution& solution);
[[nodiscard]] workflow::Solution decode_solution(const Reader& reader);
[[nodiscard]] Json encode_communication_event(const workflow::CommunicationEventRule&);
[[nodiscard]] workflow::CommunicationEventRule decode_communication_event(const Reader&);
[[nodiscard]] Json encode_send_definition(const workflow::SendDefinition&);
[[nodiscard]] workflow::SendDefinition decode_send_definition(const Reader&);

} // namespace visionpro::infrastructure::detail
