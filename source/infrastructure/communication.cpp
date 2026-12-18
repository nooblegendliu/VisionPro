#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include "tcp_delimited_input.hpp"
#include "serial_chunk_input.hpp"
#include "modbus_serial.hpp"
#include "vendor_plc.hpp"
#include <visionpro/core/communication_adapter.hpp>
#include <visionpro/infrastructure/simulated_controller.hpp>

#include <visionpro/infrastructure/communication.hpp>
#include <visionpro/core/id_factory.hpp>
#include <visionpro/core/schema_id_factory.hpp>

#include <algorithm>
#include <cctype>
#include <array>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <map>
#include <set>
#include <span>
#include <thread>

namespace visionpro::infrastructure {
namespace detail {
// A single bounded log for all open inspectors. No payload is retained without an observer.
struct TraceLog {
    std::mutex mutex;
    std::uint64_t next{1};
    std::deque<std::shared_ptr<const CommunicationTrace>> records;
    std::size_t bytes{};
};
}
CommunicationMonitor::CommunicationMonitor(std::shared_ptr<detail::TraceLog> log) : log_(std::move(log)) { clear(); }
void CommunicationMonitor::clear()
{
    const std::lock_guard lock(log_->mutex);
    next_ = log_->next;
}
CommunicationTraceBatch CommunicationMonitor::take()
{
    CommunicationTraceBatch batch;
    const std::lock_guard lock(log_->mutex);
    if (!log_->records.empty() && next_ < log_->records.front()->sequence) {
        batch.dropped = log_->records.front()->sequence - next_;
    }
    for (const auto& row : log_->records) { if (row->sequence >= next_) { batch.records.push_back(row); } }
    next_ = log_->next;
    return batch;
}
namespace {
using namespace core;
using namespace std::chrono_literals;
using Check = Result<std::monostate>;
using Bytes = std::vector<std::uint8_t>;
using Clock = std::chrono::steady_clock;
constexpr std::string_view tcp = "visionpro.tcp";
constexpr std::string_view modbus = "visionpro.modbus.tcp";

template<class Id> Id key(std::string_view text)
{ return std::get<Id>(SchemaIdFactory::parse<Id>(text)); }

Diagnostic error(ErrorCode code, std::string message)
{ return {code, Severity::Error, {}, std::move(message)}; }

template<class T> Result<T> at_resource(Result<T> result, const ResourceId& id)
{
    if (auto* failure = std::get_if<Diagnostic>(&result)) { failure->location.resource = id; }
    return result;
}

const DataType& config_type()
{
    static const auto type = std::get<DataType>(DataType::record(key<SchemaId>("visionpro.communication.endpoint"), 1,
        {{key<FieldId>("host"), DataType::string()}, {key<FieldId>("port"), DataType::integer()},
         {key<FieldId>("unit"), DataType::integer()}}));
    return type;
}

const DataType& managed_config_type()
{
    static const auto type = std::get<DataType>(DataType::record(key<SchemaId>("visionpro.communication.endpoint"), 2,
        {{key<FieldId>("host"), DataType::string()}, {key<FieldId>("port"), DataType::integer()},
         {key<FieldId>("unit"), DataType::integer()}, {key<FieldId>("enabled"), DataType::boolean()},
         {key<FieldId>("auto_reconnect"), DataType::boolean()}}));
    return type;
}

const DataType& address_type()
{
    static const auto type = std::get<DataType>(DataType::record(key<SchemaId>("visionpro.modbus.holding_register"), 1,
        {{key<FieldId>("id"), DataType::string()}, {key<FieldId>("name"), DataType::string()},
         {key<FieldId>("function"), DataType::integer()}, {key<FieldId>("address"), DataType::integer()},
         {key<FieldId>("response_timeout_ms"), DataType::optional(DataType::integer())}}));
    return type;
}

const DataType& catalog_type()
{
    static const auto type = [] {
        auto fields = managed_config_type().fields();
        fields.push_back({key<FieldId>("managed"), DataType::boolean()});
        fields.push_back({key<FieldId>("addresses"), DataType::list(address_type())});
        return std::get<DataType>(DataType::record(key<SchemaId>("visionpro.communication.endpoint"), 3, fields));
    }();
    return type;
}

const ConfigValue& field(const ConfigValue& value, std::string_view name) { return *value.field(key<FieldId>(name)); }

const DataType& polling_address_type()
{
    static const auto type = [] {
        auto fields = address_type().fields();
        fields.push_back({key<FieldId>("poll"), DataType::boolean()});
        fields.push_back({key<FieldId>("suppress_duplicates"), DataType::boolean()});
        return std::get<DataType>(DataType::record(key<SchemaId>("visionpro.modbus.holding_register"), 2, fields));
    }();
    return type;
}

const DataType& policy_type()
{
    static const auto type = [] {
        auto fields = managed_config_type().fields();
        fields.push_back({key<FieldId>("managed"), DataType::boolean()});
        fields.push_back({key<FieldId>("addresses"), DataType::optional(DataType::list(polling_address_type()))});
        fields.push_back({key<FieldId>("poll_interval_ms"), DataType::optional(DataType::integer())});
        fields.push_back({key<FieldId>("receive_delimiter"), DataType::optional(DataType::binary())});
        return std::get<DataType>(DataType::record(key<SchemaId>("visionpro.communication.endpoint"), 4, fields));
    }();
    return type;
}

const DataType& block_address_type()
{
    static const auto type = [] {
        auto fields = polling_address_type().fields();
        fields.push_back({key<FieldId>("quantity"), DataType::integer()});
        return std::get<DataType>(DataType::record(key<SchemaId>("visionpro.modbus.holding_register"), 3, fields));
    }();
    return type;
}

const DataType& extended_policy_type()
{
    static const auto type = [] {
        auto fields = policy_type().fields();
        for (auto& f : fields) {
            if (f.id.text() == "addresses") { f.type = DataType::optional(DataType::list(block_address_type())); }
        }
        fields.push_back({key<FieldId>("read_chunk"), DataType::boolean()});
        return std::get<DataType>(DataType::record(key<SchemaId>("visionpro.communication.endpoint"), 5, fields));
    }();
    return type;
}

const DataType& typed_address_type()
{
    static const auto type = [] {
        auto fields = block_address_type().fields();
        fields.push_back({key<FieldId>("station"), DataType::optional(DataType::integer())});
        fields.push_back({key<FieldId>("value_type"), DataType::integer()});
        fields.push_back({key<FieldId>("order"), DataType::integer()});
        fields.push_back({key<FieldId>("upload"), DataType::boolean()});
        fields.push_back({key<FieldId>("string_nul"), DataType::boolean()});
        fields.push_back({key<FieldId>("auto_group"), DataType::boolean()});
        fields.push_back({key<FieldId>("follows"), DataType::optional(DataType::string())});
        fields.push_back({key<FieldId>("serial_mode"), DataType::integer()});
        fields.push_back({key<FieldId>("area"), DataType::string()});
        fields.push_back({key<FieldId>("encoding"),DataType::integer()});
        return std::get<DataType>(DataType::record(key<SchemaId>("visionpro.modbus.holding_register"), 4, fields));
    }();
    return type;
}
const DataType& typed_policy_type()
{
    static const auto type = [] {
        auto fields = extended_policy_type().fields();
        for (auto& f : fields) {
            if (f.id.text() == "addresses") { f.type = DataType::optional(DataType::list(typed_address_type())); }
        }
        return std::get<DataType>(DataType::record(key<SchemaId>("visionpro.communication.endpoint"), 6, fields));
    }();
    return type;
}
bool uses_typed_address(const PlcAddressItem& item)
{
    return item.function == PlcFunction::WriteMultiple || item.unit || item.value_type != PlcValueType::UInt16 ||
        item.order != PlcByteOrder::ABCD || item.upload || item.string_nul || item.auto_group || item.follows ||
        item.serial_mode != PlcSerialMode::Rtu || !item.area.empty() || item.encoding!=PlcTextEncoding::Utf8;
}
Check validate_plc_rows(const std::vector<PlcAddressItem>& rows, std::int64_t default_unit)
{
    for (const auto& row : rows) {
        if (row.function == PlcFunction::ReadHolding && row.auto_group && !row.poll_interval_ms) {
            return error(ErrorCode::ConstraintViolation, "自动合读需要启用独立轮询。");
        }
        if (row.follows) {
            const auto leader = std::ranges::find(rows, *row.follows, &PlcAddressItem::id);
            if (row.function != PlcFunction::ReadHolding || row.poll_interval_ms || row.auto_group ||
                leader == rows.end() || !leader->poll_interval_ms || leader->follows ||
                leader->unit.value_or(default_unit) != row.unit.value_or(default_unit) ||
                row.address < leader->address || row.address + row.quantity > leader->address + leader->quantity ||
                row.serial_mode != leader->serial_mode || row.area != leader->area) {
                return error(ErrorCode::InvalidResource, "跟随地址须完全落在同站、同协议的轮询主地址内，并关闭独立轮询。");
            }
        }
        if (row.value_type == PlcValueType::String && (row.order == PlcByteOrder::CDAB || row.order == PlcByteOrder::DCBA)) {
            return error(ErrorCode::ConstraintViolation, "字符串地址仅支持原始顺序或相邻字节互换。");
        }
        if (row.function != PlcFunction::ReadHolding && row.value_type != PlcValueType::String &&
            row.quantity != (row.value_type == PlcValueType::UInt16 || row.value_type == PlcValueType::Int16 ? 1 : 2)) {
            return error(ErrorCode::ConstraintViolation, "写地址寄存器数必须与数据位宽一致。");
        }
    }
    return std::monostate{};
}
unsigned plc_address_stride(std::string_view adapter,const PlcAddressItem& row)
{
    return adapter=="visionpro.logix.cip.tcp" &&
        (row.value_type==PlcValueType::UInt32||row.value_type==PlcValueType::Int32||row.value_type==PlcValueType::Float32)?2u:1u;
}
unsigned plc_read_limit(std::string_view adapter)
{
    if(adapter=="visionpro.omron.hostlink.serial")return 29;
    if(adapter=="visionpro.panasonic.mewtocol.serial")return 27;
    if(adapter.starts_with("visionpro.melsec.fx")||adapter.starts_with("visionpro.yokogawa."))return 64;
    return 125;
}
Check validate_vendor_endpoint(std::string_view adapter,const CommunicationEndpoint& endpoint)
{
    const auto vendor=std::ranges::find(core::plc_vendor_adapters,adapter,&core::PlcAdapterDescriptor::id);
    if(adapter=="visionpro.modbus.serial"){
        if(endpoint.transport.kind!=CommunicationTransportKind::Serial)
            return error(ErrorCode::InvalidResource,"Modbus 串行设备需要配置串口。");
        if(endpoint.addresses)for(const auto& row:*endpoint.addresses){
            const auto station=row.unit.value_or(endpoint.unit);
            if(!station||station>247)return error(ErrorCode::ConstraintViolation,"串行 Modbus 请求应答使用 1～247 站号。");
        }
    }
    if(vendor==core::plc_vendor_adapters.end())return std::monostate{};
    const auto kind=adapter.ends_with(".udp")?CommunicationTransportKind::Udp :
        adapter.ends_with(".serial")?CommunicationTransportKind::Serial:CommunicationTransportKind::TcpClient;
    if(kind!=endpoint.transport.kind)return error(ErrorCode::InvalidResource,"所选 PLC 协议与传输方式不一致。");
    if(!endpoint.addresses)return std::monostate{};
    for(const auto& row:*endpoint.addresses){
        const auto stride=plc_address_stride(adapter,row);
        const auto station=row.unit.value_or(endpoint.unit);
        bool valid=row.quantity<=plc_read_limit(adapter);
        if(adapter.starts_with("visionpro.melsec.")){
            const bool fx=adapter.starts_with("visionpro.melsec.fx");
            valid=valid && (row.area.empty()||row.area=="D"||(!fx&&row.area=="M")) &&
                (!fx || row.address+row.quantity<=10000) && (!adapter.ends_with(".serial") || station<=31);
        }else if(adapter.starts_with("visionpro.omron.fins.")){
            valid=valid && (row.area.empty()||row.area=="DM"||row.area=="WR") &&
                ((!row.unit && kind==CommunicationTransportKind::TcpClient) || (station>=1 && station<=254));
        }else if(adapter=="visionpro.omron.hostlink.serial"){
            valid=valid && (row.area.empty()||row.area=="DM") && row.address+row.quantity<=10000 && station<=31;
        }else if(adapter=="visionpro.panasonic.mewtocol.serial"){
            valid=valid && (row.area.empty()||row.area=="D"||row.area=="DT") && station>=1 && station<=99 &&
                (row.function==PlcFunction::ReadHolding||row.quantity<=24);
        }else if(adapter.starts_with("visionpro.yokogawa.")){
            valid=valid && (row.area.empty()||row.area=="D") && row.address>=1 && station>=1 && station<=4;
        }else if(adapter=="visionpro.logix.cip.tcp"){
            valid=valid && row.value_type!=PlcValueType::String && row.quantity%stride==0 && !row.area.empty() && row.area.size()<=120 &&
                !std::isdigit(static_cast<unsigned char>(row.area.front())) && std::ranges::all_of(row.area,[](unsigned char c){
                    return (c>='a'&&c<='z') || (c>='A'&&c<='Z') || (c>='0'&&c<='9') || c=='_';});
            if(row.follows){
                const auto leader=std::ranges::find(*endpoint.addresses,*row.follows,&PlcAddressItem::id);
                valid=valid && leader!=endpoint.addresses->end() && row.value_type==leader->value_type &&
                    row.address+row.quantity/stride<=leader->address+leader->quantity/stride;
            }
        }
        if(!valid)return error(ErrorCode::ConstraintViolation,"PLC 地址「"+row.name+"」的存储区、站号、类型或范围不适用于所选协议。");
    }
    return std::monostate{};
}
bool valid_quantity(std::int64_t function, std::int64_t start, std::int64_t count)
{
    return count >= 1 && count <= (function == 3 ? 125 : function == 16 ? 123 : 1) && start <= 65536 - count;
}
bool valid_interval(std::int64_t ms) { return ms >= 1 && ms <= 60000; }
bool valid_delimiter(const Bytes& bytes) { return !bytes.empty() && bytes.size() <= 256; }

Result<ConfigValue> encode_addresses(const std::vector<PlcAddressItem>& entries, bool policy, bool extended = false, bool typed = false)
{
    const auto& row_type = typed ? typed_address_type() : extended ? block_address_type() : policy ? polling_address_type() : address_type();
    std::set<PlcAddressId> ids;
    std::vector<ConfigValue> items;
    for (const auto& item : entries) {
        if (!ids.insert(item.id).second) { return error(ErrorCode::DuplicateIdentity, "PLC 地址项 ID 重复。"); }
        if (!valid_quantity(static_cast<int>(item.function), item.address, item.quantity)) {
            return error(ErrorCode::ConstraintViolation, "读地址支持 1～125 个寄存器，单写地址限 1 个，块写支持 1～123 个，末地址不能超过 65535。");
        }
        auto name = ConfigValue::string(item.name);
        if (auto failure = std::get_if<Diagnostic>(&name)) { return *failure; }
        if (item.name.empty() || item.name.find('\0') != std::string::npos || (item.function != PlcFunction::ReadHolding && item.function != PlcFunction::WriteSingle && item.function != PlcFunction::WriteMultiple)
            || (item.response_timeout_ms && (*item.response_timeout_ms < 1 || *item.response_timeout_ms > 60000))) {
            return error(ErrorCode::ConstraintViolation, "PLC 地址需要名称和有效的读写操作，单独设置的应答超时为 1～60000 ms。");
        }
        std::vector<ConfigFieldValue> fields{
            {key<FieldId>("id"), std::get<ConfigValue>(ConfigValue::string(item.id.to_string()))},
            {key<FieldId>("name"), std::get<ConfigValue>(std::move(name))},
            {key<FieldId>("function"), ConfigValue::integer(static_cast<int>(item.function))},
            {key<FieldId>("address"), ConfigValue::integer(item.address)},
            {key<FieldId>("response_timeout_ms"), item.response_timeout_ms ? ConfigValue::some(ConfigValue::integer(*item.response_timeout_ms))
                : ConfigValue::none(DataType::integer())}};
        if (policy) {
            fields.push_back({key<FieldId>("poll"), ConfigValue::boolean(item.poll_interval_ms.has_value())});
            fields.push_back({key<FieldId>("suppress_duplicates"), ConfigValue::boolean(item.suppress_duplicates)});
        }
        if (extended) { fields.push_back({key<FieldId>("quantity"), ConfigValue::integer(item.quantity)}); }
        if (typed) {
            auto area = ConfigValue::string(item.area);
            if (auto failure = std::get_if<Diagnostic>(&area)) { return *failure; }
            fields.push_back({key<FieldId>("station"), item.unit ? ConfigValue::some(ConfigValue::integer(*item.unit)) : ConfigValue::none(DataType::integer())});
            fields.push_back({key<FieldId>("value_type"), ConfigValue::integer(static_cast<int>(item.value_type))});
            fields.push_back({key<FieldId>("order"), ConfigValue::integer(static_cast<int>(item.order))});
            fields.push_back({key<FieldId>("upload"), ConfigValue::boolean(item.upload)});
            fields.push_back({key<FieldId>("string_nul"), ConfigValue::boolean(item.string_nul)});
            fields.push_back({key<FieldId>("auto_group"), ConfigValue::boolean(item.auto_group)});
            fields.push_back({key<FieldId>("follows"), item.follows ? ConfigValue::some(std::get<ConfigValue>(ConfigValue::string(item.follows->to_string()))) : ConfigValue::none(DataType::string())});
            fields.push_back({key<FieldId>("serial_mode"), ConfigValue::integer(static_cast<int>(item.serial_mode))});
            fields.push_back({key<FieldId>("area"), std::get<ConfigValue>(std::move(area))});
            fields.push_back({key<FieldId>("encoding"),ConfigValue::integer(static_cast<int>(item.encoding))});
        }
        auto value = ConfigValue::record(row_type, fields);
        if (auto failure = std::get_if<Diagnostic>(&value)) { return *failure; }
        items.push_back(std::get<ConfigValue>(std::move(value)));
    }
    return ConfigValue::list(row_type, items);
}

Result<CommunicationEndpoint> endpoint(std::string_view host, std::int64_t port, std::int64_t unit)
{
    const std::string spelling(host);
    IN_ADDR ip{};
    if (spelling.empty() || spelling.find('\0') != spelling.npos || InetPtonA(AF_INET, spelling.c_str(), &ip) != 1) {
        return error(ErrorCode::InvalidResource, "Communication host requires a dotted-decimal IPv4 address.");
    }
    if (port < 1 || port > 65535 || unit < 0 || unit > 255) {
        return error(ErrorCode::ConstraintViolation, "TCP port must be 1..65535 and unit identifier must be 0..255.");
    }
    return CommunicationEndpoint{spelling, static_cast<std::uint16_t>(port), static_cast<std::uint8_t>(unit)};
}

Diagnostic socket_error(std::string operation, int native)
{
    auto code = ErrorCode::InvalidResource;
    auto mapping = ExternalCodeMapping::Mapped;
    switch (native) {
    case WSAETIMEDOUT: code = ErrorCode::SourceTimedOut; break;
    case WSAEACCES: case WSAECONNRESET: case WSAECONNREFUSED: case WSAENETRESET: case WSAECONNABORTED:
    case WSAENETUNREACH: case WSAEHOSTUNREACH: case WSAENOTCONN: case WSAESHUTDOWN: case 0: break;
    default: mapping = ExternalCodeMapping::Unmapped; break;
    }
    const auto message = native == 0 ? "TCP peer closed the connection during " + operation + "."
        : "Winsock " + operation + " failed (" + std::to_string(native) + ").";
    return {code, Severity::Error, {}, message, ExternalDiagnostic{key<SchemaId>("winsock"), std::move(operation),
        ExternalStatusDomain::Call, native, mapping, key<SchemaId>("winsock.status")}};
}

Diagnostic protocol_error(std::string_view provider, std::string_view field, std::uint32_t actual, std::string message)
{
    return {ErrorCode::InvalidValue, Severity::Error, {}, std::move(message),
        ExternalDiagnostic{key<SchemaId>(provider), std::string(field), ExternalStatusDomain::Output, actual,
            ExternalCodeMapping::Mapped, key<SchemaId>(field)}};
}

struct Deadline {
    Clock::time_point end;
    std::stop_token stop;
    std::stop_token connection{};
    std::stop_token subscription{};

