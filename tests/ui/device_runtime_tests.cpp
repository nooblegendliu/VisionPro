#include "control_scene.hpp"
#include "camera_editor.hpp"
#include "camera_management_model.hpp"
#include "camera_card_forms.hpp"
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
#include <visionpro/infrastructure/camera_trigger_route.hpp>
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
#include <QContextMenuEvent>
#include <QDebug>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDir>
#include <QDoubleSpinBox>
#include <QElapsedTimer>
#include <QFile>
#include <QFileDialog>
#include <QGraphicsView>
#include <QInputDialog>
#include <QLineEdit>
#include <QLabel>
#include <QListWidget>
#include <QMenu>
#include <QPointer>
#include <QPixmap>
#include <QProcess>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QRadioButton>
#include <QScopeGuard>
#include <QScreen>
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
    void camera_configuration_entry_points();
    void camera_reference_removal();
    void camera_menu_production_guard();
    void camera_document_handoff_data();
    void camera_document_handoff();
    void configures_and_acquires_saved_camera();
    void receives_saved_camera_after_reconnect();
    void multicast_listener_keeps_preview_read_only();
    void camera_trigger_settings();
    void displays_background_plc_polling_without_extra_reads();
    void keeps_plc_receipt_with_original_address();
    void tracks_queue_message_across_eviction();
    void reopens_controller_console_with_io4_high();
    void starts_and_stops_plc_event_replies_from_management();
    void sends_load_notice_only_for_installed_documents();
    void binds_camera_trigger_and_frame_as_one_edit();
    void compares_debug_preview_with_wire_bytes();
    void camera_tuning_and_user_set();
    void camera_tuning_isolation();
    void camera_tuning_permissions();
    void camera_feature_favorites();
    void camera_device_controls();
    void camera_card_forms();
    void camera_card_management();
    void camera_card_serial();
};

QDialog* open_camera_from_toolbar(EditorWindow& window)
{
    auto& top = action(window, "globalCameraManagement");
    for (auto* button : window.findChildren<QToolButton*>()) {
        if (button->defaultAction() != &top || !button->isEnabled()) continue;
        QTest::mouseClick(button, Qt::LeftButton);
        return window.findChild<QDialog*>("cameraManagementDialog");
    }
    return nullptr;
}

bool camera_context(QAbstractItemView& view, QPoint point, const std::function<void(QMenu*)>& choose = {})
{
    auto* surface = view.viewport();
    QTest::mouseClick(surface, Qt::RightButton, {}, point);
    QTimer response;
    response.setSingleShot(true);
    bool opened = false;
    QObject::connect(&response, &QTimer::timeout, &response, [&] {
        const QPointer<QMenu> menu = qobject_cast<QMenu*>(QApplication::activePopupWidget());
        if (!menu) return;
        opened = true;
        if (choose) choose(menu);
        if (menu && menu->isVisible()) menu->close();
    });
    response.start(0);
    QContextMenuEvent event(QContextMenuEvent::Mouse, point, surface->mapToGlobal(point));
    QApplication::sendEvent(surface, &event);
    return opened;
}

void DeviceRuntimeTests::camera_configuration_entry_points() try
{
    const auto registry = take(app::make_production_tool_registry());
    auto draft = take(load_solution(VISIONPRO_CAMERA_DIRECTORY, registry)).solution();
    draft.resources.front().camera_id = 2;
    draft.resources.front().name = "全局相机1";
    const auto first = draft.resources.front().id;
    auto second = draft.resources.front();
    second.id = take(IdFactory::generate<ResourceId>());
    second.name = "全局相机2";
    second.camera_id = 3;
    std::get<DeviceResource>(second.location).configuration = take(camera_device_config(
        "SIM-002", 0, CameraAcquisitionSettings{CameraMode::Software}));
    draft.resources.push_back(second);
    const auto initial = simulated_camera()->connection_counts();
    const auto other = simulated_camera("SIM-002")->connection_counts();
    EditorWindow window(draft, registry);
    window.resize(1280, 800);
    window.show();
    auto& canvas = scene(window);
    auto& history = canvas.undoStack();
    const auto baseline = history.index();
    const auto binding = [&] { return window.draft().workflows.front().nodes.front().resources.front().resource.id; };
    const auto dialog = [&] { return window.findChild<QDialog*>("cameraManagementDialog"); };
    QPointer<QDialog> manager = open_camera_from_toolbar(window);
    QVERIFY(manager);
    auto* list = manager->findChild<QListWidget*>("cameraDeviceList");
    auto* tabs = manager->findChild<QTabWidget*>("cameraManagementTabs");
    auto* add = manager->findChild<QToolButton*>("addManagedCamera");
    auto* confirm = manager->findChild<QPushButton*>("cameraManagementConfirm");
    auto* error = manager->findChild<QLabel*>("cameraManagementError");
    QVERIFY(list && tabs && add && confirm && error);
    QCOMPARE(list->item(0)->text(), QStringLiteral("2 全局相机1"));
    QCOMPARE(list->item(1)->text(), QStringLiteral("3 全局相机2"));
    QCOMPARE(tabs->count(), 2);
    QCOMPARE(tabs->tabText(0), QStringLiteral("常用参数"));
    QCOMPARE(tabs->tabText(1), QStringLiteral("触发设置"));
    QVERIFY(list->visualItemRect(list->item(0)).height() >= 38);
    QVERIFY(confirm->width() >= 80 && confirm->width() < manager->width() / 2);
    for (int index : {1, 0, 2, 3}) {
        const auto count = list->count();
        bool matched{};
        QTimer::singleShot(0, manager, [&] {
            auto* prompt = qobject_cast<QDialog*>(QApplication::activeModalWidget());
            if (!prompt) return;
            auto* type = prompt->findChild<QComboBox*>("cameraType");
            matched = type && type->count() == 4 && type->currentIndex() == 1 &&
                type->itemText(1) == QStringLiteral("全局相机") && type->itemText(0).contains("HKR") &&
                type->itemText(2).contains("Dalsa") && type->itemText(3).contains("Matrox");
            if (!matched) { prompt->reject(); return; }
            type->setCurrentIndex(index);
            prompt->accept();
        });
        add->click();
        QVERIFY(matched);
        QCOMPARE(list->count(), count + 1);
        QCOMPARE(tabs->isVisible(), index == 1);
        if (index == 1) {
#if !VISIONPRO_TEST_WITH_MVS
            auto* missing = manager->findChild<QLabel*>("cameraConnectionError");
            QTRY_VERIFY(missing && missing->isVisible() && missing->text().contains("MVS"));
            QVERIFY(!manager->findChild<QPushButton*>("cameraLivePreview")->isEnabled());
#endif
            const auto image = qEnvironmentVariable("VISIONPRO_CAMERA_SCREENSHOT");
            if (!image.isEmpty()) QVERIFY(manager->grab().save(image));
            auto* method = manager->findChild<QComboBox*>("cameraConnectionMethod");
            auto* ip = manager->findChild<QLineEdit*>("cameraIp");
            auto* local = manager->findChild<QLineEdit*>("cameraLocalIp");
            auto* connect = manager->findChild<QCheckBox*>("cameraConnectionEnabled");
            QVERIFY(method && ip && local && connect && method->isEnabled());
            method->setCurrentIndex(1);
            emit method->activated(1);
            QVERIFY(ip->isVisible() && local->isVisible() && !connect->isEnabled());
            ip->setText("192.0.2.2");
            local->setText("192.0.2.2");
            QVERIFY(!connect->isEnabled());
            local->setText("192.0.2.1");
            QVERIFY(connect->isEnabled() && !connect->isChecked());
            QTRY_VERIFY(confirm->isEnabled());
            confirm->click();
            QTRY_VERIFY(manager && !error->text().isEmpty());
            QCOMPARE(window.draft().resources.size(), 2u);
        } else {
            QVERIFY(!manager->findChild<QComboBox*>("cameraSelection")->isVisible());
            QVERIFY(!manager->findChild<QPushButton*>("cameraLivePreview")->isVisible());
            for (auto* refresh : manager->findChildren<QToolButton*>("cardRefresh")) {
                QVERIFY(!refresh->isVisible() || !refresh->isEnabled());
            }
        }
    }
    manager->close();
    QTRY_VERIFY(!manager);
    QCOMPARE(history.index(), baseline);
    QCOMPARE(window.draft().resources.size(), 2u);

    QVERIFY(canvas.reveal_node(draft.workflows.front().entries.front()));
    auto& inspector = properties(window);
    const auto icon = [&] { return inspector.findChild<QToolButton*>("openSourceCameraManager"); };
    auto* candidates = inspector.findChild<QComboBox*>("selectNodeResource");
    QVERIFY(icon() && candidates);
    QCOMPARE(candidates->currentText(), QStringLiteral("2 全局相机1"));
    QCOMPARE(candidates->itemText(2), QStringLiteral("3 全局相机2"));
    icon()->click();
    manager = dialog();
    QVERIFY(manager);
    list = manager->findChild<QListWidget*>("cameraDeviceList");
    QCOMPARE(list->currentRow(), 0);
    list->setCurrentRow(1);
    // A toolbar activation cannot keep a previous node callback.
    QCOMPARE(open_camera_from_toolbar(window), manager.data());
    manager->accept();
    QTRY_VERIFY(!manager);
    QCOMPARE(history.index(), baseline);
    QVERIFY(binding() == first);

    icon()->click();
    manager = dialog();
    QVERIFY(manager);
    list = manager->findChild<QListWidget*>("cameraDeviceList");
    QCOMPARE(list->currentRow(), 0);
    const auto second_row = list->visualItemRect(list->item(1)).center();
    const auto blank = list->viewport()->rect().bottomRight() - QPoint(4, 4);
    QVERIFY(!list->itemAt(blank) && !camera_context(*list, blank));
    QCOMPARE(list->currentRow(), 0);
    bool stale_prompt = false;
    QTimer stale;
    connect(&stale, &QTimer::timeout, manager, [&] {
        if (auto* prompt = qobject_cast<QDialog*>(QApplication::activeModalWidget())) {
            stale_prompt = true;
            prompt->reject();
        }
    });
    stale.start(20);
    const auto opened = camera_context(*list, second_row, [&](QMenu* menu) {
        QCOMPARE(list->currentRow(), 0);
        list->setCurrentRow(1);
        QTest::mouseClick(menu, Qt::LeftButton, {}, menu->actionGeometry(menu->actions().first()).center());
    });
    stale.stop();
    QVERIFY(opened && !stale_prompt);
    list->setCurrentRow(0);
    bool rejected_duplicate{};
    const auto rename = camera_context(*list, second_row, [&](QMenu* menu) {
        QCOMPARE(menu->objectName(), QStringLiteral("cameraDeviceMenu"));
        QCOMPARE(menu->actions().size(), 2);
        QCOMPARE(menu->actions().first()->objectName(), QStringLiteral("renameCameraHere"));
        QCOMPARE(menu->actions().last()->objectName(), QStringLiteral("removeCameraHere"));
        QCOMPARE(menu->actions().first()->text(), QStringLiteral("重命名"));
        QCOMPARE(menu->actions().last()->text(), QStringLiteral("删除"));
        QCOMPARE(list->currentRow(), 0);
        QTimer::singleShot(0, manager, [&] {
            auto* prompt = qobject_cast<QDialog*>(QApplication::activeModalWidget());
            if (!prompt) return;
            auto* name = prompt->findChild<QLineEdit*>("cameraDeviceName");
            if (!name || !ok_button(*prompt)) { prompt->reject(); return; }
            name->setText(QStringLiteral("全局相机1"));
            ok_button(*prompt)->click();
            if (!prompt->isVisible()) return;
            rejected_duplicate = true;
            name->setText(QStringLiteral("侧视"));
            ok_button(*prompt)->click();
            if (prompt->isVisible()) prompt->reject();
        });
        QTest::mouseClick(menu, Qt::LeftButton, {}, menu->actionGeometry(menu->actions().first()).center());
    });
    QVERIFY(rename && rejected_duplicate);
    QCOMPARE(list->currentRow(), 0);
    QCOMPARE(list->item(0)->text(), QStringLiteral("2 全局相机1"));
    list->setCurrentRow(1);
    QCOMPARE(list->currentItem()->text(), QStringLiteral("3 侧视"));
    QVERIFY(binding() == first && window.draft().resources.back().name == second.name);
    manager->accept();
    QTRY_VERIFY(!manager);
    QCOMPARE(history.index(), baseline + 1);
    QVERIFY(binding() == second.id && window.draft().workflows.back().trigger->camera->device == first);
    QVERIFY(window.draft().resources.back().name == "侧视" && window.draft().resources.back().camera_id == 3);
    history.undo();
    QVERIFY(binding() == first && window.draft().resources.back().name == second.name);
    // A later edit of the originating slot must win over a stale manager.
    QTRY_VERIFY(icon() && icon()->isVisible());
    icon()->click();
    manager = dialog();
    QVERIFY(manager);
    QCOMPARE(manager->findChild<QListWidget*>("cameraDeviceList")->currentRow(),0);
    QVERIFY(canvas.edit_draft("Change source", [&](Solution& next) -> Result<std::monostate> {
        next.workflows.front().nodes.front().resources.front().resource.id = second.id;
        return std::monostate{};
    }));
    manager->accept();
    QTRY_VERIFY(manager && !manager->findChild<QLabel*>("cameraManagementError")->text().isEmpty());
    QVERIFY(binding() == second.id);
    QCOMPARE(history.index(), baseline + 1);
    manager->reject();
    QTRY_VERIFY(!manager);
    history.undo();
    QVERIFY(binding() == first);
    action(window, "showSolutionOverview").trigger();
    const auto card = [&](ResourceId id) -> QPushButton* {
        for (auto* button : window.findChildren<QPushButton*>("globalCameraCard")) {
            if (button->isVisible() && button->property("resourceId") == QString::fromStdString(id.to_string())) return button;
        }
        return nullptr;
    };
    QTRY_VERIFY(card(first) && card(second.id));
    QTest::mouseClick(card(first), Qt::LeftButton);
    auto* selector = window.findChild<QComboBox*>("resourceCameraSelection");
    QTRY_VERIFY(selector && selector->isVisible() && card(first)->isChecked());
    QCOMPARE(selector->currentText(), QStringLiteral("2 全局相机1"));
    QVERIFY(!dialog());
    selector->setCurrentIndex(1);
    emit selector->activated(1);
    QTRY_VERIFY(card(second.id)->isChecked() && !card(first)->isChecked());
    QTest::mouseDClick(card(second.id), Qt::LeftButton);
    manager = dialog();
    QVERIFY(manager);
    QTest::mouseDClick(card(second.id), Qt::LeftButton);
    QCOMPARE(window.findChildren<QDialog*>("cameraManagementDialog").size(), 1);
    QCOMPARE(manager->findChild<QListWidget*>("cameraDeviceList")->currentRow(), 1);
    manager->accept();
    QTRY_VERIFY(!manager);
    QVERIFY(binding() == first);
    QCOMPARE(history.index(), baseline);
    QCOMPARE(simulated_camera()->connection_counts().opens, initial.opens);
    QCOMPARE(simulated_camera("SIM-002")->connection_counts().opens, other.opens);
} catch (const std::exception& failure) { QFAIL(failure.what()); }

