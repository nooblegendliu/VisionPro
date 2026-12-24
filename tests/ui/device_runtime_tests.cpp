#include "control_scene.hpp"
#include "camera_editor.hpp"
#include "communication_debug.hpp"
#include "controller_editor.hpp"
#include "editor_window.hpp"
#include "run_controller.hpp"
#include "workspace_results.hpp"
#include "run_summary.hpp"
#include "send_data.hpp"
#include "production_tool_catalog.hpp"
#include "empty_solution.hpp"
#include "formatting.hpp"
#include "editor_inspector.hpp"
#include <visionpro/infrastructure/solution_devices.hpp>
#include <visionpro/infrastructure/camera_trigger.hpp>
#include <QScrollArea>
#include <QScrollBar>
#include <QUndoStack>

#include <visionpro/core/id_factory.hpp>
#include <visionpro/core/runtime_id_factory.hpp>
#include <visionpro/core/schema_id_factory.hpp>
#include <visionpro/core/shared_data.hpp>
#include <visionpro/infrastructure/subgraph_package.hpp>
#include <visionpro/infrastructure/camera.hpp>
#include <visionpro/infrastructure/communication.hpp>

#include <QAction>
#include <QDockWidget>
#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QDebug>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDir>
#include <QDoubleSpinBox>
#include <QElapsedTimer>
#include <QFile>
#include <QGraphicsView>
#include <QInputDialog>
#include <QLineEdit>
#include <QLabel>
#include <QPixmap>
#include <QProcess>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QScopeGuard>
#include <QSpinBox>
#include <QStatusBar>
#include <QTabBar>
#include <QTabWidget>
#include <QTableWidget>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>
#include <QToolButton>
#include <QTreeWidget>

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <functional>
#include <map>
#include <ranges>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace visionpro::ui {
namespace {
using namespace core;
using namespace infrastructure;
using namespace workflow;
using nlohmann::json;
namespace fs = std::filesystem;

void require(bool condition, std::string message)
{
    if (!condition) { throw std::runtime_error(std::move(message)); }
}

template<class T> T take(Result<T> result)
{
    if (const auto* failure = std::get_if<Diagnostic>(&result)) { throw std::runtime_error(failure->message); }
    return std::get<T>(std::move(result));
}

QString path_text(const fs::path& path) { return QString::fromStdU16String(path.u16string()); }

QByteArray read_file(const fs::path& path)
{
    QFile file(path_text(path));
    require(file.open(QIODevice::ReadOnly), "Could not read " + file.fileName().toStdString());
    return file.readAll();
}

QAction& action(EditorWindow& window, const char* name)
{
    auto* found = window.findChild<QAction*>(QString::fromLatin1(name));
    require(found && found->isEnabled(), std::string("Action unavailable: ") + name);
    return *found;
}

ControlScene& scene(EditorWindow& window)
{
    auto* view = window.findChild<QGraphicsView*>(QStringLiteral("workflowCanvas"));
    return *qobject_cast<ControlScene*>(view->scene());
}

void wait_for_file(EditorWindow& window)
{
    require(QTest::qWaitFor([&] { return !window.file_busy(); }, 10000),
        "The editor file action did not finish.");
}

QPushButton* inspector_button(EditorWindow& window, const char* name, const QString& target)
{
    action(window, "showProperties").trigger();
    for (auto* button : window.findChildren<QPushButton*>(QString::fromLatin1(name))) {
        if (button->isVisible() && button->property("bindingTarget").toString() == target) { return button; }
    }
    return nullptr;
}

QPushButton* ok_button(QDialog& dialog)
{
    const auto* buttons = dialog.findChild<QDialogButtonBox*>();
    return buttons ? buttons->button(QDialogButtonBox::Ok) : nullptr;
}

using DialogStep = std::function<QPushButton*(QDialog&)>;

void drive_dialog(EditorWindow& window, const char* name, const QString& target,
    std::initializer_list<DialogStep> steps)
{
    QPushButton* start = nullptr;
    require(QTest::qWaitFor([&] {
        start = inspector_button(window, name, target);
        return start && start->isEnabled();
    }, 3000), "The inspector target did not become available: " + target.toStdString());
    auto next = steps.begin();
    QString stalled_at;
    QTimer poll;
    QTimer timeout;
    timeout.setSingleShot(true);
    QObject::connect(&timeout, &QTimer::timeout, [&] {
        poll.stop();
        if (const auto* modal = QApplication::activeModalWidget()) { stalled_at = modal->windowTitle(); }
        for (auto* widget : QApplication::topLevelWidgets()) {
            if (auto* dialog = qobject_cast<QDialog*>(widget); dialog && dialog->isVisible() && dialog->isModal()) {
                dialog->reject();
            }
        }
    });
    QObject::connect(&poll, &QTimer::timeout, [&] {
        auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
        if (!dialog || next == steps.end()) { return; }
        if (auto* button = (*next)(*dialog)) {
            ++next;
            QTimer::singleShot(0, button, [button] { button->click(); });
        }
    });
    poll.start(10);
    timeout.start(5000);
    start->click();
    require(next == steps.end() && timeout.isActive(),
        "Inspector edit stalled at step " + std::to_string(next - steps.begin() + 1) + ": " + stalled_at.toStdString());
}

const json& named(const json& items, std::string_view key, const json& value)
{
    const auto item = std::ranges::find_if(items, [&](const json& object) { return object.at(key) == value; });
    require(item != items.end(), "Missing item " + std::string(key) + "=" + value.dump());
    return *item;
}

const json& output(const json& node, std::string_view id)
{
    const auto& slot = named(node.at("outputs"), "id", id);
    require(slot.at("status") == "Produced", "Output was not produced: " + std::string(id));
    return slot.at("value");
}

json run_cli(const fs::path& package, const WorkflowId& workflow, const QStringList& extra = {},
    const QString& command = QStringLiteral("run"))
{
    QTemporaryDir io(path_text(package.parent_path() / "cli-XXXXXX"));
    require(io.isValid(), "Could not create a separate CLI working directory.");
    const auto result_path = io.filePath(QStringLiteral("run.json"));
    const auto diagnostic_path = io.filePath(QStringLiteral("run.err"));
    QProcess cli;
    cli.setWorkingDirectory(io.path());
    // Read the complete report after exit, including reports larger than a pipe buffer.
    cli.setStandardOutputFile(result_path);
    cli.setStandardErrorFile(diagnostic_path);
    QStringList args{command, QStringLiteral("--solution"), path_text(package / solution_manifest_name),
        QStringLiteral("--workflow"), QString::fromStdString(workflow.to_string())};
    args.append(extra);
    cli.start(QString::fromUtf8(VISIONPRO_TEST_CLI), args);
    if (!cli.waitForFinished(10000) || cli.exitStatus() != QProcess::NormalExit || cli.exitCode() != 0) {
        QFile errors(diagnostic_path);
        const auto details = errors.open(QIODevice::ReadOnly) ? errors.readAll().toStdString() : std::string{};
        throw std::runtime_error("Independent CLI failed for " + workflow.to_string() + ": "
            + cli.errorString().toStdString() + " " + details);
    }
    const auto data = read_file(fs::path(result_path.toStdU16String()));
    try {
        return json::parse(data.toStdString());
    } catch (const json::parse_error& failure) {
        throw std::runtime_error("Invalid CLI report for " + workflow.to_string() + " (" + std::to_string(data.size())
            + " bytes): " + failure.what());
    }
}

json complete_editor_run(EditorWindow& window, const char* command, std::optional<int> threshold = {}, bool accept_defaults = false)
{
    auto* controller = window.findChild<RunController*>();
    require(controller && QTest::qWaitFor([&] { return controller->can_start(); }, 5000), "Editor still busy.");
    const auto previous = controller->runs().size();
    bool accepted = false;
    QTimer fill_dialog;
    fill_dialog.setSingleShot(true);
    if (threshold || accept_defaults) {
        QObject::connect(&fill_dialog, &QTimer::timeout, [&] {
            auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
            if (!dialog) { return; }
            if (!ok_button(*dialog)) { dialog->reject(); return; }
            if (threshold) {
                auto* mode = dialog->findChild<QComboBox*>(QStringLiteral("runInputMode.threshold"));
                auto* value = dialog->findChild<QLineEdit*>(QStringLiteral("runInputValue.threshold"));
                if (!mode || !value) { dialog->reject(); return; }
                mode->setCurrentIndex(1);
                value->setText(QString::number(*threshold));
            }
            ok_button(*dialog)->click();
            accepted = dialog->result() == QDialog::Accepted;
            if (!accepted) { dialog->reject(); }
        });
        fill_dialog.start(0);
    }
    action(window, command).trigger();
    require(!(threshold || accept_defaults) || accepted, "The editor did not accept the public inputs.");
    const bool finished = QTest::qWaitFor([&] { return controller->can_start() && controller->runs().size() == previous + 1; }, 8000);
    require(finished, "The editor did not finish a new run: " + window.statusBar()->currentMessage().toStdString());
    const auto run = controller->runs().back();
    return take(app::summarize_run(run, take(run.inspect()), {}));
}

void check_camera_frame(const json& run, NodeId node_id, ResourceId source, std::int64_t frame)
{
    require(run.at("quiescent") == true && run.at("status") == "Succeeded", "Camera run failed: " + run.at("diagnostics").dump());
    const auto& node = named(run.at("nodes"), "id", node_id.to_string());
    const auto& image = output(node, "image");
    const int expected = frame % 2 == 1 ? 7 : 31;
    require(image.at("frame").at("source") == source.to_string() && image.at("frame").at("sequence") == std::to_string(frame)
        && image.at("width") == 2 && image.at("height") == 2 && image.at("current_frame") == "camera"
        && image.at("samples").at("minimum") == expected && image.at("samples").at("maximum") == expected
        && !image.at("captured_at_unix_ns").is_null() && output(node, "frame_number") == std::to_string(frame),
        "Frame identity, time or 2x2 pixel values did not match the simulated camera: " + image.dump());
}
#ifdef VISIONPRO_TEST_PYTHON
struct LoopbackPeer {
    QProcess process;
    int port;

