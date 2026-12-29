#include "control_graph_model.hpp"
#include "image_source_fields.hpp"
#include "workspace_appearance.hpp"

#include <condition_branch.hpp>
#include <integer_branch.hpp>
#include <QtNodes/ConnectionIdUtils>
#include <QtNodes/NodeData>
#include <QtNodes/StyleCollection>
#include <QStringList>
#include <QUndoStack>

#include <visionpro/core/id_factory.hpp>
#include <visionpro/workflow/threshold_migration.hpp>
#include <visionpro/workflow/image_output_migration.hpp>

#include <algorithm>
#include <cmath>
#include <functional>
#include <iterator>
#include <set>
#include <stdexcept>

namespace visionpro::ui {
namespace {

using namespace QtNodes;
using namespace workflow;

Workflow* editable_workflow(Solution& draft, const core::WorkflowId& workflow)
{
    const auto found = std::ranges::find(draft.workflows, workflow, &Workflow::id);
    return found == draft.workflows.end() ? nullptr : &*found;
}

// Swapping the command's stored value with the draft preserves exact ordering,
// identities and absent layout entries across undo and redo.
class CanvasEdit final : public QUndoCommand {
public:
    CanvasEdit(const QString& label, std::function<void()> exchange)
        : QUndoCommand(label), exchange_(std::move(exchange)) {}