void DeviceRuntimeTests::camera_reference_removal() try
{
    const auto registry = take(app::make_production_tool_registry());
    auto draft = take(load_solution(VISIONPRO_CAMERA_DIRECTORY, registry)).solution();
    const auto first = draft.resources.front();
    auto second = first;
    second.id = take(IdFactory::generate<ResourceId>());
    second.name = "备用相机";
    second.camera_id = 3;
    std::get<DeviceResource>(second.location).configuration = take(camera_device_config(
        "SIM-002", 0, take(camera_acquisition_settings(first))));
    draft.resources.push_back(second);
    EditorWindow window(draft, registry);
    window.show();
    auto& controller = *window.findChild<RunController*>();
    const auto owner = controller.device_manager();
    const auto generation = controller.document_generation();
    for (const auto& definition : draft.resources) {
        auto setup = take(owner->begin_camera_setup(definition, {}, generation));
        take(owner->commit_camera_setup(setup, generation));
    }
    const auto a = simulated_camera(), b = simulated_camera("SIM-002");
    const auto before_a = a->connection_counts(), before_b = b->connection_counts();
    auto& history = scene(window).undoStack();
    const auto index = history.index();
    for (bool commit : {false, true}) {
        action(window, "globalCameraManagement").trigger();
        QPointer<QDialog> manager = window.findChild<QDialog*>("cameraManagementDialog");
        QVERIFY(manager);
        auto* list = manager->findChild<QListWidget*>("cameraDeviceList");
        auto* live = manager->findChild<QPushButton*>("cameraLivePreview");
        QTRY_VERIFY(live && live->isEnabled());
        const auto position = list->visualItemRect(list->item(0)).center();
        list->setCurrentRow(1);
        QTRY_VERIFY(live->isEnabled());
        bool rebound{};
        const auto remove = camera_context(*list, position, [&](QMenu* menu) {
            QCOMPARE(list->currentRow(), 1);
            QVERIFY(menu->actions().last()->isEnabled());
            QTimer::singleShot(0, manager, [&] {
                auto* prompt = qobject_cast<QDialog*>(QApplication::activeModalWidget());
                if (!prompt) return;
                auto* targets = prompt->findChild<QComboBox*>("remapDevice");
                auto* uses = prompt->findChild<QListWidget*>("deviceReferences");
                if (targets && targets->itemText(0) == QStringLiteral("3 备用相机") && uses && uses->count() >= 2) {
                    targets->setCurrentIndex(0);
                    ok_button(*prompt)->click();
                    rebound = prompt->result() == QDialog::Accepted;
                }
                if (!rebound) prompt->reject();
            });
            QTest::mouseClick(menu, Qt::LeftButton, {}, menu->actionGeometry(menu->actions().last()).center());
        });
        QVERIFY(remove && rebound);
        QCOMPARE(list->count(), 1);
        QCOMPARE(list->currentItem()->data(Qt::UserRole).toString(), QString::fromStdString(second.id.to_string()));
        QCOMPARE(window.draft().resources.size(), 2u);
        QVERIFY(a->connected() && b->connected());
        if (commit) {
            auto* ok = manager->findChild<QPushButton*>("cameraManagementConfirm");
            QTRY_VERIFY(ok->isEnabled());
            ok->click();
        } else manager->reject();
        QTRY_VERIFY(!manager);
        if (!commit) {
            QCOMPARE(history.index(), index);
            QCOMPARE(a->connection_counts().closes, before_a.closes);
        }
    }
    QTRY_COMPARE(a->connection_counts().closes, before_a.closes + 1);
    QCOMPARE(history.index(), index + 1);
    QCOMPARE(window.draft().resources.size(), 1u);
    QVERIFY(window.draft().resources.front().camera_id == 3);
    QVERIFY(window.draft().workflows.front().nodes.front().resources.front().resource.id == second.id);
    QVERIFY(window.draft().workflows.back().trigger->camera->device == second.id);
    history.undo();
    QVERIFY(window.draft().workflows.front().nodes.front().resources.front().resource.id == first.id);
    QVERIFY(window.draft().workflows.back().trigger->camera->device == first.id);
    QVERIFY(window.draft().resources.front().camera_id == first.camera_id);
    QCOMPARE(a->connection_counts().opens, before_a.opens);
    QCOMPARE(b->connection_counts().closes, before_b.closes);
    controller.reset_document();
    QTRY_VERIFY(controller.can_start());
    QCOMPARE(a->connection_counts().closes, before_a.closes + 1);
    QCOMPARE(b->connection_counts().closes, before_b.closes + 1);
} catch (const std::exception& failure) { QFAIL(failure.what()); }

void DeviceRuntimeTests::camera_document_handoff_data()
{
    QTest::addColumn<bool>("run_first");
    QTest::newRow("save-before-run") << false;
    QTest::newRow("run-before-save") << true;
}

void DeviceRuntimeTests::camera_document_handoff() try
{
    QFETCH(bool, run_first);
    QTemporaryDir scratch;
    QVERIFY(scratch.isValid());
    const auto root = fs::path(scratch.path().toStdU16String());
    const auto registry = take(app::make_production_tool_registry());
    auto draft = take(load_solution(VISIONPRO_CAMERA_DIRECTORY, registry)).solution();
    draft.workflows.pop_back();
    draft.layouts.pop_back();
    draft.format_version = solution_graph_manifest_version;
    draft.graph = SolutionGraph{{draft.workflows.front().id}, {}, {}};
    auto& flow = draft.workflows.front();
    auto another = flow.nodes.front();
    another.id = take(IdFactory::generate<NodeId>());
    another.name = "采集下一帧";
    flow.control_links.push_back({take(IdFactory::generate<ControlLinkId>()), flow.entries.front(), {}, another.id});
    flow.nodes.push_back(another);
    draft.layouts.front().nodes.push_back({another.id, 360, 250});
    auto& definition = draft.resources.front();
    definition.camera_id = 2;
    // Keep SIM-001's first frame available for the desktop / fresh CLI comparison.
    std::get<DeviceResource>(definition.location).configuration = take(camera_device_config(
        "SIM-002", 0, CameraAcquisitionSettings{CameraMode::Software}));
    const auto sim = simulated_camera("SIM-002");
    const auto initial = sim->connection_counts();
    EditorWindow window(draft, registry);
    window.show();
    auto& controller = *window.findChild<RunController*>();
    const auto generation = controller.document_generation();
    const auto devices = controller.device_manager();
    action(window, "globalCameraManagement").trigger();
    QPointer<QDialog> manager = window.findChild<QDialog*>("cameraManagementDialog");
    QVERIFY(manager);
    auto* choose = manager->findChild<QComboBox*>("cameraSelection");
    auto* live = manager->findChild<QPushButton*>("cameraLivePreview");
    auto* acquire = manager->findChild<QCheckBox*>("cameraStartAcquisition");
    QVERIFY(choose && choose->isEnabled() && choose->count() == 2 && acquire && live);
    choose->setCurrentIndex(1);
    emit choose->activated(1);
    QTRY_VERIFY(live->isEnabled() && acquire->isEnabled());
    if (acquire->isChecked() != run_first) acquire->click();
    QTRY_VERIFY(live->isEnabled() && acquire->isChecked() == run_first);
    live->click();
    auto* frame = manager->findChild<QLabel*>("cameraPreviewImage");
    QTRY_VERIFY(frame && !frame->pixmap().isNull());
    manager->accept();
    QTRY_VERIFY(!manager);
    QCOMPARE(sim->acquiring(), run_first);
    const auto connected = [&] {
        return controller.existing_device_manager() == devices && controller.document_generation() == generation &&
            sim->connection_counts().opens == initial.opens + 1 && sim->connection_counts().closes == initial.closes &&
            devices->status(definition).phase == DevicePhase::Connected;
    };
    QVERIFY(connected() && controller.runs().empty());
    const auto run = [&] {
        require(scene(window).select_workflow(draft.workflows.front().id), "Missing camera workflow.");
        const auto report = complete_editor_run(window, "runWorkflow");
        require(report.at("status") == "Succeeded", report.at("diagnostics").dump());
        const auto frames = [&](NodeId id) {
            const auto& frame = output(named(report.at("nodes"), "id", id.to_string()), "image").at("frame");
            require(frame.at("source") == definition.id.to_string(), "Image source bypassed the global camera.");
            return std::stoull(frame.at("sequence").get<std::string>());
        };
        require(frames(another.id) > frames(flow.entries.front()), "Two image sources reused a previous frame.");
        require(connected(), "Publication or capture replaced the confirmed camera.");
    };
    if (run_first) run();
    for (const auto* name : {"first", "same-solution"}) {
        window.transfer_document(root / name, SolutionTransfer::SaveAs);
        wait_for_file(window);
        QTRY_VERIFY_WITH_TIMEOUT(controller.can_start(), 8000);
        QVERIFY(fs::exists(root / name / "solution.json") && window.draft().id == draft.id);
        QVERIFY(connected());
        run();
    }
    QVERIFY(scene(window).edit_draft("Rename", [](Solution& candidate) -> Result<std::monostate> {
        candidate.resources.front().name = "改名后";
        return std::monostate{};
    }));
    window.save_document();
    wait_for_file(window);
    QVERIFY(connected());
    run();
    const auto rounds = controller.runs().size();
    action(window, "runSolutionContinuous").trigger();
    QTRY_VERIFY(controller.solution_continuous());
    QTRY_VERIFY(controller.runs().size() > rounds);
    controller.stop_continuous_solution();
    QTRY_VERIFY_WITH_TIMEOUT(controller.can_start(), 8000);
    QVERIFY(connected());
    window.transfer_document(root / "independent", SolutionTransfer::IndependentCopy);
    wait_for_file(window);
    QTRY_VERIFY_WITH_TIMEOUT(controller.can_start(), 8000);
    QVERIFY(window.draft().id != draft.id && controller.document_generation() != generation);
    QVERIFY(window.draft().resources.front().id != definition.id && window.draft().resources.front().camera_id == 2);
    QTRY_COMPARE(sim->connection_counts().closes, initial.closes + 1);
    QVERIFY(controller.existing_device_manager() != devices);
} catch (const std::exception& failure) { QFAIL(failure.what()); }

namespace {
Solution tuning_solution(const ToolRegistry& registry, bool two = false)
{
    auto draft = take(load_solution(VISIONPRO_CAMERA_DIRECTORY, registry)).solution();
    draft.workflows.pop_back();
    draft.layouts.pop_back();
    draft.format_version = solution_graph_manifest_version;
    draft.graph = SolutionGraph{{draft.workflows.front().id}, {}, {}};
    auto& first = draft.resources.front();
    first.camera_id = 1;
    std::get<DeviceResource>(first.location).configuration = take(camera_device_config(
        "SIM-001", 0, CameraAcquisitionSettings{CameraMode::Software}));
    if (two) {
        auto second = first;
        second.id = take(IdFactory::generate<ResourceId>());
        second.name = "线阵";
        second.camera_id = 3;
        std::get<DeviceResource>(second.location).configuration = take(camera_device_config(
            "SIM-002", 0, CameraAcquisitionSettings{CameraMode::Software}));
        draft.resources.push_back(second);
    }
    return draft;
}

RunController& connect_for_tuning(EditorWindow& window)
{
    window.show();
    auto& controller = *window.findChild<RunController*>();
    const auto owner = controller.device_manager();
    const auto generation = controller.document_generation();
    for (const auto& definition : window.draft().resources) {
        auto session = take(owner->begin_camera_setup(definition, {}, generation));
        take(owner->commit_camera_setup(session, generation));
    }
    return controller;
}

void enter_number(QAbstractSpinBox& field, const char* input)
{
    field.setFocus();
    field.selectAll();
    QTest::keyClicks(&field, input);
    QTest::keyClick(&field, Qt::Key_Return);
}

void choose_value(QComboBox& field, const char* key)
{
    const int index = field.findData(QString::fromLatin1(key));
    require(index >= 0 && field.isEnabled(), "Camera option unavailable");
    field.setCurrentIndex(index);
    emit field.activated(index);
}
} // namespace

void DeviceRuntimeTests::camera_menu_production_guard() try
{
    const auto registry = take(app::make_production_tool_registry());
    auto draft = tuning_solution(registry, true);
    EditorWindow window(draft, registry);
    const auto devices = connect_for_tuning(window).existing_device_manager();
    const SnapshotIdentity snapshot{take(IdFactory::generate<SolutionSessionId>()),
        take(RuntimeIdFactory::from_value<ConfigSnapshotId>(1))};
    devices->activate(snapshot, draft.resources);
    const auto& second = draft.resources.back();
    const auto lease = take(devices->camera(second, snapshot));
    const auto capabilities = devices->camera_capabilities(second);
    QVERIFY(capabilities && capabilities->stream_use == CameraStreamUse::Production);
    const auto camera = simulated_camera("SIM-002");
    const auto before = camera->connection_counts();
    QPointer<QDialog> manager = open_camera_from_toolbar(window);
    QVERIFY(manager);
    auto* list = manager->findChild<QListWidget*>("cameraDeviceList");
    QVERIFY(list && list->count() == 2);
    bool blocked = false;
    const auto opened = camera_context(*list, list->visualItemRect(list->item(1)).center(), [&](QMenu* menu) {
        auto* remove = menu->actions().last();
        blocked = menu->actions().first()->isEnabled() && remove->text() == QStringLiteral("删除") &&
            !remove->isEnabled() && remove->toolTip().contains(QStringLiteral("停止"));
    });
    QVERIFY(opened && blocked);
    QCOMPARE(list->currentRow(), 0);
    manager->reject();
    QTRY_VERIFY(!manager);
    QCOMPARE(scene(window).undoStack().count(), 0);
    QCOMPARE(camera->connection_counts().writes, before.writes);
    QCOMPARE(camera->connection_counts().opens, before.opens);
    QCOMPARE(camera->connection_counts().software_triggers, before.software_triggers);
    take(lease->finish());
    devices->release(snapshot.session);
} catch (const std::exception& failure) { QFAIL(failure.what()); }

