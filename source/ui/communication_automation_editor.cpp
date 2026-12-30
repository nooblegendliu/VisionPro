#include <visionpro/core/communication_adapter.hpp>
#include "communication_automation_editor.hpp"
#include "communication_workspace.hpp"
#include "prototype_icons.hpp"
#include "global_trigger_editor.hpp"
#include "communication_field_editor.hpp"
#include "binary_editor.hpp"
#include "control_scene.hpp"
#include "run_controller.hpp"

#include <visionpro/core/id_factory.hpp>
#include <visionpro/core/schema_id_factory.hpp>
#include <visionpro/core/send_pattern.hpp>
#include <visionpro/core/text.hpp>
#include <visionpro/infrastructure/communication_event_validation.hpp>
#include <QAction>
#include <QCheckBox>
#include <QComboBox>
#include <QDateTime>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QFrame>
#include <QGridLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QPlainTextEdit>
#include <QPointer>
#include <QPushButton>
#include <QScopedValueRollback>
#include <QScreen>
#include <QScrollArea>
#include <QScrollBar>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QTabBar>
#include <QTableWidget>
#include <QTimer>
#include <QUuid>
#include <QVBoxLayout>
#include <algorithm>
#include <cmath>
#include <map>

namespace visionpro::ui {
namespace {
using namespace core;
using namespace workflow;
using namespace infrastructure;
QString txt(const std::string& s) { return QString::fromStdString(s); }
template<class Id> QString key(Id id) { return QString::fromStdString(id.to_string()); }

bool can_receive(const ResourceDefinition& resource)
{
    const auto* device = std::get_if<DeviceResource>(&resource.location);
    if (!device || !is_communication_adapter(device->adapter)) return false;
    if (device->adapter.text() != "visionpro.controller.simulated") return true;
    const auto parsed = communication_endpoint(resource);
    const auto* endpoint = std::get_if<CommunicationEndpoint>(&parsed);
    return endpoint && endpoint->transport.controller.input_count;
}

std::optional<CommunicationEventRule> edit_rule(QWidget* parent, const Solution& draft,
    const CommunicationEventRule* previous, std::optional<ResourceId> selected)
{
    QDialog dialog(parent);
    dialog.setObjectName("communicationEventEditor");
    auto* shell = new QVBoxLayout(&dialog);
    shell->setContentsMargins(0, 0, 0, 0);
    shell->setSpacing(0);
    add_communication_title(dialog, *shell, QObject::tr("配置接收事件"));
    auto* scroll = new QScrollArea;
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setWidgetResizable(true);
    auto* body = new QWidget;
    auto* form = new QFormLayout(body);
    form->setContentsMargins(16, 10, 16, 12);
    form->setHorizontalSpacing(16);
    form->setVerticalSpacing(7);
    form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
    form->addRow(event_ui::section(QObject::tr("绑定设备")));
    scroll->setWidget(body);
    scroll->viewport()->setAutoFillBackground(false);
    body->setAutoFillBackground(false);
    shell->addWidget(scroll, 1);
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
        if (!can_receive(resource)) continue;
        const auto& device = std::get<DeviceResource>(resource.location);
        sources.push_back(&resource);
        devices->addItem(QObject::tr("%1 · %2").arg(txt(resource.name),QString::fromUtf8(device.adapter.text())), key(resource.id));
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
    form->addRow(event_ui::section(QObject::tr("基本配置")));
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
    event_ui::format_table(flows);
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
    auto* reply_heading = event_ui::section(QObject::tr("回复配置"));
    form->addRow(reply_heading);
    auto* reply = new QCheckBox(QObject::tr("匹配后向来源设备回复固定内容"), &dialog);
    reply->setObjectName("eventReplyEnabled");
    reply->setChecked(previous && previous->reply);
    form->addRow(reply);
    auto* outgoing = new QPlainTextEdit(&dialog);
    outgoing->setObjectName("eventReplyBytes");
    outgoing->setMaximumHeight(54);
    outgoing->setPlaceholderText(QObject::tr("原始十六进制字节，包含接收方需要的结束符或报文头。"));
    form->addRow(QObject::tr("回复字节"),outgoing);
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
        split->setText(tcp ? QObject::tr("按文本或字节解析报文") : QObject::tr("按字节范围解析寄存器数据区"));
        form->setRowVisible(configure,split->isChecked());
        form->setRowVisible(flows,!split->isChecked());
        const bool dynamic=tcp && split->isChecked() && tcp_fields && tcp_fields->reply_pattern;
        form->setRowVisible(reply_heading, !dynamic);
        form->setRowVisible(reply, !dynamic);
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
    error->setContentsMargins(16, 0, 16, 0);
    error->setStyleSheet("color:#b63c1e;");
    shell->addWidget(error);
    auto* buttons = event_ui::editor_buttons(*shell);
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
    dialog.resize(QSize(650, body->sizeHint().height() + 110)
        .boundedTo(dialog.screen()->availableGeometry().size() - QSize(48, 80)));
    dialog.exec();
    return result;
}

} // namespace
namespace event_ui {

QString event_title(EventKind kind)
{
    switch (kind) {
    case EventKind::Parse: return QObject::tr("文本-协议解析");
    case EventKind::Compare: return QObject::tr("文本-协议比对");
    case EventKind::Byte: return QObject::tr("字节匹配-协议比对");
    case EventKind::Direct: return QObject::tr("文本-直接输出");
    case EventKind::Pack: return QObject::tr("文本-组装输出");
    }
    return {};
}

QLabel* heading(const QString& label)
{
    auto* title = new QLabel(label);
    title->setProperty("commHeading", true);
    title->setMinimumHeight(24);
    return title;
}

QWidget* section(const QString& title)
{
    auto* group = new QWidget;
    auto* line = new QHBoxLayout(group);
    line->setContentsMargins(0, 0, 0, 0);
    line->setSpacing(12);
    line->addWidget(heading(title));
    auto* rule = new QFrame;
    rule->setFixedHeight(1);
    rule->setStyleSheet("background:#dde0e4;");
    line->addWidget(rule, 1);
    return group;
}

void format_table(QTableWidget* table)
{
    table->horizontalHeader()->setSectionResizeMode(QHeaderView::Stretch);
    table->verticalHeader()->setDefaultSectionSize(34);
    table->setStyleSheet("QTableWidget { background:white; color:#282c32; border:1px solid #d4d8dd;"
                         "gridline-color:#d4d8dd; selection-background-color:#f8ebdc; selection-color:#282c32; }"
                         "QTableWidget QCheckBox { padding-left:6px; }");
}

QDialogButtonBox* editor_buttons(QVBoxLayout& layout, bool editable)
{
    auto* buttons = new QDialogButtonBox;
    if (editable) {
        buttons->addButton(QDialogButtonBox::Ok)->setText(QObject::tr("确定"));
        buttons->addButton(QDialogButtonBox::Cancel)->setText(QObject::tr("取消"));
    } else {
        buttons->addButton(QDialogButtonBox::Close)->setText(QObject::tr("关闭"));
    }
    add_communication_footer(layout, buttons);
    return buttons;
}

QLabel* table_heading(const QString& title, int width, bool centered)
{
    auto* label = new QLabel(title);
    label->setMinimumWidth(width);
    label->setMinimumHeight(20);
    label->setStyleSheet("color:#5b626a; font-size:12px; font-weight:400;");
    if (centered) label->setAlignment(Qt::AlignCenter);
    return label;
}

QPushButton* plus_button(const char* name, const QString& title, bool enabled)
{
    auto* add = new QPushButton;
    add->setIcon(prototype_icon("Plus", QColor("#626a73")));
    add->setIconSize({16, 16});
    add->setObjectName(name);
    add->setEnabled(enabled);
    add->setAccessibleName(title);
    add->setToolTip(title);
    add->setProperty("commAdd", true);
    add->setStyleSheet("QPushButton { min-height:16px; max-height:16px; min-width:16px; max-width:16px;"
                       "border:1px solid #a6abb1; border-radius:1px; padding:0; background:transparent; }"
                       "QPushButton:hover { background:#fff5e9; border-color:#e39850; }");
    add->setAutoDefault(false);
    return add;
}

std::optional<EventKind> choose_kind(QWidget* parent, Direction direction)
{
    const bool receive = direction == Direction::Receive;
    QDialog dialog(parent);
    dialog.setObjectName(receive ? "communicationEventEditor" : "sendEventEditor");
    auto* frame = new QVBoxLayout(&dialog);
    frame->setContentsMargins(0, 0, 0, 0);
    frame->setSpacing(0);
    add_communication_title(dialog, *frame, QObject::tr("事件配置"));
    auto* panel = new QVBoxLayout;
    frame->addLayout(panel);
    panel->setContentsMargins(14, 12, 14, 10);
    panel->setSpacing(12);
    const auto choice = [panel](const char* name, const QString& label) {
        auto* row = new QHBoxLayout;
        row->setContentsMargins(10, 0, 10, 0);
        row->setSpacing(32);
        auto* caption = new QLabel(label);
        row->addWidget(caption);
        auto* combo = new QComboBox;
        combo->setObjectName(name);
        combo->setAccessibleName(label);
        row->addWidget(combo, 1);
        panel->addLayout(row);
        return std::pair{combo, caption};
    };
    panel->addWidget(section(QObject::tr("处理方式")));
    auto* mode = choice(receive ? "eventProcessingMode" : "sendEventMode", QObject::tr("处理方式")).first;
    mode->addItem(QObject::tr("文本"));
    if (receive) mode->addItem(QObject::tr("字节匹配"));
    mode->addItem(QObject::tr("脚本"));
    auto* type_title = section(QObject::tr("处理类型"));
    panel->addWidget(type_title);
    const auto [kind, kind_label] = choice(receive ? "eventProcessingKind" : "sendEventKind", QObject::tr("事件类型"));
    panel->addStretch();
    panel->addWidget(section(QObject::tr("说明")));
    auto* hint = new QLabel;
    hint->setWordWrap(true);
    hint->setProperty("commMuted", true);
    hint->setMinimumHeight(40);
    hint->setContentsMargins(10, 0, 10, 0);
    panel->addWidget(hint);
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    buttons->button(QDialogButtonBox::Ok)->setText(QObject::tr("创建"));
    if (!receive) buttons->button(QDialogButtonBox::Ok)->setObjectName("createSendEvent");
    buttons->button(QDialogButtonBox::Cancel)->setText(QObject::tr("取消"));
    add_communication_footer(*frame, buttons);
    const auto describe = [=] {
        if (mode->currentIndex() == mode->count() - 1) hint->setText(QObject::tr("暂不支持 Python 通信脚本。"));
        else if (!receive) hint->setText(kind->currentIndex() == 0 ? QObject::tr("按输入参数顺序输出，使用分隔符连接。")
                                                                   : QObject::tr("订阅输入参数或填入自定义内容，按组装顺序输出。"));
        else if (mode->currentIndex() == 1) hint->setText(QObject::tr("指定字节位置、顺序与比较规则，组装输出。"));
        else if (kind->currentIndex() == 1) hint->setText(QObject::tr("比较接收字段，重组输出并可回复设备。"));
        else hint->setText(QObject::tr("按分隔符和输出列表依次拆分接收内容。"));
    };
    const auto update = [=] {
        const bool script = mode->currentIndex() == mode->count() - 1;
        type_title->setVisible(!script);
        kind_label->setVisible(!script);
        kind->setVisible(!script);
        if (receive) {
            kind->clear();
            if (!mode->currentIndex()) kind->addItem(QObject::tr("协议解析"), int(EventKind::Parse));
            kind->addItem(QObject::tr("协议比对"), int(mode->currentIndex() ? EventKind::Byte : EventKind::Compare));
        } else if (!kind->count()) {
            kind->addItem(QObject::tr("直接输出"), int(EventKind::Direct));
            kind->addItem(QObject::tr("组装输出"), int(EventKind::Pack));
        }
        buttons->button(QDialogButtonBox::Ok)->setEnabled(!script);
        describe();
    };
    QObject::connect(mode, &QComboBox::currentIndexChanged, &dialog, update);
    QObject::connect(kind, &QComboBox::currentIndexChanged, &dialog, describe);
    QObject::connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    update();
    dialog.resize(400, 368);
    if (dialog.exec() != QDialog::Accepted || mode->currentIndex() == mode->count() - 1) return {};
    return EventKind(kind->currentData().toInt());
}
} // namespace event_ui

namespace {
using namespace event_ui;

QCheckBox* toggle(const char* name, bool checked, const QString& label)
{
    auto* box = new QCheckBox;
    box->setObjectName(name);
    box->setAccessibleName(label);
    box->setProperty("commSwitch", true);
    box->setChecked(checked);
    return box;
}

QString show_separator(const std::string& value)
{
    return txt(value).replace('\r', "\\r").replace('\n', "\\n").replace('\t', "\\t");
}

std::string separator_value(QString value)
{
    return value.replace("\\r", "\r").replace("\\n", "\n").replace("\\t", "\t").toStdString();
}

QString value_text(const DataValue& v)
{
    if (const auto s = v.as_string()) return txt(*s);
    if (const auto n = v.as_int64()) return QString::number(*n);
    if (const auto n = v.as_float64()) return QString::number(*n, 'g', 17);
    if (const auto b = v.as_binary()) return txt(encode_hex(*b)).toUpper();
    return {};
}

const ResourceDefinition* resource(const Solution& draft, ResourceId id)
{
    const auto it = std::ranges::find(draft.resources, id, &ResourceDefinition::id);
    return it == draft.resources.end() ? nullptr : &*it;
}

std::vector<PlcAddressItem> plc_addresses(const ResourceDefinition& device, bool reads)
{
    std::vector<PlcAddressItem> addresses;
    const auto parsed = communication_endpoint(device);
    if (const auto* endpoint = std::get_if<CommunicationEndpoint>(&parsed); endpoint && endpoint->addresses) {
        for (const auto& row : *endpoint->addresses) {
            const bool input = row.function == PlcFunction::ReadHolding;
            if (reads == input && (!input || row.poll_interval_ms || row.follows)) addresses.push_back(row);
        }
    }
    return addresses;
}

EventKind event_kind(const CommunicationEventRule& rule)
{
    const auto* tcp = std::get_if<TcpFrameEvent>(&rule.source);
    if (!tcp || (tcp->parser && tcp->parser->options.format != EventInputFormat::Text)) return EventKind::Byte;
    if (!tcp->parser && txt(rule.name).startsWith(event_title(EventKind::Byte))) return EventKind::Byte;
    if (rule.reply || tcp->equals || txt(rule.name).startsWith(event_title(EventKind::Compare))
        || (tcp->parser && std::ranges::any_of(tcp->parser->columns, [](const auto& col) {
            return col.condition || col.comparison != EventComparison::Equal;
        }))) return EventKind::Compare;
    return EventKind::Parse;
}

QComboBox* type_combo(bool bytes, EventColumnType type)
{
    auto* combo = new QComboBox;
    combo->setObjectName("eventColumnType");
    combo->setAccessibleName(QObject::tr("数据类型"));
    combo->addItem("int", int(EventColumnType::Int64));
    combo->addItem("float", int(EventColumnType::Float64));
    combo->addItem("string", int(EventColumnType::Text));
    if (bytes) combo->addItem("byte", int(EventColumnType::Bytes));
    combo->setCurrentIndex(combo->findData(int(type)));
    return combo;
}

template<class Rows>
std::string next_name(const Rows& rows, const char* prefix)
{
    std::string name;
    int i = 0;
    do { name = prefix + std::to_string(++i); }
    while (std::ranges::any_of(rows, [&](const auto& row) { return row.name == name; }));
    return name;
}

struct Output {
    std::string name;
    EventColumnType type{EventColumnType::Text};
    std::optional<FieldId> source;
    std::string constant;
    int precision{2};
};

struct EventEditor {
    EventKind kind{EventKind::Parse};
    DelimitedEventText parser{",", {}};
    std::string join{","};
    std::vector<Output> outputs;
    bool assembled{};
    bool messages{};
    bool hex{};
    bool reply{};
    bool fixed{};
    std::optional<CommunicationEventRule> saved;

