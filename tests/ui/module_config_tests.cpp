#include "condition_detection.hpp"
#include "control_scene.hpp"
#include "editor_inspector.hpp"
#include "editor_window.hpp"
#include "empty_solution.hpp"
#include "formatting.hpp"
#include "image_source_fields.hpp"
#include "module_config.hpp"
#include "module_preview.hpp"
#include "parameter_transfer.hpp"
#include "production_tool_catalog.hpp"
#include "run_image.hpp"
#include "vision/blob_analysis_registration.hpp"
#include "vision/descriptor_fields.hpp"
#include "vision/threshold.hpp"
#include "visual_preview.hpp"
#include "workspace_style.hpp"

#include <visionpro/core/id_factory.hpp>
#include <visionpro/infrastructure/region_text.hpp>
#include <visionpro/infrastructure/solution_file.hpp>
#include <visionpro/workflow/validation.hpp>
#include <QComboBox>
#include <QAction>
#include <QApplication>
#include <QFontDatabase>
#include <QCheckBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDir>
#include <QGraphicsView>
#include <QPointer>
#include <QScrollArea>
#include <QScrollBar>
#include <QSettings>
#include <QSlider>
#include <QToolButton>
#include <QTreeWidget>
#include <QCryptographicHash>
#include <QFile>
#include <QImage>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QSignalSpy>
#include <QSpinBox>
#include <QTabBar>
#include <QTemporaryDir>
#include <QTest>
#include <QUndoStack>

#include <algorithm>
#include <array>
#include <chrono>
#include <filesystem>
#include <limits>
#include <memory>
#include <stdexcept>

namespace visionpro::ui {
namespace {
using namespace core;
using namespace workflow;

template<class T> T take(Result<T> result)
{
    if (const auto* issue = std::get_if<Diagnostic>(&result)) { throw std::runtime_error(issue->message); }
    return std::get<T>(std::move(result));
}

ToolRegistry automatic_tools()
{
    namespace fields = tools::vision::descriptor_fields;
    struct NoExecution final : ToolInstanceFactory {
        Result<std::shared_ptr<ToolInstance>> create(const ToolExecutionConfiguration&) override
        { throw std::logic_error("Editing a module should not execute it"); }
    };
    auto filter = fields::descriptor("test.filter", "Filter");
    filter.inputs.push_back(fields::input("pixels", DataType::image(), {BindingSourceKind::RunOutput}, fields::pixels));
    filter.outputs.push_back(fields::output("negative", DataType::image(), fields::pixels));
    filter.image_geometry = ImageGeometry{source_key<InputId>("pixels"), {source_key<OutputId>("negative")}};
    filter.image_formats = {{PixelDepth::UInt8, ChannelOrder::BGR}, {PixelDepth::UInt8, ChannelOrder::RGB}};
    for (const auto name : {"gaussian_kernel", "other_kernel"}) {
        auto field = fields::subscribable_parameter(name, DataType::integer());
        field.required = false;
        field.default_value = ConfigValue::integer(5);
        field.constraints.integer_range = IntegerRange{1, 20};
        filter.parameters.push_back(std::move(field));
    }
    auto logic = fields::descriptor("test.logic", "Logic");
    logic.outputs.push_back(fields::output("count", DataType::integer()));
    auto optional = fields::descriptor("test.optional_camera", "Optional camera");
    optional.inputs.push_back(fields::input("exposure", DataType::optional(DataType::image()),
        {BindingSourceKind::PublicInput}, fields::pixels));
    optional.outputs = logic.outputs;
    optional.image_formats = {fields::mono8};
    auto conditional = fields::descriptor("test.switch", "Switch");
    auto publish = fields::fixed_parameter("publish", DataType::boolean());
    publish.structural = true;
    publish.required = false;
    publish.default_value = ConfigValue::boolean(false);
    conditional.parameters.push_back(publish);
    conditional.outputs.push_back(fields::output("map", DataType::raster_mask(), fields::pixels));
    conditional.specialize = [](ToolDescriptor& selected, std::span<const FixedToolParameter> fixed,
        std::span<const ToolResourceBinding>) {
        if (fixed.empty() || !*fixed.front().value.as_bool()) { selected.outputs.clear(); }
    };
    auto adaptive = fields::descriptor("test.adaptive", "Adaptive filter");
    adaptive.outputs.push_back(fields::output("map", DataType::raster_mask(), fields::pixels));
    auto automatic = fields::fixed_parameter("automatic", DataType::boolean());
    automatic.structural = true;
    automatic.required = false;
    automatic.default_value = ConfigValue::boolean(false);
    automatic.role = ParameterRole::Algorithm;
    adaptive.parameters.push_back(automatic);
    for (const auto name : {"gain", "offset", "limit", "quality"}) {
        auto field = fields::subscribable_parameter(name, DataType::integer());
        field.role = ParameterRole::Algorithm;
        field.constraints.integer_range = IntegerRange{1, 20};
        field.required = field.id.text() == "gain";
        if (!field.required) { field.default_value = ConfigValue::integer(5); }
        adaptive.parameters.push_back(std::move(field));
    }
    adaptive.specialize = [](ToolDescriptor& selected, std::span<const FixedToolParameter> fixed,
        std::span<const ToolResourceBinding>) {
        const bool enabled = !fixed.empty() && *fixed.front().value.as_bool();
        for (auto& field : selected.parameters) {
            if (field.id.text() == "gain") {
                field.required = false;
                field.default_value = ConfigValue::integer(5);
            } else if (field.id.text() == "offset" || (field.id.text() == "limit" && !enabled)) {
                field.required = true;
                field.default_value.reset();
            } else if (field.id.text() == "quality") {
                field.role = ParameterRole::Judgement;
            }
        }
    };
    auto dormant = fields::descriptor("test.dormant", "Dormant algorithm");
    dormant.parameters.push_back(automatic);
    dormant.outputs = adaptive.outputs;
    dormant.specialize = [](ToolDescriptor& selected, std::span<const FixedToolParameter>, std::span<const ToolResourceBinding>) {
        selected.parameters.clear();
    };
    auto measure = tools::vision::blob_analysis_descriptor();
    measure.id = source_key<ToolTypeId>("test.measurement");
    const auto stencil = source_key<SchemaId>("stencil");
    std::ranges::find(measure.resources, *measure.region_inputs->mask_resource, &ResourceRequirement::slot)->slot = stencil;
    measure.region_inputs->mask_resource = stencil;
    auto segment = tools::vision::threshold_descriptor();
    segment.id = source_key<ToolTypeId>("test.segmentation");
    const std::array registrations{
        ToolRegistration{filter, {filter.schema.id, 1, 1}, std::make_shared<NoExecution>()},
        ToolRegistration{logic, {logic.schema.id, 1, 1}, std::make_shared<NoExecution>()},
        ToolRegistration{optional, {optional.schema.id, 1, 1}, std::make_shared<NoExecution>()},
        ToolRegistration{conditional, {conditional.schema.id, 1, 1}, std::make_shared<NoExecution>()},
        ToolRegistration{adaptive, {adaptive.schema.id, 1, 1}, std::make_shared<NoExecution>()},
        ToolRegistration{dormant, {dormant.schema.id, 1, 1}, std::make_shared<NoExecution>()},
        tools::vision::threshold_registration(std::move(segment)),
        tools::vision::blob_analysis_registration(std::move(measure))};
    return take(ToolRegistry::create(registrations));
}

struct Fixture {
    ToolRegistry tools = take(app::make_production_tool_registry());
    Solution initial = take(make_empty_solution("Module configuration"));
    WorkflowId flow = initial.workflows.front().id;
    ControlGraphModel model{initial, flow, tools};
    ControlScene scene{model};
    EditorInspector inspector{model, scene, tools};
    NodeId add(std::string_view type)
    {
        if (!scene.add_tool(source_key<ToolTypeId>(type), {0, 0})) { throw std::runtime_error("Cannot add module"); }
        return scene.selected_nodes().front();
    }
    const Node& node(NodeId id) const { return *find_node(model.draft().workflows.front(), id); }
    QTabBar* open(NodeId id)
    {
        inspector.enable_module_preview();
        inspector.resize(1060, 640);
        inspector.pin(NodeTarget{flow, id});
        inspector.show();
        QCoreApplication::processEvents();
        return inspector.findChild<QTabBar*>("moduleConfigTabs");
    }
    template<class W> W* active(const char* name, const QString& key = {}) const
    {
        for (auto* field : inspector.findChildren<W*>(QString::fromLatin1(name))) {
            if (field->isVisible() && (key.isEmpty() || field->property("bindingTarget") == key)) { return field; }
        }
        return nullptr;
    }
};

struct TransferFixture {
    ToolRegistry tools = take(app::make_production_tool_registry());
    Solution draft = take(make_empty_solution("Parameter transfer"));
    Workflow& flow = draft.workflows.front();
    Node source;
    Node& target;

    explicit TransferFixture(std::string_view type, std::uint32_t version = 1)
        : source{take(IdFactory::generate<NodeId>()), "Source", ToolConfiguration{source_key<ToolTypeId>(type), version}},
          target(flow.nodes.emplace_back(Node{take(IdFactory::generate<NodeId>()), "Target", source.configuration}))
    {
        flow.entries = {target.id};
    }

