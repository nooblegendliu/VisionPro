#include "control_scene.hpp"
#include <visionpro/infrastructure/camera_trigger_route.hpp>
#include "editor_window.hpp"
#include "endpoint_editor.hpp"
#include "run_controller.hpp"
#include "device_reference_editor.hpp"
#include "run_panel.hpp"
#include "runtime_layout.hpp"
#include "module_history_panel.hpp"
#include "image_source.hpp"
#include "production_tool_catalog.hpp"
#include "empty_solution.hpp"
#include "formatting.hpp"

#include <visionpro/core/id_factory.hpp>
#include <visionpro/core/schema_id_factory.hpp>
#include <visionpro/infrastructure/camera.hpp>
#include <visionpro/infrastructure/file_resources.hpp>
#include <visionpro/workflow/workflow_session.hpp>
#include <visionpro/infrastructure/communication.hpp>
#include <visionpro/infrastructure/plc_address.hpp>

#include <QAction>
#include <QDockWidget>
#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QClipboard>
#include <QContextMenuEvent>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDir>
#include <QFile>
#include <QGraphicsView>
#include <QHeaderView>
#include <QHeaderView>
#include <QInputDialog>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMenu>
#include <QMessageBox>
#include <QMimeData>
#include <QPixmap>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QProcess>
#include <QPointer>
#include <QScopeGuard>
#include <QScrollArea>
#include <QSpinBox>
#include <QStatusBar>
#include <QTabBar>
#include <QTabWidget>
#include <QTableWidget>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>
#include <QToolBar>
#include <QToolButton>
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

bool communication_screenshot(QWidget& widget, const QString& file)
{
    const auto path = qEnvironmentVariable("VISIONPRO_COMM_SCREENSHOTS");
    if (path.isEmpty()) { return true; }
    QDir folder(path);
    QApplication::processEvents();
    return folder.mkpath(".") && widget.grab().save(folder.filePath(file));
}

