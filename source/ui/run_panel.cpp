#include "run_panel.hpp"
#include <visionpro/workflow/workflow_session.hpp>
#include "preview_image.hpp"
#include "runtime_layout.hpp"
#include "binary_editor.hpp"
#include "coordinate_text.hpp"
#include "image_source_fields.hpp"
#include "formatting_text.hpp"
#include "integer_branch.hpp"
#include "toolbox_catalog.hpp"

#include <QComboBox>
#include <QFileInfo>
#include <QHeaderView>
#include <QHBoxLayout>
#include <QLabel>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QScrollBar>
#include <QSignalBlocker>
#include <QSplitter>
#include <QStringList>
#include <QTreeWidget>
#include <QVBoxLayout>

#include <algorithm>
#include <array>
#include <iterator>
#include <map>
#include <set>

namespace visionpro::ui {
namespace {
using namespace core;
using namespace workflow;

QString text(std::string_view value)
{
    return QString::fromUtf8(value.data(), static_cast<qsizetype>(value.size()));
}

QString id_text(const UuidIdentity auto& id) { return text(id.to_string()); }
QString id_text(const SchemaIdentity auto& id) { return text(id.text()); }
QString id_text(const RuntimeIdentity auto& id) { return QString::number(id.value()); }

template<class T>
QString id_text(const std::optional<T>& id) { return id ? id_text(*id) : QStringLiteral("—"); }

template<class Enum, std::size_t N>
QString enum_text(Enum value, const std::array<const char*, N>& names)
{
    const auto i = static_cast<std::size_t>(value);
    return i < names.size() ? QString::fromUtf8(names[i]) : QStringLiteral("未知");
}

QString input_origin_text(InputOrigin origin)
{
    return enum_text(origin, std::array{"显式输入", "默认值"});
}

QString run_identity_text(const RunIdentity& run)
{
    return QStringLiteral("流程第 %1 轮 · 快照 %2 · 会话 %3 · 流程 %4")
        .arg(id_text(run.run), id_text(run.snapshot.snapshot), id_text(run.snapshot.session), id_text(run.workflow));
}

QString invocation_text(const InvocationKey& call)
{
    return QStringLiteral("节点 %1 · 作用域 %2 · 调用 %3")
        .arg(id_text(call.node), id_text(call.scope), id_text(call.invocation));
}

QString resource_text(const ResourceReference& resource)
{
    const auto kind = enum_text(resource.kind, std::array{
        "图像", "掩膜", "模板", "标定", "设备", "目录序列", "输出路径", "二进制"});
    return QStringLiteral("%1 %2 · 修订 %3")
        .arg(kind, id_text(resource.id), resource.revision ? QString::number(*resource.revision) : QStringLiteral("—"));
}

QString coordinate_text(const CoordinateSystemId& id, MeasurementUnit unit)
{
    return QStringLiteral("%1 (%2)").arg(id_text(id), unit_symbol(unit));
}

QString selector_text(const Selector& selector)
{
    QString result;
    for (const auto& step : selector) {
        if (const auto* field = std::get_if<FieldSelection>(&step)) { result += QStringLiteral(".") + id_text(field->field); }
        else if (const auto* item = std::get_if<ElementSelection>(&step)) { result += QStringLiteral("[%1]").arg(item->index); }
        else { result += QStringLiteral("[索引来源]"); }
    }
    return result;
}

template<class... Visitors>
struct Overload : Visitors... { using Visitors::operator()...; };

QString referenced_port(const OutputReference& reference)
{
    return std::visit(Overload{
        [](const OutputId& output) { return id_text(output); },
        [](SystemField field) { return enum_text(field, std::array{"ExecutionStatus", "Judgement", "Diagnostics", "Elapsed"}); }
    }, reference.output) + selector_text(reference.selector);
}

QString source_text(const SourceTrace& source)
{
    const auto origin = std::visit(Overload{
        [](ConstantTrace value) { return value.defaulted ? QStringLiteral("常量（默认值）") : QStringLiteral("常量"); },
        [](const ResultTrace& trace) {
            const auto& ref = trace.reference;
            return QStringLiteral("结果 %1 · 节点 %2 · 作用域 %3 · 调用 %4 · 尝试 %5\n    %6")
                .arg(referenced_port(ref), id_text(ref.node), id_text(trace.scope),
                    id_text(trace.invocation), id_text(trace.attempt), run_identity_text(trace.run));
        },
        [](const PublicInputTrace& trace) {
            return QStringLiteral("公开输入 %1%2 (%3) · 作用域 %4 · 工具组 %5\n    %6")
                .arg(id_text(trace.reference.input), selector_text(trace.reference.selector),
                    input_origin_text(trace.origin), id_text(trace.scope), id_text(trace.reference.group), run_identity_text(trace.run));
        },
        [](const IndependentInputTrace& trace) {
            return QStringLiteral("独立输入 %1 (%2)\n    %3")
                .arg(id_text(trace.input), input_origin_text(trace.origin), run_identity_text(trace.run));
        },
        [](const GlobalReadTrace& trace) {
            const auto update = std::visit(Overload{
                [](const SessionInvocationKey& call) {
                    return QStringLiteral("会话 %1 · 流程第 %2 轮 · %3")
                        .arg(id_text(call.session), id_text(call.key.workflow_run), invocation_text(call.key));
                },
                [](const ExternalUpdateOrigin& external) {
                    return QStringLiteral("会话 %1 · 外部来源 %2").arg(id_text(external.session), id_text(external.source));
                }
            }, trace.update_origin);
            return QStringLiteral("全局变量 %1%2 · 修订 %3\n    %4")
                .arg(id_text(trace.variable), selector_text(trace.selector)).arg(trace.revision).arg(update);
        },
        [](const ResourceReference& ref) { return resource_text(ref); }
    }, source.origin);
    const auto accepted = source.accepted_absence
        ? QStringLiteral(" · 允许缺失 · %1").arg(enum_text(*source.accepted_absence,
            std::array{"未选中", "已禁用", "模块未提供输出", "未满足条件"})) : QString{};
    const auto role = source.selector_step ? QStringLiteral(" · 选择器第 %1 步索引 = %2").arg(*source.selector_step + 1)
        .arg(source.index_value ? QString::number(*source.index_value) : QStringLiteral("不可用")) : QString{};
    return QStringLiteral("  [%1]%2 %3%4").arg(source.source_index).arg(role, origin, accepted);
}

QString diagnostic_text(const Diagnostic& item)
{
    QStringList location;
    if (item.location.node) { location.append(QStringLiteral("node %1").arg(id_text(item.location.node))); }
    if (item.location.input) { location.append(QStringLiteral("input %1").arg(id_text(item.location.input))); }
    if (item.location.parameter) { location.append(QStringLiteral("parameter %1").arg(id_text(item.location.parameter))); }
    if (item.location.output) { location.append(QStringLiteral("output %1").arg(id_text(item.location.output))); }
    if (item.location.resource) { location.append(QStringLiteral("resource %1").arg(id_text(item.location.resource))); }
    if (item.software_trigger_timeout) { location.append(run_diagnostic_hint(item)); }
    if (const auto& raw = item.external) {
        location.append(QStringLiteral("%1 · %2 · %3 · code %4 (%5)").arg(id_text(raw->provider), text(raw->operation),
            raw->provider_domain ? id_text(*raw->provider_domain) : enum_text(raw->domain, std::array{"Unknown", "Call", "Algorithm",
                "Output", "Resource", "Judgement"})).arg(raw->raw_code).arg(raw->mapping == ExternalCodeMapping::Mapped
                    ? QStringLiteral("mapped") : QStringLiteral("unmapped")));
    }
    if (const auto& operation = item.operation_key) {
        location.append(QStringLiteral("操作 · 会话 %1 · 流程第 %2 轮 · %3")
            .arg(id_text(operation->session), id_text(operation->key.workflow_run), invocation_text(operation->key)));
    }
    const auto where = location.isEmpty() ? QString{} : QStringLiteral("\n  %1").arg(location.join(QStringLiteral(" · ")));
    return QStringLiteral("%1 [%2] %3%4")
        .arg(enum_text(item.severity, std::array{"Info", "Warning", "Error"}), text(error_code_name(item.code)), text(item.message), where);
}

QString number(double value) { return QString::number(value, 'g', 17); }

QString xy(double x, double y)
{
    return QStringLiteral("(%1, %2)").arg(number(x), number(y));
}

QString circle_text(double x, double y, double radius)
{
    return QStringLiteral("圆心 %1 · 半径 %2").arg(xy(x, y), number(radius));
}

QString mask_rule(const MaskValueRule& rule)
{
    return rule.mode == MaskValueMode::NonZero ? QStringLiteral("非零有效")
        : QStringLiteral("有效值 ≥ %1").arg(number(rule.threshold));
}

QString shape_text(const RegionShape& shape)
{
    return std::visit(Overload{
        [](FullImageRegion) { return QStringLiteral("全图"); },
        [](EmptyRegionShape) { return QStringLiteral("空区域"); },
        [](const AxisAlignedRect& rect) {
            return QStringLiteral("矩形 %1 · %2 × %3").arg(xy(rect.x, rect.y), number(rect.width), number(rect.height));
        },
        [](const RotatedRect& rect) {
            return QStringLiteral("旋转矩形 中心 %1 · %2 × %3 · %4 rad")
                .arg(xy(rect.center_x, rect.center_y), number(rect.width), number(rect.height), number(rect.angle_radians));
        },
        [](const CircleRegion& circle) { return circle_text(circle.center_x, circle.center_y, circle.radius); },
        [](const RingRegion& ring) {
            return QStringLiteral("圆环 %1 · 内半径 %2 · 外半径 %3")
                .arg(xy(ring.center_x, ring.center_y), number(ring.inner_radius), number(ring.outer_radius));
        },
        [](const SectorRingRegion& ring) {
            return QStringLiteral("圆弧 %1 · 内半径 %2 · 外半径 %3 · 起角 %4 rad · 扫角 %5 rad")
                .arg(xy(ring.center_x, ring.center_y), number(ring.inner_radius), number(ring.outer_radius),
                    number(ring.start_radians), number(ring.sweep_radians));
        },
        [](const PolygonRegion& polygon) { return QStringLiteral("多边形 %1 个顶点").arg(polygon.vertices.size()); },
        [](const MaskConfig& mask) {
            return QStringLiteral("掩膜 %1 × %2 · %3").arg(mask.width).arg(mask.height).arg(mask_rule(mask.valid_pixels));
        }
    }, shape);
}

QString region_text(const RegionDefinition& region)
{
    const auto* primitive = std::get_if<RegionPrimitive>(&region.source);
    auto summary = primitive ? shape_text(primitive->geometry)
        : QStringLiteral("继承 %1").arg(id_text(std::get<InheritedRegion>(region.source).output));
    // Shape coordinates precede any correction into the result frame.
    summary += std::visit([](const auto& source) {
        auto frame = coordinate_text(source.coordinate_frame, source.unit);
        if (source.transform) {
            frame += QStringLiteral(" → ") + coordinate_text(source.transform->to, source.transform->to_unit);
        }
        return QStringLiteral(" · ") + frame;
    }, region.source);
    if (!region.exclusions.empty()) { summary += QStringLiteral(" · 屏蔽区 %1").arg(region.exclusions.size()); }
    return QStringLiteral("ROI %1 · %2").arg(summary, id_text(region.id));
}

template<ValueDomain Domain>
QString value_text(const BasicValue<Domain>& value, bool preview_list = true)
{
    if (const auto* content = value.as_bool()) { return *content ? QStringLiteral("true") : QStringLiteral("false"); }
    if (const auto* content = value.as_int64()) { return QString::number(*content); }
    if (const auto* content = value.as_float64()) { return number(*content); }
    if (const auto* content = value.as_string()) {
        constexpr std::size_t limit = 256;
        auto preview = text(std::string_view(*content).substr(0, limit));
        if (content->size() > limit) { preview += QStringLiteral("…"); }
        return preview;
    }
    if (const auto* content = value.as_enum()) { return id_text(*content); }
    if constexpr (Domain == ValueDomain::Data) {
        if (const auto* content = value.as_image()) {
            auto summary = QStringLiteral("Image %1 × %2 · %3").arg(content->image.width()).arg(content->image.height())
                .arg(id_text(content->image.coordinate_frame()));
            if (content->frame) {
                const auto format = content->image.format();
                summary += QStringLiteral(" · %1 %2 · source %3 · frame %4").arg(
                    enum_text(format.order, std::array{"Mono", "RGB", "BGR", "RGBA", "BGRA"}),
                    enum_text(format.depth, std::array{"UInt8", "UInt16", "Float32", "Float64"}),
                    id_text(content->frame->source)).arg(content->frame->sequence);
            }
            return summary;
        }
        if (const auto* content = value.as_raster_mask()) {
            auto summary = QStringLiteral("Raster mask %1 × %2 · %3 · %4")
                .arg(content->pixels.width()).arg(content->pixels.height())
                .arg(coordinate_text(content->pixels.coordinate_frame(), MeasurementUnit::Pixel), mask_rule(content->valid_pixels));
            const auto& mapping = content->mapping;
            if (mapping.transform) {
                summary += QStringLiteral(" → %1 × %2 · %3").arg(mapping.target_width).arg(mapping.target_height)
                    .arg(coordinate_text(mapping.target_frame, MeasurementUnit::Pixel));
            }
            return summary;
        }
    }
    if (const auto* content = value.as_region2d()) { return region_text(*content); }
    if (const auto* content = value.as_resource_reference()) { return resource_text(*content); }
    if (const auto* content = value.as_point2d()) {
        return QStringLiteral("Point %1 · %2").arg(xy(content->x, content->y), coordinate_text(content->coordinate_frame, content->unit));
    }
    if (const auto* line = value.as_line2d()) {
        return QStringLiteral("Line %1 → %2 · %3").arg(xy(line->start.x, line->start.y), xy(line->end.x, line->end.y),
            coordinate_text(line->start.coordinate_frame, line->start.unit));
    }
    if (const auto* circle = value.as_circle2d()) {
        const auto& center = circle->center;
        return QStringLiteral("Circle %1 · %2").arg(circle_text(center.x, center.y, circle->radius),
            coordinate_text(center.coordinate_frame, center.unit));
    }
    if (const auto* pose = value.as_pose2d()) {
        const auto& position = pose->position;
        return QStringLiteral("Pose %1 · %2 rad · %3").arg(xy(position.x, position.y), number(pose->angle_radians),
            coordinate_text(position.coordinate_frame, position.unit));
    }
    if (const auto* transform = value.as_transform2d()) {
        return QStringLiteral("%1 · %2 → %3").arg(enum_text(transform->model,
            std::array{"Similarity", "Affine", "Projective", "Calibrated"}),
            coordinate_text(transform->from, transform->from_unit), coordinate_text(transform->to, transform->to_unit));
    }
    if (const auto* list = value.elements()) {
        auto summary = QStringLiteral("List (%1 items)").arg(list->size());
        if (!preview_list || list->empty()) { return summary; }
        constexpr std::size_t limit = 8;
        QStringList items;
        for (std::size_t i = 0; i < std::min(list->size(), limit); ++i) { items.append(value_text((*list)[i], false)); }
        if (list->size() > limit) { items.append(QStringLiteral("…")); }
        return summary + QStringLiteral(" [") + items.join(QStringLiteral(", ")) + QStringLiteral("]");
    }
    if (const auto* bytes = value.as_binary()) { return binary_summary(*bytes); }
    if (value.type().kind() == TypeKind::Optional) {
        const auto* item = value.optional_value();
        return item ? value_text(*item, preview_list) : QStringLiteral("None");
    }
    if (value.type().schema_id()) { return id_text(*value.type().schema_id()); }
    return enum_text(value.type().kind(), std::array{"Bool", "Int64", "Float64", "String", "Binary", "Enum",
        "Record", "List", "Optional", "Image", "Point2D", "Line2D", "Circle2D", "Pose2D", "Transform2D", "Region2D",
        "RasterMask", "ResourceReference"});
}

QString output_text(const OutputSlot& output, const QString& label = {})
{
    const auto value = std::visit(Overload{
        [](const DataValue& data) { return value_text(data); },
        [](NotProduced missing) {
            return QStringLiteral("Not produced (%1)").arg(enum_text(missing.reason,
                std::array{"Not selected", "Disabled", "Tool omitted output", "Failed", "Cancelled", "Timed out", "Condition unmet"}));
        },
        [](const InvalidOutput& invalid) { return QStringLiteral("Invalid · %1").arg(diagnostic_text(invalid.diagnostic)); }
    }, output.content);
    return QStringLiteral("%1 = %2").arg(label.isEmpty() ? id_text(output.id) : label, value);
}

bool is_image(const OutputSlot& output)
{
    const auto* data = std::get_if<DataValue>(&output.content);
    return data && preview_pixels(*data);
}

QLabel* panel_label(QWidget* parent, const char* name)
{
    auto* label = new QLabel(parent);
    label->setObjectName(QString::fromLatin1(name));
    label->setTextFormat(Qt::PlainText);
    return label;
}

void set_text(QLabel& label, const QString& value)
{
    if (label.text() != value) { label.setText(value); }
}

template<class Value>
QString shared_summary(const Value& value)
{
    const auto* fields = value.fields();
    if (!fields) { return value_text(value); }
    QStringList parts;
    constexpr std::size_t limit = 8;
    for (std::size_t i = 0; i < std::min(limit, fields->size()); ++i) {
        const auto& field = (*fields)[i];
        parts.append(id_text(field.id) + QStringLiteral("=") + value_text(field.value));
    }
    if (fields->size() > limit) { parts.append(QStringLiteral("…")); }
    return value_text(value) + QStringLiteral(" {") + parts.join(QStringLiteral(", ")) + QStringLiteral("}");
}
} // namespace

QString execution_status_text(workflow::ExecutionStatus status)
{
    using workflow::ExecutionStatus;
    switch (status) {
    case ExecutionStatus::Pending: return QObject::tr("等待");
    case ExecutionStatus::Running: return QObject::tr("运行中");
    case ExecutionStatus::Succeeded: return QObject::tr("成功");
    case ExecutionStatus::Failed: return QObject::tr("失败");
    case ExecutionStatus::Skipped: return QObject::tr("已跳过");
    case ExecutionStatus::Cancelled: return QObject::tr("已取消");
    case ExecutionStatus::TimedOut: return QObject::tr("超时");
    }
    return QStringLiteral("—");
}

QString execution_status_text(workflow::ExecutionStatus status, const std::optional<workflow::WorkflowStop>& cause)
{
    using workflow::ExecutionStatus;
    if (!cause) { return execution_status_text(status); }
    if (status == ExecutionStatus::Cancelled) { return QObject::tr("用户取消"); }
    if (status == ExecutionStatus::Failed) { return QObject::tr("执行失败"); }
    if (cause->reason == workflow::WorkflowStopReason::WorkflowTimeout) {
        return status == ExecutionStatus::Running ? QObject::tr("已到时，等待当前模块结束") : QObject::tr("流程超时");
    }
    if (status == ExecutionStatus::TimedOut) { return QObject::tr("模块超时"); }
    return status == ExecutionStatus::Running ? QObject::tr("因 NG 停止，等待在途模块结束") : QObject::tr("因 NG 停止");
}

QString workflow_status_text(const workflow::RunProgress& progress)
{
    if (!progress.policy_stop && progress.end_continuous && progress.status == workflow::ExecutionStatus::Succeeded) {
        return QObject::tr("成功 · 末张停止");
    }
    return execution_status_text(progress.status, progress.policy_stop);
}

QString solution_status_text(const workflow::SolutionRunReport& report)
{
    if (report.policy_stop) { return execution_status_text(report.status, report.policy_stop); }
    auto text = QObject::tr("执行%1").arg(execution_status_text(report.status));
    if (report.status == workflow::ExecutionStatus::Succeeded && std::ranges::any_of(report.runs, [](const auto& run) {
        const auto state = run.inspect();
        const auto* current = std::get_if<workflow::RunProgress>(&state);
        return current && current->end_continuous;
    })) { text += QObject::tr(" · 末张停止"); }
    return text;
}

QString run_kind_text(const workflow::RunRequest& request)
{
    if (std::holds_alternative<workflow::WorkflowTarget>(request.target())) { return QObject::tr("流程"); }
    return request.debug_state() == workflow::DebugStatePolicy::Active ? QObject::tr("模块执行") : QObject::tr("隔离调试");
}

RunStatusText run_status_text(const workflow::RunRequest& request, const workflow::RunProgress& progress)
{
    using workflow::ExecutionStatus;
    auto state = workflow_status_text(progress);
    if (!progress.quiescent && progress.status != ExecutionStatus::Pending && progress.status != ExecutionStatus::Running) {
        state += QObject::tr("（清理中）");
    }
    const bool module = std::holds_alternative<workflow::NodeTarget>(request.target());
    auto summary = progress.policy_stop ? state : (module ? run_kind_text(request) : QObject::tr("执行")) + state;
    if (progress.elapsed) {
        summary += QObject::tr(" · %1 %2 ms").arg(module ? QObject::tr("模块") : QObject::tr("流程"))
            .arg(std::chrono::duration<double, std::milli>(*progress.elapsed).count(), 0, 'g', 5);
    }
    return {state, summary};
}

QString node_execution_text(const workflow::RunNodeProgress& call)
{
    using workflow::NodeSkipReason;
    if (call.skip_reason) {
        switch (*call.skip_reason) {
        case NodeSkipReason::Disabled: return QObject::tr("已跳过（模块已禁用）");
        case NodeSkipReason::NotSelected: return QObject::tr("已跳过（分路未选中）");
        case NodeSkipReason::UpstreamClosed: return QObject::tr("已跳过（上游已关闭）");
        case NodeSkipReason::FailFast: return QObject::tr("已跳过（流程失败）");
        case NodeSkipReason::RunCancelled: return QObject::tr("已跳过（流程已取消）");
        case NodeSkipReason::RunTimedOut: return QObject::tr("已跳过（流程超时）");
        case NodeSkipReason::BusinessNG: return QObject::tr("已跳过（因 NG 停止）");
        }
    }
    return execution_status_text(call.status);
}

QString condition_branch_result_text(const workflow::NodeResult& result)
{
    if (result.data().status != workflow::ExecutionStatus::Succeeded) { return {}; }
    const auto* output = result.output(source_key<core::OutputId>("branch_route"));
    const auto* value = output ? std::get_if<core::DataValue>(&output->content) : nullptr;
    if (!value || !value->as_string()) { return {}; }
    return value->as_string()->empty() ? QObject::tr("未匹配分路 · 模块状态 OK")
        : QObject::tr("分支路线 %1 · 模块状态 OK").arg(QString::fromUtf8(*value->as_string()));
}

QString integer_branch_result_text(const workflow::NodeResult& result, const workflow::Workflow& flow,
    const workflow::Node& branch, bool include_ids)
{
    if (result.data().status != workflow::ExecutionStatus::Succeeded) { return {}; }
    const auto* flag = result.output(source_key<core::OutputId>("transfer_flag"));
    const auto* route = result.output(source_key<core::OutputId>("branch_route"));
    const auto* flag_value = flag ? std::get_if<core::DataValue>(&flag->content) : nullptr;
    const auto* route_value = route ? std::get_if<core::DataValue>(&route->content) : nullptr;
    if (!flag_value || !flag_value->as_int64() || !route_value || !route_value->as_string()) { return {}; }
    const auto& selected = result.data().selected_control_outputs;
    const auto choice = selected.empty() ? QObject::tr("未匹配分路")
        : route_value->as_string()->empty() ? QObject::tr("仅选中公开出口")
        : QObject::tr("选中模块 %1").arg(QString::fromUtf8(*route_value->as_string()));
    using tools::integer_branch::Mode;
    const auto* configured = source_value(branch, "mode");
    const auto mode = configured ? tools::integer_branch::decode_mode(*configured) : core::Result<Mode>{Mode::Value};
    if (const auto* error = std::get_if<core::Diagnostic>(&mode)) { return run_diagnostic_text(*error); }
    const auto mode_label = std::get<Mode>(mode) == Mode::Bit ? QObject::tr("按位索引") : QObject::tr("按值索引");
    const QString summary = QObject::tr("%1 · 传输标志 %2 · %3").arg(choice, QString::number(*flag_value->as_int64()), mode_label);
    if (selected.empty() || route_value->as_string()->empty()) { return summary; }

    std::map<core::ControlOutputId, core::NodeId> destinations;
    for (const auto& link : flow.control_links) {
        if (link.source == branch.id && link.output) { destinations.emplace(*link.output, link.target); }
    }
    QStringList targets;
    for (const auto& outlet : selected) {
        const auto hit = destinations.find(outlet);
        if (hit == destinations.end()) { continue; }
        if (const auto* target = workflow::find_node(flow, hit->second)) {
            const auto number = 1 + (target - flow.nodes.data());
            targets.append(include_ids ? QObject::tr("%1（模块ID:%2）").arg(text(target->name)).arg(number) : text(target->name));
        }
    }
    return summary + QObject::tr(" · 目标模块 %1").arg(targets.isEmpty() ? QObject::tr("未连接") : targets.join(QStringLiteral("、")));
}

QString shared_value_text(const core::DataValue& value) { return shared_summary(value); }
QString shared_value_text(const core::ConfigValue& value) { return shared_summary(value); }
QString run_diagnostic_text(const core::Diagnostic& diagnostic) { return diagnostic_text(diagnostic); }

QString run_diagnostic_hint(const core::Diagnostic& item, const workflow::Solution* snapshot)
{
    using core::ErrorCode;
    if (const auto& timeout = item.software_trigger_timeout)
        return QObject::tr("软触发等待新图像超时（%1 ms），本次无图").arg(timeout->timeout.count());
    QString resource;
    if (snapshot && item.location.resource) {
        const auto found = std::ranges::find(snapshot->resources, *item.location.resource, &core::ResourceDefinition::id);
        if (found != snapshot->resources.end()) {
            resource = text(found->name);
            if (const auto* file = std::get_if<core::ExternalFileResource>(&found->location)) {
                resource = QFileInfo(text(file->path.path)).fileName();
            } else if (const auto* managed = std::get_if<core::ManagedResource>(&found->location)) {
                resource = QFileInfo(text(managed->path.path)).fileName();
            }
        }
    }
    switch (item.code) {
    case ErrorCode::ResourceNotFound:
        return resource.isEmpty() ? QObject::tr("找不到资源，请检查模块绑定和资源路径")
            : QObject::tr("找不到“%1”，请检查模块绑定和资源路径").arg(resource);
    case ErrorCode::InvalidImage:
        return resource.isEmpty() ? QObject::tr("图像无效，请检查图像源、文件内容和格式")
            : QObject::tr("图像“%1”无效，请检查文件内容和格式").arg(resource);
    case ErrorCode::UnsupportedPixelFormat: return QObject::tr("不支持该像素格式，请检查图像深度和通道数");
    case ErrorCode::InvalidPath: return QObject::tr("路径无效，请检查文件位置和资源根目录");
    case ErrorCode::InputUnavailable: return QObject::tr("输入不可用，请检查绑定和本轮上游输出");
    case ErrorCode::SourceTimedOut: return QObject::tr("来源超时，请检查上游运行状态和超时设置");
    case ErrorCode::WorkflowTimedOut: return QObject::tr("流程超时，已停止派发后续模块。请在运行详情中查看时限和实际耗时。");
    case ErrorCode::SourceFailed: return QObject::tr("来源执行失败，请先定位本轮失败的上游模块");
    case ErrorCode::EmptyRegion: return QObject::tr("有效区域为空，请检查检测区和屏蔽区");
    default: return {};
    }
}
QString run_source_text(const workflow::SourceTrace& source) { return source_text(source); }
QString run_source_label(const workflow::SourceTrace& source, const workflow::Workflow* flow)
{
    return std::visit(Overload{
        [flow](const ResultTrace& trace) {
            const auto* producer = flow ? find_node(*flow, trace.reference.node) : nullptr;
            const auto name = producer ? QString::fromStdString(producer->name) : id_text(trace.reference.node);
            return name + u'.' + referenced_port(trace.reference);
        },
        [](const PublicInputTrace& trace) {
            return QObject::tr("输入 · %1").arg(id_text(trace.reference.input) + selector_text(trace.reference.selector));
        },
        [](const IndependentInputTrace& trace) { return QObject::tr("独立调试 · %1").arg(id_text(trace.input)); },
        [](const GlobalReadTrace& trace) {
            return QObject::tr("变量 · %1").arg(id_text(trace.variable) + selector_text(trace.selector));
        },
        [](const ConstantTrace&) { return QObject::tr("常量"); },
        [](const ResourceReference& ref) { return resource_text(ref); }
    }, source.origin);
}

void RunPanel::set_camera_status(const QString& status)
{
    set_text(*camera_, status);
    camera_->setVisible(!status.isEmpty());
}

void RunPanel::set_cancel_enabled(bool enabled)
{
    cancel_->setEnabled(enabled);
}

RunPanel::RunPanel(QWidget* parent)
    : QWidget(parent)
{
    setObjectName(QStringLiteral("runPanel"));
    auto* layout = new QVBoxLayout(this);
    auto* history_row = new QHBoxLayout;
    layout->addLayout(history_row);
    history_ = new QComboBox(this);
    history_->setObjectName(QStringLiteral("runHistory"));
    history_->setMinimumContentsLength(16);
    history_->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    auto* history_label = new QLabel(tr("流程轮次"), this);
    history_label->setBuddy(history_);
    history_row->addWidget(history_label);
    history_row->addWidget(history_, 1);
    cancel_ = new QPushButton(tr("取消此轮"), this);
    cancel_->setObjectName(QStringLiteral("cancelDetailRun"));
    cancel_->setEnabled(false);
    connect(cancel_, &QPushButton::clicked, this, &RunPanel::cancel_requested);
    history_row->addWidget(cancel_);
    notifications_ = panel_label(this, "runNotifications");
    history_row->addWidget(notifications_);
    camera_ = panel_label(this, "cameraTriggerStatus");
    camera_->setWordWrap(true);
    camera_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    layout->addWidget(camera_);
    camera_->hide();

    identity_ = panel_label(this, "runIdentity");
    identity_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    identity_->setWordWrap(true);
    identity_->hide();

    auto* status_row = new QHBoxLayout;
    layout->addLayout(status_row);
    status_ = panel_label(this, "runStatus");
    completion_ = panel_label(this, "runCompletion");
    cleanup_ = panel_label(this, "runCleanup");
    judgement_ = panel_label(this, "runJudgement");
    status_row->addWidget(status_);
    status_row->addWidget(cleanup_, 1);
    status_row->addWidget(completion_);
    auto* identity_toggle = new QPushButton(tr("标识详情"), this);
    identity_toggle->setCheckable(true);
    connect(identity_toggle, &QPushButton::toggled, identity_, &QWidget::setVisible);
    status_row->addWidget(identity_toggle);
    layout->addWidget(identity_);
    auto* issue_row = new QHBoxLayout;
    layout->addLayout(issue_row);
    const QStringList labels{tr("失败"), tr("超时"), tr("模块 NG")};
    for (std::size_t index = 0; index < issues_.size(); ++index) {
        auto& group = issues_[index];
        group.label = labels[static_cast<int>(index)];
        group.locate = new QPushButton(this);
        group.locate->setObjectName(QStringLiteral("locateRunIssue%1").arg(index));
        group.locate->setToolTip(tr("在本轮记录中逐个定位%1的调用").arg(group.label));
        issue_row->addWidget(group.locate);
        connect(group.locate, &QPushButton::clicked, this, [this, index] {
            const auto& rows = issues_[index].rows;
            if (rows.empty()) { return; }
            const auto current = std::ranges::find(rows, nodes_->indexOfTopLevelItem(nodes_->currentItem()));
            const auto row = current != rows.end() && std::next(current) != rows.end() ? *std::next(current) : rows.front();
            nodes_->setCurrentItem(nodes_->topLevelItem(row));
            nodes_->scrollToItem(nodes_->currentItem());
            nodes_->setFocus();
        });
    }
    issue_row->addStretch();

    auto* splitter = new QSplitter(this);
    layout->addWidget(splitter, 1);
    nodes_ = new QTreeWidget(splitter);
    nodes_->setObjectName(QStringLiteral("runNodes"));
    nodes_->setHeaderLabels({tr("模块"), tr("执行状态"), tr("迭代")});
    nodes_->setRootIsDecorated(false);
    nodes_->setUniformRowHeights(true);
    nodes_->header()->setSectionResizeMode(0, QHeaderView::Stretch);
    nodes_->header()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
    nodes_->header()->setSectionResizeMode(2, QHeaderView::ResizeToContents);
    nodes_->setColumnHidden(2, true);

    auto* call = new QWidget(splitter);
    auto* call_layout = new QVBoxLayout(call);
    call_layout->setContentsMargins(0, 0, 0, 0);
    auto* title = new QHBoxLayout;
    subject_ = panel_label(call, "runCallSubject");
    subject_->setWordWrap(true);
    auto heading = subject_->font();
    heading.setBold(true);
    subject_->setFont(heading);
    title->addWidget(subject_, 1);
    title->addWidget(judgement_);
    call_layout->addLayout(title);
    finding_ = panel_label(call, "runCallFinding");
    finding_->setWordWrap(true);
    finding_->setTextInteractionFlags(Qt::TextSelectableByMouse);
    call_layout->addWidget(finding_);
    review_ = new QPushButton(tr("定位到工作台"), call);
    review_->setObjectName("reviewRunCall");
    review_->setToolTip(tr("在工作台锁定本次调用。配置一致时打开模块属性，旧配置仅复核历史结果。"));
    connect(review_, &QPushButton::clicked, this, &RunPanel::review_call_requested);
    auto* result_row = new QHBoxLayout;
    call_layout->addLayout(result_row);
    outputs_ = new QComboBox(call);
    outputs_->setObjectName(QStringLiteral("runOutputs"));
    outputs_->setMinimumContentsLength(10);
    outputs_->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    auto* output_label = new QLabel(tr("输出端口"), call);
    output_label->setBuddy(outputs_);
    result_row->addWidget(output_label);
    result_row->addWidget(outputs_, 1);
    show_image_ = new QPushButton(tr("查看图像"), call);
    show_image_->setObjectName(QStringLiteral("showRunImage"));
    result_row->addWidget(show_image_);
    show_bytes_ = new QPushButton(tr("查看字节"), call);
    show_bytes_->setObjectName(QStringLiteral("showRunBytes"));
    result_row->addWidget(show_bytes_);
    result_row->addWidget(review_);
    details_toggle_ = new QPushButton(tr("展开调用、绑定与原始诊断"), call);
    details_toggle_->setObjectName("toggleRunDetails");
    details_toggle_->setCheckable(true);
    call_layout->addWidget(details_toggle_, 0, Qt::AlignLeft);
    details_ = new QPlainTextEdit(call);
    details_->setObjectName(QStringLiteral("runDetails"));
    details_->setReadOnly(true);
    details_->setMinimumHeight(90);
    call_layout->addWidget(details_, 1);
    details_->hide();
    call_layout->addStretch();
    connect(details_toggle_, &QPushButton::toggled, this, [this](bool open) {
        details_->setVisible(open);
        details_toggle_->setText(open ? tr("收起调用、绑定与原始诊断") : tr("展开调用、绑定与原始诊断"));
    });
    splitter->setStretchFactor(1, 2);

    connect(history_, &QComboBox::currentIndexChanged, this, &RunPanel::select_history);
    connect(nodes_, &QTreeWidget::currentItemChanged, this, &RunPanel::refresh_call);
    connect(outputs_, &QComboBox::currentIndexChanged, this, &RunPanel::refresh_output_buttons);
    connect(show_image_, &QPushButton::clicked, this, &RunPanel::image_requested);
    connect(show_bytes_, &QPushButton::clicked, this, [this] {
        if (const auto output = selected_output()) {
            const auto* slot = displayed_result_->output(*output);
            if (const auto* value = std::get_if<DataValue>(&slot->content)) { show_binary(this, *value); }
        }
    });
    clear();
}

void RunPanel::update_runs(std::span<const RunHandle> runs, std::uint64_t dropped)
{
    try {
        set_text(*notifications_, tr("未送达通知 %1").arg(dropped));
        if (history_dirty_ || !std::ranges::equal(runs_, runs, {}, &RunHandle::identity, &RunHandle::identity)) {
            runs_.assign(runs.begin(), runs.end());
            rebuild_history();
            history_dirty_ = false;
        }
        refresh_run();
    } catch (...) { show_refresh_failure(); }
}

void RunPanel::suspend()
{
    // The controller keeps the current history. Retain only the user's pinned run while hidden.
    runs_.clear();
    progress_.reset();
    displayed_result_.reset();
    displayed_run_.reset();
    history_dirty_ = true;
}

void RunPanel::inspect_call(const RunHandle& run, const std::optional<InvocationKey>& invocation)
{
    try {
        pinned_run_ = run;
        rebuild_history();
        refresh_run();
        if (progress_ && invocation) {
            const auto& calls = progress_->nodes;
            const auto found = std::ranges::find(calls, invocation, &RunNodeProgress::invocation);
            if (found != calls.end()) { nodes_->setCurrentItem(nodes_->topLevelItem(int(found - calls.begin()))); }
        }
        emit selected_run_changed();
    } catch (...) { show_refresh_failure(); }
}

void RunPanel::clear()
{
    try {
        runs_.clear();
        pinned_run_.reset();
        rebuild_history();
        update_runs({}, 0);
    } catch (...) { show_refresh_failure(); }
}

std::optional<RunHandle> RunPanel::selected_run() const
{
    if (pinned_run_) { return pinned_run_; }
    return runs_.empty() ? std::nullopt : std::optional{runs_.back()};
}

const RunNodeProgress* RunPanel::selected_node() const
{
    auto* item = nodes_->currentItem();
    if (!progress_ || !item) { return nullptr; }
    const auto row = nodes_->indexOfTopLevelItem(item);
    if (row < 0 || static_cast<std::size_t>(row) >= progress_->nodes.size()) { return nullptr; }
    return &progress_->nodes[static_cast<std::size_t>(row)];
}

std::optional<InvocationKey> RunPanel::selected_invocation() const
{
    const auto* node = selected_node();
    return node ? node->invocation : std::nullopt;
}

std::optional<std::int64_t> RunPanel::selected_iteration_index() const
{
    const auto* node = selected_node();
    if (!node || !node->scope) { return std::nullopt; }
    const auto iteration = std::ranges::find(progress_->iterations, *node->scope, &RunLoopIteration::scope);
    return iteration == progress_->iterations.end() ? std::nullopt : std::optional{iteration->index};
}

QString RunPanel::selected_scope_path() const
{
    const auto* node = selected_node();
    return node && node->scope ? nodes_->currentItem()->text(2) : QString{};
}

std::optional<OutputId> RunPanel::selected_output() const
{
    const int row = outputs_->currentIndex();
    if (!displayed_result_ || row < 0 || static_cast<std::size_t>(row) >= displayed_result_->data().outputs.size()) {
        return std::nullopt;
    }
    return displayed_result_->data().outputs[static_cast<std::size_t>(row)].id;
}

void RunPanel::rebuild_history()
{
    const QSignalBlocker blocker(history_);
    history_->clear();
    history_->addItem(tr("跟随最新"));
    int selection = 0;
    const auto add_run = [&](const RunHandle& run, bool retired) {
        const auto* workflow = find_workflow(run.request().snapshot().solution(), run.identity().workflow);
        const auto name = workflow ? text(workflow->name) : id_text(run.identity().workflow);
        QString kind = tr("流程运行");
        if (const auto* target = std::get_if<NodeTarget>(&run.request().target())) {
            const auto* node = workflow ? find_node(*workflow, target->node) : nullptr;
            if (node && std::holds_alternative<GroupConfiguration>(node->configuration)) {
                kind = run.request().debug_state() == DebugStatePolicy::Active ? tr("工具组执行") : tr("工具组隔离调试");
            } else { kind = run.request().debug_state() == DebugStatePolicy::Active ? tr("模块执行") : tr("隔离调试"); }
        }
        const auto suffix = retired ? tr("（已移出历史）") : QString{};
        const int row = history_->count();
        history_->addItem(tr("第 %1 轮 · %2 · %3%4").arg(id_text(run.identity().run), name, kind, suffix));
        history_->setItemData(row, run_identity_text(run.identity()), Qt::ToolTipRole);
        if (pinned_run_ && pinned_run_->identity() == run.identity()) { selection = row; }
    };
    for (auto it = runs_.rbegin(); it != runs_.rend(); ++it) { add_run(*it, false); }
    if (!runs_.empty()) { history_->setItemText(0, tr("跟随最新 · %1").arg(history_->itemText(1))); }
    if (pinned_run_ && selection == 0) { add_run(*pinned_run_, true); }
    history_->setCurrentIndex(selection);
    history_->setEnabled(!runs_.empty() || pinned_run_.has_value());
}

void RunPanel::select_history(int row)
{
    try {
        const bool retired_row = static_cast<std::size_t>(history_->count()) > runs_.size() + 1;
        if (row <= 0) { pinned_run_.reset(); }
        else if (static_cast<std::size_t>(row) <= runs_.size()) {
            pinned_run_ = runs_[runs_.size() - static_cast<std::size_t>(row)];
        }
        if (retired_row && row < history_->count() - 1) { rebuild_history(); }
        refresh_run();
        emit selected_run_changed();
    } catch (...) { show_refresh_failure(); }
}

void RunPanel::refresh_run()
{
    const auto run = selected_run();
    if (!run) {
        reset_display();
        identity_->clear();
        status_->clear();
        completion_->clear();
        cleanup_->clear();
        show_details(tr("尚无已受理的运行。"));
        return;
    }

    const bool same_run = displayed_run_ == run->identity();
    if (same_run && progress_ && progress_->quiescent) { return; }
    const auto* old_node = same_run ? selected_node() : nullptr;
    const auto& solution = run->request().snapshot().solution();
    const auto* flow = find_workflow(solution, run->identity().workflow);
    const auto name = flow ? text(flow->name) : id_text(run->identity().workflow);
    set_text(*identity_, tr("%1 · %2 · 修订 %3").arg(name, run_identity_text(run->identity())).arg(solution.revision));
    if (!same_run) { reset_display(); }

    auto inspected = run->inspect();
    if (const auto* error = std::get_if<Diagnostic>(&inspected)) {
        reset_display();
        set_text(*status_, tr("执行状态不可用"));
        completion_->clear();
        cleanup_->clear();
        show_details(diagnostic_text(*error));
        return;
    }
    auto progress = std::get<RunProgress>(std::move(inspected));
    displayed_run_ = run->identity();
    const bool queued = run->admission() == RunAdmission::Queued && progress.status == ExecutionStatus::Pending;
    set_text(*status_, tr("执行状态　%1").arg(queued ? tr("排队中") : workflow_status_text(progress)));
    const bool pending = progress.status == ExecutionStatus::Pending || progress.status == ExecutionStatus::Running;
    set_text(*completion_, pending ? tr("尚未结束") : tr("逻辑已结束"));
    set_text(*cleanup_, progress.quiescent ? tr("清理状态　已完成") : pending ? tr("清理状态　待开始") : tr("清理状态　进行中"));

    {
        const QSignalBlocker blocker(nodes_);
        nodes_->setColumnHidden(2, progress.iterations.empty() && progress.groups.empty());
        nodes_->headerItem()->setText(2, progress.groups.empty() ? tr("迭代") : tr("作用域"));
        std::map<ExecutionScopeId, std::pair<ExecutionScopeId, QString>> scopes;
        for (const auto& iteration : progress.iterations) {
            scopes.emplace(iteration.scope, std::pair{iteration.loop.scope, QString::number(iteration.index)});
        }
        for (const auto& group : progress.groups) {
            const auto* owner = flow ? find_node(*flow, group.group.node) : nullptr;
            scopes.emplace(group.scope, std::pair{group.group.scope, owner ? text(owner->name) : id_text(group.group.node)});
        }
        std::map<ExecutionScopeId, QString> labels;
        for (const auto& [scope, owner] : scopes) {
            QStringList path{owner.second};
            auto ancestor = scopes.find(owner.first);
            while (ancestor != scopes.end() && path.size() <= static_cast<qsizetype>(scopes.size())) {
                path.prepend(ancestor->second.second);
                ancestor = scopes.find(ancestor->second.first);
            }
            labels.emplace(scope, tr("%1 · 作用域 %2").arg(path.join(QStringLiteral(" / ")), id_text(scope)));
        }
        const auto count = static_cast<int>(progress.nodes.size());
        while (nodes_->topLevelItemCount() > count) { delete nodes_->takeTopLevelItem(nodes_->topLevelItemCount() - 1); }
        const int previous_count = nodes_->topLevelItemCount();
        int selected_row = 0;
        for (auto& group : issues_) { group.rows.clear(); }
        for (int row = 0; row < count; ++row) {
            const auto index = static_cast<std::size_t>(row);
            const auto& node = progress.nodes[index];
            auto* item = row < previous_count ? nodes_->topLevelItem(row) : new QTreeWidgetItem(nodes_);
            if (row >= previous_count || !progress_ || progress_->nodes[index].node != node.node) {
                const auto* definition = flow ? find_node(*flow, node.node) : nullptr;
                item->setText(0, definition ? text(definition->name) : id_text(node.node));
                item->setToolTip(0, id_text(node.node));
            }
            auto state = node_execution_text(node);
            if (node.status == ExecutionStatus::Failed) { issues_[0].rows.push_back(row); }
            else if (node.status == ExecutionStatus::TimedOut) { issues_[1].rows.push_back(row); }
            if ((node.status == ExecutionStatus::Succeeded || node.status == ExecutionStatus::TimedOut) && node.invocation) {
                const auto lookup = run->lookup(*node.invocation);
                const auto* value = std::get_if<std::optional<NodeResult>>(&lookup);
                if (value && *value && (*value)->data().judgement == Judgement::NG) {
                    issues_[2].rows.push_back(row);
                    state += tr(" · NG");
                }
            }
            if (state != item->text(1)) { item->setText(1, state); }
            const auto scope = node.scope ? labels.find(*node.scope) : labels.end();
            const auto label = scope == labels.end() ? QString{} : scope->second;
            if (label != item->text(2)) { item->setText(2, label); }
            if (old_node && old_node->node == node.node && old_node->scope == node.scope
                && (!old_node->invocation || old_node->invocation == node.invocation)) {
                selected_row = row;
            }
        }
        for (auto& group : issues_) {
            group.locate->setVisible(!group.rows.empty());
            group.locate->setText(tr("定位%1 (%2)").arg(group.label).arg(group.rows.size()));
        }
        auto* selection = count ? nodes_->topLevelItem(selected_row) : nullptr;
        if (selection != nodes_->currentItem()) { nodes_->setCurrentItem(selection); }
    }
    progress_ = std::move(progress);
    refresh_call();
}

void RunPanel::refresh_call()
{
    try {
        const auto* node = selected_node();
        const auto run = selected_run();
        if (!progress_ || !run) { return; }

        QStringList lines{QStringLiteral("已派发 %1 次").arg(progress_->call_order.size())};
        const auto& request = run->request();
        if (const auto& stop = progress_->policy_stop) {
            const auto* flow = find_workflow(request.snapshot().solution(), stop->workflow);
            auto reason = workflow_status_text(*progress_);
            if (stop->reason == WorkflowStopReason::WorkflowTimeout) {
                reason += tr(" · 时限 %1 ms").arg(stop->timeout_ms);
                if (progress_->elapsed) {
                    reason += tr(" · 耗时 %1 ms").arg(std::chrono::duration<double, std::milli>(*progress_->elapsed).count(), 0, 'f', 2);
                }
            }
            if (const auto& call = stop->invocation) {
                const auto* source = flow ? find_node(*flow, call->node) : nullptr;
                reason += tr(" · %1 · 作用域 %2 · 调用 %3")
                    .arg(source ? text(source->name) : id_text(call->node), id_text(call->scope), id_text(call->invocation));
            }
            lines.prepend(reason);
        }
        const auto kind = request.trigger().kind;
        if (kind != TriggerKind::Manual && kind != TriggerKind::Debug) {
            lines.append(QStringLiteral("触发方式 %1 · 来源 %2 · %3").arg(QString::fromUtf8(trigger_kind_name(kind)), id_text(request.trigger().source),
                run->admission() == RunAdmission::Queued ? QStringLiteral("受理时排队") : QStringLiteral("立即受理")));
            if (const auto& id = request.correlation()) {
                lines.append(QStringLiteral("关联标识 · %1 / %2").arg(id_text(id->domain()), text(id->key())));
            }
            if (const auto& event = request.trigger().communication_event) {
                lines.append(tr("通信事件 · %1").arg(QString::fromStdString(event->to_string())));
            }
        }
        if (const auto* target = std::get_if<NodeTarget>(&request.target())) {
            const auto policy = request.debug_state() == DebugStatePolicy::Active ? QStringLiteral("使用运行状态") : QStringLiteral("隔离状态");
            lines.append(QStringLiteral("%1 %2 · %3").arg(request.debug_state() == DebugStatePolicy::Active
                ? QStringLiteral("执行目标") : QStringLiteral("调试目标"), id_text(target->node), policy));
        }
        if (!request.inputs().empty()) {
            lines.append(QStringLiteral("运行输入"));
            for (const auto& input : request.inputs()) {
                lines.append(QStringLiteral("%1 (%2) = %3").arg(id_text(input.id), input_origin_text(input.origin), value_text(input.value)));
            }
        }
        const auto* flow = find_workflow(request.snapshot().solution(), run->identity().workflow);
        const auto append_variables = [&](const QString& title, const std::vector<GlobalVariableDefinition>& definitions,
                                          const std::vector<GlobalVariableEntry>& entries) {
            if (entries.empty()) { return; }
            lines.append(title);
            for (const auto& entry : entries) {
                const auto definition = std::ranges::find(definitions, entry.variable, &GlobalVariableDefinition::id);
                const auto name = definition == definitions.end() ? id_text(entry.variable) : text(definition->name);
                lines.append(tr("%1 = %2（修订 %3）").arg(name, value_text(entry.current_value)).arg(entry.revision));
            }
        };
        if (flow) {
            append_variables(tr("本轮流程局部变量"), flow->local_variables, progress_->local_variables);
            for (const auto& local : progress_->group_local_variables) {
                if (!node || node->scope != local.scope) { continue; }
                const auto* owner = find_node(*flow, local.group);
                const auto* group = owner ? std::get_if<GroupConfiguration>(&owner->configuration) : nullptr;
                if (group) { append_variables(tr("组局部变量 · %1").arg(text(owner->name)), group->local_variables, local.variables); }
            }
        }
        const bool ready = node && node->invocation && node->status != ExecutionStatus::Pending && node->status != ExecutionStatus::Running;
        if (!ready || !displayed_result_ || displayed_result_->data().identity.invocation != *node->invocation) {
            const QSignalBlocker blocker(outputs_);
            displayed_result_.reset();
            outputs_->clear();
            if (ready) {
                auto result = run->lookup(*node->invocation);
                if (const auto* error = std::get_if<Diagnostic>(&result)) { lines.append(diagnostic_text(*error)); }
                else { displayed_result_ = std::get<std::optional<NodeResult>>(std::move(result)); }
            }
            if (displayed_result_) {
                int image_row = -1;
                for (const auto& output : displayed_result_->data().outputs) {
                    if (image_row < 0 && is_image(output)) { image_row = outputs_->count(); }
                    outputs_->addItem(id_text(output.id));
                }
                if (image_row >= 0) { outputs_->setCurrentIndex(image_row); }
            }
        }
        outputs_->setEnabled(outputs_->count() > 0);
        if (node) {
            lines.append(tr("节点 %1").arg(id_text(node->node)));
            if (node->invocation) {
                const auto attempts = node->attempts.empty() && displayed_result_ ? 1U : node->attempts.size();
                lines.append(tr("作用域 %1 · 调用 %2 · 尝试次数 %3").arg(id_text(node->invocation->scope),
                    id_text(node->invocation->invocation)).arg(attempts));
            }
            if (node->scope) {
                const auto owner = std::ranges::find(progress_->groups, *node->scope, &RunGroupCall::scope);
                if (owner != progress_->groups.end()) {
                    lines.append(QStringLiteral("工具组调用 · %1").arg(invocation_text(owner->group)));
                }
                const auto iteration = std::ranges::find(progress_->iterations, *node->scope, &RunLoopIteration::scope);
                if (iteration != progress_->iterations.end()) {
                    lines.append(QStringLiteral("循环索引 %1 · %2").arg(iteration->index).arg(invocation_text(iteration->loop)));
                    for (const auto& exported : iteration->exports) {
                        if (exported.producer.invocation == node->invocation) {
                            lines.append(QStringLiteral("循环输出 %1 · 尝试 %2")
                                .arg(id_text(exported.output), id_text(exported.producer.attempt)));
                        }
                    }
                }
            }
            if (node->skip_reason) {
                lines.append(QStringLiteral("跳过原因 · %1").arg(enum_text(*node->skip_reason,
                    std::array{"已禁用", "上游已关闭", "失败后停止", "运行已取消", "运行超时", "未选中", "因 NG 停止"})));
            }
            if (node->error_handled) { lines.append(QStringLiteral("已通过异常出口处理")); }
            for (const auto& attempt : node->attempts) {
                lines.append(QStringLiteral("尝试 %1 · %2").arg(id_text(attempt.attempt), execution_status_text(attempt.status)));
                for (const auto& item : attempt.diagnostics) { lines.append(diagnostic_text(item)); }
            }
            if (!node->bindings.empty()) { lines.append(QStringLiteral("绑定来源")); }
            for (const auto& binding : node->bindings) {
                lines.append(std::visit([](const auto& target) { return id_text(target); }, binding.target));
                for (const auto& source : binding.sources) { lines.append(source_text(source)); }
                for (const auto& region : binding.regions) {
                    const auto& identity = region.identity;
                    lines.append(QStringLiteral("  ROI %1 来自 %2 · %3 · 尝试 %4\n    %5")
                        .arg(id_text(region.value.id), id_text(region.reference.output), invocation_text(identity.invocation),
                            id_text(identity.attempt), run_identity_text(identity.run)));
                }
            }
            if (!node->resources.empty()) { lines.append(QStringLiteral("已获取的资源")); }
            for (const auto& resource : node->resources) {
                lines.append(QStringLiteral("%1 · %2").arg(id_text(resource.slot), resource_text(resource.reference)));
            }
        }
        const auto reported = displayed_result_ && (displayed_result_->data().status == ExecutionStatus::Succeeded ||
            displayed_result_->software_trigger_timed_out())
            ? displayed_result_->data().judgement == Judgement::NG ? QStringLiteral("NG")
                : displayed_result_->data().judgement == Judgement::OK ? QStringLiteral("OK") : tr("未判定")
            : QStringLiteral("—");
        set_text(*judgement_, tr("模块判定　%1").arg(reported));
        const auto* selected = node && flow ? find_node(*flow, node->node) : nullptr;
        auto subject = selected ? text(selected->name) : tr("未选择模块");
        if (node && node->invocation) {
            subject += tr(" · 调用 %1").arg(node->invocation->invocation.value());
        }
        set_text(*subject_, subject);
        review_->setEnabled(selected && node->invocation.has_value() && ready);
        QString finding = node ? node_execution_text(*node) : tr("请选择左侧模块查看本轮调用");
        if (displayed_result_ && displayed_result_->software_trigger_timed_out()) {
            finding = run_diagnostic_hint(displayed_result_->data().diagnostics.front());
        } else if (node && node->status == ExecutionStatus::TimedOut) {
            finding = tr("模块执行超时，请检查输入是否就绪以及超时设置。");
        } else if (node && node->status == ExecutionStatus::Failed) {
            const Diagnostic* cause = nullptr;
            const auto first_error = [](const auto& diagnostics) -> const Diagnostic* {
                const auto it = std::ranges::find(diagnostics, Severity::Error, &Diagnostic::severity);
                return it == diagnostics.end() ? nullptr : &*it;
            };
            if (displayed_result_) { cause = first_error(displayed_result_->data().diagnostics); }
            if (!cause && !node->attempts.empty()) { cause = first_error(node->attempts.back().diagnostics); }
            if (!cause) {
                const auto it = std::ranges::find_if(progress_->diagnostics, [&](const auto& item) {
                    return item.severity == Severity::Error && item.location.node == node->node
                        && (!item.location.invocation || item.location.invocation == node->invocation);
                });
                if (it != progress_->diagnostics.end()) { cause = &*it; }
            }
            const auto hint = cause ? run_diagnostic_hint(*cause, &request.snapshot().solution()) : QString{};
            finding = !hint.isEmpty() ? hint : cause ? text(cause->message) : tr("模块执行失败，请展开原始诊断查看原因。");
        } else if (selected && displayed_result_ && node->status == ExecutionStatus::Succeeded) {
            const auto count = runtime::count_detail(*selected, *node, *displayed_result_);
            if (!count.isEmpty()) { finding = count; }
            if (displayed_result_->data().judgement == Judgement::NG) {
                finding += is_blob_analysis(selected) ? tr("\n请核对筛选条件和判定范围。") : tr("\n请核对本次输出和模块判定规则。");
            } else if (count.isEmpty()) {
                const auto produced = std::ranges::count_if(displayed_result_->data().outputs, [](const auto& output) {
                    return std::holds_alternative<DataValue>(output.content);
                });
                finding = tr("执行成功 · 有效输出 %1 项").arg(produced);
            }
        }
        if (progress_->policy_stop && (!node || node->skip_reason ||
            progress_->policy_stop->invocation == node->invocation)) {
            finding = lines.front() + (finding.isEmpty() ? QString{} : QStringLiteral("\n") + finding.trimmed());
        }
        set_text(*finding_, finding);
        if (displayed_result_) {
            const auto& result = displayed_result_->data();
            if (!node || node->attempts.empty()) { lines.append(QStringLiteral("尝试 %1").arg(id_text(result.identity.attempt))); }
            if (result.elapsed) { lines.append(QStringLiteral("耗时 %1 ns").arg(result.elapsed->count())); }
            for (const auto& timing : result.timings) {
                const auto unit = enum_text(timing.unit, std::array{"unknown", "ns", "µs", "ms", "s"});
                if (timing.scope == TimingScope::ToolAlgorithm && timing.value && timing.unit != TimingUnit::Unknown) {
                    lines.append(QStringLiteral("算法耗时 %1 %2").arg(QString::number(*timing.value, 'g', 15), unit));
                }
                if (timing.source != TimingSource::AdapterReported || timing.scope != TimingScope::ToolModule) { continue; }
                lines.append(QStringLiteral("适配器耗时 %1 %2").arg(
                    timing.value ? QString::number(*timing.value, 'g', 15) : QStringLiteral("unknown"), unit));
            }
            if (!result.outputs.empty()) { lines.append(QStringLiteral("输出")); }
            const auto* definition = flow ? find_node(*flow, result.identity.invocation.node) : nullptr;
            if (is_formatting(definition)) {
                lines.append(node && result.status == ExecutionStatus::Succeeded
                    ? formatting_snapshot_text(*definition, node->bindings) : formatting_snapshot_text(*definition));
                if (const auto raw = formatting_output(*displayed_result_)) {
                    lines.append(tr("格式化结果 · %1 字节\n%2").arg(raw->size()).arg(visible_format_text(QString::fromUtf8(*raw))));
                }
            }
            if (is_integer_branch(definition) || is_condition_branch(definition)) {
                const auto choice = is_condition_branch(definition) ? condition_branch_result_text(*displayed_result_)
                    : integer_branch_result_text(*displayed_result_, *flow, *definition);
                if (!choice.isEmpty()) { lines.append(choice); }
            }
            const bool camera = is_image_source(definition) && source_enum(*definition, "source_type", "Local") == "Camera";
            QStringList camera_details;
            for (const auto& output : result.outputs) {
                const auto key = output.id.text();
                if (is_formatting(definition) && key == "text" && formatting_output(*displayed_result_)) { continue; }
                if (camera && std::ranges::find(camera_diagnostic_outputs, key) != camera_diagnostic_outputs.end()) {
                    camera_details.append(output_text(output, camera_diagnostic_name(key)));
                } else {
                    lines.append(output_text(output));
                }
            }
            if (!camera_details.empty()) {
                lines.append(tr("相机采集诊断"));
                lines.append(camera_details);
            }
            if (!result.selected_control_outputs.empty()) {
                QStringList outlets;
                for (const auto& port : result.selected_control_outputs) { outlets.append(id_text(port)); }
                lines.append(QStringLiteral("选中的控制出口 · %1").arg(outlets.join(QStringLiteral(", "))));
            }
            const auto group = std::ranges::find(progress_->groups, result.identity.invocation, &RunGroupCall::group);
            if (group != progress_->groups.end()) {
                for (const auto& exported : group->exports) {
                    lines.append(QStringLiteral("工具组输出 %1 · %2 · 尝试 %3")
                        .arg(id_text(exported.output), invocation_text(exported.producer.invocation), id_text(exported.producer.attempt)));
                }
            }
            if (!result.diagnostics.empty()) { lines.append(QStringLiteral("节点诊断")); }
            for (const auto& item : result.diagnostics) { lines.append(diagnostic_text(item)); }
        }
        if (!progress_->diagnostics.empty()) { lines.append(QStringLiteral("运行诊断")); }
        for (const auto& item : progress_->diagnostics) { lines.append(diagnostic_text(item)); }
        show_details(lines.join(QLatin1Char('\n')));
        refresh_output_buttons();
    } catch (...) { show_refresh_failure(); }
}

void RunPanel::refresh_output_buttons()
{
    try {
        bool available = false;
        bool binary = false;
        if (displayed_result_ && outputs_->currentIndex() >= 0) {
            const auto& result = displayed_result_->data();
            const auto index = static_cast<std::size_t>(outputs_->currentIndex());
            if (index < result.outputs.size()) {
                const auto& output = result.outputs[index];
                available = is_image(output);
                const auto* value = std::get_if<DataValue>(&output.content);
                binary = value && value->as_binary();
            }
        }
        show_image_->setEnabled(available);
        show_image_->setVisible(!binary);
        show_bytes_->setVisible(binary);
    } catch (...) { show_refresh_failure(); }
}

void RunPanel::reset_display()
{
    const QSignalBlocker node_signals(nodes_);
    const QSignalBlocker output_signals(outputs_);
    displayed_run_.reset();
    progress_.reset();
    displayed_result_.reset();
    nodes_->clear();
    outputs_->clear();
    outputs_->setEnabled(false);
    judgement_->setText(tr("模块判定　—"));
    subject_->clear();
    finding_->clear();
    review_->setEnabled(false);
    for (auto& group : issues_) { group.rows.clear(); group.locate->hide(); }
    show_image_->setEnabled(false);
    show_image_->show();
    show_bytes_->hide();
}

void RunPanel::show_details(const QString& value)
{
    if (!progress_) { set_text(*finding_, value); }
    if (value == details_text_) { return; }
    const auto scroll = details_->verticalScrollBar()->value();
    details_->setPlainText(value);
    details_->verticalScrollBar()->setValue(scroll);
    details_text_ = value;
}

void RunPanel::show_refresh_failure()
{
    reset_display();
    status_->setText(tr("执行状态不可用"));
    completion_->clear();
    cleanup_->clear();
    show_details(tr("无法刷新所选轮次。"));
}

} // namespace visionpro::ui
