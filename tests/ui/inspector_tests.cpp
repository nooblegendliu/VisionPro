#include "node_ui_tests.hpp"
#include "empty_solution.hpp"
#include "control_scene.hpp"
#include "editor_inspector.hpp"
#include "editor_window.hpp"
#include "image_archive_dialogs.hpp"
#include "image_source_fields.hpp"
#include "image_view.hpp"
#include "image_panel.hpp"
#include "module_display.hpp"
#include <QGraphicsSimpleTextItem>
#include "integer_branch.hpp"
#include "formatting.hpp"
#include "formatting_dialog.hpp"
#include "formatting_editor.hpp"
#include "formatting_text.hpp"
#include "run_controller.hpp"
#include "production_tool_catalog.hpp"

#include <visionpro/core/id_factory.hpp>
#include <visionpro/core/shared_data.hpp>
#include <visionpro/core/runtime_id_factory.hpp>
#include <visionpro/core/schema_id_factory.hpp>
#include <visionpro/infrastructure/file_resources.hpp>
#include <visionpro/infrastructure/image_archive.hpp>
#include <visionpro/infrastructure/solution_file.hpp>
#include <visionpro/workflow/validation.hpp>

#include <QtNodes/internal/NodeGraphicsObject.hpp>
#include <QApplication>
#include <QBuffer>
#include <QCheckBox>
#include <QComboBox>
#include <QCompleter>
#include <QContextMenuEvent>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDragEnterEvent>
#include <QDropEvent>
#include <QDir>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonArray>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMenu>
#include <QMessageBox>
#include <QMimeData>
#include <QPushButton>
#include <QRadioButton>
#include <QScrollArea>
#include <QScrollBar>
#include <QSignalSpy>
#include <QSpinBox>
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

#include "condition_detection.hpp"
#include "condition_branch.hpp"
#include "canvas_fixture.hpp"
#include <simulation.hpp>
#include <QStatusBar>
#include <QPlainTextEdit>
#include <QInputDialog>
#include <QAction>
#include <QGraphicsView>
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
NodeResult result_for(const RunHandle& run, const NodeId& node)
{
    const auto progress = take(run.inspect());
    const auto found = std::ranges::find(progress.nodes, node, &RunNodeProgress::node);
    if (found == progress.nodes.end() || !found->invocation) { throw std::runtime_error("Missing invocation"); }
    return take(run.lookup(*found->invocation)).value();
}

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

Node measurement_status(NodeId id)
{
    const auto input = key<InputId>("reading");
    const std::vector<tools::condition_detection::Row> rows{{input, "Reading", {}, IntegerRange{0, 10}}};
    return {id, "实测", ToolConfiguration{key<ToolTypeId>(tools::condition_detection::tool_id), 1},
        {{key<ParameterId>("conditions"), {take(tools::condition_detection::encode_rows(rows))}},
         {input, {ConfigValue::integer(1)}, BindingCardinality::SingleSource, ConversionKind::WrapOptional}}};
}

} // namespace

void NodeUiTests::browses_and_extracts_image_package()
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

void NodeUiTests::configures_binarization_methods_and_default_roi()
{
    auto tools = take(app::make_production_tool_registry());
    const auto type = key<ToolTypeId>("visionpro.image.threshold");
    auto draft = take(make_empty_solution("Editor test"));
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
    const auto display = [&]() -> const ModuleDisplayConfig& { return find_placement(model.draft(), flow, id)->display; };
    const auto mask = [&] { return module_display::layer(display(), module_display::mask); };
    const auto caption = [&] { return module_display::text(display(), module_display::region_text); };
    auto* mask_layer = inspector.findChild<QCheckBox*>("thresholdMask");
    QVERIFY(mask_layer && mask_layer->isVisible());
    mask_layer->click();
    QTRY_VERIFY(display().graphics.size() == 1 && !mask().visible);
    QCoreApplication::processEvents();
    const auto mask_style = [&] { return inspector.findChild<QPushButton*>("thresholdMask.style"); };
    QTRY_VERIFY(mask_style() && mask_style()->isVisible());
    const auto original = mask().style;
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
    QVERIFY(mask().style == original);
    const auto accept = exercise_dialog(inspector, *mask_style(), {edit_opacity(QDialogButtonBox::Ok)});
    QVERIFY2(accept.isEmpty(), qPrintable(accept));
    QCOMPARE(mask().style.opacity, 17);
    QCOMPARE(mask().style.thickness, original.thickness);
    canvas.undoStack().undo();
    QVERIFY(mask().style == original);
    QCoreApplication::processEvents();
    auto* text = inspector.findChild<QLineEdit*>("thresholdCaption");
    QVERIFY(text && text->isVisible());
    QTest::keyClicks(text, "Part A");
    QTest::keyClick(text, Qt::Key_Return);
    QTRY_VERIFY(display().texts.size() == 1 && caption().caption == "Part A");
    QCoreApplication::processEvents();
    const auto screenshot = qEnvironmentVariable("VISIONPRO_BINARIZATION_SCREENSHOT");
    if (!screenshot.isEmpty()) { QVERIFY2(inspector.grab().save(screenshot), qPrintable(screenshot)); }
    canvas.undoStack().undo();
    QVERIFY(display().texts.empty() && caption().caption.empty() && !mask().visible);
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
    QTRY_VERIFY(caption().text_x_source.has_value());
    QCOMPARE(caption().text_x_source->node, id);
    QCOMPARE(caption().text_x_source->selector.size(), 2U);
    QTRY_VERIFY(inspector.findChild<QPushButton*>("thresholdTextX.fixed"));
    inspector.findChild<QPushButton*>("thresholdTextX.fixed")->click();
    QTRY_VERIFY(!caption().text_x_source);
}

