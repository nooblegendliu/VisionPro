#pragma once

#include <visionpro/core/tool_registry.hpp>
#include <visionpro/core/send_pattern.hpp>

namespace visionpro::tools::send_data {

inline constexpr std::string_view tool_id = "visionpro.communication.send_data";
inline constexpr std::string_view settings_id = "settings";
enum class Destination { Device, Queue, GlobalVariables };
enum class DeviceMode { TcpRaw, ModbusSingleRegister };
enum class Processing { Original, ToString, Substring, ToReal };
enum class SliceEnd { End, Count, Marker };

struct Row {
    core::InputId id; // Stable binding target, e.g. data.message.
    core::DataType type{core::DataType::string()}; // Business type before Optional wrapping.
    std::optional<core::FieldId> field{}; // Queue field in per-field mode.
    bool optional{}; // The selected source itself produces Optional<T>.
    Processing processing{Processing::Original};
    int precision{3};
    std::string separator{","};
    std::int64_t start{};
    SliceEnd end{SliceEnd::End};
    std::int64_t count{};
    std::string marker;
};

struct Configuration {
    Destination destination{Destination::Device};
    DeviceMode device_mode{DeviceMode::TcpRaw};
    bool ignore_invalid{};
    bool string_hex{};
    int timeout_ms{1000};
    int register_address{};
    bool whole_record{};
    bool explicit_correlation{}; // Additional String input "correlation".
    std::optional<core::DataType> queue_schema{};
    std::vector<Row> rows;
    std::optional<core::SendPattern> named_pattern{};
};

[[nodiscard]] Configuration default_configuration();
[[nodiscard]] core::Result<Configuration> named_configuration(std::string_view pattern, bool plc);
[[nodiscard]] core::DataType processed_type(const Row& row);
[[nodiscard]] core::Result<std::monostate> validate_configuration(const Configuration& settings);
[[nodiscard]] core::Result<core::ConfigValue> encode(const Configuration& settings);
[[nodiscard]] core::Result<Configuration> decode(const core::ConfigValue& value);
[[nodiscard]] core::Result<Configuration> configuration(std::span<const core::FixedToolParameter> parameters);
[[nodiscard]] std::vector<core::MissingReason> accepted_absence(bool ignore_invalid);
[[nodiscard]] const core::DataType& receipt_type();
[[nodiscard]] const core::DataType& receipt_item_type();
[[nodiscard]] core::ToolRegistration registration();
// Factory supplied by the runtime, using the validated snapshot configuration.
[[nodiscard]] std::shared_ptr<core::ToolInstanceFactory> make_factory();

struct PreparedSend {
    // TCP bytes, FC06 integer, or a complete queue record. Empty when skipped.
    std::optional<core::DataValue> message;
    // Same order as the configured variable rows. A skipped row has no value.
    std::vector<std::optional<core::DataValue>> variables;
    std::optional<core::CorrelationId> correlation;
};

[[nodiscard]] core::Result<PreparedSend> prepare_send(const Configuration& settings,
    std::span<const core::FixedToolInput> inputs);

} // namespace visionpro::tools::send_data
