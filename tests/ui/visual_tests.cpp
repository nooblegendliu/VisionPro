#include "node_ui_tests.hpp"
#include "control_scene.hpp"
#include "module_history_panel.hpp"
#include "module_display.hpp"
#include "workspace_results.hpp"
#include <QTableView>
#include <QCheckBox>
#include "editor_window.hpp"
#include "image_panel.hpp"
#include "image_source_fields.hpp"
#include <visionpro/workflow/copy.hpp>
#include "run_image.hpp"
#include "run_panel.hpp"
#include "production_tool_catalog.hpp"
#include "visual_preview.hpp"

#include <visionpro/core/id_factory.hpp>
#include <visionpro/core/runtime_id_factory.hpp>
#include <visionpro/core/schema_id_factory.hpp>
#include <visionpro/infrastructure/region_text.hpp>
#include <visionpro/infrastructure/subgraph_package.hpp>
#include <visionpro/workflow/workflow_session.hpp>

#include <QComboBox>
#include <QGraphicsSimpleTextItem>
#include <QDir>
#include <QDockWidget>
#include <QGraphicsPathItem>
#include <QGraphicsPixmapItem>
#include <QLabel>
#include <QPushButton>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QTest>
#include <QToolButton>
#include <QTreeWidget>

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
            workspace.image_tabs()->setCurrentIndex(2);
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
    std::vector<RunHandle> runs;
    QImage first;
    for (const bool empty : {false, true}) {
        auto image = source.copy();
        if (empty) { image.fill(255); }
        const auto handle = take(ImageHandle::copy({static_cast<std::size_t>(image.width()), static_cast<std::size_t>(image.height()),
            static_cast<std::size_t>(image.bytesPerLine()), {PixelDepth::UInt8, ChannelOrder::Mono}},
            std::as_bytes(std::span{image.constBits(), static_cast<std::size_t>(image.sizeInBytes())}), key<CoordinateSystemId>("blob.image")));
        const auto request = take(RunRequest::create(snapshot, WorkflowTarget{flow.id},
            {{input, take(DataValue::image({handle}))}, {base, take(DataValue::image({handle}))}},
            {TriggerKind::Manual, key<SchemaId>("test.overlay")}));
        const auto run = std::get<RunHandle>(session->submit(request));
        const auto done = take(run.wait(RunWaitTarget::Quiescence, std::chrono::steady_clock::now() + 10s));
        QCOMPARE(done.progress.status, ExecutionStatus::Succeeded);
        const auto caller = run_result(run, done.progress, consumer.id).data().identity.invocation;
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
    const auto frame = *runs.front().request().input(input)->value.as_image();
    const auto different = take(frame.image.clone());
    const auto request = take(RunRequest::create(snapshot, WorkflowTarget{flow.id},
        {{input, take(DataValue::image(frame))}, {base, take(DataValue::image({different}))}}, runs.front().request().trigger()));
    const auto separate = std::get<RunHandle>(session->submit(request));
    QCOMPARE(take(separate.wait(RunWaitTarget::Quiescence, std::chrono::steady_clock::now() + 10s)).progress.status, ExecutionStatus::Succeeded);
    displayed(separate);
    const auto separate_call = run_result(separate, take(separate.inspect()), consumer.id).data().identity.invocation;
    QVERIFY(!inherited_preview_output(separate, separate_call, feature));
    QVERIFY(panel.findChild<QLabel*>("imageProvenance")->text().contains(QStringLiteral("不同图像")));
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

void NodeUiTests::displays_binarized_image_and_roi_mask_separately()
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
    ImagePanel panel;
    panel.show();
    auto* toggle = panel.findChild<QToolButton*>("showDetectionRoi");
    QVERIFY(toggle);
    const auto binary = key<OutputId>("binary");
    const auto mask = key<OutputId>("mask_image");
    for (const auto& output : {binary, mask}) {
        const auto entry = std::ranges::find(sources, std::optional{output}, &WorkspaceImageSource::output);
        QVERIFY(entry != sources.end());
        QVERIFY(!take(workspace_thumbnail(*run, *entry, document.solution())).isNull());
        take(show_run_image(panel, *run, result.data().identity.invocation, output, &document.solution(), true));
        const auto& pixels = std::get<DataValue>(result.output(output)->content).as_image()->image;
        QVERIFY(panel.frame() && *panel.frame() == pixels);
        QCOMPARE(toggle->isVisible(), output == binary);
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

            const auto other = directory / "circle";
            QVERIFY(fs::create_directory(other));
            for (const auto file : {"solution.json", "gray-levels.png"}) { QVERIFY(fs::copy_file(directory / file, other / file)); }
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
        return app::preview_roi(membership.as_raster_mask()->pixels, preview_draft, flow.id, preview_node.id,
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
}

} // namespace visionpro::ui
