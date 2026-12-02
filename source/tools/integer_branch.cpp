#include "integer_branch.hpp"

#include <visionpro/core/schema_id_factory.hpp>

#include <algorithm>
#include <chrono>
#include <set>

namespace visionpro::tools::integer_branch {
using namespace core;
namespace {
template<SchemaIdentity Id> Id key(std::string_view name)
{ return std::get<Id>(SchemaIdFactory::parse<Id>(name)); }

const DataType& route_type()
{
    static const auto type = std::get<DataType>(DataType::record(key<SchemaId>("visionpro.logic.branch.Route"), 1, {
        {key<FieldId>("route_id"), DataType::string()}, {key<FieldId>("name"), DataType::string()},
        {key<FieldId>("value"), DataType::integer()}}));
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

Result<std::monostate> validate_routes(const ConfigValue& value)
{
    auto decoded = decode_routes(value);
    if (const auto* issue = std::get_if<Diagnostic>(&decoded)) { return *issue; }
    const auto& routes = std::get<std::vector<Route>>(decoded);
    if (routes.empty()) { return invalid(ErrorCode::MissingRequiredValue, "请添加分路。"); }
    std::set<std::int64_t> values;
    for (std::size_t i = 0; i < routes.size(); ++i) {
        const auto& route = routes[i];
        if (route.name.empty() || route.name.find('\0') != std::string::npos) {
            return invalid(ErrorCode::InvalidValue, "请输入有效的分路名称。", i, "name");
        }
        if (!values.insert(route.value).second) {
            return invalid(ErrorCode::ConstraintViolation, "同一个整数值只能匹配一条分路。", i, "value");
        }
    }
    return std::monostate{};
}

void specialize(ToolDescriptor& tool, std::span<const FixedToolParameter> fixed, std::span<const ToolResourceBinding>)
{
    tool.control_outputs.clear();
    const auto found = std::ranges::find(fixed, key<ParameterId>("routes"), &FixedToolParameter::id);
    if (found == fixed.end()) { return; }
    const auto decoded = decode_routes(found->value);
    if (const auto* routes = std::get_if<std::vector<Route>>(&decoded)) {
        tool.control_outputs.reserve(routes->size());
        for (const auto& route : *routes) { tool.control_outputs.push_back({route.id, route.name}); }
    }
}

class Branch final : public ToolInstance {
public:
    Branch(const ToolExecutionConfiguration& config, std::vector<Route> routes)
        : ToolInstance(config), routes_(std::move(routes)) {}
private:
    Result<InvocationStart> begin(std::shared_ptr<const InvocationContext> context, InvocationCompletion) override
    {
        const auto start = std::chrono::steady_clock::now();
        const auto& call = context->data();
        const auto& input = call.inputs.front().value;
        const auto route = std::ranges::find(routes_, *input.as_int64(), &Route::value);
        const auto name = route == routes_.end() ? std::string_view{} : std::string_view{route->name};
        ToolCompletion result{call.identity, ToolCompletionStatus::Succeeded, ToolJudgement::NotEvaluated,
            {{key<OutputId>("transfer_flag"), input},
             {key<OutputId>("branch_route"), std::get<DataValue>(DataValue::string(name))},
             {key<OutputId>("module_status"), DataValue::integer(1)}}, {}};
        if (route != routes_.end()) { result.selected_control_outputs.push_back(route->id); }
        result.elapsed = std::chrono::steady_clock::now() - start;
        result.outputs.push_back({key<OutputId>("elapsed_ms"), std::get<DataValue>(
            DataValue::real(std::chrono::duration<double, std::milli>(*result.elapsed).count()))});
        return InvocationStart{std::move(result)};
    }
    std::vector<Route> routes_;
};

class Factory final : public ToolInstanceFactory {
    Result<std::shared_ptr<ToolInstance>> create(const ToolExecutionConfiguration& config) override
    {
        auto decoded = decode_routes(config.data().parameters.front().value);
        if (const auto* issue = std::get_if<Diagnostic>(&decoded)) { return *issue; }
        return std::shared_ptr<ToolInstance>{std::make_shared<Branch>(config, std::get<std::vector<Route>>(std::move(decoded)))};
    }
};
} // namespace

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
             {key<FieldId>("name"), std::get<ConfigValue>(name)}, {key<FieldId>("value"), ConfigValue::integer(route.value)}})));
    }
    return ConfigValue::list(route_type(), rows);
}

Result<std::vector<Route>> decode_routes(const ConfigValue& value)
{
    if (value.type() != DataType::list(route_type())) {
        return invalid(ErrorCode::TypeMismatch, "分路配置需要 Route v1 记录列表。");
    }
    std::vector<Route> routes;
    routes.reserve(value.elements()->size());
    std::set<ControlOutputId> ids;
    for (const auto& row : *value.elements()) {
        const auto parsed = SchemaIdFactory::parse<ControlOutputId>(*row.field(key<FieldId>("route_id"))->as_string());
        const auto* id = std::get_if<ControlOutputId>(&parsed);
        if (!id) { return invalid(ErrorCode::InvalidSchemaId, "分路标识无效。", routes.size(), "route_id"); }
        if (!ids.insert(*id).second) { return invalid(ErrorCode::DuplicateIdentity, "分路标识重复。", routes.size(), "route_id"); }
        routes.push_back({*id, *row.field(key<FieldId>("name"))->as_string(), *row.field(key<FieldId>("value"))->as_int64()});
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
    routes.validate_value = validate_routes;
    tool.parameters.push_back(std::move(routes));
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
    const auto schema = tool.schema.id;
    return {std::move(tool), {schema, 1, 1, {}}, std::make_shared<Factory>()};
}
} // namespace visionpro::tools::integer_branch