    std::optional<Diagnostic> interrupted() const
    {
        if (stop.stop_requested() || connection.stop_requested() || subscription.stop_requested()) { return error(ErrorCode::SourceCancelled, "Communication operation cancelled."); }
        if (Clock::now() >= end) { return error(ErrorCode::SourceTimedOut, "Communication operation deadline expired."); }
        return {};
    }

    // Share one monotonic deadline across lock, connect, all writes and all reads.
    std::chrono::microseconds slice() const
    {
        return std::clamp(std::chrono::ceil<std::chrono::microseconds>(end - Clock::now()), 0us, 20000us);
    }
};

Check wait_socket(SOCKET socket, bool writing, const Deadline& deadline)
{
    for (;;) {
        if (auto failure = deadline.interrupted()) { return *failure; }
        fd_set ready, exceptional;
        FD_ZERO(&ready);
        FD_ZERO(&exceptional);
        FD_SET(socket, &ready);
        FD_SET(socket, &exceptional);
        const timeval wait{0, static_cast<long>(deadline.slice().count())};
        const auto status = select(0, writing ? nullptr : &ready, writing ? &ready : nullptr, &exceptional, &wait);
        if (status == SOCKET_ERROR) { return socket_error("select", WSAGetLastError()); }
        if (status == 0) { continue; }
        if (FD_ISSET(socket, &exceptional)) {
            int pending{}, length = sizeof(pending);
            if (getsockopt(socket, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&pending), &length) == SOCKET_ERROR) {
                return socket_error("getsockopt(SO_ERROR)", WSAGetLastError());
            }
            if (pending != 0) { return socket_error("socket readiness", pending); }
        }
        return std::monostate{};
    }
}

struct TraceHub {
    std::atomic<std::weak_ptr<detail::TraceLog>> log;
    std::mutex subscribers;
    std::shared_ptr<detail::TraceLog> subscribe()
    {
        const std::lock_guard lock(subscribers);
        if (auto p = log.load().lock()) { return p; }
        auto p = std::make_shared<detail::TraceLog>();
        log.store(p);
        return p;
    }
    void record(std::uint64_t epoch, CommunicationTraceKind kind, std::span<const std::uint8_t> data,
        std::optional<std::uint16_t> first_register = {}, std::optional<PlcTraceBlock> block = {}) noexcept
    {
        const auto p = log.load().lock();
        if (!p) { return; }
        try {
            auto row = std::make_shared<CommunicationTrace>(CommunicationTrace{0, epoch, std::chrono::system_clock::now(),
                kind, {data.begin(), data.end()}, first_register, std::move(block)});
            const std::lock_guard lock(p->mutex);
            row->sequence = p->next;
            p->records.push_back(row);
            ++p->next;
            p->bytes += row->stored_size();
            while (p->records.size() > 256 || p->bytes > 1024 * 1024) {
                p->bytes -= p->records.front()->stored_size();
                p->records.pop_front();
            }
        } catch (...) { /* Observation must never change a device transaction's outcome. */ }
    }
};
using Kind = CommunicationTraceKind;
#include "routed_transport.hpp"
struct Wire {
    SOCKET socket;
    Deadline deadline;
    TraceHub& trace;
    std::uint64_t epoch;
    std::size_t sent{}, received{};
    bool valid_exception{}, rejected{};
    const CommunicationEndpoint* endpoint{};
    RoutedTransport* routed{};
    SerialTransport* port{};
    SimulatedController* controller{};
    std::uint64_t peer{};
    std::string_view plc_adapter{};
    detail::VendorSession* vendor_session{};
    NamedSendRecord* named_send{};
    bool serial() const { return port && port->is_open(); }

    void record_sent(std::span<const std::uint8_t> bytes)
    {
        sent+=bytes.size();
        trace.record(epoch,Kind::SendBytes,bytes);
        if(named_send) {
            named_send->connection=epoch;
            named_send->writes.emplace_back(bytes.begin(),bytes.end());
        }
    }

    Check send_all(std::span<const std::uint8_t> bytes)
    {
        while (!bytes.empty()) {
            if (auto failure = deadline.interrupted()) { return *failure; }
            if(serial() || routed || controller){
                Result<std::size_t> written;
                if(serial())written=port->write(bytes);
                else if(routed)written=routed->write(socket,*endpoint,peer,bytes,deadline);
                else if(controller->ingest_output(bytes))written=bytes.size();
                else return error(ErrorCode::InvalidValue,"模拟控制器输出数据无效。");
                if(auto* e=std::get_if<Diagnostic>(&written))return *e;
                const auto n=std::get<std::size_t>(written);
                if(!n){std::this_thread::sleep_for(1ms);continue;}
                record_sent(bytes.first(n));bytes=bytes.subspan(n);
                continue;
            }
            const int count = send(socket, reinterpret_cast<const char*>(bytes.data()), static_cast<int>(bytes.size()), 0);
            if (count > 0) {
                record_sent(bytes.first(count));
                bytes = bytes.subspan(count);
                continue;
            }
            const int code = count == 0 ? 0 : WSAGetLastError();
            if (code != WSAEWOULDBLOCK) { return socket_error("send", code); }
            auto ready = wait_socket(socket, true, deadline);
            if (auto* failure = std::get_if<Diagnostic>(&ready)) { return *failure; }
        }
        return std::monostate{};
    }