void DeviceRuntimeTests::camera_tuning_and_user_set() try
{
    const auto registry = take(app::make_production_tool_registry());
    EditorWindow window(tuning_solution(registry), registry);
    auto& controller = connect_for_tuning(window);
    const auto sim = simulated_camera();
    auto& history = scene(window).undoStack();
    const auto index = history.index();
    const auto baseline = sim->connection_counts();
    const auto base = [&] { return take(camera_base_settings(window.draft().resources.front())).value_or(CameraBaseSettings{}); };
    auto* workspace = window.findChild<WorkspaceResults*>();
    workspace->set_resource(&controller, window.draft().resources.front().id);
    auto* result = window.findChild<QDoubleSpinBox*>("resourceCameraExposure");
    QTRY_VERIFY(result && result->isEnabled() && !result->isReadOnly() && result->isVisible());
    enter_number(*result, "1123");
    QTRY_COMPARE(history.index(), index + 1);
    QCOMPARE(sim->connection_counts().writes, baseline.writes + 1);
    QVERIFY(base().exposure.value == 1123.);
    history.undo();
    QVERIFY(!base().exposure.value);
    QCOMPARE(sim->current_settings().exposure_us.value(), 1123.);
    history.redo();
    for (bool confirm : {false, true}) {
        action(window, "globalCameraManagement").trigger();
        QPointer<QDialog> manager = window.findChild<QDialog*>("cameraManagementDialog");
        QVERIFY(manager);
        auto* exposure = manager->findChild<QDoubleSpinBox*>("cameraBaseExposure");
        auto* gain = manager->findChild<QDoubleSpinBox*>("cameraBaseGain");
        auto* save = manager->findChild<QPushButton*>("cameraSaveUserSet");
        auto* load = manager->findChild<QCheckBox*>("cameraLoadUserSet");
        auto* accept = manager->findChild<QPushButton*>("cameraManagementConfirm");
        QTRY_VERIFY(exposure && exposure->isEnabled() && gain && gain->isEnabled() && save && save->isEnabled());
        QTRY_COMPARE(exposure->value(), confirm ? 1250. : 1123.);
        const auto count = sim->connection_counts().writes;
        QTRY_VERIFY(result->isEnabled() && result->isVisible());
        enter_number(*result, confirm ? "1600" : "1250");
        QTRY_COMPARE(exposure->value(), confirm ? 1600. : 1250.);
        QTRY_VERIFY(gain->isEnabled());
        enter_number(*gain, confirm ? "4" : "3");
        auto* result_gain = window.findChild<QDoubleSpinBox*>("resourceCameraGain");
        QTRY_COMPARE(result_gain->value(), confirm ? 4. : 3.);
        QCOMPARE(sim->connection_counts().writes, count + 2);
        QCOMPARE(history.index(), index + 1);
        QVERIFY(base().exposure.value == 1123.);
        QTRY_VERIFY(accept && accept->isEnabled() && load && load->isEnabled());
        if (!confirm) {
            manager->reject();
            QTRY_VERIFY(!manager);
            QCOMPARE(history.index(), index + 1);
            QCOMPARE(sim->current_settings().exposure_us.value(), 1250.);
            QCOMPARE(sim->connection_counts().writes, count + 2);
            QCOMPARE(sim->connection_counts().saves, baseline.saves);
            continue;
        }
        if (!load->isChecked()) load->click();
        QVERIFY(load->isChecked());
        sim->fail_next_user_set(-14);
        save->click();
        save->click();
        auto* error = manager->findChild<QLabel*>("cameraManagementError");
        QTRY_VERIFY(!error->text().isEmpty() && save->isEnabled());
        const auto after_failure = sim->connection_counts().saves;
        QCOMPARE(after_failure, baseline.saves + 1);
        save->click();
        QTRY_VERIFY(accept->isEnabled() && error->text().isEmpty());
        QCOMPARE(sim->connection_counts().saves, after_failure + 1);
        accept->click();
        QTRY_VERIFY(!manager);
        QCOMPARE(history.index(), index + 2);
        QVERIFY(base().setup.load_user_set && base().exposure.value == 1600. && base().gain.value == 4.);
        QCOMPARE(sim->connection_counts().loads, baseline.loads);
        QCOMPARE(sim->connection_counts().saves, after_failure + 1);
        QCOMPARE(sim->connection_counts().writes, count + 2);
        QCOMPARE(sim->connection_counts().opens, baseline.opens);
    }
} catch (const std::exception& failure) { QFAIL(failure.what()); }


void DeviceRuntimeTests::camera_tuning_isolation() try
{
    const auto registry = take(app::make_production_tool_registry());
    const auto draft = tuning_solution(registry, true);
    EditorWindow window(draft, registry);
    auto& controller = connect_for_tuning(window);
    auto* workspace = window.findChild<WorkspaceResults*>();
    const auto a = simulated_camera(), b = simulated_camera("SIM-002");
    const auto initial_a = a->connection_counts(), initial_b = b->connection_counts();
    const auto gain_b = b->current_settings().gain.value();
    const auto first = draft.resources.front().id, second = draft.resources.back().id;
    workspace->set_resource(&controller, first);
    auto* gain = window.findChild<QDoubleSpinBox*>("resourceCameraGain");
    auto* tabs = window.findChild<QTabBar*>("workspaceResultTabs");
    QTRY_VERIFY(gain && gain->isVisible() && gain->isEnabled() && !gain->isReadOnly());
    gain->setFocus();
    gain->selectAll();
    QTest::keyClicks(gain, "7.");
    QTest::qWait(950);
    QVERIFY(gain->hasFocus() && gain->cleanText().startsWith("7."));
    QCOMPARE(a->connection_counts().writes, initial_a.writes);
    workspace->set_resource(&controller, second);
    QTRY_VERIFY(gain->isEnabled() && !gain->isReadOnly() && gain->value() == gain_b);
    QCOMPARE(a->connection_counts().writes, initial_a.writes);
    workspace->set_resource(&controller, first);
    QTRY_VERIFY(gain->isEnabled() && !gain->isReadOnly());
    auto& history = scene(window).undoStack();
    const auto index = history.index();
    enter_number(*gain, "8");
    workspace->set_resource(&controller, second);
    QTRY_COMPARE(history.index(), index + 1);
    QTRY_VERIFY(gain->isEnabled() && !gain->isReadOnly());
    QCOMPARE(gain->value(), gain_b);
    QCOMPARE(a->connection_counts().writes, initial_a.writes + 1);
    QCOMPARE(b->connection_counts().writes, initial_b.writes);
    for (const int page : {1, 2}) {
        tabs->setCurrentIndex(page);
        QTest::qWait(900);
        QCOMPARE(tabs->currentIndex(), page);
    }
    tabs->setCurrentIndex(0);
    workspace->set_resource(&controller, first);
    QTRY_VERIFY(gain->isEnabled() && gain->value() == 8.);
    a->fail_next_feature(-2);
    enter_number(*gain, "6");
    QTRY_VERIFY(gain->isEnabled() && gain->value() == 8.);
    QCOMPARE(a->current_settings().gain.value(), 8.);
    QCOMPARE(history.index(), index + 1);
    action(window, "globalCameraManagement").trigger();
    QPointer<QDialog> manager = window.findChild<QDialog*>("cameraManagementDialog");
    QVERIFY(manager);
    auto* list = manager->findChild<QListWidget*>("cameraDeviceList");
    auto* full = manager->findChild<QDoubleSpinBox*>("cameraBaseExposure");
    QTRY_VERIFY(full && full->isEnabled());
    list->setCurrentRow(1);
    QTRY_VERIFY(manager->findChild<QDoubleSpinBox*>("cameraLineRate") &&
        manager->findChild<QDoubleSpinBox*>("cameraLineRate")->isVisible() &&
        manager->findChild<QDoubleSpinBox*>("cameraLineRate")->isEnabled());
    enter_number(*gain, "9");
    QTRY_COMPARE(history.index(), index + 2);
    // Return to an already borrowed A after an independent compact edit.
    // Its next full-window edit must preserve both fields on the same handle.
    list->setCurrentRow(0);
    QTRY_VERIFY(full->isEnabled() && manager->findChild<QDoubleSpinBox*>("cameraBaseGain")->value() == 9.);
    enter_number(*full, "1861");
    QTRY_VERIFY(full->isEnabled() && full->value() == 1861.);
    manager->accept();
    QTRY_VERIFY(!manager);
    const auto base = take(camera_base_settings(window.draft().resources.front()));
    QVERIFY(base && base->gain.value == 9. && base->exposure.value == 1861.);
    QCOMPARE(a->connection_counts().opens, initial_a.opens);
    QCOMPARE(b->connection_counts().writes, initial_b.writes);
    QVERIFY(window.draft().resources.back().location == draft.resources.back().location);
} catch (const std::exception& failure) { QFAIL(failure.what()); }