    std::optional<ParameterPaste> plan() const
    {
        const auto snapshot = capture_parameters(source, tools);
        return snapshot ? plan_parameter_paste(*snapshot, target, tools) : std::nullopt;
    }
};

RegionDefinition set_file_roi(Solution& draft, Node& node, const SchemaId& slot, const ResourceReference& mask)
{
    const auto frame = default_image_frame(draft, node);
    constexpr auto unit = MeasurementUnit::Pixel;
    draft.resources.push_back({mask.id, "Mask PNG", ResourceKind::Mask, ExternalFileResource{
        {PathBase::SolutionDirectory, "mask.png", {}}, ResourceReadPolicy::PerInvocation, {}, {}}});
    node.resources.push_back({slot, mask});
    const MaskConfig shape{mask, frame, 2, 2, tools::vision::descriptor_fields::mono8,
        {frame, 2, 2, {}, MaskSampling::None}, {}};
    RegionDefinition region{take(IdFactory::generate<RegionId>()), frame, unit, RegionPrimitive{frame, unit, shape}, {}};
    set_source_value(node, "roi", ConfigValue::some(take(ConfigValue::region2d(region))));
    return region;
}
} // namespace

class ModuleConfigTests final : public QObject {
    Q_OBJECT
private slots:
    void initTestCase()
    {
        if (const auto font = qEnvironmentVariable("VISIONPRO_CAPTURE_FONT"); !font.isEmpty()) {
            QVERIFY(QFontDatabase::addApplicationFont(font) >= 0);
            qApp->setFont(workspace_font());
        }
    }

    void image_source_window()
    {
        auto solution = take(make_empty_solution("图像源"));
        const auto variable = take(IdFactory::generate<VariableId>());
        solution.variables.push_back({variable, "图像编号", DataType::integer(), ConfigValue::integer(41)});
        solution.variables.push_back({take(IdFactory::generate<VariableId>()), "无关文本", DataType::string(), take(ConfigValue::string(""))});
        QTemporaryDir files;
        QSettings local(files.filePath("window.ini"), QSettings::IniFormat);
        EditorWindow window(std::move(solution),take(app::make_production_tool_registry()),nullptr,&local);
        window.show();
        QVERIFY(QTest::qWaitForWindowExposed(&window));
        auto* canvas = window.findChild<QGraphicsView*>("workflowCanvas");
        QVERIFY(canvas);
        auto& scene = dynamic_cast<ControlScene&>(*canvas->scene());
        QVERIFY(scene.add_tool(source_key<ToolTypeId>("visionpro.image.source"),{150,130}));
        const auto source = scene.selected_nodes().front();
        const auto node = [&]() -> const Node& { return *find_node(window.draft().workflows.front(),source); };
        auto* open = window.findChild<QAction*>("showProperties");
        QVERIFY(open && open->isEnabled());
        open->trigger();
        auto* pane = window.findChild<QDialog*>("propertiesDialog");
        QTRY_VERIFY(pane && pane->isVisible() && !pane->isModal());
        auto* original = pane;
        open->trigger();
        QCOMPARE(original,window.findChild<QDialog*>("propertiesDialog"));
        QCOMPARE(pane->width(),400);
        QVERIFY(pane->windowFlags().testFlag(Qt::FramelessWindowHint));
        QVERIFY(pane->findChild<QToolButton*>("sourceClose")->isVisible());
        QVERIFY(pane->findChild<QToolButton*>("sourceHelp")->isVisible());
        QVERIFY(!pane->findChild<QDialogButtonBox*>()->isVisible());
        QVERIFY(!pane->findChild<QTabBar*>("moduleConfigTabs")->isVisible());
        QVERIFY(!pane->findChild<QWidget*>("modulePreview")->isVisible());
        QVERIFY(!pane->findChild<QPushButton*>("debugConfiguredNode")->isVisible());
        const auto check = [pane](const char* name) { return pane->findChild<QCheckBox*>(name); };
        const auto field = [pane](const char* name) { return pane->findChild<QLineEdit*>(name); };
        const auto capture = [](QWidget* widget, const QString& name) {
            const auto path = qEnvironmentVariable("VISIONPRO_SOURCE_CAPTURE_DIR");
            if (path.isEmpty()) { return true; }
            const QPointer guard(widget);
            QCoreApplication::processEvents();
            return guard && QDir().mkpath(path) && widget->grab().save(QDir(path).filePath(name+".png"));
        };
        const auto sourceChoice = [pane](const char* key, const char* id) {
            auto* combo = pane->findChild<QComboBox*>(key);
            if (!combo || !combo->isVisible()) { return false; }
            const auto i = combo->findData(QString::fromLatin1(id));
            if (i < 0) { return false; }
            combo->setCurrentIndex(i);
            emit combo->activated(i);
            return true;
        };
        QTRY_VERIFY(field("source_cache_size"));
        QCOMPARE(field("source_cache_size")->text(),"0");
        QCOMPARE(field("source_sn_initial")->text(),"1");
        QVERIFY(check("source_auto_next")->isChecked());
        QVERIFY(check("source_show_name")->isChecked());
        QVERIFY(!check("source_stop_at_end")->isChecked());
        QVERIFY(!check("source_embed_images")->isChecked());
        QVERIFY(!check("source_output_mono8"));
        QCOMPARE(pane->findChild<QComboBox*>("source_decode_mode")->count(),2);
        auto* scroll = pane->findChild<QScrollArea*>();
        QVERIFY(scroll && scroll->findChild<QWidget*>("imageSourceForm"));
        QTRY_COMPARE(scroll->horizontalScrollBar()->maximum(),0);
        const auto localHeight = pane->height();
        QVERIFY(capture(pane,"parameters-local"));
        auto* cache = field("source_cache_size");
        QTest::mouseClick(cache,Qt::LeftButton);
        auto* slider = cache->findChild<QSlider*>("sourceNumberSlider");
        QTRY_VERIFY(slider && slider->isVisible());
        QCOMPARE(slider->maximum(),5);
        const int before = scene.undoStack().index();
        QTest::mousePress(slider,Qt::LeftButton,{},QPoint(6,10));
        slider->setValue(2);
        slider->setValue(4);
        QCOMPARE(*source_value(node(),"cache_size")->as_int64(),4);
        QTest::mouseRelease(slider,Qt::LeftButton,{},QPoint(slider->width()-4,10));
        QCOMPARE(scene.undoStack().index(),before+1);
        scene.undoStack().undo();
        QTRY_COMPARE(field("source_cache_size")->text(),"0");
        cache = field("source_cache_size");
        QTest::mouseClick(cache,Qt::LeftButton);
        QTRY_VERIFY(cache->findChild<QWidget*>("sourceNumberPopup")->isVisible());
        QVERIFY(capture(cache->findChild<QWidget*>("sourceNumberPopup"),"parameters-slider"));
        QTest::keyClick(cache,Qt::Key_Escape);
        QVERIFY(!cache->findChild<QWidget*>("sourceNumberPopup")->isVisible());
        QVERIFY(pane->isVisible());
        auto* sn = field("source_sn_initial");
        sn->setFocus();
        sn->selectAll();
        QTest::keyClicks(sn,"9223372036854775807");
        QCOMPARE(*source_value(node(),"sn_initial")->as_int64(),std::numeric_limits<std::int64_t>::max());
        QTest::keyClicks(sn,"0");
        QTest::keyClick(sn,Qt::Key_Return);
        QCOMPARE(sn->text(),"9223372036854775807");
        QCOMPARE(*source_value(node(),"sn_initial")->as_int64(),std::numeric_limits<std::int64_t>::max());

        auto* subscribe = pane->findChild<QPushButton*>("editBinding");
        QVERIFY(subscribe && subscribe->isVisible());
        subscribe->click();
        auto* pending = field("source_sn_subscription");
        QVERIFY(pending && pending->isReadOnly() && pending->isVisible());
        QCOMPARE(*source_value(node(),"sn_initial")->as_int64(),std::numeric_limits<std::int64_t>::max());
        auto* chain = pending->findChild<QAction*>("sourceChooseReference");
        QVERIFY(chain);
        chain->trigger();
        auto picker = [pane]() -> QDialog* {
            for (auto* dialog : pane->findChildren<QDialog*>("sourceSubscription")) {
                if (dialog->isVisible()) { return dialog; }
            }
            return nullptr;
        };
        QTRY_VERIFY(picker());
        if (auto* expand = picker()->findChild<QToolButton*>("sourceSubscriptionExpand")) { expand->click(); }
        QTRY_VERIFY(picker() && picker()->findChild<QCheckBox*>("sourceSubscriptionDefault"));
        auto* tree = picker()->findChild<QTreeWidget*>("bindingResultTree");
        QVERIFY(tree && tree->topLevelItem(0)->text(0) == tr("无"));
        QVERIFY(capture(pane,"parameters-selecting"));
        QVERIFY(capture(picker(),"parameters-subscription"));
        tree->expandAll();
        const auto flags = Qt::MatchContains|Qt::MatchRecursive;
        QVERIFY(tree->findItems(tr("无关文本"),flags).empty());
        const auto items = tree->findItems(tr("图像编号"),flags);
        QCOMPARE(items.size(),1);
        tree->setCurrentItem(items.front());
        QTest::keyClick(tree,Qt::Key_Return);
        QTRY_VERIFY(field("source_sn_subscription") && !field("source_sn_subscription")->text().isEmpty());
        QVERIFY(field("source_sn_subscription")->isReadOnly());
        const auto binding = std::ranges::find(node().bindings,BindingTarget{source_key<ParameterId>("sn_subscription")},&Binding::target);
        QVERIFY(binding != node().bindings.end());
        QCOMPARE(std::get<GlobalReference>(binding->sources.front()).variable,variable);
        QCOMPARE(binding->conversion, ConversionKind::WrapOptional);
        scene.undoStack().undo();
        QTRY_VERIFY(field("source_sn_initial"));
        QCOMPARE(field("source_sn_initial")->text(),"9223372036854775807");
        field("source_sn_initial")->selectAll();
        QTest::keyClicks(field("source_sn_initial"),"1");
        QCOMPARE(*source_value(node(),"sn_initial")->as_int64(),1);
        check("source_auto_next")->click();
        QTRY_VERIFY(check("source_stop_at_end") && !check("source_stop_at_end")->isEnabled());
        QVERIFY(sourceChoice("source_decode_mode","RGB24"));
        QTRY_VERIFY(check("source_output_mono8"));
        check("source_subscribe_folder")->click();
        QTRY_VERIFY(field("source_folder_path") && !check("source_embed_images")->isEnabled());
        QVERIFY(!check("source_refresh_thumbnails")->isChecked());
        QVERIFY(!check("source_trigger_flow")->isChecked());
        QVERIFY(pane->findChild<QToolButton*>("sourceBrowseFolder"));
        auto* path = field("source_folder_path");
        path->setFocus();
        QTest::keyClicks(path,"relative/path");
        QTest::keyClick(path,Qt::Key_Return);
        QVERIFY(path->text().isEmpty());
        QVERIFY(!source_value(node(),"folder_path") || source_value(node(),"folder_path")->as_string()->empty());
        QTRY_COMPARE(scroll->horizontalScrollBar()->maximum(),0);
        QVERIFY(capture(pane,"parameters-folder"));
        QVERIFY(sourceChoice("source_source_type","Camera"));
        QTRY_VERIFY(pane->findChild<QComboBox*>("selectNodeResource"));
        QVERIFY(check("source_control_exposure") && !check("source_control_exposure")->isEnabled());
        QVERIFY(!check("source_control_gain")->isEnabled());
        QVERIFY(!pane->findChild<QWidget*>("source_camera_input"));
        QVERIFY(!pane->findChild<QWidget*>("source_mode"));
        QVERIFY(!pane->findChild<QWidget*>("source_timeout_ms"));
        QVERIFY(pane->findChild<QToolButton*>("openSourceCameraManager")->isEnabled());
        QVERIFY(pane->height() < localHeight);
        QVERIFY(capture(pane,"parameters-camera"));
        QVERIFY(sourceChoice("source_source_type","SDK"));
        QTRY_VERIFY(!pane->findChild<QComboBox*>("selectNodeResource"));
        QVERIFY(!pane->findChild<QPushButton*>("createSourceFlowInput"));
        QVERIFY(window.draft().workflows.front().interface.inputs.empty());
        QVERIFY(capture(pane,"parameters-sdk"));
        check("source_stitch")->click();
        QTRY_VERIFY(field("source_stitch_height"));
        QVERIFY(source_value(node(),"stitch_origin"));
        check("source_clear_on_trigger")->click();
        QTRY_VERIFY(field("source_clear_value"));
        check("source_filter_enabled")->click();
        QTRY_VERIFY(field("source_message") && field("source_trigger_text"));
        QVERIFY(field("source_message")->findChild<QAction*>("sourceChooseReference"));
        QVERIFY(field("source_clear_value")->findChild<QAction*>("sourceChooseReference"));
        QVERIFY(capture(pane,"parameters-sdk-expanded"));
        QVERIFY(sourceChoice("source_source_type","Local"));
        QTRY_VERIFY(field("source_folder_path"));
        QCOMPARE(pane->findChild<QComboBox*>("source_decode_mode")->currentData().toString(),"RGB24");
        QVERIFY(!check("source_auto_next")->isChecked());
        QVERIFY(scene.add_tool(source_key<ToolTypeId>("visionpro.image.source"),{420,190}));
        QVERIFY(!scene.selected_nodes().empty() && scene.selected_nodes().front() != source);
        QTRY_VERIFY(field("source_folder_path"));
        pane->findChild<QToolButton*>("sourceClose")->click();
        QVERIFY(!pane->isVisible());
        QVERIFY(source_flag(node(),"subscribe_folder"));
        QVERIFY(scene.reveal_node(source));
        open->trigger();
        QTRY_VERIFY(pane->isVisible());
        QVERIFY(scene.remove_selected_nodes());
        QTRY_VERIFY(!pane->isVisible());
    }

