#include "formatting_dialog.hpp"
#include "control_scene.hpp"
#include "formatting_display.hpp"
#include "formatting_editor.hpp"
#include "formatting_text.hpp"
#include "image_output_settings.hpp"
#include "image_source_fields.hpp"
#include "module_display.hpp"
#include "prototype_icons.hpp"
#include <visionpro/workflow/validation.hpp>
#include <QHBoxLayout>
#include <QLabel>
#include <QMessageBox>
#include <QMouseEvent>
#include <QPushButton>
#include <QScreen>
#include <QShortcut>
#include <QStackedWidget>
#include <QTabBar>
#include <QWindow>
#include <algorithm>

namespace visionpro::ui {
using namespace core;
using namespace workflow;
namespace fmt = tools::formatting;
namespace {

class TitleBar final : public QWidget {
public:
    using QWidget::QWidget;
    void maximize() { window()->isMaximized() ? window()->showNormal() : window()->showMaximized(); }
protected:
    void mousePressEvent(QMouseEvent* event) override
    {
        if (event->button() == Qt::LeftButton) { window()->windowHandle()->startSystemMove(); }
    }
    void mouseDoubleClickEvent(QMouseEvent* event) override
    {
        if (event->button() == Qt::LeftButton) { maximize(); }
    }
};

FormatBindings bindings_of(const Node& node)
{
    FormatBindings bindings;
    for (const auto& binding : node.bindings) {
        const auto* id = std::get_if<InputId>(&binding.target);
        if (!id || binding.sources.size() != 1) { continue; }
        if (const auto* ref = std::get_if<OutputReference>(&binding.sources.front())) { bindings.emplace(*id, *ref); }
    }
    return bindings;
}

// The source tree and F5 use the same immutable invocation. Never read the last value of a node.
FormatSources collect_sources(const Workflow& flow, const Node& node, const ToolRegistry& registry,
    const DisplayValueReader& read, QSize& image_size)
{
    FormatSources sources;
    const auto allowed = preceding_nodes(flow, node.id);
    int serial = 0;
    for (const auto& source : flow.nodes) {
        ++serial;
        if (!allowed.contains(source.id)) { continue; }
        const auto module = QStringLiteral("%1 %2").arg(serial).arg(QString::fromStdString(source.name));
        const auto add = [&](auto&& visit, const DataType& type, const IndexOutputReference& ref,
                             const QString& label, const ValueSemantics& semantics) -> void {
            if (type.kind() == TypeKind::Image && read && !image_size.isValid()) {
                const auto value = read(ref, semantics);
                if (const auto* frame = value ? value->as_image() : nullptr) {
                    image_size = {int(frame->image.width()), int(frame->image.height())};
                }
            }
            if (fmt::scalar_type(type)) {
                sources.push_back({{flow.id, source.id, ref.output, expand_selector(ref.selector)}, module, label,
                    type, read ? read(ref, semantics) : std::nullopt});
                return;
            }
            if (type.kind() == TypeKind::List) {
                auto item = ref;
                item.selector.emplace_back(ElementSelection{0});
                visit(visit, *type.element_type(), item, label + "[0]", semantics);
                return;
            }
            for (const auto& field : type.selectable_fields()) {
                auto child = ref;
                child.selector.emplace_back(FieldSelection{field.id});
                visit(visit, field.type, child, label + "." + QString::fromStdString(std::string(field.id.text())), semantics);
            }
        };
        const auto append = [&](const auto& ports) {
            for (const auto& port : ports) {
                add(add, port.type, {flow.id, source.id, port.id, {}}, QString::fromStdString(port.display_name), port.semantics);
            }
        };
        if (const auto* tool = std::get_if<ToolConfiguration>(&source.configuration)) {
            if (const auto* descriptor = registry.find_descriptor(tool->type)) {
                append(specialize_tool(*descriptor, source).outputs);
            }
        } else {
            append(std::get<GroupConfiguration>(source.configuration).interface.outputs);
        }
    }
    return sources;
}
} // namespace

FormattingDialog::FormattingDialog(QWidget* parent, ControlGraphModel& model, ControlScene& scene, NodeTarget target,
    const DisplayValueReader& read, int canvas_width, bool editable)
    : QDialog(parent, Qt::Dialog | Qt::FramelessWindowHint), model_(model), scene_(scene), target_(target)
{
    const auto* flow = find_workflow(model.draft(), target.workflow);
    const auto node = std::ranges::find(flow->nodes, target.node, &Node::id);
    const auto* settings = source_value(*node, "settings");
    const auto decoded = settings ? fmt::decode(*settings) : Result<fmt::Configuration>{fmt::Configuration{}};
    const auto* config = std::get_if<fmt::Configuration>(&decoded);
    QSize image_size;
    sources_ = collect_sources(*flow, *node, model.tool_registry(), read, image_size);
    setObjectName("propertiesDialog");
    setWindowTitle(QStringLiteral("%1 %2").arg(1 + (node - flow->nodes.begin())).arg(QString::fromStdString(node->name)));
    QFont body;
    body.setFamilies({"Segoe UI", "Microsoft YaHei", "Microsoft YaHei UI"});
    body.setPixelSize(13);
    setFont(body);
    setStyleSheet(R"(
        QDialog#propertiesDialog { background:#fff; border:1px solid #aaacb0; }
        #formatTitle { background:#252525; border-top:2px solid #e14535; }
        #formatTitle QLabel { color:#f5f6f7; font-size:14px; font-weight:bold; }
        #formatTitle QPushButton { border:none; background:transparent; }
        #formatTitle QPushButton:hover { background:#44474d; }
        #formatTitle #formatClose:hover { background:#cd3a31; }
        #moduleConfigTabs { background:white; border-bottom:1px solid #d6d9dd; }
        #moduleConfigTabs::tab { height:34px; padding:0 16px; min-width:56px; border:0; border-bottom:2px solid transparent; color:#5f6770; }
        #moduleConfigTabs::tab:selected { border-bottom-color:#f17d19; color:#292d31; background:#fff3e7; font-weight:600; }
        #formatFooter { background:#e9eaec; border-top:1px solid #ced0d4; }
        #formatHint { color:#616d79; font-size:12px; }
        #formatFooter QPushButton { background:#f0f1f3; border:1px solid #c3c6c9; border-radius:2px; color:#30343a; }
        #formatFooter QPushButton:hover { border-color:#ef7913; }
        #formatFooter #formatSave { background:#fff8ee; border:1px solid #eb9c49; color:#713a06; font-weight:600; }
        #formatFooter #formatSave:hover { background:#ffe5c5; }
        #formatFooter #formatSave:disabled { background:#ccc; border-color:#aaa; }
    )");
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(1, 1, 1, 1);
    layout->setSpacing(0);
    auto* title = new TitleBar(this);
    title->setObjectName("formatTitle");
    title->setFixedHeight(36);
    auto* head = new QHBoxLayout(title);
    head->setContentsMargins(12, 2, 3, 0);
    head->setSpacing(0);
    auto* name = new QLabel(windowTitle(), title);
    name->setTextFormat(Qt::PlainText);
    name->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Preferred);
    name->setMinimumWidth(0);
    name->setToolTip(windowTitle());
    head->addWidget(name);
    const auto title_button = [&](const QString& icon, const QColor& color, int side, const QString& label) {
        auto* button = new QPushButton(title);
        button->setIcon(prototype_icon(icon, color));
        button->setIconSize({side, side});
        button->setAccessibleName(label);
        button->setToolTip(label);
        button->setAutoDefault(false);
        button->setFixedSize(32, 28);
        head->addWidget(button);
        return button;
    };
    auto* help = title_button("CircleHelp", QColor("#ff8a17"), 16, tr("格式化帮助"));
    head->addStretch();
    auto* maximize = title_button("Square", QColor("#c7c9cc"), 14, tr("最大化或还原"));
    auto* close_button = title_button("X", QColor("#eeeeee"), 16, tr("关闭"));
    close_button->setObjectName("formatClose");
    connect(maximize, &QPushButton::clicked, title, &TitleBar::maximize);
    connect(close_button, &QPushButton::clicked, this, &QDialog::reject);
    connect(help, &QPushButton::clicked, this, [this] {
        QMessageBox::information(this, tr("格式化"), tr("添加数据行后插入文本、订阅或数组。F5 试算当前草稿，Ctrl+S 保存到节点，Esc 取消。"));
    });
    layout->addWidget(title);
    tabs_ = new QTabBar(this);
    tabs_->setObjectName("moduleConfigTabs");
    tabs_->setExpanding(false);
    tabs_->setDrawBase(false);
    tabs_->addTab(tr("基本参数"));
    tabs_->addTab(tr("结果显示"));
    layout->addWidget(tabs_);
    auto* pages = new QStackedWidget(this);
    editor_ = new FormattingEditor(config ? *config : fmt::Configuration{}, bindings_of(*node), sources_, pages);
    display_ = new FormattingDisplay(module_display::config(find_placement(model.draft(), flow->id, target.node)),
        sources_, target, windowTitle(), pages);
    if (image_size.isValid()) { display_->set_image_size(image_size); }
    pages->addWidget(editor_);
    pages->addWidget(display_);
    pages->setEnabled(editable && config);
    layout->addWidget(pages, 1);
    auto* footer = new QWidget(this);
    footer->setObjectName("formatFooter");
    footer->setFixedHeight(43);
    auto* actions = new QHBoxLayout(footer);
    actions->setContentsMargins(12, 6, 12, 6);
    hint_ = new QLabel(footer);
    hint_->setObjectName("formatHint");
    hint_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    hint_->setTextFormat(Qt::PlainText);
    actions->addWidget(hint_, 1);
    auto* cancel = new QPushButton(tr("取消"), footer);
    cancel->setObjectName("formatDiscard");
    auto* apply = new QPushButton(tr("保存"), footer);
    apply->setObjectName("formatSave");
    apply->setEnabled(editable && config);
    apply->setToolTip(tr("保存并返回流程 Ctrl+S"));
    cancel->setToolTip(tr("取消本次编辑 Esc"));
    for (auto* button : {cancel, apply}) {
        button->setAutoDefault(false);
        button->setFixedSize(65, 28);
        actions->addWidget(button);
    }
    layout->addWidget(footer);
    connect(cancel, &QPushButton::clicked, this, &QDialog::reject);
    connect(apply, &QPushButton::clicked, this, &FormattingDialog::save);
    connect(new QShortcut(QKeySequence::Save, this), &QShortcut::activated, apply, &QPushButton::click);
    connect(new QShortcut(QKeySequence(Qt::Key_F5), this), &QShortcut::activated, this, &FormattingDialog::preview);
    connect(editor_, &FormattingEditor::message, this, &FormattingDialog::message);
    connect(tabs_, &QTabBar::currentChanged, pages, &QStackedWidget::setCurrentIndex);
    const auto bounds = screen()->availableGeometry().size();
    const int available = std::min(bounds.height(), parent ? parent->height() : bounds.height());
    const int basic_height = std::clamp(available * 56 / 100, 310, 580);
    const int display_height = std::min(534, available - 35);
    connect(tabs_, &QTabBar::currentChanged, this, [this, basic_height, display_height](int index) {
        message(index == 0 ? editor_->hint() : QString{});
        if (!isMaximized()) {
            resize(width(), index == 0 ? basic_height : display_height);
            const auto area = screen()->availableGeometry();
            if (geometry().bottom() > area.bottom()) { move(x(), std::max(area.top(), area.bottom() - height() + 1)); }
        }
    });
    if (config) { message(editor_->hint()); }
    else { diagnose(std::get<Diagnostic>(decoded)); }
    setMinimumWidth(std::min(464, bounds.width()));
    resize(QSize(std::clamp(canvas_width - 70, 464, 860), basic_height).boundedTo(bounds));
}

