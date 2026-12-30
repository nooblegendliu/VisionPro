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
#include <deque>
#include <tuple>
#include <set>

namespace visionpro::ui {

// Worker-side validation before a provider opens the whole list.
std::optional<core::Diagnostic> check_fixed_images(std::span<const core::LocalImagePick> picks);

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
    using PickReceiver = std::function<bool(const core::Result<workflow::RunHandle>&)>;
    void debug_local_image(workflow::Solution draft, RunDocument document, core::LocalImagePick pick,
        std::optional<workflow::SnapshotIdentity> current, PickReceiver receive);
    void cancel_image_picks();
    void image_removed(workflow::NodeTarget target, int row, std::optional<core::ResourceId> replacement);
    bool local_images_available() const;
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
    QString trigger_status(core::WorkflowId workflow) const;
    QString camera_status(core::WorkflowId workflow) const;
    bool uses_camera_reception(core::WorkflowId) const;
    bool is_camera_receiver(core::WorkflowId) const;
    bool is_camera_receiver_for(core::ResourceId id) const { return reception_.contains(id); }
    bool set_workflow_enabled(std::uint64_t document_generation, core::WorkflowId, bool);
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
    void reset_document(bool same_document = false);
    std::uint64_t document_generation() const noexcept { return camera_document_generation_; }
    void reconcile_cameras(const workflow::Solution& draft, const std::filesystem::path& directory);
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

    bool can_start() const noexcept { return station_phase_ == StationPhase::Idle && !preparing_ && !retiring_ && !continuous_ && active_.empty() && !picking_; }
    bool can_submit(const workflow::Workflow& flow) const noexcept;
    bool can_remove_workflow(core::WorkflowId id) const
    {
        return can_start_communication_events() && !continuous_ && !solution_stop_ && !picking_
            && !workflow_active(id) && !triggers_.contains(id) && !is_camera_receiver(id) && !route_for(id);
    }
    bool can_cancel(const workflow::RunHandle& run) const noexcept;
    bool has_session_work() const noexcept { return session_ || devices_ || preparing_ || retiring_; }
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
    struct LocalImageJob {
        workflow::Solution draft;
        RunDocument document;
        core::LocalImagePick pick;
        std::optional<workflow::SnapshotIdentity> current;
        PickReceiver receive;
    };
    struct ManualSelection {
        core::LocalImagePick pick;
        bool valid{};
    };
    using SelectionKey = std::tuple<core::WorkflowId, core::NodeId, bool>;
    std::map<SelectionKey, ManualSelection> selections_;
    std::set<std::pair<core::WorkflowId, core::NodeId>> unavailable_sources_;
    std::deque<LocalImageJob> image_jobs_;
    std::shared_ptr<workflow::WorkflowSession> image_session_;
    std::optional<std::stop_source> picking_;
    void dispatch_image_pick();
    bool fixed_images(const workflow::Solution& solution, std::optional<core::WorkflowId> workflow,
        std::optional<core::NodeId> node, std::vector<core::LocalImagePick>& picks);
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
    void refresh_trigger_timers();
    void refresh_trigger_timer(core::WorkflowId id, const std::shared_ptr<workflow::TriggerControl>& control);
    void poll_directory(core::WorkflowId workflow);
    void disarm_triggers();
    struct ArmedCameraRoute {
        core::ResourceId camera;
        std::shared_ptr<infrastructure::CameraTriggerStream> stream;
        workflow::ConfigSnapshot snapshot;
        std::vector<core::WorkflowId> members;
        std::uint64_t connection{};
        bool closing{};
        QString last_frame,last_accepted;
    };
    std::map<core::ResourceId,std::shared_ptr<ArmedCameraRoute>> camera_routes_;
    std::shared_ptr<ArmedCameraRoute> route_for(core::WorkflowId) const;
    void next_route_frame(const std::shared_ptr<ArmedCameraRoute>&);
    void show_route_status(const ArmedCameraRoute&,const QString& ended = {});
    void stop_route(std::shared_ptr<ArmedCameraRoute>, QString fault = {});
    bool camera_routes_compatible(const workflow::Solution&) const;
    void update_reception_plan();
    void reconcile_camera_reception();
    void refresh_camera_flows(const workflow::Solution&);
    void start_reception(core::ResourceId, std::uint64_t connection);
    std::optional<workflow::ConfigSnapshot> camera_snapshot_;
    std::map<core::ResourceId, std::vector<core::WorkflowId>> reception_;
    std::set<core::WorkflowId> draft_camera_receivers_;
    std::map<core::WorkflowId, bool> flow_flags_;
    std::set<core::ResourceId> camera_opening_, stale_bindings_;
    std::map<core::ResourceId, std::uint64_t> reception_faults_;
    std::uint64_t reception_revision_{};
    bool observing_cameras_{};
    QTimer camera_refresh_;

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
        QString directory_fault;
        std::unique_ptr<QChronoTimer> timer;
        std::optional<workflow::TriggerControl::Clock::time_point> timer_due;
        QString stop_notice;
        QString camera_fault;
        QString camera_last_frame;
        std::optional<core::ResourceId> camera_device;
        QString workflow_name;
        bool dispatching{};
        bool stopping{};
    };
    std::map<core::WorkflowId, ArmedTrigger> triggers_;
    std::map<core::WorkflowId, QString> camera_status_;
    // Save As retires execution callbacks but keeps the camera owner and its document token.
    std::uint64_t document_generation_{};
    std::uint64_t camera_document_generation_{};
    bool retain_devices_{};
    std::vector<core::ResourceDefinition> camera_catalog_;
    std::stop_source camera_catalog_update_;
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