    explicit LoopbackPeer(bool plc, bool record_tcp = false, bool inject_faults = true)
    {
        QStringList arguments{QStringLiteral("-u"), QStringLiteral("-B"), QStringLiteral(VISIONPRO_TEST_PEER),
            QStringLiteral("--protocol"), plc ? QStringLiteral("modbus") : QStringLiteral("tcp")};
        if (record_tcp) { arguments << QStringLiteral("--record-tcp"); }
        if (plc) {
            if (inject_faults) {
                arguments << QStringLiteral("--fault") << QStringLiteral("unknown-exception")
                          << QStringLiteral("--fault") << QStringLiteral("lost-ack");
            }
            arguments << QStringLiteral("--counts-on-stdin");
        }
        process.start(QStringLiteral(VISIONPRO_TEST_PYTHON), arguments);
        require(process.waitForStarted(5000), "Could not launch the loopback peer: " + process.errorString().toStdString());
        bool valid{};
        port = line().trimmed().toInt(&valid);
        require(valid && port > 0 && port <= 65535, "Invalid loopback peer port.");
    }
    QByteArray line()
    {
        QElapsedTimer elapsed;
        elapsed.start();
        while (!process.canReadLine()) {
            const auto remaining = 5000 - elapsed.elapsed();
            require(remaining > 0 && process.waitForReadyRead(static_cast<int>(remaining)),
                "The loopback peer did not return a complete line.");
        }
        return process.readLine();
    }
    json counts()
    {
        process.write("\n");
        return json::parse(line().toStdString());
    }
    ~LoopbackPeer() { process.kill(); process.waitForFinished(3000); }
};

// Compare the preview and the real loopback transcript for operator-entered text and hex.
void check_debug_wire_bytes(Solution draft, const ToolRegistry& registry)
{
    LoopbackPeer peer(false, true);
    ResourceDefinition def{take(IdFactory::generate<ResourceId>()), "debug peer", ResourceKind::Device,
        DeviceResource{take(SchemaIdFactory::parse<SchemaId>("visionpro.tcp")),
            take(communication_config("127.0.0.1", peer.port, 255, CommunicationSettings{}, {}, std::vector<std::uint8_t>{0xfa}))}};
    draft.resources.push_back(def);
    QTemporaryDir dir;
    const auto path=std::filesystem::path(dir.path().toStdWString());
    take(write_new_solution(path,draft));
    EditorWindow editor(draft,registry);
    editor.open_document(path);
    require(QTest::qWaitFor([&]{return !editor.file_busy();}),"Could not open saved solution.");
    editor.show(); action(editor,"communicationManagement").trigger();
    auto* manager=editor.findChild<QDialog*>("communicationManagementDialog");
    auto* resources=manager->findChild<QTreeWidget*>("solutionResourceTree");
    resources->setCurrentItem(resources->findItems("debug peer",Qt::MatchExactly|Qt::MatchRecursive).value(0));
    auto* open=manager->findChild<QPushButton*>("openCommunicationDebug");
    require(QTest::qWaitFor([&]{return open->isEnabled();}),"Connected endpoint never became available for manual I/O.");
    open->click();
    QWidget* dialog=nullptr;
    require(QTest::qWaitFor([&]{dialog=manager->findChild<QWidget*>("communicationDebugDialog");return dialog && dialog->isVisible();}),
        "The device manager did not show its communication console.");
    auto* payload = dialog->findChild<QPlainTextEdit*>("debugPayload");
    auto* encoding = dialog->findChild<QComboBox*>("debugEncoding");
    auto* ending = dialog->findChild<QComboBox*>("debugEnding");
    auto* execute = dialog->findChild<QPushButton*>("debugExecute");
    auto* clear = dialog->findChild<QPushButton*>("debugClear");
    auto* preview = dialog->findChild<QPlainTextEdit*>("debugWirePreview");
    auto* result = dialog->findChild<QLabel*>("debugCommandResult");
    auto* tabs = dialog->findChild<QTabWidget*>("communicationDataTabs");
    require(payload && encoding && ending && execute && clear && preview && result, "Live send controls unavailable.");
    require(tabs && execute->isVisible() && execute->isEnabled(), "Manual send did not open on the connected endpoint.");
    encoding->setCurrentIndex(1);
    payload->setPlainText("00 ZZ"); execute->click();
    tabs->setCurrentIndex(0);
    require(clear->isVisible(), "The receive monitor did not expose its clear action.");
    clear->click();
    require(result->text().contains(QStringLiteral("十六进制")), "Invalid hex was accepted by the console.");
    tabs->setCurrentIndex(1);
    ending->setCurrentIndex(3); encoding->setCurrentIndex(0);
    payload->setPlainText(QStringLiteral("工件=甲"));
    auto* sent = dialog->findChild<QPlainTextEdit*>("debugSentRecords");
    require(sent && sent->toPlainText().isEmpty(), "A preview or rejected input appeared as an actual send.");
    require(preview->toPlainText() == QStringLiteral("E5 B7 A5 E4 BB B6 3D E7 94 B2 0D 0A"),
        "Raw UTF-8 preview did not match the requested bytes.");
    execute->click();
    require(QTest::qWaitFor([&] { return result->text().contains(QStringLiteral("已发送 12")); }), "Raw console write failed.");
    require(QTest::qWaitFor([&] { return sent->toPlainText().contains(QStringLiteral("工件=甲\\r\\n")); }),
        "The device send history did not show the actual payload with its line ending.");
    auto* hex = dialog->findChild<QCheckBox*>("debugSentHex");
    require(hex && hex->isVisible(), "Missing send display format.");
    hex->click();
    require(sent->toPlainText().contains(preview->toPlainText()) && encoding->currentIndex() == 0,
        "The display format changed the send encoding or did not match the bytes sent.");
    hex->click();
    const auto screenshots = qEnvironmentVariable("VISIONPRO_COMM_SCREENSHOTS");
    if (!screenshots.isEmpty()) {
        QDir folder(screenshots);
        require(folder.mkpath(".") && manager->grab().save(folder.filePath("debug.png")), "Could not save the debug screenshot.");
    }
    // In raw mode the supplied four prefix bytes are part of the typed message.
    auto* clear_sent = dialog->findChild<QPushButton*>("debugClearSent");
    require(clear_sent && clear_sent->isVisible(), "Missing send history clear command.");
    clear_sent->click();
    require(sent->toPlainText().isEmpty() && payload->toPlainText() == QStringLiteral("工件=甲"), "Clear changed the send draft.");
    ending->setCurrentIndex(0); encoding->setCurrentIndex(1);
    payload->setPlainText(QStringLiteral("00 00 00 08 e5 b7 a5 e4 bb b6 3D 00"));
    require(preview->toPlainText() == QStringLiteral("00 00 00 08 E5 B7 A5 E4 BB B6 3D 00"),
        "Raw mode appended a prefix or receive delimiter.");
    execute->click();
    require(QTest::qWaitFor([&] { return result->text().contains(QStringLiteral("已发送 12")); }), "Raw console write failed.");
    manager->findChild<QPushButton*>("disconnectSolutionDevice")->click();
    require(QTest::qWaitFor([&]{return !open->isEnabled();}),"Manual disconnect did not retire debug endpoint.");
    manager->close();
    std::string observed;
    for(const auto& block:json::parse(peer.line().toStdString())) observed+=block.get<std::string>();
    require(observed=="e5b7a5e4bbb63de794b20d0a00000008e5b7a5e4bbb63d00",
        "Peer received an unexpected extra frame or a different console payload.");
}



#endif
template<SchemaIdentity Id> Id key(std::string_view text)
{ return take(SchemaIdFactory::parse<Id>(text)); }

const Binding* binding_for(const ControlGraphModel& model, NodeId node, const InputId& target)
{
    const auto* selected = find_node(model.draft().workflows.front(), node);
    if (!selected) { return nullptr; }
    const auto binding = std::ranges::find(selected->bindings, BindingTarget{target}, &Binding::target);
    return binding == selected->bindings.end() ? nullptr : &*binding;
}

QString exercise_dialog(QWidget& inspector, QPushButton& start, std::initializer_list<DialogStep> steps,
    Qt::Key final_key = Qt::Key_unknown)
{
    if (auto* scroll = inspector.findChild<QScrollArea*>()) { scroll->ensureWidgetVisible(&start); }
    const auto* next = steps.begin();
    QString stalled_at;
    QTimer poll;
    QTimer timeout;
    timeout.setSingleShot(true);
    QObject::connect(&timeout, &QTimer::timeout, [&] {
        poll.stop();
        if (const auto* modal = QApplication::activeModalWidget()) { stalled_at = modal->windowTitle(); }
        for (auto* window : QApplication::topLevelWidgets()) {
            if (auto* dialog = qobject_cast<QDialog*>(window); dialog && dialog->isVisible() && dialog->isModal()) {
                dialog->reject();
            }
        }
    });
    QObject::connect(&poll, &QTimer::timeout, [&] {
        auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
        if (!dialog || next == steps.end()) { return; }
        if (auto* button = (*next)(*dialog)) {
            ++next;
            if (next == steps.end() && final_key != Qt::Key_unknown) {
                QTimer::singleShot(0, dialog, [dialog, final_key] {
                    QTest::keyClick(dialog->focusWidget() ? dialog->focusWidget() : dialog, final_key);
                });
            } else {
                QTimer::singleShot(0, button, [button] { QTest::mouseClick(button, Qt::LeftButton); });
            }
        }
    });
    poll.start(10);
    timeout.start(5000);
    QTest::mouseClick(&start, Qt::LeftButton);
    if (next == steps.end() && timeout.isActive()) { return {}; }
    return QStringLiteral("Stopped at dialog step %1 of %2 (%3).")
        .arg(next - steps.begin() + 1).arg(steps.size()).arg(stalled_at);
}

EditorInspector& properties(EditorWindow& window)
{
    window.findChild<QAction*>(QStringLiteral("showProperties"))->trigger();
    auto* dialog = window.findChild<QDialog*>(QStringLiteral("propertiesDialog"));
    if (dialog && dialog->isVisible() && !dialog->isModal()) {
        for (auto* widget : dialog->findChildren<QWidget*>()) {
            if (auto* inspector = dynamic_cast<EditorInspector*>(widget)) { return *inspector; }
        }
    }
    throw std::runtime_error("The modeless properties dialog must contain the active inspector.");
}

NodeResult result_for(const RunHandle& run, const NodeId& node)
{
    const auto progress = take(run.inspect());
    const auto found = std::ranges::find(progress.nodes, node, &RunNodeProgress::node);
    if (found == progress.nodes.end() || !found->invocation) { throw std::runtime_error("Missing invocation"); }
    return take(run.lookup(*found->invocation)).value();
}


Solution plc_fixture()
{
    auto draft = take(make_empty_solution("PLC 测试"));
    auto& flow = draft.workflows.front();
    const auto id = take(IdFactory::generate<NodeId>());
    namespace fmt = tools::formatting;
    flow.nodes.push_back({id, "格式化", ToolConfiguration{key<ToolTypeId>(fmt::tool_id), fmt::version},
        {{key<ParameterId>("settings"), {take(fmt::encode({{fmt::Row{{std::string("OK")}}}}))}}}});
    flow.entries = {id};
    draft.resources.push_back({take(IdFactory::generate<ResourceId>()), "PLC", ResourceKind::Device,
        DeviceResource{key<SchemaId>("visionpro.modbus.tcp"),
            take(communication_config("127.0.0.1", 502, 1, CommunicationSettings{false, false}))}});
    return draft;
}

class DeviceRuntimeTests final : public QObject {
    Q_OBJECT
private slots:
    void configures_and_acquires_saved_camera();
    void configures_and_arms_saved_camera();
    void displays_background_plc_polling_without_extra_reads();
    void keeps_plc_receipt_with_original_address();
    void tracks_queue_message_across_eviction();
    void reopens_controller_console_with_io4_high();
    void starts_and_stops_plc_event_replies_from_management();
    void sends_load_notice_only_for_installed_documents();
    void binds_camera_trigger_and_frame_as_one_edit();
    void compares_debug_preview_with_wire_bytes();
};

void DeviceRuntimeTests::configures_and_acquires_saved_camera()
{
    try {
        QTemporaryDir scratch;
        QVERIFY(scratch.isValid());
        const auto sample = fs::path(VISIONPRO_CAMERA_DIRECTORY);
        const auto saved = fs::path(scratch.path().toStdU16String()) / "camera acquisition";
        const auto registry = take(app::make_production_tool_registry());
        const auto document = take(load_solution(sample, registry));
        const auto& flow = document.solution().workflows.front();
        const auto node_id = flow.entries.front();
        EditorWindow window(document.solution(), registry);
        window.show();
        window.open_document(sample);
        wait_for_file(window);
        QVERIFY(scene(window).select_workflow(flow.id));
        QVERIFY(scene(window).reveal_node(node_id));
        action(window,"showProperties").trigger();
        auto* tabs = window.findChild<QTabBar*>("moduleConfigTabs");
        QVERIFY(tabs && tabs->count() == 1 && !tabs->isVisible());
        QCOMPARE(tabs->tabText(0), QStringLiteral("基本参数"));
        QLabel* shared = nullptr;
        QTRY_VERIFY((shared = window.findChild<QLabel*>("sourceSharedAcquisition")) && shared->isVisible() &&
            shared->text().contains(QStringLiteral("硬触发")));
        auto* manage = window.findChild<QToolButton*>("openSourceCameraManager");
        QVERIFY(manage);
        manage->click();
        auto* manager = window.findChild<QDialog*>("cameraManagementDialog");
        QVERIFY(manager && manager->isVisible());
        auto* camera_tree = manager->findChild<QTreeWidget*>("solutionResourceTree");
        const auto linked_camera = QString::fromStdString(flow.nodes.front().resources.front().resource.id.to_string());
        QVERIFY(camera_tree->currentItem() && camera_tree->currentItem()->toolTip(0) == linked_camera);
        action(window, "globalCameraManagement").trigger();
        QVERIFY(window.findChild<QDialog*>("cameraManagementDialog") == manager && camera_tree->currentItem()->toolTip(0) == linked_camera);
        const auto resource = flow.nodes.front().resources.front().resource.id;
        bool device_edited = false;
        QTimer::singleShot(0,manager,[&] {
            auto* modal = qobject_cast<QDialog*>(QApplication::activeModalWidget());
            if (!modal) { return; }
            auto& dialog = *modal;
            auto* name = dialog.findChild<QLineEdit*>(QStringLiteral("cameraDeviceName"));
            auto* adapter = dialog.findChild<QComboBox*>(QStringLiteral("cameraAdapter"));
            auto* serial = dialog.findChild<QLineEdit*>(QStringLiteral("cameraSerial"));
            auto* mode = dialog.findChild<QComboBox*>("cameraAcquisitionMode");
            auto* timeout = dialog.findChild<QSpinBox*>("cameraAcquisitionTimeout");
            auto* device_settings = dialog.findChild<QCheckBox*>("cameraAcquisitionFromDevice");
            auto* reconnect = dialog.findChild<QCheckBox*>("cameraAutoReconnect");
            auto* reconnect_limit = dialog.findChild<QDoubleSpinBox*>("cameraReconnectTimeout");
            auto* exposure_mode=dialog.findChild<QComboBox*>("cameraBaseExposureMode");
            auto* exposure=dialog.findChild<QDoubleSpinBox*>("cameraBaseExposure");
            auto* line=dialog.findChild<QComboBox*>("cameraTriggerLine");
            if (!name || !adapter || !serial || adapter->findData(QStringLiteral("visionpro.camera.mvs")) < 0
                || !mode || !timeout || !device_settings || !device_settings->isChecked()
                || !reconnect || !reconnect_limit || !exposure_mode || !exposure || !line ||
                line->findData("Line1")<0) { dialog.reject(); return; }
            name->setText(QStringLiteral("桌面采集相机"));
            serial->setText(QStringLiteral("SIM-001"));
            mode->setCurrentIndex(mode->findData(static_cast<int>(CameraMode::Hardware)));
            if (!line->isVisible()) { dialog.reject(); return; }
            mode->setCurrentIndex(mode->findData(static_cast<int>(CameraMode::Software)));
            if (line->isVisible()) { dialog.reject(); return; }
            timeout->setValue(1200);
            reconnect->setChecked(true);
            reconnect_limit->setValue(2.5);
            exposure_mode->setCurrentIndex(static_cast<int>(CameraControlMode::Fixed));
            exposure->setValue(1000.0); line->setCurrentIndex(line->findData("Line1"));
            device_edited = true;
            ok_button(dialog)->click();
        });
        manager->findChild<QPushButton*>("editResourceDefinition")->click();
        QVERIFY(device_edited);
        manager->close();
        QCOMPARE(find_node(*find_workflow(window.draft(), flow.id), node_id)->resources.front().resource.id, resource);
        QTRY_VERIFY(!window.findChild<QWidget*>("source_timeout_ms"));
        QVERIFY(!window.findChild<QComboBox*>("source_mode"));
        QTRY_VERIFY((shared = window.findChild<QLabel*>("sourceSharedAcquisition")) && shared->isVisible() &&
            shared->text().contains(QStringLiteral("软触发")) && shared->text().contains("1200"));
        window.transfer_document(saved, SolutionTransfer::SaveAs);
        wait_for_file(window);
        window.open_document(saved);
        wait_for_file(window);
        const auto& resources = window.draft().resources;
        const auto selected = std::ranges::find(resources, resource, &ResourceDefinition::id);
        QVERIFY(selected != resources.end());
        QCOMPARE(QString::fromStdString(selected->name), QStringLiteral("桌面采集相机"));
        QCOMPARE(take(camera_serial(*selected)), "SIM-001");
        const auto* saved_node = find_node(*find_workflow(window.draft(), flow.id), node_id);
        QCOMPARE(saved_node->resources.front().resource.id, resource);
        const auto device_settings = take(camera_acquisition_settings(*selected));
        QVERIFY(device_settings && device_settings->mode == CameraMode::Software);
        QCOMPARE(device_settings->timeout.count(), 1200);
        const auto connection = take(camera_connection_settings(*selected));
        QVERIFY(connection && connection->enabled && connection->auto_reconnect);
        QCOMPARE(connection->reconnect_timeout.count(), 2500);
        const auto base=take(camera_base_settings(*selected));
        QVERIFY(base && base->exposure.mode==CameraControlMode::Fixed && base->exposure.value==1000.0 &&
            base->gain.mode==CameraControlMode::Current && base->trigger_line=="Line1");
        QVERIFY(scene(window).select_workflow(flow.id));
        const auto desktop = complete_editor_run(window, "runWorkflow");
        const auto cli = run_cli(saved, flow.id);
        for (const auto* report : {&desktop, &cli}) {
            check_camera_frame(*report, node_id, resource, 1);
            QVERIFY(output(named(report->at("nodes"), "id", node_id.to_string()), "serial") == "SIM-001");
        }
        QVERIFY(scene(window).reveal_node(node_id));
        window.findChild<QTabBar*>("workspaceOutputTabs")->setCurrentIndex(1);
        auto* results = window.findChild<QTreeWidget*>("moduleOutputTree");
        const auto rows = [&](const QString& name) { return results->findItems(name, Qt::MatchExactly | Qt::MatchRecursive); };
        QTRY_COMPARE(rows(QStringLiteral("帧号")).size(), 1);
        auto* frame_row = rows(QStringLiteral("帧号")).front();
        QCOMPARE(frame_row->data(0, Qt::UserRole).toString(), QStringLiteral("camera_frame_number"));
        QCOMPARE(frame_row->text(1), QStringLiteral("1"));
        QCOMPARE(rows(QStringLiteral("丢包数")).front()->text(1), QStringLiteral("设备未提供"));
        QCOMPARE(rows(QStringLiteral("相机获取失败次数")).front()->text(1), QStringLiteral("0"));
        QVERIFY(rows(QStringLiteral("设备原始帧号")).empty());
        auto* workspace = window.findChild<WorkspaceResults*>();
        QVERIFY(workspace);
        workspace->set_resource(window.findChild<RunController*>(), resource);
        auto* result_tabs = window.findChild<QTabBar*>("workspaceResultTabs");
        QTRY_COMPARE(result_tabs->tabText(0), QStringLiteral("常用参数"));
        QCOMPARE(window.findChild<QTabBar*>("workspaceOutputTabs")->tabText(0),QStringLiteral("全局图像"));
        auto* camera = window.findChild<QTreeWidget*>("resourceResultTable");
        QTRY_VERIFY(camera->topLevelItemCount() >= 3);
        QCOMPARE(camera->topLevelItem(0)->text(1), QStringLiteral("1000"));
        auto* frames = window.findChild<QTreeWidget*>("resourceHistoryTable");
        QCOMPARE(frames->topLevelItemCount(), 1);
        QCOMPARE(frames->topLevelItem(0)->text(1), QStringLiteral("1"));
        workspace->set_resource(nullptr);
        auto* run_dock = window.findChild<QDockWidget*>("runDock");
        run_dock->show();
        const auto* details = window.findChild<QPlainTextEdit*>("runDetails");
        QTRY_VERIFY(details->toPlainText().contains(QStringLiteral("相机采集诊断")));
        QVERIFY(details->toPlainText().contains(QStringLiteral("设备原始帧号 = 1")));
        run_dock->hide();
        action(window,"showProperties").trigger();
        QComboBox* input_mode = nullptr;
        QTRY_VERIFY((input_mode = window.findChild<QComboBox*>("source_camera_input")) && input_mode->isVisible());
        const int delivered = input_mode->findData("Delivered");
        QVERIFY(delivered >= 0);
        input_mode->setCurrentIndex(delivered);
        emit input_mode->activated(delivered);
        QPushButton* bind = nullptr;
        QTRY_VERIFY((bind=window.findChild<QPushButton*>("createSourceFlowInput")) && bind->isVisible());
        bind->click();
        bool picked = false;
        QTimer::singleShot(0,&window,[&] {
            auto* modal = qobject_cast<QDialog*>(QApplication::activeModalWidget());
            if (!modal) { return; }
            auto* options = modal->findChild<QComboBox*>();
            if (modal->objectName() != "deliveredDebugFrame" || !options || !options->count()
                || !options->currentText().contains(QString::fromStdString(resource.to_string()))) { modal->reject(); return; }
            picked = true;
            modal->accept();
        });
        const auto debug = complete_editor_run(window, "debugSelectedNode");
        QVERIFY(picked);
        check_camera_frame(debug,node_id,resource,1);
        action(window,"globalCameraManagement").trigger();
        auto* device_dialog=window.findChild<QDialog*>("cameraManagementDialog");
        QVERIFY(device_dialog);
        auto* camera_list=device_dialog->findChild<QTreeWidget*>("solutionResourceTree");
        auto entries=camera_list->findItems(QStringLiteral("桌面采集相机"),Qt::MatchExactly|Qt::MatchRecursive);
        QVERIFY(entries.size()==1); camera_list->setCurrentItem(entries.front());
        auto* shot=device_dialog->findChild<QPushButton*>("cameraTestShot");
        auto* view=device_dialog->findChild<QLabel*>("cameraPreviewImage");
        auto* note=device_dialog->findChild<QLabel*>("cameraPreviewStatus");
        auto* origin=device_dialog->findChild<QLabel*>("cameraFrameOrigin");
        QVERIFY(shot && view && note && origin);
        for (auto* book : device_dialog->findChildren<QTabWidget*>()) {
            for (int i=0;i<book->count();++i) { if (book->tabText(i)==QStringLiteral("试拍与画面")) { book->setCurrentIndex(i); } }
        }
        QTRY_VERIFY(shot->isVisible() && shot->isEnabled()); shot->click();
        QTRY_VERIFY(!view->pixmap().isNull() && origin->text().contains(QStringLiteral("采集时间")));
        const auto captured_origin = origin->text();
        const auto captured_status=note->text();
        QVERIFY(captured_status.contains(QStringLiteral("本次取流 1 张")));
        auto* zoom=device_dialog->findChild<QComboBox*>("cameraPreviewZoom");
        QVERIFY(zoom); zoom->setCurrentIndex(1);
        QCOMPARE(view->pixmap().size(),QSize(2,2));
        QCOMPARE(origin->text(), captured_origin);
        QCOMPARE(note->text(),captured_status);
        zoom->setCurrentIndex(0);
        QVERIFY(view->pixmap().height()>180);
        QCOMPARE(origin->text(), captured_origin);
        QCOMPARE(note->text(),captured_status);
        auto* preview=device_dialog->findChild<QPushButton*>("cameraStartPreview");
        auto* stop=device_dialog->findChild<QPushButton*>("cameraStopPreview");
        QVERIFY(preview && stop); preview->click();
        QTRY_VERIFY(!view->pixmap().isNull() && stop->isEnabled());
        QTRY_VERIFY(camera_list->currentItem()->text(2).startsWith(QStringLiteral("已连接")));
        const auto simulated=simulated_camera();
        auto recover=qScopeGuard([&]{simulated->set_connected(true);});
        simulated->fail_next(1002); // One timeout while the connection remains valid.
        QVERIFY(QTest::qWaitFor([&] { return origin->text().startsWith(QStringLiteral("上一帧")); }));
        QVERIFY(!view->pixmap().isNull() && origin->text().contains(QStringLiteral("采集时间")) &&
            note->text().contains(QStringLiteral("超时")));
        const auto held = origin->text();
        QTRY_VERIFY(!origin->text().isEmpty() && !origin->text().startsWith(QStringLiteral("上一帧")) &&
            !held.endsWith(origin->text()) && !view->pixmap().isNull());
        simulated->set_connected(false);
        QTRY_VERIFY(view->pixmap().isNull() && !stop->isEnabled());
        QVERIFY(origin->text().isEmpty());
        QTRY_VERIFY(camera_list->currentItem()->text(2).startsWith(QStringLiteral("正在重连")) ||
            camera_list->currentItem()->text(2).startsWith(QStringLiteral("未连接")));
        simulated->set_connected(true);
        device_dialog->close();
    } catch (const std::exception& failure) { QFAIL(failure.what()); }
}

void DeviceRuntimeTests::configures_and_arms_saved_camera()
{
    try {
        QTemporaryDir scratch;
        QVERIFY(scratch.isValid());
        const auto sample = fs::path(VISIONPRO_CAMERA_DIRECTORY);
        const auto saved = fs::path(scratch.path().toStdU16String()) / "trigger camera";
        const auto registry = take(app::make_production_tool_registry());
        const auto document = take(load_solution(sample, registry));
        const auto& flow = document.solution().workflows.at(1);
        {
            auto migrated = document.solution();
            auto& entry = migrated.workflows.at(1);
            entry.trigger->camera->settings_from_device = true;
            entry.trigger->camera->mode = CameraMode::Single;
            entry.trigger->camera->timeout_ms = 1000;
            std::get<DeviceResource>(migrated.resources.front().location).configuration =
                take(camera_device_config("SIM-001", 0, CameraAcquisitionSettings{CameraMode::Software, std::chrono::milliseconds{1730}}));
            CameraTriggerEditor edit(nullptr, migrated, entry);
            const auto* mode = edit.findChild<QComboBox*>("triggerCameraMode");
            const auto* timeout = edit.findChild<QSpinBox*>("triggerCameraTimeout");
            QVERIFY(mode && !mode->isEnabled() && mode->currentData().toInt() == static_cast<int>(CameraMode::Software));
            QVERIFY(timeout && !timeout->isEnabled() && timeout->value() == 1730);
            QVERIFY(take(edit.binding()) == *entry.trigger->camera);
        }
        EditorWindow window(document.solution(), registry);
        window.show();
        window.open_document(sample);
        wait_for_file(window);
        QVERIFY(scene(window).select_workflow(flow.id));
        QTRY_VERIFY(inspector_button(window, "editWorkflowTrigger", {})
            && inspector_button(window, "editWorkflowTrigger", {})->text() == QString::fromUtf8(flow.trigger->source.text()));
        drive_dialog(window, "editWorkflowTrigger", {}, {[](QDialog& dialog) -> QPushButton* {
            auto* source = dialog.findChild<QLineEdit*>(QStringLiteral("triggerSource"));
            auto* input = dialog.findChild<QComboBox*>(QStringLiteral("triggerCameraImage"));
            auto* frame = dialog.findChild<QComboBox*>(QStringLiteral("triggerCameraCoordinate"));
            auto* mode = dialog.findChild<QComboBox*>(QStringLiteral("triggerCameraMode"));
            auto* timeout = dialog.findChild<QSpinBox*>(QStringLiteral("triggerCameraTimeout"));
            if (!source || !input || !frame || !mode || !timeout || mode->isEnabled() || timeout->isEnabled()
                || frame->currentText() != QStringLiteral("camera")
                || mode->currentData().toInt() != static_cast<int>(CameraMode::Hardware) || !input->currentText().contains(QStringLiteral("image"))) { return nullptr; }
            source->setText(QStringLiteral("desktop.camera"));
            return ok_button(dialog);
        }});
        action(window, "globalCameraManagement").trigger();
        auto* manager = window.findChild<QDialog*>("cameraManagementDialog");
        QVERIFY(manager);
        auto* edit_camera = manager->findChild<QPushButton*>("editResourceDefinition");
        QVERIFY(edit_camera && edit_camera->isEnabled());
        const auto edited = exercise_dialog(*manager, *edit_camera, {[](QDialog& dialog) -> QPushButton* {
            auto* timeout = dialog.findChild<QSpinBox*>("cameraAcquisitionTimeout");
            if (!timeout || !timeout->isEnabled()) { return nullptr; }
            timeout->setValue(3000);
            return ok_button(dialog);
        }});
        QVERIFY2(edited.isEmpty(), qPrintable(edited));
        manager->close();
        window.transfer_document(saved, SolutionTransfer::SaveAs);
        wait_for_file(window);
        window.open_document(saved);
        wait_for_file(window);
        QVERIFY(scene(window).select_workflow(flow.id));
        const auto* saved_flow = find_workflow(window.draft(), flow.id);
        QVERIFY(saved_flow && saved_flow->trigger && saved_flow->trigger->camera);
        const auto device = saved_flow->trigger->camera->device;
        QCOMPARE(device, flow.trigger->camera->device);
        QCOMPARE(saved_flow->trigger->source.text(), "desktop.camera");
        QVERIFY(saved_flow->trigger->camera->settings_from_device);
        const auto saved_device = std::ranges::find(window.draft().resources, device, &ResourceDefinition::id);
        QVERIFY(saved_device != window.draft().resources.end());
        const auto acquisition = take(camera_acquisition_settings(*saved_device));
        QVERIFY(acquisition && acquisition->mode == CameraMode::Hardware);
        QCOMPARE(acquisition->timeout.count(), 3000);
        const auto camera = simulated_camera();
        camera->set_periodic_hardware_pulses(false);
        const auto restore = qScopeGuard([&] { camera->set_connected(true); camera->set_periodic_hardware_pulses(true); });
        auto& controller = *window.findChild<RunController*>();
        window.findChild<QDockWidget*>(QStringLiteral("runDock"))->show();
        auto* status = window.findChild<QLabel*>(QStringLiteral("cameraTriggerStatus"));
        QVERIFY(status);
        auto* arm = window.findChild<QAction*>(QStringLiteral("armWorkflowTrigger"));
        QVERIFY(arm);
        QTRY_VERIFY(arm->isEnabled());
        arm->trigger();
        QTRY_VERIFY(status->isVisible() && status->text().startsWith(QStringLiteral("Camera armed")));
        QVERIFY(!window.findChild<QAction*>(QStringLiteral("sendExternalFrame"))->isEnabled());
        const auto devices = controller.existing_device_manager();
        QVERIFY(devices);
        const auto owned = std::ranges::find(window.draft().resources, device, &ResourceDefinition::id);
        QVERIFY(owned != window.draft().resources.end() && devices->status(*owned).phase == DevicePhase::Connected);
        auto debug_draft = window.draft();
        auto changed = std::ranges::find(debug_draft.resources, device, &ResourceDefinition::id);
        std::get<DeviceResource>(changed->location).configuration = take(camera_device_config("SIM-OTHER"));
        const auto& target = debug_draft.workflows.front();
        const RunArguments debug{NodeTarget{target.id, target.nodes.front().id}, {},
            {TriggerKind::Debug, flow.trigger->source}, {}, DebugStatePolicy::IsolatedSession};
        std::optional<Diagnostic> debug_failure;
        const auto watch = QObject::connect(&controller, &RunController::operation_failed,
            [&](const Diagnostic& failure) { debug_failure = failure; });
        controller.start(std::move(debug_draft), {}, debug, {});
        QObject::disconnect(watch);
        QVERIFY(debug_failure && debug_failure->code == ErrorCode::InvalidState && controller.can_stop_trigger(flow.id));
        for (std::size_t i = 1; i <= 2; ++i) {
            QVERIFY(camera->wait_until_armed(std::chrono::steady_clock::now() + std::chrono::seconds(2)));
            camera->pulse();
            QTRY_VERIFY(controller.runs().size() == i && controller.can_start());
        }
        QTRY_VERIFY(status->text().contains(QStringLiteral("received 2 · accepted 2 · rejected 0 · missing 0 · duplicates 0")));
        camera->set_connected(false);
        QTRY_VERIFY(status->text().startsWith(QStringLiteral("Camera stopped · fault")));
        QCOMPARE(controller.runs().size(), 2u);
        QTRY_VERIFY(devices->status(*owned).phase == DevicePhase::Reconnecting);
        camera->set_connected(true);
        QTRY_VERIFY(devices->status(*owned).phase == DevicePhase::Connected);
        QVERIFY(!controller.can_stop_trigger(flow.id));
        camera->pulse();
        QCOMPARE(controller.runs().size(), 2u);
        QTRY_VERIFY(arm->isEnabled());
        arm->trigger();
        QTRY_VERIFY2(status->text().startsWith(QStringLiteral("Camera armed")), qPrintable(status->text()));
        QVERIFY(camera->wait_until_armed(std::chrono::steady_clock::now() + std::chrono::seconds(2)));
        action(window, "cancelWorkflowTrigger").trigger();
        camera->pulse();
        QTRY_VERIFY(status->text().startsWith(QStringLiteral("Camera stopped · received 0 · accepted 0")));
        QCOMPARE(controller.runs().size(), 2u);
        QVERIFY(controller.existing_device_manager() == devices && devices->status(*owned).phase == DevicePhase::Connected);
        const auto& first_input = controller.runs().front().request().inputs();
        const auto frame_input = std::ranges::find_if(first_input, [](const auto& value) { return value.id.text() == "frame"; });
        QVERIFY(frame_input != first_input.end() && frame_input->value.as_int64());
        const auto first = *frame_input->value.as_int64();
        // A suite may already have used SIM-001. Reproduce its physical sequence in the fresh CLI process.
        const auto cli = run_cli(saved, flow.id, {QStringLiteral("--camera-frames"), QString::number(first + 1)}, QStringLiteral("trigger"));
        QVERIFY(cli.at("camera").at("received") == first + 1 && cli.at("camera").at("accepted") == first + 1
            && cli.at("camera").at("rejected") == 0 && cli.at("camera").at("missing") == 0 && cli.at("camera").at("duplicates") == 0);
        for (std::size_t i = 0; i != 2; ++i) {
            const auto number = first + static_cast<std::int64_t>(i);
            const auto& run = controller.runs().at(i);
            QVERIFY(run.request().trigger().source.text() == "desktop.camera" && run.request().correlation()
                && run.request().correlation()->domain().text() == "desktop.camera"
                && run.request().correlation()->key().ends_with("/" + std::to_string(number)));
            const auto& event = cli.at("events").at(static_cast<std::size_t>(number - 1));
            QVERIFY(event.at("frame") == std::to_string(number) && event.at("source") == "desktop.camera");
            check_camera_frame(take(app::summarize_run(run, take(run.inspect()), {})), flow.entries.front(), device, number);
            check_camera_frame(event.at("result"), flow.entries.front(), device, number);
        }
    } catch (const std::exception& failure) { QFAIL(failure.what()); }
}

void DeviceRuntimeTests::displays_background_plc_polling_without_extra_reads()
{
#ifndef VISIONPRO_TEST_PYTHON
    QSKIP("This loopback acceptance test needs Python 3.");
#else
    try {
        LoopbackPeer peer(true, false, false);
        const auto registry = take(app::make_production_tool_registry());
        auto draft = plc_fixture();
        auto resource = std::ranges::find_if(draft.resources, [](const auto& item) {
            auto* device = std::get_if<DeviceResource>(&item.location);
            return device && device->adapter.text() == "visionpro.modbus.tcp";
        });
        QVERIFY(resource != draft.resources.end());
        resource->name = "Polling PLC";
        const auto address_id = take(IdFactory::generate<PlcAddressId>());
        const std::vector<PlcAddressItem> addresses{{address_id, "轮询寄存器", PlcFunction::ReadHolding, 16, {}, 2000, true}};
        std::get<DeviceResource>(resource->location).configuration = take(communication_config(
            "127.0.0.1", peer.port, 7, CommunicationSettings{false, false}, addresses));
        const EventColumn value_field{take(SchemaIdFactory::parse<FieldId>("sampled_value")),"本次实际读值",EventColumnType::Int64,{},PlcByteSlice{0,2}};
        draft.communication_events.push_back({take(IdFactory::generate<CommunicationEventId>()),"离线核对",true,resource->id,
            PlcPollEvent{address_id,{},{value_field}},{{draft.workflows.front().id}}});
        QTemporaryDir scratch;
        QVERIFY(scratch.isValid());
        const auto package = fs::path(scratch.path().toStdU16String());
        take(write_new_solution(package, draft));
        EditorWindow window(draft, registry);
        window.show();
        window.open_document(package);
        wait_for_file(window);
        action(window, "communicationManagement").trigger();
        auto* dialog = window.findChild<QDialog*>("communicationManagementDialog");
        QVERIFY(dialog);
        auto* tree = dialog->findChild<QTreeWidget*>("solutionResourceTree");
        auto* results = dialog->findChild<QTreeWidget*>("plcPollResults");
        auto* refresh = dialog->findChild<QPushButton*>("refreshResources");
        auto* connect = dialog->findChild<QPushButton*>("connectSolutionDevice");
        auto* disconnect = dialog->findChild<QPushButton*>("disconnectSolutionDevice");
        QVERIFY(tree && results && refresh && connect && disconnect);
        tree->setCurrentItem(tree->findItems("Polling PLC", Qt::MatchExactly | Qt::MatchRecursive).value(0));
        refresh->click();
        QVERIFY(results->isVisible());
        QCOMPARE(results->topLevelItemCount(),1);
        QTRY_VERIFY(connect->isEnabled());
        const auto* unread = results->topLevelItem(0);
        QVERIFY(unread && unread->text(2).contains(QStringLiteral("未读")) && unread->text(3) == QStringLiteral("—"));
        QVERIFY(peer.counts() == json::array({0,0}));
        connect->click();
        QVERIFY(QTest::qWaitFor([&] { return peer.counts() == json::array({1,1}); }, 6000));
        const auto manager = window.findChild<RunController*>()->existing_device_manager();
        QVERIFY(manager);
        auto reads = [&]() {
            const auto records = manager->poll_status(*resource);
            return records.empty() ? std::uint64_t{} : records.front().reads;
        };
        QTRY_COMPARE(reads(), std::uint64_t{1});
        refresh->click();
        QTRY_VERIFY(results->topLevelItem(0) && results->topLevelItem(0)->text(2) == QStringLiteral("在线"));
        QCOMPARE(results->topLevelItem(0)->text(3),QStringLiteral("0")); // Zero is an actual reply.
        QCOMPARE(results->topLevelItem(0)->text(4),QStringLiteral("1"));
        QCOMPARE(results->topLevelItem(0)->text(5),QStringLiteral("1"));
        for (int i = 0; i < 3; ++i) { refresh->click(); }
        QVERIFY(peer.counts() == json::array({1,1}));
        auto* debug=dialog->findChild<QPushButton*>("openCommunicationDebug");
        QVERIFY(debug && debug->isEnabled());debug->click();
        auto* tabs = dialog->findChild<QTabWidget*>("communicationDataTabs");
        QVERIFY(tabs && tabs->currentIndex() == 1);
        tabs->setCurrentIndex(0);
        QTRY_VERIFY(dialog->findChild<QTreeWidget*>("debugRecords"));
        auto* records=dialog->findChild<QTreeWidget*>("debugRecords");
        QVERIFY(QTest::qWaitFor([&] { return peer.counts() == json::array({1,2}); }, 6000));
        QTRY_COMPARE(reads(), std::uint64_t{2});
        refresh->click();
        QTRY_VERIFY(results->topLevelItem(0) && results->topLevelItem(0)->text(4) == QStringLiteral("2"));
        QCOMPARE(results->topLevelItem(0)->text(5),QStringLiteral("1")); // Duplicate suppressed.
        auto received=[&]() -> QTreeWidgetItem* {
            for(int i=0;i<records->topLevelItemCount();++i){
                auto* row=records->topLevelItem(i);
                if(row->text(2)==QStringLiteral("接收") && row->text(3)==QStringLiteral("完整报文"))return row;
            }
            return nullptr;
        };
        QTRY_VERIFY(received());records->setCurrentItem(received());
        auto* analyze=dialog->findChild<QPushButton*>("debugPreviewEvent");
        QVERIFY(analyze && analyze->isEnabled());
        bool preview_ok=false;
        QTimer::singleShot(0,dialog,[&] {
            auto* preview=qobject_cast<QDialog*>(QApplication::activeModalWidget());
            if(!preview)return;
            if(auto* report=preview->findChild<QPlainTextEdit*>())preview_ok=report->toPlainText().contains(QStringLiteral("本次实际读值 = 0"));
            preview->reject();
        });
        analyze->click();QVERIFY(preview_ok);
        disconnect->click();
        QTRY_COMPARE(manager->status(*resource).phase,DevicePhase::Disabled);
        QTRY_VERIFY(results->topLevelItem(0) && results->topLevelItem(0)->text(2).contains(QStringLiteral("离线")));
        refresh->click();
        QVERIFY(peer.counts() == json::array({1,2}));
    } catch (const std::exception& e) { QFAIL(e.what()); }
#endif
}

void DeviceRuntimeTests::keeps_plc_receipt_with_original_address()
{
#ifndef VISIONPRO_TEST_PYTHON
    QSKIP("This loopback acceptance test needs Python 3.");
#else
    try {
        LoopbackPeer peer(true, false, false);
        auto draft = plc_fixture();
        const std::vector<PlcAddressItem> addresses{
            {take(IdFactory::generate<PlcAddressId>()), "入口", PlcFunction::ReadHolding, 16},
            {take(IdFactory::generate<PlcAddressId>()), "出口", PlcFunction::ReadHolding, 17}};
        std::get<DeviceResource>(draft.resources.back().location).configuration = take(communication_config(
            "127.0.0.1", peer.port, 7, CommunicationSettings{false, false}, addresses));
        QTemporaryDir scratch;
        QVERIFY(scratch.isValid());
        const auto package = fs::path(scratch.path().toStdU16String());
        take(write_new_solution(package, draft));
        EditorWindow window(draft, take(app::make_production_tool_registry()));
        window.show();
        window.open_document(package);
        wait_for_file(window);
        action(window, "communicationManagement").trigger();
        auto* panel = window.findChild<QDialog*>("communicationManagementDialog");
        QVERIFY(panel);
        auto* open = panel->findChild<QPushButton*>("openCommunicationDebug");
        auto* connect = panel->findChild<QPushButton*>("connectSolutionDevice");
        auto* feedback = panel->findChild<QLabel*>("deviceCommandFeedback");
        QVERIFY(open && connect && feedback);
        QTRY_VERIFY(connect->isEnabled());
        connect->click();
        QTRY_VERIFY(open->isEnabled() && feedback->text().contains(QStringLiteral("已受理")));
        open->click();
        QTRY_VERIFY(panel->findChild<QComboBox*>("debugPlcAddress"));
        auto* address = panel->findChild<QComboBox*>("debugPlcAddress");
        auto* result = panel->findChild<QLabel*>("debugCommandResult");
        auto* execute = panel->findChild<QPushButton*>("debugExecute");
        QVERIFY(result && execute && execute->isEnabled());
        execute->click();
        QTRY_VERIFY(result->text().contains(QStringLiteral("本次读到")));
        const auto receipt = result->text();
        QVERIFY(receipt.contains("PLC") && receipt.contains(QStringLiteral("入口")) && receipt.contains(QStringLiteral("读一次")));
        address->setCurrentIndex(1);
        QVERIFY(result->text().startsWith(QStringLiteral("上一操作")) && result->text().contains(receipt));
        auto* refresh = panel->findChild<QPushButton*>("refreshResources");
        QVERIFY(refresh);
        refresh->click();
        QVERIFY(feedback->text().contains("PLC") && feedback->text().contains(QStringLiteral("已受理")));
        QVERIFY(peer.counts() == json::array({1,1}));
    } catch (const std::exception& e) { QFAIL(e.what()); }
#endif
}

void DeviceRuntimeTests::tracks_queue_message_across_eviction()
{
    try {
        namespace sd = tools::send_data;
        auto draft = take(make_empty_solution("队列预览"));
        const auto queue = take(IdFactory::generate<QueueId>());
        const auto field = key<FieldId>("count");
        const auto schema = take(DataType::record(key<SchemaId>("test.measurement"), 1, {{field, DataType::integer()}}));
        draft.queues.push_back({queue, "检测值", schema, 2, QueueOverflowPolicy::DropOldest,
            {EmptyQueuePolicy::Fail, 1, QueueConsumerPolicy::SingleConsumer, QueueBatchPolicy::UpToLimit}});
        sd::Configuration config;
        config.destination = sd::Destination::Queue;
        config.queue_schema = schema;
        config.rows = {{key<InputId>("data.count"), DataType::integer(), field}};
        auto& flow = draft.workflows.front();
        const auto input = key<InputId>("threshold");
        flow.interface.inputs.push_back({input, "检测值", DataType::integer(), false, ConfigValue::integer(0)});
        Node sender{take(IdFactory::generate<NodeId>()), "发送", ToolConfiguration{key<ToolTypeId>(sd::tool_id), 1, {queue}},
            {{key<ParameterId>(sd::settings_id), {take(sd::encode(config))}},
             {config.rows[0].id, {ScopedInputReference{flow.id, {}, input, {}}}, BindingCardinality::SingleSource,
                ConversionKind::WrapOptional, {sd::accepted_absence(config.ignore_invalid)}}}};
        flow.nodes = {sender};
        flow.entries = {sender.id};
        EditorWindow window(draft, take(app::make_production_tool_registry()));
        window.show();
        complete_editor_run(window, "runWorkflow", 11);
        complete_editor_run(window, "runWorkflow", 22);
        auto* controller = window.findChild<RunController*>();
        auto* results = window.findChild<WorkspaceResults*>();
        QVERIFY(controller && results);
        results->set_resource(controller, queue);
        results->image_tabs()->setCurrentIndex(1);
        auto* current = window.findChild<QTreeWidget*>("resourceResultTable");
        auto* history = window.findChild<QTreeWidget*>("resourceHistoryTable");
        auto* summary = window.findChild<QTreeWidget*>("moduleOutputTree");
        auto* origin = window.findChild<QLabel*>("moduleOutputOrigin");
        QVERIFY(current && history && summary && origin);
        const auto detail = [summary](const QString& name) {
            const auto* item = summary->findItems(name, Qt::MatchExactly).value(0);
            return item ? item->text(1) : QString{};
        };
        QTRY_COMPARE(current->topLevelItemCount(), 2);
        QCOMPARE(history->topLevelItemCount(), 2);
        current->setCurrentItem(current->topLevelItem(1));
        const auto second = current->currentItem()->text(0);
        QVERIFY(origin->isVisible() && origin->text().contains("当前待取"));
        QCOMPARE(detail("消息序号"), second);
        QCOMPARE(detail("count"), QStringLiteral("22"));
        QCOMPARE(detail("队列位置"), QStringLiteral("2"));
        const auto shared = take(controller->shared_preview());
        QVERIFY(shared);
        QCOMPARE(second, QString::number(take(shared->data->preview(queue)).messages.at(1).sequence));
        for (int column = 0; column < 3; ++column) {
            QCOMPARE(current->currentItem()->text(column), history->topLevelItem(0)->text(column));
        }
        results->result_tabs()->setCurrentIndex(1);
        history->setCurrentItem(history->topLevelItem(1));
        QCOMPARE(detail("消息序号"), QStringLiteral("1"));
        QVERIFY(detail("消息").contains("count=11"));
        complete_editor_run(window, "runWorkflow", 33);
        QTRY_COMPARE(history->topLevelItemCount(), 3);
        QCOMPARE(history->currentItem(), history->topLevelItem(2));
        QVERIFY(origin->text().contains("历史观察"));
        QCOMPARE(detail("消息序号"), QStringLiteral("1"));
        QVERIFY(detail("消息").contains("count=11"));
        results->result_tabs()->setCurrentIndex(0);
        QCOMPARE(current->currentItem(), current->topLevelItem(0));
        QCOMPARE(current->currentItem()->text(0), second);
        QCOMPARE(detail("消息序号"), second);
        QCOMPARE(detail("队列位置"), QStringLiteral("1"));
        QCOMPARE(history->topLevelItem(1)->text(0), second);
        current->setCurrentItem(current->topLevelItem(1));
        QCOMPARE(detail("消息序号"), QStringLiteral("3"));
        QCOMPARE(detail("count"), QStringLiteral("33"));
        results->result_tabs()->setCurrentIndex(1);
        QCOMPARE(detail("消息序号"), QStringLiteral("1"));
        QVERIFY(detail("消息").contains("count=11"));
        results->result_tabs()->setCurrentIndex(0);
        QCOMPARE(detail("count"), QStringLiteral("33"));
        const auto preview = take(shared->data->preview(queue));
        QCOMPARE(preview.received, std::uint64_t{0});
        QCOMPARE(preview.dropped_oldest, std::uint64_t{1});
        current->setCurrentItem(current->topLevelItem(0));
        complete_editor_run(window, "runWorkflow", 44);
        QTRY_COMPARE(history->topLevelItemCount(), 4);
        QVERIFY(current->selectedItems().isEmpty());
        QCOMPARE(summary->topLevelItemCount(), 0);
        QVERIFY(origin->text().contains("消息 2 已移出队列"));
        results->result_tabs()->setCurrentIndex(1);
        QCOMPARE(detail("消息序号"), QStringLiteral("1"));
        results->result_tabs()->setCurrentIndex(0);
        QVERIFY(origin->text().contains("消息 2 已移出队列"));
        current->setCurrentItem(current->topLevelItem(0));
        QCOMPARE(detail("count"), QStringLiteral("33"));
        QVERIFY(!origin->text().contains("已移出"));
        results->result_tabs()->setCurrentIndex(1);
        results->clear_records();
        QCOMPARE(summary->topLevelItemCount(), 0);
        QCOMPARE(take(shared->data->preview(queue)).messages.size(), std::size_t{2});
    } catch (const std::exception& e) { QFAIL(e.what()); }
}

void DeviceRuntimeTests::reopens_controller_console_with_io4_high()
{
    const auto registry=take(app::make_production_tool_registry());
    Node judge{take(IdFactory::generate<NodeId>()),"判定模块",ToolConfiguration{take(SchemaIdFactory::parse<ToolTypeId>("visionpro.logic.condition_detection")),1}};
    Workflow flow{take(IdFactory::generate<WorkflowId>()),"检测流程",{take(SchemaIdFactory::parse<SchemaId>("test.io4")),1},
        {judge},{},{},{judge.id}};
    Solution draft{take(IdFactory::generate<SolutionId>()),"IO4",1,1,{flow}};
    EditorWindow window(draft,registry);
    window.show();
    action(window,"communicationManagement").trigger();
    auto* panel=window.findChild<QDialog*>("communicationManagementDialog");
    QVERIFY(panel);
    QAction* create=nullptr;
    for(auto* item:panel->findChildren<QAction*>())
        if(item->text().contains(QStringLiteral("模拟 IO／光源控制器"))) create=item;
    QVERIFY(create);
    QTimer::singleShot(0,panel,[&]{
        auto* endpoint=qobject_cast<QDialog*>(QApplication::activeModalWidget());
        QVERIFY(endpoint);
        const auto cancel_endpoint=qScopeGuard([&]{if(endpoint->isVisible())endpoint->reject();});
        QPushButton* choose=nullptr;
        for(auto* button:endpoint->findChildren<QPushButton*>())
            if(button->text().contains(QStringLiteral("选择型号")))choose=button;
        QVERIFY(choose);
        QTimer::singleShot(0,endpoint,[&]{
            auto* form=qobject_cast<QDialog*>(QApplication::activeModalWidget());
            QVERIFY(form);
            const auto cancel_form=qScopeGuard([&]{if(form->isVisible())form->reject();});
            QComboBox* model=nullptr;
            for(auto* box:form->findChildren<QComboBox*>())if(box->findText("VC3000")>=0)model=box;
            QVERIFY(model);
            model->setCurrentText("VC3000");
            auto* tabs=form->findChild<QTabWidget*>();
            QVERIFY(tabs);
            auto* outputs=qobject_cast<QTableWidget*>(tabs->currentWidget());
            QVERIFY(outputs && outputs->verticalHeaderItem(3)->text()=="IO4");
            auto* condition=qobject_cast<QComboBox*>(outputs->cellWidget(3,0));
            auto* source=qobject_cast<QComboBox*>(outputs->cellWidget(3,1));
            QVERIFY(condition && source);
            condition->setCurrentText("OK");
            const int index=source->findText(QStringLiteral("检测流程 / 判定模块"));
            QVERIFY(index>=0);
            source->setCurrentIndex(index);
            ok_button(*form)->click();
            QCOMPARE(form->result(),int(QDialog::Accepted));
        });
        choose->click();
        ok_button(*endpoint)->click();
        QCOMPARE(endpoint->result(),int(QDialog::Accepted));
    });
    create->trigger();
    QCOMPARE(window.draft().resources.size(),std::size_t{1});
    const auto& resource=window.draft().resources.front();
    const auto settings=take(communication_endpoint(resource)).transport.controller;
    QCOMPARE(settings.model,std::string("VC3000"));
    QCOMPARE(settings.channels.at(3).condition,OutputCondition::Ok);
    QCOMPARE(settings.channels.at(3).source_node,controller_node_key(flow.id,judge.id));
    auto lease=take(open_communication(resource));
    take(lease->connect(std::chrono::seconds{1}));
    auto controller=lease->simulated_controller();
    QVERIFY(controller);
    const auto initial=controller->next_input();
    QVERIFY(initial && initial->at(3)==0);
    unsigned edges=0;
    QTimer poll;
    connect(&poll,&QTimer::timeout,this,[&]{if(controller->next_input()) ++edges;});
    poll.start(5);
    bool first_low=false,second_high=false;
    for(bool reopen:{false,true}) {
        QTimer::singleShot(0,[&]{
            auto* dialog=qobject_cast<QDialog*>(QApplication::activeModalWidget());
            if(!dialog) return;
            for(auto* bit:dialog->findChildren<QCheckBox*>()) if(bit->text().startsWith("IO4")) {
                if(reopen) second_high=bit->isChecked() && bit->text().contains(QStringLiteral("高"));
                else {first_low=!bit->isChecked();bit->click();}
            }
            QTimer::singleShot(150,dialog,&QDialog::accept);
        });
        show_controller_console(nullptr,controller);
        QCOMPARE(edges,1u);
        QVERIFY(controller->transitions().empty());
    }
    QVERIFY(first_low && second_high);
}

void DeviceRuntimeTests::starts_and_stops_plc_event_replies_from_management()
{
#ifndef VISIONPRO_TEST_PYTHON
    QSKIP("This loopback acceptance test needs Python 3.");
#else
    try {
        LoopbackPeer peer(true,false,false);
        const auto registry = take(app::make_production_tool_registry());
        auto draft = plc_fixture();
        auto endpoint = std::ranges::find_if(draft.resources,[](const auto& item) {
            const auto* device = std::get_if<DeviceResource>(&item.location);
            return device && device->adapter.text() == "visionpro.modbus.tcp";
        });
        QVERIFY(endpoint != draft.resources.end());
        const auto read = take(IdFactory::generate<PlcAddressId>());
        const auto write = take(IdFactory::generate<PlcAddressId>());
        const std::vector<PlcAddressItem> addresses{{read,"状态",PlcFunction::ReadHolding,16,{},150,true},
            {write,"确认",PlcFunction::WriteSingle,16}};
        std::get<DeviceResource>(endpoint->location).configuration = take(communication_config(
            "127.0.0.1",peer.port,7,CommunicationSettings{true,false},addresses));
        draft.communication_events.push_back({take(IdFactory::generate<CommunicationEventId>()),"触发字确认",true,
            endpoint->id,PlcPollEvent{read,7},{},PlcEventReply{write,321}});
        QTemporaryDir scratch;
        const auto pkg = fs::path(scratch.path().toStdU16String());
        take(write_new_solution(pkg,draft));
        EditorWindow window(draft,registry);
        window.show();
        window.open_document(pkg);
        wait_for_file(window);
        action(window,"communicationManagement").trigger();
        auto* panel = window.findChild<QDialog*>("communicationManagementDialog");
        QVERIFY(panel);
        auto* open = panel->findChild<QToolButton*>("manageCommunicationEvents");
        auto* controller = window.findChild<RunController*>();
        auto* listener = window.findChild<QToolButton*>("workspaceCommunicationStatus");
        QVERIFY(open && controller);
        QVERIFY(listener && listener->isVisible());
        QTRY_COMPARE(listener->text(), QStringLiteral("通信未监听"));
        open->click();
        auto* dialog = panel->findChild<QWidget*>("communicationEventsPage");
        QVERIFY(dialog && dialog->isVisible());
        auto* arm = dialog->findChild<QPushButton*>("startCommunicationEvents");
        auto* stop = dialog->findChild<QPushButton*>("stopCommunicationEvents");
        // The file can finish loading before the asynchronous device installation completes.
        QTRY_VERIFY(controller->can_start_communication_events());
        QVERIFY(arm && arm->isEnabled() && stop && !stop->isEnabled());
        QTRY_VERIFY(controller->existing_device_manager());
        const auto manager = controller->existing_device_manager();
        auto sampled = [&]() -> PlcPollStatus {
            const auto cached = manager->poll_status(*endpoint);
            return cached.empty() ? PlcPollStatus{read} : cached.front();
        };
        const auto diagnostic = [&] {
            const auto sample = sampled();
            return controller->communication_event_status() + QStringLiteral(" · 轮询读取 %1 次 · 连接/请求 ").arg(sample.reads)
                + QString::fromStdString(peer.counts().dump());
        };
        const bool baseline = QTest::qWaitFor([&] { return sampled().value == std::uint16_t{0}; },6000);
        QVERIFY2(baseline,qPrintable(diagnostic()));
        const auto lease = take(manager->communication(*endpoint));
        take(lease->write_register(16,7,std::chrono::milliseconds{1000}));
        QTRY_COMPARE(sampled().value, std::optional<std::uint16_t>{7});
        const auto before_arming = sampled().reads;
        QTRY_VERIFY(sampled().reads >= before_arming + 2);
        QCOMPARE(sampled().value, std::optional<std::uint16_t>{7});
        QVERIFY(!controller->communication_events_running());
        arm->click();
        QTRY_VERIFY(controller->communication_events_running() && stop->isEnabled());
        QTRY_COMPARE(listener->text(), QStringLiteral("通信监听中"));
        QCOMPARE(controller->existing_device_manager(), manager);
        take(lease->write_register(16,0,std::chrono::milliseconds{1000}));
        QTRY_COMPARE(sampled().value, std::optional<std::uint16_t>{0});
        take(lease->write_register(16,7,std::chrono::milliseconds{1000}));
        const bool acknowledged = QTest::qWaitFor([&] { return sampled().value == std::uint16_t{321}; },6000);
        QVERIFY2(acknowledged,qPrintable(diagnostic()));
        QVERIFY(peer.counts()[0] == 1);
        stop->click();
        QTRY_VERIFY(!controller->communication_events_running());
        QTRY_COMPARE(listener->text(), QStringLiteral("通信未监听"));
        // Polling belongs to the device and continues. Restoring the matching
        // value after stopping must not produce another reply.
        take(lease->write_register(16,7,std::chrono::milliseconds{1000}));
        const auto before = sampled().reads;
        QTRY_VERIFY_WITH_TIMEOUT(sampled().reads >= before + 3,4000);
        QVERIFY(sampled().value == std::uint16_t{7});
    } catch (const std::exception& e) { QFAIL(e.what()); }
#endif
}

void DeviceRuntimeTests::sends_load_notice_only_for_installed_documents()
{
#ifndef VISIONPRO_TEST_PYTHON
    QSKIP("This acceptance test needs the Python Modbus loopback peer.");
#else
    try {
        LoopbackPeer peer(true,false,false);
        const auto registry=take(app::make_production_tool_registry());
        QTemporaryDir base;
        const auto plain=fs::path(base.path().toStdU16String());
        auto draft=plc_fixture();
        auto without_devices = draft;
        without_devices.resources.clear();
        take(write_new_solution(plain, without_devices));
        const auto flow=draft.workflows.front().id;
        auto plc=std::ranges::find_if(draft.resources,[](const auto& r) {
            auto* d=std::get_if<DeviceResource>(&r.location); return d && d->adapter.text()=="visionpro.modbus.tcp";
        });
        QVERIFY(plc!=draft.resources.end());
        const auto write=take(IdFactory::generate<PlcAddressId>());
        std::get<DeviceResource>(plc->location).configuration=take(communication_config("127.0.0.1",peer.port,7,
            CommunicationSettings{true,false},std::vector<PlcAddressItem>{{write,"加载通知",PlcFunction::WriteSingle,16}}));
        draft.communication_signals.push_back({take(IdFactory::generate<CommunicationSignalId>()),"方案加载成功",true,
            plc->id,SolutionLoadedSignal{0},PlcSignalPayload{write,37,{}}});
        QTemporaryDir scratch;
        const auto root=fs::path(scratch.path().toStdU16String());
        const auto first=root/"first", delayed=root/"delayed", dormant=root/"dormant";
        fs::create_directories(first); fs::create_directories(delayed); fs::create_directories(dormant);
        take(write_new_solution(first,draft));
        auto later=draft; later.name="Delayed";
        std::get<SolutionLoadedSignal>(later.communication_signals.front().source).delay_ms=1250;
        take(write_new_solution(delayed,later));
        later.communication_signals.clear();
        take(write_new_solution(dormant,later));
        EditorWindow window(draft,registry); // Constructing a draft is not a file-open event.
        window.show();
        auto* controller=window.findChild<RunController*>();
        QVERIFY(controller && !controller->has_session_work() && peer.counts()==json::array({0,0}));
        QString failure;
        QObject::connect(controller,&RunController::operation_failed,&window,[&](const auto& d){ failure=QString::fromStdString(d.message); });
        window.open_document(first);
        wait_for_file(window);
        const bool delivered=QTest::qWaitFor([&]{ return peer.counts()==json::array({1,1}); },5000);
        auto manager=controller->existing_device_manager();
        const auto diagnostics=[&] {
            auto text=QStringLiteral("peer=%1, GUI=%2, active=%3, rules=%4, error=%5")
                .arg(QString::fromStdString(peer.counts().dump()),window.statusBar()->currentMessage())
                .arg(bool(manager)).arg(window.draft().communication_signals.size()).arg(failure);
            if (manager) {
                const auto s=manager->output_status();
                text+=QStringLiteral(", sent=%1 failed=%2 skipped=%3, cause=%4").arg(s.sent).arg(s.failed).arg(s.skipped)
                    .arg(s.last_error ? QString::fromStdString(s.last_error->message) : QString{});
            }
            return text;
        };
        QVERIFY2(delivered && manager,qPrintable(diagnostics()));
        const auto lease=take(manager->communication(*plc));
        QCOMPARE(take(lease->read_register(16,std::chrono::milliseconds{1000})),std::uint16_t{37});
        QTRY_COMPARE(manager->output_status().sent,std::uint64_t{1});
        const auto before=peer.counts();
        window.save_document(); wait_for_file(window);
        window.open_document(root/"missing"); wait_for_file(window);
        QVERIFY(controller->existing_device_manager()==manager && peer.counts()==before);
        // Publishing a run uses the same PLC and does not send the load notice again.
        QVERIFY(scene(window).select_workflow(flow));
        auto report=complete_editor_run(window,"runWorkflow");
        QVERIFY(report.at("status")=="Succeeded");
        QVERIFY(controller->existing_device_manager()==manager && peer.counts()[0]==1);
        QCOMPARE(manager->output_status().sent,std::uint64_t{1});
        const auto before_dormant = peer.counts();
        window.open_document(dormant); wait_for_file(window);
        QTRY_VERIFY(controller->existing_device_manager() && controller->existing_device_manager() != manager);
        const auto dormant_manager = controller->existing_device_manager();
        QTRY_COMPARE(peer.counts()[0].get<int>(), before_dormant[0].get<int>() + 1);
        QVERIFY(scene(window).edit_draft(QStringLiteral("新增心跳"),[&](Solution& edited)->Result<std::monostate> {
            edited.communication_signals.push_back({take(IdFactory::generate<CommunicationSignalId>()),"后加心跳",true,
                plc->id,HeartbeatSignal{100},PlcSignalPayload{write,29,{}}});
            return std::monostate{};
        }));
        QTest::qWait(260);
        QVERIFY(peer.counts()[1] == before_dormant[1]);
        QVERIFY(scene(window).select_workflow(flow));
        auto next=complete_editor_run(window,"runWorkflow");
        QVERIFY(next.at("status")=="Succeeded");
        const auto added=controller->existing_device_manager();
        QCOMPARE(added, dormant_manager);
        QTRY_VERIFY(added->output_status().sent>=2);
        window.open_document(plain); wait_for_file(window);
        QTRY_VERIFY(!controller->has_session_work());
        const auto stopped=peer.counts();
        QTest::qWait(260);
        QVERIFY(peer.counts()==stopped);
        for (const bool closing : {false,true}) {
            const auto prior=peer.counts();
            window.open_document(delayed); wait_for_file(window);
            QTRY_VERIFY_WITH_TIMEOUT(peer.counts()[0].get<int>()==prior[0].get<int>()+1,5000);
            if (closing) { window.close(); }
            else { window.open_document(plain); wait_for_file(window); }
            QTRY_VERIFY_WITH_TIMEOUT(!controller->has_session_work(),5000);
            QTest::qWait(1350); // Past the cancelled, 1250 ms load notice.
            QVERIFY(peer.counts()[1]==prior[1]);
        }
        QVERIFY(!window.isVisible());
    } catch (const std::exception& e) { QFAIL(e.what()); }
#endif
}
void DeviceRuntimeTests::binds_camera_trigger_and_frame_as_one_edit()
{
    const auto catalog = take(app::make_production_tool_registry());
    const auto saved = take(infrastructure::load_solution(VISIONPRO_CAMERA_DIRECTORY, catalog));
    const auto& original = saved.solution().workflows.front();
    const auto id = original.nodes.front().id;
    EditorWindow window(saved.solution(), catalog);
    window.show();
    auto& canvas = scene(window);
    QVERIFY(canvas.reveal_node(id));
    auto& inspector = properties(window);
    auto* tabs = inspector.findChild<QTabBar*>("moduleConfigTabs");
    QVERIFY(tabs && tabs->count() == 1 && !tabs->isVisible());
    QCOMPARE(tabs->tabText(0), QStringLiteral("基本参数"));
    auto* devices = inspector.findChild<QComboBox*>("selectNodeResource");
    auto* manager = inspector.findChild<QToolButton*>("openSourceCameraManager");
    QVERIFY(devices && devices->isVisible() && devices->currentIndex() > 0);
    QVERIFY(manager && manager->isVisible() && !manager->icon().isNull());
    QCOMPARE(devices->itemText(0), QStringLiteral("未关联"));
    auto* scroll = inspector.findChild<QScrollArea*>();
    QVERIFY(scroll);
    QTRY_COMPARE(scroll->horizontalScrollBar()->maximum(), 0);
    QVERIFY(scroll->viewport()->rect().contains(manager->mapTo(scroll->viewport(), manager->rect().bottomRight())));
    auto* acquisition = inspector.findChild<QComboBox*>("source_camera_input");
    QVERIFY(acquisition && acquisition->isVisible() && acquisition->currentData() == "Acquire");
    QPushButton* entry{};
    QTRY_VERIFY((entry = inspector.findChild<QPushButton*>("configureSourceCameraTrigger")) && entry->isVisible());
    const auto baseline = canvas.undoStack().count();
    const auto clicked = exercise_dialog(inspector, *entry, {[](QDialog& dialog) -> QPushButton* {
        auto* camera = dialog.findChild<QComboBox*>("triggerCameraDevice");
        auto* frame = dialog.findChild<QComboBox*>("sourceTriggerFrameInput");
        auto* image = dialog.findChild<QComboBox*>("triggerCameraImage");
        if (!camera || !frame || !image || !camera->currentText().contains("SIM-001")
            || frame->currentData() != "frame" || image->currentIndex() < 0) { return nullptr; }
        return ok_button(dialog);
    }});
    QVERIFY2(clicked.isEmpty(), qPrintable(clicked));
    const auto& flow = window.draft().workflows.front();
    QVERIFY(flow.trigger && flow.trigger->camera && flow.trigger->camera->device == saved.solution().resources.front().id);
    QCOMPARE(flow.interface.inputs.size(), 2u);
    QCOMPARE(flow.interface.version, original.interface.version + 1);
    const auto input = key<InputId>("image");
    const auto* bound = binding_for(static_cast<const ControlGraphModel&>(canvas.graphModel()), id, input);
    QVERIFY(bound && bound->sources.size() == 1);
    const auto* scoped = std::get_if<ScopedInputReference>(&bound->sources.front());
    QVERIFY(scoped && scoped->workflow == flow.id && scoped->input == flow.trigger->camera->image_input);
    const auto& source = flow.nodes.front();
    const auto mode = std::ranges::find(source.bindings, BindingTarget{key<ParameterId>("camera_input")}, &Binding::target);
    QVERIFY(mode != source.bindings.end() && std::get<ConfigValue>(mode->sources.front()).as_enum()->text() == "Delivered");
    {
        auto routed = window.draft();
        const auto device = flow.trigger->camera->device;
        routed.camera_trigger_routes = {{device, {flow.id, routed.workflows.at(1).id}}};
        std::shared_ptr<WorkflowSession> session = take(WorkflowSession::create(catalog));
        const auto route_devices = std::make_shared<infrastructure::SolutionDevices>();
        auto provider = take(infrastructure::FileResourceProvider::create(routed, {}, {}, {}, route_devices));
        take(session->activate(routed,provider));
        auto camera = take(infrastructure::CameraTriggerStream::open_route(routed, device, session, route_devices));
        const auto received = take(camera->next());
        const auto* run = std::get_if<RunHandle>(&received.submission);
        QVERIFY(run);
        const auto deadline = TriggerControl::Clock::now() + std::chrono::seconds(5);
        const auto complete = take(run->wait(RunWaitTarget::Quiescence, deadline));
        QCOMPARE(complete.progress.status, ExecutionStatus::Succeeded);
        const auto result = result_for(*run, id);
        const auto* pixels = result.output(key<OutputId>("image"));
        QVERIFY(pixels && std::holds_alternative<DataValue>(pixels->content));
        const auto* delivered = run->request().input(flow.trigger->camera->image_input);
        QVERIFY(delivered && std::get<DataValue>(pixels->content).as_image()->frame == delivered->value.as_image()->frame);
        QCOMPARE(camera->statistics().accepted, 1u);
        take(camera->close());
        take(session->close());
    }
    QCOMPARE(canvas.undoStack().count(), baseline + 1);
    canvas.undoStack().undo();
    QVERIFY(!window.draft().workflows.front().trigger && window.draft().workflows.front().interface.inputs.empty());
    canvas.undoStack().redo();
    QVERIFY(window.draft().workflows.front().trigger->camera);
    QTRY_VERIFY(inspector.findChild<QLabel*>("sourceCameraTriggerSummary"));

    // A flow may change its camera independently after the node starts using delivered frames.
    auto delivered = window.draft();
    auto& delivered_flow = delivered.workflows.front();
    auto replacement = delivered.resources.front();
    replacement.id = take(IdFactory::generate<ResourceId>());
    replacement.name = "流程触发相机 B";
    std::get<DeviceResource>(replacement.location).configuration = take(infrastructure::camera_device_config(
        "SIM-002", 0, take(camera_acquisition_settings(delivered.resources.front()))));
    delivered.resources.push_back(replacement);
    delivered_flow.trigger->camera->device = replacement.id;
    EditorWindow linked_window(delivered, catalog);
    linked_window.show();
    QVERIFY(scene(linked_window).reveal_node(id));
    auto& linked_panel = properties(linked_window);
    auto* origin = linked_panel.findChild<QLabel*>("sourceDeliveredCamera");
    QVERIFY(origin && origin->text().contains(QStringLiteral("流程触发相机 B")));
    QVERIFY(!linked_panel.findChild<QComboBox*>("selectNodeResource"));
    auto* linked_edit = linked_panel.findChild<QPushButton*>("configureSourceCameraTrigger");
    QVERIFY(linked_edit && linked_edit->isVisible() && linked_edit->isEnabled());
    QVERIFY(exercise_dialog(linked_panel, *linked_edit, {[](QDialog& dialog) { return ok_button(dialog); }}).isEmpty());
    QVERIFY(linked_window.draft().workflows.front().nodes.front().resources.front().resource.id == saved.solution().resources.front().id);

    auto& public_inputs = delivered_flow.interface.inputs;
    const auto other_input = key<InputId>("other_image");
    public_inputs.push_back({other_input, "SDK 图像", DataType::image()});
    auto& bindings = delivered_flow.nodes.front().bindings;
    const auto image_binding = std::ranges::find(bindings, BindingTarget{input}, &Binding::target);
    image_binding->sources = {ScopedInputReference{delivered_flow.id, {}, other_input, {}}};
    EditorWindow input_window(std::move(delivered), catalog);
    input_window.show();
    QVERIFY(scene(input_window).reveal_node(id));
    auto& input_panel = properties(input_window);
    auto* generic = input_panel.findChild<QLabel*>("sourceDeliveredCamera");
    QVERIFY(generic && generic->text() == QStringLiteral("由本轮图像输入提供"));
    QVERIFY(!input_panel.findChild<QComboBox*>("selectNodeResource"));
    auto* intake = input_panel.findChild<QComboBox*>("source_camera_input");
    QVERIFY(intake && intake->isVisible() && intake->currentData() == "Delivered");
    const auto acquire = intake->findData("Acquire");
    QVERIFY(acquire >= 0);
    intake->setCurrentIndex(acquire);
    emit intake->activated(acquire);
    QTRY_VERIFY(input_panel.findChild<QComboBox*>("selectNodeResource"));
    QCOMPARE(input_panel.findChild<QComboBox*>("selectNodeResource")->currentData().toString(),
        QString::fromStdString(saved.solution().resources.front().id.to_string()));

    auto automatic = saved.solution();
    auto& other = automatic.workflows.front();
    const auto count = key<InputId>("tick");
    other.interface.inputs.push_back({count, "Clock", DataType::integer()});
    other.trigger = WorkflowTrigger{TriggerMode::Continuous, key<SchemaId>("other.clock"), count, 100};
    EditorWindow protected_window(std::move(automatic), catalog);
    protected_window.show();
    QVERIFY(scene(protected_window).reveal_node(id));
    auto& protected_panel = properties(protected_window);
    QTRY_VERIFY((entry = protected_panel.findChild<QPushButton*>("configureSourceCameraTrigger")) && entry->isVisible() && !entry->isEnabled());
    QVERIFY(protected_window.draft().workflows.front().trigger->source == key<SchemaId>("other.clock"));
    QVERIFY(protected_panel.findChild<QPushButton*>("openSourceWorkflowTrigger")->isEnabled());
}

void DeviceRuntimeTests::compares_debug_preview_with_wire_bytes()
{
#ifdef VISIONPRO_TEST_PYTHON
    check_debug_wire_bytes(take(make_empty_solution("通信调试")), take(app::make_production_tool_registry()));
#else
    QSKIP("The TCP loopback test needs Python.");
#endif
}
} // namespace
} // namespace visionpro::ui

QTEST_MAIN(visionpro::ui::DeviceRuntimeTests)
#include "device_runtime_tests.moc"
