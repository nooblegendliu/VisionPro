#include "formatting_model.hpp"

#include <visionpro/core/text.hpp>
#include <algorithm>
#include <chrono>
#include <charconv>
#include <limits>

namespace visionpro::tools::formatting {
using namespace core;
using detail::key;
using detail::issue;

Diagnostic detail::issue(ErrorCode code, std::string message, std::optional<std::size_t> row,
                         std::optional<std::size_t> part, std::string_view field)
{
    DiagnosticLocation where;
    where.parameter = key<ParameterId>("settings");
    if (row) {
        message = "第 " + std::to_string(*row) + " 行" + (part ? "，片段 " + std::to_string(*part) : "") + " · " + message;
        where.path.emplace_back(DiagnosticElementIndex{*row});
    }
    if (part) {
        where.path.emplace_back(key<FieldId>("parts"));
        where.path.emplace_back(DiagnosticElementIndex{*part});
    }
    if (!field.empty()) { where.path.emplace_back(key<FieldId>(field)); }
    return {code, Severity::Error, std::move(where), std::move(message)};
}

namespace {
DataType enumeration(std::string_view id, std::initializer_list<std::string_view> names)
{
    std::vector<EnumMember> members;
    for (auto name : names) { members.push_back({key<EnumMemberId>(name), std::string(name)}); }
    return std::get<DataType>(DataType::enumeration(key<SchemaId>(id), version, members));
}

struct Types {
    DataType scalar = enumeration("visionpro.logic.format.Scalar", {"Integer","Real","String"});
    DataType terminator = enumeration("visionpro.logic.format.Terminator", {"None","CR","LF","CRLF"});
    DataType item = std::get<DataType>(DataType::record(key<SchemaId>("visionpro.logic.format.Item"), version, {
        {key<FieldId>("text"), DataType::string()}, {key<FieldId>("input"), DataType::string()},
        {key<FieldId>("type"), scalar}, {key<FieldId>("list"), DataType::boolean()},
        {key<FieldId>("optional"), DataType::boolean()}, {key<FieldId>("format"), DataType::string()},
        {key<FieldId>("index"), DataType::integer()}}));
    DataType part = std::get<DataType>(DataType::record(key<SchemaId>("visionpro.logic.format.Part"), version, {
        {key<FieldId>("array"), DataType::boolean()}, {key<FieldId>("items"), DataType::list(item)},
        {key<FieldId>("separator"), DataType::string()}, {key<FieldId>("index"), DataType::string()},
        {key<FieldId>("index_source"), DataType::string()}}));
    DataType row = std::get<DataType>(DataType::record(key<SchemaId>("visionpro.logic.format.Row"), version, {
        {key<FieldId>("parts"), DataType::list(part)}, {key<FieldId>("end"), terminator}}));
    DataType settings = std::get<DataType>(DataType::record(key<SchemaId>("visionpro.logic.format.Settings"), version, {
        {key<FieldId>("rows"), DataType::list(row)}, {key<FieldId>("separator"), DataType::string()},
        {key<FieldId>("array_separator"), DataType::string()}}));
};
const Types& types() { static const Types result; return result; }
constexpr std::string_view scalar_names[]{"Integer","Real","String"};
constexpr std::string_view endings[]{"None","CR","LF","CRLF"};

const ConfigValue& field(const ConfigValue& v, std::string_view name) { return *v.field(key<FieldId>(name)); }
const std::string& string_field(const ConfigValue& v, std::string_view name) { return *field(v, name).as_string(); }
ConfigValue text(std::string_view s) { return std::get<ConfigValue>(ConfigValue::string(s)); }
ConfigValue member(const DataType& type, std::string_view name)
{ return std::get<ConfigValue>(ConfigValue::enumeration(type, key<EnumMemberId>(name))); }

ConfigValue encode_item(const auto& part)
{
    const auto* sub = std::get_if<Subscription>(&part);
    return std::get<ConfigValue>(ConfigValue::record(types().item, {
        {key<FieldId>("text"), text(sub ? "" : std::get<std::string>(part))},
        {key<FieldId>("input"), text(sub ? sub->id.text() : "")},
        {key<FieldId>("type"), member(types().scalar, sub ? scalar_names[static_cast<int>(sub->type)] : "String")},
        {key<FieldId>("list"), ConfigValue::boolean(sub && sub->list)},
        {key<FieldId>("optional"), ConfigValue::boolean(sub && sub->optional)},
        {key<FieldId>("format"), text(sub ? sub->format : "")},
        {key<FieldId>("index"), ConfigValue::integer(sub ? sub->index : 0)}}));
}

Result<Part> decode_part(const ConfigValue& value, std::size_t row, std::size_t position)
{
    const auto invalid = [&](std::string message) { return issue(ErrorCode::InvalidValue, std::move(message), row, position); };
    const bool array = *field(value,"array").as_bool();
    const auto& items = *field(value,"items").elements();
    const auto& separator = string_field(value,"separator");
    const auto& index = string_field(value,"index");
    const auto& source = string_field(value,"index_source");
    if (!array && (items.size() != 1 || !separator.empty() || !index.empty() || !source.empty())) {
        return invalid("普通片段只能包含一项，不能设置数组参数。");
    }
    Array group;
    for (const auto& item : items) {
        const auto& input = string_field(item,"input");
        const auto& literal = string_field(item,"text");
        const auto& format = string_field(item,"format");
        const auto type = field(item,"type").as_enum()->text();
        const bool list = *field(item,"list").as_bool(), optional = *field(item,"optional").as_bool();
        const auto offset = *field(item,"index").as_int64();
        if (input.empty()) {
            if (type != "String" || list || optional || !format.empty() || offset) { return invalid("文本片段含订阅参数。"); }
            if (!array) { return Part{literal}; }
            group.items.emplace_back(literal);
        } else {
            const auto parsed = SchemaIdFactory::parse<InputId>(input);
            const auto* id = std::get_if<InputId>(&parsed);
            if (!id || !literal.empty() || offset < 0 || offset > std::numeric_limits<std::int32_t>::max()) {
                return invalid("订阅标识、内容或下标无效。");
            }
            Subscription sub{*id, type == "Integer" ? Scalar::Integer : type == "Real" ? Scalar::Real : Scalar::String,
                             list, optional, format, static_cast<std::uint32_t>(offset)};
            if (!array) { return Part{sub}; }
            group.items.emplace_back(std::move(sub));
        }
    }
    group.separator = separator;
    if (!source.empty()) {
        const auto parsed = SchemaIdFactory::parse<InputId>(source);
        if (!index.empty() || !std::holds_alternative<InputId>(parsed)) { return invalid("数组下标订阅无效。"); }
        group.index = std::get<InputId>(parsed);
    } else if (index != "*") {
        std::uint32_t number{};
        const auto parsed = std::from_chars(index.data(), index.data() + index.size(), number);
        if (parsed.ec != std::errc{} || parsed.ptr != index.data() + index.size() || std::to_string(number) != index) {
            return invalid("数组下标只接受非负整数、* 或 int 单值订阅。");
        }
        group.index = number;
    }
    return Part{std::move(group)};
}

const ConfigValue* settings(std::span<const FixedToolParameter> parameters)
{
    const auto i = std::ranges::find(parameters, key<ParameterId>("settings"), &FixedToolParameter::id);
    return i == parameters.end() ? nullptr : &i->value;
}
Result<std::monostate> validate_settings(const ConfigValue& value)
{
    const auto config = decode(value);
    if (const auto* error = std::get_if<Diagnostic>(&config)) { return *error; }
    return std::monostate{};
}

void specialize(ToolDescriptor& tool, std::span<const FixedToolParameter> params, std::span<const ToolResourceBinding>)
{
    tool.inputs.clear();
    const auto* value = settings(params);
    if (!value) { return; }
    auto config = decode(*value);
    const auto* parsed = std::get_if<Configuration>(&config);
    if (!parsed) { return; }
    const auto add = [&](InputId id, DataType type, std::string label) {
        InputDescriptor input{id, std::move(label), type, true, {}, {}, {}, {}};
        input.binding.allowed_sources = {BindingSourceKind::RunOutput};
        input.binding.allowed_conversions = {ConversionKind::Exact};
        if (type.kind() == TypeKind::Optional) { input.binding.required_absence = std::vector<MissingReason>{}; }
        input.binding.allow_bound_none = false;
        tool.inputs.push_back(std::move(input));
    };
    for (std::size_t i=0; i<parsed->rows.size(); ++i) {
        const auto label = "第 " + std::to_string(i) + " 行 · ";
        const auto subscription = [&](const auto& item) {
            if (const auto* sub = std::get_if<Subscription>(&item)) {
                add(sub->id, source_type(*sub), label + std::string(sub->id.text()));
            }
        };
        for (const auto& part : parsed->rows[i].parts) {
            if (const auto* group = std::get_if<Array>(&part)) {
                for (const auto& item : group->items) { subscription(item); }
                if (const auto* id = std::get_if<InputId>(&group->index)) { add(*id, DataType::integer(), label + "数组下标"); }
            } else { subscription(part); }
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
        const auto* value = settings(config.data().parameters);
        if (!value) { return issue(ErrorCode::InvalidDescriptor, "格式化工具缺少配置。"); }
        auto parsed = decode(*value);
        if (auto* error = std::get_if<Diagnostic>(&parsed)) { return *error; }
        auto compiled = compile_format(std::get<Configuration>(parsed));
        if (auto* error = std::get_if<Diagnostic>(&compiled)) { return *error; }
        return std::shared_ptr<ToolInstance>{std::make_shared<Formatter>(config, std::get<FormatProgram>(std::move(compiled)))};
    }
};
} // namespace

DataType source_type(const Subscription& sub)
{
    auto type = sub.type == Scalar::Integer ? DataType::integer() : sub.type == Scalar::Real ? DataType::real() : DataType::string();
    if (sub.list) { type = DataType::list(type); }
    return sub.optional ? DataType::optional(type) : type;
}

std::optional<Scalar> scalar_type(const DataType& type)
{
    const auto* current = &type;
    if (current->kind() == TypeKind::Optional) { current = current->element_type(); }
    if (current->kind() == TypeKind::List) { current = current->element_type(); }
    switch (current->kind()) {
    case TypeKind::Int64: return Scalar::Integer;
    case TypeKind::Float64: return Scalar::Real;
    case TypeKind::String: return Scalar::String;
    default: return {};
    }
}

Result<ConfigValue> encode(const Configuration& config)
{
    auto valid = compile_format(config);
    if (auto* error = std::get_if<Diagnostic>(&valid)) { return *error; }
    std::vector<ConfigValue> rows;
    for (const auto& row : config.rows) {
        std::vector<ConfigValue> parts;
        for (const auto& part : row.parts) {
            const auto* group = std::get_if<Array>(&part);
            std::vector<ConfigValue> items;
            std::string index, source;
            if (group) {
                for (const auto& item : group->items) { items.push_back(encode_item(item)); }
                if (const auto* id = std::get_if<InputId>(&group->index)) { source = id->text(); }
                else if (const auto* n = std::get_if<std::uint32_t>(&group->index)) { index = std::to_string(*n); }
                else { index = "*"; }
            } else { items.push_back(encode_item(part)); }
            parts.push_back(std::get<ConfigValue>(ConfigValue::record(types().part, {
                {key<FieldId>("array"), ConfigValue::boolean(group != nullptr)},
                {key<FieldId>("items"), std::get<ConfigValue>(ConfigValue::list(types().item, items))},
                {key<FieldId>("separator"), text(group ? group->separator : "")},
                {key<FieldId>("index"), text(index)}, {key<FieldId>("index_source"), text(source)}})));
        }
        rows.push_back(std::get<ConfigValue>(ConfigValue::record(types().row, {
            {key<FieldId>("parts"), std::get<ConfigValue>(ConfigValue::list(types().part, parts))},
            {key<FieldId>("end"), member(types().terminator, endings[static_cast<int>(row.end)])}})));
    }
    return ConfigValue::record(types().settings, {
        {key<FieldId>("rows"), std::get<ConfigValue>(ConfigValue::list(types().row, rows))},
        {key<FieldId>("separator"), text(config.separator)}, {key<FieldId>("array_separator"), text(config.array_separator)}});
}

Result<Configuration> decode(const ConfigValue& value)
{
    if (value.type() != types().settings) { return issue(ErrorCode::TypeMismatch, "需要新版格式化配置。"); }
    Configuration config;
    config.separator = string_field(value,"separator");
    config.array_separator = string_field(value,"array_separator");
    for (const auto& encoded : *field(value,"rows").elements()) {
        Row row;
        row.end = static_cast<Terminator>(std::ranges::find(endings, field(encoded,"end").as_enum()->text()) - std::begin(endings));
        for (const auto& item : *field(encoded,"parts").elements()) {
            auto part = decode_part(item, config.rows.size(), row.parts.size());
            if (auto* error = std::get_if<Diagnostic>(&part)) { return *error; }
            row.parts.push_back(std::get<Part>(std::move(part)));
        }
        config.rows.push_back(std::move(row));
    }
    auto valid = compile_format(config);
    if (auto* error = std::get_if<Diagnostic>(&valid)) { return *error; }
    return config;
}

ToolRegistration registration()
{
    ToolDescriptor tool{key<ToolTypeId>(tool_id), "格式化", version, {key<SchemaId>(tool_id),version,{}}, {}, {}, {}, {}, {}, {}, {}, {}, {}, {}};
    ParameterDescriptor p{key<ParameterId>("settings"), "格式化配置", types().settings, false,
                          std::get<ConfigValue>(encode({})), {}, {}, {}};
    p.binding.time = BindingTime::SnapshotBuild;
    p.structural = true;
    p.validate_value = validate_settings;
    tool.parameters.push_back(std::move(p));
    tool.outputs = {{key<OutputId>("text"), "格式化结果", DataType::string(), {}},
        {key<OutputId>("module_status"), "模块状态", DataType::integer(), {}},
        {key<OutputId>("elapsed_ms"), "耗时（ms）", DataType::real(), {}}};
    tool.outputs.front().display_items = {key<SchemaId>("text")};
    tool.module_status_output = key<OutputId>("module_status");
    tool.execution.retry = ToolRetry::Idempotent;
    tool.specialize = specialize;
    const auto schema_id = tool.schema.id;
    return {std::move(tool), {schema_id,version,version,{}}, std::make_shared<Factory>()};
}
} // namespace visionpro::tools::formatting
