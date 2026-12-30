#include "named_send_editor.hpp"
#include "communication_automation_editor.hpp"
#include "communication_workspace.hpp"
#include "control_scene.hpp"
#include "endpoint_editor.hpp"
#include "run_controller.hpp"
#include "send_composition.hpp"

#include <visionpro/core/communication_adapter.hpp>
#include <visionpro/core/id_factory.hpp>
#include <visionpro/core/schema_id_factory.hpp>
#include <visionpro/core/send_pattern.hpp>
#include <visionpro/infrastructure/communication.hpp>

#include <QComboBox>
#include <QDateTime>
#include <QFormLayout>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMenu>
#include <QPlainTextEdit>
#include <QPointer>
#include <QPushButton>
#include <QScrollArea>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QTabBar>
#include <QTabWidget>
#include <QTimer>
#include <QVBoxLayout>
#include <algorithm>
#include <cmath>
#include <limits>

namespace visionpro::ui {
using namespace core;
using namespace workflow;
using namespace infrastructure;
using namespace event_ui;

namespace {

QLabel* field_label(const QString& text, int width)
{
    auto* label = new QLabel(text);
    label->setFixedWidth(width);
    label->setStyleSheet("color:#575e67;");
    return label;
}

QVBoxLayout* page(QTabWidget* tabs, const QString& title)
{
    auto* scroll = new QScrollArea;
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    auto* body = new QWidget;
    auto* layout = new QVBoxLayout(body);
    layout->setContentsMargins(14, 10, 14, 14);
    layout->setSpacing(6);
    scroll->setWidget(body);
    scroll->viewport()->setAutoFillBackground(false);
    body->setAutoFillBackground(false);
    tabs->addTab(scroll, title);
    return layout;
}

QHBoxLayout* table_row(QVBoxLayout* rows, int index)
{
    auto* row = new QWidget;
    auto* layout = new QHBoxLayout(row);
    layout->setContentsMargins(4, 0, 4, 0);
    layout->setSpacing(8);
    auto* number = field_label(QString::number(index + 1), 37);
    number->setAlignment(Qt::AlignCenter);
    layout->addWidget(number);
    rows->addWidget(row);
    return layout;
}

void clear_rows(QVBoxLayout* rows)
{
    // A row may be rebuilding itself from a button or combo signal.
    while (auto* item = rows->takeAt(0)) {
        auto* row = item->widget();
        row->hide();
        for (auto* control : row->findChildren<QWidget*>()) control->setObjectName(QString{});
        row->deleteLater();
        delete item;
    }
}

QPushButton* delete_button(int row, bool editable)
{
    auto* button = new QPushButton(QStringLiteral("×"));
    button->setToolTip(QObject::tr("删除"));
    button->setAccessibleName(QObject::tr("删除第%1行").arg(row + 1));
    button->setAutoDefault(false);
    button->setEnabled(editable);
    button->setFixedSize(16, 16);
    button->setStyleSheet("QPushButton { min-height:14px; min-width:14px; padding:0; border:1px solid #a6abb1;"
                          " border-radius:8px; color:#626a73; background:transparent; font-size:14px; }"
                          "QPushButton:hover { color:#bf4b39; border-color:#bf4b39; }");
    return button;
}

QString type_id(const SendField& field)
{
    if (field.type == DataType::integer()) return "int";
    if (field.type == DataType::string()) return "text";
    if (field.type == DataType::binary()) return "bytes";
    return "fixed" + QString::number(field.precision);
}

QComboBox* type_box(const QString& type, bool editable)
{
    auto* box = new QComboBox;
    box->setAccessibleName(QObject::tr("数据类型"));
    box->setFixedWidth(81);
    box->addItem("int", "int");
    box->addItem("float", type.startsWith("fixed") ? type : QStringLiteral("fixed2"));
    box->addItem("string", "text");
    box->addItem("bytes", "bytes");
    box->setCurrentIndex(box->findData(type));
    box->setEnabled(editable);
    if (type.startsWith("fixed")) box->setToolTip(QObject::tr("小数位数 %1").arg(type.right(1)));
    return box;
}

QString display_literal(QString text)
{
    return text.replace("\\", "\\\\").replace("\r", "\\r").replace("\n", "\\n").replace("\t", "\\t");
}

QString literal_value(const QString& text)
{
    QString decoded;
    for (qsizetype i = 0; i < text.size(); ++i) {
        if (text[i] == '\\' && i + 1 < text.size()) {
            const auto next = text[i + 1];
            if (next == 'n' || next == 'r' || next == 't' || next == '\\') {
                decoded += next == 'n' ? '\n' : next == 'r' ? '\r' : next == 't' ? '\t' : '\\';
                ++i;
                continue;
            }
        }
        decoded += text[i];
    }
    return decoded;
}

QString encode_literal(QString text)
{
    return text.replace("\\", "\\\\").replace("\r", "\\r").replace("\n", "\\n")
        .replace("{", "\\{").replace("}", "\\}");
}

QString default_value(const QString& type)
{
    return type == "text" ? QString{} : QStringLiteral("0");
}

QString assembly_separator(const SendPattern& pattern)
{
    // The template contains literals, not an explicit assembly delimiter.
    // A candidate must separate every adjacent pair, including constants.
    const auto& parts = pattern.parts;
    if (pattern.fields.empty()) return {};
    if (parts.size() == 1) return ",";
    QStringList candidates{",", ";", "|", "#", ":", "\t", "\r\n"};
    if (const auto* value = std::get_if<std::string>(&parts[1]); value && parts.size() > 2)
        candidates << QString::fromStdString(*value);
    for (const auto& sep : candidates) {
        bool match = true;
        for (std::size_t i = 0; i < parts.size() && match; ++i) {
            if (const auto* value = std::get_if<std::string>(&parts[i])) {
                const auto text = QString::fromStdString(*value);
                if (i && !text.startsWith(sep)) match = false;
                if (i + 1 < parts.size() && !text.endsWith(sep)) match = false;
                if (i && i + 1 < parts.size() && text != sep && text.size() < sep.size() * 2) match = false;
            } else if (i && std::holds_alternative<std::size_t>(parts[i - 1])) match = false;
        }
        if (match) return sep;
    }
    return {};
}
} // namespace

NamedSendPage::NamedSendPage(QWidget* parent, ControlGraphModel& model, ControlScene& scene, bool editable,
    RunController& controller, std::optional<ResourceId> selected_device)
    : QWidget(parent), model_(model), scene_(scene), controller_(controller), editable_(editable)
{
    setObjectName("communicationSendsPage");
    auto* layout = new QHBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);
    auto* left = new QWidget;
    left->setObjectName("sendEventsAside");
    left->setFixedWidth(200);
    left->setStyleSheet("QWidget#sendEventsAside {background:#eef0f2; border-right:1px solid #d9dcdf;}");
    layout->addWidget(left);
    auto* column = new QVBoxLayout(left);
    column->setContentsMargins(8, 10, 8, 10);
    column->setSpacing(6);
    auto* header = new QHBoxLayout;
    header->setContentsMargins(4, 0, 4, 0);
    auto* title = heading(tr("发送事件列表"));
    header->addWidget(title, 1);
    auto* create = plus_button("addSendDefinition", tr("添加发送事件"), editable);
    header->addWidget(create);
    column->addLayout(header);
    list_ = new QListWidget;
    list_->setObjectName("sendDefinitionList");
    list_->setAccessibleName(title->text());
    list_->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    install_communication_row_menu(list_);
    list_->setStyleSheet("QListWidget { border:none; outline:none; background:transparent; }"
                         "QListWidget::item {min-height:34px; padding:0 6px; border:none; }"
                         "QListWidget::item:hover {background:#e7e9eb;}"
                         "QListWidget::item:selected {background:#e0dfe0; color:#232528;}");
    column->addWidget(list_);
    empty_ = new QLabel(tr("点击列表右侧的 ＋ 创建发送事件。"));
    empty_->setContentsMargins(22, 12, 12, 0);
    empty_->setAlignment(Qt::AlignTop | Qt::AlignLeft);
    layout->addWidget(empty_, 1);
    details_ = new QWidget;
    layout->addWidget(details_, 1);
    auto* content = new QVBoxLayout(details_);
    content->setContentsMargins(0, 0, 0, 0);
    content->setSpacing(0);
    tabs_ = new QTabWidget;
    tabs_->setObjectName("sendConfigurationTabs");
    tabs_->setDocumentMode(true);
    tabs_->tabBar()->setExpanding(false);
    tabs_->tabBar()->setDrawBase(false);
    content->addWidget(tabs_, 1);
    input_page_ = page(tabs_, tr("输入配置"));
    output_page_ = page(tabs_, tr("组装配置"));
    input_page_->addWidget(section(tr("绑定设备")));
    form_ = new QFormLayout;
    form_->setContentsMargins(8, 0, 0, 4);
    form_->setSpacing(8);
    form_->setLabelAlignment(Qt::AlignLeft | Qt::AlignVCenter);
    devices_ = new QComboBox;
    devices_->setObjectName("sendDefinitionDevice");
    devices_->setFixedWidth(198);
    devices_->setAccessibleName(tr("绑定设备"));
    address_ = new QComboBox;
    address_->setObjectName("sendDefinitionAddress");
    address_->setFixedWidth(198);
    address_->setAccessibleName(tr("绑定地址"));
    form_->addRow(field_label(tr("绑定设备"), 102), devices_);
    form_->addRow(field_label(tr("绑定地址"), 102), address_);
    input_page_->addLayout(form_);
    basic_ = new QWidget;
    auto* basic = new QVBoxLayout(basic_);
    basic->setContentsMargins(0, 0, 0, 4);
    basic->setSpacing(6);
    basic->addWidget(section(tr("基本配置")));
    auto* delimiter = new QHBoxLayout;
    delimiter->setContentsMargins(8, 0, 0, 0);
    delimiter->addWidget(field_label(tr("分隔符"), 102));
    delimiter->setSpacing(8);
    separator_ = new QComboBox;
    separator_->setObjectName("sendSeparator");
    separator_->setAccessibleName(tr("分隔符"));
    separator_->setToolTip(tr("选择或输入分隔符"));
    separator_->setEditable(true);
    separator_->setInsertPolicy(QComboBox::NoInsert);
    separator_->setEnabled(editable);
    separator_->addItems({",", ";", "|", "#", ":", "\\t", "\\r\\n"});
    separator_->setFixedWidth(108);
    delimiter->addWidget(separator_);
    delimiter->addStretch();
    basic->addLayout(delimiter);
    output_page_->addWidget(basic_);
    auto table = [&](bool output) {
        auto* body = output ? output_page_ : input_page_;
        const QString label = output ? tr("组装列表") : tr("参数列表");
        body->addWidget(section(label));
        auto* titles = new QHBoxLayout;
        titles->setContentsMargins(4, 0, 4, 0);
        titles->setSpacing(8);
        titles->addWidget(table_heading(tr("序号"), 37, true));
        if (!output) titles->addWidget(table_heading(tr("名称"), 88));
        titles->addWidget(table_heading(tr("类型"), 81));
        if (output) titles->addWidget(table_heading(tr("内容"), 150));
        else {
            titles->addWidget(table_heading(tr("数据结果"), 72, true));
            titles->addWidget(table_heading(tr("状态"), 37, true));
        }
        titles->addStretch();
        body->addLayout(titles);
        auto* rows = new QVBoxLayout;
        rows->setSpacing(4);
        body->addLayout(rows);
        auto* add = plus_button(output ? "addSendOutput" : "addSendInput", tr("添加%1行").arg(label), editable);
        if (!output) add_input_ = add;
        connect(add, &QPushButton::clicked, this, [this, output] { add_row(output); });
        auto* line = new QHBoxLayout;
        line->setContentsMargins(9, 2, 9, 8);
        line->addWidget(add);
        line->addStretch();
        body->addLayout(line);
        body->addStretch();
        return rows;
    };
    input_rows_ = table(false);
    output_rows_ = table(true);

