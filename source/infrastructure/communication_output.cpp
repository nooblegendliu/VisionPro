#include <visionpro/infrastructure/communication_output.hpp>
#include "communication_heartbeat.hpp"
#include <algorithm>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>

namespace visionpro::infrastructure {
namespace {
using namespace core;
using namespace workflow;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using Time = Clock::time_point;
using Rule = CommunicationSignalRule;
using Lease = std::shared_ptr<const CommunicationLease>;
using Check = Result<std::monostate>;
Diagnostic issue(ErrorCode code, std::string message, ResourceId device) {
    Diagnostic d{code, Severity::Warning, {}, std::move(message)};
    d.location.resource = device;
    return d;
}
struct Binding {
    Rule rule;
    Lease lease;
    std::optional<PlcAddressItem> dest;
    std::stop_token lifetime;
    std::optional<CameraId> camera_id;
    std::stop_source stop{};
    detail::HeartbeatClock heartbeat{};
    bool same(const Binding& next) const {
        return rule.id == next.rule.id && rule.device == next.rule.device && rule.source == next.rule.source &&
            rule.output == next.rule.output && lifetime == next.lifetime && lease->shares_connection(*next.lease) &&
            dest == next.dest && camera_id == next.camera_id;
    }
};
using Bound = std::shared_ptr<Binding>;
struct Job {
    Bound binding;
    std::uint64_t epoch;
    Time due;
    bool alternate{};
};
Check send(const Job& job) {
    auto& b = *job.binding;
    std::stop_callback cancel(b.lifetime, [&] { b.stop.request_stop(); });
    if (b.stop.stop_requested()) { return issue(ErrorCode::SourceCancelled, "方案已关闭，取消本次发送。", b.rule.device); }
    if (const auto* p = std::get_if<TcpSignalPayload>(&b.rule.output)) {
        auto bytes = job.alternate && p->alternate ? *p->alternate : p->bytes;
        std::optional<std::uint32_t> wire_id = b.camera_id;
        if (const auto* w = std::get_if<WorkflowStateSignal>(&b.rule.source)) { wire_id = w->wire_id; }
        if (wire_id) {
            bytes.insert(bytes.end(), p->separator.begin(), p->separator.end());
            const auto ascii = std::to_string(*wire_id);
            bytes.insert(bytes.end(), ascii.begin(), ascii.end());
        }
        if (std::holds_alternative<SolutionLoadedSignal>(b.rule.source) ||
            std::holds_alternative<WorkflowStateSignal>(b.rule.source)) {
            bytes.insert(bytes.end(), p->terminator.begin(), p->terminator.end());
        }
        return b.lease->output_raw(job.epoch, bytes, b.stop.get_token());
    }
    const auto& p = std::get<PlcSignalPayload>(b.rule.output);
    const auto text=job.alternate && (p.typed_alternate || p.alternate) ? p.typed_alternate : p.typed_value;
    auto value=text ? parse_plc_value(*b.dest,*text) : Result<PlcValue>{PlcValue{std::int64_t(job.alternate && p.alternate ? *p.alternate : p.value)}};
    if(auto* e=std::get_if<Diagnostic>(&value)) return *e;
    return b.lease->output_plc(job.epoch,*b.dest,std::get<PlcValue>(value),b.stop.get_token());
}
struct Channel {
    explicit Channel(SolutionSessionId owner) : session(owner) {}
    SolutionSessionId session;
    std::map<CommunicationSignalId, Bound> rules;
    std::deque<Job> pending;
    bool closed{};
    std::jthread worker; // Joined before rules and their leases are destroyed.
    void close() {
        closed = true;
        for (auto& [_, b] : rules) { b->stop.request_stop(); }
        pending.clear();
    }
};
}

struct CommunicationOutput::Impl {
    std::mutex mutex;
    std::condition_variable changed;
    std::optional<SnapshotIdentity> active;
    std::optional<SolutionSessionId> cancelled;
    bool loaded{};
    CommunicationOutputStatus counts;
    std::map<ResourceId, std::unique_ptr<Channel>> channels;

