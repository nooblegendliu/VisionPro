#include "module_config.hpp"
#include "preview_image.hpp"
#include "image_source_fields.hpp"
#include <condition_branch.hpp>

#include <visionpro/core/id_factory.hpp>
#include <visionpro/core/region_inputs.hpp>
#include <visionpro/workflow/image_output_migration.hpp>

#include <QSignalBlocker>
#include <QStackedWidget>
#include <QTabBar>
#include <QVBoxLayout>

#include <algorithm>

namespace visionpro::ui {
using namespace core;
using namespace workflow;

bool is_preview_image_input(const ToolDescriptor& tool, const InputDescriptor& input)
{
    return preview_kind(input.type) == TypeKind::Image
        && (!tool.region_inputs || tool.region_inputs->mask_image != input.id);
}

const InputId* preview_image_input(const ToolDescriptor& tool)
{
    if (tool.image_geometry) {
        if (const auto* input = std::get_if<InputId>(&tool.image_geometry->reference)) { return input; }
    }
    const InputId* single = nullptr;
    for (const auto& input : tool.inputs) {
        if (!is_preview_image_input(tool, input)) { continue; }
        if (single) { return nullptr; }
        single = &input.id;
    }
    return single;
}

bool has_image_preview(const ToolDescriptor& tool)
{
    return std::ranges::any_of(tool.inputs, [&](const auto& input) { return is_preview_image_input(tool, input); })
        || std::ranges::any_of(tool.outputs, is_preview_channel, &OutputDescriptor::type);
}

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

void input_sections(std::vector<ConfigSectionSpec>& basic, const ToolDescriptor& tool)
{
    ConfigSectionSpec images{Part::ImageInput, QObject::tr("图像输入")};
    ConfigSectionSpec others{Part::Inputs, QObject::tr("输入")};
    const auto& region = tool.region_inputs;
    for (const auto& port : tool.inputs) {
        if (region && (region->mask_image == port.id || region->shields == port.id || region->placement == port.id)) {
            continue; // These bindings are edited beside the region.
        }
        auto& section = is_preview_image_input(tool, port) ? images : others;
        section.inputs.push_back(port.id);
    }
    if (!images.inputs.empty()) { basic.push_back(std::move(images)); }
    if (!others.inputs.empty()) { basic.push_back(std::move(others)); }
}

void automatic(ModuleEditorSpec& spec, const ToolDescriptor& tool, bool pinned)
{
    spec.image_preview = has_image_preview(tool);
    auto& basic = spec.pages.front().sections;
    input_sections(basic, tool);
    ConfigSectionSpec region{Part::Region, QObject::tr("ROI 区域")};
    ConfigSectionSpec params{Part::Parameters, QObject::tr("运行参数")};
    ConfigSectionSpec judgement{Part::Judgement, QObject::tr("结果判断")};
    for (const auto& p : tool.parameters) {
        auto* group = &params;
        if (p.role == ParameterRole::Region || (tool.region_inputs && tool.region_inputs->region == p.id)) {
            group = &region;
        } else if (p.role == ParameterRole::Judgement) {
            group = &judgement;
        }
        group->fields.push_back(ModuleEditorRegistry::parameter(tool, p.id));
    }
    if (!region.fields.empty()) { basic.push_back(std::move(region)); }
    if (std::ranges::any_of(tool.resources, [&](const auto& slot) {
            return !tool.region_inputs || tool.region_inputs->mask_resource != slot.slot;
        })) { basic.push_back({Part::Resources, QObject::tr("资源")}); }
    const auto append = [&](Page id, const QString& title, ConfigSectionSpec section) {
        if (section.fields.empty()) { return; }
        auto& page = pinned ? spec.add(id, title) : spec.pages.front();
        page.sections.push_back(std::move(section));
    };
    append(Page::Run, QObject::tr("运行参数"), std::move(params));
    append(Page::Judgement, QObject::tr("判定规则"), std::move(judgement));
    if (pinned && tool.image_geometry) { result_page(spec); }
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
        auto field = ModuleEditorRegistry::parameter(tool, param.id);
        if (param.role == ParameterRole::Region) {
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
        if (id == "hole_fill_max_area") { field.help = QObject::tr("填充面积 ≤ 此值的封闭孔洞，0 表示不填充。"); }
        auto* group = &main;
        if (measurement) {
            if (param.role == ParameterRole::Judgement) { group = &judgement; }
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
    input_sections(spec.pages.front().sections, tool);
    spec.pages.front().sections.push_back(std::move(region));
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
    if (!judgement.fields.empty()) {
        spec.add(Page::Judgement, QObject::tr("判定规则")).sections.push_back(std::move(judgement));
    }
    result_page(spec);
    if (measurement) { spec.pages.back().title = QObject::tr("图层与文字"); }
}

Check initialize_region(Solution& draft, Node& node, const ToolDescriptor& tool)
{
    if (!tool.region_inputs) { return std::monostate{}; }
    if (tool.region_inputs->mask_image) { return validate_image_roi_projection(tool); }
    if (!tool.region_capabilities) { return std::monostate{}; }
    const auto field = std::ranges::find(tool.parameters, tool.region_inputs->region, &ParameterDescriptor::id);
    if (field == tool.parameters.end() || field->role != ParameterRole::Region
        || !field->required || field->default_value || field->validate_value
        || field->type != DataType::region2d() || field->semantics.unit != MeasurementUnit::Pixel
        || std::ranges::find(node.bindings, BindingTarget{field->id}, &Binding::target) != node.bindings.end()
        || !std::holds_alternative<std::monostate>(validate_binding(*field, BindingSourceKind::Constant,
            field->type, ConversionKind::Exact))) { return std::monostate{}; }
    const auto& fixed = field->semantics.coordinate_system;
    if (fixed && std::ranges::none_of(draft.coordinates, [&](const auto& frame) {
            return frame.id == *fixed && frame.kind == CoordinateKind::Image && frame.unit == MeasurementUnit::Pixel;
        })) { return std::monostate{}; }
    const auto frame = fixed ? *fixed : suggested_image_frame(draft, node);
    auto id = IdFactory::generate<RegionId>();
    if (auto* issue = std::get_if<Diagnostic>(&id)) { return *issue; }
    constexpr auto pixels = MeasurementUnit::Pixel;
    auto value = ConfigValue::region2d({std::get<RegionId>(id), frame, pixels,
        RegionPrimitive{frame, pixels, FullImageRegion{}}, {}});
    if (auto* issue = std::get_if<Diagnostic>(&value)) { return *issue; }
    // An unsupported default leaves the required field for the operator to configure.
    const auto& candidate = std::get<ConfigValue>(value);
    if (std::holds_alternative<Diagnostic>(validate_region(*candidate.as_region2d(), *tool.region_capabilities))
        || std::holds_alternative<Diagnostic>(validate_parameter_value(*field, candidate))) { return std::monostate{}; }
    ensure_image_frame(draft, frame);
    node.bindings.push_back({field->id, {candidate}});
    return std::monostate{};
}

struct EditorRegistration {
    std::string_view type;
    std::uint32_t version;
    void (*describe)(ModuleEditorSpec&, const ToolDescriptor&, const Node&);
    Check (*initialize)(Solution&, Node&, const ToolDescriptor&){};
    void (*present)(FieldPresentation&){};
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
        }, nullptr, [](FieldPresentation& field) {
            if (field.id.text() == "gaussian_kernel") {
                field.editor = FieldEditor::OddInteger;
                field.help = QObject::tr("取 1 至 255 的奇数。");
            }
        }},
        {"visionpro.locate.blob_analysis", 1, [](auto& s, const auto& t, const auto& n) {
            segmentation(s, t, n, true);
        }},
        {"visionpro.image.output", image_output_config_version, [](auto& spec, const auto&, const auto&) {
            spec.image_preview = true;
            spec.pages.front().title = QObject::tr("输入与格式");
            spec.pages.front().sections = {{Part::ImageOutput}};
            spec.add(Page::Render, QObject::tr("图形样式"));
            spec.add(Page::Layers, QObject::tr("文字与图层"));
            spec.add(Page::Storage, QObject::tr("存图与传输"));
        }},
        {"visionpro.logic.condition_branch", 1, [](auto&, const auto&, const auto&) {},
            [](Solution&, Node& node, const ToolDescriptor&) -> Check {
                const auto rows = source_key<ParameterId>("rows");
                if (std::ranges::find(node.bindings, BindingTarget{rows}, &Binding::target) == node.bindings.end()) {
                    auto empty = tools::condition_branch::encode_rows({});
                    if (const auto* error = std::get_if<Diagnostic>(&empty)) { return *error; }
                    node.bindings.push_back({rows, {std::get<ConfigValue>(std::move(empty))}});
                }
                return std::monostate{};
            }},
        {"visionpro.logic.condition_detection", 1, [](auto& spec, const auto&, const auto&) {
            spec.pages.front().sections = {{Part::ConditionTable}};
            spec.add(Page::Result, QObject::tr("结果显示")).sections = {{Part::Graphics}};
        }},
        {"visionpro.logic.branch", 1, [](auto& spec, const auto&, const auto&) {
            spec.pages.front().sections = {{Part::BranchRoutes}};
        }},
        {"visionpro.logic.format", 2, [](auto& spec, const auto&, const auto&) {
            spec.pages.front().sections = {{Part::FormatRules}};
            spec.add(Page::Result, QObject::tr("结果显示")).sections = {{Part::Graphics}};
        }},
        {"visionpro.communication.send_data", 1, [](auto& spec, const auto&, const auto&) {
            spec.active_debug = true;
            spec.pages.front().sections = {{Part::SendTargets}};
            spec.add(Page::Result, QObject::tr("发送回执")).sections = {{Part::Receipt}};
        }}
    };
    const auto found = std::ranges::find_if(catalog, [&](const auto& entry) {
        return tool.id.text() == entry.type && tool.config_version == entry.version;
    });
    return found == std::end(catalog) ? nullptr : found;
}
} // namespace