    advanced_ = new QWidget;
    auto* extra = new QFormLayout(advanced_);
    extra->setContentsMargins(14, 6, 14, 6);
    name_ = new QLineEdit;
    name_->setObjectName("sendDefinitionName");
    pattern_ = new QLineEdit;
    pattern_->setObjectName("sendDefinitionPattern");
    pattern_->setMaxLength(std::numeric_limits<int>::max());
    pattern_->setPlaceholderText(QStringLiteral("OK,{part:int},{result:text}\\r\\n"));
    pattern_->setToolTip(tr("文本字段如 {part:int}、{result:text}、{raw:bytes}、{size:fixed2}。PLC 使用与写地址类型一致的单个入参。"));
    timeout_ = new QSpinBox;
    timeout_->setRange(1, 60000);
    timeout_->setSuffix(tr(" 毫秒"));
    compose_ = new QPushButton(tr("发送格式与样本预览…"));
    compose_->setObjectName("composeSendDefinition");
    auto* options = new QHBoxLayout;
    options->addWidget(timeout_);
    options->addWidget(compose_);
    options->addStretch();
    extra->addRow(tr("事件名称"), name_);
    extra->addRow(tr("发送格式"), pattern_);
    extra->addRow(tr("操作超时"), options);
    advanced_->hide();
    content->addWidget(advanced_);
    error_ = new QLabel;
    error_->setObjectName("sendDefinitionError");
    error_->setTextFormat(Qt::PlainText);
    error_->setStyleSheet("color:#bf4b39; padding:0 14px;");
    error_->setWordWrap(true);
    content->addWidget(error_);
    sent_ = new QPlainTextEdit;
    sent_->setObjectName("sendEventMessages");
    sent_->setStyleSheet("QPlainTextEdit { border:0; border-top:1px solid #d4d8dd; padding:5px 12px;"
                          "background:white; color:#282c32; font:12px Consolas, 'Microsoft YaHei UI'; }");
    sent_->setReadOnly(true);
    sent_->setTabChangesFocus(true);
    sent_->setAccessibleName(tr("实际发送"));
    sent_->setFixedHeight(134);
    sent_->hide();
    content->addWidget(sent_);
    auto* footer = new QWidget;
    footer->setObjectName("sendEventFooter");
    footer->setStyleSheet("QWidget#sendEventFooter {border-top:1px solid #d9dcdf;}");
    auto* actions = new QHBoxLayout(footer);
    actions->setContentsMargins(12, 5, 12, 5);
    auto* more = new QAction(tr("高级配置…"), this);
    more->setObjectName("sendEventOptions");
    more->setToolTip(tr("事件名称、发送格式、操作超时与样本预览"));
    more->setCheckable(true);
    connect(more, &QAction::toggled, advanced_, &QWidget::setVisible);
    footer->setContextMenuPolicy(Qt::ActionsContextMenu);
    footer->addAction(more);
    actions->addStretch();
    save_ = new QPushButton(tr("应用"));
    save_->setObjectName("applySendDefinition");
    actions->addWidget(save_);
    auto* clear = new QPushButton(tr("清空"));
    clear->setObjectName("clearSendMessages");
    clear->hide();
    actions->addWidget(clear);
    auto* messages = new QPushButton(tr("打开消息"));
    for (auto* button : {compose_, save_, clear, messages}) button->setAutoDefault(false);
    messages->setObjectName("toggleSendMessages");
    messages->setCheckable(true);
    actions->addWidget(messages);
    content->addWidget(footer);
    connect(messages, &QPushButton::toggled, this, [this, messages, clear](bool open) {
        messages->setText(open ? tr("关闭消息") : tr("打开消息"));
        sent_->setVisible(open);
        clear->setVisible(open);
        if (open) show_sent();
    });
    connect(clear, &QPushButton::clicked, this, [this] { show_sent(true); });
    for (const auto& r : model.draft().resources) {
        const auto* d = std::get_if<DeviceResource>(&r.location);
        if (d && is_communication_adapter(d->adapter)) {
            endpoints_.push_back(r);
            devices_->addItem(tr("%1 %2").arg(devices_->count() + 1).arg(QString::fromStdString(r.name)),
                              QString::fromStdString(r.id.to_string()));
            devices_->setItemData(devices_->count() - 1, endpoint_address(r), Qt::ToolTipRole);
            if (r.id == selected_device) devices_->setCurrentIndex(devices_->count() - 1);
        }
    }
    devices_->setPlaceholderText(tr("请选择设备"));
    devices_->setEnabled(editable);
    name_->setReadOnly(!editable);
    pattern_->setReadOnly(!editable);
    timeout_->setEnabled(editable);
    save_->setEnabled(editable);
    connect(name_, &QLineEdit::textChanged, this, &NamedSendPage::mark_changed);
    connect(pattern_, &QLineEdit::textChanged, this, [this] {
        if (loading_) return;
        direct_separator_.reset();
        read_pattern();
        mark_changed();
    });
    connect(separator_, &QComboBox::editTextChanged, this, [this] { if (!loading_) write_pattern(); });
    connect(timeout_, &QSpinBox::valueChanged, this, &NamedSendPage::mark_changed);
    connect(address_, &QComboBox::currentIndexChanged, this, &NamedSendPage::mark_changed);
    connect(devices_, &QComboBox::currentIndexChanged, this, [this] {
        if (loading_) return;
        reload_addresses();
        update_mode();
        mark_changed();
    });
    connect(compose_, &QPushButton::clicked, this, &NamedSendPage::compose);
    connect(list_, &QListWidget::customContextMenuRequested, this, &NamedSendPage::event_menu);
    connect(list_, &QListWidget::currentRowChanged, this, [this](int row) {
        const int old = selected_ ? int(std::ranges::find(ids_, *selected_) - ids_.begin()) : int(ids_.size());
        const bool leave = can_leave();
        const QSignalBlocker blocked(list_);
        list_->setCurrentRow(leave ? row : old);
        if (leave) load(row);
    });
    connect(create, &QPushButton::clicked, this, &NamedSendPage::create_event);
    connect(save_, &QPushButton::clicked, this, [this] { apply(); });
    auto* timer = new QTimer(this);
    connect(timer, &QTimer::timeout, this, [this] { if (selected_ && !dirty_) show_sent(); });
    timer->start(250);
    const auto& defs = model.draft().send_definitions;
    auto first = std::ranges::find_if(defs, [&](const auto& d) { return d.device == selected_device; });
    refresh(first == defs.end() ? std::nullopt : std::optional{first->id});
}