    void skip(Diagnostic d) { ++counts.skipped; counts.last_error = std::move(d); }
    void run(Channel& ch) {
        std::unique_lock lock(mutex);
        while (!ch.closed) {
            const auto now = Clock::now();
            auto wake = Time::max();
            Time best = Time::max();
            for (auto it = ch.pending.begin(); it != ch.pending.end();) {
                if (it->binding->stop.stop_requested() || it->binding->lifetime.stop_requested()) { it = ch.pending.erase(it); continue; }
                const auto current = it->binding->lease->destination_epoch(true);
                if (current.id != it->epoch) {
                    skip(issue(ErrorCode::ResourceVersionMismatch, "目标连接已变更，未补发旧通知。", it->binding->rule.device));
                    it = ch.pending.erase(it); continue;
                }
                ++it;
            }
            auto selected = ch.pending.end();
            for (auto it = ch.pending.begin(); it != ch.pending.end(); ++it) {
                const auto current = it->binding->lease->destination_epoch(true);
                if (current.pending) { wake = std::min(wake, now + 10ms); continue; }
                if (it->due <= now && it->due < best) { selected = it; best = it->due; }
                else { wake = std::min(wake, it->due); }
            }
            Bound beat;
            for (auto& [_, b] : ch.rules) {
                const auto* h = std::get_if<HeartbeatSignal>(&b->rule.source);
                if (!h || !h->interval_ms || b->stop.stop_requested() || b->lifetime.stop_requested()) { continue; }
                const auto epoch = b->lease->destination_epoch().id;
                // Observe connection changes even if this device's next configured tick is a long way off.
                wake = std::min(wake, now + 25ms);
                if (epoch != b->heartbeat.epoch) { (void)b->heartbeat.tick(now, epoch, std::chrono::milliseconds{h->interval_ms}); }
                if (!epoch) { continue; }
                if (b->heartbeat.due <= now && b->heartbeat.due < best) { beat = b; best = b->heartbeat.due; }
                else { wake = std::min(wake, b->heartbeat.due); }
            }
            std::optional<Job> next;
            if (beat) {
                const auto& h = std::get<HeartbeatSignal>(beat->rule.source);
                auto choice = beat->heartbeat.tick(now, beat->heartbeat.epoch, std::chrono::milliseconds{h.interval_ms});
                next.emplace(Job{beat, beat->heartbeat.epoch, now, *choice});
            } else if (selected != ch.pending.end()) { next = std::move(*selected); ch.pending.erase(selected); }
            if (!next) {
                if (wake == Time::max()) { changed.wait(lock); }
                else { changed.wait_until(lock, wake); }
                continue;
            }
            lock.unlock();
            const auto result = send(*next);
            lock.lock();
            if (!active || active->session != ch.session) { continue; }
            if (const auto* d = std::get_if<Diagnostic>(&result)) {
                if (d->code == ErrorCode::ResourceVersionMismatch || d->code == ErrorCode::SourceCancelled) { skip(*d); }
                else { ++counts.failed; counts.last_error = *d; }
            } else { ++counts.sent; }
        }
    }
    template<class Select> void enqueue(Select matching) {
        const auto now = Clock::now();
        for (auto& [device, ch] : channels) {
            for (auto& [_, b] : ch->rules) {
                if (ch->closed || b->lifetime.stop_requested() || !matching(b->rule)) { continue; }
                const auto* load = std::get_if<SolutionLoadedSignal>(&b->rule.source);
                const auto stamp = b->lease->destination_epoch(load != nullptr);
                if (!stamp.id) { skip(issue(ErrorCode::InputUnavailable, "事件发生时目标尚未连接，未安排补发。", device)); }
                else if (ch->pending.size() >= 256) { skip(issue(ErrorCode::QueueFull, "通知队列已满，此次通知未收录。", device)); }
                else { ch->pending.push_back({b, stamp.id, now + std::chrono::milliseconds{load ? load->delay_ms : 0}}); }
            }
        }
        changed.notify_all();
    }
    bool accepts(SolutionSessionId session) const { return active && active->session == session && cancelled != session; }
};

CommunicationOutput::CommunicationOutput() : impl_(std::make_unique<Impl>()) {}
CommunicationOutput::~CommunicationOutput() { clear(); }
void CommunicationOutput::publish(SnapshotIdentity identity, const std::vector<Rule>& rules, const Targets& targets,
    std::stop_token lifetime, std::span<const ResourceDefinition> resources)
{
    std::map<ResourceId, std::map<CommunicationSignalId, Bound>> next;
    std::vector<Diagnostic> preparation_issues;
    {
        std::lock_guard lock(impl_->mutex);
        if (impl_->cancelled == identity.session || lifetime.stop_requested()) { return; }
    }
    const auto ids = camera_id_catalog(resources);
    for (const auto& rule : rules) {
        if (!rule.enabled || lifetime.stop_requested()) { continue; }
        const auto it = targets.find(rule.device);
        if (it == targets.end() || !it->second) {
            preparation_issues.push_back(issue(ErrorCode::ResourceNotFound, "未找到通知所需的目标设备。", rule.device)); continue;
        }
        const auto& lease = it->second;
        std::optional<PlcAddressItem> dest;
        if (const auto* plc = std::get_if<PlcSignalPayload>(&rule.output)) {
            auto resolved = lease->resolve_write_address(plc->address);
            if (const auto* d = std::get_if<Diagnostic>(&resolved)) { preparation_issues.push_back(*d); continue; }
            dest = std::get<PlcAddressItem>(std::move(resolved));
        }
        std::optional<CameraId> camera_id;
        if (const auto* edge = std::get_if<CameraStateSignal>(&rule.source)) {
            if (const auto* d = std::get_if<Diagnostic>(&ids)) { preparation_issues.push_back(*d); continue; }
            const auto& catalog = std::get<CameraIdCatalog>(ids);
            const auto number = catalog.find(edge->camera);
            if (number == catalog.end()) {
                preparation_issues.push_back(issue(ErrorCode::ResourceNotFound, "未找到通知来源相机的编号。", edge->camera));
                continue;
            }
            camera_id = number->second;
        }
        next[rule.device].emplace(rule.id, std::make_shared<Binding>(Binding{rule, lease, std::move(dest), lifetime, camera_id}));
    }
    std::vector<std::unique_ptr<Channel>> retired;
    std::lock_guard lock(impl_->mutex);
    if (impl_->cancelled == identity.session || lifetime.stop_requested()) { return; }
    const bool replace = !impl_->active || impl_->active->session != identity.session;
    if (replace) { impl_->loaded = false; impl_->counts = {}; }
    impl_->active = identity;
    for (auto& d : preparation_issues) { impl_->skip(std::move(d)); }
    for (auto it = impl_->channels.begin(); it != impl_->channels.end();) {
        const auto incoming = next.find(it->first);
        if (replace || incoming == next.end() ||
            !it->second->rules.begin()->second->lease->shares_connection(*incoming->second.begin()->second->lease)) {
            it->second->close();
            retired.push_back(std::move(it->second)); it = impl_->channels.erase(it);
        } else { ++it; }
    }
    for (auto& [device, group] : next) {
        auto& ch = impl_->channels[device];
        if (!ch) { ch = std::make_unique<Channel>(identity.session); }
        for (auto& [id, previous] : ch->rules) {
            const auto it = group.find(id);
            if (it != group.end() && previous->same(*it->second)) { it->second = previous; }
            else { previous->stop.request_stop(); }
        }
        std::erase_if(ch->pending, [](const Job& j) { return j.binding->stop.stop_requested(); });
        ch->rules = std::move(group);
        if (!ch->worker.joinable()) {
            ch->worker = std::jthread([this, ptr = ch.get()] {
                try { impl_->run(*ptr); }
                catch (...) {
                    std::lock_guard guard(impl_->mutex);
                    ptr->close();
                    if (!impl_->active || impl_->active->session != ptr->session) { return; }
                    ++impl_->counts.failed;
                    impl_->counts.last_error = {ErrorCode::ExecutionBoundaryFailure, Severity::Error, {}, "通信发送线程异常结束。"};
                }
            });
        }
    }
    impl_->changed.notify_all();
}
void CommunicationOutput::solution_loaded(SnapshotIdentity id)
{
    std::lock_guard lock(impl_->mutex);
    if (impl_->active != id || !impl_->accepts(id.session) || impl_->loaded) { return; }
    impl_->loaded = true;
    impl_->enqueue([](const Rule& r) { return std::holds_alternative<SolutionLoadedSignal>(r.source); });
}
void CommunicationOutput::workflow_state(SolutionSessionId session, WorkflowId workflow, bool busy)
{
    std::lock_guard lock(impl_->mutex);
    if (!impl_->accepts(session)) { return; }
    impl_->enqueue([&](const Rule& r) {
        const auto* w = std::get_if<WorkflowStateSignal>(&r.source);
        return w && w->workflow == workflow && (w->state == WorkflowSignalState::Busy) == busy;
    });
}
void CommunicationOutput::camera_state(SolutionSessionId session, ResourceId camera, bool connected)
{
    std::lock_guard lock(impl_->mutex);
    if (!impl_->accepts(session)) { return; }
    impl_->enqueue([&](const Rule& r) {
        const auto* c = std::get_if<CameraStateSignal>(&r.source);
        return c && c->camera == camera && (c->state == CameraSignalState::Connected) == connected;
    });
}
void CommunicationOutput::cancel(SolutionSessionId session) noexcept
{
    std::lock_guard lock(impl_->mutex);
    if (impl_->active && impl_->active->session != session) { return; }
    impl_->cancelled = session;
    for (auto& [_, ch] : impl_->channels) { ch->close(); }
    impl_->changed.notify_all();
}
void CommunicationOutput::clear()
{
    decltype(impl_->channels) retired;
    {
        std::lock_guard lock(impl_->mutex);
        for (auto& [_, ch] : impl_->channels) { ch->close(); }
        retired.swap(impl_->channels);
        impl_->active.reset(); impl_->loaded = false; impl_->counts = {};
        impl_->changed.notify_all();
    }
}
CommunicationOutputStatus CommunicationOutput::status() const
{ std::lock_guard lock(impl_->mutex); return impl_->counts; }
}