FieldPresentation ModuleEditorRegistry::parameter(const ToolDescriptor& tool, ParameterId id)
{
    FieldPresentation field{id};
    if (const auto* entry = registration(tool); entry && entry->present) { entry->present(field); }
    return field;
}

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
    if (!is_condition_detection(&node) && !is_integer_branch(&node)) { spec.pages.front().sections.push_back({Part::NodeProperties}); }
    return spec;
}

Result<std::monostate> ModuleEditorRegistry::initialize(Solution& draft, Node& node, const ToolDescriptor& tool)
{
    const auto* entry = registration(tool);
    if (entry && entry->initialize) { return entry->initialize(draft, node, tool); }
    if (!tool.region_inputs) { return std::monostate{}; }
    return initialize_region(draft, node, specialize_tool(tool, node));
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
    // A long row in a hidden page must not push the active page outside its viewport.
    const auto measure_current = [stack](int active) {
        for (int i = 0; i < stack->count(); ++i) {
            const auto policy = i == active ? QSizePolicy::Preferred : QSizePolicy::Ignored;
            stack->widget(i)->setSizePolicy(policy, policy);
        }
        stack->updateGeometry();
    };
    measure_current(index);
    QObject::connect(stack, &QStackedWidget::currentChanged, stack, measure_current);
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
