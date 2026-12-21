#include "run_controller.hpp"
#include "background_result.hpp"
#include <visionpro/infrastructure/communication_event_validation.hpp>

namespace visionpro::ui {
using namespace infrastructure;
using namespace workflow;
using namespace core;

bool RunController::communication_events_running() const
{ return communication_events_ && communication_events_->status().listening; }
bool RunController::can_start_communication_events() const
{ return station_phase_ == StationPhase::Idle && !preparing_ && !retiring_ && !communication_events_ && !communication_stopping_ && !communication_attaching_; }
bool RunController::can_attach_machine_switch() const
{
    return (station_phase_ == StationPhase::Idle || station_phase_ == StationPhase::Listening)
        && !retiring_ && !communication_events_ && !communication_stopping_ && !communication_attaching_
        && (!preparing_ || solution_continuous()) && session_ && session_->inspect().active.has_value();
}
bool RunController::set_machine_switches(std::vector<MachineSwitchRule> rules)
{ return communication_events_ && communication_events_->set_machine_switches(std::move(rules)); }
QString RunController::communication_event_status() const
{ return communication_status_.isEmpty() ? tr("未监听") : communication_status_; }

std::optional<EventObservation> RunController::event_observation(CommunicationEventId id) const
{
    return communication_events_ ? communication_events_->observation(id) : std::nullopt;
}

QString RunController::communication_observation(const CommunicationEventRule& rule) const
{
    auto record = event_observation(rule.id);
    if(!record) return tr("等待新报文");
    const auto& e=record->event;
    QStringList lines{tr("连接 %1 · 对端 %2 · 报文 %3 · %4").arg(e.generation).arg(e.peer_identity).arg(e.sequence)
        .arg(record->matched ? tr("匹配") : tr("未匹配"))};
    const auto* tcp=std::get_if<TcpFrameEvent>(&rule.source);
    const auto* plc=std::get_if<PlcPollEvent>(&rule.source);
    const auto* columns=tcp && tcp->parser ? &tcp->parser->columns : plc ? &plc->columns : nullptr;
    for(std::size_t i=0;i<record->fields.size();++i) {
        const auto& field=record->fields[i];
        const auto& v=field.value;
        QString value;
        if(auto s=v.as_string()) value=QString::fromStdString(*s);
        else if(auto n=v.as_int64()) value=QString::number(*n);
        else if(auto n=v.as_float64()) value=QString::number(*n,'g',17);
        else if(auto b=v.as_binary()) value=QString::fromLatin1(QByteArray(reinterpret_cast<const char*>(b->data()),b->size()).toHex(' '));
        QString name=QString::fromUtf8(field.id.text());
        if(columns) {
            const auto it=std::ranges::find(*columns,field.id,&EventColumn::id);
            if(it!=columns->end()) name=QString::fromStdString(it->name);
        }
        auto pass=record->comparisons.at(i);
        lines<<tr("%1 = %2　%3").arg(name,value,!pass ? tr("仅取值") : *pass ? tr("通过") : tr("未通过"));
    }
    const auto& bytes=std::holds_alternative<PlcPollUpdate>(e.data)?std::get<PlcPollUpdate>(e.data).bytes:std::get<std::vector<std::uint8_t>>(e.data);
    lines<<tr("原文 HEX　%1").arg(QString::fromLatin1(QByteArray(reinterpret_cast<const char*>(bytes.data()),bytes.size()).toHex(' ')));
    if(!record->diagnostic.empty()) lines<<QString::fromStdString(record->diagnostic);
    return lines.join('\n');
}
void RunController::clear_communication_observation(CommunicationEventId id)
{
    if(communication_events_) communication_events_->clear_observation(id);
}

void RunController::start_communication_events(Solution draft, RunDocument document, MachineSwitchPolicy policy)
{
    // A station listener uses the installed capture, even during a continuous
    // round. Publishing over it would invalidate the series and its inputs.
    const bool attach = !policy.rules.empty();
    if (attach ? !can_attach_machine_switch() : (!can_start_communication_events() || !ensure_session())) { return; }
    document.archives = archives_;
    document.devices = devices_;
    if (attach) { communication_attaching_ = true; }
    else { preparing_ = true; }
    communication_status_ = tr("正在启动监听");
    emit changed();
    const auto generation = document.edit_generation;
    const auto lifetime = communication_arm_stop_.emplace().get_token();
    const bool reconnect = attach && std::exchange(reconnect_station_, false);
    using Outcome = Result<std::shared_ptr<CommunicationAutomation>>;
    on_worker(this, [session = session_, draft = std::move(draft), document = std::move(document), lifetime,
        policy = std::move(policy), attach, reconnect]() mutable -> Outcome {
        if (!supports_solution_format(draft.format_version) || (document.source && (!document.source->can_save() || document.source->solution().id != draft.id))) {
            return Diagnostic{ErrorCode::UnsupportedSolutionContent, Severity::Error, {}, "无法为此方案启动通信事件。"};
        }
        if (attach) {
            const auto active = session->inspect().active;
            if (!active || active->solution().id != draft.id) {
                return Diagnostic{ErrorCode::ResourceVersionMismatch, Severity::Error, {}, "通信切换的方案已改变。"};
            }
            if (reconnect) {
                for (const auto& resource : active->solution().resources) {
                    if (lifetime.stop_requested()) {
                        return Diagnostic{ErrorCode::SourceCancelled, Severity::Error, {}, "已取消重试连接。"};
                    }
                    if (std::ranges::find(policy.rules, resource.id, &MachineSwitchRule::device) == policy.rules.end()) { continue; }
                    const auto phase = document.devices->status(resource).phase;
                    if (phase == DevicePhase::Disabled || phase == DevicePhase::Offline || phase == DevicePhase::InitializationFailed) {
                        const auto connected = document.devices->connect(resource);
                        if (const auto* failure = std::get_if<Diagnostic>(&connected)) { return *failure; }
                    }
                }
            }
            return CommunicationAutomation::start(session, document.devices, *active, lifetime, std::move(policy));
        }
        bool any{};
        for (const auto& rule : draft.communication_events) {
            if (!rule.enabled) { continue; }
            any = true;
            auto valid = validate_communication_event(draft, rule);
            if (const auto* err = std::get_if<Diagnostic>(&valid)) { return *err; }
        }
        if (!any) { return Diagnostic{ErrorCode::InvalidState, Severity::Error, {}, "请先启用一条通信事件规则。"}; }
        auto resources = document.source ? FileResourceProvider::create(draft, document.source->directory(),
            document.source->resource_roots(), document.archives, document.devices) :
            FileResourceProvider::create(draft, document.directory, document.roots, document.archives, document.devices);
        if (auto* failure = std::get_if<Diagnostic>(&resources)) { return *failure; }
        auto provider = std::get<std::shared_ptr<FileResourceProvider>>(std::move(resources));
        if (lifetime.stop_requested()) { return Diagnostic{ErrorCode::SourceCancelled, Severity::Error, {}, "已取消启动通信事件。"}; }
        const auto base = session->inspect().active;
        auto snapshot = base ? session->publish(*base, draft, provider) : session->activate(draft, provider);
        if (auto* err = std::get_if<Diagnostic>(&snapshot)) { return *err; }
        return CommunicationAutomation::start(session, document.devices, std::get<ConfigSnapshot>(snapshot), lifetime);
    }, [this, generation, attach, lifetime](Outcome outcome) {
        if (attach) { communication_attaching_ = false; }
        else { preparing_ = false; }
        if (attach && lifetime.stop_requested()) {
            if (auto* events = std::get_if<std::shared_ptr<CommunicationAutomation>>(&outcome)) {
                communication_events_ = std::move(*events);
                stop_communication_events();
            }
            emit changed();
            return;
        }
        if (auto* err = std::get_if<Diagnostic>(&outcome)) {
            communication_status_ = QString::fromStdString(err->message);
            if (attach && station_phase_ == StationPhase::Listening) {
                station_failed(tr("启动目标监听失败　%1").arg(communication_status_));
            }
            if (!retiring_) { emit operation_failed(*err); }
        } else {
            communication_events_ = std::get<std::shared_ptr<CommunicationAutomation>>(std::move(outcome));
            if (!retiring_) {
                if (!attach) {
                    if (const auto snapshot = session_->inspect().active) { emit snapshot_published(snapshot->identity(), generation); }
                }
                communication_status_ = tr("正在监听");
                if (attach && station_phase_ == StationPhase::Listening) { station_phase_ = StationPhase::Waiting; }
                communication_refresh_.start(100);
            }
        }
        if (retiring_) { stop_communication_events(); close_session(); }
        emit changed();
    });
}

void RunController::stop_communication_events()
{
    if (communication_arm_stop_) { communication_arm_stop_->request_stop(); communication_arm_stop_.reset(); }
    if (!communication_events_) { return; }
    communication_refresh_.stop();
    communication_events_->request_stop();
    for (auto& run : communication_events_->take_runs()) { record_submission(run, RunOrigin::Trigger); }
    communication_stopping_ = true;
    const auto status = communication_events_->status();
    communication_status_ = status.last_error ? tr("已停止 · %1").arg(QString::fromStdString(status.last_error->message)) : tr("已停止监听");
    on_worker(this, [events = std::exchange(communication_events_, {})]() mutable -> Result<std::monostate> {
        events.reset();
        return std::monostate{};
    }, [this](Result<std::monostate>) {
        communication_stopping_ = false;
        emit changed();
    });
    emit changed();
}
}
