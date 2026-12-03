#include "canvas_example.hpp"
#include "control_scene.hpp"
#include "editor_inspector.hpp"
#include "editor_window.hpp"
#include "image_archive_dialogs.hpp"
#include "image_source_fields.hpp"
#include "image_view.hpp"
#include "integer_branch.hpp"
#include "formatting.hpp"
#include "run_controller.hpp"
#include "tool_catalog.hpp"

#include <simulation.hpp>
#include <visionpro/core/id_factory.hpp>
#include <visionpro/core/shared_data.hpp>
#include <visionpro/core/runtime_id_factory.hpp>
#include <visionpro/core/schema_id_factory.hpp>
#include <visionpro/infrastructure/camera.hpp>
#include <visionpro/infrastructure/camera_trigger.hpp>
#include <visionpro/infrastructure/image_archive.hpp>
#include <visionpro/workflow/validation.hpp>

#include <QtNodes/internal/NodeGraphicsObject.hpp>
#include <QAction>
#include <QApplication>
#include <QBuffer>
#include <QCheckBox>
#include <QComboBox>
#include <QCompleter>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDockWidget>
#include <QDragEnterEvent>
#include <QDropEvent>
#include <QGraphicsView>
#include <QInputDialog>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMessageBox>
#include <QMimeData>
#include <QPlainTextEdit>
#include <QPointer>
#include <QProcess>
#include <QPushButton>
#include <QRadioButton>
#include <QScrollArea>
#include <QScrollBar>
#include <QSignalSpy>
#include <QSpinBox>
#include <QStatusBar>
#include <QTabBar>
#include <QTableView>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>
#include <QToolButton>
#include <QTreeWidget>
#include <QUndoStack>

#include <algorithm>
#include <array>
#include <cmath>
#include <functional>
#include <initializer_list>
#include <limits>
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

template<SchemaIdentity Id> Id key(std::string_view text)
{ return take(SchemaIdFactory::parse<Id>(text)); }

ToolRegistry registry()
{
    auto registrations = tools::simulation_registrations();
    const auto add = key<ToolTypeId>("visionpro.sim.add");
    const auto registration = std::ranges::find_if(registrations,
        [&](const auto& item) { return item.descriptor.id == add; });
    if (registration == registrations.end()) { throw std::runtime_error("The add tool is missing."); }
    const auto object = take(DataType::record(key<SchemaId>("test.inspector.object"), 1,
        {{key<FieldId>("area_pixels"), DataType::integer()}}));
    registration->descriptor.outputs.push_back({key<OutputId>("objects"), "Objects", DataType::list(object),
        {}, false, {OutputAbsenceReason::ToolDidNotProduce}});
    return take(ToolRegistry::create(registrations));
}

const Node& node_named(const Workflow& flow, std::string_view name)
{
    const auto node = std::ranges::find(flow.nodes, name, &Node::name);
    if (node == flow.nodes.end()) { throw std::runtime_error("The example node is missing."); }
    return *node;
}

const Binding* binding_for(const ControlGraphModel& model, NodeId node, const InputId& target)
{
    const auto* selected = find_node(model.draft().workflows.front(), node);
    if (!selected) { return nullptr; }
    const auto binding = std::ranges::find(selected->bindings, BindingTarget{target}, &Binding::target);
    return binding == selected->bindings.end() ? nullptr : &*binding;
}

const GroupConfiguration& group_config(const ControlGraphModel& model, NodeId group)
{
    const auto* node = find_node(model.draft().workflows.front(), group);
    if (!node) { throw std::runtime_error("The example Group is missing."); }
    return std::get<GroupConfiguration>(node->configuration);
}

QPushButton* binding_button(const QWidget& inspector, const QString& target)
{
    for (auto* button : inspector.findChildren<QPushButton*>(QStringLiteral("editBinding"))) {
        if (button->property("bindingTarget").toString() == target) { return button; }
    }
    return nullptr;
}

template<class Widget> Widget* constant_editor(const QWidget& inspector, const QString& target)
{
    for (auto* field : inspector.findChildren<Widget*>(QStringLiteral("inlineConstant"))) {
        if (field->property("bindingTarget").toString() == target && field->isVisible()) { return field; }
    }
    return nullptr;
}

QPushButton* accept_button(QDialog& dialog)
{
    auto* buttons = dialog.findChild<QDialogButtonBox*>();
    return buttons ? buttons->button(QDialogButtonBox::Ok) : nullptr;
}

bool select_choice(QComboBox& combo, const QString& label, bool partial = false)
{
    for (int index = 0; index < combo.count(); ++index) {
        const auto item = combo.itemText(index);
        if (partial ? item.contains(label) : item == label) {
            combo.setCurrentIndex(index);
            return true;
        }
    }
    return false;
}

using DialogStep = std::function<QPushButton*(QDialog&)>;

