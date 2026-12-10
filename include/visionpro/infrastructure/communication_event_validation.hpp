#pragma once

#include <visionpro/workflow/model.hpp>
#include <span>

namespace visionpro::infrastructure {

// Also verifies PLC addresses against this device's actual decoded address table; does no I/O.
[[nodiscard]] core::Result<std::monostate> validate_communication_event(const workflow::Solution& solution,
    const workflow::CommunicationEventRule& rule);

// A complete TCP body, after transport framing. Field order is the saved schema order.
[[nodiscard]] core::Result<std::vector<core::DataFieldValue>> parse_event_fields(
    const workflow::DelimitedEventText& parser, std::string_view body);

[[nodiscard]] core::Result<std::vector<core::DataFieldValue>> parse_plc_event_fields(
    const std::vector<workflow::EventColumn>& columns, std::span<const std::uint8_t> bytes);
[[nodiscard]] std::optional<std::string> unmatched_event_field(const std::vector<workflow::EventColumn>& columns,
    const std::vector<core::DataFieldValue>& values, bool match_any = false,
    std::span<const core::DataFieldValue> previous = {}, std::vector<std::optional<bool>>* comparisons = nullptr);
[[nodiscard]] core::Result<std::vector<core::DataFieldValue>> parse_event_message(
    const workflow::DelimitedEventText& parser, std::span<const std::uint8_t> bytes);
[[nodiscard]] core::Result<std::vector<std::uint8_t>> event_reply_bytes(const workflow::TcpEventReply& reply,
    const std::vector<core::DataFieldValue>& values);

} // namespace visionpro::infrastructure