    // Changing trigger targets leaves the parser, subscriptions and the current tab intact.
    bool refresh_bindings(const CommunicationEventRule& rule)
    {
        if (!saved || saved->id != rule.id || saved->device != rule.device || saved->name != rule.name
            || saved->enabled != rule.enabled || saved->source != rule.source || saved->reply != rule.reply) return false;
        saved = rule;
        return true;
    }
};

// Navigation recreates the event page. Keep the inactive assembly preview in
// this window only, and invalidate it if its rule is replaced or deleted.
struct PendingEvents final : QObject {
    PendingEvents(QWidget* parent, ControlGraphModel& model) : QObject(parent)
    {
        connect(&model, &QtNodes::AbstractGraphModel::modelReset, this, [this, &model] {
            const auto& rules = model.draft().communication_events;
            std::erase_if(entries, [&](const auto& entry) {
                const auto rule = std::ranges::find(rules, entry.first, &CommunicationEventRule::id);
                return rule == rules.end() || entry.second.saved != *rule;
            });
            if (selected && !entries.contains(*selected)) selected.reset();
        });
    }

    std::map<CommunicationEventId, EventEditor> entries;
    std::optional<CommunicationEventId> selected;
};

QString escape_literal(const std::string& value)
{
    return txt(value).replace("\\", "\\\\").replace("{", "\\{").replace("}", "\\}")
        .replace('\r', "\\r").replace('\n', "\\n");
}

std::string compose_reply(const EventEditor& editor)
{
    QStringList words;
    for (const auto& item : editor.outputs) {
        if (!item.source) {
            words << escape_literal(item.constant);
            continue;
        }
        const auto type = item.type == EventColumnType::Int64 ? QStringLiteral("int")
            : item.type == EventColumnType::Float64 ? QStringLiteral("fixed%1").arg(item.precision)
            : item.type == EventColumnType::Bytes ? QStringLiteral("bytes") : QStringLiteral("text");
        words << QStringLiteral("{%1:%2}").arg(QString::fromUtf8(item.source->text()), type);
    }
    return words.join(escape_literal(editor.join)).toStdString();
}

// Project existing reply templates without guessing where literal text ends
// and a separator begins. An arbitrary format remains editable in the original dialog.
void read_reply(EventEditor& editor, const TcpEventReply& reply)
{
    editor.fixed = true;
    if (!reply.pattern) return;
    const auto parsed = parse_send_pattern(*reply.pattern, false);
    const auto* pattern = std::get_if<SendPattern>(&parsed);
    if (!pattern) return;
    std::vector<Output> outputs;
    std::optional<std::string> join;
    for (const auto& part : pattern->parts) {
        if (const auto* literal = std::get_if<std::string>(&part)) {
            if (outputs.empty() || (join && *join != *literal)) return;
            join = *literal;
            continue;
        }
        const auto& field = pattern->fields[std::get<std::size_t>(part)];
        const auto& cols = editor.parser.columns;
        const auto it = std::ranges::find_if(cols, [&](const auto& col) { return col.id.text() == field.id.text(); });
        if (it == cols.end()) return;
        outputs.push_back({next_name(outputs, "out"), it->type, it->id, {}, field.precision});
    }
    if (outputs.empty()) return;
    editor.join = join.value_or(outputs.size() == 1 ? editor.join : "");
    editor.outputs = std::move(outputs);
    editor.fixed = compose_reply(editor) != *reply.pattern;
    if (editor.fixed) editor.outputs.clear();
}

EventEditor project_event(const CommunicationEventRule& rule, EventKind kind)
{
    EventEditor view;
    view.kind = kind;
    view.saved = rule;
    if (kind == EventKind::Byte) {
        view.parser.options.format = EventInputFormat::Bytes;
        view.join = "#";
    }
    if (const auto* tcp = std::get_if<TcpFrameEvent>(&rule.source)) {
        if (tcp->parser) view.parser = *tcp->parser;
    } else {
        const auto& plc = std::get<PlcPollEvent>(rule.source);
        view.parser = {",", plc.columns, plc.options};
    }
    view.reply = rule.reply.has_value();
    if (rule.reply) {
        if (const auto* reply = std::get_if<TcpEventReply>(&*rule.reply)) read_reply(view, *reply);
        else view.fixed = true;
    }
    return view;
}

class EventsPage final : public QWidget {
public:
    EventsPage(QWidget* parent, ControlGraphModel& model, ControlScene& scene, RunController& controller,
        bool editable, std::optional<ResourceId> device, std::function<void()> start)
        : QWidget(parent), model_(model), scene_(scene), controller_(controller), editable_(editable), device_(device)
    {
        if (parent) {
            for (auto* child : parent->children()) {
                if (auto* state = dynamic_cast<PendingEvents*>(child)) { pending_ = state; break; }
            }
            if (!pending_) pending_ = new PendingEvents(parent, model);
            editors_.swap(pending_->entries);
        }
        setObjectName("communicationEventsPage");
        auto* layout = new QHBoxLayout(this);
        layout->setContentsMargins(0, 0, 0, 0);
        layout->setSpacing(0);
        auto* left = new QWidget;
        left->setObjectName("eventSidebar");
        left->setFixedWidth(200);
        layout->addWidget(left);
        auto* list = new QVBoxLayout(left);
        list->setContentsMargins(8, 10, 8, 10);
        list->setSpacing(6);
        auto* line = new QHBoxLayout;
        line->setContentsMargins(4, 0, 4, 0);
        line->addWidget(heading(tr("接收事件列表")));
        line->addStretch();
        add_ = plus_button("addCommunicationEvent", tr("添加接收事件"));
        line->addWidget(add_);
        list->addLayout(line);
        table_ = new QTableWidget(0, 1);
        table_->setObjectName("communicationEventList");
        table_->setAccessibleName(tr("接收事件列表"));
        table_->horizontalHeader()->setSectionResizeMode(QHeaderView::Stretch);
        table_->horizontalHeader()->hide();
        table_->verticalHeader()->setDefaultSectionSize(34);
        table_->verticalHeader()->hide();
        table_->setSelectionBehavior(QAbstractItemView::SelectRows);
        table_->setSelectionMode(QAbstractItemView::SingleSelection);
        table_->setEditTriggers(QAbstractItemView::NoEditTriggers);
        table_->setShowGrid(false);
        table_->setFrameShape(QFrame::NoFrame);
        table_->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        list->addWidget(table_, 1);
        auto* right = new QVBoxLayout;
        right->setSpacing(0);
        layout->addLayout(right, 1);
        tabs_ = new QTabBar;
        tabs_->setObjectName("eventConfigurationTabs");
        tabs_->setExpanding(false);
        tabs_->setDrawBase(false);
        tabs_->addTab(tr("输入配置"));
        tabs_->addTab(tr("组装配置"));
        right->addWidget(tabs_);
        scroll_ = new QScrollArea;
        scroll_->setObjectName("communicationEventDetails");
        scroll_->setFrameShape(QFrame::NoFrame);
        scroll_->viewport()->setAutoFillBackground(false);
        scroll_->setWidgetResizable(true);
        right->addWidget(scroll_, 1);
        error_ = new QLabel;
        error_->setObjectName("eventConfigurationError");
        error_->setTextFormat(Qt::PlainText);
        error_->setWordWrap(true);
        error_->setContentsMargins(12, 4, 12, 4);
        error_->hide();
        right->addWidget(error_);
        messages_ = new QWidget;
        auto* message_box = new QVBoxLayout(messages_);
        message_box->setContentsMargins(0, 0, 0, 0);
        message_box->setSpacing(4);
        observation_ = new QPlainTextEdit;
        observation_->setObjectName("communicationEventObservation");
        observation_->setAccessibleName(tr("接收事件消息"));
        observation_->setReadOnly(true);
        observation_->setTabChangesFocus(true);
        observation_->setPlaceholderText(tr("暂无消息"));
        observation_->setFixedHeight(110);
        message_box->addWidget(observation_);
        auto* listen = new QHBoxLayout;
        listen->setContentsMargins(12, 0, 12, 4);
        status_ = new QLabel;
        status_->setObjectName("communicationEventStatus");
        status_->setTextFormat(Qt::PlainText);
        status_->setWordWrap(true);
        listen->addWidget(status_, 1);
        arm_ = new QPushButton(tr("启动监听"));
        stop_ = new QPushButton(tr("停止监听"));
        arm_->setObjectName("startCommunicationEvents");
        stop_->setObjectName("stopCommunicationEvents");
        listen->addWidget(arm_);
        listen->addWidget(stop_);
        message_box->addLayout(listen);
        right->addWidget(messages_);
        footer_ = new QWidget;
        footer_->setObjectName("eventFooter");
        auto* foot = new QHBoxLayout(footer_);
        foot->setContentsMargins(12, 5, 12, 5);
        foot->addStretch();
        hex_ = new QCheckBox(tr("16进制显示"));
        hex_->setObjectName("eventHexDisplay");
        clear_ = new QPushButton(tr("清空"));
        clear_->setObjectName("clearEventMessages");
        open_ = new QPushButton(tr("打开消息"));
        open_->setObjectName("toggleEventMessages");
        open_->setToolTip(tr("查看接收消息、启动或停止监听"));
        for (auto* button : {clear_, open_, arm_, stop_}) button->setAutoDefault(false);
        foot->addWidget(hex_);
        foot->addWidget(clear_);
        foot->addWidget(open_);
        right->addWidget(footer_);
        setStyleSheet(QStringLiteral(R"(
            QWidget#eventSidebar { background: #eef0f2; border-right: 1px solid #d9dcdf; }
            QTableWidget#communicationEventList { border: none; background: transparent; outline: 0; }
            QTableWidget#communicationEventList::item { color: #232528; border: none; padding: 0; }
            QTableWidget#communicationEventList::item:selected { background: #e0dfe0; color: #232528; }
            QTableWidget#communicationEventList::item:hover:!selected { background: #e8e9eb; }
            #eventFooter { border-top: 1px solid #d9dcdf; }
            #communicationEventObservation {
                border:0; border-top:1px solid #d4d8dd; padding:5px 12px;
                background:white; color:#282c32; font:12px Consolas, "Microsoft YaHei UI";
            }
            #eventConfigurationError, QLabel[eventFail="true"] { color: #bf4b39; }
            #eventColumns QLineEdit#eventColumnName { background: #f7f8f9; }
            #eventColumns QComboBox, #eventColumns QLineEdit { padding: 0 4px; font-size: 13px; }
            #eventColumns QSpinBox QLineEdit { padding: 0; }
            #eventColumns QPushButton#removeEventColumn {
                background: transparent; color: #626a73; border: 1px solid #a6abb1;
                border-radius: 8px; min-height: 14px; min-width: 14px; padding: 0; font-size: 14px;
            }
            #eventColumns QPushButton#removeEventColumn:hover { color: #b23725; border-color: #b23725; }
        )"));
        setup_actions();
        connect(add_, &QPushButton::clicked, this, &EventsPage::create);
        connect(table_, &QTableWidget::currentCellChanged, this, [this] {
            commit_inputs();
            select();
        });
        connect(tabs_, &QTabBar::currentChanged, this, [this](int index) {
            commit_inputs();
            if (auto* view = current()) { view->assembled = index == 1; render(); }
        });
        connect(open_, &QPushButton::clicked, this, [this] {
            if (auto* view = current()) { view->messages = !view->messages; update_footer(); }
        });
        connect(clear_, &QPushButton::clicked, this, [this] {
            if (const auto id = selected_id()) {
                controller_.clear_communication_observation(*id);
                history_.erase(*id);
                show_message();
            }
        });
        connect(hex_, &QCheckBox::toggled, this, [this](bool on) {
            if (auto* view = current()) { view->hex = on; show_message(); }
        });
        connect(arm_, &QPushButton::clicked, this, [start = std::move(start)] { start(); });
        connect(stop_, &QPushButton::clicked, &controller_, &RunController::stop_communication_events);
        connect(&model_, &QtNodes::AbstractGraphModel::modelReset, this, [this] { if (!writing_) rebuild(); });
        connect(&controller_, &RunController::changed, this, &EventsPage::show_state);
        auto* timer = new QTimer(this);
        connect(timer, &QTimer::timeout, this, &EventsPage::show_message);
        timer->start(250);
        rebuild(pending_ ? pending_->selected : std::nullopt);
    }

