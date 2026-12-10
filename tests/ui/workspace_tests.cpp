#include "node_ui_tests.hpp"
#include "control_scene.hpp"
#include "editor_window.hpp"
#include "image_panel.hpp"
#include "image_source_fields.hpp"
#include "image_source_strip.hpp"
#include "module_history_panel.hpp"
#include "run_controller.hpp"
#include "run_image.hpp"
#include "production_tool_catalog.hpp"
#include "workspace_appearance.hpp"

#include <visionpro/core/id_factory.hpp>
#include <visionpro/core/shared_data.hpp>
#include <visionpro/core/schema_id_factory.hpp>
#include <QtNodes/internal/NodeGraphicsObject.hpp>

#include <QAction>
#include <QAbstractButton>
#include <QApplication>
#include <QCheckBox>
#include <QClipboard>
#include <QComboBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QPushButton>
#include <QDockWidget>
#include <QFileDialog>
#include <QDir>
#include <QGraphicsSimpleTextItem>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMenu>
#include <QScrollArea>
#include <QScopeGuard>
#include <QScreen>
#include <QSettings>
#include <QSplitter>
#include <QTabBar>
#include <QTableView>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>
#include <QToolButton>
#include <QTreeWidget>
#include <QUndoStack>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <iterator>
#include <stdexcept>

namespace visionpro::ui {
namespace {
using namespace core;
using namespace workflow;
namespace fs = std::filesystem;

template<class T> T take(Result<T> value)
{
    if (auto* error = std::get_if<Diagnostic>(&value)) { throw std::runtime_error(error->message); }
    return std::get<T>(std::move(value));
}

template<class T> T fixture_id(std::string_view suffix)
{
    return take(IdFactory::parse<T>("5ca4f87a-ea1e-4d62-89b0-00000000" + std::string(suffix)));
}

template<class T> T* control(QObject& owner, const char* name)
{
    auto* found = owner.findChild<T*>(QString::fromLatin1(name));
    if (!found) { throw std::runtime_error(std::string("Missing UI control: ") + name); }
    return found;
}
const auto inspection_id = fixture_id<WorkflowId>("6910");

QPoint node_position(QGraphicsView& view, const NodeId& node)
{
    auto& scene = dynamic_cast<ControlScene&>(*view.scene());
    const auto& model = static_cast<const ControlGraphModel&>(scene.graphModel());
    auto* item = scene.nodeGraphicsObject(model.canvas_id(node));
    if (!item) { throw std::runtime_error("The fixture node is missing from the canvas."); }
    view.ensureVisible(item);
    return view.mapFromScene(item->sceneBoundingRect().center());
}

QRect workspace_rect(const QWidget& widget, const QWidget& window)
{
    return {widget.mapTo(&window, QPoint{}), widget.size()};
}

QDialog* visible_properties(EditorWindow& window)
{
    auto* dialog = window.findChild<QDialog*>(QStringLiteral("propertiesDialog"));
    return dialog && dialog->isVisible() ? dialog : nullptr;
}

QPushButton* mapping_button(EditorWindow& window, const QString& field)
{
    auto* tree = control<QTreeWidget>(window, "moduleOutputTree");
    for (QTreeWidgetItemIterator it(tree); *it; ++it) {
        if ((*it)->data(0, Qt::UserRole).toString() == field) {
            return qobject_cast<QPushButton*>(tree->itemWidget(*it, 4));
        }
    }
    return nullptr;
}

bool edit_mapping(EditorWindow& window, const QString& field, VariableScope scope, const QString& choice,
    const QString& name = {}, const std::function<bool(const QComboBox&, const QComboBox&)>& check = {})
{
    auto* button = mapping_button(window, field);
    if (!button || !button->isEnabled()) { return false; }
    bool accepted = false;
    QTimer dispatch;
    dispatch.setSingleShot(true);
    QObject::connect(&dispatch, &QTimer::timeout, &window, [&] {
        auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
        if (!dialog) { return; }
        auto* scopes = dialog->findChild<QComboBox*>("resultVariableScope");
        auto* targets = dialog->findChild<QComboBox*>("resultVariableTarget");
        if (!scopes || !targets) { dialog->reject(); return; }
        scopes->setCurrentIndex(scopes->findData(static_cast<int>(scope)));
        if (check && !check(*scopes, *targets)) { dialog->reject(); return; }
        const int index = targets->findData(choice);
        if (index < 0) { dialog->reject(); return; }
        targets->setCurrentIndex(index);
        if (choice == QStringLiteral("new")) { control<QLineEdit>(*dialog, "resultVariableName")->setText(name); }
        auto* ok = dialog->findChild<QDialogButtonBox*>()->button(QDialogButtonBox::Ok);
        if (!ok->isEnabled()) { dialog->reject(); return; }
        accepted = true;
        ok->click();
    });
    dispatch.start(0);
    button->click();
    return accepted;
}

} // namespace

void NodeUiTests::initTestCase()
{
    QVERIFY(settings_directory_.isValid());
    const auto directory = qEnvironmentVariable("VISIONPRO_TEST_REOPEN_SETTINGS", settings_directory_.path());
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, directory);
    QSettings::setPath(QSettings::IniFormat, QSettings::SystemScope, directory);
}

void NodeUiTests::panels_float_and_redock()
{
    const auto registry = take(app::make_production_tool_registry());
    const auto sample = take(infrastructure::load_solution(fs::path(VISIONPRO_SAMPLES_DIRECTORY) / "blob-analysis", registry));
    EditorWindow window(sample.solution(), registry);
    window.resize(1280, 720);
    window.show();
    QVERIFY(QTest::qWaitForWindowExposed(&window));
    auto* history = control<QDockWidget>(window, "moduleHistoryDock");
    auto* diagnostics = control<QDockWidget>(window, "diagnosticsDock");
    auto* image = control<QWidget>(window, "imagePanel");
    auto* canvas = control<QGraphicsView>(window, "workflowCanvas");
    auto* canvas_host = qobject_cast<QMainWindow*>(diagnostics->parentWidget());
    QVERIFY(canvas_host);
    QVERIFY(!history->visibleRegion().isEmpty() && diagnostics->isHidden());
    QTest::mouseClick(control<QToolButton>(window, "openDiagnostics"), Qt::LeftButton);
    QVERIFY(!diagnostics->isFloating() && diagnostics->features().testFlag(QDockWidget::DockWidgetMovable));
    auto* undock = diagnostics->findChild<QAbstractButton*>(QStringLiteral("qt_dockwidget_floatbutton"));
    QVERIFY(undock && undock->isVisible());
    QTest::mouseClick(undock, Qt::LeftButton);
    QTRY_VERIFY(diagnostics->isFloating());
    diagnostics->setFloating(false);
    diagnostics->raise();
    QTRY_VERIFY(!diagnostics->isFloating() && !diagnostics->visibleRegion().isEmpty());
    QCOMPARE(canvas_host->dockWidgetArea(diagnostics), Qt::BottomDockWidgetArea);
    QVERIFY(workspace_rect(*canvas, window).bottom() < workspace_rect(*diagnostics, window).top());
    QVERIFY(workspace_rect(*image, window).bottom() < workspace_rect(*history, window).top());
    QVERIFY(diagnostics->close());
    QTest::mouseClick(control<QToolButton>(window, "openDiagnostics"), Qt::LeftButton);
    QTRY_VERIFY(!history->visibleRegion().isEmpty() && !diagnostics->visibleRegion().isEmpty());
    QCOMPARE(window.size(), QSize(1280, 720));
}