void NodeUiTests::edits_integer_branch_routes()
{
    namespace branch = tools::integer_branch;
    auto draft = take(make_empty_solution("Branch editor"));
    auto& flow = draft.workflows.front();
    const auto flow_id = flow.id;
    const auto id = take(IdFactory::generate<NodeId>()), a = take(IdFactory::generate<NodeId>());
    const auto b = take(IdFactory::generate<NodeId>()), later = take(IdFactory::generate<NodeId>());
    const auto first = key<ControlOutputId>("pass"), second = key<ControlOutputId>("reject");
    const auto input = key<InputId>("value");
    const auto count = key<FieldId>("count");
    const auto sample = take(DataType::record(key<SchemaId>("test.branch.sample"), 1, {{count, DataType::integer()}}));
    flow.interface.inputs.push_back({key<InputId>("measurements"), "工件测量", DataType::list(sample)});
    const std::array routes{branch::Route{first, "合格", 1}, branch::Route{second, "复核", 0, false}};
    flow.nodes = {{id, "分支模块", ToolConfiguration{key<ToolTypeId>(branch::tool_id), 1},
        {{key<ParameterId>("routes"), {take(branch::encode_routes(routes))}}, {input, {ConfigValue::integer(5)}}}},
        measurement_status(a), measurement_status(b), measurement_status(later)};
    flow.entries = {id};
    flow.control_links = {{take(IdFactory::generate<ControlLinkId>()), id, first, a},
        {take(IdFactory::generate<ControlLinkId>()), id, second, b}, {take(IdFactory::generate<ControlLinkId>()), a, {}, later}};
    const auto initial = flow.control_links;
    EditorWindow window(std::move(draft), take(app::make_production_tool_registry()));
    window.show();
    auto& canvas = scene(window);
    auto& model = static_cast<ControlGraphModel&>(canvas.graphModel());
    auto& controller = *window.findChild<RunController*>();
    const auto settings = [&] {
        return take(branch::decode_routes(*source_value(model.draft().workflows.front().nodes.front(), "routes")));
    };
    const auto open = [&] {
        canvas.nodeDoubleClicked(model.canvas_id(id));
        QCoreApplication::processEvents();
        return window.findChild<QDialog*>("propertiesDialog");
    };
    auto* dialog = open();
    QVERIFY(dialog && dialog->isModal() && dialog->isVisible());
    QCOMPARE(dialog->windowTitle(), QStringLiteral("1 分支模块"));
    const auto button = [&](const char* name) { return dialog->findChild<QPushButton*>(name); };
    const auto radio = [&](const char* name) { return dialog->findChild<QRadioButton*>(name); };
    const auto numbers = [&] { return dialog->findChildren<QLineEdit*>("branchRouteValue"); };
    const auto labels = [&] { return dialog->findChildren<QLabel*>("branchTargetId"); };
    const auto error = [&] { return dialog->findChild<QLabel*>("conditionError")->text(); };
    QVERIFY(!dialog->findChild<QTabBar*>("moduleConfigTabs")->isVisible());
    QVERIFY(!button("branchAdd") && !button("branchRemove") && !dialog->findChild<QLineEdit*>("branchRouteName"));
    QVERIFY(radio("branchModeValue")->isChecked() && !radio("branchModeBit")->isChecked());
    QCOMPARE(numbers().size(), 2);
    QCOMPARE(labels()[0]->text(), QStringLiteral("模块ID:2"));
    QCOMPARE(labels()[1]->text(), QStringLiteral("模块ID:3"));
    QCOMPARE(numbers()[0]->height(), 30);
    QVERIFY(numbers()[1]->text().isEmpty());
    button("conditionConfirm")->click();
    QVERIFY(!error().isEmpty() && dialog->isVisible());
    numbers()[0]->setText("9223372036854775807");
    numbers()[1]->setText("-9223372036854775808");
    radio("branchModeBit")->click();
    QCOMPARE(dialog->findChild<QLabel*>("branchValueHeader")->text(), QStringLiteral("位序"));
    QCOMPARE(numbers()[1]->text(), QStringLiteral("-9223372036854775808"));
    button("conditionExecute")->click();
    QVERIFY(error().contains("63") && controller.runs().empty());
    numbers()[0]->setText("0");
    numbers()[1]->setText("2");
    QVERIFY(!button("branchUp")->isEnabled() && !dialog->findChildren<QPushButton*>("branchDown").back()->isEnabled());
    button("branchDown")->click();
    QCOMPARE(labels().front()->text(), QStringLiteral("模块ID:3"));
    QCOMPARE(numbers().front()->text(), QStringLiteral("2"));
    QCOMPARE(settings().front().id, first);
    const auto undo = canvas.undoStack().index();
    button("conditionExecute")->click();
    QTRY_VERIFY_WITH_TIMEOUT(!controller.runs().empty() || !error().isEmpty(), 8000);
    QVERIFY2(!controller.runs().empty(), qPrintable(error()));
    QTRY_VERIFY(controller.can_start());
    const auto trial = controller.runs().front();
    const RunTarget only = NodeTarget{flow_id, id};
    QVERIFY(trial.request().target() == only);
    const auto result = result_for(trial, id);
    const auto* output = result.output(key<OutputId>("branch_route"));
    QVERIFY(output && *std::get<DataValue>(output->content).as_string() == "3,2");
    QCOMPARE(take(trial.inspect()).nodes.size(), std::size_t{1});
    QCOMPARE(canvas.undoStack().index(), undo);
    const auto shots = qEnvironmentVariable("VISIONPRO_CONDITION_SCREENSHOTS");
    if (!shots.isEmpty()) { QVERIFY(dialog->grab().save(QDir(shots).filePath("integer-branch.png"))); }
    button("conditionContinuous")->click();
    QTRY_VERIFY(controller.runs().size() >= 3 && controller.can_start());
    button("conditionClose")->click();
    QTRY_VERIFY(controller.can_start());
    const auto count_after_close = controller.runs().size();
    QTest::qWait(350);
    QCOMPARE(controller.runs().size(), count_after_close);
    QVERIFY(!settings().back().configured);
    QCOMPARE(canvas.undoStack().index(), undo);

    dialog = open();
    numbers()[0]->setText("1");
    numbers()[1]->setText("0");
    button("branchDown")->click();
    const auto subscribed = exercise_dialog(*dialog, *button("branchSource"), {[](QDialog& picker) -> QPushButton* {
        auto* tree = picker.findChild<QTreeWidget*>("bindingResultTree");
        if (!tree) { return nullptr; }
        auto matches = tree->findItems(QStringLiteral("工件测量"), Qt::MatchContains | Qt::MatchRecursive);
        if (matches.empty()) { return nullptr; }
        auto* source = matches.front();
        source->setExpanded(true);
        auto fields = tree->findItems(QStringLiteral("count"), Qt::MatchContains | Qt::MatchRecursive);
        if (fields.empty()) { return nullptr; }
        tree->setCurrentItem(fields.front());
        return picker.findChild<QPushButton*>("confirmSource");
    }});
    QVERIFY2(subscribed.isEmpty(), qPrintable(subscribed));
    QCOMPARE(numbers().front()->text(), QStringLiteral("0"));
    if (!shots.isEmpty()) { QVERIFY(dialog->grab().save(QDir(shots).filePath("integer-branch-value.png"))); }
    button("conditionConfirm")->click();
    QCOMPARE(canvas.undoStack().index(), undo + 1);
    const auto* input_binding = binding_for(model, id, input);
    QVERIFY(input_binding && input_binding->sources.size() == 1);
    const auto* source = std::get_if<ScopedInputReference>(&input_binding->sources.front());
    const Selector expected{ElementSelection{0}, FieldSelection{count}};
    QVERIFY(source && source->selector == expected);
    QCOMPARE(settings().front().id, second);
    QVERIFY(settings().front().configured && settings().front().value == 0);
    const auto& links = model.draft().workflows.front().control_links;
    QCOMPARE(links.size(), initial.size());
    for (std::size_t i = 0; i < links.size(); ++i) {
        QVERIFY(links[i].id == initial[i].id && links[i].target == initial[i].target && links[i].output == initial[i].output);
    }
    canvas.undoStack().undo();
    QVERIFY(!settings().back().configured);
    canvas.undoStack().redo();
    dialog = open();
    QCOMPARE(numbers().front()->text(), QStringLiteral("0"));
    QVERIFY(button("branchSource")->text().contains(QStringLiteral("工件测量")));
    button("conditionClose")->click();
}