    ~EventsPage() override
    {
        if (pending_) {
            pending_->selected = selected_id();
            pending_->entries.swap(editors_);
        }
    }

private:
    std::optional<CommunicationEventId> selected_id() const
    {
        const auto row = table_->currentRow();
        if (row < 0 || std::size_t(row) >= ids_.size()) return {};
        return ids_[row];
    }

    EventEditor* current()
    {
        if (!form_id_) return nullptr;
        const auto it = editors_.find(*form_id_);
        return it == editors_.end() ? nullptr : &it->second;
    }

    // A tab can be selected without moving keyboard focus. Commit dirty edits
    // while the old form and its event ID are still current, before render() detaches it.
    void watch_input(QLineEdit* input, std::function<void()> commit)
    {
        if (!editable_) return;
        connect(input, &QLineEdit::textChanged, this, [this, input, commit] {
            if (!building_ && scroll_->widget() && scroll_->widget()->isAncestorOf(input))
                pending_inputs_.insert_or_assign(input, commit);
        });
        connect(input, &QLineEdit::editingFinished, this, [this, input, commit] {
            if (pending_inputs_.erase(input)) commit();
        });
    }

    void commit_inputs()
    {
        while (!pending_inputs_.empty()) {
            auto entry = pending_inputs_.extract(pending_inputs_.begin());
            entry.mapped()();
        }
    }

