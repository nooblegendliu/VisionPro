#pragma once

#include <visionpro/core/id.hpp>
#include <cstdint>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace visionpro::workflow {

struct SolutionLoadedSignal {
    std::uint32_t delay_ms{};
    bool operator==(const SolutionLoadedSignal&) const = default;
};
enum class WorkflowSignalState { Busy, Idle };
struct WorkflowStateSignal {
    WorkflowSignalState state;
    core::WorkflowId workflow;
    std::uint32_t wire_id; // Explicit external number. No relationship to workflow order or UUID.
    bool operator==(const WorkflowStateSignal&) const = default;
};
enum class CameraSignalState { Connected, Disconnected };
struct CameraStateSignal {
    CameraSignalState state;
    core::ResourceId camera;
    std::uint32_t wire_id;
    bool operator==(const CameraStateSignal&) const = default;
};
struct HeartbeatSignal {
    std::uint32_t interval_ms{1000};
    bool operator==(const HeartbeatSignal&) const = default;
};
struct TcpSignalPayload {
    std::vector<std::uint8_t> bytes, separator{}, terminator{};
    std::optional<std::vector<std::uint8_t>> alternate{};
    bool operator==(const TcpSignalPayload&) const = default;
};
struct PlcSignalPayload {
    core::PlcAddressId address;
    std::uint16_t value;
    std::optional<std::uint16_t> alternate{};
    std::optional<std::string> typed_value{}, typed_alternate{};
    bool operator==(const PlcSignalPayload&) const = default;
};
struct CommunicationSignalRule {
    core::CommunicationSignalId id;
    std::string name;
    bool enabled;
    core::ResourceId device; // Destination communication device.
    std::variant<SolutionLoadedSignal, WorkflowStateSignal, CameraStateSignal, HeartbeatSignal> source;
    std::variant<TcpSignalPayload, PlcSignalPayload> output;
    bool operator==(const CommunicationSignalRule&) const = default;
};

} // namespace visionpro::workflow
