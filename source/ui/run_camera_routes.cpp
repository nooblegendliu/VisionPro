#include "run_controller.hpp"
#include "background_result.hpp"
#include <algorithm>

namespace visionpro::ui {
namespace {
using namespace workflow;
using namespace core;
using namespace infrastructure;

QString flow_name(const Solution& s,WorkflowId id)
{
    const auto* flow=find_workflow(s,id);
    return QString::fromStdString(flow ? flow->name : id.to_string());
}
}

QString RunController::camera_route_order(const Solution& s,WorkflowId id)
{
    for (const auto& route : s.camera_trigger_routes) {
        if (std::ranges::find(route.workflows,id)==route.workflows.end()) { continue; }
        QStringList names;
        for (auto member : route.workflows) {
            const auto* flow=find_workflow(s,member);
            names << flow_name(s,member)+(flow && !flow->enabled ? tr("（未启用）") : QString{});
        }
        return names.join(QStringLiteral(" → "));
    }
    return {};
}

std::shared_ptr<RunController::ArmedCameraRoute> RunController::route_for(WorkflowId id) const
{
    for (const auto& [camera,route] : camera_routes_) {
        if (std::ranges::find(route->members,id)!=route->members.end()) { return route; }
    }
    return {};
}

bool RunController::camera_routes_compatible(const Solution& draft) const
{
    for (const auto& [camera,route] : camera_routes_) {
        const auto& original=route->snapshot.solution();
        const auto config=std::ranges::find(draft.camera_trigger_routes,camera,&CameraTriggerRoute::camera);
        if (config==draft.camera_trigger_routes.end() || config->workflows!=route->members) { return false; }
        auto before=std::ranges::find(original.resources,camera,&ResourceDefinition::id);
        auto after=std::ranges::find(draft.resources,camera,&ResourceDefinition::id);
        if (after==draft.resources.end() || before==original.resources.end() || !same_camera_capture_config(*before,*after)) { return false; }
        for (auto id : route->members) {
            const auto* old=find_workflow(original,id);
            const auto* now=find_workflow(draft,id);
            if (!old || !now || old->enabled!=now->enabled || old->trigger!=now->trigger) { return false; }
        }
    }
    return true;
}

void RunController::show_route_status(const ArmedCameraRoute& route,const QString& ended)
{
    const auto counts=route.stream->statistics();
    QStringList names;
    QStringList armed;
    for (const auto id : route.members) {
        auto label=flow_name(route.snapshot.solution(),id);
        const auto* flow=find_workflow(route.snapshot.solution(),id);
        if (flow && !flow->enabled) { label+=tr("（未启用）"); }
        else if (route.draining.contains(id)) { label+=tr("（正在撤防）"); }
        else if (!route.armed.contains(id)) { label+=tr("（已撤防）"); }
        else { armed << label; }
        names << label;
    }
    const auto summary=tr("顺序 · %1\n收到 %2 · 已受理 %3 · 全忙未检 %4 · 未受理合计 %5 · 缺帧 %6 · 重复 %7")
        .arg(names.join(QStringLiteral(" → "))).arg(counts.received).arg(counts.accepted).arg(counts.all_busy)
        .arg(counts.rejected).arg(counts.missing).arg(counts.duplicates);
    for (const auto id : route.members) {
        const auto* flow=find_workflow(route.snapshot.solution(),id);
        const auto state=!ended.isEmpty() ? ended : flow && !flow->enabled ? tr("未启用") : route.draining.contains(id) ? tr("正在撤防")
            : route.armed.contains(id) ? tr("已布防") : tr("本流程已撤防");
        const auto remaining = ended.isEmpty() && !route.armed.contains(id) && !armed.isEmpty()
            ? tr(" · %1 仍布防").arg(armed.join(QStringLiteral(" → "))) : QString{};
        camera_status_[id]=state+remaining+QStringLiteral(" · ")+summary+route.last_accepted+route.last_frame;
    }
}

void RunController::next_route_frame(const std::shared_ptr<ArmedCameraRoute>& route)
{
    if (route->closing) { return; }
    // Exactly one worker awaits the next physical frame for this camera. A
    // workflow selection change only switches the status shown in the panel.
    on_worker(this,[stream=route->stream] { return stream->next(); },
        [this,route,generation=document_generation_](Result<TriggerReceipt> outcome) {
            if (generation!=document_generation_ || retiring_) { return; }
            const auto entry=camera_routes_.find(route->camera);
            const bool current=entry!=camera_routes_.end() && entry->second==route;
            if (const auto* failure=std::get_if<Diagnostic>(&outcome)) {
                if (current && !route->closing) {
                    stop_route(route,{},TriggerStopMode::Drain,QString::fromStdString(failure->message));
                    emit operation_failed(*failure);
                }
                return;
            }
            const auto& receipt=std::get<TriggerReceipt>(outcome);
            const auto* handle=std::get_if<RunHandle>(&receipt.submission);
            if (!current && !handle) { return; }
            QString message;
            if (handle) {
                message=tr("帧 %1 · 受理流程 %2").arg(receipt.frame).arg(flow_name(route->snapshot.solution(),handle->identity().workflow));
            } else if (std::holds_alternative<RunBusy>(receipt.submission)) {
                message=tr("帧 %1 · 全部候选忙，本帧未检").arg(receipt.frame);
            } else {
                const auto& failure=std::get<RunRejected>(receipt.submission).diagnostic;
                message=tr("帧 %1 · 未受理 · %2").arg(receipt.frame).arg(QString::fromStdString(failure.message));
                emit operation_failed(failure);
            }
            if (receipt.camera && receipt.camera->device_frame_number) {
                message+=tr(" · 相机原始帧号 %1").arg(*receipt.camera->device_frame_number);
            }
            if (receipt.correlation) {
                message+=tr(" · 采集关联 %1 / %2").arg(QString::fromUtf8(receipt.correlation->domain().text()),
                    QString::fromUtf8(receipt.correlation->key()));
            }
            if (handle) { record_submission(receipt.submission,RunOrigin::Trigger,message.toStdString()); }
            if (!current) { emit changed(); return; }
            if (handle) { route->last_accepted=QStringLiteral("\n")+message; route->last_frame.clear(); }
            else { route->last_frame=QStringLiteral("\n")+message; }
            emit trigger_notice(message);
            if (!route->closing) {
                show_route_status(*route);
                next_route_frame(route);
            }
            emit changed();
        });
}

void RunController::stop_route(const std::shared_ptr<ArmedCameraRoute>& route,std::optional<WorkflowId> candidate,
    TriggerStopMode mode,QString fault)
{
    if (route->closing) { return; }
    if (candidate) {
        const auto sealed=route->stream->disarm_candidate(*candidate);
        if (const auto* failure=std::get_if<Diagnostic>(&sealed)) { emit operation_failed(*failure); }
        route->armed.erase(*candidate);
        route->draining.insert(*candidate);
    } else { route->armed.clear(); }
    const bool last=route->armed.empty();
    if (last) { route->closing=true; route->stream->request_stop(); }
    if (!fault.isEmpty()) { route->fault=tr("相机故障 · %1 · 请手动重新布防").arg(fault); }
    show_route_status(*route,route->fault);
    if (candidate && route->fault.isEmpty()) {
        QStringList armed;
        for (const auto id : route->members) {
            if (route->armed.contains(id)) { armed << flow_name(route->snapshot.solution(), id); }
        }
        auto notice = tr("正在撤防 %1").arg(flow_name(route->snapshot.solution(), *candidate));
        notice += mode == TriggerStopMode::Drain ? tr(" · 等待在途运行完成") : tr(" · 已请求取消在途运行");
        if (!armed.isEmpty()) { notice += tr(" · %1 仍布防").arg(armed.join(QStringLiteral(" → "))); }
        emit trigger_notice(notice);
    }
    emit changed();
    on_worker(this,[stream=route->stream,candidate,mode,last,archives=archives_]() -> Result<RunWaitOutcome> {
        const auto closed=last ? stream->close() : Result<std::monostate>{std::monostate{}};
        auto stopped=stream->stop_candidates(mode,TriggerControl::Clock::time_point::max(),candidate);
        if (const auto* failure=std::get_if<Diagnostic>(&closed)) { return *failure; }
        if (last && archives && !std::holds_alternative<Diagnostic>(stopped)) {
            const auto flushed=archives->flush();
            if (const auto* err=std::get_if<Diagnostic>(&flushed)) { return *err; }
        }
        return stopped;
    },[this,route,candidate,last,generation=document_generation_](Result<RunWaitOutcome> outcome) {
        if (generation!=document_generation_) { return; }
        const auto it=camera_routes_.find(route->camera);
        if (it==camera_routes_.end() || it->second!=route) { return; }
        if (candidate) { route->draining.erase(*candidate); }
        if (last) { route->camera_closed=true; }
        if (const auto* error=std::get_if<Diagnostic>(&outcome)) { emit operation_failed(*error); }
        if (route->camera_closed && route->draining.empty()) {
            show_route_status(*route,route->fault.isEmpty()?tr("已撤防"):route->fault);
            camera_routes_.erase(it);
        } else { show_route_status(*route,route->fault); }
        emit changed();
    });
}
} // namespace visionpro::ui
