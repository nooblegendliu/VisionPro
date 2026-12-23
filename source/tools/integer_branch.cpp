#include "integer_branch.hpp"

#include <visionpro/core/schema_id_factory.hpp>

#include <algorithm>
#include <chrono>
#include <map>
#include <set>

namespace visionpro::tools::integer_branch {
using namespace core;
namespace {
template<SchemaIdentity Id> Id key(std::string_view name)
{ return std::get<Id>(SchemaIdFactory::parse<Id>(name)); }

const DataType& mode_type()
{
    static const auto type = std::get<DataType>(DataType::enumeration(key<SchemaId>("visionpro.logic.branch.Mode"), 1,
        {{key<EnumMemberId>("Value"), "按值索引"}, {key<EnumMemberId>("Bit"), "按位索引"}}));
    return type;
}

const ConfigValue* fixed_value(std::span<const FixedToolParameter> parameters, std::string_view name)
{
    const auto found = std::ranges::find(parameters, key<ParameterId>(name), &FixedToolParameter::id);
    return found == parameters.end() ? nullptr : &found->value;
}

Result<Mode> fixed_mode(std::span<const FixedToolParameter> parameters)
{
    if (const auto* value = fixed_value(parameters, "mode")) { return decode_mode(*value); }
    return Mode::Value;
}

const DataType& route_type()
{
    static const auto type = std::get<DataType>(DataType::record(key<SchemaId>("visionpro.logic.branch.Route"), 2, {
        {key<FieldId>("route_id"), DataType::string()}, {key<FieldId>("name"), DataType::string()},
        {key<FieldId>("value"), DataType::integer()}, {key<FieldId>("configured"), DataType::boolean()}}));
    return type;
}

Diagnostic invalid(ErrorCode code, std::string message, std::optional<std::size_t> row = {}, std::string_view field = {})
{
    DiagnosticLocation location;
    location.parameter = key<ParameterId>("routes");
    if (row) { location.path.emplace_back(DiagnosticElementIndex{*row}); }
    if (!field.empty()) { location.path.emplace_back(key<FieldId>(field)); }
    return {code, Severity::Error, std::move(location), std::move(message)};
}

Result<std::vector<Route>> checked_routes(const ConfigValue& value, Mode mode)
{
    auto decoded = decode_routes(value);
    if (const auto* issue = std::get_if<Diagnostic>(&decoded)) { return *issue; }
    const auto& routes = std::get<std::vector<Route>>(decoded);
    if (routes.empty()) { return invalid(ErrorCode::MissingRequiredValue, "请先连接执行模块。"); }
    for (std::size_t i = 0; i < routes.size(); ++i) {
        const auto& route = routes[i];
        if (route.name.empty() || route.name.find('\0') != std::string::npos) {
            return invalid(ErrorCode::InvalidValue, "请输入有效的分路名称。", i, "name");
        }
        if (!route.configured) {
            return invalid(ErrorCode::MissingRequiredValue,
                mode == Mode::Bit ? "请填写位序。" : "请填写条件输入值。", i, "value");
        }
        if (mode == Mode::Bit && (route.value < 0 || route.value >= 64)) {
            return invalid(ErrorCode::ConstraintViolation, "位序必须在 0 到 63 之间。", i, "value");
        }
    }
    return decoded;
}

template<Mode mode> Result<std::monostate> validate_routes(const ConfigValue& value)
{
    auto decoded = checked_routes(value, mode);
    if (const auto* issue = std::get_if<Diagnostic>(&decoded)) { return *issue; }
    return std::monostate{};
}

void specialize(ToolDescriptor& tool, std::span<const FixedToolParameter> fixed, std::span<const ToolResourceBinding>)
{
    tool.control_outputs.clear();
    const auto mode = fixed_mode(fixed);
    auto descriptor = std::ranges::find(tool.parameters, key<ParameterId>("routes"), &ParameterDescriptor::id);
    const auto* selected = std::get_if<Mode>(&mode);
    descriptor->validate_value = selected && *selected == Mode::Bit ? validate_routes<Mode::Bit> : validate_routes<Mode::Value>;
    const auto* configured = fixed_value(fixed, "routes");
    if (!configured) { return; }
    const auto decoded = decode_routes(*configured);
    if (const auto* routes = std::get_if<std::vector<Route>>(&decoded)) {
        tool.control_outputs.reserve(routes->size());
        for (const auto& route : *routes) { tool.control_outputs.push_back({route.id, route.name}); }
    }
}

class Branch final : public ToolInstance {
public:
    Branch(const ToolExecutionConfiguration& config, Mode mode, std::vector<Route> routes)
        : ToolInstance(config), mode_(mode), routes_(std::move(routes))
    {
        for (const auto& target : config.data().control_targets) { numbers_.emplace(target.outlet, target.number); }
    }
private:
    Result<InvocationStart> begin(std::shared_ptr<const InvocationContext> context, InvocationCompletion completion) override
    {
        const auto start = std::chrono::steady_clock::now();
        const auto& call = context->data();
        const auto& input = call.inputs.front().value;
        const std::int64_t flag = *input.as_int64();
        const auto bits = static_cast<std::uint64_t>(flag);
        ToolCompletion result{call.identity, ToolCompletionStatus::Succeeded, ToolJudgement::NotEvaluated, {}, {}};
        std::string targets;
        for (const auto& route : routes_) {
            if (completion.cancellation_requested()) {
                return InvocationStart{ToolCompletion{call.identity, ToolCompletionStatus::Cancelled,
                                                       ToolJudgement::NotEvaluated, {}, {}}};
            }
            const bool matched = mode_ == Mode::Value ? flag == route.value : ((bits >> route.value) & std::uint64_t{1}) != 0;
            if (!matched) { continue; }
            result.selected_control_outputs.push_back(route.id);
            if (const auto it = numbers_.find(route.id); it != numbers_.end()) {
                if (!targets.empty()) { targets += ','; }
                targets += std::to_string(it->second);
            }
        }
        result.outputs = {{key<OutputId>("transfer_flag"), input},
                          {key<OutputId>("branch_route"), std::get<DataValue>(DataValue::string(targets))},
                          {key<OutputId>("module_status"), DataValue::integer(1)}};
        result.elapsed = std::chrono::steady_clock::now() - start;
        result.outputs.push_back({key<OutputId>("elapsed_ms"), std::get<DataValue>(
            DataValue::real(std::chrono::duration<double, std::milli>(*result.elapsed).count()))});
        return InvocationStart{std::move(result)};
    }
    Mode mode_;
    std::vector<Route> routes_;
    std::map<ControlOutputId, std::size_t> numbers_;
};

class Factory final : public ToolInstanceFactory {
    Result<std::shared_ptr<ToolInstance>> create(const ToolExecutionConfiguration& config) override
    {
        const auto& fixed = config.data().parameters;
        const auto mode = fixed_mode(fixed);
        if (const auto* issue = std::get_if<Diagnostic>(&mode)) { return *issue; }
        const auto selected = std::get<Mode>(mode);
        const auto* configured = fixed_value(fixed, "routes");
        if (!configured) { return invalid(ErrorCode::MissingRequiredValue, "请先连接执行模块。"); }
        auto decoded = checked_routes(*configured, selected);
        if (const auto* issue = std::get_if<Diagnostic>(&decoded)) { return *issue; }
        return std::shared_ptr<ToolInstance>{std::make_shared<Branch>(config, selected, std::get<std::vector<Route>>(std::move(decoded)))};
    }
};
} // namespace

ConfigValue mode_value(Mode mode)
{
    return std::get<ConfigValue>(ConfigValue::enumeration(mode_type(), key<EnumMemberId>(mode == Mode::Bit ? "Bit" : "Value")));
}

Result<Mode> decode_mode(const ConfigValue& value)
{
    if (value.type() != mode_type()) {
        DiagnosticLocation where;
        where.parameter = key<ParameterId>("mode");
        return Diagnostic{ErrorCode::TypeMismatch, Severity::Error, std::move(where), "分支参数需要选择按值索引或按位索引。"};
    }
    return value.as_enum()->text() == "Bit" ? Mode::Bit : Mode::Value;
}

Result<ConfigValue> encode_routes(std::span<const Route> routes)
{
    std::vector<ConfigValue> rows;
    rows.reserve(routes.size());
    std::set<ControlOutputId> ids;
    for (const auto& route : routes) {
        if (!ids.insert(route.id).second) {
            return invalid(ErrorCode::DuplicateIdentity, "分路标识重复。", rows.size(), "route_id");
        }
        const auto name = ConfigValue::string(route.name);
        if (const auto* issue = std::get_if<Diagnostic>(&name)) {
            return invalid(issue->code, issue->message, rows.size(), "name");
        }
        rows.push_back(std::get<ConfigValue>(ConfigValue::record(route_type(),
            {{key<FieldId>("route_id"), std::get<ConfigValue>(ConfigValue::string(route.id.text()))},
             {key<FieldId>("name"), std::get<ConfigValue>(name)}, {key<FieldId>("value"), ConfigValue::integer(route.value)},
             {key<FieldId>("configured"), ConfigValue::boolean(route.configured)}})));
    }
    return ConfigValue::list(route_type(), rows);
}

Result<std::vector<Route>> decode_routes(const ConfigValue& value)
{
    if (value.type() != DataType::list(route_type())) {
        return invalid(ErrorCode::TypeMismatch, "分路配置需要 Route v2 记录列表。");
    }
    std::vector<Route> routes;
    routes.reserve(value.elements()->size());
    std::set<ControlOutputId> ids;
    for (const auto& row : *value.elements()) {
        const auto parsed = SchemaIdFactory::parse<ControlOutputId>(*row.field(key<FieldId>("route_id"))->as_string());
        const auto* id = std::get_if<ControlOutputId>(&parsed);
        if (!id) { return invalid(ErrorCode::InvalidSchemaId, "分路标识无效。", routes.size(), "route_id"); }
        if (!ids.insert(*id).second) { return invalid(ErrorCode::DuplicateIdentity, "分路标识重复。", routes.size(), "route_id"); }
        routes.push_back({*id, *row.field(key<FieldId>("name"))->as_string(), *row.field(key<FieldId>("value"))->as_int64(),
                          *row.field(key<FieldId>("configured"))->as_bool()});
    }
    return routes;
}

ToolRegistration registration()
{
    ToolDescriptor tool{key<ToolTypeId>(tool_id), "分支模块", 1, {key<SchemaId>(tool_id), 1, {}},
                        {}, {}, {}, {}, {}, {}, {}, {}, {}, {}};
    ParameterDescriptor routes{key<ParameterId>("routes"), "分路", DataType::list(route_type()), true, {}, {}, {}, {}};
    routes.binding.time = BindingTime::SnapshotBuild;
    routes.structural = true;
    routes.validate_value = validate_routes<Mode::Value>;
    ParameterDescriptor mode{key<ParameterId>("mode"), "分支参数", mode_type(), false, mode_value(Mode::Value), {}, {}, {}};
    mode.binding.time = BindingTime::SnapshotBuild;
    mode.structural = true;
    tool.parameters = {std::move(mode), std::move(routes)};
    InputDescriptor input{key<InputId>("value"), "条件输入", DataType::integer(), true, {}, {}, {}, {}};
    input.binding.allowed_sources = {BindingSourceKind::Constant, BindingSourceKind::RunOutput,
                                     BindingSourceKind::PublicInput, BindingSourceKind::GlobalRead};
    input.binding.allowed_conversions = {ConversionKind::Exact};
    input.binding.allow_dynamic_index = true;
    tool.inputs.push_back(std::move(input));
    tool.outputs = {{key<OutputId>("elapsed_ms"), "耗时（ms）", DataType::real(), {}},
                    {key<OutputId>("transfer_flag"), "传输标志", DataType::integer(), {}},
                    {key<OutputId>("module_status"), "模块状态", DataType::integer(), {}},
                    {key<OutputId>("branch_route"), "分支路线", DataType::string(), {}}};
    tool.module_status_output = key<OutputId>("module_status");
    tool.execution.retry = ToolRetry::Idempotent;
    tool.named_success_only = true;
    tool.specialize = specialize;
    // Core validates one-to-one direct links. A named outlet can also be exported without a local target.
    tool.validate_control_targets = [](std::span<const FixedToolParameter>, std::span<const ControlTarget>)
        -> Result<std::monostate> { return std::monostate{}; };
    const auto schema = tool.schema.id;
    return {std::move(tool), {schema, 1, 1, {}}, std::make_shared<Factory>()};
}
} // namespace visionpro::tools::integer_branch