    void error(const QString& message)
    {
        error_->setText(message);
        error_->setVisible(!message.isEmpty());
    }

    bool persist(const CommunicationEventRule& rule, const CommunicationEventRule* before)
    {
        if (before && *before == rule) return true;
        if (const auto checked = validate_communication_event(model_.draft(), rule); const auto* issue = std::get_if<Diagnostic>(&checked)) {
            error(txt(issue->message));
            return false;
        }
        QScopedValueRollback lock(writing_, true);
        return scene_.edit_draft(tr("编辑接收事件"), [&](Solution& draft) -> Result<std::monostate> {
            auto& rules = draft.communication_events;
            const auto found = std::ranges::find(rules, rule.id, &CommunicationEventRule::id);
            if (!before) rules.push_back(rule);
            else if (found != rules.end() && *found == *before) *found = rule;
            else return Diagnostic{ErrorCode::InvalidResource, Severity::Error, {}, "该规则已变化，请重新编辑。"};
            return std::monostate{};
        });
    }

    void rebuild(std::optional<CommunicationEventId> focus = {})
    {
        const QSignalBlocker block(table_);
        if (!focus) focus = selected_id();
        const bool enabled = editable_ && std::ranges::any_of(model_.draft().resources, can_receive);
        add_->setEnabled(editable_);
        advanced_add_->setEnabled(enabled);
        table_->setRowCount(0);
        ids_.clear();
        int selected = 0;
        bool preserve_form = false;
        for (const auto& rule : model_.draft().communication_events) {
            if (const auto* tcp = std::get_if<TcpFrameEvent>(&rule.source); tcp && tcp->uploaded) continue;
            auto& editor = editors_[rule.id];
            if (!editor.refresh_bindings(rule)) editor = project_event(rule, event_kind(rule));
            else if (form_id_ == rule.id && focus == rule.id && !pending_inputs_.empty()) preserve_form = true;
            const int n = table_->rowCount();
            ids_.push_back(rule.id);
            table_->insertRow(n);
            auto* item = new QTableWidgetItem(QStringLiteral("%1 %2").arg(n).arg(txt(rule.name)));
            item->setToolTip(event_title(editor.kind) + tr(" · 右键重命名或删除"));
            item->setTextAlignment(Qt::AlignCenter);
            table_->setItem(n, 0, item);
            if (focus == rule.id) selected = n;
        }
        std::erase_if(editors_, [this](const auto& entry) { return std::ranges::find(ids_, entry.first) == ids_.end(); });
        if (!ids_.empty()) table_->setCurrentCell(selected, 0);
        if (preserve_form) {
            show_state();
            return;
        }
        select();
    }

    auto event_guard(CommunicationEventId id)
    {
        return [page = QPointer<EventsPage>(this), scene = QPointer<ControlScene>(&scene_), revision = scene_.revision(), id] {
            return page && scene && scene->revision() == revision && page->isVisible()
                && page->selected_id() == id && page->form_id_ == id && page->current() && page->current()->saved;
        };
    }

    void setup_actions()
    {
        add_->setContextMenuPolicy(Qt::ActionsContextMenu);
        advanced_add_ = add_->addAction(tr("高级配置…"));
        advanced_add_->setObjectName("addAdvancedCommunicationEvent");
        connect(advanced_add_, &QAction::triggered, this, [this] { advanced(true); });
        auto* rename = new QAction(tr("重命名"), this);
        rename->setObjectName("renameCommunicationEvent");
        auto* remove = new QAction(tr("删除"), this);
        remove->setObjectName("removeCommunicationEvent");
        advanced_edit_ = new QAction(tr("高级配置…"), this);
        advanced_edit_->setObjectName("editCommunicationEvent");
        auto* triggers = new QAction(tr("全局触发…"), this);
        triggers->setObjectName("eventGlobalTriggers");
        auto* enabled = new QAction(tr("启用"), this);
        enabled->setCheckable(true);
        for (auto* action : {rename, remove, enabled}) action->setEnabled(editable_);
        connect(rename, &QAction::triggered, this, [this] {
            if (!editable_ || !current() || !current()->saved) return;
            const auto before = *current()->saved;
            const auto valid = event_guard(before.id);
            auto rule = before;
            const auto renamed = communication_name_dialog(this, tr("重命名接收事件"), txt(before.name));
            if (!renamed || !valid()) return;
            const auto name = renamed->trimmed();
            rule.name = name.toStdString();
            if (name.isEmpty() || std::ranges::any_of(model_.draft().communication_events, [&](const auto& other) {
                return other.id != before.id && other.name == rule.name;
            })) { error(tr("请填写不重复的事件名称")); return; }
            if (persist(rule, &before)) { editors_[rule.id].saved = rule; rebuild(rule.id); }
        });
        connect(remove, &QAction::triggered, this, [this] {
            if (!editable_ || !current() || !current()->saved) return;
            const auto before = *current()->saved;
            const auto valid = event_guard(before.id);
            if (communication_prompt(this, tr("删除接收事件"), tr("确定删除“%1”？引用该事件的配置需要重新选择。")
                .arg(txt(before.name))) != CommunicationAnswer::Accept || !valid()) return;
            scene_.edit_draft(tr("删除接收事件"), [&](Solution& draft) -> Result<std::monostate> {
                std::erase(draft.communication_events, before);
                return std::monostate{};
            });
        });
        connect(advanced_edit_, &QAction::triggered, this, [this] { advanced(false); });
        connect(triggers, &QAction::triggered, this, [this] {
            commit_inputs();
            edit_global_triggers(this, model_, scene_, controller_, editable_, selected_id());
        });
        connect(enabled, &QAction::triggered, this, [this](bool on) {
            if (!editable_ || !current() || !current()->saved) return;
            auto& saved = *current()->saved;
            auto next = saved;
            next.enabled = on;
            if (persist(next, &saved)) { saved = next; show_state(); }
        });
        install_communication_row_menu(table_);
        connect(table_, &QWidget::customContextMenuRequested, this, [=, this](QPoint pos) {
            const int row = table_->indexAt(pos).row();
            if (row < 0 || std::size_t(row) >= ids_.size()) return;
            const auto id = ids_[row];
            table_->setCurrentCell(row, 0);
            const auto valid = event_guard(id);
            if (!valid()) return;
            enabled->setChecked(current()->saved->enabled);
            auto* menu = communication_row_menu(this, "receiveEventMenu");
            // The persistent actions also serve the form. Bind this popup to its
            // own event ID so a refresh cannot retarget an already open menu.
            for (auto* command : {rename, remove, enabled, advanced_edit_, triggers}) {
                if (command == enabled) menu->addSeparator();
                auto* item = menu->addAction(command->text(), this, [valid, command] {
                    if (valid() && command->isEnabled()) command->trigger();
                });
                item->setObjectName(command->objectName());
                item->setEnabled(command->isEnabled());
                item->setCheckable(command->isCheckable());
                item->setChecked(command->isChecked());
            }
            menu->popup(table_->viewport()->mapToGlobal(pos));
        });
    }