void NodeUiTests::edits_condition_branch_rules()
{
    namespace branch = tools::condition_branch;
    auto draft = take(make_empty_solution("条件分支"));
    auto& flow = draft.workflows.front();
    const auto id = take(IdFactory::generate<NodeId>());
    const auto a = take(IdFactory::generate<NodeId>()), b = take(IdFactory::generate<NodeId>());
    const auto later = take(IdFactory::generate<NodeId>());
    const std::array outputs{key<ControlOutputId>("route_a"), key<ControlOutputId>("route_b")};
    flow.interface.inputs.push_back({key<InputId>("count"), "工件计数", DataType::integer()});
    flow.nodes = {{id, "条件分支1", ToolConfiguration{key<ToolTypeId>(branch::tool_id), 1},
        {{key<ParameterId>("rows"), {take(branch::encode_rows({}))}},
         {key<ParameterId>("outlets"), {take(branch::encode_outlets(outputs))}}}},
        measurement_status(a), measurement_status(b), measurement_status(later)};
    flow.nodes[1].name = "检测1";
    flow.nodes[2].name = "检测2";
    flow.nodes[3].name = "检测3";
    flow.entries = {id};
    flow.control_links = {{take(IdFactory::generate<ControlLinkId>()), id, outputs[0], a},
                          {take(IdFactory::generate<ControlLinkId>()), id, outputs[1], b},
                          {take(IdFactory::generate<ControlLinkId>()), a, {}, later}};
    EditorWindow window(std::move(draft), take(app::make_production_tool_registry()));
    window.show();
    auto& canvas = scene(window);
    auto& model = static_cast<ControlGraphModel&>(canvas.graphModel());
    const auto rows = [&] {
        return take(branch::decode_rows(*source_value(model.draft().workflows.front().nodes.front(), "rows")));
    };
    const auto open = [&] { canvas.nodeDoubleClicked(model.canvas_id(id)); };
    open();
    QTRY_VERIFY(window.findChild<QWidget*>("branchTitle"));
    auto* dialog = window.findChild<QDialog*>("propertiesDialog");
    QVERIFY(dialog && dialog->isVisible() && !dialog->findChild<QTabBar*>());
    dialog->findChild<QPushButton*>("conditionAdd")->click();
    QCOMPARE(rows().size(), 1u);
    QCOMPARE(rows().front().name, std::string("int0"));
    const auto input = rows().front().id;
    auto* target = dialog->findChild<QComboBox*>("branchTarget");
    QVERIFY(target && target->isEnabled());
    QCOMPARE(target->currentIndex(), -1);
    QCOMPARE(target->count(), 2); // Indirect successor 4 must not be selectable.
    QCOMPARE(target->itemText(0), QStringLiteral("2"));
    QCOMPARE(target->itemText(1), QStringLiteral("3"));
    target->setCurrentIndex(1);
    dialog->findChild<QComboBox*>("branchJudge")->setCurrentIndex(1);
    QVERIFY(rows().front().outlet == outputs[1] && !rows().front().on_ok);
    auto* upper = dialog->findChild<QLineEdit*>("branchMaximum");
    upper->setText("9007199254740993");
    QTest::keyClick(upper, Qt::Key_Return);
    QCOMPARE(std::get<IntegerRange>(rows().front().range).maximum, 9007199254740993LL);
    const auto edit = exercise_dialog(*dialog, *dialog->findChild<QPushButton*>("conditionSubscribe"),
        {[](QDialog& picker) -> QPushButton* {
            auto* tree = picker.findChild<QTreeWidget*>("bindingResultTree");
            if (!tree) { return nullptr; }
            const auto matches = tree->findItems(QStringLiteral("工件计数"), Qt::MatchContains | Qt::MatchRecursive);
            if (matches.size() != 1) { return nullptr; }
            tree->setCurrentItem(matches.front());
            return picker.findChild<QPushButton*>("confirmSource");
        }});
    QVERIFY2(edit.isEmpty(), qPrintable(edit));
    const auto* source = binding_for(model, id, input);
    QVERIFY(source && source->conversion == ConversionKind::WrapOptional);
    dialog->findChild<QComboBox*>("conditionType")->setCurrentIndex(1);
    dialog->findChild<QPushButton*>("conditionAdd")->click();
    QCOMPARE(rows().size(), 2u);
    QVERIFY(std::holds_alternative<RealRange>(rows().back().range));
    dialog->findChildren<QComboBox*>("branchTarget").back()->setCurrentIndex(0);
    QCoreApplication::processEvents();
    QVERIFY(dialog->findChild<QComboBox*>("conditionType")->geometry().right()
        < dialog->findChild<QPushButton*>("conditionAdd")->geometry().left());
    const auto shots = qEnvironmentVariable("VISIONPRO_CONDITION_SCREENSHOTS");
    if (!shots.isEmpty()) { QVERIFY(dialog->grab().save(QDir(shots).filePath("condition-branch.png"))); }
    dialog->findChildren<QPushButton*>("conditionRemove").front()->click();
    QVERIFY(!binding_for(model, id, input));
    QCOMPARE(model.draft().workflows.front().control_links.size(), 3u);
    canvas.undoStack().undo();
    QVERIFY(binding_for(model, id, input));
    QCOMPARE(dialog->findChildren<QComboBox*>("branchTarget").size(), 2);
    dialog->findChild<QPushButton*>("conditionClose")->click();
    open();
    QTRY_VERIFY(window.findChild<QDialog*>("propertiesDialog")->isVisible());
    auto* reopened = window.findChild<QDialog*>("propertiesDialog");
    QCOMPARE(reopened->findChildren<QComboBox*>("branchTarget").front()->currentText(), QStringLiteral("3"));
    QCOMPARE(reopened->findChildren<QComboBox*>("branchJudge").front()->currentText(), QStringLiteral("NG"));
    const auto revision = canvas.undoStack().index();
    auto* link = reopened->findChildren<QPushButton*>("conditionSubscribe").front();
    const auto cancel = exercise_dialog(*reopened, *link, {[](QDialog& picker) {
        return picker.findChild<QPushButton*>("cancelSource");
    }});
    QVERIFY2(cancel.isEmpty(), qPrintable(cancel));
    QCOMPARE(canvas.undoStack().index(), revision);
    bool nested = false;
    QTimer::singleShot(0, reopened, [&] {
        auto* picker = reopened->findChild<QDialog*>("conditionPicker");
        nested = picker && picker->isVisible();
        if (picker) { QTimer::singleShot(1000, picker, &QDialog::reject); }
        reopened->close();
    });
    link->click();
    QVERIFY(nested);
    QCOMPARE(canvas.undoStack().index(), revision);
    QVERIFY(binding_for(model, id, input));
}