void NodeUiTests::toolbar_icons_keep_transparent_margins()
{
    const auto registry = take(app::make_production_tool_registry());
    const auto sample = take(infrastructure::load_solution(fs::path(VISIONPRO_SAMPLES_DIRECTORY) / "blob-analysis", registry));
    EditorWindow window(sample.solution(), registry);
    const auto icon = control<QAction>(window, "runWorkflow")->icon();
    for (const qreal scale : {1.0, 1.25, 1.5}) {
        for (auto mode : {QIcon::Normal, QIcon::Disabled}) {
            const auto pixels = icon.pixmap(QSize(18, 18), scale, mode).toImage();
            QVERIFY(!pixels.isNull());
            QCOMPARE(pixels.size(), QSize(18, 18) * scale);
            QCOMPARE(qAlpha(pixels.pixel(0, 0)), 0);
            int ink = 0;
            for (int y = 0; y < pixels.height(); ++y) {
                for (int x = 0; x < pixels.width(); ++x) { ink += qAlpha(pixels.pixel(x, y)) > 0; }
            }
            QVERIFY(ink > 0 && ink < pixels.width() * pixels.height() / 2);
        }
    }
}

void NodeUiTests::remembers_and_resets_workspace_layout()
{
    QTemporaryDir temp;
    QSettings settings(temp.filePath(QStringLiteral("layout.ini")), QSettings::IniFormat);
    const auto registry = take(app::make_production_tool_registry());
    const auto sample = take(infrastructure::load_solution(fs::path(VISIONPRO_SAMPLES_DIRECTORY) / "blob-analysis", registry));
    int pinned_width = 0;
    QSize stored_size;
    {
        EditorWindow first(sample.solution(), registry, nullptr, &settings);
        stored_size = QSize(1280, 720).boundedTo(first.screen()->availableGeometry().size() - QSize(16, 48));
        first.resize(stored_size);
        first.show();
        QVERIFY(QTest::qWaitForWindowExposed(&first));
        auto* splitter = control<QSplitter>(first, "workspaceSplitter");
        const int rail_width = splitter->sizes().front();
        control<QToolButton>(first, "searchToolbox")->click();
        QCOMPARE(splitter->sizes().front(), rail_width);
        control<QToolButton>(first, "pinToolDrawer")->click();
        QVERIFY(splitter->sizes().front() > rail_width);
        splitter->setSizes({320, 470, 480});
        pinned_width = splitter->sizes().front();
        control<QAction>(first, "showResultPanel")->setChecked(false);
        QVERIFY(first.close());
    }
    QCOMPARE(settings.value("workspace/layout/version").toInt(), 1);
    {
        EditorWindow reopened(sample.solution(), registry, nullptr, &settings);
        reopened.show();
        QVERIFY(QTest::qWaitForWindowExposed(&reopened));
        QCOMPARE(reopened.size(), stored_size);
        auto* splitter = control<QSplitter>(reopened, "workspaceSplitter");
        QCOMPARE(splitter->sizes().front(), pinned_width);
        QVERIFY(control<QToolButton>(reopened, "pinToolDrawer")->isChecked());
        QVERIFY(control<QDockWidget>(reopened, "moduleHistoryDock")->isHidden());
        control<QAction>(reopened, "resetWorkspaceLayout")->trigger();
        QVERIFY(!control<QToolButton>(reopened, "pinToolDrawer")->isChecked());
        QVERIFY(splitter->sizes().front() < pinned_width);
        QVERIFY(control<QDockWidget>(reopened, "moduleHistoryDock")->isVisible());
        QVERIFY(!control<QAction>(reopened, "undoDraft")->isEnabled());
        QVERIFY(reopened.close());
    }
    for (const int version : {1, 99}) {
        settings.setValue("workspace/layout/version", version);
        settings.setValue("workspace/layout/pinned", true);
        settings.setValue("workspace/layout/columns", QByteArray("corrupt"));
        EditorWindow recovered(sample.solution(), registry, nullptr, &settings);
        QVERIFY(!control<QToolButton>(recovered, "pinToolDrawer")->isChecked());
        QVERIFY(control<QAction>(recovered, "showResultPanel")->isChecked());
    }
}

void NodeUiTests::blob_analysis_workspace_layout()
{
    const auto registry = take(app::make_production_tool_registry());
    const auto package = fs::path(VISIONPRO_SAMPLES_DIRECTORY) / "blob-analysis";
    const auto document = take(infrastructure::load_solution(package, registry));
    EditorWindow window(document.solution(), registry);
    const auto& flow = document.solution().workflows.front();
    const auto node = std::ranges::find_if(flow.nodes, [](const auto& entry) { return is_blob_analysis(&entry); });
    QVERIFY(node != flow.nodes.end());
    window.show();
    QVERIFY(QTest::qWaitForWindowExposed(&window));
    auto* canvas = control<QGraphicsView>(window, "workflowCanvas");
    auto* scene = dynamic_cast<ControlScene*>(canvas->scene());
    QVERIFY(scene && scene->select_workflow(flow.id) && scene->reveal_node(node->id));
    auto* results = control<QTabBar>(window, "workspaceResultTabs");
    results->setCurrentIndex(0);
    auto& appearance = WorkspaceAppearance::instance();
    const auto restore = qScopeGuard([&appearance, mode = appearance.mode()] { appearance.setMode(mode); });
    for (const auto size : {QSize{1280,720}, QSize{1440,800}}) {
        appearance.setMode(size.width() == 1280 ? AppearanceMode::Light : AppearanceMode::Dark);
        window.resize(size);
        QTRY_COMPARE(window.size(), size);
        auto* table = control<QTableView>(window, "blobResults");
        QTRY_VERIFY(table->viewport()->visibleRegion().boundingRect().width() >= 120);
        QVERIFY(table->viewport()->visibleRegion().boundingRect().height() > 16);
        control<QAction>(window, "showProperties")->trigger();
        auto* dialog = visible_properties(window);
        QVERIFY(dialog && dialog->windowTitle().contains(QString::fromStdString(node->name)));
        QCOMPARE(dialog->palette().window().color(), window.palette().window().color());
        auto* tabs = control<QTabBar>(*dialog, "moduleConfigTabs");
        tabs->setFocus();
        QTest::keyClick(tabs, Qt::Key_Right);
        QCOMPARE(tabs->currentIndex(), 1);
        auto* advanced = control<QToolButton>(*dialog, "blobAdvanced");
        auto* scroll = dialog->findChild<QScrollArea*>();
        QVERIFY(scroll);
        scroll->ensureWidgetVisible(advanced);
        advanced->setFocus();
        if (advanced->isChecked()) { QTest::keyClick(advanced, Qt::Key_Space); }
        QTest::keyClick(advanced, Qt::Key_Space);
        QVERIFY(advanced->isChecked());
        QVERIFY(!advanced->visibleRegion().isEmpty());
        auto* ok = dialog->findChild<QDialogButtonBox*>()->button(QDialogButtonBox::Close);
        QVERIFY(ok && ok->text() == QStringLiteral("确定") && !ok->visibleRegion().isEmpty());
        ok->setFocus();
        QTest::keyClick(ok, Qt::Key_Space);
        QTRY_VERIFY(!visible_properties(window));
    }
    control<QTabBar>(window, "workspaceOutputTabs")->setCurrentIndex(2);
    auto* mapping = control<QPushButton>(window, "mapResultVariable.total_area");
    bool mapped = false;
    QTimer::singleShot(0, [&] {
        auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
        if (!dialog) { return; }
        auto* choices = control<QComboBox>(*dialog, "resultVariableTarget");
        choices->setCurrentIndex(choices->findData("new"));
        control<QLineEdit>(*dialog, "resultVariableName")->setText("Measured area");
        mapped = true;
        dialog->accept();
    });
    mapping->click();
    QVERIFY(mapped);
    const auto area = std::ranges::find(window.draft().variables, "Measured area", &GlobalVariableDefinition::name);
    QVERIFY(area != window.draft().variables.end() && area->type == DataType::real());
}