    void advanced(bool creating)
    {
        commit_inputs();
        const auto draft = model_.draft();
        const auto before = !creating && current() ? current()->saved : std::nullopt;
        if (!creating && !before) return;
        const auto revision = scene_.revision();
        QPointer<ControlScene> scene(&scene_);
        QPointer<EventsPage> page(this);
        const auto rule = edit_rule(this, draft, before ? &*before : nullptr, device_);
        if (!page || !scene || scene->revision() != revision || (before && selected_id() != before->id)) return;
        if (rule && persist(*rule, before ? &*before : nullptr)) rebuild(rule->id);
    }

    void create()
    {
        commit_inputs();
        const auto kind = choose_kind(this, event_ui::Direction::Receive);
        if (!kind) return;
        const auto& draft = model_.draft();
        const ResourceDefinition* source = nullptr;
        std::optional<PlcAddressId> address;
        for (const auto& candidate : draft.resources) {
            if (!can_receive(candidate)) continue;
            if (source && device_ != candidate.id) continue;
            const auto& adapter = std::get<DeviceResource>(candidate.location).adapter;
            if (is_plc_communication_adapter(adapter.text())) {
                if (*kind != EventKind::Byte) continue;
                const auto options = plc_addresses(candidate, true);
                if (options.empty()) continue;
                address = options.front().id;
            } else address.reset();
            source = &candidate;
            if (!device_ || candidate.id == device_) break;
        }
        if (!source) {
            error(*kind == EventKind::Byte ? tr("请先添加可接收数据的设备，或启用 PLC 读取地址的轮询。")
                                          : tr("请先添加可接收文本的通信设备。"));
            return;
        }
        const auto generated = IdFactory::generate<CommunicationEventId>();
        if (const auto* issue = std::get_if<Diagnostic>(&generated)) { error(txt(issue->message)); return; }
        const auto title = event_title(*kind);
        std::string name = title.toStdString();
        int n = 1;
        while (std::ranges::find(draft.communication_events, name, &CommunicationEventRule::name)
            != draft.communication_events.end()) name = (title + QString::number(++n)).toStdString();
        CommunicationEventRule rule{std::get<CommunicationEventId>(generated), name, true, source->id, TcpFrameEvent{}};
        if (address) rule.source = PlcPollEvent{*address};
        if (persist(rule, nullptr)) {
            editors_[rule.id] = project_event(rule, *kind);
            rebuild(rule.id);
        }
    }

    void select()
    {
        form_id_ = selected_id();
        auto* view = current();
        const QSignalBlocker block(tabs_);
        tabs_->setVisible(view && view->kind != EventKind::Parse);
        tabs_->setTabText(0, view && view->kind == EventKind::Byte ? tr("解析配置") : tr("输入配置"));
        tabs_->setCurrentIndex(view && view->assembled ? 1 : 0);
        advanced_edit_->setEnabled(view && editable_);
        render();
        update_footer();
        show_state();
    }

    // A local edit should not tear down the active control in its own signal.
    // Only changes affecting the layout replace the scroll area contents.
    template<class Edit>
    void change(Edit edit, bool layout = true, bool compose = false)
    {
        if (!editable_ || building_ || writing_ || !current()) return;
        if (layout && !pending_inputs_.empty()) {
            const auto* form = scroll_->widget();
            commit_inputs();
            if (form != scroll_->widget()) return; // A validation error already replaced the form.
        }
        auto next = *current();
        auto rule = *next.saved;
        QString issue = edit(next, rule);
        if (issue.isEmpty()) {
            if (auto* tcp = std::get_if<TcpFrameEvent>(&rule.source)) {
                if (next.parser.columns.empty()) tcp->parser.reset();
                else tcp->parser = next.parser;
                if (compose && !next.fixed) {
                    if (!next.reply) rule.reply.reset();
                    else {
                        if (std::ranges::any_of(next.outputs, [](const auto& item) {
                            return !item.source && item.type == EventColumnType::Bytes;
                        })) issue = tr("固定字节回复请使用高级配置。");
                        const auto pattern = compose_reply(next);
                        if (pattern.empty()) issue = tr("请先添加组装规则");
                        else rule.reply = TcpEventReply{{}, pattern};
                    }
                }
            } else {
                auto& plc = std::get<PlcPollEvent>(rule.source);
                plc.columns = next.parser.columns;
                plc.options = next.parser.options;
            }
        }
        if (!issue.isEmpty() || !persist(rule, &*next.saved)) {
            if (issue.isEmpty()) issue = error_->text();
            render();
            error(issue);
            return;
        }
        next.saved = rule;
        *current() = std::move(next);
        if (layout) render();
        else error({});
        show_state();
    }

