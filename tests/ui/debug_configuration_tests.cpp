#include "control_scene.hpp"
#include "editor_window.hpp"
#include "empty_solution.hpp"
#include "image_panel.hpp"
#include "image_source_fields.hpp"
#include "module_history_panel.hpp"
#include "production_tool_catalog.hpp"
#include "run_controller.hpp"
#include "workspace_appearance.hpp"
#include "workspace_style.hpp"

#include <visionpro/core/id_factory.hpp>

#include <QAction>
#include <QCheckBox>
#include <QComboBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDockWidget>
#include <QDoubleSpinBox>
#include <QFile>
#include <QGroupBox>
#include <QFontDatabase>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMenu>
#include <QMouseEvent>
#include <QPainter>
#include <QPointer>
#include <QPushButton>
#include <QRegularExpression>
#include <QScrollBar>
#include <QSplitter>
#include <QStackedWidget>
#include <QTabBar>
#include <QTabWidget>
#include <QTableWidget>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>
#include <QToolButton>
#include <QTreeWidget>
#include <filesystem>

namespace visionpro::ui {
using namespace core;
using namespace workflow;
namespace {
template<class T> T take(Result<T> item)
{
    if (auto* issue=std::get_if<Diagnostic>(&item)) { throw std::runtime_error(issue->message); }
    return std::get<T>(std::move(item));
}
template<class T> T* child(QObject& owner, const char* name)
{
    auto* w=owner.findChild<T*>(QString::fromLatin1(name));
    if (!w) { throw std::runtime_error(name); }
    return w;
}
void trigger(QObject& owner,const char* name) { child<QAction>(owner,name)->trigger(); }
std::filesystem::path sample(QTemporaryDir& folder)
{
    const auto input=std::filesystem::path(VISIONPRO_SAMPLES_DIRECTORY)/"blob-analysis";
    const auto output=std::filesystem::path(folder.path().toStdU16String());
    for (const auto* file : {"solution.json","parts.png"}) { std::filesystem::copy_file(input/file, output/file); }
    return output;
}
void capture(QWidget& widget,QString name)
{
    const auto folder=qEnvironmentVariable("VISIONPRO_CAPTURE_DIR");
    if (!folder.isEmpty()) { QVERIFY(widget.grab().save(folder+"/"+name+".png")); }
}
void inspect_center(ImagePanel& panel)
{
    auto* viewport=child<ImageView>(panel,"imageView")->viewport();
    const auto center=viewport->rect().center();
    QMouseEvent move(QEvent::MouseMove, center, viewport->mapToGlobal(center), Qt::NoButton, {}, {});
    QCoreApplication::sendEvent(viewport,&move);
    QVERIFY(child<QLabel>(*viewport,"viewportReadout")->text().contains("X:"));
}
void check_preview_contrast(QDialog& dialog)
{
    const auto light = dialog.palette();
    QVERIFY(light.window().color().lightness() - light.windowText().color().lightness() > 120);
    auto* preview = child<ImagePanel>(dialog, "debugImagePanel");
    const auto dark = child<ImageView>(*preview, "imageView")->palette();
    QVERIFY(dark.text().color().lightness() - dark.base().color().lightness() > 120);
    const auto results = child<QTableWidget>(dialog, "debugOutputs")->palette();
    QVERIFY(results.base().color().lightness() - results.text().color().lightness() > 120);
    QVERIFY(results.highlight().color().lightness() - results.highlightedText().color().lightness() > 120);
}
}

class DebugConfigurationTests final : public QObject {
    Q_OBJECT
private slots:
    void initTestCase()
    {
        if (const auto font = qEnvironmentVariable("VISIONPRO_CAPTURE_FONT"); !font.isEmpty()) {
            QFontDatabase::addApplicationFont(font);
        }
        qApp->setFont(workspace_font());
        initialize_workspace_appearance();
    }
    void continuous_blob_history_groups_each_call()
    {
        QTemporaryDir folder;
        const auto directory = sample(folder);
        std::vector<ResourcePath> files;
        // Four synthetic frames exercise empty, single, multiple and truncated results.
        for (const int count : {0, 1, 2, 4}) {
            QImage frame(40, 30, QImage::Format_Grayscale8);
            frame.fill(220);
            QPainter painter(&frame);
            for (int i = 0; i < count; ++i) {
                // A square has no unique major axis. Keep this distinct from a real 0° angle.
                painter.fillRect(3 + 9 * i, 5 + 4 * i, 4, count == 1 ? 4 : 5, Qt::black);
            }
            painter.end();
            const auto name = QStringLiteral("frame-%1.png").arg(count);
            QVERIFY(frame.save(folder.filePath(name)));
            files.push_back({PathBase::SolutionDirectory, name.toStdString(), {}});
        }
        files.push_back({PathBase::SolutionDirectory, "parts.png", {}});

        EditorWindow window(take(make_empty_solution("history")), take(app::make_production_tool_registry()));
        window.resize(1600, 960);
        window.show();
        window.open_document(directory);
        QTRY_VERIFY(!window.file_busy() && window.draft().workflows.size() == 3);
        auto* scene = dynamic_cast<ControlScene*>(child<QGraphicsView>(window,"workflowCanvas")->scene());
        QVERIFY(scene);
        const auto sequence = take(IdFactory::generate<ResourceId>());
        QVERIFY(scene->edit_draft("连续分析图像清单", [&](Solution& draft) -> Result<std::monostate> {
            auto& flow = draft.workflows.front();
            draft.format_version = solution_graph_manifest_version;
            draft.graph = SolutionGraph{{flow.id}, {}, {}};
            draft.resources.push_back({sequence, "连续样本", ResourceKind::DirectorySequence,
                ImageSequenceResource{files, SequenceSort::ExplicitOrder, SequenceAdvance::PerInvocation,
                    SequenceRepeat::Stop, SequenceMissing::Fail, SequenceTrigger::Manual, 0}});
            auto& source = flow.nodes.front();
            source.resources = {{source_key<SchemaId>("sequence"), {sequence, ResourceKind::DirectorySequence, {}}}};
            set_source_value(source, "auto_next", ConfigValue::boolean(true));
            set_source_value(source, "stop_at_end", ConfigValue::boolean(true));
            set_source_value(flow.nodes[1], "max_results", ConfigValue::integer(3));
            return std::monostate{};
        }));
        const auto& flow = window.draft().workflows.front();
        QVERIFY(scene->select_workflow(flow.id) && scene->reveal_node(flow.nodes[1].id));
        auto* controller = child<RunController>(window, "runController");
        auto* history = window.findChild<ModuleHistoryPanel*>();
        QVERIFY(history);
        auto* table = child<QTreeWidget>(*history, "moduleHistoryTable");
        auto* tabs = child<QTabBar>(window, "workspaceResultTabs");
        tabs->setCurrentIndex(1);
        QTRY_VERIFY(child<QAction>(window, "runSolutionContinuous")->isEnabled());
        trigger(window, "runSolutionContinuous");
        QTRY_VERIFY_WITH_TIMEOUT(controller->can_start() && !controller->runs().empty(), 15000);
        QVERIFY(!controller->solution_continuous());
        QCOMPARE(controller->runs().size(), files.size());
        QVERIFY(take(controller->runs().back().inspect()).end_continuous);
        QTRY_COMPARE(table->topLevelItemCount(), 5);
        const QStringList expected{
            "候选 4　筛选通过 3　输出 3　总面积 62 px²",
            "候选 4　筛选通过 4　输出 3（已截断）　总面积 60 px²",
            "候选 2　筛选通过 2　输出 2　总面积 40 px²",
            "候选 1　筛选通过 1　输出 1　总面积 16 px²",
            "候选 0　筛选通过 0　输出 0　总面积 0 px²"
        };
        const QList<int> counts{3, 3, 2, 1, 0};
        for (int i = 0; i < table->topLevelItemCount(); ++i) {
            auto* row = table->topLevelItem(i);
            const auto& run = controller->runs()[files.size()-1-i];
            QCOMPARE(row->text(0), QString::number(run.identity().run.value()));
            QVERIFY(!row->text(1).isEmpty());
            const auto text = row->text(2);
            QVERIFY(!text.contains(u'\n'));
            QVERIFY(text.startsWith(i == 1 ? QStringLiteral("已截断") : QStringLiteral("未截断")));
            QVERIFY(text.contains(QStringLiteral("输出 %1").arg(counts[i])));
            QVERIFY(text.endsWith(expected[i].section(QStringLiteral("　"), -1)));
            QCOMPARE(row->toolTip(2).count(QStringLiteral("Blob信息")), counts[i]);
            QVERIFY(row->toolTip(2).endsWith(expected[i]));
        }
        const auto last = table->topLevelItem(0)->toolTip(2);
        QVERIFY(last.contains(QStringLiteral("Blob信息0：面积30 px²，周长22 px，质心X27.5，质心Y17，角度0°")));
        QVERIFY(last.contains(QStringLiteral("Blob信息1：面积20 px²，周长18 px，质心X14，质心Y4.5，角度0°")));
        QVERIFY(last.contains(QStringLiteral("Blob信息2：面积12 px²，周长14 px，质心X3.5，质心Y4，角度0°")));
        QVERIFY(table->topLevelItem(1)->toolTip(2).contains(QStringLiteral("Blob信息2：面积20 px²，周长18 px，质心X22.5，质心Y15，角度-90°")));
        QVERIFY(table->topLevelItem(3)->toolTip(2).contains(QStringLiteral("角度—")));
        QCOMPARE(table->topLevelItem(4)->toolTip(2), expected.back());
        QTRY_VERIFY(table->isVisible() && child<ImagePanel>(window,"imagePanel")->frame());
        auto* thumbnails = child<QListWidget>(window, "imageSourceThumbnails");
        QCOMPARE(thumbnails->currentRow(), 4);
        QVERIFY(!table->isColumnHidden(4));
        QTRY_COMPARE(table->horizontalScrollBar()->maximum(), 0);
        QTRY_VERIFY(table->columnWidth(2) >= table->fontMetrics().horizontalAdvance(table->topLevelItem(1)->text(2)));
        capture(*child<QSplitter>(window, "resultsSplitter"), "continuous-compact");
        QCoreApplication::processEvents();
        inspect_center(*child<ImagePanel>(window, "imagePanel"));
        capture(*table, "continuous-table");
        capture(*child<QSplitter>(window, "resultsSplitter"), "continuous-history");
        capture(window, "continuous-workbench");

        const auto third = table->visualItemRect(table->topLevelItem(2));
        QTest::mouseClick(table->viewport(), Qt::LeftButton, {}, third.center());
        QTRY_VERIFY(history->selected_run() && history->selected_run()->identity() == controller->runs()[2].identity());
        QVERIFY(!history->following_latest() && history->selected_invocation());
        QCOMPARE(thumbnails->currentRow(), 2);
        tabs->setCurrentIndex(0);
        auto* details = child<QTableView>(window, "blobResults");
        QTRY_COMPARE(details->model()->rowCount(), 2);
        const auto pinned = history->selected_invocation();
        auto* toolbar = child<QWidget>(*child<ImagePanel>(window, "imagePanel"), "imageControls");
        const auto top = toolbar->mapTo(&window, QPoint{}).y();
        auto* fold = child<QToolButton>(window, "collapseResults");
        auto* columns = child<QSplitter>(window, "workspaceSplitter");
        const auto widths = columns->sizes();
        fold->click();
        QCoreApplication::processEvents();
        QCOMPARE(columns->sizes(), widths);
        QCOMPARE(toolbar->mapTo(&window, QPoint{}).y(), top);
        QVERIFY(!history->following_latest() && history->selected_invocation() == pinned);
        fold->click();
        QCoreApplication::processEvents();
        QCOMPARE(columns->sizes(), widths);
        QVERIFY(child<QLabel>(window, "currentDetectionResult")->text().contains(expected[2]));
        tabs->setCurrentIndex(1);
        QTRY_VERIFY(table->isVisible());
        table->setFocus();
        QVERIFY(!history->following_latest());
        QVERIFY(child<QCheckBox>(*history, "followLatest")->isEnabled());
        QVERIFY(!child<QCheckBox>(*history, "followLatest")->isChecked());
        QTest::keyClick(table, Qt::Key_Escape);
        QVERIFY(history->following_latest());
        QCOMPARE(table->indexOfTopLevelItem(table->currentItem()), 0);
        QCOMPARE(thumbnails->currentRow(), 4);
        QCOMPARE(scene->selected_nodes(), std::vector<NodeId>{flow.nodes[1].id});
        QTRY_COMPARE(details->model()->rowCount(), 3);
        QCOMPARE(toolbar->mapTo(&window, QPoint{}).y(), top);
        QCOMPARE(history->selected_run()->identity(), controller->runs().back().identity());
    }