void DeviceRuntimeTests::camera_feature_favorites() try
{
    QTemporaryDir scratch;
    QVERIFY(scratch.isValid());
    const auto registry = take(app::make_production_tool_registry());
    auto draft = tuning_solution(registry);
    draft.resources.front().name = "三号线装配工位左侧外观检测相机（定位及缺陷检测共用）";
    EditorWindow window(draft, registry);
    auto& controller = connect_for_tuning(window);
    const auto devices = controller.existing_device_manager();
    const auto& resource = draft.resources.front();
    const auto generation = devices->status(resource).camera_generation;
    const auto sim = simulated_camera();
    const auto initial = sim->connection_counts();
    QPointer<QDialog> manager = open_camera_from_toolbar(window);
    QVERIFY(manager);
    const auto fits = [](QWidget& widget) {
        const auto room = widget.screen()->availableGeometry().size();
        return widget.width() <= room.width() && widget.height() <= room.height();
    };
    const auto capture = [](QWidget& widget, const QString& suffix) {
        auto path = qEnvironmentVariable("VISIONPRO_STAGE7_SCREENSHOT");
        if (path.isEmpty()) return true;
        if (path.endsWith(".png", Qt::CaseInsensitive)) path.chop(4);
        return widget.grab().save(path + "-" + suffix + ".png");
    };
    auto* list = manager->findChild<QListWidget*>("cameraDeviceList");
    auto* tabs = manager->findChild<QTabWidget*>("cameraManagementTabs");
    auto* confirm = manager->findChild<QPushButton*>("cameraManagementConfirm");
    QVERIFY(list && list->currentItem() && tabs && confirm && fits(*manager));
    const auto fullName = QStringLiteral("1 ") + QString::fromStdString(resource.name);
    QCOMPARE(list->currentItem()->toolTip(), fullName);
    QVERIFY(list->fontMetrics().horizontalAdvance(fullName) > list->viewport()->width());
    QVERIFY(!list->horizontalScrollBar()->isVisible());
    auto* common = qobject_cast<QScrollArea*>(tabs->currentWidget());
    QVERIFY(common && tabs->currentIndex() == 0);
    auto* properties = manager->findChild<QPushButton*>("cameraProperties");
    QTRY_VERIFY(properties && properties->isEnabled());
    if (const auto path = qEnvironmentVariable("VISIONPRO_TUNING_SCREENSHOT"); !path.isEmpty())
        QVERIFY(manager->grab().save(path));
    int actions{};
    bool category_ignored{}, selection_preserved = true;
    QTimer::singleShot(0, manager, [&] {
        auto* dialog = manager->findChild<QDialog*>("cameraPropertiesDialog");
        if (!dialog) return;
        auto* tree = dialog->findChild<QTreeWidget*>("cameraFeatureTree");
        if (tree && tree->topLevelItemCount()) {
            tree->setCurrentItem(tree->topLevelItem(0));
            category_ignored = !camera_context(*tree, tree->visualItemRect(tree->currentItem()).center());
        }
        if (tree) for (const auto& key : {"ExposureTime", "ExposureTime", "DeviceUserID"}) {
            auto* item = static_cast<QTreeWidgetItem*>(nullptr);
            for (QTreeWidgetItemIterator iter(tree); *iter; ++iter)
                if ((*iter)->data(0, Qt::UserRole).toString() == key) { item = *iter; break; }
            if (!item) continue;
            tree->expandAll();
            tree->scrollToItem(item);
            const auto rect = tree->visualItemRect(item);
            camera_context(*tree, {80, rect.center().y()}, [&](QMenu* menu) {
                selection_preserved &= tree->currentItem() == tree->topLevelItem(0);
                QCOMPARE(menu->objectName(), QStringLiteral("cameraFeatureMenu"));
                QCOMPARE(menu->actions().size(), 1);
                auto* add = menu->actions().front();
                QCOMPARE(add->objectName(), QStringLiteral("addCameraFavoriteHere"));
                QCOMPARE(add->text(), QStringLiteral("添加至收藏夹"));
                if (add->isEnabled() == (actions != 1)) ++actions;
                if (!add->isEnabled()) { menu->close(); return; }
                QTest::mouseClick(menu, Qt::LeftButton, {}, menu->actionGeometry(add).center());
            });
        }
        dialog->reject();
    });
    properties->click();
    QCOMPARE(actions, 3);
    QVERIFY(category_ignored && selection_preserved);
    QCOMPARE(sim->connection_counts().writes, initial.writes);
    QCOMPARE(manager->findChildren<QDoubleSpinBox*>("cameraFavorite_ExposureTime").size(), 1);
    QVERIFY(manager->findChild<QLineEdit*>("cameraFavorite_DeviceUserID"));
    auto* edit = manager->findChild<QPushButton*>("cameraEditFavorites");
    QVERIFY(edit && edit->isEnabled());
    auto* line = common->findChild<QComboBox*>("cameraIoLine");
    auto* mode = common->findChild<QComboBox*>("cameraIoMode");
    QTRY_VERIFY(line && mode && line->isVisible() && !mode->isEnabled());
    common->ensureWidgetVisible(line);
    QVERIFY(line->visibleRegion().contains(line->rect().center()));
    common->ensureWidgetVisible(edit);
    QVERIFY(common->verticalScrollBar()->value() > 0 && edit->visibleRegion().contains(edit->rect().center()));
    bool moved = false;
    bool group_dialog_ok = false;
    QTimer::singleShot(0, manager, [&] {
        auto* dialog = manager->findChild<QDialog*>("cameraFavoritesDialog");
        if (!dialog) return;
        QTimer::singleShot(0, dialog, [&,dialog] {
            auto* name = dialog->findChild<QDialog*>("cameraGroupNameDialog");
            if (!name) return;
            name->findChild<QLineEdit*>("cameraGroupName")->setText("  现场  ");
            auto* ok = ok_button(*name);
            group_dialog_ok = ok && fits(*name) && ok->isEnabled() && ok->isVisible();
            if (group_dialog_ok) ok->click();
            else name->reject();
        });
        dialog->findChild<QPushButton*>("cameraAddGroup")->click();
        dialog->findChild<QRadioButton*>("cameraGroup_0")->click();
        auto* target = dialog->findChild<QComboBox*>("cameraMoveGroup");
        if (target->isEnabled() && target->count() == 1) {
            emit target->activated(0);
            moved = !target->isEnabled();
        }
        auto* ok = ok_button(*dialog);
        group_dialog_ok = group_dialog_ok && ok && fits(*dialog) && ok->isEnabled() &&
            ok->isVisible() && capture(*dialog, "groups");
        if (group_dialog_ok) ok->click();
        else dialog->reject();
    });
    QTest::mouseClick(edit, Qt::LeftButton);
    QVERIFY(group_dialog_ok && moved);
    QTimer::singleShot(0, manager, [&] {
        auto* dialog = manager->findChild<QDialog*>("cameraFavoritesDialog");
        if (!dialog) return;
        if (auto* remove = dialog->findChild<QToolButton*>("cameraRemoveGroup_1")) remove->click();
        dialog->reject();
    });
    edit->click();
    QCOMPARE(sim->connection_counts().writes, initial.writes);
    auto* custom = manager->findChild<QLineEdit*>("cameraFavorite_DeviceUserID");
    QVERIFY(custom && custom->isVisible() && custom->isEnabled());
    custom->setFocus();
    custom->setText("inspection");
    QTest::keyClick(custom, Qt::Key_Return);
    QTRY_VERIFY(custom->isEnabled());
    auto* favorite = manager->findChild<QDoubleSpinBox*>("cameraFavorite_ExposureTime");
    QVERIFY(favorite && favorite->isEnabled());
    enter_number(*favorite, "1720");
    auto* fixed = manager->findChild<QDoubleSpinBox*>("cameraBaseExposure");
    QTRY_VERIFY(fixed->isEnabled() && fixed->value() == 1720.);
    QCOMPARE(sim->connection_counts().writes, initial.writes + 2);
    // Switching pages must neither reselect the device nor replay any commands.
    const auto edited = sim->connection_counts();
    for (const int page : {1, 0}) {
        auto* bar = tabs->tabBar();
        QTest::mouseClick(bar, Qt::LeftButton, Qt::NoModifier, bar->tabRect(page).center());
        QCOMPARE(tabs->currentIndex(), page);
        QVERIFY(list->currentItem() && list->currentItem()->data(Qt::UserRole).toString() ==
            QString::fromStdString(resource.id.to_string()));
        QVERIFY(sim->connected() && devices->status(resource).camera_generation == generation);
        if (page == 1) {
            auto* acquire = tabs->currentWidget()->findChild<QCheckBox*>("cameraStartAcquisition");
            QVERIFY(acquire && acquire->isVisible() && !edit->isVisible() && capture(*manager, "trigger"));
        }
    }
    common->ensureWidgetVisible(custom);
    QVERIFY(custom->isVisible() && custom->text() == "inspection" && favorite->value() == 1720.);
    QVERIFY(std::ranges::any_of(common->findChildren<QLabel*>(), [](QLabel* label) {
        return label->isVisible() && label->text() == QStringLiteral("现场");
    }));
    QTRY_VERIFY(confirm->isEnabled() && confirm->visibleRegion().contains(confirm->rect().center()));
    QVERIFY(capture(*manager, "common"));
    const auto after = sim->connection_counts();
    QVERIFY(after.opens == edited.opens && after.closes == edited.closes && after.applications == edited.applications &&
        after.writes == edited.writes && after.software_triggers == edited.software_triggers &&
        after.output_commands == edited.output_commands && after.loads == edited.loads && after.saves == edited.saves);
    QTest::mouseClick(confirm, Qt::LeftButton);
    QTRY_VERIFY(!manager);
    QVERIFY(sim->connected() && devices->status(resource).camera_generation == generation);
    const auto root = fs::path(scratch.path().toStdU16String()) / "favorites";
    window.transfer_document(root, SolutionTransfer::SaveAs);
    wait_for_file(window);
    const auto reloaded = take(load_solution(root, registry)).solution();
    const auto base = take(camera_base_settings(reloaded.resources.front()));
    QVERIFY(base);
    const auto& groups = base->setup.profile.favorites;
    QCOMPARE(groups.size(), 2u);
    QVERIFY(groups.front().features.empty() && groups.back().name == "现场");
    QVERIFY(groups.back().features == std::vector<std::string>({"ExposureTime", "DeviceUserID"}));
    QVERIFY(base->exposure.value == 1720.);
    const auto& settings = base->setup.profile.settings;
    QCOMPARE(settings.size(), 1u);
    QVERIFY(settings.front().key == "DeviceUserID" && std::get<std::string>(settings.front().value) == "inspection");
    CameraManagementModel replacement(reloaded);
    auto* row = replacement.find(reloaded.resources.front().id);
    QVERIFY(row);
    row->base.setup.load_user_set = true;
    row->set_target("SIM-002", {});
    QVERIFY(row->base.setup.load_user_set && row->base.setup.profile.favorites == groups);
    QVERIFY(row->base.setup.profile.settings.empty() && !row->base.exposure.value);
    QCOMPARE(sim->connection_counts().writes, initial.writes + 2);
    QCOMPARE(sim->connection_counts().saves, initial.saves);
    QCOMPARE(sim->connection_counts().loads, initial.loads);
} catch (const std::exception& failure) { QFAIL(failure.what()); }


void DeviceRuntimeTests::camera_tuning_permissions() try
{
    const auto registry = take(app::make_production_tool_registry());
    EditorWindow window(tuning_solution(registry), registry);
    auto& controller = connect_for_tuning(window);
    auto* workspace = window.findChild<WorkspaceResults*>();
    workspace->set_resource(&controller, window.draft().resources.front().id);
    auto* compact = window.findChild<QDoubleSpinBox*>("resourceCameraGain");
    QTRY_VERIFY(compact && compact->isEnabled());
    action(window, "globalCameraManagement").trigger();
    QPointer<QDialog> manager = window.findChild<QDialog*>("cameraManagementDialog");
    QVERIFY(manager);
    auto* mode = manager->findChild<QComboBox*>("cameraBaseGainMode");
    auto* gain = manager->findChild<QDoubleSpinBox*>("cameraBaseGain");
    auto* lower = manager->findChild<QDoubleSpinBox*>("cameraGainLower");
    auto* upper = manager->findChild<QDoubleSpinBox*>("cameraGainUpper");
    auto* gamma_on = manager->findChild<QCheckBox*>("cameraGammaEnabled");
    auto* gamma = manager->findChild<QDoubleSpinBox*>("cameraGamma");
    auto* selector = manager->findChild<QComboBox*>("cameraGammaSelector");
    auto* error = manager->findChild<QLabel*>("cameraManagementError");
    auto* width = manager->findChild<QSpinBox*>("cameraWidth");
    auto* pixel = manager->findChild<QComboBox*>("cameraPixelFormat");
    auto* interpolation = manager->findChild<QComboBox*>("cameraBayerQuality");
    const auto sim = simulated_camera();
    QTRY_VERIFY(mode && mode->isEnabled());
    choose_value(*mode, "Continuous");
    QTRY_VERIFY(lower->isVisible() && upper->isEnabled() && !gain->isEnabled() && !compact->isEnabled());
    enter_number(*upper, "12");
    QTRY_VERIFY(upper->isEnabled() && upper->value() == 12.);
    const auto before = sim->connection_counts().writes;
    enter_number(*lower, "15");
    QVERIFY(!error->text().isEmpty() && lower->value() <= 12.);
    QCOMPARE(sim->connection_counts().writes, before);
    choose_value(*mode, "Once");
    QTRY_VERIFY(mode->isEnabled() && mode->currentData() == "Off" && gain->isEnabled() && compact->isEnabled());
    QVERIFY(!lower->isVisible());
    QTRY_VERIFY(gamma_on && gamma_on->isEnabled());
    if (!gamma_on->isChecked()) gamma_on->click();
    QTRY_VERIFY(selector->isEnabled());
    choose_value(*selector, "sRGB");
    QTRY_VERIFY(selector->isEnabled() && !gamma->isEnabled());
    choose_value(*selector, "User");
    QTRY_VERIFY(gamma->isEnabled());
    gamma_on->click();
    QTRY_VERIFY(gamma_on->isEnabled() && !selector->isEnabled() && !gamma->isEnabled());
    QVERIFY(width && width->isEnabled() && pixel && pixel->isEnabled());
    enter_number(*width, "16");
    QTRY_VERIFY(width->isEnabled() && width->value() == 16);
    choose_value(*pixel, "BayerRG8");
    QTRY_VERIFY(interpolation && interpolation->isEnabled());
    const auto before_quality = sim->connection_counts().writes;
    choose_value(*interpolation, "Optimal");
    QTRY_VERIFY(interpolation->isEnabled() && interpolation->currentData() == "Optimal");
    QCOMPARE(sim->connection_counts().writes, before_quality);
    auto* confirm = manager->findChild<QPushButton*>("cameraManagementConfirm");
    QVERIFY(confirm && confirm->isEnabled());
    manager->activateWindow();
    width->setFocus();
    QTRY_VERIFY(width->hasFocus());
    width->selectAll();
    QTest::keyClicks(width, "0");
    QTest::mouseClick(confirm, Qt::LeftButton);
    QVERIFY(manager && !error->text().isEmpty() && width->value() == 16);
    QCOMPARE(sim->connection_counts().writes, before_quality);
    width->setFocus();
    width->selectAll();
    QTest::keyClicks(width, "32");
    QTest::mouseClick(confirm, Qt::LeftButton);
    QTRY_VERIFY(!manager);
    QCOMPARE(sim->connection_counts().writes, before_quality + 1);
    const auto base = take(camera_base_settings(window.draft().resources.front()));
    QVERIFY(base && base->setup.width == 32 && base->setup.profile.bayer == BayerQuality::Optimal);
    QVERIFY(base->gain.mode == CameraControlMode::Fixed && base->setup.pixel_format == "BayerRG8");
} catch (const std::exception& failure) { QFAIL(failure.what()); }


namespace {
void card_screen(QWidget& widget, const QString& suffix)
{
    auto path = qEnvironmentVariable("VISIONPRO_CARDS_SCREENSHOT");
    if (path.isEmpty()) return;
    QCoreApplication::processEvents();
    path.chop(4);
    require(widget.grab().save(path + "-" + suffix + ".png"), "Could not save the card configuration image.");
}

void select_card_file(QWidget& page, const QString& path)
{
    auto* open = page.findChild<QToolButton*>("cardFile");
    require(open && open->isEnabled(), "Missing local card file chooser.");
    open->click();
    const auto dialogs = page.window()->findChildren<QFileDialog*>();
    for (auto* picker : dialogs) {
        if (!picker->isVisible()) continue;
        require(picker->fileMode() == QFileDialog::ExistingFile, "The chooser offered a nonexistent file.");
        if (path.isEmpty()) picker->reject();
        else {
            picker->selectFile(path);
            static_cast<QDialog*>(picker)->accept();
            require(picker->result() == QDialog::Accepted, "The selected configuration file was not accepted.");
        }
        return;
    }
    throw std::runtime_error("Card file chooser did not open.");
}

void choose_card_option(QComboBox& box, const QString& label)
{
    const auto index = box.findText(label);
    require(index >= 0 && box.isEnabled(), "Unavailable card setting.");
    box.setCurrentIndex(index);
    emit box.activated(index);
}

QString make_card_file(const QTemporaryDir& temp, const QString& name)
{
    QFile file(temp.filePath(name));
    require(file.open(QIODevice::WriteOnly), "Failed to create a local reference.");
    file.write("opaque vendor file");
    file.close();
    return file.fileName();
}
} // namespace

