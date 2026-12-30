#include "node_ui_tests.hpp"
#include "context_menu_capture.hpp"
#include "control_scene.hpp"
#include "editor_window.hpp"
#include "empty_solution.hpp"
#include "image_panel.hpp"
#include "image_source_fields.hpp"
#include "image_source_strip.hpp"
#include "module_history_panel.hpp"
#include "module_display.hpp"
#include "run_controller.hpp"
#include "run_image.hpp"
#include "run_panel.hpp"
#include "production_tool_catalog.hpp"
#include "workspace_appearance.hpp"
#include "workspace_toolbox.hpp"
#include "vision/threshold.hpp"

#include <simulation.hpp>
#include <visionpro/core/id_factory.hpp>
#include <visionpro/core/shared_data.hpp>
#include <visionpro/core/schema_id_factory.hpp>
#include <visionpro/infrastructure/camera.hpp>
#include <QtNodes/internal/AbstractNodePainter.hpp>
#include <QtNodes/internal/NodeGraphicsObject.hpp>

#include <QAction>
#include <QAbstractButton>
#include <QApplication>
#include <QFontDatabase>
#include "workspace_style.hpp"
#include <QCheckBox>
#include <QClipboard>
#include <QComboBox>
#include <QContextMenuEvent>
#include <QDesktopServices>
#include <QDialog>
#include <QDialogButtonBox>
#include <QPushButton>
#include <QRadioButton>
#include <QDockWidget>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QDir>
#include <QGraphicsSimpleTextItem>
#include <QGroupBox>
#include <QInputDialog>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMainWindow>
#include <QMenu>
#include <QPainter>
#include <QPlainTextEdit>
#include <QScrollArea>
#include <QScrollBar>
#include <QScopeGuard>
#include <QScreen>
#include <QSettings>
#include <QSignalSpy>
#include <QStatusBar>
#include <QSplitter>
#include <QTabBar>
#include <QTableView>
#include <QTableWidget>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>
#include <QToolBar>
#include <QToolButton>
#include <QTreeWidget>
#include <QUndoStack>
#include <QUrl>

#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <iterator>
#include <ranges>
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

void capture_toolbox(EditorWindow& window, const QString& category, const QString& path)
{
    auto* rail = control<QWidget>(window, "toolCategoryRail");
    for (auto* button : rail->findChildren<QToolButton*>()) {
        if (button->text() != category) { continue; }
        button->click();
        QTRY_VERIFY(control<QWidget>(window, "toolDrawer")->isVisible());
        QCoreApplication::processEvents();
        QVERIFY(window.grab().save(path));
        button->click();
        return;
    }
    QFAIL("Toolbox category not found");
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
    for (auto* dialog : window.findChildren<QDialog*>(QStringLiteral("propertiesDialog"))) {
        if (dialog->isVisible()) { return dialog; }
    }
    return nullptr;
}

QMenu* open_result_menu(QWidget* surface, QPoint point)
{
    QTest::mouseClick(surface, Qt::RightButton, {}, point);
    if (!QApplication::activePopupWidget()) {
        QContextMenuEvent context(QContextMenuEvent::Mouse, point, surface->mapToGlobal(point));
        QApplication::sendEvent(surface, &context);
    }
    return qobject_cast<QMenu*>(QApplication::activePopupWidget());
}

void show_module_results(EditorWindow& window)
{
    auto* tabs = control<QTabBar>(window, "workspaceOutputTabs");
    QCOMPARE(tabs->count(), 2);
    QCOMPARE(tabs->tabText(1), QStringLiteral("模块结果"));
    tabs->setCurrentIndex(1);
    auto* tree = control<QTreeWidget>(window, "moduleOutputTree");
    QCOMPARE(tree->columnCount(), 3);
    QCOMPARE(tree->headerItem()->text(0), QStringLiteral("结果名称"));
    QCOMPARE(tree->headerItem()->text(1), QStringLiteral("当前值"));
    QCOMPARE(tree->headerItem()->text(2), QStringLiteral("变量管理"));
}