    void production_pages_and_standard_fallback()
    {
        Fixture f;
        struct Expected { const char* type; int pages; bool visual; bool active; };
        const Expected expected[] = {
            {"visionpro.image.source", 1, false}, {"visionpro.image.threshold", 3, true},
            {"visionpro.locate.blob_analysis", 4, true}, {"visionpro.image.output", 4, true},
            {"visionpro.logic.condition_detection", 2}, {"visionpro.logic.branch", 1},
            {"visionpro.logic.condition_branch", 1},
            {"visionpro.logic.format", 2}, {"visionpro.communication.send_data", 2, false, true}};
        for (const auto& entry : expected) {
            const auto id = f.add(entry.type);
            const auto& node = f.node(id);
            auto descriptor = *f.tools.find_descriptor(source_key<ToolTypeId>(entry.type));
            const auto spec = ModuleEditorRegistry::describe(specialize_tool(descriptor, node), node, true);
            QVERIFY2(spec.registered, entry.type);
            QCOMPARE(spec.pages.size(), static_cast<std::size_t>(entry.pages));
            QCOMPARE(spec.image_preview, entry.visual);
            QCOMPARE(spec.active_debug, entry.active);
            QCOMPARE(spec.pages.front().id, ConfigPage::Basic);
            auto* tabs = f.open(id);
            QCOMPARE(tabs->count(), entry.pages);
            QCOMPARE(tabs->isVisible(), entry.pages > 1);
            QCOMPARE(bool(f.inspector.module_preview()), entry.visual);
            if (!is_image_threshold(&node)) { continue; }
            descriptor.id = source_key<ToolTypeId>("example.standard");
            const auto automatic = ModuleEditorRegistry::describe(descriptor, node, true);
            QVERIFY(!automatic.registered);
            const auto* run = automatic.find(ConfigPage::Run);
            QVERIFY(run);
            QVERIFY(automatic.image_preview);
            for (const auto& parameter : descriptor.parameters) {
                int occurrences = 0;
                for (const auto& page : automatic.pages) {
                    for (const auto& section : page.sections) {
                        if (std::ranges::find(section.fields, parameter.id, &FieldPresentation::id) == section.fields.end()) { continue; }
                        ++occurrences;
                        QCOMPARE(page.id, parameter.role == ParameterRole::Region ? ConfigPage::Basic : ConfigPage::Run);
                    }
                }
                QCOMPARE(occurrences, 1);
            }
        }
    }

    void optional_image_preview_ports()
    {
        Fixture f{automatic_tools()};
        const auto id = f.add("test.optional_camera");
        f.open(id);
        QVERIFY(f.inspector.module_preview() && f.inspector.module_preview()->isVisible());
        QVERIFY(f.active<QPushButton>("editBinding", "exposure"));
        const auto* format = f.active<QLabel>("blobInputFormat");
        QVERIFY(format && format->text().contains("Mono8"));
        auto tool = *f.tools.find_descriptor(source_key<ToolTypeId>("test.optional_camera"));
        QVERIFY(preview_image_input(tool) && *preview_image_input(tool) == tool.inputs.front().id);
        auto second = tool.inputs.front();
        second.id = source_key<InputId>("second");
        tool.inputs.push_back(second);
        QVERIFY(has_image_preview(tool) && !preview_image_input(tool));
        QCOMPARE(preview_inputs(tool).size(), 2U);
        const auto spec = ModuleEditorRegistry::describe(tool, f.node(id), true);
        const auto& sections = spec.pages.front().sections;
        const auto group = std::ranges::find(sections, ConfigSection::ImageInput, &ConfigSectionSpec::kind);
        QVERIFY(group != sections.end() && group->inputs.size() == 2);

        // A mask is still consumed, but cannot become the implicit viewing image.
        auto segmenter = tools::vision::threshold_descriptor();
        segmenter.image_geometry.reset();
        const auto pixels = source_key<InputId>("image");
        std::ranges::find(segmenter.inputs, pixels, &InputDescriptor::id)->type = DataType::optional(DataType::image());
        const auto choices = preview_inputs(segmenter);
        QVERIFY(choices.size() == 1 && choices.front().port == pixels);
        QVERIFY(preview_image_input(segmenter) && *preview_image_input(segmenter) == pixels);
        tool.inputs.clear();
        tool.outputs.front().type = DataType::optional(DataType::image());
        QVERIFY(has_image_preview(tool));
        tool.outputs.front().type = DataType::optional(DataType::integer());
        QVERIFY(!has_image_preview(tool));
    }