void DeviceRuntimeTests::camera_card_forms() try
{
    const bool old = QApplication::testAttribute(Qt::AA_DontUseNativeDialogs);
    QApplication::setAttribute(Qt::AA_DontUseNativeDialogs);
    const auto restoreDialogs = qScopeGuard([old] { QApplication::setAttribute(Qt::AA_DontUseNativeDialogs, old); });
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const auto hcf = make_card_file(directory, "面阵 参数.HCF");
    const auto ccf = make_card_file(directory, "缓存 一.ccf");
    const auto ccf2 = make_card_file(directory, "缓存 二.ccf");
    const auto dcf = make_card_file(directory, "增益.dcf");
    CameraCardForms forms;
    forms.resize(640, 568);
    forms.show();
    auto row = FrameGrabberCamera{take(IdFactory::generate<FrameGrabberCameraId>()), 1, "HKR", 0};
    int edits{};
    QString error;
    forms.changed = [&](const FrameGrabberCamera& value) { row = value; ++edits; };
    forms.feedback = [&](const QString& value) { error = value; };
    forms.show_card(row, directory.path(), true);
    auto* board = forms.findChild<QComboBox*>("hkrBoard");
    auto* camera = forms.currentWidget()->findChild<QComboBox*>("cardCamera");
    auto* source = forms.findChild<QComboBox*>("hkrSource");
    auto* selector = forms.findChild<QComboBox*>("hkrSelector");
    auto* trigger = forms.findChild<QCheckBox*>("cardTrigger");
    auto* pulses = forms.findChild<QLineEdit*>("hkrPulses");
    QVERIFY(board && camera && source && selector && trigger && pulses);
    QVERIFY(!board->isEnabled() && !board->count() && !camera->isEnabled() && !camera->count());
    QVERIFY(pulses->isReadOnly() && pulses->text().isEmpty() && !edits);
    QVERIFY(!source->isEnabled() && !selector->isEnabled());
    trigger->click();
    QVERIFY(source->isEnabled() && source->count() == 1 && selector->count() == 1);
    choose_card_option(*source, "SOFTWARE");
    choose_card_option(*selector, "FrameBurstStart");
    forms.show_card(row, directory.path(), true, HkrCameraClass::Area);
    QVERIFY(selector->count() == 1 && selector->currentText() == "FrameBurstStart" && !camera->count());
    forms.show_card(row, directory.path(), true, HkrCameraClass::Line);
    choose_card_option(*selector, "LineStart");
    choose_card_option(*source, "Line2");
    trigger->click();
    QVERIFY(!source->isEnabled() && !selector->isEnabled());
    select_card_file(*forms.currentWidget(), hcf);
    QCOMPARE(row.file->base, PathBase::SolutionDirectory);
    QCOMPARE(QString::fromStdString(row.file->path), QFileInfo(hcf).fileName());
    const auto prior = edits;
    forms.show_card(row, directory.path(), true);
    QVERIFY(edits == prior && !trigger->isChecked() && selector->findText("LineStart") < 0);
    QVERIFY(std::get<HkrConfig>(row.config).selector == HkrTriggerSelector::LineStart &&
        std::get<HkrConfig>(row.config).source == HkrTriggerSource::Line2);
    row.config = DalsaConfig{};
    row.file.reset();
    forms.show_card(row, {}, true);
    auto* buffers = forms.findChild<QSpinBox*>("dalsaBuffers");
    QVERIFY(buffers && !buffers->isEnabled() && !std::get<DalsaConfig>(row.config).buffer_count);
    select_card_file(*forms.currentWidget(), {});
    select_card_file(*forms.currentWidget(), dcf);
    QVERIFY(!error.isEmpty() && !row.file && !buffers->isEnabled() && edits == prior);
    select_card_file(*forms.currentWidget(), ccf);
    QVERIFY(error.isEmpty() && row.file && row.file->base == PathBase::Absolute && buffers->isEnabled());
    buffers->setValue(27);
    select_card_file(*forms.currentWidget(), ccf2);
    QVERIFY(row.file->path == ccf2.toStdString() && std::get<DalsaConfig>(row.config).buffer_count == 27u);
    select_card_file(*forms.currentWidget(), {});
    QVERIFY(row.file->path == ccf2.toStdString());
    row.config = MatroxConfig{};
    row.file.reset();
    forms.show_card(row, directory.path(), true);
    auto* fps = forms.findChild<QDoubleSpinBox*>("matroxFrameRate");
    auto* mode = forms.findChild<QComboBox*>("matroxGainMode");
    auto* gain = forms.findChild<QDoubleSpinBox*>("matroxGain");
    auto* actual = forms.findChild<QLineEdit*>("matroxActualRate");
    QVERIFY(fps && mode && gain && actual && !fps->isEnabled() && !mode->isEnabled() && !gain->isEnabled());
    select_card_file(*forms.currentWidget(), dcf);
    QVERIFY(fps->isEnabled() && mode->isEnabled() && !gain->isEnabled());
    choose_card_option(*mode, "OFF");
    QVERIFY(gain->isEnabled());
    gain->setValue(0.);
    choose_card_option(*mode, "ONCE");
    QVERIFY(!gain->isEnabled() && std::get<MatroxConfig>(row.config).gain == 0.);
    choose_card_option(*mode, "CONTINUOUS");
    QVERIFY(!gain->isEnabled() && actual->isReadOnly() && actual->text().isEmpty());
    QVERIFY(QFile::remove(dcf));
    forms.show_card(row, directory.path(), true);
    QVERIFY(mode->currentText() == "CONTINUOUS" && !gain->isEnabled() && fps->isEnabled());
    forms.show_card(row, directory.path(), false);
    QVERIFY(!mode->isEnabled() && !fps->isEnabled() && !forms.currentWidget()->findChild<QToolButton*>("cardFile")->isEnabled());
}
catch (const std::exception& error) { QFAIL(error.what()); }

void DeviceRuntimeTests::camera_card_serial()
{
    MatroxSerialDialog dialog;
    dialog.show();
    auto* tree = dialog.findChild<QTreeWidget*>("serialDeviceTree");
    auto* buttons = dialog.findChild<QDialogButtonBox*>();
    auto* filter = dialog.findChild<QCheckBox*>("cameraLinkOnly");
    auto* skip = dialog.findChild<QCheckBox*>("serialSkip");
    auto* baud = dialog.findChild<QComboBox*>("serialBaudRate");
    QVERIFY(tree && buttons && filter && skip && baud);
    QCOMPARE(dialog.windowTitle(), QStringLiteral("Select a serial device"));
    QCOMPARE(tree->topLevelItemCount(), 0);
    QCOMPARE(baud->currentText(), QStringLiteral("115200"));
    QVERIFY(!buttons->button(QDialogButtonBox::Ok)->isEnabled());
    card_screen(dialog, "serial");
    filter->click();
    skip->click();
    baud->setCurrentText("9600");
    QVERIFY(baud->currentText() == "9600" && !tree->topLevelItemCount() && !buttons->button(QDialogButtonBox::Ok)->isEnabled());
    buttons->button(QDialogButtonBox::Cancel)->click();
    QCOMPARE(dialog.result(), int(QDialog::Rejected));
    MatroxSerialDialog reopened;
    QVERIFY(reopened.findChild<QComboBox*>("serialBaudRate")->currentText() == "115200" &&
        !reopened.findChild<QCheckBox*>("serialSkip")->isChecked());
    reopened.show();
    reopened.close();
    QCOMPARE(reopened.result(), int(QDialog::Rejected));
}

void DeviceRuntimeTests::camera_card_management() try
{
    const bool old = QApplication::testAttribute(Qt::AA_DontUseNativeDialogs);
    QApplication::setAttribute(Qt::AA_DontUseNativeDialogs);
    const auto restoreDialogs = qScopeGuard([old] { QApplication::setAttribute(Qt::AA_DontUseNativeDialogs, old); });
    const auto registry = take(app::make_production_tool_registry());
    auto initial = tuning_solution(registry);
    const auto resource = initial.resources.front();
    EditorWindow window(initial, registry);
    auto& controller = connect_for_tuning(window);
    auto& canvas = scene(window);
    auto& history = canvas.undoStack();
    const auto baseline = history.index();
    const auto service = controller.existing_device_manager();
    const auto generation = service->status(resource).camera_generation;
    const auto sim = simulated_camera();
    const auto before = sim->connection_counts();
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const auto hcf = make_card_file(temp, "线阵 配置.hcf");
    const auto ccf = make_card_file(temp, "检验 1.ccf");
    const auto dcf = make_card_file(temp, "曝光.dcf");
    QVERIFY(canvas.reveal_node(initial.workflows.front().entries.front()));
    auto& inspector = properties(window);
    auto* icon = inspector.findChild<QToolButton*>("openSourceCameraManager");
    auto* candidates = inspector.findChild<QComboBox*>("selectNodeResource");
    QVERIFY(icon && candidates);
    const auto candidate_count = candidates->count();
    const auto dialog = [&] { return window.findChild<QDialog*>("cameraManagementDialog"); };
    icon->click();
    QPointer<QDialog> manager = dialog();
    QVERIFY(manager);
    auto* list = manager->findChild<QListWidget*>("cameraDeviceList");
    auto* add = manager->findChild<QToolButton*>("addManagedCamera");
    auto* tabs = manager->findChild<QTabWidget*>("cameraManagementTabs");
    auto* cards = manager->findChild<QStackedWidget*>("cameraCardForms");
    QVERIFY(list && add && tabs && cards && list->count() == 1);
    QTRY_VERIFY(manager->findChild<QCheckBox*>("cameraStartAcquisition")->isEnabled());
    const auto append = [&](CameraKind kind) {
        const auto count = list->count();
        QTimer::singleShot(0, manager, [kind] {
            auto* picker = qobject_cast<QDialog*>(QApplication::activeModalWidget());
            if (!picker) return;
            auto* choice = picker->findChild<QComboBox*>("cameraType");
            if (!choice) { picker->reject(); return; }
            choice->setCurrentIndex(choice->findData(int(kind)));
            picker->accept();
        });
        add->click();
        require(list->count() == count + 1 && !tabs->isVisible() && cards->isVisible(), "Wrong card page.");
        auto* page = cards->currentWidget();
        auto* camera = page->findChild<QComboBox*>("cardCamera");
        auto* refresh = page->findChild<QToolButton*>("cardRefresh");
        require(camera && !camera->count() && !camera->isEnabled() && refresh && !refresh->isEnabled() &&
            !list->currentItem()->data(Qt::UserRole).isValid(), "A card supplied a selectable runtime device.");
    };
    const auto menu_edit = [&](const QString& new_name) {
        QTimer::singleShot(0, manager, [&] {
            auto* menu = qobject_cast<QMenu*>(QApplication::activePopupWidget());
            if (!menu) return;
            menu->setActiveAction(new_name.isEmpty() ? menu->actions().last() : menu->actions().first());
            QTimer::singleShot(0, manager, [&] {
                auto* prompt = qobject_cast<QDialog*>(QApplication::activeModalWidget());
                if (!prompt) return;
                if (auto* name = prompt->findChild<QLineEdit*>("cameraDeviceName")) name->setText(new_name);
                if (auto* ok = ok_button(*prompt)) ok->click();
                else prompt->reject();
            });
            QTest::keyClick(menu, Qt::Key_Return);
        });
        emit list->customContextMenuRequested(list->visualItemRect(list->currentItem()).center());
    };
    append(CameraKind::Hkr);
    auto* width = cards->findChild<QSpinBox*>("hkrWidth");
    QVERIFY(width && width->isEnabled());
    width->setValue(2048);
    select_card_file(*cards->currentWidget(), hcf);
    cards->findChild<QCheckBox*>("cardTrigger")->click();
    choose_card_option(*cards->findChild<QComboBox*>("hkrSource"), "SOFTWARE");
    choose_card_option(*cards->findChild<QComboBox*>("hkrSelector"), "FrameBurstStart");
    menu_edit(QStringLiteral("侧面检测"));
    QCOMPARE(list->currentItem()->text(), QStringLiteral("2 侧面检测"));
    card_screen(*manager, "hkr");
    append(CameraKind::Dalsa);
    select_card_file(*cards->currentWidget(), ccf);
    cards->findChild<QSpinBox*>("dalsaBuffers")->setValue(9);
    card_screen(*manager, "dalsa");
    append(CameraKind::Matrox);
    select_card_file(*cards->currentWidget(), dcf);
    cards->findChild<QDoubleSpinBox*>("matroxFrameRate")->setValue(32.5);
    cards->findChild<QDoubleSpinBox*>("matroxExposure")->setValue(125.25);
    auto* mode = cards->findChild<QComboBox*>("matroxGainMode");
    choose_card_option(*mode, "OFF");
    cards->findChild<QDoubleSpinBox*>("matroxGain")->setValue(1.5);
    choose_card_option(*mode, "CONTINUOUS");
    card_screen(*manager, "matrox");
    append(CameraKind::Hkr);
    QCOMPARE(width->value(), 0);
    width->setValue(640);
    list->setCurrentRow(1);
    QCOMPARE(width->value(), 2048);
    list->setCurrentRow(4);
    QCOMPARE(width->value(), 640);
    QVERIFY(window.draft().frame_grabber_cameras.empty());
    manager->accept();
    QTRY_VERIFY(!manager);
    QCOMPARE(history.index(), baseline + 1);
    const auto saved = window.draft().frame_grabber_cameras;
    QCOMPARE(saved.size(), 4u);
    QVERIFY(saved.front().id != saved.back().id && saved[0].name == "侧面检测" && saved[0].order == 1 &&
        saved[3].order == 4 && saved[3].camera_id == 5 && !saved[3].file && saved[0].file &&
        saved[0].file->base == PathBase::Absolute && saved[0].file->path == hcf.toStdString());
    QVERIFY(std::get<HkrConfig>(saved.front().config).width == 2048u &&
        !std::get<HkrConfig>(saved.front().config).height && std::get<HkrConfig>(saved.back().config).width == 640u &&
        std::get<DalsaConfig>(saved[1].config).buffer_count == 9u);
    const auto& optics = std::get<MatroxConfig>(saved[2].config);
    QVERIFY(optics.frame_rate == 32.5 && optics.exposure_us == 125.25 && optics.gain == 1.5 &&
        optics.gain_mode == MatroxGainMode::Continuous);
    QVERIFY(window.draft().resources.size() == 1 && window.draft().resources.front().camera_id == resource.camera_id &&
        window.draft().workflows.front().nodes.front().resources.front().resource.id == resource.id);
    candidates = inspector.findChild<QComboBox*>("selectNodeResource");
    QVERIFY(candidates && candidates->count() == candidate_count);
    history.undo();
    QVERIFY(window.draft().frame_grabber_cameras.empty());
    history.redo();
    QVERIFY(window.draft().frame_grabber_cameras == saved);
    const auto folder = fs::path(temp.path().toStdU16String()) / "mixed";
    take(write_new_solution(folder, window.draft()));
    QVERIFY(QFile::remove(dcf));
    auto loaded = take(load_solution(folder, registry));
    QVERIFY(loaded.solution().frame_grabber_cameras == saved);
    const auto reopen = [&] {
        action(window, "globalCameraManagement").trigger();
        manager = dialog();
        require(manager, "Could not reopen cards.");
        list = manager->findChild<QListWidget*>("cameraDeviceList");
        list->setCurrentRow(3);
    };
    reopen();
    QVERIFY(manager->findChild<QComboBox*>("matroxGainMode")->currentText() == "CONTINUOUS" &&
        !manager->findChild<QDoubleSpinBox*>("matroxGain")->isEnabled());
    manager->findChild<QDoubleSpinBox*>("matroxFrameRate")->setValue(13.);
    menu_edit({});
    QCOMPARE(list->count(), 4);
    QVERIFY(list->currentItem() && !list->currentItem()->data(Qt::UserRole).isValid());
    manager->close();
    QTRY_VERIFY(!manager);
    QVERIFY(window.draft().frame_grabber_cameras == saved && history.index() == baseline + 1);
    reopen();
    manager->accept();
    QTRY_VERIFY(!manager);
    QCOMPARE(history.index(), baseline + 1);
    reopen();
    menu_edit({});
    manager->accept();
    QTRY_VERIFY(!manager);
    const auto& remaining = window.draft().frame_grabber_cameras;
    QVERIFY(remaining.size() == 3 && remaining.back().id == saved.back().id &&
        remaining.back().order == 3 && remaining.back().camera_id == 5);
    history.undo();
    QVERIFY(window.draft().frame_grabber_cameras == saved);
    const auto after = sim->connection_counts();
    QVERIFY(after.opens == before.opens && after.closes == before.closes && after.loads == before.loads &&
        after.saves == before.saves && after.applications == before.applications && after.writes == before.writes &&
        after.software_triggers == before.software_triggers && after.output_commands == before.output_commands);
    QVERIFY(sim->connected() && service->status(resource).camera_generation == generation);
    EditorWindow reloaded(loaded.solution(), registry);
    reloaded.show();
    action(reloaded, "globalCameraManagement").trigger();
    QPointer<QDialog> restored = reloaded.findChild<QDialog*>("cameraManagementDialog");
    QVERIFY(restored);
    auto* rows = restored->findChild<QListWidget*>("cameraDeviceList");
    auto* forms = restored->findChild<QStackedWidget*>("cameraCardForms");
    QVERIFY(rows && forms && rows->count() == 5);
    rows->setCurrentRow(1);
    QCOMPARE(rows->currentItem()->text(), QStringLiteral("2 侧面检测"));
    QCOMPARE(forms->findChild<QSpinBox*>("hkrWidth")->value(), 2048);
    QVERIFY(forms->findChild<QCheckBox*>("cardTrigger")->isChecked());
    QCOMPARE(forms->findChild<QComboBox*>("hkrSource")->currentText(), QStringLiteral("SOFTWARE"));
    rows->setCurrentRow(2);
    QCOMPARE(forms->findChild<QSpinBox*>("dalsaBuffers")->value(), 9);
    rows->setCurrentRow(3);
    auto* path = forms->currentWidget()->findChild<QLineEdit*>("cardFilePath");
    QVERIFY(path && QDir::fromNativeSeparators(path->toolTip()) == dcf && path->text().endsWith(".dcf"));
    QCOMPARE(forms->findChild<QDoubleSpinBox*>("matroxFrameRate")->value(), 32.5);
    QCOMPARE(forms->findChild<QComboBox*>("matroxGainMode")->currentText(), QStringLiteral("CONTINUOUS"));
    QVERIFY(!forms->findChild<QDoubleSpinBox*>("matroxGain")->isEnabled());
    QVERIFY(!restored->findChild<QDialog*>("matroxSerialDialog"));
    rows->setCurrentRow(4);
    QCOMPARE(forms->findChild<QSpinBox*>("hkrWidth")->value(), 640);
    QVERIFY(!forms->findChild<QCheckBox*>("cardTrigger")->isChecked());
    restored->close();
    QTRY_VERIFY(!restored);
    CameraManagementModel another(take(make_empty_solution("另一方案")));
    QVERIFY(another.entries().empty());
}
catch (const std::exception& error) { QFAIL(error.what()); }

