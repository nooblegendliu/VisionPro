#pragma once

#include <QAction>
#include <QDialog>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QLocale>
#include <QMenu>
#include <QMouseEvent>
#include <QPalette>
#include <QSpinBox>
#include <QToolButton>
#include <QWindow>
#include <cmath>
#include <limits>

namespace visionpro::ui::debug_widgets {

// These controls belong to the two debug dialogs. Editor and image palettes
// stay independent, including when the system color scheme changes.
inline void style_dialog(QDialog& dialog)
{
    auto p = dialog.palette();
    p.setColor(QPalette::Window, QColor(0xf1f1f1));
    p.setColor(QPalette::Base, QColor(0xfafafa));
    p.setColor(QPalette::AlternateBase, QColor(0xe5e5e5));
    p.setColor(QPalette::Button, QColor(0xebebeb));
    p.setColor(QPalette::Mid, QColor(0xb8b8b8));
    p.setColor(QPalette::Light, QColor(0xffffff));
    p.setColor(QPalette::Dark, QColor(0x999999));
    p.setColor(QPalette::Highlight, QColor(0xf9dbc7));
    p.setColor(QPalette::Accent, QColor(0xd45b00));
    p.setColor(QPalette::HighlightedText, QColor(0x232323));
    p.setColor(QPalette::PlaceholderText, QColor(0x777777));
    for (auto role : {QPalette::Text, QPalette::ButtonText, QPalette::WindowText}) {
        p.setColor(role, QColor(0x353535));
        p.setColor(QPalette::Disabled, role, QColor(0x898989));
    }
    dialog.setPalette(p);
    dialog.setStyleSheet(QStringLiteral(R"(
        #debugCaption { background: #252525; border-top: 1px solid #da4e23; }
        #debugCaption QLabel { color: #fafafa; padding-left: 8px; }
        #debugClose { color: white; border: none; background: transparent; font-size: 17px; }
        #debugClose:hover, #debugClose:focus { background: #c74531; }
        #debugGroupHeader, #debugOutputHeader { background: #f9f9fa; border-bottom: 1px solid #d8d8d8; }
        #debugParameterGroup::tab, #flowConfigurationTabs QTabBar::tab {
            padding: 0 9px; min-height: 30px; background: #fafafa;
            border-bottom: 2px solid transparent; color: #424242;
        }
        #debugParameterGroup::tab:selected, #flowConfigurationTabs QTabBar::tab:selected, #debugOutputTitle {
            background: #fceddf; border-bottom: 2px solid #ef7525; color: #242424;
        }
        #debugOutputTitle { padding: 0 10px; }
        #debugOutputHeader QToolButton, #debugGroupHeader QToolButton {
            border: none; color: #515151; background: transparent; padding: 3px;
        }
        #debugOutputHeader QToolButton:hover, #debugGroupHeader QToolButton:hover { background: #e4e4e4; }
        #debugOutputFilter::menu-indicator, #debugGroupList::menu-indicator { image: none; width: 0; }
        #debugFields, #debugParameterRows, #debugOutputArea { border: none; background: #fbfbfb; }
        #debugParameterRow { background: #fbfbfb; border-bottom: 1px solid transparent; }
        #debugParameterRow:hover { background: #f2f2f2; }
        #debugParameterRow[current="true"] { background: #eeeeee; border-bottom: 1px solid #ee8e4e; }
        #debugParameterRow QLineEdit#inlineConstant, #debugParameterRow QComboBox, #debugParameterRow QSpinBox {
            border: 1px solid #d7d7d7; background: white; padding: 1px 5px; min-height: 20px;
        }
        #debugParameterRow QLineEdit#inlineConstant:focus, #debugParameterRow QComboBox:focus,
        #debugParameterRow QSpinBox:focus { border-color: #e27b30; }
        #debugParameterRow QComboBox::drop-down { border: 0; width: 17px; }
        #debugParameterRow QLineEdit#inlineConstant[adjustable="true"], #debugParameterRow QSpinBox { padding-right: 18px; }
        #debugParameterRow QToolButton { border: none; padding: 0; color: #ae9078; background: transparent; }
        #debugParameterRow QToolButton:hover { background: #fcebdc; color: #da6916; }
        #debugParameterRow QCheckBox::indicator {
            width: 34px; height: 16px; border: 1px solid #b5b5b5; border-radius: 2px;
            background: qlineargradient(x1:0,y1:0,x2:1,y2:0,stop:0 #ededed,stop:0.44 white,stop:0.46 #999999,stop:0.51 #b5b5b5,stop:1 #c4c4c4);
        }
        #debugParameterRow QCheckBox::indicator:checked {
            background: qlineargradient(x1:0,y1:0,x2:1,y2:0,stop:0 #f97800,stop:0.51 #ff890c,stop:0.54 #c06b13,stop:0.56 #ffffff,stop:1 #eeeeee);
        }
        #debugParameterRow QCheckBox::indicator:focus { border: 1px solid #d96216; }
        #constantError { color: #ab341c; }
        #debugFields QScrollBar:vertical, #debugOutputs QScrollBar:vertical { width: 9px; background: #ededed; margin: 0; }
        #debugFields QScrollBar::handle:vertical { background: #494949; min-height: 25px; border-radius: 2px; }
        #debugOutputs QScrollBar::handle:vertical { background: #bfbfbf; min-height: 16px; border-radius: 2px; }
        #debugFields QScrollBar::sub-line:vertical, #debugFields QScrollBar::add-line:vertical,
        #debugOutputs QScrollBar::sub-line:vertical, #debugOutputs QScrollBar::add-line:vertical { height: 0; }
        #debugOutputs { background: #ededed; alternate-background-color: #e1e1e1; border: none; outline: none; }
        #debugOutputs::item { padding: 0 6px; border-right: 1px solid #d8d8d8; }
        #debugFooter { background: #e4e4e6; border-top: 1px solid #ccccce; }
        #debugFooter QPushButton {
            min-width: 48px; min-height: 21px; border: 1px solid #bcbcbc;
            border-radius: 2px; padding: 0 5px; background: #e1e1e1;
        }
        #debugFooter QPushButton:hover, #debugFooter QPushButton:focus { border-color: #e27b30; background: #fff2e6; }
        #debugFooter QPushButton:pressed { background: #fcd4b6; }
        #debugFooter QPushButton:disabled { color: #949494; }
        #debugColumns::handle, #debugPreviewResults::handle { background: #dedede; }
        #debugColumns::handle:hover, #debugPreviewResults::handle:hover { background: #ec8a45; }
    )"));
}

