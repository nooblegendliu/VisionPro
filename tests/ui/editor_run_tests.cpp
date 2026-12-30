#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "../infrastructure/communication_loopback.hpp"
#include "node_ui_tests.hpp"
#include "context_menu_capture.hpp"
#include "control_scene.hpp"
#include "condition_detection.hpp"
#include "editor_window.hpp"
#include "empty_solution.hpp"
#include "formatting.hpp"
#include "module_history_panel.hpp"
#include "run_controller.hpp"
#include "run_panel.hpp"
#include "run_image.hpp"
#include "production_tool_catalog.hpp"
#include "send_data.hpp"

#include <visionpro/core/id_factory.hpp>
#include <visionpro/core/schema_id_factory.hpp>
#include <visionpro/infrastructure/solution_file.hpp>

#include <QAction>
#include <QDockWidget>
#include <QApplication>
#include <QComboBox>
#include <QClipboard>
#include <QDialog>
#include <QDialogButtonBox>
#include <QGraphicsView>
#include <QLabel>
#include <QLineEdit>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QTemporaryDir>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QScopeGuard>
#include <QSpinBox>
#include <QStatusBar>
#include <QTest>
#include <QDir>
#include <QTabBar>
#include "image_source_fields.hpp"
#include <QTimer>
#include <QTreeWidget>
#include <QUndoStack>

#include <algorithm>
#include <array>
#include <stdexcept>

#include "integer_branch.hpp"
#include "formatting_text.hpp"
#include <QTableWidget>
#include <QMimeData>
#include <QCheckBox>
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

Binding format_settings(const tools::formatting::Configuration& config)
{
    return {key<ParameterId>("settings"), {take(tools::formatting::encode(config))}};
}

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

struct LoopbackNetwork {
    LoopbackNetwork()
    {
        WSADATA data{};
        if (WSAStartup(MAKEWORD(2, 2), &data) != 0) { throw std::runtime_error("Winsock initialization failed."); }
    }
    ~LoopbackNetwork() { WSACleanup(); }
};

Solution named_send_fixture(ResourceDefinition device, std::string pattern, std::optional<PlcAddressId> address = {})
{
    const auto definition = id<SendDefinitionId>();
    Node node{id<NodeId>(), "Send", ToolConfiguration{key<ToolTypeId>(tools::send_data::tool_id), 1, {}, definition}};
    Workflow flow{id<WorkflowId>(), "Debug", {key<SchemaId>("test.send.debug"), 1}, {node}, {}, {}, {node.id}};
    Solution draft{id<SolutionId>(), "Send", infrastructure::solution_format_version, 1, {flow}, {device}};
    draft.send_definitions = {{definition, "Send", device.id, std::move(pattern), address, {}, 5000}};
    return draft;
}

} // namespace

void NodeUiTests::arming_preserves_session_state()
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

void NodeUiTests::runs_and_debugs_selected_group_with_public_inputs()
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
        QVERIFY(panel.selected_invocation()->node == child && details.toPlainText().contains(QStringLiteral("工具组调用")));
        tree.setCurrentItem(tree.topLevelItem(0));
        QVERIFY(details.toPlainText().contains(QStringLiteral("选中的控制出口 · done")));
    }
}

void NodeUiTests::debugs_formatting_optional_list_and_measurement()
{
    namespace fmt = tools::formatting;
    auto draft = take(make_empty_solution("Debug"));
    auto& flow = draft.workflows.front();
    const auto node = id<NodeId>(), blob = id<NodeId>('2');
    const auto image = key<InputId>("image");
    flow.interface.inputs.push_back({image, "Image", DataType::image()});
    const fmt::Subscription list{key<InputId>("list"), fmt::Scalar::Integer, true, true, "%d"};
    const fmt::Subscription measurement{key<InputId>("measurement"), fmt::Scalar::Real, false, true, "%.1f"};
    const fmt::Array groups{{list, measurement}, ":"};
    flow.nodes = {{blob, "测量", ToolConfiguration{key<ToolTypeId>("visionpro.locate.blob_analysis"), 1},
        {{image, {ScopedInputReference{flow.id, {}, image, {}}}},
         {key<ParameterId>("output_histogram"), {ConfigValue::boolean(true)}}}},
        {node, "格式化", ToolConfiguration{key<ToolTypeId>(fmt::tool_id), fmt::version},
            {format_settings({{fmt::Row{{groups}}}}),
             {list.id, {OutputReference{flow.id, blob, key<OutputId>("histogram"), {}}}},
             {measurement.id, {OutputReference{flow.id, blob, key<OutputId>("largest_area"), {}}}}}}};
    flow.control_links.push_back({id<ControlLinkId>(), blob, {}, node});
    flow.entries = {blob};
    EditorWindow window(draft, take(app::make_production_tool_registry()));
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
            auto* amount = dialog.findChild<QLineEdit*>("runInputValue.measurement");
            if (!elements || !state || !amount) { return false; }
            elements->setPlainText(numbers);
            amount->setText("3.76");
            state->setCurrentIndex(presence);
            return true;
        });
    };
    QVERIFY(debug("[9007199254740993,2]", 0));
    QTRY_VERIFY(controller.can_start() && shown->toPlainText() == "(9007199254740993:3.8)(2:3.8)");
    QVERIFY(history.selected_invocation() && history.selected_invocation()->node == node);
    QVERIFY(debug("[]", 0));
    QTRY_VERIFY(controller.can_start() && controller.runs().size() == 2 && shown->toPlainText().isEmpty() && copy->isEnabled());
    QCOMPARE(view->findChild<QLabel*>("formatTextBytes")->text(), QStringLiteral("UTF-8 字节数 0"));
    // An explicitly absent debug input is rejected before a run is admitted.
    std::optional<Diagnostic> rejected;
    QObject observer;
    connect(&controller, &RunController::operation_failed, &observer, [&](const Diagnostic& issue) { rejected = issue; });
    QVERIFY(debug("[1]", 1));
    QTRY_VERIFY(controller.can_start() && rejected);
    QCOMPARE(rejected->code, ErrorCode::InputUnavailable);
    QVERIFY(rejected->location.input == measurement.id);
    QCOMPARE(controller.runs().size(), 2u);

    // A real image run can produce None after admission. Do not reuse the preceding debug result.
    auto no_histogram = window.draft();
    set_source_value(no_histogram.workflows.front().nodes.front(), "output_histogram", ConfigValue::boolean(false));
    std::array<std::byte, 8 * 4> pixels{};
    const auto frame = take(ImageHandle::copy({8, 4, 8, {PixelDepth::UInt8, ChannelOrder::Mono}},
        pixels, no_histogram.coordinates.front().id));
    controller.start(no_histogram, {}, {WorkflowTarget{flow.id}, {{image, take(DataValue::image({frame}))}},
        {TriggerKind::Manual, key<SchemaId>("test.manual")}}, {});
    QTRY_VERIFY(controller.can_start() && controller.runs().size() == 3);
    const auto progress = take(controller.runs().back().inspect());
    QCOMPARE(progress.status, ExecutionStatus::Failed);
    const auto producer = std::ranges::find(progress.nodes, blob, &RunNodeProgress::node);
    const auto consumer = std::ranges::find(progress.nodes, node, &RunNodeProgress::node);
    QVERIFY(producer != progress.nodes.end() && producer->status == ExecutionStatus::Succeeded);
    QVERIFY(consumer != progress.nodes.end() && consumer->status == ExecutionStatus::Failed);
    QTRY_VERIFY(shown->toPlainText().isEmpty() && !copy->isEnabled());
}

