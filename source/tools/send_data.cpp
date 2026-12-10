#include "send_data.hpp"
#include "communication_worker.hpp"

#include <visionpro/core/runtime_id_factory.hpp>
#include <visionpro/core/schema_id_factory.hpp>
#include <visionpro/core/shared_data.hpp>
#include <visionpro/infrastructure/communication.hpp>
#include <visionpro/infrastructure/plc_address.hpp>

#include <charconv>

namespace visionpro::tools::send_data {
namespace {
using namespace core;
using Check = Result<std::monostate>;

template<SchemaIdentity Id> Id key(std::string_view id)
{ return std::get<Id>(SchemaIdFactory::parse<Id>(id)); }

Diagnostic error(ErrorCode code, std::string message)
{ return {code, Severity::Error, {}, std::move(message)}; }

DataValue text(std::string_view s) { return std::get<DataValue>(DataValue::string(s)); }

std::string value_summary(const DataValue& value)
{
    if (const auto* s = value.as_string()) { return *s; }
    if (const auto* n = value.as_int64()) { return std::to_string(*n); }
    if (const auto* n = value.as_float64()) {
        char buffer[64];
        const auto rendered = std::to_chars(std::begin(buffer), std::end(buffer), *n);
        return {buffer, rendered.ptr};
    }
    std::string list = "[";
    bool first = true;
    for (const auto& item : *value.elements()) {
        if (!first) { list += ", "; }
        first = false;
        list += value_summary(item);
    }
    return list + "]";
}

struct Receipt {
    std::string_view destination;
    std::vector<DataValue> targets;
    std::vector<DataValue> items;
    std::optional<DataValue> bytes;
    std::int64_t skipped{};

    void note(std::string_view row, std::string_view target, std::string_view state, std::string_view summary)
    {
        items.push_back(std::get<DataValue>(DataValue::record(receipt_item_type(), {
            {key<FieldId>("row_id"), text(row)}, {key<FieldId>("target"), text(target)},
            {key<FieldId>("state"), text(state)}, {key<FieldId>("summary"), text(summary)}})));
        if (state == "skipped") { ++skipped; }
        else if (state != "empty") { targets.push_back(text(target)); }
    }