void NodeUiTests::condition_detection_history_and_overlay()
{
    const auto original = fs::path(VISIONPRO_SAMPLES_DIRECTORY) / "condition-detection";
    QTemporaryDir scratch;
    QVERIFY(scratch.isValid());
    const auto package = fs::path(scratch.path().toStdU16String()) / "condition";
    fs::copy(original, package, fs::copy_options::recursive);
    const auto registry = take(app::make_production_tool_registry());
    const auto document = take(infrastructure::load_solution(package, registry));
    const auto& flow = document.solution().workflows.front();
    const auto node = std::ranges::find_if(flow.nodes, [](const Node& n) { return is_condition_detection(&n); });
    QVERIFY(node != flow.nodes.end());
    EditorWindow window(document.solution(), registry);
    window.show();
    window.open_document(package);
    QTRY_VERIFY_WITH_TIMEOUT(!window.file_busy(), 10000);
    auto& scene = dynamic_cast<ControlScene&>(*control<QGraphicsView>(window, "workflowCanvas")->scene());
    QVERIFY(scene.reveal_node(node->id));
    auto* controller = window.findChild<RunController*>();
    auto* history = window.findChild<ModuleHistoryPanel*>();
    auto* run = control<QAction>(window, "runWorkflow");
    control<QTabBar>(window, "workspaceResultTabs")->setCurrentIndex(0);
    auto* table = control<QTableView>(window, "conditionResults");
    auto* model = table->model();
    QCOMPARE(model->rowCount(), 0);
    QVERIFY(!history->selected_run() && !history->selected_invocation());
    run->trigger();
    QTRY_VERIFY_WITH_TIMEOUT(controller->can_start() && controller->runs().size() == 1, 10000);
    const auto first = controller->runs().front();
    QTRY_COMPARE(model->rowCount(), 2);
    QCOMPARE(model->index(0, 3).data().toString(), "3");
    QCOMPARE(model->index(1, 3).data().toString(), "62");
    QVERIFY(model->index(1, 7).data().toString().contains("total_area"));
    auto* outputs = control<QTabBar>(window, "workspaceOutputTabs");
    outputs->setCurrentIndex(2);
    auto* tree = control<QTreeWidget>(window, "moduleOutputTree");
    auto* root = tree->topLevelItem(0);
    QVERIFY(root && root->childCount() == 6);
    QCOMPARE(root->child(2)->text(2), "OK");
    root->child(4)->setExpanded(true);
    QCOMPARE(root->child(4)->childCount(), 2);
    QCOMPARE(root->child(4)->child(1)->text(2), "OK");

    outputs->setCurrentIndex(1);
    auto* pane = control<ImagePanel>(window, "flowImagePanel");
    auto* sources = control<QComboBox>(window, "flowImageChannel");
    QVERIFY(!pane->frame());
    sources->setCurrentIndex(1);
    QTRY_VERIFY(pane->frame());
    const auto find_caption = [](ImagePanel& panel, const QString& text) -> QGraphicsSimpleTextItem* {
        for (auto* item : panel.findChild<ImageView*>()->scene()->items()) {
            auto* label = qgraphicsitem_cast<QGraphicsSimpleTextItem*>(item);
            if (label && label->isVisible() && label->text() == text) { return label; }
        }
        return nullptr;
    };
    const auto caption = [&](const QString& text) { return find_caption(*pane, text); };
    QTRY_VERIFY(caption(QStringLiteral("结果：OK")));
    auto* comparison = control<QCheckBox>(window, "flowImageComparison");
    comparison->setChecked(true);
    auto* compare_image = control<ImagePanel>(window, "comparisonImage1");
    control<QComboBox>(window, "comparisonSource1")->setCurrentIndex(1);
    auto* graphics = control<QToolButton>(window, "comparisonGraphics1")->menu();
    const auto conditions = graphics->actions();
    const auto text_layer = std::ranges::find_if(conditions, [](const QAction* action) {
        return action->text() == QStringLiteral("条件检测 / 文本");
    });
    QVERIFY(text_layer != conditions.end());
    (*text_layer)->setChecked(true);
    QVERIFY(find_caption(*compare_image, QStringLiteral("结果：OK")));
    comparison->setChecked(false);
    QVERIFY(scene.edit_condition_display(flow.id, node->id, [](ConditionDisplay& style) {
        style.prefix = "检测 ";
        style.text.style.ng_color = "#C03365";
        style.font_size = 23;
        style.text_x = 7;
        style.text_y = 9;
    }));
    QTRY_VERIFY(caption(QStringLiteral("检测 OK")));
    table->sortByColumn(0, Qt::AscendingOrder);
    QCOMPARE(model->index(0, 0).data().toString(), "Float0");
    table->setCurrentIndex(model->index(0, 0));
    table->setFocus();
    QTest::keyClick(table, Qt::Key_Return);
    QTRY_VERIFY(visible_properties(window));
    auto* edit = control<QTableView>(*visible_properties(window), "conditionTable");
    QCOMPARE(edit->currentIndex().data(Qt::UserRole).toString(), "condition_area");
    QVERIFY(edit->model()->setData(edit->model()->index(edit->currentIndex().row(), 4), "61", Qt::EditRole));
    visible_properties(window)->close();
    QCOMPARE(model->index(0, 5).data().toString(), "65");
    QVERIFY(control<QLabel>(window, "resultContext")->text().contains(QStringLiteral("此前配置")));
    run->trigger();
    QTRY_VERIFY_WITH_TIMEOUT(controller->can_start() && controller->runs().size() == 2, 10000);
    QTRY_COMPARE(model->index(0, 6).data().toString(), "NG");
    QCOMPARE(model->index(0, 5).data().toString(), "61");
    QTRY_VERIFY(caption(QStringLiteral("检测 NG")));
    const auto* ng = caption(QStringLiteral("检测 NG"));
    QCOMPARE(ng->brush().color(), QColor("#C03365"));
    QCOMPARE(ng->font().pixelSize(), 23);
    QCOMPARE(ng->pos(), QPointF(6.5, 8.5));
}