    void popup_preserves_history_and_roundtrips_parameter()
    {
        QTemporaryDir folder;
        const auto directory=sample(folder);
        auto registry=take(app::make_production_tool_registry());
        EditorWindow w(take(make_empty_solution("empty")), registry);
        w.show();
        w.open_document(directory);
        QTRY_VERIFY(!w.file_busy() && w.draft().workflows.size()==3);
        auto* controller=child<RunController>(w,"runController");
        auto* scene=dynamic_cast<ControlScene*>(child<QGraphicsView>(w,"workflowCanvas")->scene());
        const auto id=w.draft().workflows[0].id;
        const auto blob=w.draft().workflows[0].nodes[1].id;
        QVERIFY(scene && scene->select_workflow(id) && scene->reveal_node(blob));
        trigger(w,"runWorkflow");
        QTRY_VERIFY(controller->can_start() && !controller->runs().empty());
        auto* history=w.findChild<ModuleHistoryPanel*>();
        QVERIFY(history && history->selected_run());
        const auto identity=history->selected_run()->identity();
        child<QCheckBox>(w,"followLatest")->setChecked(false);
        auto* pages=child<QStackedWidget>(w,"workspacePages");
        auto* canvas=pages->currentWidget();
        auto* tabs=child<QTabBar>(w,"workspaceOutputTabs");
        QCOMPARE(tabs->count(),2);
        auto* lower=child<QTabBar>(w,"workspaceResultTabs");
        lower->setCurrentIndex(1);
        auto* splitter=child<QSplitter>(w,"resultsSplitter");
        QCoreApplication::processEvents();
        QCOMPARE(lower->count(),3);
        inspect_center(*child<ImagePanel>(w,"imagePanel"));
        capture(w,"workbench");
        capture(*splitter,"history");
        lower->setCurrentIndex(0);
        QCoreApplication::processEvents();
        capture(*splitter,"current");
        tabs->setCurrentIndex(1);
        auto* output=child<QTreeWidget>(w,"moduleOutputTree");
        QTRY_VERIFY(output->isVisible() && output->topLevelItemCount()>0);
        const auto area_rows=output->findItems(QStringLiteral("总面积"), Qt::MatchStartsWith | Qt::MatchRecursive);
        QVERIFY(!area_rows.isEmpty());
        output->setCurrentItem(area_rows.front(),1);
        QVERIFY(child<QPushButton>(w,"copySourceReference")->isEnabled());
        QCoreApplication::processEvents();
        capture(*splitter,"module-results");
        tabs->setCurrentIndex(0);
        lower->setCurrentIndex(2);
        QTRY_VERIFY(child<QWidget>(w,"moduleHelp")->isVisible());
        capture(*splitter,"help");
        lower->setCurrentIndex(1);
        auto* collapse=child<QToolButton>(w,"collapseResults");
        auto* dock=child<QDockWidget>(w,"moduleHistoryDock");
        collapse->click();
        QVERIFY(!dock->widget()->isVisible());
        collapse->click();
        QTRY_VERIFY(dock->widget()->isVisible());
        QCoreApplication::processEvents();
        const auto sizes=splitter->sizes();
        trigger(w,"comprehensiveConfig");
        auto* config=child<QDialog>(w,"comprehensiveConfigDialog");
        QVERIFY(config->isVisible() && config->isWindow() && !config->isModal() && config->parentWidget()==&w);
        check_preview_contrast(*config);
        trigger(w,"comprehensiveConfig");
        QCOMPARE(w.findChildren<QDialog*>("comprehensiveConfigDialog").size(),1);
        QCOMPARE(child<QTableWidget>(*config,"debugOutputs")->columnCount(),3);
        QVERIFY(child<QPushButton>(*config,"addDebugParameters")->isVisible());
        auto* menu=child<QMenu>(*config,"debugOutputMenu");
        auto* results=child<QTableWidget>(*config,"debugOutputs");
        QCOMPARE(results->rowCount(),3);
        menu->popup(config->mapToGlobal(QPoint(100,100)));
        menu->setActiveAction(menu->actions().front());
        QTest::keyClick(menu,Qt::Key_Space);
        QCOMPARE(results->rowCount(),2);
        QVERIFY(menu->isVisible());
        QTest::mouseClick(menu,Qt::LeftButton,{},menu->actionGeometry(menu->actions().front()).center());
        QCOMPARE(results->rowCount(),3);
        QVERIFY(menu->isVisible());
        menu->close();
        QVERIFY(!config->findChild<QPushButton*>("debugStop"));
        QVERIFY(!config->findChild<QLineEdit*>());
        child<QPushButton>(*config,"debugConfirm")->click();
        QCOMPARE(pages->currentWidget(),canvas);
        QCOMPARE(splitter->sizes(),sizes);
        QCOMPARE(lower->currentIndex(),1);
        QCOMPARE(scene->selected_nodes(),std::vector<NodeId>{blob});
        trigger(w,"flowSettings");
        auto* flow=child<QDialog>(w,"workflowSettingsDialog");
        auto* settings=child<QTabWidget>(*flow,"flowConfigurationTabs");
        check_preview_contrast(*flow);
        QCOMPARE(settings->count(),5);
        QCOMPARE(settings->tabText(2),QStringLiteral("调参分组"));
        QCOMPARE(child<QPushButton>(*flow,"debugExecute")->text(), QStringLiteral("运行本流程"));
        QVERIFY(!child<QPushButton>(*flow,"debugCancelManual")->isEnabled());
        settings->setCurrentIndex(2);
        bool edited=false;
        QTimer::singleShot(0,flow,[flow,&edited] {
            auto* popup=child<QDialog>(*flow,"chooseRuntimeParameters");
            auto* tree=child<QTreeWidget>(*popup,"exposureTree");
            for (QTreeWidgetItemIterator it(tree); *it; ++it) {
                const auto id=(*it)->data(0,Qt::UserRole).toString();
                if (id=="area_min" || id=="area_max" || id=="max_results" || id=="connectivity"
                    || id=="auto_next" || id=="stop_at_end" || id=="filter_enabled"
                    || id=="save_enabled" || id=="trigger_enabled" || id=="save_interval" || id=="judge_count_max") {
                    (*it)->setCheckState(0,Qt::Checked);
                    if (id=="judge_count_max") {
                        static_cast<QLineEdit*>(tree->itemWidget(*it,2))->setText(QStringLiteral("数量复核"));
                    }
                    if (id=="area_min") { edited=true; }
                }
            }
            child<QDialogButtonBox>(*popup,"")->button(QDialogButtonBox::Ok)->click();
        });
        child<QToolButton>(*flow,"editDebugParameters")->click();
        QVERIFY(edited);
        QTRY_VERIFY(find_placement(w.draft(),id,blob) && !find_placement(w.draft(),id,blob)->debug.parameters.empty());
        QTRY_VERIFY(flow->findChild<QLabel*>("debugParameterName"));
        QTRY_VERIFY(child<QLabel>(*flow,"debugParameterName")->isVisible());
        capture(*flow,"flow-settings");
        child<QPushButton>(*flow,"debugConfirm")->click();
        trigger(w,"comprehensiveConfig");
        auto* groups=child<QTabBar>(*config,"debugParameterGroup");
        QCOMPARE(groups->count(),2);
        QCOMPARE(groups->tabText(0),QStringLiteral("综合参数1"));
        auto* group_list=child<QToolButton>(*config,"debugGroupList")->menu();
        group_list->actions().at(1)->trigger();
        QCOMPARE(groups->currentIndex(),1);
        QCOMPARE(groups->tabText(1),QStringLiteral("数量复核"));
        groups->setCurrentIndex(0);
        QCoreApplication::sendPostedEvents(nullptr,QEvent::DeferredDelete);
        QCoreApplication::processEvents();
        QLineEdit* area=nullptr;
        for (auto* e : config->findChildren<QLineEdit*>()) {
            if (e->property("debugParameter").toString()=="area_min") { area=e; }
        }
        QVERIFY(area);
        auto* panel = child<ImagePanel>(*config, "debugImagePanel");
        auto* sources = child<QComboBox>(*panel, "workspaceImageSource");
        const auto second = sources->findText(QString::fromStdString(w.draft().workflows[1].name) + ".", Qt::MatchStartsWith);
        QVERIFY(second >= 0);
        sources->setCurrentIndex(second);
        QVERIFY(!panel->frame());
        QVERIFY(child<ImagePanel>(w, "imagePanel")->frame());
        QTest::mouseClick(area, Qt::LeftButton);
        QTRY_VERIFY(panel->frame());
        QVERIFY(sources->currentText().contains(QStringLiteral("实际输入")));
        QCOMPARE(history->selected_run()->identity(), identity);
        QCOMPARE(scene->selected_nodes(), std::vector<NodeId>{blob});
        QCoreApplication::processEvents();
        inspect_center(*panel);
        capture(*config,"comprehensive");
        const QPointer<QLineEdit> previous_editor(area);
        area->selectAll();
        QTest::keyClicks(area,"15");
        QTest::keyClick(area,Qt::Key_Return);
        const auto area_value=[&]{ return *source_value(w.draft().workflows[0].nodes[1],"area_min")->as_float64(); };
        QTRY_COMPARE(area_value(),15.);
        QTRY_VERIFY(child<QLabel>(*config, "debugImageContext")->text().contains(QStringLiteral("此前配置")));
        QVERIFY(results->item(0, 2)->text().contains(QStringLiteral("待重跑")));
        QCOMPARE(controller->runs().size(), 1U);
        trigger(w,"undoDraft");
        QCOMPARE(area_value(),5.);
        trigger(w,"redoDraft");
        QCOMPARE(area_value(),15.);
        // Undo/redo queues a new inspector bound to the latest draft.
        QTRY_VERIFY(!previous_editor || !previous_editor->isVisible());
        QTRY_VERIFY([&] {
            for (auto* e : config->findChildren<QLineEdit*>()) {
                if (e->isVisible() && e->property("debugParameter").toString()=="area_min" && e->text()=="15") {
                    area=e;
                    return true;
                }
            }
            return false;
        }());
        auto* step=child<QToolButton>(*area,"debugStepUp");
        QVERIFY(step->isVisible() && step->height()>0);
        step->click();
        QTRY_COMPARE(area_value(),16.);
        trigger(w,"undoDraft");
        QCOMPARE(area_value(),15.);
        child<QToolButton>(*config,"debugClose")->click();
        QVERIFY(!config->isVisible());
        QCOMPARE(pages->currentWidget(),canvas);
        QCOMPARE(scene->selected_nodes(),std::vector<NodeId>{blob});
        QVERIFY(history->selected_run() && history->selected_run()->identity()==identity && !history->following_latest());
        w.save_document();
        QTRY_VERIFY(!w.file_busy());
        auto saved=take(infrastructure::load_solution(directory,registry));
        const auto* position=find_placement(saved.solution(),id,blob);
        QVERIFY(position && !position->debug.parameters.empty());
        QCOMPARE(*source_value(saved.solution().workflows[0].nodes[1],"area_min")->as_float64(),15.);
    }
    void subscribe_display_without_changing_workflow_ports()
    {
        QTemporaryDir folder;
        const auto directory = sample(folder);
        auto registry = take(app::make_production_tool_registry());
        EditorWindow w(take(make_empty_solution("test")), registry);
        w.show();
        w.open_document(directory);
        QTRY_VERIFY(!w.file_busy() && w.draft().workflows.size() == 3);
        const auto id = w.draft().workflows.front().id;
        const auto source = w.draft().workflows.front().nodes.front().id;
        const auto blob = w.draft().workflows.front().nodes[1].id;
        trigger(w, "flowSettings");
        auto* flow = child<QDialog>(w, "workflowSettingsDialog");
        auto* pages = child<QTabWidget>(*flow, "flowConfigurationTabs");
        pages->setCurrentIndex(3);
        auto* add = child<QToolButton>(*flow, "addDisplaySubscription");
        auto* display = child<QTableWidget>(*flow, "displaySubscriptions");
        add->click();
        QCOMPARE(display->rowCount(), 0);
        auto* tree = child<QTreeWidget>(*flow, "flowImageSources");
        QVERIFY(tree->isWindow() && tree->windowType() == Qt::Popup);
        QVERIFY(tree->topLevelItemCount() > 1);
        tree->setCurrentItem(tree->topLevelItem(1)->child(0));
        QTest::keyClick(tree, Qt::Key_Return);
        const auto selected = [&](NodeId node) {
            const auto* placement = find_placement(w.draft(), id, node);
            return placement && !placement->debug.outputs.empty();
        };
        QTRY_VERIFY(selected(source));
        QTRY_COMPARE(display->rowCount(), 1);
        auto* link = display->findChild<QToolButton*>("subscribeFlowImage");
        QVERIFY(link);
        QTRY_VERIFY(link->isVisible());
        bool added = false;
        QTimer::singleShot(0, flow, [flow, &added] {
            auto* box = child<QDialog>(*flow, "chooseFlowImage");
            auto* options = child<QTreeWidget>(*box, "exposureTree");
            for (QTreeWidgetItemIterator it(options); *it; ++it) {
                if ((*it)->data(0, Qt::UserRole).toString() == "total_area") {
                    (*it)->setCheckState(0, Qt::Checked);
                    added = true;
                }
            }
            child<QCheckBox>(*box, "includeModuleName")->setChecked(false);
            child<QDialogButtonBox>(*box, "")->button(QDialogButtonBox::Ok)->click();
        });
        child<QPushButton>(*flow, "batchDisplaySubscriptions")->click();
        QVERIFY(added);
        QTRY_COMPARE(display->rowCount(), 2);
        QVERIFY(selected(source) && selected(blob));
        QVERIFY(w.draft().workflows.front().interface.outputs.empty());
        child<QPushButton>(*flow, "debugExecute")->click();
        auto* results = child<QTableWidget>(*flow, "debugOutputs");
        QTRY_VERIFY(child<ImagePanel>(*flow, "debugImagePanel")->frame());
        QTRY_VERIFY(child<RunController>(w, "runController")->can_start());
        QCOMPARE(results->rowCount(), 2);
        QTRY_VERIFY(results->item(0, 1)->text().toDouble() > 0);
        QTRY_VERIFY(results->item(0, 2)->text().contains(QStringLiteral("快照")));
        QVERIFY(!results->item(0, 2)->text().contains(QStringLiteral("此前配置")));
        bool numeric = false;
        QVERIFY(results->item(1, 1)->text().toDouble(&numeric) > 0 && numeric);
        capture(*flow, "flow-display");
        flow->close();
        w.save_document();
        QTRY_VERIFY(!w.file_busy());
        auto saved = take(infrastructure::load_solution(directory, registry));
        const auto* placement = find_placement(saved.solution(), id, blob);
        QVERIFY(placement && placement->debug.outputs.size() == 1);
        QVERIFY(!placement->debug.outputs.front().include_node_name);
        QCOMPARE(placement->debug.outputs.front().id.text(), "total_area");
        QFile manifest(folder.filePath("solution.json"));
        QVERIFY(manifest.open(QIODevice::ReadOnly));
        auto json = QString::fromUtf8(manifest.readAll());
        manifest.close();
        const auto pos = json.indexOf("\"debug\"");
        QVERIFY(pos >= 0);
        const auto version = QRegularExpression(R"("version"\s*:\s*(1))").match(json, pos);
        QVERIFY(version.hasMatch());
        json.replace(version.capturedStart(1), 1, "999");
        QVERIFY(manifest.open(QIODevice::WriteOnly | QIODevice::Truncate));
        QVERIFY(manifest.write(json.toUtf8()) > 0);
        manifest.close();
        const auto bad = infrastructure::load_solution(directory, registry);
        QVERIFY(std::holds_alternative<Diagnostic>(bad));
        QCOMPARE(std::get<Diagnostic>(bad).code, ErrorCode::UnsupportedSolutionContent);
    }