QPushButton* mapping_button(EditorWindow& window, const QString& field)
{
    auto* tree = control<QTreeWidget>(window, "moduleOutputTree");
    for (QTreeWidgetItemIterator it(tree); *it; ++it) {
        if ((*it)->data(0, Qt::UserRole).toString() == field) {
            return qobject_cast<QPushButton*>(tree->itemWidget(*it, 2));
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
    if (const auto font = qEnvironmentVariable("VISIONPRO_CAPTURE_FONT"); !font.isEmpty()) {
        QVERIFY(QFontDatabase::addApplicationFont(font) >= 0);
        qApp->setFont(workspace_font());
    }
    QVERIFY(settings_directory_.isValid());
    const auto directory = qEnvironmentVariable("VISIONPRO_TEST_REOPEN_SETTINGS", settings_directory_.path());
    QSettings::setDefaultFormat(QSettings::IniFormat);
    QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, settings_directory_.path());
    QSettings::setPath(QSettings::IniFormat, QSettings::SystemScope, settings_directory_.path());
    // Simulate an upgrade with a dark override left behind by an older release.
    QSettings legacy(QSettings::IniFormat, QSettings::UserScope, "VisionPro", "VisionPro");
    legacy.setValue("appearance/mode", "dark");
    legacy.sync();
    initialize_workspace_appearance();
    QCOMPARE(QApplication::palette().window().color(), configuration_colors().window);
    QCOMPARE(legacy.value("appearance/mode").toString(), QStringLiteral("dark"));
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
    QVERIFY(!window.findChild<QAction*>("appearanceSystem"));
    QVERIFY(!window.findChild<QAction*>("appearanceDark"));
    QVERIFY(!window.findChild<QAction*>("appearanceLight"));
    QCOMPARE(window.palette().window().color(), workspace_colors().window);
    auto* log = control<QPlainTextEdit>(window, "workspaceEventHistory");
    QCOMPARE(log->palette().base().color(), workspace_colors().surface);
    QCOMPARE(log->palette().text().color(), workspace_colors().text);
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
    QCOMPARE(diagnostics->widget()->palette().base().color(), workspace_colors().surface);
    QCOMPARE(diagnostics->widget()->palette().text().color(), workspace_colors().text);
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

void NodeUiTests::workspace_management_commands()
{
    const auto registry = take(app::make_production_tool_registry());
    const auto sample = take(infrastructure::load_solution(fs::path(VISIONPRO_SAMPLES_DIRECTORY) / "s6-communication", registry));
    EditorWindow window(sample.solution(), registry);
    window.resize(1280, 720);
    window.show();
    QVERIFY(QTest::qWaitForWindowExposed(&window));
    auto* toolbar = control<QToolBar>(window, "workspaceToolbar");
    auto* toggle = control<QToolButton>(window, "toggleWorkspaceToolbar");
    auto* lock = control<QAction>(window, "lockWorkflowLayout");
    auto* canvas = control<QGraphicsView>(window, "workflowCanvas");
    auto* scene = dynamic_cast<ControlScene*>(canvas->scene());
    auto* tabs = control<QTabBar>(window, "workflowSelector");
    auto* local = control<QToolBar>(window, "workflowRunBar");
    QVERIFY(scene && tabs->count() >= 2);
    QVERIFY(!toolbar->actions().front()->icon().pixmap(31).isNull());
    QCOMPARE(toolbar->actions().front()->objectName(), QStringLiteral("saveSolution"));
    QCOMPARE(tabs->tabButton(tabs->currentIndex(), QTabBar::RightSide), local);
    QVERIFY(toolbar->widgetForAction(lock) && !scene->layout_locked());
    QTest::mouseClick(toolbar->widgetForAction(lock), Qt::LeftButton);
    QVERIFY(scene->layout_locked() && !control<QAction>(window, "arrangeScope")->isEnabled());
    const int initial = tabs->currentIndex();
    tabs->setCurrentIndex(initial == 0 ? 1 : 0);
    QTRY_COMPARE(tabs->tabButton(tabs->currentIndex(), QTabBar::RightSide), local);
    QVERIFY(scene->layout_locked() && local->isVisible());
    tabs->setCurrentIndex(initial);
    lock->trigger();
    QVERIFY(!scene->layout_locked() && control<QAction>(window, "arrangeScope")->isEnabled());
    QVERIFY(!window.isWindowModified());
    toggle->click();
    QVERIFY(toolbar->isHidden());
    toggle->click();
    QVERIFY(toolbar->isVisible());

    auto* name = control<QToolButton>(window, "solutionName");
    QTimer::singleShot(0, &window, [&] {
        auto* input = window.findChild<QInputDialog*>();
        if (input) {
            input->setTextValue(QStringLiteral("通信联调"));
            input->accept();
        }
    });
    name->click();
    QCOMPARE(window.draft().name, std::string("通信联调"));
    QVERIFY(name->text().contains(QStringLiteral("通信联调")) && window.isWindowModified());
    auto* full = control<QToolButton>(window, "toggleWorkspaceFullScreen");
    auto* close = control<QToolButton>(window, "closeWorkspace");
    QVERIFY(close->isHidden());
    QTRY_VERIFY(full->visibleRegion().contains(full->rect().center()));
    full->click();
    QTRY_VERIFY(window.isFullScreen() && close->isVisible());
    QTRY_VERIFY(close->visibleRegion().contains(close->rect().center()));
    full->click();
    QTRY_VERIFY(!window.isFullScreen() && close->isHidden());
    const auto screenshots = qEnvironmentVariable("VISIONPRO_COMM_SCREENSHOTS");
    if (!screenshots.isEmpty()) {
        QDir folder(screenshots);
        QVERIFY(folder.mkpath(".") && window.grab().save(folder.filePath("workbench.png")));
        capture_toolbox(window, QStringLiteral("通信"), folder.filePath("communication-tools.png"));
    }

    auto* triggers = toolbar->widgetForAction(control<QAction>(window, "globalTriggerManagement"));
    QVERIFY(triggers && triggers->isVisible() && triggers->isEnabled());
    bool saw_event = false;
    QTimer::singleShot(0, &window, [&] {
        auto* dialog = window.findChild<QDialog*>("globalTriggerDialog");
        if (!dialog) { return; }
        const auto close = qScopeGuard([dialog] { dialog->reject(); });
        auto* table = control<QTableWidget>(*dialog, "globalTriggerList");
        QVERIFY(table->currentRow() >= 0);
        QVERIFY(control<QPushButton>(*dialog, "editGlobalTrigger")->isEnabled());
        QVERIFY(!control<QPushButton>(*dialog, "removeStringTrigger")->isEnabled());
        auto* trigger_tabs = control<QTabBar>(*dialog, "globalTriggerTabs");
        QCOMPARE(trigger_tabs->currentIndex(), 0);
        const int selected_rule = table->currentRow();
        trigger_tabs->setCurrentIndex(1);
        QVERIFY(table->isRowHidden(selected_rule));
        QVERIFY(table->currentRow() < 0 || !table->isRowHidden(table->currentRow()));
        QVERIFY(control<QPushButton>(*dialog, "addStringTrigger")->isVisible());
        trigger_tabs->setCurrentIndex(0);
        QCOMPARE(table->currentRow(), selected_rule);
        QVERIFY(!table->isRowHidden(selected_rule));
        QVERIFY(control<QPushButton>(*dialog, "addStringTrigger")->isHidden());
        if (!screenshots.isEmpty()) QVERIFY(dialog->grab().save(QDir(screenshots).filePath("triggers.png")));
        saw_event = true;
    });
    QTest::mouseClick(triggers, Qt::LeftButton);
    QVERIFY(saw_event);
    QVERIFY(!window.findChild<QDialog*>("communicationManagementDialog"));
    QVERIFY(!control<RunController>(window, "runController")->communication_events_running());
    control<QAction>(window, "undoDraft")->trigger();
    QCOMPARE(window.draft().name, sample.solution().name);
    QVERIFY(!window.isWindowModified());
    auto* status = control<QToolButton>(window, "workspaceCommunicationStatus");
    QVERIFY(status->isVisible());
    status->click();
    auto* manager = control<QDialog>(window, "communicationManagementDialog");
    QVERIFY(manager->isVisible());
    manager->close();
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

void NodeUiTests::toolbox_uses_declared_visual_ports()
{
    auto registrations = tools::simulation_registrations();
    auto visual = tools::vision::threshold_descriptor();
    visual.id = source_key<ToolTypeId>("test.processor");
    visual.display_name = "临时处理";
    registrations.push_back(tools::vision::threshold_registration(std::move(visual)));
    const auto registry = take(ToolRegistry::create(registrations));
    WorkspaceToolbox toolbox(registry);
    toolbox.resize(410, 520);
    toolbox.show();
    QVERIFY(QTest::qWaitForWindowExposed(&toolbox));
    QToolButton* processing{};
    QToolButton* logic{};
    QToolButton* processor{};
    QToolButton* addition{};
    for (auto* button : toolbox.findChildren<QToolButton*>()) {
        if (button->text() == QStringLiteral("图像处理")) { processing = button; }
        if (button->text() == QStringLiteral("逻辑工具")) { logic = button; }
        if (button->property("toolType").toString() == "test.processor") { processor = button; }
        if (button->property("toolType").toString() == "visionpro.sim.add") { addition = button; }
    }
    QVERIFY(processing && logic && processor && addition);
    processing->click();
    QTRY_VERIFY(processor->isVisible() && !addition->isVisible());
    QCOMPARE(processor->text(), QStringLiteral("临时处理"));
    processor->click();
    QCOMPARE(toolbox.selected_type(), QStringLiteral("test.processor"));
    logic->click();
    QTRY_VERIFY(!processor->isVisible() && addition->isVisible());
    for (const auto& palette : {configuration_palette(), workbench_palette()}) {
        toolbox.setPalette(palette);
        QVERIFY(!processor->icon().isNull() && !addition->icon().isNull());
        QVERIFY(processor->icon().pixmap(32).toImage() != addition->icon().pixmap(32).toImage());
    }
}

void NodeUiTests::geometry_value_summaries()
{
    const auto frame = source_key<CoordinateSystemId>("test.frame");
    constexpr auto unit = MeasurementUnit::Pixel;
    const Point2D center{frame, unit, 12.5, 8};
    const auto point = take(DataValue::point2d(center));
    QCOMPARE(shared_value_text(point), QStringLiteral("Point (12.5, 8) · test.frame (px)"));
    const auto line = take(DataValue::line2d({center, {frame, unit, 42, 18.5}}));
    QCOMPARE(shared_value_text(line), QStringLiteral("Line (12.5, 8) → (42, 18.5) · test.frame (px)"));
    const auto circle = take(DataValue::circle2d({center, 4.25}));
    QCOMPARE(shared_value_text(DataValue::some(circle)), QStringLiteral("Circle 圆心 (12.5, 8) · 半径 4.25 · test.frame (px)"));
    const auto pose = take(ConfigValue::pose2d({center, -0.75}));
    QVERIFY(shared_value_text(pose).contains(QStringLiteral("(12.5, 8) · -0.75 rad")));

    const RegionDefinition region{fixture_id<RegionId>("6811"), frame, unit,
        RegionPrimitive{frame, unit, AxisAlignedRect{3, 5, 40, 20}},
        {RegionPrimitive{frame, unit, CircleRegion{12.5, 8, 2}}}};
    const auto roi = shared_value_text(take(DataValue::region2d(region)));
    QVERIFY(roi.contains(QStringLiteral("ROI 矩形 (3, 5) · 40 × 20 · test.frame (px) · 屏蔽区 1")));
    QVERIFY(roi.contains(QString::fromStdString(region.id.to_string())));

    std::array<std::byte, 64 * 32> samples{};
    const auto pixels = take(ImageHandle::copy({64, 32, 64, {PixelDepth::UInt8, ChannelOrder::Mono}}, samples, frame));
    const auto mask = take(DataValue::raster_mask({pixels, {frame, 64, 32}, {MaskValueMode::AtLeastThreshold, 127}}));
    QCOMPARE(shared_value_text(mask), QStringLiteral("Raster mask 64 × 32 · test.frame (px) · 有效值 ≥ 127"));
    const auto circles = take(DataValue::list(DataType::circle2d(), std::vector<DataValue>(100, circle)));
    const auto preview = shared_value_text(circles);
    QVERIFY(preview.contains(QStringLiteral("100 items")) && preview.contains(QStringLiteral("…")));
    QCOMPARE(preview.count(QStringLiteral("半径 4.25")), 8);
}

void NodeUiTests::overview_blank_menu()
try
{
    const auto native = QApplication::testAttribute(Qt::AA_DontUseNativeDialogs);
    QApplication::setAttribute(Qt::AA_DontUseNativeDialogs);
    const auto restore = qScopeGuard([native] { QApplication::setAttribute(Qt::AA_DontUseNativeDialogs, native); });
    auto draft = take(make_empty_solution("总览菜单"));
    const auto schema = take(DataType::record(source_key<SchemaId>("test.overview"), 1,
        {{source_key<FieldId>("count"), DataType::integer()}}));
    draft.queues.push_back({fixture_id<QueueId>("7822"), "检测值", schema, 2, QueueOverflowPolicy::DropOldest,
        {EmptyQueuePolicy::Fail, 1, QueueConsumerPolicy::SingleConsumer, QueueBatchPolicy::UpToLimit}});
    draft.resources.push_back({fixture_id<ResourceId>("7823"), "模拟相机", ResourceKind::Device,
        DeviceResource{source_key<SchemaId>("visionpro.camera.simulated"), take(infrastructure::camera_device_config("SIM-001"))}});
    const auto connections = infrastructure::simulated_camera()->connection_counts();
    EditorWindow window(draft, take(app::make_production_tool_registry()));
    window.resize(1400, 840);
    window.show();
    QVERIFY(QTest::qWaitForWindowExposed(&window));
    auto* overview = control<QAction>(window, "showSolutionOverview");
    overview->trigger();
    auto* cards = control<QWidget>(window, "workflowCards");
    auto* viewport = cards->parentWidget();
    auto& scene = dynamic_cast<ControlScene&>(*control<QGraphicsView>(window, "workflowCanvas")->scene());
    QTRY_VERIFY(cards->isVisible() && cards->width() > 100);
    QApplication::processEvents();

    const auto right_click = [](QWidget* target, QPoint point) {
        QTest::mouseClick(target, Qt::RightButton, {}, point);
        auto* popup = QApplication::activePopupWidget();
        QContextMenuEvent context(QContextMenuEvent::Mouse, point, target->mapToGlobal(point));
        QApplication::sendEvent(target, &context);
        if (QApplication::activePopupWidget() != popup) { throw std::runtime_error("Duplicate context menu"); }
        return qobject_cast<QMenu*>(popup);
    };
    const auto open = [&](QWidget* target) {
        // Section headings span both columns, including when there are no workflows.
        QPoint point(2 * viewport->width() / 3, 54);
        while (point.y() < viewport->height() && viewport->childAt(point) != cards) { point.ry() += 8; }
        auto* menu = right_click(target, target->mapFrom(viewport, point));
        if (!menu || menu->objectName() != "overviewContextMenu") { throw std::runtime_error("Missing overview menu"); }
        return menu;
    };
    const auto tools = [](QMenu* menu) {
        auto* entry = menu->actions().last();
        const QPointer<QMenu> submenu = entry->menu();
        if (!entry->isEnabled() || !submenu) { throw std::runtime_error("Overview tools unavailable"); }
        // The offscreen plugin can discard a first hover at the popup's initial cursor position.
        menu->setActiveAction(entry);
        if (submenu && !submenu->isVisible()) { QTest::keyClick(menu, Qt::Key_Right); }
        if (!QTest::qWaitFor([&] { return submenu && submenu->isVisible(); }, 1500)) {
            throw std::runtime_error("Missing overview tools");
        }
        return submenu.data();
    };
    auto* card = control<QGroupBox>(*cards, "workflowCard");
    auto* settings = control<QToolButton>(*card, "openFlowSettings");
    auto* menu = right_click(settings, settings->rect().center());
    QVERIFY(menu && menu->objectName() == "workflowContextMenu");
    menu->close();
    const auto headings = cards->findChildren<QLabel*>(Qt::FindDirectChildrenOnly);
    const auto devices = cards->findChildren<QPushButton*>(Qt::FindDirectChildrenOnly);
    QVERIFY(!headings.empty() && devices.size() == 2);
    for (auto* title : headings) { QVERIFY(!right_click(title, title->rect().center())); }
    for (auto* device : devices) { QVERIFY(!right_click(device, device->rect().center())); }
    QApplication::processEvents();
    menu = open(viewport);
    QCOMPARE(menu->actions().size(), 3);
    QCOMPARE(menu->actions().first()->text(), QStringLiteral("导入流程"));
    QVERIFY(menu->actions().at(1)->isSeparator());
    QCOMPARE(menu->actions().last()->text(), QStringLiteral("工具"));
    auto* group = tools(menu);
    QStringList labels;
    for (auto* item : group->actions()) { labels << item->text(); QVERIFY(item->isEnabled()); }
    QCOMPARE(labels, QStringList({"流程", "数据队列", "全局相机"}));
    capture_context_menu(window, "phase2-overview");
    QVERIFY(menu->isVisible() && group->isVisible());
    group->close();
    menu->close();

    // Follow the actual menu actions into their existing dialogs, then cancel each one.
    const auto cancel = [&](QMenu* parent, int index, const auto& expected) {
        bool matched = false;
        QTimer response;
        connect(&response, &QTimer::timeout, &window, [&] {
            if (auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget())) {
                matched = expected(dialog);
                dialog->reject();
            }
        });
        response.start(20);
        auto* action = parent->actions().at(index);
        QTest::mouseClick(parent, Qt::LeftButton, {}, parent->actionGeometry(action).center());
        QVERIFY(matched);
    };
    cancel(open(cards), 0, [](QDialog* dialog) { return qobject_cast<QFileDialog*>(dialog) != nullptr; });
    cancel(tools(open(cards)), 0, [](QDialog* dialog) { return qobject_cast<QInputDialog*>(dialog) != nullptr; });
    cancel(tools(open(cards)), 1, [](QDialog* dialog) { return dialog->objectName() == "addQueueDialog"; });
    cancel(tools(open(cards)), 2, [](QDialog* dialog) {
        auto* type = dialog->findChild<QComboBox*>("cameraType");
        return dialog->objectName() == "cameraTypeDialog" && type && type->currentIndex() == 1;
    });
    auto* manager = control<QDialog>(window, "cameraManagementDialog");
    QCOMPARE(control<QListWidget>(*manager, "cameraDeviceList")->count(), 1);
    manager->reject();
    QCOMPARE(infrastructure::simulated_camera()->connection_counts().opens, connections.opens);
    QCOMPARE(window.draft().resources.size(), 1u);
    QCOMPARE(window.draft().queues.size(), 1u);
    QCOMPARE(window.draft().workflows.size(), 1u);
    QCOMPARE(scene.undoStack().count(), 0);
    QVERIFY(overview->isChecked() && !window.file_busy());

    group = tools(open(cards));
    QTimer::singleShot(0, &window, [] {
        if (auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget())) {
            if (auto* name = dialog->findChild<QLineEdit*>("queueName")) { name->setText("复检"); }
            auto* buttons = dialog->findChild<QDialogButtonBox*>();
            if (buttons && buttons->button(QDialogButtonBox::Ok)->isEnabled()) { buttons->button(QDialogButtonBox::Ok)->click(); }
            else { dialog->reject(); }
        }
    });
    QTest::mouseClick(group, Qt::LeftButton, {}, group->actionGeometry(group->actions().at(1)).center());
    QCOMPARE(window.draft().queues.size(), 2u);
    QCOMPARE(window.draft().queues.back().name, std::string("复检"));
    QCOMPARE(scene.undoStack().index(), 1);
    scene.undoStack().undo();
    QCOMPARE(window.draft().queues.size(), 1u);
    QVERIFY(scene.remove_workflow(draft.workflows.front().id));
    QApplication::processEvents();
    QVERIFY(window.draft().workflows.empty());
    menu = open(cards);
    QVERIFY(menu->actions().first()->isEnabled() && menu->actions().last()->isEnabled());
    menu->close();
    scene.undoStack().undo();
    QApplication::processEvents();

    QTemporaryDir scratch;
    QVERIFY(scratch.isValid());
    const auto path = fs::path(scratch.path().toStdWString()) / "editable";
    window.transfer_document(path, infrastructure::SolutionTransfer::SaveAs);
    QVERIFY(window.file_busy());
    menu = open(cards);
    QVERIFY(!menu->actions().first()->isEnabled() && !menu->actions().last()->isEnabled());
    menu->close();
    QTRY_VERIFY(!window.file_busy());
    QFile file(scratch.filePath("editable/solution.json"));
    QVERIFY(file.open(QIODevice::ReadOnly));
    auto manifest = file.readAll();
    file.close();
    manifest.insert(manifest.indexOf('{') + 1, "\"future_feature\":true,");
    QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
    QCOMPARE(file.write(manifest), manifest.size());
    file.close();
    window.open_document(path);
    QTRY_VERIFY(!window.file_busy());
    QVERIFY(!control<QAction>(window, "saveSolutionAs")->isEnabled());
    if (!overview->isChecked()) { overview->trigger(); }
    QApplication::processEvents();
    menu = open(cards);
    QVERIFY(!menu->actions().first()->isEnabled() && !menu->actions().last()->isEnabled());
    menu->close();
}
catch (const std::exception& error) { QFAIL(error.what()); }

void NodeUiTests::toolbox_floating_grid()
{
    const auto registry = take(app::make_production_tool_registry());
    EditorWindow window(take(make_empty_solution("Toolbox")), registry);
    window.resize(1280, 720);
    window.show();
    QVERIFY(QTest::qWaitForWindowExposed(&window));
    auto* drawer = control<QWidget>(window, "toolDrawer");
    auto* rail = control<QWidget>(window, "toolCategoryRail");
    auto* canvas = control<QGraphicsView>(window, "workflowCanvas");
    const QRect original(canvas->mapTo(&window, QPoint{}), canvas->size());
    const auto headers = rail->findChildren<QToolButton*>();
    const auto active = [&] { return std::ranges::count_if(headers, [](auto* button) { return button->isChecked(); }); };
    const auto tiles = [&] {
        QList<QToolButton*> result;
        for (auto* item : drawer->findChildren<QToolButton*>()) {
            if (item->isVisible() && item->property("toolType").isValid()) { result.append(item); }
        }
        return result;
    };
    QToolButton* acquire = nullptr;
    QToolButton* logic = nullptr;
    for (auto* header : headers) {
        if (header->text() == "采集") { acquire = header; }
        if (header->text() == "逻辑工具") { logic = header; }
    }
    QVERIFY(acquire && logic);
    QTest::mouseClick(acquire, Qt::LeftButton);
    QTRY_VERIFY(drawer->isVisible() && acquire->isChecked() && active() == 1);
    QCOMPARE(control<QLabel>(window, "toolDrawerTitle")->text(), acquire->text());
    QVERIFY(!drawer->findChild<QToolButton*>("pinToolDrawer") && !drawer->findChild<QToolButton*>("closeToolDrawer"));
    const auto first = tiles();
    QCOMPARE(first.size(), 2);
    QCOMPARE(first[0]->text(), QStringLiteral("图像源"));
    QCOMPARE(first[1]->text(), QStringLiteral("输出图像"));
    QTRY_VERIFY(first[1]->x() > first[0]->x());
    const auto cell = first[0]->size();
    const int pitch = first[1]->x() - first[0]->x();
    const int single_row = drawer->height();
    QCOMPARE(first[1]->size(), cell);
    QCOMPARE(first[1]->y(), first[0]->y());
    QVERIFY(first[1]->mapTo(drawer, QPoint{}).x() + pitch + cell.width() <= drawer->width());
    QVERIFY(drawer->mapTo(&window, QPoint{}).x() >= original.left());
    QTest::mouseMove(first[0], QPoint(cell.width() / 2, cell.height() - 8));
    QTRY_COMPARE(first[0]->cursor().shape(), Qt::SizeAllCursor);
    const auto hover = first[0]->grab().toImage();
    const auto capture = qEnvironmentVariable("VISIONPRO_WORKSPACE_SCREENSHOTS");
    if (!capture.isEmpty()) {
        QVERIFY(window.grab().save(QDir(capture).filePath("toolbox-acquisition.png")));
    }
    QTest::mouseMove(canvas->viewport(), QPoint(310, 30));
    QTRY_VERIFY(first[0]->cursor().shape() != Qt::SizeAllCursor);
    QVERIFY(first[0]->grab().toImage() != hover);
    QVERIFY(drawer->isVisible() && acquire->isChecked());

    QTest::mouseClick(logic, Qt::LeftButton);
    QTRY_VERIFY(logic->isChecked() && active() == 1 && drawer->height() > single_row);
    const auto second = tiles();
    QVERIFY(second.size() >= 4);
    QTRY_VERIFY(second[3]->y() > second[0]->y());
    const int row_pitch = second[3]->y() - second[0]->y();
    for (int i = 0; i < second.size(); ++i) {
        QCOMPARE(second[i]->size(), cell);
        QCOMPARE(second[i]->pos(), second[0]->pos() + QPoint(i % 3 * pitch, i / 3 * row_pitch));
        QVERIFY(drawer->rect().contains(QRect(second[i]->mapTo(drawer, QPoint{}), cell)));
    }
    QCOMPARE(QRect(canvas->mapTo(&window, QPoint{}), canvas->size()), original);
    QTest::mouseClick(logic, Qt::LeftButton);
    QVERIFY(drawer->isHidden() && active() == 0);
    QTest::mouseClick(acquire, Qt::LeftButton);
    QTest::keyClick(canvas, Qt::Key_Escape);
    QVERIFY(drawer->isHidden() && active() == 0);
    QTest::mouseClick(acquire, Qt::LeftButton);
    auto* zoom = control<QToolButton>(window, "canvasZoomIn");
    QSignalSpy clicks(zoom, &QToolButton::clicked);
    QTest::mouseClick(zoom, Qt::LeftButton);
    QVERIFY(drawer->isHidden() && active() == 0);
    QCOMPARE(clicks.count(), 1);
}

void NodeUiTests::toolbox_shortcuts_avoid_existing_cards()
{
    const auto registry = take(app::make_production_tool_registry());
    EditorWindow window(take(make_empty_solution("Toolbox")), registry);
    window.show();
    QVERIFY(QTest::qWaitForWindowExposed(&window));
    auto* guide = control<QWidget>(window, "emptyCanvasGuide");
    QVERIFY(guide->isVisible() && !window.isWindowModified());
    auto& scene = dynamic_cast<ControlScene&>(*control<QGraphicsView>(window, "workflowCanvas")->scene());
    const auto& model = static_cast<const ControlGraphModel&>(scene.graphModel());
    control<QLineEdit>(window, "toolSearch")->setText("visionpro.logic.format");
    QToolButton* tile{};
    for (auto* button : control<QWidget>(window, "toolDrawer")->findChildren<QToolButton*>()) {
        if (button->property("toolType").toString() == "visionpro.logic.format") { tile = button; break; }
    }
    QVERIFY(tile);
    QTRY_VERIFY(tile->isVisible());
    const auto count = window.draft().workflows.front().nodes.size();
    for (std::size_t i = 1; i <= 3; ++i) {
        QTest::keyClick(tile, Qt::Key_Return);
        QTRY_COMPARE(window.draft().workflows.front().nodes.size(), count + i);
        QVERIFY(!guide->isVisible());
        const auto added = model.canvas_id(window.draft().workflows.front().nodes.back().id);
        auto* card = scene.nodeGraphicsObject(added);
        QVERIFY(card);
        for (const auto other : model.allNodeIds()) {
            if (other == added) { continue; }
            auto* existing = scene.nodeGraphicsObject(other);
            QVERIFY(existing);
            QVERIFY(!card->sceneBoundingRect().intersects(existing->sceneBoundingRect()));
        }
    }
    control<QAction>(window, "undoDraft")->trigger();
    QCOMPARE(window.draft().workflows.front().nodes.size(), count + 2);
}

void NodeUiTests::remembers_and_resets_workspace_layout()
{
    QTemporaryDir temp;
    QSettings settings(temp.filePath(QStringLiteral("layout.ini")), QSettings::IniFormat);
    const auto registry = take(app::make_production_tool_registry());
    const auto sample = take(infrastructure::load_solution(fs::path(VISIONPRO_SAMPLES_DIRECTORY) / "blob-analysis", registry));
    QByteArray legacy_columns;
    QSize stored_size;
    {
        EditorWindow first(sample.solution(), registry, nullptr, &settings);
        const auto requested = QSize(1280, 720).boundedTo(first.screen()->availableGeometry().size() - QSize(16, 48));
        first.resize(requested);
        first.show();
        QVERIFY(QTest::qWaitForWindowExposed(&first));
        auto* splitter = control<QSplitter>(first, "workspaceSplitter");
        const int rail_width = splitter->sizes().front();
        auto* rail = control<QWidget>(first, "toolCategoryRail");
        QStringList categories;
        QToolButton* communication = nullptr;
        for (auto* button : rail->findChildren<QToolButton*>()) {
            if (!button->isCheckable()) { continue; }
            QVERIFY(button->isVisible() && !button->icon().isNull());
            categories << button->text();
            if (button->text() == QStringLiteral("通信")) { communication = button; }
        }
        QCOMPARE(categories, QStringList({"采集", "定位", "测量", "识别", "缺陷检测", "深度学习", "标定",
            "坐标转换", "图像处理", "颜色处理", "逻辑工具", "通信", "变量"}));
        QCOMPARE(rail_width, 46);
        QVERIFY(communication);
        QCOMPARE(communication->toolButtonStyle(), Qt::ToolButtonIconOnly);
        QCOMPARE(communication->iconSize(), QSize(22, 22));
        for (auto* button : rail->findChildren<QToolButton*>()) {
            if (button->text() == QStringLiteral("测量")) button->click();
        }
        QVERIFY(control<QLabel>(first, "toolDrawerEmpty")->isVisible());
        communication->click();
        QStringList visible_tools;
        for (auto* button : control<QWidget>(first, "toolDrawer")->findChildren<QToolButton*>()) {
            if (button->isVisible() && button->property("toolType").isValid()) {
                visible_tools << button->property("toolType").toString();
            }
        }
        QCOMPARE(visible_tools, QStringList({"visionpro.communication.send_data"}));
        communication->click();
        control<QToolButton>(first, "searchToolbox")->click();
        QCOMPARE(splitter->sizes().front(), rail_width);
        // Reproduce the old splitter state independently of the retired pin button.
        splitter->widget(0)->setFixedWidth(320);
        splitter->setSizes({320, 470, 480});
        legacy_columns = splitter->saveState();
        splitter->widget(0)->setFixedWidth(rail_width);
        splitter->setSizes({rail_width, 470, 480});
        control<QAction>(first, "showResultPanel")->setChecked(false);
        stored_size = requested.expandedTo(first.minimumSize());
        QCOMPARE(first.size(), stored_size);
        QVERIFY(first.close());
    }
    QCOMPARE(settings.value("workspace/layout/version").toInt(), 2);
    for (bool pinned : {false, true}) {
        settings.setValue("workspace/layout/columns", legacy_columns);
        settings.setValue("workspace/layout/pinned", pinned);
        settings.setValue("workspace/layout/drawerWidth", 320);
        EditorWindow legacy(sample.solution(), registry, nullptr, &settings);
        legacy.show();
        QVERIFY(QTest::qWaitForWindowExposed(&legacy));
        QCOMPARE(control<QSplitter>(legacy, "workspaceSplitter")->sizes().front(), 46);
        QVERIFY(control<QWidget>(legacy, "toolDrawer")->isHidden());
        QVERIFY(control<QDockWidget>(legacy, "moduleHistoryDock")->isHidden());
        QVERIFY(legacy.close());
        QVERIFY(!settings.contains("workspace/layout/pinned") && !settings.contains("workspace/layout/drawerWidth"));
    }
    {
        EditorWindow reopened(sample.solution(), registry, nullptr, &settings);
        reopened.show();
        QVERIFY(QTest::qWaitForWindowExposed(&reopened));
        QCOMPARE(reopened.size(), stored_size);
        auto* splitter = control<QSplitter>(reopened, "workspaceSplitter");
        QCOMPARE(splitter->sizes().front(), 46);
        control<QToolButton>(reopened, "searchToolbox")->click();
        QVERIFY(control<QWidget>(reopened, "toolDrawer")->isVisible());
        QVERIFY(control<QDockWidget>(reopened, "moduleHistoryDock")->isHidden());
        control<QAction>(reopened, "resetWorkspaceLayout")->trigger();
        QVERIFY(control<QWidget>(reopened, "toolDrawer")->isHidden());
        QCOMPARE(splitter->sizes().front(), 46);
        QVERIFY(control<QDockWidget>(reopened, "moduleHistoryDock")->isVisible());
        QVERIFY(!control<QAction>(reopened, "undoDraft")->isEnabled());
        QVERIFY(reopened.close());
    }
    for (const int version : {1, 2, 99}) {
        settings.setValue("workspace/layout/version", version);
        settings.setValue("workspace/layout/pinned", true);
        settings.setValue("workspace/layout/columns", QByteArray("corrupt"));
        EditorWindow recovered(sample.solution(), registry, nullptr, &settings);
        QVERIFY(control<QWidget>(recovered, "toolDrawer")->isHidden());
        QVERIFY(control<QAction>(recovered, "showResultPanel")->isChecked());
    }
}

void NodeUiTests::migrates_legacy_toolbar_rows()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    QSettings settings(temp.filePath("legacy.ini"), QSettings::IniFormat);
    const auto registry = take(app::make_production_tool_registry());
    const auto empty = take(make_empty_solution("Untitled"));
    // Capture ordinary preferences with geometry that fits the current test display.
    QSize stored_size;
    {
        EditorWindow seed(empty, registry, nullptr, &settings);
        seed.resize(QSize(1280, 720).boundedTo(seed.screen()->availableGeometry().size() - QSize(16, 48)));
        seed.show();
        QVERIFY(QTest::qWaitForWindowExposed(&seed));
        stored_size = seed.size();
        control<QAction>(seed, "showResultPanel")->setChecked(false);
        QVERIFY(seed.close());
    }
    // Version 1 used two dock rows above the canvas and a separate window toolbar.
    QMainWindow old_window, old_canvas;
    old_window.addToolBar("Commands")->setObjectName("workspaceToolbar");
    old_canvas.addToolBar("Flows")->setObjectName("workflowBar");
    old_canvas.addToolBarBreak();
    old_canvas.addToolBar("Run")->setObjectName("workflowRunBar");
    settings.setValue("workspace/layout/version", 1);
    settings.setValue("workspace/layout/window", old_window.saveState(1));
    settings.setValue("workspace/layout/canvasWindow", old_canvas.saveState(1));
    settings.setValue("workspace/layout/showToolbar", true);
    for (int launch = 0; launch < 3; ++launch) {
        EditorWindow window(empty, registry, nullptr, &settings);
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window));
        QCOMPARE(window.size(), stored_size);
        QVERIFY(control<QDockWidget>(window, "moduleHistoryDock")->isHidden());
        auto* toolbar = control<QToolBar>(window, "workspaceToolbar");
        auto* toggle = control<QToolButton>(window, "toggleWorkspaceToolbar");
        auto* strip = control<QToolBar>(window, "workflowBar");
        auto* tabs = control<QTabBar>(window, "workflowSelector");
        auto* run = control<QToolBar>(window, "workflowRunBar");
        auto* canvas = control<QGraphicsView>(window, "workflowCanvas");
        auto* split = control<QSplitter>(window, "workspaceSplitter");
        auto* communication = toolbar->widgetForAction(control<QAction>(window, "communicationManagement"));
        QVERIFY(communication);
        QCOMPARE(toolbar->isHidden(), launch == 1);
        if (toolbar->isHidden()) {
            QVERIFY(toggle->toolTip().contains(QStringLiteral("展开")));
            toggle->click();
        }
        QTRY_VERIFY(communication->isVisible() && !communication->visibleRegion().isEmpty());
        QCOMPARE(split->y(), window.menuWidget()->geometry().bottom() + 1);
        QCOMPARE(canvas->mapTo(&window, QPoint()).y(), strip->mapTo(&window, QPoint()).y() + strip->height());
        QCOMPARE(tabs->tabButton(tabs->currentIndex(), QTabBar::RightSide), run);
        QVERIFY(tabs->rect().contains(run->geometry().center()));
        QTRY_VERIFY2(!run->visibleRegion().isEmpty(), qPrintable(
            QStringLiteral("Launch %1: window %2, strip %3, tabs %4 (%5), run bar %6 (%7)")
                .arg(launch).arg(window.width()).arg(strip->width()).arg(tabs->width()).arg(tabs->isVisible())
                .arg(run->width()).arg(run->isVisible())));
        QTest::mouseClick(communication, Qt::LeftButton);
        auto* manager = control<QDialog>(window, "communicationManagementDialog");
        QTRY_VERIFY(manager->isVisible());
        manager->close();
        if (launch == 0) {
            const int expanded = split->y();
            toggle->click();
            QTRY_VERIFY(split->y() < expanded);
        }
        QVERIFY(window.close());
        QCOMPARE(settings.value("workspace/layout/version").toInt(), 2);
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
    const auto shots = qEnvironmentVariable("VISIONPRO_WORKSPACE_SCREENSHOTS");
    if (!shots.isEmpty()) {
        QDir folder(shots);
        QVERIFY(folder.mkpath("."));
        window.resize(1440, 800);
        QCoreApplication::processEvents();
        QVERIFY(window.grab().save(folder.filePath("canvas.png")));
        capture_toolbox(window, QStringLiteral("逻辑工具"), folder.filePath("toolbox.png"));
    }
    auto* strip = control<ImageSourceStrip>(window, "imageSourceStrip");
    QTRY_VERIFY(strip->isVisible());
    QVERIFY(!control<QPushButton>(*strip, "addSourceImages")->isVisible());
    QVERIFY(!control<QPushButton>(*strip, "addSourceFolder")->isVisible());
    QVERIFY(control<QCheckBox>(*strip, "imageSourceAutoNext")->isVisible());
    QVERIFY(control<QComboBox>(*strip, "imageSourceRange")->isVisible());
    auto* fold = control<QToolButton>(*strip, "collapseImageSourceStrip");
    auto* thumbnails = control<QListWidget>(*strip, "imageSourceThumbnails");
    fold->click();
    QVERIFY(!thumbnails->isVisible() && strip->isVisible());
    fold->click();
    QVERIFY(thumbnails->isVisible() && control<QToolButton>(*strip, "firstSourceImage")->isVisible());
    auto* results = control<QTabBar>(window, "workspaceResultTabs");
    QCOMPARE(results->count(), 3);
    QCOMPARE(results->tabText(0), QStringLiteral("当前结果"));
    results->setCurrentIndex(2);
    auto* help = control<QLabel>(window, "moduleHelp");
    QTRY_VERIFY(help->isVisible() && help->text().contains(QStringLiteral("Blob")));
    QVERIFY(help->text().contains(QStringLiteral("操作\n1.")));
    results->setCurrentIndex(0);
    for (const auto size : {QSize{1280,720}, QSize{1440,800}}) {
        window.resize(size);
        QTRY_COMPARE(window.size(), size);
        auto* table = control<QTableView>(window, "blobResults");
        QTRY_VERIFY(table->viewport()->visibleRegion().boundingRect().width() >= 120);
        QVERIFY(table->viewport()->visibleRegion().boundingRect().height() > 16);
        control<QAction>(window, "showProperties")->trigger();
        auto* dialog = visible_properties(window);
        QVERIFY(dialog && dialog->windowTitle().contains(QString::fromStdString(node->name)));
        QCOMPARE(dialog->palette().window().color(), configuration_colors().window);
        QCOMPARE(dialog->palette().windowText().color(), configuration_colors().text);
        QCOMPARE(window.palette().window().color(), workspace_colors().window);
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
        QTRY_VERIFY(control<QWidget>(*dialog, "modulePreview")->isVisible());
        QVERIFY(ok && ok->text() == QStringLiteral("关闭") && !ok->visibleRegion().isEmpty());
        ok->setFocus();
        QTest::keyClick(ok, Qt::Key_Space);
        QTRY_VERIFY(!visible_properties(window));
    }
    show_module_results(window);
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