void NodeUiTests::image_output_keeps_exact_history_and_result_fields()
{
    const auto registry = take(app::make_production_tool_registry());
    Workflow flow{inspection_id,"成图流程",{source_key<SchemaId>("test.image.output"),1}};
    Solution solution{fixture_id<SolutionId>("6271"),"输出图像",infrastructure::solution_format_version,1,{flow}};
    EditorWindow window(std::move(solution),registry);
    window.resize(1150,720);
    window.show();
    QVERIFY(QTest::qWaitForWindowExposed(&window));
    auto& scene = dynamic_cast<ControlScene&>(*control<QGraphicsView>(window,"workflowCanvas")->scene());
    QVERIFY(scene.add_tool(source_key<ToolTypeId>("visionpro.image.source"),QPointF(0,0)));
    const auto source = scene.selected_nodes().front();
    QTemporaryDir pictures;
    QImage original(11,7,QImage::Format_RGB32);
    original.fill(QColor(221, 23, 13));
    const auto path = pictures.filePath("part.png");
    QVERIFY(original.save(path));
    control<ImageSourceStrip>(window,"imageSourceStrip")->add_files({path});
    QVERIFY(scene.add_tool(source_key<ToolTypeId>("visionpro.image.output"),QPointF(220,0)));
    const auto output = scene.selected_nodes().front();
    const auto image = source_key<OutputId>("image");
    QVERIFY(scene.edit_draft("订阅成图底图",[&](Solution& draft) -> Result<std::monostate> {
        auto& f = draft.workflows.front();
        f.entries = {source};
        f.control_links.push_back({take(IdFactory::generate<ControlLinkId>()),source,{},output});
        auto& node = *std::ranges::find(f.nodes,output,&Node::id);
        node.bindings.push_back({source_key<InputId>("image"),{OutputReference{f.id,source,image,{}}}});
        set_source_value(node,"text",take(ConfigValue::string("X")));
        set_source_value(node,"font_size",ConfigValue::integer(7));
        return std::monostate{};
    }));
    QVERIFY(scene.reveal_node(output));
    auto* start = control<QAction>(window,"runWorkflow");
    auto* history = window.findChild<ModuleHistoryPanel*>();
    auto* controller = window.findChild<RunController*>();
    auto* panel = control<ImagePanel>(window,"imagePanel");
    QTRY_VERIFY(start->isEnabled());
    start->trigger();
    QTRY_VERIFY_WITH_TIMEOUT(controller->can_start() && history->selected_invocation() && panel->frame(),10000);
    const auto first = *history->selected_run();
    const auto record = take(first.lookup(*history->selected_invocation()));
    QVERIFY(record && record->data().identity.invocation.node == output);
    const auto pixels = std::get<DataValue>(record->output(image)->content).as_image()->image;
    QVERIFY(pixels == *panel->frame());
    auto* tabs = control<QTabBar>(window,"workspaceOutputTabs");
    tabs->setCurrentIndex(2);
    auto* tree = control<QTreeWidget>(window,"moduleOutputTree");
    QTRY_VERIFY(tree->topLevelItemCount() == 1 && tree->topLevelItem(0)->text(0) == QStringLiteral("输出图像"));
    const auto output_row = [&](QString id) -> QTreeWidgetItem* {
        auto* root = tree->topLevelItem(0);
        if (!root) { return nullptr; }
        for (int i = 0; i < root->childCount(); ++i) {
            auto* row = root->child(i);
            if (row->data(0,Qt::UserRole) == id) { return row; }
        }
        return nullptr;
    };
    QVERIFY(output_row("image") && output_row("module_status") && output_row("original_path") && output_row("big_file_path"));
    QCOMPARE(output_row("image")->childCount(),4);
    QCOMPARE(output_row("image")->child(1)->text(2),QStringLiteral("11"));
    QCOMPARE(output_row("image")->child(3)->text(2),QStringLiteral("35127316（RGB24）"));
    QVERIFY(output_row("module_status")->text(2).startsWith("1"));
    const auto canvas_output = static_cast<const ControlGraphModel&>(scene.graphModel()).canvas_id(output);
    QTRY_VERIFY(scene.node_badge(canvas_output).completion == 1);
    QCOMPARE(scene.node_badge(canvas_output).judgement,Judgement::NotEvaluated);
    QVERIFY(window.findChild<QPushButton*>("mapResultVariable.rendered_path"));
    QVERIFY(output_row("original_big_file_path") && output_row("original_big_file_path")->text(0) == QStringLiteral("原图大文件路径"));
    QVERIFY(output_row("rendered_big_file_path") && output_row("rendered_big_file_path")->text(0) == QStringLiteral("渲染图大文件路径"));
    tabs->setCurrentIndex(1);
    auto* compare = control<QCheckBox>(window,"flowImageComparison");
    compare->click();
    auto* left = control<QComboBox>(window,"comparisonSource1");
    auto* right = control<QComboBox>(window,"comparisonSource2");
    const auto channel_index = [&](QComboBox* select,NodeId node) {
        const auto label = QString::fromStdString(find_node(window.draft().workflows.front(),node)->name) + " / ";
        return select->findText(label,Qt::MatchStartsWith);
    };
    QTRY_VERIFY(channel_index(left,source)>0 && channel_index(right,output)>0);
    left->setCurrentIndex(channel_index(left,source));
    right->setCurrentIndex(channel_index(right,output));
    auto* left_view = control<ImagePanel>(window,"comparisonImage1");
    auto* right_view = control<ImagePanel>(window,"comparisonImage2");
    QTRY_VERIFY(left_view->frame() && right_view->frame() && *right_view->frame() == pixels);
    const auto first_left = *left_view->frame();
    QVERIFY(take(to_display_image(first_left)).convertToFormat(QImage::Format_RGB32)
        != take(to_display_image(pixels)).convertToFormat(QImage::Format_RGB32));
    tabs->setCurrentIndex(0);
    QVERIFY(scene.edit_draft("关闭结果图输出",[&](Solution& draft) -> Result<std::monostate> {
        auto& nodes = draft.workflows.front().nodes;
        set_source_value(*std::ranges::find(nodes,output,&Node::id),"output_enabled",ConfigValue::boolean(false));
        return std::monostate{};
    }));
    QTRY_VERIFY(start->isEnabled());
    start->trigger();
    QTRY_VERIFY_WITH_TIMEOUT(controller->can_start() && controller->runs().size() == 2 && !panel->frame(),10000);
    tabs->setCurrentIndex(1);
    QTRY_VERIFY(left_view->frame() && !right_view->frame());
    QCOMPARE(left->currentIndex(),channel_index(left,source));
    QCOMPARE(right->currentIndex(),channel_index(right,output));
    history->browse_run(first);
    QTRY_VERIFY(left_view->frame() && *left_view->frame() == first_left && right_view->frame() && *right_view->frame() == pixels);
    QCOMPARE(controller->runs().size(),2U);
    compare->click();
    QVERIFY(control<QComboBox>(window,"flowImageChannel")->isVisible());
    tabs->setCurrentIndex(0);
    QTRY_VERIFY(panel->frame() && *panel->frame() == pixels);
    QCOMPARE(QDir(pictures.path()).entryList(QDir::Files).size(),1);
    const auto package_dir = pictures.filePath("packages");
    QTimer::singleShot(0, [&] {
        auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
        if (!dialog) { return; }
        dialog->findChild<QCheckBox*>("archiveEnabled")->setChecked(true);
        auto* base = dialog->findChild<QComboBox*>();
        base->setCurrentIndex(base->findData(static_cast<int>(PathBase::Absolute)));
        dialog->findChild<QLineEdit*>("archiveDirectory")->setText(package_dir);
        dialog->findChild<QLineEdit*>("archivePackageSize")->setText("2");
        dialog->findChild<QDialogButtonBox*>()->button(QDialogButtonBox::Ok)->click();
    });
    control<QAction>(window,"imageArchiveSettings")->trigger();
    QVERIFY(window.draft().image_archive && window.draft().image_archive->images_per_file == 2);
    QVERIFY(scene.edit_draft("启用原图归档",[&](Solution& draft) -> Result<std::monostate> {
        auto& nodes = draft.workflows.front().nodes;
        auto& target = *std::ranges::find(nodes,output,&Node::id);
        set_source_value(target,"save_enabled",ConfigValue::boolean(true));
        set_source_value(target,"save_original",ConfigValue::boolean(true));
        set_source_value(target,"original_prefix",take(ConfigValue::string("工件")));
        return std::monostate{};
    }));
    const auto packages = [&] { return QDir(package_dir).entryList({"*.dat"},QDir::Files); };
    for (int cycle=1; cycle<=3; ++cycle) {
        QTRY_VERIFY(start->isEnabled());
        start->trigger();
        QTRY_VERIFY_WITH_TIMEOUT(controller->can_start() && controller->runs().size() == static_cast<std::size_t>(cycle+2),10000);
        QCOMPARE(packages().size(),cycle/2);
    }
    auto* flush = control<QAction>(window,"flushImageArchive");
    QTRY_VERIFY(flush->isEnabled());
    flush->trigger();
    QTRY_COMPARE(packages().size(),2);
    QVERIFY(scene.edit_draft("输入无效文字颜色",[&](Solution& draft)->Result<std::monostate> {
        auto& nodes = draft.workflows.front().nodes;
        auto& target = *std::ranges::find(nodes,output,&Node::id);
        set_source_value(target,"output_enabled",ConfigValue::boolean(true));
        set_source_value(target,"save_enabled",ConfigValue::boolean(false));
        set_source_value(target,"text_color",take(ConfigValue::string("bad-color")));
        return std::monostate{};
    }));
    QTRY_VERIFY(start->isEnabled());
    start->trigger();
    QTRY_VERIFY_WITH_TIMEOUT(controller->can_start() && controller->runs().size()==6,10000);
    history->browse_run(controller->runs().back());
    QTRY_VERIFY(scene.node_badge(canvas_output).completion == 0);
    QCOMPARE(scene.node_badge(canvas_output).judgement,Judgement::NotEvaluated);
}

