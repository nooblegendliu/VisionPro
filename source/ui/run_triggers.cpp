#include "run_controller.hpp"
#include "background_result.hpp"
#include "image_source_fields.hpp"

namespace visionpro::ui {
namespace {
using namespace core;
using namespace workflow;
using namespace infrastructure;
using Clock = std::chrono::steady_clock;

struct TriggerSource {
    std::shared_ptr<TriggerControl> control;
    std::shared_ptr<CameraTriggerStream> camera;
    std::shared_ptr<ImageDirectoryTrigger> directory;
    std::optional<CameraTriggerRoute> route;
    std::optional<ConfigSnapshot> capture;
};

constexpr std::uint32_t local_interval_ms = 100;

bool local_source(const Workflow& flow)
{
    return std::ranges::any_of(flow.nodes, [](const Node& node) {
        return node.enabled && is_image_source(&node) && source_enum(node, "source_type", "Local") == "Local";
    });
}

QString camera_summary(const QString& state, const CameraTriggerStream& stream, const QString& last_frame = {})
{
    const auto stats = stream.statistics();
    return QStringLiteral("Camera %1 · received %2 · accepted %3 · rejected %4 · missing %5 · duplicates %6")
        .arg(state).arg(stats.received).arg(stats.accepted).arg(stats.rejected).arg(stats.missing).arg(stats.duplicates) + last_frame;
}

Result<TriggerSource> arm(std::shared_ptr<WorkflowSession> session, const Solution& draft,
    const RunDocument& document, WorkflowId id)
{
    if (!supports_solution_format(draft.format_version) || (document.source && !document.source->can_save())) {
        return Diagnostic{ErrorCode::UnsupportedSolutionContent, Severity::Error, {}, "This solution cannot be armed for triggers."};
    }
    if (document.source && draft.id != document.source->solution().id) {
        return Diagnostic{ErrorCode::ResultIdentityMismatch, Severity::Error, {}, "The trigger draft and source document differ."};
    }
    auto resources = document.source ? FileResourceProvider::create(draft, document.source->directory(), document.source->resource_roots(), document.archives, document.devices)
        : FileResourceProvider::create(draft, document.directory, document.roots, document.archives, document.devices);
    if (auto* failure = std::get_if<Diagnostic>(&resources)) { return std::move(*failure); }
    auto provider = std::get<std::shared_ptr<FileResourceProvider>>(std::move(resources));
    auto base = session->inspect().active;
    auto published = base ? session->publish(*base, draft, std::move(provider)) : session->activate(draft, std::move(provider));
    if (auto* failure = std::get_if<Diagnostic>(&published)) { return std::move(*failure); }
    const auto* flow = find_workflow(draft, id);
    if (!flow) { return Diagnostic{ErrorCode::InvalidRunRequest, Severity::Error, {}, "Unknown trigger workflow."}; }
    TriggerSource source;
    for (const auto& route : draft.camera_trigger_routes) {
        if (std::ranges::find(route.workflows,id) == route.workflows.end()) { continue; }
        auto stream = CameraTriggerStream::open_route(draft,route.camera,session,document.devices);
        if (auto* failure = std::get_if<Diagnostic>(&stream)) { return *failure; }
        source.camera = std::get<std::shared_ptr<CameraTriggerStream>>(std::move(stream));
        source.route = route;
        source.capture=std::get<ConfigSnapshot>(published);
        return source;
    }
    if (ImageDirectoryTrigger::configured(*flow)) {
        auto directory = ImageDirectoryTrigger::open(session, id);
        if (auto* failure = std::get_if<Diagnostic>(&directory)) { return *failure; }
        source.directory = std::get<std::shared_ptr<ImageDirectoryTrigger>>(std::move(directory));
    }
    if (!flow->trigger && source.directory) { source.control = source.directory->control(); }
    else {
        auto control = flow->trigger ? TriggerControl::start(session, id)
            : TriggerControl::start_local(session, std::get<ConfigSnapshot>(published).identity(), id, local_interval_ms);
        if (auto* failure = std::get_if<Diagnostic>(&control)) { return *failure; }
        source.control = std::get<std::shared_ptr<TriggerControl>>(std::move(control));
    }
    if (flow && flow->trigger && flow->trigger->camera) {
        auto camera = CameraTriggerStream::open(draft, id, source.control, document.devices);
        if (auto* failure = std::get_if<Diagnostic>(&camera)) { return std::move(*failure); }
        source.camera = std::get<std::shared_ptr<CameraTriggerStream>>(std::move(camera));
    }
    return source;
}
} // namespace

RunController::~RunController()
{
    cancel_installed_document();
    if (solution_stop_) { solution_stop_->request_stop(); }
    disarm_triggers();
    for (const auto& [id, route] : camera_routes_) {
        QThreadPool::globalInstance()->start([stream=route->stream] { (void)stream->close(); });
    }
    for (auto& [id, source] : triggers_) {
        if (source.camera) {
            QThreadPool::globalInstance()->start([camera = std::move(source.camera)] { (void)camera->close(); });
        }
    }
}

void RunController::disarm_triggers()
{
    stop_communication_events();
    for (const auto& [id,route] : camera_routes_) { route->closing = true; route->stream->request_stop(); }
    for (auto& item : triggers_) {
        auto& source = item.second;
        source.stopping = true;
        if (source.timer) { source.timer->stop(); }
        if (source.directory_timer) { source.directory_timer->stop(); }
        if (source.directory) { source.directory->control()->disarm(); }
        if (source.camera) { source.camera->request_stop(); }
        // Revoke callbacks before exposing another document. The session
        // close worker drains any requests admitted before this point.
        source.control->disarm();
    }
}

bool RunController::can_arm_trigger(const Workflow& flow) const
{
    return station_phase_ == StationPhase::Idle && !preparing_ && !retiring_ && !continuous_
        && flow.enabled && (flow.trigger || local_source(flow)) && !triggers_.contains(flow.id)
        && !route_for(flow.id) && (!flow.trigger || !flow.trigger->camera || !camera_routes_.contains(flow.trigger->camera->device));
}

bool RunController::can_stop_trigger(WorkflowId id) const
{
    if (auto route=route_for(id)) { return !route->closing && route->armed.contains(id); }
    auto found = triggers_.find(id);
    return found != triggers_.end() && !found->second.stopping;
}

bool RunController::can_send_frame(WorkflowId id) const
{
    auto found = triggers_.find(id);
    return found != triggers_.end() && !found->second.camera && !found->second.timer
        && (!found->second.directory || found->second.control != found->second.directory->control())
        && !found->second.dispatching && !found->second.stopping;
}

std::vector<std::pair<WorkflowId,QString>> RunController::armed_camera_flows(ResourceId camera) const
{
    std::vector<std::pair<WorkflowId,QString>> result;
    const auto route=camera_routes_.find(camera);
    if (route!=camera_routes_.end() && !route->second->closing) {
        for (auto id:route->second->members) {
            if (!route->second->armed.contains(id)) continue;
            if (auto* flow=find_workflow(route->second->snapshot.solution(),id))
                result.emplace_back(id,QString::fromStdString(flow->name));
        }
    }
    for (const auto& [id,source]:triggers_) {
        if (source.camera_device==camera && !source.stopping)
            result.emplace_back(id,source.workflow_name);
    }
    return result;
}

QString RunController::trigger_status(WorkflowId id) const
{
    if (auto route=route_for(id)) {
        const auto* flow=find_workflow(route->snapshot.solution(),id);
        return flow && !flow->enabled ? tr("未启用") : route->closing || route->draining.contains(id) ? tr("正在停止")
            : route->armed.contains(id) ? tr("已布防 · 顺序分派") : tr("本流程已撤防");
    }
    const auto found = triggers_.find(id);
    if (found == triggers_.end()) { return tr("未启动"); }
    return found->second.stopping ? tr("正在停止") : tr("已启动");
}

QString RunController::camera_status(WorkflowId id) const
{
    const auto status=camera_status_.find(id);
    QString text=status==camera_status_.end() ? QString{} : status->second;
    const auto route=route_for(id);
    const auto entry=triggers_.find(id);
    const auto stream=route ? route->stream : entry!=triggers_.end() ? entry->second.camera : nullptr;
    if (stream) {
        const auto state=stream->statistics();
        if(state.buffer_capacity){
            text+=tr("\n软件缓存峰值 %1 / %2 · 满载未受理 %3").arg(state.buffer_peak).arg(state.buffer_capacity).arg(state.capacity_hits);
            if(state.last_capacity_frame)text+=tr(" · 最近未受理帧 %1").arg(*state.last_capacity_frame);
            if(state.last_full_frame)text+=tr(" · 达到上限 %1 次，最近帧 %2").arg(state.reached_capacity).arg(*state.last_full_frame);
        }
        if (state.batch_target>1) {
            text+=tr("\n本批已收 %1 / %2 · 待交付 %3 · 已受理 %4 · 未检 %5")
                .arg(state.collecting).arg(state.batch_target).arg(state.ready).arg(state.accepted).arg(state.rejected);
            if (!state.skipped_batches.empty()) {
                QStringList ranges;
                for (const auto& span:state.skipped_batches) ranges << (span.first==span.last ? QString::number(span.first)
                    : QStringLiteral("%1–%2").arg(span.first).arg(span.last));
                text+=tr("\n未交付帧号 %1").arg(ranges.join(QStringLiteral(", ")));
            }
        }
    }
    return text;
}

void RunController::arm_trigger(Solution draft, RunDocument document, WorkflowId id)
{
    const auto* flow = find_workflow(draft, id);
    if (!flow || !can_arm_trigger(*flow) || !ensure_session()) { return; }
    std::vector<WorkflowId> members;
    for (const auto& route : draft.camera_trigger_routes) {
        if (std::ranges::find(route.workflows,id)==route.workflows.end()) { continue; }
        if (std::ranges::any_of(route.workflows,[&](auto target) { return triggers_.contains(target) || route_for(target); })) {
            emit operation_failed(Diagnostic{ErrorCode::InvalidState,Severity::Error,{},"路由包含已布防的流程，请先停止原触发源。"});
            return;
        }
        members=route.workflows;
    }
    document.archives = archives_;
    document.devices = devices_;
    const auto configuration = flow->trigger;
    const auto order = camera_route_order(draft,id);
    if (!order.isEmpty()) {
        const auto notice=tr("正在按顺序布防 · %1").arg(order);
        for (const auto target : members) { camera_status_[target]=notice; }
        emit trigger_notice(notice);
    } else if (configuration && configuration->camera) { camera_status_[id] = QStringLiteral("Opening camera…"); }
    else { camera_status_.erase(id); }
    preparing_ = true;
    emit changed();
    const auto edit_generation = document.edit_generation;
    const auto workflow_name=QString::fromStdString(flow->name);
    on_worker(this, [session = session_, draft = std::move(draft), document = std::move(document), id] {
        return arm(session, draft, document, id);
    }, [this, configuration, workflow_name, id, edit_generation,members=std::move(members)](Result<TriggerSource> result) {
        preparing_ = false;
        if (const auto* failure = std::get_if<Diagnostic>(&result)) {
            if (retiring_) { close_session(); return; }
            if (!members.empty()) {
                const auto status=tr("路由未布防 · %1").arg(QString::fromStdString(failure->message));
                for (auto candidate : members) { camera_status_[candidate]=status; }
            } else if (configuration && configuration->camera) { camera_status_[id] = QStringLiteral("Camera fault · %1").arg(QString::fromStdString(failure->message)); }
            emit operation_failed(*failure);
        } else {
            auto opened = std::get<TriggerSource>(std::move(result));
            if (opened.route) {
                const auto& snapshot = *opened.capture;
                auto ordered_members = std::move(opened.route->workflows);
                const auto armed = opened.camera->armed_candidates();
                auto route = std::make_shared<ArmedCameraRoute>(ArmedCameraRoute{opened.route->camera,std::move(opened.camera),
                    snapshot,std::move(ordered_members),std::set<WorkflowId>(armed.begin(),armed.end())});
                camera_routes_.emplace(route->camera,route);
                if (retiring_) { disarm_triggers(); close_session(); return; }
                subscribe();
                emit snapshot_published(snapshot.identity(),edit_generation);
                show_route_status(*route);
                emit trigger_notice(tr("已完成路由布防 · %1").arg(camera_route_order(snapshot.solution(),id)));
                next_route_frame(route);
                emit changed();
                return;
            }
            auto& source = triggers_[id];
            source.control = std::move(opened.control);
            source.camera = std::move(opened.camera);
            if (source.camera && configuration && configuration->camera) {
                source.camera_device=configuration->camera->device;
                source.workflow_name=workflow_name;
            }
            source.directory = std::move(opened.directory);
            if (retiring_) { disarm_triggers(); close_session(); return; }
            if (const auto snapshot = session_->inspect().active) {
                emit snapshot_published(snapshot->identity(), edit_generation);
            }
            if (source.directory) {
                source.directory_timer = std::make_unique<QChronoTimer>(std::chrono::milliseconds{150});
                source.directory_timer->setSingleShot(true);
                connect(source.directory_timer.get(), &QChronoTimer::timeout, this, [this, id] { poll_directory(id); });
                source.directory_timer->start();
            }
            if (configuration ? configuration->mode == TriggerMode::Continuous : !source.directory) {
                source.timer = std::make_unique<QChronoTimer>(std::chrono::milliseconds{configuration ? configuration->interval_ms : local_interval_ms});
                source.timer->setTimerType(Qt::PreciseTimer);
                source.timer->setSingleShot(true);
                connect(source.timer.get(), &QChronoTimer::timeout, this, [this, id] { dispatch_trigger(id, {}); });
                source.timer->start();
            }
            subscribe();
            emit trigger_notice(configuration ? tr("已启动触发源 %1").arg(QString::fromUtf8(configuration->source.text()))
                : (source.directory ? tr("已启动订阅目录监听") : tr("已启动本地图像连续执行")));
            if (source.camera) {
                camera_status_[id] = camera_summary(QStringLiteral("armed"), *source.camera);
                dispatch_trigger(id, {});
            }
        }
        emit changed();
    });
}

void RunController::send_frame(WorkflowId id, std::int64_t frame)
{
    if (can_send_frame(id)) { dispatch_trigger(id, frame); }
}

void RunController::poll_directory(WorkflowId id)
{
    auto it = triggers_.find(id);
    if (it == triggers_.end() || it->second.stopping || !it->second.directory) { return; }
    const auto stream = it->second.directory;
    on_worker(this, [stream] { return stream->poll(); },
        [this, id, stream, generation = document_generation_](Result<std::optional<TriggerReceipt>> result) {
            if (generation != document_generation_) { return; }
            auto current = triggers_.find(id);
            if (const auto* event = std::get_if<std::optional<TriggerReceipt>>(&result); event && *event) {
                record_submission((*event)->submission, RunOrigin::Trigger, tr("订阅目录变更").toStdString());
                emit changed();
            }
            if (current == triggers_.end() || current->second.directory != stream || current->second.stopping) { return; }
            if (const auto* error = std::get_if<Diagnostic>(&result)) {
                stop_trigger(id, TriggerStopMode::Drain);
                emit operation_failed(*error);
            } else { current->second.directory_timer->start(); }
        });
}

void RunController::dispatch_trigger(WorkflowId id, std::optional<std::int64_t> frame)
{
    auto it = triggers_.find(id);
    if (it == triggers_.end() || it->second.dispatching || it->second.stopping) { return; }
    auto& source = it->second;
    source.dispatching = true;
    const auto control = source.control;
    const auto camera = source.camera;
    const auto generation = document_generation_;
    const auto now = Clock::now();
    if (!camera) { emit changed(); }
    on_worker(this, [control, camera, frame, now]() -> Result<std::optional<TriggerReceipt>> {
        if (camera) {
            auto receipt = camera->next();
            if (auto* failure = std::get_if<Diagnostic>(&receipt)) { return std::move(*failure); }
            return std::optional{std::get<TriggerReceipt>(std::move(receipt))};
        }
        if (frame) { return std::optional{control->external(*frame)}; }
        return control->tick(now);
    }, [this, generation, id, control](Result<std::optional<TriggerReceipt>> result) {
        if (generation != document_generation_) { return; }
        auto current = triggers_.find(id);
        if (current == triggers_.end() || current->second.control != control) {
            // Preserve an admitted run even if the user has since disarmed
            // this entry. Its callback cannot change the new source's status.
            const auto* receipt = std::get_if<std::optional<TriggerReceipt>>(&result);
            if (receipt && *receipt && std::holds_alternative<RunHandle>((*receipt)->submission)) {
                record_submission((*receipt)->submission, RunOrigin::Trigger);
                emit changed();
            }
            return;
        }
        auto& armed = current->second;
        armed.dispatching = false;
        if (armed.timer && !armed.stopping) {
            if (control->accepting()) { armed.timer->start(); }
            else { stop_trigger(id, TriggerStopMode::Drain); }
        }
        if (const auto* failure = std::get_if<Diagnostic>(&result)) {
            if (armed.stopping) { return; }
            if (armed.camera) {
                armed.camera_fault = QString::fromStdString(failure->message);
                stop_trigger(id, TriggerStopMode::Drain);
            }
            emit operation_failed(*failure);
        } else if (const auto& receipt = std::get<std::optional<TriggerReceipt>>(result)) {
            const auto* handle = std::get_if<RunHandle>(&receipt->submission);
            if (const auto& camera = receipt->camera) {
                const auto number = [](auto value) { return value ? QString::number(*value) : QStringLiteral("unknown"); };
                armed.camera_last_frame = QStringLiteral("\nFrame %1 · device frame %2 · host capture %3 µs · timestamp %4 · device ticks %5 at %6 Hz")
                    .arg(receipt->frame).arg(number(camera->device_frame_number)).arg(camera->capture_duration.count())
                    .arg(QString::fromStdString(camera->timestamp_source), number(camera->device_ticks), number(camera->tick_frequency_hz));
            }
            auto description = QStringLiteral("%1 · %2 = %3").arg(QString::fromUtf8(receipt->trigger.source.text()),
                QString::fromUtf8(receipt->frame_input.text())).arg(receipt->frame);
            if (const auto& key = receipt->correlation) {
                description += QStringLiteral(" · %1 / %2").arg(QString::fromUtf8(key->domain().text()), QString::fromUtf8(key->key()));
            }
            record_submission(receipt->submission, RunOrigin::Trigger, (description + QStringLiteral(" · ")).toStdString());
            if (handle) {
                emit trigger_notice(description + (handle->admission() == RunAdmission::Queued
                    ? QStringLiteral(" · Queued") : QStringLiteral(" · Accepted")));
            }
        }
        current = triggers_.find(id);
        if (current != triggers_.end() && current->second.control == control && current->second.camera && !current->second.stopping) {
            camera_status_[id] = camera_summary(QStringLiteral("armed"), *current->second.camera, current->second.camera_last_frame);
            dispatch_trigger(id, {});
        }
        emit changed();
    });
}

void RunController::stop_trigger(WorkflowId id, TriggerStopMode mode)
{
    if (!can_stop_trigger(id)) { return; }
    ++stop_generation_;
    if (auto route=route_for(id)) { stop_route(route,id,mode); return; }
    auto& source = triggers_.at(id);
    source.stopping = true;
    if (source.timer) { source.timer->stop(); }
    if (source.directory_timer) { source.directory_timer->stop(); }
    const auto directory = source.directory;
    if (directory) { directory->control()->disarm(); }
    const auto control = source.control;
    const auto camera = source.camera;
    if (camera) {
        camera->request_stop();
        camera_status_[id] = camera_summary(source.camera_fault.isEmpty() ? QStringLiteral("stopping")
            : QStringLiteral("fault · %1").arg(source.camera_fault), *camera, source.camera_last_frame);
    }
    // Seal admission synchronously, without waiting for preflight or cleanup.
    control->disarm();
    emit changed();
    on_worker(this, [control, mode, camera, directory, archives=archives_]() -> Result<RunWaitOutcome> {
        const auto closed = camera ? camera->close() : Result<std::monostate>{std::monostate{}};
        auto stopped = control->stop(mode, Clock::time_point::max());
        if (directory && directory->control() != control) {
            auto done = directory->control()->stop(mode, Clock::time_point::max());
            if (const auto* failure = std::get_if<Diagnostic>(&done)) { return *failure; }
        }
        if (const auto* failure = std::get_if<Diagnostic>(&closed)) { return *failure; }
        if (archives && !std::holds_alternative<Diagnostic>(stopped)) {
            auto flushed = archives->flush();
            if (const auto* error = std::get_if<Diagnostic>(&flushed)) { return *error; }
        }
        return stopped;
    }, [this, control, id, generation = document_generation_](Result<RunWaitOutcome> result) {
        if (generation != document_generation_) { return; }
        const auto it = triggers_.find(id);
        if (it == triggers_.end() || it->second.control != control) { return; }
        if (it->second.camera) {
            auto state = QStringLiteral("stopped");
            if (!it->second.camera_fault.isEmpty()) { state += QStringLiteral(" · fault · ") + it->second.camera_fault; }
            if (const auto* failure = std::get_if<Diagnostic>(&result)) {
                state += QStringLiteral(" · stop fault · ") + QString::fromStdString(failure->message);
            }
            camera_status_[id] = camera_summary(state, *it->second.camera, it->second.camera_last_frame);
        }
        triggers_.erase(it);
        if (const auto* failure = std::get_if<Diagnostic>(&result)) { emit operation_failed(*failure); }
        else { emit trigger_notice(QStringLiteral("Trigger stopped. Accepted runs have finished cleanup.")); }
        emit changed();
    });
}

} // namespace visionpro::ui
