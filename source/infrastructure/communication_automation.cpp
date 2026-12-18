#include <visionpro/infrastructure/communication_automation.hpp>
#include <visionpro/infrastructure/communication_event_validation.hpp>
#include <visionpro/core/runtime_id_factory.hpp>
#include <visionpro/core/schema_id_factory.hpp>

#include <algorithm>
#include <atomic>
#include <deque>
#include <map>
#include <mutex>
#include <thread>

namespace visionpro::infrastructure {
namespace {
using namespace core;
using namespace workflow;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
using Bytes = std::vector<std::uint8_t>;
Diagnostic failure(ErrorCode code, std::string text)
{ return {code, Severity::Error, {}, std::move(text)}; }
const ResourceDefinition* resource(const Solution& s, ResourceId id)
{
    const auto it = std::ranges::find(s.resources, id, &ResourceDefinition::id);
    return it == s.resources.end() ? nullptr : &*it;
}
bool matches(const CommunicationEventRule& rule, const CommunicationEvent& event)
{
    if (const auto* tcp = std::get_if<TcpFrameEvent>(&rule.source)) {
        const auto* bytes = std::get_if<Bytes>(&event.data);
        if (!bytes && tcp->uploaded) { bytes = &std::get<PlcPollUpdate>(event.data).bytes; }
        if(!bytes) return false;
        if(tcp->uploaded) {
            if(!event.uploaded) return false;
            if(*tcp->uploaded==TcpFrameEvent::StringMatch::Any) return true;
            if(!tcp->equals) return false;
            if(*tcp->uploaded==TcpFrameEvent::StringMatch::Contains)
                return std::ranges::search(*bytes,*tcp->equals).begin()!=bytes->end();
        }
        return !tcp->equals || *tcp->equals == *bytes;
    }
    const auto& plc = std::get<PlcPollEvent>(rule.source);
    const auto* update = std::get_if<PlcPollUpdate>(&event.data);
    return update && plc.address == update->address && (!plc.equals || *plc.equals == update->value);
}
// Ignore only the enable switch and display name when checking a later publication.
bool same_source(const ResourceDefinition& original, const ResourceDefinition* now)
{
    if (!now) { return false; }
    if (original.location == now->location) { return true; }
    const auto* a = std::get_if<DeviceResource>(&original.location);
    const auto* b = std::get_if<DeviceResource>(&now->location);
    if (!a || !b || a->adapter != b->adapter) { return false; }
    auto old = communication_endpoint(original), next = communication_endpoint(*now);
    auto* x = std::get_if<CommunicationEndpoint>(&old);
    const auto* y = std::get_if<CommunicationEndpoint>(&next);
    if (x && y) {
        x->transport.upload = y->transport.upload;
        if (x->addresses && y->addresses && x->addresses->size()==y->addresses->size()) {
            for (std::size_t i=0;i<x->addresses->size();++i) { (*x->addresses)[i].upload=(*y->addresses)[i].upload; }
        }
    }
    return x && y && x->host == y->host && x->port == y->port && x->transport == y->transport && x->unit == y->unit &&
        x->receive_mode == y->receive_mode && x->receive_delimiter == y->receive_delimiter && x->addresses == y->addresses && x->poll_interval_ms == y->poll_interval_ms &&
        x->settings.has_value() == y->settings.has_value() && (!x->settings || x->settings->auto_reconnect == y->settings->auto_reconnect);
}
}

struct CommunicationAutomation::Impl {
    struct Lane {
        ResourceDefinition device;
        std::vector<CommunicationEventRule> rules;
        std::shared_ptr<CommunicationEventStream> stream;
        std::uint64_t generation{};
        std::map<std::pair<CommunicationEventId,std::uint64_t>,std::vector<DataFieldValue>> previous;
    };
    struct SwitchRequest {
        std::string path;
        std::shared_ptr<CommunicationEventStream> stream;
        CommunicationEvent event;
        ConfigSnapshot snapshot;
        std::string machine_rule{};
        std::shared_ptr<const std::string> reservation{};
        std::stop_token policy_token{};
    };
    std::deque<SwitchRequest> requested_switches;
    std::vector<MachineSwitchRule> machine_rules;
    std::stop_source machine_lifetime;
    std::weak_ptr<const std::string> pending_machine_switch;
    std::shared_ptr<WorkflowSession> session;
    ConfigSnapshot original;
    std::vector<Lane> lanes;
    std::stop_source stopping;
    std::optional<std::stop_callback<std::function<void()>>> cancel;
    std::mutex gate, results;
    CommunicationAutomationStatus stats;
    std::map<CommunicationEventId,std::pair<std::shared_ptr<CommunicationEventStream>,EventObservation>> observations;
    std::deque<RunHandle> recent;
    std::vector<std::jthread> workers;
    inline static std::atomic<std::uint64_t> next_id{};
    const std::uint64_t instance = ++next_id;
    Impl(std::shared_ptr<WorkflowSession> s, ConfigSnapshot c) : session(std::move(s)), original(std::move(c)) {}
    void seal()
    {
        const std::lock_guard lock(gate);
        stopping.request_stop();
    }
    ~Impl() {
        seal();
        cancel.reset();
        workers.clear();
        for (auto& lane : lanes) { lane.stream->stop(); }
    }
    void diagnose(Diagnostic e)
    {
        const std::lock_guard lock(results);
        stats.last_error = std::move(e);
    }
    // Exactly one reader owns a physical endpoint. An exact station command
    // consumes the frame before any solution-level reply, switch or submission.
    bool dispatch_machine_switch(const Lane& lane, const CommunicationEvent& event, const ConfigSnapshot& capture)
    {
        const auto* bytes = std::get_if<Bytes>(&event.data);
        if (!bytes || bytes->empty()) { return false; }
        const std::string_view payload(reinterpret_cast<const char*>(bytes->data()), bytes->size());
        const std::lock_guard lock(results);
        for (const auto& rule : machine_rules) {
            if (rule.device != event.device || rule.command != payload) { continue; }
            ++stats.matches;
            if (auto pending = pending_machine_switch.lock()) {
                if (*pending != rule.path) {
                    stats.last_error = failure(ErrorCode::InvalidState, "正在切换方案，本次不同目标的请求未受理。");
                }
                return true;
            }
            auto reservation = std::make_shared<const std::string>(rule.path);
            pending_machine_switch = reservation;
            requested_switches.push_front({rule.path, lane.stream, event, capture, rule.id,
                std::move(reservation), machine_lifetime.get_token()});
            return true;
        }
        return false;
    }
    bool refresh_capture(ConfigSnapshot& capture)
    {
        const auto state = session->inspect();
        const auto active = state.status == WorkflowSessionStatus::Active ? state.active : std::nullopt;
        if (active && capture.same_capture(*active)) { return true; }
        if (active && active->identity().session == original.identity().session &&
            original.solution().communication_events == active->solution().communication_events &&
            std::ranges::all_of(lanes, [&](const auto& lane) {
                return same_source(lane.device, resource(active->solution(), lane.device.id)) &&
                    std::ranges::all_of(lane.rules, [&](const auto& rule) {
                        return std::holds_alternative<std::monostate>(validate_communication_event(active->solution(), rule));
                    });
            })) {
            capture = *active;
            return true;
        }
        diagnose(failure(ErrorCode::ResourceVersionMismatch, "方案或通信事件定义已变更，请按新配置重新启动监听。"));
        seal();
        return false;
    }
    void dispatch(Lane& lane, const CommunicationEvent& e, const ConfigSnapshot& capture)
    {
        const auto token = stopping.get_token();
        auto& stream = *lane.stream;
        const auto live = [&] {
            if (token.stop_requested() || !stream.current(e)) { return false; }
            const auto state = session->inspect();
            if (state.status == WorkflowSessionStatus::Active && state.active && state.active->same_capture(capture)) { return true; }
            diagnose(failure(ErrorCode::ResourceVersionMismatch, "处理事件期间方案已切换，本条事件未执行的动作已撤销。"));
            return false;
        };
        if (!live()) { return; }
        { const std::lock_guard lock(results); ++stats.received; }
        if (dispatch_machine_switch(lane, e, capture)) { return; }
        static const auto source = std::get<SchemaId>(SchemaIdFactory::parse<SchemaId>("visionpro.communication.event"));
        static const auto domain = std::get<CorrelationDomainId>(SchemaIdFactory::parse<CorrelationDomainId>("visionpro.communication.event"));
        auto correlation = RuntimeIdFactory::correlation(domain, e.device.to_string() + "/" + std::to_string(instance) + "/" +
            std::to_string(e.generation) + "/" + std::to_string(e.sequence));
        if (auto* err = std::get_if<Diagnostic>(&correlation)) { diagnose(*err); return; }
        if(lane.generation!=e.generation) {lane.previous.clear();lane.generation=e.generation;}
        for (const auto& rule : lane.rules) {
            if (!live()) { return; }
            if(auto* source=std::get_if<PlcPollEvent>(&rule.source)) {
                auto* update=std::get_if<PlcPollUpdate>(&e.data);
                if(!update || update->address!=source->address)continue;
            }
            std::vector<std::optional<bool>> comparisons;
            const auto report=[&](const std::vector<DataFieldValue>& values,bool matched,std::string diagnostic={}){
                const std::lock_guard lock(results);
                observations.insert_or_assign(rule.id,std::pair{lane.stream,EventObservation{e,values,comparisons,matched,std::move(diagnostic)}});
                if(matched)++stats.matches;
            };
            const bool source_matches=matches(rule,e);
            std::vector<DataFieldValue> fields;
            const auto* tcp=std::get_if<TcpFrameEvent>(&rule.source);
            const auto* plc=std::get_if<PlcPollEvent>(&rule.source);
            const auto* columns=tcp && tcp->parser ? &tcp->parser->columns : plc && !plc->columns.empty() ? &plc->columns : nullptr;
            if (columns) {
                auto parsed = [&] {
                    if (plc) return parse_event_message(DelimitedEventText{"",*columns,plc->options},std::get<PlcPollUpdate>(e.data).bytes);
                    return parse_event_message(*tcp->parser,std::get<Bytes>(e.data));
                }();
                if (auto* issue=std::get_if<Diagnostic>(&parsed)) {
                    issue->location.resource=rule.device;
                    issue->message="接收事件「"+rule.name+"」，报文 "+std::string(std::get<CorrelationId>(correlation).key())+"："+issue->message;
                    report({},false,issue->message);diagnose(std::move(*issue)); continue;
                }
                fields=std::get<std::vector<DataFieldValue>>(std::move(parsed));
                const bool needs_previous=std::ranges::any_of(*columns,[](const auto& c){
                    return c.comparison==EventComparison::Rising || c.comparison==EventComparison::Falling ||
                        c.comparison==EventComparison::ChangedTo;
                });
                const bool any=plc ? plc->options.match_any : tcp->parser->options.match_any;
                std::optional<std::string> mismatch;
                if(needs_previous){
                    auto& earlier=lane.previous[{rule.id,e.peer_identity}];
                    mismatch=unmatched_event_field(*columns,fields,any,earlier,&comparisons);
                    if(source_matches) earlier=fields;
                } else mismatch=unmatched_event_field(*columns,fields,any,{},&comparisons);
                if (mismatch) {report(fields,false);continue;}
            }
            if (!source_matches) { report(fields,false,"来源或正文匹配条件未满足。");continue; }
            report(fields,true);
            // Receipt acknowledgement describes the match. It does not claim workflow success.
            if (rule.reply) {
                auto sent = [&]() -> Result<std::monostate> {
                    if (const auto* raw = std::get_if<TcpEventReply>(&*rule.reply)) {
                        auto bytes=event_reply_bytes(*raw,fields);
                        if (auto* issue=std::get_if<Diagnostic>(&bytes)) return *issue;
                        return stream.respond_raw(e, rule.id, std::get<Bytes>(bytes), 1s, token);
                    }
                    const auto& write = std::get<PlcEventReply>(*rule.reply);
                    auto endpoint = communication_endpoint(lane.device);
                    const auto& table = *std::get<CommunicationEndpoint>(endpoint).addresses;
                    const auto address = std::ranges::find(table, write.address, &PlcAddressItem::id);
                    if (address == table.end() || address->function == PlcFunction::ReadHolding) {
                        return failure(ErrorCode::InvalidResource, "回复的 FC06 地址已失效。");
                    }
                    const auto reply_ms = address->response_timeout_ms.value_or(1000);
                    const std::chrono::milliseconds budget{std::min(60000u, 1000u + reply_ms)};
                    auto value=write.typed_value ? parse_plc_value(*address,*write.typed_value) : Result<PlcValue>{PlcValue{std::int64_t(write.value)}};
                    if(auto* issue=std::get_if<Diagnostic>(&value)) return *issue;
                    return stream.respond_plc(e,rule.id,*address,std::get<PlcValue>(value),budget,token);
                }();
                if (auto* err = std::get_if<Diagnostic>(&sent)) { diagnose(*err); }
                else { const std::lock_guard lock(results); ++stats.replies; }
            }
            if(rule.switch_solution && live()) {
                const std::lock_guard lock(results);
                if(requested_switches.size()<64)requested_switches.push_back({*rule.switch_solution,lane.stream,e,capture});
                else stats.last_error=failure(ErrorCode::QueueFull,"待处理的方案切换已满，本次切换未受理。");
            }
            auto targets=rule.targets;
            if(rule.all_workflows) for(const auto& flow:capture.solution().workflows) {
                if(flow.enabled && std::ranges::none_of(targets,[&](const auto& t){return t.workflow==flow.id && !t.node;}))
                    targets.push_back({flow.id});
            }
            for (const auto& target : targets) {
                if (!live()) { return; }
                if(target.reset_state && target.node) {
                    auto reset=session->reset_node_state(NodeTarget{target.workflow,*target.node},capture,[&](const auto& commit){
                        const std::lock_guard lock(gate);
                        return !token.stop_requested() && stream.while_current(e,commit);
                    });
                    if(auto* issue=std::get_if<Diagnostic>(&reset)) diagnose(*issue);
                    continue;
                }
                std::vector<RunInput> inputs;
                if (target.input) {
                    const auto* bytes = std::get_if<Bytes>(&e.data);
                    if (!bytes && tcp && tcp->uploaded) { bytes = &std::get<PlcPollUpdate>(e.data).bytes; }
                    inputs.push_back({*target.input, bytes ? DataValue::binary(*bytes) : DataValue::integer(*std::get<PlcPollUpdate>(e.data).value)});
                }
                for (const auto& m : target.fields) {
                    const auto value=std::ranges::find(fields,m.field,&DataFieldValue::id);
                    inputs.push_back({m.input,value->value});
                }
                RunTarget destination=target.node?RunTarget{NodeTarget{target.workflow,*target.node}}:RunTarget{WorkflowTarget{target.workflow}};
                auto request = RunRequest::create(capture, destination, inputs, {TriggerKind::Communication, source, {}, rule.id},
                    std::get<CorrelationId>(correlation));
                if (auto* err = std::get_if<Diagnostic>(&request)) { diagnose(*err); continue; }
                auto run = session->submit_guarded(std::get<RunRequest>(request), [&](const auto& admit) -> RunSubmission {
                    const std::lock_guard lock(gate);
                    RunSubmission outcome = RunRejected{failure(ErrorCode::SourceCancelled, "设备停用、已断线或通信事件已停止。")};
                    if (!token.stop_requested()) { (void)stream.while_current(e, [&] { outcome = admit(); }); }
                    return outcome;
                });
                if (auto* err = std::get_if<RunRejected>(&run)) { diagnose(err->diagnostic); continue; }
                if (std::holds_alternative<RunBusy>(run)) {
                    auto err = failure(ErrorCode::InvalidState, "通信事件的目标流程正忙，本次未获受理。");
                    err.location.workflow = target.workflow;
                    diagnose(std::move(err)); continue;
                }
                const auto& handle = std::get<RunHandle>(run);
                {
                    const std::lock_guard lock(results);
                    ++stats.accepted;
                    if (recent.size() == 64) { recent.pop_front(); ++stats.omitted_history; }
                    recent.push_back(handle);
                }
                // Keep frames ordered even for workflows using RejectWhileBusy.
                while (live()) {
                    auto waited = handle.wait(RunWaitTarget::Quiescence, Clock::now() + 40ms);
                    if (auto* err = std::get_if<Diagnostic>(&waited)) { diagnose(*err); break; }
                    if (std::get<RunWaitResult>(waited).outcome == RunWaitOutcome::Satisfied) { break; }
                }
            }
        }
    }
    void listen(Lane& lane)
    {
        try {
            auto capture = original;
            while (!stopping.stop_requested() && refresh_capture(capture)) {
                auto next = lane.stream->next(200ms, stopping.get_token());
                if (auto* err = std::get_if<Diagnostic>(&next)) {
                    if (err->code == ErrorCode::SourceTimedOut) { continue; }
                    if (err->code == ErrorCode::SourceCancelled) { if (!stopping.stop_requested()) { diagnose(*err); seal(); } break; }
                    diagnose(*err); continue;
                }
                if (refresh_capture(capture)) { dispatch(lane, std::get<CommunicationEvent>(next), capture); }
            }
        } catch (...) { diagnose(failure(ErrorCode::ExecutionBoundaryFailure, "通信事件监听异常停止。")); seal(); }
        lane.stream->stop();
    }
};

Result<std::monostate> CommunicationAutomation::validate_rules(const Solution& solution)
{
    bool enabled = false;
    for (const auto& rule : solution.communication_events) {
        if (!rule.enabled) { continue; }
        enabled = true;
        auto validated = validate_communication_event(solution, rule);
        if (auto* err = std::get_if<Diagnostic>(&validated)) { return *err; }
    }
    if (!enabled) { return failure(ErrorCode::InvalidState, "请先启用至少一条通信事件规则。"); }
    return std::monostate{};
}

Result<std::shared_ptr<CommunicationAutomation>> CommunicationAutomation::start(std::shared_ptr<WorkflowSession> session,
    std::shared_ptr<SolutionDevices> devices, const ConfigSnapshot& snapshot, std::stop_token lifetime,
    MachineSwitchPolicy policy)
{
    if (!session || !devices) { return failure(ErrorCode::InvalidResource, "缺少通信事件的方案会话或设备管理器。"); }
    auto active = session->inspect().active;
    if (!active || !active->same_capture(snapshot)) { return failure(ErrorCode::ResourceVersionMismatch, "只能监听已发布的方案。"); }
    if (policy.rules.empty()) {
        if (!policy.include_solution_events) { return failure(ErrorCode::InvalidState, "没有启用的本机方案切换规则。"); }
        auto validated = validate_rules(snapshot.solution());
        if (auto* err = std::get_if<Diagnostic>(&validated)) { return *err; }
    }
    auto impl = std::make_unique<Impl>(std::move(session), snapshot);
    impl->cancel.emplace(lifetime, [p=impl.get()] { p->seal(); });
    std::map<ResourceId, std::vector<CommunicationEventRule>> groups;
    for (const auto& rule : snapshot.solution().communication_events) {
        if (!policy.include_solution_events || !rule.enabled) { continue; }
        if (!policy.rules.empty()) {
            auto valid = validate_communication_event(snapshot.solution(), rule);
            if (auto* err = std::get_if<Diagnostic>(&valid)) { return *err; }
        }
        groups[rule.device].push_back(rule);
    }
    for (const auto& rule : policy.rules) {
        if (rule.id.empty() || rule.command.empty() || rule.path.empty() || !resource(snapshot.solution(), rule.device)) {
            return failure(ErrorCode::InvalidResource, "本机方案切换规则缺少设备、标识、目标或通信字符串。");
        }
        groups.try_emplace(rule.device);
    }
    impl->machine_rules = std::move(policy.rules);
    for (auto& [device, rules] : groups) {
        if (impl->stopping.stop_requested()) { return failure(ErrorCode::SourceCancelled, "已取消启动通信事件。"); }
        const auto& definition = *resource(snapshot.solution(), device);
        auto armed = devices->arm_events(definition, snapshot.identity());
        if (auto* err = std::get_if<Diagnostic>(&armed)) { return *err; }
        impl->lanes.push_back({definition, std::move(rules), std::get<std::shared_ptr<CommunicationEventStream>>(std::move(armed))});
    }
    for (auto& lane : impl->lanes) { impl->workers.emplace_back([p=impl.get(), &lane] { p->listen(lane); }); }
    return std::shared_ptr<CommunicationAutomation>(new CommunicationAutomation(std::move(impl)));
}
CommunicationAutomation::CommunicationAutomation(std::unique_ptr<Impl> p) : impl_(std::move(p)) {}
CommunicationAutomation::~CommunicationAutomation() = default;
void CommunicationAutomation::request_stop() { impl_->seal(); }
CommunicationAutomationStatus CommunicationAutomation::status() const
{
    const std::lock_guard lock(impl_->results);
    auto status = impl_->stats;
    status.listening = !impl_->stopping.stop_requested();
    return status;
}
std::optional<EventObservation> CommunicationAutomation::observation(CommunicationEventId id) const
{
    std::unique_lock lock(impl_->results);
    const auto it=impl_->observations.find(id);
    if(it==impl_->observations.end()) return {};
    auto [stream,result]=it->second;
    lock.unlock();
    if(!stream->current(result.event)) return {};
    return result;
}
void CommunicationAutomation::clear_observation(CommunicationEventId id)
{
    const std::lock_guard lock(impl_->results);
    impl_->observations.erase(id);
}
bool CommunicationAutomation::set_machine_switches(std::vector<MachineSwitchRule> rules)
{
    if (impl_->stopping.stop_requested()) { return false; }
    for (const auto& rule : rules) {
        if (rule.command.empty() || rule.id.empty() || rule.path.empty() ||
            std::ranges::none_of(impl_->lanes, [&](const auto& lane) { return lane.device.id == rule.device; })) {
            return false;
        }
    }
    const std::lock_guard lock(impl_->results);
    impl_->machine_lifetime.request_stop();
    impl_->machine_lifetime = std::stop_source{};
    impl_->machine_rules = std::move(rules);
    std::erase_if(impl_->requested_switches, [](const auto& request) { return !request.machine_rule.empty(); });
    impl_->pending_machine_switch.reset();
    return true;
}
std::optional<CommunicationSolutionSwitch> CommunicationAutomation::take_solution_switch()
{
    std::optional<Impl::SwitchRequest> request;
    {
        const std::lock_guard lock(impl_->results);
        if(impl_->requested_switches.empty())return {};
        request=std::move(impl_->requested_switches.front());
        impl_->requested_switches.pop_front();
    }
    const auto source = request->event.device.to_string() + "/" + std::to_string(request->event.generation)
        + "/" + std::to_string(request->event.sequence);
    auto current=[token=impl_->stopping.get_token(),s=std::weak_ptr{impl_->session},stream=std::weak_ptr{request->stream},
        policy=request->policy_token,reservation=std::move(request->reservation),event=std::move(request->event),
        snapshot=std::move(request->snapshot)]{
        auto session=s.lock();auto source=stream.lock();
        if(token.stop_requested() || policy.stop_requested() || !session || !source || !source->current(event))return false;
        const auto state=session->inspect();
        if(state.status!=WorkflowSessionStatus::Active || !state.active) return false;
        if(state.active->same_capture(snapshot)) return true;
        // A new round may republish the same communication definition. A
        // station command survives that publication, never a replacement.
        if (!reservation || state.active->identity().session != snapshot.identity().session) return false;
        const auto* original = resource(snapshot.solution(), event.device);
        return original && same_source(*original, resource(state.active->solution(), event.device))
            && snapshot.solution().communication_events == state.active->solution().communication_events;
    };
    if(!current())return {};
    return CommunicationSolutionSwitch{std::move(request->path),std::move(current),std::move(request->machine_rule),source};
}
std::vector<RunHandle> CommunicationAutomation::take_runs()
{
    const std::lock_guard lock(impl_->results);
    std::vector<RunHandle> taken(impl_->recent.begin(), impl_->recent.end());
    impl_->recent.clear();
    return taken;
}
}
