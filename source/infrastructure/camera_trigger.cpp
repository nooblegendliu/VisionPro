#include <visionpro/infrastructure/camera_trigger.hpp>
#include <visionpro/infrastructure/camera.hpp>
#include <visionpro/infrastructure/solution_devices.hpp>
#include <visionpro/infrastructure/camera_trigger_route.hpp>
#include <visionpro/core/id_factory.hpp>
#include <visionpro/core/runtime_id_factory.hpp>
#include <visionpro/core/schema_id_factory.hpp>

#include <algorithm>
#include <limits>
#include <condition_variable>
#include <deque>
#include <thread>
#include <mutex>

namespace visionpro::infrastructure {
namespace {
using namespace core;
using namespace workflow;
Diagnostic error(ErrorCode code, std::string message)
{ return {code, Severity::Error, {}, std::move(message)}; }

std::optional<std::uint64_t> forward_distance(std::uint64_t previous, std::uint64_t now)
{
    if (previous <= UINT32_MAX && now <= UINT32_MAX) {
        // A 32-bit serial number is unambiguously newer only in the next half
        // of the ring. This applies on both sides of zero, even when now > previous.
        const auto delta = static_cast<std::uint32_t>(now - previous);
        if (delta == 0 || delta >= (std::uint32_t{1} << 31)) { return {}; }
        return delta;
    }
    if (now <= previous) { return {}; }
    return now - previous;
}
}

struct CameraTriggerStream::Impl {
    WorkflowTrigger entry;
    CorrelationDomainId domain;
    CameraStreamId stream;
    std::vector<std::shared_ptr<TriggerControl>> controls;
    std::shared_ptr<CameraLease> device;
    CameraAcquisitionSettings acquisition;
    std::stop_source stop{};
    std::mutex reader{}, counts{};
    CameraStreamStatistics statistics{};
    std::optional<std::uint64_t> previous_device_frame{};
    std::optional<Diagnostic> close_failure{};
    std::optional<CameraTriggerRoute> route{};
    std::weak_ptr<WorkflowSession> session{};
    std::optional<ConfigSnapshot> original{};
    std::optional<SnapshotIdentity> checked{}; // Only the reader calls current_route().
    std::mutex admission_gate{};
    bool stopping{};
    struct TimedFrame {
        CameraFrame frame;
        std::chrono::microseconds duration;
        CameraFrameAdmission admission;
    };
    CameraSetup setup{};
    std::mutex batches{};
    std::condition_variable_any changed{};
    std::deque<TimedFrame> collecting{}, ready{};
    bool sealed{}, delivering{}, awaiting_route{};
    std::chrono::steady_clock::time_point deadline{};
    std::optional<Diagnostic> batch_error{};
    std::optional<RunHandle> previous_run{};
    std::jthread collector{};
    bool batched() const { return acquisition.mode==CameraMode::Hardware && setup.batch_size>1; }
    Result<TimedFrame> capture(std::chrono::milliseconds timeout) {
        const auto begin=std::chrono::steady_clock::now();
        // Older external entries may issue a software trigger through a
        // single-camera stream. Apply the same command gate as a source node.
        const auto& control=controls.front();
        std::optional<CameraFrameAdmission> requested;
        std::function<bool()> enabled;
        if (acquisition.mode!=CameraMode::Hardware) {
            requested=control->camera_admission();
            if (!requested || !(requested->generations.front()&1u)) {
                return error(ErrorCode::SourceCancelled,"流程已禁用，取图请求已取消。");
            }
            enabled=[control,identity=requested->snapshot,generation=requested->generations.front()] {
                const auto current=control->camera_admission();
                return current && current->snapshot==identity && current->generations.front()==generation;
            };
        }
        auto result=device->capture(entry.camera->coordinate_frame,acquisition.mode,timeout,stop.get_token(),{},std::move(enabled));
        if (auto* d=std::get_if<Diagnostic>(&result)) return *d;
        const auto duration=std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now()-begin);
        auto admission=requested ? std::move(requested) : control->camera_admission(
            route ? std::span<const WorkflowId>(route->workflows) : std::span<const WorkflowId>{});
        if (!admission) return error(ErrorCode::SourceCancelled,"相机接收所属的方案已关闭。");
        return TimedFrame{std::get<CameraFrame>(std::move(result)),duration,std::move(*admission)};
    }
    // Adjacent rejected frame IDs can share one trace entry.
    void skipped(const CameraFrame& frame) {
        const auto n=frame.image.frame->sequence;
        auto& log=statistics.skipped_batches;
        if (!log.empty() && log.back().last+1==n) log.back().last=n;
        else log.push_back({n,n});
        ++statistics.rejected;
    }
    bool note(const CameraFrame& frame) {
        ++statistics.received;
        if (acquisition.mode!=CameraMode::Single && frame.device_frame_number && previous_device_frame) {
            const auto distance=forward_distance(*previous_device_frame,*frame.device_frame_number);
            if (!distance) { ++statistics.duplicates; return false; }
            statistics.missing+=*distance-1;
        }
        previous_device_frame=frame.device_frame_number;
        return true;
    }
    void seal() {
        sealed=true;
        if (!delivering && ready.empty()) { ready.swap(collecting); sealed=false; }
        changed.notify_all();
    }
    void clear_batches() {
        std::lock_guard lock(batches);
        std::lock_guard count(counts);
        for (const auto& item:ready) skipped(item.frame);
        for (const auto& item:collecting) skipped(item.frame);
        ready.clear(); collecting.clear(); sealed=false;
    }
    // Called with both batch and counter locks. A toggle cannot let the old
    // partial batch fill the new one, or erase another flow's usable frames.
    void discard_expired(const CameraFrameAdmission& now) {
        const auto* last=!collecting.empty() ? &collecting.back() : !ready.empty() ? &ready.back() : nullptr;
        if (!last || (last->admission.snapshot==now.snapshot && last->admission.generations==now.generations)) return;
        const auto expired=[&](const TimedFrame& item) {
            if (item.admission.snapshot==now.snapshot) {
                for (std::size_t i=0;i<now.generations.size();++i) {
                    if ((now.generations[i]&1u) && item.admission.generations[i]==now.generations[i]) return false;
                }
            }
            skipped(item.frame);
            return true;
        };
        std::erase_if(ready,expired);
        std::erase_if(collecting,expired);
        if (collecting.empty()) sealed=false;
    }
    void collect() {
        using namespace std::chrono;
        while (!stop.stop_requested()) {
            auto wait=acquisition.timeout;
            {
                std::lock_guard lock(batches);
                if (!sealed && !collecting.empty()) {
                    const auto left=ceil<milliseconds>(deadline-steady_clock::now());
                    if (left<=milliseconds::zero()) seal();
                    else wait=std::min(wait,left);
                }
            }
            auto result=capture(wait);
            const auto now=steady_clock::now();
            std::lock_guard lock(batches);
            if (auto* d=std::get_if<Diagnostic>(&result)) {
                if (d->code==ErrorCode::SourceTimedOut && !stop.stop_requested()) {
                    if (!collecting.empty() && now>=deadline && !sealed) seal();
                    continue;
                }
                batch_error=*d; changed.notify_all(); break;
            }
            auto next=std::get<TimedFrame>(std::move(result));
            if (!sealed && !collecting.empty() && now>=deadline) seal();
            {
                std::lock_guard count(counts);
                const bool ordered=note(next.frame);
                discard_expired(next.admission);
                if (std::ranges::none_of(next.admission.generations,[](auto generation){return (generation&1u)!=0;})) {
                    skipped(next.frame); continue;
                }
                // A new physical pulse with no idle receiver is uninspected.
                // Already buffered members of a burst keep their place.
                if (ordered && route && std::ranges::none_of(next.admission.idle, [](auto idle){ return idle != 0; })) {
                    ++statistics.all_busy;
                    skipped(next.frame);
                    continue;
                }
                const auto occupied=ready.size()+collecting.size()+awaiting_route;
                if(ordered && statistics.buffer_capacity && occupied>=statistics.buffer_capacity){
                    ++statistics.capacity_hits;statistics.last_capacity_frame=next.frame.device_frame_number.value_or(next.frame.image.frame->sequence);
                    skipped(next.frame);continue;
                }
                if (!ordered || sealed || stop.stop_requested()) { skipped(next.frame); continue; }
                statistics.buffer_peak=std::max(statistics.buffer_peak,occupied+1);
                if (occupied+1==statistics.buffer_capacity) {
                    ++statistics.reached_capacity;
                    statistics.last_full_frame=next.frame.device_frame_number.value_or(next.frame.image.frame->sequence);
                }
            }
            if (collecting.empty()) deadline=now+setup.batch_wait;
            collecting.push_back(std::move(next));
            if (collecting.size()>=static_cast<std::size_t>(setup.batch_size)) seal();
        }
    }
    Result<TimedFrame> next_batch() {
        if (!collector.joinable()) {
            collector=std::jthread([this] {
                try { collect(); }
                catch (...) {
                    std::lock_guard lock(batches);
                    batch_error=error(ErrorCode::ExecutionBoundaryFailure,"相机批次采集失败。"); changed.notify_all();
                }
            });
        }
        if (previous_run) {
            while (!stop.stop_requested()) {
                auto result=previous_run->wait(RunWaitTarget::Quiescence,std::chrono::steady_clock::now()+std::chrono::milliseconds(25));
                if (auto* failure=std::get_if<Diagnostic>(&result)) return *failure;
                if (std::get<RunWaitResult>(result).outcome==RunWaitOutcome::Satisfied) break;
                std::lock_guard lock(batches);
                if (batch_error) return *batch_error;
            }
            previous_run.reset();
        }
        std::unique_lock lock(batches);
        if (ready.empty()) delivering=false;
        changed.wait(lock,stop.get_token(),[&]{ return !ready.empty() || sealed || batch_error; });
        if (batch_error) return *batch_error;
        if (stop.stop_requested()) return error(ErrorCode::SourceCancelled,"条件触发已停止。");
        if (ready.empty()) { ready.swap(collecting); sealed=false; }
        delivering=true;
        awaiting_route=route.has_value();
        auto next=std::move(ready.front()); ready.pop_front();
        return next;
    }
    Result<std::monostate> wait_for_candidate(const CameraFrameAdmission& captured) {
        // The reader owns this frame until its final admission. The collector
        // keeps observing new pulses, including ones skipped while all are busy.
        while (!stop.stop_requested()) {
            if (!device->while_stream_current([] {}))
                return error(ErrorCode::SourceCancelled, "等待批次分派时相机连接已失效。");
            const auto current=controls.front()->camera_admission(route->workflows);
            if (!current || current->snapshot!=captured.snapshot) break;
            bool eligible=false;
            for (std::size_t i=0;i<current->generations.size();++i) {
                if (!(current->generations[i]&1u) || current->generations[i]!=captured.generations[i]) continue;
                if (current->idle[i]) return std::monostate{};
                eligible=true;
            }
            // Normal dispatch records an obsolete snapshot or expired enable
            // generation without handing the frame to a newly enabled flow.
            if (!eligible) break;
            std::unique_lock lock(batches);
            changed.wait_for(lock,stop.get_token(),std::chrono::milliseconds(5),[&]{return batch_error.has_value();});
            if (batch_error) return *batch_error;
        }
        if (stop.stop_requested()) return error(ErrorCode::SourceCancelled,"条件触发已停止。");
        return std::monostate{};
    }
    void configure(const ResourceDefinition& definition) {
        const auto decoded=camera_base_settings(definition);
        if (auto* b=std::get_if<std::optional<CameraBaseSettings>>(&decoded); b && *b) setup=(**b).setup;
        statistics.buffer_capacity=setup.profile.buffer_capacity;
        if (batched()) statistics.batch_target=static_cast<std::size_t>(setup.batch_size);
    }
    std::optional<SnapshotIdentity> current_route() {
        const auto owner = session.lock();
        if (!owner || !route || !original) { return {}; }
        const auto progress = owner->inspect();
        if (!progress.active || progress.status != WorkflowSessionStatus::Active ||
            progress.active->identity().session != original->identity().session) { return {}; }
        if (checked==progress.active->identity() || progress.active->same_capture(*original)) { return progress.active->identity(); }
        const auto& old = original->solution();
        const auto& now = progress.active->solution();
        if (std::ranges::find(now.camera_trigger_routes,*route) == now.camera_trigger_routes.end()) { return {}; }
        const auto before = std::ranges::find(old.resources,route->camera,&ResourceDefinition::id);
        const auto after = std::ranges::find(now.resources,route->camera,&ResourceDefinition::id);
        if (after == now.resources.end() || before == old.resources.end() || before->kind!=after->kind ||
            !same_camera_capture_config(*before,*after)) { return {}; }
        for (const auto flow : route->workflows) {
            const auto* a = find_workflow(old,flow);
            const auto* b = find_workflow(now,flow);
            if (!a || !b || a->trigger != b->trigger) { return {}; }
        }
        checked=progress.active->identity(); return checked;
    }
};

