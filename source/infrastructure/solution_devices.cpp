#include <visionpro/infrastructure/solution_devices.hpp>
#include <visionpro/workflow/tool_execution.hpp>
#include "resource_files.hpp"

#include <algorithm>
#include <condition_variable>
#include <map>
#include <mutex>
#include <set>
#include <shared_mutex>
#include <utility>

namespace visionpro::infrastructure {
namespace {
using namespace core;
using workflow::SnapshotIdentity;
using Check = Result<std::monostate>;
using Handle = std::variant<Diagnostic, std::shared_ptr<ManagedCamera>, std::shared_ptr<CommunicationLease>>;
Diagnostic issue(ErrorCode code, std::string message, ResourceId id)
{
    Diagnostic result{code, Severity::Error, {}, std::move(message)};
    result.location.resource = id;
    return result;
}
struct Device {
    DeviceResource config;
    std::uint64_t since;
    Handle handle;
    // Revoked when the catalog entry is removed, before any deferred driver cleanup.
    std::shared_ptr<const int> watching_camera;
    std::optional<Diagnostic> base_error{};
    std::filesystem::path directory{};
    // Keep the last confirmed software edits separate from the published
    // definition. A running node must still match its own snapshot.
    std::optional<DeviceResource> software{};
    const DeviceResource& recipe() const { return software ? *software : config; }
};

// A draft can change the name, favourites or timing policy without retargeting
// the device. Relative CTI paths, unlike serial numbers, are document-relative.
bool same_target(const DeviceResource& config, const std::filesystem::path& base,
    const ResourceDefinition& next, const std::filesystem::path& directory)
{
    const auto* target = std::get_if<DeviceResource>(&next.location);
    if (!target || target->adapter != config.adapter || next.kind != ResourceKind::Device) { return false; }
    if (*target == config && base == directory) { return true; }
    const ResourceDefinition previous{next.id, next.name, next.kind, config};
    const auto a = camera_serial(previous), b = camera_serial(next);
    const auto* before = std::get_if<std::string>(&a);
    const auto* after = std::get_if<std::string>(&b);
    if (!before || !after || *before != *after) { return false; }
    const auto first = camera_base_settings(previous), second = camera_base_settings(next);
    const auto* x = std::get_if<std::optional<CameraBaseSettings>>(&first);
    const auto* y = std::get_if<std::optional<CameraBaseSettings>>(&second);
    if (!x || !y) { return false; }
    const auto locator = [](const auto& settings, const std::filesystem::path& root) {
        auto result = settings ? settings->setup.profile.locator : CameraLocator{};
        if (result.method == CameraConnectionMethod::GenTL) {
            const auto path = (root / detail::utf8_path(result.cti_path)).lexically_normal().u8string();
            result.cti_path.assign(path.begin(), path.end());
        }
        return result;
    };
    return locator(*x, base) == locator(*y, directory);
}

bool same_target(const Device& device, const ResourceDefinition& next, const std::filesystem::path& directory)
{
    return same_target(device.config, device.directory, next, directory);
}

struct ActivitySink final : workflow::WorkflowActivitySink {
    explicit ActivitySink(const std::shared_ptr<CommunicationOutput>& owner) : output(owner) {}
    void workflow_state(SolutionSessionId session, WorkflowId flow, bool busy) noexcept override {
        try { if (auto owner = output.lock()) { owner->workflow_state(session, flow, busy); } } catch (...) {
            // A notification must never turn an already admitted run into a rejection.
        }
    }
    void node_judgement(const workflow::RunIdentity& run,NodeId node,workflow::Judgement judgement) noexcept override {
        try {
            std::lock_guard lock(mutex);
            if(!active || *active!=run.snapshot)return;
            for(auto& weak:controllers)if(auto controller=weak.lock()) controller->inspection_result(judgement==workflow::Judgement::OK,controller_node_key(run.workflow,node));
        } catch (...) {}
    }
    std::mutex mutex;
    std::optional<SnapshotIdentity> active;
    std::vector<std::weak_ptr<SimulatedController>> controllers;
    std::weak_ptr<CommunicationOutput> output;
};
struct ConfigChange {
    bool reuse{};
    std::optional<bool> enable;
    bool base{};
    bool capture_timeout{};
    bool live_fields{};
};
ConfigChange compare_config(const DeviceResource& before, const ResourceDefinition& r,
    const std::filesystem::path& previous_directory = {}, const std::filesystem::path& directory = {})
{
    const auto& after = std::get<DeviceResource>(r.location);
    if (before == after && previous_directory == directory) { return {true, {}}; }
    if (before.adapter != after.adapter) { return {}; }
    if (!is_communication_adapter(after.adapter)) {
        if (!same_target(before, previous_directory, r, directory)) { return {}; }
        std::optional<bool> enabled;
        const ResourceDefinition old{r.id,r.name,r.kind,before};
        const auto same = []<class T>(const Result<T>& a,const Result<T>& b) {
            auto x=std::get_if<T>(&a), y=std::get_if<T>(&b); return x && y && *x==*y;
        };
        const auto old_base=camera_base_settings(old),new_base=camera_base_settings(r);
        const auto* x=std::get_if<std::optional<CameraBaseSettings>>(&old_base);
        const auto* y=std::get_if<std::optional<CameraBaseSettings>>(&new_base);
        if(!x || !y) return {};
        auto old_policy = camera_connection_settings(old), new_policy = camera_connection_settings(r);
        auto a = std::get_if<std::optional<CameraConnectionSettings>>(&old_policy);
        auto b = std::get_if<std::optional<CameraConnectionSettings>>(&new_policy);
        if (!a || !b || a->has_value()!=b->has_value()) { return {}; }
        if (*a) {
            if ((*a)->enabled!=(*b)->enabled) { enabled=(*b)->enabled; }
        }
        auto left=x->value_or(CameraBaseSettings{}),right=y->value_or(CameraBaseSettings{});
        // Splitting selects how this snapshot consumes a captured frame.
        // It does not switch the device's exposure mode or restart the stream.
        const bool routing = !same(camera_strobe_channels(old), camera_strobe_channels(r)) ||
            left.setup.batch_size != right.setup.batch_size ||
            left.setup.batch_wait != right.setup.batch_wait ||
            left.setup.profile.buffer_capacity != right.setup.profile.buffer_capacity;
        // These fields describe the next open or the editor, not writes to this handle.
        for (auto* setup : {&left.setup, &right.setup}) {
            setup->profile.favorites.clear();
            setup->profile.category = CameraCategory::Area;
            setup->profile.locator = {};
            setup->profile.load_wait_ms = 0;
            setup->load_user_set = false;
            setup->batch_size = 1;
            setup->batch_wait = {};
            setup->profile.buffer_capacity = 0;
        }
        if (left == right) {
            const auto original = camera_acquisition_settings(old), proposed = camera_acquisition_settings(r);
            if (same(original, proposed)) { return {true, enabled, false, routing}; }
            const auto* first = std::get_if<std::optional<CameraAcquisitionSettings>>(&original);
            const auto* next = std::get_if<std::optional<CameraAcquisitionSettings>>(&proposed);
            if (first && *first && next && *next && (*first)->mode == (*next)->mode) {
                return {true, enabled, false, true};
            }
        }
        // Undo of a live edit changes the next-open recipe only. Other device
        // configuration (triggering, buffering, routing) still requires the
        // existing publication and hardware validation path.
        const auto non_live = [](CameraBaseSettings& base) {
            base.exposure = {};
            base.gain = {};
            auto& setup = base.setup;
            setup.width.reset();
            setup.height.reset();
            setup.pixel_format.reset();
            setup.frame_rate.reset();
            setup.profile.bayer = BayerQuality::Balance;
            setup.profile.controls = {};
            std::erase_if(setup.profile.settings, [](const CameraFeatureSetting& f) {
                return !f.key.starts_with("Line") && !f.key.starts_with("Light") && !f.key.starts_with("Trigger") &&
                    !f.key.starts_with("UserSet") && f.key != "ActiveHigh";
            });
        };
        non_live(left);
        non_live(right);
        if (left == right && same(camera_acquisition_settings(old), camera_acquisition_settings(r)) &&
            same(camera_strobe_channels(old), camera_strobe_channels(r))) {
            return {true, enabled, true, false, true};
        }
        return {true,enabled,true};
    }
    // Changes to the PLC address book are local to each immutable snapshot.
    // Changing the address book must not interrupt other users of the socket.
    auto previous = communication_endpoint({r.id, r.name, r.kind, before});
    auto current = communication_endpoint(r);
    auto a = std::get_if<CommunicationEndpoint>(&previous), b = std::get_if<CommunicationEndpoint>(&current);
    if (a && b) { a->transport.upload=b->transport.upload; }
    if (!a || !b || a->host != b->host || a->port != b->port || a->unit != b->unit || a->receive_delimiter != b->receive_delimiter ||
        a->receive_mode != b->receive_mode || a->transport != b->transport ||
        bool(a->settings) != bool(b->settings) || (a->settings && a->settings->auto_reconnect != b->settings->auto_reconnect)) { return {}; }
    if (a->settings && a->settings->enabled != b->settings->enabled) { return {true, b->settings->enabled}; }
    return {true, {}};
}
Handle prepare(const ResourceDefinition& definition, const DeviceResource& config,const std::filesystem::path& directory,
    std::stop_token document)
{
    if (is_communication_adapter(config.adapter)) {
        auto lease = open_communication(definition);
        if (const auto* error = std::get_if<Diagnostic>(&lease)) { return *error; }
        return std::get<std::shared_ptr<CommunicationLease>>(std::move(lease));
    }
    auto owner = ManagedCamera::create(definition,directory,document);
    if (const auto* error = std::get_if<Diagnostic>(&owner)) { return *error; }
    return std::get<std::shared_ptr<ManagedCamera>>(std::move(owner));
}
Check disable(Device& d)
{
    if (auto camera = std::get_if<std::shared_ptr<ManagedCamera>>(&d.handle)) { return (*camera)->disconnect(); }
    if (auto comm = std::get_if<std::shared_ptr<CommunicationLease>>(&d.handle)) { (*comm)->disconnect(); }
    return std::monostate{};
}
Check enable(Device& d)
{
    if (auto p = std::get_if<std::shared_ptr<ManagedCamera>>(&d.handle)) { return (*p)->connect(); }
    if (auto p = std::get_if<std::shared_ptr<CommunicationLease>>(&d.handle)) { return (*p)->connect(); }
    return std::get<Diagnostic>(d.handle);
}
template<class Status>
DeviceStatus connection_status(const Status& s)
{
    using Phase = decltype(s.phase);
    DevicePhase phase{};
    switch (s.phase) {
    case Phase::Disabled: phase = DevicePhase::Disabled; break;
    case Phase::Offline: phase = DevicePhase::Offline; break;
    case Phase::Connecting: phase = DevicePhase::Connecting; break;
    case Phase::Connected: phase = DevicePhase::Connected; break;
    case Phase::Reconnecting: phase = DevicePhase::Reconnecting; break;
    default: break;
    }
    DeviceStatus result{phase,s.reconnect_attempts,s.last_error};
    if constexpr(std::is_same_v<Phase,CameraPhase>) {
        if (s.phase == CameraPhase::InitializationFailed) result.phase = DevicePhase::InitializationFailed;
        result.camera_loading = s.loading;
        result.camera_generation = s.camera_generation;
        result.acquisition_enabled = s.acquisition_enabled;
        result.manual_acquisition = s.manual_acquisition;
    }
    return result;
}
DeviceStatus inspect(const Device& d)
{
    if (auto error = std::get_if<Diagnostic>(&d.handle)) { return {DevicePhase::Offline, 0, *error}; }
    if (auto p = std::get_if<std::shared_ptr<ManagedCamera>>(&d.handle)) { return connection_status((*p)->status()); }
    auto lease=std::get<std::shared_ptr<CommunicationLease>>(d.handle);
    auto status=lease->status();
    auto view=connection_status(status);
    view.peers=status.peer_count;
    view.transport=status.transport;
    return view;
}
}

bool same_camera_capture_config(const ResourceDefinition& a,const ResourceDefinition& b)
{
    if(a.kind!=b.kind || a.id!=b.id)return false;
    if(a.location==b.location)return true;
    auto before=std::get_if<DeviceResource>(&a.location);
    if(!before || !std::holds_alternative<DeviceResource>(b.location))return false;
    const auto change=compare_config(*before,b);
    return change.reuse && !change.base && !change.enable && !change.capture_timeout;
}

struct CameraSetupSession::State {
    ResourceDefinition definition;
    std::filesystem::path directory;
    std::shared_ptr<ManagedCamera> camera;
    bool temporary;
    std::stop_token document;
    std::stop_source cancel;
    std::mutex mutex;
    std::shared_ptr<CameraDebugSession> access;
    std::mutex preview_io;
    std::stop_source preview_stop;
    std::weak_ptr<const int> staged;
    std::mutex parameter_io;
    std::optional<ResourceDefinition> edited;
    bool closed{};

