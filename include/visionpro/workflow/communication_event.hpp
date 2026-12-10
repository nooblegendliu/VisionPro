#pragma once

#include <visionpro/core/id.hpp>
#include <visionpro/core/schema_id.hpp>
#include <visionpro/core/value.hpp>

#include <cstdint>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace visionpro::workflow {

enum class EventColumnType { Text, Int64, Float64, Bytes };
enum class EventComparison { Equal, NotEqual, Rising, Falling, ChangedTo };
enum class EventInputFormat { Text, Bytes, HexText };
struct EventMatchOptions {
    EventInputFormat format{EventInputFormat::Text};
    std::optional<std::uint32_t> length{};
    bool match_any{};
    bool operator==(const EventMatchOptions&) const = default;
};
inline core::DataType event_column_type(EventColumnType type) {
    switch (type) {
    case EventColumnType::Text: return core::DataType::string();
    case EventColumnType::Int64: return core::DataType::integer();
    case EventColumnType::Float64: return core::DataType::real();
    case EventColumnType::Bytes: return core::DataType::binary();
    }
    return core::DataType::string();
}
struct EventIntegerBounds { std::int64_t min, max; bool operator==(const EventIntegerBounds&) const = default; };
struct EventRealBounds { double min, max; bool operator==(const EventRealBounds&) const = default; };
using EventCondition = std::variant<std::string, EventIntegerBounds, EventRealBounds>;
struct PlcByteSlice {
    std::uint32_t offset{}, size{};
    bool swap_bytes{}, reverse_words{};
    bool operator==(const PlcByteSlice&) const = default;
};
struct EventColumn {
    core::FieldId id;
    std::string name;
    EventColumnType type;
    std::optional<EventCondition> condition{};
    std::optional<PlcByteSlice> slice{};
    EventComparison comparison{EventComparison::Equal};
    bool operator==(const EventColumn&) const = default;
};
struct DelimitedEventText {
    std::string delimiter;
    std::vector<EventColumn> columns;
    EventMatchOptions options{};
    bool operator==(const DelimitedEventText&) const = default;
};
struct EventFieldMapping {
    core::FieldId field;
    core::InputId input;
    bool operator==(const EventFieldMapping&) const = default;
};
struct TcpFrameEvent {
    std::optional<std::vector<std::uint8_t>> equals{};
    std::optional<DelimitedEventText> parser{};
    // Uploaded strings and ordinary receive events share the underlying frame.
    enum class StringMatch { Exact, Contains, Any };
    std::optional<StringMatch> uploaded{};
    bool operator==(const TcpFrameEvent&) const = default;
};
struct PlcPollEvent {
    core::PlcAddressId address;
    std::optional<std::uint16_t> equals{};
    std::vector<EventColumn> columns{};
    EventMatchOptions options{EventInputFormat::Bytes};
    bool operator==(const PlcPollEvent&) const = default;
};
struct CommunicationEventTarget {
    core::WorkflowId workflow;
    std::optional<core::InputId> input{};
    std::vector<EventFieldMapping> fields{};
    std::optional<core::NodeId> node{};
    bool reset_state{};
    bool operator==(const CommunicationEventTarget&) const = default;
};
struct TcpEventReply {
    std::vector<std::uint8_t> bytes;
    std::optional<std::string> pattern{};
    bool operator==(const TcpEventReply&) const = default;
};
struct PlcEventReply {
    core::PlcAddressId address;
    std::uint16_t value;
    std::optional<std::string> typed_value{};
    bool operator==(const PlcEventReply&) const = default;
};
struct CommunicationEventRule {
    core::CommunicationEventId id;
    std::string name;
    bool enabled;
    core::ResourceId device;
    std::variant<TcpFrameEvent, PlcPollEvent> source;
    std::vector<CommunicationEventTarget> targets;
    // A fixed response to a matched receive event, independent of its target workflows' results.
    std::optional<std::variant<TcpEventReply, PlcEventReply>> reply{};
    bool all_workflows{};
    std::optional<std::string> switch_solution{};
    bool operator==(const CommunicationEventRule&) const = default;
};
inline constexpr std::size_t communication_event_max_bytes = 64 * 1024;

} // namespace visionpro::workflow