void NodeUiTests::debugs_dynamic_condition_inputs()
{
    const auto node = id<NodeId>();
    const auto integer = key<InputId>("part_count"), real = key<InputId>("area");
    const std::vector<tools::condition_detection::Row> rows{
        {integer, "Int0", {}, IntegerRange{3, 3}}, {real, "Float0", {}, RealRange{60, 65}}};
    Node condition{node, "条件检测1", ToolConfiguration{key<ToolTypeId>(tools::condition_detection::tool_id), 1},
        {{key<ParameterId>("conditions"), {take(tools::condition_detection::encode_rows(rows))}},
         {integer, {ConfigValue::integer(3)}, BindingCardinality::SingleSource, ConversionKind::WrapOptional},
         {real, {take(ConfigValue::real(65.00000000000001))}, BindingCardinality::SingleSource, ConversionKind::WrapOptional}}};
    Workflow flow{id<WorkflowId>(), "Debug", {key<SchemaId>("test.condition.debug"), 1}, {condition}, {}, {}, {node}};
    Solution draft{id<SolutionId>(), "Debug", infrastructure::solution_format_version, 1, {std::move(flow)}};
    EditorWindow window(draft, take(app::make_production_tool_registry()));
    window.show();
    QVERIFY(scene(window).reveal_node(node));
    action(window, "debugSelectedNode").trigger();
    auto& controller = *window.findChild<RunController*>();
    QTRY_VERIFY(controller.can_start() && controller.runs().size() == 1);
    const auto run = controller.runs().front();
    QVERIFY(run.request().debug_state() == DebugStatePolicy::Isolated);
    const auto result = take(run.inspect());
    QVERIFY(result.status == ExecutionStatus::Succeeded && result.call_order == std::vector{node});
    QCOMPARE(integer_output(run, node, key<OutputId>("module_status")), 0);
    QCOMPARE(integer_output(run, node, key<OutputId>("result_int")), 0);

    action(window, "showProperties").trigger();
    auto* editor = window.findChild<QDialog*>("propertiesDialog");
    QVERIFY(editor && editor->isVisible());
    auto* tabs = editor->findChild<QTabBar*>("moduleConfigTabs");
    auto* bar = editor->findChild<QWidget*>("conditionBar");
    QVERIFY(tabs && bar);
    QCOMPARE(tabs->count(), 2);
    QCOMPARE(bar->findChildren<QPushButton*>().size(), 3);
    auto* confirm = bar->findChild<QPushButton*>("conditionConfirm");
    auto* continuous = bar->findChild<QPushButton*>("conditionContinuous");
    auto* once = bar->findChild<QPushButton*>("conditionExecute");
    QVERIFY(confirm && continuous && once);
    auto* mode = editor->findChild<QComboBox*>("conditionMode");
    QCOMPARE(mode->currentIndex(), 0);
    const auto shots = qEnvironmentVariable("VISIONPRO_CONDITION_SCREENSHOTS");
    const auto capture = [&](const QString& name) {
        QCoreApplication::processEvents();
        if (!shots.isEmpty()) { QVERIFY(editor->grab().save(QDir(shots).filePath(name + ".png"))); }
        QVERIFY(continuous->isVisible() && confirm->isVisible() && once->isVisible());
        QCOMPARE(bar->mapTo(editor, QPoint()).y() + bar->height(), editor->height());
        if (tabs->currentIndex() == 0) {
            auto* table = editor->findChild<QTableView*>("conditionTable");
            QVERIFY(table && table->isVisible());
            const auto source = table->model()->index(0, 2);
            auto* button = table->indexWidget(source);
            QVERIFY(button);
            QCOMPARE(button->geometry(), table->visualRect(source));
            const auto remove = table->visualRect(table->model()->index(0, 5));
            QVERIFY(table->viewport()->rect().contains(remove));
            QCOMPARE(mode->height(), 32);
            QCOMPARE(mode->mapTo(editor, QPoint()).y(), 124);
            QCOMPARE(table->viewport()->mapTo(editor, QPoint()).y(), 210);
        }
    };
    capture("basic");
    tabs->setCurrentIndex(1);
    capture("display");
    editor->resize(508, 408);
    capture("display-narrow");
    tabs->setCurrentIndex(0);
    capture("basic-narrow");
    editor->resize(694, 542);
    mode->setCurrentIndex(1);
    QCoreApplication::processEvents();
    const auto saved_mode = [&] { return source_enum(window.draft().workflows.front().nodes.front(), "judge_mode", "All"); };
    QCOMPARE(saved_mode(), std::string_view("All"));
    editor->activateWindow();
    QVERIFY(QTest::qWaitForWindowActive(editor));
    QTest::keyClick(editor, Qt::Key_F5);
    QTRY_VERIFY(controller.can_start() && controller.runs().size() == 2);
    QCOMPARE(integer_output(controller.runs().back(), node, key<OutputId>("module_status")), 1);
    QTest::keyClick(editor, Qt::Key_F5, Qt::ControlModifier);
    QTRY_VERIFY(controller.can_start() && controller.runs().size() == 3);
    QVERIFY(std::holds_alternative<NodeTarget>(controller.runs().back().request().target()));
    QTest::keyClick(editor, Qt::Key_F6);
    QTRY_VERIFY(controller.runs().size() >= 5);
    QCOMPARE(continuous->text(), QStringLiteral("停止执行"));
    QVERIFY(continuous->isChecked());
    continuous->click();
    QVERIFY(!continuous->isChecked());
    QTRY_VERIFY(controller.can_start());
    const auto count = controller.runs().size();
    QTest::qWait(280);
    QCOMPARE(controller.runs().size(), count);
    const int before = scene(window).undoStack().index();
    confirm->click();
    QCOMPARE(scene(window).undoStack().index(), before + 1);
    QCOMPARE(saved_mode(), std::string_view("Any"));
    scene(window).undoStack().undo();
    QCOMPARE(saved_mode(), std::string_view("All"));
    window.activateWindow();
    QVERIFY(QTest::qWaitForWindowActive(&window));
    auto* canvas = window.findChild<QGraphicsView*>("workflowCanvas");
    QVERIFY(canvas);
    canvas->setFocus();
    QTRY_VERIFY(canvas->hasFocus() && action(window, "runWorkflow").isEnabled());
    QTest::keyClick(canvas, Qt::Key_F5);
    QTRY_VERIFY(controller.can_start() && controller.runs().size() == count + 1);
    QVERIFY(std::holds_alternative<WorkflowTarget>(controller.runs().back().request().target()));
    QCOMPARE(integer_output(controller.runs().back(), node, key<OutputId>("module_status")), 0);

    QVERIFY(scene(window).reveal_node(node));
    action(window, "showProperties").trigger();
    auto* discard = window.findChild<QDialog*>("propertiesDialog");
    QVERIFY(discard && discard->isVisible());
    auto* table = discard->findChild<QTableView*>("conditionTable");
    QVERIFY(table->model()->setData(table->model()->index(0, 3), "4"));
    QCoreApplication::processEvents();
    discard->findChild<QPushButton*>("conditionConfirm")->click();
    QVERIFY(discard->isVisible());
    QVERIFY(discard->findChild<QLabel*>("conditionError")->text().contains(QStringLiteral("Int0")));
    QTimer::singleShot(0, discard, [] {
        auto* prompt = qobject_cast<QMessageBox*>(QApplication::activeModalWidget());
        if (!prompt) { return; }
        for (auto* button : prompt->buttons()) {
            if (prompt->buttonRole(button) == QMessageBox::DestructiveRole) { button->click(); return; }
        }
        prompt->reject();
    });
    QVERIFY(discard->close());
    QCOMPARE(scene(window).undoStack().index(), before);

    draft.workflows.front().nodes.front().bindings.pop_back();
    EditorWindow incomplete(draft, take(app::make_production_tool_registry()));
    incomplete.show();
    QVERIFY(scene(incomplete).reveal_node(node));
    action(incomplete, "showProperties").trigger();
    auto* bad = incomplete.findChild<QDialog*>("propertiesDialog");
    bad->findChild<QPushButton*>("conditionContinuous")->click();
    QVERIFY(bad->findChild<QLabel*>("conditionError")->text().contains(QStringLiteral("Float0")));
    QCOMPARE(bad->findChild<QPushButton*>("conditionContinuous")->text(), QStringLiteral("连续执行"));
    QVERIFY(!QApplication::activeModalWidget());
    QVERIFY(incomplete.findChild<RunController*>()->runs().empty());
}

