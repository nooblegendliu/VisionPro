#pragma once

#include <QCheckBox>
#include <QComboBox>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QScrollArea>
#include <QToolButton>
#include <QVBoxLayout>

namespace visionpro::ui::camera_form {

inline QCheckBox* toggle(const char* name)
{
    auto* box = new QCheckBox;
    box->setObjectName(name);
    box->setProperty("commSwitch", true);
    box->setFixedSize(35, 19);
    return box;
}

inline QLineEdit* reading(const char* name = "")
{
    auto* value = new QLineEdit;
    value->setObjectName(name);
    value->setReadOnly(true);
    value->setFocusPolicy(Qt::NoFocus);
    value->setPlaceholderText(QStringLiteral("—"));
    return value;
}

inline QComboBox* choices(const QStringList& items = {})
{
    auto* box = new QComboBox;
    box->addItems(items);
    box->setEnabled(false);
    box->setPlaceholderText(QStringLiteral("—"));
    box->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    return box;
}

inline QToolButton* icon_button(const char* name, const QString& hint, const QIcon& icon)
{
    auto* button = new QToolButton;
    button->setObjectName(name);
    button->setAccessibleName(hint);
    button->setToolTip(hint);
    button->setAutoRaise(true);
    button->setIcon(icon);
    button->setIconSize({18,18});
    return button;
}

inline QPushButton* button(const QString& title, const char* name = "")
{
    auto* action = new QPushButton(title);
    action->setObjectName(name);
    action->setAutoDefault(false);
    action->setEnabled(false);
    return action;
}

class Form {
public:
    Form()
    {
        auto* body = new QWidget;
        body->setAutoFillBackground(true);
        body->setBackgroundRole(QPalette::Window);
        layout_ = new QVBoxLayout(body);
        layout_->setContentsMargins(28, 0, 28, 18);
        layout_->setAlignment(Qt::AlignTop);
        layout_->setSpacing(1);
        scroll->setWidgetResizable(true);
        scroll->setFrameShape(QFrame::NoFrame);
        scroll->setWidget(body);
        scroll->viewport()->setBackgroundRole(QPalette::Window);
    }
    QWidget* group(const QString& text, bool nested = false)
    {
        auto* heading = new QWidget;
        auto* stack = new QVBoxLayout(heading);
        stack->setContentsMargins(0,0,0,0);
        stack->setSpacing(1);
        if (layout_->count() && !nested) {
            stack->addSpacing(12);
            auto* separator = new QFrame;
            separator->setFrameShape(QFrame::HLine);
            separator->setFixedHeight(1);
            separator->setStyleSheet("background:#d7dade;border:0");
            stack->addWidget(separator);
        }
        stack->addSpacing(nested ? 6 : 14);
        auto* label = new QLabel(text);
        if (nested) label->setIndent(16);
        label->setProperty("cameraHeading", true);
        stack->addWidget(label);
        stack->addSpacing(6);
        layout_->addWidget(heading);
        return heading;
    }
    QWidget* row(const QString& name, QWidget* input, QWidget* action = nullptr, QVBoxLayout* target = nullptr)
    {
        auto* widget = new QWidget;
        auto* line = new QHBoxLayout(widget);
        line->setContentsMargins(0,0,0,0);
        line->setSpacing(8);
        widget->setMinimumHeight(37);
        auto* label = new QLabel(name);
        label->setTextFormat(Qt::PlainText);
        label->setFixedWidth(150);
        label->setWordWrap(true);
        label->setToolTip(name);
        label->setBuddy(input);
        input->setAccessibleName(name);
        line->addWidget(label);
        auto* field = new QWidget;
        field->setMaximumWidth(380);
        auto* controls = new QHBoxLayout(field);
        controls->setSpacing(6);
        controls->setContentsMargins(0,0,0,0);
        controls->addWidget(input, 1);
        if (qobject_cast<QCheckBox*>(input)) controls->addStretch();
        if (action) controls->addWidget(action);
        line->addWidget(field, 1);
        (target ? target : layout_)->addWidget(widget);
        return widget;
    }
    QVBoxLayout* favorites()
    {
        auto* groups = new QVBoxLayout;
        groups->setSpacing(2);
        layout_->addLayout(groups);
        return groups;
    }
    void actions(std::initializer_list<QPushButton*> buttons)
    {
        auto* line = new QHBoxLayout;
        line->setSpacing(10);
        line->setContentsMargins(0,9,0,2);
        for (auto* action : buttons) {
            action->setMinimumWidth(88);
            line->addWidget(action);
        }
        line->addStretch();
        layout_->addLayout(line);
    }
    QLabel* error()
    {
        auto* label = new QLabel;
        label->setTextFormat(Qt::PlainText);
        label->setProperty("commError", true);
        label->setWordWrap(true);
        label->hide();
        layout_->addWidget(label);
        return label;
    }
    QScrollArea* scroll = new QScrollArea;
private:
    QVBoxLayout* layout_;
};

} // namespace visionpro::ui::camera_form
