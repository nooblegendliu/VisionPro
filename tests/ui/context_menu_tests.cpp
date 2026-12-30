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
#include <visionpro/infrastructure/camera_trigger_route.hpp>
#include <visionpro/workflow/threshold_migration.hpp>
#include <QtNodes/internal/ConnectionGraphicsObject.hpp>
#include <QtNodes/internal/NodeGraphicsObject.hpp>
#include <QApplication>
#include <QCheckBox>
#include <QClipboard>
#include <QComboBox>
#include <QContextMenuEvent>
#include <QDialog>
#include <QFile>
#include <QFileDialog>
#include <QGroupBox>
#include <QInputDialog>
#include <QLineEdit>
#include <QMessageBox>
#include <QPushButton>
#include <QScopeGuard>
#include <QStatusBar>
#include <QTabBar>
#include <QTimer>
#include <QTreeWidget>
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
        QContextMenuEvent context(QContextMenuEvent::Mouse, point, view.viewport()->mapToGlobal(point));
        QApplication::sendEvent(view.viewport(), &context);
        if (QApplication::activePopupWidget() != menu) { throw std::runtime_error("Duplicate canvas menu"); }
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

void NodeUiTests::queries_module_instances()
{
    const auto registry = take(app::make_production_tool_registry());
    auto draft = sample(registry, "blob-analysis");
    auto& first = draft.workflows.front();
    auto& other = draft.workflows.back();
    first.nodes.front().name = other.nodes.front().name = "Mark_X";
    EditorWindow window(draft, registry);
    window.show();
    QVERIFY(QTest::qWaitForWindowExposed(&window));
    Canvas canvas(window);
    auto& scene = canvas.scene;
    QVERIFY(scene.add_group("外层", {350, 50}));
    QVERIFY(scene.open_group(canvas.graph.canvas_id(scene.selected_nodes().front())));
    QVERIFY(scene.add_group("内层", {30, 30}, ControlScene::GroupKind::Loop));
    const auto loop = scene.selected_nodes().front();
    QVERIFY(scene.open_group(canvas.graph.canvas_id(loop)));
    QVERIFY(scene.add_group("Mark_X", {20, 50}));
    const auto nested = scene.selected_nodes().front();
    QVERIFY(scene.reveal_node(first.nodes.front().id));
    const auto depth = scene.undoStack().index();
    const auto search = [&] {
        auto* menu = canvas.open({48, 68});
        item(menu, "模块查询")->setData("@loop"); // non-tool actions must not dispatch as tools
        click(menu, "模块查询");
        auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
        if (!dialog || dialog->objectName() != "moduleQuery") { throw std::runtime_error("Missing module query"); }
        dialog->findChild<QLineEdit*>()->setText("  mArK_x ");
        return dialog;
    };
    auto* dialog = search();
    auto* tree = dialog->findChild<QTreeWidget*>();
    auto matches = [&] {
        QList<QTreeWidgetItem*> rows;
        for (auto* row : tree->findItems("*", Qt::MatchWildcard)) { if (!row->isHidden()) { rows << row; } }
        return rows;
    };
    QCOMPARE(matches().size(), 2);
    QCOMPARE(matches().back()->text(1), QString("外层 / 内层"));
    dialog->findChild<QComboBox*>()->setCurrentIndex(1);
    QCOMPARE(matches().size(), 3);
    capture_context_menu(*dialog, "phase2-query");
    dialog->findChild<QLineEdit*>()->setText("no-such-module");
    QVERIFY(matches().isEmpty());
    QTest::keyClick(dialog, Qt::Key_Escape);
    QCOMPARE(scene.selected_nodes(), std::vector{first.nodes.front().id});
    QVERIFY(!canvas.graph.scope());
    dialog = search();
    tree = dialog->findChild<QTreeWidget*>();
    QTest::mouseClick(tree->viewport(), Qt::LeftButton, {}, tree->visualItemRect(matches().back()).center());
    QCOMPARE(scene.selected_nodes(), std::vector{nested});
    QVERIFY(canvas.graph.scope() == loop);
    dialog = search();
    tree = dialog->findChild<QTreeWidget*>();
    dialog->findChild<QComboBox*>()->setCurrentIndex(1);
    tree->setCurrentItem(matches().back());
    QTest::keyClick(tree, Qt::Key_Return);
    QVERIFY(canvas.graph.workflow_id() == other.id);
    QCOMPARE(scene.selected_nodes(), std::vector{other.nodes.front().id});
    QCOMPARE(scene.undoStack().index(), depth);
    QVERIFY(window.findChild<RunController*>()->runs().empty());
    QPointer<QDialog> stale = search();
    scene.undoStack().undo();
    QVERIFY(!stale || !stale->isVisible());
    QVERIFY(!find_node(window.draft().workflows.front(), nested));
}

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
    QCOMPARE(labels(menu), QStringList({"复制", "删除", "|", "禁用", "|", "复制参数", "粘贴参数", "重置参数",
                                       "|", "属性…", "调试所选模块…"}));
    for (const auto* label : {"复制参数", "粘贴参数", "重置参数"}) { QVERIFY(!item(menu, label)->isEnabled()); }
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