void DeviceRuntimeTests::camera_device_controls() try
{
    const auto registry = take(app::make_production_tool_registry());
    auto original = tuning_solution(registry, true);
    CameraBaseSettings base;
    base.setup.profile.controls.lines = {{"Line1", CameraLineMode::Input, CameraOutputSource::Off, false},
                                         {"Line2", CameraLineMode::Input, CameraOutputSource::Off, false}};
    base.setup.profile.controls.light = {false, CameraLightMode::Constant};
    std::get<DeviceResource>(original.resources.front().location).configuration =
        take(camera_device_config("SIM-001", 0, CameraAcquisitionSettings{CameraMode::Software},
                                  CameraConnectionSettings{}, base));
    EditorWindow window(original, registry);
    connect_for_tuning(window);
    auto camera = simulated_camera();
    auto peer = simulated_camera("SIM-002");
    // The simulated device retains its physical trigger source between
    // documents. Free Line1 explicitly before exercising its output mode.
    take(camera->set_trigger(CameraMode::Software, {}, {}, {}));
    QVERIFY(camera->capabilities().trigger_mode == CameraMode::Software);
    const auto before = camera->connection_counts(), other = peer->connection_counts();
    action(window, "globalCameraManagement").trigger();
    QPointer<QDialog> dialog = window.findChild<QDialog*>("cameraManagementDialog");
    QVERIFY(dialog);
    auto* list = dialog->findChild<QListWidget*>("cameraDeviceList");
    auto* category = dialog->findChild<QComboBox*>("cameraCategory");
    auto* line = dialog->findChild<QComboBox*>("cameraIoLine");
    auto* mode = dialog->findChild<QComboBox*>("cameraIoMode");
    auto* output = dialog->findChild<QComboBox*>("cameraOutputLine");
    auto* source = dialog->findChild<QComboBox*>("cameraOutputSource");
    auto* level = dialog->findChild<QComboBox*>("cameraActiveLevel");
    auto* invert = dialog->findChild<QCheckBox*>("cameraOutputInverted");
    auto* pulse = dialog->findChild<QPushButton*>("cameraPulseOutput");
    auto* light = dialog->findChild<QCheckBox*>("cameraLightEnabled");
    auto* lightMode = dialog->findChild<QComboBox*>("cameraLightMode");
    auto* delay = dialog->findChild<QDoubleSpinBox*>("cameraLightDelay");
    auto* duration = dialog->findChild<QDoubleSpinBox*>("cameraLightDuration");
    auto* advance = dialog->findChild<QDoubleSpinBox*>("cameraLightAdvance");
    auto* split = dialog->findChild<QCheckBox*>("cameraStrobeSplit");
    auto* count = dialog->findChild<QSpinBox*>("cameraSplitCount");
    auto* confirm = dialog->findChild<QPushButton*>("cameraManagementConfirm");
    auto* feedback = dialog->findChild<QLabel*>("cameraManagementError");
    auto* triggers = dialog->findChild<QComboBox*>("cameraTriggerSource");
    QVERIFY(list && category && line && mode && output && source && level && invert && pulse && light &&
        lightMode && delay && duration && advance && split && count && confirm && feedback && triggers);
    QTRY_VERIFY(line->isEnabled() && line->currentData() == "Line0");
    QVERIFY(!mode->isEnabled() && !source->isVisible() && !light->isVisible());
    choose_value(*line, "Line1");
    QTRY_VERIFY(mode->isEnabled() && mode->currentData() == "Input");
    choose_value(*mode, "Strobe");
    QTRY_VERIFY(mode->isEnabled() && mode->currentData() == "Strobe");
    QVERIFY(triggers->findData("Line1") < 0 && triggers->findData("Line2") >= 0);
    choose_value(*mode, "Input");
    QTRY_VERIFY(mode->isEnabled() && triggers->findData("Line1") >= 0);
    const auto switch_type = [&](CameraCategory type) {
        const int i = category->findData(int(type));
        require(i >= 0 && category->isEnabled(), "Camera category unavailable");
        category->setCurrentIndex(i);
        emit category->activated(i);
    };
    switch_type(CameraCategory::Smart);
    QTRY_VERIFY(output->isEnabled() && source->isEnabled() && source->currentData() == "Off");
    QVERIFY(!line->isVisible() && !invert->isVisible() && !pulse->isVisible() && !pulse->isEnabled());
    choose_value(*source, "SoftwareTrigger");
    QTRY_VERIFY(pulse->isEnabled() && invert->isEnabled() && level->isEnabled());
    invert->click();
    QTRY_VERIFY(pulse->isEnabled() && invert->isChecked());
    level->setCurrentIndex(1);
    emit level->activated(1);
    QTRY_VERIFY(pulse->isEnabled() && level->currentIndex() == 1);
    pulse->click();
    pulse->click();
    QTRY_VERIFY(pulse->isEnabled() && camera->connection_counts().output_commands == before.output_commands + 1);
    QVERIFY(camera->observation().last_output_line == "Line1" && camera->observation().last_output_inverted);
    choose_value(*output, "Line2");
    QTRY_VERIFY(output->isEnabled() && source->currentData() == "Off" && !pulse->isVisible());
    choose_value(*source, "SoftwareTrigger");
    QTRY_VERIFY(pulse->isEnabled() && !invert->isChecked());
    camera->fail_next_output_command(-904);
    pulse->click();
    QTRY_VERIFY(pulse->isEnabled() && feedback->text().contains(QStringLiteral("结果未知")));
    QCOMPARE(camera->connection_counts().output_commands, before.output_commands + 2);
    QCOMPARE(camera->connection_counts().software_triggers, before.software_triggers);
    choose_value(*output, "Line1");
    QTRY_VERIFY(invert->isEnabled() && invert->isChecked() && level->currentIndex() == 1);
    QVERIFY(light->isEnabled() && !light->isChecked() && !lightMode->isVisible());
    light->click();
    QTRY_VERIFY(lightMode->isEnabled() && lightMode->currentData() == "Constant");
    QVERIFY(!delay->isVisible());
    choose_value(*lightMode,"Strobe");
    QTRY_VERIFY(delay->isVisible() && duration->isEnabled() && advance->isEnabled());
    delay->setValue(4.);
    QTRY_VERIFY(delay->isEnabled() && delay->value() == 4.);
    duration->setValue(95.);
    QTRY_VERIFY(duration->isEnabled() && duration->value() == 95.);
    advance->setValue(3.);
    QTRY_VERIFY(advance->isEnabled() && advance->value() == 3.);
    QVERIFY(split->isEnabled() && !count->isVisible());
    split->click();
    QVERIFY(count->isVisible() && count->isEnabled());
    count->setValue(2);
    if (const auto path = qEnvironmentVariable("VISIONPRO_CONTROLS_SCREENSHOT"); !path.isEmpty()) {
        auto* tabs = dialog->findChild<QTabWidget*>("cameraManagementTabs");
        auto* scroll = qobject_cast<QScrollArea*>(tabs->currentWidget());
        QVERIFY(scroll);
        QCoreApplication::processEvents();
        scroll->ensureWidgetVisible(advance, 0, 32);
        QVERIFY(dialog->grab().save(path));
    }
    // Switch devices while the original line write is still awaiting its UI callback.
    invert->click();
    list->setCurrentRow(1);
    QTRY_VERIFY(line->isEnabled() && category->isEnabled());
    switch_type(CameraCategory::Line);
    QTRY_VERIFY(line->isEnabled() && !output->isVisible() && !light->isVisible());
    switch_type(CameraCategory::Smart);
    QTRY_VERIFY(category->isEnabled() && light->isVisible() && !light->isEnabled() && !source->isEnabled());
    QCOMPARE(peer->connection_counts().writes, other.writes);
    QCOMPARE(peer->connection_counts().output_commands, other.output_commands);
    list->setCurrentRow(0);
    QTRY_VERIFY(invert->isEnabled() && !invert->isChecked() && count->value() == 2);
    QTRY_VERIFY(confirm->isEnabled());
    confirm->click();
    QTRY_VERIFY2(!dialog, qPrintable(feedback->text()));
    QTemporaryDir tmp;
    QVERIFY(tmp.isValid());
    const auto folder = fs::path(tmp.path().toStdU16String()) / "controls";
    take(write_new_solution(folder, window.draft()));
    const auto reopened = take(load_solution(folder, registry));
    const auto& definition = reopened.solution().resources.front();
    const auto saved = take(camera_base_settings(definition));
    QVERIFY(saved && saved->setup.profile.category == CameraCategory::Smart);
    const auto& io = saved->setup.profile.controls;
    QCOMPARE(io.lines.size(), 2u);
    QVERIFY(io.lines[0].source == CameraOutputSource::SoftwareTrigger && io.lines[0].inverted == false &&
            io.lines[1].source == CameraOutputSource::SoftwareTrigger && io.active_line == "Line1" &&
            io.active_high == false && io.light.enabled == true && io.light.mode == CameraLightMode::Strobe &&
            io.light.delay_us == 4. && io.light.duration_us == 95. && io.light.advance_us == 3.);
    QCOMPARE(take(camera_strobe_channels(definition)), 2u);
    QCOMPARE(camera->connection_counts().output_commands, before.output_commands + 2);
    QCOMPARE(camera->connection_counts().opens, before.opens);
    QCOMPARE(camera->connection_counts().saves, before.saves);
}
catch (const std::exception& error) { QFAIL(error.what()); }

