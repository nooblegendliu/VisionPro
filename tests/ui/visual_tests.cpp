#include "control_scene.hpp"
#include "module_history_panel.hpp"
#include "workspace_results.hpp"
#include <QTableView>
#include <QCheckBox>
#include <QTabBar>
#include "editor_window.hpp"
#include "image_panel.hpp"
#include "image_source_fields.hpp"
#include <visionpro/workflow/copy.hpp>
#include "run_image.hpp"
#include "run_panel.hpp"
#include "tool_catalog.hpp"
#include "visual_preview.hpp"

#include <visionpro/core/id_factory.hpp>
#include <visionpro/core/runtime_id_factory.hpp>
#include <visionpro/core/schema_id_factory.hpp>
#include <visionpro/infrastructure/region_text.hpp>
#include <visionpro/infrastructure/subgraph_package.hpp>
#include <visionpro/workflow/workflow_session.hpp>

#include <QAction>
#include <QAbstractButton>
#include <QApplication>
#include <QComboBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QGraphicsSimpleTextItem>
#include <QDir>
#include <QDockWidget>
#include <QFileDialog>
#include <QGraphicsPathItem>
#include <QGraphicsPixmapItem>
#include <QInputDialog>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QStatusBar>
#include <QSpinBox>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>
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

const fs::path fixture{VISIONPRO_S4_DIRECTORY};
const auto workflow_id = id<WorkflowId>("000000000103");
const auto reader_id = id<NodeId>("000000001301");
const auto binary_source_id = id<NodeId>("000000001302");
const auto threshold_id = id<NodeId>("000000001303");
const auto blob_id = id<NodeId>("000000001304");
const auto judge_id = id<NodeId>("000000001305");
const auto frame_id = key<CoordinateSystemId>("s4.sample.rotated");
const auto roi_id = key<ParameterId>("roi");
const ResourceReference image_resource{id<ResourceId>("000000000202"), ResourceKind::Image, {}};

const RegionDefinition& region(const Solution& solution, const NodeId& node_id)
{
    const auto* node = find_node(*find_workflow(solution, workflow_id), node_id);
    const auto binding = std::ranges::find(node->bindings, BindingTarget{roi_id}, &Binding::target);
    const auto& value = std::get<ConfigValue>(binding->sources.front());
    const auto* effective = value.type().kind() == TypeKind::Optional ? value.optional_value() : &value;
    return *effective->as_region2d();
}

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

bool select_run_node(QTreeWidget& tree, const NodeId& node)
{
    const auto identity = QString::fromStdString(node.to_string());
    for (int row = 0; row < tree.topLevelItemCount(); ++row) {
        auto* item = tree.topLevelItem(row);
        if (item->toolTip(0) == identity) {
            tree.setCurrentItem(item);
            return true;
        }
    }
    return false;
}

template<class Edit> bool apply_roi_edit(QPushButton& button, const Edit& edit)
{
    bool accepted = false;
    QTimer action;
    action.setSingleShot(true);
    QObject::connect(&action, &QTimer::timeout, &button, [&] {
        auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
        if (!dialog) { return; }
        auto* buttons = dialog->findChild<QDialogButtonBox*>();
        if (dialog->objectName() == QStringLiteral("roiEditor") && buttons && edit(*dialog)) {
            buttons->button(QDialogButtonBox::Ok)->click();
            accepted = dialog->result() == QDialog::Accepted;
        }
        if (!accepted) { dialog->reject(); }
    });
    action.start(0);
    button.click();
    return accepted;
}

class VisualTests final : public QObject {
    Q_OBJECT

private slots:
    void fixed_geometry_matches_s4_outputs();
    void blob_analysis_draft_roi_uses_fixed_inputs();
    void blob_analysis_result_history_and_display();
    void upstream_display_uses_selected_invocation();
    void browses_ten_thousand_blob_results();
    void displays_binarized_image_and_roi_mask_separately();
    void mask_resources_and_boundary_policy();
    void edits_and_reloads_shape_members_data();
    void edits_and_reloads_shape_members();
    void fits_newly_bound_calibration_file();
    void preserves_class_pixels_and_judgement_across_palette_edits();
    void window_previews_and_edits_symbolic_roi();
    void window_displays_images_from_the_selected_run();
    void displays_the_actual_dynamically_selected_group_image_data();
    void displays_the_actual_dynamically_selected_group_image();
    void window_displays_blob_from_one_time_debug_image_data();
    void window_displays_blob_from_one_time_debug_image();
};

void VisualTests::displays_the_actual_dynamically_selected_group_image_data()
{
    QTest::addColumn<bool>("global_frames");
    QTest::newRow("public frame list") << false;
    QTest::newRow("revision-pinned global frame list") << true;
}

void VisualTests::displays_the_actual_dynamically_selected_group_image()
{
    QFETCH(bool, global_frames);
    const auto group = id<NodeId>("000000001306");
    const auto global = id<VariableId>("000000001307");
    const auto frames = key<InputId>("frames");
    const auto choice = key<InputId>("choice");
    const auto binary = key<InputId>("binary");
    InputDescriptor capture{binary, "Selected image", DataType::image()};
    capture.binding.allowed_sources = {BindingSourceKind::PublicInput, BindingSourceKind::GlobalRead};
    capture.binding.allow_dynamic_index = true;
    const Selector path{DynamicElementSelection{IndexInputReference{workflow_id, {}, choice, {}}}};
    const BindingSource selected_frame = global_frames ? BindingSource{GlobalReference{global, 4, path}}
        : BindingSource{ScopedInputReference{workflow_id, {}, frames, path}};
    Workflow flow{workflow_id, "Selected frame", {key<SchemaId>("test.ui.dynamic_frame"), 1,
        {{frames, "Frames", DataType::list(DataType::image())}, {choice, "Choice", DataType::integer()}}},
        {{group, "Choose image", GroupConfiguration{{key<SchemaId>("test.ui.capture_frame"), 1, {capture}}, {blob_id}},
            {{binary, {selected_frame}}}},
         {blob_id, "Blob", ToolConfiguration{key<ToolTypeId>("visionpro.image.blob"), 1},
            {{binary, {ScopedInputReference{workflow_id, group, binary, {}}}},
             {key<ParameterId>("connectivity"), {ConfigValue::integer(4)}}}}},
        {}, {{group, blob_id}}, {group}};
    const auto registry = take(app::make_tool_registry());
    const auto doc = take(load_solution(fixture, registry));
    Solution solution{doc.solution().id, "Dynamic frame", solution_format_version, 1, {std::move(flow)},
        {}, {}, {}, doc.solution().coordinates};
    if (global_frames) {
        solution.variables.push_back({global, "Image history", DataType::list(DataType::image()), take(ConfigValue::list(DataType::image(), {}))});
    }
    const auto session = take(WorkflowSession::create(registry));
    const auto snapshot = take(session->activate(solution));
    const ImageLayout layout{2, 2, 2, {PixelDepth::UInt8, ChannelOrder::Mono}};
    const std::array first_pixels{std::byte{255}, std::byte{0}, std::byte{0}, std::byte{0}};
    const std::array second_pixels{std::byte{0}, std::byte{0}, std::byte{0}, std::byte{255}};
    const std::array images{take(ImageHandle::copy(layout, first_pixels, frame_id)),
        take(ImageHandle::copy(layout, second_pixels, frame_id))};
    const auto values = take(DataValue::list(DataType::image(), {take(DataValue::image({images[0]})), take(DataValue::image({images[1]}))}));
    ImagePanel panel;
    panel.resize(480, 380);
    panel.show();
    QVERIFY(QTest::qWaitForWindowExposed(&panel));
    auto* view = panel.findChild<ImageView*>();
    QVERIFY(view);
    for (const auto pick : {1, 0}) {
        const std::vector inputs{RunInput{frames, values}, RunInput{choice, DataValue::integer(pick)}};
        std::vector<GlobalVariableEntry> globals;
        if (global_frames) { globals.push_back({global, values, 4, ExternalUpdateOrigin{snapshot.identity().session, key<SchemaId>("test.capture")}}); }
        const auto request = take(RunRequest::create(snapshot, WorkflowTarget{workflow_id}, inputs,
            {TriggerKind::Manual, key<SchemaId>("test.ui.show_frame")}, {}, {}, globals));
        const auto submission = session->submit(request);
        const auto* run = std::get_if<RunHandle>(&submission);
        QVERIFY2(run, run ? "" : std::get<RunRejected>(submission).diagnostic.message.c_str());
        const auto waited = take(run->wait(RunWaitTarget::Quiescence, std::chrono::steady_clock::now() + 10s));
        QVERIFY2(waited.progress.status == ExecutionStatus::Succeeded,
            waited.progress.diagnostics.empty() ? "" : waited.progress.diagnostics.front().message.c_str());
        const auto blob = run_result(*run, waited.progress, blob_id);
        take(show_run_image(panel, *run, blob.data().identity.invocation, key<OutputId>("components")));
        QVERIFY(panel.frame() && *panel.frame() == images[pick]);
        const auto shown = view->transform();
        view->fit_image();
        QCOMPARE(shown, view->transform()); // Same image geometry, different resolved list element.
        view->zoom_by(2);
    }
}