void NamedSendPage::create_event()
{
    if (!editable_ || !can_leave()) return;
    const auto kind = choose_kind(this, event_ui::Direction::Send);
    if (!kind) return;
    const auto base = event_title(*kind);
    auto name = base;
    int n = 1;
    while (std::ranges::any_of(model_.draft().send_definitions,
        [&](const auto& d) { return QString::fromStdString(d.name) == name; })) name = base + QString::number(++n);
    const QSignalBlocker blocked(list_);
    load(-1);
    if (*kind == EventKind::Direct) direct_separator_ = ",";
    update_mode();
    name_->setText(name);
}

void NamedSendPage::event_menu(QPoint position)
{
    const int row = list_->indexAt(position).row();
    if (row < 0) return;
    const auto id = std::size_t(row) < ids_.size() ? std::optional{ids_[row]} : std::nullopt;
    // A new, unapplied send event occupies the last row without a persistent ID.
    if (!id && (!dirty_ || selected_ || row != list_->currentRow())) return;
    list_->setCurrentRow(row);
    const auto valid = [page = QPointer<NamedSendPage>(this), scene = QPointer<ControlScene>(&scene_),
                        revision = scene_.revision(), row, id, name = name_->text()] {
        if (!page || !scene || scene->revision() != revision || !page->isVisible()
            || page->list_->currentRow() != row || page->selected_ != id || page->name_->text() != name) return false;
        if (!id) return page->dirty_ && std::size_t(row) == page->ids_.size();
        const auto& definitions = page->model_.draft().send_definitions;
        return std::ranges::find(definitions, *id, &SendDefinition::id) != definitions.end();
    };
    if (!valid()) return;
    auto* menu = communication_row_menu(this, "sendEventMenu");
    auto* options = findChild<QAction*>("sendEventOptions");
    auto* advanced = menu->addAction(options->text(), this, [valid, options] {
        if (valid()) options->trigger();
    });
    advanced->setObjectName("sendEventOptionsHere");
    advanced->setCheckable(true);
    advanced->setChecked(options->isChecked());
    auto* rename = menu->addAction(tr("重命名"), this, [this, valid] {
        if (!valid() || !editable_) return;
        const auto renamed = communication_name_dialog(this, tr("重命名发送事件"), name_->text());
        if (!renamed || !valid()) return;
        const auto value = renamed->trimmed();
        if (value.isEmpty() || std::ranges::any_of(model_.draft().send_definitions,
                [&](const auto& d) { return selected_ != d.id && QString::fromStdString(d.name) == value; })) {
            error_->setText(tr("请填写不重复的事件名称"));
            return;
        }
        name_->setText(value);
    });
    auto* remove = menu->addAction(tr("删除"), this, [this, valid] {
        if (!valid() || !editable_) return;
        if (communication_prompt(this, tr("删除发送事件"), tr("确定删除“%1”？").arg(name_->text()))
            != CommunicationAnswer::Accept || !valid()) return;
        if (selected_) remove_selected();
        else refresh({});
    });
    rename->setObjectName("renameSendDefinition");
    remove->setObjectName("removeSendDefinition");
    rename->setEnabled(editable_);
    remove->setEnabled(editable_);
    menu->popup(list_->viewport()->mapToGlobal(position));
}