QComboBox* advanced_binding_source(QDialog& dialog)
{
    if (auto* toggle = dialog.findChild<QPushButton*>("advancedBindingPath")) { toggle->setChecked(true); }
    return dialog.findChild<QComboBox*>("bindingSource");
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

class InspectorTests final : public QObject {
    Q_OBJECT

private Q_SLOTS:
    void edits_threshold_inline_then_binds_output();
    void configures_binarization_methods_and_default_roi();
    void configures_blob_analysis();
    void subscribes_to_blob_centroid_from_result_tree();
    void reopens_feature_roi_and_display_configuration();
    void edits_and_subscribes_condition_rows();
    void edits_integer_branch_routes();
    void edits_previews_and_reopens_formatting_rules();
    void edits_and_reopens_send_node();
    void preserves_full_width_values_and_defaults();
    void locates_diagnostic_field_data();
    void locates_diagnostic_field();
    void locates_workflow_input_from_inside_group();
    void commits_binding_and_group_outlet_through_dialogs();
    void subscribes_to_a_shield_vertex_coordinate();
    void edits_loop_settings_and_collects_a_selected_field();
    void edits_and_reloads_dynamic_indices_and_format_options();
    void resets_only_the_selected_session_accumulator();
    void edits_shared_targets_and_previews_without_consuming();
    void edits_and_reloads_workflow_admission();
    void binds_camera_trigger_and_frame_as_one_edit();
    void edits_connects_and_reopens_error_policy();
    void configures_image_output_and_selects_upstream_marks();
    void browses_and_extracts_image_package();
};

ControlScene& scene(EditorWindow& window)
{
    return *qobject_cast<ControlScene*>(window.findChild<QGraphicsView*>(QStringLiteral("workflowCanvas"))->scene());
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

void InspectorTests::configures_image_output_and_selects_upstream_marks()
{
    const auto tools = take(app::make_tool_registry());
    const auto type = key<ToolTypeId>("visionpro.image.output");
    if (!tools.find_descriptor(type)) { QSKIP("The output image renderer requires OpenCV."); }
    auto draft = canvas_example();
    const auto integer_trigger = take(IdFactory::generate<VariableId>());
    const auto string_trigger = take(IdFactory::generate<VariableId>());
    draft.variables.push_back({integer_trigger,"计数判定",DataType::integer(),ConfigValue::integer(1)});
    draft.variables.push_back({string_trigger,"文字判定",DataType::string(),take(ConfigValue::string("NG"))});
    auto& flow = draft.workflows.front();
    auto target = std::ranges::find(flow.nodes,std::string("Merge"),&Node::name);
    const auto sink = target->id;
    target->configuration = ToolConfiguration{type,1};
    target->bindings.clear();
    const auto edge = std::ranges::find(flow.control_links,sink,&ControlLink::target);
    QVERIFY(edge != flow.control_links.end());
    const auto blob = std::ranges::find(flow.nodes,edge->source,&Node::id);
    blob->configuration = ToolConfiguration{key<ToolTypeId>("visionpro.image.blob"),1};
    ControlGraphModel model(draft,flow.id,tools);
    ControlScene canvas(model);
    EditorInspector inspector(model,canvas,tools);
    inspector.resize(470,600);
    inspector.show();
    inspector.pin(NodeTarget{flow.id,sink});
    auto* tabs = inspector.findChild<QTabBar*>("moduleConfigTabs");
    QVERIFY(tabs);
    QTRY_COMPARE(tabs->tabText(2),QStringLiteral("渲染设置"));
    QCOMPARE(tabs->tabText(1),QStringLiteral("渲染参数"));
    const auto control = [&](const char* id) -> QCheckBox* {
        for (auto* box : inspector.findChildren<QCheckBox*>(QLatin1String(id))) {
            if (box->isVisible()) { return box; }
        }
        return nullptr;
    };
    QTRY_VERIFY(control("output_save_enabled"));
    QVERIFY(!control("output_save_enabled")->isChecked());
    QVERIFY(!control("output_save_original"));
    control("output_save_enabled")->click();
    QTRY_VERIFY(control("output_save_original"));
    control("output_save_original")->click();
    QTRY_VERIFY(inspector.findChild<QPushButton*>("chooseImageOutputDirectory"));
    QTRY_VERIFY(control("output_ftp_enabled"));
    control("output_ftp_enabled")->click();
    const auto button = [&](const char* name) -> QPushButton* {
        for (auto* item : inspector.findChildren<QPushButton*>(QLatin1String(name))) {
            if (item->isVisible()) { return item; }
        }
        return nullptr;
    };
    QTRY_VERIFY(button("outputFtpCheck") && button("outputFtpPassword"));
    bool masked = false;
    QTimer::singleShot(0, [&] {
        if (auto* dialog = qobject_cast<QInputDialog*>(QApplication::activeModalWidget())) {
            masked = dialog->textEchoMode() == QLineEdit::Password;
            dialog->reject();
        }
    });
    button("outputFtpPassword")->click();
    QVERIFY(masked);
    button("outputFtpCheck")->click();
    QTRY_VERIFY(button("outputFtpCheck")->isEnabled());
    auto* ftp_status = inspector.findChild<QLabel*>("outputFtpStatus");
    QVERIFY(ftp_status && ftp_status->text().contains(QStringLiteral("Invalid FTP")));
    QTRY_VERIFY(control("output_trigger_enabled"));
    control("output_trigger_enabled")->click();
    const auto target_node = [&] { return find_node(model.draft().workflows.front(),sink); };
    const auto trigger_type = [&] {
        for (auto* item : inspector.findChildren<QComboBox*>("output_trigger_source_type")) { if (item->isVisible()) { return item; } }
        return static_cast<QComboBox*>(nullptr);
    };
    QTRY_VERIFY(trigger_type());
    trigger_type()->setCurrentIndex(trigger_type()->findData("Integer"));
    QTRY_VERIFY(source_enum(*target_node(),"trigger_source_type","Judgement") == "Integer");
    QTRY_VERIFY(binding_button(inspector,"trigger") && binding_button(inspector,"trigger")->toolTip().contains("Int64"));
    QTRY_VERIFY(trigger_type() && trigger_type()->currentData() == "Integer");
    trigger_type()->setCurrentIndex(trigger_type()->findData("String"));
    QTRY_VERIFY(binding_button(inspector,"trigger") && binding_button(inspector,"trigger")->toolTip().contains("String"));
    const auto quick_source = [&] {
        for (auto* item : inspector.findChildren<QComboBox*>("outputTriggerSource")) { if (item->isVisible()) { return item; } }
        return static_cast<QComboBox*>(nullptr);
    };
    for (const auto& [name, variable] : {std::pair{QStringLiteral("计数判定"),integer_trigger},
        std::pair{QStringLiteral("文字判定"),string_trigger}}) {
        QTRY_VERIFY(quick_source() && quick_source()->findText(name,Qt::MatchContains)>0);
        auto* choices = quick_source();
        const int index = choices->findText(name,Qt::MatchContains);
        choices->setCurrentIndex(index);
        choices->activated(index);
        const auto* assignment = binding_for(model,sink,key<InputId>("trigger"));
        QVERIFY(assignment && std::get<GlobalReference>(assignment->sources.front()).variable == variable);
        QCOMPARE(source_enum(*target_node(),"trigger_source_type","Judgement"), variable == integer_trigger ? "Integer" : "String");
        QApplication::processEvents();
    }
    const auto has_ordinary_directory = [&] {
        for (auto* item : inspector.findChildren<QPushButton*>("chooseImageOutputDirectory")) {
            if (item->isVisible() && item->property("slot").toString() == "original_path") { return true; }
        }
        return false;
    };
    QTRY_VERIFY(has_ordinary_directory());
    tabs->setCurrentIndex(2);
    QTRY_VERIFY(button("outputMultilineText"));
    QTimer::singleShot(0,[] {
        if (auto* dialog = qobject_cast<QInputDialog*>(QApplication::activeModalWidget())) {
            dialog->setTextValue(QStringLiteral("第一行\n第二行"));
            dialog->accept();
        }
    });
    button("outputMultilineText")->click();
    QVERIFY(source_value(*target_node(),"text") && *source_value(*target_node(),"text")->as_string() == "第一行\n第二行");
    const QString prefix = QStringLiteral("layer.") + QString::fromStdString(blob->id.to_string()) + ".components.";
    auto mark = [&] {
        for (auto* item : inspector.findChildren<QCheckBox*>(prefix + "centroids")) { if (item->isVisible()) { return item; } }
        return static_cast<QCheckBox*>(nullptr);
    };
    QTRY_VERIFY(mark());
    mark()->click();
    const auto* binding = binding_for(model,sink,key<InputId>("centroids"));
    QVERIFY(binding && binding->sources.size() == 1);
    QVERIFY(binding->cardinality == BindingCardinality::MultipleSources);
    QCOMPARE(std::get<OutputReference>(binding->sources.front()).node, blob->id);
    const auto style_button = [&] {
        for (auto* item : inspector.findChildren<QPushButton*>(prefix+"centroids.style")) { if (item->isVisible()) { return item; } }
        return static_cast<QPushButton*>(nullptr);
    };
    QTRY_VERIFY(style_button());
    const auto undo_index = canvas.undoStack().index();
    const auto cancel = exercise_dialog(inspector, *style_button(), {[](QDialog& dialog) {
        dialog.findChild<QSpinBox*>("layerOpacity")->setValue(12);
        return dialog.findChild<QDialogButtonBox*>()->button(QDialogButtonBox::Cancel);
    }});
    QVERIFY2(cancel.isEmpty(), qPrintable(cancel));
    QCOMPARE(canvas.undoStack().index(), undo_index);
    QVERIFY(target_node()->display_styles.empty());
    QTimer::singleShot(0,[] {
        if (auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget())) {
            dialog->findChild<QLineEdit*>("layerOkColor")->setText("#00ff00");
            dialog->findChild<QLineEdit*>("layerNgColor")->setText("#ff0000");
            dialog->findChild<QSpinBox*>("layerOpacity")->setValue(46);
            dialog->findChild<QSpinBox*>("layerThickness")->setValue(3);
            dialog->findChild<QDialogButtonBox*>()->button(QDialogButtonBox::Ok)->click();
        }
    });
    style_button()->click();
    QCOMPARE(target_node()->display_styles.size(),1U);
    const auto style = target_node()->display_styles.front();
    QCOMPARE(style.source.node,blob->id);
    QVERIFY(style.style.ok_color == "#00ff00" && style.style.ng_color == "#ff0000" && style.style.opacity == 46 && style.style.thickness == 3);
    canvas.undoStack().undo();
    QVERIFY(target_node()->display_styles.empty());
    canvas.undoStack().undo();
    QVERIFY(!binding_for(model,sink,key<InputId>("centroids")));
}

void InspectorTests::browses_and_extracts_image_package()
{
    using namespace infrastructure;
    QTemporaryDir root;
    QVERIFY(root.isValid());
    const auto native = std::filesystem::path(root.path().toStdU16String());
    ImageArchive archive(ArchivePackagePolicy{native,1});
    QByteArray encoded;
    QBuffer buffer(&encoded);
    QVERIFY(buffer.open(QIODevice::WriteOnly));
    QImage source(9,5,QImage::Format_RGB32);
    source.fill(Qt::red);
    QVERIFY(source.save(&buffer,"PNG"));
    const auto* bytes = reinterpret_cast<const std::uint8_t*>(encoded.constData());
    ToolInvocationIdentity call{take(IdFactory::generate<SolutionSessionId>()),take(RuntimeIdFactory::from_value<ConfigSnapshotId>(1)),
        {take(RuntimeIdFactory::from_value<WorkflowRunId>(1)),take(IdFactory::generate<NodeId>()),
            take(RuntimeIdFactory::from_value<ExecutionScopeId>(1)),take(RuntimeIdFactory::from_value<InvocationId>(1))},
        take(RuntimeIdFactory::from_value<AttemptId>(0))};
    auto receipt = archive.save(call,{},{{ArchiveKind::Rendered,native,"工件",ArchiveSuffix::Sequence,"png",
        std::vector<std::uint8_t>(bytes,bytes+encoded.size())}});
    QVERIFY2(!receipt.failure,receipt.failure ? receipt.failure->message.c_str() : "");
    take(archive.flush());
    QVERIFY(receipt.images.size() == 1 && receipt.images.front().package);
    const auto path = QString::fromStdU16String(receipt.images.front().package->u16string());
    std::unique_ptr<QDialog> dialog(open_image_packages(nullptr));
    auto* tree = dialog->findChild<QTreeWidget*>("packageEntries");
    auto* extract = dialog->findChild<QPushButton*>("extractImagePackages");
    QVERIFY(tree && extract);
    QMimeData mime;
    mime.setUrls({QUrl::fromLocalFile(path)});
    QDragEnterEvent enter(QPoint(5,5),Qt::CopyAction,&mime,Qt::LeftButton,Qt::NoModifier);
    QApplication::sendEvent(dialog.get(),&enter);
    QVERIFY(enter.isAccepted());
    QDropEvent drop(QPointF(5,5),Qt::CopyAction,&mime,Qt::LeftButton,Qt::NoModifier);
    QApplication::sendEvent(dialog.get(),&drop);
    QTRY_COMPARE(tree->topLevelItemCount(),1);
    QCOMPARE(tree->topLevelItem(0)->childCount(),1);
    QTRY_VERIFY(std::ranges::any_of(dialog->findChildren<QLabel*>(),[](QLabel* label){ return !label->pixmap().isNull(); }));
    const auto saved = QDir(root.path()).filePath(QFileInfo(path).completeBaseName() + "/" + tree->topLevelItem(0)->child(0)->text(0));
    QTRY_VERIFY(QFileInfo::exists(saved));
    const QImage recovered(saved);
    QCOMPARE(recovered.pixelColor(0,0),QColor(Qt::red));
    call.invocation.invocation = take(RuntimeIdFactory::from_value<InvocationId>(2));
    receipt = archive.save(call,{},{{ArchiveKind::Original,native,"第二件",ArchiveSuffix::Sequence,"png",
        std::vector<std::uint8_t>(bytes,bytes+encoded.size())}});
    QVERIFY(!receipt.failure);
    take(archive.flush());
    mime.setUrls({QUrl::fromLocalFile(root.path())});
    QDragEnterEvent batch_enter(QPoint(5,5),Qt::CopyAction,&mime,Qt::LeftButton,Qt::NoModifier);
    QApplication::sendEvent(dialog.get(),&batch_enter);
    QDropEvent batch_drop(QPointF(5,5),Qt::CopyAction,&mime,Qt::LeftButton,Qt::NoModifier);
    QApplication::sendEvent(dialog.get(),&batch_drop);
    QTRY_COMPARE(tree->topLevelItemCount(),2);
    dialog->findChild<QCheckBox*>()->setChecked(false);
    extract->click();
    QTRY_COMPARE(QDir(root.path()).entryList({"*.png"}, QDir::Files).size(),2);
}

void InspectorTests::locates_diagnostic_field_data()
{
    QTest::addColumn<bool>("parameter");
    QTest::newRow("Enter on missing input") << false;
    QTest::newRow("double-click on invalid parameter") << true;
}

void InspectorTests::edits_threshold_inline_then_binds_output()
{
    auto tools = take(app::make_tool_registry());
    const auto type = key<ToolTypeId>("visionpro.image.threshold");
    if (!tools.find_descriptor(type)) { QSKIP("The threshold tool requires the OpenCV configuration."); }
    auto draft = canvas_example();
    auto& flow = draft.workflows.front();
    const auto producer = node_named(flow, "Reference").id;
    const auto merge = std::ranges::find(flow.nodes, std::string{"Merge"}, &Node::name);
    const auto target = key<ParameterId>("low_threshold");
    const auto consumer = merge->id;
    merge->configuration = ToolConfiguration{type, tools.find_descriptor(type)->config_version};
    merge->bindings = {{target, {ConfigValue::integer(128)}}};
    ControlGraphModel model(draft, flow.id, tools);
    ControlScene canvas(model);
    EditorInspector inspector(model, canvas, tools);
    inspector.resize(400, 400);
    inspector.show();
    QVERIFY(canvas.reveal_node(consumer));
    QTRY_VERIFY(inspector.findChild<QTabBar*>("moduleConfigTabs") && binding_button(inspector, "low_threshold"));
    inspector.findChild<QTabBar*>("moduleConfigTabs")->setCurrentIndex(1);
    const auto spin = [&] { return constant_editor<QSpinBox>(inspector, QStringLiteral("low_threshold")); };
    const auto source = [&]() -> const BindingSource& {
        const auto* node = find_node(model.draft().workflows.front(), consumer);
        return std::ranges::find(node->bindings, BindingTarget{target}, &Binding::target)->sources.front();
    };
    QTRY_VERIFY(spin() && spin()->value() == 128);
    QCOMPARE(spin()->minimum(), 0);
    QCOMPARE(spin()->maximum(), 255);
    spin()->setFocus();
    spin()->selectAll();
    QTest::keyClicks(spin(), "150");
    QTest::keyClick(spin(), Qt::Key_Return);
    QCOMPARE(*std::get<ConfigValue>(source()).as_int64(), 150);
    QCOMPARE(canvas.undoStack().count(), 1);
    canvas.undoStack().undo();
    QCOMPARE(*std::get<ConfigValue>(source()).as_int64(), 128);
    QTRY_COMPARE(spin()->value(), 128);
    auto choices = inspector.findChildren<QPushButton*>("subscribeBinding");
    const auto edit = std::ranges::find_if(choices, [](auto* b) { return b->property("subscriptionTarget") == QStringLiteral("low_threshold"); });
    QVERIFY(edit != choices.end());
    const auto changed = exercise_dialog(inspector, **edit, {[](QDialog& dialog) -> QPushButton* {
        auto* tree = dialog.findChild<QTreeWidget*>("bindingResultTree");
        if (!tree) { return nullptr; }
        for (auto* item : tree->findItems("Value", Qt::MatchExactly | Qt::MatchRecursive)) {
            if (item->parent() && item->parent()->text(0).startsWith(QStringLiteral("Reference ["))) {
                tree->setCurrentItem(item);
                return accept_button(dialog);
            }
        }
        return nullptr;
    }});
    QVERIFY2(changed.isEmpty(), qPrintable(changed));
    const auto* output = std::get_if<OutputReference>(&source());
    QVERIFY(output && output->node == producer && std::get<OutputId>(output->output) == key<OutputId>("value"));
    QTRY_VERIFY(!spin());
    auto* locate = inspector.findChild<QPushButton*>(QStringLiteral("locateBindingSource"));
    QVERIFY(locate);
    locate->click();
    QVERIFY(canvas.selected_nodes() == std::vector<NodeId>{producer});
}

void InspectorTests::configures_binarization_methods_and_default_roi()
{
    auto tools = take(app::make_tool_registry());
    const auto type = key<ToolTypeId>("visionpro.image.threshold");
    if (!tools.find_descriptor(type)) { QSKIP("The threshold tool requires OpenCV."); }
    auto draft = canvas_example();
    const auto flow = draft.workflows.front().id;
    ControlGraphModel model(std::move(draft), flow, tools);
    ControlScene canvas(model);
    QVERIFY(canvas.add_tool(type, QPointF(50, 50)));
    const auto id = canvas.selected_nodes().front();
    const auto current = [&]() -> const Node& { return *find_node(*find_workflow(model.draft(), flow), id); };
    const auto* roi = source_value(current(), "roi");
    QVERIFY(roi && roi->as_region2d());
    const auto& primitive = std::get<RegionPrimitive>(roi->as_region2d()->source);
    QVERIFY(std::holds_alternative<FullImageRegion>(primitive.geometry));
    QVERIFY(std::ranges::find(model.draft().coordinates, primitive.coordinate_frame,
        &CoordinateFrameDefinition::id) != model.draft().coordinates.end());
    EditorInspector inspector(model, canvas, tools);
    inspector.resize(500, 670);
    inspector.pin(NodeTarget{flow, id});
    inspector.show();
    auto* tabs = inspector.findChild<QTabBar*>("moduleConfigTabs");
    QVERIFY(tabs);
    QCOMPARE(tabs->tabText(1), QStringLiteral("运行参数"));
    QCOMPARE(tabs->tabText(2), QStringLiteral("结果显示"));
    QVERIFY(binding_button(inspector, "image") && binding_button(inspector, "shield_source"));
    QVERIFY(inspector.findChild<QPushButton*>("editRegion"));
    auto* roi_type = constant_editor<QComboBox>(inspector, "roi_mode");
    QVERIFY(roi_type);
    QCOMPARE(roi_type->currentText(), QStringLiteral("图形类型"));
    QVERIFY(!binding_button(inspector, "mask_source"));
    roi_type->setCurrentText(QStringLiteral("图像类型"));
    roi_type->activated(roi_type->currentIndex());
    QTRY_VERIFY(binding_button(inspector, "mask_source") && binding_button(inspector, "mask_source")->isVisible());
    auto* output_mask = inspector.findChild<QCheckBox*>("thresholdOutputMask");
    QVERIFY(output_mask && output_mask->isChecked());
    output_mask->click();
    QTRY_VERIFY(!source_flag(current(), "output_mask", true));
    QCoreApplication::processEvents();
    tabs->setCurrentIndex(2);
    QTRY_VERIFY(!inspector.findChild<QCheckBox*>("thresholdDetection"));
    tabs->setCurrentIndex(0);
    roi_type = constant_editor<QComboBox>(inspector, "roi_mode");
    QVERIFY(roi_type);
    roi_type->setCurrentText(QStringLiteral("图形类型"));
    roi_type->activated(roi_type->currentIndex());
    QTRY_VERIFY(!binding_button(inspector, "mask_source"));
    tabs->setCurrentIndex(1);
    const auto method = [&] { return constant_editor<QComboBox>(inspector, "method"); };
    const auto select = [&](const QString& key) {
        auto* combo = method();
        if (!combo || combo->findData(key) < 0) { return false; }
        combo->setCurrentIndex(combo->findData(key));
        combo->activated(combo->currentIndex());
        return true;
    };
    QTRY_VERIFY(method());
    QCOMPARE(method()->count(), 5);
    QCOMPARE(method()->currentData().toString(), QStringLiteral("Hard"));
    QVERIFY(constant_editor<QSpinBox>(inspector, "low_threshold"));
    QVERIFY(constant_editor<QSpinBox>(inspector, "high_threshold"));
    QVERIFY(!constant_editor<QSpinBox>(inspector, "threshold"));
    QVERIFY(select("Mean"));
    QTRY_VERIFY(constant_editor<QSpinBox>(inspector, "kernel_height"));
    QVERIFY(!constant_editor<QSpinBox>(inspector, "low_threshold"));
    constant_editor<QSpinBox>(inspector, "kernel_height")->setValue(16);
    QTRY_VERIFY(source_value(current(), "kernel_height"));
    QCOMPARE(*source_value(current(), "kernel_height")->as_int64(), 16);
    QTRY_VERIFY(constant_editor<QComboBox>(inspector, "comparison"));
    QCOMPARE(constant_editor<QComboBox>(inspector, "comparison")->count(), 4);
    QVERIFY(select("Gaussian"));
    QTRY_VERIFY(constant_editor<QSpinBox>(inspector, "gaussian_kernel"));
    QVERIFY(constant_editor<QLineEdit>(inspector, "sigma"));
    QVERIFY(!constant_editor<QSpinBox>(inspector, "kernel_height"));
    QVERIFY(select("Sauvola"));
    QTRY_VERIFY(constant_editor<QComboBox>(inspector, "polarity"));
    QVERIFY(constant_editor<QLineEdit>(inspector, "k") && constant_editor<QLineEdit>(inspector, "r"));
    QCOMPARE(constant_editor<QSpinBox>(inspector, "sauvola_height")->value(), 15);
    constant_editor<QSpinBox>(inspector, "sauvola_height")->setValue(19);
    QTRY_VERIFY(source_value(current(), "sauvola_height"));
    QCOMPARE(*source_value(current(), "kernel_height")->as_int64(), 16);
    QCoreApplication::processEvents();
    QVERIFY(!constant_editor<QComboBox>(inspector, "comparison"));
    QVERIFY(select("Auto"));
    QTRY_VERIFY(!constant_editor<QComboBox>(inspector, "polarity"));
    QVERIFY(constant_editor<QComboBox>(inspector, "outside"));
    QVERIFY(!constant_editor<QSpinBox>(inspector, "kernel_width"));
    canvas.undoStack().undo();
    QTRY_VERIFY(constant_editor<QComboBox>(inspector, "polarity"));
    QCOMPARE(method()->currentData().toString(), QStringLiteral("Sauvola"));
    tabs->setCurrentIndex(2);
    const auto display = [&] { return find_placement(model.draft(), flow, id)->threshold_display; };
    auto* mask_layer = inspector.findChild<QCheckBox*>("thresholdMask");
    QVERIFY(mask_layer && mask_layer->isVisible());
    mask_layer->click();
    QTRY_VERIFY(display() && !display()->mask.visible);
    QCoreApplication::processEvents();
    const auto mask_style = [&] { return inspector.findChild<QPushButton*>("thresholdMask.style"); };
    QTRY_VERIFY(mask_style() && mask_style()->isVisible());
    const auto original = display()->mask.style;
    const auto undo_index = canvas.undoStack().index();
    const auto edit_opacity = [](QDialogButtonBox::StandardButton action) {
        return [action](QDialog& dialog) -> QPushButton* {
            if (dialog.findChild<QSpinBox*>("layerThickness")->isVisible()) { return nullptr; }
            dialog.findChild<QSpinBox*>("layerOpacity")->setValue(17);
            return dialog.findChild<QDialogButtonBox*>()->button(action);
        };
    };
    const auto cancel = exercise_dialog(inspector, *mask_style(), {edit_opacity(QDialogButtonBox::Cancel)});
    QVERIFY2(cancel.isEmpty(), qPrintable(cancel));
    QCOMPARE(canvas.undoStack().index(), undo_index);
    QVERIFY(display()->mask.style == original);
    const auto accept = exercise_dialog(inspector, *mask_style(), {edit_opacity(QDialogButtonBox::Ok)});
    QVERIFY2(accept.isEmpty(), qPrintable(accept));
    QCOMPARE(display()->mask.style.opacity, 17);
    QCOMPARE(display()->mask.style.thickness, original.thickness);
    canvas.undoStack().undo();
    QVERIFY(display()->mask.style == original);
    QCoreApplication::processEvents();
    auto* text = inspector.findChild<QLineEdit*>("thresholdCaption");
    QVERIFY(text && text->isVisible());
    QTest::keyClicks(text, "Part A");
    QTest::keyClick(text, Qt::Key_Return);
    QTRY_VERIFY(display() && display()->caption == "Part A");
    QCoreApplication::processEvents();
    const auto screenshot = qEnvironmentVariable("VISIONPRO_BINARIZATION_SCREENSHOT");
    if (!screenshot.isEmpty()) { QVERIFY2(inspector.grab().save(screenshot), qPrintable(screenshot)); }
    canvas.undoStack().undo();
    QVERIFY(display() && display()->caption.empty() && !display()->mask.visible);
    QCoreApplication::processEvents();
    auto* subscribe = inspector.findChild<QPushButton*>("thresholdTextX.source");
    QVERIFY(subscribe && subscribe->isVisible());
    const auto picked = exercise_dialog(inspector, *subscribe, {
        [](QDialog& dialog) -> QPushButton* {
            auto* outputs = advanced_binding_source(dialog);
            auto* path = dialog.findChild<QLineEdit*>("bindingSelector");
            if (!outputs || !path || !select_choice(*outputs, QStringLiteral("检测区域"), true)) { return nullptr; }
            path->setText("center/x");
            return accept_button(dialog);
        }});
    QVERIFY2(picked.isEmpty(), qPrintable(picked));
    QTRY_VERIFY(display()->text_x_source.has_value());
    QCOMPARE(display()->text_x_source->node, id);
    QCOMPARE(display()->text_x_source->selector.size(), 2U);
    QTRY_VERIFY(inspector.findChild<QPushButton*>("thresholdTextX.fixed"));
    inspector.findChild<QPushButton*>("thresholdTextX.fixed")->click();
    QTRY_VERIFY(!display()->text_x_source);
}

void InspectorTests::edits_previews_and_reopens_formatting_rules()
{
    const auto catalog = take(app::make_tool_registry());
    const auto producer = take(IdFactory::generate<NodeId>()), formatter = take(IdFactory::generate<NodeId>());
    const auto left = key<InputId>("left"), right = key<InputId>("right");
    Workflow flow{take(IdFactory::generate<WorkflowId>()), "Message", {key<SchemaId>("test.format.message"), 1},
        {{producer, "实测", ToolConfiguration{key<ToolTypeId>("visionpro.sim.add"), 1},
             {{left, {ConfigValue::integer(40)}}, {right, {ConfigValue::integer(2)}}}},
         {formatter, "格式化", ToolConfiguration{key<ToolTypeId>("visionpro.logic.format"), 1}}},
        {{take(IdFactory::generate<ControlLinkId>()), producer, {}, formatter}}, {}, {producer}};
    Solution draft{take(IdFactory::generate<SolutionId>()), "Formatting", 1, 1, {flow}};
    draft.variables.push_back({take(IdFactory::generate<VariableId>()), "可空测量", DataType::optional(DataType::integer()),
        ConfigValue::some(ConfigValue::integer(7))});
    EditorWindow window(draft, catalog);
    window.show();
    auto& canvas = scene(window);
    QVERIFY(canvas.reveal_node(formatter));
    auto& inspector = properties(window);
    const auto button = [&](const char* id) { return inspector.findChild<QPushButton*>(id); };
    const auto table = [&] { return inspector.findChild<QTreeWidget*>("formatRules"); };
    const auto preview = [&] { return inspector.findChild<QPlainTextEdit*>("formatTextOutput")->toPlainText(); };
    const auto current = [&]() -> const Node& { return *find_node(window.draft().workflows.front(), formatter); };
    const auto rules = [&] { return take(tools::formatting::decode_groups(*source_value(current(), "groups"))); };
    const auto sync = [&] { QCoreApplication::processEvents(); inspector.refresh(); };
    const auto binding = [&](InputId id) -> const Binding* {
        const auto& all = current().bindings;
        const auto found = std::ranges::find(all, BindingTarget{id}, &Binding::target);
        return found == all.end() ? nullptr : &*found;
    };
    QVERIFY(table() && button("formatRuleAdd"));
    QVERIFY(!inspector.findChild<QTabBar*>("moduleConfigTabs")->isVisible());
    const auto text = exercise_dialog(inspector, *button("formatRuleAdd"), {[](QDialog& dialog) {
        dialog.findChild<QPlainTextEdit*>("formatRuleContent")->setPlainText(QStringLiteral("值=\\t"));
        return accept_button(dialog);
    }});
    QVERIFY2(text.isEmpty(), qPrintable(text));
    sync();
    QCOMPARE(preview(), QStringLiteral("值=\\t"));
    button("formatGroupAdd")->click(); sync();
    const auto split = exercise_dialog(inspector, *button("formatRuleAdd"), {[](QDialog& dialog) {
        dialog.findChild<QPlainTextEdit*>("formatRuleContent")->setPlainText("A,,B,");
        dialog.findChild<QCheckBox*>("formatRuleSplit")->setChecked(true);
        dialog.findChild<QLineEdit*>("formatArraySelection")->setText("0,2,9");
        dialog.findChild<QLineEdit*>("formatArraySeparator")->setText(QStringLiteral("\\0"));
        return accept_button(dialog);
    }});
    QVERIFY2(split.isEmpty(), qPrintable(split));
    sync();
    QCOMPARE(preview(), QStringLiteral("值=\\tA\\0B"));
    button("formatGroupUp")->click(); sync();
    QCOMPARE(preview(), QStringLiteral("A\\0B值=\\t"));
    button("formatGroupRemove")->click(); sync();
    QCOMPARE(preview(), QStringLiteral("值=\\t"));
    const auto number = exercise_dialog(inspector, *button("formatRuleAdd"), {[](QDialog& dialog) -> QPushButton* {
        auto* mode = dialog.findChild<QComboBox*>("formatRuleSource");
        auto* kind = dialog.findChild<QComboBox*>("formatRuleKind");
        if (!select_choice(*mode, QStringLiteral("订阅")) || !select_choice(*kind, QStringLiteral("整数"))) { return nullptr; }
        dialog.findChild<QLineEdit*>("formatRuleSpec")->setText(QStringLiteral("%4d"));
        return accept_button(dialog);
    }});
    QVERIFY2(number.isEmpty(), qPrintable(number));
    sync();
    QCOMPARE(table()->topLevelItemCount(), 2);
    const auto id = rules().front().rules[1].id;
    QVERIFY(inspector.findChild<QLabel*>("formatPreviewState")->text().contains(QStringLiteral("待输入")));
    const auto subscribe = [&](const QString& label) {
        return exercise_dialog(inspector, *button("formatRuleSubscribe"), {[&](QDialog& dialog) -> QPushButton* {
            auto* source = advanced_binding_source(dialog);
            return source && select_choice(*source, label, true) ? accept_button(dialog) : nullptr;
        }});
    };
    auto changed = subscribe(QStringLiteral("可空测量"));
    QVERIFY2(changed.isEmpty(), qPrintable(changed));
    sync();
    QVERIFY(rules().front().rules[1].optional);
    changed = subscribe(QStringLiteral("→ Value"));
    QVERIFY2(changed.isEmpty(), qPrintable(changed));
    sync();
    QVERIFY(!rules().front().rules[1].optional);
    QVERIFY(binding(id) && binding(id)->conversion == ConversionKind::WrapOptional);
    const auto reference = binding(id)->sources;
    QVERIFY(binding(id)->availability.accepted_absence == std::vector{MissingReason::NotSelected});
    auto& undo = canvas.undoStack();
    const int before = undo.index();
    button("formatRuleUp")->click(); sync();
    QCOMPARE(undo.index(), before + 1);
    QCOMPARE(rules().front().rules[0].id, id);
    button("formatRuleRemove")->click(); sync();
    QCOMPARE(undo.index(), before + 2);
    QVERIFY(!binding(id));
    undo.undo(); sync();
    QVERIFY(binding(id) && binding(id)->sources == reference);
    undo.undo(); sync();
    QCOMPARE(rules().front().rules[1].id, id);
    inspector.findChild<QCheckBox*>("formatCombine")->click(); sync();
    inspector.findChild<QCheckBox*>("formatCombine")->click(); sync();
    QVERIFY(binding(id)->sources == reference && binding(id)->availability.accepted_absence == std::vector{MissingReason::NotSelected});
    inspector.findChild<QComboBox*>("formatTerminator")->setCurrentText("CRLF"); sync();
    button("formatValidate")->click();
    QVERIFY(inspector.findChild<QLabel*>("formatValidation")->text().contains(QStringLiteral("通过")));
    auto* controller = window.findChild<RunController*>();
    window.findChild<QAction*>("runWorkflow")->trigger();
    QTRY_VERIFY(controller->can_start() && controller->runs().size() == 1);
    const auto first = result_for(controller->runs().front(), formatter);
    const auto output = key<OutputId>("text");
    const auto raw = [&](const NodeResult& record) { return *std::get<DataValue>(record.output(output)->content).as_string(); };
    QCOMPARE(raw(first), std::string("值=\t0042\r\n"));
    QTRY_COMPARE(preview(), QStringLiteral("值=\\t0042\\r\\n"));
    auto* zero = inspector.findChild<QCheckBox*>("formatZeroFill");
    QVERIFY(zero);
    zero->click(); sync();
    QCOMPARE(preview(), QStringLiteral("值=\\t  42\\r\\n"));
    QCOMPARE(raw(first), std::string("值=\t0042\r\n"));
    undo.undo(); sync();
    QTemporaryDir scratch;
    const auto path = std::filesystem::path(scratch.path().toStdWString()) / L"formatted-message";
    window.transfer_document(path, infrastructure::SolutionTransfer::SaveAs);
    QTRY_VERIFY(!window.file_busy() && std::filesystem::exists(path / "solution.json"));
    EditorWindow reopened(canvas_example(), catalog);
    reopened.open_document(path);
    QTRY_VERIFY(!reopened.file_busy() && reopened.draft().id == draft.id);
    auto* second = reopened.findChild<RunController*>();
    reopened.findChild<QAction*>("runWorkflow")->trigger();
    QTRY_VERIFY(second->can_start() && second->runs().size() == 1);
    QCOMPARE(raw(result_for(second->runs().front(), formatter)), raw(first));
}

void InspectorTests::edits_and_reopens_send_node()
{
    const auto catalog = take(app::make_tool_registry());
    const auto producer = take(IdFactory::generate<NodeId>()), sender = take(IdFactory::generate<NodeId>());
    const auto x = take(IdFactory::generate<VariableId>()), y = take(IdFactory::generate<VariableId>());
    Workflow flow{take(IdFactory::generate<WorkflowId>()), "发送", {key<SchemaId>("test.send.edit"), 1},
        {{producer, "实测", ToolConfiguration{key<ToolTypeId>("visionpro.sim.add"), 1},
             {{key<InputId>("left"), {ConfigValue::integer(40)}}, {key<InputId>("right"), {ConfigValue::integer(2)}}}},
         {sender, "发送", ToolConfiguration{key<ToolTypeId>("visionpro.communication.send_data"), 1}}},
        {{take(IdFactory::generate<ControlLinkId>()), producer, {}, sender}}, {}, {producer}};
    Solution draft{take(IdFactory::generate<SolutionId>()), "Send", infrastructure::solution_format_version, 1, {flow}};
    draft.variables = {{x, "X", DataType::integer(), ConfigValue::integer(0)}, {y, "Y", DataType::integer(), ConfigValue::integer(0)}};
    EditorWindow window(draft, catalog);
    window.show();
    auto& canvas = scene(window);
    QVERIFY(canvas.reveal_node(sender));
    auto& inspector = properties(window);
    const auto sync = [&] { QCoreApplication::processEvents(); inspector.refresh(); };
    const auto button = [&](const char* name) { return inspector.findChild<QPushButton*>(name); };
    const auto rows = [&] { return inspector.findChild<QTreeWidget*>("sendRows"); };
    const auto node = [&]() -> const Node& { return *find_node(window.draft().workflows.front(), sender); };
    const auto targets = [&] { return std::get<ToolConfiguration>(node().configuration).shared_targets; };
    const auto read = [&](RunController* controller, VariableId target) {
        auto preview = take(controller->shared_preview());
        return take(preview.value().data->read(target));
    };
    auto* controller = window.findChild<RunController*>();
    auto* destination = inspector.findChild<QComboBox*>("sendDestination");
    QVERIFY(destination);
    destination->setCurrentText(QStringLiteral("全局变量")); sync();
    button("sendRowAdd")->click(); sync();
    QCOMPARE(targets(), std::vector<SharedTargetId>{x});
    const auto subscribe = exercise_dialog(inspector, *button("sendSubscribe"), {[](QDialog& dialog) -> QPushButton* {
        auto* tree = dialog.findChild<QTreeWidget*>("bindingResultTree");
        if (!tree) { return nullptr; }
        for (auto* producer : tree->findItems(QStringLiteral("实测"), Qt::MatchContains | Qt::MatchRecursive)) {
            if (producer->childCount()) { tree->setCurrentItem(producer->child(0)); return accept_button(dialog); }
        }
        return nullptr;
    }});
    QVERIFY2(subscribe.isEmpty(), qPrintable(subscribe));
    sync();
    const auto x_source = rows()->topLevelItem(0)->data(0, Qt::UserRole).toString();
    button("sendRowAdd")->click(); sync();
    rows()->setCurrentItem(rows()->topLevelItem(1));
    const auto constant = exercise_dialog(inspector, *button("sendConstant"), {[](QDialog& dialog) -> QPushButton* {
        auto* value = qobject_cast<QInputDialog*>(&dialog);
        if (!value) { return nullptr; }
        value->setTextValue("7");
        return accept_button(dialog);
    }});
    QVERIFY2(constant.isEmpty(), qPrintable(constant)); sync();
    rows()->setCurrentItem(rows()->topLevelItem(1));
    auto& undo = canvas.undoStack();
    const int before = undo.index();
    button("sendRowUp")->click(); sync();
    QCOMPARE(undo.index(), before + 1);
    QCOMPARE(targets(), (std::vector<SharedTargetId>{y, x}));
    QCOMPARE(rows()->topLevelItem(1)->data(0, Qt::UserRole).toString(), x_source);
    undo.undo(); sync();
    QCOMPARE(targets(), (std::vector<SharedTargetId>{x, y}));
    undo.redo(); sync();
    QVERIFY(controller->runs().empty());
    window.findChild<QAction*>("runWorkflow")->trigger();
    QTRY_VERIFY(controller->can_start() && controller->runs().size() == 1);
    QCOMPARE(read(controller, x).current_value, DataValue::integer(42));
    QCOMPARE(read(controller, y).current_value, DataValue::integer(7));
    const auto result = [&] { return inspector.findChild<QPlainTextEdit*>("sendResult")->toPlainText(); };
    QTRY_VERIFY(result().contains(QStringLiteral("已更新")));
    const auto historical = result();
    inspector.findChild<QComboBox*>("sendDestination")->setCurrentText(QStringLiteral("数据队列")); sync();
    QCOMPARE(result(), historical);
    QCOMPARE(read(controller, x).revision, 1ULL);
    QCOMPARE(read(controller, y).revision, 1ULL);
    undo.undo(); sync();
    QTemporaryDir temporary;
    const auto path = std::filesystem::path(temporary.path().toStdWString()) / L"send";
    window.transfer_document(path, infrastructure::SolutionTransfer::SaveAs);
    QTRY_VERIFY(!window.file_busy() && std::filesystem::exists(path / "solution.json"));
    EditorWindow reopened(canvas_example(), catalog);
    reopened.open_document(path);
    QTRY_VERIFY(!reopened.file_busy() && reopened.draft().id == draft.id);
    auto* second = reopened.findChild<RunController*>();
    reopened.findChild<QAction*>("runWorkflow")->trigger();
    QTRY_VERIFY(second->can_start() && second->runs().size() == 1);
    QCOMPARE(read(second, x).current_value, DataValue::integer(42));
    QCOMPARE(read(second, y).current_value, DataValue::integer(7));
    reopened.show();
    QVERIFY(scene(reopened).reveal_node(sender));
    auto& reopened_inspector = properties(reopened);
    const auto manual = exercise_dialog(reopened_inspector, *reopened.findChild<QPushButton*>("debugConfiguredNode"), {
        [&](QDialog& dialog) -> QPushButton* {
            auto* value = dialog.findChild<QLineEdit*>("runInputValue." + x_source);
            if (!value) { return nullptr; }
            value->setText("101");
            return accept_button(dialog);
        }});
    QVERIFY2(manual.isEmpty(), qPrintable(manual));
    QTRY_VERIFY(second->can_start() && second->runs().size() == 2);
    QCOMPARE(read(second, x).current_value, DataValue::integer(101));
    QCOMPARE(read(second, y).revision, 2ULL);
    auto* history = reopened.findChild<QTreeWidget*>("moduleHistoryTable");
    QTRY_VERIFY(history && history->topLevelItemCount() == 2);
    const auto receipt = [&] { return reopened_inspector.findChild<QPlainTextEdit*>("sendResult")->toPlainText(); };
    QTRY_VERIFY(receipt().contains(QStringLiteral("X · 101")));
    history->setCurrentItem(history->topLevelItem(1));
    QTRY_VERIFY(!reopened.findChild<QCheckBox*>("followLatest")->isChecked() && receipt().contains(QStringLiteral("X · 42")));
    QVERIFY(!receipt().contains(QStringLiteral("X · 101")));
    QCOMPARE(read(second, x).current_value, DataValue::integer(101));
    QCOMPARE(read(second, x).revision, 2ULL);
}

void InspectorTests::edits_integer_branch_routes()
{
    const auto tools = take(app::make_tool_registry());
    auto draft = canvas_example();
    auto& definition = draft.workflows.front();
    const auto flow_id = definition.id;
    const auto good = node_named(definition, "Left check").id;
    const auto bad = node_named(definition, "Right check").id;
    const auto fault_target = node_named(definition, "Finish").id;
    const auto count_field = key<FieldId>("count");
    const auto sample = take(DataType::record(key<SchemaId>("test.branch.sample"), 1, {{count_field, DataType::integer()}}));
    definition.interface.inputs.push_back({key<InputId>("measurements"), "工件测量", DataType::list(sample)});
    ControlGraphModel model(std::move(draft), flow_id, tools);
    ControlScene scene(model);
    QVERIFY(scene.add_tool(key<ToolTypeId>("visionpro.logic.branch"), {50, 50}));
    const auto branch = scene.selected_nodes().front();
    const auto card = model.canvas_id(branch);
    QVERIFY(model.ports(card).empty());
    QVERIFY(!model.connectionPossible({card, 0, model.canvas_id(good), 0}));
    EditorInspector inspector(model, scene, tools);
    inspector.pin(NodeTarget{flow_id, branch});
    inspector.resize(600, 680);
    inspector.show();
    const auto table = [&] { return inspector.findChild<QTreeWidget*>("branchRoutes"); };
    const auto button = [&](const char* name) { return inspector.findChild<QPushButton*>(name); };
    const auto radio = [&](const char* name) { return inspector.findChild<QRadioButton*>(name); };
    const auto current = [&]() -> const Node& { return *find_node(model.draft().workflows.front(), branch); };
    const auto rules = [&] { return take(tools::integer_branch::decode_routes(*source_value(current(), "routes"))); };
    const auto sync = [&] { QCoreApplication::processEvents(); inspector.refresh(); };
    const auto links = [&](NodeId source) {
        std::vector<ControlLink> found;
        for (const auto& link : model.draft().workflows.front().control_links) {
            if (link.source == source) { found.push_back(link); }
        }
        return found;
    };
    const auto edit = [&](const char* action, const QString& name, const QString& value, const QString& target) {
        return exercise_dialog(inspector, *button(action), {[&](QDialog& dialog) -> QPushButton* {
            if (dialog.findChild<QLineEdit*>("branchRouteId")) { return nullptr; }
            dialog.findChild<QLineEdit*>("branchRouteName")->setText(name);
            dialog.findChild<QLineEdit*>("branchRouteValue")->setText(value);
            auto* targets = dialog.findChild<QListWidget*>("branchRouteTargets");
            const auto choices = targets->findItems(target + u'\n', Qt::MatchStartsWith);
            if (choices.size() != 1) { return nullptr; }
            choices.front()->setCheckState(Qt::Checked);
            return accept_button(dialog);
        }});
    };
    QVERIFY(radio("branchModeValue") && radio("branchModeValue")->isChecked());
    QVERIFY(radio("branchModeBit") && !radio("branchModeBit")->isChecked());
    QVERIFY(!inspector.findChild<QTabBar*>("moduleConfigTabs")->isVisible());
    QCOMPARE(table()->headerItem()->text(1), QStringLiteral("条件输入值"));
    QVERIFY(binding_button(inspector, "value"));
    const auto subscription = exercise_dialog(inspector, *binding_button(inspector, "value"), {
        [](QDialog& dialog) { return dialog.findChild<QPushButton*>("setBindingSource"); },
        [](QDialog& dialog) -> QPushButton* {
            auto* kind = dialog.findChild<QComboBox*>("choice");
            return kind && select_choice(*kind, QStringLiteral("公开输入")) ? accept_button(dialog) : nullptr;
        },
        [](QDialog& dialog) -> QPushButton* {
            auto* input = advanced_binding_source(dialog);
            auto* path = dialog.findChild<QLineEdit*>("bindingSelector");
            if (!input || !path || !select_choice(*input, QStringLiteral("工件测量"), true)) { return nullptr; }
            path->setText("0/count");
            return accept_button(dialog);
        }, accept_button});
    QVERIFY2(subscription.isEmpty(), qPrintable(subscription));
    sync();
    const auto* input_binding = binding_for(model, branch, key<InputId>("value"));
    QVERIFY(input_binding && input_binding->sources.size() == 1);
    const auto* source = std::get_if<ScopedInputReference>(&input_binding->sources[0]);
    const Selector expected{ElementSelection{0}, FieldSelection{count_field}};
    QVERIFY(source && source->selector == expected);
    QVERIFY(edit("branchAdd", "合格", "9223372036854775807", "Left check").isEmpty());
    sync();
    QVERIFY(edit("branchAdd", "复核", "-9223372036854775808", "Right check").isEmpty());
    sync();
    QCOMPARE(table()->topLevelItemCount(), 2);
    const auto accepted = key<ControlOutputId>(table()->topLevelItem(0)->data(0, Qt::UserRole).toString().toStdString());
    const auto rejected = key<ControlOutputId>(table()->topLevelItem(1)->data(0, Qt::UserRole).toString().toStdString());
    QVERIFY(accepted != rejected);
    const auto fault = key<ControlOutputId>("fault");
    const auto initial = links(branch);
    QVERIFY(initial.size() == 2 && initial[0].output == accepted && initial[0].target == good
        && initial[1].output == rejected && initial[1].target == bad);
    const auto target = table()->topLevelItem(0)->text(0);
    QVERIFY(target.contains("Left check") && target.contains(QString::fromStdString(good.to_string())));
    QVERIFY(model.connectionExists({card, 0, model.canvas_id(good), 0}));
    QVERIFY(model.connectionExists({card, 1, model.canvas_id(bad), 0}));
    const auto original_rules = rules();
    const auto before_mode = scene.undoStack().index();
    radio("branchModeBit")->click(); sync();
    QCOMPARE(scene.undoStack().index(), before_mode + 1);
    QCOMPARE(source_enum(current(), "mode", "Value"), std::string_view("Bit"));
    QCOMPARE(table()->headerItem()->text(1), QStringLiteral("位序"));
    QVERIFY(inspector.findChild<QLabel*>("branchModeHint")->text().contains(QStringLiteral("0 为最低位")));
    for (int row = 0; row < 2; ++row) {
        const auto* item = table()->topLevelItem(row);
        QVERIFY(item->text(1).contains(QString::number(original_rules[row].value)));
        QVERIFY(item->text(1).contains(QStringLiteral("0～63")) && !item->icon(1).isNull());
    }
    QVERIFY(rules() == original_rules);
    QCOMPARE(links(branch)[0].id, initial[0].id);
    QCOMPARE(links(branch)[1].id, initial[1].id);
    scene.undoStack().undo(); sync();
    QVERIFY(radio("branchModeValue")->isChecked());
    QCOMPARE(table()->topLevelItem(0)->text(1), QStringLiteral("9223372036854775807"));
    QCOMPARE(table()->topLevelItem(1)->text(1), QStringLiteral("-9223372036854775808"));
    scene.undoStack().redo(); sync();
    QVERIFY(radio("branchModeBit")->isChecked());
    table()->setCurrentItem(table()->topLevelItem(0));
    QVERIFY(edit("branchEdit", "送检", "3", "Left check").isEmpty());
    sync();
    QCOMPARE(table()->topLevelItem(0)->text(1), QStringLiteral("3"));
    QVERIFY(table()->topLevelItem(0)->icon(1).isNull());
    QVERIFY(table()->topLevelItem(1)->text(1).contains(QStringLiteral("0～63")));
    QCOMPARE(links(branch)[0].id, initial[0].id);
    QCOMPARE(model.portData(card, QtNodes::PortType::Out, 0, QtNodes::PortRole::Caption).toString(), QStringLiteral("送检"));
    scene.undoStack().undo(); sync();
    QVERIFY(rules() == original_rules);
    scene.undoStack().redo(); sync();
    table()->setCurrentItem(table()->topLevelItem(1));
    QVERIFY(edit("branchEdit", "复核", "2", "Right check").isEmpty()); sync();
    const auto fixed_rules = rules();
    QVERIFY(fixed_rules[0].id == accepted && fixed_rules[0].value == 3);
    QVERIFY(fixed_rules[1].id == rejected && fixed_rules[1].value == 2);

    QVERIFY(scene.edit_draft("configure error outlet", [&](Solution& candidate) -> Result<std::monostate> {
        auto& nodes = candidate.workflows.front().nodes;
        std::ranges::find(nodes, branch, &Node::id)->execution_policy.error_output = fault;
        return std::monostate{};
    }));
    QVERIFY(scene.connect_control({card, 2, model.canvas_id(fault_target), 0}));
    sync();
    const auto error_edge = links(branch).back().id;
    table()->setCurrentItem(table()->topLevelItem(0));
    const auto before = scene.undoStack().index();
    button("branchRemove")->click(); sync();
    QCOMPARE(scene.undoStack().index(), before + 1);
    QVERIFY(links(branch).size() == 2 && links(branch).front().id == initial[1].id && links(branch).back().id == error_edge);
    QVERIFY(model.connectionExists({card, 0, model.canvas_id(bad), 0}));
    scene.undoStack().undo(); sync();
    QCOMPARE(links(branch).front().id, initial[0].id);
    QVERIFY(radio("branchModeBit")->isChecked() && rules() == fixed_rules);
    scene.undoStack().redo(); sync();
    QCOMPARE(table()->topLevelItemCount(), 1);
    scene.undoStack().undo(); sync();
    scene.clearSelection();
    for (const auto id : {branch, good, bad}) { scene.nodeGraphicsObject(model.canvas_id(id))->setSelected(true); }
    QVERIFY(scene.copy_selected_nodes() && scene.paste_nodes());
    const auto& copied = model.draft().workflows.front().nodes;
    const auto clone = std::ranges::find_if(copied, [&](const Node& n) { return n.id != branch && is_integer_branch(&n); });
    QVERIFY(clone != copied.end());
    const auto cloned = links(clone->id);
    QVERIFY(cloned.size() == 2 && cloned[0].output == accepted && cloned[1].output == rejected
        && cloned[0].target != good && cloned[1].target != bad);

    const auto invalid = take(IdFactory::generate<ControlLinkId>());
    QVERIFY(scene.edit_draft("load invalid ordinary edge and public export", [&](Solution& candidate) -> Result<std::monostate> {
        auto& flow = candidate.workflows.front();
        flow.control_links.push_back({invalid, branch, {}, good});
        const auto published = key<ControlOutputId>("quality");
        flow.interface.control_outputs.push_back({published, "质量"});
        flow.control_exports.push_back({published, branch, accepted});
        return std::monostate{};
    }));
    sync();
    DiagnosticLocation where;
    where.workflow = flow_id; where.node = branch; where.control_link = invalid;
    QVERIFY(inspector.focus_diagnostic_field(where));
    QVERIFY(button("branchRemoveInvalidLink"));
    button("branchRemoveInvalidLink")->click(); sync();
    QVERIFY(!button("branchRemoveInvalidLink"));
    QVERIFY(links(branch).size() == 3 && links(branch).front().id == initial.front().id);
    QSignalSpy failed(&scene, &ControlScene::edit_failed);
    table()->setCurrentItem(table()->topLevelItem(0));
    const auto index = scene.undoStack().index();
    button("branchRemove")->click(); sync();
    QCOMPARE(failed.count(), 1);
    QVERIFY(failed.front().front().toString().contains("quality"));
    QCOMPARE(scene.undoStack().index(), index);
    QCOMPARE(table()->topLevelItemCount(), 2);
    QCOMPARE(links(branch).size(), std::size_t{3});
}

void InspectorTests::edits_and_subscribes_condition_rows()
{
    auto tools = take(app::make_tool_registry());
    auto draft = canvas_example();
    auto& flow = draft.workflows.front();
    const auto flow_id = flow.id;
    flow.interface.inputs.push_back({key<InputId>("counts"), "多项计数", DataType::list(DataType::integer())});
    flow.interface.inputs.push_back({key<InputId>("reading"), "浮点测量", DataType::optional(DataType::real())});
    ControlGraphModel model(std::move(draft), flow_id, tools);
    ControlScene canvas(model);
    QVERIFY(canvas.add_tool(key<ToolTypeId>("visionpro.logic.condition_detection"), {50, 50}));
    const auto node_id = canvas.selected_nodes().front();
    EditorInspector inspector(model, canvas, tools);
    inspector.resize(520, 610);
    inspector.pin(NodeTarget{flow_id, node_id});
    inspector.show();
    auto* tabs = inspector.findChild<QTabBar*>("moduleConfigTabs");
    QCOMPARE(tabs->tabText(0), QStringLiteral("基本参数"));
    QCOMPARE(tabs->tabText(1), QStringLiteral("结果显示"));
    QVERIFY(!tabs->isTabVisible(2));
    const auto current = [&] { return inspector.findChild<QTableView*>("conditionTable"); };
    const auto add = [&] { inspector.findChild<QPushButton*>("conditionAdd")->click(); };
    const auto sync = [&] {
        QCoreApplication::processEvents(); // Qt queues commitData after Return in an item delegate.
        inspector.refresh();               // Read back the command's persisted draft.
    };
    const auto edit = [&](int row, int column, const QString& text) {
        auto* table = current();
        const auto index = table->model()->index(row, column);
        table->setCurrentIndex(index);
        table->edit(index);
        auto* field = table->findChild<QLineEdit*>();
        if (!field) { return false; }
        field->setText(text);
        QTest::keyClick(field, Qt::Key_Return);
        sync();
        return current()->model()->index(row, column).data().toString() == text;
    };
    const auto subscribe = [&](const QString& name, const QString& path) {
        return exercise_dialog(inspector, *inspector.findChild<QPushButton*>("conditionSubscribe"), {[&](QDialog& dialog) {
            auto* source = advanced_binding_source(dialog);
            if (!source || !select_choice(*source, name, true)) { return static_cast<QPushButton*>(nullptr); }
            dialog.findChild<QLineEdit*>("bindingSelector")->setText(path);
            return accept_button(dialog);
        }});
    };
    QCOMPARE(current()->model()->rowCount(), 0);
    add();
    QTRY_COMPARE(current()->model()->rowCount(), 1);
    const auto id = current()->model()->index(0, 0).data(Qt::UserRole).toString();
    const auto integer = key<InputId>(id.toStdString());
    QVERIFY(edit(0, 1, QStringLiteral("检测计数")));
    QVERIFY(edit(0, 4, QStringLiteral("9223372036854775807")));
    QVERIFY(edit(0, 3, QStringLiteral("9007199254740993")));
    const auto count = subscribe(QStringLiteral("多项计数"), QStringLiteral("0"));
    QVERIFY2(count.isEmpty(), qPrintable(count));
    sync();
    const auto* binding = binding_for(model, node_id, integer);
    QVERIFY(binding && binding->conversion == ConversionKind::WrapOptional);
    const auto& input = std::get<ScopedInputReference>(binding->sources.front());
    QCOMPARE(input.input.text(), std::string_view("counts"));
    QCOMPARE(std::get<ElementSelection>(input.selector.at(0)).index, std::size_t{0});

    inspector.findChild<QComboBox*>("conditionType")->setCurrentIndex(1);
    add();
    QTRY_COMPARE(current()->model()->rowCount(), 2);
    QCOMPARE(current()->currentIndex().row(), 1);
    const auto real = key<InputId>(current()->currentIndex().data(Qt::UserRole).toString().toStdString());
    QVERIFY(edit(1, 4, QStringLiteral("1.0000000000000002")));
    const auto reading = subscribe(QStringLiteral("浮点测量"), {});
    QVERIFY2(reading.isEmpty(), qPrintable(reading));
    sync();
    const auto* optional = binding_for(model, node_id, real);
    QVERIFY(optional && optional->conversion == ConversionKind::Exact);

    inspector.findChild<QComboBox*>("conditionMode")->setCurrentIndex(1);
    sync();
    QCOMPARE(source_enum(*find_node(model.draft().workflows.front(), node_id), "judge_mode", "All"), std::string_view("Any"));
    QVERIFY(inspector.focus_condition(id));
    const int before_delete = canvas.undoStack().index();
    inspector.findChild<QPushButton*>("conditionRemove")->click();
    QTRY_COMPARE(current()->model()->rowCount(), 1);
    QCOMPARE(canvas.undoStack().index(), before_delete + 1);
    QVERIFY(!binding_for(model, node_id, integer));
    QVERIFY(binding_for(model, node_id, real));
    canvas.undoStack().undo();
    QTRY_COMPARE(current()->model()->rowCount(), 2);
    QVERIFY(binding_for(model, node_id, integer));
    QCOMPARE(current()->model()->index(0, 3).data().toString(), QStringLiteral("9007199254740993"));
    const auto type_cell = current()->model()->index(0, 0);
    QVERIFY(current()->model()->setData(type_cell, QStringLiteral("float")));
    sync();
    QCOMPARE(current()->model()->index(0, 0).data(Qt::UserRole).toString(), id);
    QCOMPARE(current()->model()->index(0, 1).data().toString(), QStringLiteral("检测计数"));
    QCOMPARE(current()->model()->index(0, 4).data().toString(), QStringLiteral("0"));
    QVERIFY(!binding_for(model, node_id, integer));
    canvas.undoStack().undo();
    sync();
    QVERIFY(binding_for(model, node_id, integer));
    tabs->setCurrentIndex(1);
    auto* check = inspector.findChild<QCheckBox*>("conditionText");
    QVERIFY(check->isVisible() && check->isChecked());
    check->click();
    const auto* placement = find_placement(model.draft(), flow_id, node_id);
    QVERIFY(placement && placement->condition_display && !placement->condition_display->text.visible);
}

void InspectorTests::reopens_feature_roi_and_display_configuration()
{
    auto tools = take(app::make_tool_registry());
    const auto blob_type = key<ToolTypeId>("visionpro.locate.blob_analysis");
    const auto threshold_type = key<ToolTypeId>("visionpro.image.threshold");
    if (!tools.find_descriptor(blob_type) || !tools.find_descriptor(threshold_type)) { QSKIP("Requires OpenCV."); }
    const auto flow = take(IdFactory::generate<WorkflowId>());
    const auto blob = take(IdFactory::generate<NodeId>()), threshold = take(IdFactory::generate<NodeId>());
    const auto frame = key<CoordinateSystemId>("camera");
    const auto image = key<InputId>("image");
    const Binding image_binding{image, {ScopedInputReference{flow, {}, image, {}}}};
    InputDescriptor port{image, "输入图像", DataType::image()};
    port.binding.allowed_sources = {BindingSourceKind::PublicInput};
    RegionDefinition region{take(IdFactory::generate<RegionId>()), frame, MeasurementUnit::Pixel,
        RegionPrimitive{frame, MeasurementUnit::Pixel, FullImageRegion{}}, {}};
    Binding roi{key<ParameterId>("roi"), {take(ConfigValue::region2d(region))}};
    Workflow graph{flow, "特征检测", {key<SchemaId>("test.feature_roi"), 1, {port}},
        {{blob, "查找目标", ToolConfiguration{blob_type, tools.find_descriptor(blob_type)->config_version}, {image_binding}},
         {threshold, "检测目标区域", ToolConfiguration{threshold_type, tools.find_descriptor(threshold_type)->config_version},
            {image_binding, roi}}}, {{take(IdFactory::generate<ControlLinkId>()), blob, {}, threshold}}, {}, {blob}};
    Solution draft{take(IdFactory::generate<SolutionId>()), "配置往返", 1, 1, {graph}};
    draft.coordinates.push_back({frame, CoordinateKind::Image, MeasurementUnit::Pixel, {0,0}, {1,0}, {0,-1}, Handedness::LeftHanded});
    ControlGraphModel model(std::move(draft), flow, tools);
    ControlScene canvas(model);
    EditorInspector inspector(model, canvas, tools);
    inspector.resize(500, 670);
    inspector.pin(NodeTarget{flow, threshold});
    std::array<std::byte, 80 * 60> pixels{};
    inspector.set_preview_image(take(ImageHandle::copy({80,60,80,{PixelDepth::UInt8,ChannelOrder::Mono}}, pixels, frame)));
    inspector.show();
    const auto edit = [&] { return inspector.findChild<QPushButton*>("editRegion"); };
    QVERIFY(edit());
    auto& undo = canvas.undoStack();
    const auto config = [&](const Solution& solution) -> const RegionDefinition& {
        return *source_value(*find_node(*find_workflow(solution, flow), threshold), "roi")->as_region2d();
    };
    const int before_drag = undo.index();
    const auto drawn = exercise_dialog(inspector, *edit(), {[](QDialog& dialog) -> QPushButton* {
        auto* mode = dialog.findChild<QComboBox*>("roiSource");
        auto* view = dialog.findChild<ImageView*>("roiImageView");
        if (!mode || !view || !select_choice(*mode, QStringLiteral("旋转矩形"))) { return nullptr; }
        dialog.findChild<QLineEdit*>("roiX")->setText("30");
        dialog.findChild<QLineEdit*>("roiY")->setText("25");
        dialog.findChild<QLineEdit*>("roiWidth")->setText("20");
        dialog.findChild<QLineEdit*>("roiHeight")->setText("12");
        auto* viewport = view->viewport();
        QTest::mousePress(viewport, Qt::LeftButton, Qt::NoModifier, view->mapFromScene(QPointF(30,25)));
        QTest::mouseMove(viewport, view->mapFromScene(QPointF(32,26)));
        QTest::mouseRelease(viewport, Qt::LeftButton, Qt::NoModifier, view->mapFromScene(QPointF(35,28)));
        QTest::mousePress(viewport, Qt::LeftButton, Qt::NoModifier, view->mapFromScene(QPointF(35,28)));
        QTest::mouseRelease(viewport, Qt::LeftButton, Qt::NoModifier, view->mapFromScene(QPointF(40,31)));
        view->setFocus();
        QTest::keySequence(view, QKeySequence(QKeySequence::Undo));
        const auto center_x = [&] { return dialog.findChild<QLineEdit*>("roiX")->text().toDouble(); };
        if (std::abs(center_x() - 35) > 0.5) { return nullptr; }
        QTest::keySequence(view, QKeySequence(QKeySequence::Redo));
        if (std::abs(center_x() - 40) > 0.5) { return nullptr; }
        QTest::keySequence(view, QKeySequence(QKeySequence::Undo));
        return accept_button(dialog);
    }});
    QVERIFY2(drawn.isEmpty(), qPrintable(drawn));
    QCOMPARE(undo.index(), before_drag + 1);
    const auto& drawn_box = std::get<RotatedRect>(std::get<RegionPrimitive>(config(model.draft()).source).geometry);
    QVERIFY(std::abs(drawn_box.center_x - 35) < 0.5 && std::abs(drawn_box.center_y - 28) < 0.5);
    undo.undo();
    QCOMPARE(config(model.draft()).source, region.source);
    undo.redo();
    QCoreApplication::processEvents();
    const int initial = undo.index();
    const auto selected = exercise_dialog(inspector, *edit(), {[](QDialog& dialog) -> QPushButton* {
        auto* mode = dialog.findChild<QComboBox*>("roiSource");
        if (!mode || !select_choice(*mode, QStringLiteral("继承区域"))) { return nullptr; }
        return dialog.findChild<QPushButton*>("roiFeaturePicker");
    }, [](QDialog& dialog) -> QPushButton* {
        auto* tree = dialog.findChild<QTreeWidget*>("bindingResultTree");
        if (!tree) { return nullptr; }
        const auto fields = tree->findItems(QStringLiteral("旋转框"), Qt::MatchRecursive | Qt::MatchExactly);
        if (fields.size() != 1) { return nullptr; }
        tree->setCurrentItem(fields.front());
        return accept_button(dialog);
    }, accept_button});
    QVERIFY2(selected.isEmpty(), qPrintable(selected));
    QCOMPARE(undo.index(), initial + 1);
    const auto items = key<OutputId>("items");
    const InheritedRegion expected{flow, blob, items, frame, MeasurementUnit::Pixel, 0, {},
        {ElementSelection{0}, FieldSelection{key<FieldId>("rotated_box")}}, RegionInterpretation::RotatedBox};
    QCOMPARE(std::get<InheritedRegion>(config(model.draft()).source), expected);
    const UpstreamDisplayItem box{{flow, blob, items, {}}, key<SchemaId>("blob_boxes")};
    QVERIFY(canvas.edit_upstream_display(flow, threshold, [&](UpstreamDisplay& layers) { layers.push_back(box); }));
    QVERIFY(canvas.edit_threshold_display(flow, threshold, [](ThresholdDisplay& d) {
        d.caption = "本轮目标";
        d.text.visible = true;
        d.font_size = 21;
    }));
    undo.undo();
    undo.undo();
    undo.undo();
    QVERIFY(std::holds_alternative<RegionPrimitive>(config(model.draft()).source));
    for (int i = 0; i < 3; ++i) { undo.redo(); }
    QCOMPARE(config(model.draft()).id, region.id);
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const std::filesystem::path path(directory.path().toStdWString());
    take(infrastructure::write_new_solution(path, model.draft()));
    const auto document = take(infrastructure::load_solution(path, tools));
    QVERIFY(document.can_save());
    const auto& reopened = document.solution();
    QCOMPARE(std::get<InheritedRegion>(config(reopened).source), expected);
    QCOMPARE(config(reopened).id, region.id);
    const auto* node = find_node(*find_workflow(reopened, flow), threshold);
    QVERIFY(node);
    const auto input = std::ranges::find(node->bindings, image_binding.target, &Binding::target);
    QVERIFY(input != node->bindings.end() && input->sources == image_binding.sources);
    const auto* placement = find_placement(reopened, flow, threshold);
    QVERIFY(placement && placement->upstream_display == UpstreamDisplay{box} && placement->threshold_display);
    QCOMPARE(placement->threshold_display->caption, std::string("本轮目标"));
    QCOMPARE(placement->threshold_display->font_size, 21);
}

void InspectorTests::subscribes_to_blob_centroid_from_result_tree()
{
    using namespace tools::formatting;
    const auto registry = take(app::make_tool_registry());
    const auto tool = key<ToolTypeId>("visionpro.locate.blob_analysis");
    if (!registry.find_descriptor(tool)) { QSKIP("Blob analysis requires OpenCV."); }
    const auto flow_id = take(IdFactory::generate<WorkflowId>());
    const auto blob = take(IdFactory::generate<NodeId>()), formatter = take(IdFactory::generate<NodeId>()), later = take(IdFactory::generate<NodeId>());
    const auto image = key<InputId>("image"), field = key<InputId>("centroid_x");
    const auto frame = key<CoordinateSystemId>("camera");
    const std::vector groups{Group{key<SchemaId>("message"), "检测", {{field, Scalar::Real, false, false, {}, take(parse_spec("%.1f"))}}}};
    const Binding from_image{image, {ScopedInputReference{flow_id, {}, image, {}}}};
    Workflow flow{flow_id, "检测", {key<SchemaId>("test.blob.selector"), 1, {{image, "图像", DataType::image()}}},
        {{blob, "上游 Blob", ToolConfiguration{tool, 1}, {from_image}},
         {formatter, "格式化", ToolConfiguration{key<ToolTypeId>(tool_id), 1}, {{key<ParameterId>("groups"), {take(encode_groups(groups))}}}},
         {later, "后序 Blob", ToolConfiguration{tool, 1}, {from_image}}},
        {{take(IdFactory::generate<ControlLinkId>()), blob, {}, formatter}, {take(IdFactory::generate<ControlLinkId>()), formatter, {}, later}},
        {}, {blob}};
    Solution draft{take(IdFactory::generate<SolutionId>()), "检测", infrastructure::solution_format_version, 1, {flow},
        {}, {}, {}, {{frame, CoordinateKind::Image, MeasurementUnit::Pixel, {0,0}, {1,0}, {0,-1}, Handedness::LeftHanded}}};
    ControlGraphModel model(std::move(draft), flow_id, registry);
    ControlScene scene(model);
    EditorInspector inspector(model, scene, registry);
    inspector.pin(NodeTarget{flow_id, formatter});
    inspector.show();
    auto* subscribe = inspector.findChild<QPushButton*>("formatRuleSubscribe");
    QVERIFY(subscribe && subscribe->isEnabled());
    const auto edit = exercise_dialog(inspector, *subscribe, {[](QDialog& dialog) -> QPushButton* {
        auto* tree = dialog.findChild<QTreeWidget*>("bindingResultTree");
        if (!tree || dialog.findChild<QLineEdit*>("bindingSelector")->isVisible()
            || !tree->findItems("后序 Blob", Qt::MatchContains | Qt::MatchRecursive).isEmpty()) { return nullptr; }
        for (auto* item : tree->findItems("X", Qt::MatchExactly | Qt::MatchRecursive)) {
            auto* centroid = item->parent();
            if (!centroid || centroid->text(0) != QStringLiteral("质心")) { continue; }
            auto* element = centroid->parent();
            if (!element || !element->parent() || element->parent()->text(0) != QStringLiteral("逐体结果")) { continue; }
            tree->setCurrentItem(item);
            return accept_button(dialog);
        }
        return nullptr;
    }});
    QVERIFY2(edit.isEmpty(), qPrintable(edit));
    const auto* binding = binding_for(model, formatter, field);
    const OutputReference expected{flow_id, blob, key<OutputId>("items"),
        {ElementSelection{0}, FieldSelection{key<FieldId>("centroid")}, FieldSelection{key<FieldId>("x")}}};
    QVERIFY(binding && binding->sources == std::vector<BindingSource>{expected} && binding->conversion == ConversionKind::WrapOptional);

    std::array<std::byte, 32> pixels;
    pixels.fill(std::byte{255});
    pixels[2] = pixels[3] = std::byte{0};
    const auto handle = take(ImageHandle::copy({8, 4, 8, {PixelDepth::UInt8, ChannelOrder::Mono}}, pixels, frame));
    auto session = take(WorkflowSession::create(registry));
    const auto snapshot = take(session->activate(model.draft()));
    const auto request = take(RunRequest::create(snapshot, WorkflowTarget{flow_id}, {{image, take(DataValue::image({handle}))}},
        {TriggerKind::Manual, key<SchemaId>("test.blob.selector")}));
    auto submission = session->submit(request);
    QVERIFY(std::holds_alternative<RunHandle>(submission));
    const auto run = std::get<RunHandle>(submission);
    const auto done = take(run.wait(RunWaitTarget::Quiescence, std::chrono::steady_clock::now() + std::chrono::seconds(5)));
    QCOMPARE(done.progress.status, ExecutionStatus::Succeeded);
    const auto record = result_for(run, formatter);
    QCOMPARE(*std::get<DataValue>(record.output(key<OutputId>("text"))->content).as_string(), std::string("2.5"));
}

void InspectorTests::configures_blob_analysis()
{
    auto tools = take(app::make_tool_registry());
    const auto type = key<ToolTypeId>("visionpro.locate.blob_analysis");
    if (!tools.find_descriptor(type)) { QSKIP("Blob analysis requires OpenCV."); }
    auto draft = canvas_example();
    const auto flow = draft.workflows.front().id;
    ControlGraphModel model(std::move(draft), flow, tools);
    ControlScene canvas(model);
    QVERIFY(canvas.add_tool(type, {50, 50}));
    const auto node = canvas.selected_nodes().front();
    EditorInspector inspector(model, canvas, tools);
    inspector.resize(480, 620);
    inspector.pin(NodeTarget{flow, node});
    inspector.show();
    auto* tabs = inspector.findChild<QTabBar*>("moduleConfigTabs");
    QCOMPARE(tabs->tabText(1), QStringLiteral("运行参数"));
    QCOMPARE(tabs->tabText(2), QStringLiteral("结果显示"));
    QVERIFY(binding_button(inspector, "image"));
    QVERIFY(inspector.findChild<QPushButton*>("editRegion"));
    const auto choose = [&](const char* field, const QString& text) {
        auto* combo = constant_editor<QComboBox>(inspector, field);
        if (!combo || !select_choice(*combo, text)) { return false; }
        combo->activated(combo->currentIndex());
        return true;
    };
    const auto edit_region = [&] { return inspector.findChild<QPushButton*>("editRegion"); };
    const int before_roi = canvas.undoStack().index();
    const auto cancelled_roi = exercise_dialog(inspector, *edit_region(), {[](QDialog& dialog) {
        return dialog.findChild<QDialogButtonBox*>()->button(QDialogButtonBox::Cancel);
    }});
    QVERIFY2(cancelled_roi.isEmpty(), qPrintable(cancelled_roi));
    QCOMPARE(canvas.undoStack().index(), before_roi);
    const auto accepted_roi = exercise_dialog(inspector, *edit_region(), {[](QDialog& dialog) {
        auto* frames = dialog.findChild<QComboBox*>("roiFrame");
        if (!frames || frames->count() == 0) { return static_cast<QPushButton*>(nullptr); }
        frames->setCurrentIndex(0);
        return accept_button(dialog);
    }});
    QVERIFY2(accepted_roi.isEmpty(), qPrintable(accepted_roi));
    QCOMPARE(canvas.undoStack().index(), before_roi + 1);
    canvas.undoStack().undo();
    QCoreApplication::processEvents();
    QVERIFY(choose("roi_mode", QStringLiteral("图像")));
    QTRY_VERIFY(binding_button(inspector, "mask_source") && binding_button(inspector, "mask_source")->isVisible());
    QVERIFY(!binding_button(inspector, "placement"));
    tabs->setCurrentIndex(1);
    QVERIFY(constant_editor<QSpinBox>(inspector, "low_threshold"));
    QVERIFY(choose("threshold_method", QStringLiteral("双阈值")));
    QTRY_VERIFY(constant_editor<QSpinBox>(inspector, "high_threshold"));
    QVERIFY(!constant_editor<QComboBox>(inspector, "polarity"));
    QVERIFY(choose("threshold_method", QStringLiteral("自动阈值")));
    QTRY_VERIFY(inspector.findChild<QLabel*>("blobAutomaticThreshold"));
    QVERIFY(!constant_editor<QSpinBox>(inspector, "low_threshold"));
    QVERIFY(!constant_editor<QComboBox>(inspector, "connectivity"));
    inspector.findChild<QToolButton*>("blobAdvanced")->click();
    QVERIFY(constant_editor<QComboBox>(inspector, "connectivity"));
    QVERIFY(choose("sort_key", QStringLiteral("扫描顺序")));
    QTRY_VERIFY(!constant_editor<QComboBox>(inspector, "sort_direction"));
    QVERIFY(constant_editor<QComboBox>(inspector, "connectivity"));
    tabs->setCurrentIndex(2);
    QVERIFY(choose("judge_count_enabled", QStringLiteral("是")));
    QTRY_VERIFY(constant_editor<QSpinBox>(inspector, "judge_count_min"));
    auto* bounds = inspector.findChild<QCheckBox*>("blobBounds");
    QVERIFY(bounds && bounds->isChecked());
    bounds->click();
    const auto* placement = find_placement(model.draft(), flow, node);
    QVERIFY(placement && placement->blob_display && !placement->blob_display->bounds.visible);
    canvas.undoStack().undo();
    QTRY_VERIFY(inspector.findChild<QCheckBox*>("blobBounds")->isChecked());
    const auto style = [&] { return inspector.findChild<QPushButton*>("blobBounds.style"); };
    const auto edit_style = [](QDialogButtonBox::StandardButton button) {
        return [button](QDialog& dialog) {
            dialog.findChild<QSpinBox*>("layerThickness")->setValue(4);
            return dialog.findChild<QDialogButtonBox*>()->button(button);
        };
    };
    const int before_style = canvas.undoStack().index();
    const auto cancel = exercise_dialog(inspector, *style(), {edit_style(QDialogButtonBox::Cancel)});
    QVERIFY2(cancel.isEmpty(), qPrintable(cancel));
    QCOMPARE(canvas.undoStack().index(), before_style);
    const auto apply = exercise_dialog(inspector, *style(), {edit_style(QDialogButtonBox::Ok)});
    QVERIFY2(apply.isEmpty(), qPrintable(apply));
    QCOMPARE(canvas.undoStack().index(), before_style + 1);
    QCOMPARE(find_placement(model.draft(), flow, node)->blob_display->bounds.style.thickness, 4);
    canvas.undoStack().undo();
    QVERIFY(!find_placement(model.draft(), flow, node)->blob_display);
}

void InspectorTests::preserves_full_width_values_and_defaults()
{
    auto entries = tools::simulation_registrations();
    auto& tool = std::ranges::find_if(entries, [](const auto& item) {
        return item.descriptor.id.text() == "visionpro.sim.add";
    })->descriptor;
    const auto fixed = [&](std::string_view name, const ConfigValue& initial) -> ParameterDescriptor& {
        ParameterDescriptor parameter{key<ParameterId>(name), std::string(name), initial.type(), false, initial};
        parameter.binding.time = BindingTime::SnapshotBuild;
        tool.parameters.push_back(std::move(parameter));
        return tool.parameters.back();
    };
    fixed("gain", take(ConfigValue::real(0.25))).constraints.real_range = RealRange{-1, 1};
    fixed("label", take(ConfigValue::string("sample"))).constraints.max_length = 12;
    fixed("enabled", ConfigValue::boolean(true));
    const auto mode = take(DataType::enumeration(key<SchemaId>("test.mode"), 1,
        {{key<EnumMemberId>("First"), "First option"}, {key<EnumMemberId>("Last"), "Last option"}}));
    fixed("mode", take(ConfigValue::enumeration(mode, key<EnumMemberId>("First"))));
    const auto tools = take(ToolRegistry::create(entries));
    const auto draft = canvas_example();
    const auto node_id = node_named(draft.workflows.front(), "Reference").id;
    ControlGraphModel model(draft, draft.workflows.front().id, tools);
    ControlScene canvas(model);
    EditorInspector inspector(model, canvas, tools);
    inspector.resize(440, 640);
    inspector.show();
    QVERIFY(canvas.reveal_node(node_id));
    const auto write = [&](const QString& name, const char* text) {
        QLineEdit* field = nullptr;
        QTRY_VERIFY((field = constant_editor<QLineEdit>(inspector, name)));
        field->setFocus();
        field->selectAll();
        QTest::keyClicks(field, text);
        QTest::keyClick(field, Qt::Key_Return);
        QCoreApplication::processEvents();
    };
    const auto field_value = [&](const BindingTarget& target) -> const ConfigValue* {
        const auto& bindings = find_node(model.draft().workflows.front(), node_id)->bindings;
        const auto found = std::ranges::find(bindings, target, &Binding::target);
        return found == bindings.end() ? nullptr : std::get_if<ConfigValue>(&found->sources.front());
    };
    const auto gain = key<ParameterId>("gain"), label = key<ParameterId>("label");
    write(QStringLiteral("gain"), "2");
    QVERIFY(!field_value(gain) && canvas.undoStack().isClean());
    auto* invalid = constant_editor<QLineEdit>(inspector, QStringLiteral("gain"));
    auto* feedback = invalid->parentWidget()->findChild<QLabel*>(QStringLiteral("constantError"));
    QVERIFY(feedback && feedback->isVisible() && !feedback->text().isEmpty());
    // Moving the node changes the undo stack without rebuilding its binding fields.
    QVERIFY(canvas.move_nodes(std::array{CanvasMove{model.canvas_id(node_id), QPointF(310, 310)}}));
    write(QStringLiteral("gain"), "0.12500000000000003");
    QVERIFY(field_value(gain) && *field_value(gain)->as_float64() == 0.12500000000000003);
    write(QStringLiteral("left"), "9223372036854775807");
    QVERIFY(*field_value(key<InputId>("left"))->as_int64() == std::numeric_limits<std::int64_t>::max());
    write(QStringLiteral("label"), "updated");
    QVERIFY(field_value(label) && *field_value(label)->as_string() == "updated");
    for (const auto& name : {QStringLiteral("enabled"), QStringLiteral("mode")}) {
        auto* combo = constant_editor<QComboBox>(inspector, name);
        QVERIFY(combo);
        combo->setFocus();
        QTest::keyClick(combo, name == QStringLiteral("mode") ? Qt::Key_End : Qt::Key_Home);
        QCoreApplication::processEvents();
    }
    QVERIFY(field_value(key<ParameterId>("enabled")) && !*field_value(key<ParameterId>("enabled"))->as_bool());
    QVERIFY(field_value(key<ParameterId>("mode")) && *field_value(key<ParameterId>("mode"))->as_enum() == key<EnumMemberId>("Last"));
    QCOMPARE(canvas.undoStack().count(), 6);
    // A stale editingFinished from the pre-undo form must not replace the redo entry.
    auto* pending = constant_editor<QLineEdit>(inspector, QStringLiteral("label"));
    QVERIFY(pending);
    pending->selectAll();
    QTest::keyClicks(pending, "discard");
    canvas.undoStack().undo();
    QTest::keyClick(pending, Qt::Key_Return);
    QVERIFY(canvas.undoStack().canRedo() && *field_value(label)->as_string() == "updated");
    while (canvas.undoStack().canUndo()) { canvas.undoStack().undo(); }
    QVERIFY(!field_value(gain) && !field_value(label) && !field_value(key<ParameterId>("enabled"))
        && !field_value(key<ParameterId>("mode")));
}

void InspectorTests::locates_diagnostic_field()
{
    QFETCH(bool, parameter);
    auto draft = canvas_example();
    auto& nodes = draft.workflows.front().nodes;
    auto child = std::ranges::find(nodes, std::string{"Prepare"}, &Node::name);
    QVERIFY(child != nodes.end());
    child->configuration = ToolConfiguration{key<ToolTypeId>("visionpro.calc.int64"), 1};
    const auto field = parameter ? QStringLiteral("operation") : QStringLiteral("left");
    if (parameter) {
        child->bindings.push_back({key<ParameterId>("operation"), {ConfigValue::integer(99)}});
    } else {
        std::erase_if(child->bindings, [](const Binding& item) { return item.target == BindingTarget{key<InputId>("left")}; });
    }
    const auto node = child->id;
    EditorWindow window(std::move(draft), take(app::make_tool_registry()));
    window.show();
    auto* list = window.findChild<QListWidget*>(QStringLiteral("editorDiagnostics"));
    auto* opener = window.findChild<QToolButton*>(QStringLiteral("openDiagnostics"));
    QVERIFY(list && opener);
    QTRY_COMPARE(list->count(), 1);
    QVERIFY2(list->item(0)->text().contains(field), qPrintable(list->item(0)->text()));
    opener->setFocus();
    QTest::keyClick(opener, Qt::Key_Space);
    QTRY_VERIFY(list->hasFocus());
    if (parameter) {
        const auto point = list->visualItemRect(list->currentItem()).center();
        QTest::mouseClick(list->viewport(), Qt::LeftButton, Qt::NoModifier, point);
        QTest::mouseDClick(list->viewport(), Qt::LeftButton, Qt::NoModifier, point);
    } else {
        QTest::keyClick(list, Qt::Key_Return);
    }
    QPointer<QDialog> properties = window.findChild<QDialog*>(QStringLiteral("propertiesDialog"));
    QTRY_VERIFY(properties && properties->isVisible() && !properties->isModal());
    QVERIFY(scene(window).selected_nodes() == std::vector<NodeId>{node});
    if (!parameter) {
        auto* input = constant_editor<QLineEdit>(*properties, field);
        QVERIFY(input);
        QTRY_VERIFY(input->hasFocus());
        auto* viewport = properties->findChild<QScrollArea*>()->viewport();
        QVERIFY(viewport->rect().contains(input->mapTo(viewport, input->rect().center())));
        QTest::keyClicks(input, "7");
        bool unexpected_modal = false;
        QTimer guard;
        guard.setSingleShot(true);
        connect(&guard, &QTimer::timeout, [&] {
            if (auto* modal = qobject_cast<QDialog*>(QApplication::activeModalWidget())) {
                unexpected_modal = true;
                modal->reject();
            }
        });
        guard.start(0);
        QTest::keyClick(input, Qt::Key_Return);
        guard.stop();
        QVERIFY(!unexpected_modal);
        QTRY_COMPARE(list->count(), 0);
        QVERIFY(properties && properties->isVisible());
        return;
    }
    auto* button = binding_button(*properties, field);
    QVERIFY(button);
    QTRY_VERIFY(button->hasFocus());
    auto* viewport = properties->findChild<QScrollArea*>()->viewport();
    QVERIFY(viewport->rect().contains(button->mapTo(viewport, button->rect().center())));
    bool opened = false;
    QTimer::singleShot(0, button, [&] {
        if (auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget())) {
            opened = dialog->findChild<QPushButton*>(QStringLiteral("setBindingSource"));
            QTest::keyClick(dialog, Qt::Key_Escape);
        }
    });
    QTest::keyClick(button, Qt::Key_Space);
    QVERIFY(opened);
    QVERIFY(properties && properties->isVisible());
    QVERIFY(!QApplication::activeModalWidget());
}

