#include <visionpro/core/communication_adapter.hpp>
#include "communication_automation_editor.hpp"
#include "global_trigger_editor.hpp"
#include "communication_field_editor.hpp"
#include "binary_editor.hpp"
#include "control_scene.hpp"
#include "run_controller.hpp"

#include <visionpro/core/id_factory.hpp>
#include <visionpro/core/text.hpp>
#include <visionpro/infrastructure/communication_event_validation.hpp>
#include <QCheckBox>
#include <QComboBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QSpinBox>
#include <QTableWidget>
#include <QVBoxLayout>
#include <algorithm>

namespace visionpro::ui {
namespace {
using namespace core;
using namespace workflow;
using namespace infrastructure;
QString txt(const std::string& s) { return QString::fromStdString(s); }
template<class Id> QString key(Id id) { return QString::fromStdString(id.to_string()); }

std::optional<CommunicationEventRule> edit_rule(QWidget* parent, const Solution& draft,
    const CommunicationEventRule* previous, std::optional<ResourceId> selected)
{
    QDialog dialog(parent);
    dialog.setWindowTitle(QObject::tr("配置接收事件"));
    dialog.setObjectName("communicationEventEditor");
    auto* form = new QFormLayout(&dialog);
    auto* name = new QLineEdit(previous ? txt(previous->name) : QObject::tr("接收事件"), &dialog);
    name->setObjectName("eventRuleName");
    form->addRow(QObject::tr("事件名称"), name);
    auto* enabled = new QCheckBox(QObject::tr("启动监听时使用此规则"), &dialog);
    enabled->setObjectName("eventRuleEnabled");
    enabled->setChecked(!previous || previous->enabled);
    form->addRow(enabled);
    auto* devices = new QComboBox(&dialog);
    devices->setObjectName("eventSourceDevice");
    std::vector<const ResourceDefinition*> sources;
    for (const auto& resource : draft.resources) {
        const auto* device = std::get_if<DeviceResource>(&resource.location);
        if (!device || !is_communication_adapter(device->adapter)) { continue; }
        if(device->adapter.text()=="visionpro.controller.simulated"){
            auto parsed=communication_endpoint(resource);
            auto* cfg=std::get_if<CommunicationEndpoint>(&parsed);
            if(cfg && !cfg->transport.controller.input_count)continue;
        }
        sources.push_back(&resource);
        devices->addItem(QObject::tr("%1 · %2").arg(txt(resource.name),QString::fromUtf8(device->adapter.text())), key(resource.id));
        devices->setItemData(devices->count()-1, key(resource.id), Qt::ToolTipRole);
    }
    if (previous || selected) {
        const auto index = devices->findData(key(previous ? previous->device : *selected));
        if (previous || index >= 0) { devices->setCurrentIndex(index); }
    }
    form->addRow(QObject::tr("事件来源设备"), devices);
    auto* reads = new QComboBox(&dialog);
    reads->setObjectName("eventPollAddress");
    form->addRow(QObject::tr("FC03 轮询地址"), reads);
    auto* exact = new QCheckBox(QObject::tr("仅在接收值完全相等时匹配"), &dialog);
    exact->setObjectName("eventExactMatch");
    form->addRow(exact);
    auto* packet = new QPlainTextEdit(&dialog);
    packet->setObjectName("eventMatchBytes");
    packet->setMaximumHeight(54);
    packet->setPlaceholderText(QObject::tr("十六进制，例如 41 00 FF。留空表示匹配零字节正文。"));
    form->addRow(QObject::tr("匹配整帧正文"), packet);
    auto* expected = new QSpinBox(&dialog);
    expected->setObjectName("eventMatchRegister");
    expected->setRange(0,65535);
    form->addRow(QObject::tr("匹配寄存器值"), expected);
    auto* mode=new QComboBox(&dialog);
    mode->addItems({QObject::tr("接收事件"),QObject::tr("上传字符串完全匹配"),QObject::tr("上传字符串包含"),QObject::tr("上传即触发")});
    auto* trigger_text=new QLineEdit(&dialog);
    form->addRow(QObject::tr("匹配来源"),mode);
    form->addRow(QObject::tr("触发字符"),trigger_text);
    if(previous) if(auto* t=std::get_if<TcpFrameEvent>(&previous->source);t && t->uploaded){
        mode->setCurrentIndex(1+int(*t->uploaded));
        if(t->equals) trigger_text->setText(QString::fromUtf8(reinterpret_cast<const char*>(t->equals->data()),t->equals->size()));
        exact->setChecked(false);
    }
    auto* split = new QCheckBox(QObject::tr("按分隔符解析 UTF-8 正文"),&dialog);
    split->setObjectName("eventUseTextFields");
    form->addRow(split);
    auto* configure = new QPushButton(QObject::tr("配置字段、离线预览和流程输入…"),&dialog);
    configure->setObjectName("editEventTextFields");
    form->addRow(configure);
    std::optional<EventFieldSetup> tcp_fields,plc_fields;
    std::vector<CommunicationEventTarget> flow_targets;
    if(previous)for(const auto& target:previous->targets)if(!target.node) flow_targets.push_back(target);
    if (previous) {
        if (const auto* tcp=std::get_if<TcpFrameEvent>(&previous->source); tcp && tcp->parser) {
            tcp_fields=EventFieldSetup{*tcp->parser,flow_targets};
            if (previous->reply) if(const auto* ack=std::get_if<TcpEventReply>(&*previous->reply)) tcp_fields->reply_pattern=ack->pattern;
            split->setChecked(true);
        }
        if (const auto* plc=std::get_if<PlcPollEvent>(&previous->source); plc && !plc->columns.empty()) {
            plc_fields=EventFieldSetup{DelimitedEventText{",",plc->columns,plc->options},flow_targets};
            split->setChecked(true);
        }
    }
    auto* flows = new QTableWidget(0,2,&dialog);
    flows->setObjectName("eventFlowTargets");
    flows->setHorizontalHeaderLabels({QObject::tr("匹配时运行的流程"), QObject::tr("接收值传给哪个公开输入")});
    flows->horizontalHeader()->setSectionResizeMode(QHeaderView::Stretch);
    flows->verticalHeader()->hide();
    flows->setMaximumHeight(155);
    std::vector<WorkflowId> flow_ids;
    const auto add_target = [&](WorkflowId id, QString title, const CommunicationEventTarget* saved) {
        const auto row = flows->rowCount();
        flow_ids.push_back(id);
        flows->insertRow(row);
        auto* check = new QCheckBox(title, flows);
        check->setToolTip(key(id));
        check->setChecked(saved != nullptr);
        flows->setCellWidget(row,0,check);
        auto* inputs = new QComboBox(flows);
        if (saved && saved->input) { inputs->addItem(QString{}, QString::fromUtf8(saved->input->text())); }
        inputs->setEnabled(check->isChecked());
        flows->setCellWidget(row,1,inputs);
        QObject::connect(check,&QCheckBox::toggled,inputs,&QComboBox::setEnabled);
    };
    for (const auto& flow : draft.workflows) {
        const auto* target = previous ? [&]() -> const CommunicationEventTarget* {
            const auto found = std::ranges::find(flow_targets, flow.id, &CommunicationEventTarget::workflow);
            return found == flow_targets.end() ? nullptr : &*found;
        }() : nullptr;
        add_target(flow.id, txt(flow.name), target);
    }
    if (previous) { for (const auto& target : flow_targets) {
        if (!find_workflow(draft,target.workflow)) { add_target(target.workflow,QObject::tr("流程已移除，请取消勾选"),&target); }
    } }
    form->addRow(flows);
    auto* reply = new QCheckBox(QObject::tr("匹配后向来源设备回复固定内容"), &dialog);
    reply->setObjectName("eventReplyEnabled");
    reply->setChecked(previous && previous->reply);
    form->addRow(reply);
    auto* outgoing = new QPlainTextEdit(&dialog);
    outgoing->setObjectName("eventReplyBytes");
    outgoing->setMaximumHeight(54);
    outgoing->setPlaceholderText(QObject::tr("原始十六进制字节，包含接收方需要的结束符或报文头。"));
    form->addRow(QObject::tr("TCP 回复"),outgoing);
    auto* writes = new QComboBox(&dialog);
    writes->setObjectName("eventReplyAddress");
    form->addRow(QObject::tr("PLC 回复地址"),writes);
    auto* value = new QSpinBox(&dialog);
    value->setObjectName("eventReplyValue");
    value->setRange(0,65535);
    form->addRow(QObject::tr("回复寄存器值"),value);
    auto* typed=new QLineEdit(&dialog);form->addRow(QObject::tr("地址类型对应的写入值"),typed);
    if (previous) {
        if (const auto* tcp = std::get_if<TcpFrameEvent>(&previous->source); tcp && tcp->equals) {
            exact->setChecked(true); packet->setPlainText(txt(encode_hex(*tcp->equals)));
        }
        if (const auto* plc = std::get_if<PlcPollEvent>(&previous->source); plc && plc->equals) {
            exact->setChecked(true); expected->setValue(*plc->equals);
        }
        if (previous->reply) {
            if (const auto* tcp = std::get_if<TcpEventReply>(&*previous->reply)) { outgoing->setPlainText(txt(encode_hex(tcp->bytes))); }
            if (const auto* plc = std::get_if<PlcEventReply>(&*previous->reply)) { value->setValue(plc->value);if(plc->typed_value)typed->setText(txt(*plc->typed_value)); }
        }
    }
    const auto tcp_selected = [&] {
        return devices->currentIndex() >= 0 && is_byte_communication_adapter(std::get<DeviceResource>(sources.at(devices->currentIndex())->location).adapter.text());
    };
    const auto visibility = [&] {
        const bool tcp = tcp_selected();
        split->setText(tcp ? QObject::tr("按分隔符解析 UTF-8 正文") : QObject::tr("按字节范围解析寄存器数据区"));
        form->setRowVisible(configure,split->isChecked());
        form->setRowVisible(flows,!split->isChecked());
        const bool dynamic=tcp && split->isChecked() && tcp_fields && tcp_fields->reply_pattern;
        reply->setVisible(!dynamic);
        form->setRowVisible(reads, !tcp);
        form->setRowVisible(mode,tcp);form->setRowVisible(trigger_text,tcp && mode->currentIndex()>0 && mode->currentIndex()<3);
        form->setRowVisible(exact,!tcp || !mode->currentIndex());
        form->setRowVisible(packet,tcp && !mode->currentIndex() && exact->isChecked());
        form->setRowVisible(expected,!tcp && exact->isChecked());
        form->setRowVisible(outgoing,tcp && reply->isChecked() && !dynamic);
        form->setRowVisible(writes,!tcp && reply->isChecked());
        form->setRowVisible(value,!tcp && reply->isChecked() && !writes->currentData(Qt::UserRole+1).toBool());
        form->setRowVisible(typed,!tcp && reply->isChecked() && writes->currentData(Qt::UserRole+1).toBool());
    };
    QObject::connect(writes,&QComboBox::currentIndexChanged,&dialog,visibility);
    QObject::connect(mode,&QComboBox::currentIndexChanged,&dialog,visibility);
    QObject::connect(configure,&QPushButton::clicked,&dialog,[&] {
        const bool tcp=tcp_selected();
        auto& settings=tcp ? tcp_fields : plc_fields;
        std::optional<TcpEventReply> fixed;
        if(tcp && reply->isChecked() && (!settings || !settings->reply_pattern)) {
            auto bytes=parse_hex_bytes(outgoing->toPlainText());
            if(auto* raw=std::get_if<std::vector<std::uint8_t>>(&bytes);raw && !raw->empty()) fixed=TcpEventReply{*raw};
        }
        if(auto edited=edit_event_fields(&dialog,draft,settings?&*settings:nullptr,!tcp,fixed?&*fixed:nullptr)) {
            const bool had_dynamic=settings && settings->reply_pattern;
            settings=std::move(*edited);
            if(tcp && (had_dynamic || settings->reply_pattern)) reply->setChecked(false);
            visibility();
        }
    });
    const auto select_device = [&] {
        reads->clear(); writes->clear();
        const bool tcp = tcp_selected();
        if (devices->currentIndex() >= 0 && !tcp) {
            const auto parsed = communication_endpoint(*sources.at(devices->currentIndex()));
            if (auto* endpoint = std::get_if<CommunicationEndpoint>(&parsed); endpoint && endpoint->addresses) {
                for (const auto& row : *endpoint->addresses) {
                    auto* list = row.function != PlcFunction::ReadHolding ? writes : (row.poll_interval_ms || row.follows) ? reads : nullptr;
                    if (list) { list->addItem(QObject::tr("%1 · 寄存器 %2").arg(txt(row.name)).arg(row.address), key(row.id)); list->setItemData(list->count()-1,row.function==PlcFunction::WriteMultiple || row.value_type!=PlcValueType::UInt16,Qt::UserRole+1); }
                }
            }
        }
        for (int i=0; i<flows->rowCount(); ++i) {
            auto* inputs = qobject_cast<QComboBox*>(flows->cellWidget(i,1));
            const auto old = inputs->currentData().toString();
            inputs->clear();
            inputs->addItem(QObject::tr("仅触发，不传入值"));
            if (const auto* flow = find_workflow(draft,flow_ids[i])) { for (const auto& input : flow->interface.inputs) {
                if (input.type == (tcp ? DataType::binary() : DataType::integer())) {
                    inputs->addItem(QObject::tr("%1 · %2").arg(txt(input.display_name),tcp ? "Binary" : "Int64"),QString::fromUtf8(input.id.text()));
                }
            } }
            if (!old.isEmpty()) {
                const auto n = inputs->findData(old);
                if (n < 0) { inputs->addItem(QObject::tr("原输入不可用 · %1").arg(old),old); }
                inputs->setCurrentIndex(n < 0 ? inputs->count()-1 : n);
            }
        }
        visibility();
    };
    QObject::connect(devices,&QComboBox::currentIndexChanged,&dialog,select_device);
    QObject::connect(reply,&QCheckBox::toggled,&dialog,visibility);
    QObject::connect(exact,&QCheckBox::toggled,&dialog,visibility);
    QObject::connect(split,&QCheckBox::toggled,&dialog,visibility);
    select_device();
    if (previous) {
        if (auto* plc = std::get_if<PlcPollEvent>(&previous->source)) { reads->setCurrentIndex(reads->findData(key(plc->address))); }
        if (previous->reply) { if (auto* plc = std::get_if<PlcEventReply>(&*previous->reply)) {
            writes->setCurrentIndex(writes->findData(key(plc->address)));
        } }
    }
    auto* error = new QLabel(&dialog);
    error->setObjectName("eventConfigurationError");
    error->setTextFormat(Qt::PlainText);
    error->setWordWrap(true);
    form->addRow(error);
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel,&dialog);
    form->addRow(buttons);
    std::optional<CommunicationEventRule> result;
    QObject::connect(buttons,&QDialogButtonBox::rejected,&dialog,&QDialog::reject);
    QObject::connect(buttons,&QDialogButtonBox::accepted,&dialog,[&] {
        const auto id = previous ? Result<CommunicationEventId>{previous->id} : IdFactory::generate<CommunicationEventId>();
        if (auto* issue = std::get_if<Diagnostic>(&id)) { error->setText(txt(issue->message)); return; }
        if (devices->currentIndex() < 0) { error->setText(QObject::tr("请先添加并选择可接收数据的通信设备。")); return; }
        const auto& device = *sources.at(devices->currentIndex());
        CommunicationEventRule rule{std::get<CommunicationEventId>(id), name->text().trimmed().toStdString(), enabled->isChecked(),device.id,TcpFrameEvent{}};
        if(previous) {rule.switch_solution=previous->switch_solution;rule.all_workflows=previous->all_workflows;}
        if (tcp_selected()) {
            if(mode->currentIndex()) {
                auto& src=std::get<TcpFrameEvent>(rule.source);
                src.uploaded=static_cast<TcpFrameEvent::StringMatch>(mode->currentIndex()-1);
                if(*src.uploaded!=TcpFrameEvent::StringMatch::Any) {
                    const auto chars=trigger_text->text().toUtf8();src.equals=std::vector<std::uint8_t>(chars.begin(),chars.end());
                }
            } else if (exact->isChecked()) {
                auto bytes = parse_hex_bytes(packet->toPlainText());
                if (auto* issue = std::get_if<Diagnostic>(&bytes)) { error->setText(txt(issue->message)); return; }
                rule.source = TcpFrameEvent{std::get<std::vector<std::uint8_t>>(std::move(bytes))};
            }
            if (split->isChecked()) {
                if (!tcp_fields) {error->setText(QObject::tr("请先配置正文字段和流程输入。"));return;}
                std::get<TcpFrameEvent>(rule.source).parser=tcp_fields->parser;
                rule.targets=tcp_fields->targets;
                if(tcp_fields->reply_pattern) rule.reply=TcpEventReply{{},tcp_fields->reply_pattern};
            }
            if (reply->isChecked() && !rule.reply) {
                auto bytes = parse_hex_bytes(outgoing->toPlainText());
                if (auto* issue = std::get_if<Diagnostic>(&bytes)) { error->setText(txt(issue->message)); return; }
                rule.reply = TcpEventReply{std::get<std::vector<std::uint8_t>>(std::move(bytes))};
            }
        } else {
            auto address = IdFactory::parse<PlcAddressId>(reads->currentData().toString().toStdString());
            if (!std::holds_alternative<PlcAddressId>(address)) { error->setText(QObject::tr("请在设备地址表启用一个 FC03 轮询项，再选择该项。")); return; }
            rule.source = PlcPollEvent{std::get<PlcAddressId>(address),exact->isChecked() ? std::optional<std::uint16_t>(expected->value()) : std::nullopt};
            if (split->isChecked()) {
                if(!plc_fields){error->setText(QObject::tr("请先配置寄存器数据区字段。"));return;}
                std::get<PlcPollEvent>(rule.source).columns=plc_fields->parser.columns;
                std::get<PlcPollEvent>(rule.source).options=plc_fields->parser.options;
                rule.targets=plc_fields->targets;
            }
            if (reply->isChecked()) {
                address = IdFactory::parse<PlcAddressId>(writes->currentData().toString().toStdString());
                if (!std::holds_alternative<PlcAddressId>(address)) { error->setText(QObject::tr("需要此设备的可写地址作为回复目标。")); return; }
                rule.reply = PlcEventReply{std::get<PlcAddressId>(address),static_cast<std::uint16_t>(value->value()),writes->currentData(Qt::UserRole+1).toBool()?std::optional{typed->text().toStdString()}:std::nullopt};
            }
        }
        for (int i=0;!split->isChecked() && i<flows->rowCount();++i) {
            if (!qobject_cast<QCheckBox*>(flows->cellWidget(i,0))->isChecked()) { continue; }
            auto input = qobject_cast<QComboBox*>(flows->cellWidget(i,1))->currentData().toString();
            CommunicationEventTarget target{flow_ids[i],{}};
            if (!input.isEmpty()) {
                const auto* flow = find_workflow(draft,target.workflow);
                if (!flow) { error->setText(QObject::tr("请取消已移除的流程。")); return; }
                auto found = std::ranges::find_if(flow->interface.inputs,[&](const auto& in) { return QString::fromUtf8(in.id.text()) == input; });
                if (found == flow->interface.inputs.end()) { error->setText(QObject::tr("请选择当前流程可用的公开输入。")); return; }
                target.input = found->id;
            }
            rule.targets.push_back(target);
        }
        if(previous) {
            auto edited=std::move(rule.targets);
            rule.targets.clear();
            for(const auto& old:previous->targets) {
                if(old.node) {rule.targets.push_back(old);continue;}
                auto it=std::ranges::find(edited,old.workflow,&CommunicationEventTarget::workflow);
                if(it!=edited.end()) {rule.targets.push_back(*it);edited.erase(it);}
            }
            rule.targets.insert(rule.targets.end(),edited.begin(),edited.end());
        }
        if (const auto checked = validate_communication_event(draft,rule); auto* issue = std::get_if<Diagnostic>(&checked)) {
            error->setText(txt(issue->message)); return;
        }
        result = std::move(rule);
        dialog.accept();
    });
    dialog.resize(630,dialog.sizeHint().height());
    dialog.exec();
    return result;
}
}

