#include "runtime_layout.hpp"
#include "preview_image.hpp"
#include "image_source_fields.hpp"
#include "image_view.hpp"
#include "run_panel.hpp"

#include <QJsonArray>
#include <QJsonDocument>
#include <QRegularExpression>

#include <algorithm>

namespace visionpro::ui::runtime {
using namespace core;
using namespace workflow;

const QStringList& names()
{
    static const QStringList list{QObject::tr("图像"), QObject::tr("文本"), QObject::tr("数值"),
        QObject::tr("模块判定"), QObject::tr("运行控制"), QObject::tr("执行状态"), QObject::tr("整件判定")};
    return list;
}

QJsonObject Channel::key() const
{
    QJsonObject out;
    if (flow) { out.insert("workflow", QString::fromStdString(flow->to_string())); }
    if (node) { out.insert("node", QString::fromStdString(node->to_string())); }
    if (port) { out.insert("output", QString::fromUtf8(port->text())); }
    return out;
}

namespace {
// Only a declared business result has a binary meaning. A status or count of 1 does not.
bool judgement_output(const Workflow& flow, std::optional<NodeId> node, OutputId port)
{
    if (node) { return is_condition_detection(find_node(flow, *node)) && port.text() == "result_int"; }
    const auto it = std::ranges::find(flow.outputs, port, &OutputMapping::output);
    if (it == flow.outputs.end() || !it->source.selector.empty() || it->source.workflow != flow.id) { return false; }
    if (const auto* field = std::get_if<SystemField>(&it->source.output)) { return *field == SystemField::Judgement; }
    return judgement_output(flow, it->source.node, std::get<OutputId>(it->source.output));
}

QString unit_for(const OutputDescriptor& port)
{
    switch (port.semantics.unit) {
    case MeasurementUnit::Pixel: return QStringLiteral("px");
    case MeasurementUnit::Millimetre: return QStringLiteral("mm");
    case MeasurementUnit::Second: return QStringLiteral("s");
    case MeasurementUnit::Degree: return QStringLiteral("°");
    case MeasurementUnit::Radian: return QStringLiteral("rad");
    default: return {};
    }
}
} // namespace

Channels runtime_channels(const Solution& solution, const ToolRegistry& tools)
{
    Channels channels{{Kind::Control, QObject::tr("整个方案"), {}, {}, {}, QObject::tr("整方案")}};
    for (const auto& flow : solution.workflows) {
        const auto name = QString::fromStdString(flow.name);
        channels.push_back({Kind::Control, name, flow.id, {}, {}, QObject::tr("流程 · %1").arg(name)});
        const auto append = [&](const QString& prefix, const Node* node, const auto& outputs) {
            const auto id = node ? std::optional{node->id} : std::nullopt;
            for (const auto& port : outputs) {
                auto caption = QString::fromStdString(port.display_name);
                const auto title = prefix + QStringLiteral(" / ") + caption + QStringLiteral(" · ") + QString::fromUtf8(port.id.text());
                const auto kind = port.type.kind();
                if (is_preview_channel(port.type)) {
                    if (is_image_source(node) && port.id.text() == "image") { caption = QObject::tr("输入原图"); }
                    channels.push_back({Kind::Image, title, flow.id, id, port.id, caption});
                    continue;
                }
                channels.push_back({Kind::Text, title, flow.id, id, port.id, caption});
                if (kind == TypeKind::Int64 || kind == TypeKind::Float64) {
                    auto unit = unit_for(port);
                    // Existing tools also declare compound units in the display name.
                    static const QRegularExpression suffix(QStringLiteral(R"(\s*[（(](ms|s|px²|px|mm|°|rad|个)[）)]$)"));
                    const auto match = suffix.match(caption);
                    if (match.hasMatch()) {
                        unit = match.captured(1);
                        caption.truncate(match.capturedStart());
                    }
                    if (is_blob_analysis(node) && (port.id.text() == "count" || port.id.text() == "eligible_count"
                        || port.id.text() == "candidate_count")) { unit = QObject::tr("个"); }
                    channels.push_back({Kind::Number, title, flow.id, id, port.id, caption, unit});
                }
                if (judgement_output(flow, id, port.id)) {
                    if (node) { caption = QObject::tr("%1 · 条件判定").arg(QString::fromStdString(node->name)); }
                    else if (caption != QObject::tr("整件判定")) { caption = QObject::tr("整件判定 · %1").arg(caption); }
                    channels.push_back({node ? Kind::Judgement : Kind::Product, title, flow.id, id, port.id, caption});
                }
            }
        };
        append(name, nullptr, flow.interface.outputs);
        for (const auto& node : flow.nodes) {
            const auto module = QString::fromStdString(node.name);
            const auto label = name + QStringLiteral(" / ") + module;
            channels.push_back({Kind::Execution, label + QObject::tr(" / 执行状态"), flow.id, node.id, {},
                module + QObject::tr(" · 执行状态")});
            channels.push_back({Kind::Judgement, label + QObject::tr(" / 检测判定"), flow.id, node.id, {},
                module + QObject::tr(" · 判定")});
            if (const auto* group = std::get_if<GroupConfiguration>(&node.configuration)) {
                append(label, &node, group->interface.outputs);
            } else if (const auto* tool = tools.find_descriptor(std::get<ToolConfiguration>(node.configuration).type)) {
                if (tool->specialize) { append(label, &node, specialize_tool(*tool, node).outputs); }
                else { append(label, &node, tool->outputs); }
            }
        }
    }
    return channels;
}

QString Item::caption() const
{
    const bool automatic = title.trimmed().isEmpty() || title == names().at(static_cast<int>(kind))
        || (kind == Kind::Judgement && title == QStringLiteral("OK / NG"));
    return automatic && channel ? channel->caption : title;
}

bool Layout::needs_repair() const
{
    return std::ranges::any_of(items, [](const Item& item) { return item.unresolved.has_value(); });
}

int Layout::missing_sources() const
{
    return static_cast<int>(std::ranges::count_if(items, &Item::needs_source));
}

bool Layout::free(int page, const QRect& rect, int except) const
{
    if (!rect.isValid() || !QRect(0, 0, grid_size, page ? grid_size : 1).contains(rect)) { return false; }
    for (std::size_t i = 0; i < items.size(); ++i) {
        const auto& item = items[i];
        if (static_cast<int>(i) != except && page == item.page && item.rect.intersects(rect)) { return false; }
    }
    return true;
}

QByteArray Layout::encode() const
{
    QJsonArray array;
    for (const auto& item : items) {
        const auto& r = item.rect;
        QJsonObject obj{{"kind", static_cast<int>(item.kind)}, {"title", item.title}, {"page", item.page},
            {"x", r.x()}, {"y", r.y()}, {"width", r.width()}, {"height", r.height()}, {"commands", item.commands}};
        if (item.channel) { obj.insert("source", item.channel->key()); }
        else if (item.unresolved) { obj.insert("source", *item.unresolved); }
        array.append(obj);
    }
    return QJsonDocument(QJsonObject{{"version", 1}, {"pages", pages}, {"items", array}}).toJson(QJsonDocument::Compact);
}

std::optional<Layout> decode_layout(const QByteArray& bytes, const Channels& channels)
{
    if (bytes.isEmpty()) { return Layout{}; }
    const auto root = QJsonDocument::fromJson(bytes).object();
    if (root.size() != 3 || root["version"].toInt() != 1 || !root["items"].isArray()) { return {}; }
    Layout layout;
    layout.pages = root["pages"].toInt();
    if (layout.pages < 1 || layout.pages > max_pages) { return {}; }
    for (const auto entry : root["items"].toArray()) {
        const auto obj = entry.toObject();
        const auto kind = obj["kind"].toInt(-1);
        const int page = obj["page"].toInt(-1), commands = obj["commands"].toInt(-1);
        const int x = obj["x"].toInt(-1), y = obj["y"].toInt(-1);
        const int w = obj["width"].toInt(), h = obj["height"].toInt();
        if (obj.size() != (obj.contains("source") ? 9 : 8) || !obj["title"].isString() || kind < 0 || kind >= names().size()
            || page < 0 || page > layout.pages || commands < 0 || commands > 2 || x < 0 || y < 0 || x >= grid_size
            || y >= grid_size || w < 1 || h < 1 || w > grid_size || h > grid_size || !layout.free(page, {x,y,w,h})) { return {}; }
        Item item{static_cast<Kind>(kind), obj["title"].toString(), page, {x,y,w,h}, {}, commands};
        if (obj.contains("source")) {
            const auto match = std::ranges::find_if(channels, [&](const Channel& channel) {
                return channel.kind == item.kind && obj["source"].isObject() && obj["source"].toObject() == channel.key();
            });
            if (!obj["source"].isObject()) { return {}; }
            if (match == channels.end()) { item.unresolved = obj["source"].toObject(); }
            else { item.channel = *match; }
        } else if (item.kind == Kind::Control) { return {}; }
        layout.items.push_back(std::move(item));
    }
    return layout;
}

QString count_detail(const Node& node, const RunNodeProgress& call, const NodeResult& result)
{
    if (!is_blob_analysis(&node) || !source_flag(node, "judge_count_enabled")) { return {}; }
    const auto limit = [&](std::string_view name) -> std::optional<std::int64_t> {
        const BindingTarget key{source_key<ParameterId>(name)};
        const auto trace = std::ranges::find(call.bindings, key, &RunBindingTrace::target);
        if (trace != call.bindings.end()) {
            if (const auto* value = std::get_if<std::int64_t>(&trace->numeric_value)) { return *value; }
        }
        const auto* fixed = source_value(node, name);
        return fixed && fixed->as_int64() ? std::optional{*fixed->as_int64()} : std::nullopt;
    };
    const auto min = limit("judge_count_min"), max = limit("judge_count_max");
    const bool eligible = source_enum(node, "judge_count_source", "Eligible") == "Eligible";
    const auto* slot = result.output(source_key<OutputId>(eligible ? "eligible_count" : "count"));
    const auto* count = slot ? std::get_if<DataValue>(&slot->content) : nullptr;
    if (!min || !max || !count || !count->as_int64()) { return {}; }
    const auto range = *min == *max ? QString::number(*min) : QObject::tr("%1–%2").arg(*min).arg(*max);
    return QObject::tr("%1 %2 个，要求 %3 个").arg(eligible ? QObject::tr("筛选通过") : QObject::tr("实际输出"))
        .arg(*count->as_int64()).arg(range);
}
Visual read_visual(const Channel& source, const RunHandle& run)
{
    const auto info = run.inspect();
    const auto* progress = std::get_if<RunProgress>(&info);
    if (!progress) { return {QObject::tr("运行记录不可用")}; }
    const auto* flow = find_workflow(run.request().snapshot().solution(), run.identity().workflow);
    if (!flow || source.flow != flow->id) { return {QObject::tr("来源与运行快照不符")}; }
    const auto missing = [] { return Visual{QObject::tr("本轮无值")}; };
    const auto show = [&](const OutputSlot* output) -> Visual {
        const auto* value = output ? std::get_if<DataValue>(&output->content) : nullptr;
        if (!value) { return missing(); }
        if (source.kind == Kind::Judgement || source.kind == Kind::Product) {
            if (output->module_completion || !judgement_output(*flow, source.node, output->id)) {
                return {QObject::tr("判定来源无效")};
            }
            if (const auto* member = value->as_enum()) {
                if (member->text() == "OK" || member->text() == "NG") { return {QString::fromUtf8(member->text())}; }
                return {QObject::tr("未判定")};
            }
            const auto* n = value->as_int64();
            if (!n || (*n != 0 && *n != 1)) { return {QObject::tr("判定值应为 0 或 1")}; }
            return {*n == 1 ? QStringLiteral("OK") : QStringLiteral("NG")};
        }
        if (source.kind == Kind::Image) {
            const auto* pixels = preview_pixels(*value);
            if (!pixels) { return missing(); }
            auto display = to_display_image(*pixels);
            if (auto* failure = std::get_if<Diagnostic>(&display)) { return {QString::fromStdString(failure->message)}; }
            return {{}, std::get<QImage>(std::move(display))};
        }
        const auto text = shared_value_text(*value);
        return {source.unit.isEmpty() ? text : text + u' ' + source.unit};
    };
    if (!source.node) {
        if (progress->status != ExecutionStatus::Succeeded) { return {execution_status_text(progress->status)}; }
        const auto published = run.public_result();
        const auto* values = std::get_if<WorkflowPublicResult>(&published);
        if (!values || !source.port) { return missing(); }
        const auto found = std::ranges::find(values->outputs, *source.port, &OutputSlot::id);
        if (found == values->outputs.end()) { return missing(); }
        auto visual = show(&*found);
        const auto origin = std::ranges::find(values->exports, *source.port, &RunExportTrace::output);
        if (origin != values->exports.end()) { visual.invocation = origin->producer.invocation; }
        return visual;
    }
    const RunNodeProgress* call{};
    for (const auto& candidate : progress->nodes) {
        if (candidate.node != *source.node) { continue; }
        if (call && call->invocation && candidate.invocation) { return {QObject::tr("多次调用，请绑定公开输出")}; }
        if (!call || candidate.invocation) { call = &candidate; }
    }
    if (!call) { return {QObject::tr("本轮未执行")}; }
    if (call->status == ExecutionStatus::TimedOut && call->invocation) {
        const auto lookup = run.lookup(*call->invocation);
        const auto* record = std::get_if<std::optional<NodeResult>>(&lookup);
        if (record && *record && (*record)->software_trigger_timed_out()) {
            const auto reason = run_diagnostic_hint((*record)->data().diagnostics.front());
            const auto text = source.kind == Kind::Judgement && !source.port ? QStringLiteral("NG")
                : source.kind == Kind::Execution ? execution_status_text(call->status) : QStringLiteral("—");
            return {text, {}, reason, call->invocation};
        }
    }
    if (source.kind == Kind::Execution) { return {execution_status_text(call->status), {}, {}, call->invocation}; }
    if (progress->status != ExecutionStatus::Succeeded || call->status != ExecutionStatus::Succeeded) {
        return {QObject::tr("—"), {}, call->status != ExecutionStatus::Succeeded ? node_execution_text(*call)
            : QObject::tr("流程%1").arg(execution_status_text(progress->status)), call->invocation};
    }
    if (!call->invocation) { return missing(); }
    const auto lookup = run.lookup(*call->invocation);
    const auto* value = std::get_if<std::optional<NodeResult>>(&lookup);
    if (!value || !*value) { return missing(); }
    const auto& result = **value;
    Visual visual;
    if (source.port) { visual = show(result.output(*source.port)); }
    else {
        switch (result.data().judgement) {
        case Judgement::OK: visual.text = QStringLiteral("OK"); break;
        case Judgement::NG: visual.text = QStringLiteral("NG"); break;
        default: visual.text = QObject::tr("未判定"); break;
        }
        if (const auto* node = find_node(*flow, *source.node)) { visual.detail = count_detail(*node, *call, result); }
    }
    visual.invocation = call->invocation;
    return visual;
}

} // namespace visionpro::ui::runtime
