#include "run_controller.hpp"
#include "background_result.hpp"
#include <visionpro/infrastructure/camera_trigger_route.hpp>
#include <QScopeGuard>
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

bool RunController::uses_camera_reception(WorkflowId id) const
{
    // A running ordinary trigger must still be stoppable after a draft edit.
    return !triggers_.contains(id) && (draft_camera_receivers_.contains(id) || is_camera_receiver(id));
}

bool RunController::is_camera_receiver(WorkflowId id) const
{
    return std::ranges::any_of(reception_, [id](const auto& item) {
        return std::ranges::find(item.second, id) != item.second.end();
    });
}

std::shared_ptr<RunController::ArmedCameraRoute> RunController::route_for(WorkflowId id) const
{
    for (const auto& [camera,route] : camera_routes_) {
        if (std::ranges::find(route->members,id)!=route->members.end()) { return route; }
    }
    return {};
}

namespace {
using Candidates = std::vector<WorkflowId>;
using Plan = std::map<ResourceId, Candidates>;

Plan camera_plan(const Solution& execution)
{
    Plan plan;
    for (const auto& flow : execution.workflows) {
        if (!flow.trigger || !flow.trigger->camera) continue;
        if (std::holds_alternative<CameraAcquisitionSettings>(camera_route_acquisition(execution, flow)))
            plan[flow.trigger->camera->device].push_back(flow.id);
    }
    return plan;
}

bool same_binding(ResourceId id, const Candidates& members, const Solution& before,
                  const Solution& after, const Plan& plan)
{
    auto list = plan.find(id);
    if (list == plan.end() || list->second != members) return false;
    auto a = std::ranges::find(before.resources, id, &ResourceDefinition::id);
    auto b = std::ranges::find(after.resources, id, &ResourceDefinition::id);
    if (a == before.resources.end() || b == after.resources.end() || !same_camera_capture_config(*a,*b)) return false;
    for (const auto member : members) {
        auto* old = find_workflow(before, member);
        auto* now = find_workflow(after, member);
        if (!old || !now || old->trigger != now->trigger) return false;
    }
    return true;
}
}

bool RunController::camera_routes_compatible(const Solution& draft) const
{
    const auto plan = camera_plan(draft);
    for (const auto& [id, route] : camera_routes_)
        if (!same_binding(id, route->members, route->snapshot.solution(), draft, plan)) return false;
    return true;
}

bool RunController::set_workflow_enabled(std::uint64_t generation, WorkflowId id, bool enable)
{
    if (generation != document_generation() || retiring_) return false;
    if (!session_) { flow_flags_[id] = enable; return true; }
    auto capture = session_->inspect().active;
    if (!capture || !find_workflow(capture->solution(), id)) { flow_flags_[id] = enable; return true; }
    auto result = session_->set_workflow_enabled(*capture, id, enable);
    if (const auto* d = std::get_if<Diagnostic>(&result)) {
        emit operation_failed(*d);
        return false;
    }
    flow_flags_[id] = enable;
    if (!enable && can_stop_trigger(id)) stop_trigger(id, TriggerStopMode::Drain);
    if (auto route = route_for(id); route && !route->closing) {
        if (std::ranges::none_of(route->members, [&](auto flow) { return session_->workflow_enabled(flow); }))
            stop_route(route);
        else show_route_status(*route);
    }
    reconcile_camera_reception();
    return true;
}

// Called by both editors and undo/redo. Project only the enabled bit into
// the live session. Binding changes can invalidate a stream, never install one.
void RunController::refresh_camera_flows(const Solution& draft)
{
    for (const auto& flow : draft.workflows) {
        auto it = flow_flags_.find(flow.id);
        if (it == flow_flags_.end() || it->second != flow.enabled)
            set_workflow_enabled(document_generation(), flow.id, flow.enabled);
    }
    // Resolve the draft once per edit, including before the first publication.
    // Its camera sources affect command availability only, never the live plan.
    std::set<WorkflowId> previous;
    previous.swap(draft_camera_receivers_);
    const auto refresh_commands = qScopeGuard([&] {
        if (previous != draft_camera_receivers_) QTimer::singleShot(0, this, &RunController::changed);
    });
    if (reception_.empty() && std::ranges::none_of(draft.resources, is_camera_resource)) return;
    auto copy = draft;
    auto derived = derive_camera_triggers(copy, registry_);
    // Invalid edits are not installed. A broken unrelated node must not stop
    // the last valid receiver. A removed camera/member still revokes it.
    const bool valid = !std::holds_alternative<Diagnostic>(derived);
    const auto plan = camera_plan(valid ? copy : draft);
    for (const auto& [id, members] : plan)
        draft_camera_receivers_.insert(members.begin(), members.end());
    if (!camera_snapshot_ || reception_.empty() || retiring_) return;
    for (const auto& [id, members] : reception_) {
        if (!valid && std::ranges::find(copy.resources, id, &ResourceDefinition::id) != copy.resources.end()
            && std::ranges::all_of(members, [&](auto flow) { return find_workflow(copy, flow) != nullptr; })) continue;
        if (same_binding(id, members, camera_snapshot_->solution(), copy, plan)) {
            stale_bindings_.erase(id);
            continue;
        }
        if (stale_bindings_.insert(id).second) {
            ++reception_revision_;
            if (auto it = camera_routes_.find(id); it != camera_routes_.end()) stop_route(it->second);
        }
    }
}

