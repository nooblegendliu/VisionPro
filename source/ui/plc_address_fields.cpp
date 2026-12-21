#include "plc_address_fields.hpp"
#include "communication_workspace.hpp"
#include "prototype_icons.hpp"
#include <visionpro/core/id_factory.hpp>
#include <visionpro/infrastructure/plc_address.hpp>
#include <QCheckBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QLineEdit>
#include <QPainter>
#include <QShortcut>
#include <QComboBox>
#include <QHeaderView>
#include <QLabel>
#include <QPushButton>
#include <QScreen>
#include <QScrollArea>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QStyle>
#include <QStyledItemDelegate>
#include <QTableWidget>
#include <QVBoxLayout>
#include <algorithm>

namespace visionpro::ui {
using namespace infrastructure;
PlcAddressFields::PlcAddressFields(const PlcAddressTable& addresses, std::optional<std::uint32_t> interval, const workflow::Solution* draft,
    const core::ResourceDefinition* device, QWidget* parent,std::string_view adapter) : QWidget(parent), had_table_(addresses.has_value()), adapter_(adapter)
{
    if (draft && device) {
        for (const auto& flow : draft->workflows) { for (const auto& node : flow.nodes) {
            if (std::ranges::none_of(node.resources, [&](const auto& slot) {
                return slot.slot.text() == "endpoint" && slot.resource.id == device->id; })) { continue; }
            auto parsed = plc_node_address(node);
            if (auto* ref = std::get_if<std::optional<core::PlcAddressId>>(&parsed); ref && *ref) {
                const auto path = QString::fromStdString(flow.name + " / " + node.name);
                references_[**ref].push_back(path);
                scalar_sources_[**ref].push_back(path);
            }
        } }
        for (const auto& d : draft->send_definitions)
            if (d.device==device->id && d.address) references_[*d.address].push_back(tr("发送定义 / %1").arg(QString::fromStdString(d.name)));
        for (const auto& rule : draft->communication_events) {
            if (rule.device != device->id) { continue; }
            if (const auto* poll = std::get_if<workflow::PlcPollEvent>(&rule.source)) {
                references_[poll->address].push_back(tr("接收事件 / %1 · 来源").arg(QString::fromStdString(rule.name)));
                polling_sources_.insert(poll->address);
                if (poll->equals || std::ranges::any_of(rule.targets, [](const auto& t) { return t.input.has_value(); })) {
                    scalar_sources_[poll->address].push_back(tr("接收事件 / %1").arg(QString::fromStdString(rule.name)));
                }
            }
            if (rule.reply) { if (const auto* reply = std::get_if<workflow::PlcEventReply>(&*rule.reply)) {
                references_[reply->address].push_back(tr("接收事件 / %1 · 回复").arg(QString::fromStdString(rule.name)));
            } }
        }
        for (const auto& rule : draft->communication_signals) {
            if (rule.device != device->id) { continue; }
            if (const auto* out = std::get_if<workflow::PlcSignalPayload>(&rule.output)) {
                references_[out->address].push_back((std::holds_alternative<workflow::HeartbeatSignal>(rule.source) ?
                    tr("心跳 / ") : tr("状态通知 / ")) + QString::fromStdString(rule.name));
            }
        }
    }
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->addWidget(new QLabel(!adapter_.starts_with("visionpro.modbus.") ? tr("添加本协议支持的读写地址，在地址选项中设置站号、存储区或标签名。") : tr("保持寄存器地址从 0 开始，FC03 可连续读 1～125 个，FC06 写一个，FC16 写 1～123 个。应答超时只限制等待回复的时间。"), this));
    auto* schedule = new QHBoxLayout;
    auto* label = new QLabel(tr("设备轮询间隔"), this);
    interval_ = new QSpinBox(this);
    interval_->setObjectName("plcPollInterval");
    interval_->setRange(0, 60000);
    interval_->setSuffix(tr(" ms"));
    interval_->setSpecialValueText(tr("未设置"));
    interval_->setValue(static_cast<int>(interval.value_or(0)));
    label->setBuddy(interval_);
    schedule->addWidget(label);
    schedule->addWidget(interval_);
    schedule->addWidget(new QLabel(tr("连接后按此间隔读已勾选的地址。去重时，连续相同的值只记一次更新。"), this), 1);
    layout->addLayout(schedule);
    table_ = new QTableWidget(0, 9, this);
    table_->setObjectName("plcAddressTable");
    table_->setHorizontalHeaderLabels({tr("名称"), tr("功能"), tr("寄存器"), tr("应答超时"), tr("引用位置"), tr("轮询读取"), tr("值去重"), tr("连续寄存器数"),tr("地址选项")});
    table_->horizontalHeader()->moveSection(7, 3);
    table_->horizontalHeader()->setSectionResizeMode(QHeaderView::ResizeToContents);
    table_->horizontalHeader()->setSectionResizeMode(4, QHeaderView::Stretch);
    table_->horizontalHeader()->setMinimumSectionSize(80);
    table_->verticalHeader()->setDefaultSectionSize(36);
    table_->setSelectionBehavior(QAbstractItemView::SelectRows);
    layout->addWidget(table_);
    auto* actions = new QHBoxLayout;
    auto* add = new QPushButton(tr("添加地址项"), this);
    add->setObjectName("addPlcAddress");
    remove_ = new QPushButton(tr("移除地址项"), this);
    remove_->setObjectName("removePlcAddress");
    remove_->setEnabled(false);
    actions->addWidget(add);
    actions->addWidget(remove_);
    auto* more=new QPushButton(tr("地址选项…"),this);
    connect(more,&QPushButton::clicked,this,[this]{ edit_options(table_->currentRow()); });
    actions->addWidget(more);
    connect(table_,&QTableWidget::cellDoubleClicked,this,[this](int row,int column) { if(column==8) edit_options(row); });
    auto* expand=new QPushButton(tr("放大地址表"),this);
    actions->addWidget(expand);
    connect(expand,&QPushButton::clicked,this,[this] {
        QDialog dialog(this);
        auto* layout = new QVBoxLayout(&dialog);
        layout->setContentsMargins(0, 0, 0, 0);
        layout->setSpacing(0);
        add_communication_title(dialog, *layout, tr("PLC 地址空间"));
        auto* body = new QVBoxLayout;
        body->setContentsMargins(21, 17, 21, 17);
        layout->addLayout(body, 1);
        body->addWidget(table_);
        auto* buttons = new QDialogButtonBox(QDialogButtonBox::Close);
        buttons->button(QDialogButtonBox::Close)->setText(tr("关闭"));
        add_communication_footer(*layout, buttons);
        connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
        dialog.showMaximized();
        dialog.exec();
        static_cast<QVBoxLayout*>(this->layout())->insertWidget(2,table_);
        table_->show();
    });
    auto* clear=new QPushButton(tr("清空地址定义…"),this);
    actions->addWidget(clear);
    connect(clear,&QPushButton::clicked,this,[this]{
        const auto reason = removal_block(-1);
        if (!reason.isEmpty()) { communication_notice(this, tr("地址仍有引用"), reason); return; }
        if (!table_->rowCount() || communication_prompt(this, tr("清空地址定义"),
            tr("从本次编辑中移除全部地址？")) != CommunicationAnswer::Accept) return;
        ids_.clear(); options_.clear(); table_->setRowCount(0); had_table_=true; update_poll_interval();
    });
    actions->addStretch();
    layout->addLayout(actions);
    connect(table_, &QTableWidget::currentCellChanged, this, [this](int row) {
        const bool valid = row >= 0 && static_cast<std::size_t>(row) < ids_.size();
        const bool used = valid && references_.contains(ids_.at(row));
        remove_->setEnabled(valid && !used);
        remove_->setToolTip(used ? tr("请先修改引用位置中列出的节点或通信规则。") : QString{});
    });
    connect(add, &QPushButton::clicked, this, [this] {
        auto id = core::IdFactory::generate<core::PlcAddressId>();
        if (auto* key = std::get_if<core::PlcAddressId>(&id)) {
            append({*key, tr("地址项 %1").arg(table_->rowCount()+1).toStdString(), PlcFunction::ReadHolding, 0});
            table_->setCurrentCell(table_->rowCount()-1, 0);
        }
    });
    connect(remove_, &QPushButton::clicked, this, [this] {
        const auto row = table_->currentRow();
        if (row < 0) return;
        const auto reason = removal_block(row);
        if (!reason.isEmpty()) { communication_notice(this, tr("地址被关联"), reason); return; }
        table_->clearSelection();
        table_->setCurrentCell(-1,-1);
        ids_.erase(ids_.begin()+row);
        options_.erase(options_.begin()+row);
        table_->removeRow(row);
        update_poll_interval();
    });
    if (addresses) { for (const auto& item : *addresses) { append(item); } }
}

QString PlcAddressFields::removal_block(int row) const
{
    QStringList uses;
    for (const auto& [id, paths] : references_) {
        if (row < 0 || ids_.at(row) == id) uses.append(paths);
    }
    if (!uses.empty()) return tr("请先修改以下引用位置：\n%1").arg(uses.join('\n'));
    if (row >= 0 && std::ranges::any_of(options_, [&](const auto& item) { return item.follows == ids_.at(row); }))
        return tr("请先改绑跟随此项的地址。");
    return {};
}

void PlcAddressFields::append(const PlcAddressItem& item)
{
    int row = table_->rowCount();
    ids_.push_back(item.id);
    options_.push_back(item);
    table_->insertRow(row);
    table_->setItem(row, 0, new QTableWidgetItem(QString::fromStdString(item.name)));
    auto* function = new QComboBox(table_);
    function->addItem(adapter_.starts_with("visionpro.modbus.") ? tr("读 FC03") : tr("读数据"), int(PlcFunction::ReadHolding));
    function->addItem(adapter_.starts_with("visionpro.modbus.") ? tr("写 FC06") : tr("写单值"), int(PlcFunction::WriteSingle));
    function->addItem(adapter_.starts_with("visionpro.modbus.") ? tr("多寄存器写 FC16") : tr("写数据块"), int(PlcFunction::WriteMultiple));
    function->setCurrentIndex(function->findData(int(item.function)));
    function->setEnabled(!references_.contains(item.id));
    table_->setCellWidget(row, 1, function);
    auto* address = new QSpinBox(table_);
    address->setRange(0, 65535);
    address->setValue(item.address);
    table_->setCellWidget(row, 2, address);
    auto* count = new QSpinBox(table_);
    count->setRange(1, 125);
    count->setValue(item.quantity);
    count->setEnabled(item.function != PlcFunction::WriteSingle && !scalar_sources_.contains(item.id));
    if (scalar_sources_.contains(item.id)) {
        count->setToolTip(tr("单值引用：%1。请添加独立块读地址，或先改绑引用。").arg(scalar_sources_.at(item.id).join(tr("、"))));
    }
    table_->setCellWidget(row, 7, count);
    auto* timeout = new QSpinBox(table_);
    timeout->setRange(0, 60000);
    timeout->setSuffix(tr(" ms"));
    timeout->setSpecialValueText(tr("未单设"));
    timeout->setToolTip(tr("未单设时，节点读取或写入沿用本次操作的总时限，后台轮询等候应答 1000 ms。"));
    timeout->setValue(static_cast<int>(item.response_timeout_ms.value_or(0)));
    table_->setCellWidget(row, 3, timeout);
    auto uses = references_.find(item.id);
    auto* refs = new QTableWidgetItem(uses == references_.end() ? tr("无") : uses->second.join(tr("、")));
    refs->setFlags(refs->flags() & ~Qt::ItemIsEditable);
    refs->setToolTip(refs->text());
    table_->setItem(row, 4, refs);
    auto* poll = new QCheckBox(table_);
    auto* dedup = new QCheckBox(table_);
    poll->setAccessibleName(tr("轮询读取"));
    dedup->setAccessibleName(tr("值去重"));
    table_->setCellWidget(row, 5, poll);
    table_->setCellWidget(row, 6, dedup);
    const bool event_source = polling_sources_.contains(item.id) && item.poll_interval_ms;
    poll->setEnabled(item.function == PlcFunction::ReadHolding && !event_source);
    if (event_source) { poll->setToolTip(tr("接收事件使用此轮询项。先修改事件来源，才能关闭轮询。")); }
    poll->setChecked(item.poll_interval_ms.has_value());
    dedup->setEnabled(poll->isChecked() || item.follows.has_value());
    dedup->setChecked(item.suppress_duplicates);
    connect(poll, &QCheckBox::toggled, this, [this, dedup](bool on) {
        dedup->setEnabled(on);
        if (!on) { dedup->setChecked(false); }
        update_poll_interval();
    });
    connect(function, &QComboBox::currentIndexChanged, this, [this, function, poll, count, id=item.id] {
        const bool can_poll = function->currentData().toInt() == int(PlcFunction::ReadHolding);
        if (!can_poll) {
            poll->setChecked(false);
            const auto found=std::ranges::find(ids_,id);
            if(found!=ids_.end()){auto& options=options_[found-ids_.begin()];options.upload=false;options.auto_group=false;options.follows.reset();show_options(int(found-ids_.begin()));}
        }
        const bool single=function->currentData().toInt()==int(PlcFunction::WriteSingle);
        count->setMaximum(function->currentData().toInt()==16?123:125);
        if(single)count->setValue(1);
        count->setEnabled(!single && !scalar_sources_.contains(id));
        poll->setEnabled(can_poll);
    });
    show_options(row);
    update_poll_interval();
}

void PlcAddressFields::show_options(int row)
{
    const auto& a=options_.at(row);
    auto* cell=new QTableWidgetItem(tr("站 %1 · %2%3%4")
        .arg(a.unit?QString::number(*a.unit):tr("继承"),QStringList{"UInt16","Int16","UInt32","Int32","Float32","String"}.at(static_cast<int>(a.value_type)),
            a.upload?tr(" · 上传"):QString{},a.follows?tr(" · 跟随"):QString{}));
    cell->setFlags(cell->flags() & ~Qt::ItemIsEditable);
    table_->setItem(row,8,cell);
}
namespace {
QFormLayout* address_body(QVBoxLayout* layout)
{
    auto* scroll = new QScrollArea;
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    auto* page = new QWidget;
    auto* form = new QFormLayout(page);
    form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
    form->setRowWrapPolicy(QFormLayout::DontWrapRows);
    form->setFormAlignment(Qt::AlignTop);
    form->setLabelAlignment(Qt::AlignLeft | Qt::AlignVCenter);
    form->setHorizontalSpacing(5);
    form->setVerticalSpacing(10);
    form->setContentsMargins(4, 3, 10, 4);
    scroll->setWidget(page);
    scroll->viewport()->setAutoFillBackground(false);
    page->setAutoFillBackground(false);
    layout->addWidget(scroll, 1);
    return form;
}
}

void PlcAddressFields::edit_options(int row)
{
    if (row < 0 || row >= table_->rowCount()) return;
    QDialog dialog(this);
    dialog.setObjectName("plcAddressOptions");
    auto* layout = new QVBoxLayout(&dialog);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);
    add_communication_title(dialog, *layout, tr("地址选项 · %1").arg(table_->item(row, 0)->text()));
    auto* body = new QVBoxLayout;
    body->setContentsMargins(21, 17, 21, 17);
    layout->addLayout(body, 1);
    const auto apply = address_form(address_body(body), row, false);
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    buttons->button(QDialogButtonBox::Ok)->setText(tr("确定"));
    buttons->button(QDialogButtonBox::Cancel)->setText(tr("取消"));
    add_communication_footer(*layout, buttons);
    connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    dialog.resize(430, 462);
    if (dialog.exec() == QDialog::Accepted) apply();
}