void FormattingDialog::message(const QString& text)
{
    hint_->setStyleSheet({});
    hint_->setText(text);
    hint_->setToolTip(QStringLiteral("<qt>%1</qt>").arg(text.toHtmlEscaped()));
}

void FormattingDialog::error_message(const QString& text)
{
    message(text);
    hint_->setStyleSheet("color:#bd3528;");
}

void FormattingDialog::diagnose(const Diagnostic& failure)
{
    tabs_->setCurrentIndex(0);
    editor_->focus_diagnostic(failure.location);
    error_message(QString::fromStdString(failure.message));
}

void FormattingDialog::preview()
{
    QString issue;
    if (!display_->validate(issue)) { tabs_->setCurrentIndex(1); error_message(issue); return; }
    auto program = fmt::compile_format(editor_->config());
    if (const auto* error = std::get_if<Diagnostic>(&program)) { diagnose(*error); return; }
    std::vector<FixedToolInput> inputs;
    for (const auto& [id, ref] : editor_->bindings()) {
        const auto item = std::ranges::find(sources_, ref, &FormatSource::ref);
        if (item != sources_.end() && item->value) { inputs.push_back({id, *item->value}); }
    }
    const auto result = fmt::render_format(std::get<fmt::FormatProgram>(program), inputs);
    if (const auto* error = std::get_if<Diagnostic>(&result)) { diagnose(*error); return; }
    message(visible_format_text(QString::fromStdString(std::get<std::string>(result))));
}

