#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "../infrastructure/communication_loopback.hpp"
#ifdef interface
#undef interface
#endif

#include "editor_window.hpp"
#include "empty_solution.hpp"
#include "formatting.hpp"
#include "production_tool_catalog.hpp"
#include "run_controller.hpp"
#include "switch_settings.hpp"
#include <visionpro/infrastructure/solution_devices.hpp>

#include <QAction>
#include <QApplication>
#include <QCheckBox>
#include <QDialog>
#include <QElapsedTimer>
#include <QLabel>
#include <QLineEdit>
#include <QPointer>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QSettings>
#include <QTableWidget>
#include <QTemporaryDir>
#include <QThread>
#include <QThreadPool>
#include <QToolButton>

#include <array>
#include <iostream>

namespace {
using namespace visionpro;
using namespace visionpro::ui;
using namespace visionpro::test::loopback;
using namespace visionpro::workflow;
namespace fs = std::filesystem;

void until(auto predicate, const char* reason, int timeout_ms = 8000)
{
    QElapsedTimer timer;
    timer.start();
    while (!predicate()) {
        check(timer.elapsed() < timeout_ms, reason);
        QApplication::processEvents();
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        QThread::msleep(5);
    }
}

template<class T> T* child(QObject* parent, const char* name)
{
    auto* value = parent->findChild<T*>(QString::fromLatin1(name));
    check(value != nullptr, name);
    return value;
}

Solution create_target(std::string name, const Listener& server, const fs::path& directory)
{
    namespace fmt = visionpro::tools::formatting;
    auto solution = take(make_empty_solution(std::move(name)));
    solution.format_version = solution_graph_manifest_version;
    auto& flow = solution.workflows.front();
    solution.graph = SolutionGraph{{flow.id}, {}, {}};
    Node node{take(IdFactory::generate<NodeId>()), "value",
        ToolConfiguration{take(SchemaIdFactory::parse<ToolTypeId>(fmt::tool_id)), 1}};
    fmt::Rule literal{take(SchemaIdFactory::parse<InputId>("field"))};
    literal.constant = take(ConfigValue::string("ok"));
    const std::array groups{fmt::Group{take(SchemaIdFactory::parse<SchemaId>("message")), "Message", {literal}}};
    node.bindings.push_back({take(SchemaIdFactory::parse<ParameterId>("groups")), {take(fmt::encode_groups(groups))}});
    flow.entries = {node.id};
    flow.nodes = {node};
    auto resource = server.resource("visionpro.tcp");
    std::get<DeviceResource>(resource.location).configuration = take(communication_config(
        "127.0.0.1", ntohs(server.address.sin_port), 255, CommunicationSettings{}, {}, std::vector<std::uint8_t>{13,10}));
    solution.resources.push_back(resource);
    fs::create_directories(directory);
    take(write_new_solution(directory, solution));
    return solution;
}

void deliver(const Socket& peer, const std::string& text)
{
    const auto bytes = text + "\r\n";
    check(send(peer.value, bytes.data(), static_cast<int>(bytes.size()), 0) == int(bytes.size()), "Could not send station command.");
}

void desktop_switch(bool test_timeout)
{
    std::optional<Listener> listener{std::in_place};
    auto& server = *listener;
    QTemporaryDir temp;
    check(temp.isValid(), "Could not create temporary station.");
    const auto directory = fs::path(temp.path().toStdU16String());
    const auto a = create_target("line A", server, directory / "a");
    const auto b = create_target("line B", server, directory / "b");
    {
        // A document validated by the loader may still fail session activation.
        auto document = take(load_solution(directory / "a", take(app::make_production_tool_registry())));
        RunController unavailable(take(ToolRegistry::create({})));
        unavailable.document_installed(document, 0, true);
        until([&] { return unavailable.can_retry_station(); }, "Failed installation never drained.");
        check(!unavailable.can_start() && !unavailable.has_session_work() && !server.has_client() &&
            unavailable.station_fault().contains(QStringLiteral("目标设备安装失败")),
            "A failed installation left a reusable session or a device connection.");
        unavailable.retry_station(document, 0);
        until([&] { return unavailable.can_retry_station(); }, "Retry skipped the failed installation.");
        check(!unavailable.has_session_work() && !server.has_client(), "Retry retained a failed session.");
    }
    QSettings settings(temp.filePath("station.ini"), QSettings::IniFormat);
    EditorWindow window(take(make_empty_solution("blank")), take(app::make_production_tool_registry()), nullptr, &settings);
    window.show();
    window.open_document(directory / "a");
    auto* controller = child<RunController>(&window, "runController");
    until([&] { return !window.file_busy() && window.draft().id == a.id && controller->can_start() && server.has_client(); },
        "The initial station was not installed.");
    auto first = server.accept_client();
    child<QAction>(&window, "switchSettings")->trigger();
    QPointer<QDialog> dialog(child<QDialog>(&window, "solutionSwitchSettingsDialog"));
    auto* table = child<QTableWidget>(dialog, "machineSwitchTable");
    check(dialog->isWindow() && table->columnCount() == 5 && table->rowCount() == 1, "Expected an independent five-column settings dialog.");
    child<QToolButton>(dialog, "machineSwitchAdd")->click();
    child<QToolButton>(dialog, "machineSwitchAdd")->click();
    child<QToolButton>(table->cellWidget(1, 4), "machineSwitchRemove")->click();
    check(table->rowCount() == 2 && table->item(1, 0)->text() == "2", "Delete must renumber without losing the other rows.");
    auto* ok = child<QPushButton>(dialog, "machineSwitchOk");
    auto* warning = child<QLabel>(dialog, "machineSwitchFeedback");
    auto* scope = child<QPlainTextEdit>(dialog, "machineSwitchScope");
    auto* secondPath = child<QLineEdit>(table->cellWidget(1, 1), "machineSwitchPath");
    secondPath->setText("invalid");
    ok->click();
    check(warning->text().startsWith(QStringLiteral("第 2 行")) && table->currentRow() == 1 &&
        dialog->focusWidget() == secondPath, "An empty row shifted the invalid rule's focus.");
    check(scope->toPlainText().contains("local peer") && scope->toPlainText().contains("TCP") &&
        scope->toPlainText().contains("0D 0A"), "Validation hid the listener identity or framing.");
    for (int i = 0; i < 2; ++i) {
        auto* toggle = child<QCheckBox>(table->cellWidget(i, 4), "machineSwitchEnabled");
        check(!toggle->isChecked(), "A new command was active by default.");
        toggle->click();
        child<QLineEdit>(table->cellWidget(i, 1), "machineSwitchPath")->setText(temp.filePath(i ? "b/solution.json" : "a/solution.json"));
        static_cast<QLineEdit*>(table->cellWidget(i, 3))->setText("A");
    }
    ok->click();
    check(warning->text().contains(QStringLiteral("重复")), "Duplicate command accepted.");
    auto* command = static_cast<QLineEdit*>(table->cellWidget(1, 3));
    command->setText("B!");
    ok->click();
    check(warning->text().contains(QStringLiteral("汉字")), "Symbols accepted.");
    command->setText(QStringLiteral("乙2"));
    ok->click();
    until([&] { return !dialog || ok->isEnabled(); }, "Preflight did not return.");
    if (dialog) { throw std::runtime_error(warning->text().toStdString()); }
    check(!controller->communication_events_running() && !controller->solution_report(),
        "Validating the table started the listener or a solution.");
    SwitchTable saved;
    QSettings reopened(temp.filePath("station.ini"), QSettings::IniFormat);
    check(read_switch_table(&reopened, saved).isEmpty() && saved.rows.size() == 2 && !saved.endpoints.isEmpty(),
        "The same host could not reopen its rules.");
    QSettings isolated(temp.filePath("another.ini"), QSettings::IniFormat);
    SwitchTable empty;
    check(read_switch_table(&isolated, empty).isEmpty() && empty.rows.empty(), "Switch rules leaked into another host.");

    child<QAction>(&window, "runtimeMode")->trigger();
    until([&] { return controller->communication_events_running(); }, "A did not arm its station listener.");
    fs::rename(directory / "b" / "solution.json", directory / "b" / "parked.json");
    deliver(first, "乙2");
    until([&] { return child<QPlainTextEdit>(&window, "workspaceEventHistory")->toPlainText().contains(
        QStringLiteral("目标方案预检失败")); }, "A missing target was not diagnosed.");
    check(window.draft().id == a.id && controller->communication_events_running() &&
        !controller->solution_report() && !server.has_client(), "A failed preflight replaced the original station.");
    fs::rename(directory / "b" / "parked.json", directory / "b" / "solution.json");
    // Stop after the editor accepted a command but before its worker can return.
    const auto cancel = QObject::connect(controller, &RunController::communication_switch_requested,
        controller, [controller] { controller->cancel_solution(); }, Qt::SingleShotConnection);
    deliver(first, "乙2");
    until([&] { return child<QPlainTextEdit>(&window, "workspaceEventHistory")->toPlainText().contains(
        QStringLiteral("原切换命令已失效")); }, "A stop during preflight did not invalidate the command.");
    check(!cancel && window.draft().id == a.id && !controller->solution_report() && !server.has_client(),
        "A cancelled preflight installed a new solution.");
    const auto completed = [&](const Solution& s) {
        const auto& report = controller->solution_report();
        return window.draft().id == s.id && controller->communication_events_running() && report &&
            report->status == ExecutionStatus::Succeeded && report->runs.size() == 1 &&
            report->runs.front().identity().workflow == s.workflows.front().id;
    };
    deliver(first, "乙2");
    until([&] { return completed(b) && server.has_client(); }, "A -> B did not rebind and run the selected graph.");
    auto second = server.accept_client();
    deliver(second, "A");
    until([&] { return completed(a) && server.has_client(); }, "B -> A required legacy solution events.");
    auto third = server.accept_client();
    child<QDialog>(&window, "runtimeWindow")->reject();
    until([&] { return controller->can_start() && controller->can_start_communication_events(); },
        "Leaving runtime mode left a station reader active.");
    child<QAction>(&window, "runSolutionContinuous")->trigger();
    until([&] { return controller->solution_continuous() && controller->solution_report() &&
        controller->solution_report()->sequence > 1; }, "The original continuous task did not start.");
    child<QAction>(&window, "runtimeMode")->trigger();
    until([&] { return controller->communication_events_running(); }, "Continuous operation prevented the listener from arming.");
    check(controller->solution_continuous() && !server.has_client(), "Entering runtime restarted the active session.");
    deliver(third, "乙2");
    until([&] { return completed(b) && controller->solution_continuous() && controller->solution_report()->sequence > 1 &&
        server.has_client(); }, "The new station did not continue running.");
    auto fourth = server.accept_client();
    controller->stop_continuous_solution();
    until([&] { return controller->can_start(); }, "The new series did not quiesce.");
    const auto stopped = controller->solution_report()->sequence;
    deliver(fourth, "乙2");
    until([&] { return completed(b) && controller->solution_report()->sequence > stopped; },
        "A command for the idle current station did not run.");
    const bool restarted = controller->solution_continuous();
    if (restarted) { controller->stop_continuous_solution(); }
    until([&] { return controller->can_start(); }, "Single run did not drain.");
    const bool ran_once = controller->solution_report()->sequence == stopped + 1;
    check(!server.has_client(), "A command for the same document replaced the active connection.");
    // Claim the target's single reader between installation and station attachment.
    std::shared_ptr<CommunicationEventStream> reader;
    int installs{};
    const auto occupy = QObject::connect(controller, &RunController::snapshot_published, &window,
        [&](const SnapshotIdentity& snapshot) {
            if (controller->station_phase() != StationPhase::Listening || window.draft().id != a.id) { return; }
            ++installs;
            auto stream = controller->existing_device_manager()->arm_events(a.resources.front(), snapshot);
            if (auto* value = std::get_if<std::shared_ptr<CommunicationEventStream>>(&stream)) { reader = *value; }
        });
    deliver(fourth, "A");
    until([&] { return controller->can_retry_station() && server.has_client(); },
        "A reader conflict did not leave a retryable station.");
    auto fifth = server.accept_client();
    auto* live = child<QDialog>(&window, "runtimeWindow");
    auto* retry = child<QPushButton>(live, "runtimeRetryStation");
    check(reader && installs == 1 && retry->isVisible() && retry->isEnabled() &&
        child<QLabel>(live, "runtimeActivity")->text().contains(QStringLiteral("启动目标监听失败")) &&
        !controller->can_start() && !controller->can_submit(a.workflows.front()) &&
        !controller->can_start_communication_events() && !controller->solution_report(),
        "A failed handoff allowed execution or did not expose its failure.");
    reader.reset();
    take(controller->existing_device_manager()->disconnect(a.resources.front()));
    retry->click();
    until([&] { return controller->can_start() && controller->communication_events_running() && server.has_client(); },
        "Retry did not reconnect the disabled endpoint and resume listening.");
    auto sixth = server.accept_client();
    check(installs == 1 && !retry->isVisible() && !controller->solution_report() &&
        !controller->solution_continuous(), "Retry installed the document twice or replayed an old command.");
    QObject::disconnect(occupy);
    deliver(sixth, "A");
    until([&] { return completed(a) && controller->can_start(); }, "Retry did not accept a new command.");
    check(controller->solution_report()->sequence == 1 && !controller->solution_continuous(),
        "Recovery launched an extra round.");
    if (test_timeout) {
        // Keep the accepted connection alive but deny all future connections.
        listener.reset();
        QElapsedTimer elapsed;
        elapsed.start();
        deliver(sixth, "乙2");
        until([&] { return window.draft().id == b.id && controller->station_phase() == StationPhase::Waiting; },
            "The disconnected target did not enter the readiness wait.");
        until([&] { return controller->can_retry_station(); }, "The disconnected target never timed out.", 38000);
        check(elapsed.elapsed() >= 30000 && controller->station_fault().contains(QStringLiteral("30 秒")) &&
            !controller->can_start() && !controller->solution_report() && !controller->communication_events_running(),
            "Timeout did not disarm and inhibit execution.");
    }
    child<QDialog>(&window, "runtimeWindow")->reject();
    window.close();
    until([&] { return !window.isVisible() && !controller->has_session_work(); }, "Closing the station did not drain the session.");
    check(!restarted && ran_once, "An idle station restarted an already stopped continuous task.");
}
} // namespace

int main(int argc, char** argv)
{
    try {
        WSADATA data{};
        check(WSAStartup(MAKEWORD(2,2), &data) == 0, "Winsock unavailable.");
        struct Cleanup { ~Cleanup() { WSACleanup(); } } cleanup;
        QApplication app(argc, argv);
        desktop_switch(app.arguments().contains(QStringLiteral("--timeout")));
        QThreadPool::globalInstance()->waitForDone();
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
