#include "threshold_display_settings.hpp"
#include "image_output_settings.hpp"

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

void threshold_display_settings(QVBoxLayout& page, const workflow::ThresholdDisplay& display, bool geometry_roi,
    const CoordinatePicker& pick, const std::function<QString(const workflow::IndexOutputReference&)>& source_label,
    const std::function<void(const ThresholdDisplayChange&)>& edit)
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
    const auto layer = [&](QFormLayout& form, const QString& label, const QString& id,
                           OverlayLayer ThresholdDisplay::* member, bool line_width) {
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
    };
    auto* graphics = section(QObject::tr("图像显示"));
    if (geometry_roi) {
        layer(*graphics, QObject::tr("检测区域"), "thresholdDetection", &ThresholdDisplay::detection, true);
        layer(*graphics, QObject::tr("屏蔽区"), "thresholdShields", &ThresholdDisplay::shields, true);
    }
    layer(*graphics, QObject::tr("区域掩膜"), "thresholdMask", &ThresholdDisplay::mask, false);
    auto* text = section(QObject::tr("文本显示"));
    layer(*text, QObject::tr("文本"), "thresholdText", &ThresholdDisplay::text, false);
    auto* caption = new QLineEdit(QString::fromStdString(display.caption), text->parentWidget());
    caption->setObjectName("thresholdCaption");
    caption->setAccessibleName(QObject::tr("文本内容"));
    QObject::connect(caption, &QLineEdit::editingFinished, caption, [caption, edit] {
        if (!caption->isModified()) { return; }
        caption->setModified(false);
        edit([&](auto& draft) { draft.caption = caption->text().toStdString(); });
    });
    text->addRow(QObject::tr("内容"), caption);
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