void edit_communication_events(QWidget* parent, ControlGraphModel& model, ControlScene& scene,
    RunController& controller, bool editable, std::optional<core::ResourceId> selected_device, std::function<void()> start)
{
    QDialog dialog(parent);
    dialog.setWindowTitle(QObject::tr("通信管理 · 接收事件"));
    dialog.setObjectName("communicationEventsDialog");
    auto* layout = new QVBoxLayout(&dialog);
    auto* explanation = new QLabel(QObject::tr("事件匹配完整 TCP 正文或一个 FC03 地址的轮询更新。匹配后可运行流程、向来源设备回复，或同时执行两项。"), &dialog);
    explanation->setWordWrap(true);
    layout->addWidget(explanation);
    auto* table = new QTableWidget(0,5,&dialog);
    table->setObjectName("communicationEventList");
    table->setHorizontalHeaderLabels({QObject::tr("事件"),QObject::tr("启用"),QObject::tr("来源与匹配"),QObject::tr("触发流程"),QObject::tr("接收后回复")});
    table->horizontalHeader()->setSectionResizeMode(QHeaderView::ResizeToContents);
    table->horizontalHeader()->setStretchLastSection(true);
    table->verticalHeader()->hide();
    table->setSelectionBehavior(QAbstractItemView::SelectRows);
    table->setSelectionMode(QAbstractItemView::SingleSelection);
    table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    layout->addWidget(table,1);
    auto* edits = new QHBoxLayout;
    auto* add = new QPushButton(QObject::tr("添加事件…"),&dialog);
    auto* edit = new QPushButton(QObject::tr("编辑…"),&dialog);
    auto* remove = new QPushButton(QObject::tr("移除"),&dialog);
    add->setObjectName("addCommunicationEvent");
    edit->setObjectName("editCommunicationEvent");
    remove->setObjectName("removeCommunicationEvent");
    for (auto* button : {add,edit,remove}) { edits->addWidget(button); }
    auto* triggers = new QPushButton(QObject::tr("全局触发配置…"), &dialog);
    edits->addWidget(triggers);
    edits->addStretch();
    layout->addLayout(edits);
    auto* status = new QLabel(&dialog);
    status->setObjectName("communicationEventStatus");
    status->setTextFormat(Qt::PlainText);
    status->setWordWrap(true);
    layout->addWidget(status);
    auto* observation=new QPlainTextEdit(&dialog);
    observation->setReadOnly(true);
    observation->setMaximumHeight(140);
    layout->addWidget(observation);
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Close,&dialog);
    auto* clear=buttons->addButton(QObject::tr("清除所选事件的显示"),QDialogButtonBox::ActionRole);
    auto* arm = buttons->addButton(QObject::tr("启动监听"),QDialogButtonBox::ActionRole);
    auto* stop = buttons->addButton(QObject::tr("停止监听"),QDialogButtonBox::ActionRole);
    arm->setObjectName("startCommunicationEvents");
    stop->setObjectName("stopCommunicationEvents");
    layout->addWidget(buttons);
    std::vector<CommunicationEventId> ids;
    const auto display=[&] {
        const int row=table->currentRow();
        QString details;
        if(row>=0 && std::size_t(row)<ids.size()) {
            const auto& rules=model.draft().communication_events;
            const auto it=std::ranges::find(rules,ids[row],&CommunicationEventRule::id);
            if(it!=rules.end()) details=controller.communication_observation(*it);
        }
        if(details!=observation->toPlainText()) observation->setPlainText(details);
    };
    QTimer refresh_display(&dialog);
    QObject::connect(&refresh_display,&QTimer::timeout,&dialog,display);
    refresh_display.start(250);
    QObject::connect(clear,&QPushButton::clicked,&dialog,[&]{
        const auto row=table->currentRow();
        if(row>=0 && std::size_t(row)<ids.size()) controller.clear_communication_observation(ids[row]);
        display();
    });
    const auto update = [&] {
        display();
        const bool running = controller.communication_events_running();
        const bool checked = std::ranges::any_of(model.draft().communication_events, &CommunicationEventRule::enabled);
        arm->setEnabled(editable && checked && controller.can_start_communication_events());
        stop->setEnabled(running);
        add->setEnabled(editable);
        edit->setEnabled(editable && table->currentRow() >= 0);
        remove->setEnabled(edit->isEnabled());
        status->setText(controller.communication_event_status() + (running ?
            QObject::tr("　草稿修改在下次启动监听时生效。") : QObject::tr("　启动后使用已启用的规则。查看或编辑不会收发。")));
    };
    const auto rebuild = [&](std::optional<CommunicationEventId> selected) {
        table->setRowCount(0);
        ids.clear();
        const auto& draft = model.draft();
        for (const auto& rule : draft.communication_events) {
            if (const auto* source = std::get_if<TcpFrameEvent>(&rule.source); source && source->uploaded) { continue; }
            const int n = table->rowCount();
            ids.push_back(rule.id);
            const auto device = std::ranges::find(draft.resources,rule.device,&ResourceDefinition::id);
            const auto title = device == draft.resources.end() ? QObject::tr("设备已移除") : txt(device->name);
            auto address_name = [&](PlcAddressId id) {
                if (device != draft.resources.end()) {
                    const auto parsed = communication_endpoint(*device);
                    if (const auto* endpoint = std::get_if<CommunicationEndpoint>(&parsed); endpoint && endpoint->addresses) {
                        const auto it = std::ranges::find(*endpoint->addresses,id,&PlcAddressItem::id);
                        if (it != endpoint->addresses->end()) { return txt(it->name); }
                    }
                }
                return QObject::tr("地址已移除");
            };
            QString source, ack = QObject::tr("无");
            if (const auto* tcp = std::get_if<TcpFrameEvent>(&rule.source)) {
                source = title + QStringLiteral(" · ") + (tcp->equals ? binary_summary(*tcp->equals) : QObject::tr("任意整帧"));
                if (tcp->parser) { source+=QObject::tr(" · UTF-8 分隔字段 %1 项").arg(tcp->parser->columns.size()); }
            } else {
                const auto& plc = std::get<PlcPollEvent>(rule.source);
                source = title + QStringLiteral(" / ") + address_name(plc.address) + QStringLiteral(" · ") +
                    (plc.equals ? QString::number(*plc.equals) : QObject::tr("任意值"));
            }
            if (rule.reply) {
                if (const auto* tcp = std::get_if<TcpEventReply>(&*rule.reply)) { ack = tcp->pattern ? QObject::tr("字段回复 · %1").arg(txt(*tcp->pattern)) : binary_summary(tcp->bytes); }
                else {
                    const auto& plc = std::get<PlcEventReply>(*rule.reply);
                    ack = QObject::tr("%1 写入 %2").arg(address_name(plc.address)).arg(plc.value);
                }
            }
            QStringList targets;
            for (const auto& target : rule.targets) {
                const auto* flow = find_workflow(draft,target.workflow);
                QStringList mappings;
                if (target.input) {mappings<<QString::fromUtf8(target.input->text());}
                const auto* tcp=std::get_if<TcpFrameEvent>(&rule.source);
                const auto* plc=std::get_if<PlcPollEvent>(&rule.source);
                const auto* fields=tcp && tcp->parser ? &tcp->parser->columns : plc ? &plc->columns : nullptr;
                if (fields) {for(const auto& m:target.fields) {
                    auto c=std::ranges::find(*fields,m.field,&EventColumn::id);
                    mappings<<(c!=fields->end()?txt(c->name):QObject::tr("字段已移除"))+" → "+QString::fromUtf8(m.input.text());
                }}
                targets << (flow ? txt(flow->name) : QObject::tr("流程已移除")) +
                    (mappings.empty()?QString{}:QStringLiteral(" / ")+mappings.join(QStringLiteral("，")));
            }
            const QStringList columns{txt(rule.name),rule.enabled ? QObject::tr("是") : QObject::tr("否"),source,
                targets.empty() && !rule.reply && !rule.all_workflows && !rule.switch_solution ? QObject::tr("仅观察") : targets.join(QStringLiteral("、")),ack};
            table->insertRow(n);
            for (int c=0; c<columns.size(); ++c) {
                auto* item = new QTableWidgetItem(columns[c]); item->setToolTip(c ? columns[c] : key(rule.id)); table->setItem(n,c,item);
            }
            if (selected == rule.id) { table->setCurrentCell(n,0); }
        }
        update();
    };
    const auto change = [&](bool creating) {
        const auto old_draft = model.draft(); // A nested dialog owns a stable view of definitions.
        const auto n = table->currentRow();
        if (!creating && (n < 0 || static_cast<std::size_t>(n) >= ids.size())) { return; }
        auto it = creating ? old_draft.communication_events.end() :
            std::ranges::find(old_draft.communication_events,ids[n],&CommunicationEventRule::id);
        if (!creating && it == old_draft.communication_events.end()) { return; }
        auto rule = edit_rule(&dialog, old_draft, creating ? nullptr : &*it,selected_device);
        if (!rule) { return; }
        if (scene.edit_draft(QObject::tr("编辑接收事件"),[&](Solution& current) -> Result<std::monostate> {
            auto found = std::ranges::find(current.communication_events,rule->id,&CommunicationEventRule::id);
            if (!creating && (found == current.communication_events.end() || *found != *it)) {
                return Diagnostic{ErrorCode::InvalidResource,Severity::Error,{},"该规则已变化，请重新编辑。"};
            }
            if (auto checked = validate_communication_event(current,*rule); std::holds_alternative<Diagnostic>(checked)) { return checked; }
            if (creating) { current.communication_events.push_back(*rule); } else { *found = *rule; }
            return std::monostate{};
        })) { rebuild(rule->id); }
    };
    QObject::connect(add,&QPushButton::clicked,&dialog,[&] { change(true); });
    QObject::connect(triggers,&QPushButton::clicked,&dialog,[&] {
        const auto row = table->currentRow();
        const std::optional<CommunicationEventId> selected = row < 0 ? std::nullopt : std::optional{ids[row]};
        edit_global_triggers(&dialog, model, scene, controller, editable, selected);
        rebuild(selected);
    });
    QObject::connect(edit,&QPushButton::clicked,&dialog,[&] { change(false); });
    QObject::connect(remove,&QPushButton::clicked,&dialog,[&] {
        const auto n = table->currentRow();
        if (n < 0 || static_cast<std::size_t>(n) >= ids.size()) { return; }
        const auto id = ids[n];
        if (scene.edit_draft(QObject::tr("移除接收事件"),[&](Solution& current) -> Result<std::monostate> {
            std::erase_if(current.communication_events,[&](const auto& r) { return r.id == id; });
            return std::monostate{};
        })) { rebuild({}); }
    });
    QObject::connect(table,&QTableWidget::currentCellChanged,&dialog,update);
    QObject::connect(arm,&QPushButton::clicked,&dialog,[&] { start(); update(); });
    QObject::connect(stop,&QPushButton::clicked,&controller,&RunController::stop_communication_events);
    QObject::connect(&controller,&RunController::changed,&dialog,update);
    QObject::connect(buttons,&QDialogButtonBox::rejected,&dialog,&QDialog::close);
    rebuild({});
    dialog.resize(800,430);
    dialog.exec();
}
} // namespace visionpro::ui