void DeviceRuntimeTests::camera_trigger_settings() try
{
    const auto camera = simulated_camera();
    camera->set_multicast_supported(false);
    auto restore = qScopeGuard([&] { camera->set_multicast_supported(true); });
    const auto registry = take(app::make_production_tool_registry());
    EditorWindow window(tuning_solution(registry), registry);
    connect_for_tuning(window);
    action(window, "globalCameraManagement").trigger();
    QPointer<QDialog> manager = window.findChild<QDialog*>("cameraManagementDialog");
    QVERIFY(manager);
    auto* tabs = manager->findChild<QTabWidget*>("cameraManagementTabs");
    auto* acquire = manager->findChild<QCheckBox*>("cameraStartAcquisition");
    auto* toggle = manager->findChild<QCheckBox*>("cameraTriggerMode");
    auto* source = manager->findChild<QComboBox*>("cameraTriggerSource");
    auto* delay = manager->findChild<QDoubleSpinBox*>("cameraTriggerDelay");
    auto* timeout = manager->findChild<QDoubleSpinBox*>("cameraSoftwareTimeout");
    auto* batch = manager->findChild<QSpinBox*>("cameraBatchSize");
    auto* wait = manager->findChild<QSpinBox*>("cameraBatchWait");
    auto* buffer = manager->findChild<QSpinBox*>("cameraBufferCapacity");
    auto* confirm = manager->findChild<QPushButton*>("cameraManagementConfirm");
    QVERIFY(tabs && acquire && toggle && source && delay && timeout && batch && wait && buffer && confirm);
    QTRY_VERIFY(acquire->isEnabled());
    auto* preview = manager->findChild<QPushButton*>("cameraLivePreview");
    QVERIFY(preview && !preview->isEnabled());
    tabs->setCurrentIndex(1);
    if (acquire->isChecked()) acquire->click();
    QTRY_VERIFY(toggle->isEnabled());
    if (toggle->isChecked()) toggle->click();
    QTRY_VERIFY(toggle->isEnabled() && !toggle->isChecked());
    QVERIFY(!source->isEnabled() && !delay->isEnabled() && !batch->isVisible() && !wait->isVisible());
    toggle->click();
    QTRY_VERIFY(source->isEnabled());
    choose_value(*source, "Software");
    QTRY_VERIFY(timeout->isEnabled() && source->isEnabled());
    QVERIFY(!batch->isVisible() && !wait->isVisible());
    timeout->setValue(1.253);
    choose_value(*source, "Line1");
    QTRY_VERIFY(batch->isVisible() && wait->isVisible() && delay->isEnabled() && !timeout->isEnabled());
    delay->setValue(25.);
    QTRY_VERIFY(delay->isEnabled() && delay->value() == 25.);
    batch->setValue(5);
    wait->setValue(325);
    buffer->setValue(4);
    confirm->click();
    QVERIFY(manager && manager->isVisible());
    buffer->setValue(8);
    acquire->click();
    QTRY_VERIFY(acquire->isEnabled() && acquire->isChecked() && !toggle->isEnabled());
    QCOMPARE(delay->value(), 25.);
    QVERIFY(!source->isEnabled() && !delay->isEnabled());
    acquire->click();
    QTRY_VERIFY(toggle->isEnabled() && !acquire->isChecked());
    if (const auto path = qEnvironmentVariable("VISIONPRO_TRIGGER_SCREENSHOT"); !path.isEmpty())
        QVERIFY(manager->grab().save(path));
    QTRY_VERIFY(confirm->isEnabled());
    confirm->click();
    QTRY_VERIFY(!manager);
    const auto& definition = window.draft().resources.front();
    const auto acquisition = take(camera_acquisition_settings(definition));
    const auto base = take(camera_base_settings(definition));
    QVERIFY(acquisition && acquisition->mode == CameraMode::Hardware && acquisition->timeout.count() == 1253);
    QVERIFY(base && base->trigger_line == "Line1" && base->setup.trigger_delay_us == 25.);
    QCOMPARE(base->setup.batch_size, 5);
    QCOMPARE(base->setup.batch_wait.count(), 325);
    QCOMPARE(base->setup.profile.buffer_capacity, 8u);
}
catch (const std::exception& error) { QFAIL(error.what()); }

namespace {
// Soft timeout is edited in seconds on the common page. The hardware
// source is chosen on the trigger page after acquisition has stopped.
void set_saved_trigger(QDialog& manager, double seconds, bool hardware)
{
    auto* tabs = manager.findChild<QTabWidget*>("cameraManagementTabs");
    auto* acquire = manager.findChild<QCheckBox*>("cameraStartAcquisition");
    auto* toggle = manager.findChild<QCheckBox*>("cameraTriggerMode");
    auto* source = manager.findChild<QComboBox*>("cameraTriggerSource");
    auto* timeout = manager.findChild<QDoubleSpinBox*>("cameraSoftwareTimeout");
    QVERIFY(tabs && acquire && toggle && source && timeout);
    tabs->setCurrentIndex(1);
    QTRY_VERIFY(acquire->isEnabled());
    if (acquire->isChecked()) acquire->click();
    QTRY_VERIFY(toggle->isEnabled() && !acquire->isChecked());
    if (!toggle->isChecked()) toggle->click();
    QTRY_VERIFY2(source->isEnabled(), qPrintable(QStringLiteral("mode=%1 enabled=%2 acquiring=%3 sources=%4 %5 %6")
        .arg(toggle->isChecked()).arg(toggle->isEnabled()).arg(acquire->isChecked()).arg(source->count())
        .arg(manager.findChild<QLabel*>("cameraConnectionError")->text(), manager.findChild<QLabel*>("cameraManagementError")->toolTip())));
    choose_value(*source, "Line1");
    QTRY_VERIFY(source->isEnabled() && source->currentData() == "Line1" && !timeout->isEnabled());
    choose_value(*source, "Software");
    QTRY_VERIFY(source->isEnabled() && timeout->isEnabled());
    tabs->setCurrentIndex(0);
    timeout->setValue(seconds);
    if (hardware) {
        tabs->setCurrentIndex(1);
        choose_value(*source, "Line1");
        QTRY_VERIFY(source->isEnabled() && source->currentData() == "Line1" && !timeout->isEnabled());
    }
}
} // namespace