    Result<std::size_t> read_some(std::span<std::uint8_t> bytes)
    {
        for (;;) {
            if (auto failure = deadline.interrupted()) { return *failure; }
            if(serial()){
                auto n=port->read(bytes);
                if(auto* e=std::get_if<Diagnostic>(&n))return *e;
                const auto count=std::get<std::size_t>(n);
                if(!count){std::this_thread::sleep_for(1ms);continue;}
                trace.record(epoch,Kind::ReceiveBytes,bytes.first(count));return count;
            }
            const int count = recv(socket, reinterpret_cast<char*>(bytes.data()), static_cast<int>(bytes.size()), 0);
            if (count > 0) {
                trace.record(epoch, Kind::ReceiveBytes, bytes.first(count));
                return static_cast<std::size_t>(count);
            }
            const int code = count == 0 ? 0 : WSAGetLastError();
            if (code != WSAEWOULDBLOCK) { return socket_error("recv", code); }
            auto ready = wait_socket(socket, false, deadline);
            if (auto* failure = std::get_if<Diagnostic>(&ready)) { return *failure; }
        }
    }
    Check read_exact(std::span<std::uint8_t> bytes)
    {
        while (!bytes.empty()) {
            auto n = read_some(bytes);
            if (const auto* failure = std::get_if<Diagnostic>(&n)) { return *failure; }
            const auto count = std::get<std::size_t>(n);
            received += count;
            bytes = bytes.subspan(count);
        }
        return std::monostate{};
    }
};

std::uint16_t word(const std::uint8_t* bytes)
{ return static_cast<std::uint16_t>((bytes[0] << 8) | bytes[1]); }
void store_word(std::uint8_t* bytes, std::uint16_t value)
{
    bytes[0] = static_cast<std::uint8_t>(value >> 8);
    bytes[1] = static_cast<std::uint8_t>(value);
}

Diagnostic exception_response(Wire& wire, std::uint8_t function, std::uint8_t code)
{
    wire.valid_exception = true;
    auto reason = ErrorCode::ExecutionBoundaryFailure;
    auto mapping = ExternalCodeMapping::Mapped;
    switch (code) {
    case 1: reason = ErrorCode::MissingCapability; wire.rejected = true; break;
    case 2: reason = ErrorCode::IndexOutOfRange; wire.rejected = true; break;
    case 3: reason = ErrorCode::ConstraintViolation; wire.rejected = true; break;
    case 6: reason = ErrorCode::InputUnavailable; wire.rejected = true; break;
    case 10: reason = ErrorCode::ResourceNotFound; wire.rejected = true; break;
    case 4: case 5: case 8: break;
    case 11: reason = ErrorCode::SourceTimedOut; break;
    default: mapping = ExternalCodeMapping::Unmapped; break;
    }
    return {reason, Severity::Error, {}, "Modbus server returned exception " + std::to_string(code) + ".",
        ExternalDiagnostic{key<SchemaId>(modbus), function == 3 ? "FC03" : function == 6 ? "FC06" : "FC16", ExternalStatusDomain::Call,
            code, mapping, key<SchemaId>("modbus.exception")}};
}

Result<Bytes> register_block_transaction(Wire& wire, std::uint16_t transaction, std::uint8_t unit, std::uint16_t address,
    std::uint16_t quantity, std::optional<std::uint16_t> write_value, std::optional<std::uint32_t> response_timeout_ms,
    std::span<const std::uint8_t> block = {}, PlcSerialMode serial_mode = PlcSerialMode::Rtu, const PlcAddressItem* item = nullptr)
{
    auto record_plc_reply=[&](std::span<const std::uint8_t> frame,std::span<const std::uint8_t> decoded={}){
        if(wire.trace.log.load().expired())return;
        std::optional<PlcTraceBlock> context;
        if(!decoded.empty()){
            context.emplace(PlcTraceBlock{unit,address,item?plc_address_stride(wire.plc_adapter,*item):1u,
                item?item->area:std::string{},serial_mode,{decoded.begin(),decoded.end()}});
        }
        wire.trace.record(wire.epoch,Kind::ReceiveFrame,frame,context?std::optional{address}:std::nullopt,std::move(context));
    };
    if (!wire.plc_adapter.starts_with("visionpro.modbus.")) {
        if(!item){wire.valid_exception=true;return error(ErrorCode::InvalidResource,"此 PLC 协议需要在方案地址表中选择地址。");}
        Bytes scalar;
        if(write_value){scalar.resize(2);store_word(scalar.data(),*write_value);block=scalar;}
        unsigned local_node{};
        if(wire.endpoint){
            IN_ADDR local{};
            InetPtonA(AF_INET,wire.endpoint->transport.local_host.c_str(),&local);
            local_node=ntohl(local.s_addr)&255;
        }
        Bytes response_frame;
        bool issued_command{};
        auto record_response=[&](std::span<const std::uint8_t> decoded={}){
            if(!response_frame.empty()){
                record_plc_reply(response_frame,decoded);
                response_frame.clear();
            }
        };
        detail::VendorIo io{
            [&](std::span<const std::uint8_t> frame)->Check {
                record_response();
                const auto before=wire.sent;
                auto sent=wire.send_all(frame);
                if(!io.establishing_session && wire.sent>before)issued_command=true;
                if(std::holds_alternative<std::monostate>(sent))wire.trace.record(wire.epoch,Kind::SendFrame,frame);
                return sent;
            },
            [&](std::span<std::uint8_t> bytes){
                auto result=wire.read_exact(bytes);
                if(std::holds_alternative<std::monostate>(result))response_frame.insert(response_frame.end(),bytes.begin(),bytes.end());
                return result;
            },
            [&]()->Result<Bytes>{
                Bytes bytes(8192);
                for(;;){
                    auto ready=wait_socket(wire.socket,false,wire.deadline);
                    if(auto* d=std::get_if<Diagnostic>(&ready))return *d;
                    sockaddr_in peer{};int size=sizeof(peer);
                    auto n=recvfrom(wire.socket,reinterpret_cast<char*>(bytes.data()),static_cast<int>(bytes.size()),0,reinterpret_cast<sockaddr*>(&peer),&size);
                    if(n==SOCKET_ERROR){auto code=WSAGetLastError();if(code==WSAEWOULDBLOCK)continue;return socket_error("PLC UDP receive",code);}
                    IN_ADDR expected{};InetPtonA(AF_INET,wire.endpoint->host.c_str(),&expected);
                    if(peer.sin_addr.s_addr!=expected.s_addr || ntohs(peer.sin_port)!=wire.endpoint->port)continue;
                    bytes.resize(n);wire.received+=n;wire.trace.record(wire.epoch,Kind::ReceiveBytes,bytes);response_frame=bytes;return bytes;
                }
            }, wire.valid_exception,false,record_response};
        if(response_timeout_ms)wire.deadline.end=std::min(wire.deadline.end,Clock::now()+std::chrono::milliseconds{*response_timeout_ms});
        auto target=*item;target.address=address;target.quantity=quantity;
        auto reply=detail::vendor_plc_transaction(io,*wire.vendor_session,wire.plc_adapter,transaction,unit,target,block,static_cast<std::uint8_t>(local_node));
        if(auto* decoded=std::get_if<Bytes>(&reply))record_response(*decoded);
        else if(wire.valid_exception)record_response();
        if(!wire.sent)wire.valid_exception=true;
        if(!issued_command)wire.rejected=true;
        if(std::holds_alternative<Bytes>(reply) && !block.empty())return Bytes(block.begin(),block.end());
        return reply;
    }
    const bool write = write_value.has_value() || !block.empty();
    const std::uint8_t function = !block.empty() ? 16 : write_value ? 6 : 3;
    Bytes request(12);
    store_word(request.data(), transaction);
    store_word(request.data() + 4, static_cast<std::uint16_t>(block.empty() ? 6 : 7 + block.size()));
    request[6] = unit;
    request[7] = function;
    store_word(request.data() + 8, address);
    store_word(request.data() + 10, write_value.value_or(quantity));
    if (!block.empty()) {
        request.push_back(static_cast<std::uint8_t>(block.size()));
        request.insert(request.end(), block.begin(), block.end());
    }
    if (wire.serial()) { request = detail::encode_serial_modbus(std::span{request}.subspan(6),serial_mode); }
    // Each RTU request starts after an idle interval, including the first request after opening the port.
    if(wire.serial() && serial_mode==PlcSerialMode::Rtu)
        std::this_thread::sleep_for(detail::rtu_timing(wire.endpoint->transport.serial).frame_gap);
    auto io = wire.send_all(request);
    if (auto* failure = std::get_if<Diagnostic>(&io)) { return *failure; }
    wire.trace.record(wire.epoch, Kind::SendFrame, request);
    if (response_timeout_ms) {
        wire.deadline.end = std::min(wire.deadline.end, Clock::now() + std::chrono::milliseconds{*response_timeout_ms});
    }
    Bytes packet(7);
    auto header = std::span{packet};
    Bytes serial_response;
    if (wire.serial()) {
        auto& frame=serial_response;
        if (serial_mode == PlcSerialMode::Ascii) {
            for (;;) {
                std::array<std::uint8_t,1> ch;
                io=wire.read_exact(ch);
                if(auto* d=std::get_if<Diagnostic>(&io)) return *d;
                frame.push_back(ch[0]);
                if(ch[0]=='\n' || frame.size()>513) break;
            }
        } else {
            const auto timing=detail::rtu_timing(wire.endpoint->transport.serial);
            detail::RtuReceiver receiver(timing);
            std::array<std::uint8_t,256> chunk{};
            for(;;){
                if(auto failure=wire.deadline.interrupted()) return *failure;
                auto received=wire.port->read(chunk);
                if(auto* d=std::get_if<Diagnostic>(&received))return *d;
                const auto now=Clock::now();
                const auto count=std::get<std::size_t>(received);
                if(count){
                    auto bytes=std::span{chunk}.first(count);
                    wire.trace.record(wire.epoch,Kind::ReceiveBytes,bytes);wire.received+=count;
                    if(!receiver.append(bytes,now)) return error(ErrorCode::InvalidValue,"RTU 帧内间隔或应答长度超限。");
                }else if(receiver.complete(now)){frame=receiver.take();break;}
                else std::this_thread::sleep_for(std::min(timing.character_gap/4,std::chrono::microseconds{200}));
            }
        }
        auto decoded=detail::decode_serial_modbus(frame,serial_mode);
        if(auto* d=std::get_if<Diagnostic>(&decoded)) return *d;
        auto& raw=std::get<Bytes>(decoded);
        store_word(packet.data(),transaction);
        store_word(packet.data()+4,static_cast<std::uint16_t>(raw.size()));
        packet.resize(6);
        packet.insert(packet.end(),raw.begin(),raw.end());
        header=std::span{packet}.first(7);
    } else {
        io = wire.read_exact(header);
    }
    if (auto* failure = std::get_if<Diagnostic>(&io)) { return *failure; }

    if (word(header.data()) != transaction) {
        return protocol_error(modbus, "modbus.transaction", word(header.data()), "Modbus response transaction does not match the request.");
    }
    if (word(header.data() + 2) != 0) {
        return protocol_error(modbus, "modbus.protocol", word(header.data() + 2), "Unexpected MBAP protocol identifier.");
    }
    if (header[6] != unit) { return protocol_error(modbus, "modbus.unit", header[6], "Unexpected Modbus unit identifier."); }
    const auto length = word(header.data() + 4);
    if (length != (write ? 6 : 3 + 2 * quantity) && length != 3) {
        return protocol_error(modbus, "modbus.length", length, "MBAP length does not fit the requested register response.");
    }
    packet.resize(6 + length);
    auto pdu = std::span{packet}.subspan(7);
    if (!wire.serial()) {
        io = wire.read_exact(pdu);
        if (auto* failure = std::get_if<Diagnostic>(&io)) { return *failure; }
    }
    const auto frame=std::span<const std::uint8_t>{wire.serial()?serial_response:packet};
    const bool decoded_read=!write && length!=3 && pdu[0]==function && pdu[1]==2*quantity;
    record_plc_reply(frame,decoded_read?pdu.subspan(2):std::span<std::uint8_t>{});
    if (length == 3 && pdu[0] == (function | 0x80)) { return exception_response(wire, function, pdu[1]); }
    if (pdu[0] != function) { return protocol_error(modbus, "modbus.function", pdu[0], "Unexpected Modbus response function."); }
    if (length == 3) { return protocol_error(modbus, "modbus.length", length, "Truncated normal Modbus response."); }
    if (write) {
        if (word(pdu.data() + 1) != address) {
            return protocol_error(modbus, "modbus.echo.address", word(pdu.data() + 1),
                function == 16 ? "FC16 confirmation echoed a different address." : "FC06 confirmation echoed a different address.");
        }
        if (word(pdu.data() + 3) != write_value.value_or(quantity)) {
            return protocol_error(modbus, "modbus.echo.value", word(pdu.data() + 3), "Modbus confirmation echoed a different value or register count.");
        }
        return Bytes{pdu[3], pdu[4]};
    }
    if (pdu[1] != 2 * quantity) {
        return protocol_error(modbus, "modbus.byte_count", pdu[1], "FC03 data size does not match the requested quantity.");
    }
    return Bytes(pdu.begin() + 2, pdu.end());
}

Result<std::uint16_t> register_transaction(Wire& wire, std::uint16_t transaction, std::uint8_t unit, std::uint16_t address,
    std::optional<std::uint16_t> write_value, std::optional<std::uint32_t> response_timeout_ms,const PlcAddressItem* item=nullptr)
{
    auto result = register_block_transaction(wire, transaction, unit, address, 1, write_value, response_timeout_ms,{},item?item->serial_mode:PlcSerialMode::Rtu,item);
    if (auto* failure = std::get_if<Diagnostic>(&result)) { return *failure; }
    return word(std::get<Bytes>(result).data());
}

Check write_plc_transaction(Wire& wire, std::uint16_t sequence, std::uint8_t default_unit, const PlcAddressItem& item, const Bytes& data)
{
    const auto value = item.function == PlcFunction::WriteSingle ? std::optional{word(data.data())} : std::nullopt;
    auto result = register_block_transaction(wire,sequence,item.unit.value_or(default_unit),item.address,item.quantity,
        value,item.response_timeout_ms,value ? std::span<const std::uint8_t>{} : std::span<const std::uint8_t>{data},item.serial_mode,&item);
    if (auto* d = std::get_if<Diagnostic>(&result)) { return *d; }
    return std::monostate{};
}
enum class Operation { Send, Receive, ReadRegister, WriteRegister };
Check write_message(Wire& wire, const Bytes& payload)
{
    auto sent=wire.send_all(payload);
    if (std::holds_alternative<std::monostate>(sent)) wire.trace.record(wire.epoch,Kind::SendFrame,payload);
    return sent;
}
} // namespace

bool is_communication_adapter(const SchemaId& adapter) noexcept
{ return is_byte_communication_adapter(adapter.text()) || is_plc_communication_adapter(adapter.text()); }

Result<ConfigValue> communication_config(std::string_view host, std::int64_t port, std::int64_t unit,
    std::optional<CommunicationSettings> settings, PlcAddressTable addresses,
    std::optional<Bytes> receive_delimiter, std::optional<std::uint32_t> poll_interval_ms, std::optional<TcpReceiveMode> receive_mode)
{
    auto checked = endpoint(host, port, unit);
    if (const auto* failure = std::get_if<Diagnostic>(&checked)) { return *failure; }
    if (addresses) {
        for(auto& row:*addresses) if(row.function==PlcFunction::ReadHolding && row.value_type==PlcValueType::String) row.order=PlcByteOrder::ABCD;
        auto valid = validate_plc_rows(*addresses, unit);
        if (auto d = std::get_if<Diagnostic>(&valid)) { return *d; }
        for (const auto& row : *addresses) {
            if ((row.suppress_duplicates && !row.poll_interval_ms && !row.follows) ||
                (row.poll_interval_ms && (row.function != PlcFunction::ReadHolding ||
                    (poll_interval_ms && row.poll_interval_ms != poll_interval_ms)))) {
                return error(ErrorCode::ConstraintViolation, "只有轮询的 FC03 地址可去重，所有轮询地址共用一个设备周期。");
            }
            if (row.poll_interval_ms) { poll_interval_ms = row.poll_interval_ms; }
        }
    }
    if ((poll_interval_ms && !valid_interval(*poll_interval_ms)) ||
        (receive_delimiter && (!valid_delimiter(*receive_delimiter) || addresses || poll_interval_ms))) {
        return error(ErrorCode::ConstraintViolation, "PLC 轮询周期为 1～60000 ms。TCP 接收结束符为 1～256 字节，不能与 PLC 设置并用。");
    }
    const auto mode = receive_mode.value_or(receive_delimiter ? TcpReceiveMode::Delimiter : TcpReceiveMode::Unspecified);
    const bool chunk = mode == TcpReceiveMode::ReadChunk;
    if ((mode == TcpReceiveMode::Delimiter) != receive_delimiter.has_value() || (chunk && (addresses || poll_interval_ms))) {
        return error(ErrorCode::ConstraintViolation, "TCP 接收方式与结束符或 PLC 地址配置不一致。");
    }
    const bool typed = addresses && std::ranges::any_of(*addresses, uses_typed_address);
    const bool extended = typed || chunk || (addresses && std::ranges::any_of(*addresses, [](const auto& a) { return a.quantity != 1; }));
    if (extended || poll_interval_ms || receive_delimiter) {
        auto rows = ConfigValue::none(DataType::list(typed ? typed_address_type() : extended ? block_address_type() : polling_address_type()));
        if (addresses) {
            auto items = encode_addresses(*addresses, true, extended, typed);
            if (auto* failure = std::get_if<Diagnostic>(&items)) { return *failure; }
            rows = ConfigValue::some(std::get<ConfigValue>(std::move(items)));
        }
        std::vector<ConfigFieldValue> fields{{key<FieldId>("host"), std::get<ConfigValue>(ConfigValue::string(host))},
            {key<FieldId>("port"), ConfigValue::integer(port)}, {key<FieldId>("unit"), ConfigValue::integer(unit)},
            {key<FieldId>("managed"), ConfigValue::boolean(settings.has_value())}, {key<FieldId>("enabled"), ConfigValue::boolean(settings && settings->enabled)},
            {key<FieldId>("auto_reconnect"), ConfigValue::boolean(settings && settings->auto_reconnect)},
            {key<FieldId>("addresses"), rows}, {key<FieldId>("poll_interval_ms"), poll_interval_ms ?
                ConfigValue::some(ConfigValue::integer(*poll_interval_ms)) : ConfigValue::none(DataType::integer())},
            {key<FieldId>("receive_delimiter"), receive_delimiter ?
                ConfigValue::some(ConfigValue::binary(*receive_delimiter)) : ConfigValue::none(DataType::binary())}};
        if (extended) { fields.push_back({key<FieldId>("read_chunk"), ConfigValue::boolean(chunk)}); }
        return ConfigValue::record(typed ? typed_policy_type() : extended ? extended_policy_type() : policy_type(), fields);
    }
    if (addresses) {
        auto items = encode_addresses(*addresses, false);
        if (auto failure = std::get_if<Diagnostic>(&items)) { return *failure; }
        return ConfigValue::record(catalog_type(), {{key<FieldId>("host"), std::get<ConfigValue>(ConfigValue::string(host))},
            {key<FieldId>("port"), ConfigValue::integer(port)}, {key<FieldId>("unit"), ConfigValue::integer(unit)},
            {key<FieldId>("managed"), ConfigValue::boolean(settings.has_value())}, {key<FieldId>("enabled"), ConfigValue::boolean(settings && settings->enabled)},
            {key<FieldId>("auto_reconnect"), ConfigValue::boolean(settings && settings->auto_reconnect)},
            {key<FieldId>("addresses"), std::get<ConfigValue>(std::move(items))}});
    }
    if (settings) {
        return ConfigValue::record(managed_config_type(), {{key<FieldId>("host"), std::get<ConfigValue>(ConfigValue::string(host))},
            {key<FieldId>("port"), ConfigValue::integer(port)}, {key<FieldId>("unit"), ConfigValue::integer(unit)},
            {key<FieldId>("enabled"), ConfigValue::boolean(settings->enabled)},
            {key<FieldId>("auto_reconnect"), ConfigValue::boolean(settings->auto_reconnect)}});
    }
    return ConfigValue::record(config_type(), {{key<FieldId>("host"), std::get<ConfigValue>(ConfigValue::string(host))},
        {key<FieldId>("port"), ConfigValue::integer(port)}, {key<FieldId>("unit"), ConfigValue::integer(unit)}});
}

namespace {
DataType transport_type(const DataType& base,const DataType* controller=nullptr)
{
    const auto str=DataType::string(), number=DataType::integer();
    std::vector<FieldSchema> fields{
        {key<FieldId>("base"),base}, {key<FieldId>("kind"),number}, {key<FieldId>("local_host"),str},
        {key<FieldId>("local_port"),number}, {key<FieldId>("upload"),DataType::boolean()},
        {key<FieldId>("port_name"),str}, {key<FieldId>("baud"),number}, {key<FieldId>("data_bits"),number},
        {key<FieldId>("stop_bits"),number}, {key<FieldId>("parity"),str}, {key<FieldId>("character_timeout_ms"),number},
        {key<FieldId>("server_target"),str}, {key<FieldId>("server_target_port"),number}};
    if(controller)fields.push_back({key<FieldId>("controller"),*controller});
    return std::get<DataType>(DataType::record(key<SchemaId>("visionpro.communication.transport"), 1, fields));
}
bool valid_transport(const CommunicationTransport& t)
{
    IN_ADDR addr{};
    const auto ip=[&](const std::string& s){return s.find('\0')==s.npos && InetPtonA(AF_INET,s.c_str(),&addr)==1;};
    if(t.kind==CommunicationTransportKind::Udp || t.kind==CommunicationTransportKind::TcpServer) {
        if(!ip(t.local_host) || !t.local_port) return false;
        if(t.kind==CommunicationTransportKind::TcpServer && (!t.server_target.empty() || t.server_target_port))
            return t.server_target_port && ip(t.server_target);
    }
    if(t.kind==CommunicationTransportKind::Serial) {
        const auto& s=t.serial;
        return s.port.starts_with("COM") && s.port.size()>3 && s.port.size()<12 &&
            std::all_of(s.port.begin()+3,s.port.end(),[](char c){return c>='0' && c<='9';}) &&
            s.baud && s.data_bits>=5 && s.data_bits<=8 && (s.stop_bits==1 || s.stop_bits==2) &&
            (s.parity=='N'||s.parity=='E'||s.parity=='O') && s.character_timeout_ms>0 && s.character_timeout_ms<=60000;
    }
    return true;
}
}

