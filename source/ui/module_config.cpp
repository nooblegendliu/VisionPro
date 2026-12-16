#include "module_config.hpp"
#include "image_source_fields.hpp"

#include <visionpro/core/id_factory.hpp>
#include <visionpro/workflow/image_output_migration.hpp>

#include <QSignalBlocker>
#include <QStackedWidget>
#include <QTabBar>
#include <QVBoxLayout>

#include <algorithm>
#include <array>

namespace visionpro::ui {
using namespace core;
using namespace workflow;

ConfigPageSpec& ModuleEditorSpec::add(ConfigPage id, QString title)
{
    return pages.emplace_back(ConfigPageSpec{id, std::move(title), {}});
}

const ConfigPageSpec* ModuleEditorSpec::find(ConfigPage id) const
{
    const auto it = std::ranges::find(pages, id, &ConfigPageSpec::id);
    return it == pages.end() ? nullptr : &*it;
}

namespace {
using Page = ConfigPage;
using Part = ConfigSection;
using Check = Result<std::monostate>;

void result_page(ModuleEditorSpec& spec)
{
    spec.add(Page::Result, QObject::tr("结果显示")).sections = {{Part::Graphics}, {Part::Upstream}};
}

void automatic(ModuleEditorSpec& spec, const ToolDescriptor& tool, bool pinned)
{
    auto& basic = spec.pages.front().sections;
    if (!tool.inputs.empty()) { basic.push_back({Part::Inputs, QObject::tr("输入")}); }
    if (!tool.resources.empty()) { basic.push_back({Part::Resources, QObject::tr("资源")}); }
    if (tool.parameters.empty()) { return; }
    ConfigSectionSpec params{Part::Parameters, QObject::tr("算法参数")};
    for (const auto& p : tool.parameters) { params.fields.push_back({p.id}); }
    if (pinned) { spec.add(Page::Run, QObject::tr("运行参数")).sections.push_back(std::move(params)); }
    else { basic.push_back(std::move(params)); }
}

// Both segmenters expose the same typed region inputs. The effective descriptor
// controls which fields exist, including image masks and optional transforms.
void segmentation(ModuleEditorSpec& spec, const ToolDescriptor& tool, const Node& node, bool measurement)
{
    spec.image_preview = true;
    const bool legacy = !measurement && source_enum(node, "method", "Hard") == "Legacy";
    ConfigSectionSpec region{Part::Region, QObject::tr("ROI 区域")};
    ConfigSectionSpec main{Part::Parameters, measurement ? QObject::tr("分割与查找") : QObject::tr("二值化设置")};
    ConfigSectionSpec advanced{Part::Parameters, QObject::tr("高级参数"), {}, "blobAdvanced", false};
    ConfigSectionSpec judgement{Part::Judgement, QObject::tr("结果判断"), {}, "blobJudgement"};
    for (const auto& param : tool.parameters) {
        const auto id = param.id.text();
        FieldPresentation field{param.id};
        if (id == "roi_mode" || id == "roi" || (!measurement && id == "output_mask")) {
            if (id == "output_mask") {
                field.editor = FieldEditor::Toggle;
                field.control_name = "thresholdOutputMask";
            }
            region.fields.push_back(std::move(field));
            continue;
        }
        if (id == "method") {
            field.legacy_choice = source_key<EnumMemberId>("Legacy");
        }
        if (id == "gaussian_kernel") { field.step = 2; }
        if (id == "hole_fill_max_area") { field.help = QObject::tr("填充面积 ≤ 此值的封闭孔洞，0 表示不填充。"); }
        auto* group = &main;
        if (measurement) {
            if (id.starts_with("judge_")) { group = &judgement; }
            else if (id != "threshold_method" && id != "polarity" && id != "low_threshold" && id != "high_threshold"
                && id != "max_results" && id != "hole_fill_max_area" && !id.starts_with("area_")) { group = &advanced; }
        }
        group->fields.push_back(std::move(field));
    }
    const auto order = [](const FieldPresentation& field) {
        const auto id = field.id.text();
        if (id == "output_mask" || id == "outside" || id.starts_with("judge_count")) { return 0; }
        if (id == "roi_mode" || id == "method" || id.starts_with("judge_total_area")) { return 1; }
        return 2;
    };
    std::ranges::stable_sort(region.fields, {}, order);
    std::ranges::stable_sort(main.fields, {}, order);
    std::ranges::stable_sort(judgement.fields, {}, order);
    spec.pages.front().sections = {{Part::ImageInput, QObject::tr("图像输入")}, std::move(region)};
    auto& run = spec.add(Page::Run, QObject::tr("运行参数")).sections;
    run.push_back(std::move(main));
    if (measurement && source_enum(node, "threshold_method", "Single") == "Otsu") {
        run.push_back({Part::PreviewValue, QObject::tr("所选调用的自动阈值"), {}, {}, true, source_key<OutputId>("automatic_threshold")});
    }
    if (!advanced.fields.empty()) { run.push_back(std::move(advanced)); }
    if (legacy) {
        spec.add(Page::Help, QObject::tr("帮助")).sections = {{Part::OutputHelp}};
        return;
    }
    result_page(spec);
    auto& result = spec.pages.back().sections;
    if (!judgement.fields.empty()) { result.insert(result.begin(), std::move(judgement)); }
}

Check initialize_region(Solution& draft, Node& node, const ToolDescriptor& tool)
{
    const auto frame = default_image_frame(draft, node);
    const auto field = std::ranges::find(tool.parameters, source_key<ParameterId>("roi"), &ParameterDescriptor::id);
    if (field == tool.parameters.end() || !field->required || field->default_value) { return std::monostate{}; }
    auto id = IdFactory::generate<RegionId>();
    if (auto* issue = std::get_if<Diagnostic>(&id)) { return *issue; }
    constexpr auto pixels = MeasurementUnit::Pixel;
    auto value = ConfigValue::region2d({std::get<RegionId>(id), frame, pixels,
        RegionPrimitive{frame, pixels, FullImageRegion{}}, {}});
    if (auto* issue = std::get_if<Diagnostic>(&value)) { return *issue; }
    set_source_value(node, "roi", std::get<ConfigValue>(std::move(value)));
    return std::monostate{};
}

struct EditorRegistration {
    std::string_view type;
    std::uint32_t version;
    void (*describe)(ModuleEditorSpec&, const ToolDescriptor&, const Node&);
    Check (*initialize)(Solution&, Node&, const ToolDescriptor&){};
};

const EditorRegistration* registration(const ToolDescriptor& tool)
{
    static const EditorRegistration catalog[] = {
        {"visionpro.image.source", 1, [](auto& spec, const auto&, const auto&) {
            spec.image_preview = true;
            spec.pages.front().sections = {{Part::ImageSource}};
        }, [](Solution& draft, Node& node, const auto&) { return ensure_source_frame(draft, node, false); }},
        {"visionpro.image.threshold", threshold_config_version, [](auto& s, const auto& t, const auto& n) {
            segmentation(s, t, n, false);
        }, initialize_region},
        {"visionpro.locate.blob_analysis", 1, [](auto& s, const auto& t, const auto& n) {
            segmentation(s, t, n, true);
        }, initialize_region},
        {"visionpro.image.output", image_output_config_version, [](auto& spec, const auto&, const auto&) {
            spec.image_preview = true;
            spec.pages.front().sections = {{Part::ImageOutput}};
            spec.add(Page::Render, QObject::tr("渲染参数"));
            spec.add(Page::Storage, QObject::tr("渲染设置"));
        }},
        {"visionpro.logic.condition_detection", 1, [](auto& spec, const auto&, const auto&) {
            spec.pages.front().sections = {{Part::ConditionTable}};
            result_page(spec);
        }},
        {"visionpro.logic.branch", 1, [](auto& spec, const auto&, const auto&) {
            spec.pages.front().sections = {{Part::BranchRoutes}};
        }},
        {"visionpro.logic.format", 1, [](auto& spec, const auto&, const auto&) {
            spec.pages.front().sections = {{Part::FormatRules}};
            result_page(spec);
        }},
        {"visionpro.communication.send_data", 1, [](auto& spec, const auto&, const auto&) {
            spec.active_debug = true;
            spec.pages.front().sections = {{Part::SendTargets}};
            spec.add(Page::Result, QObject::tr("结果显示")).sections = {{Part::Receipt}};
        }}
    };
    const auto found = std::ranges::find_if(catalog, [&](const auto& entry) {
        return tool.id.text() == entry.type && tool.config_version == entry.version;
    });
    return found == std::end(catalog) ? nullptr : found;
}
} // namespace

ModuleEditorSpec ModuleEditorRegistry::describe(const ToolDescriptor& active, const Node& node, bool pinned)
{
    ModuleEditorSpec spec;
    spec.add(Page::Basic, QObject::tr("基本参数"));
    if (const auto* entry = registration(active)) {
        spec.registered = true;
        entry->describe(spec, active, node);
    } else {
        automatic(spec, active, pinned);
        if (pinned && !active.outputs.empty()) {
            spec.add(Page::Help, QObject::tr("帮助")).sections = {{Part::OutputHelp}};
        }
    }
    spec.pages.front().sections.push_back({Part::NodeProperties});
    return spec;
}

Result<std::monostate> ModuleEditorRegistry::initialize(Solution& draft, Node& node, const ToolDescriptor& tool)
{
    const auto* entry = registration(tool);
    return entry && entry->initialize ? entry->initialize(draft, node, tool) : Check{std::monostate{}};
}

ModuleConfigBuilder::ModuleConfigBuilder(QTabBar& tabs, QVBoxLayout& root,
    const ModuleEditorSpec& spec, bool restore)
{
    const QSignalBlocker blocked(&tabs);
    const auto previous = restore ? tabs.tabData(tabs.currentIndex()) : QVariant{};
    while (tabs.count()) { tabs.removeTab(tabs.count() - 1); }
    tabs.setVisible(spec.pages.size() > 1);
    auto* stack = new QStackedWidget(root.parentWidget());
    stack->setObjectName(QStringLiteral("modulePages"));
    root.addWidget(stack);
    int index = 0;
    for (const auto& page : spec.pages) {
        const auto next = tabs.addTab(page.title);
        tabs.setTabData(next, static_cast<int>(page.id));
        if (previous.isValid() && previous.toInt() == static_cast<int>(page.id)) { index = next; }
        auto* body = new QWidget(stack);
        auto* column = new QVBoxLayout(body);
        column->setContentsMargins(0, 0, 0, 0);
        column->setAlignment(Qt::AlignTop);
        stack->addWidget(body);
        pages_.emplace(page.id, column);
    }
    tabs.setCurrentIndex(index);
    stack->setCurrentIndex(index);
    QObject::connect(&tabs, &QTabBar::currentChanged, stack, &QStackedWidget::setCurrentIndex);
}

QVBoxLayout& ModuleConfigBuilder::page(ConfigPage id) const { return *pages_.at(id); }

void ModuleConfigBuilder::populate(const ModuleEditorSpec& spec, const SectionBuilder& build) const
{
    for (const auto& entry : spec.pages) {
        for (const auto& part : entry.sections) { build(page(entry.id), part); }
    }
}

} // namespace visionpro::ui