void NamedSendPage::mark_changed()
{
    if (loading_ || !editable_) return;
    dirty_ = true;
    save_->show();
    error_->clear();
    empty_->hide();
    details_->show();
    const QSignalBlocker blocked(list_);
    const int row = selected_ ? int(std::ranges::find(ids_, *selected_) - ids_.begin()) : int(ids_.size());
    auto* item = row < list_->count() ? list_->item(row) : new QListWidgetItem(list_);
    item->setTextAlignment(Qt::AlignCenter);
    item->setText(tr("%1 %2").arg(row).arg(name_->text()));
    item->setToolTip(tr("右键重命名或删除"));
    list_->setCurrentRow(row);
    for (const auto& input : inputs_) {
        input.value->clear();
        input.value->setToolTip({});
        input.status->clear();
    }
}

void NamedSendPage::refresh(std::optional<SendDefinitionId> id, bool keep_form)
{
    const QSignalBlocker blocked(list_);
    ids_.clear();
    int row = 0;
    for (const auto& d : model_.draft().send_definitions) {
        const int index = int(ids_.size());
        if (id == d.id) row = index;
        ids_.push_back(d.id);
        auto* item = index < list_->count() ? list_->item(index) : new QListWidgetItem(list_);
        item->setText(tr("%1 %2").arg(index).arg(QString::fromStdString(d.name)));
        item->setTextAlignment(Qt::AlignCenter);
        item->setToolTip((d.direct_separator || d.address ? tr("文本-直接输出") : tr("文本-组装输出"))
            + tr(" · 右键重命名或删除"));
    }
    while (list_->count() > int(ids_.size())) delete list_->takeItem(list_->count() - 1);
    list_->setCurrentRow(ids_.empty() ? -1 : row);
    if (keep_form) {
        // A flat template does not store the grouping of adjacent constants.
        // Keep the user's current rows and active tab after applying edits.
        selected_ = id;
        const QSignalBlocker name_blocked(name_);
        name_->setText(name_->text().trimmed());
        dirty_ = false;
        error_->clear();
        save_->hide();
        show_sent();
    } else {
        load(list_->currentRow());
    }
}

