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
    struct Candidate { WorkflowId id; std::shared_ptr<TriggerControl> control; bool armed{true}; };
    WorkflowTrigger entry;
    CorrelationDomainId domain;
    CameraStreamId stream;
    std::vector<Candidate> candidates;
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
    std::mutex membership{};
    struct TimedFrame { CameraFrame frame; std::chrono::microseconds duration; };
    CameraSetup setup{};
    std::mutex batches{};
    std::condition_variable_any changed{};
    std::deque<TimedFrame> collecting{}, ready{};
    bool sealed{}, delivering{};
    std::chrono::steady_clock::time_point deadline{};
    std::optional<Diagnostic> batch_error{};
    std::optional<RunHandle> previous_run{};
    std::jthread collector{};
    bool batched() const { return acquisition.mode==CameraMode::Hardware && setup.batch_size>1; }
    Result<TimedFrame> capture(std::chrono::milliseconds timeout) {
        const auto begin=std::chrono::steady_clock::now();
        auto result=device->capture(entry.camera->coordinate_frame,acquisition.mode,timeout,stop.get_token());
        if (auto* d=std::get_if<Diagnostic>(&result)) return *d;
        return TimedFrame{std::get<CameraFrame>(std::move(result)),
            std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now()-begin)};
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
                const auto occupied=ready.size()+collecting.size();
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
        if (stop.stop_requested()) return error(ErrorCode::SourceCancelled,"条件触发已撤防。");
        if (ready.empty()) { ready.swap(collecting); sealed=false; }
        delivering=true;
        auto next=std::move(ready.front()); ready.pop_front();
        return next;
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
            if (!a || !b || a->trigger != b->trigger || a->enabled != b->enabled) { return {}; }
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
        return error(ErrorCode::InvalidRunRequest, "Opening a camera stream requires an armed camera entry.");
    }
    const auto& entry = *flow->trigger;
    for (const auto& r : solution.camera_trigger_routes) {
        if (r.camera == entry.camera->device && std::ranges::find(r.workflows,id) != r.workflows.end()) {
            return error(ErrorCode::InputUnavailable, "此流程已列入相机硬触发路由，请按路由顺序布防。");
        }
    }
    const auto resource = std::ranges::find(solution.resources, entry.camera->device, &ResourceDefinition::id);
    if (resource == solution.resources.end()) { return error(ErrorCode::ResourceNotFound, "Camera resource is absent."); }
    if (!control->matches_camera(id, entry, *resource)) { return error(ErrorCode::ResultIdentityMismatch, "Camera source differs from the armed entry."); }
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
    if(!devices)return error(ErrorCode::InvalidState,"相机布防需要当前方案的设备管理器。");
    auto lease = devices->camera_stream(*resource);
    if (auto* failure = std::get_if<Diagnostic>(&lease)) { return *failure; }
    std::unique_ptr<Impl> impl(new Impl{entry, std::get<CorrelationDomainId>(domain), std::get<CameraStreamId>(stream),
        {{id,std::move(control)}}, std::get<std::shared_ptr<CameraLease>>(std::move(lease)), acquisition});
    impl->configure(*resource);
    return std::shared_ptr<CameraTriggerStream>(new CameraTriggerStream(std::move(impl)));
}

