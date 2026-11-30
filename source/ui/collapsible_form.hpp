#pragma once

#include <QFormLayout>
#include <QToolButton>
#include <QVBoxLayout>

namespace visionpro::ui {

inline QFormLayout* collapsible_form(QVBoxLayout& page, const QString& title, const char* name, bool& expanded)
{
    auto* button = new QToolButton(page.parentWidget());
    button->setObjectName(QString::fromLatin1(name));
    button->setText(title);
    button->setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    button->setCheckable(true);
    button->setChecked(expanded);
    page.addWidget(button);
    auto* contents = new QWidget(page.parentWidget());
    contents->setProperty("disclosure", button->objectName());
    auto* form = new QFormLayout(contents);
    form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
    form->setRowWrapPolicy(QFormLayout::WrapLongRows);
    page.addWidget(contents);
    const auto toggle = [contents, button, &expanded](bool open) {
        expanded = open;
        contents->setVisible(open);
        button->setArrowType(open ? Qt::DownArrow : Qt::RightArrow);
    };
    toggle(expanded);
    QObject::connect(button, &QToolButton::toggled, contents, toggle);
    return form;
}

} // namespace visionpro::ui