    void automatic_preview_uses_the_active_descriptor()
    {
        Fixture f{automatic_tools()};
        const auto filter = f.add("test.filter");
        f.open(filter);
        QVERIFY(f.inspector.module_preview() && f.inspector.module_preview()->isVisible());
        QVERIFY(f.active<QPushButton>("editBinding", "pixels"));
        auto* format = f.active<QLabel>("blobInputFormat");
        QVERIFY(format && format->text().contains("BGR8") && format->text().contains("RGB24"));
        QVERIFY(!format->text().contains("Mono8"));
        const auto logic = f.add("test.logic");
        f.open(logic);
        QVERIFY(!f.inspector.module_preview());
        QVERIFY(!f.active<QLabel>("blobInputFormat"));
        const auto conditional = f.add("test.switch");
        f.open(conditional);
        QVERIFY(!f.inspector.module_preview());
        QVERIFY(f.scene.edit_draft("Publish mask", [](Solution& draft) -> Result<std::monostate> {
            set_source_value(draft.workflows.front().nodes.back(), "publish", ConfigValue::boolean(true));
            return std::monostate{};
        }));
        QTRY_VERIFY(f.inspector.module_preview() && f.inspector.module_preview()->isVisible());
        f.scene.undoStack().undo();
        QTRY_VERIFY(!f.inspector.module_preview());
    }

    void transfer_blob_filters_atomically()
    {
        TransferFixture f("visionpro.locate.blob_analysis");
        const auto image = source_key<InputId>("image");
        f.flow.interface.inputs.push_back({image, "Image", DataType::image()});
        f.target.bindings.push_back({image, {ScopedInputReference{f.flow.id, {}, image, {}}}});
        set_source_value(f.source, "low_threshold", ConfigValue::integer(64));
        set_source_value(f.source, "max_results", ConfigValue::integer(8));
        set_source_value(f.source, "area_min", take(ConfigValue::real(12)));
        set_source_value(f.source, "area_max", take(ConfigValue::real(50)));
        set_source_value(f.source, "perimeter_filter_enabled", ConfigValue::boolean(true));
        set_source_value(f.source, "perimeter_min", take(ConfigValue::real(15)));
        set_source_value(f.source, "judge_area_enabled", ConfigValue::boolean(true));
        set_source_value(f.source, "judge_area_min", take(ConfigValue::real(2)));
        set_source_value(f.target, "perimeter_min", take(ConfigValue::real(4)));
        set_source_value(f.target, "judge_area_enabled", ConfigValue::boolean(true));
        set_source_value(f.target, "judge_area_min", take(ConfigValue::real(21)));
        set_source_value(f.target, "judge_area_max", take(ConfigValue::real(28)));
        const auto paste = f.plan();
        QVERIFY(paste && paste->subscriptions.empty());
        take(apply_parameter_paste(*paste, f.draft, f.flow, f.target, f.tools));
        const auto matches = [&](const char* name, ConfigValue expected) {
            const auto* actual = source_value(f.target, name);
            return actual && *actual == expected;
        };
        QVERIFY(matches("low_threshold", ConfigValue::integer(64)));
        QVERIFY(matches("max_results", ConfigValue::integer(8)));
        QVERIFY(matches("area_min", take(ConfigValue::real(12))));
        QVERIFY(matches("area_max", take(ConfigValue::real(50))));
        QVERIFY(!source_flag(f.target, "perimeter_filter_enabled"));
        QVERIFY(matches("perimeter_min", take(ConfigValue::real(4))));
        QVERIFY(source_flag(f.target, "judge_area_enabled"));
        QVERIFY(matches("judge_area_min", take(ConfigValue::real(21))));
        QVERIFY(matches("judge_area_max", take(ConfigValue::real(28))));
        const auto unchanged = f.plan();
        QVERIFY(unchanged && unchanged->changes.empty());

        // The source's upper bound is dynamic. Copying the lower bound alone
        // would exceed the target's manual upper bound. Reject every field.
        const auto upper = source_key<InputId>("range_upper");
        f.flow.interface.inputs.push_back({upper, "Upper", DataType::real()});
        set_source_value(f.source, "low_threshold", ConfigValue::integer(13));
        set_source_value(f.source, "area_min", take(ConfigValue::real(70)));
        const auto max = BindingTarget{source_key<ParameterId>("area_max")};
        std::ranges::find(f.source.bindings, max, &Binding::target)->sources = {ScopedInputReference{f.flow.id, {}, upper, {}}};
        const auto invalid = f.plan();
        QVERIFY(invalid && !invalid->changes.empty());
        const auto result = apply_parameter_paste(*invalid, f.draft, f.flow, f.target, f.tools);
        QVERIFY(std::holds_alternative<Diagnostic>(result));
        QVERIFY(matches("low_threshold", ConfigValue::integer(64)));
        QVERIFY(matches("area_min", take(ConfigValue::real(12))));
        QVERIFY(matches("area_max", take(ConfigValue::real(50))));
    }

    void transfer_condition_manual_limits()
    {
        namespace detection = tools::condition_detection;
        TransferFixture f(detection::tool_id);
        const auto shared = source_key<InputId>("same_id"), real = source_key<InputId>("new_id");
        const auto old = source_key<InputId>("old_id"), ambiguous = source_key<InputId>("ambiguous");
        const std::array source{
            detection::Row{shared, "旧名称", "源注释", IntegerRange{20, 40}},
            detection::Row{old, "间距", {}, RealRange{2.5, 12.25}},
            detection::Row{source_key<InputId>("first"), "重复", {}, IntegerRange{1, 2}},
            detection::Row{source_key<InputId>("second"), "重复", {}, IntegerRange{3, 4}}};
        auto target = std::array{
            detection::Row{real, "间距", "保留", RealRange{0, 30}},
            detection::Row{ambiguous, "重复", {}, IntegerRange{5, 6}},
            detection::Row{shared, "新名称", "目标注释", IntegerRange{1, 90}}};
        set_source_value(f.source, "conditions", take(detection::encode_rows(source)));
        set_source_value(f.target, "conditions", take(detection::encode_rows(target)));
        const auto input = source_key<InputId>("upper");
        f.flow.interface.inputs.push_back({input, "Upper", DataType::integer()});
        const ScopedInputReference bound{f.flow.id, {}, input, {}};
        f.target.bindings.push_back({detection::maximum_input(shared), {bound},
            BindingCardinality::SingleSource, ConversionKind::WrapOptional});
        f.target.bindings.push_back({shared, {bound}, BindingCardinality::SingleSource, ConversionKind::WrapOptional});
        f.target.bindings.push_back({real, {ConfigValue::some(take(ConfigValue::real(3)))}});
        f.target.bindings.push_back({ambiguous, {ConfigValue::some(ConfigValue::integer(6))}});
        const auto lower = source_key<InputId>("lower");
        f.flow.interface.inputs.push_back({lower, "Lower", DataType::real()});
        f.source.bindings.push_back({detection::minimum_input(old), {ScopedInputReference{f.flow.id, {}, lower, {}}},
            BindingCardinality::SingleSource, ConversionKind::WrapOptional});
        const auto paste = f.plan();
        QVERIFY(paste && paste->subscriptions.empty());
        take(apply_parameter_paste(*paste, f.draft, f.flow, f.target, f.tools));
        target[0].range = RealRange{0, 12.25};
        target[2].range = IntegerRange{20, 90};
        const auto* actual = source_value(f.target, "conditions");
        QVERIFY(actual && *actual == take(detection::encode_rows(target)));
        for (const auto& id : {shared, detection::maximum_input(shared)}) {
            const auto it = std::ranges::find(f.target.bindings, BindingTarget{id}, &Binding::target);
            QVERIFY(it != f.target.bindings.end() && it->conversion == ConversionKind::WrapOptional);
            QVERIFY(it->sources == std::vector<BindingSource>{bound});
        }
        // Neither ambiguous names nor same-name rows of a different type match.
        const std::array unmatched{target[1], detection::Row{source_key<InputId>("wrong_type"), "间距", {}, IntegerRange{0, 10}}};
        f.target.bindings.clear();
        set_source_value(f.target, "conditions", take(detection::encode_rows(unmatched)));
        QVERIFY(!f.plan());
    }

    void transfer_format_separators_only()
    {
        namespace fmt = tools::formatting;
        TransferFixture f(fmt::tool_id, fmt::version);
        const fmt::Configuration origin{{fmt::Row{{std::string("源内容")}, fmt::Terminator::LF}}, "|", "[]"};
        const fmt::Subscription values{source_key<InputId>("areas"), fmt::Scalar::Real, true, false, "%.1f"};
        const fmt::Array group{{std::string("面积"), values}, ":", std::uint32_t{2}};
        fmt::Configuration expected{{fmt::Row{{std::string("目标内容"), group}, fmt::Terminator::CRLF}}, ",", "()"};
        set_source_value(f.source, "settings", take(fmt::encode(origin)));
        set_source_value(f.target, "settings", take(fmt::encode(expected)));
        const auto producer = take(IdFactory::generate<NodeId>());
        const OutputReference reference{f.flow.id, producer, source_key<OutputId>("areas"), {}};
        f.target.bindings.push_back({values.id, {reference}});
        const auto paste = f.plan();
        QVERIFY(paste && paste->subscriptions.empty());
        take(apply_parameter_paste(*paste, f.draft, f.flow, f.target, f.tools));
        expected.separator = origin.separator;
        expected.array_separator = origin.array_separator;
        const auto* actual = source_value(f.target, "settings");
        QVERIFY(actual && take(fmt::decode(*actual)) == expected);
        const auto it = std::ranges::find(f.target.bindings, BindingTarget{values.id}, &Binding::target);
        QVERIFY(it != f.target.bindings.end() && it->sources == std::vector<BindingSource>{reference});
    }