void NodeUiTests::condition_branch_history()
{
    const auto registry = take(app::make_production_tool_registry());
    const auto document = take(infrastructure::load_solution(
        fs::path(VISIONPRO_SAMPLES_DIRECTORY) / "condition-branch", registry));
    const auto& flow = document.solution().workflows.front();
    const auto& decision = flow.nodes.at(2);
    QVERIFY(is_condition_branch(&decision));
    EditorWindow window(document.solution(), registry);
    window.show();
    auto& scene = dynamic_cast<ControlScene&>(*control<QGraphicsView>(window, "workflowCanvas")->scene());
    const auto& model = static_cast<const ControlGraphModel&>(scene.graphModel());
    const auto id = model.canvas_id(decision.id);
    QVERIFY(scene.reveal_node(decision.id));
    auto& controller = *window.findChild<RunController*>();
    auto& history = *window.findChild<ModuleHistoryPanel*>();
    const auto submit = [&](int count) {
        controller.start(window.draft(), {}, {WorkflowTarget{flow.id},
            {{source_key<InputId>("circle"), DataValue::integer(count)},
             {source_key<InputId>("line"), DataValue::integer(count)}},
            {TriggerKind::Manual, source_key<SchemaId>("test.manual")}}, {});
    };
    submit(1);
    QTRY_VERIFY(controller.can_start() && history.current_result().contains(QStringLiteral("分支路线 4,5")));
    const auto first = controller.runs().front();
    const auto selected = [&](const char* outlet) {
        return scene.node_badge(id).branch_ports.at(source_key<ControlOutputId>(outlet)).selected;
    };
    QVERIFY(selected("circle") && selected("line"));
    const auto shots = qEnvironmentVariable("VISIONPRO_CONDITION_SCREENSHOTS");
    scene.nodeDoubleClicked(id);
    QTRY_VERIFY(window.findChild<QWidget*>("branchTitle"));
    auto* dialog = window.findChild<QWidget*>("branchTitle")->window();
    auto* form = control<QWidget>(*dialog, "branchForm");
    auto* scroll = dialog->findChild<QScrollArea*>();
    QTRY_VERIFY(scroll && !scroll->verticalScrollBar()->isVisible());
    QVERIFY(form->width() <= scroll->viewport()->width());
    QCOMPARE(form->findChildren<QComboBox*>("branchTarget").size(), 2);
    if (!shots.isEmpty()) {
        QVERIFY(dialog->grab().save(QDir(shots).filePath("condition-branch-sample.png")));
    }
    dialog->close();
    submit(0);
    QTRY_VERIFY(controller.can_start() && history.current_result().contains(QStringLiteral("未匹配分路 · 模块状态 OK")));
    QVERIFY(!selected("circle") && !selected("line"));
    for (const auto index : {3, 4}) {
        QCOMPARE(scene.node_badge(model.canvas_id(flow.nodes.at(index).id)).status, ExecutionStatus::Skipped);
    }
    history.browse_run(first);
    QTRY_VERIFY(history.current_result().contains(QStringLiteral("分支路线 4,5")));
    QTRY_VERIFY(selected("circle") && selected("line"));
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
    auto* result_tabs = control<QTabBar>(window, "workspaceResultTabs");
    QCOMPARE(result_tabs->count(), 2);
    QCOMPARE(result_tabs->tabText(0), QStringLiteral("历史结果"));
    QCOMPARE(result_tabs->tabText(1), QStringLiteral("帮助"));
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
    const auto condition_shots = qEnvironmentVariable("VISIONPRO_CONDITION_SCREENSHOTS");
    if (!condition_shots.isEmpty()) {
        QVERIFY(QDir(condition_shots).mkpath("."));
        auto* canvas = control<QGraphicsView>(window, "workflowCanvas");
        QVERIFY(canvas->grab().save(QDir(condition_shots).filePath("condition-canvas-ok.png")));
    }
    const auto shots = qEnvironmentVariable("VISIONPRO_WORKSPACE_SCREENSHOTS");
    if (!shots.isEmpty()) {
        QDir folder(shots);
        QVERIFY(folder.mkpath(".") && window.grab().save(folder.filePath("result.png")));
    }
    show_module_results(window);
    auto* tree = control<QTreeWidget>(window, "moduleOutputTree");
    auto* root = tree->topLevelItem(0);
    QVERIFY(root && root->childCount() == 6);
    QCOMPARE(root->child(1)->text(1), "1");
    QCOMPARE(root->child(2)->text(1), "OK");
    QCOMPARE(root->child(3)->text(1), "1");
    for (int i = 1; i <= 3; ++i) { QCOMPARE(root->child(i)->foreground(1).color(), workspace_colors().positive); }
    QCOMPARE(root->child(4)->text(1), "[OK, OK]");
    QCOMPARE(root->child(5)->text(1), "[1, 1]");
    root->child(4)->setExpanded(true);
    QCOMPARE(root->child(4)->childCount(), 2);
    QCOMPARE(root->child(4)->child(1)->text(1), "OK");

    QVERIFY(table->isVisible());
    QVERIFY(edit_mapping(window, "result_int", VariableScope::Global, "new", "条件判定"));
    const auto mapped = window.draft().variables.back().id;
    QTRY_VERIFY(mapping_button(window, "result_int")->text().contains(QStringLiteral("条件判定")));
    auto* inspect = control<QAction>(window, "inspectFlowImage");
    inspect->setChecked(true);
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
    if (!shots.isEmpty()) {
        // The fixture image is only 40 x 30. Captions use image pixels.
        QVERIFY(scene.edit_module_display(flow.id, node->id, [](ModuleDisplayConfig& display) {
            auto& style = module_display::edit_text(display, module_display::condition_text);
            style.font_size = 5;
            style.text_x = 1;
            style.text_y = 22;
        }));
        QTRY_VERIFY(caption(QStringLiteral("结果：OK")) && caption(QStringLiteral("结果：OK"))->font().pixelSize() == 5);
        QVERIFY(window.grab().save(QDir(shots).filePath("inspection.png")));
    }
    auto* comparison = control<QToolButton>(window, "flowImageComparison");
    QVERIFY(pane->isAncestorOf(sources) && pane->isAncestorOf(comparison));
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
    const auto producer = std::ranges::find_if(flow.nodes, [](const Node& n) { return is_blob_analysis(&n); });
    QVERIFY(producer != flow.nodes.end());
    QVERIFY(scene.edit_module_display(flow.id, node->id, [&](ModuleDisplayConfig& display) {
        auto& style = module_display::edit_text(display, module_display::condition_text);
        style.append_judgement = false;
        style.caption = "{状态} / {面积} / {状态} / {逐项}";
        style.fields = {
            {"{状态}", {flow.id, node->id, source_key<OutputId>("module_status"), {}}},
            {"{面积}", {flow.id, producer->id, source_key<OutputId>("total_area"), {}}},
            {"{逐项}", {flow.id, node->id, source_key<OutputId>("condition_results"), {}}}
        };
    }));
    QTRY_VERIFY(caption(QStringLiteral("1 / 62 / 1 / [OK, OK]")));
    QVERIFY(scene.edit_module_display(flow.id, node->id, [](ModuleDisplayConfig& display) {
        auto& style = module_display::edit_text(display, module_display::condition_text);
        style.fields.clear();
        style.append_judgement = true;
        style.caption = "检测 ";
        style.layer.style.ng_color = "#C03365";
        style.font_size = 23;
        style.text_x = 7;
        style.text_y = 9;
    }));
    QTRY_VERIFY(caption(QStringLiteral("检测 OK")));
    show_module_results(window);
    table->sortByColumn(0, Qt::AscendingOrder);
    QCOMPARE(model->index(0, 0).data().toString(), "Float0");
    table->setCurrentIndex(model->index(0, 0));
    table->setFocus();
    QTest::keyClick(table, Qt::Key_Return);
    QTRY_VERIFY(visible_properties(window));
    auto* edit = control<QTableView>(*visible_properties(window), "conditionTable");
    QCOMPARE(edit->currentIndex().data(Qt::UserRole).toString(), "condition_area");
    const auto area_source = edit->model()->index(edit->currentIndex().row(), 2);
    QCOMPARE(area_source.data().toString(), QStringLiteral("2 Blob分析.总面积 (px²)"));
    QCOMPARE(area_source.data(Qt::ToolTipRole).toString(), QStringLiteral("Blob分析 → 总面积 (px²)"));
    QVERIFY(edit->indexWidget(area_source));
    QCOMPARE(edit->indexWidget(area_source)->objectName(), "conditionSubscribe");
    QVERIFY(edit->model()->setData(edit->model()->index(edit->currentIndex().row(), 4), "61", Qt::EditRole));
    control<QPushButton>(*visible_properties(window), "conditionConfirm")->click();
    QTRY_VERIFY(!visible_properties(window));
    QCOMPARE(model->index(0, 5).data().toString(), "65");
    QVERIFY(control<QLabel>(window, "resultContext")->text().contains(QStringLiteral("此前配置")));
    QVERIFY(!window.findChild<QWidget*>("workspaceBrowseContext"));
    QVERIFY(!window.findChild<QWidget*>("resumeLatestResult"));
    // Both panels keep their dark surround even when the application palette is light.
    for (auto* surface : {control<QWidget>(window, "workspaceImagesSurface"),
                          control<QWidget>(window, "workspaceResultsSurface")}) {
        // The results tree now reaches the top edge. Sample the panel itself, excluding its children.
        QImage background(5, 5, QImage::Format_ARGB32_Premultiplied);
        background.fill(Qt::transparent);
        surface->render(&background, {}, QRegion(background.rect()), QWidget::DrawWindowBackground);
        QCOMPARE(background.pixelColor(2, 2), QColor(0x3c3d3f));
    }
    run->trigger();
    QTRY_VERIFY_WITH_TIMEOUT(controller->can_start() && controller->runs().size() == 2, 10000);
    QTRY_COMPARE(model->index(0, 6).data().toString(), "NG");
    QCOMPARE(model->index(0, 5).data().toString(), "61");
    const auto globals = take(controller->shared_preview());
    QVERIFY(globals);
    const auto value = take(globals->data->read(mapped));
    QVERIFY(value.current_value.as_int64() && *value.current_value.as_int64() == 0);
    QCOMPARE(value.revision, 1U);
    control<QTabBar>(window, "workspaceOutputTabs")->setCurrentIndex(0);
    QTRY_VERIFY(caption(QStringLiteral("检测 NG")));
    const auto* ng = caption(QStringLiteral("检测 NG"));
    QCOMPARE(ng->brush().color(), QColor("#C03365"));
    QCOMPARE(ng->font().pixelSize(), 23);
    QCOMPARE(ng->pos(), QPointF(6.5, 8.5));
    if (!condition_shots.isEmpty()) {
        // The sample frame is 40 x 30 pixels, so scale the caption in image coordinates.
        QVERIFY(scene.edit_module_display(flow.id, node->id, [](ModuleDisplayConfig& display) {
            auto& style = module_display::edit_text(display, module_display::condition_text);
            style.font_size = 5;
            style.text_x = 1;
            style.text_y = 22;
        }));
        QTRY_VERIFY(caption(QStringLiteral("检测 NG")) && caption(QStringLiteral("检测 NG"))->font().pixelSize() == 5);
        QVERIFY(window.grab().save(QDir(condition_shots).filePath("condition-image.png")));
    }
    const auto& graph = dynamic_cast<const ControlGraphModel&>(scene.graphModel());
    const auto badge = scene.node_badge(graph.canvas_id(node->id));
    QCOMPARE(badge.status, ExecutionStatus::Succeeded);
    QCOMPARE(badge.judgement, Judgement::NG);
    QVERIFY(badge.completion && *badge.completion == 0);
    QCOMPARE(badge.text, QStringLiteral("成功"));
    control<QToolButton>(window, "openRunDetails")->click();
    auto* locate = control<QPushButton>(window, "locateRunIssue2");
    QTRY_VERIFY(locate->isVisible());
    locate->click();
    QCOMPARE(control<QLabel>(window, "runJudgement")->text(), QStringLiteral("模块判定　NG"));
    QVERIFY(!control<QPushButton>(window, "locateRunIssue0")->isVisible());
    control<QDockWidget>(window, "runDock")->close();

    show_module_results(window);
    root = tree->topLevelItem(0);
    QVERIFY(root && root->childCount() == 6);
    QCOMPARE(root->child(1)->text(1), "0");
    QCOMPARE(root->child(2)->text(1), "NG");
    QCOMPARE(root->child(3)->text(1), "0");
    for (int i = 1; i <= 3; ++i) { QCOMPARE(root->child(i)->foreground(1).color(), workspace_colors().negative); }
    QCOMPARE(root->child(4)->text(1), "[OK, NG]");
    QCOMPARE(root->child(5)->text(1), "[1, 0]");
    root->child(5)->setExpanded(true);
    QCOMPARE(root->child(5)->childCount(), 2);
    QCOMPARE(root->child(5)->child(1)->text(1), "0");
    history->browse_run(first);
    QTRY_VERIFY(mapping_button(window, "result_int") && !mapping_button(window, "result_int")->isEnabled());
    QCOMPARE(take(globals->data->read(mapped)).revision, 1U);
    auto* rows = control<QTreeWidget>(window, "moduleHistoryTable");
    QCOMPARE(rows->topLevelItemCount(), 2);
    QCOMPARE(rows->headerItem()->text(2), QStringLiteral("模块数据"));
    QVERIFY(rows->topLevelItem(0)->text(1).contains('.'));
    QVERIFY(rows->isColumnHidden(4));
    auto* ng_row = rows->topLevelItem(0)->text(4) == "NG" ? rows->topLevelItem(0) : rows->topLevelItem(1);
    QVERIFY(ng_row->text(2).startsWith("NG · 0") && ng_row->text(2).contains("[1, 0]"));
    QCOMPARE(ng_row->foreground(2).color(), workspace_colors().negative);
    QCOMPARE(model->index(0, 5).data().toString(), "65");
    QCOMPARE(model->index(0, 6).data().toString(), "OK");
    ng_row->setExpanded(true);
    QTRY_COMPARE(ng_row->childCount(), 3);
    auto* area_row = ng_row->child(2);
    QCOMPARE(area_row->data(0, Qt::UserRole).toString(), "condition_area");
    QVERIFY(area_row->toolTip(0).contains("total_area") && area_row->toolTip(0).contains("61]"));
    QTRY_COMPARE(model->index(0, 5).data().toString(), "61");
    if (!condition_shots.isEmpty()) {
        rows->scrollToItem(area_row);
        QApplication::processEvents();
        QVERIFY(window.grab().save(QDir(condition_shots).filePath("condition-results.png")));
    }
    rows->setCurrentItem(area_row);
    rows->setFocus();
    QTest::keyClick(rows, Qt::Key_Return);
    QTRY_VERIFY(visible_properties(window));
    QCOMPARE(control<QTableView>(*visible_properties(window), "conditionTable")->currentIndex().data(Qt::UserRole).toString(), "condition_area");
    control<QPushButton>(*visible_properties(window), "conditionConfirm")->click();
    QTRY_VERIFY(!visible_properties(window));
    history->browse_run(first);
    auto* heading = control<QWidget>(window, "historyHeading");
    auto* details = control<QAction>(window, "showResultDetails");
    QVERIFY(heading->isHidden() && rows->isColumnHidden(3));
    details->trigger();
    QVERIFY(!heading->isHidden() && !rows->isColumnHidden(3));
    auto* context = control<QLabel>(window, "resultContext");
    QVERIFY(context->isVisible() && context->text().contains(QStringLiteral("历史已锁定")));
    QVERIFY(context->text().contains(QStringLiteral("调用")));
    details->trigger();
    QVERIFY(heading->isHidden() && rows->isColumnHidden(3));
    QVERIFY(!history->following_latest());
    auto* menu = control<QMenu>(window, "resultContextMenu");
    auto* follow = control<QAction>(window, "followLatestResult");
    {
        QLineEdit input(rows);
        input.setText("sample");
        input.show();
        input.setFocus();
        input.selectAll();
        auto* native = open_result_menu(&input, input.rect().center());
        QVERIFY(native && native != menu && !menu->isVisible());
        native->close();
        QPlainTextEdit multiline(rows);
        multiline.show();
        multiline.setFocus();
        native = open_result_menu(multiline.viewport(), multiline.viewport()->rect().center());
        QVERIFY(native && native != menu && !menu->isVisible());
        native->close();
    }
    QContextMenuEvent request(QContextMenuEvent::Keyboard, QPoint{}, rows->mapToGlobal(QPoint{}));
    QApplication::sendEvent(rows, &request);
    QVERIFY(menu->isVisible() && follow->isEnabled() && !follow->isChecked());
    menu->close();
    follow->trigger();
    QVERIFY(history->following_latest());
    history->browse_run(first);
    rows->setFocus();
    QTest::keyClick(rows, Qt::Key_Escape);
    QTRY_VERIFY(history->following_latest());
    history->browse_run(first);
    QSignalSpy saved(history, &ModuleHistoryPanel::records_saved);
    const auto csv = scratch.filePath("results.csv");
    history->save_records(csv);
    QTRY_COMPARE_WITH_TIMEOUT(saved.count(), 1, 10000);
    QFile exported(csv);
    QVERIFY(exported.open(QIODevice::ReadOnly));
    const auto content = exported.readAll();
    QVERIFY(content.contains("\"result_int\""));
    QVERIFY(content.contains("\"total_area\""));
    QVERIFY(content.contains("\"OK\"") && content.contains("\"NG\""));
    QVERIFY(saved.front().at(1).toLongLong() > 2);
    history->update_runs(std::span<const RunHandle>{controller->runs()}.last(1));
    QVERIFY(!history->selected_run() && !history->following_latest());
    QVERIFY(history->selection_message().contains(QStringLiteral("已淘汰")));
    control<QCheckBox>(window,"followLatest")->setChecked(true);
    QVERIFY(history->selected_run() && history->selected_run()->identity() == controller->runs().back().identity());
    history->update_runs(controller->runs());
    history->browse_run(first);
    control<QAction>(window, "clearResultRecords")->trigger();
    QCOMPARE(rows->topLevelItemCount(), 0);
    history->update_runs(controller->runs());
    QCOMPARE(rows->topLevelItemCount(), 0);
    QCOMPARE(controller->runs().size(), 2U);
    QCOMPARE(take(globals->data->read(mapped)).revision, 1U);
    run->trigger();
    QTRY_VERIFY_WITH_TIMEOUT(controller->can_start() && controller->runs().size() == 3, 10000);
    QTRY_COMPARE(rows->topLevelItemCount(), 1);
    QCOMPARE(history->selected_run()->identity(), controller->runs().back().identity());

    // Evict even the latest pinned row. Returning to live results must not
    // recreate a history row or silently export the live call.
    const auto latest = controller->runs().back();
    history->browse_run(latest);
    controller->set_limits(0, controller->observation_capacity());
    QVERIFY(controller->runs().empty() && history->retained_runs().empty());
    QVERIFY(!history->following_latest() && !history->selected_run());
    QVERIFY(history->selection_message().contains(QStringLiteral("已淘汰")));
    QTest::keyClick(rows, Qt::Key_Escape);
    QVERIFY(history->following_latest() && history->selected_run() && history->selected_invocation());
    QCOMPARE(history->selected_run()->identity(), latest.identity());
    QVERIFY(history->current_result().contains("NG"));
    QCOMPARE(scene.node_badge(graph.canvas_id(node->id)).judgement, Judgement::NG);
    QCOMPARE(rows->topLevelItemCount(), 0);
    history->save_records(scratch.filePath("empty-history.csv"));
    QTRY_COMPARE_WITH_TIMEOUT(saved.count(), 2, 10000);
    QCOMPARE(saved.back().at(1).toLongLong(), 0LL);

    auto* overview = control<QAction>(window, "showSolutionOverview");
    overview->trigger();
    QVERIFY(std::ranges::any_of(window.findChildren<QLabel*>("flowCardState"), [&](const QLabel* state) {
        return state->parentWidget()->property("workflowId").toString() == QString::fromStdString(flow.id.to_string())
            && state->text().contains(QStringLiteral("流程第 %1 轮").arg(latest.identity().run.value()));
    }));
    overview->trigger();
    control<QAction>(window, "clearResultRecords")->trigger();
    QVERIFY(controller->displayed_workflow(flow.id));
    history->update_runs(controller->runs());
    QVERIFY(!history->selected_run() && !history->selected_invocation());
    run->trigger();
    QTRY_VERIFY_WITH_TIMEOUT(controller->can_start() && history->selected_run() && history->selected_invocation(), 10000);
    QVERIFY(history->selected_run()->identity() != latest.identity());
    QVERIFY(controller->runs().empty() && rows->topLevelItemCount() == 0);
    control<QAction>(window, "clearSolutionResults")->trigger();
    QVERIFY(!controller->displayed_workflow(flow.id));
    QVERIFY(!history->selected_run() && !history->selected_invocation());
    QCOMPARE(scene.node_badge(graph.canvas_id(node->id)).text, QStringLiteral("未运行"));

    // Isolated trials must consume the selected run's measurements without dispatching the producer or downstream output.
    controller->set_limits(8, controller->observation_capacity());
    run->trigger();
    QTRY_VERIFY_WITH_TIMEOUT(controller->can_start() && history->selected_invocation() && !controller->runs().empty(), 10000);
    const auto source_run = controller->runs().back();
    history->browse_run(source_run);
    const auto count = controller->runs().size();
    const auto before_trial = take(controller->shared_preview());
    QVERIFY(before_trial);
    const auto revision = take(before_trial->data->read(mapped)).revision;
    control<QAction>(window, "showProperties")->trigger();
    QTRY_VERIFY(visible_properties(window));
    auto* dialog = visible_properties(window);
    auto* tabs = control<QTabBar>(*dialog, "moduleConfigTabs");
    if (!condition_shots.isEmpty()) {
        QApplication::processEvents();
        QVERIFY(dialog->grab().save(QDir(condition_shots).filePath("condition-basic.png")));
    }
    bool previewed = false;
    bool manual_limit = false;
    QTimer::singleShot(100, dialog, [&] {
        auto* picker = qobject_cast<QDialog*>(QApplication::activeModalWidget());
        if (!picker) { return; }
        auto* tree = picker->findChild<QTreeWidget*>("bindingResultTree");
        if (tree) {
            auto* manual = picker->findChild<QRadioButton*>("conditionUnsubscribe");
            auto* type = picker->findChild<QLabel*>("pickerType");
            auto* confirm = picker->findChild<QPushButton*>("confirmSource");
            auto* cancel = picker->findChild<QPushButton*>("cancelSource");
            manual_limit = tree->isColumnHidden(1) && manual && manual->isChecked()
                && manual->text() == QStringLiteral("直接输入数值") && type && type->text() == "float"
                && confirm && cancel && confirm->x() > cancel->x()
                && picker->windowTitle() == QStringLiteral("数据订阅 · Float0 / 范围下限");
            QTreeWidgetItemIterator it(tree);
            while (*it) {
                previewed |= (*it)->text(2).toDouble() == 62.;
                ++it;
            }
        }
        if (!condition_shots.isEmpty()) {
            previewed &= picker->grab().save(QDir(condition_shots).filePath("condition-picker.png"));
        }
        picker->reject();
    });
    dialog->findChildren<QPushButton*>("conditionLowLink").at(1)->click();
    QVERIFY(previewed && manual_limit);
    bool restored = false;
    QTimer::singleShot(100, dialog, [&] {
        auto* picker = qobject_cast<QDialog*>(QApplication::activeModalWidget());
        if (!picker) { return; }
        auto* tree = picker->findChild<QTreeWidget*>("bindingResultTree");
        auto* manual = picker->findChild<QRadioButton*>("conditionUnsubscribe");
        auto* search = picker->findChild<QLineEdit*>("bindingSearch");
        auto* item = tree ? tree->currentItem() : nullptr;
        restored = item && item->text(0).contains(QStringLiteral("总面积")) && item->checkState(0) == Qt::Checked
            && manual && !manual->isChecked() && manual->text() == QStringLiteral("取消订阅") && search;
        if (restored) {
            if (!condition_shots.isEmpty()) {
                restored &= picker->grab().save(QDir(condition_shots).filePath("condition-picker-bound.png"));
            }
            search->setText(QStringLiteral("总面积"));
            QCoreApplication::processEvents();
            restored &= !item->isHidden() && tree->topLevelItem(0)->isHidden();
            const auto center = tree->visualItemRect(item).center();
            QTest::mouseClick(tree->viewport(), Qt::LeftButton, Qt::NoModifier, center);
            QTest::mouseDClick(tree->viewport(), Qt::LeftButton, Qt::NoModifier, center);
            restored &= picker->result() == QDialog::Accepted;
        }
        if (picker->isVisible()) { picker->reject(); }
    });
    dialog->findChildren<QPushButton*>("conditionSubscribe").at(1)->click();
    QVERIFY(restored);
    tabs->setCurrentIndex(1);
    auto* prefix = control<QLineEdit>(*dialog, "conditionPrefix");
    QTRY_VERIFY(prefix->isVisible());
    QVERIFY(prefix->text().contains(QStringLiteral("{结果（STRING）}")));
    QVERIFY(control<QCheckBox>(*dialog, "conditionText")->isChecked());
    if (!condition_shots.isEmpty()) {
        QApplication::processEvents();
        QVERIFY(dialog->grab().save(QDir(condition_shots).filePath("condition-display.png")));
    }
    const auto x_field = [&] { return control<QLineEdit>(*dialog, "conditionTextX"); };
    const auto x_menu = [&] { return control<QMenu>(*dialog, "conditionTextXFields"); };
    const auto previous_x = x_field()->text();
    control<QAction>(*x_field(), "conditionTextX.source")->trigger();
    QTRY_VERIFY(x_menu()->isVisible());
    auto* positions = control<QLineEdit>(*x_menu(), "conditionTextXFieldsSearch");
    if (!condition_shots.isEmpty()) {
        QVERIFY(x_menu()->grab().save(QDir(condition_shots).filePath("condition-position-fields.png")));
    }
    positions->setText(QStringLiteral("结果（INT）"));
    QTest::keyClick(positions, Qt::Key_Return);
    QTRY_VERIFY(x_field()->isReadOnly() && x_field()->text().contains(QStringLiteral("结果（INT）")));
    control<QAction>(*x_field(), "conditionTextX.source")->trigger();
    QTRY_VERIFY(x_menu()->isVisible());
    auto* list = x_menu()->findChild<QTreeWidget*>();
    QVERIFY(list && list->topLevelItem(0)->text(0) == QStringLiteral("手动输入"));
    QTest::mouseClick(list->viewport(), Qt::LeftButton, Qt::NoModifier, list->visualItemRect(list->topLevelItem(0)).center());
    QTRY_VERIFY(!x_field()->isReadOnly() && x_field()->text() == previous_x);
    prefix = control<QLineEdit>(*dialog, "conditionPrefix");
    prefix->setFocus();
    prefix->end(false);
    QKeyEvent brace(QEvent::KeyPress, Qt::Key_BraceLeft, Qt::ShiftModifier, "{");
    QApplication::sendEvent(prefix, &brace);
    auto* fields = control<QMenu>(*dialog, "conditionFields");
    QTRY_VERIFY(fields->isVisible());
    auto* field_search = control<QLineEdit>(*fields, "conditionFieldsSearch");
    QVERIFY(field_search->isVisible());
    if (!condition_shots.isEmpty()) {
        QVERIFY(fields->grab().save(QDir(condition_shots).filePath("condition-text-fields.png")));
    }
    field_search->setText(QStringLiteral("模块状态"));
    const auto options = fields->actions();
    const auto status = std::ranges::find_if(options, [](QAction* field) {
        return field->data().toString() == QStringLiteral("{模块状态}");
    });
    QVERIFY(status != options.end());
    fields->setActiveAction(*status);
    QTest::keyClick(fields, Qt::Key_Return);
    QApplication::processEvents();
    prefix = control<QLineEdit>(*dialog, "conditionPrefix");
    QVERIFY(prefix->text().endsWith(QStringLiteral("{结果（STRING）}{模块状态}")));
    QCOMPARE(prefix->cursorPosition(), prefix->text().size());
    tabs->setCurrentIndex(0);
    control<QPushButton>(*dialog, "conditionExecute")->click();
    QTRY_VERIFY_WITH_TIMEOUT(controller->can_start() && controller->runs().size() == count + 1, 10000);
    const auto trial = controller->runs().back();
    const auto* target = std::get_if<NodeTarget>(&trial.request().target());
    QVERIFY(target && target->node == node->id && target->workflow == flow.id);
    QCOMPARE(trial.request().debug_state(), DebugStatePolicy::Isolated);
    const auto progress = take(trial.inspect());
    QCOMPARE(progress.status, ExecutionStatus::Succeeded);
    QCOMPARE(progress.call_order.size(), 1U);
    QCOMPARE(progress.call_order.front(), node->id);
    const auto invocation = std::ranges::find(progress.nodes, node->id, &RunNodeProgress::node);
    QVERIFY(invocation != progress.nodes.end() && invocation->invocation);
    const auto result = take(trial.lookup(*invocation->invocation));
    QVERIFY(result && result->data().judgement == Judgement::NG);
    const auto* state = result->output(source_key<OutputId>("module_status"));
    const auto* judgement = state ? std::get_if<DataValue>(&state->content) : nullptr;
    QVERIFY(judgement && judgement->as_int64() && *judgement->as_int64() == 0);
    QCOMPARE(take(before_trial->data->read(mapped)).revision, revision);
    control<QPushButton>(*dialog, "conditionConfirm")->click();
    QTRY_VERIFY(!visible_properties(window));
    const auto* saved_display = find_placement(window.draft(), flow.id, node->id);
    QVERIFY(saved_display && !saved_display->display.texts.empty());
    QCOMPARE(saved_display->display.texts.front().fields.size(), 2U);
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
    auto* strip = control<ImageSourceStrip>(window,"imageSourceStrip");
    auto* thumbnails = control<QListWidget>(*strip, "imageSourceThumbnails");
    QTRY_VERIFY(strip->isVisible() && thumbnails->count() == 1);
    QVERIFY(!control<QPushButton>(*strip, "addSourceImages")->isVisible());
    strip->add_files({path});
    QCOMPARE(thumbnails->count(), 1);
    auto* clear = control<QPushButton>(*strip, "clearSourceImages");
    QVERIFY(!clear->isVisible() && !clear->isEnabled());
    auto* next = control<QCheckBox>(*strip, "imageSourceAutoNext");
    next->click();
    QVERIFY(!source_flag(*find_node(window.draft().workflows.front(),source), "auto_next", true));
    QVERIFY(!source_value(*find_node(window.draft().workflows.front(),output), "auto_next"));
    next->click();
    QVERIFY(scene.reveal_node(source));
    QTRY_VERIFY(control<QPushButton>(*strip, "addSourceImages")->isVisible());
    QVERIFY(scene.reveal_node(output));
    // A second subscribed image must never be resolved by container order.
    {
        auto draft = window.draft();
        auto& f = draft.workflows.front();
        auto second = *find_node(f, source);
        second.id = fixture_id<NodeId>("6272");
        second.resources.clear();
        f.nodes.push_back(second);
        const auto group = fixture_id<NodeId>("6273");
        const auto left = source_key<InputId>("left"), right = source_key<InputId>("right");
        const OutputReference a{f.id,source,image,{}}, b{f.id,second.id,image,{}};
        f.nodes.push_back({group,"双图输入",GroupConfiguration{{source_key<SchemaId>("test.two.images"),1,
            {{left,"左",DataType::image()}, {right,"右",DataType::image()}}}}, {{left,{a}}, {right,{b}}}});
        ControlGraphModel model(std::move(draft), inspection_id, registry);
        QWidget host;
        ImageSourceStrip preview(&host);
        const NodeTarget target{inspection_id,group};
        preview.set_selection(&model,nullptr,target,{},{},false);
        QVERIFY(preview.isHidden());
        preview.set_selection(&model,nullptr,target,{},{},false,a);
        QVERIFY(!preview.isHidden());
        QCOMPARE(control<QListWidget>(preview,"imageSourceThumbnails")->count(), 1);
        preview.set_selection(&model,nullptr,target,{},{},false,b);
        QVERIFY(!preview.isHidden());
        QCOMPARE(control<QListWidget>(preview,"imageSourceThumbnails")->count(), 0);
    }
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
    auto* inspect = control<QAction>(window, "inspectFlowImage");
    show_module_results(window);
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
    QCOMPARE(output_row("image")->child(1)->text(1),QStringLiteral("11"));
    QCOMPARE(output_row("image")->child(3)->text(1),QStringLiteral("35127316（RGB24）"));
    QVERIFY(output_row("module_status")->text(1).startsWith("1"));
    const auto canvas_output = static_cast<const ControlGraphModel&>(scene.graphModel()).canvas_id(output);
    QTRY_VERIFY(scene.node_badge(canvas_output).completion == 1);
    QCOMPARE(scene.node_badge(canvas_output).judgement,Judgement::NotEvaluated);
    QVERIFY(window.findChild<QPushButton*>("mapResultVariable.rendered_path"));
    QVERIFY(output_row("original_big_file_path") && output_row("original_big_file_path")->text(0) == QStringLiteral("原图大文件路径"));
    QVERIFY(output_row("rendered_big_file_path") && output_row("rendered_big_file_path")->text(0) == QStringLiteral("渲染图大文件路径"));
    inspect->setChecked(true);
    auto* compare = control<QToolButton>(window,"flowImageComparison");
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
    inspect->setChecked(false);
    QVERIFY(scene.edit_draft("关闭结果图输出",[&](Solution& draft) -> Result<std::monostate> {
        auto& nodes = draft.workflows.front().nodes;
        set_source_value(*std::ranges::find(nodes,output,&Node::id),"output_enabled",ConfigValue::boolean(false));
        return std::monostate{};
    }));
    QTRY_VERIFY(start->isEnabled());
    start->trigger();
    QTRY_VERIFY_WITH_TIMEOUT(controller->can_start() && controller->runs().size() == 2 && !panel->frame(),10000);
    inspect->setChecked(true);
    QTRY_VERIFY(left_view->frame() && !right_view->frame());
    QCOMPARE(left->currentIndex(),channel_index(left,source));
    QCOMPARE(right->currentIndex(),channel_index(right,output));
    history->browse_run(first);
    QTRY_VERIFY(left_view->frame() && *left_view->frame() == first_left && right_view->frame() && *right_view->frame() == pixels);
    QCOMPARE(controller->runs().size(),2U);
    auto* single = control<QToolButton>(window,"exitFlowComparison");
    QVERIFY(single->isVisible());
    single->click();
    QVERIFY(control<QComboBox>(window,"flowImageChannel")->isVisible());
    inspect->setChecked(false);
    QTRY_VERIFY(panel->frame() && *panel->frame() == pixels);
    control<QToolButton>(*strip, "firstSourceImage")->click();
    QVERIFY(!window.file_busy() && panel->frame() && *panel->frame() == pixels);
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

void NodeUiTests::canvas_status_follows_execution() try
{
    QTemporaryDir scratch;
    QVERIFY(scratch.isValid());
    const fs::path package{scratch.path().toStdU16String()};
    const auto sample = fs::path(VISIONPRO_SAMPLES_DIRECTORY) / "image-binarization";
    for (const auto file : {"solution.json", "gray-levels.png"}) { QVERIFY(fs::copy_file(sample / file, package / file)); }
    const auto registry = take(app::make_production_tool_registry());
    const auto document = take(infrastructure::load_solution(package, registry));
    const auto& flow = document.solution().workflows.front();
    const auto source = flow.nodes.front().id;
    const auto output = flow.nodes.back().id;
    EditorWindow window(document.solution(), registry);
    window.resize(1440, 900);
    window.show();
    window.open_document(package);
    QTRY_VERIFY_WITH_TIMEOUT(!window.file_busy(), 10000);
    auto* canvas = control<QGraphicsView>(window, "workflowCanvas");
    auto& scene = dynamic_cast<ControlScene&>(*canvas->scene());
    const auto& graph = static_cast<const ControlGraphModel&>(scene.graphModel());
    const auto status = [&](NodeId node) { return scene.node_badge(graph.canvas_id(node)).status; };
    const auto tile = [&](NodeId node) {
        QImage image(120, 34, QImage::Format_ARGB32_Premultiplied);
        image.fill(Qt::transparent);
        QPainter painter(&image);
        scene.nodePainter().paint(&painter, *scene.nodeGraphicsObject(graph.canvas_id(node)));
        painter.end();
        return image.pixelColor(4, 15);
    };
    auto* controller = window.findChild<RunController*>();
    auto* stats = control<QLabel>(window, "workspaceStats");
    auto* strip = control<ImageSourceStrip>(window, "imageSourceStrip");
    auto* rows = control<QListWidget>(*strip, "imageSourceThumbnails");
    auto* image = control<ImagePanel>(window, "imagePanel");
    auto* toolbar = control<QWidget>(*image, "imageControls");
    auto* surface = control<QDockWidget>(window, "imagesDock")->widget();
    const auto check_layout = [&] {
        QTRY_VERIFY(toolbar->isVisible());
        QTRY_COMPARE(toolbar->mapTo(surface, QPoint{}).y(), 0);
        QCOMPARE(toolbar->grab(QRect(2, 2, 1, 1)).toImage().pixelColor(0, 0), QColor(0x3b3e41));
    };
    const auto shots = qEnvironmentVariable("VISIONPRO_WORKSPACE_SCREENSHOTS");
    const auto capture = [&](const QString& name) {
        if (shots.isEmpty()) { return; }
        QCoreApplication::processEvents();
        QVERIFY(QDir().mkpath(shots) && window.grab().save(QDir(shots).filePath("status-" + name + ".png")));
    };
    const auto select = [&](NodeId node) {
        QTest::mouseClick(canvas->viewport(), Qt::LeftButton, {}, node_position(*canvas, node));
        QTRY_VERIFY(scene.selected_nodes() == std::vector<NodeId>{node});
    };
    const auto pick = [&](int row) {
        QTRY_VERIFY(rows->isVisible() && rows->isEnabled() && rows->count() == 2);
        const auto runs = controller->runs().size();
        QTest::mouseClick(rows->viewport(), Qt::LeftButton, {}, rows->visualItemRect(rows->item(row)).center());
        QTRY_VERIFY_WITH_TIMEOUT(controller->can_start() && controller->runs().size() == runs + 1, 10000);
        QCOMPARE(take(controller->runs().back().inspect()).nodes.size(), 1U);
    };

    canvas->centerOn(scene.nodeGraphicsObject(graph.canvas_id(flow.nodes.at(1).id)));
    select(source);
    QTRY_COMPARE(rows->count(), 1);
    QImage unsupported(32, 24, QImage::Format_Grayscale16);
    unsupported.fill(Qt::gray);
    const auto path = scratch.filePath("mono16.png");
    QVERIFY(unsupported.save(path));
    strip->add_files({path});
    QTRY_COMPARE(rows->count(), 2);
    check_layout();
    for (const auto& node : flow.nodes) {
        QCOMPARE(status(node.id), ExecutionStatus::Pending);
        QVERIFY(tile(node.id).lightness() > 225);
    }
    capture("01-idle");
    pick(0);
    QTRY_COMPARE(status(source), ExecutionStatus::Succeeded);
    QCOMPARE(status(output), ExecutionStatus::Pending);
    QCOMPARE(tile(source), QColor(0x0bb945));
    const auto debug_stats = stats->text();
    QVERIFY(debug_stats.contains(QStringLiteral("隔离调试成功")));
    check_layout();
    capture("02-debug");
    const auto blank = node_position(*canvas, source) + QPoint(110, 40);
    QTest::mouseClick(canvas->viewport(), Qt::LeftButton, {}, blank);
    QTRY_VERIFY(scene.selected_nodes().empty());
    QCOMPARE(status(source), ExecutionStatus::Succeeded);
    QCOMPARE(stats->text(), debug_stats);
    QCOMPARE(tile(source), QColor(0x0bb945));
    capture("03-deselected");
    select(output);
    QCOMPARE(status(source), ExecutionStatus::Succeeded);
    QCOMPARE(status(output), ExecutionStatus::Pending);
    QCOMPARE(stats->text(), debug_stats);
    capture("04-other-node");

    auto* run = control<QAction>(window, "runWorkflow");
    QTRY_VERIFY(run->isEnabled());
    run->trigger();
    QTRY_VERIFY_WITH_TIMEOUT(controller->can_start() && controller->runs().size() == 2, 10000);
    for (const auto& node : flow.nodes) {
        QTRY_COMPARE(status(node.id), ExecutionStatus::Succeeded);
        QCOMPARE(tile(node.id), QColor(0x0bb945));
    }
    QVERIFY(!stats->text().contains(QStringLiteral("隔离调试")));
    const auto formal = controller->displayed_workflow(flow.id);
    QVERIFY(formal);
    capture("05-workflow");
    select(source);
    pick(1);
    QTRY_COMPARE(status(source), ExecutionStatus::Failed);
    QCOMPARE(status(output), ExecutionStatus::Succeeded);
    capture("06-debug-failed");
    select(output);
    QCOMPARE(status(source), ExecutionStatus::Failed);
    QCOMPARE(status(output), ExecutionStatus::Succeeded);
    QCOMPARE(tile(source), QColor(0xd62f28));
    QCOMPARE(tile(output), QColor(0x0bb945));
    QVERIFY(stats->text().contains(QStringLiteral("隔离调试失败")));
    const auto current = controller->displayed_workflow(flow.id);
    QVERIFY(current && current->identity() == formal->identity());
    capture("07-failure-retained");
    auto* history = window.findChild<ModuleHistoryPanel*>();
    select(source);
    auto* records = control<QTreeWidget>(*history, "moduleHistoryTable");
    QTRY_VERIFY(records->isVisible() && records->topLevelItemCount() == 3);
    const auto previous = records->visualItemRect(records->topLevelItem(1));
    QTest::mouseClick(records->viewport(), Qt::LeftButton, {}, previous.center());
    QTRY_VERIFY(!history->following_latest() && history->selected_run()
        && history->selected_run()->identity() == formal->identity() && history->selected_invocation());
    QTRY_COMPARE(status(source), ExecutionStatus::Succeeded);
    QTRY_VERIFY(image->frame());
    check_layout();
    capture("07a-history");
    QTest::keyClick(records, Qt::Key_Escape);
    QTRY_VERIFY(history->following_latest() && !image->frame());
    QTRY_COMPARE(status(source), ExecutionStatus::Failed);
    QCOMPARE(status(output), ExecutionStatus::Succeeded);
    check_layout();
    capture("07b-latest");
    QVERIFY(scene.reveal_node(output));
    QVERIFY(scene.edit_draft(QStringLiteral("修改名称"), [source](Solution& draft) -> Result<std::monostate> {
        auto& nodes = draft.workflows.front().nodes;
        std::ranges::find(nodes, source, &Node::id)->name = "源图像";
        return std::monostate{};
    }));
    QCOMPARE(status(source), ExecutionStatus::Failed);
    QCOMPARE(status(output), ExecutionStatus::Succeeded);
    QVERIFY(scene.reveal_node(source));
    QVERIFY(scene.edit_draft(QStringLiteral("调整输出参数"), [output](Solution& draft) -> Result<std::monostate> {
        auto& nodes = draft.workflows.front().nodes;
        set_source_value(*std::ranges::find(nodes, output, &Node::id), "output_enabled", ConfigValue::boolean(false));
        return std::monostate{};
    }));
    QCOMPARE(status(output), ExecutionStatus::Pending);
    QCOMPARE(status(source), ExecutionStatus::Failed);
    scene.undoStack().undo();
    QTRY_COMPARE(status(output), ExecutionStatus::Succeeded);
    QTRY_VERIFY(records->isVisible());
    const auto before_clear = stats->text();
    auto* results = open_result_menu(records->viewport(), {100, 8});
    QVERIFY(results && results->objectName() == "resultContextMenu");
    QVERIFY(history->following_latest());
    QCOMPARE(stats->text(), before_clear);
    QCOMPARE(status(source), ExecutionStatus::Failed);
    QStringList items;
    for (auto* action : results->actions()) {
        if (action->isVisible()) { items << (action->isSeparator() ? "|" : action->text()); }
    }
    QCOMPARE(items, QStringList({"清空", "保存…", "|", "跟随最新", "显示详情"}));
    auto* save = control<QAction>(*results, "saveResultRecords");
    QVERIFY(save->toolTip().contains("CSV"));
    capture_context_menu(window, "phase2-records");
    {
        const auto native = QApplication::testAttribute(Qt::AA_DontUseNativeDialogs);
        QApplication::setAttribute(Qt::AA_DontUseNativeDialogs);
        const auto restore = qScopeGuard([native] { QApplication::setAttribute(Qt::AA_DontUseNativeDialogs, native); });
        QTest::mouseClick(results, Qt::LeftButton, {}, results->actionGeometry(save).center());
        auto* save_dialog = qobject_cast<QFileDialog*>(QApplication::activeModalWidget());
        QVERIFY(save_dialog && save_dialog->defaultSuffix() == "csv");
        save_dialog->reject();
        QVERIFY(!history->retained_runs().empty() && history->following_latest());
    }
    QCOMPARE(open_result_menu(records->viewport(), records->viewport()->rect().center()), results);
    QVERIFY(history->following_latest());
    auto* clear = control<QAction>(*results, "clearResultRecords");
    QTest::mouseClick(results, Qt::LeftButton, {}, results->actionGeometry(clear).center());
    QTRY_VERIFY(history->retained_runs().empty());
    QCOMPARE(status(source), ExecutionStatus::Failed);
    QCOMPARE(status(output), ExecutionStatus::Succeeded);
    QCOMPARE(stats->text(), before_clear);
    QVERIFY(QFile::exists(scratch.filePath("gray-levels.png")));
    QCOMPARE(controller->runs().size(), 3u);
    control<QAction>(window, "clearSolutionResults")->trigger();
    for (const auto& node : flow.nodes) { QCOMPARE(status(node.id), ExecutionStatus::Pending); }
    QCOMPARE(stats->text(), QStringLiteral("等待运行"));
    capture("08-cleared");
}
catch (const std::exception& error) { QFAIL(error.what()); }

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
    auto* controller = window.findChild<RunController*>();
    QTRY_VERIFY_WITH_TIMEOUT(controller->can_start() && controller->runs().size() == 1, 10000);
    const auto exported = take(controller->runs().front().public_result());
    const auto entry = std::ranges::find(exported.outputs, vertex_x, &OutputSlot::id);
    QVERIFY(entry != exported.outputs.end());
    const auto* scalar = std::get_if<DataValue>(&entry->content);
    QVERIFY(scalar && scalar->as_float64());
    QCOMPARE(*scalar->as_float64(), 6.5);

    show_module_results(window);
    auto* tree = control<QTreeWidget>(window, "moduleOutputTree");
    QTreeWidgetItem* mask_row = nullptr;
    for (QTreeWidgetItemIterator it(tree); *it; ++it) {
        if ((*it)->data(0, Qt::UserRole).toString() == "roi_mask") { mask_row = *it; break; }
    }
    QVERIFY(mask_row);
    QVERIFY(mask_row->toolTip(1).contains(QStringLiteral("Raster mask")));
    QVERIFY(mask_row->toolTip(1).contains(QStringLiteral("预览此输出")));
    auto* records = control<QTreeWidget>(window, "moduleHistoryTable");
    QTRY_VERIFY(records->topLevelItemCount() > 0);
    const auto summary = records->topLevelItem(0)->toolTip(2);
    QVERIFY(summary.contains(QStringLiteral("roi_mask = Raster mask")));
    QVERIFY(summary.contains(QStringLiteral("effective_roi = ROI ")));
    QVERIFY(summary.contains(QStringLiteral("另有 ")));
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
    QCOMPARE(vertex->child(0)->text(1).toDouble(), 6.5);
    QCOMPARE(vertex->child(1)->text(0), QStringLiteral("多边形点Y"));
    QCOMPARE(vertex->child(1)->text(1).toDouble(), 2.25);

    // Keep the properties window on the threshold while browsing a different canvas node.
    control<QAction>(window, "showProperties")->trigger();
    auto* dialog = visible_properties(window);
    QVERIFY(dialog);
    auto* preview = control<ImagePanel>(*dialog, "modulePreviewImage");
    QTRY_VERIFY(preview->frame());
    const auto original_width = preview->frame()->width();
    const auto first = controller->runs().front();
    auto* history = window.findChild<ModuleHistoryPanel*>();
    history->browse_run(first);
    QVERIFY(scene.reveal_node(flow.nodes.front().id));
    const auto path_to_image = scratch.filePath("debug.png");
    QImage debug_image(310, 170, QImage::Format_Grayscale8);
    debug_image.fill(Qt::white);
    QVERIFY(debug_image.save(path_to_image));
    bool supplied = false;
    bool requested_mask = false;
    QTimer interaction;
    interaction.setSingleShot(true);
    connect(&interaction, &QTimer::timeout, dialog, [&] {
        auto* inputs = qobject_cast<QDialog*>(QApplication::activeModalWidget());
        if (!inputs) { return; }
        requested_mask = inputs->findChild<QLineEdit*>("runInputFile.mask_source") != nullptr;
        auto* file = inputs->findChild<QLineEdit*>("runInputFile.image");
        if (!file || requested_mask) { inputs->reject(); return; }
        file->setText(path_to_image);
        inputs->findChild<QDialogButtonBox*>()->button(QDialogButtonBox::Ok)->click();
        supplied = inputs->result() == QDialog::Accepted;
        if (!supplied) { inputs->reject(); }
    });
    interaction.start(0);
    control<QPushButton>(*dialog, "debugConfiguredNode")->click();
    QVERIFY(!requested_mask);
    QVERIFY(supplied);
    QTRY_VERIFY_WITH_TIMEOUT(controller->can_start() && controller->runs().size() == 2, 10000);
    const auto debug = controller->runs().back();
    QCOMPARE(take(debug.inspect()).status, ExecutionStatus::Succeeded);
    QVERIFY(!history->following_latest() && history->selected_run()->identity() == first.identity());
    QVERIFY(preview->frame() && preview->frame()->width() == original_width);
    auto* status = control<QLabel>(*dialog, "configuredRunStatus");
    QVERIFY(status->text().contains(QStringLiteral("第 %1 轮").arg(first.identity().run.value())));
    control<QCheckBox>(window, "followLatest")->setChecked(true);
    QTRY_VERIFY(preview->frame() && preview->frame()->width() == 310);
    QVERIFY(control<QLabel>(*dialog, "blobInputFormat")->text().contains(QStringLiteral("310 × 170")));
    QVERIFY(status->text().contains(QStringLiteral("第 %1 轮").arg(debug.identity().run.value())));
    QCOMPARE(history->selected_run()->identity(), first.identity());
    QVERIFY(scene.reveal_node(node->id));
    QTRY_VERIFY(history->selected_run() && history->selected_run()->identity() == debug.identity());
    QVERIFY(history->selected_invocation() && history->selected_invocation()->node == node->id);
    const auto current = take(debug.lookup(*history->selected_invocation()));
    QVERIFY(current);
    const auto thumbnail = take(workspace_thumbnail(debug,
        {current->data().identity, {}, QStringLiteral("实际输入"), false}, window.draft()));
    QCOMPARE(thumbnail.size(), debug_image.size().scaled({80, 48}, Qt::KeepAspectRatio));
    QCOMPARE(thumbnail.pixelColor(0, 0), QColor(Qt::white));
    history->browse_run(first);
    QTRY_VERIFY(preview->frame() && preview->frame()->width() == original_width);
    QVERIFY(!control<QLabel>(*dialog, "blobInputFormat")->text().contains(QStringLiteral("310 × 170")));

    controller->set_limits(0, controller->observation_capacity());
    QVERIFY(!history->selected_run() && !history->following_latest());
    history->set_following(true);
    QVERIFY(scene.reveal_node(flow.nodes.front().id));
    QTRY_VERIFY(history->selected_run() && history->selected_run()->identity() == first.identity());
    QTRY_VERIFY(preview->frame() && preview->frame()->width() == 310);
    QVERIFY(status->text().contains(QStringLiteral("第 %1 轮").arg(debug.identity().run.value())));
    QVERIFY(history->retained_runs().empty());
    QVERIFY(scene.reveal_node(node->id));
    QTRY_VERIFY(history->selected_run() && history->selected_run()->identity() == debug.identity());
    QCOMPARE(control<QTreeWidget>(window, "moduleHistoryTable")->topLevelItemCount(), 0);
}