// Both entry points edit the same address row. The full form keeps the table's reference
// restrictions and polling controls in sync while the modal editor owns the draft.
std::function<void()> PlcAddressFields::address_form(QFormLayout* form, int row, bool complete)
{
    const auto& a = options_.at(row);
    auto* function = qobject_cast<QComboBox*>(table_->cellWidget(row, 1));
    auto* poll = qobject_cast<QCheckBox*>(table_->cellWidget(row, 5));
    auto* dedup = qobject_cast<QCheckBox*>(table_->cellWidget(row, 6));
    const auto field = [form](const QString& title, QWidget* widget) {
        auto* label = new QLabel(title);
        label->setFixedWidth(113);
        label->setMinimumHeight(29);
        label->setStyleSheet("color:#525862;");
        label->setWordWrap(true);
        label->setBuddy(widget);
        widget->setAccessibleName(title);
        form->addRow(label, widget);
    };
    const auto flag = [&](const QString& title, bool checked) {
        auto* box = new QCheckBox;
        box->setChecked(checked);
        box->setProperty("commSwitch", true);
        box->setFixedWidth(35);
        field(title, box);
        return box;
    };
    const auto spin = [&](const QString& title, QSpinBox* source) {
        auto* control = new QSpinBox;
        const auto sync = [control, source] {
            control->setRange(source->minimum(), source->maximum());
            control->setSpecialValueText(source->specialValueText());
            control->setValue(source->value());
            control->setEnabled(source->isEnabled());
        };
        control->setToolTip(source->toolTip());
        sync();
        field(title, control);
        connect(control, &QSpinBox::valueChanged, source, &QSpinBox::setValue);
        connect(source, &QSpinBox::valueChanged, control, sync);
        return control;
    };
    const bool modbus = adapter_.starts_with("visionpro.modbus.");
    const bool logix = adapter_ == "visionpro.logix.cip.tcp";
    if (complete) {
        auto* name = new QLineEdit(table_->item(row, 0)->text());
        name->setObjectName("plcAddressName");
        field(tr("设备名称"), name);
        connect(name, &QLineEdit::textChanged, this, [this, row](const QString& value) { table_->item(row, 0)->setText(value); });
        auto* heading = new QLabel(tr("通信参数"));
        heading->setProperty("commHeading", true);
        form->addRow(heading);
        auto* mode = new QComboBox;
        for (int i = 0; i < function->count(); ++i) mode->addItem(function->itemText(i), function->itemData(i));
        mode->setCurrentIndex(function->currentIndex());
        mode->setEnabled(function->isEnabled());
        mode->setObjectName("plcAddressFunction");
        field(tr("功能"), mode);
        connect(mode, &QComboBox::currentIndexChanged, function, &QComboBox::setCurrentIndex);
    }
    auto* station = new QSpinBox;
    station->setRange(-1, 255);
    station->setSpecialValueText(tr("使用设备站号"));
    station->setValue(a.unit ? int(*a.unit) : -1);
    field(modbus ? tr("设备地址") : tr("站号"), station);
    form->setRowVisible(station, !logix && !adapter_.starts_with("visionpro.melsec.3e."));
    auto* area = new QComboBox;
    area->setEditable(logix);
    if (logix) area->addItem(QString::fromStdString(a.area));
    else if (adapter_.starts_with("visionpro.melsec.3") || adapter_.starts_with("visionpro.melsec.4")) area->addItems({"D","M"});
    else if (adapter_.starts_with("visionpro.omron.fins.")) area->addItems({"DM","WR"});
    else if (adapter_.starts_with("visionpro.omron.")) area->addItem("DM");
    else if (adapter_.starts_with("visionpro.panasonic.")) area->addItem("DT");
    else area->addItem("D");
    if (!a.area.empty()) area->setCurrentText(QString::fromStdString(a.area));
    field(logix ? tr("标签名称") : tr("软元件类型"), area);
    form->setRowVisible(area, !modbus);
    auto* serial = new QComboBox;
    serial->addItems({"RTU", "ASCII"});
    serial->setCurrentIndex(int(a.serial_mode));
    field(tr("协议类型"), serial);
    form->setRowVisible(serial, adapter_ == "visionpro.modbus.serial");
    auto* type = new QComboBox;
    type->addItems({"UInt16", "Int16", "UInt32", "Int32", "Float32", "String"});
    type->setCurrentIndex(int(a.value_type));
    field(tr("数据类型"), type);
    auto* order = new QComboBox;
    order->addItems({"ABCD", "BADC", "CDAB", "DCBA"});
    order->setCurrentIndex(int(a.order));
    field(tr("发送顺序"), order);
    auto* encoding = new QComboBox;
    encoding->addItems({"UTF-8", "ASCII"});
    encoding->setCurrentIndex(int(a.encoding));
    field(tr("字符串编码"), encoding);
    auto* nul = flag(tr("字符串末尾加 NUL"), a.string_nul);
    auto* swap = flag(tr("交换相邻字节"), a.order == PlcByteOrder::BADC || a.order == PlcByteOrder::DCBA);
    QSpinBox* quantity{};
    if (complete) {
        auto* start = spin(modbus ? tr("寄存器地址") : tr("软元件地址"), qobject_cast<QSpinBox*>(table_->cellWidget(row, 2)));
        start->setObjectName("plcRegisterStart");
        quantity = spin(modbus ? tr("寄存器个数") : tr("软元件点数"), qobject_cast<QSpinBox*>(table_->cellWidget(row, 7)));
        spin(tr("超时时间(ms)"), qobject_cast<QSpinBox*>(table_->cellWidget(row, 3)));
    }
    auto* leader = new QComboBox;
    leader->addItem(tr("无"), -1);
    for (int i = 0; i < table_->rowCount(); ++i) {
        if (i == row || !qobject_cast<QCheckBox*>(table_->cellWidget(i, 5))->isChecked()) continue;
        leader->addItem(table_->item(i, 0)->text(), i);
        if (a.follows == ids_[i]) leader->setCurrentIndex(leader->count() - 1);
    }
    field(tr("关联地址"), leader);
    QCheckBox *polling{}, *unique{};
    QSpinBox* interval{};
    if (complete) {
        polling = flag(tr("轮询读取"), poll->isChecked());
        polling->setToolTip(poll->toolTip());
        connect(polling, &QCheckBox::toggled, poll, &QCheckBox::setChecked);
        connect(poll, &QCheckBox::toggled, polling, &QCheckBox::setChecked);
        interval = spin(tr("轮询间隔(ms)"), interval_);
        unique = flag(tr("轮询数据去重"), dedup->isChecked());
        connect(unique, &QCheckBox::toggled, dedup, &QCheckBox::setChecked);
        connect(dedup, &QCheckBox::toggled, unique, &QCheckBox::setChecked);
    }
    auto* upload = flag(tr("数据上传"), a.upload);
    auto* automatic = flag(tr("相邻地址合读"), a.auto_group);
    const auto reading = [function] { return function->currentData().toInt() == int(PlcFunction::ReadHolding); };
    const auto update = [=, this] {
        const bool text = type->currentIndex() == int(PlcValueType::String);
        const bool read = reading();
        form->setRowVisible(encoding, text);
        form->setRowVisible(nul, text);
        form->setRowVisible(order, !text);
        form->setRowVisible(swap, text && !read);
        form->setRowVisible(leader, read);
        form->setRowVisible(upload, read);
        form->setRowVisible(automatic, read);
        if (complete) {
            const auto* count = qobject_cast<QSpinBox*>(table_->cellWidget(row, 7));
            quantity->setMaximum(count->maximum());
            quantity->setEnabled(count->isEnabled());
            polling->setEnabled(poll->isEnabled());
            unique->setEnabled(poll->isChecked() || leader->currentIndex() > 0);
            interval->setMinimum(interval_->minimum());
            interval->setSpecialValueText(interval_->specialValueText());
            form->setRowVisible(interval, read && poll->isChecked());
            form->setRowVisible(polling, read);
            form->setRowVisible(unique, read);
        }
    };
    connect(function, &QComboBox::currentIndexChanged, form, update);
    connect(type, &QComboBox::currentIndexChanged, form, update);
    connect(leader, &QComboBox::currentIndexChanged, form, [=](int i) {
        if (i > 0) { if (polling) polling->setChecked(false); automatic->setChecked(false); }
        update();
    });
    if (polling) {
        connect(polling, &QCheckBox::toggled, form, [=](bool enabled) {
            if (enabled) leader->setCurrentIndex(0);
            else automatic->setChecked(false);
            update();
        });
        connect(automatic, &QCheckBox::toggled, form, [=](bool enabled) { if (enabled) polling->setChecked(true); });
    }
    update();
    return [=, this] {
        auto& item = options_.at(row);
        item.unit = station->value() < 0 ? std::nullopt : std::optional{static_cast<std::uint8_t>(station->value())};
        item.value_type = static_cast<PlcValueType>(type->currentIndex());
        item.order = static_cast<PlcByteOrder>(order->currentIndex());
        if (item.value_type == PlcValueType::String && !reading())
            item.order = swap->isChecked() ? PlcByteOrder::BADC : PlcByteOrder::ABCD;
        item.serial_mode = static_cast<PlcSerialMode>(serial->currentIndex());
        item.area = modbus ? "" : area->currentText().trimmed().toStdString();
        item.encoding = static_cast<PlcTextEncoding>(encoding->currentIndex());
        item.string_nul = nul->isChecked();
        item.upload = reading() && upload->isChecked();
        item.auto_group = reading() && automatic->isChecked();
        const int index = leader->currentData().toInt();
        item.follows = !reading() || index < 0 ? std::nullopt : std::optional{ids_.at(index)};
        if (item.follows) { poll->setChecked(false); item.auto_group = false; }
        else if (item.auto_group) poll->setChecked(true);
        dedup->setEnabled(poll->isChecked() || item.follows.has_value());
        if (!dedup->isEnabled()) dedup->setChecked(false);
        if (item.value_type == PlcValueType::UInt32 || item.value_type == PlcValueType::Int32 || item.value_type == PlcValueType::Float32) {
            auto* count = qobject_cast<QSpinBox*>(table_->cellWidget(row, 7));
            if (count->isEnabled() && count->value() == 1) count->setValue(2);
        }
        show_options(row);
    };
}
void PlcAddressFields::update_poll_interval()
{
    bool required = false;
    for (int row = 0; row < table_->rowCount(); ++row) {
        const auto* poll = qobject_cast<QCheckBox*>(table_->cellWidget(row,5));
        if (poll && poll->isChecked()) { required = true; break; }
    }
    if (required && !interval_->value()) { interval_->setValue(1000); }
    interval_->setMinimum(required ? 1 : 0);
    interval_->setSpecialValueText(required ? QString{} : tr("未设置"));
}

