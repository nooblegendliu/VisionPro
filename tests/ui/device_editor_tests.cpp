#include "control_scene.hpp"
#include "editor_window.hpp"
#include "endpoint_editor.hpp"
#include "run_controller.hpp"
#include "device_reference_editor.hpp"
#include "run_panel.hpp"
#include "production_tool_catalog.hpp"
#include "empty_solution.hpp"

#include <visionpro/core/id_factory.hpp>
#include <visionpro/core/schema_id_factory.hpp>
#include <visionpro/infrastructure/camera.hpp>
#include <visionpro/infrastructure/communication.hpp>
#include <visionpro/infrastructure/plc_address.hpp>

#include <QAction>
#include <QDockWidget>
#include <QApplication>
#include <QCheckBox>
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
#include <QListWidget>
#include <QMimeData>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QProcess>
#include <QPointer>
#include <QScopeGuard>
#include <QSpinBox>
#include <QStatusBar>
#include <QTabBar>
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
    flow.nodes.push_back({first, "格式化", ToolConfiguration{key<ToolTypeId>("visionpro.logic.format"), 1}});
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
    void device_removal_requires_explicit_address_and_undo_restores_it();
    void configures_notifications_and_heartbeats_without_sending();
    void previews_text_fields_and_preserves_bindings_by_id();
    void edits_and_reopens_communication_event_rules_without_listening();
    void saves_explicit_receive_delimiters_and_plc_polling();
    void preserves_endpoint_connection_settings();
    void browses_resource_definitions_and_edits_an_endpoint();
    void opens_communication_management_at_the_bound_device();
    void edits_plc_addresses_and_rebinds_by_id();
    void edits_camera_trigger_order_offline();
    void previews_and_applies_only_equivalent_camera_settings();
    void saves_and_discards_managed_device_intent();
};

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
            take(camera_device_config("SIM-001", 0, {}, CameraConnectionSettings{false, false}))}}};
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
        auto* entry = panel->findChild<QPushButton*>(beat ? "manageCommunicationHeartbeats" : "manageCommunicationNotifications");
        QVERIFY(entry);
        bool checked{};
        QTimer::singleShot(0,panel,[&] {
            auto* list = qobject_cast<QDialog*>(QApplication::activeModalWidget());
            if (!list) { return; }
            const auto close = qScopeGuard([&]{ list->reject(); });
            auto* rows = list->findChild<QTableWidget*>("communicationSignalList");
            auto* add = list->findChild<QPushButton*>("addCommunicationSignal");
            if (!rows || rows->rowCount()!=0 || !add) { return; }
            QAction unused;
            if (!submit_dialog(unused,[&](QDialog& editor,QPushButton&) {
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
                editor.findChild<QLineEdit*>("signalWireId")->setText("314");
                editor.findChild<QPlainTextEdit*>("signalBytes")->setPlainText("4F 46 46");
                editor.findChild<QPlainTextEdit*>("signalSeparator")->setPlainText("23");
                return !editor.findChild<QComboBox*>("signalTerminatorMode")->isVisible();
            },add)) { return; }
            if (!beat && !submit_dialog(unused,[&](QDialog& editor,QPushButton& okay) {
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
            },add)) { return; }
            list->findChild<QPushButton*>("refreshCommunicationOutput")->click();
            auto* status = list->findChild<QLabel*>("communicationOutputStatus");
            checked = rows->rowCount()==(beat?1:2) && status && QTest::qWaitFor([&] {
                return status->text().contains(QStringLiteral("发送 0 次，失败 0 次，跳过 0 次"));
            }, 2000);
        });
        entry->click();
        QVERIFY(checked);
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
    QVERIFY((std::get<CameraStateSignal>(rules[0].source)==CameraStateSignal{CameraSignalState::Disconnected,cam,314}));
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
    bool verified=false;
    QTimer::singleShot(0,manager,[&]{
        auto* list=qobject_cast<QDialog*>(QApplication::activeModalWidget());if(!list){return;}
        const auto close=qScopeGuard([&]{list->reject();});
        QAction unused;
        verified=submit_dialog(unused,[&](QDialog& rule,QPushButton&){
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
        },list->findChild<QPushButton*>("addCommunicationEvent"));
    });
    manager->findChild<QPushButton*>("manageCommunicationEvents")->click(); QVERIFY(verified);
    manager->close();window.save_document();QTRY_VERIFY(!window.file_busy() && scene(window).undoStack().isClean());
    const auto reopened=take(load_solution(path,registry));
    QCOMPARE(reopened.solution().communication_events.size(),std::size_t{1});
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
    auto* events = resources->findChild<QPushButton*>("manageCommunicationEvents");
    QVERIFY(events);
    bool completed{};
    QTimer::singleShot(0,resources,[&] {
        auto* list = qobject_cast<QDialog*>(QApplication::activeModalWidget());
        if (!list) { return; }
        const auto close = qScopeGuard([&] { list->reject(); });
        auto* add = list->findChild<QPushButton*>("addCommunicationEvent");
        auto* edit = list->findChild<QPushButton*>("editCommunicationEvent");
        auto* rules = list->findChild<QTableWidget*>("communicationEventList");
        auto* start = list->findChild<QPushButton*>("startCommunicationEvents");
        if (!add || !edit || !rules || !start || start->isEnabled()) { return; }
        QAction unused;
        for (const bool is_plc : {false,true}) {
            if (!submit_dialog(unused,[&](QDialog& form,QPushButton&) {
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
            },add)) { return; }
        }
        if (rules->rowCount() != 2) { return; }
        rules->setCurrentCell(1,0);
        completed = submit_dialog(unused,[](QDialog& form,QPushButton&) {
            auto* enabled = form.findChild<QCheckBox*>("eventRuleEnabled");
            if (!enabled || !enabled->isChecked() || form.findChild<QSpinBox*>("eventReplyValue")->value()!=19) { return false; }
            enabled->setChecked(false);
            return true;
        },edit);
    });
    events->click();
    QVERIFY(completed);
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
    auto* camera = find(QStringLiteral("Inspection camera"));
    QVERIFY(camera && camera->text(1).contains(QStringLiteral("SIM-001")));
    tree->setCurrentItem(camera);
    QVERIFY(edit->isEnabled());
    QVERIFY(!connect->isEnabled() && !disconnect->isEnabled());
    auto* endpoint = find(QStringLiteral("Fixture PLC"));
    QVERIFY(endpoint && endpoint->text(1).contains(QStringLiteral("127.0.0.1:502")));
    tree->setCurrentItem(endpoint);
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
    QPushButton* definitions{};
    for (auto* button : manager->findChildren<QPushButton*>()) {
        if (button->text() == QStringLiteral("发送定义…")) { definitions = button; break; }
    }
    QVERIFY(definitions);
    bool changed = false;
    QTimer::singleShot(0, manager, [&] {
        auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
        if (!dialog) { return; }
        const auto close = qScopeGuard([&]{ dialog->reject(); });
        const auto current = QString::fromStdString(write.to_string());
        const auto next = QString::fromStdString(table[2].id.to_string());
        QComboBox* addresses{};
        for (auto* combo : dialog->findChildren<QComboBox*>()) {
            if (combo->currentData().toString() == current) { addresses = combo; break; }
        }
        if (!addresses || addresses->count() != 2 || addresses->findData(next) < 0) { return; }
        addresses->setCurrentIndex(addresses->findData(next));
        for (auto* button : dialog->findChildren<QPushButton*>()) {
            if (button->text() == QStringLiteral("应用到草稿")) { button->click(); break; }
        }
        changed = selected(window.draft()) == table[2].id;
    });
    definitions->click();
    QVERIFY(changed);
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