namespace {
class DirectoryRequests final : public QObject {
    Q_OBJECT
public:
    QList<QUrl> urls;
    Q_INVOKABLE void record(const QUrl& url) { urls.push_back(url); }
};

struct SequenceEditor {
    QTemporaryDir pictures;
    QTemporaryDir package;
    QStringList paths;
    EditorWindow window{Solution{fixture_id<SolutionId>("6172"), "图像清单", infrastructure::solution_format_version, 1,
        {{inspection_id, "取像流程", {source_key<SchemaId>("test.image.source"), 1}}}}, take(app::make_production_tool_registry())};
    ImageSourceStrip* strip = control<ImageSourceStrip>(window, "imageSourceStrip");
    QListWidget* rows = control<QListWidget>(*strip, "imageSourceThumbnails");

    ControlScene& scene() { return dynamic_cast<ControlScene&>(*control<QGraphicsView>(window, "workflowCanvas")->scene()); }
    const Node& source() const { return window.draft().workflows.front().nodes.front(); }
    const ImageSequenceResource& sequence(std::size_t flow = 0) const {
        const auto& resources = window.draft().resources;
        const auto& node = window.draft().workflows.at(flow).nodes.at(0);
        const auto it = std::ranges::find(resources, node.resources.at(0).resource.id, &ResourceDefinition::id);
        if (it == resources.end()) { throw std::runtime_error("Missing sequence resource"); }
        return std::get<ImageSequenceResource>(it->location);
    }
    // Loaded documents may still define a non-zero start. No toolbar command sets it.
    void configure_start() {
        const auto index = static_cast<std::size_t>(rows->currentRow());
        QVERIFY(scene().edit_draft("配置清单起点", [index](Solution& draft) -> Result<std::monostate> {
            std::get<ImageSequenceResource>(draft.resources.front().location).initial_index = index;
            return std::monostate{};
        }));
    }
    void remove_row(int row) {
        rows->scrollToItem(rows->item(row));
        const auto point = rows->visualItemRect(rows->item(row)).topRight() + QPoint(-11, 11);
        QTest::mouseMove(rows->viewport(), point);
        QTest::mouseClick(rows->viewport(), Qt::LeftButton, {}, point);
    }
    void clear_list() { control<QPushButton>(*strip, "clearSourceImages")->click(); }
    void preview(int row) {
        rows->setCurrentRow(row);
        emit rows->itemClicked(rows->item(row));
    }
    SequenceEditor() {
        window.show();
        if (!pictures.isValid() || !package.isValid() ||
            !scene().add_tool(source_key<ToolTypeId>("visionpro.image.source"), QPointF(100, 90))) {
            throw std::runtime_error("Could not prepare the image source");
        }
        for (int i = 0; i < 3; ++i) {
            QImage image(9 + i, 6, QImage::Format_Grayscale8);
            image.fill(QColor(40 + i, 40 + i, 40 + i));
            paths << pictures.filePath(QStringLiteral("sample-%1.png").arg(i));
            if (!image.save(paths.back())) { throw std::runtime_error("Could not write a sample image"); }
        }
        strip->add_files(paths);
    }
};
} // namespace