    void restore_run_page_preserves_roi_and_undo()
    {
        Fixture f;
        const auto id = f.add("visionpro.image.threshold");
        auto* tabs = f.open(id);
        const auto roi = *source_value(f.node(id), "roi");
        tabs->setCurrentIndex(1);
        auto* low = f.active<QSpinBox>("inlineConstant", "low_threshold");
        QVERIFY(low);
        low->setValue(49);
        QTRY_VERIFY(f.active<QPushButton>("resetParameter", "low_threshold"));
        f.active<QPushButton>("resetParameter", "low_threshold")->click();
        QTRY_VERIFY(!source_value(f.node(id), "low_threshold"));
        f.scene.undoStack().undo();
        QTRY_VERIFY(f.active<QSpinBox>("inlineConstant", "low_threshold")->value() == 49);
        auto* method = f.active<QComboBox>("inlineConstant", "method");
        QVERIFY(method && method->findData("Gaussian") >= 0);
        method->setCurrentIndex(method->findData("Gaussian"));
        method->activated(method->currentIndex());
        QTRY_VERIFY(f.active<QSpinBox>("inlineConstant", "gaussian_kernel"));
        QVERIFY(!f.active<QSpinBox>("inlineConstant", "low_threshold"));
        QCOMPARE(*source_value(f.node(id), "low_threshold")->as_int64(), 49);
        const int before = f.scene.undoStack().index();
        auto* reset = f.active<QPushButton>("resetRunParameters");
        QVERIFY(reset && reset->isEnabled());
        reset->click();
        QTRY_VERIFY(f.active<QSpinBox>("inlineConstant", "low_threshold"));
        QCOMPARE(f.active<QSpinBox>("inlineConstant", "low_threshold")->value(), 128);
        QCOMPARE(tabs->currentIndex(), 1);
        QCOMPARE(f.scene.undoStack().index(), before + 1);
        QVERIFY(roi == *source_value(f.node(id), "roi"));
        f.scene.undoStack().undo();
        QTRY_VERIFY(f.active<QSpinBox>("inlineConstant", "gaussian_kernel"));
        QCOMPARE(*source_value(f.node(id), "low_threshold")->as_int64(), 49);
    }

    void gaussian_step_and_validation_are_shared()
    {
        Fixture f;
        const auto id = f.add("visionpro.image.threshold");
        auto* tabs = f.open(id);
        tabs->setCurrentIndex(1);
        auto* method = f.active<QComboBox>("inlineConstant", "method");
        QVERIFY(method);
        method->setCurrentIndex(method->findData("Gaussian"));
        method->activated(method->currentIndex());
        QTRY_VERIFY(f.active<QSpinBox>("inlineConstant", "gaussian_kernel"));
        auto* kernel = f.active<QSpinBox>("inlineConstant", "gaussian_kernel");
        QCOMPARE(kernel->singleStep(), 2);
        const auto* descriptor = f.tools.find_descriptor(source_key<ToolTypeId>("visionpro.image.threshold"));
        const auto key = source_key<ParameterId>("gaussian_kernel");
        auto next_version = *descriptor;
        ++next_version.config_version;
        QCOMPARE(ModuleEditorRegistry::parameter(next_version, key).editor, FieldEditor::Automatic);
        const auto parameter = std::ranges::find(descriptor->parameters, key, &ParameterDescriptor::id);
        QVERIFY(parameter != descriptor->parameters.end());
        QWidget host;
        auto* box = f.inspector.debug_field(&host, {f.flow, id}, *parameter);
        QVERIFY(box);
        host.show();
        auto* debug = box->findChild<QSpinBox*>();
        QVERIFY(debug);
        QCOMPARE(debug->value(), 5);
        const auto before = f.scene.undoStack().index();
        debug->stepUp();
        QCOMPARE(debug->value(), 7);
        QCOMPARE(f.scene.undoStack().index(), before + 1);
        QCOMPARE(*source_value(f.node(id), "gaussian_kernel")->as_int64(), 7);
        QTRY_VERIFY(f.active<QSpinBox>("inlineConstant", "gaussian_kernel")->value() == 7);
        kernel = f.active<QSpinBox>("inlineConstant", "gaussian_kernel");
        kernel->setValue(6);
        QCOMPARE(f.scene.undoStack().index(), before + 1);
        const auto* error = kernel->parentWidget()->findChild<QLabel*>("constantError");
        QVERIFY(error && error->text().contains(QStringLiteral("奇数")) && error->text().contains("7"));
        QTRY_VERIFY(error->isVisible() && error->height() >= error->heightForWidth(error->width()));
        QCOMPARE(kernel->value(), 6);
        QCOMPARE(*source_value(f.node(id), "gaussian_kernel")->as_int64(), 7);
    }

    void automatic_integer_fields_accept_even_values_in_both_editors()
    {
        Fixture f{automatic_tools()};
        const auto id = f.add("test.filter");
        const auto* tool = f.tools.find_descriptor(source_key<ToolTypeId>("test.filter"));
        QVERIFY(tool && !ModuleEditorRegistry::describe(*tool, f.node(id), true).registered);
        f.open(id)->setCurrentIndex(1);
        const auto before = f.scene.undoStack().index();
        for (const auto& field : tool->parameters) {
            for (const bool debug : {false, true}) {
                QWidget host;
                QSpinBox* spin{};
                if (debug) {
                    auto* box = f.inspector.debug_field(&host, {f.flow, id}, field);
                    QVERIFY(box);
                    host.show();
                    spin = box->findChild<QSpinBox*>();
                } else {
                    spin = f.active<QSpinBox>("inlineConstant", QString::fromUtf8(field.id.text()));
                }
                QVERIFY(spin && spin->isVisible());
                QCOMPARE(spin->singleStep(), 1);
                QCOMPARE(spin->value(), 5);
                spin->stepUp();
                QCOMPARE(f.scene.undoStack().index(), before + 1);
                const auto* value = source_value(f.node(id), field.id.text());
                QVERIFY(value && *value == ConfigValue::integer(6));
                f.scene.undoStack().undo();
                QCoreApplication::processEvents();
                QVERIFY(!source_value(f.node(id), field.id.text()));
            }
        }
        QVERIFY(!f.active<QPushButton>("resetRunParameters"));
        f.active<QSpinBox>("inlineConstant", "gaussian_kernel")->stepUp();
        QTRY_VERIFY(f.active<QPushButton>("resetParameter", "gaussian_kernel"));
        f.active<QPushButton>("resetParameter", "gaussian_kernel")->click();
        QVERIFY(!source_value(f.node(id), "gaussian_kernel"));
    }

    void automatic_region_keeps_the_original_geometry()
    {
        Fixture f{automatic_tools()};
        const auto id = f.add("test.segmentation");
        const auto* stored = source_value(f.node(id), "roi");
        QVERIFY(stored && stored->as_region2d());
        const auto original = *stored;
        auto* tabs = f.open(id);
        QCOMPARE(tabs->currentIndex(), 0);
        QVERIFY(f.inspector.module_preview());
        auto* mode = f.active<QComboBox>("inlineConstant", "roi_mode");
        QVERIFY(mode && mode->findData("Image") >= 0);
        mode->setCurrentIndex(mode->findData("Image"));
        mode->activated(mode->currentIndex());
        QTRY_VERIFY(f.active<QPushButton>("editRegion", "roi"));
        QTRY_COMPARE(f.active<QPushButton>("editRegion", "roi")->accessibleName(), QStringLiteral("绘制屏蔽区"));
        QTRY_VERIFY(f.active<QPushButton>("editBinding", "mask_source"));
        QVERIFY(*source_value(f.node(id), "roi") == original);
        f.scene.undoStack().undo();
        QTRY_VERIFY(!f.active<QPushButton>("editBinding", "mask_source"));
        QVERIFY(*source_value(f.node(id), "roi") == original);
    }

    void automatic_region_obeys_the_declared_frame_and_boundary()
    {
        Fixture f{automatic_tools()};
        auto tool = *f.tools.find_descriptor(source_key<ToolTypeId>("test.segmentation"));
        Node node{take(IdFactory::generate<NodeId>()), "Segment", ToolConfiguration{tool.id, tool.config_version}};
        auto& draft = f.initial;
        const auto fixed = source_key<CoordinateSystemId>("test.fixed");
        const auto roi = std::ranges::find(tool.parameters, tool.region_inputs->region, &ParameterDescriptor::id);
        roi->semantics.coordinate_system = fixed;
        default_image_frame(draft, node);
        take(ModuleEditorRegistry::initialize(draft, node, tool));
        QVERIFY(!source_value(node, "roi"));
        draft.coordinates.push_back({fixed, CoordinateKind::Image, MeasurementUnit::Pixel,
            {0,0}, {1,0}, {0,-1}, Handedness::LeftHanded});
        tool.region_capabilities->boundary_policies = {RegionBoundaryPolicy::Intersect};
        take(ModuleEditorRegistry::initialize(draft, node, tool));
        QVERIFY(!source_value(node, "roi"));
        tool.region_capabilities->boundary_policies.push_back(RegionBoundaryPolicy::Reject);
        take(ModuleEditorRegistry::initialize(draft, node, tool));
        const auto* stored = source_value(node, "roi");
        QVERIFY(stored && stored->as_region2d() && stored->as_region2d()->coordinate_frame == fixed);
    }