void DeviceEditorTests::edits_camera_trigger_order_offline()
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
    auto* tree = manager->findChild<QTreeWidget*>("solutionResourceTree");
    QVERIFY(tree);
    const auto rows = tree->findItems(QStringLiteral("模拟站相机"), Qt::MatchExactly | Qt::MatchRecursive, 0);
    QCOMPARE(rows.size(), 1);
    tree->setCurrentItem(rows.front());
    auto* edit = manager->findChild<QPushButton*>("manageCameraTriggerRoute");
    QVERIFY(edit && edit->isEnabled());
    const auto saved = [&] { return window.draft().camera_trigger_routes == std::vector<CameraTriggerRoute>{{camera, {b, a}}}; };
    const auto visit = [&](bool commit) {
        bool valid{};
        QTimer::singleShot(0, manager, [&] {
            auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
            if (!dialog) { return; }
            auto* enable = dialog->findChild<QCheckBox*>("useCameraTriggerRoute");
            auto* list = dialog->findChild<QListWidget*>("cameraTriggerCandidates");
            auto* up = dialog->findChild<QPushButton*>("cameraTriggerRouteUp");
            auto* buttons = dialog->findChild<QDialogButtonBox*>();
            if (!enable || !list || !up || !buttons || list->count() != 2) { dialog->reject(); return; }
            if (commit) {
                valid = !enable->isChecked() && list->item(0)->checkState() == Qt::Unchecked && list->item(1)->checkState() == Qt::Unchecked;
                enable->setChecked(true);
                valid &= !buttons->button(QDialogButtonBox::Ok)->isEnabled();
                list->item(0)->setCheckState(Qt::Checked); list->item(1)->setCheckState(Qt::Checked);
                list->setCurrentRow(1); up->click();
                valid &= list->item(0)->data(Qt::UserRole).toString().toStdString() == b.to_string() && buttons->button(QDialogButtonBox::Ok)->isEnabled();
                if (valid) { buttons->button(QDialogButtonBox::Ok)->click(); } else { dialog->reject(); }
            } else {
                valid = enable->isChecked() && list->item(0)->data(Qt::UserRole).toString().toStdString() == b.to_string();
                enable->setChecked(false); dialog->reject();
            }
        });
        edit->click();
        return valid;
    };
    QVERIFY(visit(true)); QVERIFY(saved());
    QVERIFY(visit(false)); QVERIFY(saved());
    scene(window).undoStack().undo(); QVERIFY(window.draft().camera_trigger_routes.empty());
    scene(window).undoStack().redo(); QVERIFY(saved());
    const auto after = simulated_camera()->connection_counts();
    QVERIFY(after.opens == before.opens && after.closes == before.closes);
}