void NodeUiTests::image_source_thumbnail_menu() try
{
    DirectoryRequests opened;
    QDesktopServices::setUrlHandler("file", &opened, "record");
    const auto cleanup = qScopeGuard([] { QDesktopServices::unsetUrlHandler("file"); });
    SequenceEditor editor;
    editor.window.resize(1500, 850);
    auto* rows = editor.rows;
    auto* viewport = rows->viewport();
    QTRY_COMPARE(rows->count(), 3);
    editor.clear_list();
    QTRY_COMPARE(rows->count(), 0);
    const auto folder = editor.pictures.filePath("第二批 样品");
    QVERIFY(QDir().mkpath(folder));
    QStringList files;
    for (int i = 0; i < 5; ++i) {
        QImage image(320, 200, QImage::Format_RGB32);
        image.fill(QColor("#36414d"));
        QPainter paint(&image);
        paint.setRenderHint(QPainter::Antialiasing);
        paint.setPen(QPen(QColor("#b7cad9"), 24));
        paint.drawEllipse(QPoint(140 + i * 10, 100), 52 + i, 52 + i);
        paint.end();
        const auto name = QString("工件 %1.png").arg(i == 4 ? 2 : i + 1);
        files << (i == 4 ? QDir(folder).filePath(name) : editor.pictures.filePath(name));
        QVERIFY(image.save(files.back()));
    }
    editor.strip->add_files(files);
    QTRY_COMPARE(rows->count(), 5);
    QTRY_VERIFY(!rows->item(4)->icon().isNull());
    QCOMPARE(rows->item(1)->text(), rows->item(4)->text());
    auto* range = control<QComboBox>(*editor.strip, "imageSourceRange");
    range->setCurrentIndex(1);
    emit range->activated(1);
    QTRY_VERIFY(rows->property("showChecks").toBool());
    const auto rect = [rows](int row) { return rows->visualItemRect(rows->item(row)); };
    QTest::mouseClick(viewport, Qt::LeftButton, {}, rect(1).center());
    auto* controller = editor.window.findChild<RunController*>();
    auto* history = editor.window.findChild<ModuleHistoryPanel*>();
    auto* count = control<QLabel>(*editor.strip, "imageSourceCount");
    QTRY_VERIFY(controller->can_start() && controller->runs().size() == 1 && history->selected_run() && rows->isEnabled());
    QCOMPARE(count->text(), QString("图像源 (2/5)"));
    const auto identity = history->selected_run()->identity();
    const auto stats = history->statistics_text();
    const auto undo = editor.scene().undoStack().index();
    QSignalSpy picked(editor.strip, &ImageSourceStrip::preview_requested);
    QSignalSpy changed(rows, &QListWidget::currentRowChanged);
    QSignalSpy notices(editor.strip, &ImageSourceStrip::notice);
    const auto popup = [](QPoint point, QWidget* view) {
        QTest::mouseClick(view, Qt::RightButton, {}, point);
        return qobject_cast<QMenu*>(QApplication::activePopupWidget());
    };
    const auto choose = [](QMenu* menu) {
        QTest::mouseClick(menu, Qt::LeftButton, {}, menu->actionGeometry(menu->actions().first()).center());
    };
    QVERIFY(viewport->rect().contains(rect(4).center()));
    QTest::mousePress(viewport, Qt::RightButton, {}, rect(4).center());
    QCOMPARE(rows->currentRow(), 1);
    QTest::mouseRelease(viewport, Qt::RightButton, {}, rect(4).center());
    auto* menu = qobject_cast<QMenu*>(QApplication::activePopupWidget());
    QVERIFY(menu && menu->objectName() == "sourceThumbnailMenu");
    QContextMenuEvent context(QContextMenuEvent::Mouse, rect(4).center(), viewport->mapToGlobal(rect(4).center()));
    QApplication::sendEvent(viewport, &context);
    QCOMPARE(QApplication::activePopupWidget(), menu);
    QCOMPARE(menu->actions().size(), 1);
    auto* open = menu->actions().front();
    QCOMPARE(open->text(), QString("打开文件所在目录"));
    QVERIFY(open->isEnabled());
    menu->setActiveAction(open);
    capture_context_menu(editor.window, "phase2-thumbnail");
    choose(menu);
    QCOMPARE(opened.urls, QList<QUrl>{QUrl::fromLocalFile(folder)});
    for (const auto overlay : {rect(4).topLeft() + QPoint(11, 11), rect(4).topRight() + QPoint(-11, 11)}) {
        menu = popup(overlay, viewport);
        QVERIFY(menu);
        QTest::keyClick(menu, Qt::Key_Escape);
    }
    const QPoint blank(viewport->width() - 4, 12);
    QVERIFY(!rows->itemAt(blank));
    QVERIFY(!popup(blank, viewport));
    QCOMPARE(rows->currentRow(), 1);
    QCOMPARE(rows->count(), 5);
    QCOMPARE(rows->item(4)->checkState(), Qt::Checked);
    QCOMPARE(count->text(), QString("图像源 (2/5)"));
    QCOMPARE(editor.scene().undoStack().index(), undo);
    QVERIFY(changed.isEmpty() && picked.isEmpty() && notices.isEmpty());
    QCOMPARE(controller->runs().size(), 1u);
    QVERIFY(history->selected_run() && history->selected_run()->identity() == identity);
    QCOMPARE(history->statistics_text(), stats);

    // Resolve embedded files against the reopened solution rather than import_paths or the displayed name.
    auto draft = editor.window.draft();
    const auto node = editor.source().id;
    set_source_value(draft.workflows.front().nodes.front(), "embed_images", ConfigValue::boolean(true));
    const auto root = fs::path(editor.package.path().toStdU16String());
    take(infrastructure::write_new_solution(root, draft));
    editor.window.open_document(root);
    QTRY_VERIFY(!editor.window.file_busy());
    QVERIFY(editor.scene().reveal_node(node));
    QTRY_COMPARE(rows->count(), 5);
    const auto stored = std::get<std::vector<ResourcePath>>(editor.sequence().selection).at(4);
    QCOMPARE(stored.base, PathBase::SolutionDirectory);
    const auto managed = editor.package.filePath(QString::fromStdString(stored.path));
    menu = popup(rect(4).center(), viewport);
    QVERIFY(menu);
    choose(menu);
    QCOMPARE(opened.urls.size(), 2);
    QVERIFY(opened.urls.back().isLocalFile());
    QVERIFY(fs::equivalent(fs::path(opened.urls.back().toLocalFile().toStdU16String()),
        fs::path(managed.toStdU16String()).parent_path()));
    menu = popup(rect(4).center(), viewport);
    QVERIFY(menu && menu->actions().front()->isEnabled());
    QVERIFY(QFile::remove(managed));
    notices.clear();
    choose(menu);
    QVERIFY(!notices.isEmpty() && notices.back().front().toString().contains(QFileInfo(managed).fileName()));
    menu = popup(rect(4).center(), viewport);
    QVERIFY(menu && !menu->actions().front()->isEnabled());
    QTest::keyClick(menu, Qt::Key_Escape);

    // A watched folder can replace a row while the popup is open, without any draft revision.
    QVERIFY(editor.scene().edit_draft("订阅图像目录", [&](Solution& candidate) -> Result<std::monostate> {
        auto& source = candidate.workflows.front().nodes.front();
        set_source_value(source, "subscribe_folder", ConfigValue::boolean(true));
        set_source_value(source, "refresh_thumbnails", ConfigValue::boolean(true));
        set_source_value(source, "folder_path", take(ConfigValue::string(folder.toStdString())));
        return std::monostate{};
    }));
    QTRY_COMPARE(rows->count(), 1);
    menu = popup(rect(0).center(), viewport);
    QVERIFY(menu && menu->actions().front()->isEnabled());
    QPointer<QAction> stale = menu->actions().front();
    QVERIFY(QFile::copy(files.front(), QDir(folder).filePath("000.png")));
    QTRY_COMPARE(rows->count(), 2);
    QVERIFY(stale);
    stale->trigger();
    menu->close();
    QCOMPARE(opened.urls.size(), 2);
    QVERIFY(picked.isEmpty());
}
catch (const std::exception& error) { QFAIL(error.what()); }