void RunController::update_reception_plan()
{
    if (!session_ || !devices_ || retiring_) return;
    auto active = session_->inspect().active;
    if (!active || (camera_snapshot_ && camera_snapshot_->same_capture(*active))) return;
    ++reception_revision_;
    camera_snapshot_ = *active;
    reception_ = camera_plan(active->solution());
    stale_bindings_.clear();
    reception_faults_.clear();
    for (const auto& [id, route] : camera_routes_)
        if (!same_binding(id, route->members, route->snapshot.solution(), active->solution(), reception_))
            stop_route(route);
    for (const auto& flow : active->solution().workflows) {
        const auto [it, inserted] = flow_flags_.try_emplace(flow.id, flow.enabled);
        if (!inserted && it->second != session_->workflow_enabled(flow.id))
            set_workflow_enabled(document_generation(), flow.id, it->second);
    }
    std::erase_if(camera_status_, [this](const auto& state) {
        return !is_camera_receiver(state.first) && !triggers_.contains(state.first);
    });
    if (reception_.empty()) { camera_refresh_.stop(); return; }
    camera_refresh_.start();
    reconcile_camera_reception();
}

void RunController::reconcile_camera_reception()
{
    if (observing_cameras_ || retiring_ || preparing_ || !devices_ || !session_ || !camera_snapshot_ ||
        reception_.empty()) return;
    std::vector<ResourceDefinition> devices;
    for (const auto& device : camera_snapshot_->solution().resources)
        if (reception_.contains(device.id)) devices.push_back(device);
    using StatusMap = std::map<ResourceId, DeviceStatus>;
    observing_cameras_ = true;
    on_worker(this, [owner = devices_, devices = std::move(devices)]() -> Result<StatusMap> {
        StatusMap result;
        for (const auto& device : devices) result.emplace(device.id, owner->status(device));
        return result;
    }, [this, generation = document_generation_, revision = reception_revision_](Result<StatusMap> result) {
        if (generation != document_generation_) return;
        observing_cameras_ = false;
        if (retiring_ || preparing_ || revision != reception_revision_ || !session_) return;
        auto* states = std::get_if<StatusMap>(&result);
        if (!states) { emit operation_failed(std::get<Diagnostic>(result)); return; }
        bool status_changed = false;
        for (const auto& [id, state] : *states) {
            if (!state.acquisition_enabled) reception_faults_.erase(id);
            const auto& members = reception_.at(id);
            const bool enabled = std::ranges::any_of(members, [&](auto flow) { return session_->workflow_enabled(flow); });
            const bool ready = enabled && !stale_bindings_.contains(id) && state.phase == DevicePhase::Connected &&
                state.acquisition_enabled;
            const auto live = camera_routes_.find(id);
            if (live != camera_routes_.end()) {
                if (!ready || live->second->connection != state.camera_generation) stop_route(live->second);
                else if (!live->second->closing && members.size() > 1) {
                    // New all-busy pulses are counted by the collector even
                    // while the reader is waiting to dispatch an older batch.
                    const auto previous = camera_status_[members.front()];
                    show_route_status(*live->second);
                    status_changed |= previous != camera_status_[members.front()];
                }
                continue;
            }
            if (!ready || camera_opening_.contains(id)) continue;
            const auto failed = reception_faults_.find(id);
            if (failed == reception_faults_.end() || failed->second != state.camera_generation)
                start_reception(id, state.camera_generation);
        }
        if (status_changed) emit changed();
    });
}