Result<ConfigValue> communication_config(const CommunicationEndpoint& endpoint)
{
    auto base=communication_config(endpoint.host,endpoint.port,endpoint.unit,endpoint.settings,endpoint.addresses,
        endpoint.receive_delimiter,endpoint.poll_interval_ms,endpoint.receive_mode);
    const auto& t=endpoint.transport;
    if(std::holds_alternative<Diagnostic>(base) || t==CommunicationTransport{})return base;
    if(!valid_transport(t))return error(ErrorCode::InvalidResource,"通信设备的本地地址、发送目标或串口参数无效。");
    const auto& s=t.serial;
    auto text=[](std::string_view value){return std::get<ConfigValue>(ConfigValue::string(value));};
    auto number=[](std::int64_t value){return ConfigValue::integer(value);};
    const auto& inner=std::get<ConfigValue>(base);
    std::vector<ConfigFieldValue> fields{
        {key<FieldId>("base"),inner}, {key<FieldId>("kind"),number(static_cast<int>(t.kind))},
        {key<FieldId>("local_host"),text(t.local_host)}, {key<FieldId>("local_port"),number(t.local_port)},
        {key<FieldId>("upload"),ConfigValue::boolean(t.upload)}, {key<FieldId>("port_name"),text(s.port)},
        {key<FieldId>("baud"),number(s.baud)}, {key<FieldId>("data_bits"),number(s.data_bits)},
        {key<FieldId>("stop_bits"),number(s.stop_bits)}, {key<FieldId>("parity"),text(std::string(1,s.parity))},
        {key<FieldId>("character_timeout_ms"),number(s.character_timeout_ms)}, {key<FieldId>("server_target"),text(t.server_target)},
        {key<FieldId>("server_target_port"),number(t.server_target_port)}};
    if(t.kind==CommunicationTransportKind::SimulatedController){
        auto c=controller_config(t.controller);
        if(auto* e=std::get_if<Diagnostic>(&c))return *e;
        auto& v=std::get<ConfigValue>(c);
        fields.push_back({key<FieldId>("controller"),v});
        return ConfigValue::record(transport_type(inner.type(),&v.type()),fields);
    }
    return ConfigValue::record(transport_type(inner.type()),fields);
}

Result<CommunicationEndpoint> communication_endpoint(const ResourceDefinition& resource)
{
    const auto invalid = [&](ErrorCode code, std::string message) {
        auto failure = error(code, std::move(message));
        failure.location.resource = resource.id;
        return failure;
    };
    const auto* device = std::get_if<DeviceResource>(&resource.location);
    if (resource.kind != ResourceKind::Device || !device) { return invalid(ErrorCode::ResourceKindMismatch, "Expected communication device resource."); }
    if (!is_communication_adapter(device->adapter)) { return invalid(ErrorCode::MissingCapability, "Unsupported communication adapter."); }
    const auto& config = device->configuration;
    if(config.type().schema_id() && config.type().schema_id()->text()=="visionpro.communication.transport"){
        const auto* base=config.field(key<FieldId>("base"));
        const auto* controller=config.field(key<FieldId>("controller"));
        if(!base || !base->type().schema_id() || base->type().schema_id()->text()!="visionpro.communication.endpoint" ||
            config.type()!=transport_type(base->type(),controller?&controller->type():nullptr))return invalid(ErrorCode::IncompatibleSchemaVersion,"通信传输配置版本不支持。");
        auto inner=resource;
        auto& d=std::get<DeviceResource>(inner.location);
        d.configuration=*base;
        // Base records use the existing byte/PLC schemas, retaining v1–v6 compatibility.
        d.adapter=key<SchemaId>(is_plc_communication_adapter(device->adapter.text()) ? modbus : tcp);
        auto parsed=communication_endpoint(inner);
        auto* endpoint=std::get_if<CommunicationEndpoint>(&parsed);
        if(!endpoint)return parsed;
        auto n=[&](std::string_view id){return *field(config,id).as_int64();};
        auto s=[&](std::string_view id){return *field(config,id).as_string();};
        const auto kind=n("kind"),local=n("local_port"),target=n("server_target_port"),baud=n("baud"),bits=n("data_bits"),
            stops=n("stop_bits"),gap=n("character_timeout_ms");
        auto parity=s("parity");
        if(kind<0 || kind>static_cast<int>(CommunicationTransportKind::SimulatedController) || local<0 || local>65535 ||
            target<0 || target>65535 || baud<=0 || baud>UINT32_MAX || bits<5 || bits>8 || stops<1 || stops>2 ||
            gap<1 || gap>60000 || parity.size()!=1)return invalid(ErrorCode::ConstraintViolation,"通信传输参数超出允许范围。");
        auto& t=endpoint->transport;
        t.kind=static_cast<CommunicationTransportKind>(kind);
        if((t.kind==CommunicationTransportKind::SimulatedController)!=(controller!=nullptr))return invalid(ErrorCode::InvalidResource,"控制器配置与设备类型不一致。");
        if(controller){
            auto c=controller_settings(*controller);
            if(auto* e=std::get_if<Diagnostic>(&c))return *e;
            t.controller=std::get<ControllerSettings>(std::move(c));
        }
        t.local_host=s("local_host"); t.local_port=static_cast<std::uint16_t>(local);
        t.server_target=s("server_target"); t.server_target_port=static_cast<std::uint16_t>(target);
        t.upload=*field(config,"upload").as_bool();
        t.serial={s("port_name"),static_cast<std::uint32_t>(baud),static_cast<unsigned>(bits),
            static_cast<unsigned>(stops),parity.front(),static_cast<std::uint32_t>(gap)};
        const auto id=device->adapter.text();
        if(!valid_transport(t) || (id==tcp && t.kind!=CommunicationTransportKind::TcpClient) ||
            (id=="visionpro.tcp.server" && t.kind!=CommunicationTransportKind::TcpServer) ||
            (id=="visionpro.udp" && t.kind!=CommunicationTransportKind::Udp) ||
            (id=="visionpro.serial" && t.kind!=CommunicationTransportKind::Serial) ||
            (id=="visionpro.modbus.serial" && t.kind!=CommunicationTransportKind::Serial) ||
            (id=="visionpro.controller.simulated" && t.kind!=CommunicationTransportKind::SimulatedController))
            return invalid(ErrorCode::InvalidResource,"通信协议与传输设置不符。");
        auto vendor=validate_vendor_endpoint(id,*endpoint);
        if(auto* d=std::get_if<Diagnostic>(&vendor))return invalid(d->code,d->message);
        return parsed;
    }
    const bool catalog = config.type() == catalog_type();
    const bool typed = config.type() == typed_policy_type();
    const bool extended = typed || config.type() == extended_policy_type();
    const bool policy = extended || config.type() == policy_type();
    const bool managed = config.type() == managed_config_type() || ((catalog || policy) && *field(config, "managed").as_bool());
    if (!managed && !catalog && !policy && config.type() != config_type()) {
        return invalid(ErrorCode::IncompatibleSchemaVersion, "Expected visionpro.communication.endpoint v1 through v6.");
    }
    auto result = at_resource(endpoint(*config.field(key<FieldId>("host"))->as_string(), *config.field(key<FieldId>("port"))->as_int64(),
        *config.field(key<FieldId>("unit"))->as_int64()), resource.id);
    if (auto* address = std::get_if<CommunicationEndpoint>(&result); address && managed) {
        address->settings = CommunicationSettings{*config.field(key<FieldId>("enabled"))->as_bool(),
            *config.field(key<FieldId>("auto_reconnect"))->as_bool()};
    }
    if (auto* target = std::get_if<CommunicationEndpoint>(&result); target && (catalog || policy)) {
        if (!managed && (*field(config,"enabled").as_bool() || *field(config,"auto_reconnect").as_bool())) {
            return invalid(ErrorCode::InvalidResource, "未托管的设备不能指定自动连接策略。");
        }
        const ConfigValue* rows = &field(config, "addresses");
        if (policy) {
            rows = rows->optional_value();
            if (extended && *field(config, "read_chunk").as_bool()) {
                if (device->adapter.text() != tcp || field(config, "receive_delimiter").optional_value()) {
                    return invalid(ErrorCode::InvalidResource, "按本次读取仅用于不带结束符的 TCP 设备。");
                }
                target->receive_mode = TcpReceiveMode::ReadChunk;
            }
            if (auto* delim = field(config, "receive_delimiter").optional_value()) {
                if (device->adapter.text() != tcp || !valid_delimiter(*delim->as_binary())) {
                    return invalid(ErrorCode::InvalidResource, "只有 TCP 设备能指定 1～256 字节的接收结束符。");
                }
                target->receive_mode = TcpReceiveMode::Delimiter;
                target->receive_delimiter = *delim->as_binary();
            }
            if (auto* ms = field(config, "poll_interval_ms").optional_value()) {
                if (!core::is_plc_communication_adapter(device->adapter.text()) || !valid_interval(*ms->as_int64())) {
                    return invalid(ErrorCode::ConstraintViolation, "只有 PLC 设备能指定 1～60000 ms 的轮询周期。");
                }
                target->poll_interval_ms = static_cast<std::uint32_t>(*ms->as_int64());
            }
        }
        if (!rows) {
            auto vendor=validate_vendor_endpoint(device->adapter.text(),*target);
            if(auto* d=std::get_if<Diagnostic>(&vendor))return invalid(d->code,d->message);
            return result;
        }
        if (!core::is_plc_communication_adapter(device->adapter.text())) { return invalid(ErrorCode::InvalidResource, "PLC 地址表要求 PLC 通信设备。"); }
        auto& items = target->addresses.emplace();
        std::set<PlcAddressId> ids;
        for (const auto& row : *rows->elements()) {
            auto parsed = IdFactory::parse<PlcAddressId>(*field(row,"id").as_string());
            if (auto failure = std::get_if<Diagnostic>(&parsed)) { return invalid(failure->code, failure->message); }
            auto id = std::get<PlcAddressId>(parsed);
            if (!ids.insert(id).second) { return invalid(ErrorCode::DuplicateIdentity, "PLC 地址项 ID 重复。"); }
            const auto f = *field(row,"function").as_int64(), addr = *field(row,"address").as_int64();
            const auto* limit = field(row,"response_timeout_ms").optional_value();
            const auto& name = *field(row,"name").as_string();
            if (name.empty() || name.find('\0') != std::string::npos || (f != 3 && f != 6 && (!typed || f != 16)) || addr < 0 || addr > 65535
                || (limit && (*limit->as_int64() < 1 || *limit->as_int64() > 60000))) {
                return invalid(ErrorCode::ConstraintViolation, "PLC 地址项字段无效。");
            }
            const auto quantity = extended ? *field(row, "quantity").as_int64() : 1;
            if (!valid_quantity(f, addr, quantity)) {
                return invalid(ErrorCode::ConstraintViolation, "PLC 连续寄存器数量或地址范围无效。");
            }
            const bool poll = policy && *field(row,"poll").as_bool();
            const bool dedup = policy && *field(row,"suppress_duplicates").as_bool();
            if ((poll && (f != 3 || !target->poll_interval_ms)) || (dedup && !poll && !(typed && field(row,"follows").optional_value()))) {
                return invalid(ErrorCode::ConstraintViolation, "轮询需要 FC03 地址及设备周期，去重需要启用该地址轮询。");
            }
            items.push_back({id, name, static_cast<PlcFunction>(f), static_cast<std::uint16_t>(addr),
                limit ? std::optional{static_cast<std::uint32_t>(*limit->as_int64())} : std::nullopt,
                poll ? target->poll_interval_ms : std::nullopt, dedup, static_cast<std::uint16_t>(quantity)});
            if (typed) {
                auto& item = items.back();
                const auto type = *field(row, "value_type").as_int64();
                const auto order = *field(row, "order").as_int64(), mode = *field(row,"serial_mode").as_int64();
                const auto* station = field(row, "station").optional_value();
                if (type < 0 || type > int(PlcValueType::String) || order < 0 || order > 3 || mode < 0 || mode > 1 ||
                    (station && (*station->as_int64() < 0 || *station->as_int64() > 255))) {
                    return invalid(ErrorCode::InvalidResource, "PLC 地址数据类型、字序、串行模式或站号无效。");
                }
                if (station) { item.unit = static_cast<std::uint8_t>(*station->as_int64()); }
                item.value_type = static_cast<PlcValueType>(type);
                item.order = static_cast<PlcByteOrder>(order);
                item.serial_mode = static_cast<PlcSerialMode>(mode);
                item.upload = *field(row,"upload").as_bool();
                item.string_nul = *field(row,"string_nul").as_bool();
                item.auto_group = *field(row,"auto_group").as_bool();
                item.area = *field(row,"area").as_string();
                auto encoding=*field(row,"encoding").as_int64();
                if(encoding<0||encoding>1)return invalid(ErrorCode::InvalidResource,"PLC 字符编码无效。");
                item.encoding=static_cast<PlcTextEncoding>(encoding);
                if (auto* parent = field(row,"follows").optional_value()) {
                    auto ref = IdFactory::parse<PlcAddressId>(*parent->as_string());
                    if (auto d = std::get_if<Diagnostic>(&ref)) { return invalid(d->code, d->message); }
                    item.follows = std::get<PlcAddressId>(ref);
                }
            }
        }
        auto valid = validate_plc_rows(items,target->unit);
        if (auto d = std::get_if<Diagnostic>(&valid)) { return invalid(d->code,d->message); }
    }
    if(auto* endpoint=std::get_if<CommunicationEndpoint>(&result)){
        auto vendor=validate_vendor_endpoint(device->adapter.text(),*endpoint);
        if(auto* d=std::get_if<Diagnostic>(&vendor))return invalid(d->code,d->message);
    }
    return result;
}

namespace detail {
struct CommunicationReceipt {
    std::weak_ptr<void> source;
    std::uint64_t generation, sequence;
    std::set<core::CommunicationEventId> responded; // Source state lock.
    std::shared_ptr<std::atomic_bool> peer_active;
    std::uint64_t peer{};
};
}
namespace {
struct EventInbox {
    static constexpr std::size_t capacity = 64;
    ResourceId device;
    std::deque<CommunicationEvent> queued;
    std::optional<Diagnostic> notice;
    std::stop_source stopped;
    std::uint64_t dropped{};
    bool reported_loss{};
    std::size_t responding{};
};
struct ReplyGuard { std::shared_ptr<EventInbox> source; const CommunicationEvent& event; core::CommunicationEventId rule; };
}

struct CommunicationLease::Connection {
    CommunicationEndpoint endpoint;
    std::atomic<bool> upload_enabled;
    bool plc;
    std::string adapter;
    detail::VendorSession vendor_session;
    RoutedTransport routed;
    SerialTransport serial_port;
    std::shared_ptr<SimulatedController> controller;
    bool controller_online{};
    detail::SerialChunkInput serial_chunk;
    std::deque<Bytes> uploaded_frames; // Pending node reads when upload owns the physical receive path.
    std::uint64_t missed_uploads{};
    bool routed_socket() const {
        return endpoint.transport.kind==CommunicationTransportKind::TcpServer || endpoint.transport.kind==CommunicationTransportKind::Udp;
    }
    bool physical_open() const {return socket!=INVALID_SOCKET || serial_port.is_open() || controller_online;}
    void configure_wire(Wire& w) {
        w.endpoint=&endpoint;w.routed=routed_socket()?&routed:nullptr;w.port=&serial_port;
        w.vendor_session=&vendor_session;
        if(vendor_session.epoch!=w.epoch)vendor_session=detail::VendorSession{w.epoch};
        w.plc_adapter=adapter;w.controller=controller.get();
    }
    std::timed_mutex mutex;
    SOCKET socket{INVALID_SOCKET};
    bool winsock_started{};
    std::uint16_t transaction{};
    TraceHub trace;
    std::mutex named_send_mutex;
    std::map<SendDefinitionId,NamedSendRecord> named_results;
    std::uint64_t named_epoch{};
    std::uint64_t socket_epoch{}; // Set under the socket mutex at each successful physical connection.
    std::stop_token socket_owner;
    detail::TcpFrameInput framing;
    detail::TcpFrameInput::Frame partial;
    std::shared_ptr<EventInbox> partial_source, buffered_source;

