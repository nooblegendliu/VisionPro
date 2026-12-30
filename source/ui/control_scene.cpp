#include "control_scene.hpp"
#include "module_config.hpp"
#include "image_source_fields.hpp"
#include "workspace_appearance.hpp"
#include "workspace_style.hpp"
#include "run_panel.hpp"
#include "prototype_icons.hpp"
#include "toolbox_catalog.hpp"

#include <QtNodes/ConnectionIdUtils>
#include <QtNodes/DefaultNodePainter>
#include <QtNodes/internal/ConnectionGraphicsObject.hpp>
#include <QtNodes/internal/DefaultConnectionPainter.hpp>
#include <QtNodes/internal/NodeGraphicsObject.hpp>
#include <QFontMetrics>
#include <QGraphicsSceneContextMenuEvent>
#include <QGraphicsSceneMouseEvent>
#include <QGraphicsView>
#include <QPainterPathStroker>
#include <QSignalBlocker>
#include <QTextDocument>
#include <QUndoStack>

#include <visionpro/core/id_factory.hpp>
#include <visionpro/core/schema_id_factory.hpp>

#include <algorithm>
#include <cmath>
#include <exception>
#include <iterator>
#include <set>
#include <utility>

namespace visionpro::ui {

using namespace QtNodes;

namespace {

using EditResult = core::Result<std::monostate>;
using namespace workflow;

constexpr int card_width = 117;
constexpr int title_height = 31;
constexpr int tile_width = 27;
constexpr int icon_side = 17;

QFont card_font(int pixels, QFont::Weight weight)
{
    auto font = workspace_font();
    font.setPixelSize(pixels);
    font.setWeight(weight);
    return font;
}

// The same geometry drives painting, wire endpoints and pointer hit testing.
class ControlNodeGeometry final : public AbstractNodeGeometry {
public:
    ControlNodeGeometry(AbstractGraphModel& graph, Qt::Orientation orientation)
        : AbstractNodeGeometry(graph), vertical_(orientation == Qt::Vertical)
    {}

    QSize size(NodeId id) const override { return _graphModel.nodeData<QSize>(id, NodeRole::Size); }
    QRectF boundingRect(NodeId id) const override
    {
        // Include the complete port hit area and its antialiased edge at any zoom.
        constexpr int margin = port_hit_radius + 1;
        return QRectF(QPointF{}, size(id)).adjusted(-margin, -margin, margin, margin);
    }
    QPointF widgetPosition(NodeId) const override { return {}; }
    QRect resizeHandleRect(NodeId) const override { return {}; }
    void recomputeSize(NodeId id) const override { _graphModel.setNodeData(id, NodeRole::Size, measured_size(id)); }

    QSize measured_size(NodeId id) const { return measured_size(out_count(id), widest_label(id)); }

    QSize measured_size(int ports, int port_width) const
    {
        if (!port_width) return {card_width, title_height};
        const int width = vertical_ ? ports * slot_width(port_width) : port_width + 2 * padding;
        return {std::max(width, card_width), title_height + (vertical_ ? 1 : ports) * row_height()};
    }

    QRectF captionRect(NodeId id) const override
    {
        constexpr int inset = tile_width + 4;
        return {inset, (title_height - title_metrics_.height()) / 2.0,
            qreal(size(id).width() - inset - 4), qreal(title_metrics_.height())};
    }
    QPointF captionPosition(NodeId id) const override { return captionRect(id).topLeft() + QPointF(0, title_metrics_.ascent()); }

    QPointF portPosition(NodeId id, PortType type, PortIndex index) const override
    {
        const QSize node = size(id);
        if (!vertical_) {
            const auto y = type == PortType::In || node.height() == title_height
                ? title_height / 2.0 : title_height + (index + 0.5) * row_height();
            return {type == PortType::In ? 0.0 : qreal(node.width()), y};
        }
        if (type == PortType::In) return {node.width() / 2.0, 0.0};
        const auto step = qreal(node.width()) / std::max(out_count(id), 1);
        return {(index + 0.5) * step, qreal(node.height())};
    }

    PortIndex checkPortHit(NodeId id, PortType type, QPointF point) const override
    {
        // QtNodes' default 16 px radius would make both ports active at the centre of a 31 px node.
        const int count = type == PortType::Out ? out_count(id) :
            type == PortType::In ? _graphModel.nodeData<int>(id, NodeRole::InPortCount) : 0;
        for (int i = 0; i < count; ++i) {
            const auto delta = point - portPosition(id, type, PortIndex(i));
            if (QPointF::dotProduct(delta, delta) <= port_hit_radius * port_hit_radius) return PortIndex(i);
        }
        return InvalidPortIndex;
    }

    QPointF portTextPosition(NodeId id, PortType type, PortIndex index) const override
    {
        const auto label = _graphModel.portData<QString>(id, type, index, PortRole::Caption);
        const int width = port_metrics_.horizontalAdvance(label);
        const QPointF port = portPosition(id, type, index);
        if (vertical_) return {port.x() - width / 2.0, port.y() - 5 - port_metrics_.descent()};
        return {type == PortType::In ? qreal(padding) : port.x() - padding - width,
            port.y() + (port_metrics_.ascent() - port_metrics_.descent()) / 2.0};
    }

    const QFont title_font = card_font(12, QFont::Medium);
    const QFont ordinal_font = card_font(12, QFont::DemiBold);
    const QFont port_font = workspace_font(WorkspaceText::Secondary);

private:
    static constexpr int port_hit_radius = 9;
    static constexpr int padding = workspace_size::gap;
    int out_count(NodeId id) const { return _graphModel.nodeData<int>(id, NodeRole::OutPortCount); }
    int widest_label(NodeId id) const
    {
        int width = 0;
        const auto count = _graphModel.nodeData<PortCount>(id, NodeRole::OutPortCount);
        for (PortIndex index = 0; index < count; ++index) {
            const auto label = _graphModel.portData<QString>(id, PortType::Out, index, PortRole::Caption);
            width = std::max(width, port_metrics_.horizontalAdvance(label));
        }
        return width;
    }
    int row_height() const { return port_metrics_.height() + 7; }
    static int slot_width(int label_width) { return std::max(24, label_width + 10); }
    const QFontMetrics title_metrics_{title_font};
    const QFontMetrics port_metrics_{port_font};
    const bool vertical_;
};

class ControlNodePainter final : public DefaultNodePainter {
public:
    void paint(QPainter* painter, NodeGraphicsObject& node) const override
    {
        const auto& scene = static_cast<const ControlScene&>(*node.nodeScene());
        const auto& model = static_cast<const ControlGraphModel&>(node.graphModel());
        const auto id = node.nodeId();
        const auto& geometry = static_cast<const ControlNodeGeometry&>(scene.nodeGeometry());
        const auto& colors = workspace_colors();
        const auto type = model.nodeData(id, NodeRole::Type).toString();
        const auto name = model.nodeData(id, NodeRole::Caption).toString();
        const auto ordinal = QString::number(model.display_number(id));
        const auto badge = scene.node_badge(id);
        const QRectF body(QPointF{}, geometry.size(id));
        painter->save();
        painter->setRenderHint(QPainter::Antialiasing);
        const bool condition = type == QStringLiteral("visionpro.logic.condition_detection");
        const bool branch = is_branch(type);
        // The tile represents execution. Business verdicts and branch choices have their own indicators.
        std::optional<QColor> tile;
        if (!badge.disabled && !badge.closed) {
            if (badge.status == ExecutionStatus::Succeeded) { tile = QColor(0x0bb945); }
            if (badge.status == ExecutionStatus::Failed || badge.status == ExecutionStatus::TimedOut) { tile = QColor(0xd62f28); }
        }
        paint_body(*painter, node, body, body_path(body, type), tile);
        const auto icon_key = badge.disabled ? type + ".disabled" : !tile ? type + ".idle" : type;
        auto icon = icons_.find(icon_key);
        if (icon == icons_.end()) {
            const auto entry = toolbox_entry(type.toStdString(), {});
            icon = icons_.insert(icon_key, prototype_icon(entry.glyph,
                badge.disabled ? QColor(0x898d91) : !tile ? QColor(0xe0741b) : QColor(Qt::white)));
        }
        icon->paint(painter, QRect((tile_width - icon_side) / 2, (title_height - icon_side) / 2, icon_side, icon_side));
        auto caption = geometry.captionRect(id);
        constexpr int flags = Qt::AlignLeft | Qt::AlignVCenter | Qt::TextSingleLine;
        painter->setPen(badge.disabled ? QColor(0x898d91) : colors.nodeText);
        painter->setFont(geometry.ordinal_font);
        const int prefix = painter->fontMetrics().horizontalAdvance(ordinal) + 2;
        const QFontMetrics title_metrics(geometry.title_font, painter->device());
        const auto title = title_metrics.elidedText(name, Qt::ElideRight, int(caption.width()) - prefix);
        const auto free_space = caption.width() - prefix - title_metrics.horizontalAdvance(title);
        caption.setLeft(caption.left() + std::max(0., free_space / 2.));
        painter->drawText(caption, flags, ordinal);
        caption.setLeft(caption.left() + prefix);
        painter->setFont(geometry.title_font);
        painter->drawText(caption, flags, title);

        auto detail = badge.text;
        if (badge.judgement != Judgement::NotEvaluated) {
            detail += badge.judgement == Judgement::NG ? QStringLiteral(" · NG") : QStringLiteral(" · OK");
        }
        if (condition) {
            detail += QObject::tr(" · 模块状态 %1").arg(badge.completion ? QString::number(*badge.completion) : QStringLiteral("—"));
        } else if (badge.completion && (!branch || badge.status != ExecutionStatus::Succeeded)) {
            detail += QObject::tr(" · 模块状态码 %1").arg(*badge.completion);
        }
        node.setToolTip(Qt::convertFromPlainText(ordinal + QStringLiteral("  ") + name + u'\n' + detail + badge.elapsed
            + (badge.origin.isEmpty() ? QString{} : u'\n' + badge.origin)));

        const bool reveal = scene.show_available_ports(node);
        const auto draw_port = [&](PortType type, PortIndex index) {
            painter->setPen(QPen(QColor(0x34373c), 1));
            painter->setBrush(colors.nodePortFilled);
            painter->drawEllipse(geometry.portPosition(id, type, index), 4, 4);
        };
        if (reveal && model.nodeData(id, NodeRole::InPortCount).toInt() > 0) draw_port(PortType::In, 0);
        const auto ports = model.ports(id);
        for (PortIndex port = 0; port < ports.size(); ++port) {
            if (reveal) draw_port(PortType::Out, port);
            const auto& outlet = ports[port];
            if (!outlet.id && ports.size() == 1) continue;
            const auto recorded = outlet.id ? badge.branch_ports.find(*outlet.id) : badge.branch_ports.end();
            if (!reveal && recorded == badge.branch_ports.end() && model.connections(id, PortType::Out, port).empty()) continue;
            auto label = outlet.name;
            auto font = geometry.port_font;
            painter->setPen(colors.nodeText);
            if (recorded != badge.branch_ports.end()) {
                font.setUnderline(recorded->second.selected);
                painter->setPen(recorded->second.selected ? QColor(0x9d4100) : QColor(0x575a5e));
                const QFontMetrics metrics(font);
                label = metrics.elidedText(recorded->second.name, Qt::ElideRight, metrics.horizontalAdvance(label));
            }
            painter->setFont(font);
            painter->drawText(geometry.portTextPosition(id, PortType::Out, port), label);
        }
        drawValidationIcon(painter, node);
        painter->restore();
    }