std::optional<std::uint32_t> PlcAddressFields::poll_interval() const
{
    return interval_->value() ? std::optional<std::uint32_t>(interval_->value()) : std::nullopt;
}

PlcAddressTable PlcAddressFields::values() const
{
    if (ids_.empty() && !had_table_) { return {}; }
    std::vector<PlcAddressItem> result;
    for (int r = 0; r < table_->rowCount(); ++r) {
        int ms = qobject_cast<QSpinBox*>(table_->cellWidget(r,3))->value();
        result.push_back({ids_.at(r), table_->item(r,0)->text().trimmed().toStdString(),
            static_cast<PlcFunction>(qobject_cast<QComboBox*>(table_->cellWidget(r,1))->currentData().toInt()),
            static_cast<uint16_t>(qobject_cast<QSpinBox*>(table_->cellWidget(r,2))->value()),
            ms ? std::optional<uint32_t>(ms) : std::nullopt,
            qobject_cast<QCheckBox*>(table_->cellWidget(r,5))->isChecked() ? poll_interval() : std::nullopt,
            qobject_cast<QCheckBox*>(table_->cellWidget(r,6))->isChecked(),
            static_cast<std::uint16_t>(qobject_cast<QSpinBox*>(table_->cellWidget(r,7))->value()),
            options_[r].unit,options_[r].value_type,options_[r].order,options_[r].upload,options_[r].string_nul,
            options_[r].auto_group,options_[r].follows,options_[r].serial_mode,options_[r].area,options_[r].encoding});
    }
    return result;
}

