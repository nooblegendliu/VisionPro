#include "communication_workspace.hpp"
#include "communication_automation_editor.hpp"
#include "communication_package_dialog.hpp"
#include "communication_signal_editor.hpp"
#include "global_trigger_editor.hpp"
#include "named_send_editor.hpp"
#include "prototype_icons.hpp"
#include "workspace_appearance.hpp"
#include "workspace_style.hpp"

#include <QAbstractItemView>
#include <QAction>
#include <QButtonGroup>
#include <QDialog>
#include <QDialogButtonBox>
#include <QPushButton>
#include <QLabel>
#include <QComboBox>
#include <QContextMenuEvent>
#include <QLineEdit>
#include <QMenu>
#include <QPointer>
#include <QScrollArea>
#include <QMouseEvent>
#include <QScreen>
#include <QStackedWidget>
#include <QToolButton>
#include <QVBoxLayout>
#include <QWindow>
#include <utility>

namespace visionpro::ui {
namespace {
// A native right press can switch editors before customContextMenuRequested,
// including a second attempt to leave a dirty form after the user cancelled.
class RowMenuFilter final : public QObject {
public:
    explicit RowMenuFilter(QAbstractItemView* list) : QObject(list), list_(list)
    {
        list_->setContextMenuPolicy(Qt::CustomContextMenu);
        list_->viewport()->installEventFilter(this);
    }

