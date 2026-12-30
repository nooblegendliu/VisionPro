#include "node_ui_tests.hpp"
#include "canvas_fixture.hpp"
#include "context_menu_capture.hpp"
#include "control_scene.hpp"
#include "editor_window.hpp"
#include "image_source_fields.hpp"
#include "integer_branch.hpp"
#include "production_tool_catalog.hpp"
#include "run_controller.hpp"
#include "workspace_toolbox.hpp"

#include <simulation.hpp>
#include <QtNodes/internal/ConnectionGraphicsObject.hpp>
#include <QtNodes/internal/NodeGraphicsObject.hpp>
#include <QApplication>
#include <QCheckBox>
#include <QClipboard>
#include <QDialog>
#include <QFile>
#include <QLineEdit>
#include <QUndoStack>

#include <algorithm>
#include <array>
#include <stdexcept>

namespace visionpro::ui {
namespace {
using namespace core;
using namespace workflow;

template<class T> T take(Result<T> value)
{
    if (const auto* error = std::get_if<Diagnostic>(&value)) { throw std::runtime_error(error->message); }
    return std::get<T>(std::move(value));
}

Solution sample(const ToolRegistry& registry, const char* name)
{
    return take(infrastructure::load_solution(std::filesystem::path(VISIONPRO_SAMPLES_DIRECTORY) / name, registry)).solution();
}

struct Canvas {
    explicit Canvas(EditorWindow& window)
        : view(dynamic_cast<WorkflowCanvas&>(*window.findChild<QGraphicsView*>("workflowCanvas"))),
          scene(dynamic_cast<ControlScene&>(*view.scene())),
          graph(static_cast<ControlGraphModel&>(scene.graphModel())) {}

    QPoint center(NodeId id) const
    {
        auto* item = scene.nodeGraphicsObject(graph.canvas_id(id));
        if (!item) { throw std::runtime_error("Missing test node"); }
        return view.mapFromScene(item->sceneBoundingRect().center());
    }

    QMenu* open(QPoint point) const
    {
        QTest::mouseClick(view.viewport(), Qt::RightButton, {}, point);
        auto* menu = qobject_cast<QMenu*>(QApplication::activePopupWidget());
        if (!menu || menu->objectName() != "canvasContextMenu") { throw std::runtime_error("Missing canvas menu"); }
        return menu;
    }

