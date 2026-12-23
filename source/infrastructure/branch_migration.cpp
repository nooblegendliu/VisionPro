#include "solution_codec.hpp"

#include <algorithm>
#include <set>

namespace visionpro::infrastructure::detail {
namespace {
using namespace core;
using namespace workflow;

template<class Id> Id key(std::string_view text)
{ return std::get<Id>(SchemaIdFactory::parse<Id>(text)); }

const auto routes = key<ParameterId>("routes");
const auto outlet = key<FieldId>("route_id");
const auto name = key<FieldId>("name");
const auto value = key<FieldId>("value");
const auto configured = key<FieldId>("configured");

ConfigValue* legacy_routes(Node& node)
{
    const auto* tool = std::get_if<ToolConfiguration>(&node.configuration);
    if (!tool || tool->type.text() != "visionpro.logic.branch" || tool->config_version != 1) { return nullptr; }
    static const auto old_type = DataType::list(std::get<DataType>(DataType::record(
        key<SchemaId>("visionpro.logic.branch.Route"), 1, {
            {outlet, DataType::string()}, {name, DataType::string()}, {value, DataType::integer()}})));
    const auto entry = std::ranges::find(node.bindings, BindingTarget{routes}, &Binding::target);
    if (entry == node.bindings.end() || entry->sources.size() != 1) { return nullptr; }
    auto* list = std::get_if<ConfigValue>(&entry->sources.front());
    return list && list->type() == old_type ? list : nullptr;
}

struct Destination {
    ControlLink* keep{};
    std::set<std::int64_t> values;
};

void migrate_node(const Solution& solution, Workflow& flow, const Node& node, ConfigValue& list,
    std::vector<Diagnostic>& notices)
{
    static const auto type = std::get<DataType>(DataType::record(key<SchemaId>("visionpro.logic.branch.Route"), 2, {
        {outlet, DataType::string()}, {name, DataType::string()}, {value, DataType::integer()}, {configured, DataType::boolean()}}));
    const auto& error = node.execution_policy.error_output;
    std::vector<ConfigValue> rows;
    std::map<ControlOutputId, std::size_t> indices;
    for (const auto& row : *list.elements()) {
        auto fields = *row.fields();
        fields.push_back({configured, ConfigValue::boolean(true)});
        const auto parsed = SchemaIdFactory::parse<ControlOutputId>(*row.field(outlet)->as_string());
        if (const auto* id = std::get_if<ControlOutputId>(&parsed)) { indices.emplace(*id, rows.size()); }
        rows.push_back(std::get<ConfigValue>(ConfigValue::record(type, fields)));
    }
    // An ambiguous or missing outlet must still reach the ordinary validator.
    // Upgrade the row format without interpreting or discarding its wiring.
    list = std::get<ConfigValue>(ConfigValue::list(type, rows));
    if (indices.size() != rows.size() || (error && indices.contains(*error))) { return; }

    std::set<ControlOutputId> exported;
    const auto collect = [&](const auto& scope) {
        for (const auto& mapping : scope.control_exports) {
            if (mapping.source == node.id && mapping.source_output) { exported.insert(*mapping.source_output); }
        }
    };
    collect(flow);
    for (const auto& owner : flow.nodes) {
        if (const auto* group = std::get_if<GroupConfiguration>(&owner.configuration)) { collect(*group); }
    }

    // Prefer the first business link in file order, even when an error link
    // appeared first. Preserve every unaffected link's identity and order.
    std::map<NodeId, Destination> targets;
    for (auto& link : flow.control_links) {
        if (link.source != node.id) { continue; }
        if (!link.output || (link.output != error && !indices.contains(*link.output))) { return; }
        auto& target = targets[link.target];
        if (!target.keep || (target.keep->output == error && link.output != error)) { target.keep = &link; }
        if (link.output != error) {
            target.values.insert(*rows[indices.at(*link.output)].field(value)->as_int64());
        }
    }
    std::set<ControlLinkId> deleted;
    std::size_t error_links{};
    std::vector<std::vector<ControlLink*>> by_row(rows.size());
    for (auto& link : flow.control_links) {
        if (link.source != node.id) { continue; }
        if (targets.at(link.target).keep != &link) {
            deleted.insert(link.id);
            if (link.output == error) { ++error_links; }
        } else if (link.output != error) {
            by_row[indices.at(*link.output)].push_back(&link);
        }
    }

    const auto report = [&](DiagnosticLocation where, std::string text) {
        where.parameter = routes;
        notices.push_back({ErrorCode::IncompatibleSchemaVersion, Severity::Warning, std::move(where),
            "分支模块「" + node.name + "」" + text});
    };
    std::vector<ConfigValue> result;
    std::size_t removed{}, split{};
    for (std::size_t index = 0; index < rows.size(); ++index) {
        const auto& row = rows[index];
        const auto id = key<ControlOutputId>(*row.field(outlet)->as_string());
        bool used = false;
        for (auto* link : by_row[index]) {
            const auto& values = targets.at(link->target).values;
            const bool conflict = values.size() > 1;
            // A public mapping must keep its original match condition even
            // if this particular local target now needs a new value.
            if (used || (conflict && exported.contains(id))) {
                const auto base = "route_" + link->id.to_string();
                auto candidate = key<ControlOutputId>(base);
                for (std::size_t n = 1; candidate == error || indices.contains(candidate) || exported.contains(candidate); ++n) {
                    candidate = key<ControlOutputId>(base + "_" + std::to_string(n));
                }
                link->output = candidate;
                ++split;
            } else { used = true; }
            if (conflict) {
                std::string choices;
                for (const auto v : values) { choices += (choices.empty() ? "" : "、") + std::to_string(v); }
                const auto* target = find_node(flow, link->target);
                DiagnosticLocation where{solution.id, flow.id, node.id};
                where.control_link = link->id;
                where.path = {DiagnosticElementIndex{result.size()}, value};
                report(std::move(where), "到「" + (target ? target->name : link->target.to_string()) +
                    "」的旧设置冲突（" + choices + "）。已保留一条连接，请补填一个条件输入值或位序。");
            }
            result.push_back(std::get<ConfigValue>(ConfigValue::record(type, {
                {outlet, std::get<ConfigValue>(ConfigValue::string(link->output->text()))},
                {name, *row.field(name)}, {value, conflict ? ConfigValue::integer(0) : *row.field(value)},
                {configured, ConfigValue::boolean(!conflict)}})));
        }
        if (!used) {
            if (exported.contains(id)) { result.push_back(row); }
            else { ++removed; }
        }
    }
    if (!deleted.empty() || removed || split) {
        std::string changes;
        if (!deleted.empty()) {
            changes += "已删除 " + std::to_string(deleted.size()) + " 条重复目标连线";
            if (error_links) { changes += "（含 " + std::to_string(error_links) + " 条错误出口连线）"; }
            changes += "。";
        }
        if (removed) { changes += "已移除 " + std::to_string(removed) + " 个无引用设置。"; }
        if (split) { changes += "已为 " + std::to_string(split) + " 个直连目标分配独立出口。"; }
        report({solution.id, flow.id, node.id}, std::move(changes));
        std::erase_if(flow.control_links, [&](const ControlLink& link) { return deleted.contains(link.id); });
    }
    list = std::get<ConfigValue>(ConfigValue::list(type, result));
}
} // namespace

LegacyToolNodes migrate_integer_branches(workflow::Solution& solution, std::vector<core::Diagnostic>& notices)
{
    LegacyToolNodes legacy;
    for (auto& flow : solution.workflows) {
        for (auto& node : flow.nodes) {
            auto* list = legacy_routes(node);
            if (!list) { continue; }
            if (legacy.empty()) {
                // Removing redundant endpoints must never mask a duplicated
                // persistent link identity, even across workflow boundaries.
                std::set<ControlLinkId> seen;
                for (const auto& owner : solution.workflows) {
                    for (const auto& link : owner.control_links) {
                        if (!seen.insert(link.id).second) {
                            DiagnosticLocation where{solution.id, owner.id, link.source};
                            where.control_link = link.id;
                            throw CodecError{{ErrorCode::DuplicateIdentity, Severity::Error, std::move(where), "控制连线标识重复。"}};
                        }
                    }
                }
            }
            legacy.emplace(std::pair{flow.id, node.id}, node.name);
            migrate_node(solution, flow, node, *list, notices);
        }
    }
    return legacy;
}

} // namespace visionpro::infrastructure::detail