    // state_mutex protects intent and the recovery schedule. Never wait for socket I/O while holding it.
    mutable std::mutex state_mutex;
    std::condition_variable changed;
    CommunicationStatus state;
    std::stop_source generation;
    bool activated{};
    bool first_invalidated{};
    // 0 offline, 1 first connection in flight, 2 its success, 3+ later online epochs.
    std::atomic<std::uint64_t> output_stamp{};
    static constexpr std::uint64_t peer_bit=std::uint64_t{1}<<63;
    std::atomic<std::uint64_t> server_destination{};
    bool same_output(std::uint64_t ticket) const {
        return ticket&peer_bit ? server_destination.load()==ticket : output_stamp.load()==ticket;
    }
    void refresh_clients(){
        state.peer_count=routed.peer_count();
        const auto peer=routed.output_peer(endpoint.transport);
        server_destination.store(peer ? peer_bit|peer : 0);
    }
    std::optional<Clock::time_point> next_attempt;
    std::jthread worker;
    std::shared_ptr<EventInbox> events;
    std::uint64_t link_epoch{}, sequence{};
    std::size_t direct_readers{};
    bool manual_reader{};
    PlcAddressTable published_addresses;

    // Caller holds the state lock. A slow consumer never blocks device maintenance.
    void publish_event(CommunicationEventData data,std::uint64_t peer=0,std::shared_ptr<std::atomic_bool> active={},bool address_uploaded=false)
    {
        const bool upload=plc?address_uploaded:upload_enabled.load();
        if(upload){
            if(auto* bytes=std::get_if<Bytes>(&data))trace.record(socket_epoch,Kind::UploadedData,*bytes);
            else trace.record(socket_epoch,Kind::UploadedData,std::get<PlcPollUpdate>(data).bytes);
        }
        if(!events && upload_enabled){
            if(const auto* bytes=std::get_if<Bytes>(&data)){
                if(uploaded_frames.size()<EventInbox::capacity)uploaded_frames.push_back(*bytes);
                else ++missed_uploads;
                changed.notify_all();
            }
        }
        if (!events) { return; }
        ++sequence;
        if (events->queued.size() == EventInbox::capacity) { ++events->dropped; } // PLC polling keeps its period.
        else {
            auto receipt = std::make_shared<detail::CommunicationReceipt>(detail::CommunicationReceipt{events, link_epoch, sequence, {}});
            receipt->peer_active=std::move(active);
            receipt->peer=peer;
            events->queued.push_back({events->device, link_epoch, sequence, std::move(data), std::move(receipt),peer,upload});
        }
        changed.notify_all();
    }
    void invalidate_events(const Diagnostic& why)
    {
        uploaded_frames.clear();missed_uploads=0;
        if (events) {
            events->queued.clear();
            events->notice = why;
            // next() uses these two codes for its own wait/cancellation. A failed
            // device transaction is a source fault and must be visible to the dispatcher.
            if (why.code == ErrorCode::SourceTimedOut || why.code == ErrorCode::SourceCancelled) {
                auto& notice = *events->notice;
                if (!notice.external) {
                    notice.external = ExternalDiagnostic{key<SchemaId>(adapter), std::string(error_code_name(why.code)),
                        ExternalStatusDomain::Call, static_cast<std::int64_t>(why.code), ExternalCodeMapping::Mapped,
                        key<SchemaId>("visionpro.communication.runtime")};
                }
                notice.code = ErrorCode::SourceFailed;
            }
        }
    }
    bool current(const std::shared_ptr<EventInbox>& source, const CommunicationEvent& event) const
    {
        const auto& receipt = event.receipt;
        return source == events && !source->stopped.stop_requested() && state.phase == CommunicationPhase::Connected &&
            event.device == source->device && receipt && receipt->source.lock() == source && receipt->generation == link_epoch &&
            event.generation == link_epoch && event.sequence == receipt->sequence && event.peer_identity==receipt->peer &&
            (!receipt->peer_active || receipt->peer_active->load());
    }

    // All frame parsing and socket transfers are serialized by the I/O lock.
    // If disarmed in the middle of a frame, discard its remainder at the original boundary.
    Result<std::optional<Bytes>> parsed_frame(const std::shared_ptr<EventInbox>& reader, std::size_t& consumed)
    {
        for (;;) {
            // Bytes read ahead by a disarmed listener belong to that listener up to the frame boundary.
            if (!partial.partial() && framing.buffered()) { partial_source = buffered_source ? buffered_source : reader; }
            const auto outcome = framing.consume(partial, CommunicationLease::max_payload_size, consumed);
            if (outcome == detail::TcpFrameInput::Result::NeedBytes) { return std::optional<Bytes>{}; }
            if (outcome == detail::TcpFrameInput::Result::TooLong) {
                const auto size = static_cast<std::uint32_t>(partial.bytes.size() - partial.matched);
                return protocol_error(tcp, "tcp.frame_length", size, "TCP payload exceeds 64 KiB.");
            }
            auto bytes = std::move(partial.bytes);
            partial = {};
            const bool deliver = partial_source == reader;
            partial_source.reset();
            if (deliver) { return std::optional{std::move(bytes)}; }
        }
    }
    struct Poll {
        PlcAddressItem item;
        PlcPollStatus status;
        Bytes previous; // Last successful sample in this connection, including across a valid PLC exception.
        Clock::time_point due;
        bool upload{};
        std::chrono::milliseconds interval() const { return std::chrono::milliseconds{*item.poll_interval_ms}; }
    };
    std::vector<std::shared_ptr<Poll>> polls; // Protected by state_mutex, including each result and due time.

    void configure_polling(const PlcAddressTable& table)
    {
        if (!plc) { return; }
        const std::lock_guard lock(state_mutex);
        published_addresses = table;
        if(events){
            for(auto& pending:events->queued){
                const auto* sample=std::get_if<PlcPollUpdate>(&pending.data);
                if(!sample || !pending.uploaded)continue;
                if(!table || std::ranges::none_of(*table,[&](const auto& row){return row.id==sample->address && row.upload;}))
                    pending.uploaded=false;
            }
        }
        std::vector<std::shared_ptr<Poll>> next;
        if (table) {
            for (const auto& row : *table) {
                if (row.function != PlcFunction::ReadHolding || (!row.poll_interval_ms && !row.follows)) { continue; }
                const auto retained = std::ranges::find_if(polls, [&](const auto& p) {
                    const auto& old = p->item;
                    auto named = row;
                    named.name = old.name;
                    named.upload=old.upload;
                    return named == old;
                });
                if (retained != polls.end()) { (*retained)->upload=row.upload; next.push_back(*retained); }
                else {
                    next.push_back(std::make_shared<Poll>(Poll{row, PlcPollStatus{row.id}, {},
                        row.follows ? Clock::time_point::max() : Clock::now() + std::chrono::milliseconds{*row.poll_interval_ms},row.upload}));
                }
            }
        }
        if (next == polls) { return; }
        polls.swap(next);
        if (activated && state.phase != CommunicationPhase::Disabled) { start_worker(); }
        changed.notify_all();
    }

    // Call under state_mutex. No old-generation value may be displayed or used for deduplication.
    void invalidate_polls(const std::optional<Diagnostic>& failure)
    {
        for (auto& poll : polls) {
            poll->status.value.reset();
            poll->status.bytes.clear();
            poll->status.sampled_at.reset();
            poll->previous.clear();
            poll->status.error = failure;
        }
    }

    Connection(CommunicationEndpoint target, std::string adapter_id)
        : endpoint(std::move(target)), upload_enabled(endpoint.transport.upload), plc(is_plc_communication_adapter(adapter_id)), adapter(std::move(adapter_id)),
          serial_chunk(std::chrono::milliseconds{endpoint.transport.serial.character_timeout_ms}),
          framing(endpoint.receive_delimiter.value_or(Bytes{}))
    {
        if(endpoint.transport.kind==CommunicationTransportKind::SimulatedController)controller=std::make_shared<SimulatedController>(endpoint.transport.controller);
        if (!endpoint.settings->enabled) { state.phase = CommunicationPhase::Disabled; }
    }
    ~Connection()
    {
        {
            std::lock_guard lock(state_mutex);
            generation.request_stop();
            worker.request_stop();
        }
        changed.notify_all();
        if (worker.joinable()) { worker.join(); }
        close_socket();
        if (winsock_started) { WSACleanup(); }
    }
    void close_socket() noexcept
    {
        server_destination.store(0);routed.clear();serial_port.close();serial_chunk.clear();
        if(controller_online){controller->disconnect();controller_online=false;}
        framing.clear();
        partial = {};
        partial_source.reset();
        buffered_source.reset();
        if (socket != INVALID_SOCKET) { closesocket(socket); socket = INVALID_SOCKET; }
    }

    Check connect_if_needed(const Deadline& deadline)
    {
        if (socket_owner != deadline.connection) { close_socket(); socket_owner = deadline.connection; }
        if (physical_open()) { return std::monostate{}; }
        if(controller){controller->connect();controller_online=true;return std::monostate{};}
        if(endpoint.transport.kind==CommunicationTransportKind::Serial)return serial_port.open(endpoint.transport.serial);
        if (!winsock_started) {
            WSADATA data{};
            const int status = WSAStartup(MAKEWORD(2, 2), &data);
            if (status != 0) { return socket_error("WSAStartup", status); }
            winsock_started = true;
        }
        const bool udp=endpoint.transport.kind==CommunicationTransportKind::Udp;
        socket = ::socket(AF_INET, udp?SOCK_DGRAM:SOCK_STREAM, udp?IPPROTO_UDP:IPPROTO_TCP);
        if (socket == INVALID_SOCKET) { return socket_error("socket", WSAGetLastError()); }
        u_long nonblocking = 1;
        if (ioctlsocket(socket, FIONBIO, &nonblocking) != 0) { return socket_error("ioctlsocket", WSAGetLastError()); }
        sockaddr_in address{};
        address.sin_family = AF_INET;
        if(routed_socket()){
            address.sin_port=htons(endpoint.transport.local_port);
            InetPtonA(AF_INET,endpoint.transport.local_host.c_str(),&address.sin_addr);
            if(::bind(socket,reinterpret_cast<const sockaddr*>(&address),sizeof(address)))return socket_error("bind",WSAGetLastError());
            if(!udp && ::listen(socket,SOMAXCONN))return socket_error("listen",WSAGetLastError());
            return std::monostate{};
        }
        address.sin_port = htons(endpoint.port);
        InetPtonA(AF_INET, endpoint.host.c_str(), &address.sin_addr);
        if (::connect(socket, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0) { return std::monostate{}; }
        const auto status = WSAGetLastError();
        if (status != WSAEWOULDBLOCK && status != WSAEINPROGRESS) { return socket_error("connect", status); }
        auto ready = wait_socket(socket, true, deadline);
        if (auto* failure = std::get_if<Diagnostic>(&ready)) { return *failure; }
        int pending{}, length = sizeof(pending);
        if (getsockopt(socket, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&pending), &length) != 0) {
            return socket_error("getsockopt(SO_ERROR)", WSAGetLastError());
        }
        if (pending != 0) { return socket_error("connect", pending); }
        return std::monostate{};
    }

    void transport_failure(const std::stop_token& owner, const Diagnostic& failure)
    {
        // Called with exclusive socket access, including closure of partial wire frames.
        close_socket();
        std::lock_guard state_lock(state_mutex);
        if (generation.get_token() != owner || owner.stop_requested()) { return; }
        first_invalidated = true;
        output_stamp.store(0);
        invalidate_polls(failure);
        invalidate_events(failure);
        if (state.phase == CommunicationPhase::Connected) {
            state.reconnect_attempts = 0;
            // Operations already queued on this managed socket must not cross an unexpected reconnect.
            generation.request_stop(); generation = std::stop_source{};
        }
        state.last_error = failure;
        if (activated && endpoint.settings->auto_reconnect) {
            const auto count = state.reconnect_attempts;
            next_attempt = Clock::now() + (count == 0 ? 1s : count == 1 ? 2s : 5s);
            state.phase = CommunicationPhase::Reconnecting;
        } else {
            next_attempt.reset();
            state.phase = CommunicationPhase::Offline;
        }
        changed.notify_all();
    }

    Check open_transport(const Deadline& deadline)
    {
        if (auto failure = deadline.interrupted()) { return *failure; }
        auto result = connect_if_needed(deadline);
        if (auto* failure = std::get_if<Diagnostic>(&result)) {
            transport_failure(deadline.connection, *failure);
            return result;
        }
        std::lock_guard state_lock(state_mutex);
        if (deadline.connection.stop_requested()) {
            close_socket();
            return error(ErrorCode::SourceCancelled, "Connection superseded before becoming ready.");
        }
        if (state.phase != CommunicationPhase::Connected) {
            ++link_epoch;
            socket_epoch = link_epoch == 1 && !first_invalidated ? 2 : link_epoch + 2;
            {
                std::lock_guard history(named_send_mutex);
                named_epoch=socket_epoch;
                named_results.clear();
            }
            output_stamp.store(socket_epoch);
            for (auto& poll : polls) { poll->due = poll->item.follows ? Clock::time_point::max() : Clock::now() + poll->interval(); }
        }
        state.phase = CommunicationPhase::Connected;
        state.last_error.reset();
        next_attempt.reset();
        changed.notify_all();
        return result;
    }

    // The recovery worker performs only FC03. Foreground operations use this same socket mutex and transaction sequence.
    void poll_once(const std::shared_ptr<Poll>& poll, std::stop_token owner, std::stop_token stop)
    {
        std::unique_lock io(mutex, std::try_to_lock);
        if (!io.owns_lock()) { return; } // Let an in-flight user transaction finish before trying this item again.
        const auto current = [&] {
            return !stop.stop_requested() && !owner.stop_requested() && state.phase == CommunicationPhase::Connected &&
                generation.get_token() == owner && std::ranges::find(polls, poll) != polls.end();
        };
        std::shared_ptr<EventInbox> poll_source;
        std::vector<std::shared_ptr<Poll>> group{poll};
        auto first_address = unsigned(poll->item.address);
        const auto stride=plc_address_stride(adapter,poll->item);
        auto end_address = first_address + poll->item.quantity/stride;
        {
            const std::lock_guard gate(state_mutex);
            if (!current() || !physical_open() || socket_owner != owner) { return; }
            poll_source = events;
            if (poll->item.auto_group) {
                // Extend only across touching ranges which share the same device transaction parameters.
                bool extended;
                do {
                    extended = false;
                    for (const auto& candidate : polls) {
                        const auto& a=candidate->item;
                        if (!a.auto_group || std::ranges::find(group,candidate)!=group.end() ||
                            a.poll_interval_ms!=poll->item.poll_interval_ms || a.response_timeout_ms!=poll->item.response_timeout_ms ||
                            a.unit.value_or(endpoint.unit)!=poll->item.unit.value_or(endpoint.unit) ||
                            a.area!=poll->item.area || a.value_type!=poll->item.value_type || a.serial_mode!=poll->item.serial_mode) continue;
                        const unsigned begin=a.address, end=begin+a.quantity/stride;
                        if (begin>end_address || end<first_address || (std::max(end_address,end)-std::min(first_address,begin))*stride>plc_read_limit(adapter)) continue;
                        first_address=std::min(first_address,begin);
                        end_address=std::max(end_address,end);
                        group.push_back(candidate);
                        extended=true;
                    }
                } while (extended);
            }
            const auto leaders = group.size();
            for (const auto& row : polls) {
                if (!row->item.follows) continue;
                if (std::any_of(group.begin(),group.begin()+leaders,[&](const auto& leader){ return row->item.follows==leader->item.id; })) {
                    group.push_back(row);
                }
            }
        }
        const auto reply_ms = poll->item.response_timeout_ms.value_or(1000);
        Wire wire{socket, {Clock::now() + 1s + std::chrono::milliseconds{reply_ms}, stop, owner}, trace, socket_epoch};
        configure_wire(wire);
        auto result = [&]() -> Result<Bytes> {
            try { return register_block_transaction(wire, ++transaction, poll->item.unit.value_or(endpoint.unit), static_cast<std::uint16_t>(first_address),
                static_cast<std::uint16_t>((end_address-first_address)*stride), {}, reply_ms, {}, poll->item.serial_mode,&poll->item); }
            catch (...) { return error(ErrorCode::ExecutionBoundaryFailure, "PLC 轮询未能完成本次读取。"); }
        }();
        if (const auto* failure = std::get_if<Diagnostic>(&result); failure && !wire.valid_exception) {
            transport_failure(owner, *failure);
            return;
        }
        const std::lock_guard gate(state_mutex);
        // A publication may have replaced this address while the old response was on the wire.
        if (!current()) { return; }
        const auto sampled = std::chrono::system_clock::now();
        const auto next_due = Clock::now() + poll->interval();
        for (const auto& member : group) {
            if (std::ranges::find(polls, member) == polls.end()) continue;
            if (!member->item.follows) member->due = next_due;
            auto& status = member->status;
            if (const auto* failure = std::get_if<Diagnostic>(&result)) {
                status.value.reset();
                status.bytes.clear();
                status.sampled_at.reset();
                status.error = *failure;
                continue;
            }
            const auto& raw = std::get<Bytes>(result);
            const auto begin = raw.begin() + 2*stride*(member->item.address-first_address);
            Bytes bytes(begin,begin+2*member->item.quantity);
            const auto value = bytes.size()==2 ? std::optional{word(bytes.data())} : std::nullopt;
            ++status.reads;
            if (!member->item.suppress_duplicates || member->previous!=bytes) {
                ++status.updates;
                if (events == poll_source) { publish_event(PlcPollUpdate{member->item.id,value,bytes},0,{},member->upload); }
            }
            member->previous = bytes;
            status.bytes = std::move(bytes);
            status.value = value;
            status.sampled_at = sampled;
            status.error.reset();
        }
    }