    static QPainterPath body_path(const QRectF& body, const QString& type)
    {
        const qreal radius = type == QStringLiteral("visionpro.image.source") ? title_height / 2.0 : 4.0;
        QPainterPath card;
        if (is_branch(type) && body.height() == title_height) {
            const qreal center = body.width() / 2;
            card.moveTo(center, 0);
            card.lineTo(body.width(), 6);
            card.lineTo(body.width(), body.height() - 6);
            card.lineTo(center, body.height());
            card.lineTo(0, body.height() - 6);
            card.lineTo(0, 6);
            card.closeSubpath();
        } else {
            card.addRoundedRect(body, radius, radius);
        }
        return card;
    }

private:
    static bool is_branch(const QString& type)
    {
        return type == QStringLiteral("visionpro.logic.condition_branch") || type == QStringLiteral("visionpro.logic.branch");
    }

    static void paint_body(QPainter& painter, const NodeGraphicsObject& node, const QRectF& body, const QPainterPath& card,
        const std::optional<QColor>& tile)
    {
        painter.setPen(Qt::NoPen);
        painter.fillPath(card.translated(0, 2), QColor(26, 26, 26, 100));
        painter.fillPath(card.translated(0, 3), QColor(26, 26, 26, 36));
        QLinearGradient surface(0, 0, 0, title_height);
        surface.setColorAt(0, Qt::white);
        surface.setColorAt(1, workspace_colors().node);
        painter.fillPath(card, surface);
        painter.save();
        painter.setClipPath(card, Qt::IntersectClip);
        if (tile) { painter.fillRect(QRectF(0, 0, tile_width, title_height), *tile); }
        painter.restore();
        if (body.height() > title_height) {
            painter.setPen(QColor(0xd4d8dd));
            painter.drawLine(QPointF(0, title_height), QPointF(body.width(), title_height));
        }
        painter.setBrush(Qt::NoBrush);
        const bool highlight = node.isSelected() || node.nodeState().hovered();
        painter.setPen(highlight ? QPen(node.isSelected() ? QColor(0xfc8415) : QColor(0xadb3b7), 2)
                                 : QPen(QColor(34, 34, 34, 102), 1));
        painter.drawPath(card);
    }

    mutable QHash<QString, QIcon> icons_;
};

class ControlConnectionPainter final : public DefaultConnectionPainter {
public:
    void paint(QPainter* painter, const ConnectionGraphicsObject& edge) const override
    {
        const auto& colors = workspace_colors();
        const bool draft = edge.connectionState().requiresPort();
        const bool highlight = edge.isSelected() || edge.connectionState().hovered();
        const auto line = route(edge);
        painter->save();
        painter->setRenderHint(QPainter::Antialiasing);
        painter->setBrush(Qt::NoBrush);
        const bool dimmed = !draft && !highlight &&
            static_cast<const ControlScene&>(*edge.nodeScene()).unselected_branch(edge.connectionId());
        QPen pen(edge.isSelected() ? colors.connectionSelected : dimmed ? colors.nodeBorder : colors.connection,
            highlight ? 3.0 : 1.7);
        pen.setCosmetic(true);
        if (draft) pen.setStyle(Qt::DashLine);
        painter->setPen(pen);
        painter->drawPath(line);
        if (!draft) {
            const bool vertical = edge.nodeScene()->orientation() == Qt::Vertical;
            const QPointF forward = vertical ? QPointF(0, 1) : QPointF(1, 0);
            const QPointF side(forward.y(), forward.x());
            const auto tip = edge.in() - forward;
            const auto base = tip - 8 * forward;
            painter->setPen(Qt::NoPen);
            painter->setBrush(edge.isSelected() ? colors.connectionSelected : dimmed ? colors.nodeBorder : colors.nodePortFilled);
            painter->drawPolygon(QPolygonF{tip, base + 6 * side, base - 6 * side});
        }
        painter->restore();
    }

