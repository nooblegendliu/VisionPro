#include "control_scene.hpp"
#include "condition_detection.hpp"
#include "editor_window.hpp"
#include "integer_branch.hpp"
#include "formatting.hpp"
#include "formatting_text.hpp"
#include "run_image.hpp"
#include "module_history_panel.hpp"
#include "run_controller.hpp"
#include "run_panel.hpp"
#include "tool_catalog.hpp"

#include <visionpro/core/id_factory.hpp>
#include <visionpro/core/schema_id_factory.hpp>
#include <visionpro/infrastructure/camera.hpp>
#include <visionpro/infrastructure/communication.hpp>

#include <QAction>
#include <QDockWidget>
#include <QApplication>
#include <QComboBox>
#include <QClipboard>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFile>
#include <QGraphicsView>
#include <QInputDialog>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QMimeData>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QProcess>
#include <QSpinBox>
#include <QStatusBar>
#include <QTabBar>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>
#include <QToolBar>
#include <QTreeWidget>
#include <QUndoStack>

#include <algorithm>
#include <stdexcept>

namespace visionpro::ui {
namespace {
using namespace core;
using namespace workflow;

template<class T> T take(Result<T> result)
{
    if (const auto* failure = std::get_if<Diagnostic>(&result)) { throw std::runtime_error(failure->message); }
    return std::get<T>(std::move(result));
}

template<SchemaIdentity Id> Id key(std::string_view name) { return take(SchemaIdFactory::parse<Id>(name)); }

template<UuidIdentity Id> Id id(char suffix = '1')
{
    std::string text = "5fba0000-0000-4000-8000-000000000001";
    text.back() = suffix;
    return take(IdFactory::parse<Id>(text));
}

ControlScene& scene(EditorWindow& window)
{
    return *qobject_cast<ControlScene*>(window.findChild<QGraphicsView*>(QStringLiteral("workflowCanvas"))->scene());
}

QAction& action(EditorWindow& window, const char* name) { return *window.findChild<QAction*>(QString::fromLatin1(name)); }

template<class Fill> bool submit_dialog(QAction& entry, const Fill& fill, QWidget* button = nullptr)
{
    bool accepted = false;
    QTimer interaction;
    interaction.setSingleShot(true);
    QObject::connect(&interaction, &QTimer::timeout, [&] {
        auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
        if (!dialog) { return; }
        auto* buttons = dialog->findChild<QDialogButtonBox*>();
        if (buttons && fill(*dialog, *buttons->button(QDialogButtonBox::Ok))) {
            buttons->button(QDialogButtonBox::Ok)->click();
            accepted = dialog->result() == QDialog::Accepted;
        }
        if (!accepted) { dialog->reject(); }
    });
    interaction.start(0);
    if (button) { QTest::mouseClick(button, Qt::LeftButton); }
    else { entry.trigger(); }
    return accepted;
}

std::int64_t integer_output(const RunHandle& run, const NodeId& node, const OutputId& port)
{
    const auto progress = take(run.inspect());
    const auto invocation = std::ranges::find(progress.nodes, node, &RunNodeProgress::node);
    const auto result = take(run.lookup(invocation->invocation.value())).value();
    return *std::get<DataValue>(result.output(port)->content).as_int64();
}

class Counter final : public ToolInstance {
public:
    explicit Counter(const ToolExecutionConfiguration& configuration) : ToolInstance(configuration) {}
private:
    Result<InvocationStart> begin(std::shared_ptr<const InvocationContext> context, InvocationCompletion) override
    {
        const auto& invocation = context->data();
        const auto state = take(invocation.state->read());
        auto total = DataValue::integer(*state.as_int64() + *invocation.inputs.front().value.as_int64());
        auto written = invocation.state->write(total);
        if (auto* error = std::get_if<Diagnostic>(&written)) { return std::move(*error); }
        return InvocationStart{ToolCompletion{invocation.identity, ToolCompletionStatus::Succeeded, ToolJudgement::OK,
            {{key<OutputId>("total"), std::move(total)}}, {}}};
    }
};

class CounterFactory final : public ToolInstanceFactory {
    Result<std::shared_ptr<ToolInstance>> create(const ToolExecutionConfiguration& configuration) override
    { return std::shared_ptr<ToolInstance>{std::make_shared<Counter>(configuration)}; }
};

ToolRegistry counter_registry()
{
    const auto integer = DataType::integer();
    InputDescriptor delta{key<InputId>("delta"), "Delta", integer};
    delta.constraints.integer_range = IntegerRange{0, 100};
    delta.binding.allowed_sources = {BindingSourceKind::Constant, BindingSourceKind::PublicInput};
    ToolDescriptor descriptor{key<ToolTypeId>("test.editor.counter"), "Counter", 1,
        {key<SchemaId>("test.editor.counter.schema"), 1}, {}, {delta},
        {{key<OutputId>("total"), "Total", integer}}};
    descriptor.execution.effects = ToolEffects::State;
    descriptor.state = NodeStateDefinition{integer, ConfigValue::integer(0), StateScope::SolutionSession,
        StateResetPolicy::DomainStart, StateCompatibilityPolicy::PreserveCompatible, StateMutationTiming::OnResultAccepted,
        StateConcurrencyPolicy::Serialized};
    const ToolRegistration registration{descriptor, {descriptor.schema.id, 1, 1, {}}, std::make_shared<CounterFactory>()};
    return take(ToolRegistry::create(std::span{&registration, 1}));
}

Solution counter_fixture()
{
    const auto delta = key<InputId>("delta");
    const auto flow_id = id<WorkflowId>();
    const auto first = id<NodeId>('1');
    const auto second = id<NodeId>('2');
    const ToolConfiguration counter{key<ToolTypeId>("test.editor.counter"), 1};
    const InputDescriptor public_delta{delta, "Delta", DataType::integer(), false, ConfigValue::integer(2)};
    Workflow flow{flow_id, "Counters", {key<SchemaId>("test.editor.flow"), 1, {public_delta}},
        {{first, "First counter", counter, {{delta, {ScopedInputReference{flow_id, {}, delta, {}}}}}},
            {second, "Second counter", counter, {{delta, {ConfigValue::integer(1)}}}}},
        {{id<ControlLinkId>(), first, {}, second}}, {}, {first}};
    return {id<SolutionId>(), "Counter draft", infrastructure::solution_format_version, 1, {std::move(flow)}};
}

class EditorRunTests final : public QObject {
    Q_OBJECT

private slots:
    void runs_linked_solution_and_shows_delivery();
    void overview_links_only_its_own_children();
    void publishes_draft_and_isolates_debug();
    void debugs_dynamic_condition_inputs();
    void replays_integer_branch_choices_by_run();
    void replays_formatting_text_and_previews_current_rules();
    void debugs_formatting_optional_list_and_measurement();
    void runs_unsaved_absolute_resources();
    void selects_each_iteration_of_the_same_node();
    void runs_and_debugs_selected_group_with_public_inputs();
    void replays_saved_trigger_in_editor_and_cli();
    void arming_preserves_session_state();
    void browses_resource_definitions_and_edits_an_endpoint();
};

void EditorRunTests::browses_resource_definitions_and_edits_an_endpoint()
{
    auto draft = counter_fixture();
    const auto plc = id<ResourceId>('2');
    draft.resources = {
        {id<ResourceId>(), "Inspection camera", ResourceKind::Device,
            DeviceResource{key<SchemaId>("visionpro.camera.simulated"), take(infrastructure::camera_device_config("SIM-001"))}},
        {plc, "Fixture PLC", ResourceKind::Device, DeviceResource{key<SchemaId>("visionpro.modbus.tcp"),
            take(infrastructure::communication_config("127.0.0.1", 502, 1))}}};
    draft.variables = {{id<VariableId>(), "Batch size", DataType::integer(), ConfigValue::integer(7)}};
    EditorWindow window(draft, counter_registry());
    window.show();
    auto& controller = *window.findChild<RunController*>();
    auto& undo = scene(window).undoStack();
    action(window, "solutionResources").trigger();
    auto* dialog = window.findChild<QDialog*>(QStringLiteral("solutionResourcesDialog"));
    QVERIFY(dialog && dialog->isVisible());
    auto* tree = dialog->findChild<QTreeWidget*>(QStringLiteral("solutionResourceTree"));
    auto* edit = dialog->findChild<QPushButton*>(QStringLiteral("editResourceDefinition"));
    auto find = [&](const QString& name) {
        return tree->findItems(name, Qt::MatchExactly | Qt::MatchRecursive).value(0);
    };
    QVERIFY(dialog->findChild<QLabel*>(QStringLiteral("resourceSession"))->text().contains(QStringLiteral("尚无活动运行快照")));
    auto* variable = find(QStringLiteral("Batch size"));
    QVERIFY(variable && variable->text(1).contains(QStringLiteral("7")));
    tree->setCurrentItem(variable);
    QVERIFY(!edit->isEnabled());
    auto* camera = find(QStringLiteral("Inspection camera"));
    QVERIFY(camera && camera->text(1).contains(QStringLiteral("SIM-001")));
    tree->setCurrentItem(camera);
    QCOMPARE(camera->text(2), QStringLiteral("未查询设备"));
    QVERIFY(edit->isEnabled());
    // The device is available for an independent owner while its definition is on screen.
    QVERIFY(std::holds_alternative<std::shared_ptr<infrastructure::CameraLease>>(infrastructure::open_camera(draft.resources.front())));
    auto* endpoint = find(QStringLiteral("Fixture PLC"));
    QVERIFY(endpoint && endpoint->text(1).contains(QStringLiteral("127.0.0.1:502")));
    tree->setCurrentItem(endpoint);
    QCOMPARE(endpoint->text(2), QStringLiteral("未查询设备"));
    QVERIFY(!controller.has_session_work());
    QVERIFY(undo.isClean());
    QTimer::singleShot(0, dialog, [] {
        auto* editor = qobject_cast<QDialog*>(QApplication::activeModalWidget());
        auto* name = editor->findChild<QLineEdit*>(QStringLiteral("endpointName"));
        name->setText(QStringLiteral("Renamed PLC"));
        editor->findChild<QDialogButtonBox*>()->button(QDialogButtonBox::Ok)->click();
    });
    edit->click();
    QVERIFY(find(QStringLiteral("Renamed PLC")));
    QCOMPARE(window.draft().resources.back().id, plc);
    QCOMPARE(undo.count(), 1);
    dialog->close();
    undo.undo();
    QCOMPARE(window.draft().resources.back().name, std::string("Fixture PLC"));
    QCOMPARE(window.draft().resources.back().id, plc);
    QVERIFY(!controller.has_session_work());
}

void EditorRunTests::runs_linked_solution_and_shows_delivery()
{
    const auto registry = take(app::make_tool_registry());
    auto draft = take(infrastructure::load_solution(VISIONPRO_S63_DIRECTORY, registry)).solution();
    const auto source = draft.workflows.at(0).id, target = draft.workflows.at(1).id;
    draft.format_version = solution_graph_manifest_version;
    draft.graph = SolutionGraph{{source}, {{source, target}}, {{source, key<OutputId>("area"), target, key<InputId>("fifth")}}};
    EditorWindow window(draft, registry);
    window.show();
    auto& controller = *window.findChild<RunController*>();
    auto& start = action(window, "runSolution");
    auto* toolbar = window.findChild<QToolBar*>(QStringLiteral("workspaceToolbar"));
    QVERIFY(toolbar && toolbar->widgetForAction(&start) && toolbar->widgetForAction(&start)->isVisible());
    QVERIFY(start.isEnabled());
    QVERIFY(submit_dialog(start, [](QDialog& dialog, QPushButton&) {
        auto* mode = dialog.findChild<QComboBox*>(QStringLiteral("runInputMode.index"));
        auto* field = dialog.findChild<QLineEdit*>(QStringLiteral("runInputValue.index"));
        if (!mode || !field) { return false; }
        mode->setCurrentIndex(1);
        field->setText(QStringLiteral("0"));
        return true;
    }, toolbar->widgetForAction(&start)));
    QTRY_VERIFY(controller.solution_report().has_value());
    const auto& report = *controller.solution_report();
    QCOMPARE(report.status, ExecutionStatus::Succeeded);
    QCOMPARE(report.runs.size(), 2u);
    QCOMPARE(report.deliveries.size(), 1u);
    QCOMPARE(report.deliveries.front().source, report.runs.front().identity());
    QCOMPARE(report.deliveries.front().target, report.runs.back().identity());
    QCOMPARE(*report.runs.back().request().input(key<InputId>("fifth"))->value.as_int64(), 6);
    action(window, "viewSolutionRunReport").trigger();
    const auto* dialog = window.findChild<QDialog*>(QStringLiteral("solutionRunReportDialog"));
    QVERIFY(dialog);
    const auto text = dialog->findChild<QPlainTextEdit*>()->toPlainText();
    QVERIFY(text.contains(QStringLiteral("area = 6")) && text.contains(QStringLiteral("passed = true"))
        && text.contains(QStringLiteral("调用")) && text.contains(QStringLiteral("fifth")));

    QTRY_VERIFY(controller.can_start());
    QVERIFY(submit_dialog(start, [](QDialog& dialog, QPushButton&) {
        dialog.findChild<QComboBox*>(QStringLiteral("runInputMode.index"))->setCurrentIndex(1);
        dialog.findChild<QLineEdit*>(QStringLiteral("runInputValue.index"))->setText(QStringLiteral("2"));
        return true;
    }));
    QTRY_VERIFY(controller.solution_report().has_value());
    QCOMPARE(controller.solution_report()->status, ExecutionStatus::Failed);
    QCOMPARE(controller.solution_report()->runs.size(), 1u);
    QVERIFY(controller.solution_report()->deliveries.empty());
    QVERIFY(std::ranges::find(controller.solution_report()->skipped, target) != controller.solution_report()->skipped.end());

    QTRY_VERIFY(controller.can_start());
    auto& cancel = action(window, "cancelSolutionRun");
    const auto connection = connect(&controller, &RunController::changed, &window, [&] {
        if (controller.can_cancel_solution()) { cancel.trigger(); }
    });
    QVERIFY(submit_dialog(start, [](QDialog&, QPushButton&) { return true; }));
    disconnect(connection);
    QTRY_VERIFY(controller.solution_report().has_value());
    QCOMPARE(controller.solution_report()->status, ExecutionStatus::Cancelled);
    QVERIFY(controller.solution_report()->runs.empty() && controller.solution_report()->deliveries.empty());
    QVERIFY(!cancel.isEnabled());
}

void EditorRunTests::overview_links_only_its_own_children()
{
    const auto registry = take(app::make_tool_registry());
    const auto package = std::filesystem::path{VISIONPRO_S63_DIRECTORY}.parent_path() / "f3-solution-graph";
    const auto draft = take(infrastructure::load_solution(package, registry)).solution();
    EditorWindow window(draft, registry);
    window.show();
    auto& controller = *window.findChild<RunController*>();
    auto* history = window.findChild<ModuleHistoryPanel*>();
    auto* tree = window.findChild<QTreeWidget*>(QStringLiteral("solutionOverview"));
    auto* origin = window.findChild<QLabel*>(QStringLiteral("resultContext"));
    QVERIFY(history && tree && origin);
    const auto submit = [&](int index) {
        controller.start_solution(draft, {}, {{draft.workflows[0].id,
            {{{key<InputId>("index"), DataValue::integer(index)}}, {}}}});
    };
    submit(0);
    QTRY_VERIFY(controller.can_start() && controller.solution_report().has_value());
    const auto old_b = controller.solution_report()->runs.back();
    QVERIFY(submit_dialog(action(window, "runWorkflow"), [](QDialog&, QPushButton&) { return true; }));
    QTRY_VERIFY(controller.can_start() && controller.runs().size() == 3);
    const auto independent = controller.runs().back().identity();
    submit(1);
    QTRY_VERIFY(controller.can_start() && controller.solution_report().has_value());
    const auto& latest = *controller.solution_report();
    QCOMPARE(latest.runs.size(), 2u);
    QVERIFY(std::ranges::none_of(latest.runs, [&](const auto& run) { return run.identity() == independent; }));
    action(window, "showSolutionOverview").trigger();
    QTRY_VERIFY(tree->isVisible());
    QCOMPARE(tree->topLevelItem(1)->childCount(), 1);
    QVERIFY(tree->topLevelItem(2)->child(0)->text(0).contains("area"));
    QVERIFY(tree->topLevelItem(2)->child(0)->text(1).contains("fifth"));
    auto* round = tree->topLevelItem(3);
    QCOMPARE(round->childCount(), 2);
    tree->setCurrentItem(round->child(1));
    QTest::keyClick(tree, Qt::Key_Return);
    QTRY_VERIFY(history->selected_run() && history->selected_run()->identity() == latest.runs.back().identity());
    QVERIFY(!tree->isVisible());
    QVERIFY(origin->text().contains(QStringLiteral("方案第 %1 轮").arg(latest.sequence)));
    history->browse_run(old_b);
    QTRY_VERIFY(origin->text().contains(QStringLiteral("无可用的所属方案报告")));
    QCOMPARE(*history->selected_run()->request().input(key<InputId>("fifth"))->value.as_int64(), 6);
}

void EditorRunTests::arming_preserves_session_state()
{
    auto draft = counter_fixture();
    auto& flow = draft.workflows.front();
    flow.trigger = WorkflowTrigger{TriggerMode::External, key<SchemaId>("fixture.frames"), key<InputId>("delta")};
    EditorWindow window(draft, counter_registry());
    window.show();
    auto& controller = *window.findChild<RunController*>();
    QVERIFY(submit_dialog(action(window, "runWorkflow"), [](QDialog&, QPushButton&) { return true; }));
    QTRY_VERIFY(controller.runs().size() == 1 && controller.can_start());
    const auto previous = controller.runs().front();
    action(window, "armWorkflowTrigger").trigger();
    QTRY_VERIFY(controller.can_send_frame(flow.id));
    QCOMPARE(controller.runs().size(), 1u);
    controller.send_frame(flow.id, 5);
    QTRY_VERIFY(controller.runs().size() == 2 && controller.can_start());
    const auto triggered = controller.runs().back();
    QCOMPARE(previous.identity().snapshot.session, triggered.identity().snapshot.session);
    QCOMPARE(integer_output(triggered, flow.nodes.front().id, key<OutputId>("total")), 7);
}

void EditorRunTests::replays_saved_trigger_in_editor_and_cli()
{
    const auto registry = take(app::make_tool_registry());
    const std::filesystem::path sample{VISIONPRO_S66_DIRECTORY};
    const auto loaded = take(infrastructure::load_solution(sample, registry));
    const auto& external = loaded.solution().workflows.at(0);
    const auto& periodic = loaded.solution().workflows.at(1);
    EditorWindow window(loaded.solution(), registry);
    window.show();
    window.open_document(sample);
    QTRY_VERIFY(!window.file_busy());
    QVERIFY(scene(window).select_workflow(external.id));
    auto& controller = *window.findChild<RunController*>();
    action(window, "workflowProperties").trigger();
    auto* configure = window.findChild<QPushButton*>(QStringLiteral("editWorkflowTrigger"));
    QTRY_VERIFY((configure = window.findChild<QPushButton*>(QStringLiteral("editWorkflowTrigger"))) && configure->isVisible());
    const auto source = QStringLiteral("s66.desktop.frames");
    QTimer::singleShot(0, [&] {
        auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
        if (!dialog) { return; }
        if (auto* input = dialog->findChild<QLineEdit*>(QStringLiteral("triggerSource"))) { input->setText(source); }
        dialog->accept();
    });
    configure->click();
    QCOMPARE(QString::fromUtf8(window.draft().workflows.front().trigger->source.text()), source);
    QTemporaryDir scratch;
    QVERIFY(scratch.isValid());
    const auto saved = std::filesystem::path(scratch.path().toStdU16String()) / "saved trigger";
    window.transfer_document(saved, infrastructure::SolutionTransfer::SaveAs);
    QTRY_VERIFY(!window.file_busy());
    window.open_document(saved);
    QTRY_VERIFY(!window.file_busy());
    QCOMPARE(QString::fromUtf8(window.draft().workflows.front().trigger->source.text()), source);
    QVERIFY(scene(window).select_workflow(external.id));
    auto& arm = action(window, "armWorkflowTrigger");
    auto& send = action(window, "sendExternalFrame");
    arm.trigger();
    const auto output = key<OutputId>("value");
    QStringList cli_args{QStringLiteral("trigger"), QStringLiteral("--solution"), QString::fromStdU16String((saved / "solution.json").u16string()),
        QStringLiteral("--workflow"), QString::fromStdString(external.id.to_string())};
    std::vector<std::int64_t> results;
    for (const auto frame : {11LL, 22LL, 4000000000LL}) {
        QTRY_VERIFY(send.isEnabled());
        QTimer::singleShot(0, [frame] {
            if (auto* dialog = qobject_cast<QInputDialog*>(QApplication::activeModalWidget())) {
                dialog->setTextValue(QString::number(frame));
                dialog->accept();
            }
        });
        send.trigger();
        QTRY_VERIFY(controller.can_start() && controller.runs().size() == results.size() + 1);
        const auto run = controller.runs().back();
        QCOMPARE(run.request().trigger().kind, TriggerKind::External);
        QCOMPARE(QString::fromUtf8(run.request().trigger().source.text()), source);
        QCOMPARE(run.request().correlation()->key(), std::to_string(frame));
        const auto value = integer_output(run, external.entries.front(), output);
        QCOMPARE(value, frame);
        results.push_back(value);
        cli_args << QStringLiteral("--frame") << QString::number(frame);
    }
    action(window, "drainWorkflowTrigger").trigger();
    QTRY_VERIFY(arm.isEnabled() && !send.isEnabled());
    QProcess cli;
    cli.start(QStringLiteral(VISIONPRO_TEST_CLI), cli_args);
    QVERIFY(cli.waitForFinished(10000));
    const auto errors = cli.readAllStandardError();
    QVERIFY2(cli.exitStatus() == QProcess::NormalExit && !cli.exitCode(), errors.constData());
    const auto events = QJsonDocument::fromJson(cli.readAllStandardOutput()).object().value("events").toArray();
    QCOMPARE(events.size(), static_cast<qsizetype>(results.size()));
    for (qsizetype i = 0; i < events.size(); ++i) {
        const auto event = events[i].toObject();
        QCOMPARE(event.value("source").toString(), source);
        const auto result = event.value("result").toObject();
        QCOMPARE(result.value("quiescent").toBool(), true);
        QCOMPARE(result.value("status").toString(), QStringLiteral("Succeeded"));
        const auto outputs = result.value("nodes").toArray().at(0).toObject().value("outputs").toArray();
        QCOMPARE(outputs.at(0).toObject().value("value").toString(), QString::number(results[static_cast<std::size_t>(i)]));
    }
    QVERIFY(scene(window).select_workflow(periodic.id));
    arm.trigger();
    QTRY_VERIFY(controller.runs().size() >= 5);
    QCOMPARE(controller.runs().at(3).request().trigger().kind, TriggerKind::Continuous);
    QCOMPARE(*controller.runs().at(3).request().inputs()[0].value.as_int64(), 1);
    QCOMPARE(*controller.runs().at(4).request().inputs()[0].value.as_int64(), 2);
    action(window, "cancelWorkflowTrigger").trigger();
    QTRY_VERIFY(arm.isEnabled());
    arm.trigger();
    QTRY_VERIFY(action(window, "drainWorkflowTrigger").isEnabled());
    window.open_document(saved);
    QTRY_VERIFY(!window.file_busy() && !controller.has_session_work());
    QTest::qWait(250); // More than two periods of the retired subscription.
    QVERIFY(controller.runs().empty());
}

void EditorRunTests::runs_and_debugs_selected_group_with_public_inputs()
{
    const auto group_id = id<NodeId>('3');
    const auto child = id<NodeId>('1');
    const auto outside = id<NodeId>('2');
    const auto input = key<InputId>("delta");
    const auto output = key<OutputId>("total");
    const auto done = key<ControlOutputId>("done");
    auto draft = counter_fixture();
    auto& flow = draft.workflows.front();
    flow.nodes.front().bindings = {{input, {ScopedInputReference{flow.id, group_id, input, {}}}}};
    auto public_input = flow.interface.inputs.front();
    GroupConfiguration group{{key<SchemaId>("test.editor.group"), 1, {public_input},
        {{output, "Total", DataType::integer()}}, {{done, "Done"}}}, {child}, {{output, {flow.id, child, output, {}}}},
        {{done, child, {}}}};
    flow.nodes.push_back({group_id, "Measurement", std::move(group)});
    flow.containment = {{group_id, child}};
    flow.entries = {group_id};
    flow.control_links = {{id<ControlLinkId>(), group_id, done, outside}};
    EditorWindow window(std::move(draft), counter_registry());
    window.show();
    QVERIFY(scene(window).reveal_node(group_id));
    auto& run = action(window, "runSelectedGroup");
    auto& debug = action(window, "debugSelectedNode");
    QVERIFY(run.isEnabled() && debug.isEnabled());
    auto& controller = *window.findChild<RunController*>();
    window.findChild<QDockWidget*>(QStringLiteral("runDock"))->show();
    auto& panel = *window.findChild<RunPanel*>();
    auto& tree = *panel.findChild<QTreeWidget*>(QStringLiteral("runNodes"));
    auto& details = *panel.findChild<QPlainTextEdit*>(QStringLiteral("runDetails"));
    int calls = 0;
    for (auto* action : {&run, &debug, &run}) {
        QVERIFY(submit_dialog(*action, [](QDialog& dialog, QPushButton&) {
            auto* mode = dialog.findChild<QComboBox*>(QStringLiteral("runInputMode.delta"));
            auto* value = dialog.findChild<QLineEdit*>(QStringLiteral("runInputValue.delta"));
            if (!mode || !value) { return false; }
            mode->setCurrentIndex(1);
            value->setText(QStringLiteral("3"));
            return true;
        }));
        ++calls;
        QTRY_VERIFY(controller.runs().size() == static_cast<std::size_t>(calls) && controller.can_start());
        const auto& handle = controller.runs().back();
        const auto progress = take(handle.inspect());
        QVERIFY2(progress.status == ExecutionStatus::Succeeded, progress.diagnostics.empty() ? "" : progress.diagnostics.front().message.c_str());
        QCOMPARE(progress.groups.size(), 1u);
        QCOMPARE(progress.nodes.size(), 2u);
        const auto record = take(handle.lookup(progress.groups.front().group)).value();
        QVERIFY(record.data().selected_control_outputs == std::vector{done});
        QCOMPARE(*std::get<DataValue>(record.output(output)->content).as_int64(), calls == 3 ? 6 : 3);
        QVERIFY(handle.request().debug_state() == (action == &run ? DebugStatePolicy::Active : DebugStatePolicy::Isolated));
        QTRY_COMPARE(tree.topLevelItemCount(), 2);
        tree.setCurrentItem(tree.topLevelItem(1));
        QVERIFY(tree.currentItem()->text(2).contains(QStringLiteral("Measurement")));
        QVERIFY(panel.selected_invocation()->node == child && details.toPlainText().contains(QStringLiteral("Group call")));
        tree.setCurrentItem(tree.topLevelItem(0));
        QVERIFY(details.toPlainText().contains(QStringLiteral("Selected control outlets: done")));
    }
}

void EditorRunTests::selects_each_iteration_of_the_same_node()
{
    const auto flow_id = id<WorkflowId>();
    Workflow flow{flow_id, "Loop workflow", {key<SchemaId>("test.editor.loop"), 1}};
    Solution draft{id<SolutionId>(), "Loop draft", infrastructure::solution_format_version, 1, {std::move(flow)}};
    EditorWindow window(std::move(draft), take(app::make_tool_registry()));
    window.show();
    QVERIFY(submit_dialog(action(window, "addLoop"), [](QDialog&, QPushButton&) { return true; }));
    auto& canvas = scene(window);
    const auto loop = canvas.selected_nodes().at(0);
    const auto& model = static_cast<const ControlGraphModel&>(canvas.graphModel());
    QVERIFY(canvas.open_group(model.canvas_id(loop)));
    QVERIFY(canvas.add_tool(key<ToolTypeId>("visionpro.sim.add"), {}));
    const auto child = canvas.selected_nodes().at(0);
    QVERIFY(canvas.edit_draft(QStringLiteral("Set loop bounds and inputs"), [&](Solution& solution) -> Result<std::monostate> {
        auto& nodes = solution.workflows.front().nodes;
        auto& bindings = nodes.front().bindings;
        auto end = std::ranges::find(bindings, BindingTarget{key<InputId>("end")}, &Binding::target);
        end->sources = {ConfigValue::integer(2)};
        nodes.back().bindings = {{key<InputId>("left"), {ScopedInputReference{flow_id, loop, key<InputId>("index"), {}}}},
            {key<InputId>("right"), {ConfigValue::integer(10)}}};
        return std::monostate{};
    }));
    action(window, "runWorkflow").trigger();
    auto& controller = *window.findChild<RunController*>();
    QTRY_VERIFY(controller.runs().size() == 1 && controller.can_start());
    const auto progress = take(controller.runs().front().inspect());
    QVERIFY2(progress.status == ExecutionStatus::Succeeded, progress.diagnostics.empty() ? "" : progress.diagnostics.front().message.c_str());
    QCOMPARE(progress.iterations.size(), 2u);
    window.findChild<QDockWidget*>(QStringLiteral("runDock"))->show();
    auto& panel = *window.findChild<RunPanel*>();
    auto& tree = *panel.findChild<QTreeWidget*>(QStringLiteral("runNodes"));
    auto& details = *panel.findChild<QPlainTextEdit*>(QStringLiteral("runDetails"));
    QTRY_COMPARE(tree.topLevelItemCount(), 3);
    tree.setCurrentItem(tree.topLevelItem(0));
    QVERIFY(!panel.selected_iteration_index());
    for (int i = 0; i < 2; ++i) {
        auto* row = tree.topLevelItem(i + 1);
        QVERIFY(row->text(2).startsWith(QString::number(i) + QStringLiteral(" · Scope ")));
        tree.setCurrentItem(row);
        const auto selected = panel.selected_invocation();
        QVERIFY(selected && selected->node == child && selected->scope == progress.iterations[i].scope);
        QVERIFY(panel.selected_iteration_index() == i);
        QVERIFY(details.toPlainText().contains(QStringLiteral("作用域 %1 · 调用 %2 · 尝试次数 1")
            .arg(selected->scope.value()).arg(selected->invocation.value())));
        QVERIFY(details.toPlainText().contains(QStringLiteral("value = %1").arg(10 + i)));
    }
}

void EditorRunTests::replays_integer_branch_choices_by_run()
{
    namespace branch = tools::integer_branch;
    const auto flow = id<WorkflowId>();
    const auto choose = id<NodeId>(), accept = id<NodeId>('2'), inspect = id<NodeId>('3'), shared = id<NodeId>('4');
    const auto flags = key<InputId>("flags");
    const auto pass = key<ControlOutputId>("pass"), review = key<ControlOutputId>("review");
    std::vector<branch::Route> routes{{pass, "合格", 0}, {review, "复核", 2}};
    const Node decision{choose, "分支", ToolConfiguration{key<ToolTypeId>(branch::tool_id), 1},
        {{key<ParameterId>("routes"), {take(branch::encode_routes(routes))}},
         {key<ParameterId>("mode"), {branch::mode_value(branch::Mode::Bit)}},
         {key<InputId>("value"), {ScopedInputReference{flow, {}, flags, {ElementSelection{0}}}}}}};
    const ToolConfiguration check{key<ToolTypeId>("visionpro.logic.condition"), 1};
    const std::vector<Binding> bindings{{key<InputId>("condition"), {ConfigValue::boolean(true)}}};
    Workflow workflow{flow, "Inspection", {key<SchemaId>("test.branch.history"), 1,
        {{flags, "Flags", DataType::list(DataType::integer())}}},
        {decision, {accept, "Accept", check, bindings}, {inspect, "Inspect", check, bindings}, {shared, "Shared", check, bindings}},
        {{id<ControlLinkId>(), choose, pass, accept}, {id<ControlLinkId>('2'), choose, review, inspect},
         {id<ControlLinkId>('3'), choose, pass, shared}, {id<ControlLinkId>('4'), choose, review, shared}}, {}, {choose}};
    Solution draft{id<SolutionId>(), "Inspection", infrastructure::solution_format_version, 1, {std::move(workflow)}};
    const auto registry = take(app::make_tool_registry());
    EditorWindow window(std::move(draft), registry);
    window.show();
    auto& canvas = scene(window);
    const auto& graph = static_cast<const ControlGraphModel&>(canvas.graphModel());
    const auto badge = [&](NodeId node) { return canvas.node_badge(graph.canvas_id(node)); };
    QVERIFY(canvas.reveal_node(choose));
    auto& controller = *window.findChild<RunController*>();
    auto& history = *window.findChild<ModuleHistoryPanel*>();
    auto* table = history.findChild<QTreeWidget*>(QStringLiteral("moduleHistoryTable"));
    const auto submit = [&](const Solution& configuration, std::vector<DataValue> elements) {
        controller.start(configuration, {}, {WorkflowTarget{flow}, {{flags, take(DataValue::list(DataType::integer(), elements))}},
            {TriggerKind::Manual, key<SchemaId>("test.manual")}}, {});
    };
    QVERIFY(badge(choose).branch_ports.empty());
    submit(window.draft(), {DataValue::integer(5)});
    QTRY_VERIFY(controller.can_start() && history.current_result().contains(QStringLiteral("选中「合格、复核」 · 传输标志 5 · 按位索引")));
    const auto first = controller.runs().front();
    const auto first_summary = table->currentItem()->text(3);
    for (const auto& [name, node] : std::vector<std::pair<QString, NodeId>>{{"Accept", accept}, {"Inspect", inspect}, {"Shared", shared}}) {
        QCOMPARE(first_summary.count(QStringLiteral("%1（%2）").arg(name, QString::fromStdString(node.to_string()))), 1);
        QCOMPARE(badge(node).status, ExecutionStatus::Succeeded);
    }
    QVERIFY(badge(choose).branch_ports.at(pass).selected);
    QVERIFY(badge(choose).branch_ports.at(review).selected);

    submit(window.draft(), {DataValue::integer(0)});
    QTRY_VERIFY(controller.can_start() && history.current_result().contains(QStringLiteral("未匹配分路 · 传输标志 0 · 按位索引")));
    QVERIFY(!history.current_result().contains(QStringLiteral("目标模块")));
    QVERIFY(!badge(choose).branch_ports.at(pass).selected && !badge(choose).branch_ports.at(review).selected);
    QCOMPARE(badge(accept).status, ExecutionStatus::Skipped);
    QCOMPARE(badge(inspect).status, ExecutionStatus::Skipped);
    submit(window.draft(), {});
    QTRY_VERIFY(controller.can_start() && controller.runs().size() == 3 && badge(choose).status == ExecutionStatus::Failed);
    const auto failed = controller.runs().back();
    QVERIFY(history.current_result().contains(QStringLiteral("失败")));
    QVERIFY(history.current_result().contains(QStringLiteral("input value")));
    QVERIFY(!history.current_result().contains(QStringLiteral("传输标志")));
    QVERIFY(!history.current_result().contains(QStringLiteral("目标模块")));
    QVERIFY(badge(choose).branch_ports.empty());
    QCOMPARE(badge(accept).status, ExecutionStatus::Skipped);
    QCOMPARE(badge(inspect).status, ExecutionStatus::Skipped);

    routes[0].name = "复测通过";
    routes[1].name = "人工检验";
    QVERIFY(canvas.edit_draft(QStringLiteral("按值索引并调整复核目标"), [&](Solution& edited) -> Result<std::monostate> {
        auto& current = edited.workflows[0];
        current.nodes[0].bindings[0].sources = {take(branch::encode_routes(routes))};
        current.nodes[0].bindings[1].sources = {branch::mode_value(branch::Mode::Value)};
        current.nodes[2].name = "Review station";
        current.control_links.pop_back(); // The review route no longer points to the shared module.
        return std::monostate{};
    }));
    QVERIFY(canvas.reveal_node(choose));
    submit(window.draft(), {DataValue::integer(2)});
    QTRY_VERIFY(controller.can_start() && history.current_result().contains(QStringLiteral("选中「人工检验」 · 传输标志 2 · 按值索引")));
    QVERIFY(history.current_result().contains(QStringLiteral("Review station")));
    QVERIFY(!history.current_result().contains(QStringLiteral("Shared")));
    QVERIFY(!badge(choose).branch_ports.at(pass).selected);
    QVERIFY(badge(choose).branch_ports.at(review).selected);
    QCOMPARE(badge(accept).text, QStringLiteral("已跳过（分路未选中）"));

    // An empty queue holds a new round before the branch so cancellation is deterministic.
    auto waiting = window.draft();
    auto& gated = waiting.workflows.front();
    const auto gate = id<NodeId>('5');
    const auto queue = id<QueueId>();
    const auto* receive = registry.find_descriptor(key<ToolTypeId>("visionpro.shared.queue_receive_text"));
    QVERIFY(receive && receive->shared_target);
    waiting.queues.push_back({queue, "Hold branch", receive->shared_target->type, 1, QueueOverflowPolicy::Wait,
        {EmptyQueuePolicy::Wait, 1, QueueConsumerPolicy::SingleConsumer, QueueBatchPolicy::RequireExact}});
    gated.nodes.push_back({gate, "Wait", ToolConfiguration{receive->id, 1, {queue}}});
    gated.entries = {gate};
    gated.control_links.push_back({id<ControlLinkId>('5'), gate, {}, choose});
    submit(waiting, {DataValue::integer(2)});
    QTRY_VERIFY(controller.runs().size() == 5 && badge(choose).status == ExecutionStatus::Pending);
    QVERIFY(!history.current_result().contains(QStringLiteral("传输标志")));
    QVERIFY(badge(choose).branch_ports.empty());
    const auto stopped = controller.runs().back();
    controller.cancel(stopped);
    QTRY_VERIFY(controller.can_start() && history.current_result().contains(QStringLiteral("已取消")));
    QVERIFY(!history.current_result().contains(QStringLiteral("选中「")));
    QVERIFY(!history.current_result().contains(QStringLiteral("目标模块")));
    QVERIFY(badge(choose).branch_ports.empty());

    history.browse_run(first);
    QTRY_COMPARE(table->currentItem()->text(3), first_summary);
    QVERIFY(history.current_result().contains(first_summary));
    QCOMPARE(badge(choose).branch_ports.at(pass).name, QStringLiteral("合格"));
    QCOMPARE(badge(choose).branch_ports.at(review).name, QStringLiteral("复核"));
    QVERIFY(badge(choose).branch_ports.at(pass).selected);
    QVERIFY(badge(choose).branch_ports.at(review).selected);
    QCOMPARE(table->topLevelItemCount(), 5);
    history.browse_run(failed);
    QTRY_VERIFY(badge(choose).branch_ports.empty());
    QVERIFY(!history.current_result().contains(QStringLiteral("选中「")));
}

void EditorRunTests::replays_formatting_text_and_previews_current_rules()
{
    namespace fmt = tools::formatting;
    const auto node = id<NodeId>();
    const auto flow = id<WorkflowId>();
    const auto message = key<InputId>("message"), incoming = key<InputId>("pieces");
    fmt::Rule field{message};
    fmt::Rule suffix{key<InputId>("suffix")};
    suffix.constant = take(ConfigValue::string("X"));
    fmt::Rule optional_path{key<InputId>("unselected")};
    const std::vector<fmt::Group> groups{{key<SchemaId>("source"), "来源组", {field}}, {key<SchemaId>("suffix"), "尾组", {suffix}},
        {key<SchemaId>("review"), "复核组", {optional_path}}};
    const Binding binding{message, {ScopedInputReference{flow, {}, incoming, {ElementSelection{0}}}},
        BindingCardinality::SingleSource, ConversionKind::WrapOptional, {{MissingReason::NotSelected}}};
    const auto gate = id<NodeId>('2'), producer = id<NodeId>('3');
    const Binding review_binding{optional_path.id, {OutputReference{flow, producer, key<OutputId>("text"), {}}},
        BindingCardinality::SingleSource, ConversionKind::WrapOptional, {{MissingReason::NotSelected}}};
    Node format{node, "格式化", ToolConfiguration{key<ToolTypeId>(fmt::tool_id), 1},
        {{key<ParameterId>("groups"), {take(fmt::encode_groups(groups))}}, {key<ParameterId>("group_separator"), {take(ConfigValue::string("|"))}},
         {key<ParameterId>("terminator"), {fmt::terminator_value(fmt::Terminator::CRLF)}},
         {key<ParameterId>("format_combine"), {ConfigValue::boolean(true)}}, review_binding, binding}};
    const std::vector<fmt::Group> review_groups{{key<SchemaId>("review_data"), "复核", {suffix}}};
    Node review{producer, "复核数据", format.configuration, {{key<ParameterId>("groups"), {take(fmt::encode_groups(review_groups))}}}};
    Node choose{gate, "路由", ToolConfiguration{key<ToolTypeId>("visionpro.logic.condition"), 1},
        {{key<InputId>("condition"), {ConfigValue::boolean(true)}}}};
    Workflow workflow{flow, "Messages", {key<SchemaId>("test.format.history"), 1, {{incoming, "Messages", DataType::list(DataType::string())}}},
        {format, review, choose}, {{id<ControlLinkId>(), gate, key<ControlOutputId>("true"), node},
        {id<ControlLinkId>('2'), gate, key<ControlOutputId>("false"), producer}, {id<ControlLinkId>('3'), producer, {}, node}}, {}, {gate}};
    Solution draft{id<SolutionId>(), "Messages", infrastructure::solution_format_version, 1, {workflow}};
    EditorWindow window(draft, take(app::make_tool_registry()));
    window.show();
    QVERIFY(scene(window).reveal_node(node));
    auto& history = *window.findChild<ModuleHistoryPanel*>();
    auto& controller = *window.findChild<RunController*>();
    window.findChild<QTabBar*>("workspaceResultTabs")->setCurrentIndex(0);
    auto* view = window.findChild<QWidget*>("formattingRunText");
    auto* shown = view->findChild<QPlainTextEdit*>("formatTextOutput");
    auto* mode = view->findChild<QComboBox*>("formatTextMode");
    auto* copy_raw = view->findChild<QPushButton*>("formatCopyRaw");
    auto* copy_visible = view->findChild<QPushButton*>("formatCopyVisible");
    auto* bytes = view->findChild<QLabel*>("formatTextBytes");
    auto* details = window.findChild<QPlainTextEdit*>("formattingRunDetails");
    QVERIFY(shown && mode && copy_raw && copy_visible && bytes && details);
    QVERIFY(!copy_raw->isEnabled() && shown->toPlainText().isEmpty());
    const QString payload = QStringLiteral("C:\\temp\\零\t\r\n\0tail");
    const auto expected = payload + QStringLiteral("|X\r\n");
    const auto visible = QStringLiteral("C:\\\\temp\\\\零\\t\\r\\n\\0tail|X\\r\\n");
    const auto submit = [&](std::vector<DataValue> values) {
        controller.start(window.draft(), {}, {WorkflowTarget{flow}, {{incoming, take(DataValue::list(DataType::string(), values))}},
            {TriggerKind::Manual, key<SchemaId>("test.manual")}}, {});
    };
    submit({take(DataValue::string(payload.toStdString()))});
    QTRY_VERIFY(controller.can_start() && shown->toPlainText() == visible);
    const auto first = controller.runs().front();
    QVERIFY(details->toPlainText().contains("来源组") && details->toPlainText().contains("pieces[0]"));
    QVERIFY(details->toPlainText().contains(QStringLiteral("复核组（本轮未选中）")));
    QVERIFY(!details->toPlainText().contains(QStringLiteral("尾组（本轮未选中）")));
    QCOMPARE(bytes->text(), QStringLiteral("UTF-8 字节数 %1").arg(expected.toUtf8().size()));
    mode->setCurrentIndex(2);
    QCOMPARE(shown->toPlainText(), QStringLiteral("C:\\temp\\零\t\n"));
    copy_raw->click();
    QCOMPARE(QApplication::clipboard()->mimeData()->data("text/plain;charset=utf-8"), expected.toUtf8());
    copy_visible->click();
    QCOMPARE(QApplication::clipboard()->text(), visible);
    mode->setCurrentIndex(1);

    QVERIFY(scene(window).edit_draft(QStringLiteral("修改组间分隔符"), [&](Solution& edited) -> Result<std::monostate> {
        edited.workflows[0].nodes[0].bindings[1].sources = {take(ConfigValue::string("+"))};
        return std::monostate{};
    }));
    QVERIFY(scene(window).reveal_node(node));
    action(window, "showProperties").trigger();
    auto* editor = window.findChild<QWidget*>("formattingEditor");
    QVERIFY(editor);
    const auto preview = [&] {
        const auto* active = window.findChild<QWidget*>("formattingEditor");
        const auto* text = active ? active->findChild<QPlainTextEdit*>("formatTextOutput") : nullptr;
        return text ? text->toPlainText() : QString{};
    };
    QTRY_COMPARE(preview(), visible_format_text(payload + QStringLiteral("+X\r\n")));
    QCOMPARE(shown->toPlainText(), visible);
    submit({});
    QTRY_VERIFY(controller.can_start() && controller.runs().size() == 2);
    QCOMPARE(take(controller.runs().back().inspect()).status, ExecutionStatus::Failed);
    QTRY_VERIFY(shown->toPlainText().isEmpty() && !copy_raw->isEnabled() && !copy_visible->isEnabled());
    QVERIFY(details->toPlainText().isEmpty());
    QTRY_VERIFY(preview().isEmpty());
    history.browse_run(first);
    QTRY_COMPARE(shown->toPlainText(), visible);
    QVERIFY(details->toPlainText().contains(QStringLiteral("组间分隔符「|」")));
    QVERIFY(details->toPlainText().contains(QStringLiteral("复核组（本轮未选中）")));
    QTRY_COMPARE(preview(), visible_format_text(payload + QStringLiteral("+X\r\n")));
    auto changed = window.draft().workflows[0].nodes[0];
    std::get<ScopedInputReference>(changed.bindings.back().sources.front()).selector = {ElementSelection{1}};
    const auto inputs = formatting_preview_inputs(first, *history.selected_invocation(), changed);
    QVERIFY(std::ranges::none_of(inputs, [&](const FixedToolInput& input) { return input.id == message; }));
}

void EditorRunTests::debugs_formatting_optional_list_and_measurement()
{
    namespace fmt = tools::formatting;
    const auto node = id<NodeId>();
    fmt::Rule list{key<InputId>("list"), fmt::Scalar::Integer, true};
    list.format.conversion = 'd';
    fmt::Rule measurement{key<InputId>("measurement"), fmt::Scalar::Real, false, true};
    measurement.format = {'f', 0, 1};
    const std::vector<fmt::Group> groups{{key<SchemaId>("numbers"), "Numbers", {list}}, {key<SchemaId>("measured"), "Measured", {measurement}}};
    Node format{node, "格式化", ToolConfiguration{key<ToolTypeId>(fmt::tool_id), 1},
        {{key<ParameterId>("groups"), {take(fmt::encode_groups(groups))}}, {key<ParameterId>("format_combine"), {ConfigValue::boolean(true)}}}};
    Workflow flow{id<WorkflowId>(), "Debug", {key<SchemaId>("test.format.debug"), 1}, {format}, {}, {}, {node}};
    Solution draft{id<SolutionId>(), "Debug", infrastructure::solution_format_version, 1, {flow}};
    EditorWindow window(draft, take(app::make_tool_registry()));
    window.show();
    QVERIFY(scene(window).reveal_node(node));
    auto& controller = *window.findChild<RunController*>();
    auto& history = *window.findChild<ModuleHistoryPanel*>();
    auto* view = window.findChild<QWidget*>("formattingRunText");
    auto* shown = view->findChild<QPlainTextEdit*>("formatTextOutput");
    auto* copy = view->findChild<QPushButton*>("formatCopyRaw");
    const auto debug = [&](const QString& numbers, int presence) {
        return submit_dialog(action(window, "debugSelectedNode"), [&](QDialog& dialog, QPushButton&) {
            auto* elements = dialog.findChild<QPlainTextEdit*>("runInputValue.list");
            auto* state = dialog.findChild<QComboBox*>("runInputPresence.measurement");
            if (!elements || !state) { return false; }
            elements->setPlainText(numbers);
            state->setCurrentIndex(presence);
            return true;
        });
    };
    QVERIFY(debug("[9007199254740993,2]", 1)); // Outer None is an explicit unselected source.
    QTRY_VERIFY(controller.can_start() && shown->toPlainText() == "9007199254740993,2");
    QVERIFY(history.selected_invocation() && history.selected_invocation()->node == node);
    QVERIFY(debug("[]", 1));
    QTRY_VERIFY(controller.can_start() && controller.runs().size() == 2 && shown->toPlainText().isEmpty() && copy->isEnabled());
    QCOMPARE(view->findChild<QLabel*>("formatTextBytes")->text(), QStringLiteral("UTF-8 字节数 0"));
    QVERIFY(debug("[]", 2)); // Some(None) is a producer with no measurement, even with combining enabled.
    QTRY_VERIFY(controller.can_start() && controller.runs().size() == 3);
    QCOMPARE(take(controller.runs().back().inspect()).status, ExecutionStatus::Failed);
    QTRY_VERIFY(shown->toPlainText().isEmpty() && !copy->isEnabled());
}

void EditorRunTests::debugs_dynamic_condition_inputs()
{
    const auto node = id<NodeId>();
    const auto integer = key<InputId>("part_count"), real = key<InputId>("area");
    const std::vector<tools::condition_detection::Row> rows{
        {integer, "Int0", {}, IntegerRange{3, 3}}, {real, "Float0", {}, RealRange{60, 65}}};
    Node condition{node, "条件检测", ToolConfiguration{key<ToolTypeId>(tools::condition_detection::tool_id), 1},
        {{key<ParameterId>("conditions"), {take(tools::condition_detection::encode_rows(rows))}}}};
    Workflow flow{id<WorkflowId>(), "Debug", {key<SchemaId>("test.condition.debug"), 1}, {condition}, {}, {}, {node}};
    Solution draft{id<SolutionId>(), "Debug", infrastructure::solution_format_version, 1, {std::move(flow)}};
    EditorWindow window(draft, take(app::make_tool_registry()));
    window.show();
    QVERIFY(scene(window).reveal_node(node));
    QVERIFY(submit_dialog(action(window, "debugSelectedNode"), [](QDialog& dialog, QPushButton&) {
        auto* count = dialog.findChild<QLineEdit*>("runInputValue.part_count");
        auto* area = dialog.findChild<QLineEdit*>("runInputValue.area");
        if (!count || !area) { return false; }
        count->setText(QStringLiteral("3"));
        area->setText(QStringLiteral("65.00000000000001"));
        return true;
    }));
    auto& controller = *window.findChild<RunController*>();
    QTRY_VERIFY(controller.can_start() && controller.runs().size() == 1);
    const auto run = controller.runs().front();
    QVERIFY(run.request().debug_state() == DebugStatePolicy::Isolated);
    const auto result = take(run.inspect());
    QVERIFY(result.status == ExecutionStatus::Succeeded && result.call_order == std::vector{node});
    QCOMPARE(integer_output(run, node, key<OutputId>("module_status")), 1);
    QCOMPARE(integer_output(run, node, key<OutputId>("result_int")), 0);
}

void EditorRunTests::publishes_draft_and_isolates_debug()
{
    EditorWindow window(counter_fixture(), counter_registry());
    window.show();
    auto& control = *window.findChild<RunController*>();
    window.findChild<QDockWidget*>(QStringLiteral("runDock"))->show();
    auto& panel = *window.findChild<RunPanel*>();
    auto& workflow_action = action(window, "runWorkflow");
    auto& debug_action = action(window, "debugSelectedNode");
    auto* history = window.findChild<QComboBox*>(QStringLiteral("runHistory"));
    const auto with_default = [](QDialog& dialog, QPushButton&) {
        return dialog.objectName() == QStringLiteral("runInputsDialog");
    };
    const auto delta = key<InputId>("delta");
    const auto total = key<OutputId>("total");
    const auto first = id<NodeId>('1');
    const auto second = id<NodeId>('2');

    QVERIFY(workflow_action.isEnabled());
    QVERIFY(submit_dialog(workflow_action, with_default));
    QTRY_COMPARE(control.runs().size(), 1u);
    QTRY_VERIFY(control.can_start());
    const auto initial = control.runs().front();
    QCOMPARE(initial.request().input(delta)->origin, InputOrigin::Default);
    QCOMPARE(integer_output(initial, first, total), 2);
    QCOMPARE(integer_output(initial, second, total), 1);

    QVERIFY(scene(window).reveal_node(first) && debug_action.isEnabled());
    bool missing_rejected = false;
    QVERIFY(submit_dialog(debug_action, [&](QDialog& dialog, QPushButton& ok) {
        auto* field = dialog.findChild<QLineEdit*>(QStringLiteral("runInputValue.delta"));
        auto* error = dialog.findChild<QLabel*>(QStringLiteral("runInputError"));
        if (!field || !error) { return false; }
        ok.click();
        missing_rejected = dialog.isVisible() && !error->text().isEmpty() && control.runs().size() == 1;
        field->setText(QStringLiteral("9"));
        return true;
    }));
    QVERIFY(missing_rejected);
    QTRY_COMPARE(control.runs().size(), 2u);
    QTRY_VERIFY(control.can_start());
    const auto debug = control.runs().back();
    QVERIFY(debug.request().debug_state() == DebugStatePolicy::Isolated);
    QCOMPARE(debug.request().input(delta)->origin, InputOrigin::Provided);
    QCOMPARE(*debug.request().input(delta)->value.as_int64(), 9);
    const auto debug_progress = take(debug.inspect());
    QVERIFY(debug_progress.call_order == std::vector{first});
    QCOMPARE(integer_output(debug, first, total), 9);
    QCOMPARE(initial.identity().snapshot.session, debug.identity().snapshot.session);
    QVERIFY(scene(window).undoStack().isClean());
    const auto& persisted = window.draft().workflows.front();
    QCOMPARE(*persisted.interface.inputs.front().default_value->as_int64(), 2);
    QVERIFY(std::holds_alternative<ScopedInputReference>(persisted.nodes.front().bindings.front().sources.front()));

    history->setCurrentIndex(2);
    QVERIFY(panel.selected_run()->identity() == initial.identity());
    QVERIFY(submit_dialog(action(window, "runDisplayLimits"), [](QDialog& dialog, QPushButton&) {
        auto* size = dialog.findChild<QSpinBox*>(QStringLiteral("runHistoryLimit"));
        if (!size) { return false; }
        size->setValue(1);
        return true;
    }));
    QCOMPARE(control.runs().size(), 1u);
    QVERIFY(panel.selected_run()->identity() == initial.identity());

    QVERIFY(scene(window).edit_draft(QStringLiteral("Change workflow default"), [](Solution& draft) -> Result<std::monostate> {
        draft.workflows.front().interface.inputs.front().default_value = ConfigValue::integer(3);
        return std::monostate{};
    }));
    QVERIFY(submit_dialog(workflow_action, with_default));
    QTRY_VERIFY(control.can_start() && control.runs().front().identity() != debug.identity());
    const auto latest = control.runs().front();
    QCOMPARE(latest.identity().snapshot.session, initial.identity().snapshot.session);
    QVERIFY(latest.identity().snapshot.snapshot != initial.identity().snapshot.snapshot);
    QCOMPARE(integer_output(latest, first, total), 5);
    QCOMPARE(integer_output(latest, second, total), 2);
    QCOMPARE(*initial.request().input(delta)->value.as_int64(), 2);
    QVERIFY(panel.selected_run()->identity() == initial.identity());
    history->setCurrentIndex(0);
    QVERIFY(panel.selected_run()->identity() == latest.identity());

    QVERIFY(scene(window).edit_draft(QStringLiteral("Remove required binding"), [](Solution& draft) -> Result<std::monostate> {
        draft.workflows.front().nodes.front().bindings.clear();
        return std::monostate{};
    }));
    QVERIFY(submit_dialog(workflow_action, with_default));
    QTRY_VERIFY(control.can_start() && !window.statusBar()->currentMessage().startsWith(QStringLiteral("Preparing")));
    QCOMPARE(control.runs().size(), 1u);
    QVERIFY(control.runs().front().identity() == latest.identity());
}

void EditorRunTests::runs_unsaved_absolute_resources()
{
    const QTemporaryDir temporary;
    QVERIFY(temporary.isValid());
    QFile payload(temporary.filePath(QStringLiteral("input.bin")));
    QVERIFY(payload.open(QIODevice::WriteOnly));
    QCOMPARE(payload.write(QByteArray(1, char{42})), 1);
    payload.close();
    const auto resource = id<ResourceId>();
    const auto node = id<NodeId>();
    const Node reader{node, "Read byte", ToolConfiguration{key<ToolTypeId>("visionpro.sim.file_byte"), 1}, {},
        {{key<SchemaId>("payload"), {resource, ResourceKind::Binary, {}}}}};
    Workflow workflow{id<WorkflowId>(), "Resource workflow", {key<SchemaId>("test.editor.read"), 1}, {reader}, {}, {}, {node}};
    Solution solution{id<SolutionId>(), "Unsaved resources", infrastructure::solution_format_version, 1, {std::move(workflow)},
        {{resource, "Input bytes", ResourceKind::Binary,
            ExternalFileResource{{PathBase::Absolute, payload.fileName().toStdString(), {}}, ResourceReadPolicy::PerInvocation, {}, {}}}}};
    EditorWindow window(std::move(solution), take(app::make_tool_registry()));
    window.show();
    auto& control = *window.findChild<RunController*>();
    auto& run = action(window, "runWorkflow");
    run.trigger();
    QTRY_COMPARE(control.runs().size(), 1u);
    QTRY_VERIFY(control.can_start());
    const auto first = control.runs().front();
    QCOMPARE(integer_output(first, node, key<OutputId>("value")), 42);

    QVERIFY(scene(window).edit_draft(QStringLiteral("Use solution-relative bytes"), [](Solution& draft) -> Result<std::monostate> {
        auto& file = std::get<ExternalFileResource>(draft.resources.front().location);
        file.path = {PathBase::SolutionDirectory, "input.bin", {}};
        return std::monostate{};
    }));
    run.trigger();
    QTRY_VERIFY(control.can_start());
    QVERIFY(window.statusBar()->currentMessage().contains(QStringLiteral("explicit solution directory")));
    QCOMPARE(control.runs().size(), 1u);
    QVERIFY(control.runs().front().identity() == first.identity());
}

} // namespace
} // namespace visionpro::ui

QTEST_MAIN(visionpro::ui::EditorRunTests)
#include "editor_run_tests.moc"