CameraTriggerStream::CameraTriggerStream(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
CameraTriggerStream::~CameraTriggerStream() { (void)close(); }

Result<std::shared_ptr<CameraTriggerStream>> CameraTriggerStream::open(const Solution& solution, WorkflowId id,
    std::shared_ptr<TriggerControl> control, std::shared_ptr<SolutionDevices> devices)
{
    const auto* flow = find_workflow(solution, id);
    if (!control || !flow || !flow->trigger || !flow->trigger->camera) {
        return error(ErrorCode::InvalidRunRequest, "相机接收需要有效的触发入口。");
    }
    const auto& entry = *flow->trigger;
    for (const auto& r : solution.camera_trigger_routes) {
        if (r.camera == entry.camera->device && std::ranges::find(r.workflows,id) != r.workflows.end()) {
            return error(ErrorCode::InputUnavailable, "此相机由多个流程共享，不能重复创建接收任务。");
        }
    }
    const auto resource = std::ranges::find(solution.resources, entry.camera->device, &ResourceDefinition::id);
    if (resource == solution.resources.end()) { return error(ErrorCode::ResourceNotFound, "Camera resource is absent."); }
    if (!control->matches_camera(id, entry, *resource)) { return error(ErrorCode::ResultIdentityMismatch, "相机来源与生效的流程入口不符。"); }
    auto domain = SchemaIdFactory::parse<CorrelationDomainId>(entry.source.text());
    if (auto* failure = std::get_if<Diagnostic>(&domain)) { return *failure; }
    auto stream = IdFactory::generate<CameraStreamId>();
    if (auto* failure = std::get_if<Diagnostic>(&stream)) { return *failure; }
    CameraAcquisitionSettings acquisition{entry.camera->mode, std::chrono::milliseconds{entry.camera->timeout_ms}};
    if (entry.camera->settings_from_device) {
        auto settings = camera_acquisition_settings(*resource);
        if (auto* failure = std::get_if<Diagnostic>(&settings)) { return *failure; }
        const auto& selected = std::get<std::optional<CameraAcquisitionSettings>>(settings);
        if (!selected) { return error(ErrorCode::InvalidResource, "This camera entry requires acquisition settings on its solution camera."); }
        acquisition = *selected;
    }
    if(!devices)return error(ErrorCode::InvalidState,"相机接收需要当前方案的设备管理器。");
    const auto admission=control->camera_admission();
    if (!admission || !(admission->generations.front()&1u)) {
        return error(ErrorCode::InputUnavailable,"目标流程未启用，不能启动相机接收。");
    }
    auto lease = devices->camera_stream(*resource,admission->snapshot);
    if (auto* failure = std::get_if<Diagnostic>(&lease)) { return *failure; }
    std::unique_ptr<Impl> impl(new Impl{entry, std::get<CorrelationDomainId>(domain), std::get<CameraStreamId>(stream),
        {std::move(control)}, std::get<std::shared_ptr<CameraLease>>(std::move(lease)), acquisition});
    impl->configure(*resource);
    return std::shared_ptr<CameraTriggerStream>(new CameraTriggerStream(std::move(impl)));
}

Result<std::shared_ptr<CameraTriggerStream>> CameraTriggerStream::open_route(const Solution& solution, ResourceId camera,
    std::shared_ptr<WorkflowSession> session, std::shared_ptr<SolutionDevices> devices)
{
    const auto issue = [&](ErrorCode code, std::string text) {
        auto d = error(code, std::move(text)); d.location.resource = camera; return d;
    };
    if (!session || !devices) { return issue(ErrorCode::InvalidState, "相机接收需要当前方案及其设备管理器。"); }
    auto routes = [&](const Solution& s) { return std::ranges::find(s.camera_trigger_routes,camera,&CameraTriggerRoute::camera); };
    const auto route = routes(solution);
    if (route == solution.camera_trigger_routes.end()) { return issue(ErrorCode::ResourceNotFound, "未配置该相机的硬触发路由。"); }
    auto checked = validate_camera_trigger_route(solution,*route);
    if (auto* d = std::get_if<Diagnostic>(&checked)) { return *d; }
    auto current = session->inspect();
    if (!current.active || current.status != WorkflowSessionStatus::Active) { return issue(ErrorCode::InvalidState, "方案尚未激活。"); }
    const auto& active = current.active->solution();
    if (active.id != solution.id) { return issue(ErrorCode::ResourceVersionMismatch,"所选路由不属于当前方案。"); }
    const auto published = routes(active);
    if (published == active.camera_trigger_routes.end() || published->workflows != route->workflows) {
        return issue(ErrorCode::ResourceVersionMismatch, "相机绑定与活动方案不符，请检查已发布方案。");
    }
    const auto resource = std::ranges::find(solution.resources,camera,&ResourceDefinition::id);
    if (resource == solution.resources.end()) { return issue(ErrorCode::ResourceNotFound, "找不到路由引用的相机。"); }
    const Workflow* first{};
    std::vector<std::shared_ptr<TriggerControl>> controls;
    for (const auto id : route->workflows) {
        const auto* flow = find_workflow(solution,id);
        const auto* actual = find_workflow(active,id);
        if (!flow || !actual || !flow->trigger || actual->enabled != flow->enabled || actual->trigger != flow->trigger) {
            return issue(ErrorCode::ResourceVersionMismatch,"候选流程或入口与活动方案不符。");
        }
        // Keep the candidate set stable. The session checks the live enable
        // bit at admission, including candidates initially disabled.
        auto armed = TriggerControl::start(session,id);
        if (auto* d = std::get_if<Diagnostic>(&armed)) { return *d; }
        const auto& control = std::get<std::shared_ptr<TriggerControl>>(armed);
        if (!control->matches_camera(id,*flow->trigger,*resource)) {
            return issue(ErrorCode::ResourceVersionMismatch,"候选使用的相机定义或采集配置已变更。");
        }
        if (!first) { first = flow; }
        controls.push_back(control);
    }
    if (!first || std::ranges::none_of(route->workflows, [&](auto id) { return session->workflow_enabled(id); }))
        return issue(ErrorCode::InputUnavailable,"没有已启用的相机流程。");
    const auto acquisition = camera_route_acquisition(solution,*first);
    if (const auto* d = std::get_if<Diagnostic>(&acquisition)) { return *d; }
    auto stream = IdFactory::generate<CameraStreamId>();
    if (const auto* d = std::get_if<Diagnostic>(&stream)) { return *d; }
    // A physical frame keeps one key as different candidates are considered.
    const auto domain = SchemaIdFactory::parse<CorrelationDomainId>("camera.route");
    auto lease = devices->camera_stream(*resource,current.active->identity());
    if (const auto* d = std::get_if<Diagnostic>(&lease)) { return *d; }
    std::unique_ptr<Impl> impl(new Impl{*first->trigger, std::get<CorrelationDomainId>(domain), std::get<CameraStreamId>(stream),
        std::move(controls), std::get<std::shared_ptr<CameraLease>>(std::move(lease)), std::get<CameraAcquisitionSettings>(acquisition)});
    impl->configure(*resource);
    impl->route = *route;
    impl->session = session;
    impl->original = *current.active;
    return std::shared_ptr<CameraTriggerStream>(new CameraTriggerStream(std::move(impl)));
}

Result<TriggerReceipt> CameraTriggerStream::next(std::stop_token stop)
{
    auto& s = *impl_;
    std::stop_callback cancel(stop, [this] { request_stop(); });
    const std::lock_guard read(s.reader);
    if (s.stop.stop_requested()) { return error(ErrorCode::SourceCancelled, "Camera subscription has stopped."); }
    const auto observed = s.route ? s.current_route() : std::optional<SnapshotIdentity>{};
    if (s.route && !observed) {
        request_stop();
        return error(ErrorCode::ResourceVersionMismatch,"活动方案的相机或触发入口已变更。");
    }
    const auto& binding = *s.entry.camera;
    auto capture=s.batched() ? s.next_batch() : s.capture(s.acquisition.timeout);
    // A hardware pulse may arrive much later than the SDK wait interval.
    // Keep this lease and stream identity while waiting. A cancelled or
    // replaced subscription cannot deliver an in-flight frame.
    while (s.acquisition.mode == CameraMode::Hardware && !s.batched() && !s.stop.stop_requested()) {
        const auto* failure = std::get_if<Diagnostic>(&capture);
        if (!failure || failure->code != ErrorCode::SourceTimedOut || !s.device->while_stream_current([] {})) break;
        if (s.route && !s.current_route()) break;
        capture = s.capture(s.acquisition.timeout);
    }
    if (auto* failure = std::get_if<Diagnostic>(&capture)) { request_stop(); return *failure; }
    const auto& [frame,duration,admission]=std::get<Impl::TimedFrame>(capture);
    if (!frame.image.frame || !frame.image.acquisition || frame.image.frame->sequence > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())
        || frame.image.frame->source != binding.device || frame.image.image.coordinate_frame() != binding.coordinate_frame) {
        request_stop();
        return error(ErrorCode::ResultIdentityMismatch, "Camera returned a frame inconsistent with its resource or coordinates.");
    }
    const auto sequence = static_cast<std::int64_t>(frame.image.frame->sequence);
    auto key = RuntimeIdFactory::correlation(s.domain, s.stream.to_string() + "/" + std::to_string(sequence));
    if (auto* failure = std::get_if<Diagnostic>(&key)) { request_stop(); return *failure; }
    const auto correlation = std::get<CorrelationId>(key);
    bool duplicate = false;
    if (!s.batched()) {
        std::lock_guard count(s.counts);duplicate=!s.note(frame);
        if (!duplicate) {
            s.statistics.buffer_peak=1;
            if (s.statistics.buffer_capacity==1) {
                ++s.statistics.reached_capacity;
                s.statistics.last_full_frame=frame.device_frame_number.value_or(sequence);
            }
        }
    }
    auto rejected = [&](Diagnostic why) { return TriggerReceipt{{TriggerKind::External,s.entry.source},s.entry.frame_input,
        sequence,correlation,RunRejected{std::move(why)}}; };
    auto dispatch = [&]() -> Result<TriggerReceipt> {
        if (duplicate) { return rejected(error(ErrorCode::ResultIdentityMismatch, "Repeated or out-of-order device frame in the same camera stream.")); }
        if (!s.route) {
            WorkflowSession::AdmissionGate gate=[&](const auto& admit) -> RunSubmission {
                RunSubmission result=RunRejected{error(ErrorCode::SourceCancelled,"相机已停止接收或连接已更换。")};
                // Check before taking the device gate. The engine rechecks the request's
                // own epoch under its scheduler lock at the final admission point.
                const auto current=s.controls.front()->camera_admission();
                if (current && current->snapshot==admission.snapshot && current->generations==admission.generations &&
                    !s.stop.stop_requested()) (void)s.device->while_stream_current([&]{result=admit();});
                return result;
            };
            auto one=s.controls.front()->camera_frame(sequence,frame.image,correlation,&gate);
            if (const auto* refused=std::get_if<RunRejected>(&one.submission);
                refused && refused->diagnostic.code==ErrorCode::ResourceVersionMismatch) { return refused->diagnostic; }
            return one;
        }
        const WorkflowSession::AdmissionGate gate = [&](const auto& admit) -> RunSubmission {
            RunSubmission result = RunRejected{error(ErrorCode::SourceCancelled, "相机连接或候选流程已变更，旧帧不再接收。")};
            std::lock_guard lock(s.admission_gate);
            if (!s.stopping) {
                (void)s.device->while_stream_current([&] { result = admit(); });
            }
            return result;
        };
        const auto before_admission=s.current_route();
        if (!before_admission) { return error(ErrorCode::ResourceVersionMismatch,"本帧的相机路由已变更。"); }
        auto result = [&]() -> Result<TriggerReceipt> {
            for (;;) {
                if (s.batched()) {
                    auto ready=s.wait_for_candidate(admission);
                    if (const auto* d=std::get_if<Diagnostic>(&ready)) return *d;
                }
                auto attempt=TriggerControl::dispatch_camera_frame(*s.route,s.controls,sequence,frame.image,correlation,
                    s.stop.get_token(),&gate,&admission);
                // A different submission can take the last idle slot between
                // the observation above and the locked admission. Busy has no
                // run identity of its own, so only this outcome may wait again.
                const auto* receipt=std::get_if<TriggerReceipt>(&attempt);
                if (!s.batched() || !receipt || !std::holds_alternative<RunBusy>(receipt->submission)) return attempt;
            }
        }();
        if (const auto* d=std::get_if<Diagnostic>(&result); d && d->code==ErrorCode::SourceCancelled &&
            !s.stop.stop_requested() && s.device->while_stream_current([] {})) {
            return rejected(*d); // A disabled candidate cannot stop another candidate's physical stream.
        }
        if (const auto* d=std::get_if<Diagnostic>(&result); d && !s.stop.stop_requested() &&
            (d->code==ErrorCode::ResourceVersionMismatch || d->code==ErrorCode::ResultIdentityMismatch)) {
            const auto latest=s.current_route();
            if (latest && latest!=before_admission && s.device->while_stream_current([] {})) {
                return rejected(*d); // Only this in-flight frame lost its prepared revision.
            }
        }
        return result;
    };
    auto delivered = dispatch();
    if (s.route && s.batched()) {
        const std::lock_guard lock(s.batches);
        s.awaiting_route=false;
    }
    if (auto* d = std::get_if<Diagnostic>(&delivered)) {
        {
            std::lock_guard count(s.counts);
            if (s.batched()) s.skipped(frame);
            else ++s.statistics.rejected;
        }
        request_stop(); return *d;
    }
    auto receipt = std::get<TriggerReceipt>(std::move(delivered));
    if (s.batched() && !s.route) {
        if (auto* h=std::get_if<RunHandle>(&receipt.submission)) s.previous_run=*h;
    }
    // The receipt and workflow input use the same capture metadata, including on queued admissions.
    const auto& metadata = *frame.image.acquisition;
    receipt.camera = CameraEventInfo{metadata.device_frame_number, metadata.device_ticks, metadata.tick_frequency_hz,
        metadata.timestamp_source, duration, frame.device_duration, frame.device_duration_unit};
    {
        const std::lock_guard count(s.counts);
        if (std::holds_alternative<RunHandle>(receipt.submission)) { ++s.statistics.accepted; }
        else {
            ++s.statistics.rejected;
            if (s.route && std::holds_alternative<RunBusy>(receipt.submission)) { ++s.statistics.all_busy; }
        }
    }
    return receipt;
}