namespace {
enum RegisterRole { AddressIndex = Qt::UserRole, AddressName, AddressColor };

class RegisterDelegate final : public QStyledItemDelegate {
public:
    using QStyledItemDelegate::QStyledItemDelegate;
    void paint(QPainter* painter, const QStyleOptionViewItem& option, const QModelIndex& index) const override
    {
        const bool header = !index.row() || !index.column();
        const bool active = option.state & QStyle::State_Selected;
        const auto box = option.rect;
        painter->save();
        painter->fillRect(box, header ? QColor("#e7e9ec") : active ? QColor("#fff5e8") : Qt::white);
        auto body = box;
        auto font = option.font;
        if (!header) {
            const auto name = index.data(AddressName).toString();
            if (!name.isEmpty()) {
                const auto color = index.data(AddressColor).value<QColor>();
                const QRect strip(box.x() + 1, box.y() + 1, box.width() - 2, 15);
                font.setPixelSize(11);
                painter->setFont(font);
                painter->fillRect(strip, color);
                painter->setPen(color == QColor("#40a458") ? Qt::white : QColor("#442d00"));
                painter->drawText(strip, Qt::AlignCenter, painter->fontMetrics().elidedText(name, Qt::ElideRight, strip.width() - 2));
                body.setTop(strip.bottom() + 1);
            }
            font.setFamily("Consolas");
            font.setPixelSize(12);
        }
        painter->setFont(font);
        painter->setPen(QColor("#282c32"));
        painter->drawText(body, Qt::AlignCenter, index.data().toString());
        if (active) {
            painter->setPen(QColor("#ea750b"));
            painter->drawRect(box.adjusted(0, 0, -1, -1));
        }
        painter->restore();
    }
};
}