    QPainterPath getPainterStroke(const ConnectionGraphicsObject& edge) const override
    {
        QPainterPathStroker stroker;
        stroker.setWidth(10.0);
        return stroker.createStroke(route(edge));
    }

private:
    static QPainterPath route(const ConnectionGraphicsObject& edge)
    {
        const bool vertical = edge.nodeScene()->orientation() == Qt::Vertical;
        const auto axes = [vertical](QPointF point) { return vertical ? point.transposed() : point; };
        const auto from = axes(edge.out());
        const auto to = axes(edge.in());
        QPainterPath path(edge.out());
        if (to.x() - from.x() >= 20 || edge.connectionState().requiresPort()) {
            const auto bend = (from.x() + to.x()) / 2;
            path.lineTo(axes({bend, from.y()}));
            path.lineTo(axes({bend, to.y()}));
        } else {
            // Return wires need a short lead at each port. Keep the detour within QtNodes' repaint bounds.
            const auto bounds = edge.boundingRect().adjusted(4, 4, -4, -4);
            const auto low = axes(bounds.topLeft());
            const auto high = axes(bounds.bottomRight());
            const auto lead = std::min(from.x() + 14, high.x());
            const auto tail = std::max(to.x() - 14, low.x());
            const auto lane = std::abs(to.y() - from.y()) < 16 ? high.y() : (from.y() + to.y()) / 2;
            path.lineTo(axes({lead, from.y()}));
            path.lineTo(axes({lead, lane}));
            path.lineTo(axes({tail, lane}));
            path.lineTo(axes({tail, to.y()}));
        }
        path.lineTo(edge.in());
        return path;
    }
};

core::Diagnostic edit_error(core::ErrorCode code, std::string message)
{
    return {code, core::Severity::Error, {}, std::move(message)};
}

Workflow* editable_workflow(Solution& draft, const core::WorkflowId& id)
{
    const auto found = std::ranges::find(draft.workflows, id, &Workflow::id);
    return found == draft.workflows.end() ? nullptr : &*found;
}

WorkflowLayout& layout_for(Solution& draft, const core::WorkflowId& id)
{
    const auto found = std::ranges::find(draft.layouts, id, &WorkflowLayout::workflow);
    if (found != draft.layouts.end()) { return *found; }
    return draft.layouts.emplace_back(WorkflowLayout{id, {}});
}

EditResult append_node(Solution& draft, const ControlGraphModel& model, Node node, QPointF position,
    bool align_source = false)
{
    const auto selected = model.workflow_id();
    auto* flow = selected ? editable_workflow(draft, *selected) : nullptr;
    if (!flow) { return edit_error(core::ErrorCode::UnknownTarget, "Select a workflow before adding nodes."); }
    const auto scope = model.scope();
    const bool add_entry = model.allNodeIds().empty() || is_image_source(&node);
    const auto id = node.id;
    if (scope) {
        const auto parent = std::ranges::find(flow->nodes, *scope, &Node::id);
        if (parent == flow->nodes.end() || !std::holds_alternative<GroupConfiguration>(parent->configuration)) {
            return edit_error(core::ErrorCode::InvalidContainment, "The selected Group is absent from the workflow.");
        }
        flow->containment.push_back({*scope, id});
        if (add_entry) { std::get<GroupConfiguration>(parent->configuration).entries.push_back(id); }
    } else if (add_entry) {
        flow->entries.push_back(id);
    }
    if (align_source && model.layout_orientation() == Qt::Vertical) {
        // Only a newly dropped node and its nearest neighbour may form an
        // unambiguous source -> successor pair. Never splice existing wires.
        const bool source = is_image_source(&node);
        std::optional<core::NodeId> nearest;
        qreal distance = std::numeric_limits<qreal>::max();
        bool ambiguous = false;
        for (const auto candidate : model.allNodeIds()) {
            const auto point = model.nodeData(candidate, NodeRole::Position).toPointF();
            const auto gap = source ? point.y() - position.y() : position.y() - point.y();
            if (gap <= title_height || std::abs(point.x() - position.x()) > 7 || gap > distance) { continue; }
            ambiguous = distance == gap;
            distance = gap;
            nearest = model.domain_node(candidate);
        }
        if (!ambiguous && nearest && source != is_image_source(find_node(*flow, *nearest))) {
            const auto from = source ? id : *nearest;
            const auto to = source ? *nearest : id;
            const bool occupied = std::ranges::any_of(flow->control_links, [&](const auto& edge) {
                return edge.source == from || edge.target == to;
            });
            if (!occupied) {
                auto wire = core::IdFactory::generate<core::ControlLinkId>();
                if (const auto* failure = std::get_if<core::Diagnostic>(&wire)) { return *failure; }
                flow->control_links.push_back({std::get<core::ControlLinkId>(wire), from, {}, to});
                if (scope) {
                    const auto parent = std::ranges::find(flow->nodes, *scope, &Node::id);
                    std::erase(std::get<GroupConfiguration>(parent->configuration).entries, to);
                } else { std::erase(flow->entries, to); }
            }
        }
    }
    flow->nodes.push_back(std::move(node));
    layout_for(draft, flow->id).nodes.push_back({id, position.x(), position.y()});
    return std::monostate{};
}

void remove_display_sources(ModuleDisplayConfig& display, const auto& removed)
{
    std::erase_if(display.upstream, [&](const UpstreamDisplayItem& entry) { return removed(entry.source); });
    for (auto& text : display.texts) {
        for (auto* ref : {&text.caption_source, &text.text_x_source, &text.text_y_source}) {
            if (*ref && removed(**ref)) { ref->reset(); }
        }
        std::erase_if(text.fields, [&](const DisplayTextField& field) {
            if (!removed(field.source)) { return false; }
            for (auto pos = text.caption.find(field.token); pos != std::string::npos; pos = text.caption.find(field.token, pos)) {
                text.caption.replace(pos, field.token.size(), "—");
            }
            return true;
        });
    }
}

EditResult delete_subgraph(Solution& draft, Workflow& flow, const std::set<core::NodeId>& removed)
{
    const auto obsolete_output = [&](const OutputMapping& export_item) {
        return export_item.source.workflow == flow.id && removed.contains(export_item.source.node);
    };
    const auto obsolete_control = [&](const ControlOutputMapping& export_item) {
        return removed.contains(export_item.source);
    };
    const auto obsolete_entry = [&](const core::NodeId& entry) { return removed.contains(entry); };
    std::erase_if(flow.nodes, [&](const Node& node) { return removed.contains(node.id); });
    std::set<core::NodeId> disconnected;
    std::erase_if(flow.control_links, [&](const ControlLink& link) {
        if (removed.contains(link.target)) { disconnected.insert(link.source); }
        return removed.contains(link.source) || removed.contains(link.target);
    });
    std::erase_if(flow.containment, [&](const Containment& relation) {
        return removed.contains(relation.parent) || removed.contains(relation.child);
    });
    std::erase_if(flow.entries, obsolete_entry);
    std::erase_if(flow.outputs, obsolete_output);
    std::erase_if(flow.control_exports, obsolete_control);
    for (auto& node : flow.nodes) {
        if (disconnected.contains(node.id)) {
            auto updated = update_branch_outlets(node, flow);
            if (auto* failure = std::get_if<core::Diagnostic>(&updated)) { return std::move(*failure); }
        }
        std::erase_if(node.display_styles,[&](const auto& style) {
            return style.source.workflow == flow.id && removed.contains(style.source.node);
        });
        if (auto* group = std::get_if<GroupConfiguration>(&node.configuration)) {
            if (group->loop && group->loop->break_source && removed.contains(*group->loop->break_source)) {
                group->loop->break_source.reset();
            }
            std::erase_if(group->entries, obsolete_entry);
            std::erase_if(group->outputs, obsolete_output);
            std::erase_if(group->control_exports, obsolete_control);
        }
    }
    if (const auto layout = std::ranges::find(draft.layouts, flow.id, &WorkflowLayout::workflow);
        layout != draft.layouts.end()) {
        std::erase_if(layout->nodes, [&](const NodePlacement& position) { return removed.contains(position.node); });
        for (auto& position : layout->nodes) {
            remove_display_sources(position.display, [&](const IndexOutputReference& ref) {
                return ref.workflow == flow.id && removed.contains(ref.node);
            });
        }
    }
    return std::monostate{};
}

// Layout, caption and display-only edits advance the editor generation too. A different
// generation alone does not invalidate the last execution of an unchanged module.
bool same_module_settings(const Node& current, const Node& captured)
{
    if (current.enabled != captured.enabled || current.execution_policy != captured.execution_policy
        || current.configuration.index() != captured.configuration.index()) { return false; }
    if (const auto* tool = std::get_if<ToolConfiguration>(&current.configuration)) {
        const auto& old = std::get<ToolConfiguration>(captured.configuration);
        if (tool->type != old.type || tool->config_version != old.config_version
            || tool->shared_targets != old.shared_targets || tool->send_definition != old.send_definition) { return false; }
    }
    return std::ranges::equal(current.bindings, captured.bindings, [](const Binding& a, const Binding& b) {
        return a.target == b.target && a.sources == b.sources && a.cardinality == b.cardinality
            && a.conversion == b.conversion && a.availability.accepted_absence == b.availability.accepted_absence;
    }) && std::ranges::equal(current.resources, captured.resources, [](const NodeResourceBinding& a, const NodeResourceBinding& b) {
        return a.slot == b.slot && a.resource == b.resource;
    });
}

} // namespace

ControlScene::ControlScene(ControlGraphModel& model, QObject* parent)
    : BasicGraphicsScene(model, parent), model_(model)
{
    setNodePainter(std::make_unique<ControlNodePainter>());
    setConnectionPainter(std::make_unique<ControlConnectionPainter>());
    // Moves and ordinary wire edits do not reset the model. Undo followed by a
    // different edit can also reuse a stack index while a popup is open.
    connect(&undoStack(), &QUndoStack::indexChanged, this, [this] { ++revision_; });
    onModelReset();
}

bool ControlScene::open_group(NodeId node)
{
    return model_.open_group(node);
}

bool ControlScene::parent_scope()
{
    return model_.parent_scope();
}

bool ControlScene::select_workflow(const core::WorkflowId& workflow)
{
    try {
        return model_.select_workflow(workflow);
    } catch (const std::exception& error) {
        Q_EMIT edit_failed(QString::fromUtf8(error.what()));
        return false;
    }
}

bool ControlScene::reveal_node(const core::NodeId& node)
{
    try {
        if (!model_.reveal_node(node)) { return false; }
        auto* item = nodeGraphicsObject(model_.canvas_id(node));
        if (!item) { return false; }
        clearSelection();
        item->setSelected(true);
        for (auto* view : views()) { view->ensureVisible(item); }
        return true;
    } catch (const std::exception& error) {
        Q_EMIT edit_failed(QString::fromUtf8(error.what()));
        return false;
    }
}

std::vector<core::NodeId> ControlScene::selected_nodes() const
{
    std::vector<core::NodeId> result;
    for (const auto* item : selectedItems()) {
        if (const auto* node = qgraphicsitem_cast<const NodeGraphicsObject*>(item)) {
            if (const auto id = model_.domain_node(node->nodeId())) { result.push_back(*id); }
        }
    }
    return result;
}

void ControlScene::display_runs(std::span<const RunHandle> runs, const DisplayOptions& options)
{
    if (!runs.empty() && options == display_options_
        && std::ranges::equal(finished_runs_, runs, {}, std::identity{}, &RunHandle::identity)) { return; }
    finished_runs_.clear();
    display_options_ = options;
    std::map<core::NodeId, NodeBadge> next;
    QStringList summaries, details;
    for (const auto& run : runs) {
        if (run.identity().workflow != model_.workflow_id()) { continue; }
        const auto* target = std::get_if<NodeTarget>(&run.request().target());
        const auto* flow = find_workflow(run.request().snapshot().solution(), run.identity().workflow);
        const auto* module = target && flow ? find_node(*flow, target->node) : nullptr;
        const auto kind = run_kind_text(run.request());
        const auto round = tr("第 %1 轮").arg(run.identity().run.value());
        const bool previous = options.previous.contains(run.identity().snapshot);
        auto origin = kind + QStringLiteral(" · ") + round;
        if (previous) { origin += tr(" · 此前配置"); }
        // A node run owns only its target, even if inspection fails or no result was published.
        if (target) { next.erase(target->node); }
        auto inspected = run.inspect();
        if (const auto* progress = std::get_if<RunProgress>(&inspected)) {
            auto summary = round + QStringLiteral(" · ") + run_status_text(run.request(), *progress).summary;
            if (previous) { summary += tr(" · 此前配置"); }
            summaries << summary;
            const auto name = module ? module->name : flow ? flow->name : std::string{};
            details << tr("%1 · %2 · 快照 %3 · 已派发 %4 次").arg(QString::fromStdString(name), summary)
                .arg(run.identity().snapshot.snapshot.value()).arg(progress->call_order.size());
            for (const auto& call : progress->nodes) {
                if ((target && target->node != call.node) || options.unavailable.contains(call.node)) { continue; }
                // Root progress has no explicit scope; its invocation uses scope zero.
                if (options.scope && options.scope->value() != (call.scope ? call.scope->value() : 0)) { continue; }
                if (options.invocation && call.node == options.invocation->node && call.invocation != options.invocation) { continue; }
                auto [item, unique] = next.try_emplace(call.node);
                if (!unique) { item->second = {tr("请选择调用")}; continue; }
                auto& badge = item->second;
                badge.origin = origin;
                const auto* definition = flow ? find_node(*flow, call.node) : nullptr;
                if (previous && definition) {
                    const auto* current = find_node(*model_.active_workflow(), call.node);
                    if (!current || !same_module_settings(*current, *definition)) {
                        badge.text = tr("配置已更改，请重新运行");
                        continue;
                    }
                }
                badge.status = call.status;
                auto& label = badge.text;
                label = node_execution_text(call);
                if (is_image_output(definition) || is_blob_analysis(definition) || is_condition_branch(definition)
                    || is_integer_branch(definition)
                    || (is_image_threshold(definition)
                        && source_enum(*definition, "method", "Hard") != "Legacy")) {
                    badge.completion = module_completion_code(call.status);
                }
                if (call.invocation && call.status == ExecutionStatus::Succeeded) {
                    const auto lookup = run.lookup(*call.invocation);
                    if (const auto* result = std::get_if<std::optional<NodeResult>>(&lookup); result && *result) {
                        const auto& data = (*result)->data();
                        badge.judgement = data.judgement;
                        badge.closed = data.flow == core::InvocationFlow::CloseBranch;
                        if (badge.closed) { label = tr("未产生输出（分支已关闭）"); }
                        if (is_condition_detection(definition)) {
                            const auto* slot = (*result)->output(source_key<core::OutputId>("module_status"));
                            const auto* value = slot ? std::get_if<core::DataValue>(&slot->content) : nullptr;
                            if (value && value->as_int64()) { badge.completion = *value->as_int64(); }
                        }
                        if (is_integer_branch(definition) || is_condition_branch(definition)) {
                            const auto choice = is_condition_branch(definition) ? condition_branch_result_text(**result)
                                : integer_branch_result_text(**result, *flow, *definition);
                            if (!choice.isEmpty()) {
                                label = choice + QStringLiteral(" · ") + label;
                                const auto* descriptor = run.request().snapshot().find_tool(*definition);
                                if (descriptor) {
                                    for (const auto& port : descriptor->control_outputs) {
                                        const bool selected = std::ranges::find(data.selected_control_outputs, port.id) != data.selected_control_outputs.end();
                                        badge.branch_ports.emplace(port.id, NodeBadge::BranchPort{QString::fromStdString(port.display_name), selected});
                                    }
                                }
                            }
                        }
                        if (data.elapsed) {
                            badge.elapsed = tr(" · 耗时 %1 ms").arg(std::chrono::duration<double, std::milli>(*data.elapsed).count(), 0, 'f', 2);
                        }
                    }
                }
            }
            if (progress->quiescent) { finished_runs_.push_back(run.identity()); }
        }
    }
    statistics_ = summaries.isEmpty() ? tr("等待运行") : summaries.front();
    if (summaries.size() > 1) {
        const bool formal = std::holds_alternative<WorkflowTarget>(runs.front().request().target());
        const auto count = summaries.size() - (formal ? 1 : 0);
        statistics_ = (formal ? statistics_ + QStringLiteral("  |  ") : QString{})
            + (count == 1 ? summaries.back() : tr("单模块调试 %1 项").arg(count));
    }
    statistics_details_ = details.join(u'\n');
    if (next == statuses_) { return; }
    next.swap(statuses_);
    for (auto id : model_.allNodeIds()) {
        const auto key = *model_.domain_node(id);
        const auto old = next.find(key), current = statuses_.find(key);
        if (old == next.end() && current == statuses_.end()) { continue; }
        if (old != next.end() && current != statuses_.end() && old->second == current->second) { continue; }
        if (auto* item = nodeGraphicsObject(id)) { item->update(); }
        if (const auto ports = model_.ports(id); !ports.empty() && ports.front().direct_target) {
            for (const auto& link : model_.connections(id, PortType::Out, 0)) {
                if (auto* item = connectionGraphicsObject(link)) { item->update(); }
            }
        }
    }
}

bool ControlScene::unselected_branch(ConnectionId connection) const
{
    if (connection.outPortIndex != 0) { return false; }
    const auto ports = model_.ports(connection.outNodeId);
    if (ports.empty() || !ports.front().direct_target) { return false; }
    const auto status = statuses_.find(*model_.domain_node(connection.outNodeId));
    if (status == statuses_.end()) { return false; }
    if (status->second.completion == 0) { return true; }
    if (status->second.branch_ports.empty()) { return false; }
    for (const auto& link : model_.active_workflow()->control_links) {
        if (link.source != status->first || !link.output || model_.project(link) != connection) { continue; }
        const auto& routes = status->second.branch_ports;
        const auto found = routes.find(*link.output);
        return found != routes.end() && !found->second.selected;
    }
    return false;
}

ControlScene::NodeBadge ControlScene::node_badge(NodeId id) const
{
    const auto& node = model_.active_workflow()->nodes[model_.nodes_.at(id).source_index];
    const auto entry = statuses_.find(node.id);
    if (!node.enabled) {
        NodeBadge disabled{tr("已禁用")};
        disabled.disabled = true;
        return disabled;
    }
    return entry == statuses_.end() ? NodeBadge{tr("未运行")} : entry->second;
}

bool ControlScene::report_edit(core::Result<bool> result)
{
    if (const auto* changed = std::get_if<bool>(&result)) { return *changed; }
    Q_EMIT edit_failed(QString::fromStdString(std::get<core::Diagnostic>(result).message));
    return false;
}

bool ControlScene::edit_draft(const QString& label, const DraftEdit& edit)
{
    if (!editing_enabled_) { return false; }
    try {
        return report_edit(model_.edit_draft(undoStack(), label, edit));
    } catch (const std::exception& error) {
        Q_EMIT edit_failed(QString::fromUtf8(error.what()));
        return false;
    }
}

bool ControlScene::edit_upstream_display(core::WorkflowId flow, core::NodeId node, const std::function<void(workflow::UpstreamDisplay&)>& change)
{
    return edit_module_display(flow, node, [&](auto& display) { change(display.upstream); });
}

workflow::ModuleDisplayConfig& ControlScene::draft_display(workflow::Solution& draft, core::WorkflowId flow, core::NodeId node) const
{
    auto& placements = layout_for(draft, flow).nodes;
    auto found = std::ranges::find(placements, node, &workflow::NodePlacement::node);
    if (found == placements.end()) {
        const auto canvas = model_.canvas_id(node);
        const auto position = model_.workflow_id() == flow && canvas != QtNodes::InvalidNodeId
            ? model_.position(canvas) : QPointF{};
        placements.push_back({node, position.x(), position.y()});
        found = std::prev(placements.end());
    }
    return found->display;
}

bool ControlScene::edit_module_display(core::WorkflowId flow, core::NodeId node,
    const std::function<void(workflow::ModuleDisplayConfig&)>& change)
{
    return edit_draft(tr("修改结果显示"), [&](workflow::Solution& draft) -> EditResult {
        const auto* active = find_workflow(draft, flow);
        if (!active || !find_node(*active, node)) { return edit_error(core::ErrorCode::UnknownTarget, "The display node no longer exists."); }
        change(draft_display(draft, flow, node));
        return std::monostate{};
    });
}

void ControlScene::set_editing_enabled(bool enabled)
{
    if (editing_enabled_ == enabled) { return; }
    editing_enabled_ = enabled;
    if (!enabled) { cancel_gesture(); }
    for (const auto id : model_.allNodeIds()) {
        if (auto* node = nodeGraphicsObject(id)) { node->update(); }
    }
}

void ControlScene::set_layout_locked(bool locked)
{
    if (layout_locked_ == locked) return;
    layout_locked_ = locked;
    if (locked && !drag_origins_.empty()) cancel_gesture();
}

bool ControlScene::show_available_ports(const NodeGraphicsObject& node) const
{
    return editing_enabled_ && (node.nodeState().hovered() || wiring_target_ == node.nodeId());
}

void ControlScene::set_wiring_target(NodeId target)
{
    if (wiring_target_ == target) { return; }
    if (auto* previous = nodeGraphicsObject(wiring_target_)) { previous->update(); }
    wiring_target_ = target;
    if (auto* next = nodeGraphicsObject(target)) { next->update(); }
}

bool ControlScene::add_workflow(std::string name)
{
    std::optional<core::WorkflowId> added;
    const bool changed = edit_draft(tr("Add workflow"), [&](workflow::Solution& draft) -> EditResult {
        auto generated = core::IdFactory::generate<core::WorkflowId>();
        if (auto* failure = std::get_if<core::Diagnostic>(&generated)) { return std::move(*failure); }
        const auto id = std::get<core::WorkflowId>(generated);
        auto schema = core::SchemaIdFactory::parse<core::SchemaId>("visionpro.workflow." + id.to_string());
        if (auto* failure = std::get_if<core::Diagnostic>(&schema)) { return std::move(*failure); }
        draft.workflows.push_back({id, std::move(name), {std::get<core::SchemaId>(schema), 1, {}, {}, {}},
            {}, {}, {}, {}, {}, true, {}});
        added = id;
        return std::monostate{};
    });
    if (changed) { select_workflow(*added); }
    return changed;
}

namespace {

bool inherits_from(const core::ConfigValue& value, core::WorkflowId id)
{
    if (const auto* region = value.as_region2d()) {
        const auto matches = [id](const core::RegionSource& source) {
            const auto* ref = std::get_if<core::InheritedRegion>(&source);
            return ref && ref->workflow == id;
        };
        return matches(region->source) || std::ranges::any_of(region->exclusions, matches);
    }
    if (const auto* fields = value.fields()) {
        for (const auto& field : *fields) { if (inherits_from(field.value, id)) { return true; } }
    }
    if (const auto* items = value.elements()) {
        for (const auto& item : *items) { if (inherits_from(item, id)) { return true; } }
    }
    return value.optional_value() && inherits_from(*value.optional_value(), id);
}

// Incomplete drafts may still contain direct cross-workflow references even
// though a runnable solution must use public ports for these subscriptions.
bool references_workflow(const Workflow& flow, core::WorkflowId id)
{
    const auto uses_index = [id](const Selector& selector) {
        for (const auto& step : selector) {
            if (const auto* index = std::get_if<DynamicElementSelection>(&step)) {
                const auto* output = std::get_if<IndexOutputReference>(&index->source);
                const auto* input = std::get_if<IndexInputReference>(&index->source);
                if ((output && output->workflow == id) || (input && input->workflow == id)) { return true; }
            }
        }
        return false;
    };
    const auto uses_output = [&](const auto& item) {
        return item.source.workflow == id || uses_index(item.source.selector);
    };
    const auto uses_scope = [&](const auto& scope) {
        if (std::ranges::any_of(scope.outputs, uses_output)) { return true; }
        for (const auto& variable : scope.local_variables) {
            if (inherits_from(variable.initial_value, id)) { return true; }
        }
        for (const auto& input : scope.interface.inputs) {
            if (input.default_value && inherits_from(*input.default_value, id)) { return true; }
            for (const auto& value : input.constraints.allowed_values) {
                if (inherits_from(value, id)) { return true; }
            }
        }
        return false;
    };
    if (uses_scope(flow)) { return true; }
    for (const auto& node : flow.nodes) {
        if (const auto* group = std::get_if<GroupConfiguration>(&node.configuration)) {
            if (uses_scope(*group)) { return true; }
            if (group->loop) {
                for (const auto& item : group->loop->exports) {
                    if (item.initial && inherits_from(*item.initial, id)) { return true; }
                }
            }
        }
        if (std::ranges::any_of(node.display_styles, uses_output)) { return true; }
        for (const auto& binding : node.bindings) {
            for (const auto& source : binding.sources) {
                if (const auto* output = std::get_if<OutputReference>(&source); output && output->workflow == id) { return true; }
                if (const auto* input = std::get_if<ScopedInputReference>(&source); input && input->workflow == id) { return true; }
                if (const auto* selector = binding_selector(source); selector && uses_index(*selector)) { return true; }
                if (const auto* value = std::get_if<core::ConfigValue>(&source); value && inherits_from(*value, id)) { return true; }
            }
        }
    }
    return false;
}

} // namespace

QString ControlScene::workflow_removal_blocker(core::WorkflowId id) const
{
    const auto& solution = model_.draft();
    if (!find_workflow(solution, id)) { return tr("目标流程已不存在。"); }
    if (const auto& graph = solution.graph) {
        const auto uses = [id](const auto& edge) { return edge.source == id || edge.target == id; };
        if (std::ranges::find(graph->entries, id) != graph->entries.end()) { return tr("请先取消此流程的方案入口设置。"); }
        if (std::ranges::any_of(graph->links, uses)) { return tr("请先在方案入口与映射中解除流程控制连线。"); }
        if (std::ranges::any_of(graph->bindings, uses)) { return tr("请先解除此流程的跨流程端口映射。"); }
    }
    for (const auto& route : solution.camera_trigger_routes) {
        if (std::ranges::find(route.workflows, id) != route.workflows.end()) { return tr("请先解除相机硬触发与此流程的关联。"); }
    }
    for (const auto& event : solution.communication_events) {
        if (std::ranges::find(event.targets, id, &CommunicationEventTarget::workflow) != event.targets.end()) {
            return tr("通信接收事件“%1”仍以此流程为目标。").arg(QString::fromStdString(event.name));
        }
    }
    for (const auto& rule : solution.communication_signals) {
        const auto* signal = std::get_if<WorkflowStateSignal>(&rule.source);
        if (signal && signal->workflow == id) { return tr("通信发送事件“%1”仍订阅此流程状态。").arg(QString::fromStdString(rule.name)); }
    }
    for (const auto& variable : solution.variables) {
        if (inherits_from(variable.initial_value, id)) { return tr("全局变量“%1”仍引用此流程。").arg(QString::fromStdString(variable.name)); }
    }
    for (const auto& other : solution.workflows) {
        if (other.id != id && references_workflow(other, id)) {
            return tr("流程“%1”仍引用此流程的输入或模块结果。").arg(QString::fromStdString(other.name));
        }
    }
    return {};
}

bool ControlScene::remove_workflow(core::WorkflowId workflow)
{
    if (!editing_enabled_) { return false; }
    if (auto reason = workflow_removal_blocker(workflow); !reason.isEmpty()) { Q_EMIT edit_failed(reason); return false; }
    return edit_draft(tr("Delete workflow"), [workflow](workflow::Solution& draft) -> EditResult {
        if (!std::erase_if(draft.workflows, [workflow](const auto& flow) { return flow.id == workflow; })) {
            return edit_error(core::ErrorCode::UnknownTarget, "The workflow is absent from the draft.");
        }
        std::erase_if(draft.layouts, [workflow](const auto& layout) { return layout.workflow == workflow; });
        return std::monostate{};
    });
}

QPointF ControlScene::available_position(const Node& node, QPointF center)
{
    const auto& geometry = static_cast<const ControlNodeGeometry&>(nodeGeometry());
    const auto ports = control_ports(node, model_.tool_registry(), PortView::Canvas);
    const QFontMetrics metrics(geometry.port_font);
    int width = 0;
    for (const auto& port : ports) { width = std::max(width, metrics.horizontalAdvance(port.name)); }
    const bool labelled = ports.size() > 1 || (!ports.empty() && ports.front().id.has_value());
    const auto size = geometry.measured_size(int(ports.size()), labelled ? width : 0);
    // The node's scene bounds include the margin needed for wire handles.
    QRectF cell(QPointF{}, size);
    cell.moveCenter(center);
    const auto bounds = cell.adjusted(-20, -20, 20, 20);
    std::vector<QRectF> occupied;
    for (auto id : model_.allNodeIds()) {
        if (const auto* item = nodeGraphicsObject(id)) { occupied.push_back(item->sceneBoundingRect()); }
    }
    for (int radius = 0; ; ++radius) {
        // Prefer the same column, keeping new tools away from the toolbox drawer.
        for (int step = 0; step <= 2 * radius; ++step) {
            const int x = step % 2 ? (step + 1) / 2 : -step / 2;
            const int y = radius - std::abs(x);
            for (const int offset : {y, -y}) {
                const QPointF delta(x * bounds.width(), offset * bounds.height());
                const auto target = bounds.translated(delta);
                if (std::ranges::none_of(occupied, [&](const auto& box) { return box.intersects(target); })) {
                    return cell.topLeft() + delta;
                }
            }
        }
    }
}

bool ControlScene::add_tool(core::ToolTypeId type, QPointF position, ToolPlacement placement)
{
    std::optional<core::NodeId> added;
    const bool changed = edit_draft(tr("Add tool"), [&](workflow::Solution& draft) -> EditResult {
        const auto* tool = model_.registry_.find_descriptor(type);
        if (!tool) { return edit_error(core::ErrorCode::UnknownTool, "The selected tool is not installed."); }
        auto generated = core::IdFactory::generate<core::NodeId>();
        if (auto* failure = std::get_if<core::Diagnostic>(&generated)) { return std::move(*failure); }
        added = std::get<core::NodeId>(generated);
        workflow::Node node{*added, tool->display_name, workflow::ToolConfiguration{type, tool->config_version}, {}, {}};
        const auto initialized = ModuleEditorRegistry::initialize(draft, node, *tool);
        if (const auto* failure = std::get_if<core::Diagnostic>(&initialized)) { return *failure; }
        if (placement == ToolPlacement::FindSpace) { position = available_position(node, position); }
        return append_node(draft, model_, std::move(node), position, placement == ToolPlacement::AlignWithSource);
    });
    if (changed) { reveal_node(*added); }
    return changed;
}

bool ControlScene::add_group(std::string name, QPointF position, GroupKind kind, bool find_space)
{
    std::optional<core::NodeId> added;
    const bool changed = edit_draft(kind == GroupKind::Loop ? tr("Add Loop") : tr("Add Group"), [&](workflow::Solution& draft) -> EditResult {
        auto generated = core::IdFactory::generate<core::NodeId>();
        if (auto* failure = std::get_if<core::Diagnostic>(&generated)) { return std::move(*failure); }
        added = std::get<core::NodeId>(generated);
        auto schema = core::SchemaIdFactory::parse<core::SchemaId>("visionpro.group." + added->to_string());
        if (auto* failure = std::get_if<core::Diagnostic>(&schema)) { return std::move(*failure); }
        workflow::GroupConfiguration group{{std::get<core::SchemaId>(schema), 1, {}, {}, {}}, {}, {}, {}};
        std::vector<workflow::Binding> bindings;
        if (kind == GroupKind::Loop) {
            group.loop.emplace();
            const core::BindingPolicy policy{{core::BindingSourceKind::Constant, core::BindingSourceKind::PublicInput,
                core::BindingSourceKind::RunOutput, core::BindingSourceKind::GlobalRead}};
            for (const auto* key : {"start", "end"}) {
                const auto id = std::get<core::InputId>(core::SchemaIdFactory::parse<core::InputId>(key));
                group.interface.inputs.push_back({id, key, core::DataType::integer(), true, {}, {}, policy, {}});
                bindings.push_back({id, {core::ConfigValue::integer(0)}});
            }
            const auto index = std::get<core::InputId>(core::SchemaIdFactory::parse<core::InputId>("index"));
            group.interface.inputs.push_back({index, "Iteration index", core::DataType::integer(), false,
                core::ConfigValue::integer(0), {}, {}, {}});
        }
        Node node{*added, std::move(name), std::move(group), std::move(bindings), {}};
        if (find_space) { position = available_position(node, position); }
        return append_node(draft, model_, std::move(node), position);
    });
    if (changed) { reveal_node(*added); }
    return changed;
}

bool ControlScene::remove_selected_nodes()
{
    if (!editing_enabled_ || !model_.workflow_id()) { return false; }
    const auto selected = selected_nodes();
    if (selected.empty()) { return false; }
    const auto workflow = *model_.workflow_id();
    return edit_draft(tr("Delete nodes"), [&](workflow::Solution& draft) -> EditResult {
        auto& flow = *editable_workflow(draft, workflow);
        std::set<core::NodeId> removed(selected.begin(), selected.end());
        for (const auto& id : selected) {
            const auto* node = workflow::find_node(flow, id);
            if (!node || !std::holds_alternative<workflow::GroupConfiguration>(node->configuration)) { continue; }
            auto descendants = workflow::descendants(flow, id);
            if (auto* failure = std::get_if<core::Diagnostic>(&descendants)) { return std::move(*failure); }
            const auto& children = std::get<std::vector<core::NodeId>>(descendants);
            removed.insert(children.begin(), children.end());
        }
        // Other bindings remain addressable for diagnosis and repair if
        // their source was deleted. Undo can restore that exact source.
        return delete_subgraph(draft, flow, removed);
    });
}

bool ControlScene::set_nodes_enabled(std::span<const core::NodeId> nodes, bool enabled)
{
    const auto* flow = model_.active_workflow();
    if (!editing_enabled_ || !flow || nodes.empty()) { return false; }
    std::vector<std::size_t> changes;
    for (const auto& id : nodes) {
        const auto canvas = model_.canvas_id(id);
        if (!model_.visible(canvas)) { return false; }
        const auto index = model_.nodes_.at(canvas).source_index;
        if (flow->nodes[index].enabled != enabled) { changes.push_back(index); }
    }
    if (changes.empty()) { return false; }
    return edit_draft(enabled ? tr("启用模块") : tr("禁用模块"), [&](Solution& draft) -> EditResult {
        auto& edited = *editable_workflow(draft, flow->id);
        for (const auto index : changes) { edited.nodes[index].enabled = enabled; }
        return std::monostate{};
    });
}

bool ControlScene::copy_selected_nodes()
{
    try {
        auto selected = selected_nodes();
        const auto* flow = model_.active_workflow();
        if (!flow || selected.empty()) { return false; }
        // A diagnosed draft can contain an invalid Group. Reject it at copy
        // time, keeping the validated fragment for the first paste.
        auto fragment = clone_subgraph(*flow, selected, ExternalReferencePolicy::Preserve);
        if (auto* error = std::get_if<core::Diagnostic>(&fragment)) {
            clipboard_.reset();
            ++revision_;
            Q_EMIT clipboard_changed();
            Q_EMIT edit_failed(QString::fromStdString(error->message));
            return false;
        }
        Clipboard copied{*flow, model_.scope(), std::move(selected), {}, {}, std::get<SubgraphCopy>(std::move(fragment))};
        // Only the visible roots share coordinates. Descendants keep their Group-local placements.
        copied.top_left = model_.position(model_.canvas_id(copied.selection.front()));
        for (const auto& id : copied.selection) {
            const auto point = model_.position(model_.canvas_id(id));
            copied.top_left.rx() = std::min(copied.top_left.x(), point.x());
            copied.top_left.ry() = std::min(copied.top_left.y(), point.y());
        }
        copied.placements.reserve(copied.prepared->nodes.size());
        for (const auto& node : flow->nodes) {
            if (!copied.prepared->identities.nodes.contains(node.id)) { continue; }
            if (const auto* saved = find_placement(model_.draft(), flow->id, node.id)) {
                copied.placements.push_back(*saved);
            } else {
                const auto point = model_.position(model_.canvas_id(node.id));
                copied.placements.push_back({node.id, point.x(), point.y()});
            }
        }
        clipboard_ = std::move(copied);
        ++revision_;
        Q_EMIT clipboard_changed();
        return true;
    } catch (const std::exception& error) {
        Q_EMIT edit_failed(QString::fromUtf8(error.what()));
        return false;
    }
}

bool ControlScene::can_paste_nodes() const
{
    return editing_enabled_ && clipboard_ && clipboard_->source.id == model_.workflow_id()
        && clipboard_->scope == model_.scope();
}

bool ControlScene::paste_nodes(std::optional<QPointF> anchor)
{
    if (!editing_enabled_ || !clipboard_) { return false; }
    if (!can_paste_nodes()) {
        Q_EMIT edit_failed(tr("Paste into the workflow and Group where the nodes were copied."));
        return false;
    }
    std::vector<core::NodeId> roots;
    std::size_t omitted = 0;
    const bool changed = edit_draft(tr("Paste nodes"), [&](workflow::Solution& draft) -> EditResult {
        // Further pastes need new identities, including after undo.
        auto copied = clipboard_->prepared
            ? core::Result<SubgraphCopy>{std::move(*clipboard_->prepared)}
            : clone_subgraph(clipboard_->source, clipboard_->selection, ExternalReferencePolicy::Preserve);
        clipboard_->prepared.reset();
        if (auto* failure = std::get_if<core::Diagnostic>(&copied)) { return std::move(*failure); }
        auto& fragment = std::get<workflow::SubgraphCopy>(copied);
        auto& flow = *editable_workflow(draft, clipboard_->source.id);
        auto& placements = layout_for(draft, flow.id).nodes;
        const double offset = 28.0 * (static_cast<double>(clipboard_->paste_count) + 1.0);
        const QPointF delta = anchor ? *anchor - clipboard_->top_left : QPointF(offset, offset);
        for (const auto& position : clipboard_->placements) {
            const auto id = fragment.identities.nodes.find(position.node);
            if (id == fragment.identities.nodes.end()) { continue; }
            const bool root = std::ranges::find(clipboard_->selection, position.node) != clipboard_->selection.end();
            if (root) { roots.push_back(id->second); }
            auto clone = position;
            clone.node = id->second;
            // A source outside the clipboard may have been deleted since the copy.
            remove_display_sources(clone.display, [&](const workflow::IndexOutputReference& ref) {
                return ref.workflow == flow.id && !fragment.identities.nodes.contains(ref.node) && !workflow::find_node(flow, ref.node);
            });
            workflow::visit_display_references(clone, [&](workflow::IndexOutputReference& ref) {
                if (ref.workflow != flow.id) { return; }
                const auto mapped = fragment.identities.nodes.find(ref.node);
                if (mapped != fragment.identities.nodes.end()) { ref.node = mapped->second; }
            });
            if (root) { clone.x += delta.x(); clone.y += delta.y(); }
            placements.push_back(std::move(clone));
        }
        const auto first_copy = flow.nodes.size();
        flow.nodes.insert(flow.nodes.end(), std::make_move_iterator(fragment.nodes.begin()),
            std::make_move_iterator(fragment.nodes.end()));
        flow.control_links.insert(flow.control_links.end(), std::make_move_iterator(fragment.control_links.begin()),
            std::make_move_iterator(fragment.control_links.end()));
        flow.containment.insert(flow.containment.end(), fragment.containment.begin(), fragment.containment.end());
        for (std::size_t i = first_copy; i < flow.nodes.size(); ++i) {
            const auto& copy = flow.nodes[i];
            if (!is_image_source(&copy)) { continue; }
            const auto parent = std::ranges::find(flow.containment, copy.id, &Containment::child);
            auto* entries = &flow.entries;
            if (parent != flow.containment.end()) {
                const auto group = std::ranges::find(flow.nodes, parent->parent, &Node::id);
                if (group == flow.nodes.end()) { return edit_error(core::ErrorCode::InvalidContainment, "找不到图像源所属组。"); }
                entries = &std::get<GroupConfiguration>(group->configuration).entries;
            }
            if (std::ranges::find(*entries, copy.id) == entries->end()) { entries->push_back(copy.id); }
        }
        omitted = fragment.report.omitted_control_links.size();
        // Copying a branch alone also omits its parent's public mappings, even
        // when there are no outgoing control lines in the source scope.
        for (std::size_t i = first_copy; i < flow.nodes.size(); ++i) {
            if (!omitted && !is_integer_branch(&flow.nodes[i])) { continue; }
            auto updated = update_branch_outlets(flow.nodes[i], flow);
            if (auto* failure = std::get_if<core::Diagnostic>(&updated)) { return std::move(*failure); }
        }
        return std::monostate{};
    });
    if (!changed) { return false; }
    if (!anchor) { ++clipboard_->paste_count; }
    clearSelection();
    for (const auto& root : roots) {
        if (auto* item = nodeGraphicsObject(model_.canvas_id(root))) { item->setSelected(true); }
    }
    if (omitted) {
        Q_EMIT edit_notice(tr("Pasted the selected subgraph. %1 boundary control links stayed in the source.")
            .arg(omitted));
    }
    return true;
}

bool ControlScene::connect_control(ConnectionId connection)
{
    if (!editing_enabled_) { return false; }
    try {
        return report_edit(model_.connect_control(undoStack(), connection));
    } catch (const std::exception& error) {
        Q_EMIT edit_failed(QString::fromUtf8(error.what()));
    }
    return false;
}

bool ControlScene::remove_control(ConnectionId connection)
{
    if (!editing_enabled_) { return false; }
    try {
        return report_edit(model_.remove_control(undoStack(), connection));
    } catch (const std::exception& error) {
        Q_EMIT edit_failed(QString::fromUtf8(error.what()));
    }
    return false;
}

bool ControlScene::move_nodes(std::span<const CanvasMove> moves)
{
    if (!editing_enabled_ || layout_locked_) { return false; }
    try {
        return model_.move_nodes(undoStack(), moves);
    } catch (const std::exception& error) {
        Q_EMIT edit_failed(QString::fromUtf8(error.what()));
        return false;
    }
}

bool ControlScene::arrange_scope()
{
    if (!editing_enabled_ || layout_locked_ || !model_.active_workflow()) { return false; }
    // Place a node only after every visible predecessor.
    std::map<NodeId, int> incoming;
    std::map<NodeId, std::vector<NodeId>> next;
    for (auto id : model_.allNodeIds()) { incoming.emplace(id, 0); }
    for (const auto& edge : model_.active_workflow()->control_links) {
        const auto source = model_.canvas_id(edge.source);
        const auto target = model_.canvas_id(edge.target);
        if (incoming.contains(source) && incoming.contains(target)) {
            next[source].push_back(target);
            ++incoming[target];
        }
    }
    std::vector<NodeId> row;
    for (const auto& [node, count] : incoming) { if (count == 0) { row.push_back(node); } }
    std::vector<CanvasMove> moves;
    const ControlNodeGeometry vertical(model_, Qt::Vertical);
    qreal top = 0;
    while (!row.empty()) {
        std::ranges::sort(row);
        qreal left = 0;
        int height = 0;
        std::vector<NodeId> following;
        for (auto node : row) {
            const auto size = vertical.measured_size(node);
            moves.push_back({node, {left, top}});
            left += size.width() + 48;
            height = std::max(height, size.height());
            for (auto target : next[node]) {
                if (--incoming[target] == 0) { following.push_back(target); }
            }
        }
        top += height + 72;
        row.swap(following);
    }
    if (moves.size() != incoming.size()) {
        Q_EMIT edit_notice(tr("当前层级含循环控制连接，无法按执行先后整理。"));
        return false;
    }
    return model_.move_nodes(undoStack(), moves, [this, workflow = model_.workflow_id(), scope = model_.scope()] {
        if (workflow == model_.workflow_id() && scope == model_.scope()) { setOrientation(model_.layout_orientation()); }
    });
}

std::optional<ConnectionId> ControlScene::selected_control() const
{
    const auto selected = selectedItems();
    if (selected.size() == 1) {
        if (const auto* link = qgraphicsitem_cast<ConnectionGraphicsObject*>(selected.front())) {
            return link->connectionId();
        }
    }
    return std::nullopt;
}

void ControlScene::onModelReset()
{
    ++revision_;
    finished_runs_.clear();
    const bool had_selection = !selectedItems().isEmpty();
    const auto selected = selected_nodes();
    drag_origins_.clear();
    wiring_target_ = InvalidNodeId;
    resetDraftConnection();
    {
        const QSignalBlocker block(this);
        // QtNodes replaces its geometry when the port orientation changes.
        setNodeGeometry(std::make_unique<ControlNodeGeometry>(model_, orientation()));
        BasicGraphicsScene::onModelReset();
        for (const auto& id : selected) {
            if (auto* item = nodeGraphicsObject(model_.canvas_id(id))) { item->setSelected(true); }
        }
    }
    if (had_selection) { Q_EMIT selectionChanged(); }
}

void ControlScene::cancel_gesture()
{
    context_press_.reset();
    set_wiring_target(InvalidNodeId);
    resetDraftConnection();
    for (const auto& move : drag_origins_) {
        if (auto* item = nodeGraphicsObject(move.node)) {
            item->setPos(model_.nodeData(move.node, NodeRole::Position).toPointF());
        }
    }
    drag_origins_.clear();
}

void ControlScene::focusOutEvent(QFocusEvent* event)
{
    cancel_gesture();
    BasicGraphicsScene::focusOutEvent(event);
}

void ControlScene::request_context(QPointF position, QPoint screen)
{
    // The item list is in stacking order. A node's bounding box also includes
    // transparent space for its ports, which is not part of the card.
    for (auto* item : items(position)) {
        if (auto* node = qgraphicsitem_cast<NodeGraphicsObject*>(item)) {
            const auto id = node->nodeId();
            const auto local = node->mapFromScene(position);
            for (const auto side : {PortType::In, PortType::Out}) {
                if (nodeGeometry().checkPortHit(id, side, local) != InvalidPortIndex) { return; }
            }
            const QRectF body(QPointF{}, nodeGeometry().size(id));
            const auto type = model_.nodeData(id, NodeRole::Type).toString();
            if (!ControlNodePainter::body_path(body, type).contains(local)) { continue; }
            if (!node->isSelected()) {
                clearSelection();
                node->setSelected(true);
            }
            Q_EMIT canvas_context_requested(position, screen, id, std::nullopt);
            return;
        }
        if (const auto* link = qgraphicsitem_cast<ConnectionGraphicsObject*>(item)) {
            if (!link->connectionState().requiresPort()) {
                Q_EMIT canvas_context_requested(position, screen, InvalidNodeId, link->connectionId());
            }
            return;
        }
    }
    Q_EMIT canvas_context_requested(position, screen, InvalidNodeId, std::nullopt);
}

void ControlScene::contextMenuEvent(QGraphicsSceneContextMenuEvent* event)
{
    // Native mouse context events can arrive on press or release. Only the
    // right-button sequence below dispatches mouse requests.
    event->accept();
    if (event->reason() != QGraphicsSceneContextMenuEvent::Mouse && !mouseGrabberItem()) {
        request_context(event->scenePos(), event->screenPos());
    }
}

void ControlScene::mousePressEvent(QGraphicsSceneMouseEvent* event)
{
    context_press_.reset();
    if (event->button() != Qt::RightButton) {
        if (event->button() == Qt::LeftButton) { wire_cancelled_ = false; }
        BasicGraphicsScene::mousePressEvent(event);
        return;
    }
    // QtNodes starts a wire in NodeGraphicsObject::mousePressEvent without
    // checking the button. Never forward a right press to the item.
    event->accept();
    if (const auto* link = qgraphicsitem_cast<ConnectionGraphicsObject*>(mouseGrabberItem());
        link && link->connectionState().requiresPort()) {
        cancel_gesture();
        wire_cancelled_ = event->buttons().testFlag(Qt::LeftButton);
    } else if (!mouseGrabberItem() && event->buttons() == Qt::RightButton) {
        context_press_ = ContextPress{event->scenePos(), event->screenPos(), revision()};
    }
}

void ControlScene::mouseDoubleClickEvent(QGraphicsSceneMouseEvent* event)
{
    if (event->button() == Qt::RightButton) { mousePressEvent(event); }
    else { BasicGraphicsScene::mouseDoubleClickEvent(event); }
}

void ControlScene::mouseMoveEvent(QGraphicsSceneMouseEvent* event)
{
    if (auto* link = qgraphicsitem_cast<ConnectionGraphicsObject*>(mouseGrabberItem())) {
        // Qt 6 puts the viewport widget on the event. QtNodes 3.0.16's
        // connection handlers cast it to QGraphicsView, so handle the gesture here.
        const auto port = link->connectionState().requiredPort();
        if (port != PortType::None) {
            if (!editing_enabled_) {
                resetDraftConnection();
                event->accept();
                return;
            }
            NodeId target = InvalidNodeId;
            for (auto* item : items(event->scenePos(), Qt::IntersectsItemBoundingRect)) {
                if (auto* node = qgraphicsitem_cast<NodeGraphicsObject*>(item)) { target = node->nodeId(); break; }
            }
            set_wiring_target(target);
            const auto previous_bounds = link->sceneBoundingRect();
            link->setEndPoint(port, link->mapFromScene(event->scenePos()));
            link->move();
            update(previous_bounds);
        }
        event->accept();
        return;
    }
    auto* grabbed = qgraphicsitem_cast<NodeGraphicsObject*>(mouseGrabberItem());
    if (!grabbed || !event->buttons().testFlag(Qt::LeftButton)) {
        BasicGraphicsScene::mouseMoveEvent(event);
        return;
    }
    if (!editing_enabled_ || layout_locked_) {
        event->accept();
        return;
    }

    if (drag_origins_.empty()) {
        if (!grabbed->isSelected()) {
            if (!event->modifiers().testFlag(Qt::ControlModifier)) { clearSelection(); }
            grabbed->setSelected(true);
        }
        for (auto* item : selectedItems()) {
            if (const auto* node = qgraphicsitem_cast<NodeGraphicsObject*>(item)) {
                drag_origins_.push_back({node->nodeId(), node->pos()});
            }
        }
    }
    // Preview only. A completed gesture creates a single layout command.
    const auto delta = event->scenePos() - event->buttonDownScenePos(Qt::LeftButton);
    for (const auto& [node, origin] : drag_origins_) {
        nodeGraphicsObject(node)->setPos(origin + delta);
    }
    event->accept();
}

void ControlScene::finish_connection(const ConnectionId& draft, const QPointF& scene_point)
{
    const auto required = draft.inNodeId == InvalidNodeId ? PortType::In : PortType::Out;
    for (auto* item : items(scene_point, Qt::IntersectsItemBoundingRect)) {
        if (auto* node = qgraphicsitem_cast<NodeGraphicsObject*>(item)) {
            const auto port = nodeGeometry().checkPortHit(node->nodeId(), required, node->mapFromScene(scene_point));
            if (port != InvalidPortIndex) {
                connect_control(makeCompleteConnectionId(draft, node->nodeId(), port));
                return;
            }
        }
    }
}

void ControlScene::mouseReleaseEvent(QGraphicsSceneMouseEvent* event)
{
    if (wire_cancelled_ && event->button() == Qt::LeftButton) {
        wire_cancelled_ = false;
        event->accept();
        return;
    }
    if (auto* link = qgraphicsitem_cast<ConnectionGraphicsObject*>(mouseGrabberItem())) {
        const auto connection = link->connectionId();
        const bool draft = link->connectionState().requiredPort() != PortType::None;
        if (draft && event->buttons() == Qt::NoButton) {
            // The domain command owns the stable ID of the completed connection.
            set_wiring_target(InvalidNodeId);
            resetDraftConnection();
            if (event->button() == Qt::LeftButton) { finish_connection(connection, event->scenePos()); }
        } else if (!draft && event->buttons() == Qt::NoButton) {
            link->ungrabMouse();
        }
        event->accept();
        return;
    }
    if (event->button() == Qt::RightButton) {
        event->accept();
        const auto press = std::exchange(context_press_, std::nullopt);
        if (event->buttons() != Qt::NoButton) { return; }
        if (auto* grabbed = mouseGrabberItem()) {
            // A left drag can finish while the right button is still down.
            grabbed->ungrabMouse();
        } else if (press && press->revision == revision()) {
            request_context(press->position, press->screen);
        }
        return;
    }
    if (event->button() == Qt::LeftButton) {
        if (!drag_origins_.empty()) {
            auto moves = std::move(drag_origins_);
            drag_origins_.clear();
            const auto delta = event->scenePos() - event->buttonDownScenePos(Qt::LeftButton);
            for (auto& [node, origin] : moves) {
                nodeGraphicsObject(node)->setPos(origin);
                origin += delta;
            }
            move_nodes(moves);
        }
    }
    BasicGraphicsScene::mouseReleaseEvent(event);
}

} // namespace visionpro::ui
