#include <visionpro/core/communication_adapter.hpp>
#include "communication_signal_editor.hpp"
#include "binary_editor.hpp"
#include "background_result.hpp"
#include "camera_editor.hpp"
#include "control_scene.hpp"
#include "run_controller.hpp"
#include <visionpro/core/id_factory.hpp>
#include <visionpro/core/text.hpp>
#include <visionpro/infrastructure/communication_signal_validation.hpp>
#include <visionpro/infrastructure/communication_output.hpp>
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
#include <QRegularExpressionValidator>
#include <QSpinBox>
#include <QTableWidget>
#include <QVBoxLayout>
#include <algorithm>
#include <array>

namespace visionpro::ui {
namespace {
using namespace core;
using namespace workflow;
using namespace infrastructure;
using Bytes = std::vector<std::uint8_t>;
QString tr(const char* s) { return QObject::tr(s); }
QString txt(const std::string& s) { return QString::fromStdString(s); }
template<class Id> QString key(Id id) { return txt(id.to_string()); }
enum Condition { Loaded, Busy, Idle, Connected, Disconnected, Heartbeat };
constexpr std::array<const char*,6> labels{"方案加载成功","流程变为忙碌","流程恢复空闲","相机连接","相机掉线","周期心跳"};
Condition condition(const CommunicationSignalRule& rule)
{
    if (auto* f = std::get_if<WorkflowStateSignal>(&rule.source)) { return f->state == WorkflowSignalState::Busy ? Busy : Idle; }
    if (auto* c = std::get_if<CameraStateSignal>(&rule.source)) { return c->state == CameraSignalState::Connected ? Connected : Disconnected; }
    return std::holds_alternative<HeartbeatSignal>(rule.source) ? Heartbeat : Loaded;
}
QLineEdit* number_field(QDialog& dialog, const char* name)
{
    auto* edit = new QLineEdit(&dialog);
    edit->setObjectName(name);
    edit->setValidator(new QRegularExpressionValidator(QRegularExpression("[0-9]{1,10}"),edit));
    return edit;
}
std::optional<CommunicationSignalRule> edit_rule(QWidget* owner,const Solution& draft,SignalView view,
    std::optional<ResourceId> selected,const CommunicationSignalRule* prior)
{
    const bool beat = view == SignalView::Heartbeats;
    QDialog dialog(owner);
    dialog.setObjectName("communicationSignalEditor");
    dialog.setWindowTitle(beat ? tr("配置心跳") : tr("配置状态通知"));
    auto* form = new QFormLayout(&dialog);
    auto* name = new QLineEdit(prior ? txt(prior->name) : (beat ? tr("设备心跳") : tr("状态通知")),&dialog);
    name->setObjectName("signalName");
    form->addRow(tr("名称"),name);
    auto* enabled = new QCheckBox(tr("启用此规则"),&dialog);
    enabled->setObjectName("signalEnabled");
    enabled->setChecked(prior && prior->enabled);
    form->addRow(enabled);
    auto* trigger = new QComboBox(&dialog);
    trigger->setObjectName("signalCondition");
    if (beat) { trigger->addItem(tr(labels[Heartbeat]),int(Heartbeat)); }
    else { for (int i=Loaded;i<=Disconnected;++i) { trigger->addItem(tr(labels[i]),i); } }
    if (prior) { trigger->setCurrentIndex(trigger->findData(int(condition(*prior)))); }
    form->addRow(tr("何时发送"),trigger);
    auto* flow = new QComboBox(&dialog);
    flow->setObjectName("signalWorkflow");
    for (const auto& f : draft.workflows) { flow->addItem(txt(f.name),key(f.id)); }
    form->addRow(tr("来源流程"),flow);
    auto* camera = new QComboBox(&dialog);
    camera->setObjectName("signalCamera");
    for (const auto& r : draft.resources) { if (is_camera_device(r)) { camera->addItem(txt(r.name),key(r.id)); } }
    form->addRow(tr("来源相机"),camera);
    auto* duration = number_field(dialog,"signalDurationMs");
    duration->setText(beat ? "1000" : "0");
    form->addRow(beat ? tr("心跳间隔（ms）") : tr("加载后延迟（ms）"),duration);
    auto* wire = number_field(dialog,"signalWireId");
    wire->setPlaceholderText(tr("填写对端识别的十进制编号，可为 0"));
    wire->setToolTip(tr("沿用海康原报文时，流程填原流程显示编号减 9999，相机填原相机管理中的数字 ID。"));
    form->addRow(tr("报文数字 ID"),wire);
    auto* devices = new QComboBox(&dialog);
    devices->setObjectName("signalDevice");
    std::vector<const ResourceDefinition*> choices;
    for (const auto& r : draft.resources) {
        const auto* d = std::get_if<DeviceResource>(&r.location);
        if (!d || !is_communication_adapter(d->adapter)) { continue; }
        choices.push_back(&r);
        devices->addItem(txt(r.name) + (" · "+QString::fromUtf8(d->adapter.text())),key(r.id));
    }
    if (prior || selected) {
        const int i = devices->findData(key(prior ? prior->device : *selected));
        if (i >= 0 || prior) { devices->setCurrentIndex(i); }
    }
    form->addRow(tr("目标通信设备"),devices);
    auto* addresses = new QComboBox(&dialog);
    addresses->setObjectName("signalPlcAddress");
    form->addRow(tr("PLC 写地址"),addresses);
    auto make_bytes = [&](const char* id,const char* label) {
        auto* box = new QPlainTextEdit(&dialog);
        box->setObjectName(id);
        box->setMaximumHeight(54);
        box->setPlaceholderText(tr("十六进制字节，例如 41 00 FF"));
        form->addRow(tr(label),box);
        return box;
    };
    auto* bytes = make_bytes("signalBytes","正文（十六进制）");
    auto* sep = make_bytes("signalSeparator","正文与数字 ID 的分隔符");
    auto* ending = new QComboBox(&dialog);
    ending->setObjectName("signalTerminatorMode");
    ending->addItems({tr("无"),tr("CR · 回车"),tr("LF · 换行"),tr("CRLF · 回车换行"),tr("自定义字节")});
    form->addRow(tr("结束符"),ending);
    const std::array<Bytes,4> endings{{{}, {13}, {10}, {13,10}}};
    auto* end = make_bytes("signalTerminator","自定义结束符（十六进制）");
    auto* value = new QSpinBox(&dialog);
    value->setObjectName("signalPlcValue");
    value->setRange(0,65535);
    form->addRow(tr("写入值"),value);
    auto* alternate = new QCheckBox(tr("交替发送两组内容"),&dialog);
    alternate->setObjectName("signalAlternate");
    form->addRow(alternate);
    auto* next_bytes = make_bytes("signalAlternateBytes","第二组正文（十六进制）");
    auto* next_value = new QSpinBox(&dialog);
    next_value->setRange(0,65535);
    next_value->setObjectName("signalAlternateValue");
    form->addRow(tr("第二组写入值"),next_value);
    auto* typed=new QLineEdit(&dialog);auto* next_typed=new QLineEdit(&dialog);
    form->addRow(tr("按地址类型写入"),typed);form->addRow(tr("第二组类型值"),next_typed);
    if (prior) {
        if (auto* f = std::get_if<WorkflowStateSignal>(&prior->source)) {
            flow->setCurrentIndex(flow->findData(key(f->workflow))); wire->setText(QString::number(f->wire_id));
        } else if (auto* c = std::get_if<CameraStateSignal>(&prior->source)) {
            camera->setCurrentIndex(camera->findData(key(c->camera))); wire->setText(QString::number(c->wire_id));
        } else if (auto* l = std::get_if<SolutionLoadedSignal>(&prior->source)) { duration->setText(QString::number(l->delay_ms)); }
        else { duration->setText(QString::number(std::get<HeartbeatSignal>(prior->source).interval_ms)); }
        if (auto* out = std::get_if<TcpSignalPayload>(&prior->output)) {
            bytes->setPlainText(txt(encode_hex(out->bytes))); sep->setPlainText(txt(encode_hex(out->separator)));
            const auto preset = std::ranges::find(endings,out->terminator);
            ending->setCurrentIndex(static_cast<int>(preset-endings.begin()));
            if (preset==endings.end()) { end->setPlainText(txt(encode_hex(out->terminator))); }
            if (out->alternate) { alternate->setChecked(true); next_bytes->setPlainText(txt(encode_hex(*out->alternate))); }
        } else {
            const auto& plc = std::get<PlcSignalPayload>(prior->output);
            value->setValue(plc.value);
            if(plc.typed_value) typed->setText(txt(*plc.typed_value));
            if(plc.typed_alternate) {alternate->setChecked(true);next_typed->setText(txt(*plc.typed_alternate));}
            if (plc.alternate) { alternate->setChecked(true); next_value->setValue(*plc.alternate); }
        }
    }
    auto device = [&]() -> const ResourceDefinition* {
        return devices->currentIndex()<0 ? nullptr : choices.at(devices->currentIndex());
    };
    auto tcp = [&] { return device() && is_byte_communication_adapter(std::get<DeviceResource>(device()->location).adapter.text()); };
    auto kind = [&] { return Condition(trigger->currentData().toInt()); };
    auto visibility = [&] {
        const auto event = kind();
        const bool wf = event==Busy || event==Idle, cam = event==Connected || event==Disconnected;
        form->setRowVisible(flow,wf); form->setRowVisible(camera,cam);
        form->setRowVisible(duration,beat || event==Loaded);
        form->setRowVisible(wire,tcp() && (wf||cam));
        form->setRowVisible(bytes,tcp()); form->setRowVisible(sep,tcp() && (wf||cam));
        const bool uses_terminator=tcp() && !beat && !cam;
        form->setRowVisible(ending,uses_terminator); form->setRowVisible(end,uses_terminator && ending->currentIndex()==4);
        const bool by_type=addresses->currentData(Qt::UserRole+1).toBool();
        form->setRowVisible(addresses,!tcp()); form->setRowVisible(value,!tcp()&&!by_type);
        form->setRowVisible(typed,!tcp()&&by_type);
        form->setRowVisible(next_typed,beat && !tcp() && by_type && alternate->isChecked());
        form->setRowVisible(alternate,beat);
        form->setRowVisible(next_bytes,beat && tcp() && alternate->isChecked());
        form->setRowVisible(next_value,beat && !tcp() && !by_type && alternate->isChecked());
    };
    auto change_device = [&] {
        addresses->clear();
        if (device() && !tcp()) {
            auto parsed = communication_endpoint(*device());
            if (const auto* endpoint = std::get_if<CommunicationEndpoint>(&parsed); endpoint && endpoint->addresses) {
                for (const auto& a : *endpoint->addresses) { if (a.function!=PlcFunction::ReadHolding) {
                    addresses->addItem(tr("%1 · 寄存器 %2").arg(txt(a.name)).arg(a.address),key(a.id));
                    addresses->setItemData(addresses->count()-1,a.function==PlcFunction::WriteMultiple || a.value_type!=PlcValueType::UInt16,Qt::UserRole+1);
                } }
            }
        }
        visibility();
    };
    QObject::connect(devices,&QComboBox::currentIndexChanged,&dialog,change_device);
    QObject::connect(addresses,&QComboBox::currentIndexChanged,&dialog,visibility);
    QObject::connect(trigger,&QComboBox::currentIndexChanged,&dialog,visibility);
    QObject::connect(alternate,&QCheckBox::toggled,&dialog,visibility);
    QObject::connect(ending,&QComboBox::currentIndexChanged,&dialog,visibility);
    change_device();
    if (prior) { if (auto* plc = std::get_if<PlcSignalPayload>(&prior->output)) {
        addresses->setCurrentIndex(addresses->findData(key(plc->address)));
    } }
    auto* error = new QLabel(&dialog);
    error->setObjectName("signalError");
    error->setTextFormat(Qt::PlainText);
    error->setWordWrap(true);
    form->addRow(error);
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok|QDialogButtonBox::Cancel,&dialog);
    form->addRow(buttons);
    std::optional<CommunicationSignalRule> result;
    QObject::connect(buttons,&QDialogButtonBox::rejected,&dialog,&QDialog::reject);
    QObject::connect(buttons,&QDialogButtonBox::accepted,&dialog,[&] {
        if (!device()) { error->setText(tr("请添加并选择目标通信设备。")); return; }
        const auto rule_id = prior ? Result<CommunicationSignalId>{prior->id} : IdFactory::generate<CommunicationSignalId>();
        if (auto* issue = std::get_if<Diagnostic>(&rule_id)) { error->setText(txt(issue->message)); return; }
        CommunicationSignalRule rule{std::get<CommunicationSignalId>(rule_id),name->text().trimmed().toStdString(),enabled->isChecked(),
            device()->id,SolutionLoadedSignal{},TcpSignalPayload{}};
        const auto event = kind();
        bool ok{};
        if (event==Heartbeat || event==Loaded) {
            const auto ms = duration->text().toUInt(&ok);
            if (!ok || (beat && !ms)) {
                error->setText(beat ? tr("心跳间隔须在 1～4294967295 ms 之间。") : tr("加载后延迟须在 0～4294967295 ms 之间。"));
                return;
            }
            if (beat) { rule.source = HeartbeatSignal{ms}; } else { rule.source = SolutionLoadedSignal{ms}; }
        } else {
            const auto number = wire->text().toUInt(&ok);
            if (!ok && tcp()) { error->setText(tr("请填写对端识别的报文数字 ID（0～4294967295）。")); return; }
            if (event==Busy || event==Idle) {
                auto f = IdFactory::parse<WorkflowId>(flow->currentData().toString().toStdString());
                if (auto* id = std::get_if<WorkflowId>(&f)) { rule.source = WorkflowStateSignal{event==Busy ? WorkflowSignalState::Busy : WorkflowSignalState::Idle,*id,number}; }
                else { error->setText(tr("请选择来源流程。")); return; }
            } else {
                auto c = IdFactory::parse<ResourceId>(camera->currentData().toString().toStdString());
                if (auto* id = std::get_if<ResourceId>(&c)) { rule.source = CameraStateSignal{event==Connected ? CameraSignalState::Connected : CameraSignalState::Disconnected,*id,number}; }
                else { error->setText(tr("请选择来源相机。")); return; }
            }
        }
        if (tcp()) {
            TcpSignalPayload out;
            auto parse = [&](QPlainTextEdit* edit,Bytes& target) {
                auto r = parse_hex_bytes(edit->toPlainText());
                if (auto* err = std::get_if<Diagnostic>(&r)) { error->setText(txt(err->message)); return false; }
                target = std::get<Bytes>(std::move(r)); return true;
            };
            if (!parse(bytes,out.bytes) || (!beat && event!=Loaded && !parse(sep,out.separator))) { return; }
            if (!beat && event!=Connected && event!=Disconnected) {
                if (ending->currentIndex()<4) { out.terminator=endings.at(ending->currentIndex()); }
                else if (!parse(end,out.terminator)) { return; }
                else if (out.terminator.empty()) { error->setText(tr("请选择「无」或填写自定义结束符字节。")); return; }
            }
            if (beat && alternate->isChecked() && !parse(next_bytes,out.alternate.emplace())) { return; }
            rule.output = std::move(out);
        } else {
            auto a = IdFactory::parse<PlcAddressId>(addresses->currentData().toString().toStdString());
            if (auto* id = std::get_if<PlcAddressId>(&a)) {
                rule.output = PlcSignalPayload{*id,static_cast<std::uint16_t>(value->value()),
                    beat && alternate->isChecked() && !addresses->currentData(Qt::UserRole+1).toBool() ? std::optional<std::uint16_t>(next_value->value()) : std::nullopt};
                if(addresses->currentData(Qt::UserRole+1).toBool()) {
                    auto& plc=std::get<PlcSignalPayload>(rule.output);plc.typed_value=typed->text().toStdString();
                    if(beat && alternate->isChecked()) plc.typed_alternate=next_typed->text().toStdString();
                }
            } else { error->setText(tr("请在目标设备的地址表选择一个可写项。")); return; }
        }
        const auto checked = validate_communication_signal(draft,rule);
        if (auto* issue = std::get_if<Diagnostic>(&checked)) { error->setText(txt(issue->message)); return; }
        result = std::move(rule); dialog.accept();
    });
    dialog.resize(590,dialog.sizeHint().height());
    dialog.exec();
    return result;
}
}