    void automatic_region_respects_value_constraints()
    {
        auto tool = tools::vision::threshold_descriptor();
        tool.id = source_key<ToolTypeId>("test.limited");
        const auto roi = std::ranges::find(tool.parameters, tool.region_inputs->region, &ParameterDescriptor::id);
        QVERIFY(roi != tool.parameters.end() && roi->required);
        const auto frame = source_key<CoordinateSystemId>("visionpro.image.pixels");
        constexpr auto unit = MeasurementUnit::Pixel;
        const auto rectangle = take(ConfigValue::region2d({take(IdFactory::generate<RegionId>()), frame, unit,
            RegionPrimitive{frame, unit, AxisAlignedRect{1, 2, 3, 4}}, {}}));
        roi->constraints.allowed_values = {rectangle};
        const std::array registrations{tools::vision::threshold_registration(tool)};
        Fixture f{take(ToolRegistry::create(registrations))};
        const auto id = f.add("test.limited");
        auto node = f.node(id);
        const auto unbound = [&] {
            return std::ranges::find(node.bindings, BindingTarget{roi->id}, &Binding::target) == node.bindings.end();
        };
        // Shape support alone cannot authorize a full image or select a rectangle on the user's behalf.
        QVERIFY(unbound());
        const auto& draft = f.model.draft();
        const auto check = [&] {
            return validate_edited_binding(draft, draft.workflows.front(), node, roi->id, f.tools.descriptors());
        };
        QCOMPARE(std::get<Diagnostic>(check()).code, ErrorCode::MissingRequiredValue);
        set_source_value(node, "roi", rectangle);
        take(check());
        node.bindings.clear();
        auto empty = f.initial;
        empty.coordinates.clear();
        take(ModuleEditorRegistry::initialize(empty, node, tool));
        QVERIFY(unbound() && empty.coordinates.empty());
        roi->required = false;
        roi->default_value = rectangle;
        take(ModuleEditorRegistry::initialize(f.initial, node, tool));
        QVERIFY(unbound());
        QVERIFY(take(validate_parameter_value(*roi, std::nullopt)) == rectangle);

        roi->required = true;
        roi->default_value.reset();
        roi->constraints.allowed_values.clear();
        take(ModuleEditorRegistry::initialize(f.initial, node, tool));
        const auto* stored = source_value(node, "roi");
        QVERIFY(stored && stored->as_region2d());
        QVERIFY(std::holds_alternative<FullImageRegion>(std::get<RegionPrimitive>(stored->as_region2d()->source).geometry));
        QVERIFY(take(validate_parameter_value(*roi, *stored)) == *stored);
        set_source_value(node, "roi", rectangle);
        take(ModuleEditorRegistry::initialize(f.initial, node, tool));
        QVERIFY(source_value(node, "roi") && *source_value(node, "roi") == rectangle);

        // An unspecialized catalog may also describe ports that are inactive in the initial mode.
        node.bindings.clear();
        tool.specialize = [](ToolDescriptor& active, std::span<const FixedToolParameter>, std::span<const ToolResourceBinding>) {
            active.region_inputs.reset();
        };
        take(ModuleEditorRegistry::initialize(f.initial, node, tool));
        QVERIFY(unbound());
    }

    void reset_respects_current_and_restored_modes()
    {
        Fixture f{automatic_tools()};
        const auto id = f.add("test.adaptive");
        QVERIFY(f.scene.edit_draft("Set adaptive parameters", [&](Solution& draft) -> Result<std::monostate> {
            auto& flow = draft.workflows.front();
            flow.entries = {id};
            auto& node = flow.nodes.front();
            set_source_value(node, "automatic", ConfigValue::boolean(true));
            for (const auto name : {"gain", "offset", "limit", "quality"}) {
                set_source_value(node, name, ConfigValue::integer(7));
            }
            return std::monostate{};
        }));
        take(validate_solution(f.model.draft(), f.tools.descriptors()));
        f.open(id)->setCurrentIndex(1);
        QVERIFY(!f.active<QPushButton>("resetParameter", "offset"));
        auto* single = f.active<QPushButton>("resetParameter", "gain");
        QVERIFY(single);
        const auto before = f.scene.undoStack().index();
        single->click();
        QTRY_VERIFY(!f.active<QPushButton>("resetParameter", "gain"));
        auto* gain = f.active<QSpinBox>("inlineConstant", "gain");
        QVERIFY(gain && gain->value() == 5);
        QVERIFY(!source_value(f.node(id), "gain"));
        QVERIFY(source_flag(f.node(id), "automatic"));
        f.scene.undoStack().undo();
        QTRY_VERIFY(f.active<QPushButton>("resetParameter", "gain"));
        auto* reset = f.active<QPushButton>("resetRunParameters");
        QVERIFY(reset && reset->isEnabled());
        reset->click();
        QCOMPARE(f.scene.undoStack().index(), before + 1);
        QVERIFY(!source_value(f.node(id), "gain"));
        QVERIFY(!source_value(f.node(id), "automatic"));
        for (const auto name : {"offset", "limit", "quality"}) {
            const auto* value = source_value(f.node(id), name);
            QVERIFY(value && *value == ConfigValue::integer(7));
        }
        take(validate_solution(f.model.draft(), f.tools.descriptors()));
        f.scene.undoStack().undo();
        QVERIFY(source_value(f.node(id), "gain") && source_flag(f.node(id), "automatic"));
        f.scene.undoStack().redo();
        QVERIFY(!source_value(f.node(id), "gain") && source_value(f.node(id), "limit"));
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const std::filesystem::path path(dir.path().toStdU16String());
        take(infrastructure::write_new_solution(path, f.model.draft()));
        const auto document = take(infrastructure::load_solution(path, f.tools));
        take(validate_solution(document.solution(), f.tools.descriptors()));
        const auto* reopened = find_node(document.solution().workflows.front(), id);
        QVERIFY(reopened && !source_value(*reopened, "automatic") && !source_value(*reopened, "gain"));
        for (const auto name : {"offset", "limit", "quality"}) {
            const auto* value = source_value(*reopened, name);
            QVERIFY(value && *value == ConfigValue::integer(7));
        }
        const auto active = specialize_tool(*f.tools.find_descriptor(source_key<ToolTypeId>("test.adaptive")), *reopened);
        const auto gain_field = std::ranges::find(active.parameters, source_key<ParameterId>("gain"), &ParameterDescriptor::id);
        QVERIFY(gain_field != active.parameters.end() && gain_field->default_value == ConfigValue::integer(5));
    }

    void reset_checks_only_newly_required_parameters()
    {
        Fixture f{automatic_tools()};
        const auto id = f.add("test.adaptive");
        QVERIFY(f.scene.edit_draft("Start incomplete draft", [](Solution& draft) -> Result<std::monostate> {
            auto& node = draft.workflows.front().nodes.front();
            set_source_value(node, "automatic", ConfigValue::boolean(true));
            set_source_value(node, "gain", ConfigValue::integer(7));
            return std::monostate{};
        }));
        f.open(id)->setCurrentIndex(1);
        const auto before = f.scene.undoStack().index();
        QSignalSpy rejected(&f.scene, &ControlScene::edit_failed);
        auto* reset = f.active<QPushButton>("resetRunParameters");
        QVERIFY(reset && reset->isEnabled());
        // Restoring the mode would expose a mandatory limit without a binding.
        reset->click();
        QCOMPARE(rejected.size(), 1);
        QCOMPARE(f.scene.undoStack().index(), before);
        QVERIFY(source_value(f.node(id), "gain") && source_flag(f.node(id), "automatic"));
        // The still-unconfigured offset must not prevent an unrelated single reset.
        auto* single = f.active<QPushButton>("resetParameter", "gain");
        QVERIFY(single);
        single->click();
        QCOMPARE(f.scene.undoStack().index(), before + 1);
        QVERIFY(!source_value(f.node(id), "gain") && source_flag(f.node(id), "automatic"));
    }

    void reset_dormant_algorithm_without_run_page()
    {
        Fixture f{automatic_tools()};
        const auto id = f.add("test.dormant");
        QVERIFY(f.scene.edit_draft("Set hidden parameter", [](Solution& draft) -> Result<std::monostate> {
            set_source_value(draft.workflows.front().nodes.front(), "automatic", ConfigValue::boolean(true));
            return std::monostate{};
        }));
        f.open(id);
        auto* reset = f.active<QPushButton>("resetRunParameters");
        QVERIFY(reset && reset->isEnabled());
        reset->click();
        QVERIFY(!source_value(f.node(id), "automatic"));
        f.scene.undoStack().undo();
        QVERIFY(source_flag(f.node(id), "automatic"));
    }