void NodeUiTests::binarization_shield_vertices_display_and_export_coordinates()
{
    QTemporaryDir scratch;
    QVERIFY(scratch.isValid());
    const fs::path package{scratch.path().toStdU16String()};
    const auto sample = fs::path(VISIONPRO_SAMPLES_DIRECTORY) / "image-binarization";
    for (const auto file : {"solution.json", "gray-levels.png"}) { QVERIFY(fs::copy_file(sample / file, package / file)); }
    const auto registry = take(app::make_production_tool_registry());
    const auto document = take(infrastructure::load_solution(package, registry));
    auto draft = document.solution();
    auto& flow = draft.workflows.front();
    const auto node = std::ranges::find_if(flow.nodes, [](const Node& n) { return is_image_threshold(&n); });
    QVERIFY(node != flow.nodes.end());
    auto roi = *source_value(*node, "roi")->as_region2d();
    roi.exclusions.push_back(RegionPrimitive{roi.coordinate_frame, roi.unit, PolygonRegion{{{1,1}, {6.5,2.25}, {1,5}}}});
    set_source_value(*node, "roi", take(ConfigValue::region2d(roi)));
    const auto vertex_x = source_key<OutputId>("vertex_x");
    const auto polygons = source_key<OutputId>("shield_polygons");
    const Selector path{ElementSelection{0}, FieldSelection{source_key<FieldId>("points")},
        ElementSelection{1}, FieldSelection{source_key<FieldId>("x")}};
    flow.interface.outputs.push_back({vertex_x, "X", DataType::real(), {roi.unit, roi.coordinate_frame}});
    flow.outputs.push_back({vertex_x, {flow.id, node->id, polygons, path}});
    take(infrastructure::save_solution(document, draft));
    EditorWindow window(draft, registry);
    window.show();
    window.open_document(package);
    QTRY_VERIFY_WITH_TIMEOUT(!window.file_busy(), 10000);
    auto& scene = dynamic_cast<ControlScene&>(*control<QGraphicsView>(window, "workflowCanvas")->scene());
    QVERIFY(scene.reveal_node(node->id));
    control<QAction>(window, "runWorkflow")->trigger();
    const auto* controller = window.findChild<RunController*>();
    QTRY_VERIFY_WITH_TIMEOUT(controller->can_start() && controller->runs().size() == 1, 10000);
    const auto exported = take(controller->runs().front().public_result());
    const auto entry = std::ranges::find(exported.outputs, vertex_x, &OutputSlot::id);
    QVERIFY(entry != exported.outputs.end());
    const auto* scalar = std::get_if<DataValue>(&entry->content);
    QVERIFY(scalar && scalar->as_float64());
    QCOMPARE(*scalar->as_float64(), 6.5);

    control<QTabBar>(window, "workspaceOutputTabs")->setCurrentIndex(2);
    auto* tree = control<QTreeWidget>(window, "moduleOutputTree");
    const auto rows = tree->findItems(QStringLiteral("屏蔽区多边形"), Qt::MatchExactly | Qt::MatchRecursive);
    QCOMPARE(rows.size(), 1);
    rows.front()->setExpanded(true);
    QCOMPARE(rows.front()->childCount(), 1);
    auto* polygon = rows.front()->child(0);
    polygon->setExpanded(true);
    const auto sets = tree->findItems(QStringLiteral("多边形点集"), Qt::MatchExactly | Qt::MatchRecursive);
    QCOMPARE(sets.size(), 1);
    sets.front()->setExpanded(true);
    QCOMPARE(sets.front()->childCount(), 3);
    auto* vertex = sets.front()->child(1);
    vertex->setExpanded(true);
    QCOMPARE(vertex->childCount(), 2);
    QCOMPARE(vertex->child(0)->text(0), QStringLiteral("多边形点X"));
    QCOMPARE(vertex->child(0)->text(2).toDouble(), 6.5);
    QCOMPARE(vertex->child(1)->text(0), QStringLiteral("多边形点Y"));
    QCOMPARE(vertex->child(1)->text(2).toDouble(), 2.25);
}