void NodeUiTests::edits_and_subscribes_condition_rows()
{
    auto tools = take(app::make_production_tool_registry());
    auto draft = take(make_empty_solution("Editor test"));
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
    QCOMPARE(tabs->count(), 2);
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
    const auto subscribe = [&](const QString& name, const QString& path, const char* button = "conditionSubscribe") {
        auto* link = current()->findChildren<QPushButton*>(button).at(current()->currentIndex().row());
        return exercise_dialog(inspector, *link, {[&](QDialog& dialog) -> QPushButton* {
            auto* tree = dialog.findChild<QTreeWidget*>("bindingResultTree");
            auto* search = dialog.findChild<QLineEdit*>("bindingSearch");
            if (!tree || !search || dialog.findChild<QPushButton*>("advancedBindingPath")) { return nullptr; }
            search->setText(name);
            const auto matches = tree->findItems(name, Qt::MatchContains | Qt::MatchRecursive);
            if (matches.size() != 1 || matches.front()->isHidden()) { return nullptr; }
            auto* row = matches.front();
            if (!path.isEmpty()) {
                row->setExpanded(true);
                row = row->child(0);
                if (!row || !tree->itemWidget(row, 1) || tree->isColumnHidden(1)) { return nullptr; }
                auto* index = tree->itemWidget(row, 1)->findChild<QLineEdit*>("bindingElementIndex");
                if (!index) { return nullptr; }
                index->selectAll();
                QTest::keyClicks(index, path);
            }
            tree->setCurrentItem(row);
            if (row->checkState(0) != Qt::Checked) { return nullptr; }
            return dialog.findChild<QPushButton*>("confirmSource");
        }});
    };
    QCOMPARE(current()->model()->rowCount(), 0);
    const auto new_type = [&] { return inspector.findChild<QComboBox*>("conditionType"); };
    QCOMPARE(new_type()->currentText(), "float");
    new_type()->setCurrentText("int");
    add();
    QTRY_COMPARE(current()->model()->rowCount(), 1);
    QCOMPARE(new_type()->currentText(), "int");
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

    const auto low = tools::condition_detection::minimum_input(integer);
    const auto high = tools::condition_detection::maximum_input(integer);
    QVERIFY(subscribe(QStringLiteral("多项计数"), QStringLiteral("1"), "conditionLowLink").isEmpty());
    sync();
    QVERIFY(binding_for(model, node_id, low));
    QVERIFY(!(current()->model()->index(0, 3).flags() & Qt::ItemIsEditable));
    QVERIFY(subscribe(QStringLiteral("多项计数"), QStringLiteral("2"), "conditionHighLink").isEmpty());
    sync();
    QVERIFY(binding_for(model, node_id, high));
    const auto clear_limit = [&](const char* button) {
        auto* clear = current()->findChild<QPushButton*>("conditionLowLink");
        return exercise_dialog(inspector, *clear, {[button](QDialog& dialog) -> QPushButton* {
            auto* manual = dialog.findChild<QRadioButton*>("conditionUnsubscribe");
            if (!manual || manual->isChecked()) { return nullptr; }
            manual->click();
            return manual->isChecked() ? dialog.findChild<QPushButton*>(button) : nullptr;
        }});
    };
    QVERIFY(clear_limit("cancelSource").isEmpty());
    sync();
    QVERIFY(binding_for(model, node_id, low));
    QVERIFY(clear_limit("confirmSource").isEmpty());
    sync();
    QVERIFY(!binding_for(model, node_id, low));
    QVERIFY(binding_for(model, node_id, high));
    QCOMPARE(current()->model()->index(0, 3).data().toString(), QStringLiteral("9007199254740993"));
    new_type()->setCurrentText("float");
    add();
    QTRY_COMPARE(current()->model()->rowCount(), 2);
    QCOMPARE(current()->currentIndex().row(), 1);
    const auto real = key<InputId>(current()->currentIndex().data(Qt::UserRole).toString().toStdString());
    QCOMPARE(current()->model()->index(1, 0).data().toString(), QStringLiteral("float0"));
    QCOMPARE(current()->model()->index(1, 4).data().toString(), QStringLiteral("1"));
    QVERIFY(!edit(1, 4, QStringLiteral("1.0000000000000002")));
    QVERIFY(edit(1, 4, QStringLiteral("1.125")));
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
    QCOMPARE(current()->model()->index(0, 4).data().toString(), QStringLiteral("1"));
    QVERIFY(!binding_for(model, node_id, high));
    QVERIFY(!binding_for(model, node_id, integer));
    canvas.undoStack().undo();
    sync();
    QVERIFY(binding_for(model, node_id, integer));
    QVERIFY(binding_for(model, node_id, high));
    tabs->setCurrentIndex(1);
    auto* check = inspector.findChild<QCheckBox*>("conditionText");
    QVERIFY(check->isVisible() && check->isChecked());
    check->click();
    const auto* placement = find_placement(model.draft(), flow_id, node_id);
    QVERIFY(placement && placement->display.texts.size() == 1 && !placement->display.texts.front().layer.visible);
}