void edit_communication_signals(QWidget* parent,ControlGraphModel& model,ControlScene& scene,RunController& controller,
    SignalView view,bool writable,std::optional<ResourceId> selected)
{
    const bool beat = view == SignalView::Heartbeats;
    QDialog dialog(parent);
    dialog.setObjectName(beat ? "communicationHeartbeatsDialog" : "communicationNotificationsDialog");
    dialog.setWindowTitle(beat ? tr("通信管理 · 心跳管理") : tr("通信管理 · 状态通知"));
    auto* layout = new QVBoxLayout(&dialog);
    auto* help = new QLabel(beat ? tr("启用规则后，正式运行或保存后重新打开方案，设备连接时开始按间隔发送。查看、编辑和刷新都不会试发心跳。") :
        tr("通知由文件成功打开、指定流程忙闲或指定相机连接状态的变化引起。要测试加载通知，请先保存规则，再重新打开方案。"),&dialog);
    help->setWordWrap(true);
    layout->addWidget(help);
    auto* rules = new QTableWidget(0,4,&dialog);
    rules->setObjectName("communicationSignalList");
    rules->setHorizontalHeaderLabels({tr("名称"),tr("启用"),tr("发送条件"),tr("目标与内容")});
    rules->horizontalHeader()->setSectionResizeMode(QHeaderView::ResizeToContents);
    rules->horizontalHeader()->setStretchLastSection(true);
    rules->setSelectionBehavior(QAbstractItemView::SelectRows);
    rules->setSelectionMode(QAbstractItemView::SingleSelection);
    rules->setEditTriggers(QAbstractItemView::NoEditTriggers);
    rules->verticalHeader()->hide();
    layout->addWidget(rules,1);
    auto* status = new QLabel(&dialog);
    status->setTextFormat(Qt::PlainText);
    status->setWordWrap(true);
    status->setObjectName("communicationOutputStatus");
    layout->addWidget(status);
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Close,&dialog);
    auto add_button = [&](const char* text,const char* id) {
        auto* b = buttons->addButton(tr(text),QDialogButtonBox::ActionRole); b->setObjectName(id); return b;
    };
    auto* add = add_button("添加…","addCommunicationSignal");
    auto* edit = add_button("编辑…","editCommunicationSignal");
    auto* remove = add_button("移除","removeCommunicationSignal");
    auto* refresh = add_button("刷新统计","refreshCommunicationOutput");
    layout->addWidget(buttons);
    std::uint64_t status_generation{};
    auto show_status = [&] {
        const auto generation = ++status_generation;
        if (const auto manager = controller.existing_device_manager()) {
            on_worker(&dialog,[manager]() -> Result<CommunicationOutputStatus> { return manager->output_status(); },
                [&,manager,generation](Result<CommunicationOutputStatus> result) {
                    if (generation!=status_generation || controller.existing_device_manager()!=manager) { return; }
                    if (const auto* failure=std::get_if<Diagnostic>(&result)) { status->setText(txt(failure->message)); return; }
                    const auto& totals=std::get<CommunicationOutputStatus>(result);
                    auto summary = tr("本次会话的状态通知与心跳共发送 %1 次，失败 %2 次，跳过 %3 次。").arg(totals.sent).arg(totals.failed).arg(totals.skipped);
                    if (totals.last_error) { summary += tr(" 最近诊断 · ") + txt(totals.last_error->message); }
                    status->setText(summary);
                });
        } else { status->setText(tr("尚无活动设备会话。")); }
    };
    add->setEnabled(writable);
    std::vector<CommunicationSignalId> ids;
    auto selection = [&] {
        edit->setEnabled(writable && rules->currentRow()>=0);
        remove->setEnabled(edit->isEnabled());
    };
    QObject::connect(rules,&QTableWidget::currentCellChanged,&dialog,selection);
    auto rebuild = [&](std::optional<CommunicationSignalId> focus) {
        rules->setRowCount(0);
        ids.clear();
        const auto& draft = model.draft();
        auto resource_name = [&](ResourceId id) {
            const auto r = std::ranges::find(draft.resources,id,&ResourceDefinition::id);
            return r==draft.resources.end() ? tr("设备已移除") : txt(r->name);
        };
        for (const auto& rule : draft.communication_signals) {
            const auto k = condition(rule);
            if ((k==Heartbeat)!=beat) { continue; }
            ids.push_back(rule.id);
            QString what = tr(labels[k]);
            if (auto* h = std::get_if<HeartbeatSignal>(&rule.source)) { what += tr(" · 每 %1 ms").arg(h->interval_ms); }
            if (auto* load = std::get_if<SolutionLoadedSignal>(&rule.source)) { what += tr(" · 延迟 %1 ms").arg(load->delay_ms); }
            if (auto* f = std::get_if<WorkflowStateSignal>(&rule.source)) {
                const auto* wf = find_workflow(draft,f->workflow);
                what += QStringLiteral(" · ") + (wf ? txt(wf->name) : tr("流程已移除"));
                if (std::holds_alternative<TcpSignalPayload>(rule.output)) { what += tr(" · 报文 ID %1").arg(f->wire_id); }
            }
            if (auto* c = std::get_if<CameraStateSignal>(&rule.source)) {
                what += QStringLiteral(" · ") + resource_name(c->camera);
                if (std::holds_alternative<TcpSignalPayload>(rule.output)) { what += tr(" · 报文 ID %1").arg(c->wire_id); }
            }
            QString out = resource_name(rule.device);
            if (auto* bytes = std::get_if<TcpSignalPayload>(&rule.output)) {
                out += QStringLiteral(" · ") + binary_summary(bytes->bytes);
                if (bytes->alternate) { out += QStringLiteral(" / ") + binary_summary(*bytes->alternate); }
            } else {
                const auto& plc = std::get<PlcSignalPayload>(rule.output);
                auto r = std::ranges::find(draft.resources,rule.device,&ResourceDefinition::id);
                if (r!=draft.resources.end()) {
                    auto parsed = communication_endpoint(*r);
                    if (auto* endpoint = std::get_if<CommunicationEndpoint>(&parsed); endpoint && endpoint->addresses) {
                        auto a = std::ranges::find(*endpoint->addresses,plc.address,&PlcAddressItem::id);
                        if (a!=endpoint->addresses->end()) { out += QStringLiteral(" / ") + txt(a->name); }
                    }
                }
                out += tr(" · 写入 %1").arg(plc.typed_value?txt(*plc.typed_value):QString::number(plc.value));
                if(plc.typed_alternate) out+=QStringLiteral(" / ")+txt(*plc.typed_alternate);
                if (plc.alternate) { out += QStringLiteral(" / ") + QString::number(*plc.alternate); }
            }
            const auto row = rules->rowCount(); rules->insertRow(row);
            const QStringList cols{txt(rule.name),rule.enabled ? tr("是") : tr("否"),what,out};
            for (int c=0;c<cols.size();++c) {
                auto* cell = new QTableWidgetItem(cols[c]); cell->setToolTip(c?cols[c]:key(rule.id)); rules->setItem(row,c,cell);
            }
            if (focus==rule.id) { rules->setCurrentCell(row,0); }
        }
        selection(); show_status();
    };
    auto change = [&](bool create) {
        const auto draft = model.draft();
        const auto row = rules->currentRow();
        if (!create && (row<0 || std::size_t(row)>=ids.size())) { return; }
        const auto before = create ? draft.communication_signals.end() : std::ranges::find(draft.communication_signals,ids[row],&CommunicationSignalRule::id);
        if (!create && before==draft.communication_signals.end()) { return; }
        auto configured = edit_rule(&dialog,draft,view,selected,create?nullptr:&*before);
        if (!configured) { return; }
        if (scene.edit_draft(beat ? tr("编辑心跳") : tr("编辑状态通知"),[&](Solution& s)->Result<std::monostate> {
            auto old = std::ranges::find(s.communication_signals,configured->id,&CommunicationSignalRule::id);
            if (!create && (old==s.communication_signals.end() || *old!=*before)) { return Diagnostic{ErrorCode::InvalidResource,Severity::Error,{},"规则已更改，请重新编辑。"}; }
            auto valid = validate_communication_signal(s,*configured);
            if (std::holds_alternative<Diagnostic>(valid)) { return valid; }
            if (create) { s.communication_signals.push_back(*configured); } else { *old=*configured; }
            return std::monostate{};
        })) { rebuild(configured->id); }
    };
    QObject::connect(add,&QPushButton::clicked,&dialog,[&]{ change(true); });
    QObject::connect(edit,&QPushButton::clicked,&dialog,[&]{ change(false); });
    QObject::connect(remove,&QPushButton::clicked,&dialog,[&]{
        const auto n=rules->currentRow(); if(n<0 || std::size_t(n)>=ids.size()) { return; }
        const auto id=ids[n];
        if (scene.edit_draft(beat?tr("移除心跳"):tr("移除状态通知"),[&](Solution& s)->Result<std::monostate>{
            std::erase_if(s.communication_signals,[&](const auto& r){return r.id==id;}); return std::monostate{};
        })) { rebuild({}); }
    });
    QObject::connect(refresh,&QPushButton::clicked,&dialog,show_status);
    QObject::connect(buttons,&QDialogButtonBox::rejected,&dialog,&QDialog::reject);
    rebuild({});
    dialog.resize(760,380);
    dialog.exec();
}
} // namespace visionpro::ui
