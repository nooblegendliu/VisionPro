#include "condition_detection_model.hpp"

#include <visionpro/core/text.hpp>

#include <algorithm>
#include <cmath>
#include <set>

namespace visionpro::tools::condition_detection {
using namespace core;
namespace {
SchemaId schema(std::string_view name)
{ return key<SchemaId>(std::string(tool_id) + "." + std::string(name)); }

DataType record(std::string_view name, const std::vector<FieldSchema>& fields)
{ return std::get<DataType>(DataType::record(schema(name), 1, fields)); }

Diagnostic row_error(ErrorCode code, std::string message, std::optional<std::size_t> index = {},
                     std::string_view field = {})
{
    DiagnosticLocation where;
    where.parameter = key<ParameterId>("conditions");
    if (index) { where.path.emplace_back(DiagnosticElementIndex{*index}); }
    if (!field.empty()) { where.path.emplace_back(key<FieldId>(field)); }
    return {code, Severity::Error, std::move(where), std::move(message)};
}

Result<std::monostate> check_conditions(const ConfigValue& value)
{
    const auto rows = decode_rows(value);
    if (const auto* issue = std::get_if<Diagnostic>(&rows)) { return *issue; }
    if (std::get<std::vector<Row>>(rows).empty()) { return row_error(ErrorCode::MissingRequiredValue, "请添加判断条件。"); }
    return std::monostate{};
}

Result<std::monostate> check_ranges(const ConfigValue& value, std::span<const InputId> bound)
{
    const auto rows = decode_rows(value);
    if (const auto* issue = std::get_if<Diagnostic>(&rows)) { return *issue; }
    return validate_rows(std::get<std::vector<Row>>(rows), bound);
}

InputId limit_id(const InputId& row, std::string_view suffix)
{
    std::string base(row.text());
    if (base.size() + suffix.size() > 128) {
        // Legacy row IDs may already fill the schema ID. A persisted key must
        // remain stable across processes, standard library versions and builds.
        std::uint64_t fingerprint = 14695981039346656037ULL;
        for (const unsigned char c : base) { fingerprint = (fingerprint ^ c) * 1099511628211ULL; }
        base = "limit_" + std::to_string(fingerprint);
    }
    return key<InputId>(base.append(suffix));
}

bool register_inputs(std::set<InputId>& ids, const InputId& row)
{
    return ids.insert(row).second && ids.insert(minimum_input(row)).second && ids.insert(maximum_input(row)).second;
}

void specialize(ToolDescriptor& tool, std::span<const FixedToolParameter> fixed, std::span<const ToolResourceBinding>)
{
    tool.inputs.clear();
    const auto found = std::ranges::find(fixed, key<ParameterId>("conditions"), &FixedToolParameter::id);
    if (found == fixed.end()) { return; }
    const auto decoded = decode_rows(found->value);
    const auto* rows = std::get_if<std::vector<Row>>(&decoded);
    if (!rows) { return; }
    tool.inputs.reserve(3 * rows->size());
    for (const auto& row : *rows) {
        const auto number = std::holds_alternative<IntegerRange>(row.range) ? DataType::integer() : DataType::real();
        InputDescriptor input{row.id, row.name, DataType::optional(number), true, {}, {}, {}, {}};
        input.binding.allowed_sources = {BindingSourceKind::RunOutput, BindingSourceKind::PublicInput,
                                        BindingSourceKind::GlobalRead, BindingSourceKind::Constant};
        input.binding.allow_bound_none = false;
        input.binding.allow_dynamic_index = true;
        tool.inputs.push_back(std::move(input));
    }
    // Keep measurement ports in their original order. An unbound limit has a
    // None default; an explicitly bound None is rejected by the binding policy.
    for (std::size_t i = 0; i < rows->size(); ++i) {
        const auto& row = (*rows)[i];
        const auto& port = tool.inputs[i];
        const auto add = [&](InputId id, std::string_view label) {
            tool.inputs.push_back({id, row.name + std::string(label), port.type, false,
                ConfigValue::none(*port.type.element_type()), {}, port.binding, {}});
        };
        add(minimum_input(row.id), " 下限");
        add(maximum_input(row.id), " 上限");
    }
}
} // namespace

InputId minimum_input(const InputId& row) { return limit_id(row, ".minimum"); }
InputId maximum_input(const InputId& row) { return limit_id(row, ".maximum"); }

const Types& types()
{
    static const Types value = [] {
        const auto integer = DataType::integer(), real = DataType::real(), string = DataType::string();
        const auto mode = std::get<DataType>(DataType::enumeration(schema("JudgeMode"), 1,
            {{key<EnumMemberId>("All"), "全部"}, {key<EnumMemberId>("Any"), "任意"}}));
        const auto kind = std::get<DataType>(DataType::enumeration(schema("ValueType"), 1,
            {{key<EnumMemberId>("Int"), "int"}, {key<EnumMemberId>("Float"), "float"}}));
        const auto numeric_record = [&](std::string_view name, DataType number, bool actual) {
            std::vector<FieldSchema> fields{{key<FieldId>("minimum"), number}, {key<FieldId>("maximum"), number}};
            if (actual) { fields.push_back({key<FieldId>("actual"), number}); }
            return record(name, fields);
        };
        const auto int_range = numeric_record("IntegerRange", integer, false);
        const auto real_range = numeric_record("RealRange", real, false);
        const auto int_values = numeric_record("IntegerValues", integer, true);
        const auto real_values = numeric_record("RealValues", real, true);
        std::vector<FieldSchema> fields{{key<FieldId>("condition_id"), string}, {key<FieldId>("name"), string},
            {key<FieldId>("comment"), string}, {key<FieldId>("value_type"), kind}};
        auto definition = fields;
        definition.push_back({key<FieldId>("integer_range"), DataType::optional(int_range)});
        definition.push_back({key<FieldId>("real_range"), DataType::optional(real_range)});
        fields.push_back({key<FieldId>("index"), integer});
        fields.push_back({key<FieldId>("result"), string});
        fields.push_back({key<FieldId>("integer_values"), DataType::optional(int_values)});
        fields.push_back({key<FieldId>("real_values"), DataType::optional(real_values)});
        return Types{mode, kind, int_range, real_range, record("ConditionDefinition", definition),
                     int_values, real_values, record("ConditionResult", fields)};
    }();
    return value;
}

Result<ConfigValue> encode_rows(std::span<const Row> rows)
{
    const auto& t = types();
    std::vector<ConfigValue> values;
    values.reserve(rows.size());
    std::set<InputId> ids;
    for (const auto& row : rows) {
        const auto index = values.size();
        if (!register_inputs(ids, row.id)) {
            return row_error(ErrorCode::DuplicateIdentity, "条件值或上下限输入标识重复。", index, "condition_id");
        }
        if (!is_valid_utf8(row.name) || !is_valid_utf8(row.comment)) {
            return row_error(ErrorCode::InvalidUtf8, "Condition name and comment must be valid UTF-8.", index);
        }
        auto integer = ConfigValue::none(t.integer_range), real = ConfigValue::none(t.real_range);
        const auto* bounds = std::get_if<IntegerRange>(&row.range);
        if (bounds) {
            integer = ConfigValue::some(std::get<ConfigValue>(ConfigValue::record(t.integer_range,
                {{key<FieldId>("minimum"), ConfigValue::integer(bounds->minimum)},
                 {key<FieldId>("maximum"), ConfigValue::integer(bounds->maximum)}})));
        } else {
            const auto range = std::get<RealRange>(row.range);
            if (!std::isfinite(range.minimum) || !std::isfinite(range.maximum)) {
                return row_error(ErrorCode::InvalidValue, "Condition limits must be finite.", index, "real_range");
            }
            real = ConfigValue::some(std::get<ConfigValue>(ConfigValue::record(t.real_range,
                {{key<FieldId>("minimum"), std::get<ConfigValue>(ConfigValue::real(range.minimum))},
                 {key<FieldId>("maximum"), std::get<ConfigValue>(ConfigValue::real(range.maximum))}})));
        }
        values.push_back(std::get<ConfigValue>(ConfigValue::record(t.definition,
            {{key<FieldId>("condition_id"), std::get<ConfigValue>(ConfigValue::string(row.id.text()))},
             {key<FieldId>("name"), std::get<ConfigValue>(ConfigValue::string(row.name))},
             {key<FieldId>("comment"), std::get<ConfigValue>(ConfigValue::string(row.comment))},
             {key<FieldId>("value_type"), std::get<ConfigValue>(ConfigValue::enumeration(t.kind,
                  key<EnumMemberId>(bounds ? "Int" : "Float")))},
             {key<FieldId>("integer_range"), integer}, {key<FieldId>("real_range"), real}})));
    }
    return ConfigValue::list(t.definition, values);
}

Result<std::vector<Row>> decode_rows(const ConfigValue& value)
{
    if (value.type() != DataType::list(types().definition)) {
        return row_error(ErrorCode::TypeMismatch, "Expected a list of condition definitions (v1).");
    }
    std::vector<Row> rows;
    rows.reserve(value.elements()->size());
    std::set<InputId> ids;
    for (const auto& item : *value.elements()) {
        const auto id = SchemaIdFactory::parse<InputId>(*item.field(key<FieldId>("condition_id"))->as_string());
        const auto* parsed = std::get_if<InputId>(&id);
        if (!parsed) { return row_error(ErrorCode::InvalidSchemaId, "Invalid condition ID.", rows.size(), "condition_id"); }
        if (!register_inputs(ids, *parsed)) {
            return row_error(ErrorCode::DuplicateIdentity, "条件值或上下限输入标识重复。", rows.size(), "condition_id");
        }
        const bool is_int = item.field(key<FieldId>("value_type"))->as_enum()->text() == "Int";
        const auto* integer = item.field(key<FieldId>("integer_range"))->optional_value();
        const auto* real = item.field(key<FieldId>("real_range"))->optional_value();
        if (is_int != bool(integer) || is_int == bool(real)) {
            return row_error(ErrorCode::InvalidValue, "Each condition needs exactly the range matching its type.",
                             rows.size(), "value_type");
        }
        Row row{*parsed, *item.field(key<FieldId>("name"))->as_string(), *item.field(key<FieldId>("comment"))->as_string(), {}};
        const auto min = key<FieldId>("minimum"), max = key<FieldId>("maximum");
        if (integer) { row.range = IntegerRange{*integer->field(min)->as_int64(), *integer->field(max)->as_int64()}; }
        else { row.range = RealRange{*real->field(min)->as_float64(), *real->field(max)->as_float64()}; }
        rows.push_back(std::move(row));
    }
    return rows;
}

Result<std::monostate> validate_rows(std::span<const Row> rows, std::span<const InputId> bound_inputs)
{
    if (rows.empty()) { return row_error(ErrorCode::MissingRequiredValue, "请添加判断条件。"); }
    for (std::size_t i = 0; i < rows.size(); ++i) {
        if (!std::visit([](const auto& r) { return r.minimum <= r.maximum; }, rows[i].range)) {
            // A subscribed endpoint replaces the corresponding manual value.
            if (std::ranges::find(bound_inputs, minimum_input(rows[i].id)) != bound_inputs.end()
                || std::ranges::find(bound_inputs, maximum_input(rows[i].id)) != bound_inputs.end()) { continue; }
            return row_error(ErrorCode::ConstraintViolation, rows[i].name + "：下限必须小于或等于上限。", i,
                             std::holds_alternative<IntegerRange>(rows[i].range) ? "integer_range" : "real_range");
        }
    }
    return std::monostate{};
}

ToolDescriptor descriptor()
{
    const auto& t = types();
    ToolDescriptor tool{key<ToolTypeId>(tool_id), "条件检测", 1, {key<SchemaId>(tool_id), 1, {}},
                        {}, {}, {}, {}, {}, {}, {}, {}, {}, {}};
    ParameterDescriptor mode{key<ParameterId>("judge_mode"), "判断方式", t.mode, false,
        std::get<ConfigValue>(ConfigValue::enumeration(t.mode, key<EnumMemberId>("All"))), {}, {}, {}};
    mode.binding.time = BindingTime::SnapshotBuild;
    ParameterDescriptor conditions{key<ParameterId>("conditions"), "判断条件", DataType::list(t.definition),
                                  true, {}, {}, {}, {}};
    conditions.binding.time = BindingTime::SnapshotBuild;
    conditions.structural = true;
    conditions.validate_value = check_conditions;
    conditions.validate_with_inputs = check_ranges;
    tool.parameters = {mode, conditions};
    const auto add = [&](std::string_view id, std::string label, DataType type) -> OutputDescriptor& {
        return tool.outputs.emplace_back(OutputDescriptor{key<OutputId>(id), std::move(label), std::move(type), {}});
    };
    add("elapsed_ms", "耗时 (ms)", DataType::real());
    add("module_status", "模块状态", DataType::integer());
    add("result_text", "结果 (STRING)", DataType::string()).display_items = {key<SchemaId>("text")};
    add("result_int", "结果 (INT)", DataType::integer());
    add("condition_results", "条件项结果", DataType::list(DataType::string()));
    add("condition_statuses", "条件项状态", DataType::list(DataType::integer()));
    add("details", "运行详情", DataType::list(t.detail));
    tool.execution.retry = ToolRetry::Idempotent;
    tool.execution.cancellation = ToolCancellation::Cooperative;
    tool.specialize = specialize;
    return tool;
}
} // namespace visionpro::tools::condition_detection