void NodeUiTests::transfers_module_parameters()
{
    const auto registry = take(app::make_production_tool_registry());
    auto draft = sample(registry, "blob-analysis");
    std::swap(draft.workflows[0], draft.workflows[1]);
    auto& flow = draft.workflows.front();
    auto& src = flow.nodes[1];
    QVERIFY(is_image_threshold(&src));
    const auto a = src.id, blob = flow.nodes[2].id;
    set_source_value(src, "low_threshold", ConfigValue::integer(50));
    set_source_value(src, "high_threshold", ConfigValue::integer(180));
    EditorWindow window(draft, registry);
    window.show();
    QVERIFY(QTest::qWaitForWindowExposed(&window));
    Canvas canvas(window);
    auto& scene = canvas.scene;
    auto& history = scene.undoStack();
    const auto menu_for = [&](NodeId id) {
        if (!scene.reveal_node(id)) { throw std::runtime_error("Missing target"); }
        return canvas.open(canvas.center(id));
    };
    const auto text = QApplication::clipboard()->text();
    click(menu_for(a), "复制");
    click(menu_for(a), "复制参数");
    QCOMPARE(history.index(), 0);
    QVERIFY(scene.can_paste_nodes());
    QVERIFY(scene.paste_nodes(QPointF{290, 120}));
    const auto b = scene.selected_nodes().front();
    const auto dest = [&]() -> const Node& { return *find_node(window.draft().workflows.front(), b); };
    const auto change = [&](auto modify) {
        return scene.edit_draft("Edit constants", [&](Solution& candidate) -> Result<std::monostate> {
            auto& nodes = candidate.workflows.front().nodes;
            modify(nodes[1], nodes.back());
            return std::monostate{};
        });
    };
    QVERIFY(change([](Node& source, Node& target) {
        set_source_value(source, "low_threshold", ConfigValue::integer(77));
        set_source_value(target, "low_threshold", ConfigValue::integer(100));
        set_source_value(target, "high_threshold", ConfigValue::integer(220));
        set_source_value(target, "gaussian_kernel", ConfigValue::integer(7));
        set_source_value(target, "output_mask", ConfigValue::boolean(false));
        target.name = "保留名称";
        target.enabled = false;
    }));
    const auto before = dest();
    const auto level = history.index();
    auto* menu = menu_for(blob);
    QVERIFY(!item(menu, "粘贴参数")->isEnabled());
    menu->close();
    QCoreApplication::processEvents();
    canvas.view.restore_view(1, {355, 160});
    menu = menu_for(b);
    menu->setActiveAction(item(menu, "粘贴参数"));
    capture_context_menu(window, "phase2-parameters");
    click(menu, "粘贴参数");
    QCOMPARE(history.index(), level + 1);
    const auto equals = [&](const char* id, int value) {
        auto* v = source_value(dest(), id);
        return v && *v == ConfigValue::integer(value);
    };
    QVERIFY(equals("low_threshold", 50) && equals("high_threshold", 180) && equals("gaussian_kernel", 7));
    QVERIFY(!dest().enabled && dest().name == before.name && !source_flag(dest(), "output_mask", true));
    QVERIFY(dest().display_styles == before.display_styles);
    for (const auto& binding : before.bindings) {
        if (binding.target == BindingTarget{source_key<ParameterId>("low_threshold")}
            || binding.target == BindingTarget{source_key<ParameterId>("high_threshold")}) { continue; }
        const auto found = std::ranges::find(dest().bindings, binding.target, &Binding::target);
        QVERIFY(found != dest().bindings.end() && found->sources == binding.sources);
    }
    click(menu_for(b), "粘贴参数");
    QCOMPARE(history.index(), level + 1);
    history.undo();
    QVERIFY(equals("low_threshold", 100) && equals("high_threshold", 220));
    menu = menu_for(b);
    history.redo();
    history.undo();
    item(menu, "粘贴参数")->trigger();
    menu->close();
    QCOMPARE(history.index(), level);
    QVERIFY(equals("low_threshold", 100) && equals("high_threshold", 220));
    history.redo();
    click(menu_for(b), "重置参数");
    QCOMPARE(history.index(), level + 2);
    QVERIFY(!source_value(dest(), "low_threshold") && !source_value(dest(), "gaussian_kernel"));
    QVERIFY(source_value(dest(), "roi") && !source_flag(dest(), "output_mask", true));
    const auto cleared = dest().bindings.size();
    history.undo();
    click(menu_for(b), "属性…");
    auto* properties = window.findChild<QDialog*>("propertiesDialog");
    QTRY_VERIFY(properties->findChild<QPushButton*>("resetRunParameters"));
    properties->findChild<QPushButton*>("resetRunParameters")->click();
    QCOMPARE(history.index(), level + 2);
    QCOMPARE(dest().bindings.size(), cleared);
    QVERIFY(!source_value(dest(), "low_threshold") && !source_value(dest(), "gaussian_kernel"));
    properties->close();
    history.undo();
    QVERIFY(change([](Node&, Node& target) {
        set_source_value(target, "method", take(ConfigValue::enumeration(threshold_method_type(), source_key<EnumMemberId>("Gaussian"))));
    }));
    menu = menu_for(b);
    QVERIFY(!item(menu, "粘贴参数")->isEnabled());
    menu->close();
    history.undo();
    QVERIFY(change([&](Node&, Node& target) {
        auto field = std::ranges::find(target.bindings, BindingTarget{source_key<ParameterId>("low_threshold")}, &Binding::target);
        field->sources = {OutputReference{flow.id, a, source_key<OutputId>("image_width"), {}}};
        set_source_value(target, "high_threshold", ConfigValue::integer(211));
    }));
    for (bool accept : {false, true}) {
        bool prompted = false;
        const int previous = history.index();
        QTimer::singleShot(0, &window, [&] {
            auto* box = qobject_cast<QMessageBox*>(QApplication::activeModalWidget());
            if (!box) { return; }
            prompted = box->text().contains("低阈值") && box->defaultButton() == box->button(QMessageBox::Cancel);
            box->button(accept ? QMessageBox::Yes : QMessageBox::Cancel)->click();
        });
        click(menu_for(b), "粘贴参数");
        QVERIFY(prompted);
        QCOMPARE(history.index(), previous + int(accept));
        QVERIFY(accept ? equals("low_threshold", 50) : !source_value(dest(), "low_threshold"));
        QVERIFY(equals("high_threshold", accept ? 180 : 211));
    }
    QVERIFY(scene.select_workflow(draft.workflows.back().id));
    QVERIFY(!scene.can_paste_nodes());
    QVERIFY(scene.add_tool(std::get<ToolConfiguration>(src.configuration).type, {260, 60}));
    const auto cross = scene.selected_nodes().front();
    click(menu_for(cross), "粘贴参数");
    const auto* cross_node = find_node(window.draft().workflows.back(), cross);
    QVERIFY(source_value(*cross_node, "low_threshold") && *source_value(*cross_node, "low_threshold") == ConfigValue::integer(50));
    QCOMPARE(QApplication::clipboard()->text(), text);
    window.open_document(std::filesystem::path(VISIONPRO_SAMPLES_DIRECTORY) / "blob-analysis");
    QTRY_VERIFY(!window.file_busy());
    Canvas reopened(window);
    QVERIFY(reopened.scene.reveal_node(a));
    menu = reopened.open(reopened.center(a));
    QVERIFY(!item(menu, "粘贴参数")->isEnabled());
    menu->close();
    const auto& single = window.draft().workflows.front().nodes[1];
    const auto single_id = single.id;
    const auto single_flow = window.draft().workflows.front().id;
    QVERIFY(is_blob_analysis(&single));
    QVERIFY(reopened.scene.reveal_node(single_id));
    click(reopened.open(reopened.center(single_id)), "复制参数");
    QVERIFY(reopened.scene.add_tool(std::get<ToolConfiguration>(flow.nodes[2].configuration).type, {300, 120}));
    const auto second_blob = reopened.scene.selected_nodes().front();
    click(reopened.open(reopened.center(second_blob)), "粘贴参数");
    const auto* copied = find_node(*find_workflow(window.draft(), single_flow), second_blob);
    QVERIFY(copied && source_value(*copied, "area_min") && *source_value(*copied, "area_min") == take(ConfigValue::real(5)));
    QVERIFY(!source_flag(*copied, "judge_count_enabled"));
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
    QCOMPARE(labels(menu), QStringList({"粘贴", "导入Group", "模块查询", "|", "采集", "定位", "图像处理", "逻辑工具", "通信"}));
    QVERIFY(!item(menu, "粘贴")->isEnabled());
    const auto logic = labels(item(menu, "逻辑工具")->menu());
    QVERIFY(logic.contains("工具组") && logic.contains("循环"));
    auto* acquisition = submenu(menu, "采集");
    capture_context_menu(window, "phase2-tool-menu");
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
    QCOMPARE(labels(menu), QStringList({"复制", "删除", "|", "禁用", "|", "属性…"}));
    menu->close();
    QVERIFY(window.findChild<RunController*>()->runs().empty());
}