void NodeUiTests::debugs_named_tcp_send()
{
    LoopbackNetwork network;
    test::loopback::Listener tcp;
    auto draft = named_send_fixture(tcp.resource("visionpro.tcp"), R"({tag:text}:{packet:bytes},{part:int}/{part:int}\r\n)");
    auto& node = draft.workflows.front().nodes.front();
    const auto tag = key<InputId>("tag");
    node.bindings.push_back({tag, {take(ConfigValue::string("OK"))}, BindingCardinality::SingleSource, ConversionKind::WrapOptional});
    EditorWindow window(draft, take(app::make_production_tool_registry()));
    window.show();
    QVERIFY(scene(window).reveal_node(node.id));
    auto& controller = *window.findChild<RunController*>();
    auto& debug = action(window, "debugSelectedNode");
    bool cancelled = false;
    QVERIFY(!submit_dialog(debug, [&](QDialog& dialog, QPushButton&) {
        cancelled = dialog.objectName() == "runInputsDialog";
        return false;
    }));
    QVERIFY(cancelled && controller.runs().empty() && !tcp.has_client());
    QVERIFY(submit_dialog(debug, [](QDialog& dialog, QPushButton&) {
        auto* packet = dialog.findChild<QPlainTextEdit*>("runInputValue.packet");
        auto* part = dialog.findChild<QLineEdit*>("runInputValue.part");
        if (!packet || !part || dialog.findChildren<QLineEdit*>("runInputValue.part").size() != 1 ||
            dialog.findChild<QWidget*>("runInputValue.tag") ||
            dialog.findChild<QWidget*>("runInputValue.data.message")) { return false; }
        packet->setPlainText("41 00 FF");
        part->setText("42");
        return true;
    }));
    QTRY_VERIFY(controller.can_start() && controller.runs().size() == 1);
    const auto run = controller.runs().front();
    QCOMPARE(take(run.inspect()).status, ExecutionStatus::Succeeded);
    QCOMPARE(integer_output(run, node.id, key<OutputId>("sent_count")), 1);
    QVERIFY(tcp.has_client());
    const auto peer = tcp.accept_client();
    std::array<std::uint8_t, 14> bytes{};
    test::loopback::receive(peer, bytes);
    const std::array<std::uint8_t, 14> expected{'O', 'K', ':', 'A', 0, 255, ',', '4', '2', '/', '4', '2', '\r', '\n'};
    QVERIFY(bytes == expected);
    const auto& unchanged = window.draft().workflows.front().nodes.front();
    QVERIFY(unchanged.resources.empty() && unchanged.bindings.size() == 1 && unchanged.bindings.front().target == BindingTarget{tag});
    QVERIFY(std::get<ToolConfiguration>(unchanged.configuration).send_definition == draft.send_definitions.front().id);
}