PlcRegisterPanel::PlcRegisterPanel(QWidget* parent, const core::ResourceDefinition& resource, const workflow::Solution& draft,
    bool editable, std::function<void(core::ResourceDefinition)> save, std::function<void(bool sync)> command)
    : QWidget(parent), draft_(draft), resource_(resource), save_(std::move(save))
{
    setObjectName("plcRegisterPanel");
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(9);
    layout->setAlignment(Qt::AlignTop);
    auto parsed = communication_endpoint(resource);
    if (const auto* error = std::get_if<core::Diagnostic>(&parsed)) {
        auto* label = new QLabel;
        label->setTextFormat(Qt::PlainText);
        label->setWordWrap(true);
        label->setText(QString::fromStdString(error->message));
        layout->addWidget(label);
        return;
    }
    endpoint_ = std::get<CommunicationEndpoint>(std::move(parsed));
    const auto count = endpoint_.addresses ? int(endpoint_.addresses->size()) : 0;
    const bool writable = editable && bool(save_);
    auto* border = new QFrame;
    border->setStyleSheet("background:#d4d8dd;");
    border->setFixedHeight(1);
    layout->addWidget(border);
    auto* top = new QHBoxLayout;
    auto* title = new QLabel(tr("寄存器地址"));
    title->setProperty("commHeading", true);
    top->addWidget(title);
    auto* first_label = new QLabel(tr("首地址"));
    first_label->setProperty("commMuted", true);
    top->addWidget(first_label);
    first_ = new QSpinBox;
    first_->setObjectName("plcFirstAddress");
    first_->setRange(0, 65535);
    first_->setFixedWidth(100);
    first_->setKeyboardTracking(false);
    first_label->setBuddy(first_);
    if (count) {
        first_->setValue(endpoint_.addresses->front().address);
        selected_ = 0;
        can_sync_ = std::ranges::any_of(*endpoint_.addresses, [](const auto& a) { return a.function == PlcFunction::ReadHolding; });
    }
    top->addWidget(first_);
    top->addStretch();
    const auto action = [this, writable](QHBoxLayout& row, const char* name, const QString& label, Action operation) {
        auto* button = new QPushButton(label);
        button->setObjectName(name);
        button->setAutoDefault(false);
        button->setEnabled(writable);
        row.addWidget(button);
        connect(button, &QPushButton::clicked, this, [this, operation] { edit(operation); });
        return button;
    };
    auto* add = action(*top, "newPlcAddress", tr("新建地址"), Action::Add);
    add->setIcon(prototype_icon("Plus", QColor("#46535e")));
    add->setIconSize({14, 14});
    auto* clear = action(*top, "clearPlcAddresses", tr("清空"), Action::Clear);
    clear->setToolTip(tr("清空全部地址"));
    clear->setEnabled(writable && count);
    layout->addLayout(top);

    grid_ = new QTableWidget(5, 11);
    grid_->setObjectName("plcRegisterGrid");
    grid_->setAccessibleName(title->text());
    grid_->setItemDelegate(new RegisterDelegate(grid_));
    grid_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    grid_->setSelectionMode(QAbstractItemView::SingleSelection);
    grid_->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    grid_->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    grid_->horizontalHeader()->hide();
    grid_->verticalHeader()->hide();
    grid_->horizontalHeader()->setSectionResizeMode(QHeaderView::Stretch);
    grid_->verticalHeader()->setMinimumSectionSize(20);
    grid_->setMinimumWidth(470);
    grid_->setStyleSheet("#plcRegisterGrid { border:1px solid #d4d8dd; gridline-color:#e2e4e7; background:white; }");
    for (int row = 0; row < 5; ++row) {
        grid_->setRowHeight(row, row ? 34 : 26);
        for (int col = 0; col < 11; ++col) {
            auto* cell = new QTableWidgetItem;
            if (!row || !col) cell->setFlags(Qt::ItemIsEnabled);
            if (!row) cell->setText(col ? QString::number(col - 1) : tr("地址"));
            grid_->setItem(row, col, cell);
        }
    }
    grid_->setFixedHeight(26 + 34 * 4 + 2);
    layout->addWidget(grid_);

    auto* bottom = new QHBoxLayout;
    auto* total = new QLabel(tr("创建总数　%1").arg(count));
    total->setObjectName("plcAddressCount");
    total->setProperty("commMuted", true);
    bottom->addWidget(total);
    edit_ = action(*bottom, "editPlcAddress", tr("编辑地址"), Action::Edit);
    remove_ = action(*bottom, "deletePlcAddress", {}, Action::Remove);
    remove_->setIcon(prototype_icon("Trash2", QColor("#46535e")));
    remove_->setIconSize({14, 14});
    remove_->setToolTip(tr("删除选中地址"));
    remove_->setAccessibleName(remove_->toolTip());
    bottom->addStretch();
    sync_ = new QPushButton(tr("数据同步"));
    sync_->setObjectName("syncPlcRegisters");
    test_ = new QPushButton(tr("发送测试"));
    test_->setObjectName("testPlcRegisters");
    for (auto* button : {sync_, test_}) {
        button->setAutoDefault(false);
        bottom->addWidget(button);
        connect(button, &QPushButton::clicked, this, [command, sync = button == sync_] {
            if (command) command(sync);
        });
    }
    layout->addLayout(bottom);
    connect(first_, &QSpinBox::valueChanged, this, [this] {
        selected_ = -1;
        update_grid();
        grid_->setCurrentCell(1, 1);
        update_selection();
    });
    connect(grid_, &QTableWidget::currentCellChanged, this, [this] { update_selection(); });
    connect(grid_, &QTableWidget::cellDoubleClicked, this, [this](int row, int column) {
        if (row && column && selected_ >= 0 && edit_->isEnabled()) edit(Action::Edit);
    });
    update_grid();
    grid_->setCurrentCell(1, 1);
    update_selection();
    refresh({}, false);
}