// Keep the inspector's full 64-bit precision, validation and undo path.
inline void step_number(QLineEdit& line, bool integer, int delta)
{
    auto locale = line.locale();
    locale.setNumberOptions(locale.numberOptions() | QLocale::OmitGroupSeparator | QLocale::RejectGroupSeparator);
    bool ok = false;
    if (integer) {
        const auto value = locale.toLongLong(line.text(), &ok);
        if (!ok || (delta > 0 && value == std::numeric_limits<qlonglong>::max())
            || (delta < 0 && value == std::numeric_limits<qlonglong>::min())) { return; }
        line.setText(locale.toString(value + delta));
    } else {
        const auto value = locale.toDouble(line.text(), &ok);
        if (!ok || !std::isfinite(value + delta) || value + delta == value) { return; }
        line.setText(locale.toString(value + delta, 'g', QLocale::FloatingPointShortest));
    }
    line.setModified(true);
    emit line.editingFinished();
}

inline void add_number_buttons(QWidget* input, bool integer)
{
    auto* spin = qobject_cast<QSpinBox*>(input);
    auto* line = qobject_cast<QLineEdit*>(input);
    if (!spin && !line) { return; }
    if (spin) { spin->setButtonSymbols(QAbstractSpinBox::NoButtons); }
    input->setProperty("adjustable", true);
    auto* row = new QHBoxLayout(input);
    row->setContentsMargins(0, 2, 1, 2);
    row->addStretch();
    auto* column = new QVBoxLayout;
    column->setSpacing(0);
    row->addLayout(column);
    for (const int delta : {1, -1}) {
        auto* button = new QToolButton(input);
        button->setObjectName(delta > 0 ? "debugStepUp" : "debugStepDown");
        button->setAccessibleName(delta > 0 ? QObject::tr("增大") : QObject::tr("减小"));
        button->setArrowType(delta > 0 ? Qt::UpArrow : Qt::DownArrow);
        button->setFixedWidth(16);
        button->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Ignored);
        button->setFocusPolicy(Qt::NoFocus);
        column->addWidget(button);
        QObject::connect(button, &QToolButton::clicked, input, [=] {
            input->setFocus(Qt::MouseFocusReason);
            if (spin) { spin->stepBy(delta); }
            else { step_number(*line, integer, delta); }
        });
    }
}

class Caption final : public QWidget {
public:
    explicit Caption(QDialog& dialog) : QWidget(&dialog)
    {
        setObjectName("debugCaption");
        setAttribute(Qt::WA_StyledBackground);
        auto* row = new QHBoxLayout(this);
        row->setContentsMargins(0, 0, 0, 0);
        auto* title = new QLabel(dialog.windowTitle(), this);
        title->setTextFormat(Qt::PlainText);
        title->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
        title->setAttribute(Qt::WA_TransparentForMouseEvents);
        connect(&dialog, &QWidget::windowTitleChanged, title, &QLabel::setText);
        row->addWidget(title, 1);
        auto* close = new QToolButton(this);
        close->setObjectName("debugClose");
        close->setText("×");
        close->setAccessibleName(tr("关闭"));
        close->setToolTip(tr("关闭（Esc）"));
        close->setFixedSize(38, qMax(28, fontMetrics().height()+8));
        connect(close, &QToolButton::clicked, &dialog, &QDialog::reject);
        row->addWidget(close);
    }
protected:
    void mousePressEvent(QMouseEvent* event) override
    {
        if (event->button() == Qt::LeftButton && window()->windowHandle()) {
            window()->windowHandle()->startSystemMove();
        } else { QWidget::mousePressEvent(event); }
    }
    void mouseDoubleClickEvent(QMouseEvent* event) override
    {
        if (event->button() != Qt::LeftButton) { QWidget::mouseDoubleClickEvent(event); return; }
        if (window()->isMaximized()) { window()->showNormal(); } else { window()->showMaximized(); }
    }
};

// Keep the list open so several flows and outputs can be chosen in one pass.
class OutputMenu final : public QMenu {
public:
    using QMenu::QMenu;
protected:
    void mouseReleaseEvent(QMouseEvent* event) override
    {
        if (event->button() == Qt::LeftButton && toggle(actionAt(event->position().toPoint()))) { return; }
        QMenu::mouseReleaseEvent(event);
    }
    void keyPressEvent(QKeyEvent* event) override
    {
        if (event->key() == Qt::Key_Space && toggle(activeAction())) { return; }
        QMenu::keyPressEvent(event);
    }
private:
    static bool toggle(QAction* action)
    {
        if (!action || !action->isEnabled() || !action->isCheckable()) { return false; }
        action->toggle();
        return true;
    }
};
} // namespace visionpro::ui::debug_widgets