void NodeUiTests::debugs_named_plc_send()
{
    LoopbackNetwork network;
    test::loopback::Listener plc;
    auto device = plc.resource("visionpro.modbus.tcp");
    const auto address = id<PlcAddressId>();
    std::get<DeviceResource>(device.location).configuration = take(infrastructure::communication_config(
        "127.0.0.1", ntohs(plc.address.sin_port), 7, infrastructure::CommunicationSettings{},
        std::vector<infrastructure::PlcAddressItem>{{address, "Output", infrastructure::PlcFunction::WriteSingle, 420}}));
    const auto draft = named_send_fixture(device, "{setpoint:int}", address);
    EditorWindow window(draft, take(app::make_production_tool_registry()));
    window.show();
    QVERIFY(scene(window).reveal_node(id<NodeId>()));
    QVERIFY(submit_dialog(action(window, "debugSelectedNode"), [](QDialog& dialog, QPushButton&) {
        auto* setpoint = dialog.findChild<QLineEdit*>("runInputValue.setpoint");
        if (!setpoint || dialog.findChild<QWidget*>("runInputValue.data.message")) { return false; }
        setpoint->setText("513");
        return true;
    }));
    QTRY_VERIFY(plc.has_client());
    const auto peer = plc.accept_client();
    std::array<std::uint8_t, 12> request{};
    test::loopback::receive(peer, request);
    const std::array<std::uint8_t, 10> expected{0, 0, 0, 6, 7, 6, 1, 164, 2, 1};
    QVERIFY(std::equal(expected.begin(), expected.end(), request.begin() + 2));
    QCOMPARE(::send(peer.value, reinterpret_cast<const char*>(request.data()), static_cast<int>(request.size()), 0), 12);
    auto& controller = *window.findChild<RunController*>();
    QTRY_VERIFY(controller.can_start() && controller.runs().size() == 1);
    QCOMPARE(take(controller.runs().front().inspect()).status, ExecutionStatus::Succeeded);
    QCOMPARE(integer_output(controller.runs().front(), id<NodeId>(), key<OutputId>("sent_count")), 1);
    const auto& unchanged = window.draft().workflows.front().nodes.front();
    QVERIFY(unchanged.resources.empty() && unchanged.bindings.empty());
}

void NodeUiTests::debugs_constant_named_send_and_rejects_invalid_edits()
{
    LoopbackNetwork network;
    test::loopback::Listener tcp;
    auto draft = named_send_fixture(tcp.resource("visionpro.tcp"), "{message:text}");
    auto& node = draft.workflows.front().nodes.front();
    {
        auto unconfigured = draft;
        std::get<ToolConfiguration>(unconfigured.workflows.front().nodes.front().configuration).send_definition.reset();
        EditorWindow window(unconfigured, take(app::make_production_tool_registry()));
        window.show();
        QVERIFY(scene(window).reveal_node(node.id));
        bool prompted = false;
        QVERIFY(!submit_dialog(action(window, "debugSelectedNode"), [&](QDialog&, QPushButton&) {
            prompted = true;
            return false;
        }));
        QVERIFY(!prompted && window.findChild<RunController*>()->runs().empty() && !tcp.has_client());
        QVERIFY(window.statusBar()->currentMessage().contains(QStringLiteral("发送定义")));
    }
    node.bindings.push_back({key<InputId>("message"), {take(ConfigValue::string("OK"))},
        BindingCardinality::SingleSource, ConversionKind::WrapOptional});
    EditorWindow window(draft, take(app::make_production_tool_registry()));
    window.show();
    QVERIFY(scene(window).reveal_node(node.id));
    auto& controller = *window.findChild<RunController*>();
    // The canvas rejects missing or malformed definitions before they can become a debug target.
    for (const auto* pattern : {static_cast<const char*>(nullptr), "", "{message:unknown}"}) {
        QVERIFY(!scene(window).edit_draft("Invalid send", [pattern](Solution& candidate) -> Result<std::monostate> {
            if (pattern) { candidate.send_definitions.front().pattern = pattern; }
            else { candidate.send_definitions.clear(); }
            return std::monostate{};
        }));
        QVERIFY(!window.statusBar()->currentMessage().isEmpty());
        QCOMPARE(window.draft().send_definitions.size(), 1u);
        QCOMPARE(window.draft().send_definitions.front().pattern, draft.send_definitions.front().pattern);
        QVERIFY(controller.runs().empty() && !tcp.has_client());
    }
    bool prompted = false;
    QVERIFY(!submit_dialog(action(window, "debugSelectedNode"), [&](QDialog&, QPushButton&) {
        prompted = true;
        return false;
    }));
    QVERIFY(!prompted);
    QTRY_VERIFY(controller.can_start() && controller.runs().size() == 1);
    QCOMPARE(take(controller.runs().front().inspect()).status, ExecutionStatus::Succeeded);
    QVERIFY(tcp.has_client());
    const auto peer = tcp.accept_client();
    std::array<std::uint8_t, 2> bytes{};
    test::loopback::receive(peer, bytes);
    QVERIFY(bytes[0] == 'O' && bytes[1] == 'K');
}

