#pragma once

#include <visionpro/core/tool_execution.hpp>
#include <visionpro/core/communication_adapter.hpp>
#include <visionpro/infrastructure/simulated_controller.hpp>

#include <chrono>
#include <array>
#include <functional>
#include <optional>
#include <stop_token>

namespace visionpro::infrastructure {

struct CommunicationSettings {
    bool enabled{true};
    bool auto_reconnect{true};
    bool operator==(const CommunicationSettings&) const = default;
};

// FC03 reads a contiguous block. FC06 always writes one 16-bit register.
enum class PlcFunction { ReadHolding = 3, WriteSingle = 6, WriteMultiple = 16 };
enum class PlcValueType { UInt16, Int16, UInt32, Int32, Float32, String };
enum class PlcByteOrder { ABCD, BADC, CDAB, DCBA };
enum class PlcSerialMode { Rtu, Ascii };
enum class PlcTextEncoding { Utf8, Ascii };
using PlcValue = std::variant<std::int64_t, double, std::string>;
struct PlcAddressItem {
    core::PlcAddressId id;
    std::string name;
    PlcFunction function;
    std::uint16_t address;
    std::optional<std::uint32_t> response_timeout_ms{};
    // Effective device-wide interval for a selected read address.
    std::optional<std::uint32_t> poll_interval_ms{};
    bool suppress_duplicates{false};
    std::uint16_t quantity{1};
    std::optional<std::uint8_t> unit{};
    PlcValueType value_type{PlcValueType::UInt16};
    PlcByteOrder order{PlcByteOrder::ABCD};
    bool upload{}, string_nul{}, auto_group{};
    std::optional<core::PlcAddressId> follows{};
    PlcSerialMode serial_mode{PlcSerialMode::Rtu};
    std::string area{}; // Protocol-specific memory area or symbolic tag.
    PlcTextEncoding encoding{PlcTextEncoding::Utf8};
    bool operator==(const PlcAddressItem&) const = default;
};
[[nodiscard]] core::Result<PlcValue> parse_plc_value(const PlcAddressItem&, std::string_view);
[[nodiscard]] core::Result<std::vector<std::uint8_t>> encode_plc_value(const PlcAddressItem&, const PlcValue&);
[[nodiscard]] core::Result<PlcValue> decode_plc_value(const PlcAddressItem&, std::span<const std::uint8_t>);
using PlcAddressTable = std::optional<std::vector<PlcAddressItem>>;
struct PlcPollStatus {
    core::PlcAddressId id;
    std::optional<std::uint16_t> value{};
    std::uint64_t reads{}, updates{};
    std::optional<core::Diagnostic> error{};
    std::vector<std::uint8_t> bytes{};
    std::optional<std::chrono::system_clock::time_point> sampled_at{};
};

enum class TcpReceiveMode { Unspecified, Delimiter, ReadChunk };

enum class CommunicationTransportKind { TcpClient, TcpServer, Udp, Serial, SimulatedController };
struct SerialPortSettings {
    std::string port{"COM1"};
    std::uint32_t baud{9600};
    unsigned data_bits{8}, stop_bits{1};
    char parity{'N'};
    std::uint32_t character_timeout_ms{20};
    bool operator==(const SerialPortSettings&) const = default;
};
struct CommunicationTransport {
    CommunicationTransportKind kind{CommunicationTransportKind::TcpClient};
    std::string local_host{"127.0.0.1"};
    std::uint16_t local_port{9000};
    SerialPortSettings serial;
    bool upload{};
    // For unsolicited server output, match only this configured client address and port.
    std::string server_target;
    std::uint16_t server_target_port{};
    ControllerSettings controller{};
    bool operator==(const CommunicationTransport&) const = default;
};

struct CommunicationEndpoint {
    std::string host;
    std::uint16_t port;
    std::uint8_t unit;
    std::optional<CommunicationSettings> settings{};
    PlcAddressTable addresses{};
    std::optional<std::vector<std::uint8_t>> receive_delimiter{};
    std::optional<std::uint32_t> poll_interval_ms{};
    TcpReceiveMode receive_mode{TcpReceiveMode::Unspecified};
    CommunicationTransport transport{};
};

enum class CommunicationPhase { Disabled, Offline, Connecting, Connected, Reconnecting };

struct CommunicationStatus {
    CommunicationPhase phase{CommunicationPhase::Offline};
    std::size_t reconnect_attempts{};
    std::optional<core::Diagnostic> last_error{};
    std::size_t peer_count{};
    CommunicationTransportKind transport{CommunicationTransportKind::TcpClient};
};
struct CommunicationOutputEpoch {
    std::uint64_t id{}; // Zero means no current destination.
    bool pending{};     // Only the first authorized connection may complete this ticket.
};

namespace detail { struct CommunicationReceipt; struct TraceLog; }
enum class CommunicationTraceKind { SendBytes, ReceiveBytes, SendFrame, ReceiveFrame, UploadedData };
struct PlcTraceBlock {
    std::uint8_t unit{};
    std::uint16_t first{};
    unsigned registers_per_address{1};
    std::string area;
    PlcSerialMode mode{};
    std::vector<std::uint8_t> bytes;
    [[nodiscard]] std::span<const std::uint8_t> slice(const PlcAddressItem&,std::uint8_t default_unit) const;
};
struct CommunicationTrace {
    std::uint64_t sequence{}, epoch{};
    std::chrono::system_clock::time_point time;
    CommunicationTraceKind kind;
    std::vector<std::uint8_t> bytes;
    std::optional<std::uint16_t> first_register{};
    std::optional<PlcTraceBlock> plc_data{}; // Only present on a verified PLC read response.
    std::size_t stored_size() const noexcept {return bytes.size()+(plc_data?plc_data->bytes.size():0);}
};
struct CommunicationTraceBatch {
    std::vector<std::shared_ptr<const CommunicationTrace>> records;
    std::uint64_t dropped{};
};
struct NamedSendRecord {
    core::SendDefinitionId definition;
    core::WorkflowId workflow;
    core::ToolInvocationIdentity invocation;
    std::chrono::system_clock::time_point time{};
    std::string target;
    bool plc{};
    std::vector<std::uint8_t> body;
    std::vector<std::vector<std::uint8_t>> writes;
    std::optional<core::Diagnostic> failure;
    std::uint64_t connection{};
};
// A cursor observes existing transfers. Opening, clearing or closing it performs no device I/O.
class CommunicationMonitor final {
public:
    [[nodiscard]] CommunicationTraceBatch take();
    void clear();
private:
    explicit CommunicationMonitor(std::shared_ptr<detail::TraceLog>);
    std::shared_ptr<detail::TraceLog> log_;
    std::uint64_t next_{};
    friend class CommunicationLease;
};
struct PlcPollUpdate {
    core::PlcAddressId address;
    std::optional<std::uint16_t> value; // Scalar only for a one-register address.
    std::vector<std::uint8_t> bytes{};
};
using CommunicationEventData = std::variant<std::vector<std::uint8_t>, PlcPollUpdate>;
struct CommunicationEvent {
    core::ResourceId device;
    std::uint64_t generation, sequence;
    CommunicationEventData data;
    std::shared_ptr<detail::CommunicationReceipt> receipt{}; // Opaque, shared by copies of this event only.
    std::uint64_t peer_identity{};
    bool uploaded{};
};
class CommunicationEventStream final {
public:
    ~CommunicationEventStream();
    CommunicationEventStream(const CommunicationEventStream&) = delete;
    CommunicationEventStream& operator=(const CommunicationEventStream&) = delete;
    [[nodiscard]] core::Result<CommunicationEvent> next(std::chrono::milliseconds timeout, std::stop_token stop = {});
    [[nodiscard]] bool current(const CommunicationEvent& event) const;
    // admit must only commit an already prepared admission. It must not acquire device resources.
    [[nodiscard]] bool while_current(const CommunicationEvent& event, const std::function<void()>& admit) const;
    [[nodiscard]] core::Result<std::monostate> respond_raw(const CommunicationEvent&, core::CommunicationEventId rule,
        const std::vector<std::uint8_t>&, std::chrono::milliseconds timeout, std::stop_token stop = {});
    [[nodiscard]] core::Result<std::monostate> respond_register(const CommunicationEvent&, core::CommunicationEventId rule,
        std::uint16_t address, std::uint16_t value, std::chrono::milliseconds timeout, std::stop_token stop = {},
        std::optional<std::uint32_t> response_timeout_ms = {});
    [[nodiscard]] core::Result<std::monostate> respond_plc(const CommunicationEvent&, core::CommunicationEventId rule,
        const PlcAddressItem&, const PlcValue&, std::chrono::milliseconds timeout, std::stop_token stop = {});
    void stop();
private:
    struct Impl;
    explicit CommunicationEventStream(std::unique_ptr<Impl>);
    std::unique_ptr<Impl> impl_;
    friend class CommunicationLease;
};

[[nodiscard]] bool is_communication_adapter(const core::SchemaId& adapter) noexcept;
[[nodiscard]] core::Result<core::ConfigValue> communication_config(const CommunicationEndpoint& endpoint);
[[nodiscard]] core::Result<core::ConfigValue> communication_config(std::string_view host,
    std::int64_t port, std::int64_t unit, std::optional<CommunicationSettings> settings = CommunicationSettings{}, PlcAddressTable addresses = {},
    std::optional<std::vector<std::uint8_t>> receive_delimiter = {}, std::optional<std::uint32_t> poll_interval_ms = {},
    std::optional<TcpReceiveMode> receive_mode = {});
[[nodiscard]] core::Result<CommunicationEndpoint> communication_endpoint(const core::ResourceDefinition& resource);

class CommunicationLease final : public core::ResourceLease {
public:
    static constexpr std::size_t max_payload_size = 64 * 1024;
    ~CommunicationLease() override;
    CommunicationLease(const CommunicationLease&) = delete;
    CommunicationLease& operator=(const CommunicationLease&) = delete;
    [[nodiscard]] const std::string& display_name() const noexcept;
    [[nodiscard]] bool is_modbus() const noexcept;
    [[nodiscard]] std::shared_ptr<class SimulatedController> simulated_controller() const;
    // Borrowers share the transport and keep their own snapshot's display name.
    [[nodiscard]] std::shared_ptr<const CommunicationLease> borrow(std::string display_name);
    [[nodiscard]] std::shared_ptr<const CommunicationLease> borrow(std::string display_name, const PlcAddressTable& addresses);
    [[nodiscard]] core::Result<PlcAddressItem> resolve_address(core::PlcAddressId id, PlcFunction function) const;
    [[nodiscard]] core::Result<PlcAddressItem> resolve_write_address(core::PlcAddressId id) const {
        auto addr=resolve_address(id,PlcFunction::WriteSingle);
        if(std::holds_alternative<core::Diagnostic>(addr)) return resolve_address(id,PlcFunction::WriteMultiple);
        return addr;
    }
    // activate() applies saved intent once. Merely validating or preparing a draft must not call it.
    void activate();
    [[nodiscard]] core::Result<std::monostate> connect(std::chrono::milliseconds timeout = std::chrono::seconds{1},
        std::stop_token stop = {});
    void disconnect();
    [[nodiscard]] CommunicationStatus status() const;
    // Optional worker warm-up for explicit callers. Does not schedule a connection.
    void prepare_output() const;
    [[nodiscard]] bool shares_connection(const CommunicationLease& other) const noexcept;
    [[nodiscard]] CommunicationOutputEpoch output_epoch(bool include_first_connection = false) const noexcept;
    [[nodiscard]] CommunicationOutputEpoch destination_epoch(bool include_first_connection = false) const noexcept;
    [[nodiscard]] core::Result<std::monostate> output_raw(std::uint64_t epoch, const std::vector<std::uint8_t>& bytes,
        std::stop_token stop = {}) const;
    // Retained for single-register callers. New notification paths use typed output_plc().
    [[nodiscard]] core::Result<std::monostate> output_register(std::uint64_t epoch, const PlcAddressItem& address,
        std::uint16_t value, std::stop_token stop = {}) const;
    [[nodiscard]] core::Result<std::monostate> debug_write_plc(std::uint64_t epoch, const PlcAddressItem&, const PlcValue&, std::chrono::milliseconds timeout, std::stop_token stop = {}) const;
    [[nodiscard]] core::Result<std::monostate> output_plc(std::uint64_t epoch, const PlcAddressItem&, const PlcValue&, std::stop_token stop = {}) const;
    [[nodiscard]] core::Result<std::monostate> write_plc(const PlcAddressItem&, const PlcValue&, std::chrono::milliseconds timeout, std::stop_token stop = {}, NamedSendRecord* record = nullptr) const;
    [[nodiscard]] core::Result<std::uint16_t> read_register(const PlcAddressItem&, std::chrono::milliseconds timeout, std::stop_token stop = {}) const;
    void configure_polling(const PlcAddressTable& addresses);
    void set_upload_enabled(bool enabled);
    [[nodiscard]] core::Result<std::shared_ptr<CommunicationEventStream>> arm_events();
    [[nodiscard]] std::vector<PlcPollStatus> poll_status() const;
    [[nodiscard]] std::shared_ptr<CommunicationMonitor> monitor() const;
    // Explicit console operations require the same online epoch that the operator selected.
    [[nodiscard]] core::Result<std::monostate> debug_send(std::uint64_t epoch, const std::vector<std::uint8_t>& bytes,
        std::chrono::milliseconds timeout, std::stop_token stop = {}) const;
    [[nodiscard]] core::Result<std::vector<std::uint8_t>> debug_receive(std::uint64_t epoch,
        std::chrono::milliseconds timeout, std::stop_token stop = {}) const;
    [[nodiscard]] core::Result<std::vector<std::uint8_t>> debug_read_block(std::uint64_t epoch, core::PlcAddressId address,
        std::chrono::milliseconds timeout, std::stop_token stop = {}) const;
    [[nodiscard]] core::Result<std::uint16_t> debug_register(std::uint64_t epoch, core::PlcAddressId address,
        std::optional<std::uint16_t> write, std::chrono::milliseconds timeout, std::stop_token stop = {}) const;