void NamedSendPage::load(int row)
{
    loading_ = true;
    error_->clear();
    const auto& defs = model_.draft().send_definitions;
    auto it = row >= 0 && row < int(ids_.size()) ? std::ranges::find(defs, ids_[row], &SendDefinition::id) : defs.end();
    const bool found = it != defs.end();
    selected_ = found ? std::optional{it->id} : std::nullopt;
    direct_separator_ = found ? it->direct_separator : std::nullopt;
    timeout_->setValue(found ? it->timeout_ms : 1000);
    name_->setText(found ? QString::fromStdString(it->name) : QString{});
    pattern_->setText(found ? QString::fromStdString(it->pattern) : QString{});
    if (found) devices_->setCurrentIndex(devices_->findData(QString::fromStdString(it->device.to_string())));
    reload_addresses();
    if (found && it->address) address_->setCurrentIndex(address_->findData(QString::fromStdString(it->address->to_string())));
    empty_->setVisible(!found);
    details_->setVisible(found);
    save_->hide();
    tabs_->setCurrentIndex(0);
    read_pattern();
    loading_ = dirty_ = false;
    show_sent();
}

void NamedSendPage::reload_addresses()
{
    const QSignalBlocker blocked(address_);
    address_->clear();
    const int row = devices_->currentIndex();
    plc_ = row >= 0 && is_plc_communication_adapter(std::get<DeviceResource>(endpoints_[row].location).adapter.text());
    form_->setRowVisible(address_, plc_);
    address_->setEnabled(editable_ && plc_);
    address_->setPlaceholderText(tr("请选择地址"));
    compose_->setEnabled(row >= 0);
    if (!plc_) return;
    const auto parsed = communication_endpoint(endpoints_[row]);
    if (const auto* ep = std::get_if<CommunicationEndpoint>(&parsed); ep && ep->addresses) {
        for (const auto& a : *ep->addresses) {
            if (a.function != PlcFunction::ReadHolding)
                address_->addItem(tr("%1 %2").arg(address_->count() + 1).arg(QString::fromStdString(a.name)),
                                  QString::fromStdString(a.id.to_string()));
        }
    }
}

void NamedSendPage::update_mode()
{
    const bool assembled = !plc_ && !direct_separator_;
    if (!assembled) tabs_->setCurrentIndex(0);
    tabs_->setTabVisible(1, assembled);
    tabs_->tabBar()->setVisible(assembled);
    auto* target = assembled ? output_page_ : input_page_;
    if (target->indexOf(basic_) < 0) {
        (assembled ? input_page_ : output_page_)->removeWidget(basic_);
        target->insertWidget(assembled ? 0 : 2, basic_);
    }
    basic_->setVisible(!plc_);
    add_input_->setEnabled(editable_ && (!plc_ || inputs_.empty()));
}

