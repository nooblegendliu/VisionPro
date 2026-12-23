#include "condition_branch.hpp"

#include <visionpro/core/schema_id_factory.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <map>
#include <set>

namespace visionpro::tools::condition_branch {
using namespace core;
namespace {
template<SchemaIdentity Id> Id key(std::string_view name)
{ return std::get<Id>(SchemaIdFactory::parse<Id>(name)); }

DataType range_type(std::string_view name, DataType number)
{
    return std::get<DataType>(DataType::record(key<SchemaId>(name), 1,
        {{key<FieldId>("minimum"), number}, {key<FieldId>("maximum"), number}}));
}

struct Types {
    DataType integer = range_type("visionpro.logic.condition_branch.IntegerRange", DataType::integer());
    DataType real = range_type("visionpro.logic.condition_branch.RealRange", DataType::real());
    DataType row = std::get<DataType>(DataType::record(key<SchemaId>("visionpro.logic.condition_branch.Row"), 1, {
        {key<FieldId>("condition_id"), DataType::string()}, {key<FieldId>("name"), DataType::string()},
        {key<FieldId>("integer_range"), DataType::optional(integer)},
        {key<FieldId>("real_range"), DataType::optional(real)}, {key<FieldId>("on_ok"), DataType::boolean()},
        {key<FieldId>("outlet"), DataType::optional(DataType::string())}}));
};
const Types& types() { static const Types t; return t; }

Diagnostic invalid(ErrorCode code, std::string message, std::optional<std::size_t> index = {},
                   std::string_view field = {}, std::string_view parameter = "rows")
{
    DiagnosticLocation where;
    where.parameter = key<ParameterId>(parameter);
    if (index) { where.path.emplace_back(DiagnosticElementIndex{*index}); }
    if (!field.empty()) { where.path.emplace_back(key<FieldId>(field)); }
    return {code, Severity::Error, std::move(where), std::move(message)};
}

ConfigValue text(std::string_view value) { return std::get<ConfigValue>(ConfigValue::string(value)); }
ConfigValue bounds(const DataType& type, ConfigValue lo, ConfigValue hi)
{
    return ConfigValue::some(std::get<ConfigValue>(ConfigValue::record(type,
        {{key<FieldId>("minimum"), lo}, {key<FieldId>("maximum"), hi}})));
}
} // namespace

Result<ConfigValue> encode_rows(std::span<const Row> rows)
{
    const auto& t = types();
    std::vector<ConfigValue> items;
    items.reserve(rows.size());
    std::set<InputId> ids;
    for (const auto& row : rows) {
        if (!ids.insert(row.id).second) {
            return invalid(ErrorCode::DuplicateIdentity, "条件输入标识重复。", items.size(), "condition_id");
        }
        const auto name = ConfigValue::string(row.name);
        if (const auto* error = std::get_if<Diagnostic>(&name)) {
            return invalid(error->code, error->message, items.size(), "name");
        }
        auto integer = ConfigValue::none(t.integer), real = ConfigValue::none(t.real);
        if (const auto* r = std::get_if<IntegerRange>(&row.range)) {
            integer = bounds(t.integer, ConfigValue::integer(r->minimum), ConfigValue::integer(r->maximum));
        } else {
            const auto range = std::get<RealRange>(row.range);
            if (!std::isfinite(range.minimum) || !std::isfinite(range.maximum)) {
                return invalid(ErrorCode::InvalidValue, "有效值范围必须是有限数。", items.size(), "real_range");
            }
            real = bounds(t.real, std::get<ConfigValue>(ConfigValue::real(range.minimum)),
                          std::get<ConfigValue>(ConfigValue::real(range.maximum)));
        }
        items.push_back(std::get<ConfigValue>(ConfigValue::record(t.row, {
            {key<FieldId>("condition_id"), text(row.id.text())}, {key<FieldId>("name"), std::get<ConfigValue>(name)},
            {key<FieldId>("integer_range"), integer}, {key<FieldId>("real_range"), real},
            {key<FieldId>("on_ok"), ConfigValue::boolean(row.on_ok)},
            {key<FieldId>("outlet"), row.outlet ? ConfigValue::some(text(row.outlet->text())) : ConfigValue::none(DataType::string())}})));
    }
    return ConfigValue::list(t.row, items);
}

Result<std::vector<Row>> decode_rows(const ConfigValue& value)
{
    if (value.type() != DataType::list(types().row)) {
        return invalid(ErrorCode::TypeMismatch, "条件分支需要 Row v1 记录列表。");
    }
    std::vector<Row> rows;
    rows.reserve(value.elements()->size());
    std::set<InputId> ids;
    for (const auto& item : *value.elements()) {
        const auto field = [&](std::string_view id) { return item.field(key<FieldId>(id)); };
        const auto parsed = SchemaIdFactory::parse<InputId>(*field("condition_id")->as_string());
        const auto* id = std::get_if<InputId>(&parsed);
        if (!id) { return invalid(ErrorCode::InvalidSchemaId, "无效的条件输入标识。", rows.size(), "condition_id"); }
        if (!ids.insert(*id).second) {
            return invalid(ErrorCode::DuplicateIdentity, "条件输入标识重复。", rows.size(), "condition_id");
        }
        const auto* integer = field("integer_range")->optional_value();
        const auto* real = field("real_range")->optional_value();
        if (bool(integer) == bool(real)) {
            return invalid(ErrorCode::InvalidValue, "每行必须设置一种数值范围。", rows.size());
        }
        Row row{*id, *field("name")->as_string(), {}, *field("on_ok")->as_bool(), {}};
        const auto lo = key<FieldId>("minimum"), hi = key<FieldId>("maximum");
        if (integer) { row.range = IntegerRange{*integer->field(lo)->as_int64(), *integer->field(hi)->as_int64()}; }
        else { row.range = RealRange{*real->field(lo)->as_float64(), *real->field(hi)->as_float64()}; }
        if (const auto* link = field("outlet")->optional_value()) {
            const auto parsed_outlet = SchemaIdFactory::parse<ControlOutputId>(*link->as_string());
            const auto* outlet = std::get_if<ControlOutputId>(&parsed_outlet);
            if (!outlet) { return invalid(ErrorCode::InvalidSchemaId, "无效的分支出口。", rows.size(), "outlet"); }
            row.outlet = *outlet;
        }
        rows.push_back(std::move(row));
    }
    return rows;
}

Result<ConfigValue> encode_outlets(std::span<const ControlOutputId> outlets)
{
    std::vector<ConfigValue> items;
    items.reserve(outlets.size());
    std::set<ControlOutputId> ids;
    for (const auto& id : outlets) {
        if (!ids.insert(id).second) {
            return invalid(ErrorCode::DuplicateIdentity, "分支出口重复。", items.size(), {}, "outlets");
        }
        items.push_back(text(id.text()));
    }
    return ConfigValue::list(DataType::string(), items);
}

Result<std::vector<ControlOutputId>> decode_outlets(const ConfigValue& value)
{
    if (value.type() != DataType::list(DataType::string())) {
        return invalid(ErrorCode::TypeMismatch, "分支出口需要字符串列表。", {}, {}, "outlets");
    }
    std::vector<ControlOutputId> outlets;
    outlets.reserve(value.elements()->size());
    std::set<ControlOutputId> ids;
    for (const auto& item : *value.elements()) {
        const auto parsed = SchemaIdFactory::parse<ControlOutputId>(*item.as_string());
        const auto* id = std::get_if<ControlOutputId>(&parsed);
        if (!id) { return invalid(ErrorCode::InvalidSchemaId, "无效的分支出口。", outlets.size(), {}, "outlets"); }
        if (!ids.insert(*id).second) {
            return invalid(ErrorCode::DuplicateIdentity, "分支出口重复。", outlets.size(), {}, "outlets");
        }
        outlets.push_back(*id);
    }
    return outlets;
}

namespace {
Result<std::monostate> validate_rows(const ConfigValue& value)
{
    const auto decoded = decode_rows(value);
    if (const auto* issue = std::get_if<Diagnostic>(&decoded)) { return *issue; }
    const auto& rows = std::get<std::vector<Row>>(decoded);
    if (rows.empty()) { return invalid(ErrorCode::MissingRequiredValue, "请添加分支条件。"); }
    for (std::size_t i = 0; i < rows.size(); ++i) {
        const auto& row = rows[i];
        if (row.name.empty() || row.name.find('\0') != std::string::npos) {
            return invalid(ErrorCode::InvalidValue, "条件名称无效。", i, "name");
        }
        if (!std::visit([](const auto& r) { return r.minimum <= r.maximum; }, row.range)) {
            return invalid(ErrorCode::ConstraintViolation, row.name + "：下限不能大于上限。", i,
                           std::holds_alternative<IntegerRange>(row.range) ? "integer_range" : "real_range");
        }
        if (!row.outlet) {
            return invalid(ErrorCode::MissingRequiredValue, row.name + "：请选择执行模块 ID。", i, "outlet");
        }
    }
    return std::monostate{};
}

Result<std::monostate> validate_outlets(const ConfigValue& value)
{
    const auto decoded = decode_outlets(value);
    if (const auto* issue = std::get_if<Diagnostic>(&decoded)) { return *issue; }
    return std::monostate{};
}

Result<std::vector<Row>> configured_rows(std::span<const FixedToolParameter> fixed)
{
    const auto it = std::ranges::find(fixed, key<ParameterId>("rows"), &FixedToolParameter::id);
    if (it == fixed.end()) { return invalid(ErrorCode::MissingRequiredValue, "请添加分支条件。"); }
    return decode_rows(it->value);
}

Result<std::monostate> validate_targets(std::span<const FixedToolParameter> fixed, std::span<const ControlTarget> targets)
{
    const auto decoded = configured_rows(fixed);
    if (const auto* issue = std::get_if<Diagnostic>(&decoded)) { return *issue; }
    const auto& rows = std::get<std::vector<Row>>(decoded);
    std::set<ControlOutputId> connected;
    for (const auto& target : targets) { connected.insert(target.outlet); }
    for (std::size_t i = 0; i < rows.size(); ++i) {
        if (!rows[i].outlet || !connected.contains(*rows[i].outlet)) {
            return invalid(ErrorCode::InvalidControlLink, rows[i].name + "：请选择直接连接的执行模块。", i, "outlet");
        }
    }
    return std::monostate{};
}

void specialize(ToolDescriptor& tool, std::span<const FixedToolParameter> fixed, std::span<const ToolResourceBinding>)
{
    tool.control_outputs.clear();
    tool.inputs.clear();
    const auto it = std::ranges::find(fixed, key<ParameterId>("outlets"), &FixedToolParameter::id);
    if (it != fixed.end()) {
        const auto decoded = decode_outlets(it->value);
        if (const auto* outlets = std::get_if<std::vector<ControlOutputId>>(&decoded)) {
            for (const auto& id : *outlets) {
                tool.control_outputs.push_back({id, "分支 " + std::to_string(tool.control_outputs.size() + 1)});
            }
        }
    }
    const auto decoded = configured_rows(fixed);
    const auto* rows = std::get_if<std::vector<Row>>(&decoded);
    if (!rows) { return; }
    for (const auto& row : *rows) {
        const auto number = std::holds_alternative<IntegerRange>(row.range) ? DataType::integer() : DataType::real();
        InputDescriptor input{row.id, row.name, DataType::optional(number), true, {}, {}, {}, {}};
        input.binding.allowed_sources = {BindingSourceKind::RunOutput, BindingSourceKind::PublicInput,
                                         BindingSourceKind::GlobalRead, BindingSourceKind::Constant};
        input.binding.allow_dynamic_index = true;
        // A supplied None must produce a failed call and module status 0, never an NG route.
        input.binding.allow_bound_none = true;
        tool.inputs.push_back(std::move(input));
    }
}

bool in_range(const Row& row, const DataValue& input)
{
    if (const auto* range = std::get_if<IntegerRange>(&row.range)) {
        const auto value = *input.as_int64();
        return range->minimum <= value && value <= range->maximum;
    }
    const auto& range = std::get<RealRange>(row.range);
    const auto value = *input.as_float64();
    return range.minimum <= value && value <= range.maximum;
}

class Branch final : public ToolInstance {
public:
    Branch(const ToolExecutionConfiguration& config, std::vector<Row> rows)
        : ToolInstance(config), rows_(std::move(rows))
    {
        for (const auto& t : config.data().control_targets) { numbers_.emplace(t.outlet, t.number); }
    }
private:
    Result<InvocationStart> begin(std::shared_ptr<const InvocationContext> context, InvocationCompletion completion) override
    {
        const auto start = std::chrono::steady_clock::now();
        const auto& call = context->data();
        std::map<InputId, const DataValue*> inputs;
        for (const auto& input : call.inputs) { inputs.emplace(input.id, input.value.optional_value()); }
        ToolCompletion result{call.identity, ToolCompletionStatus::Succeeded, ToolJudgement::NotEvaluated, {}, {}};
        std::set<ControlOutputId> selected;
        std::string route;
        for (const auto& row : rows_) {
            if (completion.cancellation_requested()) {
                return InvocationStart{ToolCompletion{call.identity, ToolCompletionStatus::Cancelled,
                                                       ToolJudgement::NotEvaluated, {}, {}}};
            }
            const auto it = inputs.find(row.id);
            if (it == inputs.end() || !it->second) {
                DiagnosticLocation where;
                where.input = row.id;
                return InvocationStart{ToolCompletion{call.identity, ToolCompletionStatus::Failed,
                    ToolJudgement::NotEvaluated, {}, {{ErrorCode::InputUnavailable, Severity::Error,
                        std::move(where), row.name + "：本次调用缺少条件值。"}}}};
            }
            if (in_range(row, *it->second) != row.on_ok || !selected.insert(*row.outlet).second) { continue; }
            result.selected_control_outputs.push_back(*row.outlet);
            if (!route.empty()) { route += ','; }
            route += std::to_string(numbers_.at(*row.outlet));
        }
        result.outputs = {{key<OutputId>("branch_route"), std::get<DataValue>(DataValue::string(route))},
                          {key<OutputId>("module_status"), DataValue::integer(1)}};
        result.elapsed = std::chrono::steady_clock::now() - start;
        result.outputs.push_back({key<OutputId>("elapsed_ms"), std::get<DataValue>(
            DataValue::real(std::chrono::duration<double, std::milli>(*result.elapsed).count()))});
        return InvocationStart{std::move(result)};
    }
    std::vector<Row> rows_;
    std::map<ControlOutputId, std::size_t> numbers_;
};

class Factory final : public ToolInstanceFactory {
    Result<std::shared_ptr<ToolInstance>> create(const ToolExecutionConfiguration& config) override
    {
        auto decoded = configured_rows(config.data().parameters);
        if (const auto* issue = std::get_if<Diagnostic>(&decoded)) { return *issue; }
        return std::shared_ptr<ToolInstance>{std::make_shared<Branch>(config, std::get<std::vector<Row>>(std::move(decoded)))};
    }
};
} // namespace

ToolRegistration registration()
{
    ToolDescriptor tool{key<ToolTypeId>(tool_id), "条件分支", 1, {key<SchemaId>(tool_id), 1, {}},
                        {}, {}, {}, {}, {}, {}, {}, {}, {}, {}};
    ParameterDescriptor rows{key<ParameterId>("rows"), "分支条件", DataType::list(types().row), true, {}, {}, {}, {}};
    rows.binding.time = BindingTime::SnapshotBuild;
    rows.structural = true;
    rows.validate_value = validate_rows;
    ParameterDescriptor outlets{key<ParameterId>("outlets"), "分支出口", DataType::list(DataType::string()), false,
                                std::get<ConfigValue>(encode_outlets({})), {}, {}, {}};
    outlets.binding.time = BindingTime::SnapshotBuild;
    outlets.structural = true;
    outlets.validate_value = validate_outlets;
    tool.parameters = {std::move(rows), std::move(outlets)};
    tool.outputs = {{key<OutputId>("elapsed_ms"), "耗时（ms）", DataType::real(), {}},
                    {key<OutputId>("module_status"), "模块状态", DataType::integer(), {}},
                    {key<OutputId>("branch_route"), "分支路线", DataType::string(), {}}};
    tool.module_status_output = key<OutputId>("module_status");
    tool.execution.retry = ToolRetry::Idempotent;
    tool.execution.cancellation = ToolCancellation::Cooperative;
    tool.named_success_only = true;
    tool.specialize = specialize;
    tool.validate_control_targets = validate_targets;
    const auto schema = tool.schema.id;
    return {std::move(tool), {schema, 1, 1, {}}, std::make_shared<Factory>()};
}
} // namespace visionpro::tools::condition_branch