void NodeUiTests::image_source_workbench()
{
    const auto registry = take(app::make_production_tool_registry());
    Workflow flow{inspection_id, "取像流程", {source_key<SchemaId>("test.image.source"), 1}};
    Solution solution{fixture_id<SolutionId>("6171"), "图像源", infrastructure::solution_format_version, 1, {std::move(flow)}};
    EditorWindow window(std::move(solution), registry);
    window.resize(1280, 760);
    window.show();
    QVERIFY(QTest::qWaitForWindowExposed(&window));
    auto* canvas = control<QGraphicsView>(window, "workflowCanvas");
    auto& scene = dynamic_cast<ControlScene&>(*canvas->scene());
    QVERIFY(scene.add_tool(source_key<ToolTypeId>("visionpro.image.source"), QPointF(100, 90)));
    QCOMPARE(scene.selected_nodes().size(), 1U);
    const auto selected = scene.selected_nodes().front();
    const auto* node = find_node(window.draft().workflows.front(), selected);
    QVERIFY(is_image_source(node) && source_value(*node,"frame_origin"));
    QCOMPARE(QString::fromStdString(node->name), QStringLiteral("图像源"));
    auto* strip = control<ImageSourceStrip>(window, "imageSourceStrip");
    auto* thumbs = control<QListWidget>(*strip, "imageSourceThumbnails");
    auto* auto_next = control<QCheckBox>(*strip, "imageSourceAutoNext");
    QTRY_VERIFY(strip->isVisible());
    auto* add_images = control<QPushButton>(*strip, "addSourceImages");
    auto* add_folder = control<QPushButton>(*strip, "addSourceFolder");
    QVERIFY(add_images->isVisible() && add_folder->isVisible());
    QCOMPARE(add_images->geometry().center().y(), add_folder->geometry().center().y());
    QVERIFY(add_images->geometry().right() < add_folder->geometry().left());
    QTemporaryDir pictures;
    QVERIFY(pictures.isValid());
    QStringList paths;
    for (int i = 0; i < 2; ++i) {
        QImage picture(9+i, 6, QImage::Format_RGB888);
        picture.fill(i ? Qt::blue : Qt::red);
        const auto path = pictures.filePath(QStringLiteral("sample-%1.png").arg(i));
        QVERIFY(picture.save(path));
        paths << path;
    }
    strip->add_files(paths);
    QTRY_COMPARE(thumbs->count(), 2);
    QTRY_VERIFY(!thumbs->item(0)->icon().isNull());
    thumbs->item(0)->setCheckState(Qt::Unchecked);
    auto* range = control<QComboBox>(*strip, "imageSourceRange");
    range->setCurrentIndex(1);
    emit range->activated(1);
    QTest::mouseDClick(canvas->viewport(), Qt::LeftButton, {}, node_position(*canvas, selected));
    QTRY_VERIFY(visible_properties(window));
    auto* properties = visible_properties(window);
    QCOMPARE(properties->windowModality(), Qt::NonModal);
    auto* initial_sn = control<QWidget>(*properties, "source_sn_initial");
    QPushButton* subscribe_sn = nullptr;
    for (auto* button : properties->findChildren<QPushButton*>("editBinding")) {
        if (button->property("bindingTarget").toString() == "sn_subscription") { subscribe_sn = button; break; }
    }
    QVERIFY(subscribe_sn && subscribe_sn->isVisible() && initial_sn->isVisible());
    QCOMPARE(initial_sn->parentWidget(), subscribe_sn->parentWidget());
    QVERIFY(initial_sn->geometry().right() < subscribe_sn->geometry().left());
    QVERIFY(initial_sn->geometry().contains(QPoint(initial_sn->x(),subscribe_sn->geometry().center().y())));
    auto active_check = [&] {
        for (auto* box : properties->findChildren<QCheckBox*>("source_auto_next")) { if (box->isVisible()) { return box; } }
        return static_cast<QCheckBox*>(nullptr);
    };
    QTRY_VERIFY(active_check());
    QVERIFY(auto_next->isChecked() && active_check()->isChecked());
    active_check()->click();
    QTRY_VERIFY(!auto_next->isChecked());
    auto_next->click();
    QTRY_VERIFY(active_check() && active_check()->isChecked());
    const auto properties_image = qEnvironmentVariable("VISIONPRO_IMAGE_SOURCE_PARAMETERS_SCREENSHOT");
    if (!properties_image.isEmpty()) { QVERIFY(properties->grab().save(properties_image)); }
    QVERIFY(properties->close());
    QTRY_VERIFY(strip->isVisible() && !visible_properties(window));
    control<QAction>(window, "runWorkflow")->trigger();
    auto* history = window.findChild<ModuleHistoryPanel*>();
    QTRY_VERIFY_WITH_TIMEOUT(history->selected_invocation(),10000);
    const auto result = take(history->selected_run()->lookup(*history->selected_invocation()));
    QVERIFY(result);
    const auto* image = result->output(source_key<OutputId>("image"));
    QVERIFY(image && std::holds_alternative<DataValue>(image->content));
    QCOMPARE(std::get<DataValue>(image->content).as_image()->image.width(), 10);
    auto* table = control<QTreeWidget>(window, "moduleHistoryTable");
    QCOMPARE(table->headerItem()->text(0), QStringLiteral("执行序号"));
    QVERIFY(table->topLevelItem(0)->text(1).contains(u'.'));
    auto* tabs = control<QTabBar>(window, "workspaceOutputTabs");
    QCOMPARE(tabs->tabText(2), QStringLiteral("模块结果"));
    tabs->setCurrentIndex(2);
    auto* outputs = control<QTreeWidget>(window, "moduleOutputTree");
    QTRY_COMPARE(outputs->topLevelItemCount(), 1);
    auto* root = outputs->topLevelItem(0);
    QCOMPARE(root->text(0), QStringLiteral("图像源"));
    QCOMPARE(root->text(2), QStringLiteral("第 1 轮"));
    QCOMPARE(root->childCount(), 6);
    QCOMPARE(root->child(0)->text(0), QStringLiteral("耗时（ms）"));
    auto* image_row = root->child(1);
    QCOMPARE(image_row->data(0, Qt::UserRole).toString(), QStringLiteral("image"));
    QCOMPARE(image_row->childCount(), 4);
    QCOMPARE(image_row->child(3)->text(2), QStringLiteral("17301505（Mono8）"));
    QCOMPARE(root->child(5)->text(0), QStringLiteral("SN 码"));
    outputs->setCurrentItem(image_row);
    const auto expression = QStringLiteral("run.lookup_output(call, \"%1\", \"image\")").arg(QString::fromStdString(selected.to_string()));
    QTRY_COMPARE(control<QLabel>(window,"sourceOutputReference")->text(), expression);
    control<QPushButton>(window, "copySourceReference")->click();
    QCOMPARE(QApplication::clipboard()->text(), expression);
    image_row->setExpanded(true);
    const auto shot = qEnvironmentVariable("VISIONPRO_IMAGE_SOURCE_WORKBENCH_SCREENSHOT");
    if (!shot.isEmpty()) { QVERIFY(window.grab().save(shot)); }
    outputs->setCurrentItem(image_row->child(0));
    QTest::keyClick(outputs, Qt::Key_Return);
    QTRY_COMPARE(tabs->currentIndex(), 0);
    QTest::mouseDClick(canvas->viewport(), Qt::LeftButton, {}, node_position(*canvas, selected));
    QTRY_VERIFY(visible_properties(window));
    auto active_combo = [&] {
        for (auto* box : properties->findChildren<QComboBox*>("source_source_type")) { if (box->isVisible()) { return box; } }
        return static_cast<QComboBox*>(nullptr);
    };
    QTRY_VERIFY(active_combo());
    auto* choose = active_combo();
    const int sdk = choose->findData("SDK");
    QVERIFY(sdk >= 0);
    choose->setCurrentIndex(sdk);
    emit choose->activated(sdk);
    QTRY_VERIFY(!strip->isVisible());
    QVERIFY(source_enum(*find_node(window.draft().workflows.front(),selected),"source_type","Local") == "SDK");
    auto* input_tabs = control<QTabBar>(*properties, "moduleConfigTabs");
    QTRY_VERIFY(input_tabs->isVisible() && input_tabs->tabText(1) == QStringLiteral("SDK 接入"));
    QVERIFY(control<QWidget>(*properties, "source_sn_initial")->isVisible());
    auto* flow_input = control<QPushButton>(*properties, "createSourceFlowInput");
    QVERIFY(!flow_input->isVisible());
    input_tabs->setCurrentIndex(1);
    QPushButton* expose = nullptr;
    QTRY_VERIFY((expose = properties->findChild<QPushButton*>("createSourceFlowInput")) && expose->isVisible());
    expose->click();
    QCOMPARE(window.draft().workflows.front().interface.inputs.size(), 1U);
    auto* controller = window.findChild<RunController*>();
    for (const auto* command : {"debugSelectedNode","runWorkflow"}) {
        auto* run_action = control<QAction>(window, command);
        QTRY_VERIFY_WITH_TIMEOUT(controller->can_submit(window.draft().workflows.front()) && run_action->isEnabled(), 10000);
        const auto before = controller->runs().size();
        const bool debug = std::string_view(command) == "debugSelectedNode";
        bool supplied = false;
        QTimer input_timer;
        connect(&input_timer, &QTimer::timeout, &window, [&] {
            auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
            if (!dialog) { return; }
            input_timer.stop();
            if (debug) {
                auto* kind = dialog->findChild<QComboBox*>("sdkDebugImageSource");
                if (!kind || kind->findData(true) < 0) { dialog->reject(); return; }
                kind->setCurrentIndex(kind->findData(true));
            } else {
                auto* file = dialog->findChild<QLineEdit*>("runInputFile.image");
                if (!file || dialog->findChild<QComboBox*>("sdkDebugImageSource")) { dialog->reject(); return; }
                file->setText(paths.front());
            }
            supplied = true;
            dialog->findChild<QDialogButtonBox*>()->button(QDialogButtonBox::Ok)->click();
        });
        input_timer.start(5);
        run_action->trigger();
        QVERIFY2(supplied, command);
        QTRY_VERIFY_WITH_TIMEOUT(controller->can_start() && controller->runs().size() == before + 1,10000);
        const auto& run = controller->runs().back();
        const auto progress = take(run.inspect());
        QVERIFY(progress.status == ExecutionStatus::Succeeded);
        const auto record = take(run.lookup(*progress.nodes.front().invocation));
        QVERIFY(record);
        const auto* frame = record->output(source_key<OutputId>("image"));
        QVERIFY(frame);
        const auto& pixels = std::get<DataValue>(frame->content).as_image()->image;
        QCOMPARE(pixels.width(),debug ? 2U : 9U);
        QCOMPARE(pixels.height(),debug ? 2U : 6U);
        if (debug) { QCOMPARE(pixels.format().order, ChannelOrder::Mono); }
        QCOMPARE(std::holds_alternative<NodeTarget>(run.request().target()),debug);
    }
    tabs->setCurrentIndex(2);
    QTRY_COMPARE(outputs->topLevelItemCount(), 1);
    QTRY_COMPARE(outputs->topLevelItem(0)->childCount(), 4);
    QCOMPARE(outputs->topLevelItem(0)->child(3)->text(0), QStringLiteral("SN 码"));
    QVERIFY(outputs->findItems(QStringLiteral("帧号"), Qt::MatchExactly | Qt::MatchRecursive).empty());
}

