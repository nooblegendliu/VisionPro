#include "control_scene.hpp"
#include "editor_window.hpp"
#include "image_panel.hpp"
#include "module_history_panel.hpp"
#include "run_controller.hpp"
#include "run_panel.hpp"

#include <visionpro/core/id_factory.hpp>
#include <visionpro/core/schema_id_factory.hpp>

#include <QAction>
#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QContextMenuEvent>
#include <QTabBar>
#include <QCryptographicHash>
#include <QDockWidget>
#include <QFile>
#include <QGraphicsView>
#include <QInputDialog>
#include <QLabel>
#include <QListWidget>
#include <QMenu>
#include <QMessageBox>
#include <QPointer>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QScopeGuard>
#include <QSplitter>
#include <QTemporaryDir>
#include <QTimer>
#include <QToolBar>
#include <QToolButton>
#include <QTreeWidget>
#include <QUndoStack>
#include <QtTest>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <mutex>
#include <stdexcept>

namespace visionpro::ui {
namespace {
using namespace core;
using namespace infrastructure;
using namespace workflow;
using namespace std::chrono_literals;
namespace fs = std::filesystem;

template<class T>
T take(Result<T> result)
{
    if (const auto* failure = std::get_if<Diagnostic>(&result)) { throw std::runtime_error(failure->message); }
    return std::get<T>(std::move(result));
}

template<UuidIdentity T>
T uuid(char suffix)
{
    std::string value = "00000000-0000-4000-8000-000000000000";
    value.back() = suffix;
    return take(IdFactory::parse<T>(value));
}

template<SchemaIdentity T>
T key(std::string_view name) { return take(SchemaIdFactory::parse<T>(name)); }

struct PendingCall {
    InvocationCompletion completion;
    ToolInvocationIdentity identity;
};

ToolCompletion cancelled(const PendingCall& call)
{
    return {call.identity, ToolCompletionStatus::Cancelled, ToolJudgement::NotEvaluated, {}, {}};
}

ToolCompletion succeeded(const PendingCall& call)
{
    return {call.identity, ToolCompletionStatus::Succeeded, ToolJudgement::OK,
        {{key<OutputId>("measurement"), DataValue::integer(13)}}, {}};
}

void release(const PendingCall& call)
{
    take(call.completion.complete(cancelled(call)));
    take(call.completion.mark_exited());
}

class Driver {
public:
    bool record(const PendingCall& call)
    {
        const std::lock_guard lock(mutex_);
        if (draining_) { return false; }
        calls_.push_back(call);
        return true;
    }

    std::optional<PendingCall> call(std::size_t index)
    {
        const std::lock_guard lock(mutex_);
        return index < calls_.size() ? std::optional{calls_[index]} : std::nullopt;
    }

    static void finish(const PendingCall& call)
    {
        // Both calls are safe during teardown after a fixture has already
        // completed or exited this operation.
        static_cast<void>(call.completion.complete(cancelled(call)));
        static_cast<void>(call.completion.mark_exited());
    }

    void drain()
    {
        std::vector<PendingCall> calls;
        {
            const std::lock_guard lock(mutex_);
            draining_ = true;
            calls.swap(calls_);
        }
        for (const auto& call : calls) { finish(call); }
    }

    std::atomic<unsigned> cancellations{0};

private:
    std::mutex mutex_;
    std::vector<PendingCall> calls_;
    bool draining_{false};
};

struct DrainOnExit {
    Driver& driver;
    ~DrainOnExit() { driver.drain(); }
};

class ControlledInvocation final : public InvocationControl {
public:
    explicit ControlledInvocation(const std::shared_ptr<Driver>& driver) : driver_(driver) {}
    void request_cancel() override
    {
        if (const auto driver = driver_.lock()) { ++driver->cancellations; }
    }

private:
    std::weak_ptr<Driver> driver_;
};

class ControlledTool final : public ToolInstance {
public:
    ControlledTool(const ToolExecutionConfiguration& configuration, std::shared_ptr<Driver> driver)
        : ToolInstance(configuration), driver_(std::move(driver)) {}

private:
    Result<InvocationStart> begin(std::shared_ptr<const InvocationContext> context, InvocationCompletion completion) override
    {
        auto control = std::make_shared<ControlledInvocation>(driver_);
        if (auto registered = completion.register_control(control); const auto* failure = std::get_if<Diagnostic>(&registered)) {
            return *failure;
        }
        const PendingCall call{completion, context->data().identity};
        if (!driver_->record(call)) { Driver::finish(call); }
        return InvocationStart{AsynchronousInvocation{std::move(control)}};
    }