    Result<std::optional<RoutedMessage>> read_packet(const std::shared_ptr<EventInbox>& reader)
    {
        if(endpoint.transport.kind==CommunicationTransportKind::TcpServer)
            return routed.server_receive(socket,endpoint,reader,trace,socket_epoch);
        if(endpoint.transport.kind==CommunicationTransportKind::Udp)
            return routed.udp_receive(socket,endpoint,reader,trace,socket_epoch);
        if(controller){
            if(auto bytes=controller->next_input()){
                trace.record(socket_epoch,Kind::ReceiveBytes,*bytes);
                return std::optional<RoutedMessage>{{std::move(*bytes),0,{}}};
            }
            return std::optional<RoutedMessage>{};
        }
        if(!framing.buffered()){
            auto buf=framing.buffer();
            if(serial_port.is_open()){
                if(endpoint.receive_mode==TcpReceiveMode::ReadChunk) {
                    if(auto complete=serial_chunk.take(Clock::now()))
                        return std::optional<RoutedMessage>{{std::move(*complete),0,{}}};
                }
                auto result=serial_port.read(buf);
                if(auto* e=std::get_if<Diagnostic>(&result))return *e;
                const auto n=std::get<std::size_t>(result);
                if(n)trace.record(socket_epoch,Kind::ReceiveBytes,buf.first(n));
                if(endpoint.receive_mode==TcpReceiveMode::ReadChunk){
                    if(n && !serial_chunk.append(buf.first(n),Clock::now(),CommunicationLease::max_payload_size))
                        return error(ErrorCode::SizeOverflow,"串口报文超过 64 KiB。");
                    return std::optional<RoutedMessage>{};
                }
                if(!n)return std::optional<RoutedMessage>{};
                framing.filled(n);
            }else{
                const int n=recv(socket,reinterpret_cast<char*>(buf.data()),static_cast<int>(buf.size()),0);
                if(n<=0){
                    const int code=n==0?0:WSAGetLastError();
                    if(n<0 && code==WSAEWOULDBLOCK)return std::optional<RoutedMessage>{};
                    return socket_error("event receive",code);
                }
                trace.record(socket_epoch,Kind::ReceiveBytes,buf.first(n));framing.filled(n);
            }
            buffered_source=reader;
        }
        std::size_t consumed{};
        auto parsed=parsed_frame(reader,consumed);
        if(auto* e=std::get_if<Diagnostic>(&parsed))return *e;
        auto& data=std::get<std::optional<Bytes>>(parsed);
        if(data)return std::optional<RoutedMessage>{{std::move(*data),0,{}}};
        return std::optional<RoutedMessage>{};
    }

    bool receive_events(const std::shared_ptr<EventInbox>& source, std::stop_token owner)
    {
        std::unique_lock io(mutex, std::try_to_lock);
        if (!io.owns_lock()) { return false; }
        std::unique_lock gate(state_mutex);
        if (events != source || (!source && !upload_enabled) || state.phase != CommunicationPhase::Connected ||
            owner.stop_requested() || socket_owner != owner || !physical_open()) { return false; }
        if(endpoint.transport.kind!=CommunicationTransportKind::TcpClient || upload_enabled){
            auto packet=read_packet(source);
            if(auto* e=std::get_if<Diagnostic>(&packet)){gate.unlock();transport_failure(owner,*e);return false;}
            refresh_clients();
            auto& message=std::get<std::optional<RoutedMessage>>(packet);
            if(!message)return false;
            trace.record(socket_epoch,Kind::ReceiveFrame,message->data);
            publish_event(std::move(message->data),message->peer,std::move(message->active));
            return true;
        }
        // Perform at most one nonblocking recv per pass, then release the socket for ordinary sends.
        if (!framing.buffered()) {
            auto buffer = framing.buffer();
            const int n = recv(socket, reinterpret_cast<char*>(buffer.data()), static_cast<int>(buffer.size()), 0);
            if (n <= 0) {
                const int code = n == 0 ? 0 : WSAGetLastError();
                if (n < 0 && code == WSAEWOULDBLOCK) { return false; }
                gate.unlock();
                transport_failure(owner, socket_error("event receive", code));
                return false;
            }
            trace.record(socket_epoch, Kind::ReceiveBytes, buffer.first(n));
            framing.filled(static_cast<std::size_t>(n));
            buffered_source = source;
        }
        while (framing.buffered() && source->queued.size() < EventInbox::capacity) {
            std::size_t consumed{};
            auto frame = parsed_frame(source, consumed);
            if (auto failure = std::get_if<Diagnostic>(&frame)) {
                gate.unlock();
                transport_failure(owner, *failure);
                return false;
            }
            auto& bytes = std::get<std::optional<Bytes>>(frame);
            if (bytes) { trace.record(socket_epoch, Kind::ReceiveFrame, *bytes); publish_event(std::move(*bytes)); }
        }
        return true;
    }

    void monitor(std::stop_token stop)
    {
        std::unique_lock state_lock(state_mutex);
        while (!stop.stop_requested()) {
            if (next_attempt) {
                const auto when = *next_attempt;
                if (when > Clock::now()) { changed.wait_until(state_lock, when); continue; }
                const auto owner = generation.get_token();
                next_attempt.reset();
                if (state.phase == CommunicationPhase::Reconnecting) { ++state.reconnect_attempts; }
                state.phase = CommunicationPhase::Connecting;
                state_lock.unlock();
                {
                    std::lock_guard io(mutex);
                    (void)open_transport({Clock::now() + 1s, {}, owner});
                }
                state_lock.lock();
            } else if (state.phase == CommunicationPhase::Connected && (events || upload_enabled) && !plc) {
                // Keep unread bytes in the decoder and socket until the consumer makes room.
                // No socket lock is held while waiting. An unread FIN is observed once reads resume.
                if (events && events->queued.size() == EventInbox::capacity) { changed.wait(state_lock); continue; }
                const auto source = events;
                const auto owner = generation.get_token();
                state_lock.unlock();
                const bool read = receive_events(source, owner);
                state_lock.lock();
                if (!read && !stop.stop_requested() && state.phase == CommunicationPhase::Connected && events == source) {
                    const auto wait=endpoint.transport.kind==CommunicationTransportKind::Serial ? 1ms :
                        controller ? std::max(1ms,std::chrono::ceil<std::chrono::milliseconds>(std::chrono::microseconds{endpoint.transport.controller.poll_us})) : 10ms;
                    changed.wait_for(state_lock, wait);
                }
            } else if (state.phase == CommunicationPhase::Connected) {
                const auto now = Clock::now();
                const auto first = std::ranges::min_element(polls, {}, [](const auto& p) { return p->due; });
                if (first != polls.end() && (*first)->due <= now) {
                    const auto poll = *first;
                    const auto owner = generation.get_token();
                    poll->due = now + 10ms; // Retry briefly when a node already owns the socket.
                    state_lock.unlock();
                    poll_once(poll, owner, stop);
                    state_lock.lock();
                    continue;
                }
                // Detect idle FIN/RST without sending bytes or consuming the next node's response.
                if (first != polls.end() && (*first)->due <= now + 200ms) {
                    // wait_until needs its own time point: publication can remove the selected item during the wait.
                    const auto when = (*first)->due;
                    changed.wait_until(state_lock, when);
                    continue;
                }
                if (changed.wait_for(state_lock, 200ms) != std::cv_status::timeout) { continue; }
                const auto owner = generation.get_token();
                state_lock.unlock();
                {
                    std::unique_lock io(mutex, std::try_to_lock);
                    if(io.owns_lock() && endpoint.transport.kind==CommunicationTransportKind::TcpServer && socket!=INVALID_SOCKET &&
                        socket_owner==owner && !owner.stop_requested()){
                        auto result=routed.accept_clients(socket,endpoint);
                        if(auto* e=std::get_if<Diagnostic>(&result))transport_failure(owner,*e);
                        else {const std::lock_guard update(state_mutex);refresh_clients();}
                    }
                    if (io.owns_lock() && endpoint.transport.kind==CommunicationTransportKind::TcpClient && socket != INVALID_SOCKET && socket_owner == owner && !owner.stop_requested() && !framing.buffered()) {
                        char byte{};
                        const int result = recv(socket, &byte, 1, MSG_PEEK);
                        const int code = result == SOCKET_ERROR ? WSAGetLastError() : 0;
                        if (result == 0 || (result == SOCKET_ERROR && code != WSAEWOULDBLOCK)) {
                            transport_failure(owner, socket_error("idle connection", code));
                        }
                    }
                }
                state_lock.lock();
            } else {
                changed.wait(state_lock);
            }
        }
    }

    void start_worker()
    {
        if (!worker.joinable()) {
            worker = std::jthread([this](std::stop_token stop) {
                try { monitor(stop); }
                catch (...) {
                    std::lock_guard state_lock(state_mutex);
                    if (!stop.stop_requested()) { state.phase = CommunicationPhase::Offline; first_invalidated = true; output_stamp.store(0); }
                    changed.notify_all();
                }
            });
        }
    }

    void activate()
    {
        std::lock_guard lock(state_mutex);
        if (activated) { return; }
        if (state.phase != CommunicationPhase::Disabled) {
            start_worker();
            next_attempt = Clock::now();
            state.phase = CommunicationPhase::Connecting;
            if (!link_epoch && !first_invalidated) { output_stamp.store(1); }
            changed.notify_all();
        }
        activated = true;
    }

    Check connect(std::chrono::milliseconds timeout, std::stop_token stop)
    {
        if (timeout < 1ms || timeout > 60s) { return error(ErrorCode::ConstraintViolation, "Connection timeout must be 1..60000 ms."); }
        if (stop.stop_requested()) { return error(ErrorCode::SourceCancelled, "Connection cancelled."); }
        Deadline deadline{Clock::now() + timeout, stop};
        {
            std::lock_guard lock(state_mutex);
            if (state.phase == CommunicationPhase::Connected) { return std::monostate{}; }
            if (generation.stop_requested()) { generation = std::stop_source{}; }
            start_worker();
            activated = true;
            deadline.connection = generation.get_token();
            next_attempt.reset();
            state.phase = CommunicationPhase::Connecting;
            changed.notify_all();
        }
        std::unique_lock io(mutex, std::defer_lock);
        while (!io.try_lock_for(deadline.slice())) {
            if (auto failure = deadline.interrupted()) { return *failure; }
        }
        if (auto failure = deadline.interrupted()) {
            if (!deadline.connection.stop_requested() && !physical_open()) { transport_failure(deadline.connection, *failure); }
            return *failure;
        }
        return open_transport(deadline);
    }

    void disconnect()
    {
        std::jthread retired_worker;
        {
            std::lock_guard lock(state_mutex);
            activated = true;
            state.phase = CommunicationPhase::Disabled;
            state.peer_count=0;
            first_invalidated = true;
            output_stamp.store(0);
            invalidate_polls({});
            invalidate_events(error(ErrorCode::InputUnavailable, "通信设备已停用，等待人工连接。"));
            generation.request_stop();
            next_attempt.reset();
            state.reconnect_attempts = 0;
            state.last_error.reset();
            worker.request_stop();
            retired_worker = std::move(worker);
        }
        changed.notify_all();
        {
            std::lock_guard io(mutex);
            // A newer explicit connect may already have replaced the cancelled generation.
            if (socket_owner.stop_requested() || !physical_open()) {
                close_socket();
                if (winsock_started) { WSACleanup(); winsock_started = false; }
            }
        }
        // Retire the worker outside both locks, even when obsolete nodes still retain a lease.
    }

    std::optional<Diagnostic> validate(Operation operation, std::chrono::milliseconds timeout) const
    {
        const bool modbus_operation = operation == Operation::ReadRegister || operation == Operation::WriteRegister;
        if (plc != modbus_operation) { return error(ErrorCode::ResourceKindMismatch, "Communication node and device adapter do not match."); }
        if (timeout < 1ms || timeout > 60s) { return error(ErrorCode::ConstraintViolation, "Communication timeout must be 1..60000 ms."); }
        return {};
    }

    Check write_value(const PlcAddressItem& item,const PlcValue& value,std::chrono::milliseconds timeout,
        std::stop_token stop,std::uint64_t epoch=0,bool manual=false,NamedSendRecord* record=nullptr)
    {
        if(item.function==PlcFunction::ReadHolding)return error(ErrorCode::InvalidResource,"不能写入只读 PLC 地址。");
        auto encoded=encode_plc_value(item,value);
        if(auto* failure=std::get_if<Diagnostic>(&encoded))return *failure;
        if(record) record->body=std::get<Bytes>(encoded);
        return run<std::monostate>(Operation::WriteRegister,timeout,stop,[&](Wire& wire){
            wire.named_send=record;
            return write_plc_transaction(wire,++transaction,endpoint.unit,item,std::get<Bytes>(encoded));
        },nullptr,epoch,manual?&item:nullptr);
    }