Result<std::shared_ptr<CameraTriggerStream>> CameraTriggerStream::open_route(const Solution& solution, ResourceId camera,
    std::shared_ptr<WorkflowSession> session, std::shared_ptr<SolutionDevices> devices)
{
    const auto issue = [&](ErrorCode code, std::string text) {
        auto d = error(code, std::move(text)); d.location.resource = camera; return d;
    };
    if (!session || !devices) { return issue(ErrorCode::InvalidState, "路由布防需要正在运行的方案及其设备管理器。"); }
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
        return issue(ErrorCode::ResourceVersionMismatch, "路由顺序与活动方案不符，请重新发布后布防。");
    }
    const auto resource = std::ranges::find(solution.resources,camera,&ResourceDefinition::id);
    if (resource == solution.resources.end()) { return issue(ErrorCode::ResourceNotFound, "找不到路由引用的相机。"); }
    const Workflow* first{};
    std::vector<Impl::Candidate> controls;
    for (const auto id : route->workflows) {
        const auto* flow = find_workflow(solution,id);
        const auto* actual = find_workflow(active,id);
        if (!flow || !actual || !flow->trigger || actual->enabled != flow->enabled || actual->trigger != flow->trigger) {
            return issue(ErrorCode::ResourceVersionMismatch,"候选流程或入口与活动方案不符。");
        }
        if (!flow->enabled) { continue; }
        auto armed = TriggerControl::start(session,id);
        if (auto* d = std::get_if<Diagnostic>(&armed)) { return *d; }
        const auto& control = std::get<std::shared_ptr<TriggerControl>>(armed);
        if (!control->matches_camera(id,*flow->trigger,*resource)) {
            return issue(ErrorCode::ResourceVersionMismatch,"候选使用的相机定义或采集配置已变更。");
        }
        if (!first) { first = flow; }
        controls.push_back({id,control});
    }
    if (!first) { return issue(ErrorCode::InputUnavailable,"路由没有已启用的候选流程。"); }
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
        return error(ErrorCode::ResourceVersionMismatch,"活动方案的相机、路由或触发入口已变更，请重新布防。");
    }
    const auto& binding = *s.entry.camera;
    auto capture=s.batched() ? s.next_batch() : s.capture(s.acquisition.timeout);
    if (auto* failure = std::get_if<Diagnostic>(&capture)) { request_stop(); return *failure; }
    const auto& [frame,duration]=std::get<Impl::TimedFrame>(capture);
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
                RunSubmission result=RunRejected{error(ErrorCode::SourceCancelled,"相机已撤防或连接已更换。")};
                if (!s.stop.stop_requested()) (void)s.device->while_stream_current([&]{result=admit();});
                return result;
            };
            auto one=s.candidates.front().control->camera_frame(sequence,frame.image,correlation,s.batched() ? &gate : nullptr);
            if (const auto* refused=std::get_if<RunRejected>(&one.submission);
                refused && refused->diagnostic.code==ErrorCode::ResourceVersionMismatch) { return refused->diagnostic; }
            return one;
        }
        std::vector<std::shared_ptr<TriggerControl>> armed;
        {
            std::lock_guard lock(s.membership);
            for (auto& c : s.candidates) { if (c.armed) { armed.push_back(c.control); } }
        }
        if (armed.empty()) { return error(ErrorCode::SourceCancelled, "硬触发路由已撤防。"); }
        const WorkflowSession::AdmissionGate gate = [&](const auto& admit) -> RunSubmission {
            RunSubmission result = RunRejected{error(ErrorCode::SourceCancelled, "相机连接或布防候选已变更，旧帧不再接收。")};
            std::lock_guard lock(s.membership);
            if (!s.stop.stop_requested() && std::ranges::any_of(s.candidates,&Impl::Candidate::armed)) {
                (void)s.device->while_stream_current([&] { result = admit(); });
            }
            return result;
        };
        const auto before_admission=s.current_route();
        if (!before_admission) { return error(ErrorCode::ResourceVersionMismatch,"本帧的相机路由已变更。"); }
        auto result = TriggerControl::dispatch_camera_frame(*s.route,armed,sequence,frame.image,correlation,s.stop.get_token(),&gate);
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
    if (auto* d = std::get_if<Diagnostic>(&delivered)) {
        { std::lock_guard count(s.counts); ++s.statistics.rejected; }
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
    {
        std::lock_guard lock(impl_->membership);
        for (auto& c : impl_->candidates) { c.armed = false; }
    }
    impl_->stop.request_stop();
    for (const auto& c : impl_->candidates) { c.control->disarm(); }
}

Result<std::monostate> CameraTriggerStream::disarm_candidate(WorkflowId id)
{
    // Candidate identity and control are immutable. Never take the membership lock
    // while holding a control's admission lock.
    auto it = std::ranges::find(impl_->candidates,id,&Impl::Candidate::id);
    if (it == impl_->candidates.end()) { return error(ErrorCode::UnknownTarget,"此流程不属于已布防的相机候选。"); }
    it->control->disarm();
    bool last{};
    {
        std::lock_guard lock(impl_->membership);
        it->armed = false;
        last = std::ranges::none_of(impl_->candidates,&Impl::Candidate::armed);
    }
    if (last) { impl_->stop.request_stop(); }
    return std::monostate{};
}
std::vector<WorkflowId> CameraTriggerStream::armed_candidates() const
{
    std::lock_guard lock(impl_->membership);
    std::vector<WorkflowId> result;
    for (const auto& c : impl_->candidates) { if (c.armed) { result.push_back(c.id); } }
    return result;
}
Result<RunWaitOutcome> CameraTriggerStream::stop_candidates(TriggerStopMode mode, TriggerControl::Clock::time_point deadline,
    std::optional<WorkflowId> candidate)
{
    if (mode != TriggerStopMode::Drain && mode != TriggerStopMode::Cancel) { return error(ErrorCode::InvalidEnumValue,"未知的相机候选停止方式。"); }
    if (candidate) {
        auto stopped = disarm_candidate(*candidate);
        if (auto* d = std::get_if<Diagnostic>(&stopped)) { return *d; }
    } else { request_stop(); }
    if (mode == TriggerStopMode::Cancel) {
        // Issue every cancellation before waiting for one flow's cleanup.
        for (const auto& c : impl_->candidates) {
            if (candidate && c.id != *candidate) { continue; }
            (void)c.control->stop(mode, TriggerControl::Clock::now());
        }
    }
    for (const auto& c : impl_->candidates) {
        if (candidate && c.id != *candidate) { continue; }
        auto stopped = c.control->stop(mode,deadline);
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
    result.collecting=impl_->collecting.size(); result.ready=impl_->ready.size();
    return result;
}
} // namespace visionpro::infrastructure
