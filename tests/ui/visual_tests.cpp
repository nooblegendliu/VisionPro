#include "node_ui_tests.hpp"
#include "control_scene.hpp"
#include "module_history_panel.hpp"
#include "module_preview.hpp"
#include "module_display.hpp"
#include "workspace_results.hpp"
#include <QTableView>
#include <QCheckBox>
#include "editor_window.hpp"
#include "empty_solution.hpp"
#include "run_controller.hpp"
#include "image_panel.hpp"
#include "image_comparison.hpp"
#include "image_source_fields.hpp"
#include <visionpro/workflow/copy.hpp>
#include "run_image.hpp"
#include "run_panel.hpp"
#include "production_tool_catalog.hpp"
#include "visual_preview.hpp"
#include "image_source.hpp"
#include "vision/threshold.hpp"
#include "vision/descriptor_fields.hpp"
#include "vision/blob_analysis_registration.hpp"
#include "vision/image_output.hpp"

#include <visionpro/core/id_factory.hpp>
#include <visionpro/core/runtime_id_factory.hpp>
#include <visionpro/core/schema_id_factory.hpp>
#include <visionpro/infrastructure/region_text.hpp>
#include <visionpro/infrastructure/subgraph_package.hpp>
#include <visionpro/workflow/workflow_session.hpp>
#include <visionpro/workflow/validation.hpp>

#include <QComboBox>
#include <QContextMenuEvent>
#include <QAction>
#include <QDialog>
#include <QDialogButtonBox>
#include <QGraphicsView>
#include <QSpinBox>
#include <QTabBar>
#include <QTabWidget>
#include <QTimer>
#include <QGraphicsSimpleTextItem>
#include <QDir>
#include <QDockWidget>
#include <QGraphicsPathItem>
#include <QGraphicsPixmapItem>
#include <QLabel>
#include <QMenu>
#include <QPointer>
#include <QPushButton>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QTest>
#include <QToolButton>
#include <QTreeWidget>
#include <QUndoStack>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <stdexcept>

