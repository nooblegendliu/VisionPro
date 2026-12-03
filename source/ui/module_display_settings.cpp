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
template<class Display, class Edit>
void layer(QFormLayout& form, const QString& label, const QString& id, const Display& display,
    workflow::OverlayLayer Display::* member, bool line_width, const Edit& edit)
{
    const auto& value = display.*member;
    auto* row = new QHBoxLayout;
    auto* visible = new QCheckBox(label, form.parentWidget());
    visible->setObjectName(id);
    visible->setAccessibleName(QObject::tr("显示%1").arg(label));
    visible->setChecked(value.visible);
    QObject::connect(visible, &QCheckBox::toggled, visible, [member, edit](bool checked) {
        edit([&](auto& draft) { (draft.*member).visible = checked; });
    });
    auto* style = new QPushButton(QObject::tr("样式…"), form.parentWidget());
    style->setObjectName(id + ".style");
    style->setAccessibleName(QObject::tr("%1样式").arg(label));
    QObject::connect(style, &QPushButton::clicked, style, [style, initial = value.style, member, edit, line_width] {
        if (const auto next = choose_display_style(style, initial, line_width)) {
            edit([&](auto& draft) { (draft.*member).style = *next; });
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

template<class Display, class Edit>
void text_settings(QFormLayout& text, const Display& display, const QString& prefix, const QString& caption_id,
    const QString& label, const QString& hint, std::string Display::*caption, const DisplaySourcePicker& picker,
    const DisplaySourceLabel& source_label, const Edit& edit)
{
    auto* field = new QLineEdit(QString::fromStdString(display.*caption), text.parentWidget());
    field->setObjectName(caption_id);
    field->setAccessibleName(label);
    field->setPlaceholderText(hint);
    QObject::connect(field, &QLineEdit::editingFinished, field, [field, caption, edit] {
        if (!field->isModified()) { return; }
        field->setModified(false);
        edit([&](auto& draft) { draft.*caption = field->text().toStdString(); });
    });
    source_row(text, label, caption_id, field, display.caption_source, picker, source_label, true, [edit](auto next) {
        edit([&](auto& draft) { draft.caption_source = std::move(next); });
    });
    const auto number = [&](const QString& label, QString id, int Display::* member, int min, int max,
                            std::optional<workflow::IndexOutputReference> Display::* source = nullptr) {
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
    number(QObject::tr("字号"), prefix + "FontSize", &Display::font_size, 1, 512);
    number(QObject::tr("位置 X（px）"), prefix + "TextX", &Display::text_x, 0, std::numeric_limits<int>::max(),
        &Display::text_x_source);
    number(QObject::tr("位置 Y（px）"), prefix + "TextY", &Display::text_y, 0, std::numeric_limits<int>::max(),
        &Display::text_y_source);
}

}

void condition_display_settings(QVBoxLayout& page, const workflow::ConditionDisplay& display,
    const DisplaySourcePicker& pick, const DisplaySourceLabel& source_label,
    const std::function<void(const ConditionDisplayChange&)>& edit)
{
    using workflow::ConditionDisplay;
    auto* group = new QGroupBox(QObject::tr("文本显示"), page.parentWidget());
    auto* form = new QFormLayout(group);
    form->setRowWrapPolicy(QFormLayout::WrapLongRows);
    page.addWidget(group);
    layer(*form, QObject::tr("综合结果"), "conditionText", display, &ConditionDisplay::text, false, edit);
    text_settings(*form, display, "condition", "conditionPrefix", QObject::tr("文本内容"), {}, &ConditionDisplay::prefix, pick, source_label, edit);
    if (!display.caption_source) {
        auto* verdict = new QCheckBox(QObject::tr("文字末尾显示 OK/NG"), group);
        verdict->setChecked(display.append_judgement);
        QObject::connect(verdict, &QCheckBox::toggled, verdict, [edit](bool enabled) {
            edit([&](auto& draft) { draft.append_judgement = enabled; });
        });
        form->addRow(verdict);
    }
}

void threshold_display_settings(QVBoxLayout& page, const workflow::ThresholdDisplay& display, bool geometry_roi,
    const DisplaySourcePicker& pick, const DisplaySourceLabel& source_label,
    const std::function<void(const ThresholdDisplayChange&)>& edit, const workflow::BlobDisplay* blob,
    const std::function<void(const BlobDisplayChange&)>& edit_blob, std::array<bool, 3>* sections)
{
    using workflow::OverlayLayer;
    using workflow::ThresholdDisplay;
    const auto section = [&](const QString& title) {
        auto* group = new QGroupBox(title, page.parentWidget());
        auto* form = new QFormLayout(group);
        form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
        form->setRowWrapPolicy(QFormLayout::WrapLongRows);
        page.addWidget(group);
        return form;
    };
    auto* graphics = sections ? collapsible_form(page, QObject::tr("图像显示"), "blobGraphics", (*sections)[1])
                             : section(QObject::tr("图像显示"));
    if (geometry_roi) {
        layer(*graphics, QObject::tr("检测区域"), "thresholdDetection", display, &ThresholdDisplay::detection, true, edit);
    }
    if (geometry_roi || blob) {
        layer(*graphics, QObject::tr("屏蔽区"), "thresholdShields", display, &ThresholdDisplay::shields, true, edit);
    }
    layer(*graphics, QObject::tr("区域掩膜"), "thresholdMask", display, &ThresholdDisplay::mask, false, edit);
    if (blob) {
        using workflow::BlobDisplay;
        layer(*graphics, QObject::tr("轴对齐框"), "blobBounds", *blob, &BlobDisplay::bounds, true, edit_blob);
        layer(*graphics, QObject::tr("旋转框"), "blobRotatedBox", *blob, &BlobDisplay::rotated_box, true, edit_blob);
        layer(*graphics, QObject::tr("质心"), "blobCentroid", *blob, &BlobDisplay::centroid, true, edit_blob);
        layer(*graphics, QObject::tr("轮廓（依赖轮廓输出）"), "blobContours", *blob, &BlobDisplay::contours, true, edit_blob);
    }
    auto* text = sections ? collapsible_form(page, QObject::tr("文本显示"), "blobText", (*sections)[2])
                         : section(QObject::tr("文本显示"));
    layer(*text, QObject::tr("文本"), "thresholdText", display, &ThresholdDisplay::text, false, edit);
    text_settings(*text, display, "threshold", "thresholdCaption", blob ? QObject::tr("总览模板") : QObject::tr("内容"),
        blob ? QObject::tr("支持 {count}、{total_area}、{judgement}") : QString{}, &ThresholdDisplay::caption, pick, source_label, edit);
    if (blob) {
        layer(*text, QObject::tr("逐体文字"), "blobLabels", *blob, &workflow::BlobDisplay::labels, false, edit_blob);
        auto* format = new QLineEdit(QString::fromStdString(blob->label_template), text->parentWidget());
        format->setAccessibleName(QObject::tr("逐体模板"));
        format->setPlaceholderText(QObject::tr("支持 {ordinal}、{area}"));
        QObject::connect(format, &QLineEdit::editingFinished, format, [format, edit_blob] {
            if (!format->isModified()) { return; }
            format->setModified(false);
            edit_blob([&](auto& draft) { draft.label_template = format->text().toStdString(); });
        });
        text->addRow(QObject::tr("逐体模板"), format);
    }
}

} // namespace visionpro::ui