void NodeUiTests::source_dynamic_result_fields()
{
    SequenceEditor editor;
    auto& window = editor.window;
    show_module_results(window);
    QTRY_VERIFY(mapping_button(window, "image_width"));
    QVERIFY(!mapping_button(window, "gray_image_width"));
    QVERIFY(!mapping_button(window, "image_1_width"));
    const auto registry = take(app::make_production_tool_registry());
    const auto* descriptor = registry.find_descriptor(source_key<ToolTypeId>("visionpro.image.source"));
    QVERIFY(descriptor);
    const auto decode = std::ranges::find(descriptor->parameters, source_key<ParameterId>("decode_mode"), &ParameterDescriptor::id);
    QVERIFY(decode != descriptor->parameters.end());
    const auto change = [&](bool gray) {
        return editor.scene().edit_draft("切换灰度结果", [&](Solution& draft) -> Result<std::monostate> {
            auto& node = draft.workflows.front().nodes.front();
            set_source_value(node, "decode_mode", take(ConfigValue::enumeration(decode->type, source_key<EnumMemberId>("RGB24"))));
            set_source_value(node, "output_mono8", ConfigValue::boolean(gray));
            return std::monostate{};
        });
    };
    auto* outputs = control<QTreeWidget>(window, "moduleOutputTree");
    auto* viewport = outputs->viewport();
    auto* root = outputs->topLevelItem(0);
    QVERIFY(root && root->childCount() >= 2);
    auto* image = root->child(1);
    image->setExpanded(true);
    auto* width = image->child(1);
    QVERIFY(width && width->data(0, Qt::UserRole) == "image_width");
    outputs->setCurrentItem(image);
    outputs->setFocus();
    QTRY_VERIFY(outputs->hasFocus());
    const auto point = [outputs](QTreeWidgetItem* row) {
        auto pos = outputs->visualItemRect(row).center();
        pos.setX(110);
        return pos;
    };
    QVERIFY(viewport->rect().contains(point(width)));
    auto* menu = open_result_menu(viewport, point(width));
    QVERIFY(menu && menu->objectName() == "outputContextMenu");
    QCOMPARE(outputs->currentItem(), image);
    QCOMPARE(menu->actions().size(), 1);
    auto* copy = menu->actions().first();
    QCOMPARE(copy->text(), QStringLiteral("复制字段路径"));
    capture_context_menu(window, "phase2-output");
    QTest::mouseClick(menu, Qt::LeftButton, {}, menu->actionGeometry(copy).center());
    QCOMPARE(QApplication::clipboard()->text(), "image_width");
    outputs->setFocus();
    QTest::keyClick(outputs, Qt::Key_C, Qt::ControlModifier);
    QCOMPARE(QApplication::clipboard()->text(), "image");
    QVERIFY(!open_result_menu(viewport, point(root)));
    root->setExpanded(false);
    const QPoint blank(100, viewport->height() - 4);
    QVERIFY(!outputs->itemAt(blank));
    QVERIFY(!open_result_menu(viewport, blank));
    root->setExpanded(true);
    menu = open_result_menu(viewport, point(width));
    QVERIFY(menu);
    QPointer<QAction> stale = menu->actions().first();
    QVERIFY(change(true));
    QTRY_VERIFY(mapping_button(window, "gray_image_width"));
    QVERIFY(!QApplication::activePopupWidget());
    if (stale) { stale->trigger(); }
    QCOMPARE(QApplication::clipboard()->text(), "image");
    const auto gray_width = fixture_id<VariableId>("6190");
    QVERIFY(editor.scene().edit_draft("定义灰度宽度", [&](Solution& draft) -> Result<std::monostate> {
        draft.variables.push_back({gray_width, "灰度宽度", DataType::integer(), ConfigValue::integer(0)});
        return std::monostate{};
    }));
    QTRY_VERIFY(mapping_button(window, "gray_image_width"));
    QVERIFY(edit_mapping(window, "gray_image_width", VariableScope::Global, QString::fromStdString(gray_width.to_string())));
    QTRY_COMPARE(editor.source().result_variables.size(), 1U);
    QVERIFY(change(false));
    QTRY_VERIFY(mapping_button(window, "gray_image_width"));
    QVERIFY(!mapping_button(window, "gray_image_height"));
    QVERIFY(edit_mapping(window, "gray_image_width", VariableScope::Global, {}, {},
        [](const auto& scopes, const auto& choices) { return !scopes.isEnabled() && choices.count() == 1; }));
    QTRY_VERIFY(editor.source().result_variables.empty());
    QTRY_VERIFY(!mapping_button(window, "gray_image_width"));
    QVERIFY(mapping_button(window, "image_width"));
}

