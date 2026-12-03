#include "send_data.hpp"
#include "formatting.hpp"

#include <visionpro/core/schema_id_factory.hpp>
#include <visionpro/core/text.hpp>

#include <algorithm>
#include <array>
#include <set>
#include <utility>

namespace visionpro::tools::send_data {
using namespace core;
namespace {

template<SchemaIdentity Id>
Id key(std::string_view name) { return std::get<Id>(SchemaIdFactory::parse<Id>(name)); }

Diagnostic issue(ErrorCode code, std::string message, std::optional<InputId> row = {})
{
    DiagnosticLocation where;
    where.parameter = key<ParameterId>(settings_id);
    where.input = std::move(row);
    return {code, Severity::Error, std::move(where), std::move(message)};
}

constexpr auto destinations = std::to_array<std::string_view>({"Device", "Queue", "GlobalVariables"});
constexpr auto devices = std::to_array<std::string_view>({"TcpRaw", "ModbusSingleRegister"});
constexpr auto operations = std::to_array<std::string_view>({"Original", "ToString", "Substring", "ToReal"});
constexpr auto endings = std::to_array<std::string_view>({"End", "Count", "Marker"});
constexpr auto type_names = std::to_array<std::string_view>({
    "Integer", "Real", "String", "IntegerList", "RealList", "StringList", "Binary", "Record"});

DataType enumeration(std::string_view name, std::span<const std::string_view> values)
{
    std::vector<EnumMember> members;
    for (auto value : values) { members.push_back({key<EnumMemberId>(value), std::string(value)}); }
    return std::get<DataType>(DataType::enumeration(key<SchemaId>(std::string(tool_id) + "." + std::string(name)), 1, members));
}

DataType record(std::string_view name, std::initializer_list<std::pair<std::string_view, DataType>> members)
{
    std::vector<FieldSchema> fields;
    for (const auto& [id, type] : members) { fields.push_back({key<FieldId>(id), type}); }
    return std::get<DataType>(DataType::record(key<SchemaId>(std::string(tool_id) + "." + std::string(name)), 1, fields));
}

struct Types {
    DataType destination = enumeration("Destination", destinations);
    DataType device = enumeration("DeviceMode", devices);
    DataType operation = enumeration("Processing", operations);
    DataType ending = enumeration("SliceEnd", endings);
    DataType value_type = enumeration("ValueType", type_names);
    DataType field = record("Field", {{"id", DataType::string()}, {"type", value_type}});
    DataType schema = record("QueueSchema", {{"id", DataType::string()}, {"version", DataType::integer()}, {"fields", DataType::list(field)}});
    DataType row = record("Row", {{"id", DataType::string()}, {"type", value_type}, {"field", DataType::optional(DataType::string())},
        {"optional", DataType::boolean()}, {"processing", operation}, {"precision", DataType::integer()},
        {"separator", DataType::string()}, {"start", DataType::integer()}, {"end", ending},
        {"count", DataType::integer()}, {"marker", DataType::string()}});
    DataType settings = record("Settings", {{"destination", destination}, {"device_mode", device}, {"ignore_invalid", DataType::boolean()},
        {"string_hex", DataType::boolean()}, {"timeout_ms", DataType::integer()}, {"register_address", DataType::integer()},
        {"whole_record", DataType::boolean()}, {"explicit_correlation", DataType::boolean()},
        {"queue_schema", DataType::optional(schema)}, {"rows", DataType::list(row)}});
};

const Types& types() { static const Types value; return value; }

// The six scalar/list contracts can be represented in a shared target. Binary and
// the selected complete Record are additionally permitted at a device/record input.
const std::array<DataType, 7>& value_types()
{
    static const std::array values{DataType::integer(), DataType::real(), DataType::string(), DataType::list(DataType::integer()),
        DataType::list(DataType::real()), DataType::list(DataType::string()), DataType::binary()};
    return values;
}
std::size_t type_index(const DataType& type)
{
    const auto& values = value_types();
    return static_cast<std::size_t>(std::ranges::find(values, type) - values.begin());
}
bool shared_type(const DataType& type) { return type_index(type) < 6; }
bool supported_schema(const DataType& schema)
{
    return schema.kind() == TypeKind::Record && std::ranges::all_of(schema.fields(), [](const FieldSchema& f) { return shared_type(f.type); });
}

ConfigValue text(std::string_view value) { return std::get<ConfigValue>(ConfigValue::string(value)); }
ConfigValue symbol(const DataType& type, std::string_view value)
{ return std::get<ConfigValue>(ConfigValue::enumeration(type, key<EnumMemberId>(value))); }
const ConfigValue& field(const ConfigValue& v, std::string_view name) { return *v.field(key<FieldId>(name)); }
template<class Enum, std::size_t N>
Enum selection(const ConfigValue& v, const std::array<std::string_view, N>& names)
{ return static_cast<Enum>(std::ranges::find(names, v.as_enum()->text()) - names.begin()); }

Result<ConfigValue> encode_schema(const std::optional<DataType>& schema)
{
    if (!schema) { return ConfigValue::none(types().schema); }
    if (!supported_schema(*schema)) { return issue(ErrorCode::TypeMismatch, "队列消息必须为包含整数、浮点、字符串或其数组的平面记录。"); }
    std::vector<ConfigValue> fields;
    for (const auto& f : schema->fields()) {
        fields.push_back(std::get<ConfigValue>(ConfigValue::record(types().field, {
            {key<FieldId>("id"), text(f.id.text())}, {key<FieldId>("type"), symbol(types().value_type, type_names[type_index(f.type)])}})));
    }
    return ConfigValue::some(std::get<ConfigValue>(ConfigValue::record(types().schema, {
        {key<FieldId>("id"), text(schema->schema_id()->text())}, {key<FieldId>("version"), ConfigValue::integer(schema->schema_version())},
        {key<FieldId>("fields"), std::get<ConfigValue>(ConfigValue::list(types().field, fields))}})));
}

Result<DataType> decode_schema(const ConfigValue& schema)
{
    auto id = SchemaIdFactory::parse<SchemaId>(*field(schema, "id").as_string());
    if (auto* error = std::get_if<Diagnostic>(&id)) { return *error; }
    const auto version = *field(schema, "version").as_int64();
    if (!std::in_range<std::uint32_t>(version)) { return issue(ErrorCode::InvalidSchema, "队列消息版本无效。"); }
    std::vector<FieldSchema> fields;
    for (const auto& f : *field(schema, "fields").elements()) {
        auto field_id = SchemaIdFactory::parse<FieldId>(*field(f, "id").as_string());
        if (auto* error = std::get_if<Diagnostic>(&field_id)) { return *error; }
        const auto index = selection<std::size_t>(field(f, "type"), type_names);
        if (index >= 6) { return issue(ErrorCode::TypeMismatch, "队列字段仅支持整数、浮点、字符串及其数组。"); }
        fields.push_back({std::get<FieldId>(std::move(field_id)), value_types()[index]});
    }
    return DataType::record(std::get<SchemaId>(std::move(id)), static_cast<std::uint32_t>(version), fields);
}

} // namespace

Result<std::monostate> validate_configuration(const Configuration& c)
{
    if (static_cast<std::size_t>(c.destination) >= destinations.size() || static_cast<std::size_t>(c.device_mode) >= devices.size()) {
        return issue(ErrorCode::InvalidEnumValue, "无法识别发送目标或设备模式。");
    }
    const bool device = c.destination == Destination::Device;
    const bool queue = c.destination == Destination::Queue;
    if (device && (c.timeout_ms < 1 || c.timeout_ms > 60000)) {
        return issue(ErrorCode::ConstraintViolation, "设备操作超时必须为 1～60000 ms。");
    }
    if (device && c.device_mode == DeviceMode::ModbusSingleRegister && (c.register_address < 0 || c.register_address > 65535)) {
        return issue(ErrorCode::ConstraintViolation, "单寄存器协议地址必须为 0～65535。");
    }
    if (queue && !c.queue_schema) { return issue(ErrorCode::MissingRequiredValue, "请先选择目标队列。"); }
    if (queue && !supported_schema(*c.queue_schema)) { return issue(ErrorCode::TypeMismatch, "发送队列需要支持的平面记录类型。"); }
    if (c.rows.empty()) { return issue(ErrorCode::MissingRequiredValue, "请至少配置一条发送数据。"); }
    if ((device || (queue && c.whole_record)) && c.rows.size() != 1) {
        return issue(ErrorCode::InvalidBinding, "此发送模式需要一条完整数据。");
    }
    std::set<InputId> ids;
    std::set<FieldId> fields;
    for (const auto& row : c.rows) {
        if (static_cast<std::size_t>(row.processing) >= operations.size() || static_cast<std::size_t>(row.end) >= endings.size()) {
            return issue(ErrorCode::InvalidEnumValue, "发送数据处理方式无效。", row.id);
        }
        if (!ids.insert(row.id).second || (queue && c.explicit_correlation && row.id.text() == "correlation")) {
            return issue(ErrorCode::DuplicateIdentity, "发送输入标识重复。", row.id);
        }
        const auto& type = row.type;
        const auto output = processed_type(row);
        if (row.processing == Processing::ToString && (!shared_type(type) || type.kind() == TypeKind::String)) {
            return issue(ErrorCode::TypeMismatch, "转字符串需要数值或同类型数组。", row.id);
        }
        if (row.processing == Processing::ToString && (row.precision < 0 || row.precision > formatting::max_format_extent)) {
            return issue(ErrorCode::ConstraintViolation, "小数精度超出格式化支持范围。", row.id);
        }
        if (row.processing == Processing::ToReal && type.kind() != TypeKind::Int64) {
            return issue(ErrorCode::TypeMismatch, "转浮点仅支持单个整数。", row.id);
        }
        if (row.processing == Processing::Substring && (type.kind() != TypeKind::String || row.start < 0
            || (row.end == SliceEnd::Count && row.count < 0) || (row.end == SliceEnd::Marker && row.marker.empty()))) {
            return issue(ErrorCode::InvalidValue, "字符截取需要字符串、非负下标或数量以及有效结束标记。", row.id);
        }
        if (device && c.device_mode == DeviceMode::ModbusSingleRegister && (row.processing != Processing::Original
            || type.kind() != TypeKind::Int64 || c.string_hex)) {
            return issue(ErrorCode::TypeMismatch, "单寄存器写入需要一个未转换的整数。", row.id);
        }
        if (device && c.device_mode == DeviceMode::TcpRaw && output.kind() != TypeKind::String
            && (output.kind() != TypeKind::Binary || c.string_hex)) {
            return issue(ErrorCode::TypeMismatch, "TCP 需要字符串或原始字节，十六进制解码仅支持字符串。", row.id);
        }
        if (!device && !(queue && c.whole_record) && !shared_type(output)) {
            return issue(ErrorCode::TypeMismatch, "共享目标仅支持整数、浮点、字符串及其数组。", row.id);
        }
        if (queue && c.whole_record && (row.processing != Processing::Original || type != *c.queue_schema)) {
            return issue(ErrorCode::TypeMismatch, "完整记录来源必须匹配目标队列 Schema。", row.id);
        }
        if (queue && !c.whole_record) {
            if (!row.field || !fields.insert(*row.field).second) {
                return issue(ErrorCode::InvalidBinding, "每行必须对应一个不同的队列字段。", row.id);
            }
            const auto& schema = c.queue_schema->fields();
            const auto f = std::ranges::find(schema, *row.field, &FieldSchema::id);
            if (f == schema.end() || f->type != output) { return issue(ErrorCode::TypeMismatch, "发送项与队列字段类型不匹配。", row.id); }
        }
    }
    if (queue && !c.whole_record && fields.size() != c.queue_schema->fields().size()) {
        return issue(ErrorCode::MissingField, "请为队列记录的每个字段配置数据源。");
    }
    return std::monostate{};
}

namespace {
Result<std::monostate> validate_settings(const ConfigValue& value)
{
    auto decoded = decode(value);
    if (auto* failure = std::get_if<Diagnostic>(&decoded)) { return *failure; }
    return validate_configuration(std::get<Configuration>(decoded));
}

void specialize(ToolDescriptor& descriptor, std::span<const FixedToolParameter> parameters, std::span<const ToolResourceBinding>)
{
    auto decoded = configuration(parameters);
    auto* c = std::get_if<Configuration>(&decoded);
    if (!c) { return; }
    descriptor.inputs.clear();
    descriptor.resources.clear();
    descriptor.shared_target.reset();
    descriptor.shared_target_specs.clear();
    if (c->destination == Destination::Device) { descriptor.resources = {{key<SchemaId>("endpoint"), ResourceKind::Device, true, true}}; }
    if (c->destination == Destination::Queue && c->queue_schema) {
        descriptor.shared_target = SharedTargetRequirement{SharedTargetKind::Queue, *c->queue_schema, true, true};
    }
    const auto input = [&](InputId id, std::string name, DataType type) -> InputDescriptor& {
        InputDescriptor port{std::move(id), std::move(name), std::move(type), true, {}, {}, {}, {}};
        port.binding.allowed_sources = {BindingSourceKind::Constant, BindingSourceKind::PublicInput, BindingSourceKind::RunOutput, BindingSourceKind::GlobalRead};
        port.binding.allow_dynamic_index = true;
        return descriptor.inputs.emplace_back(std::move(port));
    };
    for (const auto& row : c->rows) {
        const auto type = row.optional ? DataType::optional(row.type) : row.type;
        auto& port = input(row.id, row.field ? std::string(row.field->text()) : "发送数据", DataType::optional(type));
        port.binding.allowed_conversions = {ConversionKind::WrapOptional};
        port.binding.allow_bound_none = c->ignore_invalid;
        port.binding.required_absence = accepted_absence(c->ignore_invalid);
        if (c->destination == Destination::GlobalVariables) {
            descriptor.shared_target_specs.push_back({SharedTargetKind::Variable, processed_type(row), false, true});
        }
    }
    if (c->destination == Destination::Queue && c->explicit_correlation) {
        input(key<InputId>("correlation"), "工件关联键", DataType::string()).binding.allowed_conversions = {ConversionKind::Exact};
    }
}
} // namespace

Configuration default_configuration()
{
    Configuration c;
    c.rows.push_back(Row{key<InputId>("data.message")});
    return c;
}

DataType processed_type(const Row& row)
{
    if (row.processing == Processing::ToString || row.processing == Processing::Substring) { return DataType::string(); }
    if (row.processing == Processing::ToReal) { return DataType::real(); }
    return row.type;
}

std::vector<MissingReason> accepted_absence(bool ignore_invalid)
{
    if (!ignore_invalid) { return {}; }
    return {MissingReason::NotSelected, MissingReason::ToolDidNotProduce, MissingReason::ConditionNotMet};
}

Result<ConfigValue> encode(const Configuration& c)
{
    const auto& t = types();
    if (static_cast<std::size_t>(c.destination) >= destinations.size() || static_cast<std::size_t>(c.device_mode) >= devices.size()) {
        return issue(ErrorCode::InvalidEnumValue, "无法识别发送目标或设备模式。");
    }
    auto schema = encode_schema(c.queue_schema);
    if (auto* error = std::get_if<Diagnostic>(&schema)) { return *error; }
    std::vector<ConfigValue> rows;
    for (const auto& row : c.rows) {
        if (static_cast<std::size_t>(row.processing) >= operations.size() || static_cast<std::size_t>(row.end) >= endings.size()) {
            return issue(ErrorCode::InvalidEnumValue, "发送数据处理方式无效。", row.id);
        }
        const auto index = type_index(row.type);
        if (index == value_types().size() && (!c.queue_schema || row.type != *c.queue_schema)) {
            return issue(ErrorCode::TypeMismatch, "不支持的发送项类型。", row.id);
        }
        if (!is_valid_utf8(row.separator) || !is_valid_utf8(row.marker)) { return issue(ErrorCode::InvalidUtf8, "分隔符或结束标记含无效 UTF-8。", row.id); }
        rows.push_back(std::get<ConfigValue>(ConfigValue::record(t.row, {
            {key<FieldId>("id"), text(row.id.text())}, {key<FieldId>("type"), symbol(t.value_type, type_names[index])},
            {key<FieldId>("field"), row.field ? ConfigValue::some(text(row.field->text())) : ConfigValue::none(DataType::string())},
            {key<FieldId>("optional"), ConfigValue::boolean(row.optional)},
            {key<FieldId>("processing"), symbol(t.operation, operations.at(static_cast<std::size_t>(row.processing)))},
            {key<FieldId>("precision"), ConfigValue::integer(row.precision)}, {key<FieldId>("separator"), text(row.separator)},
            {key<FieldId>("start"), ConfigValue::integer(row.start)}, {key<FieldId>("end"), symbol(t.ending, endings.at(static_cast<std::size_t>(row.end)))},
            {key<FieldId>("count"), ConfigValue::integer(row.count)}, {key<FieldId>("marker"), text(row.marker)}})));
    }
    return ConfigValue::record(t.settings, {
        {key<FieldId>("destination"), symbol(t.destination, destinations.at(static_cast<std::size_t>(c.destination)))},
        {key<FieldId>("device_mode"), symbol(t.device, devices.at(static_cast<std::size_t>(c.device_mode)))},
        {key<FieldId>("ignore_invalid"), ConfigValue::boolean(c.ignore_invalid)}, {key<FieldId>("string_hex"), ConfigValue::boolean(c.string_hex)},
        {key<FieldId>("timeout_ms"), ConfigValue::integer(c.timeout_ms)}, {key<FieldId>("register_address"), ConfigValue::integer(c.register_address)},
        {key<FieldId>("whole_record"), ConfigValue::boolean(c.whole_record)}, {key<FieldId>("explicit_correlation"), ConfigValue::boolean(c.explicit_correlation)},
        {key<FieldId>("queue_schema"), std::get<ConfigValue>(std::move(schema))},
        {key<FieldId>("rows"), std::get<ConfigValue>(ConfigValue::list(t.row, rows))}});
}

Result<Configuration> decode(const ConfigValue& v)
{
    if (v.type() != types().settings) { return issue(ErrorCode::TypeMismatch, "发送配置 Schema 不匹配。"); }
    Configuration c;
    c.destination = selection<Destination>(field(v, "destination"), destinations);
    c.device_mode = selection<DeviceMode>(field(v, "device_mode"), devices);
    c.ignore_invalid = *field(v, "ignore_invalid").as_bool();
    c.string_hex = *field(v, "string_hex").as_bool();
    const auto timeout = *field(v, "timeout_ms").as_int64(), address = *field(v, "register_address").as_int64();
    if (!std::in_range<int>(timeout) || !std::in_range<int>(address)) { return issue(ErrorCode::ConstraintViolation, "超时或寄存器地址超出整数范围。"); }
    c.timeout_ms = static_cast<int>(timeout); c.register_address = static_cast<int>(address);
    c.whole_record = *field(v, "whole_record").as_bool();
    c.explicit_correlation = *field(v, "explicit_correlation").as_bool();
    if (const auto* schema = field(v, "queue_schema").optional_value()) {
        auto decoded = decode_schema(*schema);
        if (auto* error = std::get_if<Diagnostic>(&decoded)) { return *error; }
        c.queue_schema = std::get<DataType>(std::move(decoded));
    }
    for (const auto& item : *field(v, "rows").elements()) {
        auto id = SchemaIdFactory::parse<InputId>(*field(item, "id").as_string());
        if (auto* error = std::get_if<Diagnostic>(&id)) { return *error; }
        Row row{std::get<InputId>(std::move(id))};
        auto index = selection<std::size_t>(field(item, "type"), type_names);
        if (index < value_types().size()) { row.type = value_types()[index]; }
        else if (c.queue_schema) { row.type = *c.queue_schema; }
        else { return issue(ErrorCode::InvalidSchema, "完整记录来源需要队列 Schema。", row.id); }
        if (auto* f = field(item, "field").optional_value()) {
            auto parsed = SchemaIdFactory::parse<FieldId>(*f->as_string());
            if (auto* error = std::get_if<Diagnostic>(&parsed)) { return *error; }
            row.field = std::get<FieldId>(std::move(parsed));
        }
        row.optional = *field(item, "optional").as_bool();
        row.processing = selection<Processing>(field(item, "processing"), operations);
        const auto precision = *field(item, "precision").as_int64();
        if (!std::in_range<int>(precision)) { return issue(ErrorCode::ConstraintViolation, "精度超出整数范围。", row.id); }
        row.precision = static_cast<int>(precision);
        row.separator = *field(item, "separator").as_string();
        row.start = *field(item, "start").as_int64(); row.count = *field(item, "count").as_int64();
        row.end = selection<SliceEnd>(field(item, "end"), endings);
        row.marker = *field(item, "marker").as_string();
        c.rows.push_back(std::move(row));
    }
    return c;
}

Result<Configuration> configuration(std::span<const FixedToolParameter> parameters)
{
    auto i = std::ranges::find(parameters, key<ParameterId>(settings_id), &FixedToolParameter::id);
    return i == parameters.end() ? Result<Configuration>{default_configuration()} : decode(i->value);
}

const DataType& receipt_item_type()
{
    static const auto type = record("ReceiptItem", {{"row_id", DataType::string()}, {"target", DataType::string()},
        {"state", DataType::string()}, {"summary", DataType::string()}});
    return type;
}
const DataType& receipt_type()
{
    static const auto type = record("Receipt", {{"destination", DataType::string()}, {"targets", DataType::list(DataType::string())},
        {"payload", DataType::optional(DataType::binary())}, {"bytes_sent", DataType::optional(DataType::integer())},
        {"items", DataType::list(receipt_item_type())}});
    return type;
}

ToolRegistration registration()
{
    const auto schema = key<SchemaId>(tool_id);
    ToolDescriptor descriptor{key<ToolTypeId>(tool_id), "发送数据", 1, {schema, 1, {}}, {}, {}, {}, {}, {}, {}, {}, {}, {}, {}};
    auto initial = std::get<ConfigValue>(encode(default_configuration()));
    ParameterDescriptor settings{key<ParameterId>(settings_id), "发送配置", initial.type(), false, initial, {}, {}, {}};
    settings.binding.time = BindingTime::SnapshotBuild;
    settings.structural = true;
    settings.validate_value = validate_settings;
    descriptor.parameters = {std::move(settings)};
    descriptor.specialize = specialize;
    specialize(descriptor, {}, {});
    descriptor.outputs = {{key<OutputId>("module_status"), "模块状态", DataType::integer(), {}},
        {key<OutputId>("elapsed_ms"), "耗时（ms）", DataType::real(), {}}, {key<OutputId>("sent_count"), "已发送数量", DataType::integer(), {}},
        {key<OutputId>("skipped_count"), "已跳过数量", DataType::integer(), {}}, {key<OutputId>("receipt"), "发送回执", receipt_type(), {}}};
    descriptor.module_status_output = key<OutputId>("module_status");
    descriptor.execution.mode = ToolExecutionMode::Asynchronous;
    descriptor.execution.effects = ToolEffects::External;
    descriptor.execution.cancellation = ToolCancellation::Cooperative;
    return {std::move(descriptor), {schema, 1, 1, {}}, make_factory()};
}
} // namespace visionpro::tools::send_data