    void automatic_reset_preserves_region_and_judgement()
    {
        Fixture f{automatic_tools()};
        const auto id = f.add("test.measurement");
        const ResourceReference mask{take(IdFactory::generate<ResourceId>()), ResourceKind::Mask, {}};
        QVERIFY(f.scene.edit_draft("Set measurement parameters", [&](Solution& draft) -> Result<std::monostate> {
            auto& node = draft.workflows.front().nodes.front();
            set_file_roi(draft, node, source_key<SchemaId>("stencil"), mask);
            set_source_value(node, "judge_count_enabled", ConfigValue::boolean(true));
            set_source_value(node, "low_threshold", ConfigValue::integer(33));
            set_source_value(node, "high_threshold", ConfigValue::integer(201));
            return std::monostate{};
        }));
        const auto* stored = source_value(f.node(id), "roi");
        QVERIFY(stored && stored->optional_value());
        const auto roi = *stored;
        auto* tabs = f.open(id);
        QCOMPARE(tabs->count(), 5);
        QCOMPARE(tabs->tabText(3), QStringLiteral("结果显示"));
        QVERIFY(f.active<QPushButton>("resetParameter", "roi"));
        tabs->setCurrentIndex(2);
        QVERIFY(f.active<QWidget>("inlineConstant", "judge_count_enabled"));
        tabs->setCurrentIndex(1);
        QVERIFY(!f.active<QWidget>("inlineConstant", "judge_count_enabled"));
        QVERIFY(f.active<QSpinBox>("inlineConstant", "low_threshold"));
        QVERIFY(!f.active<QSpinBox>("inlineConstant", "high_threshold"));
        auto* reset = f.active<QPushButton>("resetRunParameters");
        QVERIFY(reset && reset->isEnabled());
        const auto before = f.scene.undoStack().index();
        reset->click();
        QCOMPARE(f.scene.undoStack().index(), before + 1);
        const auto matches = [&](std::string_view name, const ConfigValue& expected) {
            const auto* value = source_value(f.node(id), name);
            return value && *value == expected;
        };
        QVERIFY(!source_value(f.node(id), "low_threshold"));
        QVERIFY(!source_value(f.node(id), "high_threshold"));
        QVERIFY(matches("roi", roi));
        QCOMPARE(f.node(id).resources.size(), 1U);
        QVERIFY(f.node(id).resources.front().resource == mask);
        QVERIFY(source_flag(f.node(id), "judge_count_enabled"));
        f.scene.undoStack().undo();
        QVERIFY(matches("low_threshold", ConfigValue::integer(33)));
        QVERIFY(matches("high_threshold", ConfigValue::integer(201)));
        QVERIFY(matches("roi", roi));
        QVERIFY(source_flag(f.node(id), "judge_count_enabled"));

        QCoreApplication::processEvents();
        tabs->setCurrentIndex(0);
        QTRY_VERIFY(f.active<QPushButton>("resetParameter", "roi"));
        f.active<QPushButton>("resetParameter", "roi")->click();
        QVERIFY(!source_value(f.node(id), "roi"));
        QVERIFY(f.node(id).resources.empty());
        f.scene.undoStack().undo();
        QVERIFY(matches("roi", roi));
        QCOMPARE(f.node(id).resources.size(), 1U);
        QVERIFY(f.node(id).resources.front().resource == mask);
    }

    void preview_uses_active_roi_defaults()
    {
        auto solution = take(make_empty_solution("ROI input defaults"));
        auto& flow = solution.workflows.front();
        const auto frame = solution.coordinates.front().id;
        constexpr auto unit = MeasurementUnit::Pixel;
        const auto image = source_key<InputId>("image");
        const auto shields = source_key<InputId>("shield_source");
        const auto placement = source_key<InputId>("placement");
        const auto roi = source_key<ParameterId>("roi");
        const RegionDefinition rectangle{take(IdFactory::generate<RegionId>()), frame, unit,
            RegionPrimitive{frame, unit, AxisAlignedRect{0, 0, 2, 1}}};
        auto excluded = rectangle;
        excluded.exclusions.push_back(RegionPrimitive{frame, unit, AxisAlignedRect{0, 0, 1, 1}});
        const auto shield_default = take(ConfigValue::string(take(infrastructure::encode_shield_regions(excluded))));
        const auto offset = take(ConfigValue::transform2d({frame, frame, unit, unit, TransformModel::Affine,
            {1, 0, 1, 0, 1, 0, 0, 0, 1}}));
        auto tool = tools::vision::blob_analysis_descriptor();
        tool.id = source_key<ToolTypeId>("test.positioned_region");
        const auto id = take(IdFactory::generate<NodeId>());
        Node node{id, "Positioned ROI", ToolConfiguration{tool.id, tool.config_version},
            {{image, {ScopedInputReference{flow.id, {}, image, {}}}},
             {roi, {ConfigValue::some(take(ConfigValue::region2d(rectangle)))}}}};
        std::ranges::find(tool.inputs, shields, &InputDescriptor::id)->default_value = shield_default;
        auto& move = *std::ranges::find(tool.inputs, placement, &InputDescriptor::id);
        move.default_value = ConfigValue::some(offset);
        move.binding.allow_bound_none = true;
        const auto registry = take(ToolRegistry::create(std::array{tools::vision::blob_analysis_registration(tool)}));
        flow.interface.inputs.push_back({image, "Image", DataType::image()});
        flow.entries = {id};
        flow.nodes.push_back(node);
        const std::array<std::byte, 6> pixels{};
        const auto data = take(ImageHandle::copy({3, 2, 3, tools::vision::descriptor_fields::mono8}, pixels, frame));
        const auto preview = [&] {
            return app::preview_roi(data, solution, flow.id, registry, id, roi, rectangle, {});
        };
        const auto compare = [&](std::array<unsigned char, 6> expected) {
            const auto shown = take(preview());
            QVERIFY(std::ranges::equal(shown.mask.pixels.copy_pixels(), std::as_bytes(std::span{expected})));
            const auto session = take(WorkflowSession::create(registry));
            const auto snapshot = take(session->activate(solution));
            const auto request = take(RunRequest::create(snapshot, WorkflowTarget{flow.id}, {{image, take(DataValue::image({data}))}},
                {TriggerKind::Manual, source_key<SchemaId>("test.roi.defaults")}));
            const auto run = std::get<RunHandle>(session->submit(request));
            const auto done = take(run.wait(RunWaitTarget::Quiescence, std::chrono::steady_clock::now() + std::chrono::seconds(5)));
            QCOMPARE(done.progress.status, ExecutionStatus::Succeeded);
            const auto result = take(run.lookup(*done.progress.nodes.front().invocation));
            const auto& actual = std::get<DataValue>(result->output(source_key<OutputId>("roi_mask"))->content);
            QVERIFY(actual.as_raster_mask()->pixels.copy_pixels() == shown.mask.pixels.copy_pixels());
        };
        compare({0, 0, 255, 0, 0, 0});
        auto& bindings = flow.nodes.front().bindings;
        bindings.push_back({shields, {take(ConfigValue::string(""))}});
        compare({0, 255, 255, 0, 0, 0});
        bindings.push_back({placement, {ConfigValue::none(DataType::transform2d())}});
        compare({255, 255, 0, 0, 0, 0});
        bindings.back().sources = {ScopedInputReference{flow.id, {}, placement, {}}};
        const auto unavailable = std::get<Diagnostic>(preview());
        QVERIFY(unavailable.code == ErrorCode::InputUnavailable && unavailable.location.input == placement);
    }

    void shared_mask_after_roi_reset_data()
    {
        QTest::addColumn<bool>("temporary");
        QTest::addColumn<QString>("shield");
        QTest::newRow("blob-shared-file") << false << QStringLiteral("file");
        QTest::newRow("automatic-shared-file") << true << QStringLiteral("file");
        QTest::newRow("automatic-geometry") << true << QStringLiteral("geometry");
        QTest::newRow("automatic-subscription") << true << QStringLiteral("subscription");
    }