namespace visionpro::ui {
namespace {
using namespace core;
using namespace infrastructure;
using namespace workflow;
using namespace std::chrono_literals;
namespace fs = std::filesystem;

template<class T> T take(Result<T> result)
{
    if (const auto* failure = std::get_if<Diagnostic>(&result)) { throw std::runtime_error(failure->message); }
    return std::get<T>(std::move(result));
}

template<class T> T id(std::string_view suffix)
{ return take(IdFactory::parse<T>("5ca4f87a-ea1e-4d62-89b0-" + std::string(suffix))); }

template<class T> T key(std::string_view name) { return take(SchemaIdFactory::parse<T>(name)); }
const auto workflow_id = id<WorkflowId>("000000000103");
const auto threshold_id = id<NodeId>("000000001303");
const auto blob_id = id<NodeId>("000000001304");
const auto frame_id = key<CoordinateSystemId>("test.ui.frame");

QList<QPoint> members(const RasterMask& mask)
{
    QList<QPoint> points;
    for (std::size_t y = 0; y < mask.pixels.height(); ++y) {
        const auto row = take(mask.pixels.row(y));
        for (std::size_t x = 0; x < row.size(); ++x) {
            if (row[x] != std::byte{0}) { points.push_back({static_cast<int>(x), static_cast<int>(y)}); }
        }
    }
    return points;
}

NodeResult run_result(const RunHandle& run, const RunProgress& progress, const NodeId& node)
{
    const auto call = std::ranges::find(progress.nodes, node, &RunNodeProgress::node);
    if (call == progress.nodes.end() || !call->invocation.has_value()) {
        throw std::runtime_error("The fixture node did not run.");
    }
    return take(run.lookup(*call->invocation)).value();
}

ModuleDisplayConfig hidden_blob_layers()
{
    ModuleDisplayConfig display;
    for (const auto* item : {&module_display::bounds, &module_display::centroid, &module_display::contours,
                             &module_display::mask, &module_display::detection}) {
        module_display::edit_layer(display, *item).visible = false;
    }
    return display;
}

} // namespace

void NodeUiTests::blob_analysis_result_history_and_display()
{
    const auto registry = take(app::make_production_tool_registry());
    const auto input = key<InputId>("image");
    Workflow flow{workflow_id, "Blob", {key<SchemaId>("test.ui.blob"), 1, {{input, "Image", DataType::image()}}},
        {{blob_id, "Blob分析", ToolConfiguration{key<ToolTypeId>("visionpro.locate.blob_analysis"), 1},
            {{input, {ScopedInputReference{workflow_id, {}, input, {}}}}}}}, {}, {}, {blob_id}};
    Solution solution{take(IdFactory::generate<SolutionId>()), "Blob", solution_format_version, 1, {flow}, {}, {}, {}, {{frame_id, CoordinateKind::Image, MeasurementUnit::Pixel, {0, 0}, {1, 0}, {0, -1}, Handedness::LeftHanded}}};
    ModuleDisplayConfig style;
    auto& overview = module_display::edit_text(style, module_display::blob_text);
    overview.caption = "{count}  blobs";
    overview.text_x_source = IndexOutputReference{workflow_id, blob_id, key<OutputId>("count"), {}};
    module_display::edit_layer(style, module_display::rotated_box).visible = true;
    module_display::edit_layer(style, module_display::bounds).style.color = "#FF2233";
    solution.layouts.push_back({workflow_id, {{blob_id, 4, 8, {}, style}}});
    QTemporaryDir package;
    QVERIFY(package.isValid());
    const fs::path directory{package.path().toStdU16String()};
    take(write_new_solution(directory, solution));
    const auto loaded = take(load_solution(directory, registry));
    QCOMPARE(find_placement(loaded.solution(), workflow_id, blob_id)->display, style);
    const auto copied = take(clone_solution(loaded.solution(), ExternalReferencePolicy::Reject));
    const auto& copy = copied.solution.layouts.front().nodes.front();
    QCOMPARE(copy.display.texts.at(0).text_x_source->node, copy.node);
    QVERIFY(copy.node != blob_id);
    auto grouped = solution;
    auto& nested = grouped.workflows.front();
    const auto group_id = id<NodeId>("000000001390");
    nested.nodes.front().bindings.front().sources = {ScopedInputReference{workflow_id, group_id, input, {}}};
    nested.nodes.push_back({group_id, "Blob组", GroupConfiguration{nested.interface, {blob_id}},
        {{input, {ScopedInputReference{workflow_id, {}, input, {}}}}}});
    nested.entries = {group_id};
    nested.containment = {{group_id, blob_id}};
    take(export_subgraph_package(directory / "group", grouped, workflow_id, group_id, registry));
    const auto imported = take(import_subgraph_package(directory / "group", solution, workflow_id, {}, registry));
    const auto& imported_flow = *find_workflow(imported.solution, workflow_id);
    const auto imported_child = std::ranges::find(imported_flow.containment, *imported.group, &Containment::parent);
    QVERIFY(imported_child != imported_flow.containment.end());
    const auto* imported_style = find_placement(imported.solution, workflow_id, imported_child->child);
    QVERIFY(imported_style && imported_style->display.texts.size() == 1);
    QCOMPARE(imported_style->display.texts.at(0).text_x_source->node, imported_child->child);
    const auto session = take(WorkflowSession::create(registry));
    const auto snapshot = take(session->activate(loaded.solution()));
    QDockWidget upper, lower;
    auto* image = new ImagePanel;
    auto* history = new ModuleHistoryPanel;
    WorkspaceResults workspace(upper, lower, *image, *history);
    history->set_selection(&flow, &flow.nodes.front());
    workspace.result_tabs()->setCurrentIndex(0);
    upper.resize(640, 480); upper.show();
    lower.resize(680, 280); lower.show();
    auto* table = lower.findChild<QTableView*>("blobResults");
    QVERIFY(table);
    std::vector<RunHandle> runs;
    const auto show = [&] {
        workspace.update(solution, &flow, &flow.nodes.front(), registry, 1, {}, true);
        const auto run = history->selected_run();
        const auto call = history->selected_invocation();
        if (!run || !call) { throw std::runtime_error("Missing Blob invocation"); }
        take(show_run_image(*image, *run, *call, {}, &solution));
    };
    for (const bool empty : {false, true}) {
        std::array<std::byte, 32> pixels;
        pixels.fill(std::byte{255});
        if (!empty) { pixels[1] = pixels[2] = pixels[20] = std::byte{0}; }
        const auto handle = take(ImageHandle::copy({8, 4, 8, {PixelDepth::UInt8, ChannelOrder::Mono}}, pixels, frame_id));
        const auto request = take(RunRequest::create(snapshot, WorkflowTarget{workflow_id}, {{input, take(DataValue::image({handle}))}},
            {TriggerKind::Manual, key<SchemaId>("test.ui.blob")}));
        const auto submitted = session->submit(request);
        const auto run = std::get<RunHandle>(submitted);
        const auto finished = take(run.wait(RunWaitTarget::Quiescence, std::chrono::steady_clock::now() + 10s));
        QCOMPARE(finished.progress.status, ExecutionStatus::Succeeded);
        runs.push_back(run);
        history->update_runs(runs);
        if (empty) {
            show();
            QCOMPARE(table->model()->rowCount(), 2);
            QCOMPARE(history->selected_run()->identity(), runs.front().identity());
            history->findChild<QCheckBox*>("followLatest")->setChecked(true);
        }
        show();
        QCOMPARE(table->model()->rowCount(), empty ? 0 : 2);
        QVERIFY(image->frame() && *image->frame() == handle);
        const auto result = run_result(run, finished.progress, blob_id);
        const auto pictures = workspace_image_sources(run, result);
        QCOMPARE(pictures.size(), 4U);
        QVERIFY(!pictures.front().output);
        QVERIFY(pictures.back().label.contains(QStringLiteral("未启用")));
        if (!empty) {
            QCOMPARE(table->model()->index(0, 2).data().toDouble(), 2.0);
            QCOMPARE(table->model()->index(1, 6).data().toString(), QStringLiteral("—"));
            auto* view = image->findChild<ImageView*>();
            const auto before = view->viewport()->grab().toImage();
            table->selectRow(0);
            QVERIFY(view->viewport()->grab().toImage() != before);
            table->sortByColumn(2, Qt::AscendingOrder);
            QCOMPARE(table->model()->index(0, 0).data().toInt(), 1);
            const auto& items = *std::get<DataValue>(result.output(key<OutputId>("items"))->content).elements();
            QCOMPARE(*items.front().field(key<FieldId>("area"))->as_float64(), 2.0);
            workspace.image_tabs()->setCurrentIndex(1);
            workspace.update(solution, &flow, &flow.nodes.front(), registry, 1, {}, true);
            auto* tree = upper.findChild<QTreeWidget*>();
            const auto entries = upper.findChildren<QTreeWidget*>();
            const auto data_tree = std::ranges::find_if(entries, [](auto* t) { return t->topLevelItemCount() && t->topLevelItem(0)->childCount(); });
            QVERIFY(data_tree != entries.end());
            tree = *data_tree;
            QTreeWidgetItem* objects{};
            for (int i = 0; i < tree->topLevelItem(0)->childCount(); ++i) {
                auto* row = tree->topLevelItem(0)->child(i);
                if (row->data(0, Qt::UserRole) == "items") { objects = row; break; }
            }
            QVERIFY(objects);
            objects->setExpanded(true);
            QCOMPARE(objects->childCount(), 2);
            workspace.image_tabs()->setCurrentIndex(0);
            history->browse_run(run);
        }
    }
    history->browse_run(runs.front());
    show();
    QCOMPARE(table->model()->rowCount(), 2);
    QCOMPARE(history->selected_run()->identity(), runs.front().identity());
}

void NodeUiTests::upstream_display_uses_selected_invocation()
{
    const auto registry = take(app::make_production_tool_registry());
    const auto sample = fs::path(VISIONPRO_SAMPLES_DIRECTORY) / "condition-detection";
    const auto document = take(load_solution(sample, registry));
    const auto& original = document.solution().workflows.front();
    const auto producer = *std::ranges::find_if(original.nodes, [](const Node& n) { return is_blob_analysis(&n); });
    const auto condition = *std::ranges::find_if(original.nodes, [](const Node& n) { return is_condition_detection(&n); });
    const auto input = key<InputId>("image");
    const Binding pixels{input, {ScopedInputReference{original.id, {}, input, {}}}};
    auto blob = producer;
    *std::ranges::find(blob.bindings, BindingTarget{input}, &Binding::target) = pixels;
    const auto base = key<InputId>("base");
    Node consumer{threshold_id, "下游 Blob", blob.configuration, {{input, {ScopedInputReference{original.id, {}, base, {}}}}}};
    Workflow flow{original.id, "前项显示", {key<SchemaId>("test.overlay"), 1, {{input, "输入图像", DataType::image()},
        {base, "显示底图", DataType::image()}}},
        {blob, condition, consumer}, {{take(IdFactory::generate<ControlLinkId>()), blob.id, {}, condition.id},
        {take(IdFactory::generate<ControlLinkId>()), condition.id, {}, consumer.id}}, {}, {blob.id}};
    Solution solution{document.solution().id, "前项显示", solution_format_version, 1, {flow}, {}, {}, {}, document.solution().coordinates};
    const IndexOutputReference items{flow.id, blob.id, key<OutputId>("items"), {}};
    const InheritedRegion feature{flow.id, blob.id, key<OutputId>("items"), key<CoordinateSystemId>("blob.image"),
        MeasurementUnit::Pixel, 0, {}, {ElementSelection{0}, FieldSelection{key<FieldId>("rotated_box")}},
        RegionInterpretation::RotatedBox};
    const IndexOutputReference verdict{flow.id, condition.id, key<OutputId>("result_text"), {}};
    NodePlacement placement{consumer.id, 0, 0, {}, hidden_blob_layers()};
    module_display::edit_text(placement.display, module_display::blob_text).caption_source = verdict;
    placement.display.upstream = UpstreamDisplay{{items, key<SchemaId>("blob_boxes"), true, DisplayItemStyle{{}, {}, 100, 2, "#FF00FF"}},
        {items, key<SchemaId>("blob_centroids"), true, DisplayItemStyle{{}, {}, 100, 2, "#00FFFF"}},
        {verdict, key<SchemaId>("text")}};
    solution.layouts.push_back({flow.id, {placement}});
    const auto session = take(WorkflowSession::create(registry));
    const auto snapshot = take(session->activate(solution));
    ImagePanel panel;
    panel.resize(480, 420);
    panel.show();
    QVERIFY(QTest::qWaitForWindowExposed(&panel));
    auto* view = panel.findChild<ImageView*>();
    const auto captions = [&] {
        QStringList result;
        for (auto* item : view->scene()->items()) {
            auto* caption = dynamic_cast<QGraphicsSimpleTextItem*>(item);
            if (caption && caption->isVisible()) { result << caption->text(); }
        }
        return result;
    };
    const auto displayed = [&](const RunHandle& run, const Solution* layout = nullptr) {
        const auto result = run_result(run, take(run.inspect()), consumer.id);
        take(show_run_image(panel, run, result.data().identity.invocation, {}, layout));
        return view->viewport()->grab().toImage();
    };
    const auto source = QImage(QString::fromStdU16String((sample / "parts.png").u16string())).convertToFormat(QImage::Format_Grayscale8);
    QVERIFY(!source.isNull());
    const auto mono_image = [](const QImage& image, const CoordinateSystemId& frame) {
        return take(ImageHandle::copy({static_cast<std::size_t>(image.width()), static_cast<std::size_t>(image.height()),
            static_cast<std::size_t>(image.bytesPerLine()), {PixelDepth::UInt8, ChannelOrder::Mono}},
            std::as_bytes(std::span{image.constBits(), static_cast<std::size_t>(image.sizeInBytes())}), frame));
    };
    std::vector<RunHandle> runs;
    QImage first;
    for (const bool empty : {false, true}) {
        auto image = source.copy();
        if (empty) { image.fill(255); }
        const auto handle = mono_image(image, feature.coordinate_frame);
        const auto request = take(RunRequest::create(snapshot, WorkflowTarget{flow.id},
            {{input, take(DataValue::image({handle}))}, {base, take(DataValue::image({handle}))}},
            {TriggerKind::Manual, key<SchemaId>("test.overlay")}));
        const auto run = std::get<RunHandle>(session->submit(request));
        const auto done = take(run.wait(RunWaitTarget::Quiescence, std::chrono::steady_clock::now() + 10s));
        QCOMPARE(done.progress.status, ExecutionStatus::Succeeded);
        const auto consumer_result = run_result(run, done.progress, consumer.id);
        const auto caller = consumer_result.data().identity.invocation;
        const auto choices = workspace_image_sources(run, consumer_result, true);
        const auto preceding = std::ranges::find_if(choices, [&](const WorkspaceImageSource& source) {
            return source.upstream && source.result.invocation.node == blob.id && !source.output;
        });
        QVERIFY(preceding != choices.end());
        QVERIFY(choices.front().subscribed_input);
        QCOMPARE(take(workspace_layer(run, choices.front(), *preceding)).size(), image.size());
        if (!runs.empty()) {
            const auto mismatch = workspace_layer(runs.front(), choices.front(), *preceding);
            QVERIFY(std::holds_alternative<Diagnostic>(mismatch));
            QCOMPARE(std::get<Diagnostic>(mismatch).code, ErrorCode::ResultIdentityMismatch);
        }
        const auto preview = inherited_preview_output(run, caller, feature);
        QVERIFY(preview && preview->elements());
        QCOMPARE(preview->elements()->empty(), empty);
        const auto record = run_result(run, done.progress, condition.id);
        QCOMPARE(record.data().judgement, empty ? Judgement::NG : Judgement::OK);
        const auto text = empty ? QStringLiteral("NG") : QStringLiteral("OK");
        const auto shown = displayed(run);
        QVERIFY(captions().contains(text) && captions().contains(QStringLiteral("结果：") + text));
        auto switched = solution;
        for (auto& layer : switched.layouts.front().nodes.front().display.upstream) { layer.visible = false; }
        displayed(run, &switched);
        QCOMPARE(captions(), QStringList{text});
        if (!empty) {
            first = shown;
            auto& rows = switched.layouts.front().nodes.front().display.upstream;
            const auto plain = displayed(run, &switched);
            rows[0].visible = true;
            const auto boxes = displayed(run, &switched);
            QVERIFY(boxes != plain);
            rows[1].visible = true;
            QVERIFY(displayed(run, &switched) != boxes);
        }
        QCOMPARE(take(run.inspect()).call_order, done.progress.call_order);
        runs.push_back(run);
    }
    QCOMPARE(displayed(runs.front()), first);
    QVERIFY(captions().contains(QStringLiteral("结果：OK")));
    for (const bool reuse_pixels : {false, true}) {
        auto frame = *runs.front().request().input(input)->value.as_image();
        auto different = frame;
        if (reuse_pixels) {
            const auto camera = take(IdFactory::generate<ResourceId>());
            frame.frame = FrameId{camera, 1};
            different.frame = FrameId{camera, 2};
        } else {
            different.image = take(frame.image.clone());
        }
        const auto request = take(RunRequest::create(snapshot, WorkflowTarget{flow.id},
            {{input, take(DataValue::image(frame))}, {base, take(DataValue::image(different))}}, runs.front().request().trigger()));
        const auto separate = std::get<RunHandle>(session->submit(request));
        QCOMPARE(take(separate.wait(RunWaitTarget::Quiescence, std::chrono::steady_clock::now() + 10s)).progress.status, ExecutionStatus::Succeeded);
        displayed(separate);
        const auto separate_consumer = run_result(separate, take(separate.inspect()), consumer.id);
        const auto separate_call = separate_consumer.data().identity.invocation;
        const auto unrelated = workspace_image_sources(separate, separate_consumer, true);
        const auto upstream = std::ranges::find_if(unrelated, [&](const WorkspaceImageSource& item) {
            return item.result.invocation.node == blob.id && !item.output;
        });
        QVERIFY(upstream != unrelated.end());
        const auto distinct = workspace_layer(separate, unrelated.front(), *upstream);
        QVERIFY(std::holds_alternative<Diagnostic>(distinct));
        QCOMPARE(std::get<Diagnostic>(distinct).code, ErrorCode::ResultIdentityMismatch);
        QVERIFY(!inherited_preview_output(separate, separate_call, feature));
        auto corrected = feature;
        corrected.transform = Transform2D{feature.coordinate_frame, feature.coordinate_frame, feature.unit, feature.unit};
        QVERIFY(!inherited_preview_output(separate, separate_call, corrected));
        QVERIFY(panel.findChild<QLabel*>("imageProvenance")->text().contains(QStringLiteral("不同图像")));
    }

    // Bind the selected box to the second Blob so execution must enforce the same alignment as preview.
    const RegionDefinition roi{take(IdFactory::generate<RegionId>()), feature.coordinate_frame, feature.unit, feature};
    set_source_value(solution.workflows.front().nodes.back(), "roi", ConfigValue::some(take(ConfigValue::region2d(roi))));
    auto root = solution.coordinates.front();
    root.id = frame_id;
    solution.coordinates.push_back(root);
    const auto bound = take(session->publish(snapshot, solution, {}));
    const auto whole = mono_image(source.copy(0, 0, source.width() + 1, source.height()), root.id);
    const auto width = whole.width() - 1;
    const auto camera = take(IdFactory::generate<ResourceId>());
    const ImageFrame reference{take(whole.crop({0, 0, width, whole.height()}, feature.coordinate_frame)), FrameId{camera, 1}};
    const auto execute = [&](const ImageFrame& target) {
        const auto request = take(RunRequest::create(bound, WorkflowTarget{flow.id},
            {{input, take(DataValue::image(reference))}, {base, take(DataValue::image(target))}}, runs.front().request().trigger()));
        return std::get<RunHandle>(session->submit(request));
    };
    const auto aligned = execute(reference);
    const auto done = take(aligned.wait(RunWaitTarget::Quiescence, std::chrono::steady_clock::now() + 10s));
    QCOMPARE(done.progress.status, ExecutionStatus::Succeeded);
    const auto result = run_result(aligned, done.progress, consumer.id);
    QVERIFY(inherited_preview_output(aligned, result.data().identity.invocation, feature));
    const auto* mask = result.output(key<OutputId>("roi_mask"));
    QVERIFY(mask);
    const auto* value = std::get_if<DataValue>(&mask->content);
    QVERIFY(value && value->as_raster_mask());
    QCOMPARE(members(*value->as_raster_mask()).size(), 30);

    const auto rejected = [&](const ImageFrame& target, ErrorCode expected) {
        const auto run = execute(target);
        const auto progress = take(run.wait(RunWaitTarget::Quiescence, std::chrono::steady_clock::now() + 10s)).progress;
        QCOMPARE(progress.status, ExecutionStatus::Failed);
        const auto reader = std::ranges::find(progress.nodes, consumer.id, &RunNodeProgress::node);
        QVERIFY(reader != progress.nodes.end());
        QCOMPARE(reader->status, ExecutionStatus::Failed);
        QVERIFY(std::ranges::any_of(progress.diagnostics, [&](const Diagnostic& issue) {
            return issue.code == expected && issue.location.node == consumer.id && issue.location.parameter == key<ParameterId>("roi");
        }));
    };
    rejected({reference.image, FrameId{camera, 2}}, ErrorCode::ResultIdentityMismatch);
    rejected({take(reference.image.clone()), reference.frame}, ErrorCode::ResultIdentityMismatch);
    rejected({take(whole.crop({1, 0, width, whole.height()}, feature.coordinate_frame)), reference.frame},
        ErrorCode::CoordinateMismatch);
}

void NodeUiTests::browses_ten_thousand_blob_results()
{
    const auto registry = take(app::make_production_tool_registry());
    const auto input = key<InputId>("image");
    Workflow flow{workflow_id, "计数", {key<SchemaId>("test.ui.large_blob"), 1, {{input, "输入", DataType::image()}}},
        {{blob_id, "Blob分析", ToolConfiguration{key<ToolTypeId>("visionpro.locate.blob_analysis"), 1},
            {{input, {ScopedInputReference{workflow_id, {}, input, {}}}}, {key<ParameterId>("max_results"), {ConfigValue::integer(10000)}}}}},
        {}, {}, {blob_id}};
    Solution solution{take(IdFactory::generate<SolutionId>()), "批量结果", solution_format_version, 1, {flow}, {}, {}, {}, {{frame_id, CoordinateKind::Image, MeasurementUnit::Pixel, {0, 0}, {1, 0}, {0, -1}, Handedness::LeftHanded}}};
    auto session = take(WorkflowSession::create(registry));
    const auto snapshot = take(session->activate(solution));
    std::vector<std::byte> pixels(200 * 200, std::byte{255});
    for (int y = 0; y < 200; y += 2) {
        for (int x = 0; x < 200; x += 2) { pixels[y * 200 + x] = std::byte{0}; }
    }
    const auto frame = take(ImageHandle::copy({200, 200, 200, {PixelDepth::UInt8, ChannelOrder::Mono}}, pixels, frame_id));
    const auto request = take(RunRequest::create(snapshot, WorkflowTarget{workflow_id}, {{input, take(DataValue::image({frame}))}},
        {TriggerKind::Manual, key<SchemaId>("test.ui.large_blob")}));
    const auto run = std::get<RunHandle>(session->submit(request));
    const auto finished = take(run.wait(RunWaitTarget::Quiescence, std::chrono::steady_clock::now() + 30s));
    QCOMPARE(finished.progress.status, ExecutionStatus::Succeeded);
    QDockWidget upper, lower;
    auto* image = new ImagePanel;
    auto* history = new ModuleHistoryPanel;
    WorkspaceResults workspace(upper, lower, *image, *history);
    upper.resize(640, 480); lower.resize(680, 280); upper.show(); lower.show();
    workspace.result_tabs()->setCurrentIndex(0);
    auto* table = lower.findChild<QTableView*>("blobResults");
    auto* view = image->findChild<ImageView*>();
    const auto editors = table->findChildren<QWidget*>().size();
    const auto graphics = view->scene()->items().size();
    history->set_selection(&flow, &flow.nodes.front());
    history->update_runs(std::array{run});
    workspace.update(solution, &flow, &flow.nodes.front(), registry, 1, {}, true);
    take(show_run_image(*image, run, *history->selected_invocation(), {}, &solution));
    QCOMPARE(table->model()->rowCount(), 10000);
    table->sortByColumn(0, Qt::DescendingOrder);
    QCOMPARE(table->model()->index(0, 0).data().toInt(), 9999);
    QCOMPARE(table->model()->index(9999, 0).data().toInt(), 0);
    solution.layouts.push_back({workflow_id, {{blob_id, 0, 0, {}, hidden_blob_layers()}}});
    take(image->refresh_display(solution));
    const auto plain = view->viewport()->grab().toImage();
    table->selectRow(0);
    QVERIFY(view->viewport()->grab().toImage() != plain);
    QCOMPARE(table->findChildren<QWidget*>().size(), editors);
    QCOMPARE(view->scene()->items().size(), graphics);
}

void NodeUiTests::displays_binarized_image_and_roi_mask_separately() try
{
    QTemporaryDir temporary;
    QVERIFY(temporary.isValid());
    const auto registry = take(app::make_production_tool_registry());
    const fs::path directory{temporary.path().toStdU16String()};
    const auto sample = fs::path(VISIONPRO_SAMPLES_DIRECTORY) / "image-binarization";
    for (const auto file : {"solution.json", "gray-levels.png"}) { QVERIFY(fs::copy_file(sample / file, directory / file)); }
    const auto document = take(load_solution(directory, registry));
    const auto& flow = document.solution().workflows.front();
    const auto node = std::ranges::find_if(flow.nodes, [](const Node& n) { return is_image_threshold(&n); });
    QVERIFY(node != flow.nodes.end());
    const auto execution = take(open_solution_execution(document, registry));
    const auto request = take(RunRequest::create(execution.snapshot, WorkflowTarget{flow.id}, {},
        {TriggerKind::Manual, key<SchemaId>("test.ui.binarization")}));
    const auto submission = execution.engine->submit(request);
    const auto* run = std::get_if<RunHandle>(&submission);
    QVERIFY2(run, run ? "" : std::get<RunRejected>(submission).diagnostic.message.c_str());
    const auto waited = take(run->wait(RunWaitTarget::Quiescence, std::chrono::steady_clock::now() + 10s));
    QCOMPARE(waited.progress.status, ExecutionStatus::Succeeded);
    take(document.flush_image_archive());
    const QDir results(temporary.filePath("results"));
    const auto files = results.entryList({"*.bmp"}, QDir::Files);
    QCOMPARE(files.size(), 1);
    const QImage saved(results.filePath(files.front()));
    QVERIFY(!saved.isNull());
    const auto result = run_result(*run, waited.progress, node->id);
    QCOMPARE(result.data().status, ExecutionStatus::Succeeded);
    const auto sources = workspace_image_sources(*run, result);
    QCOMPARE(sources.size(), 2U);
    const auto all_sources = workspace_image_sources(*run, result, true);
    const auto origin = std::ranges::find_if(all_sources, [](const WorkspaceImageSource& candidate) {
        return candidate.subscribed_input && candidate.upstream;
    });
    QVERIFY(origin != all_sources.end());
    QCOMPARE(std::ranges::count_if(all_sources, [&](const WorkspaceImageSource& candidate) {
        return candidate.result == origin->result && candidate.output == origin->output;
    }), 1);
    const auto composite_source = take(workspace_layer(*run, *origin, sources.front()));
    QCOMPARE(composite_source.size(), saved.size());
    ImagePanel panel;
    panel.show();
    auto* toggle = panel.findChild<QToolButton*>("showDetectionRoi");
    QVERIFY(toggle);
    const auto binary = key<OutputId>("binary");
    const auto mask = key<OutputId>("mask_image");
    ImagePanel replay;
    replay.set_mode(ImagePanel::Mode::Module);
    replay.resize(620, 360);
    replay.show();
    QVERIFY(QTest::qWaitForWindowExposed(&replay));
    auto* roi_switch = replay.findChild<QToolButton*>("showDetectionRoi");
    QVERIFY(roi_switch);
    const auto menu_at_image = [](ImagePanel& target) {
        auto* surface = target.findChild<ImageView*>("imageView")->viewport();
        const auto at = surface->rect().center();
        QTest::mouseClick(surface, Qt::RightButton, {}, at);
        QContextMenuEvent event(QContextMenuEvent::Mouse, at, surface->mapToGlobal(at));
        QApplication::sendEvent(surface, &event);
        return qobject_cast<QMenu*>(QApplication::activePopupWidget());
    };
    QVERIFY(!menu_at_image(replay));
    for (const auto& output : {binary, mask}) {
        const auto entry = std::ranges::find(sources, std::optional{output}, &WorkspaceImageSource::output);
        QVERIFY(entry != sources.end());
        QVERIFY(!take(workspace_thumbnail(*run, *entry, document.solution())).isNull());
        take(show_run_image(panel, *run, result.data().identity.invocation, output, &document.solution(), true));
        const auto& pixels = std::get<DataValue>(result.output(output)->content).as_image()->image;
        QVERIFY(panel.frame() && *panel.frame() == pixels);
        QCOMPARE(toggle->isVisible(), output == binary);
        // History and computed graphics only expose display commands.
        auto* base = menu_at_image(panel);
        QVERIFY(base && base->objectName() == "imageContextMenu");
        QCOMPARE(base->actions().size(), 2);
        QCOMPARE(base->actions().front()->text(), QStringLiteral("自适应"));
        QCOMPARE(base->actions().back()->text(), QStringLiteral("原始大小（1）"));
        base->close();
        take(show_run_image(replay, *run, result.data().identity.invocation, output, &document.solution(), true));
        auto* popup = menu_at_image(replay);
        QVERIFY(popup && popup->objectName() == "imageContextMenu");
        QCOMPARE(popup->actions().size(), output == binary ? 3 : 2);
        if (output == binary) {
            auto* action = popup->actions().last();
            QVERIFY(action->text() == "显示检测区" && action->isChecked() && roi_switch->isChecked());
            QTest::mouseClick(popup, Qt::LeftButton, {}, popup->actionGeometry(action).center());
            QVERIFY(!roi_switch->isChecked());
            popup = menu_at_image(replay);
            QVERIFY(popup);
            QPointer<QAction> stale = popup->actions().last();
            take(show_run_image(replay, *run, result.data().identity.invocation, output, &document.solution(), true));
            QVERIFY(!QApplication::activePopupWidget());
            if (stale) { stale->trigger(); }
            QVERIFY(!roi_switch->isChecked());
        } else {
            popup->close();
        }
        if (output == binary) {
            QCOMPARE(saved.size(), QSize(static_cast<int>(pixels.width()), static_cast<int>(pixels.height())));
            for (int y = 0; y < saved.height(); ++y) {
                const auto row = take(pixels.row(static_cast<std::size_t>(y)));
                for (int x = 0; x < saved.width(); ++x) {
                    QCOMPARE(qGray(saved.pixel(x, y)), std::to_integer<int>(row[static_cast<std::size_t>(x)]));
                }
            }
            auto styled = document.solution();
            auto& positions = styled.layouts.front().nodes;
            const auto placement = std::ranges::find(positions, node->id, &NodePlacement::node);
            QVERIFY(placement != positions.end());
            auto& display = placement->display;
            auto& detection = module_display::edit_layer(display, module_display::detection);
            detection.style.ok_color = "#31ab62";
            detection.style.thickness = 4;
            detection.style.opacity = 53;
            auto& mask_layer = module_display::edit_layer(display, module_display::mask);
            mask_layer.visible = false;
            auto& text_layer = module_display::edit_text(display, module_display::region_text);
            text_layer.caption = "Part A";
            text_layer.font_size = 18;
            text_layer.text_x = 3;
            text_layer.text_y = 2;
            const auto hidden_thumb = take(workspace_thumbnail(*run, *entry, styled));
            const auto background = qGray(saved.pixel(0, 0));
            QCOMPARE(hidden_thumb.pixel(0, 0), qRgb(background, background, background));
            mask_layer.visible = true;
            mask_layer.style.ok_color = "#c80064";
            mask_layer.style.opacity = 100;
            QCOMPARE(take(workspace_thumbnail(*run, *entry, styled)).pixel(0, 0), qRgb(200, 0, 100));
            mask_layer.style.opacity = 50;
            const auto tinted = take(workspace_thumbnail(*run, *entry, styled)).pixel(0, 0);
            QVERIFY(std::abs(qRed(tinted) - (200 + background) / 2) <= 1);
            QVERIFY(std::abs(qBlue(tinted) - (100 + background) / 2) <= 1);
            mask_layer.visible = false;
            const auto save = save_solution(document, styled);
            const auto* save_error = std::get_if<Diagnostic>(&save);
            QVERIFY2(!save_error, save_error ? save_error->message.c_str() : "");
            const auto reload = load_solution(directory, registry);
            const auto* load_error = std::get_if<Diagnostic>(&reload);
            QVERIFY2(!load_error, load_error ? load_error->message.c_str() : "");
            const auto reloaded = std::get<SolutionDocument>(reload);
            QVERIFY(find_placement(reloaded.solution(), flow.id, node->id)->display == display);
            take(panel.refresh_display(reloaded.solution()));
            bool saw_outline = false, saw_caption = false, hid_mask = false;
            for (auto* item : panel.findChild<ImageView*>()->scene()->items()) {
                if (const auto* path = dynamic_cast<QGraphicsPathItem*>(item); path && path->zValue() == 2) {
                    saw_outline = path->isVisible() && path->pen().color() == QColor("#31ab62")
                        && path->pen().width() == 4 && qFuzzyCompare(path->opacity(), 0.53);
                }
                if (const auto* caption = dynamic_cast<QGraphicsSimpleTextItem*>(item)) {
                    saw_caption = caption->isVisible() && caption->text() == QStringLiteral("Part A")
                        && caption->font().pixelSize() == 18 && caption->pos() == QPointF(2.5, 1.5);
                }
                if (item->zValue() == 1 && dynamic_cast<QGraphicsPixmapItem*>(item)) { hid_mask = !item->isVisible(); }
            }
            QVERIFY(saw_outline && saw_caption && hid_mask);
            const auto source = std::ranges::find_if(flow.nodes, [](const Node& n) { return is_image_source(&n); });
            QVERIFY(source != flow.nodes.end());
            text_layer.text_x_source = IndexOutputReference{flow.id, node->id, key<OutputId>("detection_box"),
                {FieldSelection{key<FieldId>("center")}, FieldSelection{key<FieldId>("x")}}};
            text_layer.text_y_source = IndexOutputReference{flow.id, source->id, key<OutputId>("image_height"), {}};
            styled.revision = reloaded.solution().revision;
            take(save_solution(reloaded, styled));
            const auto with_sources = take(load_solution(directory, registry));
            QVERIFY(find_placement(with_sources.solution(), flow.id, node->id)->display == display);
            const auto copy = take(clone_solution(with_sources.solution(), ExternalReferencePolicy::Reject));
            const auto copied_flow = copy.identities.workflows.at(flow.id);
            const auto copied_node = copy.identities.nodes.at(node->id);
            const auto& copied = find_placement(copy.solution, copied_flow, copied_node)->display.texts.at(0);
            QVERIFY(copied.text_x_source->workflow == copied_flow && copied.text_x_source->node == copied_node);
            QVERIFY(copied.text_y_source->node == copy.identities.nodes.at(source->id));
            QVERIFY(copied.text_x_source->selector == text_layer.text_x_source->selector);
            const auto caption = [&]() -> QGraphicsSimpleTextItem* {
                for (auto* item : panel.findChild<ImageView*>()->scene()->items()) {
                    if (auto* text = dynamic_cast<QGraphicsSimpleTextItem*>(item)) { return text; }
                }
                return nullptr;
            };
            take(panel.refresh_display(with_sources.solution()));
            const auto box = std::get<DataValue>(result.output(key<OutputId>("detection_box"))->content);
            const auto cx = box.field(key<FieldId>("center"))->as_point2d()->x;
            QVERIFY(caption() && caption()->isVisible());
            QCOMPARE(caption()->pos(), QPointF(cx - 0.5, saved.height() - 0.5));

            QTemporaryDir alternate_root;
            QVERIFY(alternate_root.isValid());
            const auto other = fs::path(alternate_root.path().toStdU16String()) / "circle";
            // Save As also transfers the image now owned by the package.
            take(transfer_solution(other, with_sources.solution(), SolutionTransfer::SaveAs, &with_sources));
            const auto alternate = take(load_solution(other, registry));
            auto circular = alternate.solution();
            auto& next_node = *std::ranges::find(circular.workflows.front().nodes, node->id, &Node::id);
            auto circle = *source_value(next_node, "roi")->as_region2d();
            circle.source = RegionPrimitive{circle.coordinate_frame, circle.unit, CircleRegion{4, 4, 3}};
            set_source_value(next_node, "roi", take(ConfigValue::region2d(circle)));
            take(save_solution(alternate, circular));
            const auto circular_doc = take(load_solution(other, registry));
            const auto changed = take(open_solution_execution(circular_doc, registry));
            const auto next = take(RunRequest::create(changed.snapshot, WorkflowTarget{flow.id}, {}, request.trigger()));
            const auto later = std::get<RunHandle>(changed.engine->submit(next));
            const auto later_progress = take(later.wait(RunWaitTarget::Quiescence, std::chrono::steady_clock::now() + 10s)).progress;
            QCOMPARE(later_progress.status, ExecutionStatus::Succeeded);
            const auto later_result = run_result(later, later_progress, node->id);
            take(show_run_image(panel, later, later_result.data().identity.invocation, binary, &styled, true));
            QVERIFY(caption() && !caption()->isVisible());
            take(show_run_image(panel, *run, result.data().identity.invocation, binary, &styled, true));
            QVERIFY(caption()->isVisible());
            QCOMPARE(caption()->pos(), QPointF(cx - 0.5, saved.height() - 0.5));
            toggle->click();
            const auto items = panel.findChild<ImageView*>()->scene()->items();
            QVERIFY(std::ranges::none_of(items, [](const QGraphicsItem* item) {
                const auto* path = dynamic_cast<const QGraphicsPathItem*>(item);
                return path && path->isVisible() && !path->path().isEmpty();
            }));
            QVERIFY(*panel.frame() == pixels);
        }
    }
    const auto& membership = std::get<DataValue>(result.output(key<OutputId>("roi_mask"))->content);
    QCOMPARE(members(*membership.as_raster_mask()).size(), saved.width() * saved.height());

    const auto styled_document = take(load_solution(directory, registry));
    auto preview_draft = styled_document.solution();
    auto& preview_node = *std::ranges::find(preview_draft.workflows.front().nodes, node->id, &Node::id);
    auto region = *source_value(preview_node, "roi")->as_region2d();
    auto shield = region;
    shield.exclusions.push_back(RegionPrimitive{region.coordinate_frame, MeasurementUnit::Pixel, AxisAlignedRect{2,2,3,2}});
    const auto shield_source = key<InputId>("shield_source");
    preview_node.bindings.push_back({shield_source, {take(ConfigValue::string(take(encode_shield_regions(shield))))}});
    const auto preview = [&] {
        return app::preview_roi(membership.as_raster_mask()->pixels, preview_draft, flow.id, registry, preview_node.id,
            key<ParameterId>("roi"), region, directory);
    };
    QCOMPARE(take(preview()).member_count, static_cast<std::size_t>(saved.width() * saved.height() - 6));
    preview_node.bindings.back().sources = {OutputReference{flow.id, flow.nodes.front().id, key<OutputId>("file_name"), {}}};
    const auto error = std::get<Diagnostic>(preview());
    QCOMPARE(error.code, ErrorCode::InputUnavailable);
    QVERIFY(error.location.input == shield_source);
    preview_node.bindings.pop_back();
    const auto* threshold_tool = registry.find_descriptor(key<ToolTypeId>("visionpro.image.threshold"));
    QVERIFY(threshold_tool);
    const auto mode = std::ranges::find(threshold_tool->parameters, key<ParameterId>("roi_mode"), &ParameterDescriptor::id);
    QVERIFY(mode != threshold_tool->parameters.end());
    set_source_value(preview_node, "roi_mode", take(ConfigValue::enumeration(mode->type, key<EnumMemberId>("Image"))));
    const auto dynamic_roi = std::get<Diagnostic>(preview());
    QCOMPARE(dynamic_roi.code, ErrorCode::InputUnavailable);
    QVERIFY(dynamic_roi.location.input == key<InputId>("mask_source"));
    const auto source_binding = std::ranges::find(preview_node.bindings, BindingTarget{key<InputId>("image")}, &Binding::target);
    QVERIFY(source_binding != preview_node.bindings.end());
    preview_node.bindings.push_back({key<InputId>("mask_source"), source_binding->sources});
    set_source_value(preview_node, "output_mask", ConfigValue::boolean(false));
    take(save_solution(styled_document, preview_draft));
    const auto masked_doc = take(load_solution(directory, registry));
    const auto masked_execution = take(open_solution_execution(masked_doc, registry));
    const auto masked_request = take(RunRequest::create(masked_execution.snapshot, WorkflowTarget{flow.id}, {},
        {TriggerKind::Manual, key<SchemaId>("test.ui.roi.image")}));
    const auto masked_submission = masked_execution.engine->submit(masked_request);
    const auto* masked_run = std::get_if<RunHandle>(&masked_submission);
    QVERIFY(masked_run);
    const auto completed = take(masked_run->wait(RunWaitTarget::Quiescence, std::chrono::steady_clock::now() + 10s));
    QCOMPARE(completed.progress.status, ExecutionStatus::Succeeded);
    take(masked_doc.flush_image_archive());
    const auto masked_result = run_result(*masked_run, completed.progress, node->id);
    QVERIFY(!masked_result.output(key<OutputId>("effective_roi")));
    QVERIFY(!masked_result.output(mask));
    take(show_run_image(panel, *masked_run, masked_result.data().identity.invocation, binary, &masked_doc.solution(), true));
    QVERIFY(toggle->isVisible() && panel.frame());
    const auto masked_sources = workspace_image_sources(*masked_run, masked_result);
    QVERIFY(std::ranges::none_of(masked_sources, [&](const auto& entry) { return entry.output == mask; }));
} catch (const std::exception& ex) { QFAIL(ex.what()); }

void NodeUiTests::shares_rgb_and_gray_origin_across_blob_preview()
{
    QTemporaryDir temporary;
    QVERIFY(temporary.isValid());
    const fs::path directory{temporary.path().toStdU16String()};
    const auto sample = fs::path(VISIONPRO_SAMPLES_DIRECTORY) / "blob-analysis";
    for (const auto file : {"solution.json", "parts.png"}) { QVERIFY(fs::copy_file(sample / file, directory / file)); }
    const auto registry = take(app::make_production_tool_registry());
    const auto original = take(load_solution(directory, registry));
    auto draft = original.solution();
    auto& flow = draft.workflows.at(1);
    auto& source = flow.nodes.at(0);
    auto& threshold = flow.nodes.at(1);
    auto& blob = flow.nodes.at(2);
    QVERIFY(is_image_source(&source) && is_image_threshold(&threshold) && is_blob_analysis(&blob));
    const auto* tool = registry.find_descriptor(key<ToolTypeId>("visionpro.image.source"));
    QVERIFY(tool);
    const auto decode = std::ranges::find(tool->parameters, key<ParameterId>("decode_mode"), &ParameterDescriptor::id);
    QVERIFY(decode != tool->parameters.end());
    set_source_value(source, "decode_mode", take(ConfigValue::enumeration(decode->type, key<EnumMemberId>("RGB24"))));
    set_source_value(source, "output_mono8", ConfigValue::boolean(true));
    const auto input = std::ranges::find(threshold.bindings, BindingTarget{key<InputId>("image")}, &Binding::target);
    QVERIFY(input != threshold.bindings.end());
    input->sources = {OutputReference{flow.id, source.id, key<OutputId>("gray_image"), {}}};
    auto roi = *source_value(threshold, "roi")->as_region2d();
    roi.source = RegionPrimitive{roi.coordinate_frame, roi.unit, AxisAlignedRect{1, 1, 34, 24}};
    set_source_value(threshold, "roi", take(ConfigValue::region2d(roi)));
    const InheritedRegion reference{flow.id, threshold.id, key<OutputId>("effective_roi"), roi.coordinate_frame, roi.unit};
    const RegionDefinition inherited{take(IdFactory::generate<RegionId>()), roi.coordinate_frame, roi.unit, reference};
    set_source_value(blob, "roi", ConfigValue::some(take(ConfigValue::region2d(inherited))));
    take(save_solution(original, draft));

    const auto document = take(load_solution(directory, registry));
    const auto execution = take(open_solution_execution(document, registry));
    const auto request = take(RunRequest::create(execution.snapshot, WorkflowTarget{flow.id}, {},
        {TriggerKind::Manual, key<SchemaId>("test.ui.rgb_gray")}));
    const auto submission = execution.engine->submit(request);
    const auto* run = std::get_if<RunHandle>(&submission);
    QVERIFY2(run, run ? "" : std::get<RunRejected>(submission).diagnostic.message.c_str());
    const auto done = take(run->wait(RunWaitTarget::Quiescence, std::chrono::steady_clock::now() + 10s));
    QCOMPARE(done.progress.status, ExecutionStatus::Succeeded);
    const auto result = run_result(*run, done.progress, blob.id);
    const auto& call = result.data().identity.invocation;
    QCOMPARE(*std::get<DataValue>(result.output(key<OutputId>("count"))->content).as_int64(), 3);
    const auto sources = workspace_image_sources(*run, result, true);
    const auto channel = [&](std::string_view name) {
        return std::ranges::find(sources, std::optional{key<OutputId>(name)}, &WorkspaceImageSource::output);
    };
    const auto rgb = channel("image"), gray = channel("gray_image"), binary = channel("binary");
    QVERIFY(rgb != sources.end() && gray != sources.end() && binary != sources.end());
    QCOMPARE(take(workspace_layer(*run, *rgb, *gray)).pixelColor(3, 4), QColor(20, 20, 20));
    QCOMPARE(take(workspace_layer(*run, *rgb, *binary)).pixelColor(3, 4), QColor(Qt::white));
    QCOMPARE(take(workspace_layer(*run, *gray, *binary)).pixelColor(14, 4), QColor(Qt::white));
    ImagePanel panel;
    take(show_run_image(panel, *run, rgb->result.invocation, rgb->output, &document.solution(), false, call));
    QVERIFY(panel.frame() && panel.frame()->format().order == ChannelOrder::RGB);
    QVERIFY(panel.findChild<ImageView*>()->blob_graphics().identity() == result.data().identity);

    const auto recorded = inherited_preview_output(*run, call, reference);
    QVERIFY(recorded && recorded->as_region2d());
    const auto image = invocation_input_image(*run, call);
    QVERIFY(image);
    const auto preview = [&](std::optional<DataValue> value) {
        return take(app::preview_roi(*image, draft, flow.id, registry, blob.id, key<ParameterId>("roi"),
            inherited, directory, {}, std::move(value)));
    };
    const auto configured = preview({});
    QCOMPARE(configured.member_count, 34U * 24U);
    QCOMPARE(members(preview(recorded).mask), members(configured.mask));
    set_source_value(source, "output_mono8", ConfigValue::boolean(false));
    const auto disabled = app::preview_roi(*image, draft, flow.id, registry, blob.id, key<ParameterId>("roi"),
        inherited, directory);
    QVERIFY(std::holds_alternative<Diagnostic>(disabled));
    QCOMPARE(std::get<Diagnostic>(disabled).code, ErrorCode::InputUnavailable);
    take(document.flush_image_archive());
    const QDir results(temporary.filePath("results"));
    const auto files = results.entryList({"*.png"}, QDir::Files);
    QCOMPARE(files.size(), 1);
    const QImage annotated(results.filePath(files.front()));
    QCOMPARE(annotated.size(), QSize(40, 30));
    QVERIFY(!annotated.allGray());
}

namespace {
void verify_optional_input_history(ToolDescriptor pair, const std::shared_ptr<ToolInstanceFactory>& factory)
{
    // Exact Optional<Image> public inputs preserve Some/None in the recorded call.
    auto solution = take(make_empty_solution("Optional image history"));
    auto& flow = solution.workflows.front();
    pair.image_formats = {tools::vision::descriptor_fields::mono8};
    flow.interface.inputs = pair.inputs;
    const auto original = pair.inputs.front().id;
    const auto changed = pair.inputs.back().id;
    std::vector<ToolRegistration> registrations;
    const auto add = [&](ToolDescriptor tool) {
        const auto id = take(IdFactory::generate<NodeId>());
        tool.schema.id = key<SchemaId>(tool.id.text());
        registrations.push_back({tool, {tool.schema.id, 1, 1}, factory});
        Node node{id, tool.display_name, ToolConfiguration{tool.id, 1}};
        for (const auto& port : tool.inputs) {
            node.bindings.push_back({port.id, {ScopedInputReference{flow.id, {}, port.id, {}}}});
        }
        if (flow.nodes.empty()) { flow.entries = {id}; }
        else { flow.control_links.push_back({take(IdFactory::generate<ControlLinkId>()), flow.nodes.back().id, {}, id}); }
        flow.nodes.push_back(std::move(node));
        return id;
    };
    const auto mixed = add(pair);
    pair.id = key<ToolTypeId>("test.explicit_reference");
    pair.display_name = "Explicit";
    pair.image_geometry = ImageGeometry{original};
    const auto referenced = add(pair);
    pair.id = key<ToolTypeId>("test.optional_only");
    pair.display_name = "Optional";
    pair.image_geometry.reset();
    pair.inputs.erase(pair.inputs.begin());
    const auto single = add(pair);
    pair.id = key<ToolTypeId>("test.wrapped_input");
    pair.display_name = "Wrapped input";
    const auto wrapped = add(pair);
    auto& binding = flow.nodes.back().bindings.front();
    binding.sources = {ScopedInputReference{flow.id, {}, original, {}}};
    binding.conversion = ConversionKind::WrapOptional;
    pair.id = key<ToolTypeId>("test.optional_echo");
    pair.display_name = "Optional echo";
    pair.outputs.push_back(tools::vision::descriptor_fields::output("echo", pair.inputs.front().type,
        tools::vision::descriptor_fields::pixels));
    const auto echo = add(pair);
    const auto output = key<OutputId>("echo");
    const auto registry = take(ToolRegistry::create(registrations));
    const auto session = take(WorkflowSession::create(registry));
    const auto snapshot = take(session->activate(solution));
    const auto image = [&](std::byte value) {
        const std::array bytes{value};
        return take(ImageHandle::copy({1, 1, 1, tools::vision::descriptor_fields::mono8}, bytes, solution.coordinates.front().id));
    };
    const auto base = image(std::byte{21});
    const auto extra = image(std::byte{179});
    const auto execute = [&](DataValue optional) {
        const auto request = take(RunRequest::create(snapshot, WorkflowTarget{flow.id},
            {{original, take(DataValue::image({base}))}, {changed, std::move(optional)}},
            {TriggerKind::Manual, key<SchemaId>("test.preview.optional")}));
        const auto run = std::get<RunHandle>(session->submit(request));
        const auto done = take(run.wait(RunWaitTarget::Quiescence, std::chrono::steady_clock::now() + 5s));
        if (done.progress.status != ExecutionStatus::Succeeded) {
            throw std::runtime_error(done.progress.diagnostics.empty() ? "Optional image fixture failed"
                                                                     : done.progress.diagnostics.front().message);
        }
        return run;
    };
    const auto present = execute(DataValue::some(take(DataValue::image({extra}))));
    const auto absent = execute(DataValue::none(DataType::image()));
    ControlGraphModel model{solution, flow.id, registry};
    ModulePreview preview{nullptr, model};
    auto* panel = preview.findChild<ImagePanel*>("modulePreviewImage");
    QVERIFY(panel);
    for (const auto& run : {present, absent, present}) {
        const bool some = run.identity() == present.identity();
        const auto result = run_result(run, take(run.inspect()), echo);
        preview.present(run, result, false, false, 0);
        QVERIFY(panel->frame() == (some ? std::optional{extra} : std::nullopt));
        const auto options = workspace_image_sources(run, result);
        QCOMPARE(options.size(), some ? 1U : 0U);
        if (some) {
            QVERIFY(options.front().output == output);
            QVERIFY(!take(workspace_thumbnail(run, options.front(), solution)).isNull());
        } else {
            const auto missing = show_run_image(*panel, run, result.data().identity.invocation, output, &solution, true);
            QVERIFY(std::get<Diagnostic>(missing).code == ErrorCode::InputUnavailable);
        }
    }
    // Inspect both runs after the second has finished. Neither a prior frame nor a
    // later absence may leak into the selected result.
    for (const auto& run : {absent, present}) {
        const bool some = run.identity() == present.identity();
        const auto progress = take(run.inspect());
        const auto result = run_result(run, progress, mixed);
        const auto& call = result.data().identity.invocation;
        const auto& count = std::get<DataValue>(result.output(key<OutputId>("count"))->content);
        QCOMPARE(*count.as_int64(), some ? 2 : 1);
        QCOMPARE(invocation_image_inputs(run, call).size(), some ? 2U : 1U);
        QVERIFY(!invocation_input_image(run, call));
        for (const auto& options : {module_image_sources(run, result), workspace_image_sources(run, result, true)}) {
            QCOMPARE(options.size(), some ? 2U : 1U);
            QCOMPARE(preferred_image_source(run, options), -1);
            QVERIFY(options.front().input == original);
            if (!some) { continue; }
            QVERIFY(options.back().input == changed && options.back().label != options.front().label);
            ImagePanel view;
            take(show_image_source(view, run, options.back(), call));
            QVERIFY(view.frame() == extra);
            QVERIFY(!take(workspace_thumbnail(run, options.back(), solution)).isNull());
            QVERIFY(std::holds_alternative<Diagnostic>(aligned_workspace_pixels(run, options.front(), options.back())));
        }
        const auto explicit_result = run_result(run, progress, referenced);
        const auto only = run_result(run, progress, single);
        const auto from_plain = module_image_sources(run, run_result(run, progress, wrapped));
        QVERIFY(from_plain.size() == 1 && preferred_image_source(run, from_plain) == 0);
        QVERIFY(invocation_input_image(run, from_plain.front().result.invocation) == base);
        QVERIFY(std::holds_alternative<Diagnostic>(aligned_workspace_pixels(run, from_plain.front(), from_plain.front())));
        for (const auto& options : {module_image_sources(run, explicit_result), workspace_image_sources(run, explicit_result, true)}) {
            QCOMPARE(options.size(), 1U);
            QVERIFY(options.front().input == original);
            QCOMPARE(preferred_image_source(run, options), 0);
        }
        QVERIFY(invocation_input_image(run, only.data().identity.invocation) == (some ? std::optional{extra} : std::nullopt));
        for (const auto& options : {module_image_sources(run, only), workspace_image_sources(run, only, true)}) {
            QCOMPARE(options.size(), some ? 1U : 0U);
            QCOMPARE(preferred_image_source(run, options), some ? 0 : -1);
        }
    }
}
} // namespace

void NodeUiTests::automatic_visual_configuration_and_history()
{
    namespace fields = tools::vision::descriptor_fields;
    constexpr PixelFormat bgr{PixelDepth::UInt8, ChannelOrder::BGR};
    class TestTool final : public ToolInstance {
    public:
        explicit TestTool(const ToolExecutionConfiguration& config) : ToolInstance(config) {}
        Result<InvocationStart> begin(std::shared_ptr<const InvocationContext> context, InvocationCompletion) override
        {
            const auto& call = context->data();
            ToolCompletion done{call.identity, ToolCompletionStatus::Succeeded, ToolJudgement::NotEvaluated};
            if (call.inputs.empty()) {
                const unsigned char bytes[]{21, 40, 60, 80, 100, 120};
                auto image = take(ImageHandle::copy({2, 1, 6, {PixelDepth::UInt8, ChannelOrder::BGR}},
                    std::as_bytes(std::span{bytes}), key<CoordinateSystemId>("visionpro.image.pixels")));
                done.outputs.push_back({key<OutputId>("color"), take(DataValue::image({image}))});
                done.outputs.push_back({key<OutputId>("ceiling"), DataValue::integer(200)});
            } else if (call.inputs.size() == 1 && call.inputs.front().value.type().kind() == TypeKind::Image) {
                const auto limit = *call.parameters.front().value.as_int64();
                auto frame = *call.inputs.front().value.as_image();
                auto bytes = frame.image.copy_pixels();
                for (auto& byte : bytes) { byte = static_cast<std::byte>(limit - std::to_integer<int>(byte)); }
                frame.image = take(frame.image.copy_with_pixels({2, 1, 6, frame.image.format()}, bytes));
                done.outputs.push_back({key<OutputId>("negative"), take(DataValue::image(frame))});
            } else {
                const auto count = std::ranges::count_if(call.inputs, [](const auto& input) {
                    const auto& value = input.value;
                    const auto* pixels = value.type().kind() == TypeKind::Optional ? value.optional_value() : &value;
                    return pixels && pixels->as_image();
                });
                done.outputs.push_back({key<OutputId>("count"), DataValue::integer(count)});
                if (call.configuration.data().tool.outputs.back().id == key<OutputId>("echo")) {
                    done.outputs.push_back({key<OutputId>("echo"), call.inputs.front().value});
                }
            }
            return InvocationStart{std::move(done)};
        }
    };
    struct Factory final : ToolInstanceFactory {
        Result<std::shared_ptr<ToolInstance>> create(const ToolExecutionConfiguration& config) override
        { return std::shared_ptr<ToolInstance>{std::make_shared<TestTool>(config)}; }
    };
    auto draft = take(make_empty_solution("Preview"));
    auto& flow = draft.workflows.front();
    std::vector<ToolRegistration> registrations;
    const auto add = [&](ToolDescriptor tool, std::vector<Binding> bindings) {
        const auto id = take(IdFactory::generate<NodeId>());
        tool.image_formats = {bgr};
        registrations.push_back({tool, {tool.schema.id, 1, 1}, std::make_shared<Factory>()});
        if (!flow.nodes.empty()) {
            flow.control_links.push_back({take(IdFactory::generate<ControlLinkId>()), flow.nodes.back().id, {}, id});
        }
        flow.nodes.push_back({id, tool.display_name, ToolConfiguration{tool.id, 1}, std::move(bindings)});
        return id;
    };
    auto generator = fields::descriptor("test.color", "Color");
    generator.outputs = {fields::output("color", DataType::image(), fields::pixels),
        fields::output("ceiling", DataType::integer())};
    generator.outputs.back().display_name = "反相上限";
    const auto source = add(generator, {});
    flow.entries = {source};
    const auto image_port = [](std::string_view name) {
        return fields::input(name, DataType::image(), {BindingSourceKind::RunOutput}, fields::pixels);
    };
    const auto wire = [&](const char* port, NodeId provider, const char* output) {
        return Binding{key<InputId>(port), {OutputReference{flow.id, provider, key<OutputId>(output), {}}}};
    };
    auto filter = fields::descriptor("test.negative", "Negative");
    filter.inputs = {image_port("pixels")};
    filter.outputs = {fields::output("negative", DataType::image(), fields::pixels)};
    filter.outputs.front().display_name = "反相图像";
    auto limit = fields::subscribable_parameter("limit", DataType::integer());
    limit.required = false;
    limit.default_value = ConfigValue::integer(255);
    limit.constraints.integer_range = IntegerRange{120, 255};
    limit.role = ParameterRole::Algorithm;
    filter.parameters.push_back(limit);
    const auto negative = add(filter, {wire("pixels", source, "color")}); // Unique input, no geometry claim.
    auto pair = fields::descriptor("test.pair", "Pair");
    pair.inputs = {image_port("original"), image_port("changed")};
    for (auto& port : pair.inputs) {
        port.display_name = "Pixels"; // Equal captions must not merge the two input IDs.
        port.binding.allowed_sources.push_back(BindingSourceKind::PublicInput);
    }
    pair.outputs = {fields::output("count", DataType::integer())};
    pair.parameters = {limit};
    const std::vector inputs{wire("original", source, "color"), wire("changed", negative, "negative")};
    const auto ambiguous = add(pair, inputs);
    pair.id = key<ToolTypeId>("test.reference");
    pair.display_name = "Reference";
    pair.image_geometry = ImageGeometry{key<InputId>("changed")};
    const auto declared = add(pair, inputs);
    pair.id = key<ToolTypeId>("test.reversed");
    pair.display_name = "Reversed";
    const auto reversed = add(pair, {inputs.back(), inputs.front()});
    pair.id = key<ToolTypeId>("test.mixed");
    pair.schema.id = key<SchemaId>(pair.id.text());
    pair.display_name = "Mixed";
    pair.image_geometry.reset();
    pair.inputs.back().type = DataType::optional(DataType::image());
    try {
        verify_optional_input_history(pair, std::make_shared<Factory>());
    } catch (const std::exception& issue) { QFAIL(issue.what()); }
    auto wrapped = inputs.back();
    wrapped.conversion = ConversionKind::WrapOptional;
    const auto mixed = add(pair, {wrapped, inputs.front()});
    const auto exposed = [&](NodeId node, double x, std::string name) {
        NodePlacement placement{node, x, 0};
        placement.debug.parameters.push_back({limit.id, "Preview", std::move(name)});
        return placement;
    };
    draft.layouts.push_back({flow.id, {exposed(ambiguous, 500, "Pair"), exposed(declared, 750, "Reference"),
        exposed(reversed, 1000, "Reversed")}});
    const auto registry = take(ToolRegistry::create(registrations));
    take(validate_solution(draft, registry.descriptors()));
    {
        // Two ports can read the same public image without any addressable predecessor output.
        auto direct = take(make_empty_solution("Public input"));
        auto& graph = direct.workflows.front();
        const auto shared = key<InputId>("capture");
        graph.interface.inputs = {fields::input("capture", DataType::image(), {BindingSourceKind::PublicInput}, fields::pixels)};
        auto node = *find_node(flow, ambiguous);
        for (auto& binding : node.bindings) { binding.sources = {ScopedInputReference{graph.id, {}, shared, {}}}; }
        graph.nodes = {node};
        graph.entries = {node.id};
        const auto session = take(WorkflowSession::create(registry));
        const auto snapshot = take(session->activate(direct));
        const std::array<std::byte, 3> bytes{std::byte{17}, std::byte{42}, std::byte{95}};
        const auto pixels = take(ImageHandle::copy({1, 1, 3, bgr}, bytes, key<CoordinateSystemId>("visionpro.image.pixels")));
        const auto request = take(RunRequest::create(snapshot, WorkflowTarget{graph.id}, {{shared, take(DataValue::image({pixels}))}},
            {TriggerKind::Manual, key<SchemaId>("test.preview.public")}));
        const auto run = std::get<RunHandle>(session->submit(request));
        const auto done = take(run.wait(RunWaitTarget::Quiescence, std::chrono::steady_clock::now() + 5s));
        const auto result = run_result(run, done.progress, node.id);
        const auto choices = workspace_image_sources(run, result, true);
        QCOMPARE(choices.size(), 2U);
        QCOMPARE(preferred_image_source(run, choices), -1);
        QVERIFY(choices[0].input != choices[1].input && choices[0].label != choices[1].label);
        ImagePanel view;
        for (const auto& choice : choices) {
            QVERIFY(!take(workspace_thumbnail(run, choice, direct)).isNull());
            take(show_image_source(view, run, choice, result.data().identity.invocation));
            QVERIFY(view.frame() == pixels);
        }
        QVERIFY(std::holds_alternative<Diagnostic>(aligned_workspace_pixels(run, choices[0], choices[1])));
        auto stale = choices.front();
        stale.result.attempt = take(RuntimeIdFactory::from_value<AttemptId>(stale.result.attempt.value() + 1));
        const auto mismatch = show_image_source(view, run, stale, result.data().identity.invocation);
        QVERIFY(std::holds_alternative<Diagnostic>(mismatch));
        QCOMPARE(std::get<Diagnostic>(mismatch).code, ErrorCode::ResultIdentityMismatch);
    }
    QTemporaryDir package;
    QVERIFY(package.isValid());
    const fs::path directory{package.path().toStdU16String()};
    take(write_new_solution(directory, draft));
    QString failure;
    EditorWindow window(draft, registry);
    window.show();
    window.open_document(directory);
    QTRY_VERIFY_WITH_TIMEOUT(!window.file_busy(), 10000);
    auto& scene = dynamic_cast<ControlScene&>(*window.findChild<QGraphicsView*>("workflowCanvas")->scene());
    auto* controller = window.findChild<RunController*>();
    auto* history = window.findChild<ModuleHistoryPanel*>();
    auto* run = window.findChild<QAction*>("runWorkflow");
    auto* properties = window.findChild<QAction*>("showProperties");
    QVERIFY(controller && history && run && properties && scene.reveal_node(negative));
    connect(controller, &RunController::operation_failed, &window, [&](const Diagnostic& issue) {
        failure = QString::fromStdString(issue.message);
    });
    properties->trigger();
    auto* dialog = window.findChild<QDialog*>("propertiesDialog");
    QVERIFY(dialog && dialog->isVisible() && dialog->property("visualLayout").toBool());
    auto* panel = dialog->findChild<ImagePanel*>("modulePreviewImage");
    QVERIFY(panel && panel->isVisible() && !panel->frame());
    auto* channels = panel->findChild<QComboBox*>("workspaceImageSource");
    auto* tabs = dialog->findChild<QTabBar*>("moduleConfigTabs");
    QVERIFY(channels && tabs && run->isEnabled());
    const auto byte = [&] {
        return panel->frame() ? std::to_integer<int>(panel->frame()->copy_pixels().front()) : -1;
    };
    run->trigger();
    QTRY_VERIFY_WITH_TIMEOUT(controller->can_start(), 10000);
    QVERIFY2(failure.isEmpty(), qPrintable(failure));
    QCOMPARE(controller->runs().size(), 1U);
    const auto first = controller->runs().front();
    QTRY_COMPARE(byte(), 234);
    QCOMPARE(channels->count(), 2);
    QVERIFY(channels->currentText().contains(QStringLiteral("反相图像")));
    auto* format = dialog->findChild<QLabel*>("blobInputFormat");
    QVERIFY(format && format->text().contains("BGR8") && format->text().contains(QStringLiteral("2 × 1")));
    channels->setCurrentIndex(1);
    QCOMPARE(byte(), 21);
    channels->setCurrentIndex(0);
    tabs->setCurrentIndex(1);
    auto* value = dialog->findChild<QSpinBox*>("inlineConstant");
    QVERIFY(value && value->isVisible() && value->value() == 255);
    value->setValue(240);
    QTRY_VERIFY(source_value(*find_node(window.draft().workflows.front(), negative), "limit"));
    QCoreApplication::processEvents();
    QPushButton* subscribe{};
    for (auto* button : dialog->findChildren<QPushButton*>("subscribeBinding")) {
        if (button->isVisible() && button->property("subscriptionTarget") == "limit") { subscribe = button; }
    }
    QVERIFY(subscribe);
    QTimer select;
    select.setSingleShot(true);
    connect(&select, &QTimer::timeout, dialog, [] {
        auto* picker = qobject_cast<QDialog*>(QApplication::activeModalWidget());
        if (!picker) { return; }
        auto* tree = picker->findChild<QTreeWidget*>("bindingResultTree");
        auto* buttons = picker->findChild<QDialogButtonBox*>();
        if (tree && buttons) {
            const auto matches = tree->findItems(QStringLiteral("反相上限"), Qt::MatchExactly | Qt::MatchRecursive);
            if (!matches.empty()) {
                tree->setCurrentItem(matches.front());
                auto* ok = buttons->button(QDialogButtonBox::Ok);
                if (ok && ok->isEnabled()) { ok->click(); return; }
            }
        }
        picker->reject();
    });
    select.start(0);
    subscribe->click();
    const auto& bindings = find_node(window.draft().workflows.front(), negative)->bindings;
    const auto bound = std::ranges::find(bindings, BindingTarget{limit.id}, &Binding::target);
    QVERIFY(bound != bindings.end() && std::holds_alternative<OutputReference>(bound->sources.front()));
    QTRY_VERIFY(run->isEnabled());

    // Both inputs come from other nodes, and the pair itself only publishes a scalar.
    auto* comprehensive = window.findChild<QAction*>("comprehensiveConfig");
    QVERIFY(comprehensive);
    comprehensive->trigger();
    auto* config = window.findChild<QDialog*>("comprehensiveConfigDialog");
    QVERIFY(config && config->isVisible());
    auto* preview = config->findChild<ImagePanel*>("debugImagePanel");
    QVERIFY(preview);
    auto* sources = preview->findChild<QComboBox*>("workspaceImageSource");
    QVERIFY(sources);
    const auto click_parameter = [](QDialog* owner, const QString& name) {
        for (auto* title : owner->findChildren<QLabel*>("debugParameterName")) {
            if (!title->isVisible() || title->text() != name) { continue; }
            QTest::mouseClick(title, Qt::LeftButton);
            return true;
        }
        return false;
    };
    const auto preview_byte = [&] {
        return preview->frame() ? std::to_integer<int>(preview->frame()->copy_pixels().front()) : -1;
    };
    const auto pair_input = [&](const QString& port) {
        for (int i = 0; i < sources->count(); ++i) {
            const auto name = sources->itemText(i);
            if (name.contains("Pair") && name.contains(port)) { return i; }
        }
        return -1;
    };
    QVERIFY(click_parameter(config, "Pair"));
    QCOMPARE(preview->selected_source(), -1);
    QVERIFY(!preview->frame());
    QVERIFY(pair_input("original") >= 0 && pair_input("changed") >= 0);
    sources->setCurrentIndex(pair_input("original"));
    QCOMPARE(preview_byte(), 21);
    sources->setCurrentIndex(pair_input("changed"));
    QCOMPARE(preview_byte(), 234);
    QCOMPARE(sources->toolTip(), sources->currentText());
    // Returning focus to another control on the same node must not discard the chosen input.
    QVERIFY(click_parameter(config, "Pair"));
    QCOMPARE(preview->selected_source(), pair_input("changed"));
    QCOMPARE(preview_byte(), 234);
    run->trigger();
    QTRY_VERIFY_WITH_TIMEOUT(controller->can_start(), 10000);
    QVERIFY2(failure.isEmpty(), qPrintable(failure));
    QCOMPARE(controller->runs().size(), 2U);
    QTRY_COMPARE(byte(), 179);
    QCOMPARE(preview->selected_source(), pair_input("changed"));
    QTRY_COMPARE(preview_byte(), 179);
    const auto second = controller->runs().back();
    history->browse_run(first);
    QTRY_COMPARE(byte(), 234);
    QCOMPARE(preview_byte(), 179);
    history->browse_run(second);
    QTRY_COMPARE(byte(), 179);
    sources->setCurrentIndex(pair_input("original"));
    QCOMPARE(preview_byte(), 21);
    for (const auto& name : {QStringLiteral("Reference"), QStringLiteral("Reversed")}) {
        QVERIFY(click_parameter(config, name));
        QCOMPARE(preview_byte(), 179);
        QVERIFY(sources->currentText().contains(name));
    }
    config->close();
    auto* flow_settings = window.findChild<QAction*>("flowSettings");
    QVERIFY(flow_settings && flow_settings->isEnabled());
    flow_settings->trigger();
    auto* settings = window.findChild<QDialog*>("workflowSettingsDialog");
    QVERIFY(settings && settings->isVisible());
    auto* pages = settings->findChild<QTabWidget*>("flowConfigurationTabs");
    QVERIFY(pages);
    pages->setCurrentIndex(2);
    auto* settings_panel = settings->findChild<ImagePanel*>("debugImagePanel");
    QVERIFY(settings_panel && click_parameter(settings, "Reference"));
    QVERIFY(settings_panel->frame() && settings_panel->frame()->copy_pixels().front() == std::byte{179});
    QVERIFY(click_parameter(settings, "Pair"));
    QCOMPARE(settings_panel->selected_source(), -1);
    QVERIFY(!settings_panel->frame());
    settings->close();
    QVERIFY(scene.reveal_node(ambiguous));
    auto* workspace = window.findChild<ImagePanel*>("imagePanel");
    QVERIFY(workspace);
    auto* workspace_sources = workspace->findChild<QComboBox*>("workspaceImageSource");
    QVERIFY(workspace_sources);
    QTRY_COMPARE(workspace->selected_source(), -1);
    QVERIFY(!workspace->frame());
    const auto changed_row = workspace_sources->findText("changed", Qt::MatchContains);
    QVERIFY(changed_row >= 0);
    workspace_sources->setCurrentIndex(changed_row);
    const auto workspace_byte = [&] {
        return workspace->frame() ? std::to_integer<int>(workspace->frame()->copy_pixels().front()) : -1;
    };
    QTRY_COMPARE(workspace_byte(), 179);
    properties->trigger();
    QTRY_COMPARE(channels->count(), 2);
    QCOMPARE(panel->selected_source(), -1);
    QVERIFY(!panel->frame());
    QVERIFY(panel->findChild<QLabel*>("imageProvenance")->text().contains(QStringLiteral("未指定参考图")));
    channels->setCurrentIndex(0);
    QCOMPARE(byte(), 21);
    channels->setCurrentIndex(1);
    QCOMPARE(byte(), 179);
    history->browse_run(first);
    QTRY_COMPARE(byte(), 234);
    QTRY_COMPARE(workspace_byte(), 234);
    history->browse_run(second);
    QVERIFY(scene.reveal_node(declared));
    QTRY_COMPARE(workspace_byte(), 179);
    QVERIFY(workspace_sources->currentText().contains("Reference"));
    properties->trigger();
    QTRY_COMPARE(channels->count(), 1);
    QCOMPARE(byte(), 179);
    // The second image is wrapped by the binding. Port order, not binding order,
    // identifies both manual choices in the real workspace and module pickers.
    QVERIFY(scene.reveal_node(mixed));
    QTRY_COMPARE(workspace->selected_source(), -1);
    QVERIFY(!workspace->frame());
    const auto optional_row = workspace_sources->findText("changed", Qt::MatchContains);
    QVERIFY(optional_row >= 0 && workspace_sources->itemText(optional_row).contains("Mixed"));
    workspace_sources->setCurrentIndex(optional_row);
    QTRY_COMPARE(workspace_byte(), 179);
    properties->trigger();
    QTRY_COMPARE(channels->count(), 2);
    QCOMPARE(panel->selected_source(), -1);
    QVERIFY(!panel->frame());
    channels->setCurrentIndex(0);
    QCOMPARE(byte(), 21);
    channels->setCurrentIndex(1);
    QCOMPARE(byte(), 179);
}

void NodeUiTests::automatic_geometry_layers()
{
    namespace fields = tools::vision::descriptor_fields;
    class Geometry final : public ToolInstance {
    public:
        explicit Geometry(const ToolExecutionConfiguration& config) : ToolInstance(config) {}
        Result<InvocationStart> begin(std::shared_ptr<const InvocationContext> context, InvocationCompletion) override
        {
            const auto& call = context->data();
            ToolCompletion done{call.identity, ToolCompletionStatus::Succeeded, ToolJudgement::NotEvaluated};
            const auto frame = key<CoordinateSystemId>("visionpro.image.pixels");
            const Point2D center{frame, MeasurementUnit::Pixel, 20, 15};
            if (call.inputs.empty()) {
                std::array<std::byte, 96 * 32> bytes{};
                bytes[48 + 20 + 15 * 96] = std::byte{255};
                const auto whole = take(ImageHandle::copy({96, 32, 96, fields::mono8}, bytes, key<CoordinateSystemId>("test.root")));
                const auto pixels = take(whole.crop({0, 0, 48, 32}, frame));
                const auto shifted = take(whole.crop({48, 0, 48, 32}, frame));
                const auto camera = take(IdFactory::generate<ResourceId>());
                // The same buffer and coordinates with two different acquisition identities.
                done.outputs = {
                    {key<OutputId>("raw"), take(DataValue::image({pixels, FrameId{camera, 1}}))},
                    {key<OutputId>("other"), take(DataValue::image({pixels, FrameId{camera, 2}}))},
                    {key<OutputId>("ring"), take(DataValue::circle2d({center, 9}))},
                    {key<OutputId>("shifted"), take(DataValue::raster_mask({shifted, {frame, 48, 32}, {MaskValueMode::NonZero}}))}};
            } else if (call.inputs.front().id.text() == "surface") {
                done.outputs = {{key<OutputId>("count"), DataValue::integer(1)}};
            } else {
                std::array<std::byte, 48 * 32> bytes{};
                bytes[20 + 15 * 48] = std::byte{255};
                const auto map = take(call.inputs.front().value.as_image()->image.copy_with_pixels({48, 32, 48, fields::mono8}, bytes));
                const RegionDefinition region{take(IdFactory::generate<RegionId>()), frame, center.unit,
                    RegionPrimitive{frame, center.unit, AxisAlignedRect{1, 2, 42, 24}}};
                done.outputs = {
                    {key<OutputId>("center"), take(DataValue::point2d(center))},
                    {key<OutputId>("edge"), take(DataValue::line2d({center, {frame, center.unit, 36, 12}}))},
                    {key<OutputId>("fit"), take(DataValue::circle2d({center, 6}))},
                    {key<OutputId>("window"), take(DataValue::region2d(region))},
                    {key<OutputId>("map"), take(DataValue::raster_mask({map, {frame, 48, 32}, {MaskValueMode::NonZero}}))}};
            }
            return InvocationStart{std::move(done)};
        }
    };
    struct Factory final : ToolInstanceFactory {
        Result<std::shared_ptr<ToolInstance>> create(const ToolExecutionConfiguration& config) override
        { return std::shared_ptr<ToolInstance>{std::make_shared<Geometry>(config)}; }
    };
    auto camera = fields::descriptor("test.ring_source", "Ring source");
    camera.image_formats = {fields::mono8};
    camera.outputs = {fields::output("other", DataType::image(), fields::pixels),
        fields::output("raw", DataType::image(), fields::pixels), fields::output("ring", DataType::circle2d(), fields::pixels),
        fields::output("shifted", DataType::raster_mask(), fields::pixels)};
    camera.image_geometry = ImageGeometry{key<OutputId>("raw")};
    auto detector = fields::descriptor("test.geometry", "Geometry");
    detector.image_formats = {fields::mono8};
    detector.inputs = {fields::input("canvas", DataType::image(), {BindingSourceKind::RunOutput}, fields::pixels)};
    detector.image_geometry = ImageGeometry{key<InputId>("canvas"), {key<OutputId>("map")}};
    detector.outputs = {fields::output("center", DataType::point2d(), fields::pixels),
        fields::output("edge", DataType::line2d(), fields::pixels), fields::output("fit", DataType::circle2d(), fields::pixels),
        fields::output("window", DataType::region2d(), fields::pixels), fields::output("map", DataType::raster_mask(), fields::pixels)};
    auto reader = fields::descriptor("test.reader", "Reader");
    reader.image_formats = {fields::mono8};
    reader.inputs = {fields::input("surface", DataType::image(), {BindingSourceKind::RunOutput}, fields::pixels)};
    reader.image_geometry = ImageGeometry{key<InputId>("surface")};
    reader.outputs = {fields::output("count", DataType::integer())};
    const std::array registrations{
        ToolRegistration{camera, {camera.schema.id, 1, 1}, std::make_shared<Factory>()},
        ToolRegistration{detector, {detector.schema.id, 1, 1}, std::make_shared<Factory>()},
        ToolRegistration{reader, {reader.schema.id, 1, 1}, std::make_shared<Factory>()}};
    const auto registry = take(ToolRegistry::create(registrations));
    auto draft = take(make_empty_solution("Geometry layers"));
    auto root = draft.coordinates.front();
    root.id = key<CoordinateSystemId>("test.root");
    draft.coordinates.push_back(root);
    auto& flow = draft.workflows.front();
    const auto source = take(IdFactory::generate<NodeId>()), target = take(IdFactory::generate<NodeId>());
    const auto downstream = take(IdFactory::generate<NodeId>());
    flow.nodes = {{source, camera.display_name, ToolConfiguration{camera.id, 1}},
        {target, detector.display_name, ToolConfiguration{detector.id, 1},
            {{key<InputId>("canvas"), {OutputReference{flow.id, source, key<OutputId>("raw"), {}}}}}},
        {downstream, reader.display_name, ToolConfiguration{reader.id, 1},
            {{key<InputId>("surface"), {OutputReference{flow.id, source, key<OutputId>("raw"), {}}}}}}};
    flow.entries = {source};
    flow.control_links = {{take(IdFactory::generate<ControlLinkId>()), source, {}, target},
        {take(IdFactory::generate<ControlLinkId>()), target, {}, downstream}};
    NodePlacement viewer{downstream, 520, 0};
    viewer.display.upstream = {{{flow.id, target, key<OutputId>("fit"), {}}, key<SchemaId>("circles")}};
    draft.layouts = {{flow.id, {{source, 0, 0}, {target, 260, 0}, viewer}}};
    take(validate_solution(draft, registry.descriptors()));
    QTemporaryDir package;
    QVERIFY(package.isValid());
    const fs::path directory{package.path().toStdU16String()};
    take(write_new_solution(directory, draft));
    EditorWindow window(draft, registry);
    window.show();
    window.open_document(directory);
    QTRY_VERIFY_WITH_TIMEOUT(!window.file_busy(), 10000);
    auto& scene = dynamic_cast<ControlScene&>(*window.findChild<QGraphicsView*>("workflowCanvas")->scene());
    auto* controller = window.findChild<RunController*>();
    QVERIFY(controller && scene.reveal_node(target));
    window.findChild<QAction*>("showProperties")->trigger();
    auto* dialog = window.findChild<QDialog*>("propertiesDialog");
    QVERIFY(dialog && dialog->isVisible());
    auto* preview = dialog->findChild<ImagePanel*>("modulePreviewImage");
    auto* tabs = dialog->findChild<QTabBar*>("moduleConfigTabs");
    QVERIFY(preview && tabs);
    QCOMPARE(tabs->tabText(1), QStringLiteral("结果显示"));
    tabs->setCurrentIndex(1);
    for (const auto* name : {"resultPoints", "resultLines", "resultCircles", "resultRegions", "resultMasks"}) {
        auto* check = dialog->findChild<QCheckBox*>(name);
        QVERIFY(check && check->isVisible() && check->isChecked());
    }
    window.findChild<QAction*>("runWorkflow")->trigger();
    QTRY_VERIFY_WITH_TIMEOUT(controller->can_start(), 10000);
    QCOMPARE(controller->runs().size(), 1U);
    const auto run = controller->runs().front();
    const auto progress = take(run.inspect());
    QCOMPARE(progress.status, ExecutionStatus::Succeeded);
    const auto camera_result = run_result(run, progress, source);
    const auto& ring = std::get<DataValue>(camera_result.output(key<OutputId>("ring"))->content);
    const auto& raw = std::get<DataValue>(camera_result.output(key<OutputId>("raw"))->content);
    const auto& other = std::get<DataValue>(camera_result.output(key<OutputId>("other"))->content);
    QVERIFY(ring.image_provenance() && ring.image_provenance()->matches(*raw.as_image()));
    QVERIFY(!ring.image_provenance()->matches(*other.as_image()));
    const auto sources = workspace_image_sources(run, camera_result);
    QVERIFY(sources.size() == 3 && sources.front().output == key<OutputId>("raw"));
    const auto detection = run_result(run, progress, target);
    const auto& call = camera_result.data().identity.invocation;
    const auto paths = [](ImagePanel* panel) {
        QList<QRectF> found;
        for (auto* item : panel->findChild<ImageView*>()->scene()->items()) {
            auto* path = dynamic_cast<QGraphicsPathItem*>(item);
            if (path && path->isVisible() && !path->path().isEmpty()) { found.append(path->path().boundingRect()); }
        }
        return found;
    };
    const QRectF local{14, 9, 12, 12}, upstream{11, 6, 18, 18};
    QTRY_COMPARE(paths(preview).size(), 4);
    QVERIFY(paths(preview).contains(local));
    auto* history = window.findChild<QTreeWidget*>("moduleHistoryTable");
    QTRY_VERIFY(history && history->topLevelItemCount() > 0);
    QVERIFY(history->topLevelItem(0)->toolTip(2).contains(QStringLiteral("fit = Circle 圆心 (20, 15) · 半径 6")));
    QVERIFY(preview->frame() == invocation_input_image(run, detection.data().identity.invocation));
    const auto mask_visible = [](ImagePanel* panel) {
        for (auto* item : panel->findChild<ImageView*>()->scene()->items()) {
            auto* layer = dynamic_cast<QGraphicsPixmapItem*>(item);
            if (!layer || !layer->isVisible() || layer->opacity() <= 0 || layer->pixmap().isNull()) { continue; }
            const auto pixels = layer->pixmap().toImage();
            if (pixels.pixelColor(20, 15).alpha() && !pixels.pixelColor(19, 15).alpha()) { return true; }
        }
        return false;
    };
    QVERIFY(mask_visible(preview));
    dialog->findChild<QCheckBox*>("resultCircles")->click();
    QTRY_COMPARE(paths(preview).size(), 3);
    QVERIFY(!paths(preview).contains(local));
    scene.undoStack().undo();
    QTRY_VERIFY(paths(preview).contains(local));
    scene.undoStack().redo();
    QTRY_VERIFY(!paths(preview).contains(local));
    // The preview redraws immediately, the inspector rebuilds its controls on the next event.
    QCoreApplication::processEvents();
    const auto name = QStringLiteral("layer.%1.ring.circles").arg(QString::fromStdString(source.to_string()));
    auto* previous = dialog->findChild<QCheckBox*>(name);
    QVERIFY(previous && previous->isVisible() && !previous->isChecked());
    previous->click();
    QCOMPARE(find_placement(window.draft(), flow.id, target)->display.upstream.size(), 1U);
    QTRY_VERIFY(paths(preview).contains(upstream));
    QVERIFY(!paths(preview).contains(local));
    QTRY_VERIFY(dialog->findChild<QPushButton*>(name + ".style"));
    dialog->findChild<QCheckBox*>("resultMasks")->click();
    QTRY_VERIFY(!mask_visible(preview));
    const auto current = run_result(run, take(run.inspect()), target);
    QCOMPARE(std::get<DataValue>(current.output(key<OutputId>("fit"))->content).as_circle2d()->radius, 6.);
    QCOMPARE(take(run.inspect()).call_order, progress.call_order);
    QCOMPARE(controller->runs().size(), 1U);
    QTemporaryDir saved;
    QVERIFY(saved.isValid());
    const fs::path copy{saved.path().toStdU16String()};
    take(write_new_solution(copy, window.draft()));
    const auto restored = take(load_solution(copy, registry));
    QCOMPARE(find_placement(restored.solution(), flow.id, target)->display, find_placement(window.draft(), flow.id, target)->display);
    // A consumer without image outputs can still show a hidden producer's circle on its actual input.
    QVERIFY(scene.reveal_node(downstream));
    window.findChild<QAction*>("showProperties")->trigger();
    QTRY_COMPARE(paths(preview), QList<QRectF>{local});
    ImagePanel panel;
    take(show_run_image(panel, run, call, {}));
    QCOMPARE(paths(&panel), QList<QRectF>{upstream});
    // The right crop is a valid standalone mask, but cannot overlay the left crop.
    const auto shifted = key<OutputId>("shifted");
    const auto& mask = std::get<DataValue>(camera_result.output(shifted)->content).as_raster_mask()->pixels;
    QVERIFY(panel.frame() && mask.shares_origin_with(*panel.frame()) && !mask.same_geometry_as(*panel.frame()));
    QVERIFY(!mask_visible(&panel));
    const auto misplaced = panel.append_graphic(camera_result, shifted, key<SchemaId>("masks"), draft);
    QVERIFY(std::holds_alternative<Diagnostic>(misplaced));
    QCOMPARE(std::get<Diagnostic>(misplaced).code, ErrorCode::CoordinateMismatch);
    const auto bad = panel.append_graphic(camera_result, key<OutputId>("ring"), key<SchemaId>("text"), draft);
    QVERIFY(std::holds_alternative<Diagnostic>(bad));
    QCOMPARE(std::get<Diagnostic>(bad).code, ErrorCode::TypeMismatch);
    QCOMPARE(paths(&panel).size(), 1);
    take(show_run_image(panel, run, call, shifted, nullptr, true));
    QVERIFY(panel.frame() == mask);
    take(show_run_image(panel, run, call, key<OutputId>("other"), &restored.solution(), false, detection.data().identity.invocation));
    QVERIFY(paths(&panel).isEmpty());
    QVERIFY(panel.findChild<QLabel*>("imageProvenance")->text().contains(QStringLiteral("不同图像")));

    ImageComparison comparison(nullptr);
    comparison.update_run(&flow, registry, run, call.scope);
    auto* channel = comparison.findChild<QComboBox*>("comparisonSource1");
    auto* choices = comparison.findChild<QToolButton*>("comparisonGraphics1");
    auto* side = comparison.findChild<ImagePanel*>("comparisonImage1");
    QVERIFY(channel && choices && side && !choices->menu()->actions().empty());
    channel->setCurrentIndex(2);
    choices->menu()->actions().front()->setChecked(true);
    QCOMPARE(paths(side), QList<QRectF>{upstream});
    channel->setCurrentIndex(1);
    QVERIFY(paths(side).isEmpty());
    QVERIFY(side->findChild<QLabel*>("imageProvenance")->text().contains(QStringLiteral("不同图像")));
}

void NodeUiTests::traces_declared_filter_ports()
{
    // A test-only processor with neither a production tool ID nor an "image" port.
    class Invert final : public ToolInstance {
    public:
        explicit Invert(const ToolExecutionConfiguration& config) : ToolInstance(config) {}
        Result<InvocationStart> begin(std::shared_ptr<const InvocationContext> context, InvocationCompletion) override
        {
            const auto& call = context->data();
            auto frame = *call.inputs.front().value.as_image();
            auto bytes = frame.image.copy_pixels();
            for (auto& pixel : bytes) { pixel = ~pixel; }
            frame.image = take(frame.image.copy_with_pixels(
                {frame.image.width(), frame.image.height(), frame.image.width(), frame.image.format()}, bytes));
            return InvocationStart{ToolCompletion{call.identity, ToolCompletionStatus::Succeeded, ToolJudgement::NotEvaluated,
                {{key<OutputId>("negative"), take(DataValue::image(frame))}}, {}}};
        }
    };
    struct Factory final : ToolInstanceFactory {
        Result<std::shared_ptr<ToolInstance>> create(const ToolExecutionConfiguration& config) override
        { return std::shared_ptr<ToolInstance>{std::make_shared<Invert>(config)}; }
    };
    const auto input = key<InputId>("pixels");
    const auto output = key<OutputId>("negative");
    ToolDescriptor tool{key<ToolTypeId>("test.invert"), "Invert", 1, {key<SchemaId>("test.invert"), 1},
        {}, {{input, "Pixels", DataType::image()}}, {{output, "Negative", DataType::image()}}};
    tool.inputs.front().binding.allowed_sources = {BindingSourceKind::RunOutput};
    tool.image_formats = {{PixelDepth::UInt8, ChannelOrder::Mono}};
    tool.image_geometry = ImageGeometry{input, {output}};
    std::array registrations{tools::image_source_registration(),
        tools::vision::threshold_registration(tools::vision::threshold_descriptor()),
        tools::vision::blob_analysis_registration(tools::vision::blob_analysis_descriptor()),
        tools::vision::image_output_registration(tools::vision::image_output_descriptor()),
        ToolRegistration{tool, {tool.schema.id, 1, 1}, std::make_shared<Factory>()}};
    const auto registry = take(ToolRegistry::create(registrations));
    QTemporaryDir temporary;
    QVERIFY(temporary.isValid());
    const fs::path directory{temporary.path().toStdU16String()};
    const auto sample = fs::path(VISIONPRO_SAMPLES_DIRECTORY) / "blob-analysis";
    for (const auto file : {"solution.json", "parts.png"}) { QVERIFY(fs::copy_file(sample / file, directory / file)); }
    const auto original = take(load_solution(directory, registry));
    auto draft = original.solution();
    auto& flow = draft.workflows.at(1);
    const auto source = flow.nodes.at(0).id, threshold = flow.nodes.at(1).id, blob = flow.nodes.at(2).id;
    const auto filter = take(IdFactory::generate<NodeId>());
    const auto frame = key<CoordinateSystemId>("blob.image");
    const InheritedRegion region{flow.id, threshold, key<OutputId>("effective_roi"), frame, MeasurementUnit::Pixel};
    const RegionDefinition roi{take(IdFactory::generate<RegionId>()), frame, region.unit, region};
    set_source_value(flow.nodes[2], "roi", ConfigValue::some(take(ConfigValue::region2d(roi))));
    const auto binding = std::ranges::find(flow.nodes[2].bindings, BindingTarget{key<InputId>("image")}, &Binding::target);
    QVERIFY(binding != flow.nodes[2].bindings.end());
    binding->sources = {OutputReference{flow.id, filter, output, {}}};
    flow.nodes.push_back({filter, "Invert", ToolConfiguration{tool.id, 1},
        {{input, {OutputReference{flow.id, threshold, key<OutputId>("binary"), {}}}}}});
    auto link = std::ranges::find(flow.control_links, blob, &ControlLink::target);
    QVERIFY(link != flow.control_links.end() && link->source == threshold);
    link->target = filter;
    flow.control_links.push_back({take(IdFactory::generate<ControlLinkId>()), filter, {}, blob});
    take(save_solution(original, draft));
    const auto document = take(load_solution(directory, registry));
    const auto execution = take(open_solution_execution(document, registry));
    const auto request = take(RunRequest::create(execution.snapshot, WorkflowTarget{flow.id}, {},
        {TriggerKind::Manual, key<SchemaId>("test.ui.declared")}));
    const auto run = std::get<RunHandle>(execution.engine->submit(request));
    const auto done = take(run.wait(RunWaitTarget::Quiescence, std::chrono::steady_clock::now() + 10s));
    QCOMPARE(done.progress.status, ExecutionStatus::Succeeded);
    const auto processed = run_result(run, done.progress, filter);
    const auto& call = processed.data().identity.invocation;
    const auto consumed = invocation_input_image(run, call);
    QVERIFY(consumed);
    const auto& negative = std::get<DataValue>(processed.output(output)->content).as_image()->image;
    QVERIFY(!negative.shares_storage_with(*consumed));
    const auto base = run_result(run, done.progress, source);
    const auto shown = take(workspace_layer(run, {base.data().identity, key<OutputId>("image"), {}},
        {processed.data().identity, output, {}}));
    QCOMPARE(shown.pixelColor(3, 4), QColor(Qt::black));
    const auto consumer = run_result(run, done.progress, blob);
    QVERIFY(inherited_preview_output(run, consumer.data().identity.invocation, region));
    const auto preview = [&](const ToolRegistry& catalog) {
        return app::preview_roi(negative, draft, flow.id, catalog, blob, key<ParameterId>("roi"), roi, directory);
    };
    QCOMPARE(take(preview(registry)).member_count, 1200U);
    registrations.back().descriptor.image_geometry.reset();
    const auto unknown = preview(take(ToolRegistry::create(registrations)));
    QVERIFY(std::holds_alternative<Diagnostic>(unknown));
    QCOMPARE(std::get<Diagnostic>(unknown).code, ErrorCode::InputUnavailable);

    // A similarly named input on an ordinary filter does not replace its geometric region.
    auto& ordinary = registrations.back().descriptor;
    ordinary.image_geometry = tool.image_geometry;
    ordinary.inputs.push_back({key<InputId>("mask_source"), "Other input", DataType::integer()});
    const auto window = key<ParameterId>("window");
    ordinary.parameters.push_back({window, "Window", DataType::region2d()});
    const auto fixed = take(app::preview_roi(negative, draft, flow.id, take(ToolRegistry::create(registrations)),
        filter, window, {roi.id, frame, region.unit, RegionPrimitive{frame, region.unit, FullImageRegion{}}}, directory));
    QCOMPARE(fixed.member_count, static_cast<std::size_t>(negative.width() * negative.height()));
    take(document.flush_image_archive());
}

} // namespace visionpro::ui