void DeviceRuntimeTests::configures_and_acquires_saved_camera()
{
    try {
        QTemporaryDir scratch;
        QVERIFY(scratch.isValid());
        const auto sample = fs::path(VISIONPRO_CAMERA_DIRECTORY);
        const auto saved = fs::path(scratch.path().toStdU16String()) / "camera acquisition";
        // The saved sample contains a live hardware receiver. Keep it waiting
        // for a real test pulse until we switch this shared device to software.
        const auto sim = simulated_camera();
        sim->set_periodic_hardware_pulses(false);
        const auto restore = qScopeGuard([&] { sim->set_periodic_hardware_pulses(true); });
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
        const auto hardware = take(camera_acquisition_settings(window.draft().resources.front()));
        QVERIFY(hardware && hardware->mode == CameraMode::Hardware);
        QVERIFY(!window.findChild<QWidget*>("sourceSharedAcquisition"));
        for (const auto name : {"source_control_exposure","source_control_gain"}) {
            auto* control = window.findChild<QCheckBox*>(name);
            QVERIFY(control && !control->isEnabled() && !control->isChecked());
        }
        auto* manage = window.findChild<QToolButton*>("openSourceCameraManager");
        QVERIFY(manage);
        manage->click();
        auto* manager = window.findChild<QDialog*>("cameraManagementDialog");
        QVERIFY(manager && manager->isVisible());
        auto* camera_tree = manager->findChild<QListWidget*>("cameraDeviceList");
        const auto linked_camera = QString::fromStdString(flow.nodes.front().resources.front().resource.id.to_string());
        QVERIFY(camera_tree && camera_tree->currentItem() && camera_tree->currentItem()->data(Qt::UserRole) == linked_camera);
        action(window, "globalCameraManagement").trigger();
        QVERIFY(window.findChild<QDialog*>("cameraManagementDialog") == manager && camera_tree->currentItem()->data(Qt::UserRole) == linked_camera);
        const auto resource = flow.nodes.front().resources.front().resource.id;
        QPointer<QDialog> closing = manager;
        auto* acquire = manager->findChild<QCheckBox*>("cameraStartAcquisition");
        auto* exposure = manager->findChild<QDoubleSpinBox*>("cameraBaseExposure");
        auto* reconnect = manager->findChild<QCheckBox*>("cameraAutoReconnect");
        auto* limit = manager->findChild<QDoubleSpinBox*>("cameraReconnectTimeout");
        auto* confirm = manager->findChild<QPushButton*>("cameraManagementConfirm");
        QVERIFY(acquire && exposure && reconnect && limit && confirm);
        QTRY_VERIFY(acquire->isEnabled() && acquire->isChecked());
        acquire->click();
        QTRY_VERIFY(exposure->isEnabled() && !acquire->isChecked());
        QTimer::singleShot(0, manager, [manager] {
            auto* menu = qobject_cast<QMenu*>(QApplication::activePopupWidget());
            if (!menu) return;
            menu->setActiveAction(menu->actions().first());
            QTimer::singleShot(0, manager, [] {
                auto* prompt = qobject_cast<QDialog*>(QApplication::activeModalWidget());
                if (!prompt) return;
                auto* name = prompt->findChild<QLineEdit*>("cameraDeviceName");
                if (!name || !ok_button(*prompt)) { prompt->reject(); return; }
                name->setText(QStringLiteral("桌面采集相机"));
                ok_button(*prompt)->click();
            });
            QTest::keyClick(menu, Qt::Key_Return);
        });
        emit camera_tree->customContextMenuRequested(camera_tree->visualItemRect(camera_tree->currentItem()).center());
        QVERIFY(camera_tree->currentItem()->text().contains(QStringLiteral("桌面采集相机")));
        QTRY_VERIFY(reconnect->isEnabled());
        if (!reconnect->isChecked()) reconnect->click();
        QTRY_VERIFY(limit->isEnabled());
        limit->setValue(2.5);
        set_saved_trigger(*manager, 1.2, false);
        QVERIFY(!QTest::currentTestFailed());
        QTRY_VERIFY(exposure->isEnabled() && exposure->isVisible());
        const auto before = sim->connection_counts();
        enter_number(*exposure, "1250");
        QTRY_COMPARE_WITH_TIMEOUT(sim->connection_counts().writes, before.writes + 1, 3000);
        QTRY_VERIFY(exposure->isEnabled() && exposure->value() == 1250.);
        enter_number(*exposure, "1000");
        QTRY_COMPARE_WITH_TIMEOUT(sim->connection_counts().writes, before.writes + 2, 3000);
        QTRY_VERIFY(exposure->isEnabled() && exposure->value() == 1000.);
        QTRY_VERIFY(confirm->isEnabled());
        confirm->click();
        QTRY_VERIFY(!closing);
        QCOMPARE(find_node(*find_workflow(window.draft(), flow.id), node_id)->resources.front().resource.id, resource);
        QTRY_VERIFY(!window.findChild<QWidget*>("source_timeout_ms"));
        QVERIFY(!window.findChild<QComboBox*>("source_mode"));
        const auto software = take(camera_acquisition_settings(window.draft().resources.front()));
        QVERIFY(software && software->mode == CameraMode::Software && software->timeout.count() == 1200);
        QVERIFY(!window.findChild<QWidget*>("sourceSharedAcquisition"));
        window.transfer_document(saved, SolutionTransfer::SaveAs);
        wait_for_file(window);
        window.open_document(saved);
        wait_for_file(window);
        const auto& resources = window.draft().resources;
        const auto selected = std::ranges::find(resources, resource, &ResourceDefinition::id);
        QVERIFY(selected != resources.end());
        const auto camera_definition = *selected;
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
        QVERIFY(base && base->exposure.mode == CameraControlMode::Fixed && base->exposure.value == 1000. &&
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
        auto* camera = window.findChild<QDoubleSpinBox*>("resourceCameraExposure");
        QVERIFY(camera);
        QTRY_COMPARE(camera->value(), 1000.);
        QTRY_VERIFY(camera->isEnabled() && !camera->isReadOnly());
        QVERIFY(!window.findChild<QPushButton*>("resourceCameraSettings"));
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
        QTRY_VERIFY(window.findChild<QComboBox*>("selectNodeResource"));
        QVERIFY(!window.findChild<QWidget*>("source_camera_input"));
        QVERIFY(!window.findChild<QWidget*>("createSourceFlowInput"));
        // Isolated debugging may explicitly supply an existing frame through
        // the engine. It must not require a second camera lease or UI picker.
        const auto recent = window.findChild<RunController*>()->runs().back();
        const auto recorded = result_for(recent,node_id);
        const auto* slot = recorded.output(key<OutputId>("image"));
        QVERIFY(slot && std::holds_alternative<DataValue>(slot->content));
        const auto counts_before = sim->connection_counts();
        auto receiver = document.solution();
        take(derive_camera_triggers(receiver,registry));
        auto debug_session = take(WorkflowSession::create(registry));
        const auto capture = take(debug_session->activate(receiver));
        const auto request = take(RunRequest::create(capture,NodeTarget{flow.id,node_id},
            {{key<InputId>("image"),std::get<DataValue>(slot->content)}},
            {TriggerKind::Debug,key<SchemaId>("test.delivered")},{},DebugStatePolicy::IsolatedSession));
        auto submitted = debug_session->submit(request);
        QVERIFY(std::holds_alternative<RunHandle>(submitted));
        const auto& debug = std::get<RunHandle>(submitted);
        const auto done = take(debug.wait(RunWaitTarget::Quiescence,TriggerControl::Clock::now()+std::chrono::seconds(3)));
        QCOMPARE(done.outcome,RunWaitOutcome::Satisfied);
        check_camera_frame(take(app::summarize_run(debug,done.progress,{})),node_id,resource,1);
        take(debug_session->close());
        QCOMPARE(sim->connection_counts().opens,counts_before.opens);
        QCOMPARE(sim->connection_counts().software_triggers,counts_before.software_triggers);
        action(window,"globalCameraManagement").trigger();
        auto* device_dialog=window.findChild<QDialog*>("cameraManagementDialog");
        QVERIFY(device_dialog);
        auto* camera_list=device_dialog->findChild<QListWidget*>("cameraDeviceList");
        QVERIFY(camera_list && camera_list->currentItem()->text().contains(QStringLiteral("桌面采集相机")));
        QVERIFY(!device_dialog->findChild<QPushButton*>("cameraTestShot"));
        auto* live = device_dialog->findChild<QPushButton*>("cameraLivePreview");
        QTRY_VERIFY(live && live->isEnabled());
        live->click();
        auto* live_image = device_dialog->findChild<QLabel*>("cameraPreviewImage");
        QTRY_VERIFY(live_image && !live_image->pixmap().isNull());
        auto* counts = device_dialog->findChild<QLabel*>("cameraPreviewCounts");
        QTRY_VERIFY(counts && counts->property("received").toULongLong() >= 2);
        QVERIFY(counts->text().contains(QStringLiteral("丢包数  —")));
        confirm = device_dialog->findChild<QPushButton*>("cameraManagementConfirm");
        QTRY_VERIFY(confirm && confirm->isEnabled());
        QPointer<QDialog> managed = device_dialog;
        confirm->click();
        QTRY_VERIFY(!managed && !simulated_camera()->acquiring() && simulated_camera()->connected());

    } catch (const std::exception& failure) { QFAIL(failure.what()); }
}

void DeviceRuntimeTests::multicast_listener_keeps_preview_read_only() try
{
    const auto registry = take(app::make_production_tool_registry());
    auto draft = tuning_solution(registry);
    CameraBaseSettings base;
    auto& locator = base.setup.profile.locator;
    locator.role = CameraAccessRole::MulticastMonitor;
    locator.multicast_ip = "239.192.1.23";
    locator.multicast_port = 1042;
    auto& definition = draft.resources.front();
    std::get<DeviceResource>(definition.location).configuration = take(camera_device_config(
        "SIM-001", 0, CameraAcquisitionSettings{CameraMode::Continuous}, CameraConnectionSettings{}, base));
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const auto folder = fs::path(temp.path().toStdU16String()) / "listener";
    take(write_new_solution(folder, draft));
    const auto document = take(load_solution(folder, registry));
    EditorWindow window(document.solution(), registry);
    auto& controller = connect_for_tuning(window);
    const auto device = simulated_camera();
    const auto before = device->connection_counts();
    QPointer<QDialog> manager = open_camera_from_toolbar(window);
    QVERIFY(manager);
    auto* live = manager->findChild<QPushButton*>("cameraLivePreview");
    QTRY_VERIFY(live && live->isEnabled());
    for (const auto* name : {"cameraBaseExposure", "cameraBaseGain", "cameraSaveUserSet",
            "cameraLoadUserSet", "cameraStartAcquisition", "cameraTriggerMode", "cameraTriggerSource"}) {
        auto* field = manager->findChild<QWidget*>(QString::fromLatin1(name));
        QVERIFY2(field && !field->isEnabled(), name);
    }
    live->click();
    auto* image = manager->findChild<QLabel*>("cameraPreviewImage");
    QTRY_VERIFY(image && !image->pixmap().isNull());
    manager->accept();
    QTRY_VERIFY(!manager);
    const auto after = device->connection_counts();
    QVERIFY(device->connected() && before.opens == after.opens && before.closes == after.closes &&
        before.writes == after.writes && before.saves == after.saves && before.loads == after.loads &&
        before.software_triggers == after.software_triggers && before.output_commands == after.output_commands);
    QCOMPARE(controller.runs().size(), 0u);
    const auto saved = take(camera_base_settings(window.draft().resources.front()));
    QVERIFY(saved && saved->setup.profile.locator == locator);
}
catch (const std::exception& failure) { QFAIL(failure.what()); }

void DeviceRuntimeTests::receives_saved_camera_after_reconnect()
{
    try {
        QTemporaryDir scratch;
        QVERIFY(scratch.isValid());
        const auto sample = fs::path(VISIONPRO_CAMERA_DIRECTORY);
        const auto saved = fs::path(scratch.path().toStdU16String()) / "trigger camera";
        const auto registry = take(app::make_production_tool_registry());
        const auto document = take(load_solution(sample, registry));
        const auto& flow = document.solution().workflows.at(1);
        const auto camera = simulated_camera();
        camera->set_periodic_hardware_pulses(false);
        const auto restore = qScopeGuard([&] { camera->set_connected(true); camera->set_periodic_hardware_pulses(true); });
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
            if (dialog.findChild<QObject*>("newTriggerCameraDevice") ||
                !source || !input || !frame || !mode || !timeout || mode->isEnabled() || timeout->isEnabled()
                || frame->currentText() != QStringLiteral("camera")
                || mode->currentData().toInt() != static_cast<int>(CameraMode::Hardware) || !input->currentText().contains(QStringLiteral("image"))) { return nullptr; }
            source->setText(QStringLiteral("desktop.camera"));
            return ok_button(dialog);
        }});
        QVERIFY(scene(window).edit_draft("Disable first lane", [](Solution& draft) -> Result<std::monostate> {
            draft.workflows.front().enabled = false;
            return std::monostate{};
        }));
        action(window, "globalCameraManagement").trigger();
        QPointer<QDialog> manager = window.findChild<QDialog*>("cameraManagementDialog");
        QVERIFY(manager && !manager->findChild<QPushButton*>("newTriggerCameraDevice"));
        set_saved_trigger(*manager, 3., true);
        QVERIFY(!QTest::currentTestFailed());
        auto* confirm = manager->findChild<QPushButton*>("cameraManagementConfirm");
        QTRY_VERIFY(confirm && confirm->isEnabled());
        confirm->click();
        QTRY_VERIFY(!manager);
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
        auto& controller = *window.findChild<RunController*>();
        window.findChild<QDockWidget*>(QStringLiteral("runDock"))->show();
        auto* status = window.findChild<QLabel*>(QStringLiteral("cameraTriggerStatus"));
        QVERIFY(status);
        auto* arm = window.findChild<QAction*>(QStringLiteral("armWorkflowTrigger"));
        QVERIFY(arm);
        QTRY_VERIFY(controller.is_camera_receiver(flow.id) && !arm->isEnabled());
        QTRY_VERIFY(status->isVisible() && status->text().contains(QStringLiteral("等待外部信号")));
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
        QVERIFY(debug_failure && !controller.can_stop_trigger(flow.id));
        const auto ready = [&] { return camera->wait_until_armed(std::chrono::steady_clock::now()+std::chrono::milliseconds(20)); };
        for (std::size_t i = 1; i <= 2; ++i) {
            QTRY_VERIFY(ready());
            camera->pulse();
            QTRY_VERIFY(controller.runs().size() == i && controller.can_start());
        }
        QTRY_VERIFY(status->text().contains(QStringLiteral("收到 2 · 已受理 2")));
        const auto previous = devices->status(*owned).camera_generation;
        camera->set_connected(false);
        QTRY_VERIFY(devices->status(*owned).phase == DevicePhase::Reconnecting);
        QCOMPARE(controller.runs().size(), 2u);
        camera->set_connected(true);
        QTRY_VERIFY(devices->status(*owned).phase == DevicePhase::Connected && ready());
        QVERIFY(devices->status(*owned).camera_generation != previous);
        QCOMPARE(controller.runs().size(), 2u);
        camera->pulse(800);
        QTRY_VERIFY(controller.runs().size() == 3u && controller.can_start());
        QCOMPARE(controller.runs().back().identity().workflow, flow.id);
        QVERIFY(controller.camera_status(flow.id).contains(QStringLiteral("相机原始帧号 800")));
        QVERIFY(!arm->isEnabled() && !controller.can_stop_trigger(flow.id));
        QVERIFY(controller.existing_device_manager() == devices && devices->status(*owned).phase == DevicePhase::Connected);
        action(window, "globalCameraManagement").trigger();
        QPointer<QDialog> settings = window.findChild<QDialog*>("cameraManagementDialog");
        QVERIFY(settings);
        auto* toggle = settings->findChild<QCheckBox*>("cameraStartAcquisition");
        QTRY_VERIFY(toggle && toggle->isEnabled() && toggle->isChecked());
        const auto generation = devices->status(*owned).camera_generation;
        toggle->click();
        QTRY_VERIFY(!devices->status(*owned).acquisition_enabled && !ready());
        QCOMPARE(devices->status(*owned).phase, DevicePhase::Connected);
        QVERIFY(saved_flow->enabled);
        QTRY_VERIFY(toggle->isEnabled() && !toggle->isChecked());
        toggle->click();
        QTRY_VERIFY(devices->status(*owned).acquisition_enabled && ready());
        QCOMPARE(devices->status(*owned).camera_generation, generation);
        QCOMPARE(controller.runs().size(), 3u);
        settings->reject();
        QTRY_VERIFY(!settings);
        camera->pulse(801);
        QTRY_VERIFY(controller.runs().size() == 4u && controller.can_start());
        QVERIFY(controller.camera_status(flow.id).contains(QStringLiteral("相机原始帧号 801")));
        const auto& first_input = controller.runs().front().request().inputs();
        const auto frame_input = std::ranges::find_if(first_input, [](const auto& value) { return value.id.text() == "frame"; });
        QVERIFY(frame_input != first_input.end() && frame_input->value.as_int64());
        const auto first = *frame_input->value.as_int64();
        // A separate CLI process starts its own device sequence at 1. Compare
        // both consecutive deliveries against their respective device numbers.
        const auto cli = run_cli(saved, flow.id, {QStringLiteral("--camera-frames"), QStringLiteral("2")}, QStringLiteral("trigger"));
        QVERIFY(cli.at("camera").at("received") == 2 && cli.at("camera").at("accepted") == 2
            && cli.at("camera").at("rejected") == 0 && cli.at("camera").at("missing") == 0 && cli.at("camera").at("duplicates") == 0);
        for (std::size_t i = 0; i != 2; ++i) {
            const auto number = first + static_cast<std::int64_t>(i);
            const auto& run = controller.runs().at(i);
            QVERIFY(run.request().trigger().source.text() == "desktop.camera" && run.request().correlation()
                && run.request().correlation()->domain().text() == "camera.route"
                && run.request().correlation()->key().ends_with("/" + std::to_string(number)));
            const auto& event = cli.at("events").at(i);
            QVERIFY(event.at("frame") == std::to_string(i + 1) && event.at("source") == "desktop.camera");
            check_camera_frame(take(app::summarize_run(run, take(run.inspect()), {})), flow.entries.front(), device, number);
            check_camera_frame(event.at("result"), flow.entries.front(), device, static_cast<std::int64_t>(i + 1));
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
void DeviceRuntimeTests::binds_camera_trigger_and_frame_as_one_edit() try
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
    QVERIFY(!inspector.findChild<QWidget*>("source_camera_input"));
    QVERIFY(!inspector.findChild<QWidget*>("configureSourceCameraTrigger"));
    const auto baseline = canvas.undoStack().count();
    devices->setCurrentIndex(0);
    emit devices->activated(0);
    QTRY_VERIFY(window.draft().workflows.front().nodes.front().resources.empty());
    QCOMPARE(canvas.undoStack().count(),baseline+1);
    canvas.undoStack().undo();
    QCOMPARE(window.draft().workflows.front().nodes.front().resources.front().resource.id,saved.solution().resources.front().id);
    canvas.undoStack().redo();
    QVERIFY(window.draft().workflows.front().nodes.front().resources.empty());
    canvas.undoStack().undo();
    auto projected = window.draft();
    take(derive_camera_triggers(projected,catalog));
    const auto& flow = projected.workflows.front();
    QVERIFY(flow.trigger && flow.trigger->camera && flow.trigger->camera->device == saved.solution().resources.front().id);
    QCOMPARE(flow.interface.inputs.size(), 2u);
    QCOMPARE(flow.interface.version, original.interface.version + 1);
    const auto input = key<InputId>("image");
    const auto bound = std::ranges::find(flow.nodes.front().bindings,BindingTarget{input},&Binding::target);
    QVERIFY(bound != flow.nodes.front().bindings.end() && bound->sources.size() == 1);
    const auto* scoped = std::get_if<ScopedInputReference>(&bound->sources.front());
    QVERIFY(scoped && scoped->workflow == flow.id && scoped->input == flow.trigger->camera->image_input);
    const auto& source = flow.nodes.front();
    const auto mode = std::ranges::find(source.bindings, BindingTarget{key<ParameterId>("camera_input")}, &Binding::target);
    QVERIFY(mode != source.bindings.end() && std::get<ConfigValue>(mode->sources.front()).as_enum()->text() == "Delivered");
    {
        auto routed = projected;
        const auto device = flow.trigger->camera->device;
        const std::vector<CameraTriggerRoute> expected{{device, {flow.id, routed.workflows.at(1).id}}};
        QVERIFY(routed.camera_trigger_routes == expected);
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
    QCOMPARE(canvas.undoStack().index(), baseline);
    QVERIFY(!window.draft().workflows.front().trigger && window.draft().workflows.front().interface.inputs.empty());
    QVERIFY(!inspector.findChild<QLabel*>("sourceCameraTriggerSummary"));

    // A flow may change its camera independently after the node starts using delivered frames.
    auto delivered = projected;
    delivered.camera_trigger_routes.clear();
    auto& delivered_flow = delivered.workflows.front();
    auto replacement = delivered.resources.front();
    replacement.id = take(IdFactory::generate<ResourceId>());
    replacement.camera_id = take(allocate_camera_id(delivered));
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
    for (const auto name : {"source_control_exposure","source_control_gain"}) {
        auto* control = linked_panel.findChild<QCheckBox*>(name);
        QVERIFY(control && !control->isEnabled() && !control->isChecked());
    }
    QVERIFY(!linked_panel.findChild<QComboBox*>("selectNodeResource"));
    QVERIFY(!linked_panel.findChild<QWidget*>("configureSourceCameraTrigger"));
    QCOMPARE(linked_window.draft().workflows.front().trigger->camera->device,replacement.id);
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
    QVERIFY(!input_panel.findChild<QWidget*>("source_camera_input"));
    const auto& preserved = input_window.draft().workflows.front().nodes.front();
    const auto prior = std::ranges::find(preserved.bindings,BindingTarget{input},&Binding::target);
    QVERIFY(prior != preserved.bindings.end() && std::get<ScopedInputReference>(prior->sources.front()).input == other_input);
    QCOMPARE(preserved.resources.front().resource.id,saved.solution().resources.front().id);

    auto automatic = saved.solution();
    auto& other = automatic.workflows.front();
    const auto count = key<InputId>("tick");
    other.interface.inputs.push_back({count, "Clock", DataType::integer()});
    other.trigger = WorkflowTrigger{TriggerMode::Continuous, key<SchemaId>("other.clock"), count, 100};
    EditorWindow protected_window(std::move(automatic), catalog);
    protected_window.show();
    QVERIFY(scene(protected_window).reveal_node(id));
    auto& protected_panel = properties(protected_window);
    QVERIFY(!protected_panel.findChild<QWidget*>("configureSourceCameraTrigger"));
    QVERIFY(protected_window.draft().workflows.front().trigger->source == key<SchemaId>("other.clock"));
    QVERIFY(!protected_panel.findChild<QWidget*>("openSourceWorkflowTrigger"));
    auto conflicting = protected_window.draft();
    const auto checked = derive_camera_triggers(conflicting,catalog);
    QVERIFY(std::holds_alternative<Diagnostic>(checked) && std::get<Diagnostic>(checked).location.node == id);
} catch (const std::exception& failure) { QFAIL(failure.what()); }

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
