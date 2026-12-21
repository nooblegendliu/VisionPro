#pragma once

#include "run_inputs.hpp"

#include <visionpro/infrastructure/solution_file.hpp>
#include <visionpro/infrastructure/solution_devices.hpp>
#include <visionpro/infrastructure/communication_automation.hpp>
#include <visionpro/infrastructure/camera_trigger.hpp>
#include <visionpro/infrastructure/image_directory_trigger.hpp>
#include <visionpro/infrastructure/image_archive.hpp>
#include <visionpro/workflow/trigger_control.hpp>

#include <QChronoTimer>
#include <QObject>
#include <QTimer>

#include <map>
#include <set>

namespace visionpro::ui {

bool supports_explicit_reset(const workflow::Node&,const core::ToolRegistry&);
struct RunDocument {
    std::optional<infrastructure::SolutionDocument> source;
    std::optional<std::filesystem::path> directory;
    std::vector<infrastructure::NamedResourceRoot> roots;
    std::uint64_t edit_generation{};
    std::shared_ptr<infrastructure::ImageArchivePool> archives{};
    std::shared_ptr<infrastructure::SolutionDevices> devices{};
};

struct SessionSharedPreview {
    workflow::ConfigSnapshot snapshot;
    std::shared_ptr<const core::SharedData> data;
    std::shared_ptr<const core::CorrelationJoinAccess> joins;
};

struct SolutionEntryInputs {
    core::WorkflowId workflow;
    EnteredRunInputs entered;
};

enum class SolutionActivity { Idle, Running, CancelRequested, CleaningUp };
enum class StationPhase { Idle, Releasing, Installing, Listening, Waiting, Faulted };

class RunController final : public QObject {
    Q_OBJECT

public:
    explicit RunController(core::ToolRegistry registry, QObject* parent = nullptr);
    ~RunController() override;

    void start(workflow::Solution draft, RunDocument document, workflow::RunArguments arguments,
        std::vector<RunImageInput> images);
    void cancel(const workflow::RunHandle& run);
    void start_solution(workflow::Solution draft, RunDocument document, std::vector<SolutionEntryInputs> inputs,
        bool continuous = false);
    using CurrentSolution = std::function<std::optional<std::pair<workflow::Solution, RunDocument>>(std::uint64_t generation)>;
    void set_current_solution(CurrentSolution source) { current_solution_ = std::move(source); }
    void stop_continuous_solution();
    bool solution_continuous() const noexcept { return static_cast<bool>(continuous_); }
    bool can_design_runtime() const noexcept { return can_start() && triggers_.empty() && camera_routes_.empty(); }
    bool clear_retained_results();
    void cancel_solution();
    bool can_cancel_solution() const noexcept { return solution_stop_ && !solution_stop_->stop_requested(); }
    SolutionActivity solution_activity() const noexcept;
    std::vector<workflow::RunHandle> cancellable_workflow_runs(core::WorkflowId workflow) const;
    const std::optional<workflow::SolutionRunReport>& solution_report() const noexcept { return solution_report_; }
    std::optional<workflow::RunHandle> displayed_workflow(core::WorkflowId id) const;
    std::optional<workflow::RunHandle> displayed_module(core::WorkflowId, std::optional<core::NodeId>) const;
    std::vector<workflow::RunHandle> displayed_runs() const;
    bool displaying_snapshot(const workflow::SnapshotIdentity&) const;
    void prune_display(const workflow::Solution&);
    void arm_trigger(workflow::Solution draft, RunDocument document, core::WorkflowId workflow);
    void send_frame(core::WorkflowId workflow, std::int64_t frame);
    void stop_trigger(core::WorkflowId workflow, workflow::TriggerStopMode mode);
    bool can_arm_trigger(const workflow::Workflow& flow) const;
    bool can_send_frame(core::WorkflowId workflow) const;
    bool can_stop_trigger(core::WorkflowId workflow) const;
    std::vector<std::pair<core::WorkflowId,QString>> armed_camera_flows(core::ResourceId camera) const;
    QString trigger_status(core::WorkflowId workflow) const;
    QString camera_status(core::WorkflowId workflow) const;
    static QString camera_route_order(const workflow::Solution&,core::WorkflowId);
    void start_communication_events(workflow::Solution draft, RunDocument document,
        infrastructure::MachineSwitchPolicy policy = {});
    bool can_attach_machine_switch() const;
    bool set_machine_switches(std::vector<infrastructure::MachineSwitchRule> rules);
    void stop_communication_events();
    bool communication_events_running() const;
    bool can_start_communication_events() const;
    void set_switch_availability(std::function<bool()> available) { switch_available_=std::move(available); }
    QString communication_event_status() const;
    std::optional<infrastructure::EventObservation> event_observation(core::CommunicationEventId) const;
    QString communication_observation(const workflow::CommunicationEventRule&) const;
    void clear_communication_observation(core::CommunicationEventId);
    core::Result<std::optional<SessionSharedPreview>> shared_preview() const;
    bool can_reset_state(const workflow::NodeTarget& target) const;
    core::Result<std::monostate> reset_state(const workflow::NodeTarget& target);
    void reset_document();
    void document_installed(const infrastructure::SolutionDocument& document, std::uint64_t edit_generation,
        bool station_switch = false);
    StationPhase station_phase() const noexcept { return station_phase_; }
    const QString& station_fault() const noexcept { return station_fault_; }
    std::uint64_t stop_generation() const noexcept { return stop_generation_; }
    bool can_retry_station() const noexcept;
    void station_failed(QString reason);
    void station_ready();
    void retry_station(const infrastructure::SolutionDocument&, std::uint64_t edit_generation);
    void cancel_installed_document();
    std::shared_ptr<infrastructure::SolutionDevices> device_manager();
    std::shared_ptr<infrastructure::SolutionDevices> existing_device_manager() const noexcept { return retiring_ ? nullptr : devices_; }
    void flush_archive();
    bool can_flush_archive() const noexcept { return archives_ && can_start() && triggers_.empty() && camera_routes_.empty(); }
    void set_observing(bool visible);
    void set_limits(std::size_t history, std::size_t notifications);