    Result<DataValue> value() const
    {
        const auto payload = bytes ? DataValue::some(*bytes) : DataValue::none(DataType::binary());
        const auto count = bytes ? DataValue::some(DataValue::integer(static_cast<std::int64_t>(bytes->as_binary()->size())))
                                 : DataValue::none(DataType::integer());
        return DataValue::record(receipt_type(), {
            {key<FieldId>("destination"), text(destination)},
            {key<FieldId>("targets"), std::get<DataValue>(DataValue::list(DataType::string(), targets))},
            {key<FieldId>("payload"), payload}, {key<FieldId>("bytes_sent"), count},
            {key<FieldId>("items"), std::get<DataValue>(DataValue::list(receipt_item_type(), items))}});
    }
};

Check send_device(const Configuration& settings, const InvocationContextData& call, const PreparedSend& prepared,
    Receipt& receipt, std::stop_token stop)
{
    receipt.destination = "device";
    const auto* lease = call.resources.empty() ? nullptr :
        dynamic_cast<const infrastructure::CommunicationLease*>(call.resources.front().lease.get());
    const bool modbus = settings.device_mode == DeviceMode::ModbusSingleRegister;
    if (!lease || lease->is_modbus() != modbus) {
        auto issue = error(ErrorCode::ResourceKindMismatch, "关联设备与发送协议不匹配，请重新选择设备。");
        if (!call.resources.empty()) { issue.location.resource = call.resources.front().lease->reference().id; }
        return issue;
    }
    const auto& name = lease->display_name();
    const auto row = settings.rows.empty() ? std::string_view{"template"} : settings.rows.front().id.text();
    std::uint16_t address{};
    std::optional<infrastructure::PlcAddressItem> item;
    if (modbus) {
        auto choice = infrastructure::plc_address_selection(call.configuration.data().parameters);
        if (auto error = std::get_if<Diagnostic>(&choice)) { return *error; }
        if (const auto& id = std::get<std::optional<PlcAddressId>>(choice)) {
            auto resolved = lease->resolve_write_address(*id);
            if (auto error = std::get_if<Diagnostic>(&resolved)) { return *error; }
            address = std::get<infrastructure::PlcAddressItem>(resolved).address;
            item = std::get<infrastructure::PlcAddressItem>(resolved);
        } else return error(ErrorCode::InvalidResource,"请选择方案中的 PLC 写地址项。");
    }
    if (!prepared.message) {
        receipt.note(row, name, "skipped", "无有效数据，未发送");
        return std::monostate{};
    }
    const auto timeout = std::chrono::milliseconds{settings.timeout_ms};
    const auto& fixed=call.configuration.data();
    infrastructure::NamedSendRecord record{*fixed.send_definition,fixed.workflow,call.identity,{},
        item ? name+" / "+item->name+" ("+std::to_string(address)+")" : name,modbus};
    if (modbus) {
        const auto& v=*prepared.message;
        const infrastructure::PlcValue value=v.as_string()?infrastructure::PlcValue{*v.as_string()}:
            v.as_float64()?infrastructure::PlcValue{*v.as_float64()}:infrastructure::PlcValue{*v.as_int64()};
        auto wrote = lease->write_plc(*item,value,timeout,stop,&record);
        lease->finish_named_send(std::move(record),wrote);
        if (auto* issue = std::get_if<Diagnostic>(&wrote)) { return *issue; }
        receipt.note(row, name, "sent", std::string(item && item->function==infrastructure::PlcFunction::WriteMultiple?"块写已确认，地址 ":"FC06 已确认，地址 ") + std::to_string(address) + "，值 " + (v.as_string() ? *v.as_string() : v.as_float64() ? std::to_string(*v.as_float64()) : std::to_string(*v.as_int64())));
    } else {
        const auto& bytes = *prepared.message->as_binary();
        auto wrote = lease->send_raw(bytes, timeout, stop,&record);
        lease->finish_named_send(std::move(record),wrote);
        if (auto* issue = std::get_if<Diagnostic>(&wrote)) { return *issue; }
        receipt.bytes = prepared.message;
        receipt.note(row, name, bytes.empty() ? "empty" : "sent", std::to_string(bytes.size()) + " 字节");
    }
    return std::monostate{};
}

Result<CorrelationId> invocation_correlation(const ToolInvocationIdentity& id)
{
    const auto& call = id.invocation;
    auto label = id.session.to_string() + "/" + std::to_string(call.workflow_run.value()) + "/" +
        call.node.to_string() + "/" + std::to_string(call.scope.value()) + "/" + std::to_string(call.invocation.value());
    return RuntimeIdFactory::correlation(key<CorrelationDomainId>("visionpro.invocation"), label);
}

Check send_queues(const InvocationContextData& call, const PreparedSend& prepared, Receipt& receipt, std::stop_token stop)
{
    receipt.destination = "queue";
    const auto correlation = prepared.correlation ? Result<CorrelationId>{*prepared.correlation} : invocation_correlation(call.identity);
    if (const auto* issue = std::get_if<Diagnostic>(&correlation)) { return *issue; }
    const auto& targets = call.configuration.data().shared_targets;
    std::vector<const DataQueueDefinition*> queues;
    for (const auto& target : targets) {
        const auto* queue = call.shared_data->queue_definition(std::get<QueueId>(target));
        if (!queue) { return error(ErrorCode::InvalidQueue, "找不到目标队列。"); }
        queues.push_back(queue);
    }
    std::string delivered;
    for (std::size_t i = 0; i < queues.size(); ++i) {
        const auto& queue = *queues[i];
        if (!prepared.message) {
            receipt.note(queue.id.to_string(), queue.name, "skipped", "必需字段缺值，整条消息未入队");
            continue;
        }
        auto sent = call.shared_data->send(queue.id, *prepared.message, std::get<CorrelationId>(correlation),
            operation_key(call.identity), stop);
        if (auto* issue = std::get_if<Diagnostic>(&sent)) {
            issue->location.queue = queue.id;
            issue->message += " 失败目标 " + queue.name + " (" + queue.id.to_string() + ")。";
            if (!delivered.empty()) { issue->message += " 已入队 " + delivered + "。"; }
            if (i + 1 < queues.size()) {
                issue->message += " 未尝试";
                for (auto j = i + 1; j < queues.size(); ++j) { issue->message += " " + queues[j]->name + " (" + queues[j]->id.to_string() + ")"; }
            }
            return *issue;
        }
        const auto message = std::get<QueueMessage>(sent).id.to_string();
        if (!delivered.empty()) { delivered += "，"; }
        delivered += queue.name + " (" + queue.id.to_string() + ") / " + message;
        receipt.note(queue.id.to_string(), queue.name, "enqueued", "消息 ID " + message);
    }
    return std::monostate{};
}

Check write_variables(const Configuration& settings, const InvocationContextData& call, const PreparedSend& prepared,
    Receipt& receipt, std::stop_token stop)
{
    receipt.destination = "global_variables";
    const auto& targets = call.configuration.data().shared_targets;
    std::vector<GlobalWrite> writes;
    for (std::size_t i = 0; i < targets.size(); ++i) {
        const auto id = std::get<VariableId>(targets[i]);
        const auto* definition = call.shared_data->variable_definition(id);
        if (!definition) { return error(ErrorCode::InvalidGlobalVariable, "找不到目标变量。"); }
        const auto& row = settings.rows[i];
        if (const auto& value = prepared.variables[i]) {
            writes.push_back({id, *value});
            receipt.note(row.id.text(), definition->name, "updated", value_summary(*value));
        } else { receipt.note(row.id.text(), definition->name, "skipped", "本轮未更新"); }
    }
    if (stop.stop_requested()) { return error(ErrorCode::SourceCancelled, "变量写入已取消。"); }
    if (!writes.empty()) {
        auto committed = call.shared_data->write_many(writes, operation_key(call.identity));
        if (auto* issue = std::get_if<Diagnostic>(&committed)) { return *issue; }
    }
    return std::monostate{};
}

Check execute(const Configuration& settings, const InvocationContextData& call, std::stop_token stop, ToolCompletion& result)
{
    const auto started = std::chrono::steady_clock::now();
    auto pending = prepare_send(settings, call.inputs);
    if (auto* issue = std::get_if<Diagnostic>(&pending)) { return *issue; }
    if (stop.stop_requested()) { return error(ErrorCode::SourceCancelled, "发送已取消。"); }
    const auto& prepared = std::get<PreparedSend>(pending);
    Receipt receipt{};
    Check sent;
    if (settings.destination == Destination::Device) { sent = send_device(settings, call, prepared, receipt, stop); }
    else if (!call.shared_data) { return error(ErrorCode::MissingCapability, "发送节点需要会话共享数据服务。"); }
    else if (settings.destination == Destination::Queue) { sent = send_queues(call, prepared, receipt, stop); }
    else { sent = write_variables(settings, call, prepared, receipt, stop); }
    if (auto* issue = std::get_if<Diagnostic>(&sent)) { return *issue; }
    auto record = receipt.value();
    if (auto* issue = std::get_if<Diagnostic>(&record)) { return *issue; }
    result.elapsed = std::chrono::steady_clock::now() - started;
    result.outputs = {{key<OutputId>("module_status"), DataValue::integer(1)},
        {key<OutputId>("elapsed_ms"), std::get<DataValue>(DataValue::real(std::chrono::duration<double, std::milli>(*result.elapsed).count()))},
        {key<OutputId>("sent_count"), DataValue::integer(static_cast<std::int64_t>(receipt.targets.size()))},
        {key<OutputId>("skipped_count"), DataValue::integer(receipt.skipped)},
        {key<OutputId>("receipt"), std::get<DataValue>(std::move(record))}};
    return std::monostate{};
}

class Sender final : public ToolInstance {
public:
    Sender(const ToolExecutionConfiguration& snapshot, Configuration settings) : ToolInstance(snapshot), settings_(std::move(settings)) {}
private:
    Result<InvocationStart> begin(std::shared_ptr<const InvocationContext> context, InvocationCompletion completion) override
    {
        return start_communication_worker(std::move(context), completion,
            [this](const InvocationContextData& call, std::stop_token stop, ToolCompletion& result) {
                return execute(settings_, call, stop, result);
            });
    }
    Configuration settings_;
};

class Factory final : public ToolInstanceFactory {
    Result<std::shared_ptr<ToolInstance>> create(const ToolExecutionConfiguration& fixed) override
    {
        auto settings = configuration(fixed.data().parameters);
        if (auto* issue = std::get_if<Diagnostic>(&settings)) { return *issue; }
        if(std::get<Configuration>(settings).destination==Destination::Device &&
           (!fixed.data().send_definition || !std::get<Configuration>(settings).named_pattern))
            return error(ErrorCode::InvalidResource,"设备输出需要引用有效的方案发送定义。");
        return std::shared_ptr<ToolInstance>{std::make_shared<Sender>(fixed, std::get<Configuration>(std::move(settings)))};
    }
};
} // namespace

std::shared_ptr<core::ToolInstanceFactory> make_factory() { return std::make_shared<Factory>(); }
} // namespace visionpro::tools::send_data