    template<class T, class Action> Result<T> run(Operation operation, std::chrono::milliseconds timeout,
        std::stop_token stop, Action action, const ReplyGuard* reply = nullptr, std::uint64_t output = 0,
        const PlcAddressItem* manual_address = nullptr)
    {
        if (auto failure = validate(operation, timeout)) { return *failure; }
        Deadline deadline{Clock::now() + timeout, stop};
        struct ResponseActivity {
            Connection& connection;
            EventInbox* source{};
            ~ResponseActivity() {
                if (source) {
                    const std::lock_guard lock(connection.state_mutex);
                    --source->responding;
                    connection.changed.notify_all();
                }
            }
        } activity{*this};
        {
            std::unique_lock gate(state_mutex);
            if (output && (!same_output(output) || state.phase != CommunicationPhase::Connected)) {
                return error(ErrorCode::ResourceVersionMismatch, "本次操作使用的设备连接已失效。");
            }
            if (reply) {
                if (!current(reply->source, reply->event)) { return error(ErrorCode::ResourceVersionMismatch, "事件不属于当前连接或已撤防。"); }
                if (!reply->event.receipt->responded.insert(reply->rule).second) { return error(ErrorCode::DuplicateResult, "本事件已经尝试过此规则的响应。"); }
                deadline.subscription = reply->source->stopped.get_token();
                activity.source = reply->source.get();
                ++activity.source->responding;
            }
            if (state.phase == CommunicationPhase::Disabled) { return error(ErrorCode::InputUnavailable, "Communication device is disabled."); }
            deadline.connection = generation.get_token();
            while (state.phase == CommunicationPhase::Connecting || state.phase == CommunicationPhase::Reconnecting) {
                if (auto failure = deadline.interrupted()) { return *failure; }
                changed.wait_for(gate, deadline.slice());
            }
            if (auto failure = deadline.interrupted()) { return *failure; }
            if (state.phase != CommunicationPhase::Connected) {
                return error(ErrorCode::InputUnavailable, "Managed communication device is offline.");
            }
        }
        std::unique_lock lock(mutex, std::defer_lock);
        while (!lock.try_lock_for(deadline.slice())) {
            if (auto failure = deadline.interrupted()) { return *failure; }
        }
        if (auto failure = deadline.interrupted()) { return *failure; }
        if (reply) {
            const std::lock_guard gate(state_mutex);
            if (!current(reply->source, reply->event) || !physical_open() || socket_owner != deadline.connection) {
                return error(ErrorCode::ResourceVersionMismatch, "事件原连接已失效，未发送响应。");
            }
        } else if (output) {
            if (!same_output(output) || !physical_open() || socket_owner != deadline.connection) {
                return error(ErrorCode::ResourceVersionMismatch, "本次操作使用的连接已断开，未转交给新连接。");
            }
        } else {
            if (!physical_open() || socket_owner != deadline.connection) {
                return error(ErrorCode::InputUnavailable, "Connection changed while waiting for access.");
            }
        }
        if (manual_address) {
            const std::lock_guard gate(state_mutex);
            if (!published_addresses || !std::ranges::any_of(*published_addresses, [&](const PlcAddressItem& row) {
                return row.id == manual_address->id && row.function == manual_address->function &&
                    row.address == manual_address->address && row.quantity == manual_address->quantity && row.response_timeout_ms == manual_address->response_timeout_ms &&
                    row.unit == manual_address->unit && row.order == manual_address->order && row.value_type == manual_address->value_type &&
                    row.area == manual_address->area && row.serial_mode == manual_address->serial_mode &&
                    row.encoding==manual_address->encoding && row.string_nul==manual_address->string_nul;
            })) { return error(ErrorCode::ResourceVersionMismatch, "PLC 地址表已更改，请按当前发布的地址重新打开调试窗口。"); }
        }
        Wire wire{socket, deadline, trace, socket_epoch};
        configure_wire(wire);
        if(reply)wire.peer=reply->event.peer_identity;
        else if(output&peer_bit)wire.peer=output&~peer_bit;
        Result<T> result = [&]() -> Result<T> {
            try { return action(wire); }
            catch (...) { return error(ErrorCode::ExecutionBoundaryFailure, "Communication operation could not finish."); }
        }();
        if (auto* failure = std::get_if<Diagnostic>(&result)) {
            const bool clean_interrupt = (failure->code == ErrorCode::SourceCancelled || failure->code == ErrorCode::SourceTimedOut)
                && !wire.sent && !wire.received;
            const bool peer_failure=routed_socket() && operation==Operation::Send;
            if (!wire.valid_exception && !clean_interrupt && !peer_failure) { transport_failure(deadline.connection, *failure); }
            const bool uncertain_write = (operation == Operation::Send || operation == Operation::WriteRegister)
                && wire.sent && !wire.rejected;
            if (uncertain_write || (operation == Operation::Receive && wire.received)) {
                if (!failure->external) {
                    // An application deadline or stop token has no native socket status.
                    // Keep its original error when promoting the diagnostic to an unknown outcome.
                    failure->external = ExternalDiagnostic{key<SchemaId>(plc ? modbus : tcp),
                        std::string(error_code_name(failure->code)), ExternalStatusDomain::Call,
                        static_cast<std::int64_t>(failure->code), ExternalCodeMapping::Mapped,
                        key<SchemaId>("visionpro.communication.runtime")};
                }
                failure->message += uncertain_write ? " The transmitted operation has no confirmed outcome."
                    : " The interrupted stream already consumed bytes from the frame.";
                failure->code = ErrorCode::ExternalEffectUnknown;
            }
        }
        return result;
    }
};

CommunicationLease::CommunicationLease(ResourceReference ref, std::string display_name, std::shared_ptr<Connection> connection,
    std::shared_ptr<const std::vector<PlcAddressItem>> addresses)
    : ResourceLease(std::move(ref)), display_name_(std::move(display_name)), connection_(std::move(connection)), addresses_(std::move(addresses)) {}
CommunicationLease::~CommunicationLease() = default;
struct CommunicationEventStream::Impl {
    std::weak_ptr<CommunicationLease::Connection> connection;
    std::shared_ptr<EventInbox> source;
};
CommunicationEventStream::CommunicationEventStream(std::unique_ptr<Impl> implementation) : impl_(std::move(implementation)) {}
CommunicationEventStream::~CommunicationEventStream() { stop(); }

Result<std::shared_ptr<CommunicationEventStream>> CommunicationLease::arm_events()
{
    auto source = std::make_shared<EventInbox>(EventInbox{reference().id});
    auto stream = std::shared_ptr<CommunicationEventStream>(new CommunicationEventStream(
        std::make_unique<CommunicationEventStream::Impl>(CommunicationEventStream::Impl{connection_, source})));
    const std::lock_guard gate(connection_->state_mutex);
    if (connection_->events || connection_->direct_readers) {
        return at_resource<std::shared_ptr<CommunicationEventStream>>(error(ErrorCode::QueueConsumerConflict,
            connection_->events?"此设备正由接收事件监听。":connection_->manual_reader?"请先结束调试窗口的手工接收。":"请等待接收节点结束本次读取。"), reference().id);
    }
    connection_->events = source;
    connection_->uploaded_frames.clear();
    connection_->missed_uploads=0;
    connection_->activated = true;
    if (connection_->state.phase == CommunicationPhase::Disabled) {
        source->notice = error(ErrorCode::InputUnavailable, "通信设备已停用，等待人工连接。");
    } else {
        connection_->start_worker();
        if (connection_->state.phase == CommunicationPhase::Offline) {
            connection_->state.phase = CommunicationPhase::Connecting;
            connection_->next_attempt = Clock::now();
        }
    }
    connection_->changed.notify_all();
    return stream;
}

Result<CommunicationEvent> CommunicationEventStream::next(std::chrono::milliseconds timeout, std::stop_token stop)
{
    const auto& source = impl_->source;
    const auto fail = [&](Diagnostic failure) -> Result<CommunicationEvent> { failure.location.resource = source->device; return failure; };
    if (timeout < 0ms || timeout > 60s) { return fail(error(ErrorCode::ConstraintViolation, "事件等待时限必须为 0～60000 ms。")); }
    const auto c = impl_->connection.lock();
    if (!c) { return fail(error(ErrorCode::SourceCancelled, "设备事件入口已关闭。")); }
    const Deadline deadline{Clock::now() + timeout, stop};
    std::unique_lock gate(c->state_mutex);
    for (;;) {
        if (stop.stop_requested() || c->events != source || source->stopped.stop_requested()) { return fail(error(ErrorCode::SourceCancelled, "事件等待已取消。")); }
        if (source->notice) {
            auto failure = std::move(*source->notice);
            source->notice.reset();
            return fail(std::move(failure));
        }
        if (source->dropped && (!source->reported_loss || source->queued.empty())) {
            const auto dropped = std::exchange(source->dropped, 0);
            source->reported_loss = true;
            return fail(error(ErrorCode::QueueFull, "设备事件队列已满，未收录 " + std::to_string(dropped) + " 条新事件。"));
        }
        if (!source->queued.empty()) {
            const bool resume_tcp = !c->plc && source->queued.size() == EventInbox::capacity;
            auto event = std::move(source->queued.front());
            source->queued.pop_front();
            source->reported_loss = false;
            if (resume_tcp) { c->changed.notify_all(); }
            if(!c->current(source,event))continue;
            return event;
        }
        if (auto failure = deadline.interrupted()) { return fail(*failure); }
        c->changed.wait_for(gate, deadline.slice());
    }
}

bool CommunicationEventStream::current(const CommunicationEvent& event) const
{
    return while_current(event, {});
}
bool CommunicationEventStream::while_current(const CommunicationEvent& event, const std::function<void()>& admit) const
{
    const auto c = impl_->connection.lock();
    if (!c) { return false; }
    const std::lock_guard gate(c->state_mutex);
    if (!c->current(impl_->source, event)) { return false; }
    if (admit) { admit(); }
    return true;
}

Check CommunicationEventStream::respond_raw(const CommunicationEvent& event, CommunicationEventId rule, const Bytes& payload,
    std::chrono::milliseconds timeout, std::stop_token stop)
{
    const auto c = impl_->connection.lock();
    if (!c) { return at_resource<std::monostate>(error(ErrorCode::SourceCancelled, "设备事件入口已关闭。"), impl_->source->device); }
    if (payload.size() > CommunicationLease::max_payload_size) { return at_resource<std::monostate>(error(ErrorCode::SizeOverflow, "TCP 响应超过 64 KiB。"), impl_->source->device); }
    const ReplyGuard guard{impl_->source, event, rule};
    return at_resource(c->run<std::monostate>(Operation::Send, timeout, stop,
        [&](Wire& wire) { return wire.send_all(payload); }, &guard), impl_->source->device);
}
Check CommunicationEventStream::respond_register(const CommunicationEvent& event, CommunicationEventId rule,
    std::uint16_t address, std::uint16_t value, std::chrono::milliseconds timeout, std::stop_token stop,
    std::optional<std::uint32_t> response_timeout_ms)
{
    const auto c = impl_->connection.lock();
    if (!c) { return at_resource<std::monostate>(error(ErrorCode::SourceCancelled, "设备事件入口已关闭。"), impl_->source->device); }
    if (response_timeout_ms && (*response_timeout_ms < 1 || *response_timeout_ms > 60000)) {
        return at_resource<std::monostate>(error(ErrorCode::ConstraintViolation, "PLC 应答超时必须为 1～60000 ms。"), impl_->source->device);
    }
    const ReplyGuard guard{impl_->source, event, rule};
    return at_resource(c->run<std::monostate>(Operation::WriteRegister, timeout, stop, [&](Wire& wire) -> Check {
        const auto result = register_transaction(wire, ++c->transaction, c->endpoint.unit, address, value, response_timeout_ms);
        if (const auto* failure = std::get_if<Diagnostic>(&result)) { return *failure; }
        return std::monostate{};
    }, &guard), impl_->source->device);
}
Check CommunicationEventStream::respond_plc(const CommunicationEvent& event, CommunicationEventId rule,
    const PlcAddressItem& item, const PlcValue& value, std::chrono::milliseconds timeout, std::stop_token stop)
{
    const auto c = impl_->connection.lock();
    if (!c || item.function == PlcFunction::ReadHolding) { return error(ErrorCode::InputUnavailable,"设备已关闭或不是写地址。"); }
    auto encoded = encode_plc_value(item,value);
    if(auto* d=std::get_if<Diagnostic>(&encoded)) return *d;
    const ReplyGuard guard{impl_->source,event,rule};
    return at_resource(c->run<std::monostate>(Operation::WriteRegister,timeout,stop,[&](Wire& wire) {
        return write_plc_transaction(wire,++c->transaction,c->endpoint.unit,item,std::get<Bytes>(encoded));
    },&guard),impl_->source->device);
}
void CommunicationEventStream::stop()
{
    const auto c = impl_->connection.lock();
    if (!c) { return; }
    const auto& source = impl_->source;
    std::unique_lock gate(c->state_mutex);
    source->stopped.request_stop();
    if (c->events == source) { c->events.reset(); }
    source->queued.clear();
    c->changed.notify_all();
    c->changed.wait(gate, [&] { return !source->responding; });
}
const std::string& CommunicationLease::display_name() const noexcept { return display_name_; }
bool CommunicationLease::is_modbus() const noexcept { return connection_->plc; }
void CommunicationLease::prepare_output() const
{
    auto& c = *connection_;
    const std::lock_guard gate(c.state_mutex);
    if (c.worker.joinable() || c.state.phase == CommunicationPhase::Disabled) { return; }
    c.start_worker();
    c.changed.notify_all();
}
bool CommunicationLease::shares_connection(const CommunicationLease& other) const noexcept
{ return connection_ == other.connection_; }
CommunicationOutputEpoch CommunicationLease::output_epoch(bool include_first_connection) const noexcept
{
    const auto value = connection_->output_stamp.load();
    if (value == 1) { return include_first_connection ? CommunicationOutputEpoch{2, true} : CommunicationOutputEpoch{}; }
    return {value, false};
}
CommunicationOutputEpoch CommunicationLease::destination_epoch(bool include_first_connection) const noexcept
{
    if(connection_->endpoint.transport.kind==CommunicationTransportKind::TcpServer)
        return {connection_->server_destination.load(),false};
    return output_epoch(include_first_connection);
}
Check CommunicationLease::output_raw(std::uint64_t epoch, const Bytes& bytes, std::stop_token stop) const
{
    if (epoch < 2 || bytes.size() > max_payload_size) {
        return at_resource<std::monostate>(error(ErrorCode::ConstraintViolation, "无有效目标连接或 TCP 通知超长。"), reference().id);
    }
    return at_resource(connection_->run<std::monostate>(Operation::Send, 1s, stop,
        [&](Wire& wire) { return wire.send_all(bytes); }, nullptr, epoch), reference().id);
}
Check CommunicationLease::output_register(std::uint64_t epoch, const PlcAddressItem& address, std::uint16_t value,
    std::stop_token stop) const
{
    if (epoch < 2 || address.function != PlcFunction::WriteSingle) {
        return at_resource<std::monostate>(error(ErrorCode::ConstraintViolation, "无有效目标连接或目标非 FC06 写入地址。"), reference().id);
    }
    const auto timeout = std::chrono::milliseconds{address.response_timeout_ms.value_or(1000)};
    return at_resource(connection_->run<std::monostate>(Operation::WriteRegister, timeout, stop,
        [&](Wire& wire) -> Check {
            const auto result = register_transaction(wire, ++connection_->transaction, address.unit.value_or(connection_->endpoint.unit), address.address,
                value, address.response_timeout_ms,&address);
            if (const auto* d = std::get_if<Diagnostic>(&result)) { return *d; }
            return std::monostate{};
        }, nullptr, epoch), reference().id);
}
Check CommunicationLease::output_plc(std::uint64_t epoch,const PlcAddressItem& item,const PlcValue& value,std::stop_token stop) const
{
    if(epoch<2)return error(ErrorCode::InputUnavailable,"通知的目标连接已失效。");
    return at_resource(connection_->write_value(item,value,std::chrono::milliseconds{item.response_timeout_ms.value_or(1000)},stop,epoch),reference().id);
}
Check CommunicationLease::debug_write_plc(std::uint64_t epoch,const PlcAddressItem& item,const PlcValue& value,std::chrono::milliseconds timeout,std::stop_token stop) const
{
    if(epoch<2)return error(ErrorCode::InputUnavailable,"需要已连接的 PLC 写地址。");
    return at_resource(connection_->write_value(item,value,timeout,stop,epoch,true),reference().id);
}
Check CommunicationLease::write_plc(const PlcAddressItem& item,const PlcValue& value,std::chrono::milliseconds timeout,std::stop_token stop,NamedSendRecord* record) const
{
    return at_resource(connection_->write_value(item,value,timeout,stop,0,false,record),reference().id);
}
Result<std::uint16_t> CommunicationLease::read_register(const PlcAddressItem& item,std::chrono::milliseconds timeout,std::stop_token stop) const
{
    if(item.quantity!=1 || item.function!=PlcFunction::ReadHolding) return error(ErrorCode::InvalidResource,"节点需要单个可读寄存器。");
    return at_resource(connection_->run<std::uint16_t>(Operation::ReadRegister,timeout,stop,[&](Wire& wire)->Result<std::uint16_t> {
        auto data=register_block_transaction(wire,++connection_->transaction,item.unit.value_or(connection_->endpoint.unit),item.address,1,
            {},item.response_timeout_ms,{},item.serial_mode,&item);
        if(auto* d=std::get_if<Diagnostic>(&data)) return *d;
        return word(std::get<Bytes>(data).data());
    }),reference().id);
}
std::shared_ptr<const CommunicationLease> CommunicationLease::borrow(std::string display_name)
{
    return std::shared_ptr<const CommunicationLease>(new CommunicationLease(reference(), std::move(display_name), connection_, addresses_));
}
std::shared_ptr<SimulatedController> CommunicationLease::simulated_controller() const {return connection_->controller;}
std::shared_ptr<const CommunicationLease> CommunicationLease::borrow(std::string name, const PlcAddressTable& addresses)
{
    auto pinned = addresses ? std::make_shared<const std::vector<PlcAddressItem>>(*addresses) : nullptr;
    return std::shared_ptr<const CommunicationLease>(new CommunicationLease(reference(), std::move(name), connection_, std::move(pinned)));
}
Result<PlcAddressItem> CommunicationLease::resolve_address(PlcAddressId id, PlcFunction function) const
{
    if (addresses_) {
        const auto found = std::ranges::find(*addresses_, id, &PlcAddressItem::id);
        if (found != addresses_->end()) {
            if (found->function == function && is_modbus()) { return *found; }
            return at_resource<PlcAddressItem>(error(ErrorCode::ResourceKindMismatch, "PLC 地址项功能码不匹配：" + id.to_string()), reference().id);
        }
    }
    return at_resource<PlcAddressItem>(error(ErrorCode::ResourceNotFound, "当前设备的地址表找不到所选项目：" + id.to_string()), reference().id);
}
void CommunicationLease::activate() { connection_->activate(); }
void CommunicationLease::configure_polling(const PlcAddressTable& table) { connection_->configure_polling(table); }
void CommunicationLease::set_upload_enabled(bool enabled)
{
    const std::lock_guard lock(connection_->state_mutex);
    if (connection_->upload_enabled.exchange(enabled) == enabled) { return; }
    connection_->uploaded_frames.clear();
    connection_->missed_uploads=0;
    if (!enabled && connection_->events) {
        for (auto& pending:connection_->events->queued) { pending.uploaded=false; }
    }
    if (enabled && connection_->activated && connection_->state.phase!=CommunicationPhase::Disabled) {
        connection_->start_worker();
    }
    connection_->changed.notify_all();
}
std::vector<PlcPollStatus> CommunicationLease::poll_status() const
{
    const std::lock_guard lock(connection_->state_mutex);
    std::vector<PlcPollStatus> result;
    result.reserve(connection_->polls.size());
    for (const auto& poll : connection_->polls) {
        auto& status = result.emplace_back(poll->status);
        if (status.error) { status.error->location.resource = reference().id; }
    }
    return result;
}
Check CommunicationLease::connect(std::chrono::milliseconds timeout, std::stop_token stop)
{ return at_resource(connection_->connect(timeout, stop), reference().id); }
void CommunicationLease::disconnect() { connection_->disconnect(); }
CommunicationStatus CommunicationLease::status() const
{
    std::lock_guard lock(connection_->state_mutex);
    auto result = connection_->state;
    result.transport=connection_->endpoint.transport.kind;
    if (result.last_error) { result.last_error->location.resource = reference().id; }
    return result;
}