    bool eventFilter(QObject*, QEvent* event) override
    {
        if (event->type() == QEvent::ContextMenu) {
            return static_cast<QContextMenuEvent*>(event)->reason() == QContextMenuEvent::Mouse;
        }
        if (event->type() != QEvent::MouseButtonPress && event->type() != QEvent::MouseButtonDblClick
            && event->type() != QEvent::MouseButtonRelease) return false;
        const auto* mouse = static_cast<QMouseEvent*>(event);
        if (mouse->button() != Qt::RightButton) return false;
        const auto point = mouse->position().toPoint();
        if (event->type() == QEvent::MouseButtonRelease) {
            const auto index = std::exchange(pressed_, QPersistentModelIndex{});
            if (mouse->buttons() == Qt::NoButton && index.isValid() && index == list_->indexAt(point)) {
                emit list_->customContextMenuRequested(point);
            }
        } else {
            pressed_ = list_->indexAt(point);
        }
        return true;
    }
private:
    QAbstractItemView* list_;
    QPersistentModelIndex pressed_;
};

void style_dialog(QDialog& dialog, bool main)
{
    dialog.setWindowFlag(Qt::FramelessWindowHint);
    dialog.setPalette(configuration_palette());
    auto font = dialog.font();
    font.setFamilies({"Segoe UI", "Microsoft YaHei", "Microsoft YaHei UI", "DengXian"});
    font.setPixelSize(13);
    font.setWeight(QFont::Normal);
    dialog.setFont(font);
    dialog.setProperty("commWindow", true);
    dialog.setProperty("commModal", !main);
    dialog.setStyleSheet(QStringLiteral(R"(
        QDialog[commWindow="true"] { background:#f1f2f4; color:#282c32; }
        QDialog[commModal="true"] { background:#f4f5f6; }
        QMenu { background:white; color:#333; border:1px solid #d4d8dd; padding:4px; min-width:150px; }
        QMenu::item { padding:6px 18px; border-radius:3px; }
        QMenu::item:selected { background:#fff1e2; }
        QMenu::item:disabled { color:#727881; }
        QMenu::separator { margin:4px 0; height:1px; background:#d4d8dd; }
        QScrollBar { border:none; background:transparent; margin:0; }
        QScrollBar:vertical { width:9px; }
        QScrollBar:horizontal { height:9px; }
        QScrollBar::handle { background:#b4bac2; border-radius:3px; }
        QScrollBar::handle:vertical { min-height:26px; margin:0 1px; }
        QScrollBar::handle:horizontal { min-width:26px; margin:1px 0; }
        QScrollBar::handle:hover { background:#929aa4; }
        QScrollBar::add-line, QScrollBar::sub-line { height:0; width:0; }
        QScrollBar::add-page, QScrollBar::sub-page { background:transparent; }
        QLabel[commHeading="true"] { font-weight:600; font-size:14px; color:#282c32; }
        QLabel[commMuted="true"] { color:#666e78; font-size:12px; }
        QPushButton, QToolButton[commAdd="true"] {
            color:#282c32;
            border:1px solid #c9ccd2; border-radius:3px; padding:0 11px; min-height:27px;
            background:qlineargradient(x1:0,y1:0,x2:0,y2:1,stop:0 #fff,stop:1 #f3f3f4);
        }
        QPushButton:hover, QToolButton[commAdd="true"]:hover { background:#fff5e9; border-color:#e39850; }
        QPushButton:pressed, QToolButton[commAdd="true"]:pressed { background:#ffdfc0; }
        QPushButton:focus, QToolButton[commAdd="true"]:focus { border-color:#eba262; }
        QPushButton[commPrimary="true"]:enabled { color:white; font-weight:600; background:#ea750b; border-color:#de6b05; }
        QPushButton[commPrimary="true"]:enabled:hover { background:#d76702; border-color:#c25f02; }
        QPushButton:disabled, QToolButton[commAdd="true"]:disabled { color:#666e78; background:#ebedf0; border-color:#d4d8dd; }
        QPushButton[commAdd="true"], QToolButton[commAdd="true"] {
            padding:0; min-height:20px; min-width:20px; max-height:20px; max-width:20px;
        }
        QLineEdit, QComboBox, QSpinBox, QDoubleSpinBox {
            background:white; color:#282c32; border:1px solid #c4c8ce; border-radius:3px;
            padding:0 7px; min-height:27px;
        }
        QLineEdit, QComboBox, QSpinBox, QDoubleSpinBox, QPlainTextEdit, QComboBox QAbstractItemView {
            selection-background-color:#ffdfc0; selection-color:#282c32;
        }
        QComboBox { combobox-popup:0; padding-right:2px; }
        QComboBox QAbstractItemView {
            background:white; color:#282c32; border:1px solid #c4c8ce; padding:2px;
            outline:0; selection-background-color:#f8ebdc; selection-color:#282c32;
        }
        QComboBox QAbstractItemView::item { min-height:24px; padding:1px 5px; }
        QComboBox QAbstractItemView::item:disabled { color:#727881; }
        QComboBox::drop-down { width:18px; border:0; }
        QComboBox::down-arrow { width:9px; height:5px; image:url(:/workspace/icons/down.svg); }
        QSpinBox::up-button, QDoubleSpinBox::up-button, QSpinBox::down-button, QDoubleSpinBox::down-button {
            width:17px; border:none; background:transparent;
        }
        QSpinBox::up-arrow, QDoubleSpinBox::up-arrow { image:url(:/workspace/icons/up.svg); width:7px; height:4px; }
        QSpinBox::down-arrow, QDoubleSpinBox::down-arrow { image:url(:/workspace/icons/down.svg); width:7px; height:4px; }
        QComboBox QLineEdit, QAbstractSpinBox QLineEdit { padding:0; min-height:0; border:0; background:transparent; }
        QLineEdit:disabled, QComboBox:disabled, QSpinBox:disabled, QDoubleSpinBox:disabled {
            background:#edeff1; color:#666e78; border-color:#d3d6db;
        }
        QLineEdit:focus, QComboBox:focus, QSpinBox:focus, QDoubleSpinBox:focus { border-color:#ea750b; }
        QCheckBox::indicator, QRadioButton::indicator { width:15px; height:15px; }
        QCheckBox[commSwitch="true"] { spacing:0; padding:0; }
        QCheckBox[commSwitch="true"]::indicator { width:35px; height:19px; image:url(:/workspace/icons/comm-off.svg); }
        QCheckBox[commSwitch="true"]::indicator:checked { image:url(:/workspace/icons/comm-on.svg); }
        QTabWidget::pane { border:0; border-top:1px solid #d4d8dd; }
        QTabBar::tab {
            background:transparent; color:#46535e; min-height:33px; padding:0 15px;
            border:0; border-bottom:3px solid transparent; font-weight:600;
        }
        QTabBar::tab:hover { background:#fff5e9; }
        QTabBar::tab:selected { background:#f8ebdc; color:#282c32; border-bottom-color:#ea750b; }
        QTabBar::tab:disabled { color:#666e78; }
        QHeaderView::section {
            background:#e7e9ec; color:#282c32; font-weight:500; border:0;
            border-right:1px solid #d4d8dd; border-bottom:1px solid #d4d8dd; padding:5px 6px;
        }
        QTreeWidget#communicationImportItems, QPlainTextEdit#communicationImportDetail,
        QDialog#globalTriggerDialog QTableWidget, QListWidget#triggerTargets, QTableWidget#triggerInputTable,
        QListWidget#deviceReferences {
            background:white; border:1px solid #d4d8dd; color:#282c32; selection-background-color:#f8ebdc;
            selection-color:#282c32; gridline-color:#d4d8dd;
        }
        QTreeWidget#communicationImportItems::item { min-height:33px; }
        QListWidget#deviceReferences::item, QListWidget#triggerTargets::item { min-height:28px; padding:0 6px; }
        QWidget#communicationNavigation { background:#e6e8eb; border-right:1px solid #d4d7db; }
        #communicationNavigation QToolButton {
            border:0; border-left:3px solid transparent; border-bottom:1px solid #dadde1;
            background:transparent; padding:0 3px 0 0; color:#4e545c;
        }
        #communicationNavigation QToolButton:hover { background:#f9fafb; }
        #communicationNavigation QToolButton:checked { background:#fff7ee; color:#c35b00; border-left-color:#ea750b; font-weight:600; }
        #communicationNavigation QToolButton:focus { outline:1px solid #ea750b; outline-offset:-2px; }
        QWidget#communicationHeader { background:#252525; border-top:2px solid #e14535; }
        #communicationHeader QLabel { background:transparent; color:#f5f6f7; font-size:14px; font-weight:500; }
        QWidget#communicationHeader[secondary="true"] { background:#26282c; border-color:#d54d30; }
        #communicationHeader[secondary="true"] QLabel { font-size:13px; font-weight:600; }
        #communicationHeader QToolButton { background:transparent; color:white; border:none; padding:0; border-radius:3px; }
        #communicationHeader QToolButton:hover { background:#393b3e; }
        #communicationHeader QToolButton#commClose:hover { background:#c73d31; }
        #communicationDevicesPage QSplitter::handle { background:#d4d8dd; }
        #communicationDevicesPage QTreeWidget#solutionResourceTree,
        #communicationDevicesPage QTreeView#controllerResourceTree { border:none; background:transparent; outline:none; }
        #solutionResourceTree::item, #controllerResourceTree::item {
            border-left:3px solid transparent; height:36px; padding:0 4px; color:#41464d;
        }
        #solutionResourceTree::item:hover, #controllerResourceTree::item:hover { background:#e8eaed; }
        #solutionResourceTree::item:selected, #controllerResourceTree::item:selected {
            background:#dedfe1; border-left-color:#ea750b; color:#282c32;
        }
        QToolButton#deviceOptions { border:0; background:transparent; }
        QToolButton#deviceOptions:hover { background:#fff5e9; }
        QGroupBox#endpointGroup { border:0; border-top:1px solid #dde0e4; margin-top:10px; padding-top:10px; }
        QGroupBox#endpointGroup::title { subcontrol-origin:margin; padding-right:12px; font-weight:600; color:#24292e; }
        QLabel#endpointError, QLabel#communicationSignalError, QLabel[commError="true"] { color:#bc3829; font-size:12px; }
    )"));
}

class TitleBar final : public QWidget {
public:
    TitleBar(QDialog& owner, const QString& title, bool main) : QWidget(&owner), owner_(owner)
    {
        style_dialog(owner, main);
        setObjectName("communicationHeader");
        setProperty("secondary", !main);
        setAttribute(Qt::WA_StyledBackground);
        setFixedHeight(main ? 36 : 35);
        row_ = new QHBoxLayout(this);
        row_->setContentsMargins(12, 2, 3, 0);
        row_->setSpacing(3);
        if (main) {
            auto* logo = new QLabel(this);
            logo->setPixmap(prototype_toolbar_icon("communication").pixmap(19, 19));
            row_->addWidget(logo);
            row_->addSpacing(5);
        }
        auto* caption = new QLabel;
        caption->setTextFormat(Qt::PlainText);
        caption->setText(title);
        row_->addWidget(caption);
    }
    QToolButton* button(const char* name, const QString& tip, const QString& glyph, int size, QColor color = Qt::white)
    {
        auto* b = new QToolButton(this);
        b->setObjectName(name);
        b->setAccessibleName(tip);
        b->setToolTip(tip);
        b->setFixedSize(32, 28);
        b->setIcon(prototype_icon(glyph, color));
        b->setIconSize({size, size});
        row_->addWidget(b);
        return b;
    }
    void spacer() { row_->addStretch(); }
    void finish(bool main)
    {
        if (main) {
            maximize_ = button("commMaximize", tr("最大化窗口"), "Square", 14);
            connect(maximize_, &QToolButton::clicked, this, [this] { toggle(); });
        }
        connect(button("commClose", tr("关闭窗口"), "X", 18), &QToolButton::clicked, &owner_, &QDialog::reject);
    }
protected:
    void showEvent(QShowEvent* event) override
    {
        QWidget::showEvent(event);
        // Match the modal backdrop without dimming other applications or a second workspace.
        auto* parent = owner_.parentWidget();
        if (!parent || !owner_.isModal() || shade_) return;
        auto* host = parent->window();
        if (!host->property("commWindow").toBool()) return;
        shade_ = new QWidget(host);
        shade_->setObjectName("communicationBackdrop");
        shade_->setAttribute(Qt::WA_TransparentForMouseEvents);
        shade_->setStyleSheet("#communicationBackdrop { background:rgba(11,16,24,58); }");
        shade_->setGeometry(host->rect());
        shade_->show();
        shade_->raise();
        host->installEventFilter(this);
    }
    bool eventFilter(QObject* object, QEvent* event) override
    {
        if (shade_ && event->type() == QEvent::Resize && object == shade_->parentWidget())
            shade_->setGeometry(shade_->parentWidget()->rect());
        return QWidget::eventFilter(object, event);
    }
    void hideEvent(QHideEvent* event) override
    {
        if (shade_) {
            shade_->parentWidget()->removeEventFilter(this);
            delete shade_.data();
        }
        QWidget::hideEvent(event);
    }
    void mouseDoubleClickEvent(QMouseEvent* event) override
    {
        if (maximize_ && event->button() == Qt::LeftButton) toggle();
    }
    void mousePressEvent(QMouseEvent* event) override
    {
        if (event->button() == Qt::LeftButton && owner_.windowHandle()) owner_.windowHandle()->startSystemMove();
    }
private:
    void toggle()
    {
        if (owner_.isMaximized()) owner_.showNormal();
        else owner_.showMaximized();
        const bool full = owner_.isMaximized();
        maximize_->setIcon(prototype_icon(full ? "Copy" : "Square", Qt::white));
        maximize_->setToolTip(full ? tr("还原窗口") : tr("最大化窗口"));
        maximize_->setAccessibleName(maximize_->toolTip());
    }
    QDialog& owner_;
    QPointer<QWidget> shade_;
    QHBoxLayout* row_;
    QToolButton* maximize_{};
};
} // namespace

void add_communication_title(QDialog& dialog, QVBoxLayout& layout, const QString& title)
{
    dialog.setWindowTitle(title);
    auto* bar = new TitleBar(dialog, title, false);
    bar->spacer();
    bar->finish(false);
    layout.addWidget(bar);
}

void add_communication_footer(QVBoxLayout& layout, QDialogButtonBox* buttons)
{
    auto* footer = new QWidget;
    footer->setObjectName("commFooter");
    footer->setStyleSheet(QStringLiteral(
        "#commFooter { border-top:1px solid #dcdfe2; background:#ebedf0; }"
        "#commFooter QDialogButtonBox { button-layout:3; }"
        "#commFooter QPushButton { min-width:51px; }"));
    for (auto* button : buttons->buttons()) {
        if (buttons->buttonRole(button) == QDialogButtonBox::AcceptRole)
            button->setProperty("commPrimary", true);
    }
    if (buttons->layout()) buttons->layout()->setSpacing(9);
    auto* row = new QHBoxLayout(footer);
    row->setContentsMargins(16, 10, 16, 10);
    row->addStretch();
    row->addWidget(buttons);
    layout.addWidget(footer);
}

namespace {
CommunicationAnswer show_message(QWidget* parent, const QString& title, const QString& message,
    const QString& accept, QDialogButtonBox::StandardButtons actions)
{
    QDialog dialog(parent);
    dialog.setObjectName("communicationPrompt");
    auto* layout = new QVBoxLayout(&dialog);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);
    add_communication_title(dialog, *layout, title);
    auto* body = new QLabel;
    body->setTextFormat(Qt::PlainText);
    body->setWordWrap(true);
    body->setText(message);
    body->setContentsMargins(21, 17, 21, 17);
    if (body->heightForWidth(435) > 320 || body->minimumSizeHint().width() > 435) {
        auto* scroll = new QScrollArea;
        scroll->setWidgetResizable(true);
        scroll->setFrameShape(QFrame::NoFrame);
        scroll->setWidget(body);
        scroll->setFixedHeight(qBound(90, body->heightForWidth(415) + 12, 320));
        layout->addWidget(scroll);
    } else {
        layout->addWidget(body);
    }
    auto* buttons = new QDialogButtonBox(actions);
    auto* ok = buttons->button(QDialogButtonBox::Ok);
    auto* cancel = buttons->button(QDialogButtonBox::Cancel);
    ok->setText(accept.isEmpty() ? QObject::tr("确定") : accept);
    if (cancel) cancel->setText(QObject::tr("取消"));
    auto* discard = buttons->button(QDialogButtonBox::Discard);
    if (discard) {
        discard->setText(QObject::tr("放弃修改"));
        QObject::connect(discard, &QPushButton::clicked, &dialog, [&dialog] { dialog.done(2); });
    }
    add_communication_footer(*layout, buttons);
    QObject::connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    auto* initial = cancel && !discard ? cancel : ok;
    initial->setFocus();
    initial->setDefault(true);
    const int height = layout->totalHeightForWidth(435);
    dialog.resize(435, height > 0 ? height : layout->sizeHint().height());
    const int result = dialog.exec();
    if (result == QDialog::Accepted) return CommunicationAnswer::Accept;
    if (result == 2) return CommunicationAnswer::Discard;
    return CommunicationAnswer::Cancel;
}
} // namespace

void install_communication_row_menu(QAbstractItemView* list)
{
    new RowMenuFilter(list);
}

QMenu* communication_row_menu(QWidget* parent, const char* name)
{
    auto* menu = new QMenu(parent);
    menu->setObjectName(name);
    menu->setAttribute(Qt::WA_DeleteOnClose);
    style_context_menu(*menu);
    return menu;
}

void communication_notice(QWidget* parent, const QString& title, const QString& message)
{
    show_message(parent, title, message, {}, QDialogButtonBox::Ok);
}

CommunicationAnswer communication_prompt(QWidget* parent, const QString& title, const QString& message,
    const QString& accept, bool allow_discard)
{
    auto actions = QDialogButtonBox::Ok | QDialogButtonBox::Cancel;
    if (allow_discard) actions |= QDialogButtonBox::Discard;
    return show_message(parent, title, message, accept, actions);
}

std::optional<QString> communication_name_dialog(QWidget* parent, const QString& title, const QString& initial)
{
    QDialog dialog(parent);
    dialog.setObjectName("communicationNameDialog");
    auto* layout = new QVBoxLayout(&dialog);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);
    add_communication_title(dialog, *layout, title);
    auto* body = new QVBoxLayout;
    body->setContentsMargins(21, 17, 21, 17);
    body->setSpacing(6);
    auto* name = new QLineEdit(initial);
    auto* label = new QLabel(QObject::tr("名称"));
    label->setBuddy(name);
    body->addWidget(label);
    body->addWidget(name);
    layout->addLayout(body);
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Cancel | QDialogButtonBox::Ok);
    auto* ok = buttons->button(QDialogButtonBox::Ok);
    ok->setText(QObject::tr("确定"));
    buttons->button(QDialogButtonBox::Cancel)->setText(QObject::tr("取消"));
    add_communication_footer(*layout, buttons);
    const auto validate = [name, ok] { ok->setEnabled(!name->text().trimmed().isEmpty()); };
    QObject::connect(name, &QLineEdit::textChanged, &dialog, validate);
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    QObject::connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    validate();
    ok->setDefault(true);
    name->setFocus();
    name->selectAll();
    dialog.resize(360, dialog.sizeHint().height());
    if (dialog.exec() != QDialog::Accepted) return std::nullopt;
    return name->text().trimmed();
}

CommunicationWorkspace::CommunicationWorkspace(QDialog* owner, ControlGraphModel& model, ControlScene& scene,
    RunController& controller, bool editable, std::function<std::optional<core::ResourceId>()> selected,
    std::function<void()> start)
    : QWidget(owner), model_(model), scene_(scene), controller_(controller), editable_(editable),
      selected_(std::move(selected)), start_(std::move(start))
{
    setObjectName("communicationWorkspace");
    auto* outer = new QVBoxLayout(this);
    outer->setContentsMargins(0, 0, 0, 0);
    outer->setSpacing(0);
    auto* bar = new TitleBar(*owner, tr("通信管理"), true);
    outer->addWidget(bar);
    auto* help = bar->button("commHelp", tr("查看界面参考"), "CircleHelp", 16, QColor("#f58719"));
    help->setFixedWidth(25);
    connect(help, &QToolButton::clicked, this, [this] {
        QDialog guide(this);
        guide.setObjectName("communicationReference");
        auto* root = new QVBoxLayout(&guide);
        root->setContentsMargins(0, 0, 0, 0);
        root->setSpacing(0);
        add_communication_title(guide, *root, tr("原图与参数说明　·　离线参考"));
        auto* content = new QVBoxLayout;
        content->setContentsMargins(16, 12, 16, 16);
        root->addLayout(content);
        auto* topics = new QComboBox;
        topics->setAccessibleName(tr("查看界面参考"));
        auto* image = new QLabel;
        image->setObjectName("communicationReferenceImage");
        image->setAlignment(Qt::AlignCenter);
        auto* scroll = new QScrollArea;
        scroll->setWidget(image);
        scroll->setAlignment(Qt::AlignCenter);
        scroll->setFrameShape(QFrame::NoFrame);
        auto* note = new QLabel;
        note->setWordWrap(true);
        content->addWidget(topics);
        content->addWidget(scroll, 1);
        content->addWidget(note);
        const auto topic = [topics](const QString& title, const QString& key, const QString& description) {
            topics->addItem(title, key);
            topics->setItemData(topics->count() - 1, description, Qt::ToolTipRole);
        };
        topic(tr("设备总览"), "devices", tr("列表行开关控制启用状态。停用设备后可修改连接参数，右键收发记录可展开调试选项。"));
        topic(tr("新建设备"), "create", tr("点设备列表右上角的 ＋，选择通信协议并填写设备名称。灰色协议当前没有可用驱动。"));
        topic(tr("PLC 地址"), "registers", tr("选中寄存器起点后新建地址。轮询间隔与是否参与轮询分别配置。"));
        topic(tr("文本解析"), "parse", tr("按逗号拆分 T1,100,200,300。第一个字段是字符串，后三个字段是浮点数。"));
        topic(tr("命令比对"), "compare", tr("在输入配置中将第一个字段与 T1 比较。需要启动流程时，另在全局触发中选择目标。"));
        topic(tr("字节匹配"), "bytes", tr("选择设备和地址后，按字节位置配置字段类型、顺序和比较条件。"));
        topic(tr("输入配置与组装配置"), "send", tr("输入配置声明参数，在组装配置中按发送顺序订阅。右键事件可调整发送格式和操作超时。"));
        topic(tr("心跳管理"), "heartbeat", tr("单数据重复发送同一内容，多数据交替发送两组内容。"));
        topic(tr("响应配置"), "response", tr("分别配置方案加载、流程控制和相机连接状态。右侧本地模拟只预览报文。"));
        const auto show = [topics, image, note] {
            image->setPixmap(QPixmap(":/workspace/communication_reference/" + topics->currentData().toString() + ".png"));
            image->adjustSize();
            note->setText(topics->currentData(Qt::ToolTipRole).toString());
        };
        const QString keys[] = {devices_->findChild<QWidget*>("plcRegisterPanel") ? "registers" : "devices",
            "parse", "send", "heartbeat", "response"};
        topics->setCurrentIndex(topics->findData(keys[current_]));
        connect(topics, &QComboBox::currentIndexChanged, &guide, show);
        show();
        guide.resize(QSize(1000, 660).boundedTo(screen()->availableGeometry().size() - QSize(48, 48)));
        guide.exec();
    });
    bar->spacer();
    const auto package = communication_package_actions(owner, model_, scene_, editable_, [this](bool importing) {
        if (!importing) return leave_page();
        show_devices();
        return current_ == Devices;
    });
    auto* load = bar->button("importCommunication", package.load->text(), "Download", 15);
    load->setEnabled(editable_);
    connect(load, &QToolButton::clicked, package.load, &QAction::trigger);
    connect(bar->button("exportCommunication", package.save->text(), "Upload", 15),
        &QToolButton::clicked, package.save, &QAction::trigger);
    bar->finish(true);
    bar->setContextMenuPolicy(Qt::ActionsContextMenu);
    auto* trigger = bar->addAction(tr("全局触发…"));
    trigger->setObjectName("openGlobalTriggers");
    connect(trigger, &QAction::triggered, this, [this] {
        if (leave_page()) edit_global_triggers(this, model_, scene_, controller_, editable_);
    });
    auto* layout = new QHBoxLayout;
    outer->addLayout(layout, 1);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);
    auto* rail = new QWidget(this);
    rail->setFixedWidth(83);
    rail->setObjectName("communicationNavigation");
    rail->setAccessibleName(tr("通信管理栏目"));
    auto* column = new QVBoxLayout(rail);
    column->setContentsMargins(0, 0, 1, 0);
    column->setSpacing(0);
    layout->addWidget(rail);
    navigation_ = new QButtonGroup(rail);
    const auto add = [&](Page page, const QString& icon, const QString& label, const char* name) {
        auto* button = new QToolButton(rail);
        button->setAccessibleName(label);
        button->setToolTip(label);
        auto* stack = new QVBoxLayout(button);
        stack->setContentsMargins(0, 0, 0, 0);
        stack->setSpacing(6);
        stack->setAlignment(Qt::AlignCenter);
        auto* glyph = new QLabel;
        auto* text = new QLabel(label);
        for (auto* item : {glyph, text}) {
            item->setAttribute(Qt::WA_TransparentForMouseEvents);
            stack->addWidget(item, 0, Qt::AlignCenter);
        }
        const auto update_icon = [glyph, text, icon](bool checked) {
            glyph->setPixmap(prototype_icon(icon, QColor(checked ? "#ea750b" : "#4e545c"))
                .pixmap({23, 23}, glyph->devicePixelRatioF()));
            text->setStyleSheet(checked ? "color:#c35b00; font-weight:600;" : "color:#4e545c;");
        };
        connect(button, &QToolButton::toggled, button, update_icon);
        update_icon(false);
        button->setObjectName(name);
        button->setIconSize({23, 23});
        button->setCheckable(true);
        const int height = screen()->availableGeometry().height();
        button->setFixedHeight(height <= 775 ? 68 : qBound(67, qRound(height * 0.098), 91));
        button->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Minimum);
        button->setFocusPolicy(Qt::StrongFocus);
        navigation_->addButton(button, page);
        column->addWidget(button);
    };
    add(Devices, "MonitorCog", tr("设备管理"), "manageCommunicationDevices");
    add(Events, "FolderInput", tr("接收事件"), "manageCommunicationEvents");
    add(Sends, "FolderOutput", tr("发送事件"), "manageCommunicationSends");
    add(Heartbeats, "HeartPulse", tr("心跳管理"), "manageCommunicationHeartbeats");
    add(Responses, "MessagesSquare", tr("响应配置"), "manageCommunicationNotifications");
    column->addStretch();
    pages_ = new QStackedWidget(this);
    devices_ = new QWidget(pages_);
    devices_->setObjectName("communicationDevicesPage");
    pages_->addWidget(devices_);
    layout->addWidget(pages_, 1);
    navigation_->button(Devices)->setChecked(true);
    connect(navigation_, &QButtonGroup::idClicked, this, [this](int id) { select(Page(id)); });
}

bool CommunicationWorkspace::leave_page()
{
    return (!sends_ || sends_->can_leave()) && leave_communication_signals_page(pages_->currentWidget());
}

void CommunicationWorkspace::show_devices()
{
    select(Devices);
}

void CommunicationWorkspace::select(Page page)
{
    if (page == current_) return;
    if (!leave_page()) {
        navigation_->button(current_)->setChecked(true);
        return;
    }
    // Keep the selected device and its monitor. Rule views take a fresh draft on entry.
    if (auto* previous = pages_->currentWidget(); previous != devices_) {
        sends_ = nullptr;
        delete previous;
    }
    QWidget* next = devices_;
    switch (page) {
    case Devices: break;
    case Events:
        next = make_communication_events_page(pages_, model_, scene_, controller_, editable_, selected_(), start_);
        break;
    case Sends:
        sends_ = new NamedSendPage(pages_, model_, scene_, editable_, controller_, selected_());
        next = sends_;
        break;
    case Heartbeats:
    case Responses:
        next = make_communication_signals_page(pages_, model_, scene_, controller_,
            page == Heartbeats ? SignalView::Heartbeats : SignalView::Notifications, editable_, selected_());
        break;
    }
    if (next != devices_) pages_->addWidget(next);
    pages_->setCurrentWidget(next);
    navigation_->button(page)->setChecked(true);
    current_ = page;
}
} // namespace visionpro::ui