    std::shared_ptr<Driver> driver_;
};

ToolTypeId image_tool_type() { return key<ToolTypeId>("test.ui.resource_image"); }
CoordinateSystemId frame() { return key<CoordinateSystemId>("test.ui.resource_frame"); }

class ResourceImageTool final : public ToolInstance {
public:
    explicit ResourceImageTool(const ToolExecutionConfiguration& configuration) : ToolInstance(configuration) {}

private:
    Result<InvocationStart> begin(std::shared_ptr<const InvocationContext> context, InvocationCompletion) override
    {
        const auto& call = context->data();
        const auto lease = std::dynamic_pointer_cast<const FileResourceLease>(call.resources.front().lease);
        if (!lease || lease->bytes().size() != 1) {
            return Diagnostic{ErrorCode::InvalidResource, Severity::Error, {}, "Expected one fixture byte."};
        }
        const auto setting = static_cast<std::byte>(*call.parameters.front().value.as_int64());
        const auto byte = lease->bytes().front();
        const std::array pixels{setting, byte, byte, setting};
        const auto image = take(ImageHandle::copy({2, 2, 2, {PixelDepth::UInt8, ChannelOrder::Mono}}, pixels, frame()));
        return InvocationStart{ToolCompletion{call.identity, ToolCompletionStatus::Succeeded, ToolJudgement::OK,
            {{key<OutputId>("image"), take(DataValue::image({image, {}, {}}))},
             {key<OutputId>("measurement"), NotProduced{OutputAbsenceReason::ConditionNotMet}}}, {}}};
    }
};

class Factory final : public ToolInstanceFactory {
public:
    explicit Factory(std::shared_ptr<Driver> driver) : driver_(std::move(driver)) {}
    Result<std::shared_ptr<ToolInstance>> create(const ToolExecutionConfiguration& configuration) override
    {
        if (configuration.data().tool.id == image_tool_type()) {
            return std::shared_ptr<ToolInstance>{std::make_shared<ResourceImageTool>(configuration)};
        }
        return std::shared_ptr<ToolInstance>{std::make_shared<ControlledTool>(configuration, driver_)};
    }

private:
    std::shared_ptr<Driver> driver_;
};

ToolTypeId tool_type() { return key<ToolTypeId>("test.ui.async"); }

ToolRegistry registry_for(const std::shared_ptr<Driver>& driver)
{
    ToolDescriptor tool{tool_type(), "Controlled async", 1, {key<SchemaId>("test.ui.async.schema"), 1},
        {}, {}, {{key<OutputId>("measurement"), "Measurement", DataType::integer()}}};
    tool.execution.mode = ToolExecutionMode::Asynchronous;
    tool.execution.cancellation = ToolCancellation::Cooperative;
    ParameterDescriptor setting{key<ParameterId>("setting"), "Setting", DataType::integer()};
    setting.constraints.integer_range = IntegerRange{0, 255};
    ToolDescriptor image{image_tool_type(), "Resource image", 1, {key<SchemaId>("test.ui.resource_image.schema"), 1},
        {setting}, {}, {{key<OutputId>("image"), "Image", DataType::image(), {MeasurementUnit::Pixel, frame()}},
                        {key<OutputId>("measurement"), "Measurement", DataType::integer(), {}, false,
                         {OutputAbsenceReason::ConditionNotMet}}}};
    image.resources = {{key<SchemaId>("payload"), ResourceKind::Binary}};
    image.image_formats = {{PixelDepth::UInt8, ChannelOrder::Mono}};
    const auto factory = std::make_shared<Factory>(driver);
    return take(ToolRegistry::create(std::array{
        ToolRegistration{tool, {tool.schema.id, 1, 1, {}}, factory},
        ToolRegistration{image, {image.schema.id, 1, 1, {}}, factory}
    }));
}

Solution solution_for(char suffix)
{
    const auto node = uuid<NodeId>('1');
    Workflow flow{uuid<WorkflowId>(suffix), "Controlled flow", {key<SchemaId>("test.ui.async.flow"), 1, {}},
        {{node, "Controlled node", ToolConfiguration{tool_type(), 1}}}, {}, {}, {node}};
    return {uuid<SolutionId>(suffix), suffix == '1' ? "First solution" : "Replacement solution",
        solution_format_version, 1, {std::move(flow)}};
}

Solution timed_solution()
{
    auto draft = solution_for('1');
    auto& flow = draft.workflows.front();
    const auto input = key<InputId>("frame_no");
    flow.interface.id = key<SchemaId>("test.ui.timed.flow");
    flow.interface.inputs.push_back({input, "Frame", DataType::integer()});
    flow.trigger = WorkflowTrigger{TriggerMode::Continuous, key<SchemaId>("ui.test.clock"), input, 20};
    flow.admission = {2, 2, AdmissionOverflow::Busy};
    flow.run_policy.interval_ms = WorkflowRunPolicy::max_ms;
    return draft;
}

ExternalFileResource locked_resource(std::string name, char payload, std::uint64_t revision)
{
    const auto digest = QCryptographicHash::hash(QByteArray(1, payload), QCryptographicHash::Sha256);
    return {{PathBase::SolutionDirectory, std::move(name), {}}, ResourceReadPolicy::SnapshotLocked,
        digest.toHex().toStdString(), revision};
}

bool write_byte(const QString& path, char value)
{
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(QByteArray(1, value)) == 1;
}

template<class Widget>
Widget& control(QWidget& window, const char* object_name)
{
    if (auto* child = window.findChild<Widget*>(QString::fromLatin1(object_name))) { return *child; }
    throw std::runtime_error(object_name);
}

RunWaitResult await(const RunHandle& run, RunWaitTarget target)
{
    return take(run.wait(target, std::chrono::steady_clock::now() + 5s));
}

class RunLifecycleTests final : public QObject {
    Q_OBJECT

private slots:
    void routes_one_camera_stream_across_busy_workflows();
    void cancel_with_slow_panel_and_resume_after_hiding();
    void admits_multiple_runs_and_cancels_only_the_selected_identity();
    void workspace_cancel_shortcut_keeps_its_flow_data();
    void workspace_cancel_shortcut_keeps_its_flow();
    void local_cancel_uses_explicit_active_round();
    void solution_cancel_waits_for_child_exit();
    void replace_and_close_with_pending_physical_exit();
    void edits_preserve_running_capture_and_displayed_image();
    void invalid_output_diagnostic();
    void late_completion_after_window_destruction();
    void trigger_busy_diagnostic_and_cancel_wait_for_cleanup();
    void continuous_trigger_policy_stop();
    void continuous_trigger_rearm();
    void continuous_trigger_publication();
    void retires_manually_connected_devices_without_a_run();
};

void RunLifecycleTests::routes_one_camera_stream_across_busy_workflows() try
{
    const auto driver=std::make_shared<Driver>();
    const auto registry=registry_for(driver);
    auto solution=solution_for('1');
    auto other=solution_for('2').workflows.front();
    other.nodes.front().id=uuid<NodeId>('2');
    other.entries={other.nodes.front().id};
    solution.workflows.front().name="Lane A"; other.name="Lane B";
    solution.workflows.push_back(std::move(other));
    const auto a=solution.workflows[0].id,b=solution.workflows[1].id;
    const auto image=key<InputId>("image"), number=key<InputId>("frame");
    const auto camera_id=uuid<ResourceId>('a');
    for (auto& flow : solution.workflows) {
        flow.interface.inputs={{number,"Frame",DataType::integer()},{image,"Image",DataType::image()}};
        flow.trigger=WorkflowTrigger{TriggerMode::External,key<SchemaId>("test.camera.route"),number,0,
            CameraTriggerBinding{camera_id,image,frame(),CameraMode::Hardware,5000,true}};
    }
    solution.coordinates={{frame(),CoordinateKind::Image,MeasurementUnit::Pixel,{0,0},{1,0},{0,-1},Handedness::LeftHanded}};
    solution.resources={{camera_id,"Camera",ResourceKind::Device,DeviceResource{key<SchemaId>("visionpro.camera.simulated"),
        take(camera_device_config("SIM-001",0,CameraAcquisitionSettings{CameraMode::Hardware,5000ms},CameraConnectionSettings{}))}}};
    solution.camera_trigger_routes.push_back({camera_id,{b,a}}); // Deliberately different from canvas order.
    QTemporaryDir tmp;
    const auto root=fs::path(tmp.path().toStdU16String());
    take(write_new_solution(root,solution));
    EditorWindow window(solution,registry);
    window.resize(1280,720);
    window.show();
    const auto camera=simulated_camera();
    camera->set_connected(true);
    camera->set_periodic_hardware_pulses(false);
    const auto before=camera->connection_counts();
    const auto cleanup=qScopeGuard([&]{ camera->set_connected(true); camera->set_periodic_hardware_pulses(true); driver->drain(); });
    auto& controller=control<RunController>(window,"runController");
    const auto manual_trigger_hidden=[&] {
        for (const auto* name : {"armWorkflowTrigger", "startWorkspaceTrigger", "sendExternalFrame",
                 "drainWorkflowTrigger", "cancelWorkflowTrigger"}) {
            const auto& action=control<QAction>(window,name);
            if (action.isVisible() || action.isEnabled()) return false;
        }
        return !control<QToolButton>(window,"stopWorkflowTrigger").isVisible();
    };
    QTRY_VERIFY(controller.uses_camera_reception(a) && manual_trigger_hidden());
    QVERIFY(!controller.is_camera_receiver(a));
    auto& scene=dynamic_cast<ControlScene&>(*control<QGraphicsView>(window,"workflowCanvas").scene());
    QVERIFY(scene.edit_draft(QStringLiteral("Change to ordinary trigger"), [](Solution& edited) -> Result<std::monostate> {
        edited.camera_trigger_routes.clear();
        auto& flow = edited.workflows.front();
        const auto delivered = flow.trigger->camera->image_input;
        flow.trigger->camera.reset();
        // An ordinary external trigger supplies just the frame number.
        std::erase_if(flow.interface.inputs, [delivered](const auto& port) { return port.id == delivered; });
        ++flow.interface.version;
        return std::monostate{};
    }));
    QTRY_VERIFY(control<QAction>(window,"armWorkflowTrigger").isVisible() && !controller.uses_camera_reception(a));
    scene.undoStack().undo();
    QTRY_VERIFY(controller.uses_camera_reception(a) && manual_trigger_hidden());
    QCOMPARE(camera->connection_counts().opens,before.opens);
    window.open_document(root);
    QTRY_VERIFY(!window.file_busy());
    QTRY_VERIFY(controller.is_camera_receiver(a) && controller.is_camera_receiver(b) && manual_trigger_hidden());
    const auto devices=controller.existing_device_manager();
    QVERIFY(devices);
    const auto ready=[&] { return camera->wait_until_armed(std::chrono::steady_clock::now()+20ms); };
    const auto finish=[&](int index) {
        const auto call=driver->call(index).value();
        take(call.completion.complete(succeeded(call)));
        take(call.completion.mark_exited());
    };
    QTRY_VERIFY(ready());
    camera->pulse(701);
    QTRY_VERIFY(driver->call(0) && controller.runs().size()==1);
    QCOMPARE(controller.runs()[0].identity().workflow,a);
    QTRY_VERIFY(ready());
    camera->pulse(702);
    QTRY_VERIFY(driver->call(1) && controller.runs().size()==2);
    QCOMPARE(controller.runs()[1].identity().workflow,b);
    QTRY_VERIFY(ready());
    camera->pulse(703);
    QTRY_VERIFY(controller.camera_status(a).contains(QStringLiteral("全忙未检 1")));
    const auto busy=controller.camera_status(b);
    QVERIFY(busy.contains(QStringLiteral("本帧未检")) && busy.contains(QStringLiteral("相机原始帧号 703"))
        && busy.contains(QStringLiteral("采集关联 camera.route / ")));
    QCOMPARE(camera->connection_counts().opens,before.opens+1);
    finish(0);
    QTRY_VERIFY(controller.can_submit(window.draft().workflows.front()));
    QCOMPARE(controller.runs().size(),2u);
    QTRY_VERIFY(ready());
    camera->pulse(704);
    QTRY_VERIFY(driver->call(2) && controller.runs().size()==3);
    QCOMPARE(controller.runs()[2].identity().workflow,a);
    finish(2);
    finish(1);
    QTRY_VERIFY(controller.can_start());

    control<QAction>(window,"showSolutionOverview").trigger();
    const auto toggle=[&](WorkflowId id) -> QCheckBox* {
        for (auto* box : window.findChildren<QCheckBox*>("flowCardEnabled"))
            if (box->isVisible() && box->parentWidget()->property("workflowId").toString()==QString::fromStdString(id.to_string()))
                return box;
        return nullptr;
    };
    const auto status=[&] { return devices->status(solution.resources.front()); };
    QTRY_VERIFY(toggle(a) && toggle(a)->isEnabled());
    for (auto* button : window.findChildren<QToolButton*>("flowCardTrigger")) {
        QVERIFY(!button->isVisible() && !button->isEnabled());
    }
    control<QToolButton>(window,"openFlowSettings").click();
    auto& settings=control<QDialog>(window,"workflowSettingsDialog");
    QTRY_VERIFY(settings.isVisible());
    for (const auto* name : {"debugRepeat", "debugStop"}) {
        const auto& button=control<QPushButton>(settings,name);
        QVERIFY(!button.isVisible() && !button.isEnabled());
    }
    settings.close();
    camera->set_connected(false);
    QTRY_VERIFY(status().phase==DevicePhase::Reconnecting);
    toggle(a)->click();
    QTRY_VERIFY(!window.draft().workflows.front().enabled && window.draft().workflows.back().enabled);
    camera->set_connected(true);
    QTRY_VERIFY(status().phase==DevicePhase::Connected && ready());
    QCOMPARE(camera->connection_counts().opens,before.opens+2);
    QCOMPARE(controller.runs().size(),3u);
    camera->pulse(801);
    QTRY_VERIFY(driver->call(3) && controller.runs().size()==4);
    QCOMPARE(controller.runs()[3].identity().workflow,b);
    QTRY_VERIFY(controller.camera_status(b).contains(QStringLiteral("相机原始帧号 801")));
    finish(3);
    QTRY_VERIFY(controller.can_start() && toggle(b) && toggle(b)->isEnabled());
    toggle(b)->click();
    QTRY_VERIFY(!window.draft().workflows.back().enabled && !ready());
    QCOMPARE(status().phase,DevicePhase::Connected);
    camera->pulse(802);
    QTRY_VERIFY(toggle(a) && toggle(a)->isEnabled());
    toggle(a)->click();
    QTRY_VERIFY(ready());
    QCOMPARE(controller.runs().size(),4u);
    camera->pulse(803);
    QTRY_VERIFY(driver->call(4) && controller.runs().size()==5);
    QCOMPARE(controller.runs()[4].identity().workflow,a);
    QTRY_VERIFY(controller.camera_status(a).contains(QStringLiteral("相机原始帧号 803")));
    finish(4);
    QTRY_VERIFY(controller.can_start());
    QCOMPARE(camera->connection_counts().opens,before.opens+2);
    QCOMPARE(camera->connection_counts().closes,before.closes+1);
    take(write_new_solution(root/"updated",window.draft()));
    const auto reopened=take(load_solution(root/"updated",registry));
    QVERIFY(reopened.solution().workflows[0].enabled && !reopened.solution().workflows[1].enabled);
}
catch(const std::exception& error) { QFAIL(error.what()); }

void RunLifecycleTests::retires_manually_connected_devices_without_a_run() try
{
    const ResourceDefinition camera{uuid<ResourceId>('3'), "Camera", ResourceKind::Device,
        DeviceResource{key<SchemaId>("visionpro.camera.simulated"),
            take(camera_device_config("SIM-001", 0, {}, CameraConnectionSettings{false}))}};
    const auto registry = registry_for(std::make_shared<Driver>());
    auto solution = solution_for('1');
    solution.resources.push_back(camera);
    QTemporaryDir tmp;
    QVERIFY(tmp.isValid());
    const auto root = fs::path(tmp.path().toStdU16String());
    take(write_new_solution(root, solution));
    const auto document = take(load_solution(root, registry));
    RunController controller(registry);
    QVERIFY(!controller.existing_device_manager() && !controller.has_session_work());
    const auto devices = controller.device_manager();
    QVERIFY(devices);
    QCOMPARE(std::get<Diagnostic>(devices->connect(camera)).code, ErrorCode::ResourceVersionMismatch);
    controller.document_installed(document, 1);
    QTRY_VERIFY(controller.can_start() && devices->status(camera).phase == DevicePhase::Disabled);
    QVERIFY(controller.runs().empty());
    take(devices->connect(camera));
    QVERIFY(devices->status(camera).phase == DevicePhase::Connected);
    controller.reset_document();
    QVERIFY(!controller.existing_device_manager());
    QVERIFY(!controller.device_manager());
    QTRY_VERIFY(!controller.has_session_work());
    QVERIFY(std::holds_alternative<Diagnostic>(devices->connect(camera)));
    const auto next = controller.device_manager();
    QVERIFY(next && next != devices);
    controller.document_installed(document, 2);
    QTRY_VERIFY(controller.can_start() && next->status(camera).phase == DevicePhase::Disabled);
    QVERIFY(controller.runs().empty());
    take(next->connect(camera));
    QVERIFY(next->status(camera).phase == DevicePhase::Connected);
    controller.reset_document();
    QTRY_VERIFY(!controller.has_session_work());
}
catch (const std::exception& error) { QFAIL(error.what()); }

void RunLifecycleTests::trigger_busy_diagnostic_and_cancel_wait_for_cleanup()
{
    auto draft = solution_for('1');
    auto& flow = draft.workflows.front();
    const auto input = key<InputId>("frame_no");
    flow.interface.inputs.push_back({input, "Frame", DataType::integer()});
    flow.trigger = WorkflowTrigger{TriggerMode::External, key<SchemaId>("ui.test.frames"), input};
    auto driver = std::make_shared<Driver>();
    EditorWindow window(draft, registry_for(driver));
    const DrainOnExit drain{*driver};
    window.show();
    auto& arm = control<QAction>(window, "armWorkflowTrigger");
    auto& send = control<QAction>(window, "sendExternalFrame");
    auto& controller = control<RunController>(window, "runController");
    QVERIFY(!controller.uses_camera_reception(flow.id));
    QVERIFY(arm.isVisible() && send.isVisible() && arm.isEnabled());
    arm.trigger();
    QTRY_VERIFY(send.isEnabled());
    QVERIFY(control<QAction>(window, "drainWorkflowTrigger").isEnabled());
    QVERIFY(control<QAction>(window, "cancelWorkflowTrigger").isEnabled());
    controller.send_frame(flow.id, 11);
    QTRY_VERIFY(send.isEnabled() && controller.runs().size() == 1 && driver->call(0));
    const auto run = controller.runs().front();
    QVERIFY(!control<QAction>(window, "cancelWorkflowRun").isEnabled());
    QVERIFY(!control<QAction>(window, "cancelSolutionRun").isEnabled());
    controller.send_frame(flow.id, 12);
    auto& issues = control<QListWidget>(window, "editorDiagnostics");
    const auto active = QStringLiteral("active run %1").arg(run.identity().run.value());
    QTRY_VERIFY(!issues.findItems(active, Qt::MatchContains).isEmpty());
    const auto message = issues.findItems(active, Qt::MatchContains).front()->text();
    QVERIFY(message.contains(QStringLiteral("frame_no = 12")) && message.contains(QStringLiteral("ui.test.frames / 12")));
    QCOMPARE(controller.runs().size(), 1u);
    control<QAction>(window, "cancelWorkflowTrigger").trigger();
    QTRY_COMPARE(driver->cancellations.load(), 1u);
    QVERIFY(!arm.isEnabled() && !send.isEnabled() && !take(run.inspect()).quiescent);
    controller.send_frame(flow.id, 13);
    release(*driver->call(0));
    QTRY_VERIFY(arm.isEnabled() && controller.can_start());
    QCOMPARE(controller.runs().size(), 1u);
    QCOMPARE(take(run.inspect()).status, ExecutionStatus::Cancelled);
}

void RunLifecycleTests::continuous_trigger_policy_stop()
{
    for (const bool timeout : {false, true}) {
        auto draft = timed_solution();
        auto& flow = draft.workflows.front();
        flow.run_policy.stop_on_ng = true;
        flow.run_policy.timeout_ms = timeout ? 200 : 0;
        auto driver = std::make_shared<Driver>();
        EditorWindow window(draft, registry_for(driver));
        const DrainOnExit drain{*driver};
        auto& controller = control<RunController>(window, "runController");
        auto& arm = control<QAction>(window, "armWorkflowTrigger");
        auto& status = control<QLabel>(window, "runStatus");
        controller.set_limits(0, 1);
        window.show();
        control<QDockWidget>(window, "runDock").show();
        QVERIFY(arm.isEnabled());
        arm.trigger();
        QTRY_VERIFY(controller.runs().size() == 1 && driver->call(0));
        const auto run = controller.runs().front();
        const auto call = *driver->call(0);
        if (timeout) {
            QTRY_VERIFY(status.text().contains(QStringLiteral("已到时，等待当前模块结束")));
            const auto pending = take(run.inspect());
            QVERIFY(pending.status == ExecutionStatus::Running && !pending.quiescent && pending.policy_stop);
            QCOMPARE(pending.policy_stop->reason, WorkflowStopReason::WorkflowTimeout);
        }
        auto result = succeeded(call);
        if (!timeout) result.judgement = ToolJudgement::NG;
        take(call.completion.complete(result));
        const auto terminal = await(run, RunWaitTarget::Completion);
        QVERIFY(terminal.outcome == RunWaitOutcome::Satisfied && !terminal.progress.quiescent);
        QVERIFY(terminal.progress.policy_stop && terminal.progress.end_continuous);
        QCOMPARE(terminal.progress.policy_stop->reason,
            timeout ? WorkflowStopReason::WorkflowTimeout : WorkflowStopReason::BusinessNG);
        QTRY_VERIFY(status.text().contains(timeout ? QStringLiteral("流程超时") : QStringLiteral("因 NG 停止")));
        QTRY_VERIFY(!controller.can_stop_trigger(flow.id));
        QVERIFY(!arm.isEnabled() && !driver->call(1));
        take(call.completion.mark_exited());
        QTRY_VERIFY(arm.isEnabled() && controller.can_start() && controller.runs().empty());
        const auto displayed = controller.displayed_workflow(flow.id);
        QVERIFY(displayed && displayed->identity() == run.identity());
        const auto retained = take(displayed->lookup(call.identity.invocation));
        QVERIFY(retained && retained->data().status == ExecutionStatus::Succeeded);
        QCOMPARE(retained->data().judgement, timeout ? Judgement::OK : Judgement::NG);
        QCOMPARE(driver->cancellations.load(), 0u);
        QVERIFY(!driver->call(1));
    }
}

void RunLifecycleTests::continuous_trigger_rearm()
{
    auto draft = timed_solution();
    auto& flow = draft.workflows.front();
    flow.run_policy.interval_ms = 1000;
    auto driver = std::make_shared<Driver>();
    RunController controller(registry_for(driver));
    const DrainOnExit drain{*driver};
    controller.arm_trigger(draft, {}, flow.id);
    QTRY_VERIFY(controller.runs().size() == 1 && driver->call(0));
    const auto first = controller.runs().front();
    const auto call = *driver->call(0);
    take(call.completion.complete(succeeded(call)));
    const auto done = await(first, RunWaitTarget::Completion);
    QVERIFY(done.progress.started_at && !done.progress.quiescent);
    // Keep the physical lease through the actual due time, while Qt processes
    // the timer. Even with additional execution slots there must be no queue.
    QTRY_VERIFY(std::chrono::steady_clock::now() >= *done.progress.started_at + 1000ms);
    QVERIFY(!driver->call(1) && controller.runs().size() == 1);
    take(call.completion.mark_exited());
    QTRY_VERIFY_WITH_TIMEOUT(controller.runs().size() == 2 && driver->call(1), 750);
    const auto next = controller.runs().back();
    QCOMPARE(*next.request().input(flow.trigger->frame_input)->value.as_int64(), 2);
    const auto second = *driver->call(1);
    take(second.completion.complete(succeeded(second)));
    take(second.completion.mark_exited());
    QTRY_VERIFY(controller.can_start());
    controller.stop_trigger(flow.id, TriggerStopMode::Drain);
    QTRY_VERIFY(controller.can_arm_trigger(flow));
    flow.run_policy.interval_ms = WorkflowRunPolicy::max_ms;
    for (const bool replace : {false, true}) {
        controller.arm_trigger(draft, {}, flow.id);
        const unsigned index = replace ? 3u : 2u;
        QTRY_VERIFY(driver->call(index) && controller.runs().size() == index + 1 &&
            controller.displayed_workflow(flow.id));
        const auto restarted = *controller.displayed_workflow(flow.id);
        QCOMPARE(*restarted.request().input(flow.trigger->frame_input)->value.as_int64(), 1);
        const auto pending = *driver->call(index);
        take(pending.completion.complete(succeeded(pending)));
        take(pending.completion.mark_exited());
        QTRY_VERIFY(controller.can_start() && controller.can_stop_trigger(flow.id));
        if (replace) controller.reset_document();
        else controller.stop_trigger(flow.id, TriggerStopMode::Cancel);
        QTRY_VERIFY(controller.can_arm_trigger(flow));
    }
    QVERIFY(!controller.displayed_workflow(flow.id));
    controller.arm_trigger(draft, {}, flow.id);
    QTRY_VERIFY(driver->call(4) && controller.displayed_workflow(flow.id));
    const auto fresh = *controller.displayed_workflow(flow.id);
    QVERIFY(fresh.identity().snapshot.session != first.identity().snapshot.session);
    QCOMPARE(*fresh.request().input(flow.trigger->frame_input)->value.as_int64(), 1);
    controller.stop_trigger(flow.id, TriggerStopMode::Cancel);
    QTRY_COMPARE(driver->cancellations.load(), 1u);
    release(*driver->call(4));
    QTRY_VERIFY(controller.can_arm_trigger(flow));
    QVERIFY(!driver->call(5));

    auto closing_driver = std::make_shared<Driver>();
    EditorWindow window(draft, registry_for(closing_driver));
    const DrainOnExit close_drain{*closing_driver};
    auto& closing = control<RunController>(window, "runController");
    window.show();
    control<QAction>(window, "armWorkflowTrigger").trigger();
    QTRY_VERIFY(closing_driver->call(0) && closing.runs().size() == 1);
    // Exercise the same right-click command during a real, held invocation.
    auto& tabs = control<QTabBar>(window, "workflowSelector");
    const auto point = tabs.tabRect(0).center();
    QTest::mouseClick(&tabs, Qt::RightButton, {}, point);
    QContextMenuEvent native(QContextMenuEvent::Mouse, point, tabs.mapToGlobal(point));
    QApplication::sendEvent(&tabs, &native);
    auto* menu = qobject_cast<QMenu*>(QApplication::activePopupWidget());
    QVERIFY(menu && menu->objectName() == "workflowContextMenu");
    auto* stop = menu->findChild<QAction*>("stopWorkflowOnNgHere");
    QVERIFY(stop && stop->isEnabled() && !stop->isChecked());
    QTest::mouseClick(menu, Qt::LeftButton, {}, menu->actionGeometry(stop).center());
    auto& history = dynamic_cast<ControlScene&>(*control<QGraphicsView>(window, "workflowCanvas").scene()).undoStack();
    QVERIFY(window.draft().workflows.front().run_policy.stop_on_ng);
    history.undo();
    QVERIFY(!window.draft().workflows.front().run_policy.stop_on_ng);
    history.redo();
    QVERIFY(window.draft().workflows.front().run_policy.stop_on_ng);
    QVERIFY(!closing.runs().front().request().snapshot().solution().workflows.front().run_policy.stop_on_ng);
    const auto last = *closing_driver->call(0);
    auto result = succeeded(last);
    result.judgement = ToolJudgement::NG;
    take(last.completion.complete(result));
    take(last.completion.mark_exited());
    QTRY_VERIFY(closing.can_start() && closing.can_stop_trigger(flow.id));
    QVERIFY(!take(closing.runs().front().inspect()).policy_stop);
    history.undo();
    QVERIFY(history.isClean());
    window.close();
    QTRY_VERIFY(!window.isVisible() && !closing.has_session_work());
    QVERIFY(!closing_driver->call(1));
}

void RunLifecycleTests::continuous_trigger_publication()
{
    auto draft = timed_solution();
    auto other = solution_for('2').workflows.front();
    other.name = "Independent publisher";
    other.nodes.front().id = uuid<NodeId>('2');
    other.entries = {other.nodes.front().id};
    draft.workflows.push_back(other);
    auto& flow = draft.workflows.front();
    auto driver = std::make_shared<Driver>();
    RunController controller(registry_for(driver));
    const DrainOnExit drain{*driver};
    QString restart;
    std::optional<Diagnostic> failure;
    connect(&controller, &RunController::operation_failed, &controller, [&](const Diagnostic& issue) { failure = issue; });
    connect(&controller, &RunController::trigger_notice, &controller, [&](const QString& message) {
        if (message.contains(QStringLiteral("重新启动"))) restart = message;
    });
    controller.arm_trigger(draft, {}, flow.id);
    QTRY_VERIFY(failure || (driver->call(0) && controller.runs().size() == 1));
    QVERIFY2(!failure, failure ? failure->message.c_str() : "");
    const auto original = controller.runs().front();
    flow.nodes.front().name = "Compatible rename";
    const RunArguments manual{WorkflowTarget{other.id}, {}, {TriggerKind::Manual, key<SchemaId>("ui.test.publish")}};
    controller.start(draft, {}, manual, {});
    QTRY_VERIFY(failure || (driver->call(1) && controller.runs().size() == 2));
    QVERIFY2(!failure, failure ? failure->message.c_str() : "");
    const auto compatible = *driver->call(1);
    take(compatible.completion.complete(succeeded(compatible)));
    take(compatible.completion.mark_exited());
    QTRY_VERIFY(controller.can_submit(other));
    QVERIFY(controller.can_stop_trigger(flow.id) && restart.isEmpty());
    flow.run_policy.stop_on_ng = true;
    QVERIFY(controller.can_stop_trigger(flow.id));
    controller.start(draft, {}, manual, {});
    QTRY_VERIFY(failure || (driver->call(2) && controller.runs().size() == 3));
    QVERIFY2(!failure, failure ? failure->message.c_str() : "");
    QTRY_VERIFY(!controller.can_stop_trigger(flow.id) && !restart.isEmpty());
    QVERIFY(!original.request().snapshot().solution().workflows.front().run_policy.stop_on_ng);
    QVERIFY(controller.runs().back().request().snapshot().solution().workflows.front().run_policy.stop_on_ng);
    QVERIFY(!controller.can_arm_trigger(flow) && !driver->call(3));
    for (auto index : {0, 2}) {
        const auto pending = *driver->call(index);
        take(pending.completion.complete(succeeded(pending)));
        take(pending.completion.mark_exited());
    }
    QTRY_VERIFY(controller.can_start() && controller.can_arm_trigger(flow));
    QCOMPARE(driver->cancellations.load(), 0u);
    controller.arm_trigger(draft, {}, flow.id);
    QTRY_VERIFY(driver->call(3) && controller.runs().size() == 4 && controller.can_stop_trigger(flow.id));
    const auto restarted = controller.runs().back();
    QVERIFY(restarted.request().snapshot().solution().workflows.front().run_policy.stop_on_ng);
    QCOMPARE(*restarted.request().input(flow.trigger->frame_input)->value.as_int64(), 1);
    const auto call = *driver->call(3);
    auto ng = succeeded(call);
    ng.judgement = ToolJudgement::NG;
    take(call.completion.complete(ng));
    take(call.completion.mark_exited());
    QTRY_VERIFY(controller.can_arm_trigger(flow));
    QVERIFY(!driver->call(4));
}

void RunLifecycleTests::admits_multiple_runs_and_cancels_only_the_selected_identity()
{
    auto draft = solution_for('1');
    draft.workflows.front().admission = {2, 1, AdmissionOverflow::Reject};
    auto other = solution_for('2').workflows.front();
    other.name = "Independent flow";
    other.nodes.front().id = uuid<NodeId>('2');
    other.entries = {other.nodes.front().id};
    draft.workflows.push_back(other);
    auto driver = std::make_shared<Driver>();
    EditorWindow window(std::move(draft), registry_for(driver));
    const DrainOnExit drain{*driver};
    auto& controller = control<RunController>(window, "runController");
    window.findChild<QDockWidget*>(QStringLiteral("runDock"))->show();
    auto& panel = control<RunPanel>(window, "runPanel");
    auto& start = control<QAction>(window, "runWorkflow");
    auto& detail_cancel = control<QPushButton>(window, "cancelDetailRun");
    auto& history = control<QComboBox>(window, "runHistory");
    auto& status = control<QLabel>(window, "runStatus");
    controller.set_limits(0, 4);
    window.show();
    start.trigger();
    QTRY_VERIFY(controller.runs().size() == 1 && driver->call(0) && start.isEnabled());
    const auto first = controller.runs().front();
    start.trigger();
    QTRY_VERIFY(controller.runs().size() == 2 && driver->call(1) && start.isEnabled());
    const auto second = controller.runs().back();
    start.trigger();
    QTRY_VERIFY(controller.runs().size() == 3 && start.isEnabled());
    const auto queued = controller.runs().back();
    QVERIFY(queued.admission() == RunAdmission::Queued && !driver->call(2));
    QTRY_COMPARE(status.text(), QStringLiteral("执行状态　排队中"));
    std::optional<Diagnostic> refusal;
    connect(&controller, &RunController::operation_failed, &window, [&](const Diagnostic& issue) { refusal = issue; });
    start.trigger();
    QTRY_VERIFY(refusal && refusal->code == ErrorCode::RunQueueFull);
    QCOMPARE(controller.runs().size(), 3u);

    auto* view = window.findChild<QGraphicsView*>(QStringLiteral("workflowCanvas"));
    auto* scene = qobject_cast<ControlScene*>(view->scene());
    QVERIFY(scene && scene->select_workflow(other.id) && start.isEnabled());
    start.trigger();
    QTRY_VERIFY(controller.runs().size() == 4 && driver->call(2));
    const auto independent = controller.runs().back();
    QVERIFY(independent.identity().workflow == other.id && !start.isEnabled());
    const auto other_call = *driver->call(2);
    take(other_call.completion.complete(succeeded(other_call)));
    take(other_call.completion.mark_exited());
    QTRY_VERIFY(controller.runs().size() == 3 && start.isEnabled());
    QVERIFY(take(independent.inspect()).status == ExecutionStatus::Succeeded);
    QVERIFY(take(first.inspect()).status == ExecutionStatus::Running && take(second.inspect()).status == ExecutionStatus::Running);

    // History limit zero still displays every pending/running/cleaning handle.
    history.setCurrentIndex(3);
    QVERIFY(panel.selected_run() && panel.selected_run()->identity() == first.identity() && detail_cancel.isEnabled());
    detail_cancel.click();
    QTRY_VERIFY(take(first.inspect()).status == ExecutionStatus::Cancelled);
    QVERIFY(!take(first.inspect()).quiescent && take(second.inspect()).status == ExecutionStatus::Running);
    QVERIFY(take(queued.inspect()).status == ExecutionStatus::Pending && !driver->call(3));
    release(*driver->call(0));
    QTRY_VERIFY(driver->call(3) && controller.runs().size() == 2);
    QVERIFY(driver->call(3)->identity.invocation.workflow_run == queued.identity().run);
    QVERIFY(!detail_cancel.isEnabled() && panel.selected_run()->identity() == first.identity());
    for (const auto index : {1u, 3u}) {
        const auto call = *driver->call(index);
        take(call.completion.complete(succeeded(call)));
        take(call.completion.mark_exited());
    }
    QTRY_VERIFY(controller.can_start() && controller.runs().empty());
    QVERIFY(take(second.inspect()).status == ExecutionStatus::Succeeded && take(queued.inspect()).status == ExecutionStatus::Succeeded);
    QCOMPARE(driver->cancellations.load(), 1u);
}

void RunLifecycleTests::local_cancel_uses_explicit_active_round()
{
    auto draft = solution_for('1');
    draft.workflows.front().admission = {2, 0, AdmissionOverflow::Reject};
    auto driver = std::make_shared<Driver>();
    EditorWindow window(std::move(draft), registry_for(driver));
    const DrainOnExit drain{*driver};
    window.show();
    auto& controller = control<RunController>(window, "runController");
    auto& start = control<QAction>(window, "runWorkflow");
    auto& cancel = control<QAction>(window, "cancelWorkflowRun");
    auto* local_button = control<QToolBar>(window, "workflowRunBar").widgetForAction(&cancel);
    QVERIFY(local_button);
    start.trigger();
    QTRY_VERIFY(driver->call(0) && start.isEnabled() && controller.runs().size() == 1);
    const auto first = controller.runs().front();
    control<QCheckBox>(window, "followLatest").setChecked(false);
    start.trigger();
    QTRY_VERIFY(driver->call(1) && controller.runs().size() == 2);
    const auto second = controller.runs().back();
    QVERIFY(!control<QAction>(window, "cancelSolutionRun").isEnabled());
    bool chose_second = false;
    QTimer::singleShot(0, &window, [&] {
        if (auto* dialog = qobject_cast<QInputDialog*>(QApplication::activeModalWidget())) {
            auto* list = dialog->findChild<QComboBox*>();
            const int row = list ? list->findText(QStringLiteral("第 %1 轮").arg(second.identity().run.value())) : -1;
            if (row < 0) { dialog->reject(); return; }
            list->setCurrentIndex(row);
            chose_second = true;
            dialog->accept();
        }
    });
    QTest::mouseClick(local_button, Qt::LeftButton);
    QVERIFY(chose_second);
    QTRY_COMPARE(take(second.inspect()).status, ExecutionStatus::Cancelled);
    QCOMPARE(take(first.inspect()).status, ExecutionStatus::Running);
    auto* history = window.findChild<ModuleHistoryPanel*>();
    QVERIFY(history && history->selected_run() && history->selected_run()->identity() == first.identity());
    QTest::mouseClick(local_button, Qt::LeftButton);
    QTRY_COMPARE(take(first.inspect()).status, ExecutionStatus::Cancelled);
    QVERIFY(!cancel.isEnabled());
}

void RunLifecycleTests::solution_cancel_waits_for_child_exit()
{
    auto draft = solution_for('1');
    draft.format_version = solution_graph_manifest_version;
    draft.graph = SolutionGraph{{draft.workflows.front().id}, {}, {}};
    auto driver = std::make_shared<Driver>();
    EditorWindow window(std::move(draft), registry_for(driver));
    const DrainOnExit drain{*driver};
    window.show();
    auto& controller = control<RunController>(window, "runController");
    auto& start = control<QAction>(window, "runSolution");
    auto& stop = control<QAction>(window, "cancelSolutionRun");
    auto& status = control<QLabel>(window, "solutionRunStatus");
    auto& toolbar = control<QToolBar>(window, "workspaceToolbar");
    auto* start_button = toolbar.widgetForAction(&start);
    auto* stop_button = toolbar.widgetForAction(&stop);
    QVERIFY(start_button && stop_button);

    control<QAction>(window, "runWorkflow").trigger();
    QTRY_VERIFY(driver->call(0) && !controller.runs().empty());
    const auto old = controller.runs().front();
    const auto completed = *driver->call(0);
    take(completed.completion.complete(succeeded(completed)));
    take(completed.completion.mark_exited());
    QTRY_VERIFY(start.isEnabled());
    control<QCheckBox>(window, "followLatest").setChecked(false);
    auto* history = window.findChild<ModuleHistoryPanel*>();
    QVERIFY(history && history->selected_run() && history->selected_run()->identity() == old.identity());

    QTest::mouseClick(start_button, Qt::LeftButton);
    QTRY_VERIFY(driver->call(1) && stop.isEnabled());
    QTest::mouseClick(stop_button, Qt::LeftButton);
    QCOMPARE(status.text(), QStringLiteral("方案已请求取消"));
    QVERIFY(!stop.isEnabled() && !start.isEnabled());
    QTRY_VERIFY(controller.solution_report() && controller.solution_report()->status == ExecutionStatus::Cancelled);
    QCOMPARE(controller.solution_report()->runs.size(), 1u);
    const auto child = controller.solution_report()->runs.front();
    QVERIFY(child.identity() != old.identity() && !take(child.inspect()).quiescent);
    QVERIFY(status.text().contains(QStringLiteral("已取消")) && status.text().contains(QStringLiteral("正在清理")));
    QVERIFY(!start.isEnabled() && !control<QAction>(window, "cancelWorkflowRun").isEnabled());
    release(*driver->call(1));
    QTRY_VERIFY(start.isEnabled() && take(child.inspect()).quiescent);
    QVERIFY(!status.text().contains(QStringLiteral("正在清理")) && status.text().contains(QStringLiteral("已取消")));
    QVERIFY(history->selected_run() && history->selected_run()->identity() == old.identity());
}

void RunLifecycleTests::workspace_cancel_shortcut_keeps_its_flow_data()
{
    QTest::addColumn<bool>("details_visible");
    QTest::addColumn<bool>("details_focused");
    QTest::newRow("details closed") << false << false;
    QTest::newRow("details open") << true << false;
    QTest::newRow("floating details focused") << true << true;
}

void RunLifecycleTests::workspace_cancel_shortcut_keeps_its_flow()
{
    QFETCH(bool, details_visible);
    QFETCH(bool, details_focused);
    auto draft = solution_for('1');
    draft.workflows.front().name = "Flow A";
    auto other = solution_for('2').workflows.front();
    other.name = "Flow B";
    other.nodes.front().id = uuid<NodeId>('2');
    other.entries = {other.nodes.front().id};
    draft.workflows.push_back(std::move(other));
    auto driver = std::make_shared<Driver>();
    EditorWindow window(std::move(draft), registry_for(driver));
    const DrainOnExit drain{*driver};
    window.show();
    auto& controller = control<RunController>(window, "runController");
    auto& selector = control<QTabBar>(window, "workflowSelector");
    auto& start = control<QAction>(window, "runWorkflow");
    auto& cancel = control<QAction>(window, "cancelRun");
    auto& dock = control<QDockWidget>(window, "runDock");
    auto& panel = control<RunPanel>(window, "runPanel");
    auto& detail_cancel = control<QPushButton>(window, "cancelDetailRun");
    start.trigger();
    QTRY_VERIFY(controller.runs().size() == 1 && driver->call(0));
    const auto a = controller.runs().front();
    selector.setCurrentIndex(1);
    QTRY_VERIFY(start.isEnabled());
    start.trigger();
    QTRY_VERIFY(controller.runs().size() == 2 && driver->call(1));
    const auto b = controller.runs().back();
    selector.setCurrentIndex(0);
    const auto target = QStringLiteral("取消“Flow A”第 %1 轮").arg(a.identity().run.value());
    QTRY_COMPARE(cancel.text(), target);
    QVERIFY(control<QLabel>(window, "workspaceStats").text().contains(QStringLiteral("第 %1 轮").arg(a.identity().run.value())));
    dock.show();
    control<QComboBox>(window, "runHistory").setCurrentIndex(1);
    QTRY_VERIFY(panel.selected_run() && panel.selected_run()->identity() == b.identity());
    QVERIFY(control<QLabel>(window, "runIdentity").text().contains(QStringLiteral("Flow B")));
    QCOMPARE(cancel.text(), target);
    dock.hide();
    QCOMPARE(cancel.text(), target);
    dock.setVisible(details_visible);
    QCOMPARE(cancel.text(), target);
    QVERIFY(cancel.isEnabled());

    QWidget* key_target = details_focused ? static_cast<QWidget*>(&detail_cancel) : static_cast<QWidget*>(&selector);
    key_target->window()->activateWindow();
    key_target->setFocus();
    QTRY_VERIFY(key_target->hasFocus());
    QTest::keyClick(key_target, Qt::Key_F5, Qt::ShiftModifier);
    QTRY_COMPARE(take(a.inspect()).status, ExecutionStatus::Cancelled);
    QCOMPARE(take(b.inspect()).status, ExecutionStatus::Running);
    QTRY_VERIFY(!cancel.isEnabled());

    dock.show();
    QTRY_VERIFY(detail_cancel.isEnabled() && panel.selected_run() && panel.selected_run()->identity() == b.identity());
    QTest::mouseClick(&detail_cancel, Qt::LeftButton);
    QTRY_COMPARE(take(b.inspect()).status, ExecutionStatus::Cancelled);
    QTRY_VERIFY(!detail_cancel.isEnabled());
    release(*driver->call(0));
    release(*driver->call(1));
    QTRY_VERIFY(controller.can_start());
    QCOMPARE(driver->cancellations.load(), 2u);
}

void RunLifecycleTests::cancel_with_slow_panel_and_resume_after_hiding()
{
    auto driver = std::make_shared<Driver>();
    EditorWindow window(solution_for('1'), registry_for(driver));
    const DrainOnExit drain{*driver};
    auto& controller = control<RunController>(window, "runController");
    window.findChild<QDockWidget*>(QStringLiteral("runDock"))->show();
    auto& panel = control<RunPanel>(window, "runPanel");
    auto& dock = control<QDockWidget>(window, "runDock");
    auto& start = control<QAction>(window, "runWorkflow");
    auto& cancel = control<QAction>(window, "cancelRun");
    auto& status = control<QLabel>(window, "runStatus");
    auto& completion = control<QLabel>(window, "runCompletion");
    auto& cleanup = control<QLabel>(window, "runCleanup");
    auto& notifications = control<QLabel>(window, "runNotifications");
    controller.set_limits(2, 1);
    window.show();
    QVERIFY(start.isEnabled());
    start.trigger();
    QTRY_VERIFY(controller.runs().size() == 1 && cancel.isEnabled() && driver->call(0));
    const auto run = controller.runs().front();
    const auto call = *driver->call(0);
    QVERIFY(dock.isVisible());
    cancel.trigger();

    // The GUI event loop stays idle while the engine publishes both the
    // cancelled result and the run's terminal notice into one queue slot.
    const auto terminal = await(run, RunWaitTarget::Completion);
    QVERIFY(terminal.outcome == RunWaitOutcome::Satisfied);
    QVERIFY(terminal.progress.status == ExecutionStatus::Cancelled && !terminal.progress.quiescent);
    QTRY_VERIFY(driver->cancellations.load() == 1);
    QTRY_COMPARE(status.text(), QStringLiteral("执行状态　已取消"));
    QTRY_VERIFY(controller.dropped() > 0);
    QCOMPARE(notifications.text(), QStringLiteral("未送达通知 %1").arg(controller.dropped()));
    QCOMPARE(completion.text(), QStringLiteral("逻辑已结束"));
    QCOMPARE(cleanup.text(), QStringLiteral("清理状态　进行中"));
    QVERIFY(!start.isEnabled());

    QVERIFY(dock.close());
    QVERIFY(dock.isHidden());
    release(call);
    const auto finished = await(run, RunWaitTarget::Quiescence);
    QVERIFY(finished.outcome == RunWaitOutcome::Satisfied && finished.progress.quiescent);
    QTRY_VERIFY(start.isEnabled());
    QCOMPARE(cleanup.text(), QStringLiteral("清理状态　进行中"));
    dock.show();
    QTRY_COMPARE(cleanup.text(), QStringLiteral("清理状态　已完成"));
    QVERIFY(panel.selected_run() && panel.selected_run()->identity() == run.identity());
    const auto retained = take(run.lookup(call.identity.invocation));
    QVERIFY(retained && retained->data().status == ExecutionStatus::Cancelled);

    start.trigger();
    QTRY_VERIFY(controller.runs().size() == 2 && driver->call(1));
    const auto hidden_run = controller.runs().back();
    const auto hidden_call = *driver->call(1);
    QVERIFY(dock.close() && dock.isHidden());
    take(hidden_call.completion.complete(succeeded(hidden_call)));
    take(hidden_call.completion.mark_exited());
    const auto hidden_finished = await(hidden_run, RunWaitTarget::Quiescence);
    QVERIFY(hidden_finished.outcome == RunWaitOutcome::Satisfied && hidden_finished.progress.status == ExecutionStatus::Succeeded);
    QTRY_VERIFY(start.isEnabled());
    dock.show();
    QTRY_COMPARE(status.text(), QStringLiteral("执行状态　成功"));
    QVERIFY(panel.selected_run() && panel.selected_run()->identity() == hidden_run.identity());
    QVERIFY(control<QLabel>(window, "runJudgement").text() == QStringLiteral("模块判定　OK"));
}

void RunLifecycleTests::replace_and_close_with_pending_physical_exit()
{
    QTemporaryDir scratch;
    QVERIFY(scratch.isValid());
    const auto replacement = solution_for('2');
    const fs::path directory(scratch.path().toStdWString());
    take(write_new_solution(directory, replacement));
    auto driver = std::make_shared<Driver>();
    auto original = solution_for('1');
    original.workflows.front().admission.max_in_flight = 2;
    EditorWindow window(std::move(original), registry_for(driver));
    const DrainOnExit drain{*driver};
    auto& controller = control<RunController>(window, "runController");
    window.findChild<QDockWidget*>(QStringLiteral("runDock"))->show();
    auto& panel = control<RunPanel>(window, "runPanel");
    auto& start = control<QAction>(window, "runWorkflow");
    auto& identity = control<QLabel>(window, "runIdentity");
    window.show();
    start.trigger();
    QTRY_VERIFY(controller.runs().size() == 1 && driver->call(0));
    const auto first = controller.runs().front();
    const auto old_call = *driver->call(0);
    start.trigger();
    QTRY_VERIFY(controller.runs().size() == 2 && driver->call(1));
    const auto sibling = controller.runs().back();
    const auto sibling_call = *driver->call(1);

    window.open_document(directory);
    QTRY_VERIFY(!window.file_busy() && window.draft().id == replacement.id);
    take(old_call.completion.complete(succeeded(old_call)));
    const auto before_exit = await(first, RunWaitTarget::Completion);
    QVERIFY(before_exit.outcome == RunWaitOutcome::Satisfied);
    QVERIFY(before_exit.progress.status == ExecutionStatus::Succeeded && !before_exit.progress.quiescent);
    QCoreApplication::processEvents();
    QVERIFY(!start.isEnabled() && controller.has_session_work());
    QVERIFY(!panel.selected_run() && identity.text().isEmpty());

    take(old_call.completion.mark_exited());
    QVERIFY(await(first, RunWaitTarget::Quiescence).progress.quiescent);
    take(sibling_call.completion.complete(succeeded(sibling_call)));
    QVERIFY(await(sibling, RunWaitTarget::Completion).progress.status == ExecutionStatus::Succeeded);
    QCoreApplication::processEvents();
    QVERIFY(!start.isEnabled() && !panel.selected_run());
    take(sibling_call.completion.mark_exited());
    QTRY_VERIFY(start.isEnabled());
    QVERIFY(take(sibling.inspect()).quiescent);
    QVERIFY(!panel.selected_run());
    start.trigger();
    QTRY_VERIFY(controller.runs().size() == 1 && driver->call(2));
    const auto second = controller.runs().front();
    const auto new_call = *driver->call(2);
    QVERIFY(second.identity().snapshot.session != first.identity().snapshot.session);
    QVERIFY(panel.selected_run() && panel.selected_run()->identity() == second.identity());
    QVERIFY(identity.text().contains(QString::fromStdString(second.identity().snapshot.session.to_string())));
    QVERIFY(!identity.text().contains(QString::fromStdString(first.identity().snapshot.session.to_string())));

    QVERIFY(!window.close());
    take(new_call.completion.complete(succeeded(new_call)));
    const auto closing = await(second, RunWaitTarget::Completion);
    QVERIFY(closing.outcome == RunWaitOutcome::Satisfied);
    QVERIFY(closing.progress.status == ExecutionStatus::Succeeded && !closing.progress.quiescent);
    QCoreApplication::processEvents();
    QVERIFY(window.isVisible() && controller.has_session_work());
    take(new_call.completion.mark_exited());
    QTRY_VERIFY(!window.isVisible() && !controller.has_session_work());
    QVERIFY(take(second.inspect()).quiescent);
    QCOMPARE(driver->cancellations.load(), 0U);
}

void RunLifecycleTests::edits_preserve_running_capture_and_displayed_image()
{
    QTemporaryDir scratch;
    QVERIFY(scratch.isValid());
    const auto first_path = scratch.filePath(QStringLiteral("first.bin"));
    QVERIFY(write_byte(first_path, 17));
    QVERIFY(write_byte(scratch.filePath(QStringLiteral("second.bin")), 31));

    auto solution = solution_for('1');
    const auto gate = uuid<NodeId>('1');
    const auto successor = uuid<NodeId>('2');
    const auto resource = uuid<ResourceId>('1');
    const auto setting = key<ParameterId>("setting");
    auto& flow = solution.workflows.front();
    flow.nodes.push_back({successor, "Resource-backed image", ToolConfiguration{image_tool_type(), 1},
        {{setting, {ConfigValue::integer(7)}}}, {{key<SchemaId>("payload"), {resource, ResourceKind::Binary, 1}}}});
    flow.control_links.push_back({uuid<ControlLinkId>('1'), gate, {}, successor});
    solution.resources = {{resource, "Snapshot-locked byte", ResourceKind::Binary, locked_resource("first.bin", 17, 1)}};
    solution.coordinates = {{frame(), CoordinateKind::Image, MeasurementUnit::Pixel,
        {0, 0}, {1, 0}, {0, -1}, Handedness::LeftHanded}};
    const fs::path directory(scratch.path().toStdWString());
    take(write_new_solution(directory, solution));

    auto driver = std::make_shared<Driver>();
    EditorWindow window(solution_for('2'), registry_for(driver));
    const DrainOnExit drain{*driver};
    auto& controller = control<RunController>(window, "runController");
    window.findChild<QDockWidget*>(QStringLiteral("runDock"))->show();
    auto& panel = control<RunPanel>(window, "runPanel");
    auto& dock = control<QDockWidget>(window, "runDock");
    auto& start = control<QAction>(window, "runWorkflow");
    auto& nodes = control<QTreeWidget>(window, "runNodes");
    auto& open_image = control<QPushButton>(window, "showRunImage");
    auto& images = control<ImagePanel>(window, "imagePanel");
    auto& provenance = control<QLabel>(images, "imageProvenance");
    controller.set_limits(1, controller.observation_capacity());
    window.show();
    window.open_document(directory);
    QTRY_VERIFY(!window.file_busy() && window.draft().id == solution.id && start.isEnabled());

    start.trigger();
    QTRY_VERIFY(controller.runs().size() == 1 && driver->call(0));
    const auto first = controller.runs().front().identity();
    auto* canvas = window.findChild<QGraphicsView*>(QStringLiteral("workflowCanvas"));
    QVERIFY(canvas);
    auto* scene = qobject_cast<ControlScene*>(canvas->scene());
    QVERIFY(scene);
    QVERIFY(scene->edit_draft(QStringLiteral("Change setting and resource during run"), [](Solution& draft) -> Result<std::monostate> {
        draft.resources.front().location = locked_resource("second.bin", 31, 2);
        auto& edited = draft.workflows.front().nodes.back();
        edited.resources.front().resource.revision = 2;
        edited.bindings.front().sources.front() = ConfigValue::integer(11);
        return std::monostate{};
    }));
    QVERIFY(write_byte(first_path, 99));
    QVERIFY(!start.isEnabled());
    {
        const auto run = controller.runs().front();
        const auto call = *driver->call(0);
        take(call.completion.complete(succeeded(call)));
        take(call.completion.mark_exited());
        const auto finished = await(run, RunWaitTarget::Quiescence);
        QVERIFY(finished.outcome == RunWaitOutcome::Satisfied);
        QCOMPARE(finished.progress.status, ExecutionStatus::Succeeded);
        const auto trace = std::ranges::find(finished.progress.nodes, successor, &RunNodeProgress::node);
        QVERIFY(trace != finished.progress.nodes.end() && trace->resources.size() == 1);
        QVERIFY(trace->resources.front().reference.revision == 1);
    }
    QTRY_VERIFY(start.isEnabled() && nodes.topLevelItemCount() == 2);
    nodes.setCurrentItem(nodes.topLevelItem(1));
    QVERIFY(panel.selected_invocation() && panel.selected_invocation()->node == successor);
    QVERIFY(open_image.isEnabled());
    open_image.click();
    const std::array first_pixels{std::byte{7}, std::byte{17}, std::byte{17}, std::byte{7}};
    QVERIFY(images.frame() && std::ranges::equal(images.frame()->copy_pixels(), first_pixels));
    const auto first_label = provenance.text();
    QVERIFY(!first_label.isEmpty());

    start.trigger();
    QTRY_VERIFY(controller.runs().size() == 2 && driver->call(1));
    const auto second = controller.runs().back();
    QVERIFY(second.identity().snapshot.session == first.snapshot.session);
    QVERIFY(second.identity().snapshot.snapshot > first.snapshot.snapshot);
    QVERIFY(dock.close() && dock.isHidden());
    const auto call = *driver->call(1);
    take(call.completion.complete(succeeded(call)));
    take(call.completion.mark_exited());
    const auto finished = await(second, RunWaitTarget::Quiescence);
    QVERIFY(finished.outcome == RunWaitOutcome::Satisfied);
    QCOMPARE(finished.progress.status, ExecutionStatus::Succeeded);
    const auto trace = std::ranges::find(finished.progress.nodes, successor, &RunNodeProgress::node);
    QVERIFY(trace != finished.progress.nodes.end() && trace->resources.size() == 1);
    QVERIFY(trace->resources.front().reference.revision == 2);
    QTRY_VERIFY(start.isEnabled() && controller.runs().size() == 1);
    QVERIFY(controller.runs().front().identity() == second.identity());

    dock.show();
    QTRY_VERIFY(panel.selected_run() && panel.selected_run()->identity() == second.identity());
    QVERIFY(images.frame() && std::ranges::equal(images.frame()->copy_pixels(), first_pixels));
    QCOMPARE(provenance.text(), first_label);
    auto& view = control<ImageView>(images, "imageView");
    const auto pixel = view.pixel_at(view.mapFromScene(QPointF{1, 0}));
    QVERIFY(pixel && pixel->samples[0] == 17);

    nodes.setCurrentItem(nodes.topLevelItem(1));
    QVERIFY(open_image.isEnabled());
    QVERIFY(control<QLabel>(window, "runCallFinding").text().contains(QStringLiteral("有效输出 1 项")));
    open_image.click();
    const std::array second_pixels{std::byte{11}, std::byte{31}, std::byte{31}, std::byte{11}};
    QVERIFY(images.frame() && std::ranges::equal(images.frame()->copy_pixels(), second_pixels));
    QVERIFY(provenance.text() != first_label);
}

void RunLifecycleTests::invalid_output_diagnostic()
{
    auto driver = std::make_shared<Driver>();
    auto draft = solution_for('1');
    const auto node = draft.workflows.front().nodes.front().id;
    EditorWindow window(std::move(draft), registry_for(driver));
    const DrainOnExit drain{*driver};
    window.show();
    auto& canvas = control<QGraphicsView>(window, "workflowCanvas");
    QVERIFY(dynamic_cast<ControlScene&>(*canvas.scene()).reveal_node(node));
    control<QAction>(window, "runWorkflow").trigger();
    QTRY_VERIFY(driver->call(0));
    const auto call = *driver->call(0);
    const auto output = key<OutputId>("measurement");
    auto& rows = control<QTreeWidget>(window, "moduleHistoryTable");
    QTRY_COMPARE(rows.topLevelItemCount(), 1);
    control<QAction>(window, "clearResultRecords").trigger();
    QCOMPARE(rows.topLevelItemCount(), 0);
    Diagnostic failure{ErrorCode::InvalidValue, Severity::Error, {}, "Rejected fixture measurement."};
    failure.location.node = node;
    failure.location.output = output;
    take(call.completion.complete({call.identity, ToolCompletionStatus::Failed, ToolJudgement::NotEvaluated,
        {{output, InvalidOutput{failure}}}, {failure}}));
    take(call.completion.mark_exited());
    auto& tabs = control<QTabBar>(window, "workspaceOutputTabs");
    QCOMPARE(tabs.tabText(1), QStringLiteral("模块结果"));
    tabs.setCurrentIndex(1);
    auto& outputs = control<QTreeWidget>(window, "moduleOutputTree");
    QTRY_VERIFY(outputs.topLevelItemCount() == 1 && outputs.topLevelItem(0)->text(1).contains(QStringLiteral("无效")));
    QCOMPARE(rows.topLevelItemCount(), 1);
    auto* row = outputs.topLevelItem(0);
    QCOMPARE(row->data(0, Qt::UserRole).toString(), QStringLiteral("measurement"));
    QVERIFY(row->text(1).contains(QString::fromStdString(failure.message)));
    outputs.setCurrentItem(row);
    QTest::keyClick(&outputs, Qt::Key_Return);
    auto* details = window.findChild<QMessageBox*>();
    QTRY_VERIFY(details && details->isVisible());
    QVERIFY(details->text().contains(QStringLiteral("measurement")) && details->text().contains(QString::fromStdString(failure.message)));
    QVERIFY(details->close());
    QCOMPARE(outputs.currentItem(), row);
    control<QToolButton>(window, "openRunDetails").click();
    auto& locate = control<QPushButton>(window, "locateRunIssue0");
    QTRY_VERIFY(locate.isVisible());
    locate.click();
    auto& raw = control<QPlainTextEdit>(window, "runDetails");
    QVERIFY(!raw.isVisible());
    QVERIFY(control<QLabel>(window, "runCallSubject").text().contains("调用 1"));
    QVERIFY(control<QLabel>(window, "runCallFinding").text().contains(QString::fromStdString(failure.message)));
    control<QPushButton>(window, "toggleRunDetails").click();
    QVERIFY(raw.isVisible() && raw.toPlainText().contains(QString::fromStdString(failure.message)));
    auto& scene = dynamic_cast<ControlScene&>(*canvas.scene());
    QVERIFY(scene.edit_draft("更新模块名称", [](Solution& edited) -> Result<std::monostate> {
        edited.workflows.front().nodes.front().name = "Changed";
        return std::monostate{};
    }));
    control<QPushButton>(window, "reviewRunCall").click();
    auto* history = window.findChild<ModuleHistoryPanel*>();
    QVERIFY(history && !history->following_latest());
    QCOMPARE(history->selected_invocation(), control<RunPanel>(window, "runPanel").selected_invocation());
    QVERIFY(!control<QDialog>(window, "propertiesDialog").isVisible());
}

void RunLifecycleTests::late_completion_after_window_destruction()
{
    auto driver = std::make_shared<Driver>();
    auto window = std::make_unique<EditorWindow>(solution_for('1'), registry_for(driver));
    const DrainOnExit drain{*driver};
    auto& controller = control<RunController>(*window, "runController");
    const QPointer<RunPanel> panel(&control<RunPanel>(*window, "runPanel"));
    window->show();
    control<QAction>(*window, "runWorkflow").trigger();
    QTRY_VERIFY(controller.runs().size() == 1 && driver->call(0));
    const auto run = controller.runs().front();
    const auto call = *driver->call(0);
    window.reset();
    QVERIFY(panel.isNull());
    take(call.completion.complete(succeeded(call)));
    take(call.completion.mark_exited());
    const auto finished = await(run, RunWaitTarget::Quiescence);
    QVERIFY(finished.outcome == RunWaitOutcome::Satisfied && finished.progress.quiescent);
    QCOMPARE(finished.progress.status, ExecutionStatus::Succeeded);
    const auto retained = take(run.lookup(call.identity.invocation));
    QVERIFY(retained && retained->data().status == ExecutionStatus::Succeeded);
    QCoreApplication::processEvents();
}

} // namespace
} // namespace visionpro::ui

QTEST_MAIN(visionpro::ui::RunLifecycleTests)
#include "run_lifecycle_tests.moc"