void InspectorTests::locates_workflow_input_from_inside_group()
{
    auto draft = canvas_example();
    auto& flow = draft.workflows.front();
    const auto frame = key<InputId>("frame");
    flow.interface.inputs = {{frame, "Frame", DataType::integer()},
        {key<InputId>("batch"), "Batch", DataType::integer()}};
    flow.trigger = WorkflowTrigger{TriggerMode::External, key<SchemaId>("test.external"), frame};
    const auto child = node_named(flow, "Prepare").id;
    EditorWindow window(std::move(draft), registry());
    window.show();
    QVERIFY(scene(window).reveal_node(child));
    auto* list = window.findChild<QListWidget*>(QStringLiteral("editorDiagnostics"));
    auto* opener = window.findChild<QToolButton*>(QStringLiteral("openDiagnostics"));
    QVERIFY(list && opener);
    QTRY_COMPARE(list->count(), 1);
    QVERIFY2(list->item(0)->text().contains(QStringLiteral("batch")), qPrintable(list->item(0)->text()));
    QTest::keyClick(opener, Qt::Key_Space);
    QTRY_VERIFY(list->hasFocus());
    QTest::keyClick(list, Qt::Key_Return);
    auto* dialog = window.findChild<QDialog*>(QStringLiteral("propertiesDialog"));
    QTRY_VERIFY(dialog && dialog->isVisible() && !dialog->isModal());
    auto* ports = dialog->findChild<QListWidget*>(QStringLiteral("publicPorts"));
    QVERIFY(ports);
    QTRY_VERIFY(ports->hasFocus());
    QCOMPARE(ports->currentItem()->data(Qt::UserRole).toString(), QStringLiteral("batch"));
    QVERIFY(scene(window).selected_nodes().empty());
}