    [[nodiscard]] core::Result<std::monostate> send_frame(const std::vector<std::uint8_t>& payload,
        std::chrono::milliseconds timeout, std::stop_token stop = {}) const;
    [[nodiscard]] core::Result<std::monostate> send_raw(const std::vector<std::uint8_t>& payload,
        std::chrono::milliseconds timeout, std::stop_token stop = {}, NamedSendRecord* record = nullptr) const;
    void finish_named_send(NamedSendRecord record, const core::Result<std::monostate>& result) const;
    [[nodiscard]] std::optional<NamedSendRecord> named_send_result(core::SendDefinitionId, bool clear = false) const;
    [[nodiscard]] core::Result<std::vector<std::uint8_t>> receive_frame(
        std::chrono::milliseconds timeout, std::stop_token stop = {}) const;
    [[nodiscard]] core::Result<std::uint16_t> read_register(std::uint16_t address,
        std::chrono::milliseconds timeout, std::stop_token stop = {}, std::optional<std::uint32_t> response_timeout_ms = {}) const;
    [[nodiscard]] core::Result<std::monostate> write_register(std::uint16_t address, std::uint16_t value,
        std::chrono::milliseconds timeout, std::stop_token stop = {}, std::optional<std::uint32_t> response_timeout_ms = {}) const;
private:
    struct Connection;
    core::Result<std::vector<std::uint8_t>> receive_impl(std::uint64_t epoch,
        std::chrono::milliseconds timeout, std::stop_token stop) const;
    CommunicationLease(core::ResourceReference resource, std::string display_name, std::shared_ptr<Connection> connection,
        std::shared_ptr<const std::vector<PlcAddressItem>> addresses);
    const std::string display_name_;
    std::shared_ptr<Connection> connection_;
    std::shared_ptr<const std::vector<PlcAddressItem>> addresses_;
    friend core::Result<std::shared_ptr<CommunicationLease>> open_communication(const core::ResourceDefinition&);
    friend class CommunicationEventStream;
};

// Constructs a dormant endpoint. Migrate unconfirmed connection and receive policies first.
[[nodiscard]] core::Result<std::shared_ptr<CommunicationLease>> open_communication(const core::ResourceDefinition& resource);

} // namespace visionpro::infrastructure