    WorkflowCanvas& view;
    ControlScene& scene;
    ControlGraphModel& graph;
};

QStringList labels(QMenu* menu)
{
    QStringList result;
    for (auto* action : menu->actions()) { result << (action->isSeparator() ? "|" : action->text()); }
    return result;
}

QAction* item(QMenu* menu, const QString& label)
{
    for (auto* action : menu->actions()) {
        if (action->text() == label) { return action; }
    }
    throw std::runtime_error(("Missing menu item " + label).toStdString());
}

void click(QMenu* menu, const QString& label)
{
    auto* action = item(menu, label);
    QVERIFY(action->isEnabled());
    QTest::mouseClick(menu, Qt::LeftButton, {}, menu->actionGeometry(action).center());
}

QMenu* submenu(QMenu* menu, const QString& label)
{
    auto* action = item(menu, label);
    QTest::mouseMove(menu->windowHandle(), menu->actionGeometry(action).center());
    if (!QTest::qWaitFor([&] { return action->menu()->isVisible(); }, 1500)) {
        throw std::runtime_error("Tool submenu did not open");
    }
    return action->menu();
}

} // namespace

void NodeUiTests::canvas_menu_batch_commands()
{
    const auto registry = take(app::make_production_tool_registry());
    auto draft = sample(registry, "blob-analysis");
    std::swap(draft.workflows[0], draft.workflows[1]);
    auto& original = draft.workflows.front();
    original.nodes[1].enabled = false;
    const auto a = original.nodes[0].id, b = original.nodes[1].id, c = original.nodes[2].id, d = original.nodes[3].id;
    EditorWindow window(draft, registry);
    window.show();
    QVERIFY(QTest::qWaitForWindowExposed(&window));
    Canvas canvas(window);
    auto& history = canvas.scene.undoStack();
    auto& view = canvas.view;
    view.restore_view(1, {100, 180});
    const auto start = canvas.center(a) - QPoint(90, 40);
    const auto end = canvas.center(c) + QPoint(90, 40);
    QTest::keyPress(&view, Qt::Key_Shift);
    QTest::mousePress(view.viewport(), Qt::LeftButton, Qt::ShiftModifier, start);
    QMouseEvent drag(QEvent::MouseMove, end, view.viewport()->mapToGlobal(end), Qt::NoButton, Qt::LeftButton, Qt::ShiftModifier);
    QApplication::sendEvent(view.viewport(), &drag);
    QTest::mouseRelease(view.viewport(), Qt::LeftButton, Qt::ShiftModifier, end);
    QTest::keyRelease(&view, Qt::Key_Shift);
    const std::array selection{a, b, c};
    QVERIFY(std::ranges::is_permutation(canvas.scene.selected_nodes(), selection));
    const auto enabled = [&](NodeId id) { return find_node(window.draft().workflows.front(), id)->enabled; };
    auto* menu = canvas.open(canvas.center(b) + QPoint(52, 0));
    QVERIFY(std::ranges::is_permutation(canvas.scene.selected_nodes(), selection));
    QCOMPARE(labels(menu), QStringList({"复制", "删除", "|", "启用", "禁用"}));
    capture_context_menu(window, "mixed-selection");
    click(menu, "禁用");
    QCOMPARE(history.index(), 1);
    QVERIFY(!enabled(a) && !enabled(b) && !enabled(c) && enabled(d));
    QVERIFY(canvas.scene.node_badge(canvas.graph.canvas_id(c)).disabled);
    QCOMPARE(window.draft().workflows.front().control_links.size(), original.control_links.size());
    history.undo();
    QVERIFY(enabled(a) && !enabled(b) && enabled(c));
    history.redo();
    QVERIFY(!enabled(a) && !enabled(b) && !enabled(c));
    menu = canvas.open(canvas.center(a));
    QCOMPARE(labels(menu), QStringList({"复制", "删除", "|", "启用"}));
    click(menu, "启用");
    menu = canvas.open(canvas.center(c));
    QCOMPARE(labels(menu), QStringList({"复制", "删除", "|", "禁用"}));
    click(menu, "删除");
    QCOMPARE(window.draft().workflows.front().nodes.size(), 1u);
    QVERIFY(find_node(window.draft().workflows.front(), d));
    history.undo();
    QCOMPARE(history.index(), 2);
    QVERIFY(enabled(a) && enabled(b) && enabled(c));
    QVERIFY(!canvas.scene.set_nodes_enabled(std::array{a, draft.workflows.back().nodes.front().id}, false));
    QVERIFY(enabled(a));
    QCOMPARE(history.index(), 2);

    menu = canvas.open(canvas.center(d));
    QVERIFY(canvas.scene.selected_nodes() == std::vector<NodeId>{d});
    QCOMPARE(labels(menu), QStringList({"复制", "删除", "|", "禁用", "|", "属性…", "调试所选模块…"}));
    QTest::keyClick(menu, Qt::Key_Escape);
    menu = canvas.open(canvas.center(a));
    QVERIFY(!labels(menu).contains("调试所选模块…"));
    QTest::keyClick(menu, Qt::Key_Escape);
    menu = canvas.open(canvas.center(b) + QPoint(52, 0));
    capture_context_menu(window, "module");
    click(menu, "属性…");
    auto* properties = window.findChild<QDialog*>("propertiesDialog");
    QTRY_VERIFY(properties && properties->isVisible());
    const auto toggle = [&] { return properties->findChild<QCheckBox*>("nodeEnabled"); };
    QTRY_VERIFY(toggle() && toggle()->isChecked());
    click(canvas.open(canvas.center(b)), "禁用");
    QTRY_VERIFY(toggle() && !toggle()->isChecked());
    toggle()->click();
    QVERIFY(enabled(b));
    properties->close();
    menu = canvas.open(canvas.center(b));
    QVERIFY(canvas.scene.reveal_node(c));
    click(menu, "删除");
    QCOMPARE(window.draft().workflows.front().nodes.size(), original.nodes.size());
    QVERIFY(window.findChild<RunController*>()->runs().empty());
}

void NodeUiTests::canvas_menu_placement_and_paste()
{
    const auto registry = take(app::make_production_tool_registry());
    auto draft = sample(registry, "blob-analysis");
    draft.layouts.front().nodes.front().x = 40;
    const auto& original = draft.workflows.front();
    const auto a = original.nodes.front().id, b = original.nodes[1].id;
    EditorWindow window(draft, registry);
    window.show();
    QVERIFY(QTest::qWaitForWindowExposed(&window));
    Canvas canvas(window);
    auto& view = canvas.view;
    auto& scene = canvas.scene;
    window.findChild<QAction*>("lockWorkflowLayout")->trigger();
    QVERIFY(scene.layout_locked());
    view.restore_view(1.25, {215, 115});
    auto point = view.mapFromScene(QPointF(175, 35));
    auto* menu = canvas.open(point);
    QCOMPARE(labels(menu), QStringList({"粘贴", "|", "采集", "定位", "图像处理", "逻辑工具", "通信"}));
    QVERIFY(!item(menu, "粘贴")->isEnabled());
    const auto logic = labels(item(menu, "逻辑工具")->menu());
    QVERIFY(logic.contains("工具组") && logic.contains("循环"));
    auto* acquisition = submenu(menu, "采集");
    capture_context_menu(window, "tool-menu");
    const auto position = view.mapToScene(point);
    click(acquisition, "图像源");
    const auto& edited = window.draft().workflows.front();
    QCOMPARE(edited.nodes.size(), original.nodes.size() + 1);
    QVERIFY(is_image_source(&edited.nodes.back()));
    const auto placed = [&](NodeId id) {
        const auto* p = find_placement(window.draft(), original.id, id);
        if (!p) { throw std::runtime_error("Missing placement"); }
        return QPointF(p->x, p->y);
    };
    QCOMPARE(placed(edited.nodes.back().id), position);
    QCOMPARE(edited.control_links.size(), original.control_links.size());
    scene.undoStack().undo();

    QTest::mouseClick(view.viewport(), Qt::LeftButton, {}, canvas.center(a));
    QTest::mouseClick(view.viewport(), Qt::LeftButton, Qt::ControlModifier, canvas.center(b));
    click(canvas.open(canvas.center(b)), "复制");
    QVERIFY(scene.can_paste_nodes());
    view.restore_view(1.45, {125, 40});
    point = view.mapFromScene(QPointF(-75, -95));
    const auto anchor = view.mapToScene(point);
    click(canvas.open(point), "粘贴");
    const auto& pasted = window.draft().workflows.front();
    QCOMPARE(pasted.nodes.size(), original.nodes.size() + 2);
    QCOMPARE(pasted.control_links.size(), original.control_links.size() + 1);
    const auto edge = pasted.control_links.back();
    QVERIFY(edge.source != a && edge.target != b);
    QCOMPARE(placed(edge.source), anchor + QPointF(40, 0));
    QCOMPARE(placed(edge.target), anchor + QPointF(0, 120));
    const auto& clone = *find_node(pasted, edge.target);
    QVERIFY(std::ranges::any_of(clone.bindings, [&](const auto& binding) {
        return std::ranges::any_of(binding.sources, [&](const auto& source) {
            const auto* output = std::get_if<OutputReference>(&source);
            return output && output->node == edge.source && output->workflow == original.id;
        });
    }));
    view.setFocus();
    QTest::keyClick(&view, Qt::Key_V, Qt::ControlModifier);
    QCOMPARE(window.draft().workflows.front().nodes.size(), original.nodes.size() + 4);
    QCOMPARE(placed(window.draft().workflows.front().control_links.back().target), QPointF(28, 148));
    window.findChild<QAction*>("pasteNodes")->trigger();
    QCOMPARE(placed(window.draft().workflows.front().control_links.back().target), QPointF(56, 176));

    QVERIFY(scene.select_workflow(draft.workflows.back().id));
    menu = canvas.open({70, 80});
    QVERIFY(!item(menu, "粘贴")->isEnabled());
    menu->close();
    QVERIFY(scene.select_workflow(original.id));
    point = {74, 80};
    const auto group_position = view.mapToScene(point);
    click(submenu(canvas.open(point), "逻辑工具"), "工具组");
    QCOMPARE(scene.selected_nodes().size(), 1u);
    const auto group = scene.selected_nodes().front();
    QCOMPARE(placed(group), group_position);
    QVERIFY(scene.open_group(canvas.graph.canvas_id(group)));
    view.restore_view(1.3, {-50, -80});
    point = {145, 108};
    const auto nested = view.mapToScene(point);
    menu = canvas.open(point);
    QVERIFY(!item(menu, "粘贴")->isEnabled());
    click(submenu(menu, "图像处理"), "图像二值化");
    const auto child = scene.selected_nodes().front();
    QCOMPARE(placed(child), nested);
    const auto& relation = window.draft().workflows.front().containment.back();
    QVERIFY(relation.parent == group && relation.child == child && canvas.graph.scope() == group);
    click(canvas.open(canvas.center(child)), "复制");
    point = {196, 230};
    const auto nested_copy = view.mapToScene(point);
    click(canvas.open(point), "粘贴");
    QCOMPARE(placed(scene.selected_nodes().front()), nested_copy);
    QVERIFY(window.draft().workflows.front().containment.back().parent == group);
    QVERIFY(scene.parent_scope());
    QVERIFY(!scene.can_paste_nodes());
    point = {112, 270};
    click(submenu(canvas.open(point), "逻辑工具"), "循环");
    const auto loop = scene.selected_nodes().front();
    QVERIFY(std::get<GroupConfiguration>(find_node(window.draft().workflows.front(), loop)->configuration).loop);
    menu = canvas.open(canvas.center(loop));
    QVERIFY(!labels(menu).contains("调试所选工具组…") && !labels(menu).contains("调试所选模块…"));
    menu->close();
    QVERIFY(window.findChild<RunController*>()->runs().empty());
}

void NodeUiTests::canvas_menu_disconnect()
{
    const auto registry = take(app::make_production_tool_registry());
    const auto draft = sample(registry, "integer-branch");
    const auto& flow = draft.workflows.front();
    EditorWindow window(draft, registry);
    window.show();
    QVERIFY(QTest::qWaitForWindowExposed(&window));
    Canvas canvas(window);
    auto& view = canvas.view;
    auto& scene = canvas.scene;
    const auto& graph = canvas.graph;
    const auto disconnect = [&](const ControlLink& link) {
        const QtNodes::ConnectionId id{graph.canvas_id(link.source), 0, graph.canvas_id(link.target), 0};
        auto* wire = scene.connectionGraphicsObject(id);
        QVERIFY(wire);
        const auto midpoint = wire->mapToScene((wire->out() + wire->in()) * 0.5);
        view.restore_view(1, midpoint);
        auto* menu = canvas.open(view.mapFromScene(midpoint));
        QCOMPARE(labels(menu), QStringList({"删除"}));
        capture_context_menu(window, link.output ? "branch-wire" : "wire");
        click(menu, "删除");
        QVERIFY(!graph.connectionExists(id));
        QCOMPARE(window.draft().workflows.front().nodes.size(), flow.nodes.size());
        QCOMPARE(window.draft().workflows.front().control_links.size(), flow.control_links.size() - 1);
    };
    const auto link = flow.control_links.front();
    QVERIFY(scene.reveal_node(link.target));
    disconnect(link);
    const auto& before = *find_node(flow, link.target);
    const auto& after = *find_node(window.draft().workflows.front(), link.target);
    QCOMPARE(before.bindings.size(), after.bindings.size());
    QVERIFY(std::ranges::equal(before.bindings, after.bindings, {}, &Binding::sources, &Binding::sources));
    scene.undoStack().undo();
    const auto edge = flow.control_links.back();
    const auto routes = [&] {
        auto* source = find_node(window.draft().workflows.front(), edge.source);
        return take(tools::integer_branch::decode_routes(*source_value(*source, "routes")));
    };
    const auto initial = routes();
    QVERIFY(initial.size() >= 2);
    disconnect(edge);
    QCOMPARE(routes().size(), initial.size() - 1);
    scene.undoStack().undo();
    QVERIFY(routes() == initial);
    QVERIFY(window.draft().workflows.front().control_links.back().id == edge.id);
}

void NodeUiTests::canvas_menu_permissions()
{
    const auto registry = take(ToolRegistry::create(tools::simulation_registrations()));
    const auto initial = canvas_fixture();
    const auto first = initial.workflows.front().nodes.front().id;
    EditorWindow window(initial, registry);
    window.show();
    QVERIFY(QTest::qWaitForWindowExposed(&window));
    Canvas canvas(window);
    auto& scene = canvas.scene;
    QVERIFY(scene.reveal_node(first));
    click(canvas.open(canvas.center(first)), "复制");
    auto* search = window.findChild<QLineEdit*>("toolSearch");
    QVERIFY(search);
    search->setText("copy");
    search->setFocus();
    QTRY_VERIFY(search->hasFocus());
    search->selectAll();
    QTest::keyClick(search, Qt::Key_C, Qt::ControlModifier);
    QCOMPARE(QApplication::clipboard()->text(), QStringLiteral("copy"));
    QTest::keyClick(search, Qt::Key_Delete);
    QVERIFY(search->text().isEmpty());
    QTest::keyClick(search, Qt::Key_V, Qt::ControlModifier);
    QCOMPARE(search->text(), QStringLiteral("copy"));
    QCOMPARE(scene.undoStack().count(), 0);
    QTest::keyClick(search, Qt::Key_Escape);

    auto* run = window.findChild<QAction*>("runWorkflow");
    QVERIFY(run && run->isEnabled());
    run->trigger();
    auto* controller = window.findChild<RunController*>();
    QVERIFY(!controller->can_submit(initial.workflows.front()));
    auto* menu = canvas.open(canvas.center(first));
    QVERIFY(!item(menu, "调试所选模块…")->isEnabled());
    QCOMPARE(item(menu, "删除")->isEnabled(), window.findChild<QAction*>("removeNodes")->isEnabled());
    menu->close();
    QTRY_VERIFY(controller->can_start());
    QCOMPARE(controller->runs().size(), 1u);

    QTemporaryDir dir;
    QVERIFY(dir.isValid());
    const std::filesystem::path path(dir.path().toStdWString());
    window.transfer_document(path / "editable", infrastructure::SolutionTransfer::SaveAs);
    QVERIFY(window.file_busy());
    menu = canvas.open(canvas.center(first));
    QVERIFY(!item(menu, "禁用")->isEnabled() && !item(menu, "删除")->isEnabled());
    menu->close();
    QTRY_VERIFY(!window.file_busy());
    QFile file(dir.filePath("editable/solution.json"));
    QVERIFY(file.open(QIODevice::ReadOnly));
    auto manifest = file.readAll();
    file.close();
    manifest.insert(manifest.indexOf('{') + 1, "\"future_feature\":true,");
    QVERIFY(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
    QCOMPARE(file.write(manifest), manifest.size());
    file.close();
    window.open_document(path / "editable");
    QTRY_VERIFY(!window.file_busy());
    QVERIFY(!window.findChild<QAction*>("saveSolutionAs")->isEnabled());
    Canvas readonly(window);
    QVERIFY(readonly.scene.reveal_node(first));
    menu = readonly.open(readonly.center(first));
    QVERIFY(item(menu, "复制")->isEnabled() && item(menu, "属性…")->isEnabled());
    QVERIFY(!item(menu, "禁用")->isEnabled() && !item(menu, "删除")->isEnabled());
    QVERIFY(!item(menu, "调试所选模块…")->isEnabled());
    click(menu, "复制");
    menu = readonly.open({20, 20});
    QVERIFY(!item(menu, "粘贴")->isEnabled());
    QVERIFY(!item(menu, "逻辑工具")->isEnabled());
    menu->close();
    QCOMPARE(readonly.scene.undoStack().count(), 0);
}

} // namespace visionpro::ui