void PlcRegisterPanel::update_selection()
{
    const auto* cell = grid_->currentItem();
    selected_ = cell && cell->row() && cell->column() ? cell->data(AddressIndex).toInt() : -1;
    edit_->setVisible(selected_ >= 0);
    remove_->setVisible(selected_ >= 0);
}

void PlcRegisterPanel::select_address(const QString& id)
{
    if (!grid_ || !endpoint_.addresses) return;
    const auto& addresses = *endpoint_.addresses;
    const auto found = std::ranges::find_if(addresses, [&](const auto& a) { return QString::fromStdString(a.id.to_string()) == id; });
    selected_ = found == addresses.end() ? -1 : int(found - addresses.begin());
    const QSignalBlocker block(first_);
    if (selected_ >= 0) first_->setValue(found->address);
    update_grid();
    grid_->setCurrentCell(selected_ < 0 ? -1 : 1, selected_ < 0 ? -1 : 1);
    update_selection();
}

void PlcRegisterPanel::refresh(const std::vector<PlcPollStatus>& polls, bool online)
{
    if (!grid_) return;
    sync_->setEnabled(online && can_sync_);
    test_->setEnabled(online && endpoint_.addresses && !endpoint_.addresses->empty());
    std::map<core::PlcAddressId, QByteArray> samples;
    for (const auto& p : polls) {
        if (!online || p.error || !p.sampled_at) continue;
        if (!p.bytes.empty()) {
            samples.emplace(p.id, QByteArray(reinterpret_cast<const char*>(p.bytes.data()), qsizetype(p.bytes.size())));
        } else if (p.value) {
            QByteArray bytes;
            bytes.append(char(*p.value >> 8)).append(char(*p.value & 0xff));
            samples.emplace(p.id, bytes);
        }
    }
    if (samples == samples_) return;
    samples_ = std::move(samples);
    update_grid();
}

