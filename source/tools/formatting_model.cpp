#include "formatting_model.hpp"

#include <visionpro/core/text.hpp>
#include <algorithm>
#include <chrono>
#include <utility>

namespace visionpro::tools::formatting {
using namespace core;
using detail::key;
using detail::issue;

Diagnostic detail::issue(ErrorCode code, std::string message, std::optional<std::size_t> group,
                         std::optional<std::size_t> rule, std::string_view field)
{
    DiagnosticLocation where;
    where.parameter = key<ParameterId>("groups");
    if (group) { where.path.emplace_back(DiagnosticElementIndex{*group}); }
    if (rule) {
        where.path.emplace_back(key<FieldId>("rules"));
        where.path.emplace_back(DiagnosticElementIndex{*rule});
    }
    if (!field.empty()) { where.path.emplace_back(key<FieldId>(field)); }
    return {code, Severity::Error, std::move(where), std::move(message)};
}

namespace {
DataType enumeration(std::string_view id, std::initializer_list<std::string_view> names)
{
    std::vector<EnumMember> members;
    for (auto name : names) { members.push_back({key<EnumMemberId>(name), std::string(name)}); }
    return std::get<DataType>(DataType::enumeration(key<SchemaId>(id), 1, members));
}
struct Types {
    DataType scalar = enumeration("visionpro.logic.format.Scalar", {"Integer","Real","String"});
    DataType terminator = enumeration("visionpro.logic.format.Terminator", {"None","CR","LF","CRLF"});
    DataType rule = std::get<DataType>(DataType::record(key<SchemaId>("visionpro.logic.format.Rule"), 1, {
        {key<FieldId>("rule_id"), DataType::string()}, {key<FieldId>("type"), scalar},
        {key<FieldId>("list"), DataType::boolean()}, {key<FieldId>("optional"), DataType::boolean()},
        {key<FieldId>("integer_constant"), DataType::optional(DataType::integer())},
        {key<FieldId>("real_constant"), DataType::optional(DataType::real())},
        {key<FieldId>("text_constant"), DataType::optional(DataType::string())},
        {key<FieldId>("conversion"), DataType::string()}, {key<FieldId>("width"), DataType::integer()},
        {key<FieldId>("precision"), DataType::optional(DataType::integer())}, {key<FieldId>("selection"), DataType::string()},
        {key<FieldId>("array_separator"), DataType::string()}, {key<FieldId>("string_split"), DataType::optional(DataType::string())}}));
    DataType group = std::get<DataType>(DataType::record(key<SchemaId>("visionpro.logic.format.Group"), 1, {
        {key<FieldId>("group_id"), DataType::string()}, {key<FieldId>("name"), DataType::string()},
        {key<FieldId>("rules"), DataType::list(rule)}}));
};
const Types& types() { static const Types result; return result; }

DataType scalar_type(Scalar scalar)
{
    switch (scalar) {
    case Scalar::Integer: return DataType::integer();
    case Scalar::Real: return DataType::real();
    default: return DataType::string();
    }
}
ConfigValue text(std::string_view s) { return std::get<ConfigValue>(ConfigValue::string(s)); }
constexpr std::string_view scalar_names[]{"Integer","Real","String"};
constexpr std::string_view endings[]{"None","CR","LF","CRLF"};

Result<ConfigValue> encode_rule(const Rule& r, std::size_t group, std::size_t row)
{
    if (r.constant && r.constant->type() != scalar_type(r.type)) {
        return issue(ErrorCode::TypeMismatch, "常量与格式项类型不符。", group, row);
    }
    const std::string conversion(1, r.format.conversion);
    if (!is_valid_utf8(conversion) || !is_valid_utf8(r.selection) || !is_valid_utf8(r.array_separator) ||
        (r.string_split && !is_valid_utf8(*r.string_split))) {
        return issue(ErrorCode::InvalidUtf8, "格式项含无效 UTF-8 文本。", group, row);
    }
    const auto literal = [&](Scalar kind) {
        return r.constant && r.type == kind ? ConfigValue::some(*r.constant) : ConfigValue::none(scalar_type(kind));
    };
    return ConfigValue::record(types().rule, {
        {key<FieldId>("rule_id"), text(r.id.text())},
        {key<FieldId>("type"), std::get<ConfigValue>(ConfigValue::enumeration(types().scalar,
            key<EnumMemberId>(scalar_names[static_cast<int>(r.type)])))},
        {key<FieldId>("list"), ConfigValue::boolean(r.list)}, {key<FieldId>("optional"), ConfigValue::boolean(r.optional)},
        {key<FieldId>("integer_constant"), literal(Scalar::Integer)}, {key<FieldId>("real_constant"), literal(Scalar::Real)},
        {key<FieldId>("text_constant"), literal(Scalar::String)}, {key<FieldId>("conversion"), text(conversion)},
        {key<FieldId>("width"), ConfigValue::integer(r.format.width)},
        {key<FieldId>("precision"), r.format.precision ? ConfigValue::some(ConfigValue::integer(*r.format.precision)) : ConfigValue::none(DataType::integer())},
        {key<FieldId>("selection"), text(r.selection)}, {key<FieldId>("array_separator"), text(r.array_separator)},
        {key<FieldId>("string_split"), r.string_split ? ConfigValue::some(text(*r.string_split)) : ConfigValue::none(DataType::string())}});
}

Result<Rule> decode_rule(const ConfigValue& v, std::size_t group, std::size_t row)
{
    const auto field = [&](std::string_view name) -> const ConfigValue& { return *v.field(key<FieldId>(name)); };
    auto parsed = SchemaIdFactory::parse<InputId>(*field("rule_id").as_string());
    if (!std::holds_alternative<InputId>(parsed)) { return issue(ErrorCode::InvalidSchemaId, "格式项标识无效。", group, row, "rule_id"); }
    Rule r{std::get<InputId>(parsed)};
    const auto scalar = field("type").as_enum()->text();
    r.type = scalar == "Integer" ? Scalar::Integer : scalar == "Real" ? Scalar::Real : Scalar::String;
    r.list = *field("list").as_bool();
    r.optional = *field("optional").as_bool();
    for (const auto name : {"integer_constant","real_constant","text_constant"}) {
        if (const auto* value = field(name).optional_value()) {
            if (r.constant || value->type() != scalar_type(r.type)) {
                return issue(ErrorCode::TypeMismatch, "常量与格式项类型不符。", group, row, name);
            }
            r.constant = *value;
        }
    }
    const auto& conversion = *field("conversion").as_string();
    if (conversion.size() != 1) { return issue(ErrorCode::InvalidValue, "格式字母无效。", group, row, "conversion"); }
    r.format.conversion = conversion[0];
    const auto width = *field("width").as_int64();
    const auto* precision = field("precision").optional_value();
    if (!std::in_range<int>(width) || (precision && !std::in_range<int>(*precision->as_int64()))) {
        return issue(ErrorCode::ConstraintViolation, "宽度或精度超出范围。", group, row);
    }
    r.format.width = static_cast<int>(width);
    if (precision) { r.format.precision = static_cast<int>(*precision->as_int64()); }
    r.selection = *field("selection").as_string();
    r.array_separator = *field("array_separator").as_string();
    if (const auto* split = field("string_split").optional_value()) { r.string_split = *split->as_string(); }
    return r;
}

const ConfigValue* fixed(std::span<const FixedToolParameter> parameters, std::string_view name)
{
    const auto i = std::ranges::find(parameters, key<ParameterId>(name), &FixedToolParameter::id);
    return i == parameters.end() ? nullptr : &i->value;
}
Result<std::monostate> validate_groups(const ConfigValue& v)
{
    auto decoded = decode_groups(v);
    if (auto* error = std::get_if<Diagnostic>(&decoded)) { return *error; }
    Configuration config;
    config.groups = std::get<std::vector<Group>>(std::move(decoded));
    auto compiled = compile_format(config);
    if (auto* error = std::get_if<Diagnostic>(&compiled)) { return *error; }
    return std::monostate{};
}

void specialize(ToolDescriptor& tool, std::span<const FixedToolParameter> params, std::span<const ToolResourceBinding>)
{
    tool.inputs.clear();
    const auto* groups = fixed(params, "groups");
    if (!groups) { return; }
    auto decoded = decode_groups(*groups);
    const auto* list = std::get_if<std::vector<Group>>(&decoded);
    if (!list) { return; }
    const auto* combine = fixed(params, "format_combine");
    for (const auto& group : *list) {
        for (const auto& rule : group.rules) {
            if (rule.constant) { continue; }
            InputDescriptor input{rule.id, group.name + " · " + std::string(rule.id.text()),
                DataType::optional(source_type(rule)), true, {}, {}, {}, {}};
            input.binding.allowed_sources = {BindingSourceKind::RunOutput, BindingSourceKind::PublicInput,
                                            BindingSourceKind::GlobalRead, BindingSourceKind::Constant};
            input.binding.allowed_conversions = {ConversionKind::WrapOptional};
            input.binding.required_absence = std::vector{MissingReason::NotSelected};
            input.binding.allow_bound_none = combine && combine->as_bool() && *combine->as_bool();
            input.binding.allow_dynamic_index = true;
            tool.inputs.push_back(std::move(input));
        }
    }
}

class Formatter final : public ToolInstance {
public:
    Formatter(const ToolExecutionConfiguration& config, FormatProgram program) : ToolInstance(config), program_(std::move(program)) {}
private:
    Result<InvocationStart> begin(std::shared_ptr<const InvocationContext> context, InvocationCompletion) override
    {
        const auto started = std::chrono::steady_clock::now();
        const auto& call = context->data();
        auto rendered = render_format(program_, call.inputs);
        if (auto* error = std::get_if<Diagnostic>(&rendered)) { return std::move(*error); }
        auto result_text = DataValue::string(std::get<std::string>(rendered));
        if (auto* error = std::get_if<Diagnostic>(&result_text)) { return std::move(*error); }
        ToolCompletion result{call.identity, ToolCompletionStatus::Succeeded, ToolJudgement::NotEvaluated,
            {{key<OutputId>("text"), std::get<DataValue>(result_text)}, {key<OutputId>("module_status"), DataValue::integer(1)}}, {}};
        result.elapsed = std::chrono::steady_clock::now() - started;
        result.outputs.push_back({key<OutputId>("elapsed_ms"), std::get<DataValue>(DataValue::real(
            std::chrono::duration<double, std::milli>(*result.elapsed).count()))});
        return InvocationStart{std::move(result)};
    }
    FormatProgram program_;
};
class Factory final : public ToolInstanceFactory {
    Result<std::shared_ptr<ToolInstance>> create(const ToolExecutionConfiguration& config) override
    {
        const auto& params = config.data().parameters;
        const auto* rules = fixed(params, "groups");
        const auto* ending_param = fixed(params, "terminator");
        const auto* combine = fixed(params, "format_combine");
        const auto* fill = fixed(params, "zero_fill");
        const auto* separator = fixed(params, "group_separator");
        if (!rules || !ending_param || !combine || !fill || !separator ||
            !combine->as_bool() || !fill->as_bool() || !separator->as_string()) {
            return Diagnostic{ErrorCode::InvalidDescriptor, Severity::Error, {}, "格式化工具缺少有效的固定参数。"};
        }
        auto groups = decode_groups(*rules);
        if (auto* error = std::get_if<Diagnostic>(&groups)) { return *error; }
        auto ending = decode_terminator(*ending_param);
        if (auto* error = std::get_if<Diagnostic>(&ending)) { return *error; }
        Configuration settings{std::get<std::vector<Group>>(std::move(groups)), *combine->as_bool(), *fill->as_bool(),
            *separator->as_string(), std::get<Terminator>(ending)};
        auto compiled = compile_format(settings);
        if (auto* error = std::get_if<Diagnostic>(&compiled)) { return *error; }
        return std::shared_ptr<ToolInstance>{std::make_shared<Formatter>(config, std::get<FormatProgram>(std::move(compiled)))};
    }
};
} // namespace

DataType source_type(const Rule& rule)
{
    auto type = scalar_type(rule.type);
    if (rule.list) { type = DataType::list(type); }
    return rule.optional ? DataType::optional(type) : type;
}
ConfigValue terminator_value(Terminator ending)
{ return std::get<ConfigValue>(ConfigValue::enumeration(types().terminator, key<EnumMemberId>(endings[static_cast<int>(ending)]))); }

Result<Terminator> decode_terminator(const ConfigValue& value)
{
    if (value.type() != types().terminator) {
        DiagnosticLocation where; where.parameter = key<ParameterId>("terminator");
        return Diagnostic{ErrorCode::TypeMismatch, Severity::Error, std::move(where), "字符串结束符类型无效。"};
    }
    const auto i = std::ranges::find(endings, value.as_enum()->text());
    return static_cast<Terminator>(i - std::begin(endings));
}

Result<ConfigValue> encode_groups(std::span<const Group> groups)
{
    std::vector<ConfigValue> encoded;
    for (const auto& group : groups) {
        const auto name = ConfigValue::string(group.name);
        if (auto* error = std::get_if<Diagnostic>(&name)) { return *error; }
        std::vector<ConfigValue> rows;
        for (const auto& rule : group.rules) {
            auto row = encode_rule(rule, encoded.size(), rows.size());
            if (auto* error = std::get_if<Diagnostic>(&row)) { return *error; }
            rows.push_back(std::get<ConfigValue>(std::move(row)));
        }
        encoded.push_back(std::get<ConfigValue>(ConfigValue::record(types().group, {
            {key<FieldId>("group_id"), text(group.id.text())}, {key<FieldId>("name"), std::get<ConfigValue>(name)},
            {key<FieldId>("rules"), std::get<ConfigValue>(ConfigValue::list(types().rule, rows))}})));
    }
    return ConfigValue::list(types().group, encoded);
}
Result<std::vector<Group>> decode_groups(const ConfigValue& value)
{
    if (value.type() != DataType::list(types().group)) { return issue(ErrorCode::TypeMismatch, "格式化规则组类型错误。"); }
    std::vector<Group> groups;
    for (const auto& item : *value.elements()) {
        auto id = SchemaIdFactory::parse<SchemaId>(*item.field(key<FieldId>("group_id"))->as_string());
        if (!std::holds_alternative<SchemaId>(id)) { return issue(ErrorCode::InvalidSchemaId, "规则组标识无效。", groups.size()); }
        Group group{std::get<SchemaId>(id), *item.field(key<FieldId>("name"))->as_string(), {}};
        for (const auto& row : *item.field(key<FieldId>("rules"))->elements()) {
            auto rule = decode_rule(row, groups.size(), group.rules.size());
            if (auto* error = std::get_if<Diagnostic>(&rule)) { return *error; }
            group.rules.push_back(std::get<Rule>(std::move(rule)));
        }
        groups.push_back(std::move(group));
    }
    return groups;
}

ToolRegistration registration()
{
    ToolDescriptor tool{key<ToolTypeId>(tool_id), "格式化", 1, {key<SchemaId>(tool_id),1,{}}, {}, {}, {}, {}, {}, {}, {}, {}, {}, {}};
    const auto empty_groups = std::get<ConfigValue>(ConfigValue::list(types().group, {}));
    ParameterDescriptor groups{key<ParameterId>("groups"), "格式化规则组", empty_groups.type(), false, empty_groups, {}, {}, {}};
    groups.binding.time = BindingTime::SnapshotBuild;
    groups.structural = true;
    groups.validate_value = validate_groups;
    tool.parameters.push_back(std::move(groups));
    const auto add = [&](std::string_view id, std::string name, ConfigValue initial) -> ParameterDescriptor& {
        ParameterDescriptor p{key<ParameterId>(id), std::move(name), initial.type(), false, initial, {}, {}, {}};
        p.binding.time = BindingTime::SnapshotBuild;
        return tool.parameters.emplace_back(std::move(p));
    };
    add("format_combine", "格式化合并", ConfigValue::boolean(false)).structural = true;
    add("zero_fill", "数值补零", ConfigValue::boolean(true));
    add("group_separator", "组间分隔符", text(""));
    add("terminator", "字符串结束符", terminator_value(Terminator::None));
    tool.outputs = {{key<OutputId>("text"), "格式化结果", DataType::string(), {}},
        {key<OutputId>("module_status"), "模块状态", DataType::integer(), {}},
        {key<OutputId>("elapsed_ms"), "耗时（ms）", DataType::real(), {}}};
    tool.outputs.front().display_items = {key<SchemaId>("text")};
    tool.module_status_output = key<OutputId>("module_status");
    tool.execution.retry = ToolRetry::Idempotent;
    tool.specialize = specialize;
    const auto schema_id = tool.schema.id;
    return {std::move(tool), {schema_id,1,1,{}}, std::make_shared<Factory>()};
}
} // namespace visionpro::tools::formatting