void NodeUiTests::context_packages_and_workflow_copy()
{
    const auto native = QApplication::testAttribute(Qt::AA_DontUseNativeDialogs);
    QApplication::setAttribute(Qt::AA_DontUseNativeDialogs);
    const auto restore = qScopeGuard([native] { QApplication::setAttribute(Qt::AA_DontUseNativeDialogs, native); });
    QTemporaryDir scratch;
    QVERIFY(scratch.isValid());
    const auto group_dir = scratch.filePath("普通组");
    const auto flow_dir = scratch.filePath("复检流程");
    QVERIFY(QDir().mkpath(group_dir) && QDir().mkpath(flow_dir));
    auto draft = canvas_fixture();
    const auto a = draft.workflows.front().id;
    const auto group = draft.workflows.front().containment.front().parent;
    auto other = take(clone_workflow(draft, a));
    other.workflow.enabled = true;
    other.workflow.name = "复检流程";
    other.workflow.nodes[1].name = "仅在B";
    const auto b = other.workflow.id;
    draft.workflows.push_back(other.workflow);
    draft.layouts.push_back(*other.layout);
    EditorWindow window(draft, take(ToolRegistry::create(tools::simulation_registrations())));
    window.show();
    QVERIFY(QTest::qWaitForWindowExposed(&window));
    Canvas canvas(window);
    auto& scene = canvas.scene;
    auto& history = scene.undoStack();
    QVERIFY(scene.reveal_node(group));
    auto* initial = canvas.open(canvas.center(group));
    capture_context_menu(window, "phase2-group");
    QTest::keyClick(initial, Qt::Key_Escape);
    QVERIFY(scene.selected_nodes() == std::vector{group} && history.index() == 0);
    auto* tabs = window.findChild<QTabBar*>("workflowSelector");
    const auto popup = [](QWidget* surface, QPoint point) {
        QTest::mouseClick(surface, Qt::RightButton, {}, point);
        auto* menu = qobject_cast<QMenu*>(QApplication::activePopupWidget());
        if (!menu) { throw std::runtime_error("Missing workflow context menu"); }
        return menu;
    };
    const auto tab = [&] { return popup(tabs, tabs->tabRect(1).center()); };
    const auto choose = [&](QMenu* menu, const QString& label, const QString& directory) {
        bool visited = false;
        QTimer response;
        connect(&response, &QTimer::timeout, &window, [&] {
            if (auto* dialog = qobject_cast<QFileDialog*>(QApplication::activeModalWidget())) {
                if (visited || directory.isEmpty()) { dialog->reject(); }
                else {
                    dialog->setDirectory(directory);
                    dialog->findChild<QLineEdit*>("fileNameEdit")->setText(directory);
                    dialog->QDialog::accept();
                }
                visited = true;
            }
        });
        response.start(40);
        click(menu, label);
        QVERIFY(visited);
    };
    choose(tab(), "流程导出", flow_dir);
    QTRY_VERIFY(!window.file_busy());
    QVERIFY(QFile::exists(flow_dir + "/subgraph.json"));
    QCOMPARE(history.index(), 0);
    click(tab(), "流程拷贝");
    QCOMPARE(history.index(), 1);
    const auto& copy = window.draft().workflows.back();
    const auto id = copy.id;
    QVERIFY(copy.name == "复检流程_副本" && id != b && !copy.enabled && !copy.trigger);
    QVERIFY(copy.nodes[1].id != other.workflow.nodes[1].id && copy.nodes[1].name == "仅在B");
    QVERIFY(find_placement(window.draft(), id, copy.nodes[1].id));
    QVERIFY(canvas.graph.workflow_id() == a && scene.selected_nodes() == std::vector{group});
    history.undo();
    QVERIFY(!find_workflow(window.draft(), id));
    history.redo();
    QVERIFY(find_workflow(window.draft(), id));
    auto* overview = window.findChild<QAction*>("showSolutionOverview");
    overview->trigger();
    QApplication::processEvents();
    auto* cards = window.findChild<QWidget*>("workflowCards");
    auto* card = [&]() -> QWidget* {
        for (auto* candidate : cards->findChildren<QGroupBox*>("workflowCard")) {
            if (candidate->isVisible() && candidate->property("workflowId").toString() == QString::fromStdString(b.to_string())) {
                return candidate->findChild<QPushButton*>();
            }
        }
        return nullptr;
    }();
    QVERIFY(card);
    click(popup(card, card->rect().center()), "流程拷贝");
    QVERIFY(overview->isChecked() && canvas.graph.workflow_id() == a && window.draft().workflows.back().name == "复检流程_副本2");
    history.undo();
    history.undo();
    const auto blank = [&] { return popup(cards, {10, cards->height() - 10}); };
    choose(blank(), "导入流程", flow_dir);
    QTRY_VERIFY(!window.file_busy());
    QCOMPARE(window.draft().workflows.size(), 3u);
    QVERIFY(overview->isChecked() && canvas.graph.workflow_id() == a);
    QVERIFY(window.draft().workflows.back().nodes[1].name == "仅在B");
    history.undo();
    overview->trigger();
    QVERIFY(scene.reveal_node(group));
    auto* menu = canvas.open(canvas.center(group));
    QCOMPARE(labels(menu), QStringList({"复制", "删除", "|", "禁用", "|", "导出Group", "重命名", "|", "属性…", "调试所选模块…"}));
    QTimer::singleShot(0, &window, [] {
        if (auto* dialog = qobject_cast<QInputDialog*>(QApplication::activeModalWidget())) {
            dialog->setTextValue("复核"); dialog->accept();
        }
    });
    click(menu, "重命名");
    QCOMPARE(find_node(window.draft().workflows.front(), group)->name, std::string("复核"));
    choose(canvas.open(canvas.center(group)), "导出Group", group_dir);
    QTRY_VERIFY(!window.file_busy());
    QVERIFY2(QFile::exists(group_dir + "/subgraph.json"), qPrintable(window.statusBar()->currentMessage()));
    QCOMPARE(history.index(), 1);
    QVERIFY(scene.open_group(canvas.graph.canvas_id(group)));
    canvas.view.restore_view(1.25, {150, 120});
    const QPoint point{120, 225};
    const auto anchor = canvas.view.mapToScene(point);
    choose(canvas.open(point), "导入Group", {});
    QVERIFY(!window.file_busy());
    choose(canvas.open(point), "导入Group", flow_dir);
    QTRY_VERIFY(!window.file_busy());
    QCOMPARE(history.index(), 1);
    choose(canvas.open(point), "导入Group", group_dir);
    QTRY_VERIFY(!window.file_busy());
    QCOMPARE(history.index(), 2);
    QCOMPARE(scene.selected_nodes().size(), 1u);
    const auto imported = scene.selected_nodes().front();
    const auto* place = find_placement(window.draft(), a, imported);
    QVERIFY(place && QPointF(place->x, place->y) == anchor && canvas.graph.scope() == group);
    const auto* root = find_node(window.draft().workflows.front(), imported);
    QVERIFY(root && root->name == "复核");
    const auto child = std::get<GroupConfiguration>(root->configuration).entries.front();
    const auto* relative = find_placement(window.draft(), a, child);
    QVERIFY(relative && relative->x == 0 && relative->y == 0);
    history.undo();
    QVERIFY(!find_node(window.draft().workflows.front(), imported));
    history.redo();
    QVERIFY(find_node(window.draft().workflows.front(), child));
    window.import_subgraph(std::filesystem::path(group_dir.toStdWString()));
    QVERIFY(window.file_busy());
    QVERIFY(scene.select_workflow(b));
    QTRY_VERIFY(!window.file_busy());
    QCOMPARE(history.index(), 2);
    QVERIFY(canvas.graph.workflow_id() == b && window.findChild<RunController*>()->runs().empty());

    const auto tools = take(app::make_production_tool_registry());
    const auto cameras = sample(tools, "s6-camera");
    EditorWindow hardware(cameras, tools);
    hardware.show();
    QVERIFY(QTest::qWaitForWindowExposed(&hardware));
    auto* receivers = hardware.findChild<QTabBar*>("workflowSelector");
    auto& edits = Canvas(hardware).scene.undoStack();
    click(popup(receivers, receivers->tabRect(0).center()), "流程拷贝");
    // An Acquire source in hardware mode would derive a second trigger even when disabled.
    QCOMPARE(edits.index(), 0);
    QCOMPARE(hardware.draft().workflows.size(), cameras.workflows.size());
    click(popup(receivers, receivers->tabRect(1).center()), "流程拷贝");
    QCOMPARE(edits.index(), 1);
    auto projection = hardware.draft();
    take(infrastructure::derive_camera_triggers(projection, tools));
    QVERIFY(!projection.workflows.back().enabled && !projection.workflows.back().trigger);
    QVERIFY(hardware.findChild<RunController*>()->runs().empty());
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