void RunController::start_reception(ResourceId id, std::uint64_t connection)
{
    const auto members = reception_.at(id);
    const auto snapshot = *camera_snapshot_;
    camera_opening_.insert(id);
    using Stream = std::shared_ptr<CameraTriggerStream>;
    on_worker(this, [session = session_, manager = devices_, snapshot, id, members, connection]() -> Result<Stream> {
        const auto& solution = snapshot.solution();
        const auto device = std::ranges::find(solution.resources, id, &ResourceDefinition::id);
        const auto state = manager->status(*device);
        if (state.phase != DevicePhase::Connected || state.camera_generation != connection || !state.acquisition_enabled)
            return Diagnostic{ErrorCode::SourceCancelled, Severity::Error, {}, "相机接收条件已变化。"};
        if (std::ranges::find(solution.camera_trigger_routes, id, &CameraTriggerRoute::camera) != solution.camera_trigger_routes.end())
            return CameraTriggerStream::open_route(solution, id, session, manager);
        auto control = TriggerControl::start(session, members.front());
        if (auto* d = std::get_if<Diagnostic>(&control)) return *d;
        return CameraTriggerStream::open(solution, members.front(), std::get<std::shared_ptr<TriggerControl>>(control), manager);
    }, [this, generation = document_generation_, revision = reception_revision_, snapshot, id, members, connection](Result<Stream> result) {
        const auto current = generation == document_generation_;
        if (current) camera_opening_.erase(id);
        const bool expected = current && revision == reception_revision_ && !retiring_ && session_ &&
            !stale_bindings_.contains(id) && !camera_routes_.contains(id) &&
            std::ranges::any_of(members, [&](auto member) { return session_->workflow_enabled(member); });
        if (const auto* failure = std::get_if<Diagnostic>(&result)) {
            if (expected && failure->code != ErrorCode::SourceCancelled) {
                reception_faults_[id] = connection;
                for (auto member : members) camera_status_[member] = tr("已连接，开始接收失败 · %1").arg(QString::fromStdString(failure->message));
                emit operation_failed(*failure);
                emit changed();
            }
            return;
        }
        auto stream = std::get<Stream>(std::move(result));
        if (!expected) {
            stream->request_stop();
            QThreadPool::globalInstance()->start([stream] { (void)stream->close(); });
            return;
        }
        auto route = std::make_shared<ArmedCameraRoute>(ArmedCameraRoute{id, std::move(stream), snapshot, members, connection});
        camera_routes_.emplace(id, route);
        subscribe();
        show_route_status(*route);
        next_route_frame(route);
        emit changed();
    });
}

void RunController::show_route_status(const ArmedCameraRoute& route, const QString& ended)
{
    const auto counts = route.stream->statistics();
    const auto summary = tr("收到 %1 · 已受理 %2 · 全忙未检 %3 · 未受理合计 %4 · 缺帧 %5 · 重复 %6")
        .arg(counts.received).arg(counts.accepted).arg(counts.all_busy)
        .arg(counts.rejected).arg(counts.missing).arg(counts.duplicates);
    for (auto id : route.members) {
        const auto state = !ended.isEmpty() ? ended : session_ && session_->workflow_enabled(id) ?
            tr("等待外部信号") : tr("未启用");
        camera_status_[id] = state + QStringLiteral(" · ") + summary + route.last_accepted + route.last_frame;
    }
}

void RunController::next_route_frame(const std::shared_ptr<ArmedCameraRoute>& route)
{
    if (route->closing) { return; }
    // Exactly one worker awaits the next physical frame for this camera. A
    // workflow selection change only switches the status shown in the panel.
    on_worker(this,[stream=route->stream] {
        // An idle hardware line must not occupy the last pool slot needed
        // by the device monitor, a stop request or another camera.
        auto* pool = QThreadPool::globalInstance();
        pool->releaseThread();
        auto restore = qScopeGuard([pool] { pool->reserveThread(); });
        return stream->next();
    },
        [this,route,generation=document_generation_](Result<TriggerReceipt> outcome) {
            if (generation!=document_generation_ || retiring_) { return; }
            const auto entry=camera_routes_.find(route->camera);
            const bool current=entry!=camera_routes_.end() && entry->second==route;
            if (const auto* failure=std::get_if<Diagnostic>(&outcome)) {
                if (current && !route->closing) {
                    const bool stopped = failure->code == ErrorCode::SourceCancelled;
                    stop_route(route, stopped ? QString{} : QString::fromStdString(failure->message));
                    if (!stopped) emit operation_failed(*failure);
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
            if (!current || route->closing) { emit changed(); return; }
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

void RunController::stop_route(std::shared_ptr<ArmedCameraRoute> route, QString fault)
{
    if (route->closing) return;
    route->closing = true;
    route->stream->request_stop();
    if (!fault.isEmpty()) reception_faults_[route->camera] = route->connection;
    const auto ended = fault.isEmpty() ? tr("已停止接收") : std::move(fault);
    show_route_status(*route, ended);
    on_worker(this, [stream = route->stream] { return stream->close(); },
        [this, route, ended, generation = document_generation_](Result<std::monostate> result) {
        if (generation != document_generation_ || retiring_) return;
        auto it = camera_routes_.find(route->camera);
        if (it == camera_routes_.end() || it->second != route) return;
        // Closing accounts for any in-flight frame and undispatched batches.
        if (reception_.contains(route->camera) && reception_.at(route->camera) == route->members)
            show_route_status(*route, ended);
        camera_routes_.erase(it);
        if (auto* error = std::get_if<Diagnostic>(&result)) emit operation_failed(*error);
        reconcile_camera_reception();
        emit changed();
    });
}
} // namespace visionpro::ui