void NodeUiTests::image_source_sequence_edits() try
{
    SequenceEditor editor;
    QTRY_COMPARE(editor.rows->count(), 3);
    auto* image = control<ImagePanel>(editor.window, "imagePanel");
    auto* previous = control<QToolButton>(*image, "viewportPreviousImage");
    auto* next = control<QToolButton>(*image, "viewportNextImage");
    QTRY_VERIFY(next->isVisible() && next->isEnabled());
    QVERIFY(!previous->isEnabled());
    next->click();
    QCOMPARE(editor.rows->currentRow(), 1);
    const auto* count = control<QLabel>(*editor.strip, "imageSourceCount");
    QCOMPARE(count->text(), QStringLiteral("图像源 (2/3)"));
    QVERIFY(!editor.strip->findChild<QToolButton*>("imageSourceOptions"));
    next->click();
    QCOMPARE(editor.rows->currentRow(), 2);
    QVERIFY(!next->isEnabled());
    previous->click();
    previous->click();
    QCOMPARE(editor.rows->currentRow(), 0);
    QTRY_VERIFY(!editor.window.file_busy() && image->frame() && image->frame()->width() == 9);
    QCOMPARE(editor.sequence().initial_index, 0u);
    QVERIFY(editor.scene().edit_draft("清单策略", [](Solution& draft) -> Result<std::monostate> {
        auto& sequence = std::get<ImageSequenceResource>(draft.resources.front().location);
        sequence.advance = SequenceAdvance::ExplicitCommand;
        sequence.repeat = SequenceRepeat::Stop;
        sequence.missing = SequenceMissing::Skip;
        sequence.trigger = SequenceTrigger::External;
        return std::monostate{};
    }));
    editor.rows->item(1)->setCheckState(Qt::Unchecked);
    editor.rows->setCurrentRow(1);
    editor.strip->add_files({editor.paths.front()});
    QTRY_COMPARE(editor.rows->count(), 4);
    QCOMPARE(editor.sequence().initial_index, 0u);
    QCOMPARE(editor.sequence().advance, SequenceAdvance::ExplicitCommand);
    QCOMPARE(editor.sequence().repeat, SequenceRepeat::Stop);
    QCOMPARE(editor.sequence().missing, SequenceMissing::Skip);
    QCOMPARE(editor.sequence().trigger, SequenceTrigger::External);
    editor.rows->setCurrentRow(2);
    editor.configure_start();
    QCOMPARE(editor.sequence().initial_index, 2u);
    QTRY_COMPARE(count->text(), QStringLiteral("图像源 (3/4)"));
    editor.rows->setCurrentRow(0);
    editor.remove_row(editor.rows->currentRow());
    QTRY_COMPARE(editor.rows->count(), 3);
    QCOMPARE(editor.sequence().initial_index, 1u);
    QCOMPARE(editor.rows->item(0)->checkState(), Qt::Unchecked);
    QCOMPARE(editor.rows->item(1)->checkState(), Qt::Checked);
    editor.rows->setCurrentRow(1);
    editor.remove_row(editor.rows->currentRow());
    QTRY_COMPARE(editor.rows->count(), 2);
    QCOMPARE(editor.sequence().initial_index, 1u);
    QCOMPARE(editor.rows->item(1)->text(), QStringLiteral("sample-0.png"));
    editor.rows->setCurrentRow(1);
    editor.remove_row(editor.rows->currentRow());
    QTRY_COMPARE(editor.rows->count(), 1);
    QCOMPARE(editor.sequence().initial_index, 0u);
    editor.clear_list();
    QTRY_VERIFY(editor.source().resources.empty());
    QVERIFY(editor.window.draft().resources.empty());
    control<QAction>(editor.window, "undoDraft")->trigger();
    QTRY_COMPARE(editor.rows->count(), 1);
    QCOMPARE(editor.sequence().missing, SequenceMissing::Skip);
    for (const auto& path : editor.paths) { QVERIFY(QFileInfo::exists(path)); }
    control<QAction>(editor.window, "redoDraft")->trigger();
    QTRY_COMPARE(editor.rows->count(), 0);
    editor.strip->add_files(editor.paths);
    QTRY_COMPARE(editor.rows->count(), 3);
    const auto root = fs::path(editor.package.path().toStdU16String());
    take(infrastructure::write_new_solution(root, editor.window.draft()));
    const auto saved = take(infrastructure::load_solution(root, take(app::make_production_tool_registry())));
    QVERIFY(saved.solution().resources.empty());
    const auto* remembered = source_value(saved.solution().workflows.front().nodes.front(), "import_paths");
    QVERIFY(remembered && remembered->elements() && remembered->elements()->size() == 3);
    QCOMPARE(QString::fromStdString(*remembered->elements()->front().as_string()), QDir::cleanPath(editor.paths.front()));

    const auto shared_id = editor.source().resources.front().resource.id;
    const auto before = editor.sequence();
    QVERIFY(editor.scene().edit_draft("输入默认值引用清单", [](Solution& draft) -> Result<std::monostate> {
        auto& flow = draft.workflows.front();
        const auto ref = take(ConfigValue::resource_reference(flow.nodes.front().resources.front().resource));
        const auto list = take(ConfigValue::list(DataType::resource_reference(), {ref}));
        flow.interface.inputs.push_back({source_key<InputId>("series"), "清单", list.type(), false, list});
        return std::monostate{};
    }));
    editor.clear_list();
    QTRY_COMPARE(editor.rows->count(), 0);
    QCOMPARE(editor.window.draft().resources.size(), 1u);
    QCOMPARE(editor.window.draft().resources.front().id, shared_id);
    editor.scene().undoStack().undo();
    editor.scene().undoStack().undo();
    QTRY_COMPARE(editor.rows->count(), 3);
    QVERIFY(editor.scene().edit_draft("共享图像清单", [](Solution& draft) -> Result<std::monostate> {
        auto& flow = draft.workflows.front();
        auto other = flow.nodes.front();
        other.id = fixture_id<NodeId>("7824");
        other.name = "另一图像源";
        flow.nodes.push_back(std::move(other));
        return std::monostate{};
    }));
    QVERIFY(editor.scene().reveal_node(editor.source().id));
    editor.strip->add_files({editor.paths.front()});
    QTRY_COMPARE(editor.rows->count(), 4);
    QCOMPARE(editor.sequence().initial_index, 0u);
    QVERIFY(editor.source().resources.front().resource.id != shared_id);
    editor.clear_list();
    QTRY_COMPARE(editor.rows->count(), 0);
    QCOMPARE(editor.window.draft().resources.size(), 1u);
    QCOMPARE(editor.window.draft().workflows.front().nodes.back().resources.front().resource.id, shared_id);
    QVERIFY(std::get<ImageSequenceResource>(editor.window.draft().resources.front().location) == before);

    editor.window.open_document(root);
    QTRY_VERIFY(!editor.window.file_busy());
    const auto node = editor.source().id;
    QVERIFY(editor.scene().reveal_node(node));
    QTRY_COMPARE(editor.rows->count(), 0);
    QVERIFY(editor.source().resources.empty());
    editor.strip->add_files(editor.paths);
    QTRY_COMPARE(editor.rows->count(), 3);
    QVERIFY(editor.sequence().embedded_sha256.empty());
    QVERIFY(editor.scene().edit_draft("方案存图", [](Solution& draft) -> Result<std::monostate> {
        set_source_value(draft.workflows.front().nodes.front(), "embed_images", ConfigValue::boolean(true));
        return std::monostate{};
    }));
    editor.window.save_document();
    QTRY_VERIFY(!editor.window.file_busy());
    const auto reopened = take(infrastructure::load_solution(root, take(app::make_production_tool_registry())));
    const auto& embedded = std::get<ImageSequenceResource>(reopened.solution().resources.front().location);
    QCOMPARE(embedded.embedded_sha256.size(), 3u);
    QVERIFY(editor.sequence() == embedded);
    control<QAction>(editor.window, "undoDraft")->trigger();
    QTRY_VERIFY(editor.sequence().embedded_sha256.empty());
    QVERIFY(!source_flag(editor.source(), "embed_images"));
    control<QAction>(editor.window, "redoDraft")->trigger();
    QTRY_VERIFY(editor.sequence() == embedded);
    editor.rows->setCurrentRow(2);
    editor.configure_start();
    QCOMPARE(editor.sequence().initial_index, 2u);
    editor.window.save_document();
    QVERIFY(editor.window.file_busy());
    // Simulate a command arriving after the save snapshot and before its callback.
    editor.scene().undoStack().undo();
    QTRY_VERIFY(!editor.window.file_busy());
    QVERIFY(editor.sequence() == embedded);
    QVERIFY(!editor.scene().undoStack().isClean());
    const auto latest = take(infrastructure::load_solution(root, take(app::make_production_tool_registry())));
    QCOMPARE(std::get<ImageSequenceResource>(latest.solution().resources.front().location).initial_index, 2u);
}
catch (const std::exception& error) { QFAIL(error.what()); }

void NodeUiTests::image_source_embedded_edits() try
{
    SequenceEditor editor;
    QTRY_COMPARE(editor.rows->count(), 3);
    const auto node = editor.source().id;
    auto draft = editor.window.draft();
    auto& source = draft.workflows.front().nodes.front();
    set_source_value(source, "embed_images", ConfigValue::boolean(true));
    set_source_value(source, "source_names", take(ConfigValue::list(DataType::string(),
        {take(ConfigValue::string("A.png")), take(ConfigValue::string("B.png")), take(ConfigValue::string("C.png"))})));
    const auto root = fs::path(editor.package.path().toStdU16String());
    take(infrastructure::write_new_solution(root, draft));
    editor.window.open_document(root);
    QTRY_VERIFY(!editor.window.file_busy());
    QVERIFY(editor.scene().reveal_node(node));
    QTRY_COMPARE(editor.rows->count(), 3);
    const auto original = editor.sequence();
    QCOMPARE(original.embedded_sha256.size(), 3u);
    editor.rows->setCurrentRow(1);
    editor.configure_start();
    auto expected = original;
    expected.initial_index = 1;
    QCOMPARE(editor.sequence().initial_index, 1u);
    QCOMPARE(editor.sequence().embedded_sha256, original.embedded_sha256);
    QVERIFY(editor.sequence() == expected);
    control<QAction>(editor.window, "runWorkflow")->trigger();
    auto* history = editor.window.findChild<ModuleHistoryPanel*>();
    QTRY_VERIFY_WITH_TIMEOUT(history->selected_invocation(), 10000);
    const auto record = take(history->selected_run()->lookup(*history->selected_invocation()));
    QVERIFY(record);
    const auto& output = std::get<DataValue>(record->output(source_key<OutputId>("image"))->content).as_image()->image;
    QCOMPARE(output.width(), 10u);
    QCOMPARE(take(output.row(0))[0], std::byte{41});
    QCOMPARE(*std::get<DataValue>(record->output(source_key<OutputId>("file_name"))->content).as_string(), std::string("B.png"));

    // The invocation can be visible before the workflow has released the strip.
    QTRY_VERIFY_WITH_TIMEOUT(control<QPushButton>(*editor.strip, "addSourceImages")->isEnabled(), 10000);
    QSignalSpy errors(editor.strip, &ImageSourceStrip::notice);
    const auto& files = std::get<std::vector<ResourcePath>>(original.selection);
    const auto first = editor.package.filePath(QString::fromStdString(files.front().path));
    QVERIFY(QFile::remove(first) && QFile::copy(editor.paths[1], first));
    editor.strip->add_files({editor.paths.front()});
    QTRY_VERIFY(!errors.isEmpty());
    QVERIFY(editor.sequence() == expected);
    QVERIFY(QFile::remove(first) && QFile::copy(editor.paths.front(), first));
    editor.strip->add_files({editor.paths.front()});
    QTRY_COMPARE(editor.rows->count(), 4);
    const auto appended = editor.sequence();
    QCOMPARE(appended.initial_index, 1u);
    QCOMPARE(appended.embedded_sha256.size(), 4u);
    QVERIFY(std::ranges::equal(files, std::get<std::vector<ResourcePath>>(appended.selection) | std::views::take(3)));
    QVERIFY(std::ranges::equal(original.embedded_sha256, appended.embedded_sha256 | std::views::take(3)));
    QCOMPARE(appended.embedded_sha256.back(), original.embedded_sha256.front());
    control<QAction>(editor.window, "undoDraft")->trigger();
    QTRY_VERIFY(editor.sequence() == expected);
    control<QAction>(editor.window, "redoDraft")->trigger();
    QTRY_VERIFY(editor.sequence() == appended);
    editor.rows->setCurrentRow(0);
    editor.remove_row(editor.rows->currentRow());
    QTRY_COMPARE(editor.rows->count(), 3);
    QCOMPARE(editor.rows->item(0)->text(), QStringLiteral("B.png"));
    QCOMPARE(editor.sequence().initial_index, 0u);
    QVERIFY(std::ranges::equal(editor.sequence().embedded_sha256, appended.embedded_sha256 | std::views::drop(1)));

    const auto folders = [&] { return QDir(editor.package.path()).entryList(QDir::Dirs | QDir::NoDotAndDotDot); };
    const auto before = folders();
    errors.clear();
    editor.strip->add_files({editor.paths.back(), editor.pictures.filePath("missing.png")});
    QTRY_VERIFY(!errors.isEmpty());
    QTRY_VERIFY(folders() == before);
    QCOMPARE(editor.rows->count(), 3);
    errors.clear();
    editor.strip->add_files({editor.paths.front()});
    editor.rows->setCurrentRow(1);
    editor.configure_start();
    QTRY_VERIFY(!errors.isEmpty());
    QTRY_VERIFY(folders() == before);
    QCOMPARE(editor.rows->count(), 3);
    QCOMPARE(editor.sequence().initial_index, 1u);
    const auto package = fs::path(editor.pictures.path().toStdU16String()) / "export";
    const auto exported = editor.sequence();
    editor.window.export_subgraph(package);
    QTRY_VERIFY(!editor.window.file_busy());
    QVERIFY(fs::exists(package / "subgraph.json"));
    errors.clear();
    editor.strip->add_files(QStringList(117, editor.paths.front()));
    QTRY_COMPARE_WITH_TIMEOUT(editor.rows->count(), 120, 15000);
    QCOMPARE(editor.sequence().embedded_sha256.size(), 120u);
    QVERIFY(errors.isEmpty());
    editor.strip->add_files({editor.paths.front()});
    QCOMPARE(errors.count(), 1);
    QCOMPARE(editor.rows->count(), 120);
    const auto registry = take(app::make_production_tool_registry());
    editor.window.save_document();
    QTRY_VERIFY_WITH_TIMEOUT(!editor.window.file_busy(), 15000);
    const auto saved = take(infrastructure::load_solution(root, registry));
    QVERIFY(std::get<ImageSequenceResource>(saved.solution().resources.front().location) == editor.sequence());

    editor.window.import_subgraph(package);
    QTRY_VERIFY(!editor.window.file_busy());
    QCOMPARE(editor.window.draft().workflows.size(), 2u);
    const auto imported = editor.window.draft().workflows.back().nodes.front().id;
    QVERIFY(editor.scene().reveal_node(imported));
    QTRY_COMPARE(editor.rows->count(), 3);
    QCOMPARE(editor.rows->item(0)->text(), QStringLiteral("B.png"));
    QCOMPARE(editor.sequence(1).embedded_sha256, exported.embedded_sha256);
    editor.strip->add_files({editor.paths.back()});
    QTRY_COMPARE(editor.rows->count(), 4);
    QCOMPARE(editor.sequence(1).initial_index, exported.initial_index);
    QCOMPARE(editor.sequence(1).embedded_sha256.size(), 4u);
    QCOMPARE(editor.sequence().embedded_sha256.size(), 120u);
}
catch (const std::exception& error) { QFAIL(error.what()); }

void NodeUiTests::image_source_latest_preview() try
{
    SequenceEditor editor;
    QTRY_COMPARE(editor.rows->count(), 3);
    auto* panel = control<ImagePanel>(editor.window, "imagePanel");
    auto* label = control<QLabel>(*panel, "imageProvenance");
    QVERIFY(editor.scene().edit_draft("图像原名", [](Solution& draft) -> Result<std::monostate> {
        set_source_value(draft.workflows.front().nodes.front(), "source_names", take(ConfigValue::list(DataType::string(),
            {take(ConfigValue::string("A.png")), take(ConfigValue::string("B.png")), take(ConfigValue::string(""))})));
        return std::monostate{};
    }));
    QTRY_COMPARE(editor.rows->item(1)->text(), QStringLiteral("B.png"));
    // Deliver all clicks before the event loop can consume the first decode.
    editor.preview(0);
    editor.preview(2);
    editor.preview(1);
    QTRY_VERIFY(panel->frame() && panel->frame()->width() == 10);
    auto* controller = editor.window.findChild<RunController*>();
    QTRY_VERIFY(controller->can_start() && controller->runs().size() == 3);
    const auto* history = editor.window.findChild<ModuleHistoryPanel*>();
    QVERIFY(history->selected_run() && history->selected_run()->identity() == controller->runs().back().identity());
    for (const auto& run : controller->runs()) {
        QVERIFY(std::holds_alternative<NodeTarget>(run.request().target()));
        QCOMPARE(run.request().trigger().kind, TriggerKind::Debug);
        QCOMPARE(take(run.inspect()).nodes.size(), 1u);
    }
    auto* name = control<QLabel>(*panel, "sourceImageName");
    QTRY_VERIFY(name->isVisible() && name->toolTip() == QStringLiteral("B.png"));
    QVERIFY(editor.scene().edit_draft("隐藏图像名称", [](Solution& draft) -> Result<std::monostate> {
        set_source_value(draft.workflows.front().nodes.front(), "show_name", ConfigValue::boolean(false));
        return std::monostate{};
    }));
    QTRY_VERIFY(!name->isVisible());
    editor.scene().undoStack().undo();
    QTRY_VERIFY(name->isVisible() && name->toolTip() == QStringLiteral("B.png"));
    QCOMPARE(controller->runs().size(), 3u);
    QCOMPARE(take(panel->frame()->row(0))[0], std::byte{41});
    QVERIFY(label->toolTip().contains(QStringLiteral("B.png")));
    QVERIFY(editor.scene().edit_draft("相同路径的不同条目", [](Solution& draft) -> Result<std::monostate> {
        auto& sequence = std::get<ImageSequenceResource>(draft.resources.front().location);
        auto& paths = std::get<std::vector<ResourcePath>>(sequence.selection);
        paths[1] = paths[0];
        return std::monostate{};
    }));
    editor.preview(0);
    editor.preview(1);
    QTRY_VERIFY(!editor.window.file_busy() && panel->frame() && panel->frame()->width() == 9);
    QVERIFY(label->toolTip().contains(QStringLiteral("B.png")));
    editor.scene().undoStack().undo();
    editor.preview(2);
    QTRY_VERIFY(panel->frame() && panel->frame()->width() == 11);
    QCOMPARE(editor.rows->item(2)->text(), QStringLiteral("sample-2.png"));
    QVERIFY(label->toolTip().contains(QStringLiteral("sample-2.png")));

    QVERIFY(editor.scene().edit_draft("订阅文件夹", [&](Solution& draft) -> Result<std::monostate> {
        auto& source = draft.workflows.front().nodes.front();
        set_source_value(source, "subscribe_folder", ConfigValue::boolean(true));
        set_source_value(source, "folder_path", take(ConfigValue::string(editor.pictures.path().toStdString())));
        return std::monostate{};
    }));
    QTRY_VERIFY(editor.rows->count() == 3 && editor.rows->item(0)->text() == QStringLiteral("sample-0.png"));
    editor.preview(0);
    QTRY_VERIFY(panel->frame() && panel->frame()->width() == 9);
    QVERIFY(label->toolTip().contains(QStringLiteral("sample-0.png")));
    editor.scene().undoStack().undo();
    QTRY_COMPARE(editor.rows->item(0)->text(), QStringLiteral("A.png"));
    control<QCheckBox>(*editor.strip, "imageSourceAutoNext")->click();
    QTRY_VERIFY(!source_flag(editor.source(), "auto_next", true));
    QVERIFY(QFile::remove(editor.paths[1]));
    editor.preview(1);
    editor.preview(0);
    QTRY_VERIFY(!editor.window.file_busy() && panel->frame() && label->toolTip().contains(QStringLiteral("A.png")));
    QVERIFY(!editor.window.statusBar()->currentMessage().contains(QStringLiteral("sample-1.png")));
    editor.preview(1);
    QTRY_VERIFY(!panel->frame() && editor.window.statusBar()->currentMessage().contains(QStringLiteral("sample-1.png")));
    QSignalSpy refused(controller, &RunController::operation_failed);
    auto* run = control<QAction>(editor.window, "runWorkflow");
    QTRY_VERIFY(controller->can_start() && run->isEnabled());
    const auto before_refusal = controller->runs().size();
    run->trigger();
    QTRY_COMPARE(refused.count(), 1);
    QCOMPARE(controller->runs().size(), before_refusal);
    QVERIFY(editor.window.statusBar()->currentMessage().contains(QStringLiteral("重新选择图片")));
    editor.preview(0);
    QTRY_VERIFY(panel->frame() && label->toolTip().contains(QStringLiteral("A.png")));
    editor.clear_list();
    QTRY_COMPARE(editor.rows->count(), 0);
    QTRY_VERIFY(!panel->frame() && !label->toolTip().contains(QStringLiteral("A.png")));
    editor.strip->add_files({editor.paths.front(), editor.paths.back()});
    QTRY_COMPARE(editor.rows->count(), 2);
    editor.preview(1);
    QTRY_VERIFY(panel->frame() && panel->frame()->width() == 11 && controller->can_start());
    const auto before_fixed = controller->runs().size();
    QTRY_VERIFY(run->isEnabled());
    run->trigger();
    QTRY_VERIFY(controller->can_start() && controller->runs().size() == before_fixed + 1);
    QCOMPARE(panel->frame()->width(), 11u);
    editor.remove_row(1);
    QTRY_COMPARE(editor.rows->count(), 1);
    QTRY_VERIFY(run->isEnabled());
    run->trigger();
    QTRY_COMPARE(refused.count(), 2);
    QCOMPARE(controller->runs().size(), before_fixed + 1);
    QVERIFY(editor.window.statusBar()->currentMessage().contains(QStringLiteral("重新选择图片")));

    // Automatic traversal may read the survivor, but its programmatic highlight is not a new pick.
    auto* automatic = control<QCheckBox>(*editor.strip, "imageSourceAutoNext");
    automatic->click();
    QTRY_VERIFY(automatic->isChecked() && run->isEnabled());
    run->trigger();
    QTRY_VERIFY(controller->can_start() && controller->runs().size() == before_fixed + 2);
    QTRY_VERIFY(panel->frame() && panel->frame()->width() == 9);
    automatic->click();
    QTRY_VERIFY(!automatic->isChecked() && run->isEnabled());
    run->trigger();
    QTRY_COMPARE(refused.count(), 3);
    QCOMPARE(controller->runs().size(), before_fixed + 2);

    // Picking the current first item again restores manual operation, exactly once.
    control<QToolButton>(*editor.strip, "firstSourceImage")->click();
    QTRY_VERIFY(controller->can_start() && controller->runs().size() == before_fixed + 3);
    QCOMPARE(controller->runs().back().request().trigger().kind, TriggerKind::Debug);
    QTRY_VERIFY(run->isEnabled());
    run->trigger();
    QTRY_VERIFY(controller->can_start() && controller->runs().size() == before_fixed + 4);
    QCOMPARE(controller->runs().back().request().trigger().kind, TriggerKind::Manual);
    QCOMPARE(take(controller->runs().back().inspect()).status, ExecutionStatus::Succeeded);
    QVERIFY(QFile::remove(editor.paths.front()));
    QTRY_VERIFY(run->isEnabled());
    run->trigger();
    QTRY_COMPARE(refused.count(), 4);
    QCOMPARE(controller->runs().size(), before_fixed + 4);
    QVERIFY(editor.window.statusBar()->currentMessage().contains(QStringLiteral("重新选择图片")));
}
catch (const std::exception& error) { QFAIL(error.what()); }

