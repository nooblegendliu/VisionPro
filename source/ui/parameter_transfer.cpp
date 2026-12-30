#include "parameter_transfer.hpp"

#include "image_source_fields.hpp"
#include <condition_detection.hpp>
#include <formatting.hpp>
#include <visionpro/workflow/validation.hpp>

#include <algorithm>
#include <utility>

namespace visionpro::ui {
namespace {
using namespace core;
using namespace workflow;
namespace detection = tools::condition_detection;
namespace formatting = tools::formatting;

const ToolDescriptor* descriptor(const Node& node, const ToolRegistry& registry)
{
    const auto* config = std::get_if<ToolConfiguration>(&node.configuration);
    const auto* tool = config ? registry.find_descriptor(config->type) : nullptr;
    return tool && tool->config_version == config->config_version ? tool : nullptr;
}

const ParameterDescriptor* parameter(const ToolDescriptor& tool, std::string_view name)
{
    const auto field = std::ranges::find_if(tool.parameters, [&](const auto& p) { return p.id.text() == name; });
    return field == tool.parameters.end() ? nullptr : &*field;
}

const Binding* binding(const Node& node, const BindingTarget& target)
{
    const auto found = std::ranges::find(node.bindings, target, &Binding::target);
    return found == node.bindings.end() ? nullptr : &*found;
}

// Only an absent binding gets the descriptor default. A subscription never
// supplies its fallback or the last value observed at run time.
const ConfigValue* effective(const Node& node, const ParameterDescriptor& field)
{
    const auto* bound = binding(node, field.id);
    if (!bound) { return field.default_value ? &*field.default_value : nullptr; }
    if (bound->sources.size() != 1 || bound->cardinality != BindingCardinality::SingleSource
        || bound->conversion != ConversionKind::Exact) { return nullptr; }
    return std::get_if<ConfigValue>(&bound->sources.front());
}

const ConfigValue* effective(const Node& node, const ToolDescriptor& tool, std::string_view name)
{
    const auto* field = parameter(tool, name);
    return field ? effective(node, *field) : nullptr;
}

std::optional<EnumMemberId> method(const Node& node, const ToolDescriptor& tool)
{
    const auto* field = parameter(tool, is_image_threshold(&node) ? "method" : "threshold_method");
    const auto* value = field ? effective(node, *field) : nullptr;
    if (!value || value->type() != field->type || !value->as_enum()) { return {}; }
    return *value->as_enum();
}

bool transferable(const Node& node, const ToolDescriptor& active, const ParameterDescriptor& field)
{
    const auto id = field.id.text();
    if (is_image_threshold(&node)) {
        // Legacy's threshold predates ParameterRole. Keep its direction and
        // all structural modes, region and output settings on the target.
        return id == "threshold" || (field.role == ParameterRole::Algorithm && !field.structural);
    }
    if (!is_blob_analysis(&node) || field.role != ParameterRole::Algorithm || field.structural) { return false; }
    if (id == "low_threshold" || id == "high_threshold" || id == "max_results") { return true; }
    if (!id.ends_with("_min") && !id.ends_with("_max")) { return false; }
    // Specialization already removed disabled filters on each side.
    return parameter(active, std::string(id.substr(0, id.size() - 4)) + "_filter_enabled") != nullptr;
}

using Conditions = ParameterSnapshot::Conditions;
using Condition = ParameterSnapshot::Condition;
using Rows = std::vector<detection::Row>;

std::optional<Conditions> capture_conditions(const Node& node, const ConfigValue& value)
{
    const auto decoded = detection::decode_rows(value);
    const auto* rows = std::get_if<Rows>(&decoded);
    if (!rows) { return {}; }
    Conditions result;
    bool available = false;
    for (const auto& row : *rows) {
        std::visit([&](const auto& range) {
            ParameterSnapshot::Limits<decltype(range.minimum)> limits;
            if (!binding(node, detection::minimum_input(row.id))) { limits.minimum = range.minimum; }
            if (!binding(node, detection::maximum_input(row.id))) { limits.maximum = range.maximum; }
            if (limits.minimum || limits.maximum) { available = true; }
            // Fully subscribed rows still count when deciding name uniqueness.
            result.push_back({row.id, row.name, limits});
        }, row.range);
    }
    if (!available) { return {}; }
    return result;
}

const Condition* match_condition(const Conditions& source, const Rows& target, const detection::Row& row)
{
    const auto exact = std::ranges::find(source, row.id, &Condition::id);
    if (exact != source.end()) { return &*exact; }
    if (row.name.find_first_not_of(" \t\n\r") == std::string::npos
        || std::ranges::count(target, row.name, &detection::Row::name) != 1
        || std::ranges::count(source, row.name, &Condition::name) != 1) { return nullptr; }
    const auto named = std::ranges::find(source, row.name, &Condition::name);
    // A source row with an exact destination is reserved for that destination.
    return std::ranges::find(target, named->id, &detection::Row::id) == target.end() ? &*named : nullptr;
}

std::optional<ConfigValue> merge_conditions(const Conditions& source, const Node& node, const ConfigValue& prior)
{
    auto decoded = detection::decode_rows(prior);
    auto* rows = std::get_if<Rows>(&decoded);
    if (!rows) { return {}; }
    bool matched = false;
    for (auto& row : *rows) {
        const auto* from = match_condition(source, *rows, row);
        if (!from) { continue; }
        std::visit([&](auto& range) {
            const auto* limits = std::get_if<ParameterSnapshot::Limits<decltype(range.minimum)>>(&from->limits);
            if (!limits) { return; }
            if (limits->minimum && !binding(node, detection::minimum_input(row.id))) {
                range.minimum = *limits->minimum;
                matched = true;
            }
            if (limits->maximum && !binding(node, detection::maximum_input(row.id))) {
                range.maximum = *limits->maximum;
                matched = true;
            }
        }, row.range);
    }
    if (!matched) { return {}; }
    auto encoded = detection::encode_rows(*rows);
    if (auto* value = std::get_if<ConfigValue>(&encoded)) { return std::move(*value); }
    return {};
}

std::optional<ConfigValue> merge_separators(const ParameterSnapshot::Separators& from, const ConfigValue& prior)
{
    auto decoded = formatting::decode(prior);
    auto* config = std::get_if<formatting::Configuration>(&decoded);
    if (!config) { return {}; }
    config->separator = from.separator;
    config->array_separator = from.array_separator;
    auto encoded = formatting::encode(*config);
    if (auto* value = std::get_if<ConfigValue>(&encoded)) { return std::move(*value); }
    return {};
}

// Additional relations checked at invocation time by the vision algorithms.
// Inverted threshold pairs are legal. Only a Blob filter needs ordered limits.
Result<std::monostate> check_combination(const Node& candidate, const ToolDescriptor& active,
    const FixedToolParameter& field)
{
    const auto invalid = [&](std::string message) {
        DiagnosticLocation where;
        where.node = candidate.id;
        where.parameter = field.id;
        return Diagnostic{ErrorCode::ConstraintViolation, Severity::Error, where, std::move(message)};
    };
    const auto id = field.id.text();
    if (is_image_threshold(&candidate)) {
        if (id == "gaussian_kernel" && *field.value.as_int64() % 2 == 0) { return invalid("高斯滤波核必须是奇数。"); }
        if (id == "sigma" && *field.value.as_float64() <= 0) { return invalid("高斯标准差必须大于零。"); }
        if (id == "r" && *field.value.as_float64() <= 0) { return invalid("动态范围必须大于零。"); }
    } else if (is_blob_analysis(&candidate) && (id.ends_with("_min") || id.ends_with("_max"))) {
        const std::string prefix(id.substr(0, id.size() - 4));
        const auto* low = effective(candidate, active, prefix + "_min");
        const auto* high = effective(candidate, active, prefix + "_max");
        if (low && high && low->as_float64() && high->as_float64() && *low->as_float64() > *high->as_float64()) {
            return invalid(parameter(active, prefix + "_min")->display_name + "不能大于上限。");
        }
    }
    return std::monostate{};
}
} // namespace

std::optional<ParameterSnapshot> capture_parameters(const workflow::Node& node, const core::ToolRegistry& registry)
{
    if (!is_condition_detection(&node) && !is_formatting(&node)
        && !is_image_threshold(&node) && !is_blob_analysis(&node)) { return {}; }
    const auto* tool = descriptor(node, registry);
    if (!tool) { return {}; }
    const auto active = specialize_tool(*tool, node);
    ParameterSnapshot snapshot{tool->id, tool->config_version, {}, {}};
    if (is_condition_detection(&node)) {
        const auto* value = effective(node, active, "conditions");
        if (!value) { return {}; }
        auto rows = capture_conditions(node, *value);
        if (!rows) { return {}; }
        snapshot.values = std::move(*rows);
    } else if (is_formatting(&node)) {
        const auto* value = effective(node, active, "settings");
        if (!value) { return {}; }
        const auto decoded = formatting::decode(*value);
        const auto* config = std::get_if<formatting::Configuration>(&decoded);
        if (!config) { return {}; }
        snapshot.values = ParameterSnapshot::Separators{config->separator, config->array_separator};
    } else {
        snapshot.mode = method(node, active);
        if (!snapshot.mode) { return {}; }
        auto& fields = std::get<ParameterSnapshot::Constants>(snapshot.values);
        for (const auto& field : active.parameters) {
            if (!transferable(node, active, field)) { continue; }
            const auto* value = effective(node, field);
            if (!value) { continue; }
            if (std::holds_alternative<Diagnostic>(validate_parameter_value(field, *value))) { return {}; }
            fields.push_back({field.id, *value});
        }
        if (fields.empty()) { return {}; }
    }
    return snapshot;
}

std::optional<ParameterPaste> plan_parameter_paste(const ParameterSnapshot& snapshot,
    const workflow::Node& target, const core::ToolRegistry& registry)
{
    const auto* tool = descriptor(target, registry);
    if (!tool || tool->id != snapshot.type || tool->config_version != snapshot.config_version) { return {}; }
    const auto active = specialize_tool(*tool, target);
    ParameterPaste plan;
    if (const auto* fields = std::get_if<ParameterSnapshot::Constants>(&snapshot.values)) {
        if (!snapshot.mode || method(target, active) != snapshot.mode) { return {}; }
        bool matched = false;
        for (const auto& field : *fields) {
            const auto* to = parameter(active, field.id.text());
            if (!to || !transferable(target, active, *to)) { continue; }
            if (to->type != field.value.type()) { return {}; }
            matched = true;
            const auto* prior = effective(target, *to);
            if (prior && *prior == field.value) { continue; }
            const auto* bound = binding(target, to->id);
            if (bound && std::ranges::any_of(bound->sources, [](const auto& source) {
                return !std::holds_alternative<ConfigValue>(source);
            })) { plan.subscriptions.push_back(to->display_name); }
            plan.changes.push_back(field);
        }
        if (!matched) { return {}; }
    } else {
        const auto* rows = std::get_if<Conditions>(&snapshot.values);
        const auto* field = parameter(active, rows ? "conditions" : "settings");
        const auto* prior = field ? effective(target, *field) : nullptr;
        if (!prior) { return {}; }
        auto next = rows ? merge_conditions(*rows, target, *prior)
                         : merge_separators(std::get<ParameterSnapshot::Separators>(snapshot.values), *prior);
        if (!next) { return {}; }
        if (*next != *prior) { plan.changes.push_back({field->id, std::move(*next)}); }
    }
    return plan;
}

core::Result<std::monostate> apply_parameter_paste(const ParameterPaste& paste, const workflow::Solution& solution,
    const workflow::Workflow& flow, workflow::Node& target, const core::ToolRegistry& registry)
{
    const auto* tool = descriptor(target, registry);
    if (!tool) { return Diagnostic{ErrorCode::UnknownTool, Severity::Error, {}, "模块或版本不可用。"}; }
    auto candidate = target;
    for (const auto& change : paste.changes) { set_source_value(candidate, change.id.text(), change.value); }
    const auto active = specialize_tool(*tool, candidate);
    for (const auto& change : paste.changes) {
        const auto valid = validate_edited_binding(solution, flow, candidate, change.id, registry.descriptors());
        if (std::holds_alternative<Diagnostic>(valid)) { return valid; }
        const auto combined = check_combination(candidate, active, change);
        if (std::holds_alternative<Diagnostic>(combined)) { return combined; }
    }
    for (const auto& change : paste.changes) { set_source_value(target, change.id.text(), change.value); }
    return std::monostate{};
}

} // namespace visionpro::ui