void NodeUiTests::edits_image_result_variables()
{
    const auto registry = take(app::make_production_tool_registry());
    const auto alternate = fixture_id<VariableId>("6174");
    Workflow flow{inspection_id, "取像流程", {source_key<SchemaId>("test.result.variables"), 1}};
    Solution solution{fixture_id<SolutionId>("6173"), "变量测试", infrastructure::solution_format_version, 1, {flow}};
    solution.variables.push_back({alternate, "备用编号", DataType::integer(), ConfigValue::integer(-10)});
    EditorWindow window(std::move(solution), registry);
    window.show();
    QVERIFY(QTest::qWaitForWindowExposed(&window));
    auto& scene = dynamic_cast<ControlScene&>(*control<QGraphicsView>(window, "workflowCanvas")->scene());
    QVERIFY(scene.add_tool(source_key<ToolTypeId>("visionpro.image.source"), {120, 80}));
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const auto path = directory.filePath("part.png");
    QImage picture(9, 6, QImage::Format_RGB888);
    picture.fill(Qt::blue);
    QVERIFY(picture.save(path));
    control<ImageSourceStrip>(window, "imageSourceStrip")->add_files({path});
    control<QTabBar>(window, "workspaceOutputTabs")->setCurrentIndex(2);
    QTRY_VERIFY(mapping_button(window, "image_width"));
    QVERIFY(edit_mapping(window, "image_width", VariableScope::Global, {}, {}, [](const auto& scopes, const auto&) {
        auto* dialog = scopes.window();
        return control<QLabel>(*dialog, "resultVariableField")->text() == QStringLiteral("图像 · 宽度 · Int64")
            && control<QLineEdit>(*dialog, "resultVariableName")->text() == QStringLiteral("图像 · 宽度");
    }));
    QVERIFY(edit_mapping(window, "sn", VariableScope::Global, "new", "采集编号"));
    QVERIFY(edit_mapping(window, "file_name", VariableScope::Local, "new", "本轮文件名"));
    QVERIFY(edit_mapping(window, "image", VariableScope::Local, "new", "本轮原图"));
    const auto& draft = window.draft();
    QCOMPARE(draft.workflows.front().nodes.size(), 1U);
    QVERIFY(draft.workflows.front().control_links.empty());
    QCOMPARE(draft.workflows.front().nodes.front().result_variables.size(), 3U);
    QCOMPARE(draft.variables.size(), 2U);
    QCOMPARE(draft.workflows.front().local_variables.size(), 2U);
    const auto sn = draft.variables.back().id;
    const auto file = draft.workflows.front().local_variables.front().id;
    const auto image = draft.workflows.front().local_variables.back().id;
    QVERIFY(draft.workflows.front().local_variables.back().type == DataType::optional(DataType::image()));
    QTRY_VERIFY(mapping_button(window, "sn")->text().contains(QStringLiteral("采集编号")));
    auto* controller = window.findChild<RunController*>();
    auto* run = control<QAction>(window, "runWorkflow");
    QTRY_VERIFY(run->isEnabled());
    run->trigger();
    QTRY_VERIFY_WITH_TIMEOUT(controller->can_start() && controller->runs().size() == 1, 10000);
    const auto first_run = controller->runs().back();
    const auto first = take(first_run.inspect());
    QCOMPARE(first.status, ExecutionStatus::Succeeded);
    const auto global = take(controller->shared_preview());
    QVERIFY(global);
    const auto sampled = take(global->data->read(sn));
    QCOMPARE(sampled.revision, 1U);
    QVERIFY(sampled.current_value.as_int64() && *sampled.current_value.as_int64() == 1);
    const auto filename = std::ranges::find(first.local_variables, file, &GlobalVariableEntry::variable);
    QVERIFY(filename != first.local_variables.end() && filename->current_value.as_string());
    QCOMPARE(*filename->current_value.as_string(), std::string("part.png"));
    const auto frame = std::ranges::find(first.local_variables, image, &GlobalVariableEntry::variable);
    QVERIFY(frame != first.local_variables.end() && frame->current_value.optional_value());
    const auto* pixels = frame->current_value.optional_value()->as_image();
    QVERIFY(pixels && pixels->image.width() == 9 && pixels->image.height() == 6);
    const auto screenshot = qEnvironmentVariable("VISIONPRO_RESULT_VARIABLES_SCREENSHOT");
    if (!screenshot.isEmpty()) { QVERIFY(window.grab().save(screenshot)); }
    const auto alt = QString::fromStdString(alternate.to_string());
    const auto original = QString::fromStdString(sn.to_string());
    QVERIFY(edit_mapping(window, "sn", VariableScope::Global, alt, {},
        [&](const auto&, const auto& targets) { return targets.currentData().toString() == original; }));
    QVERIFY(edit_mapping(window, "file_name", VariableScope::Local, {}));
    QTRY_VERIFY(mapping_button(window, "sn")->text().contains(QStringLiteral("备用编号")));
    auto* removed = mapping_button(window, "file_name");
    QVERIFY(removed->text().isEmpty() && !removed->icon().isNull());
    QVERIFY(removed->accessibleName().contains(QStringLiteral("绑定全局或局部变量")));
    QTRY_VERIFY(run->isEnabled());
    run->trigger();
    QTRY_VERIFY_WITH_TIMEOUT(controller->can_start() && controller->runs().size() >= 1 &&
        controller->runs().back().identity() != first_run.identity(), 10000);
    const auto after = take(controller->runs().back().inspect());
    QCOMPARE(after.status, ExecutionStatus::Succeeded);
    const auto updated = take(controller->shared_preview());
    QVERIFY(updated);
    const auto second = take(updated->data->read(alternate));
    QVERIFY(second.current_value.as_int64() && *second.current_value.as_int64() >= 1 && second.revision == 1);
    const auto unbound = std::ranges::find(after.local_variables, file, &GlobalVariableEntry::variable);
    QVERIFY(unbound != after.local_variables.end() && unbound->revision == 0);
    QCOMPARE(*unbound->current_value.as_string(), std::string{});
}

