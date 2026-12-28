#pragma once

#include "json_codec.hpp"
#include <visionpro/infrastructure/device_migration.hpp>

#include <visionpro/workflow/model.hpp>

#include <map>

namespace visionpro::infrastructure::detail {

using LegacyToolNodes = std::map<std::pair<core::WorkflowId, core::NodeId>, std::string>;

[[nodiscard]] Json encode_solution(const workflow::Solution& solution);
[[nodiscard]] workflow::Solution decode_solution(const Reader& reader, LegacyToolNodes* legacy_conditions = nullptr,
    LegacyCameraNumbers* deferred_camera_numbers = nullptr);
LegacyToolNodes migrate_integer_branches(workflow::Solution& solution, std::vector<core::Diagnostic>& notices);
[[nodiscard]] Json encode_communication_event(const workflow::CommunicationEventRule&);
[[nodiscard]] workflow::CommunicationEventRule decode_communication_event(const Reader&);
[[nodiscard]] Json encode_send_definition(const workflow::SendDefinition&);
[[nodiscard]] workflow::SendDefinition decode_send_definition(const Reader&);

} // namespace visionpro::infrastructure::detail
