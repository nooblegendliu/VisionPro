#include "node_ui_tests.hpp"
#include "context_menu_capture.hpp"
#include "empty_solution.hpp"
#include "image_source_fields.hpp"
#include "control_scene.hpp"
#include "editor_window.hpp"
#include "run_controller.hpp"
#include "workspace_toolbox.hpp"

#include <visionpro/core/id_factory.hpp>
#include <QtNodes/GraphicsView>
#include <QAction>
#include <QAbstractButton>
#include <QApplication>
#include <QCheckBox>
#include <QContextMenuEvent>
#include <QInputDialog>
#include <QLineEdit>
#include <QGroupBox>
#include <QMessageBox>
#include <QSettings>
#include <QStatusBar>
#include <QSlider>
#include <QTabBar>
#include <QTest>
#include <QToolButton>
#include <QMimeData>
#include <QTimer>

#include <stdexcept>
#include "production_tool_catalog.hpp"

#include "canvas_fixture.hpp"
#include <simulation.hpp>
#include <QtNodes/internal/NodeGraphicsObject.hpp>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QListWidget>
#include <QPushButton>
#include <QScopeGuard>
#include <QScrollArea>
#include <QScrollBar>
#include <QSignalSpy>
#include <QUndoStack>
#include <algorithm>
#include <QProcess>
namespace visionpro::ui {
namespace {
using namespace core;
using namespace workflow;

template<class T> T take(Result<T> result)
{
    if (const auto* failure = std::get_if<Diagnostic>(&result)) { throw std::runtime_error(failure->message); }
    return std::get<T>(std::move(result));
}

ControlScene& scene(EditorWindow& window)
{
    const auto* view = window.findChild<QtNodes::GraphicsView*>(QStringLiteral("workflowCanvas"));
    return *qobject_cast<ControlScene*>(view->scene());
}

QAction& action(EditorWindow& window, const char* object_name)
{ return *window.findChild<QAction*>(QString::fromLatin1(object_name)); }

using namespace infrastructure;
namespace fs = std::filesystem;

ToolRegistry canvas_registry()
{
    return take(ToolRegistry::create(tools::simulation_registrations()));
}

ControlGraphModel& model(EditorWindow& window) { return static_cast<ControlGraphModel&>(scene(window).graphModel()); }

QString path_text(const fs::path& path) { return QString::fromStdWString(path.native()); }

QByteArray read_manifest(const fs::path& directory)
{
    QFile file(path_text(directory / solution_manifest_name));
    if (!file.open(QIODevice::ReadOnly)) { throw std::runtime_error("Could not read the test manifest."); }
    return file.readAll();
}

void write_manifest(const fs::path& directory, const QByteArray& bytes)
{
    fs::create_directories(directory);
    QFile file(path_text(directory / solution_manifest_name));
    if (!file.open(QIODevice::WriteOnly | QIODevice::Truncate) || file.write(bytes) != bytes.size()) {
        throw std::runtime_error("Could not write the test manifest.");
    }
}
} // namespace

void NodeUiTests::canvas_zoom_controls_stay_visible_when_scrolling()
{
    const auto initial = take(make_empty_solution("Editor test"));
    const auto registry = take(app::make_production_tool_registry());
    EditorWindow window(initial, registry);
    window.show();
    QVERIFY(QTest::qWaitForWindowExposed(&window));
    auto* canvas = window.findChild<QtNodes::GraphicsView*>(QStringLiteral("workflowCanvas"));
    auto* zoom_in = window.findChild<QToolButton*>(QStringLiteral("canvasZoomIn"));
    auto* slider = window.findChild<QSlider*>(QStringLiteral("canvasZoomSlider"));
    QVERIFY(canvas && zoom_in && slider);
    auto* bar = zoom_in->parentWidget();
    const auto verify_corner = [&] {
        const QRect viewport(canvas->viewport()->mapTo(canvas, QPoint{}), canvas->viewport()->size());
        const QRect controls(bar->mapTo(canvas, QPoint{}), bar->size());
        QVERIFY(viewport.contains(controls));
        QCOMPARE(viewport.bottomRight() - controls.bottomRight(), QPoint(8, 8));
        QCOMPARE(window.childAt(zoom_in->mapTo(&window, zoom_in->rect().center())), zoom_in);
    };
    for (const QSize size : {QSize(1280, 720), QSize(1440, 800)}) {
        window.resize(size);
        QApplication::processEvents();
        verify_corner();
        canvas->centerOn(1100, 800);
        verify_corner();
        canvas->centerOn(0, 0);
        verify_corner();
        const qreal before = canvas->getScale();
        QTest::mouseClick(zoom_in, Qt::LeftButton);
        QVERIFY(canvas->getScale() > before);
        QCOMPARE(slider->value(), qRound(100 * canvas->getScale()));
        QVERIFY(slider->isVisible());
        slider->setValue(95);
        QCOMPARE(canvas->getScale(), 0.95);
        verify_corner();
    }
}

void NodeUiTests::toolbox_search_add_and_compact_view()
{
    const auto initial = take(make_empty_solution("Editor test"));
    const auto registry = take(app::make_production_tool_registry());
    EditorWindow window(initial, registry);
    window.show();
    QVERIFY(QTest::qWaitForWindowExposed(&window));
    auto* search = window.findChild<QLineEdit*>(QStringLiteral("toolSearch"));
    auto* toolbox = window.findChild<WorkspaceToolbox*>(QStringLiteral("toolList"));
    auto* toggle = window.findChild<QToolButton*>(QStringLiteral("searchToolbox"));
    auto* drawer = window.findChild<QWidget*>(QStringLiteral("toolDrawer"));
    QVERIFY(search && toolbox && toggle && drawer);
    QVERIFY(drawer->isHidden() && toolbox->isVisible());
    search->setText(QStringLiteral("visionpro.logic.format"));
    const auto buttons = toolbox->findChildren<QAbstractButton*>();
    const auto visible = [&buttons] {
        QList<QAbstractButton*> matches;
        for (auto* button : buttons) {
            if (button->property("toolType").isValid() && button->isVisible()) { matches.append(button); }
        }
        return matches;
    };
    QCOMPARE(visible().size(), 1);
    auto* adder = visible().front();
    QCOMPARE(adder->property("toolType").toString(), search->text());
    QMimeData payload;
    const auto format = QStringLiteral("application/x-visionpro-tool-type");
    payload.setData(format, search->text().toUtf8());
    QVERIFY(toolbox->accepts_drag(adder, &payload));
    QVERIFY(!toolbox->accepts_drag(search, &payload));
    toolbox->setEnabled(false);
    QVERIFY(!toolbox->accepts_drag(adder, &payload));
    toolbox->setEnabled(true);
    payload.setData(format, QByteArray("@loop"));
    QVERIFY(!toolbox->accepts_drag(adder, &payload));
    const auto count = initial.workflows.front().nodes.size();
    QTest::mouseClick(adder, Qt::LeftButton);
    QCOMPARE(toolbox->selected_type(), search->text());
    QTest::mouseDClick(adder, Qt::LeftButton);
    QTRY_COMPARE(window.draft().workflows.front().nodes.size(), count + 1);
    QCOMPARE(std::get<ToolConfiguration>(window.draft().workflows.front().nodes.back().configuration).type.text(),
        std::string_view("visionpro.logic.format"));
    action(window, "undoDraft").trigger();
    QCOMPARE(window.draft().workflows.front().nodes.size(), count);
    search->setText(QStringLiteral("no-tool-matches-this"));
    QVERIFY(visible().isEmpty());
    QVERIFY(!action(window, "addTool").isEnabled());
    search->setText(QStringLiteral("@loop"));
    QCOMPARE(visible().size(), 1);
    QTest::mouseClick(visible().front(), Qt::LeftButton);
    QCOMPARE(toolbox->selected_type(), QStringLiteral("@loop"));
    QTimer::singleShot(0, &window, [] {
        if (auto* name = qobject_cast<QInputDialog*>(QApplication::activeModalWidget())) {
            name->setTextValue(QStringLiteral("Test loop"));
            name->accept();
        }
    });
    action(window, "addTool").trigger();
    QCOMPARE(window.draft().workflows.front().nodes.size(), count + 1);
    auto* group = std::get_if<GroupConfiguration>(&window.draft().workflows.front().nodes.back().configuration);
    QVERIFY(group && group->loop);
    action(window, "undoDraft").trigger();
    QCOMPARE(window.draft().workflows.front().nodes.size(), count);
    window.resize(950, 700);
    QTRY_VERIFY(drawer->isVisible() && toolbox->isVisible());
    search->clear();
    QVERIFY(drawer->isHidden() && toolbox->isVisible());
    toggle->click();
    QVERIFY(drawer->isVisible());
    toggle->click();
    QVERIFY(drawer->isHidden() && toggle->isVisible());
}

void NodeUiTests::new_document_creates_empty_workflow()
{
    const auto initial = take(make_empty_solution("Editor test"));
    const auto registry = take(app::make_production_tool_registry());
    EditorWindow window(initial, registry);
    window.show();
    QTimer enter_name;
    bool entered = false;
    connect(&enter_name, &QTimer::timeout, &window, [&] {
        if (auto* dialog = qobject_cast<QInputDialog*>(QApplication::activeModalWidget())) {
            entered = true;
            dialog->setTextValue(QStringLiteral("New workflow document"));
            dialog->accept();
        }
    });
    QTimer finish;
    finish.setSingleShot(true);
    connect(&finish, &QTimer::timeout, &window, [] {
        if (auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget())) { dialog->reject(); }
    });
    enter_name.start(10);
    finish.start(4000);
    action(window, "newSolution").trigger();
    enter_name.stop();
    QVERIFY(entered);
    QVERIFY(window.draft().id != initial.id);
    QCOMPARE(QString::fromStdString(window.draft().name), QStringLiteral("New workflow document"));
    QCOMPARE(window.draft().workflows.size(), std::size_t{1});
    QVERIFY(window.draft().workflows.front().nodes.empty());
    QVERIFY(scene(window).add_tool(registry.descriptors().front().id, QPointF(20, 20)));
    QCOMPARE(window.draft().workflows.front().nodes.size(), std::size_t{1});
    QVERIFY(window.isWindowModified());
}