void NodeUiTests::debugs_shared_send()
{
    namespace sd = tools::send_data;
    const auto target = id<VariableId>();
    sd::Configuration settings;
    settings.destination = sd::Destination::GlobalVariables;
    settings.rows = {{key<InputId>("count"), DataType::integer()}};
    Node node{id<NodeId>(), "Send", ToolConfiguration{key<ToolTypeId>(sd::tool_id), 1, {target}},
        {{key<ParameterId>(sd::settings_id), {take(sd::encode(settings))}}}};
    Workflow flow{id<WorkflowId>(), "Debug", {key<SchemaId>("test.send.shared"), 1}, {node}, {}, {}, {node.id}};
    Solution draft{id<SolutionId>(), "Send", infrastructure::solution_format_version, 1, {flow}};
    draft.variables = {{target, "Count", DataType::integer(), ConfigValue::integer(0)}};
    EditorWindow window(draft, take(app::make_production_tool_registry()));
    window.show();
    QVERIFY(scene(window).reveal_node(node.id));
    QVERIFY(submit_dialog(action(window, "debugSelectedNode"), [](QDialog& dialog, QPushButton&) {
        auto* count = dialog.findChild<QLineEdit*>("runInputValue.count");
        if (!count) { return false; }
        count->setText("37");
        return true;
    }));
    auto& controller = *window.findChild<RunController*>();
    QTRY_VERIFY(controller.can_start() && controller.runs().size() == 1);
    QCOMPARE(take(controller.runs().front().inspect()).status, ExecutionStatus::Succeeded);
    QCOMPARE(integer_output(controller.runs().front(), node.id, key<OutputId>("sent_count")), 1);
}

void NodeUiTests::publishes_draft_and_isolates_debug()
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

void NodeUiTests::replays_integer_branch_choices_by_run()
{
    namespace branch = tools::integer_branch;
    const auto flow = id<WorkflowId>();
    const auto choose = id<NodeId>(), accept = id<NodeId>('2'), inspect = id<NodeId>('3');
    const auto flags = key<InputId>("flags");
    const auto pass = key<ControlOutputId>("pass"), review = key<ControlOutputId>("review");
    std::vector<branch::Route> routes{{pass, "合格", 0}, {review, "复核", 2}};
    const Node decision{choose, "分支", ToolConfiguration{key<ToolTypeId>(branch::tool_id), 1},
        {{key<ParameterId>("routes"), {take(branch::encode_routes(routes))}},
         {key<ParameterId>("mode"), {branch::mode_value(branch::Mode::Bit)}},
         {key<InputId>("value"), {ScopedInputReference{flow, {}, flags, {ElementSelection{0}}}}}}};
    const ToolConfiguration check{key<ToolTypeId>(tools::formatting::tool_id), tools::formatting::version};
    const std::vector<Binding> bindings{format_settings({{tools::formatting::Row{{std::string("OK")}}}})};
    Workflow workflow{flow, "Inspection", {key<SchemaId>("test.branch.history"), 1,
        {{flags, "Flags", DataType::list(DataType::integer())}}},
        {decision, {accept, "Accept", check, bindings}, {inspect, "Inspect", check, bindings}},
        {{id<ControlLinkId>(), choose, pass, accept}, {id<ControlLinkId>('2'), choose, review, inspect}}, {}, {choose}};
    Solution draft{id<SolutionId>(), "Inspection", infrastructure::solution_format_version, 1, {std::move(workflow)}};
    const auto registry = take(app::make_production_tool_registry());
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
    QTRY_VERIFY(controller.can_start() && history.current_result().contains(QStringLiteral("选中模块 2,3 · 传输标志 5 · 按位索引")));
    const auto first = controller.runs().front();
    const auto first_summary = table->currentItem()->text(2);
    for (const auto& [name, node] : std::vector<std::pair<QString, NodeId>>{{"Accept", accept}, {"Inspect", inspect}}) {
        const auto module = node == accept ? 2 : 3;
        QCOMPARE(first_summary.count(QStringLiteral("%1（模块ID:%2）").arg(name).arg(module)), 1);
        QVERIFY(!first_summary.contains(QString::fromStdString(node.to_string())));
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
        return std::monostate{};
    }));
    QVERIFY(canvas.reveal_node(choose));
    submit(window.draft(), {DataValue::integer(2)});
    QTRY_VERIFY(controller.can_start() && history.current_result().contains(QStringLiteral("选中模块 3 · 传输标志 2 · 按值索引")));
    QVERIFY(history.current_result().contains(QStringLiteral("Review station")));
    QVERIFY(!history.current_result().contains(QStringLiteral("人工检验")));
    QVERIFY(!badge(choose).branch_ports.at(pass).selected);
    QVERIFY(badge(choose).branch_ports.at(review).selected);
    QCOMPARE(badge(accept).text, QStringLiteral("已跳过（分路未选中）"));

    history.browse_run(first);
    QTRY_COMPARE(table->currentItem()->text(2), first_summary);
    QVERIFY(history.current_result().contains(first_summary));
    QCOMPARE(badge(choose).branch_ports.at(pass).name, QStringLiteral("合格"));
    QCOMPARE(badge(choose).branch_ports.at(review).name, QStringLiteral("复核"));
    QVERIFY(badge(choose).branch_ports.at(pass).selected);
    QVERIFY(badge(choose).branch_ports.at(review).selected);
    QCOMPARE(table->topLevelItemCount(), 4);
    history.browse_run(failed);
    QTRY_VERIFY(badge(choose).branch_ports.empty());
    QVERIFY(!history.current_result().contains(QStringLiteral("选中模块")));

    // A failed input is never replaced with an earlier success. Choosing an
    // actual invocation in history makes its traced integer available again.
    action(window, "showProperties").trigger();
    auto* dialog = window.findChild<QDialog*>("propertiesDialog");
    auto* execute = dialog->findChild<QPushButton*>("conditionExecute");
    QVERIFY(execute);
    execute->click();
    QVERIFY(dialog->findChild<QLabel*>("conditionError")->text().contains(QStringLiteral("整数条件输入")));
    QCOMPARE(controller.runs().size(), std::size_t{4});
    dialog->reject();
    history.browse_run(first);
    QTRY_COMPARE(table->currentItem()->text(2), first_summary);
    action(window, "showProperties").trigger();
    dialog = window.findChild<QDialog*>("propertiesDialog");
    dialog->findChild<QPushButton*>("conditionExecute")->click();
    QTRY_VERIFY(controller.can_start() && controller.runs().size() == 5);
    const auto trial = controller.runs().back();
    QCOMPARE(integer_output(trial, choose, key<OutputId>("transfer_flag")), 5);
    QVERIFY(take(trial.inspect()).call_order == std::vector{choose});
    dialog->reject();
}