    bool cancelled() const { return cancel.stop_requested() || document.stop_requested(); }
    const ResourceDefinition& draft() const { return edited ? *edited : definition; }
    Check record(ResourceDefinition next, const CameraBaseSettings& base,
        std::optional<CameraAcquisitionSettings> acquisition) {
        // The immutable address and connection settings have already been validated.
        auto config = camera_device_config(std::get<std::string>(camera_serial(next)),
            std::get<unsigned>(camera_strobe_channels(next)), acquisition,
            std::get<std::optional<CameraConnectionSettings>>(camera_connection_settings(next)), base);
        if (auto* d = std::get_if<Diagnostic>(&config)) { d->location.resource = next.id; return *d; }
        std::get<DeviceResource>(next.location).configuration = std::get<ConfigValue>(std::move(config));
        edited = std::move(next);
        return std::monostate{};
    }
    bool matches(const ResourceDefinition& next) const {
        return same_target(std::get<DeviceResource>(definition.location), directory, next, directory);
    }
    Diagnostic expired() const {
        return issue(ErrorCode::SourceCancelled, "相机配置会话已关闭或连接已失效。", definition.id);
    }
};

CameraSetupSession::CameraSetupSession(std::unique_ptr<State> state) : state_(std::move(state)) {}
CameraSetupSession::~CameraSetupSession() { (void)close(); }
bool CameraSetupSession::temporary() const noexcept { return state_->temporary; }

bool CameraSetupSession::same_connection() const
{
    std::lock_guard guard(state_->mutex);
    return !state_->cancelled() && state_->access && state_->access->same_connection();
}

Result<CameraIdentity> CameraSetupSession::identity() const
{
    std::lock_guard guard(state_->mutex);
    if (state_->cancelled() || !state_->access || !state_->access->current()) { return state_->expired(); }
    return state_->access->identity();
}

Result<CameraCapabilities> CameraSetupSession::refresh_features() const
{
    auto& s = *state_;
    std::lock_guard io(s.parameter_io);
    std::shared_ptr<CameraDebugSession> access;
    {
        std::lock_guard guard(s.mutex);
        if (s.cancelled() || !s.access || !s.staged.expired()) { return s.expired(); }
        access = s.access;
    }
    auto result = access->refresh_features();
    if (s.cancelled() || !access->same_connection()) { return s.expired(); }
    return result;
}

Result<CameraCapabilities> CameraSetupSession::write_feature(const CameraFeatureSetting& change, std::stop_token stop)
{
    auto& s = *state_;
    std::lock_guard io(s.parameter_io);
    std::shared_ptr<CameraDebugSession> access;
    {
        std::lock_guard guard(s.mutex);
        if (s.cancelled() || !s.access || !s.staged.expired()) { return s.expired(); }
        access = s.access;
    }
    std::stop_source command;
    const auto interrupt = [&] { command.request_stop(); };
    std::stop_callback cancelled(s.cancel.get_token(), interrupt);
    std::stop_callback closing(s.document, interrupt);
    std::stop_callback stopped(stop, interrupt);
    auto result = access->write_feature(change, command.get_token());
    if (auto* d = std::get_if<Diagnostic>(&result)) { return *d; }
    if (command.stop_requested() || !access->same_connection()) { return s.expired(); }
    // Build the exact definition this setup can confirm, using only explicit
    // successful edits, never an entire feature directory.
    auto next = s.draft();
    auto decoded = camera_base_settings(next);
    if (auto* d = std::get_if<Diagnostic>(&decoded)) { return *d; }
    auto base = std::get<std::optional<CameraBaseSettings>>(decoded).value_or(CameraBaseSettings{});
    auto merged = merge_camera_feature(base, change, std::get<CameraCapabilities>(result));
    if (auto* d = std::get_if<Diagnostic>(&merged)) { d->location.resource = next.id; return *d; }
    auto acquisition = std::get<std::optional<CameraAcquisitionSettings>>(camera_acquisition_settings(next));
    auto recorded = s.record(std::move(next), base, acquisition);
    if (auto* d = std::get_if<Diagnostic>(&recorded)) { return *d; }
    return result;
}

Result<CameraCapabilities> CameraSetupSession::set_trigger(const CameraAcquisitionSettings& request,
    std::optional<std::string> line, std::optional<double> delay, std::stop_token stop)
{
    auto& s = *state_;
    std::lock_guard io(s.parameter_io);
    std::shared_ptr<CameraDebugSession> access;
    {
        std::lock_guard guard(s.mutex);
        if (s.cancelled() || !s.access || !s.staged.expired()) { return s.expired(); }
        access = s.access;
    }
    std::stop_source command;
    const auto interrupt = [&] { command.request_stop(); };
    std::stop_callback cancelled(s.cancel.get_token(), interrupt);
    std::stop_callback closing(s.document, interrupt);
    std::stop_callback stopped(stop, interrupt);
    auto result = access->set_trigger(request, line, delay, command.get_token());
    if (auto* d = std::get_if<Diagnostic>(&result)) { return *d; }
    if (command.stop_requested() || !access->same_connection()) { return s.expired(); }
    auto next = s.draft();
    auto decoded = camera_base_settings(next);
    if (auto* d = std::get_if<Diagnostic>(&decoded)) { return *d; }
    auto base = std::get<std::optional<CameraBaseSettings>>(decoded).value_or(CameraBaseSettings{});
    if (request.mode == CameraMode::Hardware) {
        const auto& actual = std::get<CameraCapabilities>(result);
        base.trigger_line = actual.trigger_source;
        if (delay) { base.setup.trigger_delay_us = actual.trigger_delay_us; }
    }
    auto recorded = s.record(std::move(next), base, request);
    if (auto* d = std::get_if<Diagnostic>(&recorded)) { return *d; }
    return result;
}

Result<CameraControlState> CameraSetupSession::device_controls(std::string_view line,
    std::optional<CameraControlChange> change, std::stop_token stop)
{
    auto& s = *state_;
    std::lock_guard io(s.parameter_io);
    std::shared_ptr<CameraDebugSession> access;
    {
        std::lock_guard guard(s.mutex);
        if (s.cancelled() || !s.access || !s.staged.expired()) return s.expired();
        access = s.access;
    }
    std::stop_source command;
    const auto interrupt = [&] { command.request_stop(); };
    std::stop_callback cancelled(s.cancel.get_token(), interrupt);
    std::stop_callback closing(s.document, interrupt);
    std::stop_callback stopped(stop, interrupt);
    auto result = access->device_controls(line, change, command.get_token());
    if (auto* d = std::get_if<Diagnostic>(&result)) return *d;
    if (command.stop_requested() || !access->same_connection()) return s.expired();
    if (!change) return result;
    auto next = s.draft();
    auto decoded = camera_base_settings(next);
    if (auto* d = std::get_if<Diagnostic>(&decoded)) return *d;
    auto recipe = std::get<std::optional<CameraBaseSettings>>(decoded).value_or(CameraBaseSettings{});
    auto merged = merge_camera_control(recipe.setup.profile.controls, *change, std::get<CameraControlState>(result));
    if (auto* d = std::get_if<Diagnostic>(&merged)) return *d;
    auto mode = camera_acquisition_settings(next);
    if (auto* d = std::get_if<Diagnostic>(&mode)) return *d;
    auto recorded = s.record(std::move(next), recipe, std::get<std::optional<CameraAcquisitionSettings>>(mode));
    if (auto* d = std::get_if<Diagnostic>(&recorded)) return *d;
    return result;
}

Check CameraSetupSession::pulse_output(std::string_view line, std::stop_token stop)
{
    auto& s = *state_;
    std::unique_lock io(s.parameter_io, std::try_to_lock);
    if (!io) return issue(ErrorCode::InputUnavailable, "设备控制操作尚未完成。", s.definition.id);
    std::shared_ptr<CameraDebugSession> access;
    {
        std::lock_guard guard(s.mutex);
        if (s.cancelled() || !s.access || !s.staged.expired()) return s.expired();
        access = s.access;
    }
    std::stop_source command;
    const auto interrupt = [&] { command.request_stop(); };
    std::stop_callback cancelled(s.cancel.get_token(), interrupt);
    std::stop_callback closing(s.document, interrupt);
    std::stop_callback stopped(stop, interrupt);
    auto sent = access->pulse_output(line, command.get_token());
    if (auto* d = std::get_if<Diagnostic>(&sent)) return *d;
    if (command.stop_requested() || !access->same_connection())
        return issue(ErrorCode::SourceCancelled, "连接已失效，电平触发结果未知，未重试。", s.definition.id);
    return sent;
}

Check CameraSetupSession::save_user_set()
{
    auto& s = *state_;
    std::lock_guard io(s.parameter_io);
    std::shared_ptr<CameraDebugSession> access;
    {
        std::lock_guard guard(s.mutex);
        if (s.cancelled() || !s.access || !s.staged.expired()) { return s.expired(); }
        access = s.access;
    }
    auto result = access->save_user_set();
    if (s.cancelled() || !access->same_connection()) { return s.expired(); }
    return result;
}

Result<CameraCurrentSettings> CameraSetupSession::current_settings() const
{
    std::lock_guard guard(state_->mutex);
    if (state_->cancelled() || !state_->access) { return state_->expired(); }
    auto values = state_->access->current_settings();
    if (state_->cancelled() || !state_->access->same_connection()) { return state_->expired(); }
    if (auto* d = std::get_if<Diagnostic>(&values)) { d->location.resource = state_->definition.id; }
    return values;
}

Result<CameraDebugFrame> CameraSetupSession::preview(CameraMode mode, std::chrono::milliseconds timeout, std::stop_token stop)
{
    auto& s = *state_;
    std::lock_guard io(s.preview_io);
    std::shared_ptr<CameraDebugSession> access;
    std::stop_token preview;
    {
        std::lock_guard guard(s.mutex);
        if (s.cancelled() || !s.access || !s.staged.expired()) { return s.expired(); }
        access = s.access;
        preview = s.preview_stop.get_token();
    }
    std::stop_source source;
    const auto interrupt = [&] { source.request_stop(); };
    std::stop_callback cancelled(s.cancel.get_token(), interrupt);
    std::stop_callback closing(s.document, interrupt);
    std::stop_callback stopped(stop, interrupt);
    std::stop_callback ending(preview, interrupt);
    auto result = access->next(mode, timeout, true, source.get_token());
    if (auto* failure = std::get_if<Diagnostic>(&result)) {
        failure->location.resource = s.definition.id;
        return result;
    }
    if (source.stop_requested() || !access->same_connection()) { return s.expired(); }
    return result;
}

Check CameraSetupSession::stop_preview()
{
    auto& s = *state_;
    {
        std::lock_guard cancel(s.mutex);
        s.preview_stop.request_stop();
    }
    std::lock_guard io(s.preview_io);
    std::lock_guard guard(s.mutex);
    s.preview_stop = std::stop_source{};
    if (!s.access) { return std::monostate{}; }
    auto result = s.access->stop_preview();
    if (auto* failure = std::get_if<Diagnostic>(&result)) { failure->location.resource = s.definition.id; }
    return result;
}

Check CameraSetupSession::set_acquisition(bool start)
{
    auto& s = *state_;
    std::lock_guard guard(s.mutex);
    if (s.cancelled() || !s.access || !s.staged.expired()) { return s.expired(); }
    auto result = s.access->set_acquisition(start);
    if (auto* failure = std::get_if<Diagnostic>(&result)) { failure->location.resource = s.definition.id; }
    return result;
}

bool CameraSetupSession::acquiring() const
{
    std::lock_guard guard(state_->mutex);
    if (state_->cancelled() || !state_->access) return false;
    // A preview has a separate lifetime. Starting it must not turn on the
    // acquisition switch, but an active production receiver can be stopped.
    return state_->access->manual_acquisition() ||
        (state_->access->capabilities().stream_use == CameraStreamUse::Production && state_->access->acquiring());
}

CameraCapabilities CameraSetupSession::capabilities() const
{
    std::lock_guard guard(state_->mutex);
    return !state_->cancelled() && state_->access ? state_->access->capabilities() : CameraCapabilities{};
}

Check CameraSetupSession::close()
{
    {
        std::lock_guard guard(state_->mutex);
        if (state_->closed) { return std::monostate{}; }
        if (!state_->cancelled() && !state_->staged.expired()) {
            return issue(ErrorCode::InputUnavailable, "相机配置正在提交。", state_->definition.id);
        }
        state_->cancel.request_stop();
    }
    std::scoped_lock io(state_->preview_io, state_->parameter_io);
    std::lock_guard guard(state_->mutex);
    if (std::exchange(state_->closed, true)) { return std::monostate{}; }
    Check result = std::monostate{};
    if (state_->access) { result = state_->access->stop_preview(); }
    state_->access.reset();
    auto owner = std::move(state_->camera);
    if (state_->temporary) {
        auto closed = owner->disconnect();
        if (std::holds_alternative<std::monostate>(result)) { result = std::move(closed); }
    }
    if (auto* failure = std::get_if<Diagnostic>(&result)) { failure->location.resource = state_->definition.id; }
    return result;
}

struct SolutionDevices::Impl {
    // A catalog change retires old handles before publishing replacements. Device
    // commands share this lock, so disconnect can cancel an outstanding connect.
    std::shared_mutex mutex;
    std::map<ResourceId, Device> devices;
    // Neither map is part of the execution catalog. In particular find() must
    // never make a setup connection available to a production node or stream.
    std::map<ResourceId, std::weak_ptr<CameraSetupSession>> pending;
    std::map<ResourceId, Device> confirmed;
    std::optional<std::uint64_t> document_generation;
    std::optional<SnapshotIdentity> active;
    std::set<SolutionSessionId> retired;
    bool closed{};
    bool pending_base_change{};
    std::shared_ptr<CommunicationOutput> output = std::make_shared<CommunicationOutput>();
    std::shared_ptr<ActivitySink> activity = std::make_shared<ActivitySink>(output);
    std::stop_token installed_lifetime;
    std::stop_token document_lifetime;
    std::optional<std::stop_callback<std::function<void()>>> cancellation;
    std::condition_variable_any transferred;
    const CameraSetupCommit* preparing{};
    std::set<ResourceId> replacing;