    bool can_start() const noexcept { return station_phase_ == StationPhase::Idle && !preparing_ && !retiring_ && !continuous_ && active_.empty(); }
    bool can_submit(const workflow::Workflow& flow) const noexcept;
    bool can_cancel(const workflow::RunHandle& run) const noexcept;
    bool has_session_work() const noexcept { return session_ || preparing_ || retiring_; }
    const std::vector<workflow::RunHandle>& runs() const noexcept { return runs_; }
    std::uint64_t dropped() const noexcept { return dropped_; }
    std::size_t history_limit() const noexcept { return history_limit_; }
    std::size_t observation_capacity() const noexcept { return observation_capacity_; }

signals:
    void solution_started(visionpro::core::SolutionId id);
    void snapshot_published(const visionpro::workflow::SnapshotIdentity& snapshot, std::uint64_t edit_generation);
    void changed();
    void operation_failed(const visionpro::core::Diagnostic& diagnostic);
    void trigger_notice(const QString& message);
    void communication_switch_requested(const infrastructure::CommunicationSolutionSwitch& request);
    void station_retry_requested();
    void run_finished(const visionpro::workflow::RunHandle& run, visionpro::workflow::ExecutionStatus status);

private:
    struct SolutionSeries;
    void submit_solution_round(const std::shared_ptr<SolutionSeries>& series);
    void schedule_solution_round();
    void refresh_progress();
    void close_session();
    void activate_installed_document();
    void subscribe();
    void unsubscribe();
    void trim_history();
    bool workflow_active(core::WorkflowId workflow) const noexcept;
    bool ensure_session();
    enum class RunOrigin { Manual, Trigger, Solution };
    void record_submission(const workflow::RunSubmission& submission, RunOrigin origin, std::string description = {});
    void dispatch_trigger(core::WorkflowId workflow, std::optional<std::int64_t> frame);
    void poll_directory(core::WorkflowId workflow);
    void disarm_triggers();
    struct ArmedCameraRoute {
        core::ResourceId camera;
        std::shared_ptr<infrastructure::CameraTriggerStream> stream;
        workflow::ConfigSnapshot snapshot;
        std::vector<core::WorkflowId> members;
        std::set<core::WorkflowId> armed, draining;
        bool closing{},camera_closed{};
        QString last_frame,last_accepted,fault;
    };
    std::map<core::ResourceId,std::shared_ptr<ArmedCameraRoute>> camera_routes_;
    std::shared_ptr<ArmedCameraRoute> route_for(core::WorkflowId) const;
    void next_route_frame(const std::shared_ptr<ArmedCameraRoute>&);
    void show_route_status(const ArmedCameraRoute&,const QString& ended = {});
    void stop_route(const std::shared_ptr<ArmedCameraRoute>&,std::optional<core::WorkflowId>,workflow::TriggerStopMode,QString fault = {});
    bool camera_routes_compatible(const workflow::Solution&) const;

