#include "display_style_editor.hpp"

#include <QColor>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QSpinBox>

namespace visionpro::ui {

std::optional<core::DisplayItemStyle> choose_display_style(QWidget* parent, const core::DisplayItemStyle& initial, bool line_width)
{
    QDialog dialog(parent);
    dialog.setWindowTitle(QObject::tr("显示项样式"));
    QFormLayout form(&dialog);
    const auto color = [&](const QString& label, const std::string& value, const char* name) {
        auto* field = new QLineEdit(QString::fromStdString(value), &dialog);
        field->setObjectName(QLatin1String(name));
        field->setPlaceholderText(QObject::tr("沿用默认颜色"));
        form.addRow(label,field);
        return field;
    };
    auto* base = color(QObject::tr("默认颜色"),initial.color,"layerColor");
    auto* ok = color(QObject::tr("OK 颜色"),initial.ok_color,"layerOkColor");
    auto* ng = color(QObject::tr("NG 颜色"),initial.ng_color,"layerNgColor");
    auto* opacity = new QSpinBox(&dialog);
    opacity->setObjectName("layerOpacity");
    opacity->setRange(0,100);
    opacity->setSuffix("%");
    opacity->setValue(initial.opacity);
    form.addRow(QObject::tr("不透明度"),opacity);
    auto* width = new QSpinBox(&dialog);
    width->setObjectName("layerThickness");
    width->setRange(1,64);
    width->setValue(initial.thickness);
    if (line_width) { form.addRow(QObject::tr("线宽（px）"),width); }
    else { width->hide(); }
    auto* error = new QLabel(&dialog);
    form.addRow(error);
    QDialogButtonBox buttons(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    form.addRow(&buttons);
    QObject::connect(&buttons,&QDialogButtonBox::rejected,&dialog,&QDialog::reject);
    QObject::connect(&buttons,&QDialogButtonBox::accepted,&dialog,[&] {
        for (auto* entry : {base,ok,ng}) {
            const auto text = entry->text().trimmed();
            if (!text.isEmpty() && (text.size() != 7 || !text.startsWith('#') || !QColor::isValidColorName(text))) {
                error->setText(QObject::tr("颜色应使用 #RRGGBB 格式。"));
                entry->setFocus();
                return;
            }
        }
        dialog.accept();
    });
    if (dialog.exec() != QDialog::Accepted) { return {}; }
    auto style = initial;
    style.color = base->text().trimmed().toStdString();
    style.ok_color = ok->text().trimmed().toStdString();
    style.ng_color = ng->text().trimmed().toStdString();
    style.opacity = opacity->value();
    style.thickness = width->value();
    return style;
}

} // namespace visionpro::ui