void PlcRegisterPanel::update_grid()
{
    const QSignalBlocker block(grid_);
    for (int row = 1; row <= 4; ++row) {
        const int start = first_->value() + 10 * (row - 1);
        grid_->item(row, 0)->setText(start <= 65535 ? QString::number(start) : QString{});
        for (int col = 1; col <= 10; ++col) {
            const int point = start + col - 1;
            auto* cell = grid_->item(row, col);
            int index = -1;
            if (endpoint_.addresses) {
                const auto& addresses = *endpoint_.addresses;
                const auto contains = [point](const PlcAddressItem& item) {
                    return point >= item.address && point < int(item.address) + item.quantity;
                };
                if (selected_ >= 0 && contains(addresses.at(selected_))) index = selected_;
                else if (const auto hit = std::ranges::find_if(addresses, contains); hit != addresses.end())
                    index = int(hit - addresses.begin());
            }
            cell->setFlags(point > 65535 ? Qt::NoItemFlags : Qt::ItemIsEnabled | Qt::ItemIsSelectable);
            cell->setData(AddressIndex, index);
            cell->setData(AddressName, {});
            if (index < 0) {
                cell->setText({});
                cell->setToolTip(point > 65535 ? QString{} : tr("选择地址 %1").arg(point));
                continue;
            }
            const auto& item = endpoint_.addresses->at(index);
            const int offset = 2 * (point - item.address);
            if (!offset) {
                cell->setData(AddressName, QString::fromStdString(item.name));
                cell->setData(AddressColor, QColor(item.poll_interval_ms ? "#40a458" : item.follows ? "#a4d643" : "#f5b321"));
            }
            const auto it = samples_.find(item.id);
            const bool read = it != samples_.end() && offset + 2 <= it->second.size();
            cell->setText(read ? QString::fromLatin1(it->second.mid(offset, 2).toHex().toUpper()) : tr("—"));
            cell->setToolTip(tr("%1 · %2 · 双击编辑").arg(QString::fromStdString(item.name)).arg(point));
        }
    }
}