void NamedSendPage::read_pattern()
{
    inputs_.clear();
    outputs_.clear();
    const auto parsed = parse_send_pattern(pattern_->text().toStdString(), false);
    QString separator = direct_separator_ ? QString::fromStdString(*direct_separator_) : QStringLiteral(",");
    if (const auto* pattern = std::get_if<SendPattern>(&parsed)) {
        for (const auto& field : pattern->fields)
            inputs_.push_back({QString::fromStdString(std::string(field.id.text())), type_id(field)});
        const auto& parts = pattern->parts;
        if (!direct_separator_) separator = assembly_separator(*pattern);
        for (std::size_t i = 0; i < parts.size(); ++i) {
            const auto& part = parts[i];
            if (const auto* index = std::get_if<std::size_t>(&part)) {
                outputs_.push_back({int(*index), inputs_[*index].type, {}});
            } else if (!direct_separator_) {
                auto text = QString::fromStdString(std::get<std::string>(part));
                if (separator.isEmpty()) {
                    outputs_.push_back({-1, "text", display_literal(text)});
                    continue;
                }
                if (i && i + 1 < parts.size() && text == separator) continue;
                if (i) text.remove(0, separator.size());
                if (i + 1 < parts.size()) text.chop(separator.size());
                for (const auto& constant : text.split(separator))
                    outputs_.push_back({-1, "text", display_literal(constant)});
            }
        }
    }
    const QSignalBlocker blocked(separator_);
    separator_->setEditText(display_literal(separator));
    update_mode();
    render_inputs();
    render_outputs();
}

void NamedSendPage::write_pattern()
{
    const auto separator = literal_value(separator_->currentText());
    if (direct_separator_) direct_separator_ = separator.toStdString();
    const auto reference = [](const Input& input) {
        return "{" + input.name + ":" + input.type + "}";
    };
    QStringList parts;
    if (direct_separator_ || plc_) {
        for (const auto& input : inputs_) parts << reference(input);
    } else {
        for (const auto& output : outputs_)
            parts << (output.source >= 0 ? reference(inputs_[output.source]) : encode_literal(literal_value(output.constant)));
    }
    const QSignalBlocker blocked(pattern_);
    pattern_->setText(parts.join(encode_literal(separator)));
    mark_changed();
}

void NamedSendPage::add_row(bool output)
{
    if (output) {
        int row = 0;
        while (row < int(inputs_.size()) && std::ranges::any_of(outputs_,
                [row](const auto& o) { return o.source == row; })) ++row;
        if (row < int(inputs_.size())) outputs_.push_back({row, inputs_[row].type, {}});
        else outputs_.push_back({-1, "text", {}});
        render_outputs();
    } else {
        int index = 1;
        while (std::ranges::find(inputs_, "in" + QString::number(index), &Input::name) != inputs_.end()) ++index;
        inputs_.push_back({"in" + QString::number(index), "text"});
        render_inputs();
        render_outputs();
    }
    write_pattern();
    auto* scroll = static_cast<QScrollArea*>(tabs_->currentWidget());
    auto* button = output ? findChild<QPushButton*>("addSendOutput") : add_input_;
    QTimer::singleShot(0, scroll, [scroll, button] { scroll->ensureWidgetVisible(button); });
}

void NamedSendPage::render_inputs()
{
    clear_rows(input_rows_);
    add_input_->setEnabled(editable_ && (!plc_ || inputs_.empty()));
    for (int i = 0; i < int(inputs_.size()); ++i) {
        auto& input = inputs_[i];
        auto* row = table_row(input_rows_, i);
        auto* name = new QLineEdit(input.name);
        name->setObjectName("sendInputName" + QString::number(i));
        name->setAccessibleName(tr("字段名称"));
        name->setFixedWidth(88);
        name->setStyleSheet("QLineEdit:enabled { background:#f7f8f9; }");
        name->setMaxLength(128);
        name->setReadOnly(!editable_);
        row->addWidget(name);
        auto* type = type_box(input.type, editable_);
        type->setObjectName("sendInputType" + QString::number(i));
        row->addWidget(type);
        input.value = field_label({}, 72);
        input.value->setAlignment(Qt::AlignCenter);
        input.value->setTextFormat(Qt::PlainText);
        row->addWidget(input.value);
        input.status = field_label({}, 37);
        input.status->setAlignment(Qt::AlignCenter);
        row->addWidget(input.status);
        auto* remove = delete_button(i, editable_);
        row->addWidget(remove);
        row->addStretch();
        connect(name, &QLineEdit::textChanged, this, [this, i](const QString& text) {
            inputs_[i].name = text.trimmed();
            render_outputs();
            write_pattern();
        });
        connect(type, &QComboBox::currentIndexChanged, this, [this, i, type] {
            auto& input = inputs_[i];
            input.type = type->currentData().toString();
            for (auto& output : outputs_) if (output.source == i) output.type = input.type;
            render_outputs();
            write_pattern();
        });
        connect(remove, &QPushButton::clicked, this, [this, i] {
            inputs_.erase(inputs_.begin() + i);
            for (auto& output : outputs_) {
                if (output.source == i) {
                    output.source = -1;
                    output.constant = default_value(output.type);
                } else if (output.source > i) --output.source;
            }
            render_inputs();
            render_outputs();
            write_pattern();
        });
    }
}