    void render()
    {
        QScopedValueRollback lock(building_, true);
        pending_inputs_.clear();
        error({});
        const auto pos = scroll_->verticalScrollBar()->value();
        if (auto* old = scroll_->takeWidget()) { old->hide(); old->deleteLater(); }
        values_.clear();
        checks_.clear();
        auto* page = new QWidget;
        page->setObjectName("eventForm");
        auto* form = new QVBoxLayout(page);
        form->setContentsMargins(14, 10, 14, 14);
        form->setSpacing(6);
        const auto* view = current();
        if (!view) {
            auto* empty = new QLabel(tr("点击列表右侧的 ＋ 创建接收事件。"));
            empty->setContentsMargins(8, 6, 8, 6);
            form->addWidget(empty);
        } else {
            page->setEnabled(editable_);
            const bool out = view->assembled;
            const bool bytes = view->kind == EventKind::Byte;
            const bool compare = !out && view->kind != EventKind::Parse;
            const auto row = [&](const QString& label, QWidget* widget) {
                auto* line = new QHBoxLayout;
                line->setContentsMargins(8, 0, 8, 0);
                line->setSpacing(8);
                auto* title = new QLabel(label);
                title->setFixedWidth(102);
                title->setMinimumHeight(27);
                title->setStyleSheet("color:#575e67;");
                title->setBuddy(widget);
                line->addWidget(title);
                line->addWidget(widget);
                line->addStretch();
                form->addLayout(line);
                return line;
            };
            const auto separator = [&](const std::string& value) {
                auto* combo = new QComboBox;
                combo->setObjectName(out ? "eventJoinDelimiter" : "eventFieldDelimiter");
                combo->setEditable(true);
                combo->setInsertPolicy(QComboBox::NoInsert);
                combo->setFixedWidth(108);
                combo->lineEdit()->setMaxLength(32);
                combo->addItems({",", ";", "|", "#", ":", "\\t", "\\r\\n"});
                combo->setEditText(show_separator(value));
                combo->setToolTip(tr("选择或输入分隔符"));
                row(tr("分隔符"), combo);
                const auto commit = [this, combo, out] {
                    if (!current() || combo->window() != window()) return;
                    const auto text = separator_value(combo->currentText());
                    if (text == (out ? current()->join : current()->parser.delimiter)) return;
                    change([&](EventEditor& editor, auto&) -> QString {
                        if (!out && text.empty()) return tr("分隔符不能为空。");
                        (out ? editor.join : editor.parser.delimiter) = text;
                        return {};
                    }, false, out);
                };
                watch_input(combo->lineEdit(), commit);
                connect(combo, &QComboBox::currentIndexChanged, page, commit);
            };
            if (!out) {
                form->addWidget(section(tr("绑定设备")));
                auto* devices = new QComboBox;
                devices->setObjectName("eventSourceDevice");
                devices->setFixedWidth(198);
                devices->addItem(tr("请选择设备"));
                const auto& rule = *view->saved;
                int i = 0;
                for (const auto& source : model_.draft().resources) {
                    if (!can_receive(source)) continue;
                    const auto& adapter = std::get<DeviceResource>(source.location).adapter;
                    if (!bytes && is_plc_communication_adapter(adapter.text())) continue;
                    devices->addItem(QStringLiteral("%1 %2").arg(++i).arg(txt(source.name)), key(source.id));
                }
                devices->setCurrentIndex(std::max(0, devices->findData(key(rule.device))));
                row(tr("绑定设备"), devices);
                connect(devices, &QComboBox::currentIndexChanged, page, [this, devices] {
                    const auto id = IdFactory::parse<ResourceId>(devices->currentData().toString().toStdString());
                    change([&](EventEditor&, CommunicationEventRule& target) -> QString {
                        if (!std::holds_alternative<ResourceId>(id)) return tr("请选择设备");
                        target.device = std::get<ResourceId>(id);
                        const auto* source = resource(model_.draft(), target.device);
                        if (!source) return tr("设备已移除");
                        const auto& adapter = std::get<DeviceResource>(source->location).adapter;
                        if (is_plc_communication_adapter(adapter.text())) {
                            const auto options = plc_addresses(*source, true);
                            if (options.empty()) return tr("请在设备地址表启用一个 FC03 轮询项。");
                            if (auto* plc = std::get_if<PlcPollEvent>(&target.source)) plc->address = options.front().id;
                            else if (std::get<TcpFrameEvent>(target.source).equals) return tr("请先取消原设备的整帧匹配。");
                            else target.source = PlcPollEvent{options.front().id};
                        } else if (const auto* plc = std::get_if<PlcPollEvent>(&target.source)) {
                            if (plc->equals) return tr("请先取消原设备的寄存器匹配。");
                            target.source = TcpFrameEvent{};
                        }
                        return {};
                    });
                });
                const auto* source = resource(model_.draft(), rule.device);
                const auto* device = source ? std::get_if<DeviceResource>(&source->location) : nullptr;
                if (device && device->adapter.text() == "visionpro.controller.simulated") {
                    auto* note = new QLabel(tr("IO 1 至 IO 4 对应第 0 至 3 字节。开启控制器轮询后，在 IO 输入页切换电平。"));
                    note->setProperty("commMuted", true);
                    note->setContentsMargins(8, 0, 8, 0);
                    note->setWordWrap(true);
                    form->addWidget(note);
                }
                if (const auto* plc = std::get_if<PlcPollEvent>(&rule.source); plc && source) {
                    auto* address = new QComboBox;
                    address->setObjectName("eventPollAddress");
                    address->setFixedWidth(198);
                    address->addItem(tr("请选择地址"));
                    for (const auto& option : plc_addresses(*source, true)) {
                        address->addItem(QStringLiteral("%1 %2").arg(address->count()).arg(txt(option.name)), key(option.id));
                    }
                    address->setCurrentIndex(std::max(0, address->findData(key(plc->address))));
                    row(tr("绑定地址"), address);
                    connect(address, &QComboBox::currentIndexChanged, page, [this, address] {
                        const auto id = IdFactory::parse<PlcAddressId>(address->currentData().toString().toStdString());
                        change([&](auto&, CommunicationEventRule& target) -> QString {
                            if (!std::holds_alternative<PlcAddressId>(id)) return tr("请选择地址");
                            std::get<PlcPollEvent>(target.source).address = std::get<PlcAddressId>(id);
                            return {};
                        }, false);
                    });
                }
            }
            if (!out) form->addSpacing(4);
            form->addWidget(section(tr("基本配置")));
            if (out) {
                auto* reply = toggle("eventReplyEnabled", view->reply, tr("回复给设备"));
                reply->setToolTip(tr("未启用回复时，组装列表仅在当前通信窗口中预览。"));
                row(tr("回复给设备"), reply);
                connect(reply, &QCheckBox::toggled, page, [this](bool on) {
                    if (current()->fixed || std::holds_alternative<PlcPollEvent>(current()->saved->source)) {
                        advanced(false);
                        render();
                        return;
                    }
                    change([on](EventEditor& editor, auto&) { editor.reply = on; return QString{}; }, false, true);
                });
                separator(view->join);
            } else {
                if (!bytes) separator(view->parser.delimiter);
                const auto& options = view->parser.options;
                const auto title = bytes ? tr("字节长度比较") : tr("字符长度比较");
                auto* limit = toggle("eventLengthEnabled", options.length.has_value(), title);
                auto* line = row(title, limit);
                connect(limit, &QCheckBox::toggled, page, [this](bool on) {
                    change([on](EventEditor& editor, auto&) {
                        editor.parser.options.length = on ? std::optional<std::uint32_t>{0} : std::nullopt;
                        return QString{};
                    });
                });
                if (options.length) {
                    auto* length = new QSpinBox;
                    length->setObjectName("eventLength");
                    length->setRange(0, bytes ? 512 : 65536);
                    length->setFixedWidth(108);
                    length->setValue(int(*options.length));
                    length->setKeyboardTracking(false);
                    line->insertWidget(2, length);
                    auto* warning = new QLabel(tr("长度为 0，解析将失败"));
                    warning->setProperty("eventFail", true);
                    warning->setVisible(!*options.length);
                    line->insertWidget(3, warning);
                    connect(length, &QSpinBox::valueChanged, page, [this, warning](int value) {
                        warning->setVisible(value == 0);
                        change([value](EventEditor& editor, auto&) {
                            editor.parser.options.length = std::uint32_t(value);
                            return QString{};
                        }, false);
                    });
                }
                if (bytes) {
                    auto* ascii = toggle("eventAscii", options.format == EventInputFormat::HexText, tr("ASCII数据"));
                    row(tr("ASCII数据"), ascii);
                    connect(ascii, &QCheckBox::toggled, page, [this](bool checked) {
                        change([checked](EventEditor& editor, auto&) {
                            editor.parser.options.format = checked ? EventInputFormat::HexText : EventInputFormat::Bytes;
                            return QString{};
                        }, false);
                    });
                    auto* note = new QLabel(tr("关闭时直接输入 HEX 字节。开启后按 ASCII 十六进制文本转换，例如字符 64 转为 0x64。"));
                    note->setProperty("commMuted", true);
                    note->setWordWrap(true);
                    note->setContentsMargins(8, 0, 8, 0);
                    form->addWidget(note);
                    auto* logic = new QComboBox;
                    logic->setObjectName("eventMatchLogic");
                    logic->addItems({tr("与"), tr("或")});
                    logic->setFixedWidth(198);
                    logic->setCurrentIndex(options.match_any);
                    row(tr("规则匹配逻辑"), logic);
                    connect(logic, &QComboBox::currentIndexChanged, page, [this](int index) {
                        change([index](EventEditor& editor, auto&) {
                            editor.parser.options.match_any = index != 0;
                            return QString{};
                        }, false);
                    });
                }
            }
            form->addSpacing(4);
            const auto label = out ? tr("组装列表") : bytes ? tr("规则列表") : compare ? tr("解析列表") : tr("输出列表");
            form->addWidget(section(label));
            if (out && (view->fixed || std::holds_alternative<PlcPollEvent>(view->saved->source))) {
                auto* advanced = new QPushButton(tr("高级配置…"));
                advanced->setAutoDefault(false);
                connect(advanced, &QPushButton::clicked, advanced_edit_, &QAction::trigger);
                form->addWidget(advanced, 0, Qt::AlignLeft);
            } else {
                add_rows(page, form, *view);
                auto* add = plus_button("addEventColumn", tr("添加%1行").arg(label));
                connect(add, &QPushButton::clicked, page, [this, out] { add_column(out); });
                auto* line = new QHBoxLayout;
                line->setContentsMargins(9, 2, 9, 2);
                line->addWidget(add);
                line->addStretch();
                form->addLayout(line);
            }
        }
        form->addStretch();
        scroll_->setWidget(page);
        page->setAutoFillBackground(false);
        scroll_->verticalScrollBar()->setValue(pos);
        show_message();
    }

    void add_column(bool out)
    {
        change([out](EventEditor& editor, auto&) -> QString {
            auto& columns = editor.parser.columns;
            if (out) {
                auto& outputs = editor.outputs;
                const auto source = std::ranges::find_if(columns, [&](const auto& col) {
                    return std::ranges::none_of(outputs, [&](const auto& item) { return item.source == col.id; });
                });
                Output item{next_name(outputs, "out")};
                if (source != columns.end()) { item.type = source->type; item.source = source->id; }
                if (item.type != EventColumnType::Text) item.constant = item.type == EventColumnType::Bytes ? "00" : "0";
                outputs.push_back(item);
            } else {
                const auto id = SchemaIdFactory::parse<FieldId>("field_" + QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString());
                if (const auto* issue = std::get_if<Diagnostic>(&id)) return txt(issue->message);
                EventColumn col{std::get<FieldId>(id), next_name(columns, editor.kind == EventKind::Parse ? "out" : "in"),
                    EventColumnType::Text};
                if (editor.kind == EventKind::Byte) col.slice = PlcByteSlice{0, 2};
                columns.push_back(col);
            }
            return {};
        }, true, out);
        QTimer::singleShot(0, this, [this] {
            scroll_->verticalScrollBar()->setValue(scroll_->verticalScrollBar()->maximum());
        });
    }