    std::shared_ptr<CameraSetupSession> temporary_setup(const ResourceDefinition& r) const {
        const auto it = pending.find(r.id);
        if (it == pending.end()) { return {}; }
        auto setup = it->second.lock();
        if (!setup || !setup->temporary() || setup->state_->cancelled() || !setup->state_->matches(r)) { return {}; }
        return setup;
    }

    Result<Device*> managed(const ResourceDefinition& r) {
        if (replacing.contains(r.id)) { return issue(ErrorCode::InputUnavailable, "相机正在提交变更。", r.id); }
        const auto it = confirmed.find(r.id);
        if (!closed && !document_lifetime.stop_requested() && it != confirmed.end() &&
            same_target(it->second, r, it->second.directory)) { return &it->second; }
        const auto active_camera = devices.find(r.id);
        if (!closed && !document_lifetime.stop_requested() && active_camera != devices.end() &&
            std::holds_alternative<std::shared_ptr<ManagedCamera>>(active_camera->second.handle) &&
            same_target(active_camera->second, r, active_camera->second.directory)) {
            return &active_camera->second;
        }
        return find(r);
    }
    Result<Device*> find(const ResourceDefinition& r, std::optional<SnapshotIdentity> id = {})
    {
        const auto* config = std::get_if<DeviceResource>(&r.location);
        if (closed || document_lifetime.stop_requested() || !config || r.kind != ResourceKind::Device) {
            return issue(ErrorCode::InvalidResource, "Device service is closed or the selected resource is not a device.", r.id);
        }
        if (replacing.contains(r.id)) { return issue(ErrorCode::InputUnavailable, "相机正在提交变更。", r.id); }
        auto it = devices.find(r.id);
        const auto change = it == devices.end() ? ConfigChange{} : compare_config(it->second.config, r);
        if (change.base || change.capture_timeout) {
            return it->second.base_error.value_or(issue(ErrorCode::ResourceVersionMismatch,"相机基础参数尚未应用到当前连接。",r.id));
        }
        if (!change.reuse ||
            (id && (!active || active->session != id->session || id->snapshot > active->snapshot ||
                id->snapshot.value() < it->second.since))) {
            return issue(ErrorCode::ResourceVersionMismatch, "设备定义尚未发布或已变更。请先保存并安装方案，或发布运行配置。", r.id);
        }
        if (auto error = std::get_if<Diagnostic>(&it->second.handle)) { return *error; }
        return &it->second;
    }
    void install(SnapshotIdentity id, std::span<const ResourceDefinition> definitions,
        const std::vector<workflow::CommunicationSignalRule>& rules, std::stop_token lifetime,
        const std::filesystem::path& directory);