void NodeUiTests::restricts_image_result_variables_to_direct_group()
{
    const auto registry = take(app::make_production_tool_registry());
    const auto flow_variable = fixture_id<VariableId>("6176"), outer_variable = fixture_id<VariableId>("6177");
    Workflow flow{inspection_id, "取像流程", {source_key<SchemaId>("test.group.variables"), 1}};
    flow.local_variables.push_back({flow_variable, "流程编号", DataType::integer(), ConfigValue::integer(-1)});
    EditorWindow window({fixture_id<SolutionId>("6175"), "嵌套组", infrastructure::solution_format_version, 1, {flow}}, registry);
    window.show();
    QVERIFY(QTest::qWaitForWindowExposed(&window));
    auto& scene = dynamic_cast<ControlScene&>(*control<QGraphicsView>(window, "workflowCanvas")->scene());
    const auto& model = static_cast<const ControlGraphModel&>(scene.graphModel());
    QVERIFY(scene.add_group("外组", {120, 80}));
    const auto outer = scene.selected_nodes().front();
    QVERIFY(scene.edit_draft("设置外组变量", [&](Solution& draft) -> Result<std::monostate> {
        auto& config = std::get<GroupConfiguration>(draft.workflows.front().nodes.front().configuration);
        config.local_variables.push_back({outer_variable, "外组编号", DataType::integer(), ConfigValue::integer(-2)});
        return std::monostate{};
    }));
    QVERIFY(scene.open_group(model.canvas_id(outer)));
    QVERIFY(scene.add_group("内组", {120, 80}));
    const auto inner = scene.selected_nodes().front();
    QVERIFY(scene.open_group(model.canvas_id(inner)));
    QVERIFY(scene.add_tool(source_key<ToolTypeId>("visionpro.image.source"), {120, 80}));
    control<QTabBar>(window, "workspaceOutputTabs")->setCurrentIndex(2);
    QTRY_VERIFY(mapping_button(window, "sn"));
    QVERIFY(edit_mapping(window, "sn", VariableScope::Local, "new", "内组编号", [&](const auto& scopes, const auto& targets) {
        return scopes.currentText().contains(QStringLiteral("内组"))
            && targets.findData(QString::fromStdString(flow_variable.to_string())) < 0
            && targets.findData(QString::fromStdString(outer_variable.to_string())) < 0;
    }));
    const auto& updated_flow = window.draft().workflows.front();
    const auto& own = std::get<GroupConfiguration>(find_node(updated_flow, inner)->configuration).local_variables;
    QCOMPARE(own.size(), 1U);
    QCOMPARE(own.front().name, std::string("内组编号"));
    QCOMPARE(updated_flow.local_variables.size(), 1U);
    QCOMPARE(std::get<GroupConfiguration>(find_node(updated_flow, outer)->configuration).local_variables.size(), 1U);
    const auto local_id = own.front().id;
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    QImage picture(5, 3, QImage::Format_Grayscale8);
    picture.fill(64);
    const auto path = directory.filePath("group-input.png");
    QVERIFY(picture.save(path));
    control<ImageSourceStrip>(window, "imageSourceStrip")->add_files({path});
    auto* controller = window.findChild<RunController*>();
    auto* run = control<QAction>(window, "runWorkflow");
    QTRY_VERIFY(run->isEnabled());
    run->trigger();
    QTRY_VERIFY_WITH_TIMEOUT(controller->can_start() && controller->runs().size() == 1, 10000);
    const auto result = take(controller->runs().front().inspect());
    QCOMPARE(result.status, ExecutionStatus::Succeeded);
    QCOMPARE(result.local_variables.size(), 1U);
    QCOMPARE(result.local_variables.front().revision, 0U);
    const auto outer_values = std::ranges::find(result.group_local_variables, outer, &GroupLocalVariables::group);
    const auto inner_values = std::ranges::find(result.group_local_variables, inner, &GroupLocalVariables::group);
    QVERIFY(outer_values != result.group_local_variables.end() && inner_values != result.group_local_variables.end());
    QCOMPARE(outer_values->variables.front().revision, 0U);
    QCOMPARE(inner_values->variables.size(), 1U);
    const auto& written = inner_values->variables.front();
    QVERIFY(written.variable == local_id && written.revision == 1 && written.current_value.as_int64());
    QCOMPARE(*written.current_value.as_int64(), 1);
}

} // namespace visionpro::ui
