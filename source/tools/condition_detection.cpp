#include "condition_detection_model.hpp"

#include <algorithm>
#include <chrono>
#include <map>
#include <type_traits>

namespace visionpro::tools::condition_detection {
using namespace core;
namespace {
DataValue text(std::string_view value)
{ return std::get<DataValue>(DataValue::string(value)); }

DataValue number(std::int64_t value) { return DataValue::integer(value); }
DataValue number(double value) { return std::get<DataValue>(DataValue::real(value)); }

template<class Range, class Numeric>
DataValue measurements(const DataType& type, const Range& range, Numeric actual)
{
    return DataValue::some(std::get<DataValue>(DataValue::record(type, {
        {key<FieldId>("actual"), number(actual)}, {key<FieldId>("minimum"), number(range.minimum)},
        {key<FieldId>("maximum"), number(range.maximum)}})));
}

struct RowResult { bool passed; DataValue detail; };

Result<RowResult> evaluate(const Row& row, std::size_t index, const DataValue& value,
                           const DataValue* lower, const DataValue* upper)
{
    const auto& t = types();
    auto integer = DataValue::none(t.integer_values), real = DataValue::none(t.real_values);
    const auto passed = std::visit([&](auto range) -> std::optional<bool> {
        // Resolve into a per-call copy. Keep integer limits out of floating-point arithmetic.
        constexpr bool integral = std::is_same_v<decltype(range), IntegerRange>;
        const auto read = [integral](const DataValue& v) {
            if constexpr (integral) { return *v.as_int64(); }
            else { return *v.as_float64(); }
        };
        if (lower) { range.minimum = read(*lower); }
        if (upper) { range.maximum = read(*upper); }
        if (range.minimum > range.maximum) { return {}; }
        const auto actual = read(value);
        if constexpr (integral) { integer = measurements(t.integer_values, range, actual); }
        else { real = measurements(t.real_values, range, actual); }
        return range.minimum <= actual && actual <= range.maximum;
    }, row.range);
    if (!passed) {
        DiagnosticLocation where;
        where.input = lower ? minimum_input(row.id) : maximum_input(row.id);
        return Diagnostic{ErrorCode::ConstraintViolation, Severity::Error, std::move(where),
                          row.name + "：本次调用的下限大于上限。"};
    }
    const auto kind = std::holds_alternative<IntegerRange>(row.range) ? "Int" : "Float";
    return RowResult{*passed, std::get<DataValue>(DataValue::record(t.detail, {
        {key<FieldId>("condition_id"), text(row.id.text())}, {key<FieldId>("name"), text(row.name)},
        {key<FieldId>("comment"), text(row.comment)}, {key<FieldId>("index"), DataValue::integer(static_cast<std::int64_t>(index))},
        {key<FieldId>("value_type"), std::get<DataValue>(DataValue::enumeration(t.kind, key<EnumMemberId>(kind)))},
        {key<FieldId>("result"), text(*passed ? "OK" : "NG")}, {key<FieldId>("integer_values"), integer},
        {key<FieldId>("real_values"), real}}))};
}

class Detection final : public ToolInstance {
public:
    Detection(const ToolExecutionConfiguration& configuration, std::vector<Row> rows, bool all)
        : ToolInstance(configuration), rows_(std::move(rows)), all_(all) {}

private:
    Result<InvocationStart> begin(std::shared_ptr<const InvocationContext> context, InvocationCompletion completion) override
    {
        const auto start = std::chrono::steady_clock::now();
        const auto& call = context->data();
        std::map<InputId, const DataValue*> inputs;
        for (const auto& input : call.inputs) { inputs.emplace(input.id, input.value.optional_value()); }
        std::vector<DataValue> results, statuses, details;
        results.reserve(rows_.size());
        statuses.reserve(rows_.size());
        details.reserve(rows_.size());
        bool passed = all_;
        for (const auto& row : rows_) {
            if (completion.cancellation_requested()) {
                return InvocationStart{ToolCompletion{call.identity, ToolCompletionStatus::Cancelled,
                                                       ToolJudgement::NotEvaluated, {}, {}}};
            }
            const auto input = inputs.find(row.id);
            if (input == inputs.end() || !input->second) {
                DiagnosticLocation where;
                where.input = row.id;
                return Diagnostic{ErrorCode::InputUnavailable, Severity::Error, std::move(where),
                                  row.name + "：本次调用缺少条件值。"};
            }
            auto evaluation = evaluate(row, details.size(), *input->second,
                                       inputs.at(minimum_input(row.id)), inputs.at(maximum_input(row.id)));
            if (const auto* issue = std::get_if<Diagnostic>(&evaluation)) { return *issue; }
            auto& item = std::get<RowResult>(evaluation);
            passed = all_ ? (passed && item.passed) : (passed || item.passed);
            results.push_back(text(item.passed ? "OK" : "NG"));
            statuses.push_back(DataValue::integer(item.passed ? 1 : 0));
            details.push_back(std::move(item.detail));
        }
        ToolCompletion result{call.identity, ToolCompletionStatus::Succeeded, passed ? ToolJudgement::OK : ToolJudgement::NG,
            {{key<OutputId>("module_status"), DataValue::integer(passed ? 1 : 0)}, {key<OutputId>("result_text"), text(passed ? "OK" : "NG")},
             {key<OutputId>("result_int"), DataValue::integer(passed ? 1 : 0)},
             {key<OutputId>("condition_results"), std::get<DataValue>(DataValue::list(DataType::string(), results))},
             {key<OutputId>("condition_statuses"), std::get<DataValue>(DataValue::list(DataType::integer(), statuses))},
             {key<OutputId>("details"), std::get<DataValue>(DataValue::list(types().detail, details))}}, {}};
        result.elapsed = std::chrono::steady_clock::now() - start;
        result.outputs.push_back({key<OutputId>("elapsed_ms"), number(std::chrono::duration<double, std::milli>(*result.elapsed).count())});
        return InvocationStart{std::move(result)};
    }

    std::vector<Row> rows_;
    bool all_;
};

class Factory final : public ToolInstanceFactory {
    Result<std::shared_ptr<ToolInstance>> create(const ToolExecutionConfiguration& configuration) override
    {
        const auto& parameters = configuration.data().parameters;
        const auto fixed = [&](std::string_view name) -> const ConfigValue& {
            return std::ranges::find(parameters, key<ParameterId>(name), &FixedToolParameter::id)->value;
        };
        auto decoded = decode_rows(fixed("conditions"));
        if (const auto* issue = std::get_if<Diagnostic>(&decoded)) { return *issue; }
        return std::shared_ptr<ToolInstance>{std::make_shared<Detection>(configuration,
            std::get<std::vector<Row>>(std::move(decoded)), fixed("judge_mode").as_enum()->text() == "All")};
    }
};
} // namespace

ToolRegistration registration()
{
    auto tool = descriptor();
    const auto schema_id = tool.schema.id;
    return {std::move(tool), {schema_id, 1, 1, {}}, std::make_shared<Factory>()};
}

} // namespace visionpro::tools::condition_detection