void NamedSendPage::render_outputs()
{
    clear_rows(output_rows_);
    if (direct_separator_) return;
    for (int i = 0; i < int(outputs_.size()); ++i) {
        const auto& output = outputs_[i];
        auto* row = table_row(output_rows_, i);
        auto* type = type_box(output.type, editable_);
        type->setObjectName("sendOutputType" + QString::number(i));
        row->addWidget(type);
        auto* source = new QComboBox;
        source->setObjectName("sendOutputSource" + QString::number(i));
        source->setToolTip(tr("订阅同类型参数，或选择自定义"));
        source->setFixedWidth(150);
        source->setEnabled(editable_);
        source->addItem(tr("自定义"), -1);
        for (int j = 0; j < int(inputs_.size()); ++j) {
            const auto& input = inputs_[j];
            if (input.type == output.type || (input.type.startsWith("fixed") && output.type.startsWith("fixed")))
                source->addItem(input.name, j);
        }
        source->setCurrentIndex(source->findData(output.source));
        row->addWidget(source);
        auto* constant = new QLineEdit(output.constant);
        constant->setObjectName("sendOutputConstant" + QString::number(i));
        constant->setPlaceholderText(tr("自定义内容"));
        constant->setReadOnly(!editable_);
        constant->setFixedWidth(88);
        row->addWidget(constant);
        constant->setVisible(output.source < 0);
        auto* remove = delete_button(i, editable_);
        row->addWidget(remove);
        row->addStretch();
        connect(type, &QComboBox::currentIndexChanged, this, [this, i, type] {
            auto& output = outputs_[i];
            output.type = type->currentData().toString();
            output.source = -1;
            output.constant = default_value(output.type);
            render_outputs();
            write_pattern();
        });
        connect(source, &QComboBox::currentIndexChanged, this, [this, i, source, constant] {
            auto& output = outputs_[i];
            output.source = source->currentData().toInt();
            if (output.source >= 0) output.type = inputs_[output.source].type;
            constant->setVisible(output.source < 0);
            write_pattern();
        });
        connect(constant, &QLineEdit::textChanged, this, [this, i](const QString& value) {
            outputs_[i].constant = value;
            write_pattern();
        });
        connect(remove, &QPushButton::clicked, this, [this, i] {
            outputs_.erase(outputs_.begin() + i);
            render_outputs();
            write_pattern();
        });
    }
}

QString NamedSendPage::check_rows() const
{
    QStringList names;
    for (int i = 0; i < int(inputs_.size()); ++i) {
        const auto& name = inputs_[i].name;
        if (names.contains(name) || !std::holds_alternative<InputId>(SchemaIdFactory::parse<InputId>(name.toStdString())))
            return tr("请填写不重复的字段名称，以字母或下划线开头，只含英文字母、数字、下划线、点或短横线。");
        names << name;
        if (!direct_separator_ && !plc_ && !std::ranges::any_of(outputs_, [i](const auto& o) { return o.source == i; }))
            return tr("请在组装列表中订阅参数“%1”，或从参数列表中删除该参数。").arg(name);
    }
    if (plc_ || direct_separator_) return {};
    for (const auto& output : outputs_) {
        if (output.source >= 0) continue;
        bool ok = true;
        if (output.type == "int") (void)output.constant.toLongLong(&ok);
        if (output.type.startsWith("fixed")) {
            const auto value = output.constant.toDouble(&ok);
            ok = ok && std::isfinite(value);
        }
        if (output.type == "bytes") return tr("字节数据请订阅 bytes 参数。");
        if (!ok) return tr("请填写与组装类型一致的自定义内容。");
    }
    return {};
}

void NamedSendPage::compose()
{
    if (devices_->currentIndex() < 0) return;
    if (const auto message = check_rows(); !message.isEmpty()) {
        error_->setText(message);
        return;
    }
    const auto& device = endpoints_.at(devices_->currentIndex());
    const bool plc = is_plc_communication_adapter(std::get<DeviceResource>(device.location).adapter.text());
    std::optional<PlcAddressItem> target;
    const auto cfg = communication_endpoint(device);
    if (const auto* ep = std::get_if<CommunicationEndpoint>(&cfg); ep && ep->addresses) {
        const auto key = address_->currentData().toString().toStdString();
        auto it = std::ranges::find_if(*ep->addresses, [&](const auto& a) { return a.id.to_string() == key; });
        if (it != ep->addresses->end()) target = *it;
    }
    auto separator = direct_separator_;
    if (auto fmt = edit_send_composition(this, pattern_->text(), editable_, plc, target, &separator); fmt && editable_) {
        if (separator == direct_separator_ && *fmt == pattern_->text()) return;
        direct_separator_ = separator;
        const QSignalBlocker blocked(pattern_);
        pattern_->setText(*fmt);
        read_pattern();
        mark_changed();
    }
}