void FormattingDialog::save()
{
    const auto encoded = fmt::encode(editor_->config());
    if (const auto* error = std::get_if<Diagnostic>(&encoded)) { diagnose(*error); return; }
    QString issue;
    if (!display_->validate(issue)) { tabs_->setCurrentIndex(1); error_message(issue); return; }
    const auto& registry = model_.tool_registry();
    const auto* flow = find_workflow(model_.draft(), target_.workflow);
    const auto* current = flow ? find_node(*flow, target_.node) : nullptr;
    if (!is_formatting(current)) { message(tr("格式化节点已不存在")); return; }
    Node candidate = *current;
    candidate.bindings.clear();
    set_source_value(candidate, "settings", std::get<ConfigValue>(encoded));
    const auto* tool = registry.find_descriptor(std::get<ToolConfiguration>(candidate.configuration).type);
    if (!tool) { message(tr("格式化工具不可用")); return; }
    for (const auto& input : specialize_tool(*tool, candidate).inputs) {
        const auto it = editor_->bindings().find(input.id);
        if (it == editor_->bindings().end() || std::ranges::find(sources_, it->second, &FormatSource::ref) == sources_.end()) {
            DiagnosticLocation location;
            location.input = input.id;
            tabs_->setCurrentIndex(0);
            editor_->focus_diagnostic(location);
            error_message(tr("订阅来源已失效，请重新选择前序结果"));
            return;
        }
        candidate.bindings.push_back({input.id, {it->second}});
    }
    for (const auto& binding : candidate.bindings) {
        const auto valid = validate_edited_binding(model_.draft(), *flow, candidate, binding.target, registry.descriptors());
        if (const auto* error = std::get_if<Diagnostic>(&valid)) { diagnose(*error); return; }
    }
    const bool display_changed = display_->display() != module_display::config(find_placement(model_.draft(), flow->id, current->id));
    if (scene_.edit_draft(tr("配置格式化"), [&](Solution& draft) -> Result<std::monostate> {
        auto destination = std::ranges::find(draft.workflows, target_.workflow, &Workflow::id);
        auto selected = std::ranges::find(destination->nodes, target_.node, &Node::id);
        selected->bindings = std::move(candidate.bindings);
        if (display_changed) { scene_.draft_display(draft, target_.workflow, target_.node) = display_->display(); }
        return std::monostate{};
    })) { accept(); }
}
} // namespace visionpro::ui