void VisualTests::blob_analysis_result_history_and_display()
{
    const auto registry = take(app::make_tool_registry());
    const auto input = key<InputId>("image");
    Workflow flow{workflow_id, "Blob", {key<SchemaId>("test.ui.blob"), 1, {{input, "Image", DataType::image()}}},
        {{blob_id, "Blob分析", ToolConfiguration{key<ToolTypeId>("visionpro.locate.blob_analysis"), 1},
            {{input, {ScopedInputReference{workflow_id, {}, input, {}}}}}}}, {}, {}, {blob_id}};
    const auto baseline = take(load_solution(fixture, registry));
    Solution solution{baseline.solution().id, "Blob", solution_format_version, 1, {flow}, {}, {}, {}, baseline.solution().coordinates};
    BlobDisplay style;
    style.region.caption = "{count}  blobs";
    style.rotated_box.visible = true;
    style.bounds.style.color = "#FF2233";
    style.region.text_x_source = IndexOutputReference{workflow_id, blob_id, key<OutputId>("count"), {}};
    solution.layouts.push_back({workflow_id, {{blob_id, 4, 8, {}, {}, style}}});
    QTemporaryDir package;
    QVERIFY(package.isValid());
    const fs::path directory{package.path().toStdU16String()};
    take(write_new_solution(directory, solution));
    const auto loaded = take(load_solution(directory, registry));
    QCOMPARE(*find_placement(loaded.solution(), workflow_id, blob_id)->blob_display, style);
    const auto copied = take(clone_solution(loaded.solution(), ExternalReferencePolicy::Reject));
    const auto& copy = copied.solution.layouts.front().nodes.front();
    QCOMPARE(copy.blob_display->region.text_x_source->node, copy.node);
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
    QVERIFY(imported_style && imported_style->blob_display);
    QCOMPARE(imported_style->blob_display->region.text_x_source->node, imported_child->child);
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

void VisualTests::upstream_display_uses_selected_invocation()
{
    const auto registry = take(app::make_tool_registry());
    const auto sample = fixture.parent_path() / "condition-detection";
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
    BlobDisplay local;
    local.bounds.visible = local.centroid.visible = local.contours.visible = false;
    local.region.mask.visible = local.region.detection.visible = false;
    local.region.caption_source = verdict;
    NodePlacement placement{consumer.id, 0, 0, {}, {}, local};
    placement.upstream_display = UpstreamDisplay{{items, key<SchemaId>("blob_boxes"), true, DisplayItemStyle{{}, {}, 100, 2, "#FF00FF"}},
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
        for (auto& layer : *switched.layouts.front().nodes.front().upstream_display) { layer.visible = false; }
        displayed(run, &switched);
        QCOMPARE(captions(), QStringList{text});
        if (!empty) {
            first = shown;
            auto& rows = *switched.layouts.front().nodes.front().upstream_display;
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

void VisualTests::browses_ten_thousand_blob_results()
{
    const auto registry = take(app::make_tool_registry());
    const auto input = key<InputId>("image");
    Workflow flow{workflow_id, "计数", {key<SchemaId>("test.ui.large_blob"), 1, {{input, "输入", DataType::image()}}},
        {{blob_id, "Blob分析", ToolConfiguration{key<ToolTypeId>("visionpro.locate.blob_analysis"), 1},
            {{input, {ScopedInputReference{workflow_id, {}, input, {}}}}, {key<ParameterId>("max_results"), {ConfigValue::integer(10000)}}}}},
        {}, {}, {blob_id}};
    const auto source = take(load_solution(fixture, registry));
    Solution solution{source.solution().id, "批量结果", solution_format_version, 1, {flow}, {}, {}, {}, source.solution().coordinates};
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
    BlobDisplay hidden;
    hidden.bounds.visible = hidden.centroid.visible = hidden.contours.visible = false;
    hidden.region.mask.visible = hidden.region.detection.visible = false;
    solution.layouts.push_back({workflow_id, {{blob_id, 0, 0, {}, {}, hidden}}});
    take(image->refresh_display(solution));
    const auto plain = view->viewport()->grab().toImage();
    table->selectRow(0);
    QVERIFY(view->viewport()->grab().toImage() != plain);
    QCOMPARE(table->findChildren<QWidget*>().size(), editors);
    QCOMPARE(view->scene()->items().size(), graphics);
}

void VisualTests::displays_binarized_image_and_roi_mask_separately()
{
    QTemporaryDir temporary;
    QVERIFY(temporary.isValid());
    const auto registry = take(app::make_tool_registry());
    const fs::path directory{temporary.path().toStdU16String()};
    const auto sample = fixture.parent_path() / "image-binarization";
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
            auto& display = placement->threshold_display.emplace();
            display.detection.style.ok_color = "#31ab62";
            display.detection.style.thickness = 4;
            display.detection.style.opacity = 53;
            display.mask.visible = false;
            display.caption = "Part A";
            display.font_size = 18;
            display.text_x = 3;
            display.text_y = 2;
            const auto hidden_thumb = take(workspace_thumbnail(*run, *entry, styled));
            const auto background = qGray(saved.pixel(0, 0));
            QCOMPARE(hidden_thumb.pixel(0, 0), qRgb(background, background, background));
            display.mask.visible = true;
            display.mask.style.ok_color = "#c80064";
            display.mask.style.opacity = 100;
            QCOMPARE(take(workspace_thumbnail(*run, *entry, styled)).pixel(0, 0), qRgb(200, 0, 100));
            display.mask.style.opacity = 50;
            const auto tinted = take(workspace_thumbnail(*run, *entry, styled)).pixel(0, 0);
            QVERIFY(std::abs(qRed(tinted) - (200 + background) / 2) <= 1);
            QVERIFY(std::abs(qBlue(tinted) - (100 + background) / 2) <= 1);
            display.mask.visible = false;
            const auto save = save_solution(document, styled);
            const auto* save_error = std::get_if<Diagnostic>(&save);
            QVERIFY2(!save_error, save_error ? save_error->message.c_str() : "");
            const auto reload = load_solution(directory, registry);
            const auto* load_error = std::get_if<Diagnostic>(&reload);
            QVERIFY2(!load_error, load_error ? load_error->message.c_str() : "");
            const auto reloaded = std::get<SolutionDocument>(reload);
            QVERIFY(find_placement(reloaded.solution(), flow.id, node->id)->threshold_display == display);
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
            display.text_x_source = IndexOutputReference{flow.id, node->id, key<OutputId>("detection_box"),
                {FieldSelection{key<FieldId>("center")}, FieldSelection{key<FieldId>("x")}}};
            display.text_y_source = IndexOutputReference{flow.id, source->id, key<OutputId>("image_height"), {}};
            styled.revision = reloaded.solution().revision;
            take(save_solution(reloaded, styled));
            const auto with_sources = take(load_solution(directory, registry));
            QVERIFY(find_placement(with_sources.solution(), flow.id, node->id)->threshold_display == display);
            const auto copy = take(clone_solution(with_sources.solution(), ExternalReferencePolicy::Reject));
            const auto copied_flow = copy.identities.workflows.at(flow.id);
            const auto copied_node = copy.identities.nodes.at(node->id);
            const auto& copied = *find_placement(copy.solution, copied_flow, copied_node)->threshold_display;
            QVERIFY(copied.text_x_source->workflow == copied_flow && copied.text_x_source->node == copied_node);
            QVERIFY(copied.text_y_source->node == copy.identities.nodes.at(source->id));
            QVERIFY(copied.text_x_source->selector == display.text_x_source->selector);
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

void VisualTests::blob_analysis_draft_roi_uses_fixed_inputs()
{
    const auto registry = take(app::make_tool_registry());
    const auto document = take(load_solution(fixture, registry));
    auto solution = document.solution();
    const auto image = take(app::read_preview_resource(solution, image_resource, frame_id, true, fixture));
    auto& flow = *std::ranges::find(solution.workflows, workflow_id, &Workflow::id);
    auto& blob = *std::ranges::find(flow.nodes, blob_id, &Node::id);
    blob.configuration = ToolConfiguration{key<ToolTypeId>("visionpro.locate.blob_analysis"), 1};
    const auto unit = MeasurementUnit::Pixel;
    RegionDefinition roi = region(solution, blob_id);
    roi.source = RegionPrimitive{frame_id, unit, AxisAlignedRect{0,0,3,1}};
    roi.exclusions.clear();
    auto shield = roi;
    shield.exclusions.emplace_back(RegionPrimitive{frame_id, unit, AxisAlignedRect{1,0,1,1}});
    const auto shield_id = key<InputId>("shield_source"), transform = key<InputId>("placement");
    const Transform2D move{frame_id, frame_id, unit, unit, TransformModel::Affine, {0,-1,5, 1,0,1, 0,0,1}};
    blob.bindings = {{shield_id, {take(ConfigValue::string(take(encode_shield_regions(shield))))}},
                     {transform, {ConfigValue::some(take(ConfigValue::transform2d(move)))}}};
    const auto preview = [&] { return app::preview_roi(image, solution, workflow_id, blob.id, roi_id, roi, fixture); };
    const QList<QPoint> expected{{5,1}, {5,3}};
    QCOMPARE(members(take(preview()).mask), expected);
    blob.bindings.back().sources = {take(ConfigValue::transform2d(move))};
    blob.bindings.back().conversion = ConversionKind::WrapOptional;
    QCOMPARE(members(take(preview()).mask), expected);
    const OutputReference dynamic{workflow_id, reader_id, key<OutputId>("value"), {}};
    blob.bindings.back().sources = {dynamic};
    auto diagnostic = std::get<Diagnostic>(preview());
    QCOMPARE(diagnostic.code, ErrorCode::InputUnavailable);
    QVERIFY(diagnostic.location.input == transform);
    blob.bindings.pop_back();
    blob.bindings.front().sources = {dynamic};
    diagnostic = std::get<Diagnostic>(preview());
    QCOMPARE(diagnostic.code, ErrorCode::InputUnavailable);
    QVERIFY(diagnostic.location.input == shield_id);
}

void VisualTests::fixed_geometry_matches_s4_outputs()
{
    const auto registry = take(app::make_tool_registry());
    const auto document = take(load_solution(fixture, registry));
    const auto& solution = document.solution();
    const auto image = take(app::read_preview_resource(solution, image_resource, frame_id, true, fixture));
    const auto rotated = take(app::preview_roi(image, solution, workflow_id, threshold_id, roi_id,
        region(solution, threshold_id), fixture));
    const auto inherited = take(app::preview_roi(image, solution, workflow_id, blob_id, roi_id,
        region(solution, blob_id), fixture));
    const QList<QPoint> rotated_points{{3, 3}, {4, 3}, {3, 4}, {4, 4}, {5, 4}, {4, 5}, {5, 5}};
    const QList<QPoint> inherited_points{{4, 3}, {5, 3}, {4, 4}, {6, 4}, {5, 5}, {6, 5}};
    QCOMPARE(rotated.member_count, 7u);
    QCOMPARE(members(rotated.mask), rotated_points);
    QCOMPARE(inherited.member_count, 6u);
    QCOMPARE(members(inherited.mask), inherited_points);
    QVERIFY(inherited.effective_region && !inherited.outline_issue);
    QCOMPARE(inherited.effective_region->exclusions.size(), 1u);

    const auto execution = take(open_solution_execution(document, registry));
    const auto request = take(RunRequest::create(execution.snapshot, WorkflowTarget{workflow_id}, {},
        {TriggerKind::Manual, key<SchemaId>("s54.visual_fixture")}));
    const auto submission = execution.engine->submit(request);
    const auto* run = std::get_if<RunHandle>(&submission);
    QVERIFY(run);
    const auto waited = take(run->wait(RunWaitTarget::Quiescence, std::chrono::steady_clock::now() + 10s));
    QCOMPARE(waited.outcome, RunWaitOutcome::Satisfied);
    QCOMPARE(waited.progress.status, ExecutionStatus::Succeeded);
    const auto input = run_result(*run, waited.progress, reader_id);
    const auto roi = run_result(*run, waited.progress, threshold_id);
    const auto blob = run_result(*run, waited.progress, blob_id);
    const auto& mask_data = std::get<DataValue>(roi.output(key<OutputId>("roi_mask"))->content);
    const auto& components = std::get<DataValue>(blob.output(key<OutputId>("components"))->content);
    QCOMPARE(members(*mask_data.as_raster_mask()), members(rotated.mask));
    QCOMPARE(components.elements()->size(), 1u);
    const auto& component = components.elements()->front();
    QCOMPARE(*component.field(key<FieldId>("area_pixels"))->as_int64(), 6);
    const auto* centroid = component.field(key<FieldId>("centroid"))->as_point2d();
    QCOMPARE(QPointF(centroid->x, centroid->y), QPointF(5, 4));

    ImagePanel panel;
    take(panel.present_result(input, key<OutputId>("image"), &roi, &blob));
    QVERIFY(panel.frame() && panel.frame()->coordinate_frame() == frame_id);
    const auto items = panel.findChild<ImageView*>()->scene()->items();
    QVERIFY(std::ranges::any_of(items, [](const QGraphicsItem* item) {
        const auto* path = dynamic_cast<const QGraphicsPathItem*>(item);
        return path && path->path().boundingRect() == QRectF(3.5, 2.5, 3, 3);
    }));
    auto foreign_data = blob.data();
    foreign_data.identity.run.run = take(RuntimeIdFactory::next(foreign_data.identity.run.run));
    foreign_data.identity.invocation.workflow_run = foreign_data.identity.run.run;
    const auto foreign = take(NodeResult::create(foreign_data));
    QCOMPARE(std::get<Diagnostic>(panel.present_result(input, key<OutputId>("image"), &roi, &foreign)).code,
        ErrorCode::InvalidValue);
}

void VisualTests::mask_resources_and_boundary_policy()
{
    const auto registry = take(app::make_tool_registry());
    auto solution = take(load_solution(fixture, registry)).solution();
    const auto image = take(app::read_preview_resource(solution, image_resource, frame_id, true, fixture));
    auto roi = region(solution, threshold_id);
    roi.source = RegionPrimitive{frame_id, MeasurementUnit::Pixel, AxisAlignedRect{-1, 0, 3, 2}};
    const auto evaluate = [&] { return app::preview_roi(image, solution, workflow_id, threshold_id, roi_id, roi, fixture); };
    QCOMPARE(std::get<Diagnostic>(evaluate()).code, ErrorCode::ImageBounds);
    roi.boundary_policy = RegionBoundaryPolicy::Intersect;
    QCOMPARE(take(evaluate()).member_count, 4u);
    roi.source = RegionPrimitive{frame_id, MeasurementUnit::Pixel, AxisAlignedRect{10, 0, 2, 2}};
    QCOMPARE(std::get<Diagnostic>(evaluate()).code, ErrorCode::EmptyRegion);
    roi.empty_policy = EmptyRegionPolicy::ValidEmptyOutput;
    QCOMPARE(take(evaluate()).member_count, 0u);

    QTemporaryDir temporary;
    QVERIFY(temporary.isValid());
    const auto path = temporary.filePath(QStringLiteral("members.png"));
    QImage mask_pixels(9, 9, QImage::Format_Grayscale8);
    mask_pixels.fill(0);
    mask_pixels.scanLine(2)[1] = 127;
    mask_pixels.scanLine(4)[3] = 255;
    QVERIFY(mask_pixels.save(path));
    const ResourceReference mask{id<ResourceId>("000000000204"), ResourceKind::Mask, {}};
    solution.resources.push_back({mask.id, "Preview mask", mask.kind, ExternalFileResource{
        {PathBase::Absolute, path.toStdString(), {}}, ResourceReadPolicy::PerInvocation, {}, {}}});
    MaskConfig geometry{mask, frame_id, 9, 9, {PixelDepth::UInt8, ChannelOrder::Mono},
        {frame_id, 9, 9, {}, MaskSampling::None}, {MaskValueMode::AtLeastThreshold, 128}};
    roi.boundary_policy = RegionBoundaryPolicy::Reject;
    roi.source = RegionPrimitive{frame_id, MeasurementUnit::Pixel, geometry};
    const QList<QPoint> expected{{3, 4}};
    QCOMPARE(members(take(evaluate()).mask), expected);
    geometry.mapping.target_width = 8;
    roi.source = RegionPrimitive{frame_id, MeasurementUnit::Pixel, geometry};
    QVERIFY(std::holds_alternative<Diagnostic>(evaluate()));

    EditorWindow window(solution, registry);
    window.show();
    auto* scene = qobject_cast<ControlScene*>(window.findChild<QGraphicsView*>(QStringLiteral("workflowCanvas"))->scene());
    QVERIFY(scene && scene->select_workflow(workflow_id) && scene->reveal_node(threshold_id));
    window.findChild<QAction*>(QStringLiteral("showProperties"))->trigger();
    take(window.findChild<ImagePanel*>()->set_frame(image));
    QTRY_VERIFY(window.findChild<QPushButton*>(QStringLiteral("editRegion")));
    auto* edit = window.findChild<QPushButton*>(QStringLiteral("editRegion"));
    QVERIFY(apply_roi_edit(*edit, [](QDialog& dialog) {
        auto* shape = dialog.findChild<QComboBox*>(QStringLiteral("roiSource"));
        auto* resource = dialog.findChild<QComboBox*>(QStringLiteral("roiMaskResource"));
        if (!shape || !resource || resource->count() < 2) { return false; }
        shape->setCurrentText(QStringLiteral("掩膜资源"));
        resource->setCurrentIndex(1);
        return true;
    }));
    const auto slot = [&] {
        const auto* node = find_node(*find_workflow(window.draft(), workflow_id), threshold_id);
        auto found = std::ranges::find(node->resources, key<SchemaId>("mask"), &NodeResourceBinding::slot);
        return found != node->resources.end() ? std::optional{found->resource} : std::nullopt;
    };
    const auto& configured = std::get<MaskConfig>(std::get<RegionPrimitive>(region(window.draft(), threshold_id).source).geometry);
    QVERIFY(configured.resource == mask);
    QVERIFY(slot() == mask);
    scene->undoStack().undo();
    QVERIFY(!slot() && scene->undoStack().isClean());
}

void VisualTests::edits_and_reloads_shape_members_data()
{
    QTest::addColumn<QString>("shape");
    QTest::addColumn<QList<QPoint>>("expected");
    QTest::newRow("circle") << QStringLiteral("圆")
        << QList<QPoint>{{4,3},{3,4},{4,4},{5,4},{4,5}};
    QTest::newRow("ring") << QStringLiteral("圆环")
        << QList<QPoint>{{4,2},{3,3},{4,3},{5,3},{2,4},{3,4},{5,4},{6,4},{3,5},{4,5},{5,5},{4,6}};
    QTest::newRow("sector-across-zero") << QStringLiteral("圆弧")
        << QList<QPoint>{{5,3},{5,4},{6,4},{5,5}};
    QTest::newRow("polygon") << QStringLiteral("多边形")
        << QList<QPoint>{{3,3},{4,3},{5,3},{3,4},{4,4},{3,5}};
}

void VisualTests::edits_and_reloads_shape_members()
{
    QFETCH(QString, shape);
    QFETCH(QList<QPoint>, expected);
    QTemporaryDir temporary;
    QVERIFY(temporary.isValid());
    const fs::path package = fs::path(temporary.path().toStdWString()) / "shape";
    const auto registry = take(app::make_tool_registry());
    EditorWindow window(take(load_solution(fixture, registry)).solution(), registry);
    window.show();
    window.open_document(fixture);
    QTRY_VERIFY(!window.file_busy());
    window.transfer_document(package, SolutionTransfer::SaveAs);
    QTRY_VERIFY(!window.file_busy());
    const auto select_threshold = [&] {
        auto* canvas = window.findChild<QGraphicsView*>(QStringLiteral("workflowCanvas"));
        auto* scene = qobject_cast<ControlScene*>(canvas->scene());
        return scene && scene->select_workflow(workflow_id) && scene->reveal_node(threshold_id);
    };
    QVERIFY(select_threshold());
    QTRY_VERIFY(window.findChild<QPushButton*>(QStringLiteral("editRegion")));
    auto* edit = window.findChild<QPushButton*>(QStringLiteral("editRegion"));
    QVERIFY(apply_roi_edit(*edit, [&shape](QDialog& dialog) {
        auto* selector = dialog.findChild<QComboBox*>(QStringLiteral("roiSource"));
        if (selector->findText(shape) < 0) { return false; }
        selector->setCurrentText(shape);
        dialog.findChild<QLineEdit*>(QStringLiteral("roiX"))->setText(QStringLiteral("4"));
        dialog.findChild<QLineEdit*>(QStringLiteral("roiY"))->setText(QStringLiteral("4"));
        dialog.findChild<QLineEdit*>(QStringLiteral("roiInnerRadius"))->setText(QStringLiteral("1"));
        dialog.findChild<QLineEdit*>(QStringLiteral("roiRadius"))->setText(
            shape == QStringLiteral("圆") ? QStringLiteral("1") : QStringLiteral("2"));
        dialog.findChild<QLineEdit*>(QStringLiteral("roiStart"))->setText(QStringLiteral("315"));
        dialog.findChild<QLineEdit*>(QStringLiteral("roiSweep"))->setText(QStringLiteral("90"));
        dialog.findChild<QPlainTextEdit*>(QStringLiteral("roiVertices"))->setPlainText(QStringLiteral("3,3\n5,3\n3,5"));
        return true;
    }));
    const auto edited = region(window.draft(), threshold_id);
    window.save_document();
    QTRY_VERIFY(!window.file_busy());
    window.open_document(package);
    QTRY_VERIFY(!window.file_busy());
    QVERIFY(region(window.draft(), threshold_id) == edited);
    window.open_preview_resource(image_resource, frame_id, true);
    QTRY_VERIFY(!window.file_busy());
    QVERIFY(select_threshold());
    window.preview_selected_roi();
    QTRY_VERIFY(!window.file_busy());
    QCOMPARE(window.statusBar()->currentMessage(), QStringLiteral("ROI contains %1 pixels.").arg(expected.size()));
    const auto* view = window.findChild<ImagePanel*>()->findChild<ImageView*>();
    QList<QPoint> actual;
    for (const auto* item : view->scene()->items()) {
        const auto* bitmap = dynamic_cast<const QGraphicsPixmapItem*>(item);
        if (!bitmap || !bitmap->pixmap().hasAlphaChannel()) { continue; }
        const auto layer = bitmap->pixmap().toImage();
        for (int y = 0; y < layer.height(); ++y) {
            for (int x = 0; x < layer.width(); ++x) {
                if (qAlpha(layer.pixel(x, y)) > 0) { actual.append({x, y}); }
            }
        }
    }
    QCOMPARE(actual, expected);
}

void VisualTests::fits_newly_bound_calibration_file()
{
    const auto registry = take(app::make_tool_registry());
    const auto flow = id<WorkflowId>("000000006810");
    Solution draft{id<SolutionId>("000000006800"), "Desktop calibration", solution_format_version, 1,
        {{flow, "Fit", {key<SchemaId>("test.fit"), 1}}}};
    draft.coordinates.push_back({key<CoordinateSystemId>("camera"), CoordinateKind::Image, MeasurementUnit::Pixel,
        {0,0}, {1,0}, {0,-1}, Handedness::LeftHanded});
    EditorWindow window(std::move(draft), registry);
    window.show();
    auto* frame_action = window.findChild<QAction*>(QStringLiteral("addCoordinateFrame"));
    QVERIFY(frame_action);
    QTimer::singleShot(0, &window, [] {
        auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
        if (!dialog) { return; }
        if (auto* name = dialog->findChild<QLineEdit*>(QStringLiteral("coordinateFrameId"))) {
            name->setText(QStringLiteral("world"));
            dialog->accept();
        } else { dialog->reject(); }
    });
    frame_action->trigger();
    QCOMPARE(window.draft().coordinates.size(), 2u);
    QCOMPARE(window.draft().coordinates.back().unit, MeasurementUnit::Millimetre);

    auto* search = window.findChild<QLineEdit*>(QStringLiteral("toolSearch"));
    auto* tools = window.findChild<QWidget*>(QStringLiteral("toolList"));
    QVERIFY(search && tools);
    auto* developer = window.findChild<QAction*>(QStringLiteral("showDeveloperTools"));
    QVERIFY(developer);
    developer->setChecked(true);
    search->setText(QStringLiteral("visionpro.calibration.fit"));
    const auto tiles = tools->findChildren<QAbstractButton*>();
    const auto tile = std::ranges::find_if(tiles, [&](const auto* button) {
        return button->property("toolType").toString() == search->text();
    });
    QVERIFY(tile != tiles.end() && (*tile)->isVisible());
    QTest::mouseClick(*tile, Qt::LeftButton);
    window.findChild<QAction*>(QStringLiteral("addTool"))->trigger();
    QTRY_VERIFY(window.findChild<QPushButton*>(QStringLiteral("chooseExternalResource")));
    const auto directory = fixture.parent_path() / "s6-calibration";
    const auto path = directory / "resources" / "affine.json";
    const bool nonnative = QApplication::testAttribute(Qt::AA_DontUseNativeDialogs);
    QApplication::setAttribute(Qt::AA_DontUseNativeDialogs);
    const auto restore = qScopeGuard([nonnative] { QApplication::setAttribute(Qt::AA_DontUseNativeDialogs, nonnative); });
    QTimer::singleShot(0, &window, [path] {
        auto* picker = qobject_cast<QFileDialog*>(QApplication::activeModalWidget());
        if (!picker) { return; }
        picker->selectFile(QString::fromStdWString(path.wstring()));
        QMetaObject::invokeMethod(picker, "accept");
    });
    window.findChild<QPushButton*>(QStringLiteral("chooseExternalResource"))->click();
    QTRY_VERIFY(!window.file_busy());
    QCOMPARE(window.draft().resources.size(), 1u);
    const auto& resource = window.draft().resources.front();
    const auto& node = find_workflow(window.draft(), flow)->nodes.front();
    const auto& file = std::get<ExternalFileResource>(resource.location);
    QVERIFY(file.revision == 1 && file.read_policy == ResourceReadPolicy::SnapshotLocked && file.expected_sha256);
    const auto sample = take(load_solution(directory, registry));
    const auto known = std::ranges::find(sample.solution().resources, ResourceKind::Calibration, &ResourceDefinition::kind);
    QVERIFY(known != sample.solution().resources.end());
    QCOMPARE(*file.expected_sha256, std::get<ManagedResource>(known->location).sha256);
    QVERIFY(node.resources.size() == 1 && node.resources.front().resource.id == resource.id
        && node.resources.front().resource.revision == 1);

    window.findChild<QAction*>(QStringLiteral("runWorkflow"))->trigger();
    window.findChild<QDockWidget*>(QStringLiteral("runDock"))->show();
    auto* panel = window.findChild<RunPanel*>();
    QTRY_COMPARE_WITH_TIMEOUT(panel->findChild<QLabel*>(QStringLiteral("runCleanup"))->text(),
        QStringLiteral("Cleanup: Quiescent"), 10000);
    const auto run = panel->selected_run();
    QVERIFY(run);
    const auto progress = take(run->inspect());
    QVERIFY2(progress.status == ExecutionStatus::Succeeded,
        progress.diagnostics.empty() ? "Calibration failed" : progress.diagnostics.front().message.c_str());
    const auto call = run_result(*run, progress, node.id);
    const auto& fitted = std::get<DataValue>(call.output(key<OutputId>("transform"))->content);
    const auto* transform = fitted.as_transform2d();
    QVERIFY(transform && transform->model == TransformModel::Affine && transform->from == key<CoordinateSystemId>("camera")
        && transform->to == key<CoordinateSystemId>("world") && transform->from_unit == MeasurementUnit::Pixel
        && transform->to_unit == MeasurementUnit::Millimetre);
    const auto* provenance = std::get<DataValue>(call.output(key<OutputId>("source"))->content).as_resource_reference();
    QVERIFY(provenance && *provenance == node.resources.front().resource);
    QVERIFY(select_run_node(*panel->findChild<QTreeWidget*>(QStringLiteral("runNodes")), node.id));
    const auto details = panel->findChild<QPlainTextEdit*>(QStringLiteral("runDetails"))->toPlainText();
    QVERIFY(details.contains(QStringLiteral("Affine · camera (px) → world (mm)")));
}

void VisualTests::preserves_class_pixels_and_judgement_across_palette_edits()
{
    const auto registry = take(app::make_tool_registry());
    const auto sample = fixture.parent_path() / "s6-inspection";
    const auto flow = id<WorkflowId>("000000006950"), inspection = id<WorkflowId>("000000006910");
    const auto classifier = id<NodeId>("000000006952"), judge = id<NodeId>("000000006953");
    const auto measure = id<NodeId>("000000006920");
    QTemporaryDir temporary;
    QVERIFY(temporary.isValid());
    const auto saved = fs::path(temporary.path().toStdWString()) / "palette";
    EditorWindow window(take(load_solution(sample, registry)).solution(), registry);
    window.show();
    window.open_document(sample);
    QTRY_VERIFY(!window.file_busy());
    window.findChild<QDockWidget*>(QStringLiteral("runDock"))->show();
    auto* panel = window.findChild<RunPanel*>();
    auto* image = window.findChild<ImagePanel*>();
    auto* view = image->findChild<ImageView*>();
    auto* legend = image->findChild<QTreeWidget*>(QStringLiteral("classLegend"));
    const auto scene = [&] { return qobject_cast<ControlScene*>(window.findChild<QGraphicsView*>(QStringLiteral("workflowCanvas"))->scene()); };
    const auto run_and_show = [&](const WorkflowId& workflow, const NodeId& node) {
        QVERIFY(scene()->select_workflow(workflow));
        window.findChild<QAction*>(QStringLiteral("runWorkflow"))->trigger();
        QTRY_VERIFY_WITH_TIMEOUT(panel->selected_run() && panel->selected_run()->identity().workflow == workflow
            && panel->findChild<QLabel*>(QStringLiteral("runCleanup"))->text() == QStringLiteral("Cleanup: Quiescent"), 10000);
        QCOMPARE(take(panel->selected_run()->inspect()).status, ExecutionStatus::Succeeded);
        QVERIFY(select_run_node(*panel->findChild<QTreeWidget*>(QStringLiteral("runNodes")), node));
        auto* show = panel->findChild<QPushButton*>(QStringLiteral("showRunImage"));
        QVERIFY(show->isEnabled());
        show->click();
    };
    const auto pixmap = [&](int z) -> QImage {
        for (const auto* item : view->scene()->items()) {
            const auto* layer = dynamic_cast<const QGraphicsPixmapItem*>(item);
            if (layer && layer->zValue() == z) { return layer->pixmap().toImage(); }
        }
        return {};
    };
    QImage reference(12, 12, QImage::Format_Grayscale8);
    reference.fill(0);
    const auto reference_path = temporary.filePath(QStringLiteral("reference.png"));
    QVERIFY(reference.save(reference_path));
    window.open_preview_image(fs::path(reference_path.toStdWString()), key<CoordinateSystemId>("workpiece"), true);
    QTRY_VERIFY(!window.file_busy());
    QVERIFY(scene()->select_workflow(inspection) && scene()->reveal_node(measure));
    window.preview_selected_roi();
    QTRY_VERIFY(!window.file_busy());
    QVERIFY(image->findChild<QLabel*>(QStringLiteral("imageProvenance"))->text().startsWith(QStringLiteral("Reference ROI")));
    const auto reference_mask = pixmap(1);
    QVERIFY(!reference_mask.isNull() && qAlpha(reference_mask.pixel(2,7)) > 0 && qAlpha(reference_mask.pixel(5,9)) == 0);
    run_and_show(inspection, measure);
    QVERIFY(image->frame() && image->frame()->format().order == ChannelOrder::BGR);
    const auto mask = pixmap(1);
    QVERIFY(!mask.isNull());
    QList<QPoint> measured;
    for (int y = 0; y < mask.height(); ++y) {
        for (int x = 0; x < mask.width(); ++x) { if (qAlpha(mask.pixel(x, y))) { measured.append({x,y}); } }
    }
    const QList<QPoint> shifted_members{{5,9},{6,9},{5,10},{6,10}};
    QCOMPARE(measured, shifted_members);

    QVERIFY(scene()->select_workflow(flow) && scene()->reveal_node(classifier));
    window.findChild<QAction*>(QStringLiteral("showProperties"))->trigger();
    const auto class_names_button = [&]() -> QPushButton* {
        for (auto* edit : window.findChildren<QPushButton*>(QStringLiteral("editBinding"))) {
            if (edit->property("bindingTarget").toString() == QStringLiteral("class_names") && edit->isVisible()) { return edit; }
        }
        return nullptr;
    };
    QTRY_VERIFY(class_names_button());
    bool table_edited = false;
    QTimer::singleShot(0, &window, [&] {
        auto* binding = qobject_cast<QDialog*>(QApplication::activeModalWidget());
        if (!binding) { return; }
        auto* set_source = binding->findChild<QPushButton*>(QStringLiteral("setBindingSource"));
        if (!set_source) { binding->reject(); return; }
        QTimer::singleShot(0, binding, [&] {
            auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
            auto* names = qobject_cast<QInputDialog*>(dialog);
            if (!names || names->objectName() != QStringLiteral("stringListEditor")) { if (dialog) { dialog->reject(); } return; }
            names->setTextValue(QStringLiteral("[\"Background\",\"Scratch\",\"Part\"]"));
            names->accept();
            table_edited = true;
        });
        set_source->click();
        binding->findChild<QDialogButtonBox*>()->button(QDialogButtonBox::Ok)->click();
    });
    class_names_button()->click();
    QVERIFY(table_edited);

    const auto check_business = [&] {
        const auto run = *panel->selected_run();
        const auto progress = take(run.inspect());
        const auto classified = run_result(run, progress, classifier);
        const auto decision = run_result(run, progress, judge);
        const auto map = take(read_class_map(std::get<DataValue>(classified.output(key<OutputId>("class_map"))->content)));
        QVERIFY(image->frame() && *image->frame() == map.pixels.image);
        const std::array<unsigned,4> labels{0,1,2,1};
        for (int y = 0; y < 2; ++y) {
            const auto raw = take(map.pixels.image.row(y));
            for (int x = 0; x < 2; ++x) {
                QCOMPARE(std::to_integer<unsigned>(raw[x]), labels[2*y+x]);
                const auto probe = view->pixel_at(view->mapFromScene(QPointF(x,y)));
                QVERIFY(probe && probe->samples[0] == labels[2*y+x]);
            }
        }
        const std::array<std::int64_t,3> counts{1,2,1};
        QCOMPARE(legend->topLevelItemCount(), 3);
        const std::array<std::string,3> names{"Background", "Scratch", "Part"};
        for (int i = 0; i < 3; ++i) {
            QCOMPARE(map.classes.at(i).count, counts[i]);
            QCOMPARE(map.classes.at(i).name, names[i]);
            const auto* row = legend->topLevelItem(i);
            QCOMPARE(row->text(1), QString::fromStdString(map.classes[i].name));
            QCOMPARE(row->text(2).toLongLong(), counts[i]);
        }
        QVERIFY(*std::get<DataValue>(decision.output(key<OutputId>("passed"))->content).as_bool());
    };
    run_and_show(flow, classifier);
    check_business();
    const QColor before = pixmap(0).pixelColor(1, 0), edited(QStringLiteral("#cf4be2"));
    QVERIFY(before != edited && scene()->reveal_node(classifier));
    QTRY_VERIFY(window.findChild<QPushButton*>(QStringLiteral("editClassColor")));
    QTimer::singleShot(0, &window, [&] {
        auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
        if (!dialog) { return; }
        dialog->findChild<QSpinBox*>(QStringLiteral("classColorId"))->setValue(1);
        dialog->findChild<QLineEdit*>(QStringLiteral("classColorRgb"))->setText(edited.name());
        dialog->findChild<QDialogButtonBox*>()->button(QDialogButtonBox::Ok)->click();
    });
    window.findChild<QPushButton*>(QStringLiteral("editClassColor"))->click();
    QCOMPARE(pixmap(0).pixelColor(1, 0), edited);
    check_business();
    scene()->undoStack().undo();
    QCOMPARE(pixmap(0).pixelColor(1, 0), before);
    scene()->undoStack().redo();
    QCOMPARE(pixmap(0).pixelColor(1, 0), edited);
    window.transfer_document(saved, SolutionTransfer::SaveAs);
    QTRY_VERIFY(!window.file_busy());
    window.open_document(saved);
    QTRY_VERIFY(!window.file_busy());
    run_and_show(flow, classifier);
    QCOMPARE(pixmap(0).pixelColor(1, 0), edited);
    check_business();
}

void VisualTests::window_previews_and_edits_symbolic_roi()
{
    const auto registry = take(app::make_tool_registry());
    const auto document = take(load_solution(fixture, registry));
    EditorWindow window(document.solution(), registry);
    window.show();
    window.open_document(fixture);
    QTRY_VERIFY(!window.file_busy());
    const auto resource = std::ranges::find(document.solution().resources, image_resource.id, &ResourceDefinition::id);
    QVERIFY(resource != document.solution().resources.end());
    const auto& image_path = std::get<ExternalFileResource>(resource->location).path.path;
    window.open_preview_image(fixture / fs::path{QString::fromStdString(image_path).toStdWString()}, frame_id, false);
    QTRY_VERIFY(!window.file_busy());
    const auto* panel = window.findChild<ImagePanel*>();
    QVERIFY(panel && panel->frame() && panel->frame()->format().order == ChannelOrder::BGR);
    window.open_preview_resource(image_resource, frame_id, true);
    QTRY_VERIFY(!window.file_busy());
    QVERIFY(panel->frame() && panel->frame()->format().order == ChannelOrder::Mono && panel->isVisible());
    auto* view = window.findChild<QGraphicsView*>(QStringLiteral("workflowCanvas"));
    QVERIFY(view);
    auto* scene = qobject_cast<ControlScene*>(view->scene());
    QVERIFY(scene && scene->select_workflow(workflow_id) && scene->reveal_node(blob_id));
    auto* preview = window.findChild<QAction*>(QStringLiteral("previewSelectedRoi"));
    QVERIFY(preview && preview->isEnabled());
    preview->trigger();
    QTRY_VERIFY(!window.file_busy());
    QVERIFY(window.statusBar()->currentMessage().startsWith(QStringLiteral("ROI contains 6 pixels")));
    const auto items = panel->findChild<ImageView*>()->scene()->items();
    QVERIFY(std::ranges::any_of(items, [](const QGraphicsItem* item) {
        const auto* bitmap = dynamic_cast<const QGraphicsPixmapItem*>(item);
        return bitmap && !bitmap->pixmap().isNull() && qAlpha(bitmap->pixmap().toImage().pixel(4, 3)) > 0
            && qAlpha(bitmap->pixmap().toImage().pixel(5, 4)) == 0;
    }));
    QVERIFY(scene->undoStack().isClean());

    const auto before = region(window.draft(), blob_id);
    QTRY_VERIFY(window.findChild<QPushButton*>(QStringLiteral("editRegion")));
    auto* edit = window.findChild<QPushButton*>(QStringLiteral("editRegion"));
    QVERIFY(apply_roi_edit(*edit, [](QDialog& dialog) {
        auto* correction = dialog.findChild<QLineEdit*>(QStringLiteral("roiCorrectionX"));
        if (!correction) { return false; }
        correction->setText(QStringLiteral("2"));
        return true;
    }));
    QVERIFY(scene->undoStack().canUndo());
    const auto& updated = region(window.draft(), blob_id);
    QVERIFY(updated.id == before.id && updated.exclusions == before.exclusions);
    const auto& inherited = std::get<InheritedRegion>(updated.source);
    QVERIFY(inherited.node == threshold_id && inherited.output == key<OutputId>("effective_roi"));
    QCOMPARE(inherited.transform->matrix[2], 2.0);
    scene->undoStack().undo();
    QVERIFY(region(window.draft(), blob_id) == before && scene->undoStack().isClean());
    scene->undoStack().redo();
    QCOMPARE(std::get<InheritedRegion>(region(window.draft(), blob_id).source).transform->matrix[2], 2.0);
}

void VisualTests::window_displays_images_from_the_selected_run()
{
    const auto registry = take(app::make_tool_registry());
    const auto document = take(load_solution(fixture, registry));
    EditorWindow window(document.solution(), registry);
    window.show();
    window.open_document(fixture);
    QTRY_VERIFY(!window.file_busy());

    auto* canvas = window.findChild<QGraphicsView*>(QStringLiteral("workflowCanvas"));
    QVERIFY(canvas);
    auto* scene = qobject_cast<ControlScene*>(canvas->scene());
    QVERIFY(scene && scene->select_workflow(workflow_id));
    auto* start = window.findChild<QAction*>(QStringLiteral("runWorkflow"));
    auto* dock = window.findChild<QDockWidget*>(QStringLiteral("runDock"));
    auto* run_panel = window.findChild<RunPanel*>();
    auto* images = window.findChild<ImagePanel*>();
    QVERIFY(start && start->isEnabled() && dock && run_panel && images);
    dock->show();
    auto* status = run_panel->findChild<QLabel*>(QStringLiteral("runStatus"));
    auto* completion = run_panel->findChild<QLabel*>(QStringLiteral("runCompletion"));
    auto* cleanup = run_panel->findChild<QLabel*>(QStringLiteral("runCleanup"));
    auto* judgement = run_panel->findChild<QLabel*>(QStringLiteral("runJudgement"));
    auto* nodes = run_panel->findChild<QTreeWidget*>(QStringLiteral("runNodes"));
    auto* outputs = run_panel->findChild<QComboBox*>(QStringLiteral("runOutputs"));
    auto* show_image = run_panel->findChild<QPushButton*>(QStringLiteral("showRunImage"));
    auto* provenance = images->findChild<QLabel*>(QStringLiteral("imageProvenance"));
    auto* view = images->findChild<ImageView*>();
    QVERIFY(status && completion && cleanup && judgement && nodes && outputs && show_image && provenance && view);

    start->trigger();
    QTRY_COMPARE_WITH_TIMEOUT(cleanup->text(), QStringLiteral("Cleanup: Quiescent"), 10000);
    QCOMPARE(status->text(), QStringLiteral("Status: Succeeded"));
    QCOMPARE(completion->text(), QStringLiteral("Logical completion: Complete"));
    QVERIFY(dock->isVisible());
    const auto run = run_panel->selected_run();
    QVERIFY(run && run->identity().workflow == workflow_id);
    const auto progress = take(run->inspect());
    const auto binary = key<OutputId>("binary");
    const auto source = run_result(*run, progress, binary_source_id);
    const auto* expected_image = std::get<DataValue>(source.output(binary)->content).as_image();
    QVERIFY(expected_image);

    QVERIFY(select_run_node(*nodes, blob_id));
    const auto selected_blob = run_panel->selected_invocation();
    QVERIFY(selected_blob && selected_blob->node == blob_id);
    outputs->setCurrentIndex(outputs->findText(QStringLiteral("components")));
    QVERIFY(show_image->isEnabled());
    show_image->click();
    QVERIFY(images->frame() && *images->frame() == expected_image->image && images->isVisible());
    const auto* flow = find_workflow(run->request().snapshot().solution(), workflow_id);
    const auto blob_name = QString::fromStdString(find_node(*flow, blob_id)->name);
    QCOMPARE(provenance->text(), QStringLiteral("Run %1  ·  Snapshot %2  ·  %3")
        .arg(run->identity().run.value()).arg(run->identity().snapshot.snapshot.value()).arg(blob_name));
    const auto blob_items = view->scene()->items();
    QCOMPARE(std::ranges::count_if(blob_items, [](const QGraphicsItem* item) {
        const auto* path = dynamic_cast<const QGraphicsPathItem*>(item);
        return path && !path->path().isEmpty();
    }), 1);
    QVERIFY(std::ranges::any_of(blob_items, [](const QGraphicsItem* item) {
        const auto* path = dynamic_cast<const QGraphicsPathItem*>(item);
        return path && path->path().boundingRect() == QRectF(3.5, 2.5, 3, 3);
    }));
    QCOMPARE(judgement->text(), QStringLiteral("Judgement: Not evaluated"));

    QVERIFY(select_run_node(*nodes, threshold_id));
    outputs->setCurrentIndex(outputs->findText(QStringLiteral("binary")));
    QVERIFY(show_image->isEnabled());
    show_image->click();
    const auto threshold = run_result(*run, progress, threshold_id);
    const auto* threshold_image = std::get<DataValue>(threshold.output(binary)->content).as_image();
    QVERIFY(threshold_image && images->frame() && *images->frame() == threshold_image->image);
    const auto threshold_items = view->scene()->items();
    QVERIFY(std::ranges::any_of(threshold_items, [](const QGraphicsItem* item) {
        const auto* path = dynamic_cast<const QGraphicsPathItem*>(item);
        return path && !path->path().isEmpty();
    }));
    QVERIFY(std::ranges::any_of(threshold_items, [](const QGraphicsItem* item) {
        const auto* mask = dynamic_cast<const QGraphicsPixmapItem*>(item);
        if (!mask || !mask->pixmap().hasAlphaChannel()) { return false; }
        const auto pixels = mask->pixmap().toImage();
        return pixels.width() > 8 && pixels.height() > 8
            && qAlpha(pixels.pixel(4, 4)) > 0 && qAlpha(pixels.pixel(8, 8)) == 0;
    }));

    QVERIFY(select_run_node(*nodes, judge_id));
    QCOMPARE(status->text(), QStringLiteral("Status: Succeeded"));
    QCOMPARE(judgement->text(), QStringLiteral("Judgement: OK"));
    QVERIFY(!show_image->isEnabled());
    QVERIFY(images->frame() && *images->frame() == threshold_image->image);
    QVERIFY(scene->undoStack().isClean());
}

void VisualTests::window_displays_blob_from_one_time_debug_image_data()
{
    QTest::addColumn<bool>("in_group");
    QTest::newRow("standalone node") << false;
    QTest::newRow("Group public image") << true;
}

void VisualTests::window_displays_blob_from_one_time_debug_image()
{
    QFETCH(bool, in_group);
    const auto group_id = id<NodeId>("000000001306");
    const auto binary = key<InputId>("binary");
    const auto registry = take(app::make_tool_registry());
    const auto document = take(load_solution(fixture, registry));
    EditorWindow window(document.solution(), registry);
    window.show();
    window.open_document(fixture);
    QTRY_VERIFY(!window.file_busy());
    auto* canvas = window.findChild<QGraphicsView*>(QStringLiteral("workflowCanvas"));
    QVERIFY(canvas);
    auto* scene = qobject_cast<ControlScene*>(canvas->scene());
    QVERIFY(scene && scene->select_workflow(workflow_id));
    QVERIFY(scene->edit_draft(QStringLiteral("Prepare isolated Blob debug"), [&](Solution& draft) -> Result<std::monostate> {
        auto workflow = std::ranges::find(draft.workflows, workflow_id, &Workflow::id);
        auto blob = std::ranges::find(workflow->nodes, blob_id, &Node::id);
        std::erase_if(blob->bindings, [](const Binding& item) { return item.target == BindingTarget{roi_id}; });
        if (in_group) {
            auto child = *blob;
            auto input = std::ranges::find(child.bindings, BindingTarget{binary}, &Binding::target);
            input->sources = {ScopedInputReference{workflow_id, group_id, binary, {}}};
            const auto* tool = registry.find_descriptor(std::get<ToolConfiguration>(child.configuration).type);
            GroupConfiguration group{{key<SchemaId>("test.ui.blob_group"), 1, tool->inputs}, {child.id}};
            workflow->nodes = {{group_id, "Blob Group", std::move(group)}, std::move(child)};
            workflow->entries = {group_id};
            workflow->containment = {{group_id, blob_id}};
            workflow->control_links.clear();
            workflow->outputs.clear();
            workflow->interface.outputs.clear();
            std::erase_if(draft.layouts, [&](const auto& layout) { return layout.workflow == workflow_id; });
        }
        return std::monostate{};
    }));
    QVERIFY(scene->reveal_node(in_group ? group_id : blob_id));
    const int edit_index = scene->undoStack().index();

    QTemporaryDir temporary;
    QVERIFY(temporary.isValid());
    const auto file = temporary.filePath(QStringLiteral("debug_binary.png"));
    QImage pixels(9, 9, QImage::Format_Grayscale8);
    pixels.fill(0);
    pixels.scanLine(1)[1] = 255;
    pixels.scanLine(1)[2] = 255;
    pixels.scanLine(2)[1] = 255;
    pixels.scanLine(2)[2] = 255;
    QVERIFY(pixels.save(file));

    auto* start = window.findChild<QAction*>(QStringLiteral("debugSelectedNode"));
    auto* run_panel = window.findChild<RunPanel*>();
    auto* images = window.findChild<ImagePanel*>();
    QVERIFY(start && start->isEnabled() && run_panel && images);
    auto* cleanup = run_panel->findChild<QLabel*>(QStringLiteral("runCleanup"));
    auto* show_image = run_panel->findChild<QPushButton*>(QStringLiteral("showRunImage"));
    QVERIFY(cleanup && show_image);
    bool accepted = false;
    QTimer dialog_action;
    dialog_action.setSingleShot(true);
    QObject::connect(&dialog_action, &QTimer::timeout, &window, [&] {
        auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
        if (!dialog) { return; }
        if (dialog->objectName() == QStringLiteral("runInputsDialog")) {
            auto* path = dialog->findChild<QLineEdit*>(QStringLiteral("runInputFile.binary"));
            auto* frame = dialog->findChild<QComboBox*>(QStringLiteral("runInputFrame.binary"));
            auto* buttons = dialog->findChild<QDialogButtonBox*>(QStringLiteral("runInputButtons"));
            const int frame_index = frame ? frame->findText(QString::fromStdString(std::string(frame_id.text()))) : -1;
            if (path && buttons && frame_index >= 0) {
                path->setText(file);
                frame->setCurrentIndex(frame_index);
                buttons->button(QDialogButtonBox::Ok)->click();
                accepted = dialog->result() == QDialog::Accepted;
            }
        }
        if (!accepted) { dialog->reject(); }
    });
    dialog_action.start(0);
    start->trigger();
    QVERIFY(accepted);
    QTRY_COMPARE_WITH_TIMEOUT(cleanup->text(), QStringLiteral("Cleanup: Quiescent"), 10000);
    const auto debug = run_panel->selected_run();
    QVERIFY(debug && debug->request().debug_state() == DebugStatePolicy::Isolated);
    const auto progress = take(debug->inspect());
    QCOMPARE(progress.status, ExecutionStatus::Succeeded);
    if (in_group) {
        QVERIFY(progress.call_order == (std::vector<NodeId>{group_id, blob_id}));
        QVERIFY(select_run_node(*run_panel->findChild<QTreeWidget*>(QStringLiteral("runNodes")), blob_id));
    } else {
        QVERIFY(progress.call_order == std::vector<NodeId>{blob_id});
    }
    const auto* supplied = debug->request().input(binary);
    QVERIFY(supplied && supplied->origin == InputOrigin::Provided && supplied->value.as_image());
    const auto result = run_result(*debug, progress, blob_id);
    const auto& area = std::get<DataValue>(result.output(key<OutputId>("total_area_pixels"))->content);
    QCOMPARE(*area.as_int64(), 4);

    QVERIFY(show_image->isEnabled());
    show_image->click();
    QVERIFY(images->frame() && *images->frame() == supplied->value.as_image()->image);
    if (in_group) {
        const auto* label = images->findChild<QLabel*>(QStringLiteral("imageProvenance"));
        QVERIFY(label && label->text().contains(QStringLiteral("Blob Group · Scope"))
            && label->text().contains(QStringLiteral("Invocation")));
    }
    QCOMPARE(scene->undoStack().index(), edit_index);
    const auto* blob = find_node(*find_workflow(window.draft(), workflow_id), blob_id);
    const auto binding = std::ranges::find(blob->bindings, BindingTarget{binary}, &Binding::target);
    QVERIFY(binding != blob->bindings.end());
    if (in_group) {
        const auto* upstream = std::get_if<ScopedInputReference>(&binding->sources.front());
        QVERIFY(upstream && upstream->group == group_id && upstream->input == binary);
    } else {
        const auto* upstream = std::get_if<OutputReference>(&binding->sources.front());
        QVERIFY(upstream && upstream->node == binary_source_id);
    }
}

} // namespace
} // namespace visionpro::ui

QTEST_MAIN(visionpro::ui::VisualTests)
#include "visual_tests.moc"