void DeviceEditorTests::previews_and_applies_only_equivalent_camera_settings()
{
    using namespace infrastructure;
    auto draft = editor_fixture();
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
    action(window, "globalCameraManagement").trigger();
    auto* manager = window.findChild<QDialog*>("cameraManagementDialog");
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
    QCOMPARE(undo.count(), 1);
    undo.undo();
    QVERIFY(undo.isClean() && settings(window.draft(), 0) == settings(draft, 0) && unchanged(window.draft(), 0));
    QVERIFY(!window.findChild<RunController*>()->existing_device_manager());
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
    select(QStringLiteral("Line camera"));
    QTRY_VERIFY(off->isEnabled());
    off->click();
    QTRY_VERIFY(!camera_policy(window.draft()).enabled && !off->isEnabled() && on->isEnabled());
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

    // An accepted enable command persists the operator's intent even when the device is unplugged.
    const auto simulator = simulated_camera();
    simulator->set_connected(false);
    const auto restore = qScopeGuard([&] { simulator->set_connected(true); });
    select(QStringLiteral("Line camera"));
    QTRY_VERIFY(on->isEnabled());
    on->click();
    dialog->close();
    QTRY_VERIFY(camera_policy(window.draft()).enabled);
    QVERIFY(!scene(window).undoStack().isClean());
    QVERIFY(!camera_policy(take(load_solution(package, registry)).solution()).enabled);
    window.open_document(package);
    QTRY_VERIFY(!window.file_busy() && controller.existing_device_manager() &&
        controller.existing_device_manager()->status(window.draft().resources.front()).phase==DevicePhase::Disabled);
    QVERIFY(!camera_policy(window.draft()).enabled && !plc(window.draft()).settings->enabled);
    QVERIFY(scene(window).undoStack().isClean());

    action(window, "solutionResources").trigger();
    dialog = window.findChild<QDialog*>("solutionResourcesDialog");
    tree = dialog->findChild<QTreeWidget*>("solutionResourceTree");
    on = dialog->findChild<QPushButton*>("connectSolutionDevice");
    select(QStringLiteral("Line camera"));
    QTRY_VERIFY(on->isEnabled());
    on->click();
    // The worker cannot deliver its result until the GUI thread returns to the event loop.
    QVERIFY(scene(window).edit_draft(QStringLiteral("更换模拟相机"), [&](Solution& next) -> Result<std::monostate> {
        std::get<DeviceResource>(next.resources.front().location).configuration =
            take(camera_device_config("SIM-replacement", 2, {}, disabled));
        return std::monostate{};
    }));
    // The replacement has not been published. A delayed completion for the old
    // serial must neither enable it nor make the new serial an actionable target.
    QTRY_VERIFY(tree->currentItem() && tree->currentItem()->text(2).contains(QStringLiteral("尚未发布")));
    QVERIFY(!on->isEnabled());
    QVERIFY(!camera_policy(window.draft()).enabled && take(camera_serial(window.draft().resources.front())) == "SIM-replacement");
    const auto commands = scene(window).undoStack().count();
    on->click();
    QVERIFY(!on->isEnabled());
    QCOMPARE(scene(window).undoStack().count(), commands);
    QVERIFY(!camera_policy(window.draft()).enabled);
}
} // namespace
} // namespace visionpro::ui

QTEST_MAIN(visionpro::ui::DeviceEditorTests)
#include "device_editor_tests.moc"