void NodeUiTests::image_source_preview_preserves_manual_and_history() try
{
    SequenceEditor editor;
    QTRY_COMPARE(editor.rows->count(), 3);
    auto* panel = control<ImagePanel>(editor.window, "imagePanel");
    auto* label = control<QLabel>(*panel, "imageProvenance");
    auto* history = editor.window.findChild<ModuleHistoryPanel*>();
    control<QAction>(editor.window, "runWorkflow")->trigger();
    QTRY_VERIFY_WITH_TIMEOUT(history->selected_invocation() && panel->frame(), 10000);
    const auto first = *history->selected_run();
    QCOMPARE(panel->frame()->width(), 9u);
    editor.preview(2);
    history->browse_run(first);
    QTRY_VERIFY(!editor.window.file_busy());
    QVERIFY(!history->following_latest() && panel->frame());
    QCOMPARE(panel->frame()->width(), 9u);
    auto* clear = control<QPushButton>(*editor.strip, "clearSourceImages");
    QVERIFY(!clear->isEnabled() && !editor.rows->isEnabled());
    clear->click();
    QCOMPARE(editor.rows->count(), 3);
    QVERIFY(panel->frame() && panel->frame()->width() == 9);
    control<QCheckBox>(editor.window, "followLatest")->setChecked(true);
    const auto frame = source_value(editor.source(), "frame_origin")->as_point2d()->coordinate_frame;
    editor.window.open_preview_image(fs::path(editor.paths[2].toStdU16String()), frame, true);
    QTRY_VERIFY(!editor.window.file_busy() && panel->frame() && panel->frame()->width() == 11);
    const auto description = label->toolTip();
    QVERIFY(description.contains(QStringLiteral("手动预览")));
    QVERIFY(QFile::remove(editor.paths[1]));
    editor.preview(1);
    QTRY_VERIFY(editor.window.statusBar()->currentMessage().contains(QStringLiteral("sample-1.png")));
    QVERIFY(panel->frame() && panel->frame()->width() == 11);
    QCOMPARE(label->toolTip(), description);
    editor.clear_list();
    QTRY_COMPARE(editor.rows->count(), 0);
    QVERIFY(panel->frame() && panel->frame()->width() == 11);
    QCOMPARE(label->toolTip(), description);
}
catch (const std::exception& error) { QFAIL(error.what()); }

void NodeUiTests::image_source_workbench()
{
    const auto registry = take(app::make_production_tool_registry());
    Workflow flow{inspection_id, "取像流程", {source_key<SchemaId>("test.image.source"), 1}};
    Solution solution{fixture_id<SolutionId>("6171"), "图像源", infrastructure::solution_format_version, 1, {std::move(flow)}};
    EditorWindow window(std::move(solution), registry);
    window.resize(1280, 720);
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
    // Subgraphs keep original filenames even when the packaged paths have changed.
    QVERIFY(scene.edit_draft("保留原始图像名称", [](Solution& draft) -> Result<std::monostate> {
        set_source_value(draft.workflows.front().nodes.front(), "source_names",
            take(ConfigValue::list(DataType::string(), {take(ConfigValue::string("A.png")), take(ConfigValue::string("B.png"))})));
        return std::monostate{};
    }));
    QTRY_COMPARE(thumbs->item(0)->text(), QStringLiteral("A.png"));
    QVERIFY(scene.edit_draft("切换到订阅文件夹", [&](Solution& draft) -> Result<std::monostate> {
        auto& source = draft.workflows.front().nodes.front();
        set_source_value(source, "subscribe_folder", ConfigValue::boolean(true));
        set_source_value(source, "folder_path", take(ConfigValue::string(pictures.path().toStdString())));
        return std::monostate{};
    }));
    QTRY_VERIFY(thumbs->count() == 2 && thumbs->item(0)->text() == QStringLiteral("sample-0.png"));
    QVERIFY(!add_images->isEnabled());
    control<QAction>(window, "undoDraft")->trigger();
    QTRY_VERIFY(add_images->isEnabled() && thumbs->count() == 2 && thumbs->item(0)->text() == QStringLiteral("A.png"));
    strip->add_files({paths.front()});
    QTRY_COMPARE(thumbs->count(), 3);
    QCOMPARE(thumbs->item(1)->text(), QStringLiteral("B.png"));
    QCOMPARE(thumbs->item(2)->text(), QStringLiteral("sample-0.png"));
    auto* clear = control<QPushButton>(*strip, "clearSourceImages");
    QVERIFY(clear->isEnabled());
    thumbs->setCurrentRow(2);
    QSignalSpy picks(strip, &ImageSourceStrip::preview_requested);
    const auto point = thumbs->visualItemRect(thumbs->item(0)).topRight() + QPoint(-11, 11);
    QTest::mouseMove(thumbs->viewport(), point);
    QTest::mouseClick(thumbs->viewport(), Qt::LeftButton, {}, point);
    QCOMPARE(picks.count(), 0);
    QCOMPARE(thumbs->currentRow(), 1);
    QTRY_COMPARE(thumbs->count(), 2);
    QCOMPARE(thumbs->item(0)->text(), QStringLiteral("B.png"));
    const auto* names = source_value(window.draft().workflows.front().nodes.front(), "source_names");
    QVERIFY(names && names->elements() && !names->elements()->empty());
    QCOMPARE(*names->elements()->front().as_string(), std::string("B.png"));
    clear->click();
    QTRY_COMPARE(thumbs->count(), 0);
    QVERIFY(!source_value(window.draft().workflows.front().nodes.front(), "source_names"));
    QVERIFY(!source_value(window.draft().workflows.front().nodes.front(), "import_paths"));
    strip->add_files(paths);
    QTRY_COMPARE(thumbs->count(), 2);
    QCOMPARE(thumbs->item(0)->text(), QStringLiteral("sample-0.png"));
    auto* range = control<QComboBox>(*strip, "imageSourceRange");
    range->setCurrentIndex(1);
    emit range->activated(1);
    const auto check = thumbs->visualItemRect(thumbs->item(0)).topLeft() + QPoint(11, 11);
    QTest::mouseClick(thumbs->viewport(), Qt::LeftButton, {}, check);
    QTRY_COMPARE(thumbs->item(0)->checkState(), Qt::Unchecked);
    QCOMPARE(picks.count(), 0);
    QTest::mouseDClick(canvas->viewport(), Qt::LeftButton, {}, node_position(*canvas, selected));
    QTRY_VERIFY(visible_properties(window));
    auto* properties = visible_properties(window);
    QCOMPARE(properties->windowModality(), Qt::NonModal);
    auto* initial_sn = control<QLineEdit>(*properties, "source_sn_initial");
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
    QCOMPARE(tabs->tabText(0), QStringLiteral("图像"));
    show_module_results(window);
    auto* outputs = control<QTreeWidget>(window, "moduleOutputTree");
    QTRY_COMPARE(outputs->topLevelItemCount(), 1);
    auto* root = outputs->topLevelItem(0);
    QCOMPARE(root->text(0), QStringLiteral("图像源"));
    QCOMPARE(root->text(1), QStringLiteral("第 1 轮"));
    QCOMPARE(root->childCount(), 5);
    QCOMPARE(root->child(0)->text(0), QStringLiteral("耗时（ms）"));
    auto* image_row = root->child(1);
    QCOMPARE(image_row->data(0, Qt::UserRole).toString(), QStringLiteral("image"));
    QCOMPARE(image_row->childCount(), 4);
    QCOMPARE(image_row->child(3)->text(1), QStringLiteral("17301505（Mono8）"));
    QCOMPARE(root->child(4)->text(0), QStringLiteral("SN 码"));
    outputs->setCurrentItem(image_row);
    const auto expression = QStringLiteral("run.lookup_output(call, \"%1\", \"image\")").arg(QString::fromStdString(selected.to_string()));
    QTRY_COMPARE(control<QLabel>(window,"sourceOutputReference")->text(), expression);
    control<QPushButton>(window, "copySourceReference")->click();
    QCOMPARE(QApplication::clipboard()->text(), expression);
    image_row->setExpanded(true);
    const auto shot = qEnvironmentVariable("VISIONPRO_IMAGE_SOURCE_WORKBENCH_SCREENSHOT");
    if (!shot.isEmpty()) { QVERIFY(window.grab().save(shot)); }
    outputs->setCurrentItem(image_row->child(0));
    QTRY_COMPARE(control<QLabel>(window,"sourceOutputReference")->text(), expression);
    QTest::keyClick(outputs, Qt::Key_Return);
    QTRY_COMPARE(tabs->currentIndex(), 0);
    QTest::mouseDClick(canvas->viewport(), Qt::LeftButton, {}, node_position(*canvas, selected));
    QTRY_VERIFY(visible_properties(window));
    auto active_combo = [&] {
        for (auto* box : properties->findChildren<QComboBox*>("source_source_type")) { if (box->isVisible()) { return box; } }
        return static_cast<QComboBox*>(nullptr);
    };
    QTRY_VERIFY(active_combo());
    QVERIFY(!control<QWidget>(*properties, "modulePreview")->isVisible());
    QVERIFY(!control<QPushButton>(*properties, "debugConfiguredNode")->isVisible());
    auto* preview = control<ImagePanel>(window, "imagePanel");
    QTRY_VERIFY(preview->frame());
    QCOMPARE(preview->frame()->height(), 6U);
    QCOMPARE(preview->frame()->width(), 10U);
    auto* choose = active_combo();
    const int sdk = choose->findData("SDK");
    QVERIFY(sdk >= 0);
    choose->setCurrentIndex(sdk);
    emit choose->activated(sdk);
    QTRY_VERIFY(!strip->isVisible());
    QVERIFY(source_enum(*find_node(window.draft().workflows.front(),selected),"source_type","Local") == "SDK");
    auto* input_tabs = control<QTabBar>(*properties, "moduleConfigTabs");
    QTRY_VERIFY(!input_tabs->isVisible());
    QTRY_VERIFY(control<QWidget>(*properties, "source_sn_initial")->isVisible());
    QVERIFY(!properties->findChild<QPushButton*>("createSourceFlowInput"));
    QVERIFY(window.draft().workflows.front().interface.inputs.empty());
    auto* controller = window.findChild<RunController*>();
    const auto before = controller->runs().size();
    auto* debug = control<QAction>(window, "debugSelectedNode");
    QTRY_VERIFY_WITH_TIMEOUT(controller->can_submit(window.draft().workflows.front()) && debug->isEnabled(), 10000);
    debug->trigger();
    QCOMPARE(controller->runs().size(), before);
    QVERIFY(window.statusBar()->currentMessage().contains(QStringLiteral("SDK")));
    QVERIFY(!QApplication::activeModalWidget());
    QVERIFY(!properties->findChild<QComboBox*>("sdkDebugImageSource"));
    // An actual successful SDK invocation is covered by image_entry_tests with a host-owned frame.
    auto* local = active_combo();
    QVERIFY(local && local->findData("Local") >= 0);
    local->setCurrentIndex(local->findData("Local"));
    emit local->activated(local->currentIndex());
    QTRY_VERIFY(strip->isVisible() && thumbs->count() == 2);
    QCOMPARE(controller->runs().size(), before);
    const auto directory = qEnvironmentVariable("VISIONPRO_SOURCE_CAPTURE_DIR");
    const auto pictures_dir = qEnvironmentVariable("VISIONPRO_CAPTURE_IMAGES");
    if (!directory.isEmpty() && !pictures_dir.isEmpty()) {
        QVERIFY(properties->close());
        control<QPushButton>(*strip, "clearSourceImages")->click();
        QTRY_COMPARE(thumbs->count(), 0);
        const QDir files(pictures_dir);
        QStringList imported;
        for (const auto& file : files.entryList({"*.png"}, QDir::Files, QDir::Name)) { imported << files.filePath(file); }
        QVERIFY(imported.size() >= 4);
        strip->add_files(imported);
        QTRY_COMPARE(thumbs->count(), imported.size());
        QTRY_VERIFY(!thumbs->item(3)->icon().isNull());
        thumbs->setCurrentRow(3);
        emit thumbs->itemClicked(thumbs->item(3));
        QTRY_VERIFY_WITH_TIMEOUT(preview->frame() && controller->runs().size() > before, 10000);
        QTRY_VERIFY(!thumbs->item(thumbs->count()-1)->icon().isNull());
        QTest::mouseMove(thumbs->viewport(), thumbs->visualItemRect(thumbs->item(3)).center());
        QTest::qWait(100);
        QVERIFY(window.grab().save(directory + "/local-images.png"));
        window.resize(1024, 640);
        QTest::qWait(100);
        QVERIFY(window.grab().save(directory + "/narrow.png"));
    }
}

void NodeUiTests::edits_image_result_variables()
{
    const auto registry = take(app::make_production_tool_registry());
    const auto alternate = fixture_id<VariableId>("6174");
    Workflow flow{inspection_id, "取像流程", {source_key<SchemaId>("test.result.variables"), 1}};
    Solution solution{fixture_id<SolutionId>("6173"), "变量测试", infrastructure::solution_format_version, 1, {flow}};
    solution.variables.push_back({alternate, "备用编号", DataType::integer(), ConfigValue::integer(-10)});
    const auto counter = fixture_id<VariableId>("6191"), filename_id = fixture_id<VariableId>("6192"),
        picture_id = fixture_id<VariableId>("6193");
    solution.variables.push_back({counter, "采集编号", DataType::integer(), ConfigValue::integer(0)});
    solution.workflows.front().local_variables = {
        {filename_id, "本轮文件名", DataType::string(), take(ConfigValue::string(""))},
        {picture_id, "本轮原图", DataType::optional(DataType::image()), ConfigValue::none(DataType::image())}
    };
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
    show_module_results(window);
    QTRY_VERIFY(mapping_button(window, "image_width"));
    QVERIFY(edit_mapping(window, "image_width", VariableScope::Global, {}, {}, [](const auto& scopes, const auto&) {
        auto* dialog = scopes.window();
        return control<QLabel>(*dialog, "resultVariableField")->text() == QStringLiteral("图像 · 宽度 · Int64")
            && control<QLineEdit>(*dialog, "resultVariableName")->text() == QStringLiteral("图像 · 宽度");
    }));
    QVERIFY(edit_mapping(window, "sn", VariableScope::Global, QString::fromStdString(counter.to_string())));
    QVERIFY(edit_mapping(window, "file_name", VariableScope::Local, QString::fromStdString(filename_id.to_string())));
    QVERIFY(edit_mapping(window, "image", VariableScope::Local, QString::fromStdString(picture_id.to_string())));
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
        [&](const auto&, const auto& targets) {
            auto* dialog = targets.window();
            auto* search = dialog->findChild<QLineEdit*>("resultVariableSearch");
            auto* choices = dialog->findChild<QTreeWidget*>("resultVariableList");
            if (!search || !choices || targets.currentData().toString() != original) { return false; }
            search->setText("备用");
            if (choices->topLevelItemCount() != 2 || choices->topLevelItem(1)->text(1) != "备用编号" ||
                targets.findData("new") >= 0) { return false; }
            choices->setCurrentItem(choices->topLevelItem(1));
            const auto directory = qEnvironmentVariable("VISIONPRO_SOURCE_CAPTURE_DIR");
            if (!directory.isEmpty() && !dialog->grab().save(directory + "/variable.png")) { return false; }
            return targets.currentData().toString() == alt;
        }));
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
    show_module_results(window);
    QTRY_VERIFY(mapping_button(window, "sn"));
    const auto inner_variable = fixture_id<VariableId>("6194");
    QVERIFY(scene.edit_draft("定义内组编号", [&](Solution& draft) -> Result<std::monostate> {
        auto& nodes = draft.workflows.front().nodes;
        auto& group = std::get<GroupConfiguration>(std::ranges::find(nodes, inner, &Node::id)->configuration);
        group.local_variables.push_back({inner_variable, "内组编号", DataType::integer(), ConfigValue::integer(0)});
        return std::monostate{};
    }));
    QTRY_VERIFY(mapping_button(window, "sn"));
    QVERIFY(edit_mapping(window, "sn", VariableScope::Local, QString::fromStdString(inner_variable.to_string()), {}, [&](const auto& scopes, const auto& targets) {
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

#include "workspace_tests.moc"