    void shared_mask_after_roi_reset()
    {
        QFETCH(bool, temporary);
        QFETCH(QString, shield);
        Fixture f{temporary ? automatic_tools() : take(app::make_production_tool_registry())};
        const auto id = f.add(temporary ? "test.measurement" : "visionpro.locate.blob_analysis");
        const auto slot = source_key<SchemaId>(temporary ? "stencil" : "mask");
        const ResourceReference mask{take(IdFactory::generate<ResourceId>()), ResourceKind::Mask, {}};
        const auto input = source_key<InputId>("shield_source");
        QVERIFY(f.scene.edit_draft("Configure ROI and shields", [&](Solution& draft) -> Result<std::monostate> {
            auto& flow = draft.workflows.front();
            auto& node = flow.nodes.front();
            auto shields = set_file_roi(draft, node, slot, mask);
            if (shield == "subscription") {
                flow.interface.inputs.push_back({input, "Shields", DataType::string()});
                node.bindings.push_back({input, {ScopedInputReference{flow.id, {}, input, {}}}});
            } else {
                auto primary = std::get<RegionPrimitive>(shields.source);
                if (shield == "geometry") { primary.geometry = AxisAlignedRect{0, 0, 1, 1}; }
                shields.exclusions.push_back(primary);
                shields.source = RegionPrimitive{shields.coordinate_frame, shields.unit, FullImageRegion{}};
                const auto encoded = take(infrastructure::encode_shield_regions(shields));
                node.bindings.push_back({input, {take(ConfigValue::string(encoded))}});
            }
            return std::monostate{};
        }));
        const auto original = *source_value(f.node(id), "roi");
        const auto expected = f.node(id).bindings.back().sources;
        f.open(id);
        if (temporary) {
            QTRY_VERIFY(f.active<QPushButton>("editRegion", "roi"));
            f.active<QPushButton>("editRegion", "roi")->click();
            auto* panel = f.active<QWidget>("roiInlineEditor");
            QVERIFY(panel);
            panel->findChild<QComboBox*>("roiSource")->setCurrentText(QStringLiteral("矩形"));
            panel->findChild<QPushButton*>("roiApply")->click();
            const auto* changed = source_value(f.node(id), "roi");
            QVERIFY(changed && changed->optional_value());
            const auto& shape = std::get<RegionPrimitive>(changed->optional_value()->as_region2d()->source);
            QVERIFY(std::holds_alternative<AxisAlignedRect>(shape.geometry));
            QCOMPARE(f.node(id).resources.size(), shield == "geometry" ? 0U : 1U);
            f.scene.undoStack().undo();
            QCoreApplication::processEvents();
        }
        QTRY_VERIFY(f.active<QPushButton>("resetParameter", "roi"));
        f.active<QPushButton>("resetParameter", "roi")->click();
        QVERIFY(!source_value(f.node(id), "roi"));
        QVERIFY(f.node(id).bindings.back().sources == expected);
        QCOMPARE(f.node(id).resources.size(), shield == "geometry" ? 0U : 1U);
        if (shield != "geometry") { QVERIFY(f.node(id).resources.front().resource == mask); }
        f.scene.undoStack().undo();
        QVERIFY(*source_value(f.node(id), "roi") == original);
        QCOMPARE(f.node(id).resources.size(), 1U);
        f.scene.undoStack().redo();
        if (shield != "file") { return; }

        auto solution = f.model.draft();
        auto& flow = solution.workflows.front();
        auto& blob = flow.nodes.front();
        const auto image = source_key<InputId>("image");
        flow.entries = {id};
        flow.interface.inputs.push_back({image, "Image", DataType::image()});
        blob.bindings.push_back({image, {ScopedInputReference{flow.id, {}, image, {}}}});
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const std::filesystem::path path(dir.path().toStdU16String());
        take(infrastructure::write_new_solution(path, solution));
        QImage png(2, 2, QImage::Format_Grayscale8);
        png.fill(Qt::black);
        png.setPixelColor(0, 0, Qt::white);
        QVERIFY(png.save(dir.filePath("mask.png")));
        const auto session = take(WorkflowSession::create(f.tools));
        const auto snapshot = take(infrastructure::load_and_activate_solution(*session, path, f.tools));
        const auto frame = default_image_frame(solution, blob);
        const std::array<std::byte, 4> pixels{};
        const auto data = take(ImageHandle::copy({2, 2, 2, tools::vision::descriptor_fields::mono8}, pixels, frame));
        const RegionDefinition full{take(IdFactory::generate<RegionId>()), frame, MeasurementUnit::Pixel,
            RegionPrimitive{frame, MeasurementUnit::Pixel, FullImageRegion{}}};
        const auto preview = [&] {
            return app::preview_roi(data, solution, flow.id, f.tools, id, source_key<ParameterId>("roi"), full, path);
        };
        const auto shown = take(preview());
        QCOMPARE(shown.member_count, 3U);
        const auto request = take(RunRequest::create(snapshot, WorkflowTarget{flow.id}, {{image, take(DataValue::image({data}))}},
            {TriggerKind::Manual, source_key<SchemaId>("test.shared.mask")}));
        const auto run = std::get<RunHandle>(session->submit(request));
        const auto done = take(run.wait(RunWaitTarget::Quiescence, std::chrono::steady_clock::now() + std::chrono::seconds(5)));
        QCOMPARE(done.progress.status, ExecutionStatus::Succeeded);
        const auto& call = done.progress.nodes.front();
        QVERIFY(call.invocation);
        QCOMPARE(call.resources.size(), 1U);
        QVERIFY(call.resources.front().slot == slot);
        QVERIFY(call.resources.front().reference == mask);
        const auto result = take(run.lookup(*call.invocation));
        QVERIFY(result);
        const auto* output = result->output(source_key<OutputId>("roi_mask"));
        QVERIFY(output);
        const auto* actual = std::get<DataValue>(output->content).as_raster_mask();
        QVERIFY(actual && actual->pixels.copy_pixels() == shown.mask.pixels.copy_pixels());

        // Older drafts may pin the exclusion while leaving its slot unpinned.
        QFile file(dir.filePath("mask.png"));
        QVERIFY(file.open(QIODevice::ReadOnly));
        auto& definition = std::get<ExternalFileResource>(solution.resources.front().location);
        definition.read_policy = ResourceReadPolicy::SnapshotLocked;
        definition.expected_sha256 = QCryptographicHash::hash(file.readAll(), QCryptographicHash::Sha256).toHex().toStdString();
        file.close();
        definition.revision = 7;
        auto pinned = full;
        pinned.exclusions.push_back(original.optional_value()->as_region2d()->source);
        std::get<MaskConfig>(std::get<RegionPrimitive>(pinned.exclusions.front()).geometry).resource.revision = 7;
        const auto shields = std::ranges::find(blob.bindings, BindingTarget{input}, &Binding::target);
        QVERIFY(shields != blob.bindings.end());
        shields->sources = {take(ConfigValue::string(take(infrastructure::encode_shield_regions(pinned))))};
        take(validate_solution(solution, f.tools.descriptors()));
        QCOMPARE(take(preview()).member_count, 3U);
        definition.revision = 8;
        QCOMPARE(std::get<Diagnostic>(validate_solution(solution, f.tools.descriptors())).code, ErrorCode::ResourceVersionMismatch);
        QCOMPARE(std::get<Diagnostic>(preview()).code, ErrorCode::ResourceVersionMismatch);
        definition.revision = 7;
        blob.resources.clear();
        QCOMPARE(std::get<Diagnostic>(preview()).code, ErrorCode::MissingRequiredValue);
        QCOMPARE(std::get<Diagnostic>(validate_solution(solution, f.tools.descriptors())).code, ErrorCode::MissingRequiredValue);
    }

    void image_shields_keep_the_geometric_binding()
    {
        Fixture f;
        const auto id = f.add("visionpro.image.threshold");
        f.open(id);
        const auto prior = *source_value(f.node(id), "roi")->as_region2d();
        const auto mode = [&] { return f.active<QComboBox>("inlineConstant", "roi_mode"); };
        QVERIFY(mode());
        mode()->setCurrentIndex(mode()->findData("Image"));
        mode()->activated(mode()->currentIndex());
        QTRY_VERIFY(f.active<QPushButton>("editBinding", "mask_source"));
        auto* edit = f.active<QPushButton>("editRegion");
        QVERIFY(edit);
        edit->click();
        auto* add = f.active<QPushButton>("addRoiExclusion");
        QVERIFY(add);
        add->click();
        auto* shield = f.active<QWidget>("roiExclusionEditor");
        QVERIFY(shield);
        shield->findChild<QComboBox*>("roiSource")->setCurrentText(QStringLiteral("矩形"));
        f.active<QPushButton>("roiApply")->click();
        f.active<QPushButton>("roiApply")->click();
        QTRY_VERIFY(mode());
        mode()->setCurrentIndex(mode()->findData("Geometry"));
        mode()->activated(mode()->currentIndex());
        QTRY_VERIFY(!f.active<QPushButton>("editBinding", "mask_source"));
        const auto* stored = source_value(f.node(id), "roi");
        QVERIFY(stored && stored->as_region2d());
        QVERIFY(stored->as_region2d()->source == prior.source);
        QCOMPARE(stored->as_region2d()->exclusions.size(), 1U);
    }

    void embedded_region_commit_and_cancel()
    {
        Fixture f;
        const auto id = f.add("visionpro.image.threshold");
        auto* tabs = f.open(id);
        f.inspector.resize(496, 421);
        const auto prior = *source_value(f.node(id), "roi");
        const int before = f.scene.undoStack().index();
        for (bool apply : {false, true}) {
            auto* draw = f.active<QPushButton>("editRegion");
            QVERIFY(draw);
            QTRY_COMPARE(draw->visibleRegion().boundingRect(), draw->rect());
            QTest::mouseClick(draw, Qt::LeftButton);
            auto* panel = f.active<QWidget>("roiInlineEditor");
            QVERIFY(panel && !tabs->isVisible() && !QApplication::activeModalWidget());
            panel->findChild<QComboBox*>("roiSource")->setCurrentText(QStringLiteral("矩形"));
            panel->findChild<QLineEdit*>("roiWidth")->setText("40");
            panel->findChild<QPushButton*>(apply ? "roiApply" : "roiCancel")->click();
            QTRY_VERIFY(tabs->isVisible() && f.inspector.module_preview()->isVisible());
            if (!apply) {
                QCOMPARE(f.scene.undoStack().index(), before);
                QVERIFY(prior == *source_value(f.node(id), "roi"));
            }
        }
        QCOMPARE(f.scene.undoStack().index(), before + 1);
        const auto& shape = std::get<RegionPrimitive>(source_value(f.node(id), "roi")->as_region2d()->source);
        QCOMPARE(std::get<AxisAlignedRect>(shape.geometry).width, 40.0);
        f.scene.undoStack().undo();
        QVERIFY(prior == *source_value(f.node(id), "roi"));
    }
};
} // namespace visionpro::ui

QTEST_MAIN(visionpro::ui::ModuleConfigTests)
#include "module_config_tests.moc"