    void add_rows(QWidget* page, QVBoxLayout* form, const EventEditor& view)
    {
        const auto& cols = view.parser.columns;
        const bool out = view.assembled;
        const bool bytes = !out && view.kind == EventKind::Byte;
        const bool compare = !out && view.kind != EventKind::Parse;
        auto* rows = new QWidget;
        rows->setObjectName("eventColumns");
        auto* grid = new QGridLayout(rows);
        grid->setContentsMargins(bytes ? 2 : 4, 0, bytes ? 2 : 4, 0);
        grid->setHorizontalSpacing(bytes ? 4 : 8);
        grid->setVerticalSpacing(4);
        form->addWidget(rows, 0, Qt::AlignLeft);
        int col = 0;
        const auto header = [&](const QString& title, int width, bool centered = false) {
            grid->addWidget(table_heading(title, width, centered), 0, col++);
        };
        header(tr("序号"), 37, true);
        header(tr("名称"), bytes ? 62 : 88);
        if (bytes) header(tr("字节起止位置"), 118);
        header(tr("类型"), bytes ? 70 : 81);
        if (bytes) header(tr("顺序"), 70);
        if (compare || out) header(out ? tr("内容") : tr("比较规则配置"), out ? 150 : 81);
        header(tr("数据结果"), 72, true);
        if (!out) header(tr("状态"), 37, true);

        const auto count = out ? view.outputs.size() : cols.size();
        for (std::size_t i = 0; i < count; ++i) {
            col = 0;
            const auto cell = [&](QWidget* widget) { grid->addWidget(widget, int(i + 1), col++); };
            auto* number = new QLabel(QString::number(i + 1));
            number->setAlignment(Qt::AlignCenter);
            cell(number);
            const auto& original = out ? view.outputs[i].name : cols[i].name;
            auto* name = new QLineEdit(txt(original));
            name->setObjectName("eventColumnName");
            name->setAccessibleName(tr("字段名称"));
            name->setMaxLength(std::max(48, int(name->text().size())));
            name->setFixedWidth(bytes ? 62 : 88);
            cell(name);
            watch_input(name, [=, this] {
                if (page != scroll_->widget()) return;
                const auto text = name->text().trimmed();
                const QSignalBlocker blocked(name);
                name->setText(text);
                change([&](EventEditor& editor, auto&) -> QString {
                    const auto rename = [&](auto& items) -> QString {
                        const auto value = text.toStdString();
                        if (items[i].name == value) return {};
                        if (text.isEmpty() || std::ranges::any_of(items, [&](const auto& item) { return item.name == value; }))
                            return tr("请填写有效且不重复的字段名称");
                        items[i].name = value;
                        return {};
                    };
                    return out ? rename(editor.outputs) : rename(editor.parser.columns);
                }, false);
            });
            if (bytes) {
                auto* range = new QWidget;
                auto* span = new QHBoxLayout(range);
                span->setContentsMargins(0, 0, 0, 0);
                span->setSpacing(4);
                const auto slice = *cols[i].slice;
                for (const bool start : {true, false}) {
                    auto* spin = new QSpinBox;
                    spin->setObjectName(start ? "eventSliceStart" : "eventSliceEnd");
                    spin->setToolTip(start ? tr("起始位置，首字节为 0") : tr("终止位置，含该字节"));
                    spin->setFixedWidth(57);
                    spin->setKeyboardTracking(false);
                    const int end = int(slice.offset + slice.size - 1);
                    spin->setRange(0, std::max(511, end));
                    spin->setValue(start ? int(slice.offset) : end);
                    span->addWidget(spin);
                    connect(spin, &QSpinBox::valueChanged, page, [=, this](int value) {
                        change([&](EventEditor& editor, auto&) -> QString {
                            auto& field = *editor.parser.columns[i].slice;
                            if (start) field.offset = std::uint32_t(value);
                            else if (value < int(field.offset)) return tr("终止位置不能小于起始位置。");
                            else field.size = std::uint32_t(value) - field.offset + 1;
                            if (field.offset + field.size > 512 && end < 512) return tr("终止位置不能超过 511。");
                            return {};
                        }, start);
                    });
                }
                cell(range);
            }
            const auto type = out ? view.outputs[i].type : cols[i].type;
            auto* types = type_combo(view.kind == EventKind::Byte, type);
            types->setFixedWidth(bytes ? 70 : 81);
            cell(types);
            connect(types, &QComboBox::currentIndexChanged, page, [=, this] {
                const auto next = EventColumnType(types->currentData().toInt());
                change([&](EventEditor& editor, auto&) {
                    const auto reset = [next](Output& item) {
                        item.type = next;
                        item.constant = next == EventColumnType::Text ? "" : next == EventColumnType::Bytes ? "00" : "0";
                    };
                    if (out) {
                        auto& item = editor.outputs[i];
                        item.source.reset();
                        reset(item);
                    } else {
                        auto& field = editor.parser.columns[i];
                        field.type = next;
                        field.comparison = EventComparison::Equal;
                        field.condition.reset();
                        if (field.slice) {
                            auto& s = *field.slice;
                            if (next == EventColumnType::Bytes) s.swap_bytes = s.reverse_words = false;
                            if (next == EventColumnType::Float64 && s.size != 8) s.size = 4;
                            if (next == EventColumnType::Int64 && s.size != 1 && s.size != 4) s.size = 2;
                        }
                        for (auto& output : editor.outputs) if (output.source == field.id) reset(output);
                    }
                    return QString{};
                }, true, true);
            });
            if (bytes) {
                auto* order = new QComboBox;
                order->setObjectName("eventByteOrder");
                order->setFixedWidth(70);
                order->addItems({"ABCD", "BADC", "DCBA", "CDAB"});
                const auto& s = *cols[i].slice;
                order->setCurrentIndex(s.reverse_words ? (s.swap_bytes ? 2 : 3) : (s.swap_bytes ? 1 : 0));
                order->setEnabled(type != EventColumnType::Bytes);
                cell(order);
                connect(order, &QComboBox::currentIndexChanged, page, [this, i](int index) {
                    change([&](EventEditor& editor, auto&) {
                        auto& slice = *editor.parser.columns[i].slice;
                        slice.swap_bytes = index == 1 || index == 2;
                        slice.reverse_words = index >= 2;
                        return QString{};
                    }, false);
                });
            }
            if (compare) cell(comparison(i, cols[i], bytes));
            if (out) cell(assembly(i, view));
            auto* value = new QLabel;
            value->setObjectName("eventColumnResult");
            value->setTextFormat(Qt::PlainText);
            value->setFixedWidth(72);
            value->setAlignment(Qt::AlignCenter);
            values_.push_back(value);
            cell(value);
            if (!out) {
                auto* status = new QLabel;
                status->setObjectName("eventColumnStatus");
                status->setAlignment(Qt::AlignCenter);
                checks_.push_back(status);
                cell(status);
            }
            auto* remove = new QPushButton(QStringLiteral("×"));
            remove->setObjectName("removeEventColumn");
            remove->setFixedSize(16, 16);
            remove->setAutoDefault(false);
            remove->setToolTip(tr("删除"));
            remove->setAccessibleName(tr("删除第%1行").arg(i + 1));
            cell(remove);
            connect(remove, &QPushButton::clicked, page, [this, i, out] {
                change([=](EventEditor& editor, auto&) {
                    if (out) editor.outputs.erase(editor.outputs.begin() + i);
                    else {
                        auto& fields = editor.parser.columns;
                        for (auto& item : editor.outputs) if (item.source == fields[i].id) item.source.reset();
                        fields.erase(fields.begin() + i);
                    }
                    return QString{};
                }, true, true);
            });
        }
    }

    QWidget* comparison(std::size_t i, const EventColumn& field, bool bytes)
    {
        auto* pair = new QWidget;
        auto* line = new QHBoxLayout(pair);
        line->setContentsMargins(0, 0, 0, 0);
        line->setSpacing(4);
        auto* op = new QComboBox;
        op->setObjectName("eventComparison");
        op->setFixedWidth(bytes ? 79 : 81);
        op->addItem(tr("不比较"), -1);
        op->addItem("!=", int(EventComparison::NotEqual));
        op->addItem("=", int(EventComparison::Equal));
        if (field.type == EventColumnType::Int64 && (bytes || field.comparison == EventComparison::Rising
            || field.comparison == EventComparison::Falling)) {
            op->addItem(tr("上升沿"), int(EventComparison::Rising));
            op->addItem(tr("下降沿"), int(EventComparison::Falling));
        }
        if (bytes || field.comparison == EventComparison::ChangedTo) op->addItem(tr("更改为"), int(EventComparison::ChangedTo));
        const bool active = field.condition || field.comparison != EventComparison::Equal;
        op->setCurrentIndex(op->findData(active ? int(field.comparison) : -1));
        line->addWidget(op);
        connect(op, &QComboBox::currentIndexChanged, pair, [this, op, i] {
            const int choice = op->currentData().toInt();
            change([=](EventEditor& editor, auto&) {
                auto& item = editor.parser.columns[i];
                item.comparison = choice < 0 ? EventComparison::Equal : EventComparison(choice);
                if (choice < 0 || item.comparison == EventComparison::Rising || item.comparison == EventComparison::Falling)
                    item.condition.reset();
                else if (!item.condition) {
                    const int upper = item.comparison == EventComparison::ChangedTo ? 0 : 1;
                    if (item.type == EventColumnType::Int64) item.condition = EventIntegerBounds{0, upper};
                    else if (item.type == EventColumnType::Float64) item.condition = EventRealBounds{0., double(upper)};
                    else item.condition = std::string(item.type == EventColumnType::Bytes ? "00" : "");
                }
                return QString{};
            });
        });
        if (field.condition) {
            auto* low = new QLineEdit;
            low->setObjectName("eventCompareValue");
            low->setPlaceholderText(tr("比较值"));
            low->setFixedWidth(88);
            line->addWidget(low);
            QLineEdit* high = nullptr;
            std::visit([&](const auto& v) {
                using T = std::decay_t<decltype(v)>;
                if constexpr (std::is_same_v<T, std::string>) low->setText(txt(v));
                else {
                    const auto number = [](auto n) {
                        if constexpr (std::is_floating_point_v<decltype(n)>) return QString::number(n, 'g', 17);
                        else return QString::number(n);
                    };
                    low->setText(number(v.min));
                    if (field.comparison == EventComparison::ChangedTo && v.min == v.max) return;
                    low->setFixedWidth(57);
                    low->setToolTip(tr("下限"));
                    high = new QLineEdit(number(v.max));
                    high->setObjectName("eventCompareHigh");
                    high->setFixedWidth(57);
                    high->setToolTip(tr("上限"));
                    line->addWidget(high);
                }
            }, *field.condition);
            const auto commit = [=, this] {
                if (!scroll_->widget() || !scroll_->widget()->isAncestorOf(pair)) return;
                change([&](EventEditor& editor, auto&) -> QString {
                    auto& item = editor.parser.columns[i];
                    const auto min = low->text(), max = high ? high->text() : min;
                    bool a{}, b{};
                    if (item.type == EventColumnType::Int64) {
                        const auto lower = min.toLongLong(&a), upper = max.toLongLong(&b);
                        if (!a || !b || lower > upper) return tr("请填写有效且有序的整数上下限。");
                        item.condition = EventIntegerBounds{lower, upper};
                    } else if (item.type == EventColumnType::Float64) {
                        const auto lower = min.toDouble(&a), upper = max.toDouble(&b);
                        if (!a || !b || !std::isfinite(lower) || !std::isfinite(upper) || lower > upper)
                            return tr("请填写有限且有序的小数上下限。");
                        item.condition = EventRealBounds{lower, upper};
                    } else item.condition = min.toStdString();
                    return {};
                }, false);
            };
            watch_input(low, commit);
            if (high) watch_input(high, commit);
        }
        line->addStretch();
        return pair;
    }