    void overview_and_image_tools()
    {
        QTemporaryDir folder;
        EditorWindow w(take(make_empty_solution("test")),take(app::make_production_tool_registry()));
        w.show();
        w.open_document(sample(folder));
        QTRY_VERIFY(!w.file_busy() && w.draft().workflows.size()==3);
        trigger(w,"showSolutionOverview");
        auto* card=child<QToolButton>(w,"openFlowSettings");
        QTRY_VERIFY(card->isVisible());
        capture(w,"overview");
        card->click();
        auto* flow=child<QDialog>(w,"workflowSettingsDialog");
        QVERIFY(flow->isWindow());
        child<QPushButton>(*flow,"debugExecute")->click();
        auto* controller=child<RunController>(w,"runController");
        QTRY_VERIFY(controller->can_start() && !controller->runs().empty());
        QTRY_VERIFY(child<ImagePanel>(*flow,"debugImagePanel")->frame());
        flow->close();
        trigger(w,"showSolutionOverview");
        auto* scene=dynamic_cast<ControlScene*>(child<QGraphicsView>(w,"workflowCanvas")->scene());
        QVERIFY(scene && scene->reveal_node(w.draft().workflows[0].nodes[0].id));
        auto* panel=child<ImagePanel>(w,"imagePanel");
        QTRY_VERIFY(panel->frame());
        auto* lower=child<QTabBar>(w,"workspaceResultTabs");
        QCOMPARE(lower->count(),2);
        QCOMPARE(lower->tabText(0),QStringLiteral("历史结果"));
        QTRY_VERIFY(child<QPushButton>(w,"clearSourceImages")->isVisible());
        QCoreApplication::processEvents();
        inspect_center(*panel);
        capture(*child<QSplitter>(w,"resultsSplitter"),"source");
        QVERIFY(scene->reveal_node(w.draft().workflows[0].nodes[1].id));
        QTRY_COMPARE(lower->count(),3);
        auto* dual=child<QToolButton>(*panel,"imageDual");
        QVERIFY(dual->isEnabled());
        dual->click();
        QVERIFY(child<ImageView>(*panel,"subscribedInputImage")->isVisible());
        QCoreApplication::processEvents();
        capture(*child<QSplitter>(w,"resultsSplitter"),"dual");
        child<QToolButton>(*panel,"imageCrosshair")->click();
        auto* dialog=child<QDialog>(*panel,"crosshairDialog");
        QVERIFY(dialog->isWindow() && dialog->isVisible());
        const auto form = child<QDoubleSpinBox>(*dialog,"coordinateX")->palette();
        QVERIFY(form.color(QPalette::Active, QPalette::Base).lightness()
            - form.color(QPalette::Active, QPalette::Text).lightness() > 120);
        QVERIFY(form.color(QPalette::Disabled, QPalette::Base).lightness()
            - form.color(QPalette::Disabled, QPalette::Text).lightness() > 75);
        auto* a=child<QGroupBox>(*dialog,"crosshair1");
        auto* b=child<QGroupBox>(*dialog,"crosshair2");
        a->setChecked(true);
        b->setChecked(true);
        child<QDoubleSpinBox>(*a,"coordinateX")->setValue(5);
        child<QPushButton>(*b,"centerCrosshair")->click();
        QCOMPARE(child<QDoubleSpinBox>(*a,"coordinateX")->value(),5.);
        QCOMPARE(child<QDoubleSpinBox>(*b,"coordinateX")->value(),19.5);
        capture(*dialog,"crosshairs");
        dialog->close();
        trigger(w,"clearSolutionResults");
        QTRY_VERIFY(controller->runs().empty());
        QVERIFY(!panel->frame());
    }
};
}
QTEST_MAIN(visionpro::ui::DebugConfigurationTests)
#include "debug_configuration_tests.moc"