Result<std::shared_ptr<CommunicationLease>> open_communication(const ResourceDefinition& resource)
{
    auto target = communication_endpoint(resource);
    if (auto* failure = std::get_if<Diagnostic>(&target)) { return *failure; }
    const std::string adapter(std::get<DeviceResource>(resource.location).adapter.text());
    auto endpoint = std::get<CommunicationEndpoint>(std::move(target));
    if(!endpoint.settings || (is_byte_communication_adapter(adapter) &&
        endpoint.transport.kind!=CommunicationTransportKind::SimulatedController && endpoint.receive_mode==TcpReceiveMode::Unspecified)) {
        auto failure=error(ErrorCode::InvalidResource,"设备尚未明确连接策略或线路收包方式，请先迁移。");
        failure.location.resource=resource.id;
        return failure;
    }
    if(endpoint.transport.kind==CommunicationTransportKind::SimulatedController) {
        const auto issues=controller_issues(endpoint.transport.controller);
        if(!issues.empty()) {
            auto issue=error(ErrorCode::InvalidResource,issues.front());
            issue.location.resource=resource.id;
            return issue;
        }
    }
    auto addresses = std::move(endpoint.addresses);
    endpoint.addresses.reset();
    auto connection = std::make_shared<CommunicationLease::Connection>(std::move(endpoint), adapter);
    connection->configure_polling(addresses); // Prepare the schedule without connecting or creating a thread.
    auto pinned = addresses ? std::make_shared<const std::vector<PlcAddressItem>>(std::move(*addresses)) : nullptr;
    return std::shared_ptr<CommunicationLease>(new CommunicationLease({resource.id, ResourceKind::Device, {}},
        resource.name, std::move(connection), std::move(pinned)));
}

Check CommunicationLease::send_frame(const Bytes& payload, std::chrono::milliseconds timeout, std::stop_token stop) const
{
    if (payload.size() > max_payload_size) {
        return at_resource<std::monostate>(error(ErrorCode::SizeOverflow, "TCP frame exceeds the 64 KiB payload limit."), reference().id);
    }
    auto result = connection_->run<std::monostate>(Operation::Send, timeout, stop, [&](Wire& wire) -> Check {
        return write_message(wire, payload);
    });
    return at_resource(std::move(result), reference().id);
}

void CommunicationLease::finish_named_send(NamedSendRecord record,const Check& result) const
{
    const std::lock_guard lock(connection_->named_send_mutex);
    if(record.connection && record.connection!=connection_->named_epoch) return;
    record.time=std::chrono::system_clock::now();
    if(const auto* issue=std::get_if<Diagnostic>(&result)) record.failure=*issue;
    connection_->named_results.insert_or_assign(record.definition,std::move(record));
}
std::optional<NamedSendRecord> CommunicationLease::named_send_result(SendDefinitionId id,bool clear) const
{
    const std::lock_guard lock(connection_->named_send_mutex);
    const auto it=connection_->named_results.find(id);
    if(it==connection_->named_results.end()) return {};
    if(clear) {connection_->named_results.erase(it);return {};}
    return it->second;
}
Check CommunicationLease::send_raw(const Bytes& payload, std::chrono::milliseconds timeout, std::stop_token stop,NamedSendRecord* record) const
{
    if(record) record->body=payload;
    if (payload.size() > max_payload_size) {
        return at_resource<std::monostate>(error(ErrorCode::SizeOverflow, "TCP payload exceeds the 64 KiB limit."), reference().id);
    }
    if (payload.empty()) {
        if (auto failure = connection_->validate(Operation::Send, timeout)) { return at_resource<std::monostate>(*failure, reference().id); }
        {
            std::lock_guard lock(connection_->state_mutex);
            if (connection_->state.phase == CommunicationPhase::Disabled) {
                return at_resource<std::monostate>(error(ErrorCode::InputUnavailable, "Communication device is disabled."), reference().id);
            }
        }
        if (stop.stop_requested()) {
            return at_resource<std::monostate>(error(ErrorCode::SourceCancelled, "Communication operation cancelled."), reference().id);
        }
        return std::monostate{};
    }
    return at_resource(connection_->run<std::monostate>(Operation::Send, timeout, stop,
        [&](Wire& wire) { wire.named_send=record; return wire.send_all(payload); }), reference().id);
}

Result<Bytes> CommunicationLease::receive_frame(std::chrono::milliseconds timeout, std::stop_token stop) const
{ return receive_impl(0, timeout, stop); }

Result<Bytes> CommunicationLease::receive_impl(std::uint64_t epoch, std::chrono::milliseconds timeout, std::stop_token stop) const
{
    {
        const std::lock_guard gate(connection_->state_mutex);
        if (connection_->events || connection_->manual_reader || (epoch && connection_->direct_readers)) {
            return at_resource<Bytes>(error(ErrorCode::QueueConsumerConflict,connection_->events?"此设备正由接收事件监听。":
                connection_->manual_reader?"此设备正由调试窗口手工接收。":"请等待接收节点结束本次读取。"),reference().id);
        }
        if (epoch) { connection_->manual_reader = true; }
        ++connection_->direct_readers;
    }
    struct ReleaseReader {
        Connection& connection;
        bool manual;
        ~ReleaseReader() {
            const std::lock_guard gate(connection.state_mutex);
            --connection.direct_readers;
            if (manual) { connection.manual_reader = false; }
        }
    } reservation{*connection_, epoch != 0};
    if(connection_->upload_enabled){
        if(auto issue=connection_->validate(Operation::Receive,timeout))return at_resource<Bytes>(*issue,reference().id);
        const Deadline deadline{Clock::now()+timeout,stop};
        connection_->activate();
        std::unique_lock gate(connection_->state_mutex);
        const auto token=connection_->generation.get_token();
        for(;;){
            if (!connection_->upload_enabled) { break; }
            if(auto failure=deadline.interrupted())return at_resource<Bytes>(*failure,reference().id);
            if (!epoch && !token.stop_requested() && (connection_->state.phase==CommunicationPhase::Connecting ||
                connection_->state.phase==CommunicationPhase::Reconnecting)) {
                connection_->changed.wait_for(gate,deadline.slice());continue;
            }
            if(connection_->state.phase!=CommunicationPhase::Connected || token.stop_requested() ||
                (epoch && connection_->output_stamp.load()!=epoch))return at_resource<Bytes>(error(ErrorCode::InputUnavailable,"上传设备连接已改变。"),reference().id);
            if(!connection_->uploaded_frames.empty()){
                auto data=std::move(connection_->uploaded_frames.front());connection_->uploaded_frames.pop_front();return data;
            }
            if(auto lost=std::exchange(connection_->missed_uploads,0))return at_resource<Bytes>(
                error(ErrorCode::QueueFull,"上传期间节点未取走 "+std::to_string(lost)+" 条新报文。"),reference().id);
            connection_->changed.wait_for(gate,deadline.slice());
        }
    }
    auto result = connection_->run<Bytes>(Operation::Receive, timeout, stop, [&](Wire& wire) -> Result<Bytes> {
        for (;;) {
            if (auto failure = wire.deadline.interrupted()) { return *failure; }
            if(connection_->endpoint.transport.kind!=CommunicationTransportKind::TcpClient){
                auto parsed=connection_->read_packet({});
                if(auto* e=std::get_if<Diagnostic>(&parsed))return *e;
                auto& frame=std::get<std::optional<RoutedMessage>>(parsed);
                if(frame){wire.trace.record(wire.epoch,Kind::ReceiveFrame,frame->data);return std::move(frame->data);}
                std::this_thread::sleep_for(1ms);continue;
            }
            auto parsed = connection_->parsed_frame({}, wire.received);
            if (auto failure = std::get_if<Diagnostic>(&parsed)) { return *failure; }
            auto& frame = std::get<std::optional<Bytes>>(parsed);
            if (frame) {
                if (auto failure = wire.deadline.interrupted()) { return *failure; }
                wire.trace.record(wire.epoch, Kind::ReceiveFrame, *frame);
                return std::move(*frame);
            }
            auto read = wire.read_some(connection_->framing.buffer());
            if (auto issue = std::get_if<Diagnostic>(&read)) { return *issue; }
            connection_->framing.filled(std::get<std::size_t>(read));
            connection_->buffered_source.reset();
        }
    }, nullptr, epoch);
    return at_resource(std::move(result), reference().id);
}

std::shared_ptr<CommunicationMonitor> CommunicationLease::monitor() const
{ return std::shared_ptr<CommunicationMonitor>(new CommunicationMonitor(connection_->trace.subscribe())); }

Check CommunicationLease::debug_send(std::uint64_t epoch, const Bytes& bytes, std::chrono::milliseconds timeout, std::stop_token stop) const
{
    if (epoch < 2) { return at_resource<std::monostate>(error(ErrorCode::InputUnavailable, "设备未连接，未发送。"), reference().id); }
    if (bytes.empty() || bytes.size() > max_payload_size) {
        return at_resource<std::monostate>(error(ErrorCode::ConstraintViolation, "原始试发不可为空，报文正文最长 65536 字节。"), reference().id);
    }
    return at_resource(connection_->run<std::monostate>(Operation::Send, timeout, stop,
        [&](Wire& wire) { return write_message(wire, bytes); }, nullptr, epoch), reference().id);
}
Result<Bytes> CommunicationLease::debug_receive(std::uint64_t epoch, std::chrono::milliseconds timeout, std::stop_token stop) const
{
    if (epoch < 2) { return at_resource<Bytes>(error(ErrorCode::InputUnavailable, "设备未连接，未读取。"), reference().id); }
    return receive_impl(epoch, timeout, stop);
}
Result<Bytes> CommunicationLease::debug_read_block(std::uint64_t epoch, PlcAddressId address,
    std::chrono::milliseconds timeout, std::stop_token stop) const
{
    if (epoch < 2) { return at_resource<Bytes>(error(ErrorCode::InputUnavailable, "设备未连接，未读取寄存器。"), reference().id); }
    auto pinned = resolve_address(address, PlcFunction::ReadHolding);
    if (auto* failure = std::get_if<Diagnostic>(&pinned)) { return *failure; }
    const auto& item = std::get<PlcAddressItem>(pinned);
    return at_resource(connection_->run<Bytes>(Operation::ReadRegister, timeout, stop, [&](Wire& wire) {
        return register_block_transaction(wire, ++connection_->transaction, item.unit.value_or(connection_->endpoint.unit), item.address,
            item.quantity, {}, item.response_timeout_ms, {}, item.serial_mode,&item);
    }, nullptr, epoch, &item), reference().id);
}

Result<std::uint16_t> CommunicationLease::debug_register(std::uint64_t epoch, core::PlcAddressId address,
    std::optional<std::uint16_t> write, std::chrono::milliseconds timeout, std::stop_token stop) const
{
    if (epoch < 2) { return at_resource<std::uint16_t>(error(ErrorCode::InputUnavailable, "设备未连接，未访问寄存器。"), reference().id); }
    const auto pinned = resolve_address(address, write ? PlcFunction::WriteSingle : PlcFunction::ReadHolding);
    if (const auto issue = std::get_if<Diagnostic>(&pinned)) { return *issue; }
    const auto& item = std::get<PlcAddressItem>(pinned);
    if (item.quantity != 1) { return at_resource<std::uint16_t>(error(ErrorCode::InvalidResource, "标量读取不能使用多寄存器地址。"), reference().id); }
    return at_resource(connection_->run<std::uint16_t>(write ? Operation::WriteRegister : Operation::ReadRegister, timeout, stop,
        [&](Wire& wire) { return register_transaction(wire, ++connection_->transaction, item.unit.value_or(connection_->endpoint.unit),
            item.address, write, item.response_timeout_ms,&item); }, nullptr, epoch, &item), reference().id);
}

Result<std::uint16_t> CommunicationLease::read_register(std::uint16_t address,
    std::chrono::milliseconds timeout, std::stop_token stop, std::optional<std::uint32_t> response_timeout_ms) const
{
    if (response_timeout_ms && (*response_timeout_ms < 1 || *response_timeout_ms > 60000)) {
        return at_resource<std::uint16_t>(error(ErrorCode::ConstraintViolation, "PLC 应答超时必须为 1～60000 ms。"), reference().id);
    }
    auto result = connection_->run<std::uint16_t>(Operation::ReadRegister, timeout, stop, [&](Wire& wire) {
        return register_transaction(wire, ++connection_->transaction, connection_->endpoint.unit, address, {}, response_timeout_ms);
    });
    return at_resource(std::move(result), reference().id);
}

Check CommunicationLease::write_register(std::uint16_t address, std::uint16_t value,
    std::chrono::milliseconds timeout, std::stop_token stop, std::optional<std::uint32_t> response_timeout_ms) const
{
    if (response_timeout_ms && (*response_timeout_ms < 1 || *response_timeout_ms > 60000)) {
        return at_resource<std::monostate>(error(ErrorCode::ConstraintViolation, "PLC 应答超时必须为 1～60000 ms。"), reference().id);
    }
    auto result = connection_->run<std::monostate>(Operation::WriteRegister, timeout, stop, [&](Wire& wire) -> Check {
        const auto result = register_transaction(wire, ++connection_->transaction, connection_->endpoint.unit, address, value, response_timeout_ms);
        if (const auto* failure = std::get_if<Diagnostic>(&result)) { return *failure; }
        return std::monostate{};
    });
    return at_resource(std::move(result), reference().id);
}
} // namespace visionpro::infrastructure