void NodeUiTests::source_entries_and_output_only()
{
    const auto registry = take(app::make_production_tool_registry());
    EditorWindow window(take(make_empty_solution("Source entries")), registry);
    window.show();
    auto& canvas = scene(window);
    const auto type = source_key<ToolTypeId>("visionpro.image.source");
    QVERIFY(canvas.add_tool(type, {40, 20}));
    const auto first = canvas.selected_nodes().at(0);
    QVERIFY(canvas.add_tool(type, {40, 120}));
    const auto second = canvas.selected_nodes().at(0);
    const auto a = model(window).canvas_id(first), b = model(window).canvas_id(second);
    const auto& flow = window.draft().workflows.front();
    QVERIFY(flow.entries == std::vector<NodeId>({first, second}));
    QCOMPARE(model(window).nodeData(b, QtNodes::NodeRole::InPortCount).toInt(), 0);
    QCOMPARE(model(window).nodeData(b, QtNodes::NodeRole::OutPortCount).toInt(), 1);
    QVERIFY(!model(window).connectionPossible({a, 0, b, 0}));
    QVERIFY(!canvas.connect_control({b, 0, a, 0}));
    QVERIFY(flow.control_links.empty());
    QVERIFY(canvas.copy_selected_nodes());
    QVERIFY(canvas.paste_nodes());
    QCOMPARE(window.draft().workflows.front().entries.size(), std::size_t{3});
    canvas.undoStack().undo();
    QCOMPARE(window.draft().workflows.front().entries.size(), std::size_t{2});
    QVERIFY(canvas.add_tool(source_key<ToolTypeId>("visionpro.image.threshold"), {44, 230}));
    const auto& linked = window.draft().workflows.front().control_links;
    QCOMPARE(linked.size(), std::size_t{1});
    QVERIFY(linked.front().source == second);
    canvas.undoStack().undo();
    QVERIFY(window.draft().workflows.front().control_links.empty());
    QVERIFY(canvas.add_group("G", {300, 100}));
    const auto group = canvas.selected_nodes().at(0);
    QVERIFY(canvas.open_group(model(window).canvas_id(group)));
    QVERIFY(canvas.add_tool(type, {30, 20}));
    QVERIFY(canvas.add_tool(type, {30, 120}));
    const auto* container = find_node(window.draft().workflows.front(), group);
    QCOMPARE(std::get<GroupConfiguration>(container->configuration).entries.size(), std::size_t{2});
    const auto capture = qEnvironmentVariable("VISIONPRO_SOURCE_CAPTURE_DIR");
    if (!capture.isEmpty()) { QVERIFY(window.grab().save(capture + "/source-entries.png")); }
}

void NodeUiTests::keyboard_connects_steps_and_undoes()
{
    auto initial = canvas_fixture();
    auto& flow = initial.workflows.front();
    flow.nodes.clear();
    flow.control_links.clear();
    flow.containment.clear();
    flow.entries.clear();
    initial.layouts.clear();
    EditorWindow window(std::move(initial), canvas_registry());
    window.show();
    window.activateWindow();
    QVERIFY(QTest::qWaitForWindowActive(&window));
    auto* search = window.findChild<QLineEdit*>(QStringLiteral("toolSearch"));
    QVERIFY(search);
    const auto tab_to = [&](QWidget* wanted) {
        for (int i = 0; i < 80 && !wanted->hasFocus(); ++i) {
            auto* focus = QApplication::focusWidget();
            QTest::keyClick(focus ? focus : &window, Qt::Key_Tab);
        }
        return wanted->hasFocus();
    };
    auto* open_search = window.findChild<QToolButton*>(QStringLiteral("searchToolbox"));
    QVERIFY(open_search && tab_to(open_search));
    QTest::keyClick(open_search, Qt::Key_Space);
    QTRY_VERIFY(search->hasFocus());
    QTest::keyClicks(search, "visionpro.sim.select");
    const auto tools = window.findChildren<QToolButton*>();
    const auto tile = std::ranges::find_if(tools, [&](auto* button) {
        return button->property("toolType").toString() == search->text();
    });
    QVERIFY(tile != tools.end());
    auto& command = action(window, "connectSteps");
    QVERIFY(!command.isEnabled());
    for (int i = 0; i < 2; ++i) {
        QVERIFY(tab_to(*tile));
        QTest::keyClick(*tile, Qt::Key_Return);
        QCOMPARE(window.draft().workflows.front().nodes.size(), static_cast<std::size_t>(i + 1));
    }
    QVERIFY(command.isEnabled());
    const auto& nodes = window.draft().workflows.front().nodes;
    const auto from = nodes[0].id;
    const auto to = nodes[1].id;
    bool connected = false;
    QTimer::singleShot(0, &window, [&] {
        auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
        QVERIFY(dialog);
        const auto close = qScopeGuard([&] { if (dialog->isVisible()) { dialog->reject(); } });
        QVERIFY(QTest::qWaitForWindowActive(dialog));
        auto* source = dialog->findChild<QComboBox*>("controlSource");
        auto* outlet = dialog->findChild<QComboBox*>("controlOutlet");
        auto* target = dialog->findChild<QComboBox*>("controlTarget");
        auto* buttons = dialog->findChild<QDialogButtonBox*>();
        QVERIFY(source && outlet && target && buttons);
        auto* confirm = buttons->button(QDialogButtonBox::Ok);
        QCOMPARE(source->count(), 2);
        QVERIFY(source->itemText(0) != source->itemText(1));
        QCOMPARE(source->currentData().toUInt(), model(window).canvas_id(to));
        QTRY_VERIFY(source->hasFocus());
        QTest::keyClick(source, Qt::Key_Home);
        QVERIFY(!confirm->isEnabled());
        QVERIFY(tab_to(outlet));
        QTest::keyClick(outlet, Qt::Key_End);
        QVERIFY(outlet->currentText().contains(QStringLiteral("[right]")));
        QVERIFY(tab_to(target));
        QTest::keyClick(target, Qt::Key_End);
        QVERIFY(confirm->isEnabled() && tab_to(confirm));
        QTest::keyClick(confirm, Qt::Key_Return);
        connected = dialog->result() == QDialog::Accepted;
    });
    QTest::keyClick(*tile, Qt::Key_L, Qt::ControlModifier);
    QVERIFY(connected);
    QVERIFY(QTest::qWaitForWindowActive(&window));
    QTRY_VERIFY((*tile)->hasFocus());
    const auto links = [&]() -> const auto& { return window.draft().workflows.front().control_links; };
    QCOMPARE(links().size(), 1u);
    const auto added = links().front();
    QVERIFY(added.source == from && added.target == to && added.output && added.output->text() == "right");
    QTest::keySequence(*tile, action(window, "undoDraft").shortcut());
    QVERIFY(links().empty());
    QCOMPARE(window.draft().workflows.front().nodes.size(), 2u);
    QTest::keySequence(*tile, action(window, "redoDraft").shortcut());
    QCOMPARE(links().size(), 1u);
    QVERIFY(links().front().id == added.id && links().front().output == added.output);

    bool checked_existing = false;
    QTimer::singleShot(0, &window, [&] {
        auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
        QVERIFY(dialog);
        const auto close = qScopeGuard([&] { if (dialog->isVisible()) { dialog->reject(); } });
        QVERIFY(QTest::qWaitForWindowActive(dialog));
        auto* source = dialog->findChild<QComboBox*>("controlSource");
        auto* outlet = dialog->findChild<QComboBox*>("controlOutlet");
        auto* target = dialog->findChild<QComboBox*>("controlTarget");
        auto* confirm = dialog->findChild<QDialogButtonBox*>()->button(QDialogButtonBox::Ok);
        // The reverse edge would create a cycle.
        QVERIFY(source->currentData().toUInt() == model(window).canvas_id(to) && !confirm->isEnabled());
        QTest::keyClick(source, Qt::Key_Home);
        QTest::keyClick(target, Qt::Key_End);
        QVERIFY(confirm->isEnabled());
        QTest::keyClick(outlet, Qt::Key_End);
        QVERIFY(!confirm->isEnabled());
        QTest::keyClick(dialog, Qt::Key_Escape);
        checked_existing = !dialog->isVisible() && dialog->result() == QDialog::Rejected;
    });
    QTest::keyClick(*tile, Qt::Key_L, Qt::ControlModifier);
    QVERIFY(checked_existing);
    QCOMPARE(links().size(), 1u);
    QVERIFY(QTest::qWaitForWindowActive(&window));
    QTRY_VERIFY((*tile)->hasFocus());
    QTest::keySequence(*tile, action(window, "undoDraft").shortcut());
    QVERIFY(links().empty());
}