void NamedSendPage::show_sent(bool clear)
{
    QString text=tr("暂无消息");
    QString status;
    QString value;
    const auto& draft=model_.draft();
    const auto d=std::ranges::find_if(draft.send_definitions,[&](const auto& def){return selected_==def.id;});
    const auto manager=controller_.existing_device_manager();
    if(manager && d!=draft.send_definitions.end()) {
        if(const auto r=manager->named_send_result(d->device,d->id,clear)) {
            const auto& call=r->invocation.invocation;
            const auto* flow=find_workflow(draft,r->workflow);
            const auto* node=flow?find_node(*flow,call.node):nullptr;
            auto hex=[](const auto& bytes){return QString::fromLatin1(QByteArray(reinterpret_cast<const char*>(bytes.data()),bytes.size()).toHex(' '));};
            const QString state=r->failure ? (r->failure->code==ErrorCode::ExternalEffectUnknown?tr("效果未知"):tr("失败"))
                : r->plc?tr("设备已确认"):r->writes.empty()?tr("空正文，写出 0 字节"):tr("本地已写出");
            if (!dirty_) {
                status = r->failure ? QStringLiteral("×") : QStringLiteral("✓");
                // A device record contains the wire body, not individual source values.
                if (!r->failure && !r->plc && inputs_.size() == 1 &&
                    (direct_separator_ || (outputs_.size() == 1 && outputs_[0].source == 0))) {
                    value = inputs_[0].type == "bytes" ? hex(r->body)
                        : QString::fromUtf8(reinterpret_cast<const char*>(r->body.data()), qsizetype(r->body.size()));
                }
            }
            const auto stamp=std::chrono::duration_cast<std::chrono::milliseconds>(r->time.time_since_epoch()).count();
            QStringList lines{QDateTime::fromMSecsSinceEpoch(stamp).toString("yyyy-MM-dd HH:mm:ss.zzz")+"　"+state,
                tr("%1 / %2 · 运行 %3 · 调用 %4 → %5").arg(QString::fromStdString(flow?flow->name:r->workflow.to_string()),
                QString::fromStdString(node?node->name:call.node.to_string())).arg(call.workflow_run.value()).arg(call.invocation.value()).arg(QString::fromStdString(r->target)),
                (r->plc?tr("寄存器数据　"):tr("正文　"))+hex(r->body)};
            if(r->connection) lines<<tr("连接 %1").arg(r->connection);
            for(const auto& segment:r->writes) lines<<tr("线路写出　%1").arg(hex(segment));
            if(r->failure) lines<<QString::fromStdString(r->failure->message);
            text=lines.join('\n');
        }
    }
    for (const auto& input : inputs_) {
        if (input.status->text() != status) {
            input.status->setText(status);
            input.status->setStyleSheet(status == QStringLiteral("✓") ? "color:#218447;" : "color:#bf4b39;");
        }
        input.value->setToolTip(value);
        input.value->setText(input.value->fontMetrics().elidedText(value, Qt::ElideRight, input.value->width()));
    }
    if(sent_->toPlainText()!=text) sent_->setPlainText(text);
}

bool NamedSendPage::can_leave()
{
    if (!dirty_) return true;
    const auto answer = communication_prompt(this, tr("发送事件"), tr("将修改应用到方案草稿吗？"), tr("应用"), true);
    if (answer == CommunicationAnswer::Accept) return apply();
    if (answer != CommunicationAnswer::Discard) return false;
    refresh(selected_);
    return true;
}

bool NamedSendPage::apply()
{
    if (!editable_) return false;
    const auto fail = [this](const QString& issue) { error_->setText(issue); return false; };
    if (devices_->currentIndex() < 0 || name_->text().trimmed().isEmpty()) return fail(tr("请填写名称并选择设备。"));
    if (const auto message = check_rows(); !message.isEmpty()) return fail(message);
    if (std::ranges::any_of(model_.draft().send_definitions, [this](const auto& d) {
            return selected_ != d.id && QString::fromStdString(d.name) == name_->text().trimmed(); }))
        return fail(tr("请填写不重复的事件名称。"));
    const auto& r = endpoints_.at(devices_->currentIndex());
    const bool plc = is_plc_communication_adapter(std::get<DeviceResource>(r.location).adapter.text());
    std::optional<PlcAddressId> address;
    if (plc) {
        auto parsed = IdFactory::parse<PlcAddressId>(address_->currentData().toString().toStdString());
        if (!std::holds_alternative<PlcAddressId>(parsed)) return fail(tr("请先在 PLC 地址表定义可写地址。"));
        address = std::get<PlcAddressId>(parsed);
    }
    const auto pattern = pattern_->text().toStdString();
    const auto checked = parse_send_pattern(pattern, plc);
    if (auto* e = std::get_if<Diagnostic>(&checked)) return fail(QString::fromStdString(e->message));
    auto id = selected_ ? Result<SendDefinitionId>{*selected_} : IdFactory::generate<SendDefinitionId>();
    if (auto* e = std::get_if<Diagnostic>(&id)) return fail(QString::fromStdString(e->message));
    SendDefinition d{std::get<SendDefinitionId>(id), name_->text().trimmed().toStdString(), r.id, pattern, address,
        plc ? std::nullopt : direct_separator_, static_cast<std::uint32_t>(timeout_->value())};
    if (!scene_.edit_draft(tr("编辑发送事件"), [&](Solution& s) -> Result<std::monostate> {
        auto p = std::ranges::find(s.send_definitions, d.id, &SendDefinition::id);
        if (p == s.send_definitions.end()) s.send_definitions.push_back(d);
        else *p = d;
        return std::monostate{};
    })) return false;
    refresh(d.id, true);
    return true;
}

void NamedSendPage::remove_selected()
{
    if (!selected_) return;
    QStringList used;
    for (const auto& flow : model_.draft().workflows) for (const auto& node : flow.nodes) {
        auto* t = std::get_if<ToolConfiguration>(&node.configuration);
        if (t && t->send_definition == selected_) used << QString::fromStdString(flow.name+" / "+node.name);
    }
    if (!used.empty()) {
        error_->setText(tr("请先改绑这些节点：%1").arg(used.join(QStringLiteral("、"))));
        return;
    }
    const auto id = *selected_;
    if (scene_.edit_draft(tr("移除发送事件"), [&](Solution& s) -> Result<std::monostate> {
        std::erase_if(s.send_definitions, [&](const auto& d) { return d.id == id; });
        return std::monostate{};
    })) refresh({});
}
} // namespace visionpro::ui
