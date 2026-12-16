#include <visionpro/infrastructure/solution_devices.hpp>
#include <visionpro/workflow/tool_execution.hpp>

#include <algorithm>
#include <map>
#include <mutex>
#include <set>
#include <shared_mutex>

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
    bool watching_camera{};
    std::optional<Diagnostic> base_error{};
};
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
// A saved enable switch controls the existing camera.
std::optional<bool> changed_enable(const DeviceResource& old, const DeviceResource& next)
{
    const auto& type = next.configuration.type();
    if (old.adapter != next.adapter || old.configuration.type() != type || !type.schema_id()) { return {}; }
    if (type.schema_id()->text() != "visionpro.camera.device" || (type.schema_version() != 4 && type.schema_version() != 5 && type.schema_version()!=6)) { return {}; }
    const auto* fields = next.configuration.fields();
    if (!fields) { return {}; }
    std::optional<bool> enabled;
    for (const auto& field : *fields) {
        const auto* before = old.configuration.field(field.id);
        if (!before) { return {}; }
        if (field.id.text() == "enabled" && field.value.as_bool()) { enabled = *field.value.as_bool(); }
        else if (*before != field.value) { return {}; }
    }
    return enabled;
}
struct ConfigChange {
    bool reuse{};
    std::optional<bool> enable;
    bool base{};
};
ConfigChange compare_config(const DeviceResource& before, const ResourceDefinition& r)
{
    const auto& after = std::get<DeviceResource>(r.location);
    if (before == after) { return {true, {}}; }
    if (before.adapter != after.adapter) { return {}; }
    if (!is_communication_adapter(after.adapter)) {
        auto enabled = changed_enable(before, after);
        if (enabled) { return {true,enabled}; }
        if (before.configuration.type().schema_version() < 5 && after.configuration.type().schema_version() < 5) { return {}; }
        const ResourceDefinition old{r.id,r.name,r.kind,before};
        const auto same = []<class T>(const Result<T>& a,const Result<T>& b) {
            auto x=std::get_if<T>(&a), y=std::get_if<T>(&b); return x && y && *x==*y;
        };
        if (!same(camera_serial(old),camera_serial(r))) { return {}; }
        const auto old_base=camera_base_settings(old),new_base=camera_base_settings(r);
        const auto* x=std::get_if<std::optional<CameraBaseSettings>>(&old_base);
        const auto* y=std::get_if<std::optional<CameraBaseSettings>>(&new_base);
        if(!x || !y || (x->value_or(CameraBaseSettings{}).setup.profile.locator!=y->value_or(CameraBaseSettings{}).setup.profile.locator)) return {};
        auto old_policy = camera_connection_settings(old), new_policy = camera_connection_settings(r);
        auto a = std::get_if<std::optional<CameraConnectionSettings>>(&old_policy);
        auto b = std::get_if<std::optional<CameraConnectionSettings>>(&new_policy);
        if (!a || !b || a->has_value()!=b->has_value()) { return {}; }
        if (*a) {
            if ((*a)->auto_reconnect!=(*b)->auto_reconnect || (*a)->reconnect_timeout!=(*b)->reconnect_timeout) { return {}; }
            if ((*a)->enabled!=(*b)->enabled) { enabled=(*b)->enabled; }
        }
        auto left=x->value_or(CameraBaseSettings{}),right=y->value_or(CameraBaseSettings{});
        left.setup.profile.favorites.clear();right.setup.profile.favorites.clear();
        if(left==right && same(camera_acquisition_settings(old),camera_acquisition_settings(r)) &&
            same(camera_strobe_channels(old),camera_strobe_channels(r))) return {true,enabled};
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
Handle prepare(const ResourceDefinition& definition, const DeviceResource& config,const std::filesystem::path& directory)
{
    if (is_communication_adapter(config.adapter)) {
        auto lease = open_communication(definition);
        if (const auto* error = std::get_if<Diagnostic>(&lease)) { return *error; }
        return std::get<std::shared_ptr<CommunicationLease>>(std::move(lease));
    }
    auto owner = ManagedCamera::create(definition,directory);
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
    if constexpr (std::is_same_v<Phase,CameraPhase>) {
        if (s.phase==CameraPhase::InitializationFailed) return {DevicePhase::InitializationFailed,s.reconnect_attempts,s.last_error};
    }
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
    if constexpr(std::is_same_v<Phase,CameraPhase>) result.camera_loading=s.loading;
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
    return change.reuse && !change.base && !change.enable;
}

struct SolutionDevices::Impl {
    // A catalog change retires old handles before publishing replacements. Device
    // commands share this lock, so disconnect can cancel an outstanding connect.
    std::shared_mutex mutex;
    std::map<ResourceId, Device> devices;
    std::optional<SnapshotIdentity> active;
    std::set<SolutionSessionId> retired;
    bool closed{};
    bool pending_base_change{};
    std::shared_ptr<CommunicationOutput> output = std::make_shared<CommunicationOutput>();
    std::shared_ptr<ActivitySink> activity = std::make_shared<ActivitySink>(output);
    std::stop_token installed_lifetime;
    std::stop_token document_lifetime;
    std::optional<std::stop_callback<std::function<void()>>> cancellation;

    Result<Device*> find(const ResourceDefinition& r, std::optional<SnapshotIdentity> id = {})
    {
        const auto* config = std::get_if<DeviceResource>(&r.location);
        if (closed || !config || r.kind != ResourceKind::Device) {
            return issue(ErrorCode::InvalidResource, "Device service is closed or the selected resource is not a device.", r.id);
        }
        auto it = devices.find(r.id);
        const auto change = it == devices.end() ? ConfigChange{} : compare_config(it->second.config, r);
        if (change.base) {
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

    void clear() {
        {
            const std::lock_guard guard(activity->mutex);
            activity->active.reset();
            activity->controllers.clear();
        }
        if (active) { output->cancel(active->session); }
        output->clear();
        cancellation.reset();
        installed_lifetime = {};
        for (auto& [_, d] : devices) { (void)disable(d); }
        devices.clear();
        active.reset();
        pending_base_change = false;
    }
};

SolutionDevices::SolutionDevices(std::stop_token document_lifetime) : impl_(std::make_unique<Impl>())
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
    const std::lock_guard lock(impl_->mutex);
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
            const auto it = devices.find(r.id);
            if (it != devices.end()) {
                const auto change = compare_config(it->second.config, r);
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
            it = devices.emplace(r.id, Device{*config, id.snapshot.value(), prepare(r, *config,directory)}).first;
        } else if (it->second.config != *config) {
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
    output->publish(id, rules, targets, installed_lifetime);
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
        if (d.watching_camera != watch) {
            if (watch) {
                (*cam)->observe_connection([owner = std::weak_ptr{output}, session = id.session, key](bool online) {
                    if (auto channel = owner.lock()) { channel->camera_state(session, key, online); }
                });
            } else { (*cam)->observe_connection({}); }
            d.watching_camera = watch;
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
        impl_->clear();
    }
}
void SolutionDevices::close()
{
    const std::lock_guard lock(impl_->mutex);
    impl_->closed = true;
    impl_->clear();
}
Result<std::shared_ptr<CameraLease>> SolutionDevices::camera(const ResourceDefinition& r, std::optional<SnapshotIdentity> id)
{
    const std::shared_lock lock(impl_->mutex);
    auto result = impl_->find(r, id);
    if (auto error = std::get_if<Diagnostic>(&result)) { return *error; }
    auto p = std::get_if<std::shared_ptr<ManagedCamera>>(&std::get<Device*>(result)->handle);
    if (!p) { return issue(ErrorCode::ResourceKindMismatch, "Expected a camera device.", r.id); }
    return (*p)->borrow();
}
Result<std::shared_ptr<CameraLease>> SolutionDevices::camera_stream(const ResourceDefinition& r, std::optional<SnapshotIdentity> id)
{
    const std::shared_lock lock(impl_->mutex);
    if (id && impl_->active != id) { return issue(ErrorCode::ResourceVersionMismatch, "相机路由不属于当前活动方案。", r.id); }
    auto result = impl_->find(r, id);
    if (auto error = std::get_if<Diagnostic>(&result)) { return *error; }
    auto p = std::get_if<std::shared_ptr<ManagedCamera>>(&std::get<Device*>(result)->handle);
    if (!p) { return issue(ErrorCode::ResourceKindMismatch, "Expected a camera device.", r.id); }
    return (*p)->borrow(true);
}
Result<std::shared_ptr<CameraDebugSession>> SolutionDevices::camera_debug(const ResourceDefinition& r)
{
    const std::shared_lock lock(impl_->mutex);
    auto found = impl_->find(r);
    if (const auto* e = std::get_if<Diagnostic>(&found)) { return *e; }
    auto* cam=std::get_if<std::shared_ptr<ManagedCamera>>(&std::get<Device*>(found)->handle);
    if (!cam) { return issue(ErrorCode::ResourceKindMismatch,"请选择相机。",r.id); }
    return (*cam)->debug();
}
std::optional<CameraCapabilities> SolutionDevices::camera_capabilities(const ResourceDefinition& r) const
{
    std::shared_lock lock(impl_->mutex,std::try_to_lock);
    if (!lock) { return {}; }
    auto found = impl_->find(r);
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
    auto result = impl_->find(r);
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
Check SolutionDevices::disconnect(const ResourceDefinition& r, bool* accepted)
{
    if (accepted) { *accepted = false; }
    const std::shared_lock lock(impl_->mutex);
    auto result = impl_->find(r);
    if (auto error = std::get_if<Diagnostic>(&result)) { return *error; }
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
    if (it == impl_->devices.end()) { return {DevicePhase::Unpublished}; }
    const auto change=compare_config(it->second.config, r);
    if (!change.reuse || change.base) { return {DevicePhase::Unpublished,0,it->second.base_error}; }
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
