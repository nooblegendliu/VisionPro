#include "module_display_settings.hpp"
#include "collapsible_form.hpp"
#include "display_style_editor.hpp"

#include <QCheckBox>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QLineEdit>
#include <QPushButton>
#include <QSpinBox>
#include <QVBoxLayout>
#include <limits>

namespace visionpro::ui {

namespace {
using workflow::TextDisplayItem;
using workflow::ModuleDisplayConfig;
using workflow::OverlayLayer;

template<class Edit>
void layer(QFormLayout& form, const QString& label, const QString& id, const OverlayLayer& value,
    bool line_width, const Edit& edit)
{
    auto* row = new QHBoxLayout;
    auto* visible = new QCheckBox(label, form.parentWidget());
    visible->setObjectName(id);
    visible->setAccessibleName(QObject::tr("显示%1").arg(label));
    visible->setChecked(value.visible);
    QObject::connect(visible, &QCheckBox::toggled, visible, [edit](bool checked) {
        edit([&](auto& draft) { draft.visible = checked; });
    });
    auto* style = new QPushButton(QObject::tr("样式…"), form.parentWidget());
    style->setObjectName(id + ".style");
    style->setAccessibleName(QObject::tr("%1样式").arg(label));
    QObject::connect(style, &QPushButton::clicked, style, [style, initial = value.style, edit, line_width] {
        if (const auto next = choose_display_style(style, initial, line_width)) {
            edit([&](auto& draft) { draft.style = *next; });
        }
    });
    row->addWidget(visible, 1);
    row->addWidget(style);
    form.addRow(row);
}

template<class Save>
void source_row(QFormLayout& form, const QString& label, const QString& id, QWidget* field,
    const std::optional<workflow::IndexOutputReference>& initial, const DisplaySourcePicker& picker,
    const DisplaySourceLabel& source_label, bool string, Save save)
{
    auto* row = new QHBoxLayout;
    field->setVisible(!initial);
    row->addWidget(field, 1);
    auto* select = new QPushButton(initial ? source_label(*initial) : QObject::tr("订阅…"), form.parentWidget());
    select->setObjectName(id + ".source");
    select->setAccessibleName(QObject::tr("%1的订阅来源").arg(label));
    select->setToolTip(select->text());
    QObject::connect(select, &QPushButton::clicked, select, [select, picker, initial, string, save] {
        if (auto value = picker(select, initial, string)) { save(std::move(value)); }
    });
    row->addWidget(select, initial ? 1 : 0);
    if (initial) {
        auto* fixed = new QPushButton(QObject::tr("固定值"), form.parentWidget());
        fixed->setObjectName(id + ".fixed");
        QObject::connect(fixed, &QPushButton::clicked, fixed, [save] { save(std::optional<workflow::IndexOutputReference>{}); });
        row->addWidget(fixed);
    }
    form.addRow(label, row);
}

template<class Edit>
void text_settings(QFormLayout& text, const TextDisplayItem& display, const module_display::Text& spec,
    const DisplaySourcePicker& picker, const DisplaySourceLabel& source_label, const Edit& edit)
{
    const auto prefix = QString::fromLatin1(spec.prefix);
    const auto caption_id = QString::fromLatin1(spec.caption_widget);
    const auto label = QObject::tr(spec.caption_title);
    auto* field = new QLineEdit(QString::fromStdString(display.caption), text.parentWidget());
    field->setObjectName(caption_id);
    field->setAccessibleName(label);
    field->setPlaceholderText(QObject::tr(spec.hint));
    QObject::connect(field, &QLineEdit::editingFinished, field, [field, edit] {
        if (!field->isModified()) { return; }
        field->setModified(false);
        edit([&](auto& draft) { draft.caption = field->text().toStdString(); });
    });
    if (spec.per_object) { text.addRow(label, field); }
    else {
        source_row(text, label, caption_id, field, display.caption_source, picker, source_label, true, [edit](auto next) {
            edit([&](auto& draft) { draft.caption_source = std::move(next); });
        });
    }
    const auto number = [&](const QString& label, QString id, int TextDisplayItem::* member, int min, int max,
                            std::optional<workflow::IndexOutputReference> TextDisplayItem::* source = nullptr) {
        auto* spin = new QSpinBox(text.parentWidget());
        spin->setRange(min, max);
        spin->setKeyboardTracking(false);
        spin->setValue(display.*member);
        spin->setObjectName(id);
        spin->setAccessibleName(label);
        QObject::connect(spin, &QSpinBox::valueChanged, spin, [member, edit](int n) {
            edit([&](auto& draft) { draft.*member = n; });
        });
        if (!source) { text.addRow(label, spin); return; }
        source_row(text, label, id, spin, display.*source, picker, source_label, false,
            [edit, source](auto next) { edit([&](auto& draft) { draft.*source = std::move(next); }); });
    };
    number(QObject::tr("字号"), prefix + "FontSize", &TextDisplayItem::font_size, 1, 512);
    if (spec.per_object) { return; }
    number(QObject::tr("位置 X（px）"), prefix + "TextX", &TextDisplayItem::text_x, 0, std::numeric_limits<int>::max(),
        &TextDisplayItem::text_x_source);
    number(QObject::tr("位置 Y（px）"), prefix + "TextY", &TextDisplayItem::text_y, 0, std::numeric_limits<int>::max(),
        &TextDisplayItem::text_y_source);
    if (spec.append_judgement && !display.caption_source) {
        auto* verdict = new QCheckBox(QObject::tr("文字末尾显示 OK/NG"), text.parentWidget());
        verdict->setChecked(display.append_judgement);
        QObject::connect(verdict, &QCheckBox::toggled, verdict, [edit](bool enabled) {
            edit([&](auto& draft) { draft.append_judgement = enabled; });
        });
        text.addRow(verdict);
    }
}

} // namespace

void module_display_settings(QVBoxLayout& page, const ModuleDisplayConfig& display, const workflow::Node& node,
    const core::ToolDescriptor& tool, const DisplaySourcePicker& pick, const DisplaySourceLabel& source_label,
    const std::function<void(const ModuleDisplayChange&)>& edit, DisplaySectionState& sections,
    const workflow::Workflow* flow, const core::ToolRegistry* registry)
{
    if (flow && registry && module_display::result_text(&node) == &module_display::condition_text) {
        condition_display_settings(page, module_display::text(display, module_display::condition_text),
            node, tool, *flow, *registry, pick, source_label, edit);
        return;
    }
    const auto definition = module_display::definition(node, tool);
    const auto section = [&](const QString& title) {
        auto* group = new QGroupBox(title, page.parentWidget());
        auto* form = new QFormLayout(group);
        form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
        form->setRowWrapPolicy(QFormLayout::WrapLongRows);
        page.addWidget(group);
        return form;
    };
    if (!definition.graphics.empty()) {
        auto* form = definition.collapsible ? collapsible_form(page, QObject::tr("图像显示"), "blobGraphics", sections.graphics)
                                            : section(QObject::tr("图像显示"));
        for (const auto* spec : definition.graphics) {
            layer(*form, QObject::tr(spec->title), QString::fromLatin1(spec->widget), module_display::layer(display, *spec),
                spec->line_width, [edit, spec](const auto& change) {
                    edit([&](ModuleDisplayConfig& draft) { change(module_display::edit_layer(draft, *spec)); });
                });
        }
    }
    if (definition.texts.empty()) { return; }
    auto* form = definition.collapsible ? collapsible_form(page, QObject::tr("文本显示"), "blobText", sections.text)
                                        : section(QObject::tr("文本显示"));
    for (const auto* spec : definition.texts) {
        const auto item = module_display::text(display, *spec);
        const auto modify = [edit, spec](const auto& change) {
            edit([&](ModuleDisplayConfig& draft) { change(module_display::edit_text(draft, *spec)); });
        };
        const auto id = QString::fromLatin1(spec->prefix) + (spec->per_object ? "Labels" : "Text");
        layer(*form, QObject::tr(spec->title), id, item.layer, false, [modify](const auto& change) {
            modify([&](TextDisplayItem& value) { change(value.layer); });
        });
        text_settings(*form, item, *spec, pick, source_label, modify);
    }
}

} // namespace visionpro::ui