void PlcRegisterPanel::edit(Action action)
{
    if (!save_) return;
    // The owner may replace this panel synchronously when publishing a successful edit.
    const auto save = save_;
    if (auto changed = edit_dialog(action)) save(std::move(*changed));
}

std::optional<core::ResourceDefinition> PlcRegisterPanel::edit_dialog(Action action)
{
    const bool clear = action == Action::Clear;
    const bool remove = action == Action::Remove;
    const bool add = action == Action::Add;
    if ((remove || action == Action::Edit) && selected_ < 0) return {};
    QDialog dialog(this);
    dialog.setObjectName("plcAddressEditor");
    auto* layout = new QVBoxLayout(&dialog);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);
    add_communication_title(dialog, *layout, clear ? tr("清空地址空间") :
        remove ? tr("删除地址") : tr("设备管理"));
    auto* body = new QVBoxLayout;
    body->setContentsMargins(21, 17, 21, 17);
    layout->addLayout(body, 1);
    auto* fields = new PlcAddressFields(endpoint_.addresses, endpoint_.poll_interval_ms, &draft_, &resource_,
        &dialog, std::get<core::DeviceResource>(resource_.location).adapter.text());
    fields->hide();
    auto* table = fields->table_;
    int row = selected_;
    if (add) {
        auto id = core::IdFactory::generate<core::PlcAddressId>();
        if (const auto* reason = std::get_if<core::Diagnostic>(&id)) {
            communication_notice(this, dialog.windowTitle(), QString::fromStdString(reason->message));
            return {};
        }
        row = table->rowCount();
        const int point = first_->value() + std::max(0, grid_->currentRow() - 1) * 10 + std::max(0, grid_->currentColumn() - 1);
        fields->append({std::get<core::PlcAddressId>(id), tr("地址项 %1").arg(row + 1).toStdString(),
            PlcFunction::ReadHolding, static_cast<std::uint16_t>(std::min(point, 65535))});
    }
    if (row >= 0) {
        table->setCurrentCell(row, 0);
        table->scrollToItem(table->item(row, 0), QAbstractItemView::PositionAtCenter);
    }
    std::function<void()> apply;
    if (!remove && !clear) {
        auto* form = address_body(body);
        apply = fields->address_form(form, row, true);
        if (const auto uses = fields->references_.find(fields->ids_.at(row)); uses != fields->references_.end()) {
            auto* refs = new QLabel(uses->second.join(tr("、")));
            refs->setTextFormat(Qt::PlainText);
            refs->setWordWrap(true);
            form->addRow(tr("引用位置"), refs);
        }
    }
    auto* error = new QLabel;
    error->setObjectName("plcAddressError");
    error->setStyleSheet("color:#b63c1e;");
    error->setWordWrap(true);
    error->setTextFormat(Qt::PlainText);
    error->hide();
    body->addWidget(error);
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    auto* ok = buttons->button(QDialogButtonBox::Ok);
    ok->setText(clear ? tr("清空") : remove ? tr("删除") : tr("确定"));
    buttons->button(QDialogButtonBox::Cancel)->setText(tr("取消"));
    add_communication_footer(*layout, buttons);
    if (clear || remove) {
        fields->setEnabled(false);
        const auto reason = fields->removal_block(clear ? -1 : row);
        if (!reason.isEmpty()) {
            error->setText(reason);
            error->show();
            ok->setEnabled(false);
        } else {
            auto* question = new QLabel(clear ? tr("清空该设备的全部地址？") :
                tr("删除地址 “%1”？").arg(table->item(row, 0)->text()));
            question->setTextFormat(Qt::PlainText);
            body->addWidget(question);
        }
    }
    std::optional<core::ResourceDefinition> result;
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    connect(buttons, &QDialogButtonBox::accepted, &dialog, [&] {
        if (!ok->isEnabled()) return;
        if (apply) apply();
        auto next = endpoint_;
        next.addresses = fields->values();
        if (clear && next.addresses) next.addresses->clear();
        if (remove && next.addresses) next.addresses->erase(next.addresses->begin() + row);
        next.poll_interval_ms = fields->poll_interval();
        const auto valid = [&](const auto& value) {
            if (const auto* failure = std::get_if<core::Diagnostic>(&value)) {
                error->setText(QString::fromStdString(failure->message));
                error->show();
                return false;
            }
            return true;
        };
        auto config = communication_config(next);
        if (!valid(config)) return;
        auto changed = resource_;
        std::get<core::DeviceResource>(changed.location).configuration = std::get<core::ConfigValue>(std::move(config));
        if (!valid(communication_endpoint(changed))) return;
        if (changed.location != resource_.location) result = std::move(changed);
        dialog.accept();
    });
    if (clear || remove) dialog.setFixedWidth(430);
    else dialog.resize(430, std::min(620, dialog.screen()->availableGeometry().height() - 50));
    dialog.exec();
    return result;
}
}