// Grab the containing dialog so transparent labels and tab backgrounds are
// measured as painted. A widget's own palette cannot reveal a QSS override.
bool readable_control(QWidget* control, QRect region = {}, bool dark_bar = false)
{
    if (!control || !control->isVisible()) return false;
    if (region.isNull()) region = control->rect();
    region.adjust(3, 3, -3, -3);
    if (region.isEmpty()) return false;
    auto* window = control->window();
    region.moveTopLeft(control->mapTo(window, region.topLeft()));
    const auto image = window->grab(region).toImage().convertToFormat(QImage::Format_RGB32);
    int background = 0, ink = 0;
    for (int y = 0; y < image.height(); ++y) {
        const auto* pixels = reinterpret_cast<const QRgb*>(image.constScanLine(y));
        for (int x = 0; x < image.width(); ++x) {
            const auto brightness = qGray(pixels[x]);
            background += dark_bar ? brightness < 80 : brightness > 204;
            ink += dark_bar ? brightness > 196 : brightness < 136;
        }
    }
    return background > image.width() * image.height() / 2 && ink >= 8;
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


Solution editor_fixture()
{
    auto draft = take(make_empty_solution("设备管理"));
    auto& flow = draft.workflows.front();
    flow.interface.inputs.push_back({key<InputId>("delta"), "Delta", DataType::integer(), false, ConfigValue::integer(2)});
    const auto first = id<NodeId>();
    namespace fmt = tools::formatting;
    flow.nodes.push_back({first, "格式化", ToolConfiguration{key<ToolTypeId>(fmt::tool_id), fmt::version},
        {{key<ParameterId>("settings"), {take(fmt::encode({{fmt::Row{{std::string("OK")}}}}))}}}});
    flow.entries = {first};
    return draft;
}

ConfigValue offline_tcp_config(std::uint16_t port)
{
    infrastructure::CommunicationEndpoint endpoint{"127.0.0.1", port, 1, infrastructure::CommunicationSettings{false, false}};
    endpoint.receive_mode = infrastructure::TcpReceiveMode::ReadChunk;
    return take(infrastructure::communication_config(endpoint));
}

class DeviceEditorTests final : public QObject {
    Q_OBJECT
private slots:
    void software_timeout_clears_current_result();
    void device_removal_requires_explicit_address_and_undo_restores_it();
    void creates_device_and_switches_communication_pages();
    void communication_row_menus();
    void edits_registers_and_controller_channels_offline();
    void configures_notifications_and_heartbeats_without_sending();
    void previews_text_fields_and_preserves_bindings_by_id();
    void edits_and_reopens_communication_event_rules_without_listening();
    void saves_explicit_receive_delimiters_and_plc_polling();
    void preserves_endpoint_connection_settings();
    void browses_resource_definitions_and_edits_an_endpoint();
    void opens_communication_management_at_the_bound_device();
    void edits_plc_addresses_and_rebinds_by_id();
    void camera_order_follows_solution_and_legacy_references();
    void previews_and_applies_only_equivalent_camera_settings();
    void saves_and_discards_managed_device_intent();
};

void DeviceEditorTests::software_timeout_clears_current_result()
{
    using namespace infrastructure;
    using namespace std::chrono_literals;
    auto draft = take(make_empty_solution("软件触发超时"));
    const auto camera = id<ResourceId>();
    const auto device = simulated_camera();
    draft.resources.push_back({camera, "采集相机", ResourceKind::Device,
        DeviceResource{key<SchemaId>("visionpro.camera.simulated"), take(camera_device_config(
            "SIM-001", 0, CameraAcquisitionSettings{CameraMode::Software, 321ms}))}, 1});
    auto& flow = draft.workflows.front();
    const auto source = tools::image_source_registration();
    const auto type = std::ranges::find(source.descriptor.parameters, key<ParameterId>("source_type"), &ParameterDescriptor::id);
    QVERIFY(type != source.descriptor.parameters.end());
    const auto pixels = key<CoordinateSystemId>("visionpro.image.pixels");
    flow.nodes.push_back({id<NodeId>(), "图像源", ToolConfiguration{source.descriptor.id, 1},
        {{type->id, {take(ConfigValue::enumeration(type->type, key<EnumMemberId>("Camera"))) }},
         {key<ParameterId>("frame_origin"), {take(ConfigValue::point2d({pixels, MeasurementUnit::Pixel, 0, 0}))}}},
        {{key<SchemaId>("camera"), {camera, ResourceKind::Device, {}}}}});
    flow.entries = {flow.nodes.front().id};
    const auto provider = take(FileResourceProvider::create(draft, {}));
    const auto session = take(WorkflowSession::create(take(app::make_production_tool_registry()), provider));
    take(session->activate(draft));
    const auto execute = [&] {
        auto request = take(RunRequest::create(*session->inspect().active, WorkflowTarget{flow.id}, {},
            {TriggerKind::Manual, key<SchemaId>("test.camera")}));
        auto attempt = session->submit(request);
        if (auto* failed = std::get_if<RunRejected>(&attempt)) throw std::runtime_error(failed->diagnostic.message);
        auto run = std::get<RunHandle>(attempt);
        take(run.wait(RunWaitTarget::Quiescence, std::chrono::steady_clock::now() + 5s));
        return run;
    };
    const runtime::Channel image{runtime::Kind::Image, {}, flow.id, flow.entries.front(), key<OutputId>("image")};
    const runtime::Channel judgement{runtime::Kind::Judgement, {}, flow.id, flow.entries.front(), {}};
    std::vector<RunHandle> runs{execute()};
    const auto previous = runtime::read_visual(image, runs.front()).image;
    QVERIFY(!previous.isNull());
    device->fail_next(1002);
    runs.push_back(execute());
    const auto& timeout = runs.back();
    QVERIFY(runtime::read_visual(image, timeout).image.isNull());
    QCOMPARE(runtime::read_visual(judgement, timeout).text, QStringLiteral("NG"));
    RunPanel panel;
    panel.update_runs(runs, 0);
    panel.inspect_call(timeout, take(timeout.inspect()).nodes.front().invocation);
    QVERIFY(panel.findChild<QLabel*>("runJudgement")->text().contains("NG"));
    QVERIFY(panel.findChild<QLabel*>("runCallFinding")->text().contains(QStringLiteral("软触发")));
    QVERIFY(!panel.findChild<QPushButton*>("showRunImage")->isEnabled());
    ModuleHistoryPanel history;
    history.set_selection(&flow, &flow.nodes.front());
    history.update_runs(runs);
    const auto* rows = history.findChild<QTreeWidget*>("moduleHistoryTable");
    QCOMPARE(rows->topLevelItemCount(), 2);
    QVERIFY(rows->topLevelItem(0)->text(2).contains(QStringLiteral("321 ms")));
    QCOMPARE(rows->topLevelItem(0)->text(4), QStringLiteral("NG"));
    const auto recovered = runtime::read_visual(image, execute()).image;
    QVERIFY(!recovered.isNull() && recovered != previous);
    QVERIFY(runtime::read_visual(image, timeout).image.isNull());
    QCOMPARE(runtime::read_visual(image, runs.front()).image, previous);
}

void DeviceEditorTests::device_removal_requires_explicit_address_and_undo_restores_it()
{
    using namespace infrastructure;
    auto draft=editor_fixture();
    auto address=id<PlcAddressId>();
    const auto make_device=[&](char suffix,unsigned reg){
        PlcAddressItem row{address,"确认",PlcFunction::WriteSingle,static_cast<std::uint16_t>(reg)};
        return ResourceDefinition{id<ResourceId>(suffix),std::string("PLC ")+suffix,ResourceKind::Device,
            DeviceResource{key<SchemaId>("visionpro.modbus.tcp"),take(communication_config("127.0.0.1",502,1,CommunicationSettings{false,false},std::vector{row}))}};
    };
    auto first=make_device('4',17),second=make_device('5',32);
    draft.resources={first,second};
    draft.communication_signals={{id<CommunicationSignalId>(),"心跳",true,first.id,HeartbeatSignal{250},PlcSignalPayload{address,1}}};
    draft.send_definitions={{id<SendDefinitionId>(),"判定",first.id,"{value:int}",address}};
    auto registry=take(app::make_production_tool_registry());
    ControlGraphModel model(draft,draft.workflows.front().id,registry);
    ControlScene scene(model);
    bool blocked=false;
    QTimer::singleShot(0,[&]{
        auto* dialog=qobject_cast<QDialog*>(QApplication::activeModalWidget());
        if(!dialog)return;
        auto* devices=dialog->findChild<QComboBox*>("remapDevice");
        auto* addresses=dialog->findChild<QComboBox*>(QString::fromStdString(address.to_string()));
        auto* buttons=dialog->findChild<QDialogButtonBox*>();
        if(!devices || !addresses || !buttons){dialog->reject();return;}
        devices->setCurrentIndex(0);
        buttons->button(QDialogButtonBox::Ok)->click();
        blocked=dialog->isVisible() && model.draft().resources.size()==2;
        if(!blocked)return;
        addresses->setCurrentIndex(1);
        buttons->button(QDialogButtonBox::Ok)->click();
        if(dialog->isVisible())dialog->reject();
    });
    edit_device_removal(nullptr,model,scene,first.id);
    QVERIFY(blocked);
    QCOMPARE(model.draft().resources.size(),std::size_t{1});
    QVERIFY(model.draft().communication_signals.front().device==second.id && model.draft().send_definitions.front().device==second.id);
    QCOMPARE(scene.undoStack().count(),1);
    scene.undoStack().undo();
    QCOMPARE(model.draft().resources.size(),std::size_t{2});
    QVERIFY(model.draft().resources[0].id==first.id && model.draft().resources[0].location==first.location &&
        model.draft().resources[1].id==second.id && model.draft().resources[1].location==second.location);
    QVERIFY(model.draft().communication_signals==draft.communication_signals &&
        model.draft().send_definitions.size()==1 && model.draft().send_definitions.front().device==first.id &&
        model.draft().send_definitions.front().id==draft.send_definitions.front().id &&
        model.draft().send_definitions.front().address==address && model.draft().send_definitions.front().pattern=="{value:int}");
}

void DeviceEditorTests::creates_device_and_switches_communication_pages()
{
    using namespace infrastructure;
    auto draft = editor_fixture();
    CommunicationEndpoint original{"127.0.0.1", 7920, 1, CommunicationSettings{true, false}};
    original.receive_mode = TcpReceiveMode::ReadChunk;
    original.transport.upload = true;
    draft.resources = {{id<ResourceId>(), "TCP客户端", ResourceKind::Device,
        DeviceResource{key<SchemaId>("visionpro.tcp"), take(communication_config(original))}}};
    EditorWindow window(draft, take(app::make_production_tool_registry()));
    window.show();
    action(window, "communicationManagement").trigger();
    auto* panel = window.findChild<QDialog*>("communicationManagementDialog");
    QVERIFY(panel && panel->isVisible());
    auto* overview = panel->findChild<QWidget*>("communicationDevicesPage");
    auto* add = panel->findChild<QToolButton*>("addCommunicationDevice");
    QVERIFY(overview && overview->isVisible() && add && add->isVisible());
    QVERIFY(overview->findChild<QToolButton*>("addCommunicationController")->isVisible());
    QVERIFY(panel->findChild<QToolButton*>("importCommunication")->isVisible());
    QVERIFY(panel->findChild<QToolButton*>("exportCommunication")->isVisible());
    QVERIFY(!overview->findChild<QLineEdit*>("endpointHost")->isEnabled());
    QVERIFY(!overview->findChild<QComboBox*>("tcpReceiveDelimiter")->isVisible());
    auto* title = panel->findChild<QWidget*>("communicationHeader");
    QVERIFY(title);
    QTRY_VERIFY(std::ranges::any_of(title->findChildren<QLabel*>(), [](QLabel* label) {
        return label->text() == "通信管理" && readable_control(label, {}, true);
    }));
    QVERIFY(readable_control(title->findChild<QToolButton*>("commClose"), {}, true));
    QVERIFY(readable_control(overview->findChild<QLineEdit*>("endpointHost")));
    QVERIFY(communication_screenshot(*panel, "devices.png"));
    bool references_loaded = false;
    QTimer::singleShot(0, panel, [&] {
        auto* guide = qobject_cast<QDialog*>(QApplication::activeModalWidget());
        if (!guide) return;
        auto* topics = guide->findChild<QComboBox*>();
        auto* image = guide->findChild<QLabel*>("communicationReferenceImage");
        references_loaded = topics && image && topics->count() && topics->currentData().toString() == "devices";
        for (int index = 0; references_loaded && index < topics->count(); ++index) {
            topics->setCurrentIndex(index);
            references_loaded = !image->pixmap().isNull();
        }
        guide->reject();
    });
    panel->findChild<QToolButton*>("commHelp")->click();
    QVERIFY(references_loaded);
    QAction unused;
    QVERIFY(submit_dialog(unused, [](QDialog& editor, QPushButton& ok) {
        auto* protocol = editor.findChild<QComboBox*>("endpointProtocol");
        auto* name = editor.findChild<QLineEdit*>("endpointName");
        auto* error = editor.findChild<QLabel*>("endpointError");
        if (!protocol || !protocol->isEnabled() || !name || !error || protocol->currentData().toString() != "visionpro.tcp"
            || name->text().isEmpty() || name->text() == QStringLiteral("TCP客户端")) { return false; }
        name->setText("TCP客户端");
        ok.click();
        if (!editor.isVisible() || !error->isVisible()) { return false; }
        name->setText("定位工位");
        protocol->setCurrentIndex(protocol->findData("visionpro.modbus.tcp"));
        auto* plc_port = editor.findChild<QSpinBox*>("endpointPort");
        auto* interval = editor.findChild<QSpinBox*>("plcPollInterval");
        if (!plc_port || plc_port->value() != 502 || !interval || interval->value() != 10
            || editor.findChild<QComboBox*>("tcpReceiveDelimiter") || editor.findChild<QTableWidget*>("plcAddressTable")) return false;
        auto* transport = editor.findChild<QComboBox*>("endpointTransport");
        if (!transport || !transport->isVisible() || transport->count() != 2) return false;
        transport->setCurrentIndex(transport->findData("visionpro.modbus.serial"));
        if (!editor.findChild<QLineEdit*>("endpointSerialPort") || !editor.findChild<QSpinBox*>("plcPollInterval")) return false;
        protocol->setCurrentIndex(protocol->findData("visionpro.serial"));
        if (!editor.findChild<QLineEdit*>("endpointSerialPort") || editor.findChild<QTableWidget*>("plcAddressTable")) { return false; }
        protocol->setCurrentIndex(protocol->findData("visionpro.udp"));
        if (!editor.findChild<QSpinBox*>("endpointLocalPort") || !editor.findChild<QSpinBox*>("endpointPort")) { return false; }
        protocol->setCurrentIndex(protocol->findData("visionpro.tcp"));
        auto* upload = editor.findChild<QCheckBox*>("endpointUpload");
        auto* enabled = editor.findChild<QCheckBox*>("endpointEnabled");
        auto* delimiter = editor.findChild<QComboBox*>("tcpReceiveDelimiter");
        auto* port = editor.findChild<QSpinBox*>("endpointPort");
        if (name->text() != QStringLiteral("定位工位") || !port || !upload || !enabled || !delimiter
            || editor.findChild<QSpinBox*>("endpointLocalPort")) { return false; }
        auto* ending = editor.findChild<QCheckBox*>("endpointUseDelimiter");
        if (!ending || ending->isChecked() || delimiter->isVisible() || port->value() != 7920 ||
            !upload->isChecked() || enabled->isVisible() || enabled->isChecked()) return false;
        // A protocol change posts layout requests for both the dialog and the scroll viewport.
        QApplication::processEvents();
        auto* scroll = editor.findChild<QScrollArea*>();
        auto* shade = editor.parentWidget()->window()->findChild<QWidget*>("communicationBackdrop");
        if (!scroll || !ending->isVisible() || !shade || !shade->isVisible() ||
            shade->geometry() != shade->parentWidget()->rect()) return false;
        auto* viewport = scroll->viewport();
        const auto fits = [=] {
            return viewport->rect().contains(QRect(ending->mapTo(viewport, QPoint()), ending->size()));
        };
        if (!QTest::qWaitFor(fits, 500) || !communication_screenshot(editor, "endpoint.png")) return false;
        auto* buttons = editor.findChild<QDialogButtonBox*>();
        if (!buttons || !readable_control(buttons->button(QDialogButtonBox::Cancel)) || !readable_control(port)) return false;
        name->setFocus();
        name->selectAll();
        if (!readable_control(name) || qGray(name->palette().highlightedText().color().rgb()) >= 136) return false;
        ending->click();
        return delimiter->isVisible() && delimiter->currentIndex() == 3;
    }, add));
    QVERIFY(!panel->findChild<QWidget*>("communicationBackdrop"));
    QCOMPARE(window.draft().resources.size(), std::size_t{2});
    const auto device = window.draft().resources.back();
    const auto endpoint = take(communication_endpoint(device));
    QVERIFY(endpoint.transport.kind == CommunicationTransportKind::TcpClient && endpoint.transport.upload);
    QVERIFY(endpoint.settings && !endpoint.settings->enabled && endpoint.port == 7920);
    QVERIFY(endpoint.receive_delimiter == std::vector<std::uint8_t>({13, 10}));
    auto* tree = overview->findChild<QTreeWidget*>("solutionResourceTree");
    const auto selected = QString::fromStdString(device.id.to_string());
    QVERIFY(tree && tree->currentItem() && tree->currentItem()->toolTip(0) == selected);
    auto* terminal = overview->findChild<QTabWidget*>("communicationDataTabs");
    QVERIFY(terminal);
    QTRY_VERIFY(terminal->isVisible());
    auto* fields = overview->findChild<QWidget*>("endpointFields");
    QVERIFY(fields && fields->isVisible());
    auto* port = fields->findChild<QSpinBox*>("endpointPort");
    QVERIFY(port && port->isEnabled() && port->value() == 7920);
    QVERIFY(communication_screenshot(*panel, "device-ending.png"));
    port->setValue(7921);
    QTRY_COMPARE(take(communication_endpoint(window.draft().resources.back())).port, 7921);
    QCoreApplication::processEvents();
    auto* row = tree->itemWidget(tree->currentItem(), 1);
    QVERIFY(row && row->findChild<QCheckBox*>("deviceEnabled"));
    row->findChild<QCheckBox*>("deviceEnabled")->click();
    QTRY_VERIFY(take(communication_endpoint(window.draft().resources.back())).settings->enabled);
    QTRY_VERIFY(!overview->findChild<QSpinBox*>("endpointPort")->isEnabled());
    scene(window).undoStack().undo();
    scene(window).undoStack().undo();
    QTRY_VERIFY(overview->findChild<QSpinBox*>("endpointPort")->isEnabled());
    QCOMPARE(overview->findChild<QSpinBox*>("endpointPort")->value(), 7920);

    const auto show_page = [&](const char* button_name, const char* page_name) -> QWidget* {
        auto* button = panel->findChild<QToolButton*>(button_name);
        if (!button || !button->isVisible()) { return nullptr; }
        button->click();
        auto* page = panel->findChild<QWidget*>(page_name);
        return button->isChecked() && page && page->isVisible() && !page->isWindow() ? page : nullptr;
    };
    QVERIFY(show_page("manageCommunicationEvents", "communicationEventsPage"));
    QPointer<QWidget> sends = show_page("manageCommunicationSends", "communicationSendsPage");
    QVERIFY(sends && !overview->isVisible());
    auto* name = sends->findChild<QLineEdit*>("sendDefinitionName");
    auto* pattern = sends->findChild<QLineEdit*>("sendDefinitionPattern");
    auto* target = sends->findChild<QComboBox*>("sendDefinitionDevice");
    auto* apply = sends->findChild<QPushButton*>("applySendDefinition");
    auto* error = sends->findChild<QLabel*>("sendDefinitionError");
    QVERIFY(name && pattern && target && apply && error);
    QCOMPARE(target->currentData().toString(), selected);
    name->setText("定位结果");
    pattern->setText("T1,{x:fixed2");
    apply->click();
    QVERIFY(!error->text().isEmpty() && window.draft().send_definitions.empty());
    const auto format = QStringLiteral("T1,{x:fixed2},{y:fixed2},{angle:fixed2}\\r\\n");
    pattern->setText(format);
    auto* next = panel->findChild<QToolButton*>("manageCommunicationHeartbeats");
    auto* current = panel->findChild<QToolButton*>("manageCommunicationSends");
    QVERIFY(next && current);
    bool prompted = false;
    QTimer prompt;
    prompt.setSingleShot(true);
    QObject::connect(&prompt, &QTimer::timeout, [&] {
        auto* box = qobject_cast<QDialog*>(QApplication::activeModalWidget());
        if (!box) return;
        auto* buttons = box->findChild<QDialogButtonBox*>();
        auto* cancel = buttons ? buttons->button(QDialogButtonBox::Cancel) : nullptr;
        prompted = box->objectName() == "communicationPrompt" && cancel && buttons->button(QDialogButtonBox::Discard);
        if (cancel) cancel->click(); else box->reject();
    });
    prompt.start(0);
    next->click();
    QVERIFY(prompted && sends && sends->isVisible() && current->isChecked() && !next->isChecked());
    QVERIFY(pattern->text() == format && window.draft().send_definitions.empty());
    apply->click();
    QCOMPARE(window.draft().send_definitions.size(), std::size_t{1});
    const auto& saved = window.draft().send_definitions.front();
    QVERIFY(saved.device == device.id && saved.name == "定位结果" && saved.pattern == format.toStdString());
    QVERIFY(communication_screenshot(*panel, "sends.png"));
    auto* send_tabs = sends->findChild<QTabWidget*>("sendConfigurationTabs");
    QVERIFY(send_tabs && send_tabs->isVisible() && send_tabs->count() == 2);
    QTRY_VERIFY(readable_control(send_tabs->tabBar(), send_tabs->tabBar()->tabRect(0)));
    QVERIFY(readable_control(send_tabs->tabBar(), send_tabs->tabBar()->tabRect(1)));
    send_tabs->setCurrentIndex(1);
    QVERIFY(communication_screenshot(*panel, "send-assembly.png"));
    send_tabs->setCurrentIndex(0);
    auto* add_send = sends->findChild<QPushButton*>("addSendDefinition");
    auto* list = sends->findChild<QListWidget*>("sendDefinitionList");
    QVERIFY(add_send && list);
    bool created = false;
    QTimer::singleShot(0, panel, [&] {
        auto* create = qobject_cast<QDialog*>(QApplication::activeModalWidget());
        if (!create) return;
        auto* kind = create->findChild<QComboBox*>("sendEventKind");
        auto* ok = create->findChild<QPushButton*>("createSendEvent");
        if (!kind || !ok) { create->reject(); return; }
        kind->setCurrentIndex(1);
        created = communication_screenshot(*create, "send-create.png");
        ok->click();
    });
    add_send->click();
    QVERIFY(created);
    pattern->setText("{in1:fixed2},{in2:fixed2},{in3:fixed2}");
    auto* last_input = sends->findChild<QLineEdit*>("sendInputName2");
    QVERIFY(last_input && last_input->text() == "in3");
    send_tabs->setCurrentIndex(1);
    auto* subscription = sends->findChild<QComboBox*>("sendOutputSource2");
    QVERIFY(subscription && subscription->currentData().toInt() == 2);
    QVERIFY(communication_screenshot(*panel, "send-subscriptions.png"));
    send_tabs->setCurrentIndex(0);
    name->setText("就绪通知");
    pattern->setText("READY");
    apply->click();
    QCOMPARE(list->currentRow(), 1);
    name->setText("工位就绪");
    QTimer::singleShot(0, panel, [] {
        auto* box = qobject_cast<QDialog*>(QApplication::activeModalWidget());
        if (!box) return;
        auto* buttons = box->findChild<QDialogButtonBox*>();
        auto* apply = buttons ? buttons->button(QDialogButtonBox::Ok) : nullptr;
        if (apply && apply->text() == "应用") apply->click(); else box->reject();
    });
    list->setCurrentRow(0);
    QCOMPARE(list->currentRow(), 0);
    QCOMPARE(name->text(), QStringLiteral("定位结果"));
    QCOMPARE(list->item(1)->text(), QStringLiteral("1 工位就绪"));
    QCOMPARE(window.draft().send_definitions.back().name, std::string("工位就绪"));
    QVERIFY(show_page("manageCommunicationHeartbeats", "communicationHeartbeatsPage"));
    QVERIFY(show_page("manageCommunicationNotifications", "communicationNotificationsPage"));
    QCOMPARE(show_page("manageCommunicationDevices", "communicationDevicesPage"), overview);
    QVERIFY(tree->currentItem() && tree->currentItem()->toolTip(0) == selected);
    auto* tabs = overview->findChild<QTabWidget*>("communicationDataTabs");
    auto* receive = overview->findChild<QPushButton*>("debugReceive");
    auto* send = overview->findChild<QPushButton*>("debugExecute");
    auto* payload = overview->findChild<QPlainTextEdit*>("debugPayload");
    auto* wire = overview->findChild<QPlainTextEdit*>("debugWirePreview");
    QVERIFY(tabs && receive && send && payload && wire);
    auto* debug_options = overview->findChild<QAction*>("communicationDebugOptions");
    QVERIFY(debug_options && !receive->isVisible());
    debug_options->trigger();
    QVERIFY(receive->isVisible() && !receive->isEnabled());
    debug_options->trigger();
    tabs->setCurrentIndex(1);
    payload->setPlainText("T1");
    QCOMPARE(wire->toPlainText(), QStringLiteral("54 31"));
    QVERIFY(send->isVisible() && !send->isEnabled());
    auto* refresh = panel->findChild<QPushButton*>("refreshResources");
    QVERIFY(refresh);
    refresh->click();
    const auto* refreshed = overview->findChild<QPlainTextEdit*>("debugPayload");
    QVERIFY(refreshed && refreshed->isVisible());
    QCOMPARE(refreshed->toPlainText(), QStringLiteral("T1"));
    auto* controller = window.findChild<RunController*>();
    QVERIFY(controller && !controller->existing_device_manager() && !controller->communication_events_running());
    panel->close();
}

void DeviceEditorTests::communication_row_menus() try
{
    using namespace infrastructure;
    auto draft = editor_fixture();
    CommunicationEndpoint io{"127.0.0.1", 9000, 1, CommunicationSettings{false, false}};
    io.transport.kind = CommunicationTransportKind::SimulatedController;
    io.transport.controller.model = "VC4000";
    const auto tcp = id<ResourceId>('1');
    draft.resources = {
        {tcp, "设备一", ResourceKind::Device, DeviceResource{key<SchemaId>("visionpro.tcp"), offline_tcp_config(7331)}},
        {id<ResourceId>('2'), "设备二", ResourceKind::Device, DeviceResource{key<SchemaId>("visionpro.tcp"), offline_tcp_config(7332)}},
        {id<ResourceId>('3'), "控制器", ResourceKind::Device,
            DeviceResource{key<SchemaId>("visionpro.controller.simulated"), take(communication_config(io))}}};
    draft.communication_events = {
        {id<CommunicationEventId>('1'), "接收一", false, tcp, TcpFrameEvent{}, {{draft.workflows.front().id}}},
        {id<CommunicationEventId>('2'), "接收二", false, tcp, TcpFrameEvent{}, {{draft.workflows.front().id}}}};
    draft.send_definitions = {{id<SendDefinitionId>('1'), "发送一", tcp, "OK"}, {id<SendDefinitionId>('2'), "发送二", tcp, "NG"}};
    EditorWindow window(draft, take(app::make_production_tool_registry()));
    window.show();
    action(window, "communicationManagement").trigger();
    auto* panel = window.findChild<QDialog*>("communicationManagementDialog");
    QVERIFY(panel && panel->isVisible());
    auto* devices = panel->findChild<QTreeWidget*>("solutionResourceTree");
    auto* controllers = panel->findChild<QTreeView*>("controllerResourceTree");
    QVERIFY(devices && controllers && controllers->isVisible());
    auto& undo = scene(window).undoStack();
    const auto index = [](QAbstractItemView* view, int row) { return view->model()->index(row, 0, view->rootIndex()); };
    const auto open = [&](QAbstractItemView* view, int row) {
        auto* viewport = view->viewport();
        const auto point = row < 0 ? QPoint(8, viewport->height() - 5) : view->visualRect(index(view, row)).center();
        if (view->indexAt(point).row() != row) throw std::runtime_error("Unexpected communication row geometry");
        QTest::mouseClick(viewport, Qt::RightButton, {}, point);
        auto* menu = qobject_cast<QMenu*>(QApplication::activePopupWidget());
        QContextMenuEvent context(QContextMenuEvent::Mouse, point, viewport->mapToGlobal(point));
        QApplication::sendEvent(viewport, &context);
        if (QApplication::activePopupWidget() != menu) throw std::runtime_error("Duplicate communication menu");
        return menu;
    };
    const auto choose = [&](QMenu* menu, const char* command, QString name = {}, bool accept = true) {
        auto* item = menu ? menu->findChild<QAction*>(command) : nullptr;
        if (!item || !item->isEnabled()) return false;
        bool handled = false;
        QTimer answer;
        answer.setSingleShot(true);
        connect(&answer, &QTimer::timeout, [&] {
            auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
            if (!dialog || dialog == panel) return;
            auto* buttons = dialog->findChild<QDialogButtonBox*>();
            if (!buttons) { dialog->reject(); return; }
            if (!name.isEmpty()) {
                auto* field = dialog->findChild<QLineEdit*>();
                if (!field) { dialog->reject(); return; }
                field->setText(name);
            }
            buttons->button(accept ? QDialogButtonBox::Ok : QDialogButtonBox::Cancel)->click();
            handled = !dialog->isVisible();
            if (!handled) dialog->reject();
        });
        answer.start(0);
        QTest::mouseClick(menu, Qt::LeftButton, {}, menu->actionGeometry(item).center());
        return handled;
    };
    QTRY_VERIFY(devices->currentIndex() == index(devices, 0));
    QVERIFY(!open(devices, -1));
    QVERIFY(devices->currentIndex() == index(devices, 0));
    auto* menu = open(devices, 1);
    QVERIFY(menu && menu->actions().size() == 7);
    QVERIFY(!menu->findChild<QAction*>("connectSolutionDeviceHere")->isEnabled());
    QVERIFY(!menu->findChild<QAction*>("openCommunicationDebugHere")->isEnabled());
    QVERIFY(choose(menu, "renameCommunicationDevice", "设备乙"));
    QCOMPARE(window.draft().resources[0].name, std::string("设备一"));
    QCOMPARE(window.draft().resources[1].name, std::string("设备乙"));
    QCOMPARE(undo.index(), 1);
    QCoreApplication::processEvents();
    QVERIFY(choose(open(controllers, 0), "renameCommunicationDevice", "模拟控制器"));
    QCOMPARE(window.draft().resources[2].name, std::string("模拟控制器"));
    QCoreApplication::processEvents();
    QVERIFY(choose(open(devices, 1), "removeCommunicationDevice", {}, false));
    QCOMPARE(undo.index(), 2);
    QVERIFY(choose(open(controllers, 0), "removeCommunicationDevice"));
    QCOMPARE(window.draft().resources.size(), 2u);
    QCOMPARE(window.draft().resources.back().id, id<ResourceId>('2'));
    undo.undo();
    QCoreApplication::processEvents();
    QCOMPARE(window.draft().resources.back().id, id<ResourceId>('3'));

    panel->findChild<QToolButton*>("manageCommunicationEvents")->click();
    auto* receive = panel->findChild<QTableWidget*>("communicationEventList");
    QTRY_VERIFY(receive && receive->isVisible() && receive->rowCount() == 2);
    QVERIFY(!open(receive, -1));
    menu = open(receive, 1);
    QVERIFY(menu && menu->findChild<QAction*>("eventGlobalTriggers") && menu->findChild<QAction*>("editCommunicationEvent"));
    QVERIFY(choose(menu, "renameCommunicationEvent", "接收乙"));
    QCOMPARE(window.draft().communication_events.front().name, std::string("接收一"));
    QCOMPARE(window.draft().communication_events.back().name, std::string("接收乙"));
    menu = open(receive, 1);
    receive->setCurrentCell(0, 0);
    QVERIFY(!choose(menu, "removeCommunicationEvent"));
    QCOMPARE(window.draft().communication_events.size(), 2u);
    QVERIFY(choose(open(receive, 1), "removeCommunicationEvent"));
    QCOMPARE(window.draft().communication_events.size(), 1u);
    QCOMPARE(window.draft().communication_events.front().id, id<CommunicationEventId>('1'));
    undo.undo();

    panel->findChild<QToolButton*>("manageCommunicationSends")->click();
    auto* send = panel->findChild<QListWidget*>("sendDefinitionList");
    QTRY_VERIFY(send && send->isVisible() && send->count() == 2);
    QVERIFY(!open(send, -1));
    menu = open(send, 1);
    QVERIFY(menu && menu->findChild<QAction*>("sendEventOptionsHere"));
    QVERIFY(choose(menu, "renameSendDefinition", "发送乙"));
    QCOMPARE(window.draft().send_definitions.back().name, std::string("发送二"));
    // Cancelling the unsaved form prompt must not cause the native context event to retry selection.
    QTimer::singleShot(0, panel, [] {
        if (auto* prompt = qobject_cast<QDialog*>(QApplication::activeModalWidget());
            prompt && prompt->objectName() == "communicationPrompt") prompt->reject();
    });
    QVERIFY(!open(send, 0));
    QCOMPARE(send->currentRow(), 1);
    panel->findChild<QPushButton*>("applySendDefinition")->click();
    QCOMPARE(window.draft().send_definitions.back().name, std::string("发送乙"));
    send->setCurrentRow(0);
    QVERIFY(choose(open(send, 1), "removeSendDefinition"));
    QCOMPARE(window.draft().send_definitions.size(), 1u);
    QCOMPARE(window.draft().send_definitions.front().id, id<SendDefinitionId>('1'));
    QVERIFY(panel->findChild<QAction*>("openGlobalTriggers"));
    auto* controller = window.findChild<RunController*>();
    QVERIFY(controller && !controller->existing_device_manager() && !controller->communication_events_running());
}
catch (const std::exception& error) { QFAIL(error.what()); }

void DeviceEditorTests::edits_registers_and_controller_channels_offline()
{
    using namespace infrastructure;
    auto draft = editor_fixture();
    const PlcAddressItem input{id<PlcAddressId>(), "入口", PlcFunction::ReadHolding, 16};
    CommunicationEndpoint io{"127.0.0.1", 9000, 1, CommunicationSettings{false, false}};
    io.transport.kind = CommunicationTransportKind::SimulatedController;
    io.transport.controller.model = "VC4000";
    draft.resources = {
        {id<ResourceId>('1'), "ModBus通信", ResourceKind::Device,
            DeviceResource{key<SchemaId>("visionpro.modbus.tcp"),
                take(communication_config("127.0.0.1", 502, 1, CommunicationSettings{false, false}, std::vector{input}))}},
        {id<ResourceId>('2'), "VC4000", ResourceKind::Device,
            DeviceResource{key<SchemaId>("visionpro.controller.simulated"), take(communication_config(io))}}};
    EditorWindow window(draft, take(app::make_production_tool_registry()));
    window.show();
    action(window, "communicationManagement").trigger();
    auto* panel = window.findChild<QDialog*>("communicationManagementDialog");
    QVERIFY(panel);
    auto* interval = panel->findChild<QSpinBox*>("plcPollInterval");
    QVERIFY(interval && interval->isEnabled());
    interval->setValue(10);
    QTRY_COMPARE(take(communication_endpoint(window.draft().resources.front())).poll_interval_ms.value_or(0), 10u);
    QCoreApplication::processEvents();
    auto* grid = panel->findChild<QTableWidget*>("plcRegisterGrid");
    auto* first = panel->findChild<QSpinBox*>("plcFirstAddress");
    auto* add = panel->findChild<QPushButton*>("newPlcAddress");
    QVERIFY(grid && first && add && grid->isVisible());
    QVERIFY(!panel->findChild<QPushButton*>("syncPlcRegisters")->isEnabled());
    first->setValue(10);
    QTRY_VERIFY(grid->item(1, 7) && grid->item(1, 7)->data(Qt::UserRole + 1).toString() == "入口");
    QCOMPARE(grid->item(1, 7)->text(), QStringLiteral("—"));
    QVERIFY(communication_screenshot(*panel, "registers.png"));
    QAction unused;
    QVERIFY(submit_dialog(unused, [](QDialog& dialog, QPushButton&) {
        auto* table = dialog.findChild<QTableWidget*>("plcAddressTable");
        if (!table || table->rowCount() != 2) return false;
        auto* start = qobject_cast<QSpinBox*>(table->cellWidget(1, 2));
        if (!start) return false;
        start->setValue(17);
        return true;
    }, add));
    const auto plc = take(communication_endpoint(window.draft().resources.front()));
    QVERIFY(plc.addresses && plc.addresses->size() == 2);
    QCOMPARE(plc.addresses->front().id, input.id);
    QCOMPARE(plc.addresses->back().address, 17);
    QCoreApplication::processEvents();
    auto* list = panel->findChild<QTreeView*>("controllerResourceTree");
    QVERIFY(list && list->isVisible());
    list->setCurrentIndex(list->model()->index(0, 0, list->rootIndex()));
    auto* tabs = panel->findChild<QTabWidget*>("controllerTabs");
    QTRY_VERIFY(tabs && tabs->isVisible());
    QCOMPARE(tabs->count(), 4);
    QCOMPARE(tabs->tabText(1), QStringLiteral("光源参数"));
    tabs->setCurrentIndex(1);
    auto* brightness = tabs->findChild<QSpinBox*>("controllerBrightness1");
    QVERIFY(brightness && brightness->isVisible());
    brightness->setValue(85);
    QTRY_COMPARE(take(communication_endpoint(window.draft().resources.back())).transport.controller.channels[0].brightness, 85u);
    QCoreApplication::processEvents();
    QCOMPARE(panel->findChild<QTabWidget*>("controllerTabs")->currentIndex(), 1);
    QVERIFY(communication_screenshot(*panel, "controller.png"));
    QVERIFY(!window.findChild<RunController*>()->existing_device_manager());
}

void DeviceEditorTests::configures_notifications_and_heartbeats_without_sending()
{
    using namespace infrastructure;
    auto draft = editor_fixture();
    const auto tcp = id<ResourceId>('1'), plc = id<ResourceId>('2'), cam = id<ResourceId>('3');
    const auto address = id<PlcAddressId>();
    draft.resources = {
        {tcp,"TCP",ResourceKind::Device,DeviceResource{key<SchemaId>("visionpro.tcp"),offline_tcp_config(1234)}},
        {plc,"PLC",ResourceKind::Device,DeviceResource{key<SchemaId>("visionpro.modbus.tcp"),
            take(communication_config("127.0.0.1",1235,1,CommunicationSettings{false,false},std::vector<PlcAddressItem>{{address,"确认",PlcFunction::WriteSingle,17}}))}},
        {cam,"相机",ResourceKind::Device,DeviceResource{key<SchemaId>("visionpro.camera.simulated"),
            take(camera_device_config("SIM-001", 0, {}, CameraConnectionSettings{false, false}))},314}};
    QTemporaryDir scratch;
    const auto pkg = std::filesystem::path(scratch.path().toStdU16String());
    take(write_new_solution(pkg,draft));
    const auto registry = take(app::make_production_tool_registry());
    EditorWindow window(draft,registry);
    window.show();
    window.open_document(pkg);
    QTRY_VERIFY(!window.file_busy());
    auto* controller = window.findChild<RunController*>();
    QTRY_VERIFY(controller->existing_device_manager());
    const auto manager = controller->existing_device_manager();
    action(window,"communicationManagement").trigger();
    auto* panel = window.findChild<QDialog*>("communicationManagementDialog");
    QVERIFY(panel);
    for (bool beat : {false,true}) {
        auto* entry = panel->findChild<QToolButton*>(beat ? "manageCommunicationHeartbeats" : "manageCommunicationNotifications");
        QVERIFY(entry);
        entry->click();
        auto* list = panel->findChild<QWidget*>(beat ? "communicationHeartbeatsPage" : "communicationNotificationsPage");
        QVERIFY(list && list->isVisible());
        auto* add = list->findChild<QAction*>("addAdvancedCommunicationSignal");
        auto* all = list->findChild<QAction*>("showCommunicationSignalRules");
        QVERIFY(add && add->isEnabled() && all);
        QVERIFY(submit_dialog(*add,[&](QDialog& editor,QPushButton&) {
            auto* on = editor.findChild<QCheckBox*>("signalEnabled");
            auto* dev = editor.findChild<QComboBox*>("signalDevice");
            if (!on || on->isChecked() || !dev) { return false; }
            on->click();
            dev->setCurrentIndex(dev->findData(QString::fromStdString((beat ? plc : tcp).to_string())));
            if (beat) {
                editor.findChild<QLineEdit*>("signalDurationMs")->setText("230");
                editor.findChild<QCheckBox*>("signalAlternate")->click();
                editor.findChild<QSpinBox*>("signalPlcValue")->setValue(5);
                editor.findChild<QSpinBox*>("signalAlternateValue")->setValue(9);
                return editor.findChild<QComboBox*>("signalPlcAddress")->count()==1;
            }
            auto* kind = editor.findChild<QComboBox*>("signalCondition");
            kind->setCurrentIndex(kind->findText(QStringLiteral("相机掉线")));
            auto* camera = editor.findChild<QComboBox*>("signalCamera");
            if (!camera->isVisible() || camera->currentData().toString()!=QString::fromStdString(cam.to_string())) { return false; }
            if (editor.findChild<QLineEdit*>("signalWireId")->isVisible() || camera->currentText() != QStringLiteral("314 相机")) return false;
            auto* bytes = editor.findChild<QPlainTextEdit*>("signalBytes");
            auto* encoding = editor.findChild<QComboBox*>("signalEncoding");
            if (!bytes || !encoding || encoding->currentIndex() != 0) { return false; }
            bytes->setPlainText("4F 46 46");
            encoding->setCurrentIndex(1);
            if (encoding->currentIndex() != 1 || bytes->toPlainText() != QStringLiteral("OFF")) { return false; }
            encoding->setCurrentIndex(0);
            if (encoding->currentIndex() != 0 || bytes->toPlainText().remove(' ').toUpper() != QStringLiteral("4F4646")) { return false; }
            editor.findChild<QPlainTextEdit*>("signalSeparator")->setPlainText("23");
            return !editor.findChild<QComboBox*>("signalTerminatorMode")->isVisible();
        }));
        QVERIFY(beat || submit_dialog(*add,[&](QDialog& editor,QPushButton& okay) {
            auto* dev=editor.findChild<QComboBox*>("signalDevice");
            dev->setCurrentIndex(dev->findData(QString::fromStdString(tcp.to_string())));
            auto* kind=editor.findChild<QComboBox*>("signalCondition");
            kind->setCurrentIndex(kind->findText(QStringLiteral("流程变为忙碌")));
            auto* wire=editor.findChild<QLineEdit*>("signalWireId");
            auto* endings=editor.findChild<QComboBox*>("signalTerminatorMode");
            if (!wire->isVisible() || !endings->isVisible()) { return false; }
            okay.click();
            if (!editor.isVisible() || editor.findChild<QLabel*>("signalError")->text().isEmpty()) { return false; }
            wire->setText("0");
            editor.findChild<QLineEdit*>("signalName")->setText("Busy");
            editor.findChild<QPlainTextEdit*>("signalBytes")->setPlainText("42");
            endings->setCurrentIndex(3);
            return true;
        }));
        bool inspected = false;
        QTimer::singleShot(0, list, [&] {
            auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
            QVERIFY(dialog && dialog != panel);
            const auto close = qScopeGuard([&] { dialog->reject(); });
            auto* rows = dialog->findChild<QTableWidget*>("communicationSignalList");
            auto* refresh = dialog->findChild<QPushButton*>("refreshCommunicationOutput");
            auto* status = dialog->findChild<QLabel*>("communicationOutputStatus");
            QVERIFY(rows && refresh && status);
            QCOMPARE(rows->rowCount(), beat ? 1 : 2);
            refresh->click();
            QVERIFY(QTest::qWaitFor([&] {
                return status->text().contains(QStringLiteral("发送 0 次，失败 0 次，跳过 0 次"));
            }, 2000));
            rows->setCurrentCell(0, 0);
            auto* preview = dialog->findChild<QPlainTextEdit*>("communicationSignalPreview");
            QVERIFY(preview && preview->isReadOnly());
            if (beat) {
                QVERIFY(preview->toPlainText().contains("写入 5") && preview->toPlainText().contains("写入 9"));
            } else {
                QVERIFY(preview->toPlainText().contains("OFF#314"));
            }
            inspected = true;
        });
        all->trigger();
        QVERIFY(inspected);
        const auto original = window.draft().communication_signals;
        auto& undo = scene(window).undoStack();
        const auto start = undo.index();
        if (beat) {
            auto* rows = list->findChild<QTableWidget*>("communicationSignalList");
            auto* insert = list->findChild<QToolButton*>("addCommunicationSignal");
            QVERIFY(rows && rows->rowCount() == 1 && insert && insert->isEnabled());
            QCOMPARE(rows->findChild<QLineEdit*>("heartbeatFirst")->text(), QStringLiteral("5"));
            QCOMPARE(rows->findChild<QLineEdit*>("heartbeatSecond")->text(), QStringLiteral("9"));
            insert->click();
            QCOMPARE(rows->rowCount(), 2);
            auto* target = rows->cellWidget(1,1)->findChild<QComboBox*>("heartbeatTarget");
            auto* mode = rows->cellWidget(1,2)->findChild<QComboBox*>("heartbeatMode");
            auto* first = rows->cellWidget(1,3)->findChild<QLineEdit*>("heartbeatFirst");
            auto* second = rows->cellWidget(1,3)->findChild<QLineEdit*>("heartbeatSecond");
            auto* interval = rows->cellWidget(1,4)->findChild<QDoubleSpinBox*>("heartbeatInterval");
            auto* enabled = rows->cellWidget(1,5)->findChild<QCheckBox*>("heartbeatEnabled");
            auto* remove = rows->cellWidget(1,6)->findChild<QToolButton*>("removeCommunicationSignal");
            QVERIFY(target && mode && first && second && interval && enabled && remove);
            QCOMPARE(target->currentData().toString(), QString::fromStdString(tcp.to_string()));
            QVERIFY(!enabled->isChecked() && second->isHidden());
            mode->setCurrentIndex(1);
            QVERIFY(!second->isHidden());
            first->setText("A");
            second->setText("B");
            interval->setValue(1250);
            enabled->click();
            const auto updated = window.draft().communication_signals;
            QCOMPARE(updated.size(), original.size() + 1);
            QVERIFY(updated.back().enabled && updated.back().device == tcp);
            QCOMPARE(std::get<HeartbeatSignal>(updated.back().source).interval_ms, 1250u);
            QVERIFY((std::get<TcpSignalPayload>(updated.back().output) ==
                TcpSignalPayload{{65},{},{},std::vector<std::uint8_t>{66}}));
            mode->setCurrentIndex(0);
            QVERIFY(second->isHidden());
            QVERIFY(!std::get<TcpSignalPayload>(window.draft().communication_signals.back().output).alternate);
            first->setText("HeartBeat0");
            interval->setValue(1000);
            enabled->click();
            QVERIFY(!window.draft().communication_signals.back().enabled);
            QVERIFY(communication_screenshot(*panel, "heartbeats.png"));
            auto* header = rows->horizontalHeader();
            for (int i = 0; i < header->count(); ++i) {
                QTRY_VERIFY(readable_control(header->viewport(),
                    QRect(header->sectionViewportPosition(i), 0, header->sectionSize(i), header->height())));
            }
            QTimer::singleShot(0, list, [] {
                if (auto* box = qobject_cast<QDialog*>(QApplication::activeModalWidget())) {
                    auto* buttons = box->findChild<QDialogButtonBox*>();
                    auto* yes = buttons ? buttons->button(QDialogButtonBox::Ok) : nullptr;
                    if (yes && !yes->isDefault() && box->objectName() == "communicationPrompt") yes->click(); else box->reject();
                }
            });
            remove->click();
            QCOMPARE(rows->rowCount(), 1);
            QVERIFY(original == window.draft().communication_signals);
        } else {
            auto* load = list->findChild<QWidget*>("loadResponse");
            auto* flow = list->findChild<QWidget*>("flowResponse");
            auto* camera = list->findChild<QWidget*>("cameraResponse");
            auto* preview = list->findChild<QWidget*>("cameraResponsePreview");
            QVERIFY(load && flow && camera && preview);
            QCOMPARE(preview->findChild<QLabel*>("responseSecondPreview")->text(), QStringLiteral("OFF#314"));
            QCOMPARE(flow->findChild<QLineEdit*>("responseSecond")->text(), QStringLiteral("B"));
            auto* on = load->findChild<QCheckBox*>("responseEnabled");
            auto* device = load->findChild<QComboBox*>("responseDevice");
            auto* delay = load->findChild<QDoubleSpinBox*>("responseDelay");
            auto* text = load->findChild<QLineEdit*>("responseFirst");
            auto* ending = load->findChild<QCheckBox*>("responseTerminatorEnabled");
            QVERIFY(on && device && delay && text && ending && !on->isChecked() && !text->isEnabled());
            QTRY_VERIFY(std::ranges::any_of(load->findChildren<QLabel*>(), [](QLabel* label) {
                return label->text() == "方案加载" && readable_control(label);
            }));
            QVERIFY(readable_control(text));
            on->click();
            QVERIFY(text->isEnabled());
            device->setCurrentIndex(device->findData(QString::fromStdString(tcp.to_string())));
            delay->setValue(1.25);
            text->setText("OK");
            ending->click();
            const auto updated = window.draft().communication_signals;
            QCOMPARE(updated.size(), original.size() + 1);
            QVERIFY(updated.back().enabled && updated.back().device == tcp);
            QCOMPARE(std::get<SolutionLoadedSignal>(updated.back().source).delay_ms, 1250u);
            QVERIFY((std::get<TcpSignalPayload>(updated.back().output) == TcpSignalPayload{{79,75},{},{13,10},{}}));

            // Complete a busy-only and an offline-only rule without replacing either original identity.
            flow->findChild<QCheckBox*>("responseEnabled")->click();
            flow->findChild<QLineEdit*>("responseFirst")->setText("free");
            flow->findChild<QLineEdit*>("responseSecond")->setText("busy");
            flow->findChild<QLineEdit*>("responseSeparator")->setText(",");
            flow->findChild<QCheckBox*>("responseTerminatorEnabled")->click();
            camera->findChild<QLineEdit*>("responseFirst")->setText("connected");
            camera->findChild<QLineEdit*>("responseSecond")->setText("offline");
            auto* separator = camera->findChild<QLineEdit*>("responseSeparator");
            separator->setText(",");
            separator->editingFinished();
            const auto paired = window.draft().communication_signals;
            QCOMPARE(paired.size(), updated.size() + 2);
            QVERIFY(paired[0].id == original[0].id && paired[1].id == original[1].id);
            QVERIFY(paired[0].enabled && paired[1].enabled && paired[3].enabled && paired[4].enabled);
            QVERIFY((std::get<WorkflowStateSignal>(paired[3].source) ==
                WorkflowStateSignal{WorkflowSignalState::Idle,draft.workflows.front().id,0}));
            QVERIFY((std::get<CameraStateSignal>(paired[4].source) ==
                CameraStateSignal{CameraSignalState::Connected,cam}));
            QVERIFY(!camera->findChild<QLineEdit*>("responseWireId"));
            QCOMPARE(preview->findChild<QLabel*>("responseFirstPreview")->text(), QStringLiteral("connected,314"));
            QCOMPARE(preview->findChild<QLabel*>("responseSecondPreview")->text(), QStringLiteral("offline,314"));
            QVERIFY(communication_screenshot(*panel, "notifications.png"));
            text->setText(QStringLiteral("\\xZZ"));
            QTimer::singleShot(0, list, [] {
                if (auto* box = qobject_cast<QDialog*>(QApplication::activeModalWidget())) box->reject();
            });
            panel->findChild<QToolButton*>("manageCommunicationHeartbeats")->click();
            QVERIFY(entry->isChecked() && text->text() == QStringLiteral("\\xZZ"));
            QVERIFY(paired == window.draft().communication_signals);
            text->setText("OK");
            text->editingFinished();
        }
        undo.setIndex(start);
        QVERIFY(original == window.draft().communication_signals);
    }
    QCOMPARE(manager->output_status().sent, std::uint64_t{0});
    panel->close();
    scene(window).undoStack().undo();
    QCOMPARE(window.draft().communication_signals.size(),std::size_t{2});
    scene(window).undoStack().redo();
    window.save_document();
    QTRY_VERIFY(!window.file_busy() && scene(window).undoStack().isClean());
    const auto saved=take(load_solution(pkg,registry));
    const auto& rules=saved.solution().communication_signals;
    QVERIFY(rules==window.draft().communication_signals && rules.size()==3);
    QVERIFY((std::get<CameraStateSignal>(rules[0].source)==CameraStateSignal{CameraSignalState::Disconnected,cam}));
    QVERIFY((std::get<TcpSignalPayload>(rules[0].output)==TcpSignalPayload{{79,70,70},{35},{},{}}));
    QVERIFY((std::get<WorkflowStateSignal>(rules[1].source)==WorkflowStateSignal{WorkflowSignalState::Busy,draft.workflows.front().id,0}));
    QVERIFY((std::get<TcpSignalPayload>(rules[1].output)==TcpSignalPayload{{66},{},{13,10},{}}));
    QVERIFY(std::get<HeartbeatSignal>(rules[2].source).interval_ms==230);
    QVERIFY((std::get<PlcSignalPayload>(rules[2].output)==PlcSignalPayload{address,5,9}));
    QCOMPARE(controller->existing_device_manager(), manager);
    const auto output = manager->output_status();
    QVERIFY(output.sent == 0 && output.failed == 0 && output.skipped == 0);
}

void DeviceEditorTests::previews_text_fields_and_preserves_bindings_by_id()
{
    using namespace infrastructure;
    auto draft=editor_fixture();
    const auto device=id<ResourceId>();
    const auto label=key<InputId>("part");
    draft.resources={{device,"TCP",ResourceKind::Device,DeviceResource{key<SchemaId>("visionpro.tcp"),offline_tcp_config(1234)}}};
    draft.workflows.front().interface.inputs.push_back({label,"代号",DataType::string(),true});
    QTemporaryDir temp;
    const auto path=std::filesystem::path(temp.path().toStdU16String());take(write_new_solution(path,draft));
    auto registry=take(app::make_production_tool_registry());EditorWindow window(draft,registry);window.show();window.open_document(path);
    QTRY_VERIFY(!window.file_busy());
    action(window,"communicationManagement").trigger();
    auto* manager=window.findChild<QDialog*>("communicationManagementDialog");
    QVERIFY(manager);
    auto* events = manager->findChild<QToolButton*>("manageCommunicationEvents");
    QVERIFY(events);
    events->click();
    auto* list = manager->findChild<QWidget*>("communicationEventsPage");
    QVERIFY(list && list->isVisible());
    auto* add = list->findChild<QPushButton*>("addCommunicationEvent");
    auto* advanced = list->findChild<QAction*>("addAdvancedCommunicationEvent");
    QVERIFY(add && advanced);
    QAction unused;
    QVERIFY(submit_dialog(*advanced,[&](QDialog& rule,QPushButton&){
        rule.findChild<QCheckBox*>("eventUseTextFields")->setChecked(true);
        return submit_dialog(unused,[](QDialog& editor,QPushButton&){
            auto* sample=editor.findChild<QPlainTextEdit*>("eventFieldSample");
            auto* show=editor.findChild<QLabel*>("eventFieldPreview");
            auto* cols=editor.findChild<QTableWidget*>("eventColumns");
            auto* map=editor.findChild<QTableWidget*>("eventFieldMappings");
            sample->setPlainText("ABC,2");
            if (!show->text().contains("代号 = ABC") || !show->text().contains("序号 = 2")) {return false;}
            sample->setPlainText("ABC,x"); if(!show->text().contains("序号") || !show->text().contains("整数")) {return false;}
            qobject_cast<QCheckBox*>(map->cellWidget(0,0))->setChecked(true);
            auto* n=qobject_cast<QComboBox*>(map->cellWidget(0,2)); auto* s=qobject_cast<QComboBox*>(map->cellWidget(1,2));
            const auto number=cols->item(1,0)->data(Qt::UserRole),part=cols->item(0,0)->data(Qt::UserRole);
            n->setCurrentIndex(n->findData(number));s->setCurrentIndex(s->findData(part));
            cols->item(0,0)->setText("产品"); cols->setCurrentCell(1,0);editor.findChild<QPushButton*>("moveEventColumnUp")->click();
            sample->setPlainText("3,DEF");
            editor.findChild<QCheckBox*>("eventComposeReply")->setChecked(true);
            editor.findChild<QLineEdit*>("eventReplyPattern")->setText("ACK,");
            cols->setCurrentCell(1,0); editor.findChild<QPushButton*>("eventInsertReplyField")->click();
            return show->text().contains("41434b2c444546",Qt::CaseInsensitive) && show->text().contains("产品 = DEF") && show->text().contains("序号 = 3") &&
                n->currentData()==number && s->currentData()==part;
        },rule.findChild<QPushButton*>("editEventTextFields"));
    }));
    auto names = list->findChildren<QLineEdit*>("eventColumnName");
    QCOMPARE(names.size(), 2);
    QCOMPARE(names[1]->text(), QStringLiteral("产品"));
    QVERIFY(window.draft().communication_events.front().targets.front().fields.back().input == label);
    const auto first_id = window.draft().communication_events.front().id;
    const auto create = [&](int mode, int kind) {
        return submit_dialog(unused, [=](QDialog& form, QPushButton& ok) {
            auto* method = form.findChild<QComboBox*>("eventProcessingMode");
            auto* type = form.findChild<QComboBox*>("eventProcessingKind");
            if (!method || !type || ok.text() != "创建") return false;
            method->setCurrentIndex(mode);
            type->setCurrentIndex(kind);
            return type->currentText() == (mode || kind ? "协议比对" : "协议解析") &&
                (mode || kind || communication_screenshot(form, "event-create.png"));
        }, add);
    };
    auto* tabs = list->findChild<QTabBar*>("eventConfigurationTabs");
    auto* rows = list->findChild<QTableWidget*>("communicationEventList");
    QVERIFY(tabs && rows && create(0, 0));
    QCOMPARE(rows->currentRow(), 1);
    QVERIFY(!tabs->isVisible());
    auto* separator = list->findChild<QComboBox*>("eventFieldDelimiter");
    QVERIFY(separator && separator->isEditable());
    separator->setCurrentText(";");
    separator->lineEdit()->editingFinished();
    for (int i = 0; i < 4; ++i) {
        auto* plus = list->findChild<QPushButton*>("addEventColumn");
        QVERIFY(plus && plus->isVisible());
        plus->click();
        auto types = list->findChildren<QComboBox*>("eventColumnType");
        QCOMPARE(types.size(), i + 1);
        if (i) types[i]->setCurrentText("float");
    }
    QVERIFY(communication_screenshot(*manager, "event-parse.png"));
    QVERIFY(create(0, 1));
    QVERIFY(tabs->isVisible());
    QCOMPARE(tabs->tabText(0), QStringLiteral("输入配置"));
    QCOMPARE(tabs->tabText(1), QStringLiteral("组装配置"));
    QTRY_VERIFY(readable_control(tabs, tabs->tabRect(0)));
    QVERIFY(readable_control(tabs, tabs->tabRect(1)));
    list->findChild<QPushButton*>("addEventColumn")->click();
    auto* op = list->findChild<QComboBox*>("eventComparison");
    QVERIFY(op);
    op->setCurrentText("=");
    auto* value = list->findChild<QLineEdit*>("eventCompareValue");
    QVERIFY(value);
    value->setText("T1");
    QVERIFY(communication_screenshot(*manager, "events.png"));
    // Clicking a tab can rebuild the form before the focused input emits editingFinished.
    tabs->setCurrentIndex(1);
    const auto& match = std::get<TcpFrameEvent>(window.draft().communication_events[2].source).parser;
    QVERIFY(match && !match->columns.empty() && match->columns.front().condition);
    QCOMPARE(std::get<std::string>(*match->columns.front().condition), std::string("T1"));
    list->findChild<QPushButton*>("addEventColumn")->click();
    const auto input_id = match->columns.front().id;
    QVERIFY(scene(window).edit_draft("配置全局触发", [input_id, label](Solution& s) -> Result<std::monostate> {
        s.communication_events[2].targets = {{s.workflows.front().id, {}, {{input_id, label}}}};
        return std::monostate{};
    }));
    QCoreApplication::processEvents();
    QCOMPARE(tabs->currentIndex(), 1);
    tabs->setCurrentIndex(0);
    auto* retained = list->findChild<QLineEdit*>("eventCompareValue");
    QVERIFY(retained && retained->text() == "T1");
    tabs->setCurrentIndex(1);
    auto* reply = list->findChild<QCheckBox*>("eventReplyEnabled");
    auto* subscription = list->findChild<QComboBox*>("eventOutputSource");
    QVERIFY(reply && subscription && subscription->currentText() == "in1");
    reply->click();
    QVERIFY(communication_screenshot(*manager, "event-assembly.png"));
    QVERIFY(create(1, 0));
    QCOMPARE(tabs->tabText(0), QStringLiteral("解析配置"));
    list->findChild<QPushButton*>("addEventColumn")->click();
    auto* order = list->findChild<QComboBox*>("eventByteOrder");
    QVERIFY(order);
    order->setCurrentText("BADC");
    list->findChild<QCheckBox*>("eventAscii")->click();
    list->findChild<QComboBox*>("eventMatchLogic")->setCurrentIndex(1);
    QVERIFY(communication_screenshot(*manager, "event-byte.png"));
    auto* messages = list->findChild<QPlainTextEdit*>("communicationEventObservation");
    QVERIFY(messages && !messages->isVisible());
    list->findChild<QPushButton*>("toggleEventMessages")->click();
    QVERIFY(messages->isVisible() && list->findChild<QCheckBox*>("eventHexDisplay")->isVisible());
    rows->setCurrentCell(0, 0);
    QVERIFY(window.draft().communication_events.front().id == first_id);
    QVERIFY(!messages->isVisible());
    rows->setCurrentCell(3, 0);
    tabs->setCurrentIndex(1);
    list->findChild<QPushButton*>("addEventColumn")->click();
    auto* preview_name = list->findChild<QLineEdit*>("eventColumnName");
    QVERIFY(preview_name);
    preview_name->setText("未启用的组装");
    preview_name->editingFinished();
    auto* devices = manager->findChild<QToolButton*>("manageCommunicationDevices");
    QVERIFY(devices);
    devices->click();
    events->click();
    list = manager->findChild<QWidget*>("communicationEventsPage");
    QVERIFY(list);
    preview_name = list->findChild<QLineEdit*>("eventColumnName");
    QVERIFY(preview_name && preview_name->text() == "未启用的组装");
    QVERIFY(!window.draft().communication_events.back().reply);
    // Removing the event while away must discard its preview even after undo restores the same ID.
    devices->click();
    QVERIFY(scene(window).edit_draft("删除事件", [](Solution& current) -> Result<std::monostate> {
        current.communication_events.pop_back();
        return std::monostate{};
    }));
    scene(window).undoStack().undo();
    events->click();
    list = manager->findChild<QWidget*>("communicationEventsPage");
    QVERIFY(list);
    list->findChild<QTableWidget*>("communicationEventList")->setCurrentCell(3, 0);
    list->findChild<QTabBar*>("eventConfigurationTabs")->setCurrentIndex(1);
    QVERIFY(!list->findChild<QLineEdit*>("eventColumnName"));
    manager->close();window.save_document();QTRY_VERIFY(!window.file_busy() && scene(window).undoStack().isClean());
    const auto reopened=take(load_solution(path,registry));
    const auto& rules = reopened.solution().communication_events;
    QCOMPARE(rules.size(),std::size_t{4});
    const auto& parse = *std::get<TcpFrameEvent>(rules[1].source).parser;
    QCOMPARE(parse.delimiter, std::string(";"));
    QCOMPARE(parse.columns.size(), std::size_t{4});
    QVERIFY(parse.columns[0].type == EventColumnType::Text && parse.columns[3].type == EventColumnType::Float64);
    const auto& compare = *std::get<TcpFrameEvent>(rules[2].source).parser;
    QVERIFY(compare.columns.front().condition && std::get<std::string>(*compare.columns.front().condition) == "T1");
    QVERIFY(rules[2].reply && std::get<TcpEventReply>(*rules[2].reply).pattern);
    const auto& bytes = *std::get<TcpFrameEvent>(rules[3].source).parser;
    QVERIFY(bytes.options.format == EventInputFormat::HexText && bytes.options.match_any);
    QVERIFY(bytes.columns[0].slice->swap_bytes && !bytes.columns[0].slice->reverse_words);
    const auto& rule=reopened.solution().communication_events.front();const auto& parser=*std::get<TcpFrameEvent>(rule.source).parser;
    QVERIFY(rule.reply && std::get<TcpEventReply>(*rule.reply).pattern);
    QCOMPARE(parser.columns[0].name,std::string("序号"));QCOMPARE(parser.columns[1].name,std::string("产品"));
    const auto& target=rule.targets.front();
    QVERIFY(target.fields[0].field==parser.columns[0].id && target.fields[0].input==key<InputId>("delta"));
    QVERIFY(target.fields[1].field==parser.columns[1].id && target.fields[1].input==label);
    QVERIFY(!window.findChild<RunController*>()->communication_events_running());
}

void DeviceEditorTests::edits_and_reopens_communication_event_rules_without_listening()
{
    using namespace infrastructure;
    const auto tcp = id<ResourceId>('1'), plc = id<ResourceId>('2');
    const auto read = id<PlcAddressId>('1'), write = id<PlcAddressId>('2');
    const std::vector<PlcAddressItem> addresses{{read,"触发字",PlcFunction::ReadHolding,3,{},250,true},
        {write,"确认字",PlcFunction::WriteSingle,4}};
    auto draft = editor_fixture();
    const auto packet = key<InputId>("packet");
    const auto delta = key<InputId>("delta");
    draft.workflows.front().interface.inputs.push_back({packet,"Packet",DataType::binary(),false,ConfigValue::binary({})});
    draft.resources = {{tcp,"TCP",ResourceKind::Device,DeviceResource{key<SchemaId>("visionpro.tcp"),offline_tcp_config(1234)}},
        {plc,"PLC",ResourceKind::Device,DeviceResource{key<SchemaId>("visionpro.modbus.tcp"),
        take(communication_config("127.0.0.1",1235,1,CommunicationSettings{false,false},addresses))}}};
    QTemporaryDir scratch;
    const auto package = std::filesystem::path(scratch.path().toStdU16String());
    take(write_new_solution(package,draft));
    const auto registry = take(app::make_production_tool_registry());
    EditorWindow window(draft,registry);
    window.show();
    window.open_document(package);
    QTRY_VERIFY(!window.file_busy());
    action(window,"communicationManagement").trigger();
    auto* resources = window.findChild<QDialog*>("communicationManagementDialog");
    QVERIFY(resources);
    auto* events = resources->findChild<QToolButton*>("manageCommunicationEvents");
    QVERIFY(events);
    events->click();
    auto* list = resources->findChild<QWidget*>("communicationEventsPage");
    QVERIFY(list && list->isVisible());
    auto* add = list->findChild<QAction*>("addAdvancedCommunicationEvent");
    auto* edit = list->findChild<QAction*>("editCommunicationEvent");
    auto* event_rows = list->findChild<QTableWidget*>("communicationEventList");
    auto* start = list->findChild<QPushButton*>("startCommunicationEvents");
    QVERIFY(add && edit && event_rows && start && !start->isEnabled());
    for (const bool is_plc : {false,true}) {
        QVERIFY(submit_dialog(*add,[&](QDialog& form,QPushButton&) {
            auto* device = form.findChild<QComboBox*>("eventSourceDevice");
            auto* targets = form.findChild<QTableWidget*>("eventFlowTargets");
            if (!device || !targets || targets->rowCount() != 1) { return false; }
            form.findChild<QLineEdit*>("eventRuleName")->setText(is_plc ? "PLC event" : "TCP event");
            device->setCurrentIndex(device->findData(QString::fromStdString((is_plc ? plc : tcp).to_string())));
            form.findChild<QCheckBox*>("eventExactMatch")->click();
            form.findChild<QCheckBox*>("eventReplyEnabled")->click();
            qobject_cast<QCheckBox*>(targets->cellWidget(0,0))->click();
            auto* input = qobject_cast<QComboBox*>(targets->cellWidget(0,1));
            const int index = input->findData(is_plc ? "delta" : "packet");
            if (index < 0 || input->findData(is_plc ? "packet" : "delta") >= 0) { return false; }
            input->setCurrentIndex(index);
            if (is_plc) {
                auto* polling = form.findChild<QComboBox*>("eventPollAddress");
                auto* replies = form.findChild<QComboBox*>("eventReplyAddress");
                if (polling->count() != 1 || replies->count() != 1 || !replies->isVisible()) { return false; }
                form.findChild<QSpinBox*>("eventMatchRegister")->setValue(7);
                form.findChild<QSpinBox*>("eventReplyValue")->setValue(19);
            } else {
                form.findChild<QPlainTextEdit*>("eventMatchBytes")->setPlainText("00 FF");
                form.findChild<QPlainTextEdit*>("eventReplyBytes")->setPlainText("41 0D");
            }
            return true;
        }));
    }
    QCOMPARE(event_rows->rowCount(), 2);
    event_rows->setCurrentCell(1,0);
    QVERIFY(submit_dialog(*edit,[](QDialog& form,QPushButton&) {
        auto* enabled = form.findChild<QCheckBox*>("eventRuleEnabled");
        if (!enabled || !enabled->isChecked() || form.findChild<QSpinBox*>("eventReplyValue")->value()!=19) { return false; }
        enabled->setChecked(false);
        return true;
    }));
    auto* address = list->findChild<QComboBox*>("eventPollAddress");
    QVERIFY(address && address->currentText().contains("触发字"));
    const auto& saved_plc = window.draft().communication_events.back();
    QVERIFY(saved_plc.reply && std::get<PlcEventReply>(*saved_plc.reply).address == write);
    QVERIFY(communication_screenshot(*resources, "event-plc.png"));
    auto* overview = resources->findChild<QToolButton*>("manageCommunicationDevices");
    QVERIFY(overview);
    overview->click();
    auto* devices = resources->findChild<QTreeWidget*>("solutionResourceTree");
    auto* plc_row = devices->findItems("PLC",Qt::MatchExactly | Qt::MatchRecursive).value(0);
    QVERIFY(plc_row && plc_row->text(3).contains("接收事件 / PLC event"));
    devices->setCurrentItem(plc_row);
    bool protected_refs{};
    QTimer::singleShot(0,resources,[&] {
        auto* form = qobject_cast<QDialog*>(QApplication::activeModalWidget());
        if (!form) { return; }
        const auto close = qScopeGuard([&] { form->reject(); });
        auto* addresses = form->findChild<QTableWidget*>("plcAddressTable");
        auto* remove = form->findChild<QPushButton*>("removePlcAddress");
        if (!addresses || !remove || addresses->rowCount()!=2) { return; }
        addresses->setCurrentCell(0,0);
        if (remove->isEnabled() || qobject_cast<QCheckBox*>(addresses->cellWidget(0,5))->isEnabled() ||
            !addresses->item(0,4)->text().contains("PLC event")) { return; }
        addresses->setCurrentCell(1,0);
        protected_refs = !remove->isEnabled() && addresses->item(1,4)->text().contains("回复");
    });
    resources->findChild<QPushButton*>("editResourceDefinition")->click();
    QVERIFY(protected_refs);
    resources->close();
    auto* controller = window.findChild<RunController*>();
    QVERIFY(!controller->communication_events_running());
    const auto& rules = window.draft().communication_events;
    QCOMPARE(rules.size(),std::size_t{2});
    QVERIFY(rules.front().targets.front().input == packet && rules.back().targets.front().input == delta);
    QVERIFY(std::get<TcpFrameEvent>(rules.front().source).equals == std::vector<std::uint8_t>({0,255}));
    QVERIFY(std::get<TcpEventReply>(*rules.front().reply).bytes == std::vector<std::uint8_t>({65,13}));
    QVERIFY((std::get<PlcPollEvent>(rules.back().source) == PlcPollEvent{read,7}));
    QVERIFY((std::get<PlcEventReply>(*rules.back().reply) == PlcEventReply{write,19}));
    QVERIFY(!rules.back().enabled);
    scene(window).undoStack().undo();
    QVERIFY(window.draft().communication_events.back().enabled);
    scene(window).undoStack().redo();
    window.save_document();
    QTRY_VERIFY(!window.file_busy() && scene(window).undoStack().isClean());
    QVERIFY(take(load_solution(package,registry)).solution().communication_events == window.draft().communication_events);
    QVERIFY(!controller->communication_events_running());
}

void DeviceEditorTests::saves_explicit_receive_delimiters_and_plc_polling()
{
    using namespace infrastructure;
    const std::string tcp = "visionpro.tcp", plc = "visionpro.modbus.tcp";
    auto draft = editor_fixture();
    const std::vector<PlcAddressItem> rows{
        {id<PlcAddressId>('1'), "读一", PlcFunction::ReadHolding, 16},
        {id<PlcAddressId>('2'), "读二", PlcFunction::ReadHolding, 17},
        {id<PlcAddressId>('3'), "写一", PlcFunction::WriteSingle, 18}};
    draft.resources = {
        {id<ResourceId>('1'), "TCP", ResourceKind::Device, DeviceResource{key<SchemaId>(tcp), take(communication_config("127.0.0.1", 1234, 1,CommunicationSettings{},{},{},{},TcpReceiveMode::ReadChunk))}},
        {id<ResourceId>('2'), "PLC", ResourceKind::Device, DeviceResource{key<SchemaId>(plc), take(communication_config("127.0.0.1", 1235, 1, CommunicationSettings{}, rows))}}};
    std::optional<ResourceDefinition> edited;
    auto change = [&](const ResourceDefinition& original, auto fill) {
        QAction edit;
        QObject::connect(&edit, &QAction::triggered, [&] {
            const auto adapter = std::get<DeviceResource>(original.location).adapter.text();
            edited = edit_endpoint(nullptr, adapter, &original, &draft);
        });
        return submit_dialog(edit, fill);
    };
    auto& tcp_device = draft.resources.front();
    QVERIFY(change(tcp_device, [](QDialog& dialog, QPushButton&) {
        auto* delimiter = dialog.findChild<QComboBox*>("tcpReceiveDelimiter");
        return delimiter && delimiter->count() == 5 && delimiter->currentIndex() == 0;
    }));
    QVERIFY(edited && std::get<DeviceResource>(edited->location) == std::get<DeviceResource>(tcp_device.location));
    const std::vector<std::vector<std::uint8_t>> endings{{13}, {10}, {13,10}, {0,255,65}};
    for (int i = 1; i <= 4; ++i) {
        QVERIFY(change(tcp_device, [i](QDialog& dialog, QPushButton& okay) {
            auto* delimiter = dialog.findChild<QComboBox*>("tcpReceiveDelimiter");
            auto* custom = dialog.findChild<QLineEdit*>("tcpDelimiterBytes");
            if (!delimiter || !custom) { return false; }
            delimiter->setCurrentIndex(i);
            if (i != 4) { return !custom->isVisible(); }
            custom->setText("0 G1");
            okay.click();
            auto* error = dialog.findChild<QLabel*>("endpointError");
            if (!dialog.isVisible() || !custom->isVisible() || !error || !error->isVisible()) { return false; }
            custom->setText("00 ff 41");
            return true;
        }));
        QVERIFY(edited && edited->id == tcp_device.id);
        const auto endpoint = take(communication_endpoint(*edited));
        QVERIFY(endpoint.settings && endpoint.receive_delimiter && *endpoint.receive_delimiter == endings[i-1]);
        tcp_device = *edited;
    }
    QVERIFY(change(tcp_device, [](QDialog& dialog, QPushButton&) {
        auto* mode = dialog.findChild<QComboBox*>("tcpReceiveDelimiter");
        if (!mode) return false;
        mode->setCurrentIndex(0);
        return true;
    }));
    QVERIFY(edited && take(communication_endpoint(*edited)).receive_mode == TcpReceiveMode::ReadChunk);
    auto& plc_device = draft.resources.back();
    QVERIFY(change(plc_device, [](QDialog& dialog, QPushButton&) {
        const auto* interval = dialog.findChild<QSpinBox*>("plcPollInterval");
        auto* table = dialog.findChild<QTableWidget*>("plcAddressTable");
        return table && interval && !interval->value() && !qobject_cast<QCheckBox*>(table->cellWidget(0,5))->isChecked()
            && !qobject_cast<QCheckBox*>(table->cellWidget(0,6))->isEnabled() && !qobject_cast<QCheckBox*>(table->cellWidget(2,5))->isEnabled();
    }));
    QVERIFY(edited && std::get<DeviceResource>(edited->location) == std::get<DeviceResource>(plc_device.location));
    QVERIFY(change(plc_device, [](QDialog& dialog, QPushButton&) {
        auto* interval = dialog.findChild<QSpinBox*>("plcPollInterval");
        auto* table = dialog.findChild<QTableWidget*>("plcAddressTable");
        if (!interval || !table) { return false; }
        auto* dedup = qobject_cast<QCheckBox*>(table->cellWidget(0,6));
        qobject_cast<QCheckBox*>(table->cellWidget(0,5))->click();
        if (!dedup->isEnabled() || !interval->value()) { return false; }
        qobject_cast<QCheckBox*>(table->cellWidget(1,5))->click();
        interval->setValue(325);
        qobject_cast<QSpinBox*>(table->cellWidget(1,7))->setValue(2);
        dedup->click();
        return true;
    }));
    QVERIFY(edited && edited->id == plc_device.id);
    plc_device = *edited;
    QTemporaryDir scratch;
    QVERIFY(scratch.isValid());
    const auto package = std::filesystem::path(scratch.path().toStdU16String());
    take(write_new_solution(package, draft));
    const auto reopened = take(load_solution(package, take(app::make_production_tool_registry())));
    const auto actual_tcp = take(communication_endpoint(reopened.solution().resources.front()));
    const auto actual_plc = take(communication_endpoint(reopened.solution().resources.back()));
    QVERIFY(actual_tcp.receive_delimiter && *actual_tcp.receive_delimiter == endings.back());
    QVERIFY(actual_plc.settings == CommunicationSettings{} && actual_plc.addresses && actual_plc.poll_interval_ms == 325);
    auto expected = rows;
    expected[0].poll_interval_ms = expected[1].poll_interval_ms = 325;
    expected[0].suppress_duplicates = true;
    expected[1].quantity = 2;
    QVERIFY(*actual_plc.addresses == expected);
    QVERIFY(change(reopened.solution().resources.front(), [](QDialog& dialog, QPushButton&) {
        auto* delimiter = dialog.findChild<QComboBox*>("tcpReceiveDelimiter");
        auto* custom = dialog.findChild<QLineEdit*>("tcpDelimiterBytes");
        return delimiter && delimiter->currentIndex() == 4 && custom && custom->text() == "00 FF 41";
    }));
    QVERIFY(change(reopened.solution().resources.back(), [](QDialog& dialog, QPushButton&) {
        auto* table = dialog.findChild<QTableWidget*>("plcAddressTable");
        auto* interval = dialog.findChild<QSpinBox*>("plcPollInterval");
        if (!table || !interval || interval->value() != 325) { return false; }
        for (int row : {0,1}) { qobject_cast<QCheckBox*>(table->cellWidget(row,5))->click(); }
        return interval->value() == 325 && !qobject_cast<QCheckBox*>(table->cellWidget(0,6))->isChecked();
    }));
    const auto preset = take(communication_endpoint(*edited));
    auto unpolled = rows;
    unpolled[1].quantity = 2;
    QVERIFY(preset.poll_interval_ms == 325 && *preset.addresses == unpolled);
}

void DeviceEditorTests::preserves_endpoint_connection_settings()
{
    const auto legacy = ResourceDefinition{id<ResourceId>(), "Legacy PLC", ResourceKind::Device,
        DeviceResource{key<SchemaId>("visionpro.modbus.tcp"), take(infrastructure::communication_config("127.0.0.1", 502, 1, std::nullopt))}};
    const ResourceDefinition* original{};
    std::optional<ResourceDefinition> edited;
    QAction edit;
    QObject::connect(&edit, &QAction::triggered, [&] { edited = edit_endpoint(nullptr, "visionpro.modbus.tcp", original); });
    auto submit = [&](auto change) {
        return submit_dialog(edit, [&](QDialog& dialog, QPushButton&) {
            auto* enabled = dialog.findChild<QCheckBox*>(QStringLiteral("endpointEnabled"));
            auto* reconnect = dialog.findChild<QCheckBox*>(QStringLiteral("endpointAutoReconnect"));
            return enabled && reconnect && change(*enabled, *reconnect);
        });
    };
    // New devices are managed. The disabled preference must survive a subsequent edit.
    QVERIFY(submit([](auto& enabled, auto& reconnect) {
        if (!enabled.isChecked() || !reconnect.isChecked()) { return false; }
        reconnect.setChecked(false);
        enabled.setChecked(false);
        return !reconnect.isEnabled();
    }));
    QVERIFY(edited.has_value());
    const auto disabled = *edited;
    original = &disabled;
    QVERIFY(submit([](auto& enabled, auto& reconnect) {
        return enabled.isVisible() && !enabled.isChecked() && !reconnect.isChecked();
    }));
    QVERIFY(edited && edited->id == disabled.id);
    const auto saved = take(infrastructure::communication_endpoint(*edited));
    QVERIFY(saved.settings && !saved.settings->enabled && !saved.settings->auto_reconnect);

    original = &legacy;
    QVERIFY(submit([](auto& enabled, auto& reconnect) {
        return enabled.isVisible() && enabled.isChecked() && reconnect.isVisible() && reconnect.isChecked();
    }));
    QVERIFY(edited && edited->id == legacy.id);
    const auto upgraded = take(infrastructure::communication_endpoint(*edited));
    QVERIFY(upgraded.settings && upgraded.settings->enabled && upgraded.settings->auto_reconnect);
}

void DeviceEditorTests::browses_resource_definitions_and_edits_an_endpoint()
{
    auto draft = editor_fixture();
    const auto plc = id<ResourceId>('2');
    draft.resources = {
        {id<ResourceId>(), "Inspection camera", ResourceKind::Device,
            DeviceResource{key<SchemaId>("visionpro.camera.simulated"), take(infrastructure::camera_device_config("SIM-001"))}},
        {plc, "Fixture PLC", ResourceKind::Device, DeviceResource{key<SchemaId>("visionpro.modbus.tcp"),
            take(infrastructure::communication_config("127.0.0.1", 502, 1))}}};
    draft.variables = {{id<VariableId>(), "Batch size", DataType::integer(), ConfigValue::integer(7)}};
    EditorWindow window(draft, take(app::make_production_tool_registry()));
    window.show();
    auto& controller = *window.findChild<RunController*>();
    auto& undo = scene(window).undoStack();
    const auto before = infrastructure::simulated_camera()->connection_counts();
    action(window, "solutionResources").trigger();
    auto* dialog = window.findChild<QDialog*>(QStringLiteral("solutionResourcesDialog"));
    QVERIFY(dialog && dialog->isVisible());
    auto* tree = dialog->findChild<QTreeWidget*>(QStringLiteral("solutionResourceTree"));
    auto* edit = dialog->findChild<QPushButton*>(QStringLiteral("editResourceDefinition"));
    auto* connect = dialog->findChild<QPushButton*>(QStringLiteral("connectSolutionDevice"));
    auto* disconnect = dialog->findChild<QPushButton*>(QStringLiteral("disconnectSolutionDevice"));
    QVERIFY(connect && disconnect);
    auto find = [&](const QString& name) {
        return tree->findItems(name, Qt::MatchExactly | Qt::MatchRecursive).value(0);
    };
    QVERIFY(dialog->findChild<QLabel*>(QStringLiteral("resourceSession"))->text().contains(QStringLiteral("尚无活动运行快照")));
    auto* variable = find(QStringLiteral("Batch size"));
    QVERIFY(variable && variable->text(1).contains(QStringLiteral("7")));
    tree->setCurrentItem(variable);
    QVERIFY(!edit->isEnabled());
    QVERIFY(!connect->isEnabled() && !disconnect->isEnabled());
    auto* camera = find(QStringLiteral("1 Inspection camera"));
    QVERIFY(camera && camera->text(1).contains(QStringLiteral("SIM-001")));
    tree->setCurrentItem(camera);
    QVERIFY(!edit->isEnabled());
    QVERIFY(!connect->isEnabled() && !disconnect->isEnabled());
    for (auto* item : dialog->findChildren<QAction*>()) {
        QVERIFY(!item->text().contains(QStringLiteral("相机")));
    }
    auto* endpoint = find(QStringLiteral("Fixture PLC"));
    QVERIFY(endpoint && endpoint->text(1).contains(QStringLiteral("127.0.0.1:502")));
    tree->setCurrentItem(endpoint);
    QVERIFY(edit->isEnabled());
    QVERIFY(!connect->isEnabled() && !disconnect->isEnabled());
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
    QVERIFY(!controller.existing_device_manager() && !controller.has_session_work());
    const auto after = infrastructure::simulated_camera()->connection_counts();
    QVERIFY(after.opens == before.opens && after.closes == before.closes);
}

void DeviceEditorTests::opens_communication_management_at_the_bound_device()
{
    using namespace infrastructure;
    const auto tcp = id<ResourceId>('1'), plc = id<ResourceId>('2');
    const auto tcp_send = id<SendDefinitionId>('1'), plc_send = id<SendDefinitionId>('2');
    const PlcAddressItem plc_address{id<PlcAddressId>(), "写结果", PlcFunction::WriteSingle, 16};
    auto draft = editor_fixture();
    draft.resources = {
        {tcp, "Shared device", ResourceKind::Device, DeviceResource{key<SchemaId>("visionpro.tcp"),
            offline_tcp_config(1744)}},
        {plc, "Shared device", ResourceKind::Device, DeviceResource{key<SchemaId>("visionpro.modbus.tcp"),
            take(communication_config("127.0.0.1", 1745, 12, CommunicationSettings{false, false}, std::vector{plc_address}))}},
        {id<ResourceId>('3'), "Camera", ResourceKind::Device, DeviceResource{key<SchemaId>("visionpro.camera.simulated"),
            take(camera_device_config("SIM-001"))}}};
    draft.send_definitions = {{tcp_send, "TCP 正文", tcp, "OK"},
        {plc_send, "PLC 寄存器", plc, "{value:int}", plc_address.id}};
    const auto node = [](char suffix, std::string name, SendDefinitionId device) {
        return Node{id<NodeId>(suffix), std::move(name), ToolConfiguration{key<ToolTypeId>("visionpro.communication.send_data"), 1, {}, device}};
    };
    auto& flow = draft.workflows.front();
    flow.nodes = {node('1', "Send TCP", tcp_send), node('2', "Second TCP", tcp_send), node('3', "Send PLC", plc_send)};
    flow.control_links.clear();
    flow.entries = {flow.nodes.front().id};
    EditorWindow window(draft, take(app::make_production_tool_registry()));
    window.show();
    auto& controller = *window.findChild<RunController*>();
    auto& menu = action(window, "communicationManagement");
    menu.trigger();
    QPointer<QDialog> dialog = window.findChild<QDialog*>("communicationManagementDialog");
    QVERIFY(dialog && dialog->isVisible() && dialog->windowTitle().contains(QStringLiteral("通信管理")));
    auto* tree = dialog->findChild<QTreeWidget*>("solutionResourceTree");
    QCOMPARE(tree->findItems(QStringLiteral("Shared device"), Qt::MatchExactly | Qt::MatchRecursive).size(), 2);
    QVERIFY(tree->findItems(QStringLiteral("Camera"), Qt::MatchExactly | Qt::MatchRecursive).isEmpty());
    dialog->close();
    QTRY_VERIFY(!dialog);
    for (const auto& definition : flow.nodes) {
        QVERIFY(scene(window).reveal_node(definition.id));
        action(window, "showProperties").trigger();
        QPushButton* jump{};
        QVERIFY(QTest::qWaitFor([&] {
            const auto buttons = window.findChildren<QPushButton*>();
            const auto found = std::ranges::find_if(buttons, [](const QPushButton* button) {
                return button->isVisible() && button->text() == QStringLiteral("打开关联设备…");
            });
            if (found == buttons.end()) return false;
            jump = *found;
            return true;
        }, 2000));
        jump->click();
        dialog = window.findChild<QDialog*>("communicationManagementDialog");
        QVERIFY(dialog && dialog->isVisible());
        tree = dialog->findChild<QTreeWidget*>("solutionResourceTree");
        const auto resource = std::get<ToolConfiguration>(definition.configuration).send_definition == tcp_send ? tcp : plc;
        const auto selected_id = QString::fromStdString(resource.to_string());
        QVERIFY(tree->currentItem() && tree->currentItem()->toolTip(0) == selected_id);
        if (resource == tcp) {
            QVERIFY(tree->currentItem()->text(3).contains("Send") && tree->currentItem()->text(3).contains("Second TCP"));
            if (definition.id == flow.nodes.front().id) {
                QVERIFY(scene(window).edit_draft(QStringLiteral("重命名通信设备"), [&](Solution& edited) -> Result<std::monostate> {
                    edited.resources.front().name = "Line TCP";
                    return std::monostate{};
                }));
            }
            menu.trigger();
            QVERIFY(window.findChild<QDialog*>("communicationManagementDialog") == dialog);
            QVERIFY(tree->currentItem() && tree->currentItem()->toolTip(0) == selected_id && tree->currentItem()->text(0) == "Line TCP");
        }
        dialog->close();
        QTRY_VERIFY(!dialog);
    }
    QVERIFY(!controller.existing_device_manager() && !controller.has_session_work());
}

void DeviceEditorTests::edits_plc_addresses_and_rebinds_by_id()
{
    using namespace infrastructure;
    auto draft = editor_fixture();
    const auto plc = id<ResourceId>();
    const auto write = id<PlcAddressId>('1'), read = id<PlcAddressId>('2');
    const std::vector<PlcAddressItem> original{{write, "原名称", PlcFunction::WriteSingle, 16, 200},
        {read, "只供读取", PlcFunction::ReadHolding, 17}};
    draft.resources = {{plc, "PLC", ResourceKind::Device, DeviceResource{key<SchemaId>("visionpro.modbus.tcp"),
        take(communication_config("127.0.0.1", 1752, 1, CommunicationSettings{false, false}, original))}}};
    draft.send_definitions = {{id<SendDefinitionId>(), "写入温度", plc, "{value:int}", write}};
    auto conflict = draft;
    conflict.send_definitions.front().address = read;
    const auto invalid = validate_send_addresses(conflict);
    QVERIFY(std::holds_alternative<Diagnostic>(invalid));
    QCOMPARE(std::get<Diagnostic>(invalid).location.resource, std::optional{plc});
    const auto registry = take(app::make_production_tool_registry());
    QTemporaryDir scratch;
    QVERIFY(scratch.isValid());
    const auto package = std::filesystem::path(scratch.path().toStdU16String());
    take(write_new_solution(package, draft));
    EditorWindow window(draft, registry);
    window.show();
    window.open_document(package);
    QTRY_VERIFY(!window.file_busy());
    action(window, "communicationManagement").trigger();
    QPointer<QDialog> manager = window.findChild<QDialog*>("communicationManagementDialog");
    QVERIFY(manager);
    auto* tree = manager->findChild<QTreeWidget*>("solutionResourceTree");
    auto* edit = manager->findChild<QPushButton*>("editResourceDefinition");
    tree->setCurrentItem(tree->findItems("PLC", Qt::MatchExactly | Qt::MatchRecursive).value(0));
    bool inspected{};
    QTimer::singleShot(0, manager, [&] {
        auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
        if (!dialog) { return; }
        auto* table = dialog->findChild<QTableWidget*>("plcAddressTable");
        auto* add = dialog->findChild<QPushButton*>("addPlcAddress");
        auto* remove = dialog->findChild<QPushButton*>("removePlcAddress");
        if (!table || table->rowCount() != 2 || !add || !remove) { dialog->reject(); return; }
        table->setCurrentCell(0, 0);
        if (remove->isEnabled() || table->cellWidget(0,7)->isEnabled() ||
            !table->item(0, 4)->text().contains(QStringLiteral("发送定义 / 写入温度"))) { dialog->reject(); return; }
        table->item(0, 0)->setText(QStringLiteral("温度"));
        add->click();
        if (table->rowCount() != 3) { dialog->reject(); return; }
        table->item(2, 0)->setText(QStringLiteral("温度"));
        auto* function = qobject_cast<QComboBox*>(table->cellWidget(2, 1));
        function->setCurrentIndex(function->findData(int(PlcFunction::WriteSingle)));
        qobject_cast<QSpinBox*>(table->cellWidget(2, 2))->setValue(42);
        dialog->findChild<QDialogButtonBox*>()->button(QDialogButtonBox::Ok)->click();
        inspected = dialog->result() == QDialog::Accepted;
        if (!inspected) { dialog->reject(); }
    });
    edit->click();
    QVERIFY(inspected);
    const auto table = take(communication_endpoint(window.draft().resources.front())).addresses.value();
    QCOMPARE(table.size(), 3u);
    QVERIFY(table[0].id == write && table[0].address == 16 && table[0].response_timeout_ms == 200);
    QVERIFY(table[2].id != write && table[0].name == table[2].name && table[2].address == 42);
    const auto selected = [](const Solution& model) { return model.send_definitions.front().address; };
    QVERIFY(selected(window.draft()) == write);
    auto* definitions = manager->findChild<QToolButton*>("manageCommunicationSends");
    QVERIFY(definitions);
    definitions->click();
    auto* page = manager->findChild<QWidget*>("communicationSendsPage");
    QVERIFY(page && page->isVisible());
    auto* addresses = page->findChild<QComboBox*>("sendDefinitionAddress");
    auto* apply = page->findChild<QPushButton*>("applySendDefinition");
    const auto next = QString::fromStdString(table[2].id.to_string());
    QVERIFY(addresses && addresses->isVisible() && apply);
    QCOMPARE(addresses->currentData().toString(), QString::fromStdString(write.to_string()));
    QCOMPARE(addresses->count(), 2);
    QVERIFY(addresses->findData(next) >= 0);
    addresses->setCurrentIndex(addresses->findData(next));
    apply->click();
    QVERIFY(selected(window.draft()) == table[2].id);
    manager->close();
    QTRY_VERIFY(!manager);
    window.save_document();
    QTRY_VERIFY(!window.file_busy() && scene(window).undoStack().isClean());
    const auto reopened = take(load_solution(package, registry));
    QVERIFY(take(communication_endpoint(reopened.solution().resources.front())).addresses.value() == table);
    QVERIFY(selected(reopened.solution()) == table[2].id);
    auto* controller = window.findChild<RunController*>();
    QVERIFY(controller->existing_device_manager() && !controller->communication_events_running());
    QVERIFY(controller->existing_device_manager()->output_status().sent == 0);
}

void DeviceEditorTests::camera_order_follows_solution_and_legacy_references()
{
    using namespace infrastructure;
    const auto camera = id<ResourceId>('3');
    const auto a = id<WorkflowId>('a'), b = id<WorkflowId>('b');
    const auto image = key<InputId>("image"), frame = key<InputId>("frame");
    const auto pixels = key<CoordinateSystemId>("camera");
    const auto flow = [&](WorkflowId id, const char* name) {
        Workflow value{id, name, {key<SchemaId>(name), 1, {{image, "图像", DataType::image()}, {frame, "序号", DataType::integer()}}}};
        value.trigger = WorkflowTrigger{TriggerMode::External, key<SchemaId>("route.source"), frame, 0,
            CameraTriggerBinding{camera, image, pixels, CameraMode::Hardware, 100}};
        return value;
    };
    Solution draft{id<SolutionId>(), "离线编辑", 1, 1, {flow(a, "route.a"), flow(b, "route.b")},
        {{camera, "模拟站相机", ResourceKind::Device, DeviceResource{key<SchemaId>("visionpro.camera.simulated"), take(camera_device_config("SIM-001"))}}}};
    draft.coordinates.push_back({pixels, CoordinateKind::Image, MeasurementUnit::Pixel, {0, 0}, {1, 0}, {0, -1}, Handedness::LeftHanded});
    const auto before = simulated_camera()->connection_counts();
    EditorWindow window(draft, take(app::make_production_tool_registry()));
    window.show();
    action(window, "globalCameraManagement").trigger();
    auto* manager = window.findChild<QDialog*>("cameraManagementDialog");
    QVERIFY(manager);
    auto* list = manager->findChild<QListWidget*>("cameraDeviceList");
    QVERIFY(list && list->count() == 1);
    QCOMPARE(list->item(0)->data(Qt::UserRole).toString(), QString::fromStdString(camera.to_string()));
    for (const auto* obsolete : {"manageCameraTriggerRoute", "armedCameraWorkflows", "disarmCameraWorkflow",
            "locateArmedCameraWorkflow", "cameraTestShot", "cameraMulticastAddress", "cameraMulticastPort",
            "cameraAccessRole", "cameraAdapter", "newTriggerCameraDevice"}) {
        QVERIFY2(!window.findChild<QObject*>(QString::fromLatin1(obsolete)), obsolete);
    }
    for (const auto* command : window.findChildren<QAction*>()) {
        for (const auto& legacy : {QStringLiteral("试拍"), QStringLiteral("已布防"), QStringLiteral("撤防"),
                QStringLiteral("硬触发顺序"), QStringLiteral("组播设置")}) {
            QVERIFY2(!command->text().contains(legacy) && !command->toolTip().contains(legacy),
                qPrintable(command->objectName()));
        }
    }
    const auto registry = take(app::make_production_tool_registry());
    for (const auto legacy : {false, true}) {
        auto execution = window.draft();
        if (legacy) execution.camera_trigger_routes = {{camera, {b, a}}};
        take(derive_camera_triggers(execution, registry));
        const std::vector<CameraTriggerRoute> expected{{camera, {a, b}}};
        QVERIFY(execution.camera_trigger_routes == expected);
        QVERIFY(window.draft().camera_trigger_routes.empty());
    }
    const auto after = simulated_camera()->connection_counts();
    QVERIFY(after.opens == before.opens && after.closes == before.closes);
}

void DeviceEditorTests::previews_and_applies_only_equivalent_camera_settings()
{
    using namespace infrastructure;
    auto draft = editor_fixture();
    const auto pixels = key<CoordinateSystemId>("visionpro.image.pixels");
    const auto first = id<ResourceId>('1'), second = id<ResourceId>('2');
    const auto camera = [](ResourceId id, const char* name, const char* serial) {
        return ResourceDefinition{id, name, ResourceKind::Device, DeviceResource{key<SchemaId>("visionpro.camera.simulated"),
            take(camera_device_config(serial))}};
    };
    draft.resources = {camera(first, "可迁移相机", "SIM-001"), camera(second, "冲突相机", "SIM-002")};
    std::vector<EnumMember> choices;
    for (auto mode : {"Single", "Continuous", "Software", "Hardware"}) { choices.push_back({key<EnumMemberId>(mode), mode}); }
    const auto modes = take(DataType::enumeration(key<SchemaId>("visionpro.camera.acquire.mode"), 1, choices));
    const auto node = [&](char suffix, const char* name, ResourceId device, const char* mode, int ms) {
        return Node{id<NodeId>(suffix), name, ToolConfiguration{key<ToolTypeId>("visionpro.camera.acquire"), 1},
            {{key<ParameterId>("mode"), {take(ConfigValue::enumeration(modes, key<EnumMemberId>(mode)))}},
             {key<ParameterId>("frame_origin"), {take(ConfigValue::point2d({pixels, MeasurementUnit::Pixel, 0, 0}))}},
             {key<ParameterId>("timeout_ms"), {ConfigValue::integer(ms)}}},
            {{key<SchemaId>("camera"), {device, ResourceKind::Device, {}}}}};
    };
    auto& flow = draft.workflows.front();
    flow.name = "检验流程";
    flow.nodes = {node('1', "单工位", first, "Software", 1500),
        node('2', "入口采图", second, "Hardware", 3000), node('3', "出口采图", second, "Single", 1000)};
    flow.control_links.clear();
    flow.entries = {flow.nodes.front().id};
    const auto settings = [](const Solution& model, std::size_t index) -> const ConfigValue& {
        return std::get<DeviceResource>(model.resources.at(index).location).configuration;
    };
    const auto unchanged = [&](const Solution& current, std::size_t index) {
        const auto& actual = current.workflows.front().nodes.at(index);
        const auto& original = flow.nodes.at(index);
        if (std::get<ToolConfiguration>(actual.configuration).type != std::get<ToolConfiguration>(original.configuration).type
            || actual.bindings.size() != original.bindings.size()) { return false; }
        for (const auto& b : original.bindings) {
            const auto found = std::ranges::find(actual.bindings, b.target, &Binding::target);
            if (found == actual.bindings.end() || found->sources.size() != 1
                || std::get<ConfigValue>(found->sources.front()) != std::get<ConfigValue>(b.sources.front())) { return false; }
        }
        return true;
    };
    EditorWindow window(draft, take(app::make_production_tool_registry()));
    window.show();
    action(window, "solutionResources").trigger();
    auto* manager = window.findChild<QDialog*>("solutionResourcesDialog");
    QVERIFY(manager);
    auto* review = manager->findChild<QPushButton*>("reviewDeviceMigration");
    QVERIFY(review);
    const auto preview = [&](bool commit) {
        bool verified{};
        QTimer::singleShot(0, manager, [&] {
            auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
            if (!dialog) { return; }
            auto* list = dialog->findChild<QTreeWidget*>("deviceMigrationDetails");
            auto* apply = dialog->findChild<QPushButton*>("applyDeviceMigration");
            bool source_a{}, source_b{}, convertible{};
            for (int i = 0; list && i < list->topLevelItemCount(); ++i) {
                auto* row = list->topLevelItem(i);
                if (row->text(1) == QStringLiteral("可迁移相机") && row->text(0) == QStringLiteral("可迁移")) { convertible = true; }
                if (row->text(1) != QStringLiteral("冲突相机") || row->text(0) != QStringLiteral("待处理")) { continue; }
                source_a |= row->text(2).contains(QStringLiteral("入口采图")) && row->text(3).contains(QStringLiteral("硬触发")) && row->text(3).contains("3000");
                source_b |= row->text(2).contains(QStringLiteral("出口采图")) && row->text(3).contains(QStringLiteral("单次采集")) && row->text(3).contains("1000");
            }
            verified = dialog->objectName() == "deviceMigrationPreview" && source_a && source_b && convertible && apply && apply->isEnabled()
                && settings(window.draft(), 0) == settings(draft, 0) && settings(window.draft(), 1) == settings(draft, 1);
            if (verified && commit) { apply->click(); }
            else { dialog->reject(); }
        });
        review->click();
        return verified;
    };
    auto& undo = scene(window).undoStack();
    QVERIFY(preview(false));
    QVERIFY(undo.isClean() && unchanged(window.draft(), 0));
    QVERIFY(preview(true));
    const auto& edited = window.draft();
    const auto accepted = take(camera_acquisition_settings(edited.resources.front()));
    QVERIFY(accepted && accepted->mode == CameraMode::Software && accepted->timeout.count() == 1500);
    QCOMPARE(edited.resources.front().id, first);
    const auto& migrated = edited.workflows.front().nodes.front();
    QCOMPARE(std::get<ToolConfiguration>(migrated.configuration).type.text(), std::string_view("visionpro.image.source"));
    QVERIFY(std::ranges::none_of(migrated.bindings, [](const auto& binding) {
        const auto* parameter = std::get_if<ParameterId>(&binding.target);
        return parameter && (parameter->text() == "mode" || parameter->text() == "timeout_ms");
    }));
    QVERIFY(settings(edited, 1) == settings(draft, 1) && unchanged(edited, 1) && unchanged(edited, 2));
    // The other two legacy nodes intentionally conflict and cannot be
    // activated. Carry only the successfully migrated pair into execution.
    auto runnable = take(make_empty_solution("迁移后取图"));
    runnable.resources.push_back(edited.resources.front());
    runnable.resources.front().camera_id = 1;
    auto& active = runnable.workflows.front();
    active.nodes.push_back(migrated);
    active.entries = {migrated.id};
    QCOMPARE(undo.count(), 1);
    undo.undo();
    QVERIFY(undo.isClean() && settings(window.draft(), 0) == settings(draft, 0) && unchanged(window.draft(), 0));
    QVERIFY(!window.findChild<RunController*>()->existing_device_manager());
    manager->close();
    window.close();

    const auto device = simulated_camera();
    const auto before = device->connection_counts();
    EditorWindow station(runnable, take(app::make_production_tool_registry()));
    station.show();
    auto* controller = station.findChild<RunController*>();
    QVERIFY(controller && scene(station).select_workflow(active.id));
    action(station, "globalCameraManagement").trigger();
    QPointer<QDialog> cameras = station.findChild<QDialog*>("cameraManagementDialog");
    QVERIFY(cameras);
    auto* selection = cameras->findChild<QComboBox*>("cameraSelection");
    auto* live = cameras->findChild<QPushButton*>("cameraLivePreview");
    QVERIFY(selection && live);
    QTRY_VERIFY(selection->isEnabled() && selection->findText("SIM-001") > 0);
    selection->setCurrentIndex(selection->findText("SIM-001"));
    emit selection->activated(selection->currentIndex());
    QTRY_VERIFY(live->isEnabled());
    live->click();
    auto* frame = cameras->findChild<QLabel*>("cameraPreviewImage");
    QTRY_VERIFY(frame && !frame->pixmap().isNull());
    QCOMPARE(device->connection_counts().software_triggers, before.software_triggers);
    cameras->accept();
    QTRY_VERIFY(!cameras);
    QVERIFY(controller->runs().empty());
    QTRY_VERIFY(controller->can_start() && action(station, "runWorkflow").isEnabled());
    action(station, "runWorkflow").trigger();
    QTRY_VERIFY_WITH_TIMEOUT(controller->can_start() && controller->runs().size() == 1, 8000);
    const auto& run = controller->runs().back();
    const auto progress = take(run.inspect());
    QCOMPARE(progress.status, ExecutionStatus::Succeeded);
    QVERIFY(progress.nodes.size() == 1 && progress.nodes.front().invocation);
    const auto result = take(run.lookup(*progress.nodes.front().invocation));
    QVERIFY(result);
    const auto* slot = result->output(key<OutputId>("image"));
    const auto* value = slot ? std::get_if<DataValue>(&slot->content) : nullptr;
    QVERIFY(value && value->as_image() && value->as_image()->frame && value->as_image()->frame->source == first);
    const auto after = device->connection_counts();
    QCOMPARE(after.software_triggers, before.software_triggers + 1);
    QCOMPARE(after.opens, before.opens + 1);
    QCOMPARE(after.closes, before.closes);
}

void DeviceEditorTests::saves_and_discards_managed_device_intent()
{
    using namespace infrastructure;
    auto draft = editor_fixture();
    const CameraConnectionSettings cam_policy{true, false, std::chrono::milliseconds{4789}};
    draft.resources = {
        {id<ResourceId>(), "Line camera", ResourceKind::Device, DeviceResource{key<SchemaId>("visionpro.camera.simulated"),
            take(camera_device_config("SIM-001", 2, {}, cam_policy))}},
        {id<ResourceId>('2'), "PLC", ResourceKind::Device, DeviceResource{key<SchemaId>("visionpro.modbus.tcp"),
            take(communication_config("127.0.0.1", 1584, 12, CommunicationSettings{true, false}))}}};
    const auto registry = take(app::make_production_tool_registry());
    QTemporaryDir scratch;
    QVERIFY(scratch.isValid());
    const auto package = std::filesystem::path(scratch.path().toStdU16String());
    take(write_new_solution(package, draft));
    EditorWindow window(draft, registry);
    window.show();
    window.open_document(package);
    QTRY_VERIFY(!window.file_busy());
    auto& controller = *window.findChild<RunController*>();
    action(window, "solutionResources").trigger();
    auto* dialog = window.findChild<QDialog*>("solutionResourcesDialog");
    auto* tree = dialog->findChild<QTreeWidget*>("solutionResourceTree");
    auto* off = dialog->findChild<QPushButton*>("disconnectSolutionDevice");
    auto* on = dialog->findChild<QPushButton*>("connectSolutionDevice");
    const auto select = [&](QString name) {
        tree->setCurrentItem(tree->findItems(name, Qt::MatchExactly | Qt::MatchRecursive).value(0));
    };
    const auto camera_policy = [&](const Solution& model) { return take(camera_connection_settings(model.resources.front())).value(); };
    const auto plc = [&](const Solution& model) { return take(communication_endpoint(model.resources.back())); };
    QTRY_VERIFY(controller.existing_device_manager() && controller.existing_device_manager()->status(window.draft().resources.front()).phase==DevicePhase::Connected);
    select(QStringLiteral("1 Line camera"));
    QVERIFY(tree->currentItem() && !on->isEnabled() && !off->isEnabled());
    const auto open_manager = [&] {
        action(window, "globalCameraManagement").trigger();
        return QPointer<QDialog>(window.findChild<QDialog*>("cameraManagementDialog"));
    };
    auto cameras = open_manager();
    QVERIFY(cameras);
    auto* selection = cameras->findChild<QComboBox*>("cameraSelection");
    auto* confirm = cameras->findChild<QPushButton*>("cameraManagementConfirm");
    QTRY_VERIFY(selection && confirm && selection->isEnabled() && selection->currentText() == "SIM-001");
    selection->setCurrentIndex(0);
    emit selection->activated(0);
    QTRY_VERIFY(confirm->isEnabled() && selection->isEnabled() && selection->currentIndex() == 0);
    QVERIFY(camera_policy(window.draft()).enabled);
    confirm->click();
    QTRY_VERIFY(!cameras && !camera_policy(window.draft()).enabled);
    select(QStringLiteral("PLC"));
    QTRY_VERIFY(off->isEnabled());
    off->click();
    QTRY_VERIFY(!plc(window.draft()).settings->enabled && !off->isEnabled() && on->isEnabled());
    window.save_document();
    QTRY_VERIFY(!window.file_busy() && scene(window).undoStack().isClean());
    const auto saved = take(load_solution(package, registry));
    auto disabled = cam_policy;
    disabled.enabled = false;
    QVERIFY(camera_policy(saved.solution()) == disabled);
    QCOMPARE(take(camera_strobe_channels(saved.solution().resources.front())), 2u);
    const auto endpoint = plc(saved.solution());
    QVERIFY(!endpoint.settings->enabled && !endpoint.settings->auto_reconnect && endpoint.port == 1584 && endpoint.unit == 12);

    // Direct connection only commits after success and confirmation.
    const auto simulator = simulated_camera();
    simulator->set_connected(false);
    const auto restore = qScopeGuard([&] { simulator->set_connected(true); });
    cameras = open_manager();
    QVERIFY(cameras);
    selection = cameras->findChild<QComboBox*>("cameraSelection");
    const auto* error = cameras->findChild<QLabel*>("cameraConnectionError");
    const auto choose = [&] {
        selection->setCurrentIndex(selection->findText("SIM-001"));
        emit selection->activated(selection->currentIndex());
    };
    QTRY_VERIFY(selection && error && selection->isEnabled() && selection->findText("SIM-001") > 0);
    choose();
    QTRY_VERIFY(selection->isEnabled() && error->isVisible() && !error->text().isEmpty());
    QVERIFY(!camera_policy(window.draft()).enabled && scene(window).undoStack().isClean());
    simulator->set_connected(true);
    choose();
    QTRY_VERIFY(cameras->findChild<QCheckBox*>("cameraStartAcquisition")->isEnabled());
    cameras->accept();
    QTRY_VERIFY(!cameras && camera_policy(window.draft()).enabled);
    dialog->close();
    QVERIFY(!scene(window).undoStack().isClean());
    QVERIFY(!camera_policy(take(load_solution(package, registry)).solution()).enabled);
    window.open_document(package);
    QTRY_VERIFY(!window.file_busy() && controller.existing_device_manager() &&
        controller.existing_device_manager()->status(window.draft().resources.front()).phase==DevicePhase::Disabled);
    QVERIFY(!camera_policy(window.draft()).enabled && !plc(window.draft()).settings->enabled);
    QVERIFY(scene(window).undoStack().isClean());

    cameras = open_manager();
    QVERIFY(cameras);
    selection = cameras->findChild<QComboBox*>("cameraSelection");
    QTRY_VERIFY(selection && selection->isEnabled() && selection->findText("SIM-001") > 0);
    choose();
    // The worker cannot deliver its result until the GUI thread returns to the event loop.
    QVERIFY(scene(window).edit_draft(QStringLiteral("更换模拟相机"), [&](Solution& next) -> Result<std::monostate> {
        std::get<DeviceResource>(next.resources.front().location).configuration =
            take(camera_device_config("SIM-replacement", 2, {}, disabled));
        return std::monostate{};
    }));
    // The replacement has not been published. A delayed completion for the old
    // serial must neither enable it nor make the new serial an actionable target.
    QTRY_VERIFY(selection->isEnabled());
    QVERIFY(!camera_policy(window.draft()).enabled && take(camera_serial(window.draft().resources.front())) == "SIM-replacement");
    const auto commands = scene(window).undoStack().count();
    cameras->accept();
    QVERIFY(cameras && cameras->isVisible());
    cameras->reject();
    QTRY_VERIFY(!cameras && !simulator->connected());
    QCOMPARE(scene(window).undoStack().count(), commands);
    QVERIFY(!camera_policy(window.draft()).enabled);
}
} // namespace
} // namespace visionpro::ui

QTEST_MAIN(visionpro::ui::DeviceEditorTests)
#include "device_editor_tests.moc"