    core::ToolRegistry registry_;
    std::shared_ptr<workflow::WorkflowSession> session_;
    std::shared_ptr<infrastructure::SolutionDevices> devices_;
    std::optional<std::pair<infrastructure::SolutionDocument,std::uint64_t>> pending_install_;
    std::optional<std::stop_source> install_lifetime_;
    std::shared_ptr<infrastructure::CommunicationAutomation> communication_events_;
    QTimer communication_refresh_;
    std::function<bool()> switch_available_;
    QString communication_status_;
    bool communication_stopping_{};
    bool communication_attaching_{};
    std::optional<std::stop_source> communication_arm_stop_;
    std::shared_ptr<infrastructure::ImageArchivePool> archives_;
    struct ArmedTrigger {
        std::shared_ptr<workflow::TriggerControl> control;
        std::shared_ptr<infrastructure::CameraTriggerStream> camera;
        std::shared_ptr<infrastructure::ImageDirectoryTrigger> directory;
        std::unique_ptr<QChronoTimer> directory_timer;
        std::unique_ptr<QChronoTimer> timer;
        QString camera_fault;
        QString camera_last_frame;
        std::optional<core::ResourceId> camera_device;
        QString workflow_name;
        bool dispatching{};
        bool stopping{};
    };
    std::map<core::WorkflowId, ArmedTrigger> triggers_;
    std::map<core::WorkflowId, QString> camera_status_;
    std::uint64_t document_generation_{};
    std::uint64_t stop_generation_{};
    StationPhase station_phase_{StationPhase::Idle};
    QString station_fault_;
    bool reconnect_station_{};
    std::optional<workflow::RunObservation> observation_;
    struct ActiveRun {
        workflow::RunHandle handle;
        RunOrigin origin;
        workflow::ExecutionStatus status{workflow::ExecutionStatus::Pending};
        bool cancelling{};
        bool inspection_failed{};
        bool cancellable() const noexcept {
            return !cancelling && (status == workflow::ExecutionStatus::Pending || status == workflow::ExecutionStatus::Running);
        }
    };
    std::map<workflow::RunIdentity, ActiveRun> active_; // Retained until physical quiescence, independently of the panel.
    std::vector<workflow::RunHandle> runs_;
    QTimer refresh_;
    std::size_t history_limit_{16};
    std::size_t observation_capacity_{32};
    std::uint64_t observation_generation_{0};
    std::uint64_t subscription_dropped_{0};
    std::uint64_t dropped_{0};
    bool observing_{false};
    bool preparing_{false};
    bool retiring_{false};
    std::optional<std::stop_source> solution_stop_;
    std::optional<workflow::SolutionRunReport> solution_report_;
    // Current values own a handle independently of the bounded history. No image copies.
    std::map<core::WorkflowId, workflow::RunHandle> displayed_workflows_;
    std::map<std::pair<core::WorkflowId, core::NodeId>, workflow::RunHandle> displayed_debug_;
    std::shared_ptr<SolutionSeries> continuous_;
    QTimer solution_timer_;
    CurrentSolution current_solution_;
};

} // namespace visionpro::ui
