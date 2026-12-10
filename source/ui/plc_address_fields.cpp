#include "plc_address_fields.hpp"
#include <visionpro/core/id_factory.hpp>
#include <visionpro/infrastructure/plc_address.hpp>
#include <QCheckBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QLineEdit>
#include <QMessageBox>
#include <QShortcut>
#include <QComboBox>
#include <QHeaderView>
#include <QLabel>
#include <QPushButton>
#include <QSpinBox>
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
        dialog.setWindowTitle(tr("PLC 地址空间"));
        auto* layout=new QVBoxLayout(&dialog);
        layout->addWidget(table_);
        dialog.showMaximized();
        dialog.exec();
        static_cast<QVBoxLayout*>(this->layout())->insertWidget(2,table_);
        table_->show();
    });
    auto* clear=new QPushButton(tr("清空地址定义…"),this);
    actions->addWidget(clear);
    connect(clear,&QPushButton::clicked,this,[this]{
        QStringList used;
        for(auto& [id,names]:references_) used.append(names);
        if(!used.empty()){QMessageBox::information(this,tr("地址仍有引用"),used.join("\n"));return;}
        if(!table_->rowCount() || QMessageBox::question(this,tr("清空地址定义"),tr("从本次编辑中移除全部地址？"))!=QMessageBox::Yes)return;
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
        if (row < 0 || references_.contains(ids_.at(row))) { return; }
        for(const auto& other:options_) if(other.follows==ids_.at(row)){
            QMessageBox::information(this,tr("地址被关联"),tr("请先改绑跟随此项的地址。"));return;
        }
        table_->clearSelection();
        table_->setCurrentCell(-1,-1);
        ids_.erase(ids_.begin()+row);
        options_.erase(options_.begin()+row);
        table_->removeRow(row);
        update_poll_interval();
    });
    if (addresses) { for (const auto& item : *addresses) { append(item); } }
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
void PlcAddressFields::edit_options(int row)
{
    if(row<0 || row>=table_->rowCount())return;
    auto& a=options_[row];
    QDialog dialog(this);
    dialog.setWindowTitle(tr("地址选项 · %1").arg(table_->item(row,0)->text()));
    auto* form=new QFormLayout(&dialog);
    auto* station=new QSpinBox;station->setRange(-1,255);station->setSpecialValueText(tr("使用设备站号"));station->setValue(a.unit?int(*a.unit):-1);
    form->addRow(tr("站号"),station);
    auto* type=new QComboBox;type->addItems({"UInt16","Int16","UInt32","Int32","Float32","String"});type->setCurrentIndex(int(a.value_type));form->addRow(tr("数据类型"),type);
    auto* order=new QComboBox;order->addItems({"ABCD","BADC","CDAB","DCBA"});order->setCurrentIndex(int(a.order));form->addRow(tr("数值字序"),order);
    const bool logix=adapter_=="visionpro.logix.cip.tcp";
    form->setRowVisible(station,!logix && !adapter_.starts_with("visionpro.melsec.3e."));
    auto* area=new QComboBox;area->setEditable(logix);
    if(logix)area->addItem(QString::fromStdString(a.area));
    else if(adapter_.starts_with("visionpro.melsec.3") || adapter_.starts_with("visionpro.melsec.4"))area->addItems({"D","M"});
    else if(adapter_.starts_with("visionpro.omron.fins."))area->addItems({"DM","WR"});
    else if(adapter_.starts_with("visionpro.omron."))area->addItem("DM");
    else if(adapter_.starts_with("visionpro.panasonic."))area->addItem("DT");
    else area->addItem("D");
    if(!a.area.empty())area->setCurrentText(QString::fromStdString(a.area));
    form->addRow(logix?tr("控制器原子标签名"):tr("存储区"),area);
    form->setRowVisible(area,!adapter_.starts_with("visionpro.modbus."));
    auto* serial=new QComboBox;serial->addItems({"RTU","ASCII"});serial->setCurrentIndex(int(a.serial_mode));form->addRow(tr("Modbus 串口编码"),serial);
    form->setRowVisible(serial,adapter_=="visionpro.modbus.serial");
    auto flag=[&](QString title,bool checked){auto* box=new QCheckBox(std::move(title));box->setChecked(checked);form->addRow(box);return box;};
    auto* encoding=new QComboBox;encoding->addItems({"UTF-8","ASCII"});encoding->setCurrentIndex(int(a.encoding));form->addRow(tr("字符串编码"),encoding);
    auto* nul=flag(tr("字符串末尾加 NUL"),a.string_nul);
    const bool read=qobject_cast<QComboBox*>(table_->cellWidget(row,1))->currentData().toInt()==int(PlcFunction::ReadHolding);
    auto* swap=flag(tr("发送字符串时交换相邻字节"),a.order==PlcByteOrder::BADC || a.order==PlcByteOrder::DCBA);
    const auto update_text=[&]{const bool text=type->currentIndex()==int(PlcValueType::String);
        form->setRowVisible(encoding,text);form->setRowVisible(nul,text);form->setRowVisible(order,!text);form->setRowVisible(swap,text&&!read);};
    update_text();connect(type,&QComboBox::currentIndexChanged,&dialog,update_text);
    auto* upload=flag(tr("数据上传"),a.upload);
    auto* automatic=flag(tr("与相邻的轮询项自动合读"),a.auto_group);
    form->setRowVisible(upload,read);form->setRowVisible(automatic,read);
    auto* parent=new QComboBox;parent->addItem(tr("无"),-1);
    for(int i=0;i<table_->rowCount();++i) if(i!=row && qobject_cast<QCheckBox*>(table_->cellWidget(i,5))->isChecked()){
        parent->addItem(table_->item(i,0)->text(),i);
        if(a.follows==ids_[i])parent->setCurrentIndex(parent->count()-1);
    }
    form->addRow(tr("跟随地址读取"),parent);form->setRowVisible(parent,read);
    auto* buttons=new QDialogButtonBox(QDialogButtonBox::Ok|QDialogButtonBox::Cancel);
    form->addRow(buttons);connect(buttons,&QDialogButtonBox::accepted,&dialog,&QDialog::accept);connect(buttons,&QDialogButtonBox::rejected,&dialog,&QDialog::reject);
    if(dialog.exec()!=QDialog::Accepted)return;
    a.unit=station->value()<0?std::nullopt:std::optional{static_cast<std::uint8_t>(station->value())};
    a.value_type=static_cast<PlcValueType>(type->currentIndex());a.order=static_cast<PlcByteOrder>(order->currentIndex());
    if(a.value_type==PlcValueType::String && !read) a.order=swap->isChecked()?PlcByteOrder::BADC:PlcByteOrder::ABCD;
    a.serial_mode=static_cast<PlcSerialMode>(serial->currentIndex());a.area=adapter_.starts_with("visionpro.modbus.")?"":area->currentText().trimmed().toStdString();
    a.encoding=static_cast<PlcTextEncoding>(encoding->currentIndex());a.string_nul=nul->isChecked();a.upload=read&&upload->isChecked();a.auto_group=read&&automatic->isChecked();
    int index=parent->currentData().toInt();a.follows=!read||index<0?std::nullopt:std::optional{ids_[index]};
    auto* poll=qobject_cast<QCheckBox*>(table_->cellWidget(row,5));
    if(a.follows){poll->setChecked(false);a.auto_group=false;}else if(a.auto_group)poll->setChecked(true);
    qobject_cast<QCheckBox*>(table_->cellWidget(row,6))->setEnabled(poll->isChecked()||a.follows.has_value());
    if(a.value_type==PlcValueType::UInt32||a.value_type==PlcValueType::Int32||a.value_type==PlcValueType::Float32){
        auto* count=qobject_cast<QSpinBox*>(table_->cellWidget(row,7));
        if(count->isEnabled() && count->value()==1) count->setValue(2);
    }
    show_options(row);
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

QComboBox* plc_address_selector(QWidget* parent, const core::ResourceDefinition* device, PlcFunction function,
    std::optional<core::PlcAddressId> selected, std::function<void(std::optional<core::PlcAddressId>)> change)
{
    auto* box = new QComboBox(parent);
    box->setObjectName("plcAddressItem");
    std::vector<std::optional<core::PlcAddressId>> keys;
    if (!selected) {
        box->addItem(QObject::tr("请选择方案地址项"));
        keys.push_back(std::nullopt);
    }
    if (device) {
        auto parsed = communication_endpoint(*device);
        const auto* e = std::get_if<CommunicationEndpoint>(&parsed);
        if (e && e->addresses) { for (const auto& item : *e->addresses) {
            if (item.function != function || item.quantity != 1 || (item.value_type!=PlcValueType::UInt16 &&
                !(function==PlcFunction::ReadHolding && item.value_type==PlcValueType::Int16))) { continue; }
            keys.push_back(item.id);
            box->addItem(QObject::tr("%1 · 寄存器 %2").arg(QString::fromStdString(item.name)).arg(item.address));
        } }
    }
    auto where = std::ranges::find(keys, selected);
    if (where != keys.end()) { box->setCurrentIndex(static_cast<int>(where-keys.begin())); }
    else {
        keys.push_back(selected);
        box->addItem(QObject::tr("引用的地址项不可用 · %1").arg(QString::fromStdString(selected->to_string())));
        box->setCurrentIndex(box->count()-1);
    }
    QObject::connect(box, &QComboBox::currentIndexChanged, box, [keys=std::move(keys), change=std::move(change)](int i) {
        if (i >= 0) { change(keys.at(i)); }
    });
    return box;
}
}