void NodeUiTests::replays_formatting_text_and_previews_current_rules()
{
    namespace fmt = tools::formatting;
    const auto node = id<NodeId>(), producer = id<NodeId>('2');
    const auto flow = id<WorkflowId>();
    const auto message = key<InputId>("message");
    const QString payload = QStringLiteral("C:\\temp\\零\t\r\n\0tail");
    const ToolConfiguration tool{key<ToolTypeId>(fmt::tool_id), fmt::version};
    const Node source{producer, "消息", tool, {format_settings({{fmt::Row{{payload.toStdString()}}}})}};
    fmt::Configuration rules{{fmt::Row{{fmt::Subscription{message, fmt::Scalar::String, false, false, "%s"}}},
        fmt::Row{{std::string("X")}, fmt::Terminator::CRLF}}, "|"};
    const Node format{node, "格式化", tool,
        {format_settings(rules), {message, {OutputReference{flow, producer, key<OutputId>("text"), {}}}}}};
    Workflow workflow{flow, "Messages", {key<SchemaId>("test.format.history"), 1},
        {source, format}, {{id<ControlLinkId>(), producer, {}, node}}, {}, {producer}};
    Solution draft{id<SolutionId>(), "Messages", infrastructure::solution_format_version, 1, {workflow}};
    EditorWindow window(draft, take(app::make_production_tool_registry()));
    window.show();
    QVERIFY(scene(window).reveal_node(node));
    auto& history = *window.findChild<ModuleHistoryPanel*>();
    auto& controller = *window.findChild<RunController*>();
    QCOMPARE(window.findChild<QTabBar*>("workspaceResultTabs")->count(), 2);
    window.findChild<QTabBar*>("workspaceOutputTabs")->setCurrentIndex(1);
    auto* view = window.findChild<QWidget*>("formattingRunText");
    auto* shown = view->findChild<QPlainTextEdit*>("formatTextOutput");
    auto* mode = view->findChild<QComboBox*>("formatTextMode");
    auto* copy_raw = view->findChild<QPushButton*>("formatCopyRaw");
    auto* copy_visible = view->findChild<QPushButton*>("formatCopyVisible");
    auto* bytes = view->findChild<QLabel*>("formatTextBytes");
    auto* details = window.findChild<QPlainTextEdit*>("formattingRunDetails");
    QVERIFY(shown && mode && copy_raw && copy_visible && bytes && details);
    QVERIFY(!copy_raw->isEnabled() && shown->toPlainText().isEmpty());
    const auto expected = payload + QStringLiteral("|X\r\n");
    const auto visible = QStringLiteral("C:\\\\temp\\\\零\\t\\r\\n\\0tail|X\\r\\n");
    const auto submit = [&](const Solution& solution) {
        controller.start(solution, {}, {WorkflowTarget{flow}, {},
            {TriggerKind::Manual, key<SchemaId>("test.manual")}}, {});
    };
    submit(window.draft());
    QTRY_VERIFY(controller.can_start() && shown->toPlainText() == visible);
    const auto first = controller.runs().front();
    const auto original_details = details->toPlainText();
    QVERIFY(original_details.contains(QStringLiteral("分隔符「|」 · 数组间分隔符「()」")));
    QVERIFY(original_details.contains(QStringLiteral("0 · ")) && original_details.contains("(%s)"));
    QVERIFY(original_details.contains(QStringLiteral("1 · 「X」\\r\\n")));
    QCOMPARE(bytes->text(), QStringLiteral("UTF-8 字节数 %1").arg(expected.toUtf8().size()));
    mode->setCurrentIndex(2);
    QCOMPARE(shown->toPlainText(), QStringLiteral("C:\\temp\\零\t\n"));
    copy_raw->click();
    QCOMPARE(QApplication::clipboard()->mimeData()->data("text/plain;charset=utf-8"), expected.toUtf8());
    copy_visible->click();
    QCOMPARE(QApplication::clipboard()->text(), visible);
    mode->setCurrentIndex(1);

    rules.separator = "+";
    QVERIFY(scene(window).edit_draft(QStringLiteral("修改分隔符"), [&](Solution& edited) -> Result<std::monostate> {
        edited.workflows[0].nodes[1].bindings[0] = format_settings(rules);
        return std::monostate{};
    }));
    QVERIFY(scene(window).reveal_node(node));
    QString trial;
    const auto preview = [&] {
        const auto runs = controller.runs().size();
        action(window, "showProperties").trigger();
        auto* editor = window.findChild<QDialog*>("propertiesDialog");
        QVERIFY(editor && editor->isVisible());
        auto* hint = editor->findChild<QLabel*>("formatHint");
        QVERIFY(hint);
        QCoreApplication::processEvents();
        QTest::keyClick(editor, Qt::Key_F5);
        QTRY_COMPARE(hint->text(), visible_format_text(payload + QStringLiteral("+X\r\n")));
        trial = hint->text();
        QCOMPARE(controller.runs().size(), runs);
        editor->close();
        QCoreApplication::processEvents();
    };
    preview();
    QCOMPARE(shown->toPlainText(), visible);
    submit(window.draft());
    QTRY_VERIFY(controller.can_start() && controller.runs().size() == 2);
    QCOMPARE(take(controller.runs().back().inspect()).status, ExecutionStatus::Succeeded);
    QTRY_COMPARE(shown->toPlainText(), trial);
    copy_raw->click();
    QCOMPARE(QApplication::clipboard()->mimeData()->data("text/plain;charset=utf-8"),
        take(parse_visible_format_text(trial)).toUtf8());
    QVERIFY(details->toPlainText().contains(QStringLiteral("分隔符「+」")));
    auto broken = window.draft();
    broken.workflows.front().nodes.back().bindings = {format_settings({})};
    submit(broken);
    QTRY_VERIFY(controller.can_start() && controller.runs().size() == 3);
    const auto failed = controller.runs().back();
    const auto progress = take(failed.inspect());
    QCOMPARE(progress.status, ExecutionStatus::Failed);
    const auto call = std::ranges::find(progress.nodes, node, &RunNodeProgress::node);
    QVERIFY(call != progress.nodes.end() && call->status == ExecutionStatus::Failed);
    QTRY_VERIFY(shown->toPlainText().isEmpty() && !copy_raw->isEnabled() && !copy_visible->isEnabled());
    QVERIFY(details->toPlainText().isEmpty());
    history.browse_run(first);
    QTRY_COMPARE(shown->toPlainText(), visible);
    QCOMPARE(details->toPlainText(), original_details);
    preview();
    QVERIFY(history.selected_invocation() && history.selected_invocation()->node == node);
    auto changed = window.draft().workflows[0].nodes[1];
    std::get<OutputReference>(changed.bindings.back().sources.front()).node = id<NodeId>('3');
    const auto inputs = formatting_preview_inputs(first, *history.selected_invocation(), changed);
    QVERIFY(std::ranges::none_of(inputs, [&](const FixedToolInput& input) { return input.id == message; }));
    history.browse_run(failed);
    QTRY_VERIFY(shown->toPlainText().isEmpty() && !copy_raw->isEnabled() && !copy_visible->isEnabled());
    QCOMPARE(bytes->text(), QStringLiteral("UTF-8 字节数 —"));
    QVERIFY(details->toPlainText().isEmpty());
}