void NodeUiTests::reopens_feature_roi_and_display_configuration()
{
    auto tools = take(app::make_production_tool_registry());
    const auto blob_type = key<ToolTypeId>("visionpro.locate.blob_analysis");
    const auto threshold_type = key<ToolTypeId>("visionpro.image.threshold");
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
    const auto before_remove = undo.index();
    const auto remove = exercise_dialog(inspector, *edit(), {[](QDialog& dialog) -> QPushButton* {
        auto* view = dialog.findChild<ImageView*>("roiImageView");
        if (!view) { return nullptr; }
        auto* viewport = view->viewport();
        const auto pos = view->mapFromScene(QPointF(35, 28));
        QTest::mouseClick(viewport, Qt::RightButton, {}, pos);
        QContextMenuEvent request(QContextMenuEvent::Mouse, pos, viewport->mapToGlobal(pos));
        QCoreApplication::sendEvent(viewport, &request);
        auto* menu = qobject_cast<QMenu*>(QApplication::activePopupWidget());
        if (!menu || menu->objectName() != "roiContextMenu" || menu->actions().size() != 1) { return nullptr; }
        QTest::mouseClick(menu, Qt::LeftButton, {}, menu->actionGeometry(menu->actions().front()).center());
        auto* prompt = qobject_cast<QMessageBox*>(QApplication::activeModalWidget());
        return prompt ? qobject_cast<QPushButton*>(prompt->button(QMessageBox::Yes)) : nullptr;
    }, [](QDialog& dialog) -> QPushButton* {
        auto* mode = dialog.findChild<QComboBox*>("roiSource");
        return mode && mode->currentText() == "全图" ? accept_button(dialog) : nullptr;
    }});
    QVERIFY2(remove.isEmpty(), qPrintable(remove));
    QCOMPARE(undo.index(), before_remove + 1);
    QCOMPARE(config(model.draft()).source, region.source);
    undo.undo();
    QVERIFY(std::holds_alternative<RotatedRect>(std::get<RegionPrimitive>(config(model.draft()).source).geometry));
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
    QVERIFY(canvas.edit_module_display(flow, threshold, [&](ModuleDisplayConfig& display) {
        auto& d = module_display::edit_text(display, module_display::region_text);
        d.caption = "本轮目标";
        d.layer.visible = true;
        d.font_size = 21;
        d.caption_source = IndexOutputReference{flow, blob, key<OutputId>("judgement_text"), {}};
        d.text_x_source = IndexOutputReference{flow, blob, key<OutputId>("count"), {}};
        d.text_y_source = IndexOutputReference{flow, threshold, key<OutputId>("image_height"), {}};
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
    QVERIFY(placement && placement->display.upstream == UpstreamDisplay{box} && placement->display.texts.size() == 1);
    QCOMPARE(placement->display.texts.front().caption, std::string("本轮目标"));
    QCOMPARE(placement->display.texts.front().font_size, 21);

    canvas.clearSelection();
    for (const auto id : {blob, threshold}) { canvas.nodeGraphicsObject(model.canvas_id(id))->setSelected(true); }
    QVERIFY(canvas.copy_selected_nodes() && canvas.paste_nodes());
    const auto& nodes = find_workflow(model.draft(), flow)->nodes;
    const auto producer = std::ranges::find_if(nodes, [&](const Node& n) { return n.id != blob && is_blob_analysis(&n); });
    const auto target = std::ranges::find_if(nodes, [&](const Node& n) { return n.id != threshold && is_image_threshold(&n); });
    QVERIFY(producer != nodes.end() && target != nodes.end());
    const auto producer_id = producer->id, target_id = target->id;
    const auto copied = [&]() -> const ModuleDisplayConfig& { return find_placement(model.draft(), flow, target_id)->display; };
    const auto before_delete = copied();
    QVERIFY(before_delete.upstream.size() == 1 && before_delete.texts.size() == 1);
    QCOMPARE(before_delete.upstream.front().source.node, producer_id);
    QCOMPARE(before_delete.texts.front().caption_source.value().node, producer_id);
    QCOMPARE(before_delete.texts.front().text_x_source.value().node, producer_id);
    QCOMPARE(before_delete.texts.front().text_y_source.value().node, target_id);
    canvas.clearSelection();
    canvas.nodeGraphicsObject(model.canvas_id(producer_id))->setSelected(true);
    QVERIFY(canvas.remove_selected_nodes());
    QVERIFY(copied().upstream.empty() && copied().texts.size() == 1);
    QVERIFY(!copied().texts.front().caption_source && !copied().texts.front().text_x_source);
    QCOMPARE(copied().texts.front().text_y_source.value().node, target_id);
    QCOMPARE(find_placement(model.draft(), flow, threshold)->display, placement->display);
    undo.undo();
    QCOMPARE(copied(), before_delete);
}

void NodeUiTests::subscribes_to_blob_centroid_from_result_tree()
{
    using namespace tools::formatting;
    const auto registry = take(app::make_production_tool_registry());
    const auto tool = key<ToolTypeId>("visionpro.locate.blob_analysis");
    const auto flow_id = take(IdFactory::generate<WorkflowId>());
    const auto blob = take(IdFactory::generate<NodeId>()), formatter = take(IdFactory::generate<NodeId>()), later = take(IdFactory::generate<NodeId>());
    const auto image = key<InputId>("image");
    const auto frame = key<CoordinateSystemId>("camera");
    const Binding from_image{image, {ScopedInputReference{flow_id, {}, image, {}}}};
    Workflow flow{flow_id, "检测", {key<SchemaId>("test.blob.selector"), 1, {{image, "图像", DataType::image()}}},
        {{blob, "上游 Blob", ToolConfiguration{tool, 1}, {from_image}},
         {formatter, "格式化", ToolConfiguration{key<ToolTypeId>(tool_id), version}},
         {later, "后序 Blob", ToolConfiguration{tool, 1}, {from_image}}},
        {{take(IdFactory::generate<ControlLinkId>()), blob, {}, formatter}, {take(IdFactory::generate<ControlLinkId>()), formatter, {}, later}},
        {}, {blob}};
    Solution draft{take(IdFactory::generate<SolutionId>()), "检测", infrastructure::solution_format_version, 1, {flow},
        {}, {}, {}, {{frame, CoordinateKind::Image, MeasurementUnit::Pixel, {0,0}, {1,0}, {0,-1}, Handedness::LeftHanded}}};
    ControlGraphModel model(std::move(draft), flow_id, registry);
    ControlScene scene(model);
    FormattingDialog inspector(nullptr, model, scene, {flow_id, formatter}, {}, 850);
    inspector.show();
    inspector.findChild<QPushButton*>("formatAdd")->click();
    auto* subscribe = inspector.findChild<QPushButton*>("formatSubscribe");
    QVERIFY(subscribe && subscribe->isEnabled());
    const auto edit = exercise_dialog(inspector, *subscribe, {[](QDialog& dialog) -> QPushButton* {
        auto* tree = dialog.findChild<QTreeWidget*>("formatSources");
        if (!tree || !tree->findItems("后序 Blob", Qt::MatchContains | Qt::MatchRecursive).isEmpty()) { return nullptr; }
        const auto matches = tree->findItems("[0].centroid.x", Qt::MatchContains | Qt::MatchRecursive);
        if (matches.isEmpty()) { return nullptr; }
        tree->setCurrentItem(matches.front());
        dialog.findChild<QComboBox*>("formatCode")->setEditText("%.1f");
        return dialog.findChild<QPushButton*>("formatConfirm");
    }});
    QVERIFY2(edit.isEmpty(), qPrintable(edit));
    inspector.findChild<QPushButton*>("formatSave")->click();
    QVERIFY2(inspector.result() == QDialog::Accepted, qPrintable(inspector.findChild<QLabel*>("formatHint")->text()));
    const auto* destination = find_node(model.draft().workflows.front(), formatter);
    const auto rules = take(decode(*source_value(*destination, "settings")));
    const auto& sub = std::get<Subscription>(rules.rows.at(0).parts.at(0));
    const auto* binding = binding_for(model, formatter, sub.id);
    const OutputReference expected{flow_id, blob, key<OutputId>("items"),
        {ElementSelection{0}, FieldSelection{key<FieldId>("centroid")}, FieldSelection{key<FieldId>("x")}}};
    QVERIFY(binding && binding->sources == std::vector<BindingSource>{expected} && binding->conversion == ConversionKind::Exact);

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
    const auto sources = workspace_image_sources(run, record);
    QVERIFY(!sources.empty() && sources.front().upstream && !sources.front().output);
    QCOMPARE(sources.front().result.invocation.node, blob);
    const auto& call = record.data().identity.invocation;
    ImagePanel preview;
    take(show_run_image(preview, run, sources.front().result.invocation, {}, &model.draft(), false, call));
    QVERIFY(preview.frame() && *preview.frame() == handle);
    preview.set_text_result(record, model.draft(), display_value_reader(run, call));
    const auto has_caption = [&](const QString& expected_text) {
        for (auto* item : preview.findChild<ImageView*>()->scene()->items()) {
            const auto* label = qgraphicsitem_cast<QGraphicsSimpleTextItem*>(item);
            if (label && label->isVisible() && label->text() == expected_text) { return true; }
        }
        return false;
    };
    QVERIFY(has_caption(QStringLiteral("格式化结果:2.5")));
    QVERIFY(scene.edit_module_display(flow_id, formatter, [](ModuleDisplayConfig& display) {
        module_display::edit_text(display, module_display::format_text).caption = "X = {格式化结果}";
    }));
    take(preview.refresh_display(model.draft()));
    QVERIFY(has_caption(QStringLiteral("X = 2.5")));
    preview.set_text_result(std::nullopt, model.draft());
    QVERIFY(!has_caption(QStringLiteral("X = 2.5")));
    QCOMPARE(take(run.inspect()).call_order, done.progress.call_order);
}

void NodeUiTests::configures_blob_analysis()
{
    auto tools = take(app::make_production_tool_registry());
    const auto type = key<ToolTypeId>("visionpro.locate.blob_analysis");
    auto draft = take(make_empty_solution("Editor test"));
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
    QCOMPARE(tabs->tabText(2), QStringLiteral("判定规则"));
    QCOMPARE(tabs->tabText(3), QStringLiteral("图层与文字"));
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
    QVERIFY(!inspector.findChild<QCheckBox*>("blobBounds")->isVisible());
    tabs->setCurrentIndex(3);
    auto* bounds = inspector.findChild<QCheckBox*>("blobBounds");
    QVERIFY(bounds && bounds->isChecked());
    bounds->click();
    const auto* placement = find_placement(model.draft(), flow, node);
    QVERIFY(placement && placement->display.graphics.size() == 1 && !module_display::layer(placement->display, module_display::bounds).visible);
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
    QCOMPARE(module_display::layer(find_placement(model.draft(), flow, node)->display, module_display::bounds).style.thickness, 4);
    canvas.undoStack().undo();
    QVERIFY(find_placement(model.draft(), flow, node)->display.empty());
}

void NodeUiTests::subscribes_to_a_shield_vertex_coordinate()
{
    const auto tools = take(app::make_production_tool_registry());
    const auto threshold = key<ToolTypeId>("visionpro.image.threshold");
    auto draft = take(make_empty_solution("Editor test"));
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

void NodeUiTests::edits_previews_and_reopens_formatting_rules()
{
    namespace fmt = tools::formatting;
    const auto catalog = take(app::make_production_tool_registry());
    const auto formatter = take(IdFactory::generate<NodeId>());
    Workflow flow{take(IdFactory::generate<WorkflowId>()), "Message", {key<SchemaId>("test.format.message"), 1},
        {{formatter, "格式化", ToolConfiguration{key<ToolTypeId>(fmt::tool_id), fmt::version}}}, {}, {}, {formatter}};
    Solution draft{take(IdFactory::generate<SolutionId>()), "Formatting", infrastructure::solution_format_version, 1, {flow}};
    EditorWindow window(draft, catalog);
    window.show();
    auto& canvas = scene(window);
    auto& undo = canvas.undoStack();
    const auto before = undo.index();
    const auto current = [&]() -> const Node& { return *find_node(window.draft().workflows.front(), formatter); };
    const auto open = [&]() -> QDialog* {
        if (!canvas.reveal_node(formatter)) { return nullptr; }
        window.findChild<QAction*>("showProperties")->trigger();
        QCoreApplication::processEvents();
        return window.findChild<QDialog*>("propertiesDialog");
    };
    auto* dialog = open();
    QVERIFY(dialog && dialog->isVisible() && dialog->findChild<FormattingEditor*>());
    dialog->findChild<QPushButton*>("formatAdd")->click();
    dialog->findChild<QPushButton*>("formatDiscard")->click();
    QVERIFY(current().bindings.empty());
    QCOMPARE(undo.index(), before);

    dialog = open();
    QVERIFY(dialog && dialog->isVisible());
    auto* tabs = dialog->findChild<QTabBar*>("moduleConfigTabs");
    QCOMPARE(tabs->count(), 2);
    QCOMPARE(tabs->tabText(0), QStringLiteral("基本参数"));
    QCOMPARE(tabs->tabText(1), QStringLiteral("结果显示"));
    QCOMPARE(tabs->currentIndex(), 0);
    const auto button = [&](const char* id) { return dialog->findChild<QPushButton*>(id); };
    button("formatAdd")->click();
    const auto edit = exercise_dialog(*dialog, *button("formatText"), {[](QDialog& part) {
        part.findChild<QLineEdit*>("formatContent")->setText(QStringLiteral("值=0001"));
        return part.findChild<QPushButton*>("formatConfirm");
    }});
    QVERIFY2(edit.isEmpty(), qPrintable(edit));
    button("formatCRLF")->click();
    auto* controller = window.findChild<RunController*>();
    const auto capture = [&](int width, const QString& name) {
        dialog->resize(width, dialog->height());
        dialog->activateWindow();
        QCoreApplication::processEvents();
        QCOMPARE(dialog->width(), width);
        const auto dir = qEnvironmentVariable("VISIONPRO_FORMAT_SCREENSHOTS");
        if (!dir.isEmpty()) {
            QVERIFY(QDir().mkpath(dir));
            QVERIFY(dialog->grab().save(dir + "/" + name + ".png"));
        }
    };
    capture(464, "main-464");
    capture(860, "main-860");
    QTest::keyClick(dialog, Qt::Key_F5);
    QTRY_COMPARE(dialog->findChild<QLabel*>("formatHint")->text(), QStringLiteral("值=0001\\r\\n"));
    QVERIFY(controller->runs().empty());
    tabs->setCurrentIndex(1);
    dialog->findChild<QLineEdit*>("formatCaption")->setText("Result = {格式化结果}");
    capture(464, "display-464");
    capture(860, "display-860");
    QVERIFY(current().bindings.empty());
    QTest::keyClick(dialog, Qt::Key_S, Qt::ControlModifier);
    QTRY_COMPARE(undo.index(), before + 1);
    const auto rules = take(fmt::decode(*source_value(current(), "settings")));
    QCOMPARE(rules.rows.size(), 1u);
    QVERIFY(rules.rows.front().end == fmt::Terminator::CRLF);
    undo.undo();
    QVERIFY(current().bindings.empty());
    const auto* placement = find_placement(window.draft(), flow.id, formatter);
    QVERIFY(!placement || placement->display.empty());
    undo.redo();
    QVERIFY(take(fmt::decode(*source_value(current(), "settings"))) == rules);
    window.findChild<QAction*>("runWorkflow")->trigger();
    QTRY_VERIFY(controller->can_start() && controller->runs().size() == 1);
    const auto raw = [](const NodeResult& record) {
        return *std::get<DataValue>(record.output(key<OutputId>("text"))->content).as_string();
    };
    const auto first = result_for(controller->runs().front(), formatter);
    QCOMPARE(raw(first), std::string("值=0001\r\n"));
    QTemporaryDir scratch;
    const auto path = std::filesystem::path(scratch.path().toStdWString()) / L"formatted-message";
    window.transfer_document(path, infrastructure::SolutionTransfer::SaveAs);
    QTRY_VERIFY(!window.file_busy() && std::filesystem::exists(path / "solution.json"));
    EditorWindow reopened(take(make_empty_solution("Editor test")), catalog);
    reopened.open_document(path);
    QTRY_VERIFY(!reopened.file_busy() && reopened.draft().id == draft.id);
    const auto* saved = find_placement(reopened.draft(), flow.id, formatter);
    QVERIFY(saved && saved->display.texts.size() == 1);
    QCOMPARE(saved->display.texts.front().caption, std::string("Result = {格式化结果}"));
    auto* second = reopened.findChild<RunController*>();
    reopened.findChild<QAction*>("runWorkflow")->trigger();
    QTRY_VERIFY(second->can_start() && second->runs().size() == 1);
    QCOMPARE(raw(result_for(second->runs().front(), formatter)), raw(first));

    // Open a different document containing a v1 formatter. Neither the valid draft nor the old file may change.
    QFile manifest(QString::fromStdWString((path / "solution.json").wstring()));
    QVERIFY(manifest.open(QIODevice::ReadOnly));
    auto json = QJsonDocument::fromJson(manifest.readAll()).object();
    manifest.close();
    auto flows = json["workflows"].toArray();
    auto saved_flow = flows.first().toObject();
    auto nodes = saved_flow["nodes"].toArray();
    auto legacy_node = nodes.first().toObject();
    auto legacy_tool = legacy_node["configuration"].toObject();
    legacy_tool["config_version"] = 1;
    legacy_node["configuration"] = legacy_tool;
    nodes[0] = legacy_node;
    saved_flow["nodes"] = nodes;
    flows[0] = saved_flow;
    json["workflows"] = flows;
    json["id"] = QString::fromStdString(take(IdFactory::generate<SolutionId>()).to_string());
    const auto unsupported = QJsonDocument(json).toJson();
    const auto legacy_path = scratch.path() + "/legacy";
    QVERIFY(QDir().mkpath(legacy_path));
    QFile legacy(legacy_path + "/solution.json");
    QVERIFY(legacy.open(QIODevice::WriteOnly));
    QCOMPARE(legacy.write(unsupported), unsupported.size());
    legacy.close();
    reopened.open_document(std::filesystem::path(legacy_path.toStdWString()));
    QTRY_VERIFY(!reopened.file_busy());
    QVERIFY(reopened.draft().id == draft.id);
    QVERIFY(is_formatting(find_node(reopened.draft().workflows.front(), formatter)));
    QVERIFY(legacy.open(QIODevice::ReadOnly));
    QCOMPARE(legacy.readAll(), unsupported);
}

void NodeUiTests::previews_blob_formatting_without_replaying_outputs()
{
    namespace fs = std::filesystem;
    const auto catalog = take(app::make_production_tool_registry());
    QTemporaryDir scratch;
    QVERIFY(scratch.isValid());
    const auto root = fs::path(scratch.path().toStdWString());
    const auto sample = fs::path(VISIONPRO_SAMPLES_DIRECTORY) / "formatting";
    for (const auto* file : {"parts.png", "solution.json"}) { fs::copy_file(sample / file, root / file); }
    EditorWindow window(take(make_empty_solution("Formatting sample")), catalog);
    window.show();
    window.open_document(root);
    QTRY_VERIFY(!window.file_busy());
    const auto& flow = window.draft().workflows.front();
    QCOMPARE(flow.nodes.size(), 5u);
    const auto formatter = flow.nodes.at(3).id;
    auto& canvas = scene(window);
    QVERIFY(canvas.reveal_node(formatter));
    auto* controller = window.findChild<RunController*>();
    window.findChild<QAction*>("runWorkflow")->trigger();
    QTRY_VERIFY_WITH_TIMEOUT(controller->can_start() && controller->runs().size() == 1, 10000);
    const auto first = controller->runs().front();
    const auto progress = take(first.inspect());
    QCOMPARE(progress.status, ExecutionStatus::Succeeded);
    const auto record = result_for(first, formatter);
    const auto payload = formatting_output(record);
    QVERIFY(payload && *payload == "SN=000123,RESULT=NG,COUNT=3,AREA=62.000\r\nITEMS=(30,1)(20,1)(12,1)\r\n");
    const auto files = root / "results" / "NG";
    QVERIFY(fs::exists(files));
    const auto outputs = [&] {
        std::map<fs::path, fs::file_time_type> stamps;
        for (const auto& file : fs::directory_iterator(files)) { stamps.emplace(file.path(), file.last_write_time()); }
        return stamps;
    };
    const auto original = outputs();
    QVERIFY(!original.empty());
    QVERIFY(canvas.reveal_node(formatter));
    window.findChild<QAction*>("showProperties")->trigger();
    auto* editor = window.findChild<QDialog*>("propertiesDialog");
    QVERIFY(editor && editor->isVisible());
    auto* hint = editor->findChild<QLabel*>("formatHint");
    QVERIFY(hint);
    editor->resize(860, editor->height());
    editor->activateWindow();
    QCoreApplication::processEvents();
    QTest::keyClick(editor, Qt::Key_F5);
    QTRY_COMPARE(hint->text(), visible_format_text(QString::fromUtf8(payload->data(), payload->size())));
    const auto directory = qEnvironmentVariable("VISIONPRO_FORMAT_SCREENSHOTS");
    if (!directory.isEmpty()) {
        QVERIFY(QDir().mkpath(directory));
        QVERIFY(editor->grab().save(directory + "/sample-860.png"));
    }
    QCOMPARE(controller->runs().size(), 1u);
    QCOMPARE(take(first.inspect()).call_order, progress.call_order);
    QVERIFY(outputs() == original);
    editor->findChild<QComboBox*>("formatGroups")->setEditText("[]");
    QTest::keyClick(editor, Qt::Key_F5);
    QTRY_VERIFY(hint->text().endsWith("ITEMS=[30,1][20,1][12,1]\\r\\n"));
    QVERIFY(outputs() == original);
    editor->findChild<QPushButton*>("formatSave")->click();
    QVERIFY2(!editor->isVisible(), qPrintable(hint->text()));
    window.findChild<QAction*>("runWorkflow")->trigger();
    QTRY_VERIFY_WITH_TIMEOUT(controller->can_start() && controller->runs().size() == 2, 10000);
    const auto changed = result_for(controller->runs().back(), formatter);
    const auto current = formatting_output(changed);
    QVERIFY(current && current->ends_with("ITEMS=[30,1][20,1][12,1]\r\n"));
    QVERIFY(formatting_output(record) == payload);
}

void NodeUiTests::edits_and_reopens_send_node()
{
    const auto catalog = take(app::make_production_tool_registry());
    const auto producer = take(IdFactory::generate<NodeId>()), sender = take(IdFactory::generate<NodeId>());
    const auto x = take(IdFactory::generate<VariableId>()), y = take(IdFactory::generate<VariableId>());
    Workflow flow{take(IdFactory::generate<WorkflowId>()), "发送", {key<SchemaId>("test.send.edit"), 1},
        {measurement_status(producer),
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
        for (auto* port : tree->findItems(QStringLiteral("模块状态"), Qt::MatchContains | Qt::MatchRecursive)) {
            if (port->parent() && port->parent()->text(0).contains(QStringLiteral("实测"))) {
                tree->setCurrentItem(port);
                return accept_button(dialog);
            }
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
    QCOMPARE(read(controller, x).current_value, DataValue::integer(1));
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
    EditorWindow reopened(take(make_empty_solution("Editor test")), catalog);
    reopened.open_document(path);
    QTRY_VERIFY(!reopened.file_busy() && reopened.draft().id == draft.id);
    auto* second = reopened.findChild<RunController*>();
    reopened.findChild<QAction*>("runWorkflow")->trigger();
    QTRY_VERIFY(second->can_start() && second->runs().size() == 1);
    QCOMPARE(read(second, x).current_value, DataValue::integer(1));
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
    QTRY_VERIFY(!reopened.findChild<QCheckBox*>("followLatest")->isChecked() && receipt().contains(QStringLiteral("X · 1")));
    QVERIFY(!receipt().contains(QStringLiteral("X · 101")));
    QCOMPARE(read(second, x).current_value, DataValue::integer(101));
    QCOMPARE(read(second, x).revision, 2ULL);
}

void NodeUiTests::configures_image_output_and_selects_upstream_marks()
{
    const auto tools = take(app::make_production_tool_registry());
    const auto type = key<ToolTypeId>("visionpro.image.output");
    auto draft = take(make_empty_solution("Editor test"));
    const auto integer_trigger = take(IdFactory::generate<VariableId>());
    const auto string_trigger = take(IdFactory::generate<VariableId>());
    draft.variables.push_back({integer_trigger,"计数判定",DataType::integer(),ConfigValue::integer(1)});
    draft.variables.push_back({string_trigger,"文字判定",DataType::string(),take(ConfigValue::string("NG"))});
    auto& flow = draft.workflows.front();
    const auto sink = take(IdFactory::generate<NodeId>());
    const auto blob = take(IdFactory::generate<NodeId>());
    flow.nodes = {{blob, "Blob", ToolConfiguration{key<ToolTypeId>("visionpro.locate.blob_analysis"), 1}},
                  {sink, "Output", ToolConfiguration{type, 1}}};
    flow.control_links = {{take(IdFactory::generate<ControlLinkId>()), blob, {}, sink}};
    flow.entries = {blob};
    ControlGraphModel model(draft,flow.id,tools);
    ControlScene canvas(model);
    EditorInspector inspector(model,canvas,tools);
    inspector.resize(470,600);
    inspector.show();
    inspector.pin(NodeTarget{flow.id,sink});
    auto* tabs = inspector.findChild<QTabBar*>("moduleConfigTabs");
    QVERIFY(tabs);
    QTRY_COMPARE(tabs->tabText(2),QStringLiteral("文字与图层"));
    QCOMPARE(tabs->tabText(1),QStringLiteral("图形样式"));
    QCOMPARE(tabs->tabText(3),QStringLiteral("存图与传输"));
    tabs->setCurrentIndex(3);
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
    const QString prefix = QStringLiteral("layer.") + QString::fromStdString(blob.to_string()) + ".items.";
    auto mark = [&] {
        for (auto* item : inspector.findChildren<QCheckBox*>(prefix + "blob_centroids")) { if (item->isVisible()) { return item; } }
        return static_cast<QCheckBox*>(nullptr);
    };
    QTRY_VERIFY(mark());
    mark()->click();
    const auto* binding = binding_for(model,sink,key<InputId>("blob_centroids"));
    QVERIFY(binding && binding->sources.size() == 1);
    QVERIFY(binding->cardinality == BindingCardinality::MultipleSources);
    QCOMPARE(std::get<OutputReference>(binding->sources.front()).node, blob);
    const auto style_button = [&] {
        for (auto* item : inspector.findChildren<QPushButton*>(prefix+"blob_centroids.style")) { if (item->isVisible()) { return item; } }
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
    QCOMPARE(style.source.node,blob);
    QVERIFY(style.style.ok_color == "#00ff00" && style.style.ng_color == "#ff0000" && style.style.opacity == 46 && style.style.thickness == 3);
    canvas.undoStack().undo();
    QVERIFY(target_node()->display_styles.empty());
    canvas.undoStack().undo();
    QVERIFY(!binding_for(model,sink,key<InputId>("blob_centroids")));
}

void NodeUiTests::preserves_full_width_values_and_defaults()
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
    const auto draft = canvas_fixture();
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

void NodeUiTests::locates_workflow_input_from_inside_group()
{
    auto draft = canvas_fixture();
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

void NodeUiTests::edits_and_reloads_workflow_admission()
{
    const auto catalog = take(app::make_production_tool_registry());
    EditorWindow window(take(make_empty_solution("Admission")), catalog);
    window.show();
    auto& inspector = properties(window);
    auto* edit = inspector.findChild<QPushButton*>(QStringLiteral("editWorkflowAdmission"));
    QVERIFY(edit && edit->text().contains(QStringLiteral("并发 1 · 等待 0 · 返回忙状态")));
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
    EditorWindow reopened(take(make_empty_solution("Admission")), catalog);
    reopened.open_document(directory);
    QTRY_VERIFY(!reopened.file_busy() && reopened.draft().workflows.front().admission == configured);
    const auto* saved = properties(reopened).findChild<QPushButton*>(QStringLiteral("editWorkflowAdmission"));
    QVERIFY(saved && saved->text().contains(QStringLiteral("并发 2 · 等待 3 · 拒绝")));
}

void NodeUiTests::edits_loop_settings_and_collects_a_selected_field()
{
    const auto draft = canvas_fixture();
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

void NodeUiTests::commits_binding_and_group_outlet_through_dialogs()
{
    const auto draft = canvas_fixture();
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

void NodeUiTests::edits_threshold_inline_then_binds_output()
{
    auto tools = take(app::make_production_tool_registry());
    const auto type = key<ToolTypeId>("visionpro.image.threshold");
    auto draft = take(make_empty_solution("Threshold inspector"));
    auto& flow = draft.workflows.front();
    const auto producer = take(IdFactory::generate<NodeId>());
    const auto consumer = take(IdFactory::generate<NodeId>());
    const auto target = key<ParameterId>("low_threshold");
    flow.nodes = {measurement_status(producer), {consumer, "Threshold", ToolConfiguration{type, tools.find_descriptor(type)->config_version}, {{target, {ConfigValue::integer(128)}}}}};
    flow.control_links = {{take(IdFactory::generate<ControlLinkId>()), producer, {}, consumer}};
    flow.entries = {producer};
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
        for (auto* item : tree->findItems(QStringLiteral("模块状态"), Qt::MatchExactly | Qt::MatchRecursive)) {
            if (item->parent() && item->parent()->text(0).startsWith(QStringLiteral("实测 ["))) {
                tree->setCurrentItem(item);
                return accept_button(dialog);
            }
        }
        return nullptr;
    }});
    QVERIFY2(changed.isEmpty(), qPrintable(changed));
    const auto* output = std::get_if<OutputReference>(&source());
    QVERIFY(output && output->node == producer && std::get<OutputId>(output->output) == key<OutputId>("module_status"));
    QTRY_VERIFY(!spin());
    const auto before_reset = canvas.undoStack().index();
    const auto request_reset = [&](QMessageBox::StandardButton answer) {
        auto* reset = inspector.findChild<QPushButton*>("resetRunParameters");
        QVERIFY(reset && reset->isEnabled());
        bool prompted = false;
        QTimer::singleShot(0, &inspector, [&] {
            auto* prompt = qobject_cast<QMessageBox*>(QApplication::activeModalWidget());
            if (!prompt) { return; }
            prompted = prompt->text().contains(QStringLiteral("低阈值"));
            prompt->button(answer)->click();
        });
        reset->click();
        QVERIFY(prompted);
    };
    request_reset(QMessageBox::No);
    QCOMPARE(canvas.undoStack().index(), before_reset);
    QVERIFY(std::holds_alternative<OutputReference>(source()));
    request_reset(QMessageBox::Yes);
    QTRY_VERIFY(spin() && spin()->value() == 128);
    QCOMPARE(canvas.undoStack().index(), before_reset + 1);
    canvas.undoStack().undo();
    QTRY_VERIFY(!spin());
    QVERIFY(std::holds_alternative<OutputReference>(source()));
    auto* locate = inspector.findChild<QPushButton*>(QStringLiteral("locateBindingSource"));
    QVERIFY(locate);
    locate->click();
    QVERIFY(canvas.selected_nodes() == std::vector<NodeId>{producer});
}

} // namespace visionpro::ui