    bool installed(SnapshotIdentity id) const { return active == id && !pending_base_change; }

    void clear(bool keep_cameras = false) {
        {
            const std::lock_guard guard(activity->mutex);
            activity->active.reset();
            activity->controllers.clear();
        }
        if (active) { output->cancel(active->session); }
        output->clear();
        cancellation.reset();
        installed_lifetime = {};
        for (auto it = devices.begin(); it != devices.end();) {
            auto& d = it->second;
            if (keep_cameras && !confirmed.contains(it->first)) {
                if (auto* camera = std::get_if<std::shared_ptr<ManagedCamera>>(&d.handle)) {
                    (*camera)->observe_connection({});
                    (*camera)->retire_borrowers();
                    d.watching_camera.reset();
                    confirmed.insert(devices.extract(it++));
                    continue;
                }
            }
            (void)disable(d);
            ++it;
        }
        devices.clear();
        active.reset();
        pending_base_change = false;
    }
};

SolutionDevices::SolutionDevices(std::stop_token document_lifetime) : impl_(std::make_shared<Impl>())
{ impl_->document_lifetime = document_lifetime; }
SolutionDevices::~SolutionDevices() { close(); }
void SolutionDevices::activate(SnapshotIdentity id, std::span<const ResourceDefinition> definitions,
    const std::vector<workflow::CommunicationSignalRule>& rules, std::stop_token lifetime,const std::filesystem::path& directory)
{
    if (impl_->document_lifetime.stop_possible()) { lifetime = impl_->document_lifetime; }
    {
        const std::shared_lock read(impl_->mutex);
        if (impl_->closed || lifetime.stop_requested() || impl_->installed(id)) { return; }
    }
    std::unique_lock lock(impl_->mutex);
    impl_->transferred.wait(lock, lifetime, [&] { return !impl_->preparing || impl_->closed; });
    if (lifetime.stop_requested() || impl_->installed_lifetime.stop_requested() || impl_->closed || impl_->installed(id) ||
        impl_->retired.contains(id.session) || (impl_->active && (impl_->active->session != id.session ||
        impl_->active->snapshot > id.snapshot))) { return; }
    try {
        impl_->install(id, definitions, rules, lifetime, directory);
    } catch (...) {
        // Initial activation can fail after some connections have already started.
        // There is no published session for release() yet. Leave this session retryable.
        if (!impl_->active) { impl_->clear(); }
        throw;
    }
    impl_->active = id;
}

void SolutionDevices::Impl::install(SnapshotIdentity id, std::span<const ResourceDefinition> definitions,
    const std::vector<workflow::CommunicationSignalRule>& rules, std::stop_token lifetime,
    const std::filesystem::path& directory)
{
    std::map<ResourceId, ConfigChange> keep;
    for (const auto& r : definitions) {
        const auto* config = std::get_if<DeviceResource>(&r.location);
        if (config && r.kind == ResourceKind::Device) {
            auto accepted = confirmed.find(r.id);
            if (accepted != confirmed.end() && same_target(accepted->second, r, directory)) {
                if (const auto stale = devices.find(r.id); stale != devices.end() &&
                    std::holds_alternative<Diagnostic>(stale->second.handle)) { devices.erase(stale); }
                if (!devices.contains(r.id)) {
                    accepted->second.since = id.snapshot.value();
                    devices.insert(confirmed.extract(accepted));
                }
            }
            const auto it = devices.find(r.id);
            if (it != devices.end()) {
                const auto change = compare_config(it->second.config, r, it->second.directory, directory);
                if (change.reuse) { keep.emplace(r.id, change); }
            }
        }
    }
    for (auto it = devices.begin(); it != devices.end();) {
        if (keep.contains(it->first)) { ++it; continue; }
        if (it->second.watching_camera) {
            std::get<std::shared_ptr<ManagedCamera>>(it->second.handle)->observe_connection({});
        }
        (void)disable(it->second);
        it = devices.erase(it);
    }
    std::map<ResourceId, bool> enable_changes;
    for (const auto& r : definitions) {
        const auto* config = std::get_if<DeviceResource>(&r.location);
        if (!config || r.kind != ResourceKind::Device) { continue; }
        auto it = devices.find(r.id);
        if (it == devices.end()) {
            // Reinstalling an existing snapshot may adopt an explicitly reconnected
            // camera, but must not resurrect a removed camera from old definitions.
            if (active == id && !confirmed.contains(r.id)) { continue; }
            auto handle = confirmed.contains(r.id) ?
                Handle{issue(ErrorCode::ResourceVersionMismatch, "已确认相机与发布目标、CTI 路径或访问角色不符。", r.id)} :
                prepare(r, *config, directory, document_lifetime);
            it = devices.emplace(r.id, Device{*config, id.snapshot.value(), std::move(handle), {}, {}, directory}).first;
        } else if (it->second.config != *config || it->second.directory != directory || it->second.software) {
            const auto& changes = keep.at(r.id);
            const auto enabled = changes.enable;
            if (changes.base) {
                if (auto* cam=std::get_if<std::shared_ptr<ManagedCamera>>(&it->second.handle)) {
                    if (enabled && !*enabled) { (void)disable(it->second); }
                    auto applied=(*cam)->update_base(r);
                    if (auto* e=std::get_if<Diagnostic>(&applied)) { it->second.base_error=*e; continue; }
                    it->second.since=id.snapshot.value();
                }
            }
            if (auto* cam = std::get_if<std::shared_ptr<ManagedCamera>>(&it->second.handle)) {
                auto updated = (*cam)->update_policy(r, directory);
                if (auto* e = std::get_if<Diagnostic>(&updated)) { it->second.base_error = *e; continue; }
                if (changes.capture_timeout) { it->second.since = id.snapshot.value(); }
            }
            if (enabled) { enable_changes.emplace(r.id, *enabled); }
            if (enabled && !*enabled && is_communication_adapter(config->adapter)) { (void)disable(it->second); }
            if (auto comm = std::get_if<std::shared_ptr<CommunicationLease>>(&it->second.handle)) {
                auto endpoint = communication_endpoint(r);
                if (auto* cfg = std::get_if<CommunicationEndpoint>(&endpoint)) {
                    (*comm)->set_upload_enabled(cfg->transport.upload);
                    (*comm)->configure_polling(cfg->addresses);
                }
            }
            it->second.config = *config;
            it->second.software.reset();
            it->second.directory = directory;
        }
        it->second.base_error.reset();
    }
    CommunicationOutput::Targets targets;
    std::set<ResourceId> watched;
    for (const auto& rule : rules) {
        if (!rule.enabled) { continue; }
        if (const auto* edge = std::get_if<workflow::CameraStateSignal>(&rule.source)) { watched.insert(edge->camera); }
        if (targets.contains(rule.device)) { continue; }
        const auto it = devices.find(rule.device);
        if (it == devices.end()) { continue; }
        const auto* comm = std::get_if<std::shared_ptr<CommunicationLease>>(&it->second.handle);
        if (!comm) { continue; }
        const auto r = std::ranges::find(definitions, rule.device, &ResourceDefinition::id);
        if (r == definitions.end()) { continue; }
        const auto decoded = communication_endpoint(*r);
        if (const auto* cfg = std::get_if<CommunicationEndpoint>(&decoded)) {
            targets.emplace(r->id, (*comm)->borrow(r->name, cfg->addresses));
        }
    }
    if (lifetime.stop_possible() && installed_lifetime != lifetime) {
        installed_lifetime = lifetime;
        cancellation.emplace(lifetime, [owner = output, session = id.session] { owner->cancel(session); });
    }
    {
        std::lock_guard guard(activity->mutex);
        activity->active=id;
        auto& list=activity->controllers;list.clear();
        for(const auto& [key,device]:devices) {
            if(auto lease=std::get_if<std::shared_ptr<CommunicationLease>>(&device.handle))
                if(auto controller=(*lease)->simulated_controller())list.push_back(controller);
        }
    }
    output->publish(id, rules, targets, installed_lifetime, definitions);
    for (auto& [key, d] : devices) {
        if (auto* comm = std::get_if<std::shared_ptr<CommunicationLease>>(&d.handle)) {
            if (const auto it = enable_changes.find(key); it != enable_changes.end() && it->second &&
                (*comm)->status().phase == CommunicationPhase::Disabled) { (void)enable(d); }
            (*comm)->activate();
        }
    }
    for (auto& [key, d] : devices) {
        const auto* cam = std::get_if<std::shared_ptr<ManagedCamera>>(&d.handle);
        if (!cam) { continue; }
        const bool watch = watched.contains(key);
        if (static_cast<bool>(d.watching_camera) != watch) {
            if (watch) {
                d.watching_camera = std::make_shared<const int>(0);
                (*cam)->observe_connection([owner = std::weak_ptr{output}, session = id.session, key,
                    watch_token = std::weak_ptr{d.watching_camera}](bool online) {
                    if (watch_token.expired()) { return; }
                    if (auto channel = owner.lock()) { channel->camera_state(session, key, online); }
                });
            } else {
                d.watching_camera.reset();
                (*cam)->observe_connection({});
            }
        }
        if (const auto it = enable_changes.find(key); it != enable_changes.end()) {
            if (!it->second) { (void)disable(d); }
            else if (inspect(d).phase == DevicePhase::Disabled) { (void)enable(d); }
        }
        (*cam)->activate();
    }
    // Acquisition of an installed snapshot only needs another pass after a failed camera update.
    pending_base_change = std::ranges::any_of(devices, [](const auto& entry) { return entry.second.base_error.has_value(); });
}
void SolutionDevices::solution_loaded(SnapshotIdentity id)
{
    {
        std::shared_lock lock(impl_->mutex);
        if (!impl_->active || *impl_->active!=id) return;
        for(const auto& [key,entry]:impl_->devices)
            if(const auto* camera=std::get_if<std::shared_ptr<ManagedCamera>>(&entry.handle)) (*camera)->solution_loaded();
    }
    impl_->output->solution_loaded(id);
}
std::shared_ptr<workflow::WorkflowActivitySink> SolutionDevices::activity_sink() const noexcept { return impl_->activity; }
CommunicationOutputStatus SolutionDevices::output_status() const { return impl_->output->status(); }
void SolutionDevices::release(SolutionSessionId session)
{
    const std::lock_guard lock(impl_->mutex);
    if (impl_->active && impl_->active->session == session) {
        impl_->retired.insert(session);
        impl_->clear(impl_->document_lifetime.stop_possible() && !impl_->document_lifetime.stop_requested());
    }
}
void SolutionDevices::close()
{
    std::vector<std::shared_ptr<CameraSetupSession>> pending;
    std::map<ResourceId, Device> confirmed;
    {
        const std::lock_guard lock(impl_->mutex);
        impl_->closed = true;
        impl_->transferred.notify_all();
        for (auto& [_, weak] : impl_->pending) {
            if (auto setup = weak.lock()) {
                setup->state_->cancel.request_stop();
                pending.push_back(std::move(setup));
            }
        }
        impl_->pending.clear();
        confirmed.swap(impl_->confirmed);
        impl_->clear();
    }
    for (auto& setup : pending) { (void)setup->close(); }
    for (auto& [_, d] : confirmed) { (void)disable(d); }
}
Result<std::shared_ptr<CameraSetupSession>> SolutionDevices::begin_camera_setup(
    const ResourceDefinition& r, const std::filesystem::path& directory, std::uint64_t generation,
    std::stop_token stop, bool borrow_only)
{
    const auto cancelled = [&] { return issue(ErrorCode::SourceCancelled, "相机连接请求已取消。", r.id); };
    if (stop.stop_requested() || impl_->document_lifetime.stop_requested()) { return cancelled(); }
    std::shared_ptr<CameraSetupSession> setup;
    std::shared_ptr<ManagedCamera> owner;
    {
        std::lock_guard lock(impl_->mutex);
        if (impl_->closed || impl_->document_lifetime.stop_requested()) { return cancelled(); }
        if (impl_->preparing) { return issue(ErrorCode::InputUnavailable, "相机清单正在提交。", r.id); }
        if (impl_->document_generation && *impl_->document_generation != generation) {
            return issue(ErrorCode::ResourceVersionMismatch, "相机配置不属于当前文档。", r.id);
        }
        std::erase_if(impl_->pending, [](const auto& entry) { return entry.second.expired(); });
        if (const auto it = impl_->pending.find(r.id); it != impl_->pending.end()) {
            if (auto old = it->second.lock(); old && !old->state_->cancelled()) {
                std::lock_guard guard(old->state_->mutex);
                if (old->temporary() || !old->state_->access || old->state_->access->same_connection()) {
                    return issue(ErrorCode::InputUnavailable, "该相机已有配置会话。", r.id);
                }
            }
        }
        for (auto* catalog : {&impl_->confirmed, &impl_->devices}) {
            const auto it = catalog->find(r.id);
            if (it == catalog->end()) { continue; }
            if (is_communication_adapter(it->second.config.adapter)) {
                return issue(ErrorCode::ResourceKindMismatch, "此资源标识已分配给通信设备。", r.id);
            }
            if (auto* cam = std::get_if<std::shared_ptr<ManagedCamera>>(&it->second.handle)) {
                if (!same_target(it->second, r, directory)) {
                    if ((*cam)->in_production()) {
                        return issue(ErrorCode::InputUnavailable, "请先停止使用该相机的流程，再更换目标。", r.id);
                    }
                    continue;
                }
                const auto phase = (*cam)->status().phase;
                if (phase != CameraPhase::Disabled && phase != CameraPhase::Offline) { owner = *cam; }
                break;
            }
        }
        const bool temporary = !owner;
        if (temporary) {
            if (borrow_only) { return issue(ErrorCode::InputUnavailable, "当前相机尚未连接。", r.id); }
            auto created = ManagedCamera::create(r, directory, impl_->document_lifetime);
            if (const auto* d = std::get_if<Diagnostic>(&created)) { return *d; }
            owner = std::get<std::shared_ptr<ManagedCamera>>(std::move(created));
        }
        auto state = std::make_unique<CameraSetupSession::State>(r, directory, owner, temporary, impl_->document_lifetime);
        setup.reset(new CameraSetupSession(std::move(state)));
        impl_->document_generation = generation;
        impl_->pending.insert_or_assign(r.id, setup);
    }
    auto& s = *setup->state_;
    std::stop_callback cancel(stop, [&s] { s.cancel.request_stop(); });
    // No catalog lock across SDK I/O. Reusing a published camera must never
    // change its stream, reload its user set, or publish new status signals.
    if (s.temporary) {
        auto opened = owner->connect(s.cancel.get_token());
        if (auto* failure = std::get_if<Diagnostic>(&opened)) { return *failure; }
    }
    if (s.cancelled()) { return cancelled(); }
    auto debug = owner->debug();
    if (const auto* failure = std::get_if<Diagnostic>(&debug)) { return *failure; }
    {
        std::shared_lock lock(impl_->mutex);
        std::lock_guard guard(s.mutex);
        auto it = impl_->pending.find(r.id);
        if (impl_->closed || s.cancelled() || it == impl_->pending.end() || it->second.lock() != setup) {
            return cancelled();
        }
        s.access = std::get<std::shared_ptr<CameraDebugSession>>(std::move(debug));
        if (!s.access->same_connection()) { return cancelled(); }
    }
    return setup;
}

struct CameraSetupCommit::State {
    struct Policy {
        std::shared_ptr<ManagedCamera> owner;
        DeviceResource previous;
        ResourceDefinition definition;
        std::filesystem::path directory;
    };
    std::shared_ptr<SolutionDevices::Impl> service;
    std::shared_ptr<const int> reservation = std::make_shared<const int>(0);
    std::vector<std::shared_ptr<CameraSetupSession>> sessions;
    std::map<ResourceId, Device> incoming;
    std::multimap<ResourceId, Device> retired;
    std::vector<Policy> policies;
    std::optional<SnapshotIdentity> reinstall;
    bool committed{}, cleaned{};
};

CameraSetupCommit::CameraSetupCommit(std::unique_ptr<State> state) : state_(std::move(state)) {}

CameraSetupCommit::~CameraSetupCommit()
{
    auto& service = *state_->service;
    if (state_->committed) {
        (void)cleanup();
        return;
    }
    state_->reservation.reset();
    std::lock_guard lock(service.mutex);
    if (service.preparing == this) {
        service.preparing = nullptr;
        service.replacing.clear();
        service.transferred.notify_all();
    }
}

void CameraSetupCommit::commit()
{
    auto& batch = *state_;
    auto& service = *batch.service;
    std::lock_guard lock(service.mutex);
    if (batch.committed || service.preparing != this || service.closed || service.document_lifetime.stop_requested()) { return; }
    // All nodes have been allocated and all fallible decisions taken on the worker.
    for (auto id : service.replacing) {
        for (auto* catalog : {&service.confirmed, &service.devices}) {
            if (auto node = catalog->extract(id); !node.empty()) {
                node.mapped().watching_camera.reset();
                batch.retired.insert(std::move(node));
            }
        }
    }
    service.confirmed.merge(batch.incoming);
    if (batch.reinstall && batch.reinstall == service.active) { service.pending_base_change = true; }
    for (auto& setup : batch.sessions) {
        auto& s = *setup->state_;
        std::lock_guard guard(s.mutex);
        s.closed = true;
        s.access.reset();
        s.camera.reset();
        service.pending.erase(s.definition.id);
    }
    batch.committed = true;
    service.preparing = nullptr;
    service.replacing.clear();
    service.transferred.notify_all();
}

Check CameraSetupCommit::cleanup()
{
    auto& batch = *state_;
    if (!batch.committed) {
        return Diagnostic{ErrorCode::SourceCancelled, Severity::Error, {}, "相机配置未提交或文档已关闭。"};
    }
    if (std::exchange(batch.cleaned, true)) { return std::monostate{}; }
    std::optional<Diagnostic> first;
    for (auto& [id, retired] : batch.retired) {
        auto released = disable(retired);
        if (auto* d = std::get_if<Diagnostic>(&released); d && !first) { first = *d; first->location.resource = id; }
    }
    batch.retired.clear();
    auto& service = *batch.service;
    std::lock_guard lock(service.mutex);
    if (!service.closed && !service.document_lifetime.stop_requested()) {
        for (auto& policy : batch.policies) {
            for (auto* catalog : {&service.confirmed, &service.devices}) {
                const auto it = catalog->find(policy.definition.id);
                if (it == catalog->end()) { continue; }
                const auto* owner = std::get_if<std::shared_ptr<ManagedCamera>>(&it->second.handle);
                if (!owner || *owner != policy.owner || it->second.recipe() != policy.previous ||
                    it->second.directory != policy.directory) { continue; }
                auto updated = (*owner)->update_policy(policy.definition, policy.directory);
                if (auto* d = std::get_if<Diagnostic>(&updated)) {
                    if (!first) { first = *d; }
                } else {
                    const auto& next = std::get<DeviceResource>(policy.definition.location);
                    if (catalog == &service.confirmed) { it->second.config = next; it->second.software.reset(); }
                    else { it->second.software = next; }
                    it->second.directory = policy.directory;
                }
                break;
            }
        }
    }
    if (first) { return *first; }
    return std::monostate{};
}

Check SolutionDevices::commit_camera_setup(const std::shared_ptr<CameraSetupSession>& setup, std::uint64_t generation)
{
    if (!setup) { return Diagnostic{ErrorCode::InvalidResource, Severity::Error, {}, "缺少相机配置会话。"}; }
    const auto definition = [&] {
        std::lock_guard io(setup->state_->parameter_io);
        return setup->state_->draft();
    }();
    auto prepared = stage_camera_setups({&setup, 1}, {&definition, 1}, generation, false);
    if (auto* failure = std::get_if<Diagnostic>(&prepared)) { return *failure; }
    auto batch = std::get<std::shared_ptr<CameraSetupCommit>>(std::move(prepared));
    batch->commit();
    return batch->cleanup();
}

Result<std::shared_ptr<CameraSetupCommit>> SolutionDevices::prepare_camera_setups(
    std::span<const std::shared_ptr<CameraSetupSession>> sessions, std::span<const ResourceDefinition> definitions,
    std::uint64_t generation)
{
    return stage_camera_setups(sessions, definitions, generation, true);
}

Result<std::shared_ptr<CameraSetupCommit>> SolutionDevices::stage_camera_setups(
    std::span<const std::shared_ptr<CameraSetupSession>> sessions, std::span<const ResourceDefinition> definitions,
    std::uint64_t generation, bool complete_catalog)
{
    auto batch = std::make_unique<CameraSetupCommit::State>();
    batch->service = impl_;
    std::map<ResourceId, const ResourceDefinition*> catalog;
    for (const auto& r : definitions) {
        if (!catalog.emplace(r.id, &r).second) {
            return issue(ErrorCode::DuplicateIdentity, "相机清单中存在重复的资源标识。", r.id);
        }
    }
    {
        std::shared_lock lock(impl_->mutex);
        if (impl_->closed || impl_->preparing || impl_->document_lifetime.stop_requested() ||
            (impl_->document_generation && impl_->document_generation != generation)) {
            return Diagnostic{ErrorCode::ResourceVersionMismatch, Severity::Error, {}, "相机配置会话不属于当前可编辑文档。"};
        }
        for (const auto& setup : sessions) {
            if (!setup) { return Diagnostic{ErrorCode::InvalidResource, Severity::Error, {}, "缺少相机配置会话。"}; }
            const auto id = setup->state_->definition.id;
            const auto pending = impl_->pending.find(id);
            if (pending == impl_->pending.end() || pending->second.lock() != setup) {
                return issue(ErrorCode::ResourceVersionMismatch, "配置会话已变更或已关闭。", id);
            }
            auto& s = *setup->state_;
            std::lock_guard guard(s.mutex);
            if (!s.staged.expired()) { return issue(ErrorCode::InputUnavailable, "相机配置正在提交。", id); }
            s.staged = batch->reservation;
        }
    }
    for (const auto& setup : sessions) {
        auto stopped = setup->stop_preview();
        if (auto* failure = std::get_if<Diagnostic>(&stopped)) { return *failure; }
        // New commands are fenced by staged. Wait for an admitted write and
        // its readback before comparing the editor's proposed definition.
        std::lock_guard io(setup->state_->parameter_io);
    }
    std::set<ResourceId> replacing, seen;
    std::lock_guard lock(impl_->mutex);
    if (impl_->closed || impl_->document_lifetime.stop_requested() || impl_->preparing ||
        (impl_->document_generation && impl_->document_generation != generation)) {
        return Diagnostic{ErrorCode::ResourceVersionMismatch, Severity::Error, {}, "相机配置会话不属于当前可编辑文档。"};
    }
    for (const auto& setup : sessions) {
        auto& s = *setup->state_;
        const auto id = s.definition.id;
        const auto pending = impl_->pending.find(id);
        const auto item = catalog.find(id);
        if (pending == impl_->pending.end() || pending->second.lock() != setup || item == catalog.end() ||
            !seen.insert(id).second || !s.matches(*item->second)) {
            return issue(ErrorCode::ResourceVersionMismatch, "配置会话已变更或与提交目标不符。", id);
        }
        std::lock_guard guard(s.mutex);
        if (s.closed || s.cancelled() || !s.access || !s.access->current()) { return s.expired(); }
        const auto& next = *item->second;
        auto channels = camera_strobe_channels(next);
        if (auto* failure = std::get_if<Diagnostic>(&channels)) return *failure;
        if (const auto count = std::get<unsigned>(channels)) {
            const auto caps = s.access->capabilities();
            if (std::ranges::find(caps.strobe_counts, count) == caps.strobe_counts.end())
                return issue(ErrorCode::MissingCapability, "当前设备的曝光数或帧布局不支持所选拆图数量。", id);
        }
        const auto applied = compare_config(std::get<DeviceResource>(s.draft().location), next);
        // A borrowed, untouched row can also follow a just-confirmed results
        // panel edit, even before the queued reconciliation reaches the catalog.
        const bool untouched = !s.temporary && !s.edited;
        if (!applied.reuse || (applied.base && (!untouched || !applied.live_fields)) ||
            (untouched && !s.camera->matches_live_recipe(next))) {
            return issue(ErrorCode::ResourceVersionMismatch, "相机配置与实际生效的采集参数不符。", id);
        }
        if (s.temporary) {
            replacing.insert(id);
            const auto& initial = std::get<DeviceResource>(s.definition.location);
            batch->incoming.emplace(id, Device{initial, 0, s.camera, {}, {}, s.directory});
            const auto previous = impl_->devices.find(id);
            if (previous != impl_->devices.end()) {
                if (is_communication_adapter(previous->second.config.adapter)) {
                    return issue(ErrorCode::ResourceKindMismatch, "此资源标识已分配给通信设备。", id);
                }
                if (previous->second.config == initial && initial == std::get<DeviceResource>(next.location) &&
                    same_target(previous->second, next, s.directory)) {
                    batch->reinstall = impl_->active;
                }
            }
            if (s.definition.location != next.location) {
                batch->policies.push_back({s.camera, std::get<DeviceResource>(s.definition.location), next, s.directory});
            }
        }
        batch->sessions.push_back(setup);
    }
    for (const auto* owners : {&impl_->devices, &impl_->confirmed}) {
        for (const auto& [id, d] : *owners) {
            const auto* cam = std::get_if<std::shared_ptr<ManagedCamera>>(&d.handle);
            if (!cam || (!complete_catalog && !seen.contains(id))) { continue; }
            const auto item = catalog.find(id);
            if (item == catalog.end() || replacing.contains(id) || !same_target(d, *item->second, d.directory)) {
                if ((*cam)->in_production()) {
                    return issue(ErrorCode::InputUnavailable, "请先停止占用这台相机的生产采集。", id);
                }
                replacing.insert(id);
                continue;
            }
            const auto& next = *item->second;
            const auto change = compare_config(d.recipe(), next);
            if (seen.contains(id) && !change.reuse) {
                return issue(ErrorCode::ResourceVersionMismatch, "采集参数与当前连接不符，请重新读取。", id);
            }
            if (change.reuse && (!change.base || seen.contains(id)) &&
                d.recipe() != std::get<DeviceResource>(next.location)) {
                batch->policies.push_back({*cam, d.recipe(), next, d.directory});
            }
        }
    }
    auto prepared = std::shared_ptr<CameraSetupCommit>(new CameraSetupCommit(std::move(batch)));
    impl_->document_generation = generation;
    impl_->replacing = std::move(replacing);
    impl_->preparing = prepared.get();
    return prepared;
}

Check SolutionDevices::reconcile_camera_setups(std::span<const ResourceDefinition> definitions, std::uint64_t generation,
    const std::filesystem::path& directory, bool include_pending, std::stop_token superseded)
{
    std::map<ResourceId, Device> removed;
    std::vector<std::shared_ptr<CameraSetupSession>> pending;
    std::optional<Diagnostic> first;
    {
        std::lock_guard lock(impl_->mutex);
        // Check under the directory lock: a newer undo/redo may already have
        // reconciled its catalog while this worker was still queued.
        if (superseded.stop_requested()) { return std::monostate{}; }
        if (impl_->closed || impl_->document_lifetime.stop_requested() ||
            (impl_->document_generation && *impl_->document_generation != generation)) {
            return Diagnostic{ErrorCode::ResourceVersionMismatch, Severity::Error, {}, "相机清单不属于当前文档。"};
        }
        if (impl_->preparing) { return std::monostate{}; }
        for (auto* catalog : {&impl_->confirmed, &impl_->devices}) {
            for (auto it = catalog->begin(); it != catalog->end();) {
                auto& d = it->second;
                auto* owner = std::get_if<std::shared_ptr<ManagedCamera>>(&d.handle);
                if (!owner) { ++it; continue; }
                const auto match = std::ranges::find(definitions, it->first, &ResourceDefinition::id);
                const auto& base = directory.empty() ? d.directory : directory;
                if (match == definitions.end() || !same_target(d, *match, base)) {
                    d.watching_camera.reset();
                    removed.insert(catalog->extract(it++));
                    continue;
                }
                const auto& config = std::get<DeviceResource>(match->location);
                if (d.recipe() != config || d.directory != base) {
                    const auto change = compare_config(d.recipe(), *match, d.directory, base);
                    if (change.reuse && (!change.base || change.live_fields) && !change.enable) {
                        auto updated = (*owner)->update_policy(*match, base);
                        if (auto* error = std::get_if<Diagnostic>(&updated)) {
                            if (!first) { first = *error; }
                        } else {
                            if (catalog == &impl_->confirmed) { d.config = config; d.software.reset(); }
                            else { d.software = config; }
                            d.directory = base;
                        }
                    }
                }
                ++it;
            }
        }
        std::erase_if(impl_->pending, [&](const auto& entry) {
            auto session = entry.second.lock();
            if (!session) { return true; }
            if (!include_pending) { return false; }
            const auto match = std::ranges::find(definitions, entry.first, &ResourceDefinition::id);
            if (!removed.contains(entry.first) && match != definitions.end() && session->state_->matches(*match)) {
                return false;
            }
            session->state_->cancel.request_stop();
            pending.push_back(std::move(session));
            return true;
        });
    }
    for (auto& setup : pending) {
        auto result = setup->close();
        if (auto* d = std::get_if<Diagnostic>(&result); d && !first) { first = *d; }
    }
    for (auto& [_, device] : removed) {
        auto result = disable(device);
        if (auto* d = std::get_if<Diagnostic>(&result); d && !first) { first = *d; }
    }
    if (first) { return *first; }
    return std::monostate{};
}

Result<std::shared_ptr<CameraLease>> SolutionDevices::camera(const ResourceDefinition& r, std::optional<SnapshotIdentity> id)
{
    const std::shared_lock lock(impl_->mutex);
    auto result = impl_->find(r, id);
    if (auto error = std::get_if<Diagnostic>(&result)) { return *error; }
    auto p = std::get_if<std::shared_ptr<ManagedCamera>>(&std::get<Device*>(result)->handle);
    if (!p) { return issue(ErrorCode::ResourceKindMismatch, "Expected a camera device.", r.id); }
    return (*p)->borrow_snapshot(false, &r);
}
Result<std::shared_ptr<CameraLease>> SolutionDevices::camera_stream(const ResourceDefinition& r, std::optional<SnapshotIdentity> id)
{
    const std::shared_lock lock(impl_->mutex);
    if (id && impl_->active != id) { return issue(ErrorCode::ResourceVersionMismatch, "相机路由不属于当前活动方案。", r.id); }
    auto result = impl_->find(r, id);
    if (auto error = std::get_if<Diagnostic>(&result)) { return *error; }
    auto p = std::get_if<std::shared_ptr<ManagedCamera>>(&std::get<Device*>(result)->handle);
    if (!p) { return issue(ErrorCode::ResourceKindMismatch, "Expected a camera device.", r.id); }
    return (*p)->borrow_snapshot(true, &r);
}
Result<std::shared_ptr<CameraDebugSession>> SolutionDevices::camera_debug(const ResourceDefinition& r)
{
    const std::shared_lock lock(impl_->mutex);
    auto found = impl_->managed(r);
    if (const auto* e = std::get_if<Diagnostic>(&found)) { return *e; }
    auto* cam=std::get_if<std::shared_ptr<ManagedCamera>>(&std::get<Device*>(found)->handle);
    if (!cam) { return issue(ErrorCode::ResourceKindMismatch,"请选择相机。",r.id); }
    return (*cam)->debug();
}
std::optional<CameraCapabilities> SolutionDevices::camera_capabilities(const ResourceDefinition& r) const
{
    std::shared_lock lock(impl_->mutex,std::try_to_lock);
    if (!lock) { return {}; }
    auto found = impl_->managed(r);
    if (auto p=std::get_if<Device*>(&found)) {
        if (auto cam=std::get_if<std::shared_ptr<ManagedCamera>>(&(*p)->handle)) { return (*cam)->capabilities(); }
    }
    return {};
}
Result<std::shared_ptr<const CommunicationLease>> SolutionDevices::communication(const ResourceDefinition& r, std::optional<SnapshotIdentity> id)
{
    const std::shared_lock lock(impl_->mutex);
    auto result = impl_->find(r, id);
    if (auto error = std::get_if<Diagnostic>(&result)) { return *error; }
    auto p = std::get_if<std::shared_ptr<CommunicationLease>>(&std::get<Device*>(result)->handle);
    if (!p) { return issue(ErrorCode::ResourceKindMismatch, "Expected a communication endpoint.", r.id); }
    auto endpoint = communication_endpoint(r);
    if (auto* failure = std::get_if<Diagnostic>(&endpoint)) { return *failure; }
    return (*p)->borrow(r.name, std::get<CommunicationEndpoint>(endpoint).addresses);
}
Check SolutionDevices::connect(const ResourceDefinition& r, bool* accepted)
{
    if (accepted) { *accepted = false; }
    const std::shared_lock lock(impl_->mutex);
    if (impl_->preparing && impl_->pending.contains(r.id)) {
        return issue(ErrorCode::InputUnavailable, "相机正在提交变更。", r.id);
    }
    auto result = impl_->managed(r);
    if (auto error = std::get_if<Diagnostic>(&result)) { return *error; }
    if (accepted) { *accepted = true; }
    return enable(*std::get<Device*>(result));
}
Result<std::shared_ptr<CommunicationEventStream>> SolutionDevices::arm_events(const ResourceDefinition& r, SnapshotIdentity active)
{
    const std::shared_lock lock(impl_->mutex);
    if (impl_->active != active) { return issue(ErrorCode::ResourceVersionMismatch, "通信事件的方案版本已失效。", r.id); }
    auto result = impl_->find(r, active);
    if (auto* e = std::get_if<Diagnostic>(&result)) { return *e; }
    auto* p = std::get_if<std::shared_ptr<CommunicationLease>>(&std::get<Device*>(result)->handle);
    if (!p) { return issue(ErrorCode::ResourceKindMismatch, "通信事件需要 TCP 或 Modbus TCP 设备。", r.id); }
    return (*p)->arm_events();
}
Check SolutionDevices::stop_camera_acquisition(const ResourceDefinition& r)
{
    std::shared_lock lock(impl_->mutex);
    if (impl_->preparing || impl_->closed || impl_->document_lifetime.stop_requested()) {
        return issue(ErrorCode::InputUnavailable, "连接已关闭或正在移交。", r.id);
    }
    if (auto setup = impl_->temporary_setup(r)) {
        std::lock_guard guard(setup->state_->mutex);
        if (!setup->state_->camera || setup->state_->cancelled()) { return setup->state_->expired(); }
        return setup->state_->camera->stop_acquisition();
    }
    auto found = impl_->managed(r);
    if (const auto* d = std::get_if<Diagnostic>(&found)) { return *d; }
    auto* camera = std::get_if<std::shared_ptr<ManagedCamera>>(&std::get<Device*>(found)->handle);
    if (!camera) { return issue(ErrorCode::ResourceKindMismatch, "请选择相机。", r.id); }
    return (*camera)->stop_acquisition();
}

Check SolutionDevices::disconnect(const ResourceDefinition& r, bool* accepted, bool require_idle)
{
    if (accepted) { *accepted = false; }
    std::shared_lock lock(impl_->mutex);
    if (impl_->preparing && impl_->pending.contains(r.id)) {
        return issue(ErrorCode::InputUnavailable, "相机正在提交变更。", r.id);
    }
    if (auto setup = impl_->temporary_setup(r)) {
        if (accepted) { *accepted = true; }
        setup->state_->cancel.request_stop();
        lock.unlock();
        return setup->close();
    }
    auto result = impl_->managed(r);
    if (auto error = std::get_if<Diagnostic>(&result)) { return *error; }
    if (require_idle) {
        auto* camera = std::get_if<std::shared_ptr<ManagedCamera>>(&std::get<Device*>(result)->handle);
        if (camera) { return (*camera)->disconnect(true, accepted); }
    }
    if (accepted) { *accepted = true; }
    return disable(*std::get<Device*>(result));
}
bool SolutionDevices::matches_running_settings(const ResourceDefinition& r) const
{
    const std::shared_lock lock(impl_->mutex);
    const auto it = impl_->devices.find(r.id);
    const auto* draft = std::get_if<DeviceResource>(&r.location);
    if (!draft || impl_->closed || it == impl_->devices.end()) return false;
    const auto& current = it->second.config;
    if (current == *draft) return true;
    if (current.adapter != draft->adapter || current.configuration.type() != draft->configuration.type()) return false;
    // An explicit enable/disable command already took effect; it does not retarget an operation.
    const auto* fields = draft->configuration.fields();
    return fields && std::ranges::all_of(*fields, [&](const auto& f) {
        return f.id.text() == "enabled" || *current.configuration.field(f.id) == f.value;
    });
}
DeviceStatus SolutionDevices::status(const ResourceDefinition& r) const
{
    const std::shared_lock lock(impl_->mutex);
    auto it = impl_->devices.find(r.id);
    const auto* cfg = std::get_if<DeviceResource>(&r.location);
    if (!cfg || impl_->closed) { return {}; }
    if (auto setup = impl_->temporary_setup(r)) {
        auto& s = *setup->state_;
        std::unique_lock guard(s.mutex, std::try_to_lock);
        if (guard && s.camera && !s.cancelled()) { return connection_status(s.camera->status()); }
    }
    if (const auto committed = impl_->confirmed.find(r.id); committed != impl_->confirmed.end() &&
        same_target(committed->second, r, committed->second.directory)) {
        return inspect(committed->second);
    }
    if (it == impl_->devices.end()) { return {DevicePhase::Unpublished}; }
    if (it->second.software && *it->second.software == *cfg) { return inspect(it->second); }
    const auto change=compare_config(it->second.config, r);
    if (!change.reuse || change.base || change.capture_timeout) { return {DevicePhase::Unpublished,0,it->second.base_error}; }
    return inspect(it->second);
}
std::optional<NamedSendRecord> SolutionDevices::named_send_result(ResourceId device,SendDefinitionId id,bool clear) const
{
    const std::shared_lock lock(impl_->mutex);
    const auto it=impl_->devices.find(device);
    if(it==impl_->devices.end() || impl_->closed) return {};
    const auto* comm=std::get_if<std::shared_ptr<CommunicationLease>>(&it->second.handle);
    return comm ? (*comm)->named_send_result(id,clear) : std::nullopt;
}
std::vector<PlcPollStatus> SolutionDevices::poll_status(const ResourceDefinition& r) const
{
    const std::shared_lock lock(impl_->mutex);
    const auto it = impl_->devices.find(r.id);
    const auto* cfg = std::get_if<DeviceResource>(&r.location);
    if (!cfg || impl_->closed || it == impl_->devices.end()) { return {}; }
    const auto* comm = std::get_if<std::shared_ptr<CommunicationLease>>(&it->second.handle);
    if (!comm) { return {}; }
    if (it->second.config != *cfg) {
        // The operator's enable switch updates the draft immediately. Only show
        // readings if the transport and the address definitions still agree.
        if (!compare_config(it->second.config, r).reuse) { return {}; }
        auto active = communication_endpoint({r.id, r.name, r.kind, it->second.config});
        auto draft = communication_endpoint(r);
        const auto& a = std::get<CommunicationEndpoint>(active);
        const auto& b = std::get<CommunicationEndpoint>(draft);
        if (a.addresses != b.addresses || a.poll_interval_ms != b.poll_interval_ms) { return {}; }
    }
    return (*comm)->poll_status();
}
} // namespace visionpro::infrastructure