void NodeUiTests::workflow_policy_details() try
{
    const auto fid = id<WorkflowId>();
    const auto loop = id<NodeId>(), check = id<NodeId>('2'), after = id<NodeId>('3');
    const auto input = key<InputId>("part_count");
    const std::array rows{tools::condition_detection::Row{input, "Int0", "数量", IntegerRange{3, 3}}};
    const auto detector = [&](NodeId node, const char* name) {
        return Node{node, name, ToolConfiguration{key<ToolTypeId>(tools::condition_detection::tool_id), 1},
            {{key<ParameterId>("conditions"), {take(tools::condition_detection::encode_rows(rows))}},
             {input, {ConfigValue::integer(2)}, BindingCardinality::SingleSource, ConversionKind::WrapOptional}}};
    };
    const auto port = [](std::string_view name, int value) {
        return InputDescriptor{key<InputId>(name), std::string(name), DataType::integer(), false, ConfigValue::integer(value)};
    };
    GroupConfiguration body{{key<SchemaId>("policy.loop"), 1,
        {port("start", 0), port("end", 2), port("index", 0)}}, {check}, {}, {}, LoopConfiguration{1, false, 3000}};
    Workflow flow{fid, "工件检测", {key<SchemaId>("policy.workflow"), 1},
        {{loop, "循环检测", body}, detector(check, "数量检测"), detector(after, "复核检测")},
        {{id<ControlLinkId>(), loop, {}, after}}, {{loop, check}}, {loop}};
    flow.run_policy.stop_on_ng = true;
    Solution draft{id<SolutionId>(), "工件检测", infrastructure::solution_graph_format_version, 1, {flow}};
    draft.graph = SolutionGraph{{fid}};
    EditorWindow window(draft, take(app::make_production_tool_registry()));
    window.show();
    auto& controller = *window.findChild<RunController*>();
    auto& canvas = scene(window);
    auto& panel = *window.findChild<RunPanel*>();
    auto& dock = *window.findChild<QDockWidget*>("runDock");
    dock.show();
    dock.setFloating(true);
    dock.resize(1024, 510);
    QVERIFY(dock.isVisible());
    auto& status = *panel.findChild<QLabel*>("runStatus");
    auto& details = *panel.findChild<QPlainTextEdit*>("runDetails");
    panel.findChild<QPushButton*>("toggleRunDetails")->setChecked(true);
    std::vector<RunHandle> history;
    for (bool timeout : {false, true}) {
        if (timeout) {
            QVERIFY(canvas.edit_draft(QStringLiteral("启用流程超时"), [](Solution& model) -> Result<std::monostate> {
                model.workflows.front().run_policy = {0, false, 200};
                return std::monostate{};
            }));
        }
        QVERIFY(action(window, "runWorkflow").isEnabled());
        action(window, "runWorkflow").trigger();
        QTRY_VERIFY_WITH_TIMEOUT(controller.can_start() && controller.runs().size() == history.size() + 1, 10000);
        const auto current = controller.displayed_workflow(fid);
        QVERIFY(current);
        const auto run = *current;
        history.push_back(run);
        const auto progress = take(run.inspect());
        QVERIFY2(progress.policy_stop, progress.diagnostics.empty() ? "" : progress.diagnostics.front().message.c_str());
        QCOMPARE(progress.status, timeout ? ExecutionStatus::TimedOut : ExecutionStatus::Succeeded);
        QCOMPARE(progress.policy_stop->reason, timeout ? WorkflowStopReason::WorkflowTimeout : WorkflowStopReason::BusinessNG);
        QCOMPARE(progress.iterations.size(), 1u);
        QCOMPARE(progress.call_order, (std::vector{loop, check}));
        const auto measured = std::ranges::find(progress.nodes, check, &RunNodeProgress::node);
        QVERIFY(measured != progress.nodes.end() && measured->invocation);
        panel.inspect_call(run, measured->invocation);
        const auto reason = timeout ? QStringLiteral("流程超时") : QStringLiteral("因 NG 停止");
        QTRY_VERIFY(status.text().contains(reason));
        QVERIFY(run_status_text(run.request(), progress).summary.startsWith(reason));
        QVERIFY(details.toPlainText().contains(reason));
        QVERIFY(panel.findChild<QLabel*>("runJudgement")->text().contains("NG"));
        if (timeout) { QVERIFY(details.toPlainText().contains("200 ms")); }
        capture_context_menu(dock, timeout ? "phase3-timeout-details" : "phase3-ng-details");

        QTemporaryDir root;
        QVERIFY(root.isValid());
        take(infrastructure::write_new_solution(std::filesystem::path(root.path().toStdWString()), window.draft()));
        for (const auto& command : {QStringLiteral("run"), QStringLiteral("run-solution")}) {
            QStringList args{command, "--solution", root.filePath("solution.json")};
            if (command == "run") { args << "--workflow" << QString::fromStdString(fid.to_string()); }
            QProcess process;
            process.start(QStringLiteral(VISIONPRO_TEST_CLI), args);
            QVERIFY(process.waitForFinished(10000));
            const auto report = QJsonDocument::fromJson(process.readAllStandardOutput()).object();
            const auto error = process.readAllStandardError();
            QVERIFY2(process.exitStatus() == QProcess::NormalExit && process.exitCode() == (timeout ? 1 : 0), error.constData());
            QCOMPARE(report["status"].toString(), timeout ? QStringLiteral("TimedOut") : QStringLiteral("Succeeded"));
            const auto cause = report["policy_stop"].toObject();
            QCOMPARE(cause["reason"].toString(), timeout ? QStringLiteral("WorkflowTimeout") : QStringLiteral("BusinessNG"));
            const auto child = command == "run" ? report : report["runs"].toArray().at(0).toObject();
            QCOMPARE(child["policy_stop"].toObject(), cause);
            QCOMPARE(child["call_order"].toArray(), (QJsonArray{QString::fromStdString(loop.to_string()), QString::fromStdString(check.to_string())}));
            QCOMPARE(child["nodes"].toArray().last().toObject()["judgement"].toString(), QStringLiteral("NG"));
            if (timeout) {
                QCOMPARE(cause["timeout_ms"].toInt(), 200);
                QCOMPARE(child["diagnostics"].toArray().at(0).toObject()["code"].toString(), QStringLiteral("WorkflowTimedOut"));
            }
        }
    }
    panel.inspect_call(history.front(), {});
    QTRY_VERIFY(status.text().contains("因 NG 停止"));
    panel.inspect_call(history.back(), {});
    QTRY_VERIFY(status.text().contains("流程超时"));
} catch (const std::exception& issue) {
    QFAIL(issue.what());
}