    QWidget* assembly(std::size_t i, const EventEditor& view)
    {
        auto* pair = new QWidget;
        auto* line = new QHBoxLayout(pair);
        line->setContentsMargins(0, 0, 0, 0);
        line->setSpacing(4);
        auto* source = new QComboBox;
        source->setObjectName("eventOutputSource");
        source->setFixedWidth(150);
        source->addItem(tr("自定义"), -1);
        source->setToolTip(tr("订阅同类型参数，或选择自定义"));
        const auto& output = view.outputs[i];
        const auto& fields = view.parser.columns;
        for (std::size_t j = 0; j < fields.size(); ++j) {
            if (fields[j].type != output.type) continue;
            source->addItem(txt(fields[j].name), int(j));
            if (fields[j].id == output.source) source->setCurrentIndex(source->count() - 1);
        }
        line->addWidget(source);
        connect(source, &QComboBox::currentIndexChanged, pair, [this, source, i] {
            const int n = source->currentData().toInt();
            change([=](EventEditor& editor, auto&) {
                auto& item = editor.outputs[i];
                if (n >= 0) item.source = editor.parser.columns[n].id;
                else item.source.reset();
                return QString{};
            }, true, true);
        });
        if (!output.source) {
            auto* literal = new QLineEdit(txt(output.constant));
            literal->setObjectName("eventOutputConstant");
            literal->setPlaceholderText(tr("自定义内容"));
            literal->setFixedWidth(88);
            line->addWidget(literal);
            watch_input(literal, [=, this] {
                if (!scroll_->widget() || !scroll_->widget()->isAncestorOf(pair)) return;
                change([&](EventEditor& editor, auto&) -> QString {
                    auto& item = editor.outputs[i];
                    const auto value = literal->text();
                    bool valid = true;
                    if (item.type == EventColumnType::Int64) (void)value.toLongLong(&valid);
                    if (item.type == EventColumnType::Float64) {
                        const auto n = value.toDouble(&valid);
                        valid = valid && std::isfinite(n);
                    }
                    if (item.type == EventColumnType::Bytes) {
                        const auto bytes = decode_hex(value.toStdString());
                        if (!bytes) return tr("请输入成对的十六进制字节");
                        if (editor.reply) return tr("固定字节回复请使用高级配置。");
                    }
                    if (!valid) return tr("请填写有效数值");
                    item.constant = value.toStdString();
                    return {};
                }, false, true);
            });
        }
        line->addStretch();
        return pair;
    }

    void update_footer()
    {
        const auto* view = current();
        const bool opened = view && view->messages;
        const QSignalBlocker lock(hex_);
        footer_->setVisible(view != nullptr);
        open_->setText(opened ? tr("关闭消息") : tr("打开消息"));
        hex_->setVisible(opened);
        hex_->setChecked(view && view->hex);
        clear_->setVisible(opened);
        observation_->setVisible(view != nullptr);
        messages_->setVisible(opened);
        show_message();
    }

    void show_state()
    {
        const bool running = controller_.communication_events_running();
        const bool enabled = std::ranges::any_of(model_.draft().communication_events, &CommunicationEventRule::enabled);
        // An uploaded-string trigger can listen without an ordinary receive event.
        if (!current()) messages_->setVisible(running || enabled);
        arm_->setEnabled(editable_ && enabled && controller_.can_start_communication_events());
        stop_->setEnabled(running);
        status_->setText(controller_.communication_event_status() + (running ? tr("　修改的规则在下次启动监听时生效。") : QString{}));
        show_message();
    }

    struct Message {
        std::uint64_t generation, sequence;
        QString time;
        QByteArray bytes;
        QString result;
        bool matched;
    };

    void show_message()
    {
        const auto* view = current();
        if (!view) return;
        const auto& rule = *view->saved;
        const auto record = controller_.event_observation(rule.id);
        auto& history = history_[rule.id];
        if (record && (history.empty() || record->event.generation != history.front().generation
            || record->event.sequence != history.front().sequence)) {
            const auto& event = record->event;
            const auto& bytes = std::holds_alternative<PlcPollUpdate>(event.data)
                ? std::get<PlcPollUpdate>(event.data).bytes : std::get<std::vector<std::uint8_t>>(event.data);
            QStringList results;
            for (const auto& field : record->fields) {
                const auto& fields = view->parser.columns;
                const auto col = std::ranges::find(fields, field.id, &EventColumn::id);
                if (col != fields.end()) results << txt(col->name) + "=" + value_text(field.value);
            }
            if (!record->diagnostic.empty()) results << txt(record->diagnostic);
            history.prepend({event.generation, event.sequence, QTime::currentTime().toString("HH:mm:ss"),
                QByteArray(reinterpret_cast<const char*>(bytes.data()), qsizetype(bytes.size())).left(1024),
                results.join("  ").left(1024), record->matched});
            if (history.size() > 40) history.removeLast();
        }
        for (std::size_t i = 0; i < values_.size(); ++i) {
            QString text;
            std::optional<bool> passed;
            if (record) {
                const auto source = view->assembled ? view->outputs[i].source : std::optional{view->parser.columns[i].id};
                if (source) {
                    const auto& fields = record->fields;
                    const auto found = std::ranges::find(fields, *source, &DataFieldValue::id);
                    if (found != fields.end()) {
                        text = value_text(found->value);
                        const auto idx = std::size_t(found - fields.begin());
                        if (idx < record->comparisons.size()) passed = record->comparisons[idx].value_or(true);
                    } else if (!record->matched) passed = false;
                } else if (record->matched) text = txt(view->outputs[i].constant);
            }
            auto* value = values_[i];
            value->setToolTip(text);
            value->setText(value->fontMetrics().elidedText(text, Qt::ElideRight, value->width()));
            if (i < checks_.size()) {
                checks_[i]->setText(!passed ? QString{} : *passed
                    ? QStringLiteral("<b style='color:#268046'>✓</b>") : QStringLiteral("<b style='color:#bf4b39'>×</b>"));
            }
        }
        if (!view->messages) return;
        QStringList lines;
        for (const auto& item : history) {
            const auto raw = view->hex ? QString::fromLatin1(item.bytes.toHex(' ').toUpper()) : QString::fromUtf8(item.bytes);
            const auto details = view->hex && item.matched
                ? QString::fromLatin1(item.result.toUtf8().toHex(' ').toUpper()) : item.result;
            lines << item.time + (item.matched ? QStringLiteral(" ✓　") : QStringLiteral(" ×　")) + raw + QStringLiteral("　") + details;
        }
        const auto text = lines.join('\n');
        if (observation_->toPlainText() != text) observation_->setPlainText(text);
    }

    ControlGraphModel& model_;
    ControlScene& scene_;
    RunController& controller_;
    bool editable_;
    std::optional<ResourceId> device_;
    std::optional<CommunicationEventId> form_id_;
    std::map<QLineEdit*, std::function<void()>> pending_inputs_;
    QPointer<PendingEvents> pending_;
    bool writing_{}, building_{};
    std::vector<CommunicationEventId> ids_;
    std::map<CommunicationEventId, EventEditor> editors_;
    std::map<CommunicationEventId, QList<Message>> history_;
    std::vector<QLabel*> values_, checks_;
    QTableWidget* table_{};
    QTabBar* tabs_{};
    QScrollArea* scroll_{};
    QWidget *messages_{}, *footer_{};
    QLabel *error_{}, *status_{};
    QCheckBox* hex_{};
    QPlainTextEdit* observation_{};
    QAction *advanced_add_{}, *advanced_edit_{};
    QPushButton *add_{}, *clear_{}, *open_{}, *arm_{}, *stop_{};
};
} // namespace

QWidget* make_communication_events_page(QWidget* parent, ControlGraphModel& model, ControlScene& scene,
    RunController& controller, bool editable, std::optional<core::ResourceId> selected_device, std::function<void()> start)
{
    return new EventsPage(parent, model, scene, controller, editable, selected_device, std::move(start));
}
} // namespace visionpro::ui
