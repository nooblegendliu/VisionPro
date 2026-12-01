#include "threshold_display_settings.hpp"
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

}

void condition_display_settings(QVBoxLayout& page, const workflow::ConditionDisplay& display,
    const std::function<void(const ConditionDisplayChange&)>& edit)
{
    using workflow::ConditionDisplay;
    auto* group = new QGroupBox(QObject::tr("文本显示"), page.parentWidget());
    auto* form = new QFormLayout(group);
    form->setRowWrapPolicy(QFormLayout::WrapLongRows);
    page.addWidget(group);
    layer(*form, QObject::tr("综合结果"), "conditionText", display, &ConditionDisplay::text, false, edit);
    auto* prefix = new QLineEdit(QString::fromStdString(display.prefix), group);
    prefix->setObjectName("conditionPrefix");
    form->addRow(QObject::tr("文本前缀"), prefix);
    QObject::connect(prefix, &QLineEdit::editingFinished, prefix, [prefix, edit] {
        if (!prefix->isModified()) { return; }
        prefix->setModified(false);
        edit([&](ConditionDisplay& target) { target.prefix = prefix->text().toStdString(); });
    });
    const auto number = [&](const QString& label, int ConditionDisplay::*member, int minimum, int maximum) {
        auto* field = new QSpinBox(group);
        field->setKeyboardTracking(false);
        field->setRange(minimum, maximum);
        field->setValue(display.*member);
        form->addRow(label, field);
        QObject::connect(field, &QSpinBox::valueChanged, field, [edit, member](int value) {
            edit([&](ConditionDisplay& target) { target.*member = value; });
        });
    };
    number(QObject::tr("字号"), &ConditionDisplay::font_size, 1, 512);
    number(QObject::tr("位置 X（px）"), &ConditionDisplay::text_x, 0, std::numeric_limits<int>::max());
    number(QObject::tr("位置 Y（px）"), &ConditionDisplay::text_y, 0, std::numeric_limits<int>::max());
}

void threshold_display_settings(QVBoxLayout& page, const workflow::ThresholdDisplay& display, bool geometry_roi,
    const CoordinatePicker& pick, const std::function<QString(const workflow::IndexOutputReference&)>& source_label,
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
    auto* caption = new QLineEdit(QString::fromStdString(display.caption), text->parentWidget());
    caption->setObjectName("thresholdCaption");
    caption->setAccessibleName(QObject::tr("文本内容"));
    QObject::connect(caption, &QLineEdit::editingFinished, caption, [caption, edit] {
        if (!caption->isModified()) { return; }
        caption->setModified(false);
        edit([&](auto& draft) { draft.caption = caption->text().toStdString(); });
    });
    if (blob) { caption->setPlaceholderText(QObject::tr("支持 {count}、{total_area}、{judgement}")); }
    text->addRow(blob ? QObject::tr("总览模板") : QObject::tr("内容"), caption);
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
    const auto number = [&](const QString& label, const char* id, int ThresholdDisplay::* member, int min, int max,
                            std::optional<workflow::IndexOutputReference> ThresholdDisplay::* source = nullptr) {
        auto* spin = new QSpinBox(text->parentWidget());
        spin->setRange(min, max);
        spin->setKeyboardTracking(false);
        spin->setValue(display.*member);
        spin->setObjectName(QLatin1String(id));
        spin->setAccessibleName(label);
        QObject::connect(spin, &QSpinBox::valueChanged, spin, [member, edit](int n) {
            edit([&](auto& draft) { draft.*member = n; });
        });
        if (!source) { text->addRow(label, spin); return; }
        const auto binding = display.*source;
        auto* row = new QHBoxLayout;
        spin->setVisible(!binding);
        row->addWidget(spin, 1);
        auto* select = new QPushButton(binding ? source_label(*binding) : QObject::tr("订阅…"), text->parentWidget());
        select->setObjectName(QLatin1String(id) + QStringLiteral(".source"));
        select->setAccessibleName(QObject::tr("%1的订阅来源").arg(label));
        select->setToolTip(select->text());
        QObject::connect(select, &QPushButton::clicked, select, [select, pick, edit, source, binding] {
            if (const auto selected = pick(select, binding)) {
                edit([&](auto& draft) { draft.*source = *selected; });
            }
        });
        row->addWidget(select, binding ? 1 : 0);
        if (binding) {
            auto* fixed = new QPushButton(QObject::tr("固定值"), text->parentWidget());
            fixed->setObjectName(QLatin1String(id) + QStringLiteral(".fixed"));
            fixed->setAccessibleName(QObject::tr("%1使用固定值").arg(label));
            QObject::connect(fixed, &QPushButton::clicked, fixed, [edit, source] {
                edit([&](auto& draft) { (draft.*source).reset(); });
            });
            row->addWidget(fixed);
        }
        text->addRow(label, row);
    };
    number(QObject::tr("字号"), "thresholdFontSize", &ThresholdDisplay::font_size, 1, 512);
    number(QObject::tr("位置 X（px）"), "thresholdTextX", &ThresholdDisplay::text_x, 0, std::numeric_limits<int>::max(),
        &ThresholdDisplay::text_x_source);
    number(QObject::tr("位置 Y（px）"), "thresholdTextY", &ThresholdDisplay::text_y, 0, std::numeric_limits<int>::max(),
        &ThresholdDisplay::text_y_source);
}

} // namespace visionpro::ui