    void undo() override { exchange_(); }
    void redo() override { exchange_(); }

private:
    std::function<void()> exchange_;
};

core::Result<std::monostate> update_integer_routes(Node& node, const core::ConfigValue* configured,
    const std::set<core::ControlOutputId>& retained, std::optional<core::ControlOutputId> added)
{
    using namespace tools::integer_branch;
    std::vector<Route> routes;
    if (configured) {
        auto decoded = decode_routes(*configured);
        if (const auto* failure = std::get_if<core::Diagnostic>(&decoded)) { return *failure; }
        routes = std::get<std::vector<Route>>(std::move(decoded));
    }
    const auto removed = std::erase_if(routes, [&](const Route& route) { return !retained.contains(route.id); });
    if (added) {
        std::set<std::int64_t> occupied;
        std::set<std::string> labels;
        for (const auto& route : routes) {
            if (route.configured) { occupied.insert(route.value); }
            labels.insert(route.name);
        }
        std::int64_t value = 0;
        while (occupied.contains(value)) { ++value; }
        // The legacy name identifies the outlet in public mappings only.
        std::size_t ordinal = 1;
        while (labels.contains("分路 " + std::to_string(ordinal))) { ++ordinal; }
        const bool valid = value < 64 || source_enum(node, "mode", "Value") != "Bit";
        routes.push_back({*added, "分路 " + std::to_string(ordinal), valid ? value : 0, valid});
    } else if (!removed) { return std::monostate{}; }
    auto encoded = encode_routes(routes);
    if (const auto* failure = std::get_if<core::Diagnostic>(&encoded)) { return *failure; }
    set_source_value(node, "routes", std::get<core::ConfigValue>(std::move(encoded)));
    return std::monostate{};
}

} // namespace

core::Result<std::monostate> update_branch_outlets(Node& node, const Workflow& flow,
    std::optional<core::ControlOutputId> added)
{
    const bool integer = is_integer_branch(&node);
    if (!integer && !is_condition_branch(&node)) { return std::monostate{}; }
    const auto parameter = integer ? "routes" : "outlets";
    const auto* configured = source_value(node, parameter);
    if (!configured && std::ranges::find(node.bindings, BindingTarget{source_key<core::ParameterId>(parameter)},
            &Binding::target) != node.bindings.end()) {
        return core::Diagnostic{core::ErrorCode::DisallowedBindingSource, core::Severity::Error, {},
            "分支出口必须使用固定配置。"};
    }
    // Only business links and public mappings own outlet declarations.
    std::set<core::ControlOutputId> retained;
    for (const auto& link : flow.control_links) {
        if (link.source == node.id && link.output && link.output != node.execution_policy.error_output) {
            retained.insert(*link.output);
        }
    }
    const auto keep_exports = [&](const auto& mappings) {
        for (const auto& mapping : mappings) {
            if (mapping.source == node.id && mapping.source_output) { retained.insert(*mapping.source_output); }
        }
    };
    keep_exports(flow.control_exports);
    for (const auto& candidate : flow.nodes) {
        if (const auto* group = std::get_if<GroupConfiguration>(&candidate.configuration)) { keep_exports(group->control_exports); }
    }
    if (integer) { return update_integer_routes(node, configured, retained, added); }
    // Condition-branch rules keep disconnected references for diagnosis.
    std::vector<core::ControlOutputId> outlets;
    if (configured) {
        auto decoded = tools::condition_branch::decode_outlets(*configured);
        if (const auto* failure = std::get_if<core::Diagnostic>(&decoded)) { return *failure; }
        outlets = std::get<std::vector<core::ControlOutputId>>(std::move(decoded));
    }
    const auto removed = std::erase_if(outlets, [&](const auto& id) { return !retained.contains(id); });
    if (added) { outlets.push_back(*added); }
    else if (!removed) { return std::monostate{}; }
    auto encoded = tools::condition_branch::encode_outlets(outlets);
    if (const auto* failure = std::get_if<core::Diagnostic>(&encoded)) { return *failure; }
    set_source_value(node, "outlets", std::get<core::ConfigValue>(std::move(encoded)));
    return std::monostate{};
}

std::vector<ControlPort> control_ports(const workflow::Node& node, const core::ToolRegistry& registry, PortView view)
{
    std::vector<ControlPort> ports{{std::nullopt, QObject::tr("正常完成")}};
    const auto append = [&](const auto& declared) {
        for (const auto& port : declared) { ports.push_back({port.id, QString::fromStdString(port.display_name)}); }
    };
    if (const auto* group = std::get_if<workflow::GroupConfiguration>(&node.configuration)) {
        append(group->interface.control_outputs);
        return ports;
    }
    const auto& tool = std::get<workflow::ToolConfiguration>(node.configuration);
    const auto* descriptor = registry.find_descriptor(tool.type);
    if (!descriptor || descriptor->config_version != tool.config_version) { return ports; }
    if (descriptor->named_success_only) { ports.clear(); }
    if (view == PortView::Canvas && (is_condition_branch(&node) || is_integer_branch(&node))) {
        ports.push_back({std::nullopt, QString::fromStdString(descriptor->display_name), true});
    } else if (descriptor->specialize) { append(specialize_tool(*descriptor, node).control_outputs); }
    else { append(descriptor->control_outputs); }
    const auto& error = node.execution_policy.error_output;
    if (error && std::ranges::find(ports, error, &ControlPort::id) == ports.end()) {
        ports.push_back({error, QStringLiteral("Error (%1)").arg(QString::fromUtf8(error->text()))});
    }
    return ports;
}

void ControlGraphModel::accept_saved_revision(const Solution& saved, bool current_edit)
{
    draft_.revision = saved.revision;
    if (!current_edit) { return; }
    draft_.resources = saved.resources;
    // Packaging may split shared resources and record original paths. Update
    // only the corresponding source nodes without rebuilding the canvas.
    for (auto& flow : draft_.workflows) {
        const auto* committed = find_workflow(saved, flow.id);
        if (!committed) { continue; }
        for (auto& node : flow.nodes) {
            if (!is_image_source(&node)) { continue; }
            if (const auto* source = find_node(*committed, node.id)) {
                node.resources = source->resources;
                node.bindings = source->bindings;
            }
        }
    }
}

ControlGraphModel::ControlGraphModel(Solution draft, std::optional<core::WorkflowId> workflow_id,
    const core::ToolRegistry& registry)
    : draft_(std::move(draft)), registry_(registry), workflow_id_(workflow_id)
{
    if (workflow::supports_current_image_output(registry_.descriptors())) {
        const auto migrated = workflow::migrate_image_outputs(draft_);
        if (const auto* failure = std::get_if<core::Diagnostic>(&migrated)) {
            throw std::invalid_argument(failure->message);
        }
    }
    if (workflow::supports_current_threshold(registry_.descriptors())) {
        const auto migrated = workflow::migrate_thresholds(draft_);
        if (const auto* failure = std::get_if<core::Diagnostic>(&migrated)) {
            throw std::invalid_argument(failure->message);
        }
    }
    if (const auto checked = validate_global_invariants(draft_);
        const auto* failure = std::get_if<core::Diagnostic>(&checked)) {
        throw std::invalid_argument(failure->message);
    }
    if (workflow_id_ && !active_workflow()) {
        throw std::invalid_argument("The requested workflow is absent from the draft.");
    }
    if (!workflow_id_ && !draft_.workflows.empty()) { workflow_id_ = draft_.workflows.front().id; }
    nodes_ = project_nodes(active_workflow());
    update_paint_style();
}

void ControlGraphModel::update_paint_style()
{
    const auto& colors = workspace_colors();
    auto style = StyleCollection::nodeStyle();
    style.setBackgroundColor(colors.node);
    style.FontColor = colors.nodeText;
    style.FontColorFaded = configuration_colors().secondary;
    style.NormalBoundaryColor = colors.nodeBorder;
    style.SelectedBoundaryColor = colors.selection;
    style.ConnectionPointColor = configuration_colors().secondary;
    style.FilledConnectionPointColor = colors.nodePortFilled;
    style.ShadowEnabled = false;
    style.Opacity = 1.0f;
    style.PenWidth = 1.0f;
    style.HoveredPenWidth = 2.0f;
    paint_style_ = style.toJson().toVariantMap();
}

const Workflow* ControlGraphModel::active_workflow() const
{
    return workflow_id_ ? find_workflow(draft_, *workflow_id_) : nullptr;
}

ControlGraphModel::ProjectedNodes ControlGraphModel::project_nodes(const Workflow* flow)
{
    ProjectedNodes projected;
    if (!flow) { return projected; }
    for (std::size_t index = 0; index < flow->nodes.size(); ++index) {
        const auto& node = flow->nodes[index];
        if (!ids_.contains(node.id) && ids_.size() >= InvalidNodeId) {
            throw std::runtime_error("Canvas node addresses are exhausted.");
        }
        const auto entry = ids_.try_emplace(node.id, static_cast<NodeId>(ids_.size())).first;
        projected.emplace(entry->second, ProjectedNode{index, control_ports(node, registry_, PortView::Canvas), {}, {}});
    }
    for (const auto& relation : flow->containment) {
        const auto child_id = ids_.find(relation.child);
        const auto parent_id = ids_.find(relation.parent);
        if (child_id == ids_.end() || parent_id == ids_.end()) { continue; }
        const auto child = projected.find(child_id->second);
        const auto parent = projected.find(parent_id->second);
        if (child == projected.end() || parent == projected.end() || child->second.parent
            || !std::holds_alternative<GroupConfiguration>(flow->nodes[parent->second.source_index].configuration)) {
            continue;
        }
        // An older diagnosed draft can have invalid containment. Leave it
        // intact and keep the displayed hierarchy navigable.
        std::optional<core::NodeId> ancestor = relation.parent;
        while (ancestor && *ancestor != relation.child) {
            ancestor = projected.at(ids_.at(*ancestor)).parent;
        }
        if (!ancestor) { child->second.parent = relation.parent; }
    }

    std::map<std::optional<core::NodeId>, std::size_t> scope_counts;
    for (const auto& source : flow->nodes) {
        auto& node = projected.at(ids_.at(source.id));
        const auto ordinal = scope_counts[node.parent]++;
        node.default_position = QPointF(240.0 * static_cast<double>(ordinal % 4),
            128.0 * static_cast<double>(ordinal / 4));
    }
    return projected;
}

void ControlGraphModel::set_view(std::optional<core::WorkflowId> workflow_id, std::optional<core::NodeId> scope,
    ProjectedNodes nodes)
{
    workflow_id_ = workflow_id;
    scope_ = scope;
    nodes_.swap(nodes);
    Q_EMIT modelReset();
}

bool ControlGraphModel::select_workflow(const core::WorkflowId& workflow_id)
{
    if (workflow_id_ == workflow_id) { return true; }
    const auto* flow = find_workflow(draft_, workflow_id);
    if (!flow) { return false; }
    set_view(workflow_id, std::nullopt, project_nodes(flow));
    return true;
}

bool ControlGraphModel::reveal_node(const core::NodeId& node)
{
    if (const auto id = canvas_id(node); nodeExists(id)) {
        const auto parent = nodes_.at(id).parent;
        if (scope_ != parent) {
            scope_ = parent;
            Q_EMIT modelReset();
        }
        return true;
    }
    const auto flow = std::ranges::find_if(draft_.workflows, [&](const auto& candidate) {
        return find_node(candidate, node) != nullptr;
    });
    if (flow == draft_.workflows.end()) { return false; }
    auto projected = project_nodes(&*flow);
    const auto parent = projected.at(ids_.at(node)).parent;
    set_view(flow->id, parent, std::move(projected));
    return true;
}

NodeId ControlGraphModel::canvas_id(const core::NodeId& id) const
{
    const auto found = ids_.find(id);
    return found != ids_.end() && nodeExists(found->second) ? found->second : InvalidNodeId;
}

std::optional<core::NodeId> ControlGraphModel::domain_node(NodeId id) const
{
    const auto node = nodes_.find(id);
    if (node == nodes_.end()) { return std::nullopt; }
    return active_workflow()->nodes[node->second.source_index].id;
}

QString ControlGraphModel::scope_path() const
{
    const auto* flow = active_workflow();
    if (!flow) { return {}; }
    QStringList names;
    for (auto group = scope_; group; group = nodes_.at(canvas_id(*group)).parent) {
        names.prepend(QString::fromStdString(flow->nodes[nodes_.at(canvas_id(*group)).source_index].name));
    }
    names.prepend(QString::fromStdString(flow->name));
    return names.join(QStringLiteral(" / "));
}

bool ControlGraphModel::open_group(NodeId node)
{
    if (!visible(node) || !std::holds_alternative<GroupConfiguration>(
        active_workflow()->nodes[nodes_.at(node).source_index].configuration)) {
        return false;
    }
    scope_ = domain_node(node);
    Q_EMIT modelReset();
    return true;
}

bool ControlGraphModel::parent_scope()
{
    if (!scope_) { return false; }
    scope_ = nodes_.at(canvas_id(*scope_)).parent;
    Q_EMIT modelReset();
    return true;
}

bool ControlGraphModel::nodeExists(NodeId node) const
{
    return nodes_.contains(node);
}

std::span<const ControlPort> ControlGraphModel::ports(NodeId id) const
{
    const auto found = nodes_.find(id);
    if (found == nodes_.end()) { return {}; }
    return found->second.outlets;
}

bool ControlGraphModel::visible(NodeId node) const
{
    const auto projected = nodes_.find(node);
    return projected != nodes_.end() && projected->second.parent == scope_;
}

std::unordered_set<NodeId> ControlGraphModel::allNodeIds() const
{
    std::unordered_set<NodeId> ids;
    for (const auto& [id, node] : nodes_) {
        if (node.parent == scope_) { ids.insert(id); }
    }
    return ids;
}

std::optional<ConnectionId> ControlGraphModel::project(const ControlLink& link) const
{
    const auto source = canvas_id(link.source);
    const auto target = canvas_id(link.target);
    if (!visible(source) || !visible(target)) { return std::nullopt; }
    const auto& outlets = nodes_.at(source).outlets;
    const auto found = std::ranges::find(outlets, link.output, &ControlPort::id);
    // Business routes share the drag handle. Keep the error outlet independent.
    if (found == outlets.end() && !outlets.empty() && outlets.front().direct_target) {
        return ConnectionId{source, 0, target, 0};
    }
    if (found == outlets.end()) { return std::nullopt; }
    const auto port = static_cast<PortIndex>(found - outlets.begin());
    return ConnectionId{source, port, target, 0};
}

std::unordered_set<ConnectionId> ControlGraphModel::allConnectionIds(NodeId node) const
{
    std::unordered_set<ConnectionId> ids;
    if (!visible(node)) { return ids; }
    for (const auto& link : active_workflow()->control_links) {
        if (const auto id = project(link); id && (id->outNodeId == node || id->inNodeId == node)) {
            ids.insert(*id);
        }
    }
    return ids;
}

std::unordered_set<ConnectionId> ControlGraphModel::connections(
    NodeId node, PortType type, PortIndex index) const
{
    auto ids = allConnectionIds(node);
    std::erase_if(ids, [=](const ConnectionId& id) {
        return getNodeId(type, id) != node || getPortIndex(type, id) != index;
    });
    return ids;
}

bool ControlGraphModel::connectionExists(ConnectionId connection) const
{
    if (!visible(connection.outNodeId) || !visible(connection.inNodeId)) { return false; }
    return std::ranges::any_of(active_workflow()->control_links, [&](const ControlLink& link) {
        return project(link) == connection;
    });
}

bool ControlGraphModel::connection_conflicts(ConnectionId connection) const
{
    if (!visible(connection.outNodeId) || !visible(connection.inNodeId)) { return false; }
    const auto& source = active_workflow()->nodes[nodes_.at(connection.outNodeId).source_index];
    if (!is_integer_branch(&source)) { return connectionExists(connection); }
    // Error and business ports must not create two links to the same target.
    const auto target = domain_node(connection.inNodeId);
    return std::ranges::any_of(active_workflow()->control_links, [&](const ControlLink& link) {
        return link.source == source.id && link.target == target;
    });
}

bool ControlGraphModel::connectionPossible(ConnectionId connection) const
{
    const auto [source, outlet, target, inlet] = connection;
    if (!visible(source) || !visible(target) || inlet != 0 || outlet >= nodes_.at(source).outlets.size()
        || source == target || is_image_source(&active_workflow()->nodes[nodes_.at(target).source_index])
        || connection_conflicts(connection)) {
        return false;
    }

    // A draft can contain unbound inputs. Check this structural edit without
    // requiring the entire draft to pass execution validation.
    std::unordered_set<NodeId> visited{target};
    std::vector<NodeId> pending{target};
    while (!pending.empty()) {
        const auto current = pending.back();
        pending.pop_back();
        const auto current_node = *domain_node(current);
        for (const auto& link : active_workflow()->control_links) {
            if (link.source != current_node) { continue; }
            const auto next = canvas_id(link.target);
            if (next == source) { return false; }
            if (visible(next) && visited.insert(next).second) { pending.push_back(next); }
        }
    }
    return true;
}

QPointF ControlGraphModel::position(NodeId node) const
{
    const auto* saved = find_placement(draft_, *workflow_id_, *domain_node(node));
    if (saved && std::isfinite(saved->x) && std::isfinite(saved->y)) {
        return {saved->x, saved->y};
    }
    return nodes_.at(node).default_position;
}

Qt::Orientation ControlGraphModel::layout_orientation() const
{
    const auto* flow = active_workflow();
    if (!flow) { return Qt::Vertical; }
    // Saved coordinates remain authoritative. Use the most common edge direction
    // to choose the side carrying the control ports when entering this scope.
    int vertical = 0;
    int horizontal = 0;
    bool all_down = true;
    bool same_column = false;
    for (const auto& edge : flow->control_links) {
        const auto source = canvas_id(edge.source);
        const auto target = canvas_id(edge.target);
        if (!visible(source) || !visible(target)) { continue; }
        const auto distance = position(target) - position(source);
        all_down &= distance.y() > 0;
        same_column |= distance.x() == 0;
        if (std::abs(distance.y()) > std::abs(distance.x())) { ++vertical; }
        else if (!distance.isNull()) { ++horizontal; }
    }
    if (all_down && same_column) { return Qt::Vertical; }
    return horizontal > vertical ? Qt::Horizontal : Qt::Vertical;
}

QVariant ControlGraphModel::nodeData(NodeId node, NodeRole role) const
{
    if (!nodeExists(node)) { return {}; }
    switch (role) {
    case NodeRole::Type: {
        const auto& config = active_workflow()->nodes[nodes_.at(node).source_index].configuration;
        if (const auto* tool = std::get_if<ToolConfiguration>(&config)) { return QString::fromUtf8(tool->type.text()); }
        return std::get<GroupConfiguration>(config).loop ? QStringLiteral("@loop") : QStringLiteral("@group");
    }
    case NodeRole::Caption: {
        const auto& value = active_workflow()->nodes[nodes_.at(node).source_index];
        auto name = QString::fromStdString(value.name);
        if (const auto* group = std::get_if<GroupConfiguration>(&value.configuration)) {
            name += group->loop ? tr("（循环）") : tr("（工具组）");
        }
        if (!value.enabled) { name += tr("（已禁用）"); }
        return name;
    }
    case NodeRole::CaptionVisible: return true;
    case NodeRole::InPortCount:
        return is_image_source(&active_workflow()->nodes[nodes_.at(node).source_index]) ? PortCount{0} : PortCount{1};
    case NodeRole::OutPortCount: return static_cast<PortCount>(nodes_.at(node).outlets.size());
    case NodeRole::Position: return position(node);
    case NodeRole::Size: return nodes_.at(node).size;
    case NodeRole::Style: return paint_style_;
    default: return {};
    }
}

bool ControlGraphModel::setNodeData(NodeId node, NodeRole role, QVariant value)
{
    if (role != NodeRole::Size || !nodeExists(node)) { return false; }
    // QtNodes computes its own item extents during geometry updates.
    const auto size = value.toSize();
    if (!size.isValid()) { return false; }
    nodes_.at(node).size = size;
    return true;
}

QVariant ControlGraphModel::portData(NodeId node, PortType type, PortIndex index, PortRole role) const
{
    if (!nodeExists(node) || type == PortType::None || (type == PortType::In && (index != 0 ||
            is_image_source(&active_workflow()->nodes[nodes_.at(node).source_index])))
        || (type == PortType::Out && index >= nodes_.at(node).outlets.size())) {
        return {};
    }
    const auto outputs = ports(node);
    const bool labels = type == PortType::Out && (outputs.size() > 1 || outputs[index].id);
    switch (role) {
    case PortRole::Caption:
        return labels ? outputs[index].name : QString{};
    case PortRole::CaptionVisible: return labels;
    case PortRole::ConnectionPolicyRole: return QVariant::fromValue(ConnectionPolicy::Many);
    case PortRole::DataType:
        return QVariant::fromValue(NodeDataType{QStringLiteral("visionpro.control"), QString{}});
    default: return {};
    }
}

core::Result<bool> ControlGraphModel::edit_draft(QUndoStack& history, const QString& label, const DraftEdit& edit)
{
    auto next = draft_;
    auto edited = edit(next);
    if (auto* failure = std::get_if<core::Diagnostic>(&edited)) { return std::move(*failure); }
    // A pasted fragment or a non-pointer command must obey the same rule as a drag.
    for (const auto& flow : next.workflows) {
        const auto* previous = find_workflow(draft_, flow.id);
        for (const auto& edge : flow.control_links) {
            if (!is_image_source(find_node(flow, edge.target))) { continue; }
            if (previous && std::ranges::any_of(previous->control_links, [&](const auto& existing) {
                return existing.id == edge.id && existing.source == edge.source && existing.target == edge.target
                    && existing.output == edge.output;
            })) { continue; }
            core::DiagnosticLocation where;
            where.workflow = flow.id; where.node = edge.target; where.control_link = edge.id;
            return core::Diagnostic{core::ErrorCode::InvalidModel, core::Severity::Error, where,
                "图像源仅提供执行输出端口。请通过参数订阅或公开输入传入数据。"};
        }
    }
    // The explicit first solution graph edits the graph and its required manifest
    // version together. CanvasEdit swaps both back on undo.
    const bool graph_upgrade = draft_.format_version == 1 && !draft_.graph && next.graph
        && next.format_version == solution_graph_manifest_version;
    if (graph_upgrade) {
        const auto checked = validate_solution_graph(next);
        if (const auto* failure = std::get_if<core::Diagnostic>(&checked)) { return *failure; }
    }
    if (next.id != draft_.id || (next.format_version != draft_.format_version && !graph_upgrade)
        || next.revision != draft_.revision) {
        return core::Diagnostic{core::ErrorCode::InvalidModel, core::Severity::Error, {},
            "An editor command must keep the draft identity, format and saved revision."};
    }
    if (auto checked = validate_model_shape(next); auto* failure = std::get_if<core::Diagnostic>(&checked)) {
        if (auto global = validate_global_invariants(next); auto* error = std::get_if<core::Diagnostic>(&global)) {
            return std::move(*error);
        }
        // A loaded problem in another field can coexist with an edit. A new
        // shape error is rejected before it can enter the graph or history.
        const auto previous = validate_model_shape(draft_);
        const auto* old = std::get_if<core::Diagnostic>(&previous);
        if (!old || old->code != failure->code || old->message != failure->message
            || old->location.workflow != failure->location.workflow || old->location.node != failure->location.node
            || old->location.schema != failure->location.schema || old->location.input != failure->location.input
            || old->location.output != failure->location.output || old->location.parameter != failure->location.parameter) {
            return std::move(*failure);
        }
    }
    history.push(new CanvasEdit(label, [this, next = std::move(next)]() mutable {
        auto scope = scope_;
        const auto* flow = workflow_id_ ? find_workflow(next, *workflow_id_) : nullptr;
        if (!flow) {
            flow = next.workflows.empty() ? nullptr : &next.workflows.front();
            scope.reset();
        }
        if (scope) {
            const auto* group = flow ? find_node(*flow, *scope) : nullptr;
            if (!group || !std::holds_alternative<GroupConfiguration>(group->configuration)) { scope.reset(); }
        }
        const auto workflow_id = flow ? std::optional{flow->id} : std::nullopt;
        auto projected = project_nodes(flow);
        // Save is a file operation. Its revision continues to apply to the
        // current draft even when an earlier edit is undone.
        next.revision = draft_.revision;
        std::swap(draft_, next);
        set_view(workflow_id, scope, std::move(projected));
    }));
    return true;
}

void ControlGraphModel::edit_links(QUndoStack& history, ControlLink changed, std::vector<ControlLink> next,
    const QString& label)
{
    history.push(new CanvasEdit(label, [this, workflow = *workflow_id_, changed = std::move(changed),
        links = std::move(next)]() mutable {
        auto* flow = editable_workflow(draft_, workflow);
        if (!flow) { return; }
        flow->control_links.swap(links);
        if (workflow_id_ != workflow) { return; }
        const auto connection = project(changed);
        if (!connection) { return; }
        if (connectionExists(*connection)) {
            Q_EMIT connectionCreated(*connection);
        } else {
            Q_EMIT connectionDeleted(*connection);
        }
    }));
}

core::Result<bool> ControlGraphModel::connect_control(QUndoStack& history, ConnectionId connection)
{
    if (!connectionPossible(connection)) { return false; }
    const auto generated = core::IdFactory::generate<core::ControlLinkId>();
    if (const auto* failure = std::get_if<core::Diagnostic>(&generated)) { return *failure; }
    const auto& source = nodes_.at(connection.outNodeId);
    const auto& port = source.outlets[connection.outPortIndex];
    ControlLink changed{std::get<core::ControlLinkId>(generated), *domain_node(connection.outNodeId),
        port.id, *domain_node(connection.inNodeId)};
    if (port.direct_target) {
        return edit_draft(history, tr("连接分支"), [&](Solution& draft) -> core::Result<std::monostate> {
            auto& flow = *editable_workflow(draft, *workflow_id_);
            // A disconnected row must never start pointing at a newly connected target.
            changed.output = source_key<core::ControlOutputId>("route_" + changed.id.to_string());
            flow.control_links.push_back(changed);
            return update_branch_outlets(flow.nodes[source.source_index], flow, changed.output);
        });
    }
    auto next = active_workflow()->control_links;
    next.push_back(changed);
    edit_links(history, changed, std::move(next), QStringLiteral("Connect control link"));
    return true;
}

core::Result<bool> ControlGraphModel::remove_control(QUndoStack& history, ConnectionId connection)
{
    const auto* flow = active_workflow();
    if (!flow) { return false; }
    const auto& links = flow->control_links;
    const auto matches = [&](const ControlLink& link) { return project(link) == connection; };
    const auto first = std::ranges::find_if(links, matches);
    if (first == links.end()) { return false; }
    if (std::find_if(std::next(first), links.end(), matches) != links.end()) {
        core::DiagnosticLocation location;
        location.workflow = flow->id;
        return core::Diagnostic{core::ErrorCode::InvalidControlLink, core::Severity::Error, location,
            "This line represents multiple control links. A single link cannot be selected on the canvas."};
    }
    const auto& source = nodes_.at(connection.outNodeId);
    if (source.outlets[connection.outPortIndex].direct_target) {
        return edit_draft(history, tr("断开分支"), [&](Solution& draft) {
            auto& edited = *editable_workflow(draft, *workflow_id_);
            edited.control_links.erase(edited.control_links.begin() + (first - links.begin()));
            return update_branch_outlets(edited.nodes[source.source_index], edited);
        });
    }
    auto next = links;
    next.erase(next.begin() + (first - links.begin()));
    edit_links(history, *first, std::move(next), QStringLiteral("Remove control link"));
    return true;
}

bool ControlGraphModel::move_nodes(QUndoStack& history, std::span<const CanvasMove> moves,
    std::function<void()> after_arrange)
{
    if (!workflow_id_) { return false; }
    auto next = draft_.layouts;
    auto layout = std::ranges::find(next, *workflow_id_, &WorkflowLayout::workflow);
    if (layout == next.end()) {
        next.push_back({*workflow_id_, {}});
        layout = std::prev(next.end());
    }
    std::vector<core::NodeId> changed;
    std::unordered_set<NodeId> seen;
    for (const auto& [node, point] : moves) {
        if (!visible(node) || !std::isfinite(point.x()) || !std::isfinite(point.y())
            || !seen.insert(node).second) { return false; }
        if (point == position(node)) { continue; }
        const auto id = *domain_node(node);
        const auto found = std::ranges::find(layout->nodes, id, &NodePlacement::node);
        if (found == layout->nodes.end()) {
            layout->nodes.push_back({id, point.x(), point.y()});
        } else {
            found->x = point.x();
            found->y = point.y();
        }
        changed.push_back(id);
    }
    if (changed.empty()) { return false; }
    const auto label = after_arrange ? tr("整理当前层级") : tr("移动模块");
    history.push(new CanvasEdit(label,
        [this, layouts = std::move(next), nodes = std::move(changed), after_arrange = std::move(after_arrange)]() mutable {
            draft_.layouts.swap(layouts);
            for (const auto& id : nodes) {
                const auto node = canvas_id(id);
                if (visible(node)) { Q_EMIT nodePositionUpdated(node); }
            }
            if (after_arrange) { after_arrange(); }
        }));
    return true;
}

} // namespace visionpro::ui