void InspectorTests::binds_camera_trigger_and_frame_as_one_edit()
{
    const auto catalog = take(app::make_tool_registry());
    const auto saved = take(infrastructure::load_solution(VISIONPRO_CAMERA_DIRECTORY, catalog));
    const auto& original = saved.solution().workflows.front();
    const auto id = original.nodes.front().id;
    EditorWindow window(saved.solution(), catalog);
    window.show();
    auto& canvas = scene(window);
    QVERIFY(canvas.reveal_node(id));
    auto& inspector = properties(window);
    auto* tabs = inspector.findChild<QTabBar*>("moduleConfigTabs");
    QVERIFY(tabs && tabs->isVisible());
    QCOMPARE(tabs->tabText(1), QStringLiteral("相机接入"));
    auto* devices = inspector.findChild<QComboBox*>("selectNodeResource");
    auto* manager = inspector.findChild<QToolButton*>("openSourceCameraManager");
    QVERIFY(devices && devices->isVisible() && devices->currentIndex() > 0);
    QVERIFY(manager && manager->isVisible() && !manager->icon().isNull());
    QCOMPARE(devices->itemText(0), QStringLiteral("未关联"));
    auto* scroll = inspector.findChild<QScrollArea*>();
    QTRY_COMPARE(scroll->horizontalScrollBar()->maximum(), 0);
    QVERIFY(scroll->viewport()->rect().contains(manager->mapTo(scroll->viewport(), manager->rect().bottomRight())));
    QVERIFY(!inspector.findChild<QComboBox*>("source_camera_input")->isVisible());
    tabs->setCurrentIndex(1);
    QPushButton* entry{};
    QTRY_VERIFY((entry = inspector.findChild<QPushButton*>("configureSourceCameraTrigger")) && entry->isVisible());
    const auto baseline = canvas.undoStack().count();
    const auto clicked = exercise_dialog(inspector, *entry, {[](QDialog& dialog) -> QPushButton* {
        auto* camera = dialog.findChild<QComboBox*>("triggerCameraDevice");
        auto* frame = dialog.findChild<QComboBox*>("sourceTriggerFrameInput");
        auto* image = dialog.findChild<QComboBox*>("triggerCameraImage");
        if (!camera || !frame || !image || !camera->currentText().contains("SIM-001")
            || frame->currentData() != "frame" || image->currentIndex() < 0) { return nullptr; }
        return accept_button(dialog);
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
        std::shared_ptr<WorkflowSession> session = take(WorkflowSession::create(catalog));
        take(session->activate(window.draft()));
        auto control = take(TriggerControl::start(session, flow.id));
        auto camera = take(infrastructure::CameraTriggerStream::open(window.draft(), flow.id, control));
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
        take(control->stop(TriggerStopMode::Drain, deadline));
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
    std::get<DeviceResource>(replacement.location).configuration = take(infrastructure::camera_device_config("SIM-002"));
    delivered.resources.push_back(replacement);
    delivered_flow.trigger->camera->device = replacement.id;
    EditorWindow linked_window(delivered, catalog);
    linked_window.show();
    QVERIFY(scene(linked_window).reveal_node(id));
    auto& linked_panel = properties(linked_window);
    auto* origin = linked_panel.findChild<QLabel*>("sourceDeliveredCamera");
    QVERIFY(origin && origin->text().contains(QStringLiteral("流程触发相机 B")));
    QVERIFY(!linked_panel.findChild<QComboBox*>("selectNodeResource"));
    linked_panel.findChild<QTabBar*>("moduleConfigTabs")->setCurrentIndex(1);
    auto* linked_edit = linked_panel.findChild<QPushButton*>("configureSourceCameraTrigger");
    QVERIFY(linked_edit && linked_edit->isEnabled());
    QVERIFY(exercise_dialog(linked_panel, *linked_edit, {[](QDialog& dialog) { return accept_button(dialog); }}).isEmpty());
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
    input_panel.findChild<QTabBar*>("moduleConfigTabs")->setCurrentIndex(1);
    auto* intake = input_panel.findChild<QComboBox*>("source_camera_input");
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
    protected_panel.findChild<QTabBar*>("moduleConfigTabs")->setCurrentIndex(1);
    QTRY_VERIFY((entry = protected_panel.findChild<QPushButton*>("configureSourceCameraTrigger")) && !entry->isEnabled());
    QVERIFY(protected_window.draft().workflows.front().trigger->source == key<SchemaId>("other.clock"));
    QVERIFY(protected_panel.findChild<QPushButton*>("openSourceWorkflowTrigger")->isEnabled());
}

void InspectorTests::edits_and_reloads_workflow_admission()
{
    const auto catalog = take(app::make_tool_registry());
    EditorWindow window(canvas_example(), catalog);
    window.show();
    auto& inspector = properties(window);
    auto* edit = inspector.findChild<QPushButton*>(QStringLiteral("editWorkflowAdmission"));
    QVERIFY(edit && edit->text().contains(QStringLiteral("1 running · 0 waiting · Busy")));
    const auto changed = exercise_dialog(inspector, *edit, {[](QDialog& dialog) -> QPushButton* {
        auto* in_flight = dialog.findChild<QLineEdit*>(QStringLiteral("maxInFlight"));
        auto* capacity = dialog.findChild<QLineEdit*>(QStringLiteral("queueCapacity"));
        auto* overflow = dialog.findChild<QComboBox*>(QStringLiteral("admissionOverflow"));
        if (!in_flight || !capacity || !overflow) { return nullptr; }
        in_flight->setText(QStringLiteral("2"));
        capacity->setText(QStringLiteral("3"));
        overflow->setCurrentIndex(1);
        return accept_button(dialog);
    }});
    QVERIFY2(changed.isEmpty(), qPrintable(changed));
    const WorkflowAdmission configured{2, 3, AdmissionOverflow::Reject};
    QVERIFY(window.draft().workflows.front().admission == configured);
    auto& history = scene(window).undoStack();
    history.undo();
    QVERIFY(window.draft().workflows.front().admission == WorkflowAdmission{});
    history.redo();
    QVERIFY(window.draft().workflows.front().admission == configured);

    QTemporaryDir scratch;
    QVERIFY(scratch.isValid());
    const auto directory = std::filesystem::path(scratch.path().toStdWString()) / L"admission";
    window.transfer_document(directory, infrastructure::SolutionTransfer::SaveAs);
    QTRY_VERIFY(!window.file_busy() && std::filesystem::exists(directory / "solution.json"));
    EditorWindow reopened(canvas_example(), catalog);
    reopened.open_document(directory);
    QTRY_VERIFY(!reopened.file_busy() && reopened.draft().workflows.front().admission == configured);
    const auto* saved = properties(reopened).findChild<QPushButton*>(QStringLiteral("editWorkflowAdmission"));
    QVERIFY(saved && saved->text().contains(QStringLiteral("2 running · 3 waiting · Reject")));
}

void InspectorTests::edits_connects_and_reopens_error_policy()
{
    const auto catalog = take(app::make_tool_registry());
    const auto source = take(IdFactory::generate<NodeId>());
    const auto handler = take(IdFactory::generate<NodeId>());
    const auto add = ToolConfiguration{key<ToolTypeId>("visionpro.sim.add"), 1};
    const auto left = key<InputId>("left"), right = key<InputId>("right");
    Workflow flow{take(IdFactory::generate<WorkflowId>()), "Recover", {key<SchemaId>("test.recovery"), 1},
        {{source, "Overflow", add, {{left, {ConfigValue::integer(std::numeric_limits<std::int64_t>::max())}},
            {right, {ConfigValue::integer(1)}}}},
         {handler, "Handle overflow", add, {{left, {ConfigValue::integer(40)}}, {right, {ConfigValue::integer(2)}}}}},
        {}, {}, {source}};
    const Solution draft{take(IdFactory::generate<SolutionId>()), "Recovery policy", 1, 1, {flow}};
    EditorWindow window(draft, catalog);
    window.show();
    auto& canvas = scene(window);
    QVERIFY(canvas.reveal_node(source));
    auto& inspector = properties(window);
    auto* tabs = inspector.findChild<QTabBar*>(QStringLiteral("moduleConfigTabs"));
    QVERIFY(tabs && tabs->isVisible());
    tabs->setCurrentIndex(1);
    QPushButton* edit{};
    QTRY_VERIFY((edit = inspector.findChild<QPushButton*>(QStringLiteral("editNodeExecutionPolicy"))) && edit->isVisible());
    const auto changed = exercise_dialog(inspector, *edit, {[](QDialog& dialog) -> QPushButton* {
        auto* timeout = dialog.findChild<QLineEdit*>(QStringLiteral("nodeTimeoutMs"));
        auto* retry = dialog.findChild<QLineEdit*>(QStringLiteral("nodeMaxRetries"));
        auto* outlet = dialog.findChild<QLineEdit*>(QStringLiteral("nodeErrorOutlet"));
        if (!timeout || !retry || !retry->isEnabled() || !outlet) { return nullptr; }
        timeout->setText(QStringLiteral("5000"));
        retry->setText(QStringLiteral("1"));
        outlet->setText(QStringLiteral("fault"));
        return accept_button(dialog);
    }});
    QVERIFY2(changed.isEmpty(), qPrintable(changed));
    const NodeExecutionPolicy expected{5000, 1, key<ControlOutputId>("fault")};
    QVERIFY(find_node(window.draft().workflows.front(), source)->execution_policy == expected);
    const auto& model = static_cast<const ControlGraphModel&>(canvas.graphModel());
    const auto from = model.canvas_id(source);
    QCOMPARE(model.portData(from, QtNodes::PortType::Out, 1, QtNodes::PortRole::Caption).toString(), QStringLiteral("Error (fault)"));
    QVERIFY(canvas.connect_control({from, 1, model.canvas_id(handler), 0}));
    QCOMPARE(window.draft().workflows.front().control_links.front().output, expected.error_output);
    QTemporaryDir scratch;
    QVERIFY(scratch.isValid());
    const auto directory = std::filesystem::path(scratch.path().toStdWString()) / L"error policy";
    window.transfer_document(directory, infrastructure::SolutionTransfer::SaveAs);
    QTRY_VERIFY(!window.file_busy() && std::filesystem::exists(directory / "solution.json"));
    EditorWindow reopened(canvas_example(), catalog);
    reopened.show();
    reopened.open_document(directory);
    QTRY_VERIFY(!reopened.file_busy() && reopened.draft().id == draft.id);
    const auto& saved = reopened.draft().workflows.front();
    QVERIFY(find_node(saved, source)->execution_policy == expected);
    QCOMPARE(saved.control_links.front().output, expected.error_output);
    auto* controller = reopened.findChild<RunController*>();
    reopened.findChild<QAction*>(QStringLiteral("runWorkflow"))->trigger();
    QTRY_VERIFY(controller->can_start() && controller->runs().size() == 1);
    const auto& run = controller->runs().front();
    const auto progress = take(run.inspect());
    QCOMPARE(progress.status, ExecutionStatus::Succeeded);
    const auto failed = std::ranges::find(progress.nodes, source, &RunNodeProgress::node);
    QVERIFY(failed != progress.nodes.end() && failed->error_handled && failed->attempts.size() == 2);
    QCOMPARE(failed->status, ExecutionStatus::Failed);
    const auto recovered = result_for(run, handler);
    const auto value = *std::get<DataValue>(recovered.output(key<OutputId>("value"))->content).as_int64();
    QCOMPARE(value, 42);

    QProcess cli;
    cli.start(QStringLiteral(VISIONPRO_TEST_CLI), {QStringLiteral("run"), QStringLiteral("--solution"),
        QString::fromStdU16String((directory / "solution.json").u16string()), QStringLiteral("--workflow"),
        QString::fromStdString(flow.id.to_string())});
    QVERIFY(cli.waitForFinished(10000));
    const auto errors = cli.readAllStandardError();
    QVERIFY2(cli.exitStatus() == QProcess::NormalExit && cli.exitCode() == 0, errors.constData());
    const auto report = QJsonDocument::fromJson(cli.readAllStandardOutput()).object();
    QCOMPARE(report.value("status").toString(), QStringLiteral("Succeeded"));
    const auto nodes = report.value("nodes").toArray();
    QCOMPARE(nodes.size(), 2);
    const auto cli_node = [&](const NodeId& id) {
        for (const auto& node : nodes) {
            const auto object = node.toObject();
            if (object.value("id").toString() == QString::fromStdString(id.to_string())) { return object; }
        }
        return QJsonObject{};
    };
    const auto cli_failure = cli_node(source);
    QCOMPARE(cli_failure.value("status").toString(), QStringLiteral("Failed"));
    QCOMPARE(cli_failure.value("error_handled").toBool(), failed->error_handled);
    const auto attempts = cli_failure.value("attempts").toArray();
    QCOMPARE(attempts.size(), static_cast<qsizetype>(failed->attempts.size()));
    for (qsizetype i = 0; i < attempts.size(); ++i) {
        const auto& desktop = failed->attempts[static_cast<std::size_t>(i)];
        const auto attempt = attempts.at(i).toObject();
        QCOMPARE(attempt.value("attempt").toString(), QString::number(desktop.attempt.value()));
        QCOMPARE(desktop.status, ExecutionStatus::Failed);
        QCOMPARE(attempt.value("status").toString(), QStringLiteral("Failed"));
    }
    const auto outputs = cli_node(handler).value("outputs").toArray();
    QCOMPARE(outputs.size(), 1);
    QCOMPARE(outputs.at(0).toObject().value("id").toString(), QStringLiteral("value"));
    QCOMPARE(outputs.at(0).toObject().value("value").toString(), QString::number(value));
}

void InspectorTests::edits_shared_targets_and_previews_without_consuming()
{
    const auto catalog = take(app::make_tool_registry());
    const auto queue1 = take(IdFactory::generate<QueueId>()), queue2 = take(IdFactory::generate<QueueId>());
    const auto first = take(IdFactory::generate<VariableId>()), second = take(IdFactory::generate<VariableId>());
    const auto flow = take(IdFactory::generate<WorkflowId>());
    const auto send = take(IdFactory::generate<NodeId>()), many = take(IdFactory::generate<NodeId>()), join = take(IdFactory::generate<NodeId>());
    const auto write = take(IdFactory::generate<NodeId>());
    const auto send_type = key<ToolTypeId>("visionpro.shared.queue_send_dimensions");
    const auto* sender = catalog.find_descriptor(send_type);
    QVERIFY(sender && sender->shared_target);
    const auto dimensions = sender->shared_target->type;
    const auto string = [](std::string_view value) { return take(ConfigValue::string(value)); };
    const auto payload = take(ConfigValue::record(dimensions, {{key<FieldId>("width"), ConfigValue::integer(10)},
        {key<FieldId>("height"), ConfigValue::integer(1)}}));
    const auto domain = key<InputId>("domain"), item = key<InputId>("key");
    Workflow workflow{flow, "Dimensions", {key<SchemaId>("test.shared_editor"), 1},
        {{send, "Send measurement", ToolConfiguration{send_type, 1, {queue1}},
            {{key<InputId>("payload"), {payload}}, {domain, {string("line.one")}}, {item, {string("A")}}}},
         {many, "Read values", ToolConfiguration{key<ToolTypeId>("visionpro.shared.global_read_many_int64"), 1, {first}}},
         {join, "Join parts", ToolConfiguration{key<ToolTypeId>("visionpro.shared.join_dimensions"), 1},
            {{key<ParameterId>("join"), {string("measure")}}, {key<InputId>("batch"), {ConfigValue::integer(1)}},
             {domain, {string("line.one")}}, {item, {string("A")}}, {key<InputId>("source"), {string("width")}},
             {key<InputId>("value"), {ConfigValue::integer(10)}}}},
         {write, "Write gain", ToolConfiguration{key<ToolTypeId>("visionpro.shared.global_write_int64"), 1, {first}},
            {{key<InputId>("value"), {ConfigValue::integer(9)}}}}},
        {{take(IdFactory::generate<ControlLinkId>()), send, {}, many},
         {take(IdFactory::generate<ControlLinkId>()), many, {}, join},
         {take(IdFactory::generate<ControlLinkId>()), join, key<ControlOutputId>("waiting"), write}}, {}, {send}};
    const QueueReceivePolicy policy{EmptyQueuePolicy::Fail, 1, QueueConsumerPolicy::SingleConsumer, QueueBatchPolicy::RequireExact};
    const auto other_schema = take(DataType::record(key<SchemaId>("test.other"), 1, dimensions.fields()));
    Solution draft{take(IdFactory::generate<SolutionId>()), "Shared preview", infrastructure::solution_format_version, 1, {workflow}, {},
        {{first, "Gain", DataType::integer(), ConfigValue::integer(2)}, {second, "Gain", DataType::integer(), ConfigValue::integer(3)},
         {take(IdFactory::generate<VariableId>()), "Label", DataType::string(), string("x")}},
        {{queue1, "Discard", dimensions, 2, QueueOverflowPolicy::Reject, policy}, {queue2, "Measurements", dimensions, 2, QueueOverflowPolicy::Reject, policy},
         {take(IdFactory::generate<QueueId>()), "Wrong schema", other_schema, 2, QueueOverflowPolicy::Reject, policy}}};
    EditorWindow window(std::move(draft), catalog);
    window.show();
    auto& inspector = properties(window);
    const auto reveal = [&](const NodeId& id) {
        const auto ok = scene(window).reveal_node(id);
        inspector.refresh();
        return ok;
    };
    const auto choose_target = [](const auto& id) -> DialogStep {
        return [label = QString::fromStdString(id.to_string())](QDialog& dialog) -> QPushButton* {
            auto* combo = dialog.findChild<QComboBox*>(QStringLiteral("compatibleSharedTargets"));
            if (!combo || combo->count() != 2 || !select_choice(*combo, label, true)) { return nullptr; }
            return dialog.findChild<QPushButton*>(QStringLiteral("setSharedTarget"));
        };
    };
    QVERIFY(reveal(send));
    auto* edit = inspector.findChild<QPushButton*>(QStringLiteral("editSharedTargets"));
    QVERIFY(edit);
    auto changed = exercise_dialog(inspector, *edit, {choose_target(queue2), accept_button});
    QVERIFY2(changed.isEmpty(), qPrintable(changed));
    QVERIFY(reveal(many));
    edit = inspector.findChild<QPushButton*>(QStringLiteral("editSharedTargets"));
    QVERIFY(edit);
    changed = exercise_dialog(inspector, *edit, {choose_target(second), [](QDialog& dialog) -> QPushButton* {
        auto* list = dialog.findChild<QListWidget*>(QStringLiteral("orderedSharedTargets"));
        if (!list || list->count() != 2 || list->currentRow() != 1) { return nullptr; }
        return dialog.findChild<QPushButton*>(QStringLiteral("earlierSharedTarget"));
    }, accept_button});
    QVERIFY2(changed.isEmpty(), qPrintable(changed));
    const auto& edited = window.draft().workflows.front();
    QVERIFY(std::get<ToolConfiguration>(find_node(edited, send)->configuration).shared_targets == std::vector<SharedTargetId>{queue2});
    const std::vector<SharedTargetId> ordered{second, first};
    QVERIFY(std::get<ToolConfiguration>(find_node(edited, many)->configuration).shared_targets == ordered);
    QVERIFY(reveal(join));
    auto* sources = binding_button(inspector, QStringLiteral("sources"));
    QVERIFY(sources);
    changed = exercise_dialog(inspector, *sources, {[](QDialog& dialog) {
        return dialog.findChild<QPushButton*>(QStringLiteral("setBindingSource"));
    }, [](QDialog& dialog) -> QPushButton* {
        auto* input = qobject_cast<QInputDialog*>(&dialog);
        if (!input || input->objectName() != QStringLiteral("stringListEditor")) { return nullptr; }
        input->setTextValue(QStringLiteral("[\"height\",\"width\"]"));
        return accept_button(dialog);
    }, accept_button});
    QVERIFY2(changed.isEmpty(), qPrintable(changed));
    auto* preview = window.findChild<QAction*>(QStringLiteral("previewSharedData"));
    QVERIFY(preview);
    preview->trigger();
    auto* dialog = window.findChild<QDialog*>(QStringLiteral("sharedDataDialog"));
    auto* details = dialog->findChild<QPlainTextEdit*>(QStringLiteral("sharedDataPreview"));
    QVERIFY(details->isReadOnly());
    QTRY_VERIFY(details->toPlainText().contains(QStringLiteral("Draft definitions")) && details->toPlainText().contains(QStringLiteral("messages 0")));
    dialog->close();
    QTRY_VERIFY(!window.findChild<QDialog*>(QStringLiteral("sharedDataDialog")));

    auto* controller = window.findChild<RunController*>();
    window.findChild<QAction*>(QStringLiteral("runWorkflow"))->trigger();
    QTRY_VERIFY(controller->runs().size() == 1 && controller->can_start());
    const auto progress = take(controller->runs().front().inspect());
    QVERIFY2(progress.status == ExecutionStatus::Succeeded, progress.diagnostics.empty() ? "" : progress.diagnostics.front().message.c_str());
    const auto undo = scene(window).undoStack().index();
    preview->trigger();
    dialog = window.findChild<QDialog*>(QStringLiteral("sharedDataDialog"));
    details = dialog->findChild<QPlainTextEdit*>(QStringLiteral("sharedDataPreview"));
    auto* refresh = dialog->findChild<QPushButton*>(QStringLiteral("refreshSharedPreview"));
    QTRY_VERIFY(refresh->isEnabled() && details->toPlainText().contains(QStringLiteral("#1 · line.one / A")));
    const auto report = details->toPlainText();
    QVERIFY(report.contains(QStringLiteral("messages 1 · enqueued 1 · received 0")) && report.contains(QStringLiteral("width=10")));
    QVERIFY(report.contains(QStringLiteral("measure · batch 1 · pending 1 · completed 0 · expired 0 · duplicates 0 · late 0")));
    QTest::mouseClick(refresh, Qt::LeftButton);
    QTRY_VERIFY(refresh->isEnabled());
    QCOMPARE(details->toPlainText(), report);
    QCOMPARE(scene(window).undoStack().index(), undo);
    dialog->close();
    QVERIFY(report.contains(QStringLiteral("revision 1 · 9")));

    QTemporaryDir scratch;
    QVERIFY(scratch.isValid());
    const auto directory = std::filesystem::path(scratch.path().toStdWString()) / L"shared";
    window.transfer_document(directory, infrastructure::SolutionTransfer::SaveAs);
    QTRY_VERIFY(!window.file_busy() && std::filesystem::exists(directory / "solution.json"));
    window.open_document(directory);
    QTRY_VERIFY(!window.file_busy() && controller->can_start() && controller->runs().empty());
    window.findChild<QAction*>(QStringLiteral("runWorkflow"))->trigger();
    QTRY_VERIFY(controller->runs().size() == 1 && controller->can_start());
    const auto& run = controller->runs().front();
    QVERIFY(take(run.inspect()).status == ExecutionStatus::Succeeded);
    const auto output = [&](const NodeId& node, std::string_view port) {
        const auto result = result_for(run, node);
        return std::get<DataValue>(result.output(key<OutputId>(port))->content);
    };
    QVERIFY(*output(send, "sequence").as_string() == "1");
    const auto entries = output(many, "entries");
    const auto& gain = entries.elements()->at(1);
    QVERIFY(*gain.field(key<FieldId>("value"))->as_int64() == 2);
    QVERIFY(*gain.field(key<FieldId>("revision"))->as_string() == "0");
    QVERIFY(*output(join, "status").as_enum() == key<EnumMemberId>("Pending"));
}

void InspectorTests::edits_and_reloads_dynamic_indices_and_format_options()
{
    const auto flow_id = take(IdFactory::generate<WorkflowId>());
    const auto formatter = take(IdFactory::generate<NodeId>());
    const auto index = take(IdFactory::generate<NodeId>());
    const auto consumer = take(IdFactory::generate<NodeId>());
    const auto left = key<InputId>("left");
    const auto right = key<InputId>("right");
    const auto value = key<OutputId>("value");
    const auto output = key<OutputId>("used_values");
    const auto calc = ToolConfiguration{key<ToolTypeId>("visionpro.calc.int64"), 1};
    const std::vector list{ConfigValue::integer(6), ConfigValue::integer(9)};
    Workflow flow{flow_id, "Selector", {key<SchemaId>("test.selector"), 1},
        {{formatter, "Format", ToolConfiguration{key<ToolTypeId>("visionpro.format.int64_list"), 1},
            {{key<InputId>("list"), {take(ConfigValue::list(DataType::integer(), list))}},
             {key<InputId>("values"), {ConfigValue::integer(10), ConfigValue::integer(20)}, BindingCardinality::MultipleSources}}},
         {index, "Index", calc, {{left, {ConfigValue::integer(1)}}, {right, {ConfigValue::integer(0)}}}},
         {consumer, "Consumer", calc, {{left, {OutputReference{flow_id, formatter, output, {ElementSelection{0}}}}},
            {right, {ConfigValue::integer(0)}}}}},
        {{take(IdFactory::generate<ControlLinkId>()), formatter, {}, index},
         {take(IdFactory::generate<ControlLinkId>()), index, {}, consumer}}, {}, {formatter}};
    const Solution draft{take(IdFactory::generate<SolutionId>()), "Selector draft", infrastructure::solution_format_version, 1, {flow}};
    const auto catalog = take(app::make_tool_registry());
    EditorWindow window(draft, catalog);
    window.show();
    QVERIFY(scene(window).reveal_node(formatter));
    auto& inspector = properties(window);
    QTRY_VERIFY(binding_button(inspector, QStringLiteral("indices")));
    const auto set = [](QDialog& dialog) { return dialog.findChild<QPushButton*>(QStringLiteral("setBindingSource")); };
    const auto finish = [&](QDialog& dialog) { return set(dialog) ? accept_button(dialog) : nullptr; };
    const auto edit_literal = [&](const QString& target, const QString& literal, bool integer_list) {
        auto* entry = binding_button(inspector, target);
        if (!entry) { return QStringLiteral("Missing binding button: ") + target; }
        return exercise_dialog(inspector, *entry, {set, [&](QDialog& dialog) -> QPushButton* {
            auto* input = qobject_cast<QInputDialog*>(&dialog);
            if (!input || (integer_list && input->objectName() != QStringLiteral("integerListEditor"))) { return nullptr; }
            input->setTextValue(literal);
            return accept_button(dialog);
        }, finish});
    };
    for (const auto& [target, literal] : {std::pair{QStringLiteral("indices"), QStringLiteral("[0,99,1,2,3]")},
              std::pair{QStringLiteral("skip_out_of_range"), QStringLiteral("1")},
              std::pair{QStringLiteral("format"), QStringLiteral("<{value}>")}}) {
        const auto edited = edit_literal(target, literal, target != QStringLiteral("format"));
        QVERIFY2(edited.isEmpty(), qPrintable(edited));
        QCoreApplication::processEvents();
    }
    const auto reordered = exercise_dialog(inspector, *binding_button(inspector, QStringLiteral("values")), {
        [](QDialog& dialog) -> QPushButton* {
            auto* sources = dialog.findChild<QListWidget*>(QStringLiteral("bindingSources"));
            if (!sources || sources->count() != 2) { return nullptr; }
            sources->setCurrentRow(1);
            return dialog.findChild<QPushButton*>(QStringLiteral("earlierBindingSource"));
        }, finish});
    QVERIFY2(reordered.isEmpty(), qPrintable(reordered));
    QVERIFY(scene(window).reveal_node(consumer));
    properties(window);
    QTRY_VERIFY(binding_button(inspector, QStringLiteral("left")));
    const auto dynamic = exercise_dialog(inspector, *binding_button(inspector, QStringLiteral("left")), {
        set, [](QDialog& dialog) -> QPushButton* {
            auto* kind = dialog.findChild<QComboBox*>(QStringLiteral("choice"));
            return kind && select_choice(*kind, QStringLiteral("节点输出")) ? accept_button(dialog) : nullptr;
        }, [](QDialog& dialog) -> QPushButton* {
            auto* path = dialog.findChild<QLineEdit*>(QStringLiteral("bindingSelector"));
            auto* source = advanced_binding_source(dialog);
            if (!path || !source || path->text() != QStringLiteral("0") || !source->currentText().contains(QStringLiteral("used_values"))) { return nullptr; }
            return dialog.findChild<QPushButton*>(QStringLiteral("chooseIndexSource"));
        }, [](QDialog& dialog) -> QPushButton* {
            auto* source = advanced_binding_source(dialog);
            return source && select_choice(*source, QStringLiteral("Index ["), true) ? accept_button(dialog) : nullptr;
        }, [](QDialog& dialog) -> QPushButton* {
            auto* path = dialog.findChild<QLineEdit*>(QStringLiteral("bindingSelector"));
            return path && path->text() == QStringLiteral("@1") ? accept_button(dialog) : nullptr;
        }, finish});
    QVERIFY2(dynamic.isEmpty(), qPrintable(dynamic));

    QTemporaryDir scratch;
    QVERIFY(scratch.isValid());
    const auto directory = std::filesystem::path(scratch.path().toStdWString()) / L"edited";
    window.transfer_document(directory, infrastructure::SolutionTransfer::SaveAs);
    QTRY_VERIFY(!window.file_busy());
    EditorWindow reopened(canvas_example(), catalog);
    reopened.show();
    reopened.open_document(directory);
    QTRY_VERIFY(!reopened.file_busy() && reopened.draft().id == draft.id);
    const auto* stored = find_node(reopened.draft().workflows.front(), consumer);
    QVERIFY(stored);
    const OutputReference expected{flow_id, formatter, output, {DynamicElementSelection{IndexOutputReference{flow_id, index, value, {}}}}};
    QVERIFY(stored->bindings.front().sources == std::vector<BindingSource>{expected});
    QVERIFY(scene(reopened).reveal_node(consumer));
    QTRY_VERIFY(binding_button(properties(reopened), QStringLiteral("left")) &&
        binding_button(properties(reopened), QStringLiteral("left"))->toolTip().contains(QStringLiteral("Index [")));

    auto* controller = reopened.findChild<RunController*>();
    reopened.findChild<QAction*>(QStringLiteral("runWorkflow"))->trigger();
    QTRY_VERIFY(controller->runs().size() == 1 && controller->can_start());
    const auto& handle = controller->runs().back();
    const auto progress = take(handle.inspect());
    QVERIFY2(progress.status == ExecutionStatus::Succeeded, progress.diagnostics.empty() ? "" : progress.diagnostics.front().message.c_str());
    const auto formatted = result_for(handle, formatter);
    QCOMPARE(*std::get<DataValue>(formatted.output(key<OutputId>("text"))->content).as_string(), std::string("<6>,<9>,<20>,<10>"));
    const auto result = result_for(handle, consumer);
    QCOMPARE(*std::get<DataValue>(result.output(value)->content).as_int64(), 9);
    reopened.findChild<QDockWidget*>(QStringLiteral("runDock"))->toggleViewAction()->trigger();
    auto* tree = reopened.findChild<QTreeWidget*>(QStringLiteral("runNodes"));
    QTRY_COMPARE(tree->topLevelItemCount(), 3);
    for (int row = 0; row < tree->topLevelItemCount(); ++row) {
        auto* item = tree->topLevelItem(row);
        if (item->toolTip(0) == QString::fromStdString(consumer.to_string())) { tree->setCurrentItem(item); }
    }
    auto* details = reopened.findChild<QPlainTextEdit*>(QStringLiteral("runDetails"));
    QVERIFY(details->toPlainText().contains(QStringLiteral("Index at selector step 1 = 1")));
}

void InspectorTests::resets_only_the_selected_session_accumulator()
{
    const auto catalog = take(app::make_tool_registry());
    const ToolConfiguration accumulator{key<ToolTypeId>("visionpro.calc.int64_accumulate"), 1};
    const auto flow_id = take(IdFactory::generate<WorkflowId>());
    const auto local = take(IdFactory::generate<NodeId>());
    const auto selected = take(IdFactory::generate<NodeId>());
    const auto other = take(IdFactory::generate<NodeId>());
    const auto value = key<InputId>("value");
    const auto output = key<OutputId>("value");
    const auto mode = key<ParameterId>("mode");
    const auto initial = key<ParameterId>("initial");
    const auto* descriptor = catalog.find_descriptor(accumulator.type);
    QVERIFY(descriptor);
    const auto parameter = std::ranges::find(descriptor->parameters, mode, &ParameterDescriptor::id);
    QVERIFY(parameter != descriptor->parameters.end());
    const auto session = take(ConfigValue::enumeration(parameter->type, key<EnumMemberId>("Session")));
    Workflow flow{flow_id, "Counters", {key<SchemaId>("test.accumulators"), 1},
        {{local, "Per run", accumulator, {{value, {ConfigValue::integer(1)}}, {initial, {ConfigValue::integer(10)}}}},
         {selected, "First session", accumulator,
            {{value, {ConfigValue::integer(1)}}, {initial, {ConfigValue::integer(20)}}, {mode, {session}}}},
         {other, "Second session", accumulator,
            {{value, {ConfigValue::integer(1)}}, {initial, {ConfigValue::integer(30)}}, {mode, {session}}}}},
        {{take(IdFactory::generate<ControlLinkId>()), local, {}, selected},
         {take(IdFactory::generate<ControlLinkId>()), selected, {}, other}}, {}, {local}};
    Solution draft{take(IdFactory::generate<SolutionId>()), "Accumulators", infrastructure::solution_format_version, 1, {flow}};
    EditorWindow window(std::move(draft), catalog);
    window.show();
    auto* run = window.findChild<QAction*>(QStringLiteral("runWorkflow"));
    auto* reset = window.findChild<QAction*>(QStringLiteral("resetSelectedState"));
    auto* controller = window.findChild<RunController*>();
    const auto verify_run = [&](std::size_t index, int first_expected, int other_expected) {
        run->trigger();
        QTRY_VERIFY(controller->runs().size() == index + 1 && controller->can_start());
        const auto& handle = controller->runs().at(index);
        const auto progress = take(handle.inspect());
        QVERIFY2(progress.status == ExecutionStatus::Succeeded, progress.diagnostics.empty() ? "" : progress.diagnostics.front().message.c_str());
        const auto total = [&](const NodeId& node) {
            const auto result = result_for(handle, node);
            return *std::get<DataValue>(result.output(output)->content).as_int64();
        };
        QCOMPARE(total(local), 11);
        QCOMPARE(total(selected), first_expected);
        QCOMPARE(total(other), other_expected);
    };
    QVERIFY(scene(window).reveal_node(selected));
    QVERIFY(!reset->isEnabled());
    verify_run(0, 21, 31);
    verify_run(1, 22, 32);
    QVERIFY(scene(window).reveal_node(local));
    QVERIFY(!reset->isEnabled());
    QVERIFY(scene(window).reveal_node(selected));
    QTRY_VERIFY(reset->isEnabled());
    auto& inspector = properties(window);
    auto rename_selected = [&]() -> QPushButton* {
        auto* rename = inspector.findChild<QPushButton*>(QStringLiteral("renameNode"));
        return rename && rename->text() == QStringLiteral("First session") ? rename : nullptr;
    };
    QTRY_VERIFY(rename_selected());
    const auto renamed = exercise_dialog(inspector, *rename_selected(), {[](QDialog& dialog) -> QPushButton* {
        auto* input = qobject_cast<QInputDialog*>(&dialog);
        if (!input) { return nullptr; }
        input->setTextValue(QStringLiteral("Renamed accumulator"));
        return accept_button(dialog);
    }}, Qt::Key_Return);
    QVERIFY2(renamed.isEmpty(), qPrintable(renamed));
    QVERIFY(inspector.isVisible() && !QApplication::activeModalWidget());
    verify_run(2, 23, 33);
    QVERIFY(scene(window).reveal_node(selected));
    QTRY_VERIFY(reset->isEnabled());
    const auto undo_index = scene(window).undoStack().index();
    reset->trigger();
    QVERIFY(window.statusBar()->currentMessage().contains(QStringLiteral("Reset session state for Renamed accumulator")));
    QCOMPARE(scene(window).undoStack().index(), undo_index);
    verify_run(3, 21, 34);
    const auto prior = result_for(controller->runs().at(2), selected);
    QCOMPARE(*std::get<DataValue>(prior.output(output)->content).as_int64(), 23);
}

void InspectorTests::edits_loop_settings_and_collects_a_selected_field()
{
    const auto draft = canvas_example();
    const auto tools = registry();
    ControlGraphModel model(draft, draft.workflows.front().id, tools);
    ControlScene scene(model);
    EditorInspector inspector(model, scene, tools);
    inspector.show();
    QVERIFY(scene.add_group("Count objects", {}, ControlScene::GroupKind::Loop));
    const auto loop_id = scene.selected_nodes().at(0);
    QVERIFY(scene.open_group(model.canvas_id(loop_id)));
    QVERIFY(scene.add_tool(key<ToolTypeId>("visionpro.sim.add"), {}));
    const auto child = scene.selected_nodes().at(0);
    QVERIFY(group_config(model, loop_id).entries == std::vector{child});
    QVERIFY(scene.parent_scope());
    QVERIFY(scene.reveal_node(loop_id));
    QTRY_VERIFY(inspector.findChild<QPushButton*>(QStringLiteral("editLoopSettings")));
    QVERIFY(binding_button(inspector, QStringLiteral("start")) && binding_button(inspector, QStringLiteral("end")));
    QVERIFY(!binding_button(inspector, QStringLiteral("index")));
    const auto settings = exercise_dialog(inspector, *inspector.findChild<QPushButton*>(QStringLiteral("editLoopSettings")), {
        [](QDialog& dialog) -> QPushButton* {
            auto* step = dialog.findChild<QLineEdit*>(QStringLiteral("loopStep"));
            auto* end = dialog.findChild<QCheckBox*>(QStringLiteral("loopInclusiveEnd"));
            auto* interval = dialog.findChild<QLineEdit*>(QStringLiteral("loopInterval"));
            auto* stop = dialog.findChild<QComboBox*>(QStringLiteral("loopBreakSource"));
            if (!step || !end || !interval || !stop || stop->count() != 2) { return nullptr; }
            step->setText(QStringLiteral("-2"));
            end->setChecked(true);
            interval->setText(QStringLiteral("17"));
            stop->setCurrentIndex(1);
            return accept_button(dialog);
        }});
    QVERIFY2(settings.isEmpty(), qPrintable(settings));
    const auto edited = *group_config(model, loop_id).loop;
    QVERIFY(edited.step == -2 && edited.inclusive_end && edited.interval_ms == 17 && edited.break_source == child);
    QCoreApplication::processEvents();
    auto* kind = inspector.findChild<QComboBox*>(QStringLiteral("publicPortKind"));
    QVERIFY(kind && select_choice(*kind, QStringLiteral("Output")));
    const auto add = exercise_dialog(inspector, *inspector.findChild<QPushButton*>(QStringLiteral("addPublicPort")), {
        [](QDialog& dialog) -> QPushButton* {
            auto* id = dialog.findChild<QLineEdit*>(QStringLiteral("publicPortId"));
            if (!id) { return nullptr; }
            id->setText(QStringLiteral("areas"));
            return accept_button(dialog);
        },
        [](QDialog& dialog) -> QPushButton* {
            auto* source = advanced_binding_source(dialog);
            auto* selector = dialog.findChild<QLineEdit*>(QStringLiteral("bindingSelector"));
            if (!source || !selector || !select_choice(*source, QStringLiteral("Objects"), true)) { return nullptr; }
            selector->setText(QStringLiteral("0/area_pixels"));
            return accept_button(dialog);
        },
        [](QDialog& dialog) -> QPushButton* {
            auto* mode = dialog.findChild<QComboBox*>(QStringLiteral("choice"));
            return mode && select_choice(*mode, QStringLiteral("Collect")) ? accept_button(dialog) : nullptr;
        }});
    QVERIFY2(add.isEmpty(), qPrintable(add));
    const auto& result = group_config(model, loop_id);
    QCOMPARE(result.interface.outputs.size(), 1u);
    QVERIFY(result.interface.outputs.front().type == DataType::list(DataType::integer()));
    QVERIFY(result.loop->exports.front().mode == LoopExportMode::Collect);
    const OutputReference expected{draft.workflows.front().id, child, key<OutputId>("objects"),
        {ElementSelection{0}, FieldSelection{key<FieldId>("area_pixels")}}};
    QVERIFY(result.outputs.front().source == expected);
    scene.undoStack().undo();
    QVERIFY(group_config(model, loop_id).loop->exports.empty() && group_config(model, loop_id).interface.outputs.empty());
}

void InspectorTests::subscribes_to_a_shield_vertex_coordinate()
{
    const auto tools = take(app::make_tool_registry());
    const auto threshold = key<ToolTypeId>("visionpro.image.threshold");
    if (!tools.find_descriptor(threshold)) { QSKIP("The threshold tool requires OpenCV."); }
    auto draft = canvas_example();
    const auto flow = draft.workflows.front().id;
    ControlGraphModel model(std::move(draft), flow, tools);
    ControlScene canvas(model);
    QVERIFY(canvas.add_tool(threshold, {20, 20}));
    const auto producer = canvas.selected_nodes().front();
    QVERIFY(canvas.add_tool(threshold, {220, 20}));
    const auto consumer = canvas.selected_nodes().front();
    EditorInspector inspector(model, canvas, tools);
    inspector.pin(NodeTarget{flow, consumer});
    inspector.show();
    auto* tabs = inspector.findChild<QTabBar*>("moduleConfigTabs");
    QVERIFY(tabs);
    tabs->setCurrentIndex(1);
    auto* method = constant_editor<QComboBox>(inspector, "method");
    QVERIFY(method && method->findData("Gaussian") >= 0);
    method->setCurrentIndex(method->findData("Gaussian"));
    method->activated(method->currentIndex());
    QTRY_VERIFY(binding_button(inspector, "sigma"));
    const auto edit = exercise_dialog(inspector, *binding_button(inspector, "sigma"), {
        [](QDialog& dialog) { return dialog.findChild<QPushButton*>("setBindingSource"); },
        [](QDialog& dialog) -> QPushButton* {
            auto* choice = dialog.findChild<QComboBox*>("choice");
            return choice && select_choice(*choice, QStringLiteral("节点输出")) ? accept_button(dialog) : nullptr;
        },
        [](QDialog& dialog) -> QPushButton* {
            auto* choice = advanced_binding_source(dialog);
            auto* path = dialog.findChild<QLineEdit*>("bindingSelector");
            if (!choice || !path || !select_choice(*choice, QStringLiteral("屏蔽区多边形"), true)) { return nullptr; }
            path->setText("0/points/1/");
            const auto* fields = path->completer()->model();
            if (fields->rowCount() != 2 || fields->index(1, 0).data().toString() != "0/points/1/y") { return nullptr; }
            path->setText("0/points/1/y");
            return accept_button(dialog);
        },
        accept_button});
    QVERIFY2(edit.isEmpty(), qPrintable(edit));
    const auto& bindings = find_node(*find_workflow(model.draft(), flow), consumer)->bindings;
    const auto bound = std::ranges::find(bindings, BindingTarget{key<ParameterId>("sigma")}, &Binding::target);
    QVERIFY(bound != bindings.end());
    const OutputReference expected{flow, producer, key<OutputId>("shield_polygons"),
        {ElementSelection{0}, FieldSelection{key<FieldId>("points")}, ElementSelection{1}, FieldSelection{key<FieldId>("y")}}};
    QVERIFY(std::get<OutputReference>(bound->sources.front()) == expected);
}

void InspectorTests::commits_binding_and_group_outlet_through_dialogs()
{
    const auto draft = canvas_example();
    const auto& flow = draft.workflows.front();
    const auto producer = node_named(flow, "Reference").id;
    const auto consumer = node_named(flow, "Finish").id;
    const auto group = node_named(flow, "Review").id;
    const auto internal = node_named(flow, "Review check").id;
    QVERIFY(std::ranges::none_of(flow.control_links, [&](const auto& link) {
        return link.source == producer && link.target == consumer;
    }));
    const auto tools = registry();
    const auto left = node_named(flow, "Left check").id;
    const auto parallel = binding_producers(draft, flow, left, tools.descriptors());
    QVERIFY(parallel.contains(producer));
    QVERIFY(!parallel.contains(consumer) && !parallel.contains(internal));
    const auto final_sources = binding_producers(draft, flow, consumer, tools.descriptors());
    QVERIFY(final_sources.contains(group) && !final_sources.contains(internal));
    auto cyclic = draft;
    auto& branch = *std::ranges::find(cyclic.workflows.front().nodes, producer, &Node::id);
    branch.bindings.front().sources = {OutputReference{flow.id, left, key<OutputId>("value"), {}}};
    QVERIFY(!binding_producers(cyclic, cyclic.workflows.front(), left, tools.descriptors()).contains(producer));
    ControlGraphModel model(draft, flow.id, tools);
    ControlScene scene(model);
    EditorInspector inspector(model, scene, tools);
    inspector.resize(660, 760);
    inspector.show();
    QVERIFY(QTest::qWaitForWindowExposed(&inspector));
    const QSignalSpy failures(&scene, &ControlScene::edit_failed);
    const auto target = key<InputId>("left");
    const auto output = key<OutputId>("objects");
    const auto selected_area = key<FieldId>("area_pixels");
    const auto approved = key<ControlOutputId>("approved");
    auto& history = scene.undoStack();

    QVERIFY(scene.reveal_node(consumer));
    QTRY_VERIFY(binding_button(inspector, QStringLiteral("left")));
    const auto choose_objects = [](QDialog& dialog, const QString& selector) -> QPushButton* {
        auto* source = advanced_binding_source(dialog);
        auto* path = dialog.findChild<QLineEdit*>(QStringLiteral("bindingSelector"));
        if (!source || !path) { return nullptr; }
        for (int index = 0; index < source->count(); ++index) {
            const auto item = source->itemText(index);
            if (!item.startsWith(QStringLiteral("Reference [")) || !item.contains(QStringLiteral("Objects"))) { continue; }
            source->setCurrentIndex(index);
            if (!path->isEnabled()) { return nullptr; }
            path->setText(selector);
            return accept_button(dialog);
        }
        return nullptr;
    };
    bool reported_bad_field = false;
    const auto binding_result = exercise_dialog(inspector, *binding_button(inspector, QStringLiteral("left")), {
        [](QDialog& dialog) { return dialog.findChild<QPushButton*>(QStringLiteral("setBindingSource")); },
        [](QDialog& dialog) -> QPushButton* {
            auto* choices = dialog.findChild<QComboBox*>(QStringLiteral("choice"));
            return choices && select_choice(*choices, QStringLiteral("节点输出")) ? accept_button(dialog) : nullptr;
        },
        [&](QDialog& dialog) { return choose_objects(dialog, QStringLiteral("0/unknown_field")); },
        [&](QDialog& dialog) -> QPushButton* {
            auto* warning = qobject_cast<QMessageBox*>(&dialog);
            if (!warning) { return nullptr; }
            reported_bad_field = warning->text().contains(QStringLiteral("field"), Qt::CaseInsensitive);
            return qobject_cast<QPushButton*>(warning->button(QMessageBox::Ok));
        },
        [&](QDialog& dialog) { return choose_objects(dialog, QStringLiteral("0/area_pixels")); },
        [](QDialog& dialog) -> QPushButton* {
            return dialog.findChild<QPushButton*>(QStringLiteral("setBindingSource")) ? accept_button(dialog) : nullptr;
        }});
    QVERIFY2(binding_result.isEmpty(), qPrintable(binding_result));
    QVERIFY(reported_bad_field);
    const OutputReference expected{flow.id, producer, output, {ElementSelection{0}, FieldSelection{selected_area}}};
    const auto* binding = binding_for(model, consumer, target);
    QVERIFY(binding && binding->sources.size() == 1);
    const auto* reference = std::get_if<OutputReference>(&binding->sources.front());
    QVERIFY(reference && *reference == expected);
    QCOMPARE(history.count(), 1);

    QVERIFY(scene.reveal_node(group));
    QTRY_VERIFY(inspector.findChild<QPushButton*>(QStringLiteral("addPublicPort")));
    auto* kinds = inspector.findChild<QComboBox*>(QStringLiteral("publicPortKind"));
    QVERIFY(kinds && select_choice(*kinds, QStringLiteral("Control outlet")));
    const auto port_result = exercise_dialog(inspector, *inspector.findChild<QPushButton*>(QStringLiteral("addPublicPort")), {
        [](QDialog& dialog) -> QPushButton* {
            auto* id = dialog.findChild<QLineEdit*>(QStringLiteral("publicPortId"));
            auto* name = dialog.findChild<QLineEdit*>(QStringLiteral("publicPortName"));
            if (!id || !name) { return nullptr; }
            id->setText(QStringLiteral("approved"));
            name->setText(QStringLiteral("Approved"));
            return accept_button(dialog);
        },
        [](QDialog& dialog) -> QPushButton* {
            auto* choices = dialog.findChild<QComboBox*>(QStringLiteral("choice"));
            return choices && select_choice(*choices, QStringLiteral("Review check ["), true)
                ? accept_button(dialog) : nullptr;
        }});
    QVERIFY2(port_result.isEmpty(), qPrintable(port_result));
    const auto& edited_group = group_config(model, group);
    const auto mapping = std::ranges::find(edited_group.control_exports, approved, &ControlOutputMapping::output);
    QVERIFY(mapping != edited_group.control_exports.end() && mapping->source == internal && !mapping->source_output);
    QCOMPARE(edited_group.interface.control_outputs.size(), std::size_t{2});
    QCOMPARE(model.nodeData(model.canvas_id(group), QtNodes::NodeRole::OutPortCount).toUInt(), 3u);
    const auto shows_approved = [&] {
        const auto* ports = inspector.findChild<QListWidget*>(QStringLiteral("publicPorts"));
        return ports && !ports->findItems(QStringLiteral("Approved [approved]"), Qt::MatchContains).empty();
    };
    QTRY_VERIFY(shows_approved());
    QCOMPARE(history.count(), 2);
    QCOMPARE(failures.count(), 0);
    QCOMPARE(model.draft().workflows.front().control_links.size(), flow.control_links.size());
    const auto diagnostics = take(diagnose_solution(model.draft(), tools.descriptors()));
    QVERIFY2(diagnostics.empty(), diagnostics.empty() ? "" : diagnostics.front().message.c_str());

    history.undo();
    QCOMPARE(group_config(model, group).control_exports.size(), std::size_t{1});
    binding = binding_for(model, consumer, target);
    QVERIFY(binding && binding->sources == std::vector<BindingSource>{expected});
    history.undo();
    binding = binding_for(model, consumer, target);
    QVERIFY(binding && binding->sources == std::vector<BindingSource>{ConfigValue::integer(1)});
    QVERIFY(history.isClean());
    history.redo();
    history.redo();
    QCOMPARE(group_config(model, group).control_exports.size(), std::size_t{2});
    binding = binding_for(model, consumer, target);
    QVERIFY(binding && binding->sources == std::vector<BindingSource>{expected});
}

} // namespace
} // namespace visionpro::ui

QTEST_MAIN(visionpro::ui::InspectorTests)
#include "inspector_tests.moc"