void NodeUiTests::selects_each_iteration_of_the_same_node()
{
    const auto flow_id = id<WorkflowId>();
    Workflow flow{flow_id, "Loop workflow", {key<SchemaId>("test.editor.loop"), 1}};
    Solution draft{id<SolutionId>(), "Loop draft", infrastructure::solution_format_version, 1, {std::move(flow)}};
    EditorWindow window(std::move(draft), counter_registry());
    window.show();
    QVERIFY(submit_dialog(action(window, "addLoop"), [](QDialog&, QPushButton&) { return true; }));
    auto& canvas = scene(window);
    const auto loop = canvas.selected_nodes().at(0);
    const auto& model = static_cast<const ControlGraphModel&>(canvas.graphModel());
    QVERIFY(canvas.open_group(model.canvas_id(loop)));
    QVERIFY(canvas.add_tool(key<ToolTypeId>("test.editor.counter"), {}));
    const auto child = canvas.selected_nodes().at(0);
    QVERIFY(canvas.edit_draft(QStringLiteral("Set loop bounds and inputs"), [&](Solution& solution) -> Result<std::monostate> {
        auto& nodes = solution.workflows.front().nodes;
        auto& bindings = nodes.front().bindings;
        auto end = std::ranges::find(bindings, BindingTarget{key<InputId>("end")}, &Binding::target);
        end->sources = {ConfigValue::integer(2)};
        nodes.back().bindings = {{key<InputId>("delta"), {ScopedInputReference{flow_id, loop, key<InputId>("index"), {}}}}};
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
        QVERIFY(row->text(2).startsWith(QString::number(i) + QStringLiteral(" · 作用域 ")));
        tree.setCurrentItem(row);
        const auto selected = panel.selected_invocation();
        QVERIFY(selected && selected->node == child && selected->scope == progress.iterations[i].scope);
        QVERIFY(panel.selected_iteration_index() == i);
        QVERIFY(details.toPlainText().contains(QStringLiteral("作用域 %1 · 调用 %2 · 尝试次数 1")
            .arg(selected->scope.value()).arg(selected->invocation.value())));
        QVERIFY(details.toPlainText().contains(QStringLiteral("total = %1").arg(i)));
    }
}

} // namespace visionpro::ui