void CameraTriggerStream::request_stop()
{
    // Serialize with final admission. Fire cancellation callbacks outside this lock.
    {
        std::lock_guard lock(impl_->admission_gate);
        impl_->stopping = true;
    }
    impl_->stop.request_stop();
    for (const auto& control : impl_->controls) { control->disarm(); }
}

Result<RunWaitOutcome> CameraTriggerStream::stop_candidates(TriggerStopMode mode, TriggerControl::Clock::time_point deadline)
{
    if (mode != TriggerStopMode::Drain && mode != TriggerStopMode::Cancel) { return error(ErrorCode::InvalidEnumValue,"未知的相机候选停止方式。"); }
    request_stop();
    if (mode == TriggerStopMode::Cancel) {
        // Issue every cancellation before waiting for one flow's cleanup.
        for (const auto& control : impl_->controls) {
            (void)control->stop(mode, TriggerControl::Clock::now());
        }
    }
    for (const auto& control : impl_->controls) {
        auto stopped = control->stop(mode,deadline);
        if (const auto* d = std::get_if<Diagnostic>(&stopped)) { return *d; }
        if (std::get<RunWaitOutcome>(stopped) == RunWaitOutcome::DeadlineExpired) { return RunWaitOutcome::DeadlineExpired; }
    }
    return RunWaitOutcome::Satisfied;
}
Result<std::monostate> CameraTriggerStream::close()
{
    request_stop();
    const std::lock_guard read(impl_->reader);
    if (impl_->collector.joinable()) impl_->collector.join();
    impl_->clear_batches();
    if (impl_->device) {
        auto result = impl_->device->finish();
        if (auto* failure = std::get_if<Diagnostic>(&result)) { impl_->close_failure = std::move(*failure); }
        impl_->device.reset();
    }
    if (impl_->close_failure) { return *impl_->close_failure; }
    return std::monostate{};
}

CameraStreamStatistics CameraTriggerStream::statistics() const
{
    std::lock_guard lock(impl_->batches);
    std::lock_guard count(impl_->counts);
    auto result=impl_->statistics;
    result.collecting=impl_->collecting.size(); result.ready=impl_->ready.size()+impl_->awaiting_route;
    return result;
}
} // namespace visionpro::infrastructure