void NodeUiTests::drag_icon_onto_canvas()
{
    const auto original = take(make_empty_solution("Drag"));
    EditorWindow window(original, take(app::make_production_tool_registry()));
    window.show();
    QVERIFY(QTest::qWaitForWindowExposed(&window));
    const auto tool_id = QStringLiteral("visionpro.logic.format");
    auto* search = window.findChild<QLineEdit*>(QStringLiteral("toolSearch"));
    auto* toolbox = window.findChild<WorkspaceToolbox*>();
    auto* canvas = dynamic_cast<WorkflowCanvas*>(window.findChild<QtNodes::GraphicsView*>(QStringLiteral("workflowCanvas")));
    QVERIFY(search && toolbox && canvas);
    search->setText(tool_id);
    const auto buttons = toolbox->findChildren<QAbstractButton*>();
    const auto tile = std::ranges::find_if(buttons, [&](const auto* button) { return button->property("toolType").toString() == tool_id; });
    QVERIFY(tile != buttons.end() && (*tile)->isVisibleTo(toolbox));
    canvas->scale(1.5, 1.5);
    const QPoint target(300, 160);
    const auto expected_position = canvas->mapToScene(target);
    QMimeData data;
    const auto format = QStringLiteral("application/x-visionpro-tool-type");
    data.setData(format, QByteArray("visionpro.logic.branch"));
    QVERIFY(!canvas->drop_tool(*tile, &data, target));
    QCOMPARE(window.draft().workflows.front().nodes.size(), original.workflows.front().nodes.size());
    const QPoint global_target = canvas->viewport()->mapToGlobal(target);
    auto* drawer = window.findChild<QWidget*>("toolDrawer");
    auto* open = window.findChild<QToolButton*>("emptyCanvasOpen");
    QVERIFY(drawer && open && open->isVisible());
    QSignalSpy opens(open, &QToolButton::clicked);
    const auto start = [](QAbstractButton* button, int distance) {
        const auto center = button->rect().center();
        QMouseEvent press(QEvent::MouseButtonPress, center, button->mapToGlobal(center),
            Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
        QApplication::sendEvent(button, &press);
        const auto position = center + QPoint(distance, 0);
        QMouseEvent move(QEvent::MouseMove, position, button->mapToGlobal(position),
            Qt::NoButton, Qt::LeftButton, Qt::NoModifier);
        QApplication::sendEvent(button, &move);
    };
    const auto release = [](QAbstractButton* button, QPoint position) {
        QMouseEvent event(QEvent::MouseButtonRelease, button->mapFromGlobal(position), position,
            Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
        QApplication::sendEvent(button, &event);
    };
    const int threshold = QApplication::startDragDistance();
    start(*tile, threshold - 1);
    release(*tile, global_target);
    QVERIFY(drawer->isVisible() && window.draft().workflows.front().nodes.empty());
    start(*tile, threshold);
    release(*tile, open->mapToGlobal(open->rect().center()));
    QCOMPARE(opens.count(), 0);
    QVERIFY(drawer->isHidden() && window.draft().workflows.front().nodes.empty());
    search->setText(tool_id);
    start(*tile, threshold);
    QTest::keyClick(*tile, Qt::Key_Escape);
    QVERIFY(drawer->isHidden());
    release(*tile, global_target);
    QVERIFY(window.draft().workflows.front().nodes.empty());
    search->setText(tool_id);
    start(*tile, threshold);
    QEvent lost_grab(QEvent::UngrabMouse);
    QApplication::sendEvent(*tile, &lost_grab);
    release(*tile, global_target);
    QVERIFY(drawer->isHidden() && window.draft().workflows.front().nodes.empty());
    search->setText(tool_id);
    start(*tile, threshold);
    QTest::keyClick(*tile, Qt::Key_Return);
    QVERIFY(window.draft().workflows.front().nodes.empty());
    release(*tile, global_target);
    QVERIFY(drawer->isHidden());
    QCOMPARE(window.draft().workflows.front().nodes.size(), original.workflows.front().nodes.size() + 1);
    const auto& node = window.draft().workflows.front().nodes.back();
    QCOMPARE(std::get<ToolConfiguration>(node.configuration).type.text(), std::string_view("visionpro.logic.format"));
    const auto& placement = window.draft().layouts.front().nodes.back();
    QCOMPARE(placement.node, node.id);
    QCOMPARE(QPointF(placement.x, placement.y), expected_position);

    // Dropping an aligned image source must not turn the original entry into its successor.
    const auto entry = node.id;
    const auto acquisition = std::ranges::find_if(buttons, [](auto* button) { return button->text() == "采集"; });
    QVERIFY(acquisition != buttons.end());
    QTest::mouseClick(*acquisition, Qt::LeftButton);
    const auto source = std::ranges::find_if(buttons, [](auto* button) {
        return button->property("toolType").toString() == "visionpro.image.source";
    });
    QVERIFY(source != buttons.end() && (*source)->isVisible());
    const auto above = canvas->mapFromScene(expected_position - QPointF(0, 60));
    start(*source, threshold);
    release(*source, canvas->viewport()->mapToGlobal(above));
    QVERIFY(drawer->isHidden() && !(*acquisition)->isChecked());
    const auto& flow = window.draft().workflows.front();
    QCOMPARE(flow.id, original.workflows.front().id);
    QCOMPARE(flow.nodes.size(), 2u);
    QVERIFY(flow.control_links.empty());
    QVERIFY(flow.entries == std::vector<NodeId>({entry, flow.nodes.back().id}));
    action(window, "undoDraft").trigger();
    QCOMPARE(window.draft().workflows.front().nodes.size(), 1u);
    QCOMPARE(window.draft().workflows.front().nodes.front().id, entry);

    search->setText("@group");
    const auto group = std::ranges::find_if(buttons, [](auto* button) {
        return button->property("toolType").toString() == "@group";
    });
    QVERIFY(group != buttons.end() && (*group)->isVisible());
    bool closed_before_prompt = false;
    QTimer::singleShot(0, &window, [&] {
        if (auto* dialog = qobject_cast<QInputDialog*>(QApplication::activeModalWidget())) {
            closed_before_prompt = drawer->isHidden();
            dialog->reject();
        }
    });
    start(*group, threshold);
    release(*group, global_target);
    QVERIFY(closed_before_prompt);
    QCOMPARE(window.draft().workflows.front().nodes.size(), 1u);
}

void NodeUiTests::canvas_remembers_workflow_and_group_views()
{
    const auto initial = canvas_fixture();
    const auto& original = initial.workflows.front();
    const auto group = original.containment.front().parent;
    EditorWindow window(initial, canvas_registry());
    window.show();
    QVERIFY(QTest::qWaitForWindowExposed(&window));
    auto* canvas = window.findChild<QtNodes::GraphicsView*>(QStringLiteral("workflowCanvas"));
    auto* fit = window.findChild<QToolButton*>(QStringLiteral("canvasFitAll"));
    auto* actual = window.findChild<QToolButton*>(QStringLiteral("canvasActualSize"));
    auto* plus = window.findChild<QToolButton*>(QStringLiteral("canvasZoomIn"));
    auto* percent = window.findChild<QLabel*>(QStringLiteral("canvasZoomPercent"));
    QVERIFY(canvas && fit && actual && plus && percent);
    const auto center = [&] { return canvas->mapToScene(canvas->viewport()->rect().center()); };
    QCOMPARE(canvas->getScale(), 1.0);
    const auto* first = scene(window).nodeGraphicsObject(model(window).canvas_id(original.entries.front()));
    QVERIFY(canvas->mapToScene(canvas->viewport()->rect()).boundingRect().contains(first->sceneBoundingRect()));
    fit->click();
    const qreal overview = canvas->getScale();
    QVERIFY(overview < 1.0);
    QVERIFY(canvas->mapToScene(canvas->viewport()->rect()).boundingRect().contains(scene(window).itemsBoundingRect()));
    QCOMPARE(percent->text(), QStringLiteral("%1%").arg(qRound(100 * overview)));
    actual->click();
    plus->click();
    QCOMPARE(percent->text(), QStringLiteral("120%"));
    canvas->centerOn(750, 120);
    const QPointF root_center = center();

    QVERIFY(scene(window).open_group(model(window).canvas_id(group)));
    QCOMPARE(canvas->getScale(), 1.0);
    canvas->scaleDown();
    const qreal group_zoom = canvas->getScale();
    QCOMPARE(percent->text(), QStringLiteral("%1%").arg(qRound(100 * group_zoom)));
    canvas->centerOn(125, 250);
    const QPointF group_center = center();
    QVERIFY(scene(window).parent_scope());
    QCOMPARE(percent->text(), QStringLiteral("120%"));
    QVERIFY(QLineF(root_center, center()).length() <= 2.0);
    QVERIFY(scene(window).add_workflow("Second workflow"));
    QCOMPARE(canvas->getScale(), 1.0);
    QVERIFY(scene(window).select_workflow(original.id));
    QCOMPARE(percent->text(), QStringLiteral("120%"));
    QVERIFY(QLineF(root_center, center()).length() <= 2.0);
    QVERIFY(scene(window).open_group(model(window).canvas_id(group)));
    QCOMPARE(canvas->getScale(), group_zoom);
    QVERIFY(QLineF(group_center, center()).length() <= 2.0);
    window.hide();
    window.show();
    QCOMPARE(canvas->getScale(), group_zoom);
}

void NodeUiTests::saves_explicitly_arranged_positions()
{
    QTemporaryDir scratch;
    const auto catalog = canvas_registry();
    EditorWindow window(canvas_fixture(), catalog);
    action(window, "arrangeScope").trigger();
    QCOMPARE(scene(window).undoStack().count(), 1);
    const auto expected = window.draft().layouts;
    const auto dir = fs::path(scratch.path().toStdWString()) / "arranged";
    window.transfer_document(dir, SolutionTransfer::SaveAs);
    QTRY_VERIFY(!window.file_busy());
    const auto persisted = take(load_solution(dir, catalog));
    EditorWindow reopened(persisted.solution(), catalog);
    for (const auto& layout : expected) {
        for (const auto& saved : layout.nodes) {
            const auto* point = find_placement(reopened.draft(), layout.workflow, saved.node);
            QVERIFY(point);
            QCOMPARE(QPointF(point->x, point->y), QPointF(saved.x, saved.y));
        }
    }
    QVERIFY(scene(reopened).undoStack().isClean());
}

void NodeUiTests::imports_reusable_subgraphs_as_undoable_edits()
{
    QTemporaryDir scratch;
    QVERIFY(scratch.isValid());
    const fs::path root(scratch.path().toStdWString());
    const auto initial = canvas_fixture();
    const auto& flow = initial.workflows.front();
    const auto original_group = flow.containment.front().parent;
    const auto catalog = canvas_registry();
    EditorWindow window(initial, catalog);
    window.show();
    const auto host = root / "host";
    window.transfer_document(host, SolutionTransfer::SaveAs);
    QTRY_VERIFY(!window.file_busy());
    const auto original = read_manifest(host);
    auto& history = scene(window).undoStack();
    QVERIFY(scene(window).reveal_node(original_group));
    QVERIFY(action(window, "exportGroup").isEnabled() && action(window, "exportWorkflow").isEnabled());
    const auto group_package = root / L"组包";
    window.export_subgraph(group_package, original_group);
    QTRY_VERIFY(!window.file_busy());
    const auto workflow_package = root / L"流程包";
    window.export_subgraph(workflow_package);
    QTRY_VERIFY(!window.file_busy());
    QCOMPARE(history.count(), 0);

    window.import_subgraph(group_package);
    QTRY_VERIFY(!window.file_busy());
    QCOMPARE(history.count(), 1);
    const auto first = scene(window).selected_nodes().at(0);
    QVERIFY(first != original_group);
    window.import_subgraph(group_package);
    QTRY_VERIFY(!window.file_busy());
    QCOMPARE(history.count(), 2);
    const auto second = scene(window).selected_nodes().at(0);
    QVERIFY(second != first && second != original_group);
    QVERIFY(std::get<GroupConfiguration>(find_node(window.draft().workflows.front(), first)->configuration).entries
        != std::get<GroupConfiguration>(find_node(window.draft().workflows.front(), second)->configuration).entries);

    window.import_subgraph(root / "missing");
    QTRY_VERIFY(!window.file_busy());
    QCOMPARE(history.index(), 2);
    QVERIFY(scene(window).selected_nodes() == std::vector{second});
    QCOMPARE(read_manifest(host), original);
    history.undo();
    QVERIFY(!find_node(window.draft().workflows.front(), second));
    history.redo();
    QVERIFY(find_node(window.draft().workflows.front(), second));
    window.import_subgraph(workflow_package);
    QTRY_VERIFY(!window.file_busy());
    QCOMPARE(window.draft().workflows.size(), 2u);
    QVERIFY(model(window).workflow_id() == window.draft().workflows.back().id && model(window).workflow_id() != flow.id);
    window.save_document();
    QTRY_VERIFY(!window.file_busy());
    QVERIFY(history.isClean());
    const auto saved = take(load_solution(host, catalog));
    QCOMPARE(saved.solution().workflows.size(), 2u);
    QVERIFY(find_node(saved.solution().workflows.front(), first) && find_node(saved.solution().workflows.front(), second));
}

void NodeUiTests::workflow_and_clipboard_share_history()
{
    const auto initial = canvas_fixture();
    const auto& original = initial.workflows.front();
    const auto route = original.nodes[0].id;
    const auto left = original.nodes[1].id;
    EditorWindow window(initial, canvas_registry());
    window.show();
    QVERIFY(QTest::qWaitForWindowExposed(&window));

    QVERIFY(scene(window).reveal_node(route));
    scene(window).nodeGraphicsObject(model(window).canvas_id(left))->setSelected(true);
    QVERIFY(action(window, "copyNodes").isEnabled());
    action(window, "copyNodes").trigger();
    action(window, "pasteNodes").trigger();
    QCOMPARE(window.draft().workflows.front().nodes.size(), original.nodes.size() + 2);
    QCOMPARE(window.draft().workflows.front().control_links.size(), original.control_links.size() + 1);
    const auto& pasted = window.draft().workflows.front();
    const auto copied_edge = pasted.control_links.back();
    QVERIFY(copied_edge.id != original.control_links.front().id && copied_edge.source != route && copied_edge.target != left);
    QCOMPARE(copied_edge.output->text(), original.control_links.front().output->text());
    QCOMPARE(window.draft().layouts.front().nodes.size(), initial.layouts.front().nodes.size() + 2);

    action(window, "removeNodes").trigger();
    QCOMPARE(window.draft().workflows.front().nodes.size(), original.nodes.size());
    action(window, "undoDraft").trigger();
    QVERIFY(find_node(window.draft().workflows.front(), copied_edge.target));
    QVERIFY(scene(window).add_workflow("Another workflow"));
    QCOMPARE(window.draft().workflows.size(), std::size_t{2});
    const auto new_flow = window.draft().workflows.back().id;
    QVERIFY(model(window).workflow_id() == new_flow);
    QVERIFY(scene(window).add_tool(canvas_registry().descriptors().front().id, QPointF(30, 40)));
    QCOMPARE(window.draft().workflows.back().nodes.size(), std::size_t{1});
    QVERIFY(scene(window).select_workflow(original.id));
    action(window, "undoDraft").trigger();
    QCOMPARE(window.draft().workflows.back().nodes.size(), std::size_t{0});
    action(window, "undoDraft").trigger();
    QCOMPARE(window.draft().workflows.size(), std::size_t{1});
    action(window, "undoDraft").trigger();
    QCOMPARE(window.draft().workflows.front().nodes.size(), original.nodes.size());
    QVERIFY(!window.isWindowModified());
    action(window, "redoDraft").trigger();
    QVERIFY(find_node(window.draft().workflows.front(), copied_edge.target));
}

void NodeUiTests::locates_cross_scope_link()
{
    const auto initial = canvas_fixture();
    const auto& original = initial.workflows.front();
    const auto moved_node = original.nodes[1].id;
    const auto group = original.nodes[5].id;
    EditorWindow window(initial, canvas_registry());
    window.show();
    QVERIFY(scene(window).edit_draft(QStringLiteral("Move node into Group"), [&](Solution& candidate) -> Result<std::monostate> {
        candidate.workflows.front().containment.push_back({group, moved_node});
        return std::monostate{};
    }));
    auto* problems = window.findChild<QListWidget*>(QStringLiteral("editorDiagnostics"));
    QTRY_VERIFY(problems->count() == 1 && problems->item(0)->text().contains(QStringLiteral("Group boundary")));
    problems->setCurrentRow(0);
    QVERIFY(action(window, "removeDiagnosedLink").isEnabled());
    action(window, "undoDraft").trigger();
    QVERIFY(!action(window, "removeDiagnosedLink").isEnabled());
    QTRY_VERIFY(problems->count() == 0);
    action(window, "redoDraft").trigger();
    QTRY_VERIFY(problems->count() == 1 && problems->item(0)->text().contains(QStringLiteral("Group boundary")));
    problems->setCurrentRow(0);
    QTest::keyClick(problems, Qt::Key_Return);
    QVERIFY(model(window).scope() == group);
    QVERIFY(scene(window).selected_nodes() == std::vector<NodeId>{moved_node});
    QVERIFY(action(window, "removeDiagnosedLink").isEnabled());
    action(window, "removeDiagnosedLink").trigger();
    QCOMPARE(window.draft().workflows.front().control_links.size(), original.control_links.size() - 1);
    action(window, "undoDraft").trigger();
    QCOMPARE(window.draft().workflows.front().control_links.size(), original.control_links.size());
}

void NodeUiTests::repairs_legacy_integer_branch()
{
    QTemporaryDir scratch;
    QVERIFY(scratch.isValid());
    const fs::path root(scratch.path().toStdWString());
    const auto sample = fs::path{VISIONPRO_SAMPLES_DIRECTORY} / "integer-branch";
    fs::copy_file(sample / "parts.png", root / "parts.png");
    auto json = QJsonDocument::fromJson(read_manifest(sample)).object();
    auto flows = json["workflows"].toArray();
    auto flow = flows.at(0).toObject();
    auto links = flow["control_links"].toArray();
    auto extra = links.last().toObject();
    extra["id"] = QStringLiteral("4867b6db-4779-4f98-b80e-9be81c6eeef5");
    extra["output"] = QStringLiteral("pass");
    links.append(extra);
    flow["control_links"] = links;
    flows[0] = flow;
    json["workflows"] = flows;
    const auto legacy = QJsonDocument(json).toJson();
    write_manifest(root, legacy);

    EditorWindow window(take(make_empty_solution("Branch migration")), take(app::make_production_tool_registry()));
    window.show();
    window.open_document(root);
    QTRY_VERIFY(!window.file_busy());
    auto* notices = window.findChild<QListWidget*>("editorDiagnostics");
    QVERIFY(notices);
    const auto conflicts = notices->findItems(QStringLiteral("旧设置冲突"), Qt::MatchContains);
    QCOMPARE(conflicts.size(), 1);
    QCOMPARE(window.draft().workflows.front().control_links.size(), static_cast<std::size_t>(links.size() - 1));
    QVERIFY(action(window, "saveSolution").isEnabled());
    notices->setCurrentItem(conflicts.front());
    QTest::keyClick(notices, Qt::Key_Return);
    QTRY_VERIFY(window.findChild<QPushButton*>("conditionConfirm"));
    auto* dialog = window.findChild<QDialog*>("propertiesDialog");
    auto* form = dialog->findChild<QScrollArea*>();
    QTRY_VERIFY(!form->horizontalScrollBar()->isVisible() && !form->verticalScrollBar()->isVisible());
    const auto fields = dialog->findChildren<QLineEdit*>("branchRouteValue");
    QCOMPARE(fields.size(), 2);
    QCOMPARE(fields.front()->text(), QStringLiteral("1"));
    QVERIFY(fields.back()->text().isEmpty());
    fields.back()->setText("0");
    const auto shots = qEnvironmentVariable("VISIONPRO_CONDITION_SCREENSHOTS");
    if (!shots.isEmpty()) { QVERIFY(dialog->grab().save(QDir(shots).filePath("integer-branch-sample.png"))); }
    dialog->findChild<QPushButton*>("conditionConfirm")->click();
    QVERIFY(!dialog->isVisible());
    QCOMPARE(read_manifest(root), legacy);
    action(window, "saveSolution").trigger();
    QTRY_VERIFY(!window.file_busy() && notices->count() == 0);
    window.open_document(root);
    QTRY_VERIFY(!window.file_busy());
    QCOMPARE(notices->count(), 0);
    QCOMPARE(window.draft().workflows.front().control_links.size(), static_cast<std::size_t>(links.size() - 1));
    const auto& branch = window.draft().workflows.front().nodes.at(3);
    scene(window).nodeDoubleClicked(model(window).canvas_id(branch.id));
    QTRY_VERIFY(window.findChild<QDialog*>("propertiesDialog")->isVisible());
    dialog = window.findChild<QDialog*>("propertiesDialog");
    QCOMPARE(dialog->findChildren<QLineEdit*>("branchRouteValue").back()->text(), QStringLiteral("0"));
    dialog->reject();
    if (!shots.isEmpty()) {
        auto* view = window.findChild<QtNodes::GraphicsView*>("workflowCanvas");
        view->setFixedSize(812, 500);
        QCoreApplication::processEvents();
        const auto focus = scene(window).nodeGraphicsObject(model(window).canvas_id(branch.id))->sceneBoundingRect().center();
        view->centerOn(focus + QPointF(24, 56));
        QVERIFY(view->grab().save(QDir(shots).filePath("integer-branch-canvas.png")));
    }
}

void NodeUiTests::condition_status_load_notices()
{
    QTemporaryDir scratch;
    QVERIFY(scratch.isValid());
    const fs::path root(scratch.path().toStdWString());
    const auto sample = fs::path{VISIONPRO_SAMPLES_DIRECTORY} / "integer-branch";
    fs::copy_file(sample / "parts.png", root / "parts.png");
    auto legacy = read_manifest(sample);
    QCOMPARE(legacy.count("\"result_int\""), 1);
    legacy.replace("\"result_int\"", "\"module_status\"");
    write_manifest(root, legacy);

    const auto registry = take(app::make_production_tool_registry());
    EditorWindow window(take(make_empty_solution("Condition status")), registry);
    window.show();
    window.open_document(root);
    QTRY_VERIFY(!window.file_busy());
    auto* notices = window.findChild<QListWidget*>(QStringLiteral("editorDiagnostics"));
    QVERIFY(notices);
    QTRY_VERIFY(notices->isVisible() && notices->count() == 1);
    const auto& branch = window.draft().workflows.front().nodes.at(3);
    QVERIFY(notices->item(0)->text().contains(QString::fromStdString(branch.name)));
    QVERIFY(notices->item(0)->text().contains(QStringLiteral("NG")));
    QCOMPARE(read_manifest(root), legacy);
    QVERIFY(scene(window).undoStack().isClean());
    QVERIFY(action(window, "saveSolution").isEnabled());
    notices->setCurrentRow(0);
    QVERIFY(!action(window, "removeDiagnosedLink").isEnabled());
    QTest::keyClick(notices, Qt::Key_Return);
    QTRY_VERIFY(scene(window).selected_nodes() == std::vector<NodeId>{branch.id});

    action(window, "saveSolution").trigger();
    QTRY_VERIFY(!window.file_busy() && notices->count() == 0);
    QVERIFY(!action(window, "saveSolution").isEnabled());
    window.open_document(root);
    QTRY_VERIFY(!window.file_busy());
    QCOMPARE(notices->count(), 0);
    QVERIFY(!action(window, "saveSolution").isEnabled());
}

void NodeUiTests::file_operations_use_the_editor_draft()
{
    QTemporaryDir scratch;
    QVERIFY(scratch.isValid());
    const fs::path root(scratch.path().toStdWString());
    const auto first = root / L"first";
    const auto other = root / L"other";
    const auto independent = root / L"independent";
    const auto initial = canvas_fixture();
    const auto flow_id = initial.workflows.front().id;
    auto catalog = canvas_registry();
    EditorWindow window(initial, catalog);
    window.show();

    window.transfer_document(first, SolutionTransfer::SaveAs);
    QTRY_VERIFY(!window.file_busy());
    const auto original = take(load_solution(first, catalog));
    QVERIFY(original.solution().id == initial.id);
    QVERIFY(!window.isWindowModified());
    QVERIFY(!action(window, "saveSolution").isEnabled());

    const auto moved = original.solution().workflows.front().nodes[4].id;
    const CanvasMove placement{model(window).canvas_id(moved), QPointF(400, 240)};
    QVERIFY(scene(window).move_nodes(std::span{&placement, 1}));
    action(window, "saveSolution").trigger();
    QTRY_VERIFY(!window.file_busy());
    QTRY_COMPARE(window.draft().revision, original.solution().revision + 1);
    auto updated = take(load_solution(first, catalog));
    const auto stored_position = std::ranges::find(updated.solution().layouts.front().nodes, moved, &NodePlacement::node);
    QCOMPARE(QPointF(stored_position->x, stored_position->y), placement.position);
    action(window, "undoDraft").trigger();
    QCOMPARE(window.draft().revision, updated.solution().revision);
    QVERIFY(window.isWindowModified());
    action(window, "redoDraft").trigger();
    QVERIFY(!window.isWindowModified());

    window.transfer_document(other, SolutionTransfer::SaveAs);
    QTRY_VERIFY(!window.file_busy());
    const auto save_as = take(load_solution(other, catalog));
    QVERIFY(save_as.solution().id == initial.id && save_as.solution().workflows.front().id == flow_id);
    window.transfer_document(independent, SolutionTransfer::IndependentCopy);
    QTRY_VERIFY(!window.file_busy());
    const auto duplicated = take(load_solution(independent, catalog));
    QVERIFY(duplicated.solution().id == window.draft().id && duplicated.solution().id != initial.id);
    const auto& duplicated_flow = duplicated.solution().workflows.front();
    QVERIFY(duplicated_flow.id != flow_id);
    const auto& shared_input = std::get<OutputReference>(duplicated_flow.nodes[4].bindings.front().sources.front());
    QVERIFY(shared_input.workflow == duplicated_flow.id && shared_input.node == duplicated_flow.nodes[1].id);
    QCOMPARE(duplicated.solution().layouts.front().nodes[4].x, placement.position.x());

    const auto broken = root / L"broken";
    write_manifest(broken, "{broken");
    window.open_document(broken);
    QTRY_VERIFY(!window.file_busy());
    QVERIFY(window.draft().id == duplicated.solution().id);

    const auto future = root / L"future";
    auto serialized = read_manifest(first);
    const auto opening = serialized.indexOf('{');
    QVERIFY(opening >= 0);
    serialized.insert(opening + 1, "\n\"future_feature\": true,");
    write_manifest(future, serialized);
    window.open_document(future);
    QTRY_VERIFY(!window.file_busy());
    QVERIFY(window.draft().id == initial.id);
    QVERIFY(!action(window, "saveSolutionAs").isEnabled());
    QVERIFY(!scene(window).add_workflow("Would discard unknown fields"));
    QCOMPARE(read_manifest(future), serialized);
}

void NodeUiTests::saved_canvas_runs_in_cli_process()
{
    QTemporaryDir scratch;
    QVERIFY(scratch.isValid());
    const fs::path directory(scratch.path().toStdWString());
    const auto registry = take(app::make_production_tool_registry());
    const auto document = take(load_solution(fs::path(VISIONPRO_SAMPLES_DIRECTORY) / "blob-analysis", registry));
    const auto id = document.solution().workflows.front().id;
    EditorWindow window(document.solution(), registry);
    window.show();
    window.open_document(fs::path(VISIONPRO_SAMPLES_DIRECTORY) / "blob-analysis");
    QTRY_VERIFY(!window.file_busy());
    window.transfer_document(directory, SolutionTransfer::SaveAs);
    QTRY_VERIFY(!window.file_busy());
    QVERIFY(fs::exists(directory / solution_manifest_name));

    QProcess cli;
    cli.start(QStringLiteral(VISIONPRO_TEST_CLI), {QStringLiteral("run"), QStringLiteral("--solution"),
        path_text(directory / solution_manifest_name), QStringLiteral("--workflow"), QString::fromStdString(id.to_string())});
    QVERIFY(cli.waitForFinished(10000));
    const auto report = cli.readAllStandardOutput();
    QVERIFY2(cli.exitStatus() == QProcess::NormalExit && cli.exitCode() == 0, cli.readAllStandardError().constData());
    QCOMPARE(QJsonDocument::fromJson(report).object().value(QStringLiteral("status")).toString(), QStringLiteral("Succeeded"));
}

static void verify_workflow_menu(QMenu* menu)
{
    QVERIFY(menu && menu->objectName() == "workflowContextMenu");
    QStringList labels, commands;
    for (auto* choice : menu->actions()) {
        labels << (choice->isSeparator() ? "|" : choice->text());
        commands << (choice->isSeparator() ? "|" : choice->objectName());
    }
    QCOMPARE(labels, QStringList({"流程导出", "流程拷贝", "|", "设置运行间隔", "流程执行 NG 时停止", "设置流程超时时间",
        "|", "重命名", "删除"}));
    QCOMPARE(commands, QStringList({"exportWorkflowHere", "copyWorkflowHere", "|", "setWorkflowIntervalHere",
        "stopWorkflowOnNgHere", "setWorkflowTimeoutHere", "|", "renameWorkflowHere", "removeWorkflowHere"}));
    QVERIFY(menu->findChild<QAction*>("stopWorkflowOnNgHere")->isCheckable());
}

static QMenu* open_workflow_menu(QWidget* target, QPoint point)
{
    QTest::mouseClick(target, Qt::RightButton, {}, point);
    auto* menu = qobject_cast<QMenu*>(QApplication::activePopupWidget());
    QContextMenuEvent native(QContextMenuEvent::Mouse, point, target->mapToGlobal(point));
    QApplication::sendEvent(target, &native);
    if (!menu || QApplication::activePopupWidget() != menu) { throw std::runtime_error("Missing or duplicate workflow menu"); }
    verify_workflow_menu(menu);
    return menu;
}

static void choose_workflow_action(QMenu* menu, const char* command)
{
    auto* item = menu->findChild<QAction*>(command);
    QVERIFY2(item && item->isEnabled(), command);
    QTest::mouseClick(menu, Qt::LeftButton, {}, menu->actionGeometry(item).center());
}

static QLineEdit* open_workflow_time(QMenu* menu, bool interval)
{
    choose_workflow_action(menu, interval ? "setWorkflowIntervalHere" : "setWorkflowTimeoutHere");
    auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
    if (!dialog || dialog->objectName() != (interval ? "workflowIntervalDialog" : "workflowTimeoutDialog")) {
        throw std::runtime_error("Missing workflow time editor");
    }
    auto* field = dialog->findChild<QLineEdit*>("workflowMilliseconds");
    if (!field || !field->isVisible()) { throw std::runtime_error("Missing millisecond input"); }
    return field;
}

void NodeUiTests::workflow_policy_context()
{
    auto draft = canvas_fixture();
    draft.workflows.push_back(take(make_empty_solution("备用")).workflows.front());
    auto& other = draft.workflows.back();
    other.name = draft.workflows.front().name = "轮廓检测";
    const auto frame = source_key<InputId>("frame");
    other.interface.inputs.push_back({frame, "帧号", DataType::integer()});
    other.trigger = WorkflowTrigger{TriggerMode::Continuous, source_key<SchemaId>("policy.clock"), frame, 200};
    other.run_policy = {50, true, 750};
    const auto active = draft.workflows.front().id;
    const auto selected = draft.workflows.front().nodes.front().id;
    EditorWindow window(draft, canvas_registry());
    window.resize(1440, 800);
    window.show();
    QVERIFY(QTest::qWaitForWindowExposed(&window));
    auto* tabs = window.findChild<QTabBar*>("workflowSelector");
    auto* canvas = window.findChild<QtNodes::GraphicsView*>("workflowCanvas");
    QVERIFY(tabs && canvas && tabs->tabText(0) == tabs->tabText(1));
    auto& history = scene(window).undoStack();
    auto& overview = action(window, "showSolutionOverview");
    action(window, "lockWorkflowLayout").setChecked(true);
    QVERIFY(scene(window).layout_locked() && scene(window).reveal_node(selected));
    const auto center = canvas->mapToScene(canvas->viewport()->rect().center());
    const auto tab = [&] { return open_workflow_menu(tabs, tabs->tabRect(1).center()); };
    const auto policy = [&] { return find_workflow(window.draft(), other.id)->run_policy; };
    const auto checked = [](QMenu* menu) { return menu->findChild<QAction*>("stopWorkflowOnNgHere")->isChecked(); };
    auto* menu = tab();
    auto* stop = menu->findChild<QAction*>("stopWorkflowOnNgHere");
    QVERIFY(checked(menu) && stop->toolTip().contains("存图") && stop->toolTip().contains("发送"));
    menu->setActiveAction(stop);
    capture_context_menu(window, "phase3-tab");
    QTest::keyClick(menu, Qt::Key_Escape);
    QVERIFY(history.isClean() && !window.isWindowModified() && policy() == other.run_policy);

    auto* field = open_workflow_time(tab(), true);
    QCOMPARE(field->text(), QStringLiteral("50"));
    auto* dialog = field->window();
    auto* hint = dialog->findChild<QLabel*>("workflowTimeHint");
    auto* buttons = dialog->findChild<QDialogButtonBox*>();
    QVERIFY(hint && buttons && hint->text().contains("200 ms") && hint->text().contains("0"));
    QVERIFY(dialog->findChild<QLabel*>("workflowTimeTarget")->text().contains("轮廓检测"));
    capture_context_menu(*dialog, "phase3-interval");
    for (const auto& bad : QStringList{"", " ", "-1", "1.5", "2147483648", "4294967296", "10x"}) {
        field->clear();
        QTest::keyClicks(field, bad);
        QCOMPARE(field->text(), bad);
        QVERIFY(!buttons->button(QDialogButtonBox::Ok)->isEnabled());
        QTest::keyClick(field, Qt::Key_Return);
        QVERIFY(dialog->isVisible() && history.isClean() && policy() == other.run_policy);
    }
    field->setText("350");
    QVERIFY(buttons->button(QDialogButtonBox::Ok)->isEnabled() && !hint->text().contains("200 ms"));
    QTest::keyClick(field, Qt::Key_Escape);
    field = open_workflow_time(tab(), true);
    QTest::keyClick(field, Qt::Key_Return);
    QVERIFY(history.isClean() && history.count() == 0);
    field = open_workflow_time(tab(), true);
    field->setText("1");
    QTest::keyClick(field, Qt::Key_Return);
    QCOMPARE(history.index(), 1);
    QVERIFY((policy() == WorkflowRunPolicy{1, true, 750}));
    QVERIFY(model(window).workflow_id() == active && scene(window).selected_nodes() == std::vector{selected});
    QCOMPARE(canvas->mapToScene(canvas->viewport()->rect().center()), center);
    QVERIFY(find_workflow(window.draft(), other.id)->trigger == other.trigger);
    history.undo();
    QVERIFY(history.isClean() && policy() == other.run_policy);
    history.redo();
    QCOMPARE(policy().interval_ms, 1u);
    choose_workflow_action(tab(), "stopWorkflowOnNgHere");
    QVERIFY(!policy().stop_on_ng && history.index() == 2);
    history.undo();
    menu = tab();
    QVERIFY(checked(menu));
    menu->close();
    history.redo();
    overview.trigger();
    const auto card_menu = [&](const char* child) -> QMenu* {
        QApplication::processEvents();
        for (auto* card : window.findChildren<QGroupBox*>("workflowCard")) {
            if (!card->isVisible() || card->property("workflowId").toString() != QString::fromStdString(other.id.to_string())) { continue; }
            auto* target = child ? card->findChild<QWidget*>(child) : card;
            if (!target) { break; }
            return open_workflow_menu(target, target->rect().center());
        }
        throw std::runtime_error("Missing workflow card or child");
    };
    menu = card_menu("flowCardEnabled");
    QVERIFY(overview.isChecked() && !checked(menu));
    choose_workflow_action(menu, "stopWorkflowOnNgHere");
    QVERIFY(overview.isChecked() && policy().stop_on_ng && history.index() == 3);
    QVERIFY(find_workflow(window.draft(), other.id)->enabled);
    menu = card_menu(nullptr);
    QVERIFY(checked(menu));
    menu->setActiveAction(menu->findChild<QAction*>("setWorkflowTimeoutHere"));
    capture_context_menu(window, "phase3-card");
    menu->close();
    field = open_workflow_time(card_menu("openFlowSettings"), false);
    QCOMPARE(field->text(), QStringLiteral("750"));
    dialog = field->window();
    capture_context_menu(*dialog, "phase3-timeout");
    field->setText("0");
    QTest::mouseClick(dialog->findChild<QDialogButtonBox*>()->button(QDialogButtonBox::Cancel), Qt::LeftButton);
    QVERIFY(policy().timeout_ms == 750 && history.index() == 3);
    field = open_workflow_time(card_menu("flowCardTrigger"), false);
    field->setText("2147483647");
    QTest::mouseClick(field->window()->findChild<QDialogButtonBox*>()->button(QDialogButtonBox::Ok), Qt::LeftButton);
    QVERIFY(policy().timeout_ms == WorkflowRunPolicy::max_ms && history.index() == 4 && overview.isChecked());
    field = open_workflow_time(card_menu(nullptr), false);
    QCOMPARE(field->text(), QString::number(WorkflowRunPolicy::max_ms));
    field->setText("0");
    QTest::keyClick(field, Qt::Key_Return);
    QVERIFY((policy() == WorkflowRunPolicy{1, true, 0}));
    QVERIFY(overview.isChecked() && history.index() == 5 && tabs->currentIndex() == 0);
    QVERIFY(model(window).workflow_id() == active && scene(window).selected_nodes() == std::vector{selected});
    QVERIFY(window.draft().workflows.front().run_policy == WorkflowRunPolicy{});
    auto* controller = window.findChild<RunController*>();
    QVERIFY(controller && controller->runs().empty() && !controller->can_stop_trigger(other.id));
}

void NodeUiTests::workflow_policy_guards()
{
    auto draft = canvas_fixture();
    draft.workflows.push_back(take(make_empty_solution("备用")).workflows.front());
    auto& other = draft.workflows.back();
    other.enabled = false;
    other.run_policy = {100, true, 500};
    EditorWindow window(draft, canvas_registry());
    window.resize(1440, 800);
    window.show();
    QVERIFY(QTest::qWaitForWindowExposed(&window));
    auto* tabs = window.findChild<QTabBar*>("workflowSelector");
    QVERIFY(tabs);
    const auto tab = [&] { return open_workflow_menu(tabs, tabs->tabRect(1).center()); };
    const auto policy = [&] { return find_workflow(window.draft(), other.id)->run_policy; };
    auto& history = scene(window).undoStack();
    choose_workflow_action(tab(), "stopWorkflowOnNgHere");
    QVERIFY(!policy().stop_on_ng && !find_workflow(window.draft(), other.id)->enabled);
    auto* field = open_workflow_time(tab(), true);
    field->setText("301");
    history.undo();
    history.redo();
    QTest::keyClick(field, Qt::Key_Return);
    QVERIFY(history.index() == 1 && policy().interval_ms == 100);
    auto* menu = tab();
    history.undo();
    history.redo();
    choose_workflow_action(menu, "stopWorkflowOnNgHere");
    QVERIFY(history.index() == 1 && !policy().stop_on_ng);
    history.undo();
    QVERIFY(history.isClean() && policy() == other.run_policy);
    field = open_workflow_time(tab(), false);
    field->setText("600");
    QVERIFY(scene(window).remove_workflow(other.id));
    QTest::keyClick(field, Qt::Key_Return);
    QVERIFY(history.index() == 1 && !find_workflow(window.draft(), other.id));
    history.undo();
    QVERIFY(history.isClean() && policy() == other.run_policy);
    field = open_workflow_time(tab(), false);
    field->setText("600");
    field->window()->close();
    QVERIFY(history.isClean() && policy() == other.run_policy);

    QTemporaryDir local;
    QVERIFY(local.isValid());
    const fs::path directory(local.path().toStdWString());
    take(write_new_solution(directory, draft));
    const auto baseline = read_manifest(directory);
    const auto verify_disabled = [](QMenu* popup) {
        for (const auto* id : {"setWorkflowIntervalHere", "stopWorkflowOnNgHere", "setWorkflowTimeoutHere"}) {
            QVERIFY(!popup->findChild<QAction*>(id)->isEnabled());
        }
        QVERIFY(popup->findChild<QAction*>("stopWorkflowOnNgHere")->isChecked());
    };
    field = open_workflow_time(tab(), true);
    field->setText("301");
    window.open_document(directory);
    QVERIFY(window.file_busy());
    QTest::keyClick(field, Qt::Key_Return);
    QVERIFY(scene(window).undoStack().isClean() && policy() == other.run_policy);
    menu = tab();
    verify_disabled(menu);
    menu->close();
    QTRY_VERIFY(!window.file_busy());
    QVERIFY(scene(window).undoStack().isClean() && policy() == other.run_policy);
    field = open_workflow_time(tab(), false);
    QPointer<QDialog> obsolete = qobject_cast<QDialog*>(field->window());
    field->setText("601");
    auto unknown = baseline;
    unknown.insert(unknown.indexOf('{') + 1, "\"future_policy_setting\":true,");
    write_manifest(directory, unknown);
    window.open_document(directory);
    QTRY_VERIFY(!window.file_busy());
    QVERIFY(!obsolete || !obsolete->isVisible());
    QVERIFY(!action(window, "saveSolutionAs").isEnabled());
    menu = tab();
    verify_disabled(menu);
    // Keep the temporary package path out of the published screenshot.
    window.statusBar()->hide();
    capture_context_menu(window, "phase3-readonly");
    QTest::keyClick(menu, Qt::Key_Escape);
    QVERIFY(scene(window).undoStack().isClean() && policy() == other.run_policy && read_manifest(directory) == unknown);
    QVERIFY(window.findChild<RunController*>()->runs().empty());
}

void NodeUiTests::workflow_context_targets()
{
    auto draft = take(make_empty_solution("外观检测"));
    draft.workflows.push_back(take(make_empty_solution("备用")).workflows.front());
    for (auto& flow : draft.workflows) { flow.name = "轮廓检测"; }
    const auto first = draft.workflows.front().id;
    const auto second = draft.workflows.back().id;
    draft.layouts.push_back({second, {}});
    EditorWindow window(draft, take(app::make_production_tool_registry()));
    window.show();
    QVERIFY(QTest::qWaitForWindowExposed(&window));
    auto* tabs = window.findChild<QTabBar*>("workflowSelector");
    QVERIFY(tabs && tabs->count() == 2);
    auto& history = scene(window).undoStack();
    auto& overview = action(window, "showSolutionOverview");
    auto open = [&](QWidget* target, QPoint point) {
        QTest::mouseClick(target, Qt::RightButton, {}, point);
        return qobject_cast<QMenu*>(QApplication::activePopupWidget());
    };
    auto choose = [&](QMenu* menu, bool remove, bool accept) {
        verify_workflow_menu(menu);
        auto* command = menu->findChild<QAction*>(remove ? "removeWorkflowHere" : "renameWorkflowHere");
        QVERIFY(command && command->isEnabled());
        QCOMPARE(tabs->currentIndex(), 0);
        QVERIFY(model(window).workflow_id() == first);
        const auto before = QString::fromStdString(find_workflow(window.draft(), second)->name);
        const auto after = overview.isChecked() ? QStringLiteral("尺寸检测") : QStringLiteral("缺陷检测");
        QTimer response;
        bool matched = false;
        connect(&response, &QTimer::timeout, &window, [&] {
            if (auto* dialog = qobject_cast<QInputDialog*>(QApplication::activeModalWidget())) {
                matched = !remove && dialog->textValue() == before;
                dialog->setTextValue(after);
                if (accept) { dialog->accept(); } else { dialog->reject(); }
            } else if (auto* box = qobject_cast<QMessageBox*>(QApplication::activeModalWidget())) {
                matched = remove && box->text().contains(before)
                    && box->text().contains(QString::fromStdString(second.to_string()))
                    && box->defaultButton() == box->button(QMessageBox::Cancel);
                box->button(accept ? QMessageBox::Yes : QMessageBox::Cancel)->click();
            }
        });
        response.start(10);
        QTest::mouseClick(menu, Qt::LeftButton, {}, menu->actionGeometry(command).center());
        response.stop();
        QVERIFY(matched);
        QCOMPARE(tabs->currentIndex(), 0);
        QVERIFY(model(window).workflow_id() == first);
        QCOMPARE(window.draft().workflows.front().name, draft.workflows.front().name);
    };

    const auto tab = [&] { return open(tabs, tabs->tabRect(1).center()); };
    auto* first_menu = tab();
    QVERIFY(first_menu);
    const auto point = tabs->tabRect(1).center();
    QContextMenuEvent native(QContextMenuEvent::Mouse, point, tabs->mapToGlobal(point));
    QApplication::sendEvent(tabs, &native);
    QCOMPARE(QApplication::activePopupWidget(), first_menu);
    choose(first_menu, false, false);
    QCOMPARE(history.index(), 0);
    choose(tab(), false, true);
    QCOMPARE(history.index(), 1);
    QCOMPARE(tabs->tabText(1), QStringLiteral("缺陷检测"));
    QVERIFY(window.draft().workflows.back().id == second);
    action(window, "undoDraft").trigger();
    QCOMPARE(tabs->tabText(1), tabs->tabText(0));
    action(window, "redoDraft").trigger();
    auto* renamed = tab();
    QVERIFY(renamed);
    capture_context_menu(window, "phase2-workflow-tab");
    choose(renamed, true, false);
    QCOMPARE(history.index(), 1);
    choose(tab(), true, true);
    QCOMPARE(history.index(), 2);
    QVERIFY(!find_workflow(window.draft(), second) && window.draft().layouts.empty());
    action(window, "undoDraft").trigger();
    QVERIFY(find_workflow(window.draft(), second) && window.draft().layouts.size() == 1);

    overview.trigger();
    const auto card_menu = [&]() -> QMenu* {
        QApplication::processEvents();
        for (auto* card : window.findChildren<QGroupBox*>("workflowCard")) {
            if (!card->isVisible() || card->property("workflowId").toString() != QString::fromStdString(second.to_string())) { continue; }
            auto* title = card->findChild<QPushButton*>();
            return open(title, {title->width() - 20, title->height() / 2});
        }
        return nullptr;
    };
    auto* menu = card_menu();
    QVERIFY(menu && overview.isChecked());
    auto* rename = menu->findChild<QAction*>("renameWorkflowHere");
    QVERIFY(rename);
    menu->setActiveAction(rename);
    capture_context_menu(window, "phase2-workflow-card");
    QVERIFY(menu->actionGeometry(rename).width() >= menu->width() - 4);
    choose(menu, false, true);
    QCOMPARE(tabs->tabText(1), QStringLiteral("尺寸检测"));
    QVERIFY(overview.isChecked());
    choose(card_menu(), true, true);
    QVERIFY(overview.isChecked() && !find_workflow(window.draft(), second));
    action(window, "undoDraft").trigger();
    QVERIFY(overview.isChecked() && find_workflow(window.draft(), second));
    menu = tab();
    QVERIFY(menu && overview.isChecked());
    action(window, "redoDraft").trigger();
    QVERIFY(overview.isChecked() && !find_workflow(window.draft(), second));
    menu->findChild<QAction*>("renameWorkflowHere")->trigger();
    menu->findChild<QAction*>("copyWorkflowHere")->trigger();
    menu->findChild<QAction*>("stopWorkflowOnNgHere")->trigger();
    menu->findChild<QAction*>("setWorkflowIntervalHere")->trigger();
    QVERIFY(!QApplication::activeModalWidget());
    menu->close();
    QCOMPARE(history.index(), 3);
    QVERIFY(model(window).workflow_id() == first);
}

void NodeUiTests::workflow_removal_references()
{
    auto draft = canvas_fixture();
    draft.workflows.push_back(take(make_empty_solution("备用")).workflows.front());
    const auto active = draft.workflows.front().id;
    const auto target = draft.workflows.back().id;
    const auto catalog = canvas_registry();
    auto blocked = [&](const QString& expected) {
        ControlGraphModel graph(draft, active, catalog);
        ControlScene canvas(graph);
        QSignalSpy errors(&canvas, &ControlScene::edit_failed);
        QVERIFY(!canvas.remove_workflow(target));
        QCOMPARE(errors.size(), 1);
        QVERIFY(errors.front().front().toString().contains(expected));
        QCOMPARE(canvas.undoStack().count(), 0);
        QVERIFY(find_workflow(graph.draft(), target));
    };
    draft.format_version = solution_graph_manifest_version;
    draft.graph = SolutionGraph{{target}, {}, {}};
    blocked("方案入口");
    draft.graph = SolutionGraph{{active}, {{active, target}}, {}};
    blocked("控制连线");
    draft.graph = SolutionGraph{{active}, {}, {{target, source_key<OutputId>("value"), active, source_key<InputId>("input")}}};
    blocked("端口映射");
    draft.graph.reset();
    const auto device = take(IdFactory::generate<ResourceId>());
    draft.camera_trigger_routes.push_back({device, {target}});
    blocked("相机硬触发");
    draft.camera_trigger_routes.clear();
    draft.communication_events.push_back({take(IdFactory::generate<CommunicationEventId>()), "触发", false,
        device, TcpFrameEvent{}, {{target}}});
    blocked("通信接收事件");
    draft.communication_events.clear();
    draft.communication_signals.push_back({take(IdFactory::generate<CommunicationSignalId>()), "完成", false,
        device, WorkflowStateSignal{WorkflowSignalState::Idle, target, 1}, TcpSignalPayload{}});
    blocked("通信发送事件");
    draft.communication_signals.clear();
    auto& source = std::get<OutputReference>(draft.workflows.front().nodes.at(4).bindings.front().sources.front());
    source.selector.push_back(DynamicElementSelection{IndexInputReference{target, {}, source_key<InputId>("index"), {}}});
    blocked("模块结果");
    source.selector.clear();

    QTemporaryDir local;
    QVERIFY(local.isValid());
    QSettings settings(local.filePath("layout.ini"), QSettings::IniFormat);
    settings.setValue(QStringLiteral("runtime/layout/") + QString::fromStdString(draft.id.to_string()),
        QByteArray(R"({"version":1,"pages":1,"items":[{"kind":4,"title":"","page":1,"x":0,"y":0,"width":1,"height":1,"commands":0,"source":{"workflow":"ID"}}]})")
            .replace("ID", QByteArray::fromStdString(target.to_string())));
    EditorWindow window(draft, catalog, nullptr, &settings);
    window.show();
    QVERIFY(QTest::qWaitForWindowExposed(&window));
    auto* tabs = window.findChild<QTabBar*>("workflowSelector");
    QVERIFY(tabs);
    QTest::mouseClick(tabs, Qt::RightButton, {}, tabs->tabRect(1).center());
    auto* menu = qobject_cast<QMenu*>(QApplication::activePopupWidget());
    verify_workflow_menu(menu);
    auto* remove = menu->findChild<QAction*>("removeWorkflowHere");
    QVERIFY(remove && !remove->isEnabled() && remove->toolTip().contains("运行界面"));
    QVERIFY(menu->findChild<QAction*>("copyWorkflowHere")->isEnabled());
    QVERIFY(menu->findChild<QAction*>("exportWorkflowHere")->isEnabled());
    for (const auto* id : {"setWorkflowIntervalHere", "stopWorkflowOnNgHere", "setWorkflowTimeoutHere"}) {
        QVERIFY(menu->findChild<QAction*>(id)->isEnabled());
    }
    QTest::keyClick(menu, Qt::Key_Escape);
    QCOMPARE(scene(window).undoStack().count(), 0);
}

} // namespace visionpro::ui

QTEST_MAIN(visionpro::ui::NodeUiTests)
