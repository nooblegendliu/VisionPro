#include "node_ui_tests.hpp"
#include "empty_solution.hpp"
#include "image_source_fields.hpp"
#include "control_scene.hpp"
#include "editor_window.hpp"
#include "workspace_toolbox.hpp"

#include <QtNodes/GraphicsView>
#include <QAction>
#include <QAbstractButton>
#include <QApplication>
#include <QInputDialog>
#include <QLineEdit>
#include <QSlider>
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
    const auto center = (*tile)->rect().center();
    QMouseEvent press(QEvent::MouseButtonPress, center, (*tile)->mapToGlobal(center),
        Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
    QApplication::sendEvent(*tile, &press);
    const auto drag_position = center + QPoint(QApplication::startDragDistance() + 2, 0);
    QMouseEvent move(QEvent::MouseMove, drag_position, (*tile)->mapToGlobal(drag_position),
        Qt::NoButton, Qt::LeftButton, Qt::NoModifier);
    QApplication::sendEvent(*tile, &move);
    QMouseEvent release(QEvent::MouseButtonRelease, (*tile)->mapFromGlobal(global_target), global_target,
        Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
    QApplication::sendEvent(*tile, &release);
    QCOMPARE(window.draft().workflows.front().nodes.size(), original.workflows.front().nodes.size() + 1);
    const auto& node = window.draft().workflows.front().nodes.back();
    QCOMPARE(std::get<ToolConfiguration>(node.configuration).type.text(), std::string_view("visionpro.logic.format"));
    const auto& placement = window.draft().layouts.front().nodes.back();
    QCOMPARE(placement.node, node.id);
    QCOMPARE(QPointF(placement.x, placement.y), expected_position);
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

} // namespace visionpro::ui

QTEST_MAIN(visionpro::ui::NodeUiTests)
