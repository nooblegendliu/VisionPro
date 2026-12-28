#include <visionpro/core/communication_adapter.hpp>
#include "communication_signal_editor.hpp"
#include "communication_workspace.hpp"
#include "binary_editor.hpp"
#include "background_result.hpp"
#include <visionpro/workflow/model.hpp>
#include "control_scene.hpp"
#include "prototype_icons.hpp"
#include "run_controller.hpp"
#include <visionpro/core/id_factory.hpp>
#include <visionpro/core/text.hpp>
#include <visionpro/infrastructure/communication_signal_validation.hpp>
#include <visionpro/infrastructure/communication_output.hpp>
#include <QAction>
#include <QByteArrayView>
#include <QCheckBox>
#include <QComboBox>
#include <QCompleter>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDoubleSpinBox>
#include <QEvent>
#include <QFormLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QLocale>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QRegularExpressionValidator>
#include <QScopedValueRollback>
#include <QScrollArea>
#include <QScreen>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QStringDecoder>
#include <QTableWidget>
#include <QTextDocument>
#include <QToolButton>
#include <QToolTip>
#include <QVBoxLayout>
#include <algorithm>
#include <array>
#include <cmath>
#include <limits>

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

QByteArrayView byte_view(const Bytes& data)
{
    return {reinterpret_cast<const char*>(data.data()), qsizetype(data.size())};
}

std::optional<QString> signal_text(QByteArrayView bytes)
{
    if (!bytes.isValidUtf8()) return {};
    QStringDecoder decode(QStringDecoder::Utf8, QStringDecoder::Flag::Stateless | QStringDecoder::Flag::ConvertInitialBom);
    QString text = decode(bytes);
    if (decode.hasError()) return {};
    text.replace(u'\\', QStringLiteral("\\\\")).replace(u'\r', QStringLiteral("\\r"))
        .replace(u'\n', QStringLiteral("\\n")).replace(u'\t', QStringLiteral("\\t")).replace(u'\0', QStringLiteral("\\0"));
    return text;
}

Result<Bytes> signal_bytes(const QString& input, bool text_mode)
{
    if (!text_mode) {
        auto parsed = parse_hex_bytes(input);
        if (auto* issue = std::get_if<Diagnostic>(&parsed)) issue->message = "请按每字节两位填写十六进制内容，例如 41 00 FF。";
        return parsed;
    }
    QString text;
    bool escaped = false;
    for (const QChar ch : input) {
        if (!escaped) {
            if (ch == u'\\') escaped = true;
            else text += ch;
            continue;
        }
        if (ch == u'\\') text += u'\\';
        else if (ch == u'r') text += u'\r';
        else if (ch == u'n') text += u'\n';
        else if (ch == u't') text += u'\t';
        else if (ch == u'0') text += u'\0';
        else return Diagnostic{ErrorCode::InvalidValue, Severity::Error, {}, "文本仅支持 \\\\、\\r、\\n、\\t、\\0 转义。"};
        escaped = false;
    }
    if (escaped) return Diagnostic{ErrorCode::InvalidValue, Severity::Error, {}, "末尾转义不完整，输入反斜杠请写 \\\\。"};
    const auto bytes = text.toUtf8();
    return Bytes(bytes.begin(), bytes.end());
}

std::optional<CommunicationSignalRule> edit_rule(QWidget* owner,const Solution& draft,SignalView view,
    std::optional<ResourceId> selected,const CommunicationSignalRule* prior)
{
    const bool beat = view == SignalView::Heartbeats;
    QDialog dialog(owner);
    dialog.setObjectName("communicationSignalEditor");
    auto* frame = new QVBoxLayout(&dialog);
    frame->setContentsMargins(0, 0, 0, 0);
    frame->setSpacing(0);
    add_communication_title(dialog, *frame, beat ? tr("配置心跳") : tr("配置响应"));
    auto* scroll = new QScrollArea(&dialog);
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setWidgetResizable(true);
    scroll->setBackgroundRole(QPalette::Window);
    auto* body = new QWidget;
    auto* form = new QFormLayout(body);
    form->setContentsMargins(20, 16, 20, 12);
    form->setHorizontalSpacing(18);
    form->setVerticalSpacing(8);
    form->setLabelAlignment(Qt::AlignLeft | Qt::AlignVCenter);
    form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
    scroll->setWidget(body);
    frame->addWidget(scroll, 1);
    auto* name = new QLineEdit(prior ? txt(prior->name) : (beat ? tr("设备心跳") : tr("状态通知")),&dialog);
    name->setObjectName("signalName");
    form->addRow(tr("名称"),name);
    auto* enabled = new QCheckBox(&dialog);
    enabled->setObjectName("signalEnabled");
    enabled->setProperty("commSwitch", true);
    enabled->setAccessibleName(tr("启用此规则"));
    enabled->setChecked(prior && prior->enabled);
    form->addRow(tr("启用/关闭"), enabled);
    auto* trigger = new QComboBox(&dialog);
    trigger->setObjectName("signalCondition");
    if (beat) { trigger->addItem(tr(labels[Heartbeat]),int(Heartbeat)); }
    else { for (int i=Loaded;i<=Disconnected;++i) { trigger->addItem(tr(labels[i]),i); } }
    if (prior) { trigger->setCurrentIndex(trigger->findData(int(condition(*prior)))); }
    form->addRow(tr("响应条件"),trigger);
    auto* flow = new QComboBox(&dialog);
    flow->setObjectName("signalWorkflow");
    for (const auto& f : draft.workflows) { flow->addItem(txt(f.name),key(f.id)); }
    form->addRow(tr("来源流程"),flow);
    auto* camera = new QComboBox(&dialog);
    camera->setObjectName("signalCamera");
    for (const auto& r : draft.resources) {
        if (is_camera_resource(r)) { camera->addItem(txt(camera_display_name(draft, r)), key(r.id)); }
    }
    form->addRow(tr("来源相机"),camera);
    auto* duration = number_field(dialog,"signalDurationMs");
    duration->setText(beat ? "1000" : "0");
    form->addRow(beat ? tr("时间间隔(ms)") : tr("加载后延迟(ms)"),duration);
    auto* wire = number_field(dialog,"signalWireId");
    wire->setPlaceholderText(tr("填写对端识别的十进制编号，可为 0"));
    wire->setToolTip(tr("沿用海康原报文时，流程填原流程显示编号减 9999。"));
    form->addRow(tr("报文数字 ID"),wire);
    auto* devices = new QComboBox(&dialog);
    devices->setObjectName("signalDevice");
    std::vector<const ResourceDefinition*> choices;
    for (const auto& r : draft.resources) {
        const auto* d = std::get_if<DeviceResource>(&r.location);
        if (!d || !is_communication_adapter(d->adapter)) { continue; }
        choices.push_back(&r);
        devices->addItem(tr("%1 %2").arg(devices->count() + 1).arg(txt(r.name)),key(r.id));
        devices->setItemData(devices->count()-1, QString::fromUtf8(d->adapter.text()), Qt::ToolTipRole);
    }
    if (prior || selected) {
        const int i = devices->findData(key(prior ? prior->device : *selected));
        if (i >= 0 || prior) { devices->setCurrentIndex(i); }
    }
    form->addRow(tr("通信设备"),devices);
    auto* addresses = new QComboBox(&dialog);
    addresses->setObjectName("signalPlcAddress");
    form->addRow(tr("寄存器地址"),addresses);
    auto* encoding = new QComboBox(&dialog);
    encoding->setObjectName("signalEncoding");
    encoding->addItems({tr("十六进制 (HEX)"), tr("UTF-8 文本")});
    form->addRow(tr("输入格式"), encoding);
    auto make_bytes = [&](const char* id,const char* label) {
        auto* box = new QPlainTextEdit(&dialog);
        box->setObjectName(id);
        box->setAccessibleName(tr(label));
        box->setTabChangesFocus(true);
        box->setMaximumHeight(54);
        box->setStyleSheet("QPlainTextEdit { background:white; color:#282c32; border:1px solid #c9cdd3;"
                           " border-radius:2px; padding:1px 3px; } QPlainTextEdit:focus { border-color:#ea750b; }");
        box->setPlaceholderText(tr("十六进制字节，例如 41 00 FF"));
        form->addRow(tr(label),box);
        return box;
    };
    auto* bytes = make_bytes("signalBytes",beat ? "发送内容" : "触发字符");
    auto* sep = make_bytes("signalSeparator","分隔符");
    auto* ending = new QComboBox(&dialog);
    ending->setObjectName("signalTerminatorMode");
    ending->addItems({tr("无"),tr("CR · 回车"),tr("LF · 换行"),tr("CRLF · 回车换行"),tr("自定义字节")});
    form->addRow(tr("结束符"),ending);
    const std::array<Bytes,4> endings{{{}, {13}, {10}, {13,10}}};
    auto* end = make_bytes("signalTerminator","自定义结束符");
    auto* value = new QSpinBox(&dialog);
    value->setObjectName("signalPlcValue");
    value->setRange(0,65535);
    form->addRow(tr("写入值"),value);
    auto* alternate = new QCheckBox(&dialog);
    alternate->setObjectName("signalAlternate");
    alternate->setProperty("commSwitch", true);
    alternate->setAccessibleName(tr("交替发送两组内容"));
    form->addRow(tr("交替发送两组内容"), alternate);
    auto* next_bytes = make_bytes("signalAlternateBytes","第二组发送内容");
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
            camera->setCurrentIndex(camera->findData(key(c->camera)));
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
        form->setRowVisible(trigger, !beat);
        form->setRowVisible(flow,wf); form->setRowVisible(camera,cam);
        form->setRowVisible(duration,beat || event==Loaded);
        form->setRowVisible(wire,tcp() && wf);
        form->setRowVisible(encoding,tcp());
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
    error->setContentsMargins(20, 0, 20, 6);
    error->setStyleSheet("color:#b63c1e;");
    frame->addWidget(error);
    QObject::connect(encoding, &QComboBox::currentIndexChanged, &dialog, [&](int index) {
        const bool to_text = index == 1;
        const std::array fields{bytes, sep, end, next_bytes};
        std::array<QString, fields.size()> converted;
        // Convert all draft fields atomically, including any temporarily hidden by the condition.
        for (std::size_t i = 0; i < fields.size(); ++i) {
            const auto parsed = signal_bytes(fields[i]->toPlainText(), !to_text);
            QString reason;
            if (const auto* issue = std::get_if<Diagnostic>(&parsed)) {
                reason = txt(issue->message);
            } else {
                const auto& raw = std::get<Bytes>(parsed);
                if (to_text) {
                    const auto text = signal_text(byte_view(raw));
                    // Qt normalizes some Unicode separators. Never replace the original bytes on a lossy conversion.
                    QTextDocument probe;
                    if (text) probe.setPlainText(*text);
                    if (!text || probe.toPlainText() != *text) reason = tr("无法无损转换为 UTF-8 文本，请继续使用 HEX。");
                    else converted[i] = *text;
                } else {
                    converted[i] = QString::fromLatin1(byte_view(raw).toByteArray().toHex(' ').toUpper());
                }
            }
            if (!reason.isEmpty()) {
                const QSignalBlocker block(encoding);
                encoding->setCurrentIndex(to_text ? 0 : 1);
                error->setText(tr("%1 · %2").arg(fields[i]->accessibleName(), reason));
                return;
            }
        }
        error->clear();
        for (std::size_t i = 0; i < fields.size(); ++i) {
            fields[i]->setPlainText(converted[i]);
            fields[i]->setPlaceholderText(to_text ? tr("UTF-8 文本，支持 \\\\、\\r、\\n、\\t、\\0 转义") : tr("十六进制字节，例如 41 00 FF"));
        }
    });
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok|QDialogButtonBox::Cancel,&dialog);
    buttons->button(QDialogButtonBox::Ok)->setText(tr("确定"));
    buttons->button(QDialogButtonBox::Cancel)->setText(tr("取消"));
    add_communication_footer(*frame, buttons);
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
            if (event==Busy || event==Idle) {
                const auto number = wire->text().toUInt(&ok);
                if (!ok && tcp()) { error->setText(tr("请填写对端识别的报文数字 ID（0～4294967295）。")); return; }
                auto f = IdFactory::parse<WorkflowId>(flow->currentData().toString().toStdString());
                if (auto* id = std::get_if<WorkflowId>(&f)) { rule.source = WorkflowStateSignal{event==Busy ? WorkflowSignalState::Busy : WorkflowSignalState::Idle,*id,number}; }
                else { error->setText(tr("请选择来源流程。")); return; }
            } else {
                auto c = IdFactory::parse<ResourceId>(camera->currentData().toString().toStdString());
                if (auto* id = std::get_if<ResourceId>(&c)) { rule.source = CameraStateSignal{event==Connected ? CameraSignalState::Connected : CameraSignalState::Disconnected,*id}; }
                else { error->setText(tr("请选择来源相机。")); return; }
            }
        }
        if (tcp()) {
            TcpSignalPayload out;
            auto parse = [&](QPlainTextEdit* edit,Bytes& target) {
                auto r = signal_bytes(edit->toPlainText(), encoding->currentIndex() == 1);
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
    const int available = dialog.screen() ? dialog.screen()->availableGeometry().height() - 40 : 650;
    dialog.resize(560, std::min(available, beat ? 520 : 622));
    dialog.exec();
    return result;
}

class SignalsPage final : public QWidget {
public:
    SignalsPage(QWidget* parent, ControlGraphModel& model, ControlScene& scene, RunController& controller,
        SignalView view, bool writable, std::optional<ResourceId> selected)
        : QWidget(parent), model_(model), scene_(scene), controller_(controller), view_(view),
          writable_(writable), device_(selected)
    {
        const bool beat = view == SignalView::Heartbeats;
        setObjectName(beat ? "communicationHeartbeatsPage" : "communicationNotificationsPage");
        auto* layout = new QVBoxLayout(this);
        layout->setContentsMargins(12, 12, 12, 12);
        auto* actions = new QHBoxLayout;
        auto* title = new QLabel(beat ? tr("心跳列表") : tr("响应列表"), this);
        title->setProperty("commHeading", true);
        actions->addWidget(title);
        actions->addStretch();
        auto button = [&](const QString& text, const char* name) {
            auto* item = new QPushButton(text, this);
            item->setObjectName(name);
            item->setAutoDefault(false);
            actions->addWidget(item);
            return item;
        };
        add_ = button(beat ? tr("添加心跳") : tr("添加响应"), "addCommunicationSignal");
        add_->setIcon(prototype_icon("Plus", QColor("#46535e")));
        add_->setIconSize({15, 15});
        edit_ = button(tr("编辑…"), "editCommunicationSignal");
        toggle_ = button(tr("启用"), "toggleCommunicationSignal");
        remove_ = button(tr("移除"), "removeCommunicationSignal");
        layout->addLayout(actions);

        auto* help = new QLabel(beat ?
            tr("规则生效后，已连接的设备按间隔发送。单数据重复发送相同内容，多数据交替发送两组内容。") :
            tr("方案加载成功、流程忙闲切换或相机连接状态变化时发送通知。验证加载响应时，请保存并重新打开方案。"), this);
        help->setWordWrap(true);
        help->setProperty("commMuted", true);
        layout->addWidget(help);
        table_ = new QTableWidget(0, 6, this);
        table_->setObjectName("communicationSignalList");
        table_->setAccessibleName(title->text());
        table_->setHorizontalHeaderLabels({tr("名称"), tr("设备 / 地址"), beat ? tr("心跳类型") : tr("响应条件"),
            beat ? tr("时间间隔(ms)") : tr("来源 / 延迟"), tr("发送内容"), tr("启用/关闭")});
        auto* header = table_->horizontalHeader();
        header->setSectionResizeMode(QHeaderView::Stretch);
        for (int col : {2, 5}) header->setSectionResizeMode(col, QHeaderView::ResizeToContents);
        if (beat) header->setSectionResizeMode(3, QHeaderView::ResizeToContents);
        table_->verticalHeader()->hide();
        table_->verticalHeader()->setMinimumSectionSize(34);
        table_->verticalHeader()->setSectionResizeMode(QHeaderView::ResizeToContents);
        table_->setStyleSheet(QStringLiteral(
            "QTableWidget { color:#282c32; background:white; alternate-background-color:#f8f9fa;"
            " border:1px solid #d4d8dd; selection-background-color:#f8ebdc; selection-color:#282c32; }"
            "QTableWidget::item { padding:4px 7px; }"
            "QHeaderView::section { background:#e6e8eb; color:#282c32; border:none;"
            " border-bottom:1px solid #d4d8dd; padding:6px; font-weight:600; }"));
        table_->setSelectionBehavior(QAbstractItemView::SelectRows);
        table_->setSelectionMode(QAbstractItemView::SingleSelection);
        table_->setEditTriggers(QAbstractItemView::NoEditTriggers);
        table_->setShowGrid(false);
        table_->setAlternatingRowColors(true);
        auto* empty_layout = new QVBoxLayout(table_->viewport());
        empty_ = new QLabel(table_->viewport());
        empty_->setAlignment(Qt::AlignCenter);
        empty_->setAttribute(Qt::WA_TransparentForMouseEvents);
        empty_->setWordWrap(true);
        empty_layout->addWidget(empty_);
        layout->addWidget(table_, 1);

        auto* label = new QLabel(beat ? tr("心跳预览") : tr("响应预览"), this);
        label->setProperty("commHeading", true);
        layout->addWidget(label);
        preview_ = new QPlainTextEdit(this);
        preview_->setObjectName("communicationSignalPreview");
        preview_->setAccessibleName(label->text());
        preview_->setReadOnly(true);
        preview_->setTabChangesFocus(true);
        preview_->setMaximumHeight(110);
        preview_->setStyleSheet("QPlainTextEdit { color:#186e63; background:white; border:1px solid #d4d8dd; }");
        preview_->setPlaceholderText(tr("选择规则查看发送内容。预览不会向设备写入数据。"));
        layout->addWidget(preview_);
        auto* footer = new QHBoxLayout;
        status_ = new QLabel(this);
        status_->setTextFormat(Qt::PlainText);
        status_->setWordWrap(true);
        status_->setObjectName("communicationOutputStatus");
        footer->addWidget(status_, 1);
        auto* refresh = new QPushButton(tr("刷新统计"), this);
        refresh->setObjectName("refreshCommunicationOutput");
        footer->addWidget(refresh);
        layout->addLayout(footer);

        connect(add_, &QPushButton::clicked, this, [this] { change(true); });
        connect(edit_, &QPushButton::clicked, this, [this] { change(false); });
        connect(toggle_, &QPushButton::clicked, this, &SignalsPage::toggle);
        connect(remove_, &QPushButton::clicked, this, [this] {
            const auto id = selected_id();
            if (!id) return;
            scene_.edit_draft(view_ == SignalView::Heartbeats ? tr("移除心跳") : tr("移除响应"),
                [id](Solution& draft) -> Result<std::monostate> {
                    std::erase_if(draft.communication_signals, [id](const auto& rule) { return rule.id == id; });
                    return std::monostate{};
                });
        });
        connect(table_, &QTableWidget::cellDoubleClicked, edit_, &QPushButton::click);
        connect(table_, &QTableWidget::currentCellChanged, this, &SignalsPage::show_selection);
        connect(refresh, &QPushButton::clicked, this, &SignalsPage::show_status);
        connect(&model_, &QtNodes::AbstractGraphModel::modelReset, this, &SignalsPage::rebuild);
        rebuild();
    }

private:
    struct Row {
        CommunicationSignalId id;
        bool enabled;
        QString preview;
    };

    void show_status()
    {
        const auto generation = ++status_generation_;
        const auto manager = controller_.existing_device_manager();
        if (!manager) { status_->setText(tr("尚无活动设备会话。")); return; }
        on_worker(this, [manager]() -> Result<CommunicationOutputStatus> { return manager->output_status(); },
            [this, manager, generation](Result<CommunicationOutputStatus> result) {
                if (generation != status_generation_ || controller_.existing_device_manager() != manager) return;
                if (const auto* failure = std::get_if<Diagnostic>(&result)) { status_->setText(txt(failure->message)); return; }
                const auto& totals = std::get<CommunicationOutputStatus>(result);
                auto summary = tr("本次会话的响应与心跳共发送 %1 次，失败 %2 次，跳过 %3 次。")
                    .arg(totals.sent).arg(totals.failed).arg(totals.skipped);
                if (totals.last_error) summary += tr(" 最近诊断 · ") + txt(totals.last_error->message);
                status_->setText(summary);
            });
    }
    std::optional<CommunicationSignalId> selected_id() const
    {
        const auto row = table_->currentRow();
        if (row < 0 || std::size_t(row) >= rows_.size()) return {};
        return rows_[row].id;
    }
    void show_selection()
    {
        const auto row = table_->currentRow();
        const auto selected = selected_id();
        const bool can_edit = writable_ && selected.has_value();
        for (auto* button : {edit_, toggle_, remove_}) button->setEnabled(can_edit);
        toggle_->setText(selected && rows_[row].enabled ? tr("停用") : tr("启用"));
        preview_->setPlainText(selected ? rows_[row].preview : QString{});
    }
    static QString preview_bytes(const Bytes& body)
    {
        const auto size = std::min<std::size_t>(body.size(), 64);
        const auto bytes = byte_view(body).first(qsizetype(size));
        QString text;
        if (const auto decoded = signal_text(bytes)) text = *decoded + QStringLiteral("    ");
        text += QStringLiteral("HEX  ") + QString::fromLatin1(bytes.toByteArray().toHex(' ').toUpper());
        if (size < body.size()) text += tr(" …（共 %1 字节）").arg(body.size());
        return text;
    }
    void rebuild()
    {
        const QSignalBlocker block(table_);
        const auto selected = selected_id();
        const bool beat = view_ == SignalView::Heartbeats;
        int focus = 0;
        table_->setRowCount(0);
        rows_.clear();
        const auto& draft = model_.draft();
        const auto resource_name = [&](ResourceId id) {
            const auto r = std::ranges::find(draft.resources, id, &ResourceDefinition::id);
            return r == draft.resources.end() ? tr("设备已移除") : txt(r->name);
        };
        for (const auto& rule : draft.communication_signals) {
            const auto k = condition(rule);
            if ((k == Heartbeat) != beat) continue;
            QString source, target = resource_name(rule.device);
            std::optional<std::uint32_t> wire_id;
            if (const auto* h = std::get_if<HeartbeatSignal>(&rule.source)) source = QString::number(h->interval_ms);
            if (const auto* load = std::get_if<SolutionLoadedSignal>(&rule.source)) source = tr("延迟 %1 ms").arg(load->delay_ms);
            if (const auto* f = std::get_if<WorkflowStateSignal>(&rule.source)) {
                const auto* wf = find_workflow(draft, f->workflow);
                source = wf ? txt(wf->name) : tr("流程已移除");
                wire_id = f->wire_id;
            }
            if (const auto* c = std::get_if<CameraStateSignal>(&rule.source)) {
                const auto id = resolve_camera_id(draft, c->camera);
                if (const auto* number = std::get_if<CameraId>(&id)) {
                    wire_id = *number;
                    source = txt(camera_display_name(*number, resource_name(c->camera).toStdString()));
                } else { source = txt(std::get<Diagnostic>(id).message); }
            }
            QStringList contents;
            if (const auto* tcp = std::get_if<TcpSignalPayload>(&rule.output)) {
                auto bytes = tcp->bytes;
                if (wire_id) {
                    if (std::holds_alternative<WorkflowStateSignal>(rule.source)) source += tr(" · ID %1").arg(*wire_id);
                    const auto number = std::to_string(*wire_id);
                    bytes.insert(bytes.end(), tcp->separator.begin(), tcp->separator.end());
                    bytes.insert(bytes.end(), number.begin(), number.end());
                }
                bytes.insert(bytes.end(), tcp->terminator.begin(), tcp->terminator.end());
                contents << preview_bytes(bytes);
                if (tcp->alternate) contents << preview_bytes(*tcp->alternate);
            } else {
                const auto& plc = std::get<PlcSignalPayload>(rule.output);
                const auto r = std::ranges::find(draft.resources, rule.device, &ResourceDefinition::id);
                if (r != draft.resources.end()) {
                    const auto parsed = communication_endpoint(*r);
                    if (const auto* endpoint = std::get_if<CommunicationEndpoint>(&parsed); endpoint && endpoint->addresses) {
                        const auto a = std::ranges::find(*endpoint->addresses, plc.address, &PlcAddressItem::id);
                        target += QStringLiteral(" / ") + (a == endpoint->addresses->end() ? tr("地址已移除") : txt(a->name));
                    }
                }
                contents << tr("写入 %1").arg(plc.typed_value ? txt(*plc.typed_value) : QString::number(plc.value));
                if (plc.typed_alternate) contents << tr("写入 %1").arg(txt(*plc.typed_alternate));
                else if (plc.alternate) contents << tr("写入 %1").arg(*plc.alternate);
            }
            const QString kind = beat ? (contents.size() == 1 ? tr("单数据") : tr("多数据")) : tr(labels[k]);
            const int row = table_->rowCount();
            rows_.push_back({rule.id, rule.enabled, target + QStringLiteral(" · ") + kind + QStringLiteral("\n") + contents.join("\n")});
            table_->insertRow(row);
            const QStringList columns{txt(rule.name), target, kind, source, contents.join(tr(" → ")), rule.enabled ? tr("是") : tr("否")};
            for (int c = 0; c < columns.size(); ++c) {
                auto* cell = new QTableWidgetItem(columns[c]);
                if (c == 5) cell->setTextAlignment(Qt::AlignCenter);
                cell->setToolTip(c == 0 ? columns[c] + "\n" + key(rule.id) : c == 4 ? contents.join("\n") : columns[c]);
                table_->setItem(row, c, cell);
            }
            if (selected == rule.id) focus = row;
        }
        const bool devices = std::ranges::any_of(draft.resources, [](const auto& r) {
            const auto* d = std::get_if<DeviceResource>(&r.location);
            return d && is_communication_adapter(d->adapter);
        });
        add_->setEnabled(writable_ && devices);
        empty_->setVisible(rows_.empty());
        if (rows_.empty()) {
            if (!writable_) empty_->setText(tr("此方案暂无规则。"));
            else if (!devices) empty_->setText(tr("请先在设备管理中添加通信设备。"));
            else empty_->setText(beat ? tr("尚无心跳。添加心跳并设置发送内容和间隔。")
                                      : tr("尚无响应。添加响应并选择发送条件和目标设备。"));
        } else {
            table_->setCurrentCell(focus, 0);
        }
        show_selection();
        show_status();
    }
    void change(bool creating)
    {
        const auto draft = model_.draft();
        const auto id = selected_id();
        const auto before = creating || !id ? draft.communication_signals.end() :
            std::ranges::find(draft.communication_signals, *id, &CommunicationSignalRule::id);
        if (!creating && before == draft.communication_signals.end()) return;
        const auto configured = edit_rule(this, draft, view_, device_, creating ? nullptr : &*before);
        if (!configured) return;
        if (scene_.edit_draft(view_ == SignalView::Heartbeats ? tr("编辑心跳") : tr("编辑响应"), [&](Solution& s) -> Result<std::monostate> {
            auto old = std::ranges::find(s.communication_signals, configured->id, &CommunicationSignalRule::id);
            if (!creating && (old == s.communication_signals.end() || *old != *before)) {
                return Diagnostic{ErrorCode::InvalidResource, Severity::Error, {}, "规则已更改，请重新编辑。"};
            }
            auto valid = validate_communication_signal(s, *configured);
            if (std::holds_alternative<Diagnostic>(valid)) return valid;
            if (creating) s.communication_signals.push_back(*configured);
            else *old = *configured;
            return std::monostate{};
        })) {
            const auto it = std::ranges::find(rows_, configured->id, &Row::id);
            if (it != rows_.end()) table_->setCurrentCell(int(it - rows_.begin()), 0);
        }
    }
    void toggle()
    {
        const auto id = selected_id();
        if (!id) return;
        scene_.edit_draft(view_ == SignalView::Heartbeats ? tr("更改心跳启用状态") : tr("更改响应启用状态"),
            [id](Solution& draft) -> Result<std::monostate> {
                const auto it = std::ranges::find(draft.communication_signals, *id, &CommunicationSignalRule::id);
                if (it == draft.communication_signals.end()) {
                    return Diagnostic{ErrorCode::InvalidResource, Severity::Error, {}, "规则已移除。"};
                }
                it->enabled = !it->enabled;
                return validate_communication_signal(draft, *it);
            });
    }

    ControlGraphModel& model_;
    ControlScene& scene_;
    RunController& controller_;
    SignalView view_;
    bool writable_;
    std::optional<ResourceId> device_;
    std::vector<Row> rows_;
    std::uint64_t status_generation_{};
    QTableWidget* table_{};
    QPushButton *add_{}, *edit_{}, *toggle_{}, *remove_{};
    QLabel *empty_{}, *status_{};
    QPlainTextEdit* preview_{};
};
} // namespace

namespace {

using Rule = CommunicationSignalRule;
using Rules = std::vector<Rule>;

struct SignalTarget {
    ResourceId device;
    QString label;
    std::optional<PlcAddressItem> address;
};

// Keep the device/address pair as the identity even if two targets have the same label.
std::vector<SignalTarget> signal_targets(const Solution& draft)
{
    std::vector<SignalTarget> result;
    int index = 0;
    for (const auto& r : draft.resources) {
        const auto* d = std::get_if<DeviceResource>(&r.location);
        if (!d || !is_communication_adapter(d->adapter)) continue;
        const auto label = QString::number(++index) + " " + txt(r.name);
        if (is_byte_communication_adapter(d->adapter.text())) {
            if (d->adapter.text() != "visionpro.controller.simulated" ||
                std::ranges::any_of(draft.communication_signals, [&](const auto& rule) { return rule.device == r.id; }))
                result.push_back({r.id, label, {}});
            continue;
        }
        auto parsed = communication_endpoint(r);
        const auto* endpoint = std::get_if<CommunicationEndpoint>(&parsed);
        if (!endpoint || !endpoint->addresses) continue;
        for (const auto& item : *endpoint->addresses) {
            if (item.function != PlcFunction::ReadHolding) result.push_back({r.id, label, item});
        }
    }
    return result;
}

bool matches_target(const SignalTarget& target, const Rule& rule)
{
    const auto* plc = std::get_if<PlcSignalPayload>(&rule.output);
    return rule.device == target.device && (plc ? target.address && plc->address == target.address->id : !target.address);
}

QString display_bytes(const Bytes& value)
{
    if (const auto text = signal_text(byte_view(value))) return *text;
    return QStringLiteral("\\x") + QString::fromLatin1(byte_view(value).toByteArray().toHex(' ').toUpper());
}

QString read_bytes(const QString& value, Bytes& out)
{
    const bool hex = value.startsWith(QStringLiteral("\\x"));
    auto parsed = signal_bytes(hex ? value.mid(2) : value, !hex);
    if (const auto* failure = std::get_if<Diagnostic>(&parsed)) return txt(failure->message);
    out = std::get<Bytes>(std::move(parsed));
    return {};
}

QString display_payload(const Rule& rule, bool second = false)
{
    if (const auto* tcp = std::get_if<TcpSignalPayload>(&rule.output))
        return second ? (tcp->alternate ? display_bytes(*tcp->alternate) : QString{}) : display_bytes(tcp->bytes);
    const auto& p = std::get<PlcSignalPayload>(rule.output);
    if (second) return p.typed_alternate ? txt(*p.typed_alternate) : p.alternate ? QString::number(*p.alternate) : QString{};
    return p.typed_value ? txt(*p.typed_value) : QString::number(p.value);
}

QString plc_payload(Rule& rule, const PlcAddressItem& address, const QString& first,
    const std::optional<QString>& second = {}, const Rule* previous = nullptr)
{
    // Keep the original typed/legacy representation when editing only the switch or interval.
    if (previous && previous->device == rule.device) {
        const auto* old = std::get_if<PlcSignalPayload>(&previous->output);
        if (old && old->address == address.id && display_payload(*previous) == first &&
            bool(old->typed_alternate || old->alternate) == second.has_value() &&
            (!second || display_payload(*previous, true) == *second)) {
            rule.output = *old;
            return {};
        }
    }
    PlcSignalPayload out{address.id, 0};
    if (address.function == PlcFunction::WriteMultiple || address.value_type != PlcValueType::UInt16) {
        out.typed_value = first.toStdString();
        if (second) out.typed_alternate = second->toStdString();
    } else {
        bool ok{};
        out.value = first.toUShort(&ok);
        if (ok && second) out.alternate = second->toUShort(&ok);
        if (!ok) return tr("寄存器写入值须在 0～65535 之间。");
    }
    rule.output = std::move(out);
    return {};
}

void store_rule(Rules& rules, Rule rule)
{
    const auto it = std::ranges::find(rules, rule.id, &Rule::id);
    if (it == rules.end()) rules.push_back(std::move(rule));
    else *it = std::move(rule);
}

QCheckBox* switch_box(const char* name, const QString& label, bool on)
{
    auto* box = new QCheckBox;
    box->setProperty("commSwitch", true);
    box->setObjectName(name);
    box->setAccessibleName(label);
    box->setChecked(on);
    return box;
}

QLineEdit* text_edit(const char* name, const QString& label, const QString& text, int limit = 255)
{
    auto* field = new QLineEdit;
    field->setObjectName(name);
    field->setAccessibleName(label);
    field->setMaxLength(std::max(limit, int(text.size())));
    field->setText(text);
    field->setToolTip(tr("支持 \\r、\\n、\\t、\\0、\\\\，二进制可输入 \\x 后跟十六进制字节。"));
    return field;
}

QComboBox* choice(const char* name, const QString& label)
{
    auto* box = new QComboBox;
    box->setAccessibleName(label);
    box->setObjectName(name);
    box->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    box->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    return box;
}

class SignalSheet : public QWidget {
public:
    SignalSheet(QWidget* parent, ControlGraphModel& model, ControlScene& scene, RunController& controller,
        SignalView view, bool writable, std::optional<ResourceId> selected)
        : QWidget(parent), model_(model), scene_(scene), writable_(writable), selected_(selected), view_(view)
    {
        const bool beat = view == SignalView::Heartbeats;
        setObjectName(beat ? "communicationHeartbeatsPage" : "communicationNotificationsPage");
        auto* layout = new QVBoxLayout(this);
        layout->setContentsMargins(12, 12, 12, 12);
        scroll_ = new QScrollArea;
        scroll_->setWidgetResizable(true);
        scroll_->setFrameShape(QFrame::NoFrame);
        scroll_->setBackgroundRole(QPalette::Window);
        scroll_->viewport()->setBackgroundRole(QPalette::Window);
        layout->addWidget(scroll_);
        error_ = new QLabel;
        error_->setObjectName("communicationSignalError");
        error_->setTextFormat(Qt::PlainText);
        error_->setWordWrap(true);
        layout->addWidget(error_);
        error_->hide();

        // All existing rules (including unpaired states and binary payloads) remain accessible.
        setContextMenuPolicy(Qt::ActionsContextMenu);
        auto* advanced = addAction(beat ? tr("添加心跳…") : tr("添加响应…"));
        advanced->setObjectName("addAdvancedCommunicationSignal");
        advanced->setEnabled(writable);
        connect(advanced, &QAction::triggered, this, [this] {
            if (!leave()) return;
            const auto draft = model_.draft();
            const auto rule = edit_rule(this, draft, view_, selected_, nullptr);
            if (!rule) return;
            scene_.edit_draft(view_ == SignalView::Heartbeats ? tr("添加心跳") : tr("添加响应"),
                [&](Solution& s) -> Result<std::monostate> {
                    auto valid = validate_communication_signal(s, *rule);
                    if (std::holds_alternative<Diagnostic>(valid)) return valid;
                    s.communication_signals.push_back(*rule);
                    return std::monostate{};
                });
        });
        auto* all = addAction(tr("全部规则…"));
        all->setObjectName("showCommunicationSignalRules");
        connect(all, &QAction::triggered, this, [this, &controller] {
            if (!leave()) return;
            QDialog dialog(this);
            dialog.setObjectName("communicationSignalRules");
            auto* box = new QVBoxLayout(&dialog);
            box->setContentsMargins(0, 0, 0, 0);
            box->setSpacing(0);
            add_communication_title(dialog, *box, view_ == SignalView::Heartbeats ? tr("心跳管理") : tr("响应配置"));
            box->addWidget(new SignalsPage(&dialog, model_, scene_, controller, view_, writable_, selected_));
            auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok);
            buttons->button(QDialogButtonBox::Ok)->setText(tr("关闭"));
            connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
            add_communication_footer(*box, buttons);
            dialog.resize(840, 520);
            dialog.exec();
        });
        connect(&model_, &QtNodes::AbstractGraphModel::modelReset, this, [this] {
            if (!publishing_ && !dirty_) reload();
        });
    }

    bool leave()
    {
        if (apply()) return true;
        if (communication_prompt(this, window()->windowTitle(), error_->text() + tr("\n放弃未应用的修改？"),
            tr("放弃修改")) != CommunicationAnswer::Accept) return false;
        reload();
        return true;
    }

protected:
    virtual QWidget* contents() = 0;
    virtual QString collect(Rules& rules) = 0;
    void reload()
    {
        const QScopedValueRollback<bool> guard(loading_, true);
        dirty_ = false;
        error_->hide();
        original_ = model_.draft().communication_signals;
        targets_ = signal_targets(model_.draft());
        auto* page = contents();
        page->setBackgroundRole(QPalette::Window);
        page->setContextMenuPolicy(Qt::ActionsContextMenu);
        page->addActions(actions());
        scroll_->setWidget(page);
    }
    void changed(bool commit = true)
    {
        if (loading_ || !writable_) return;
        dirty_ = true;
        if (commit) apply();
    }
    bool fail(const QString& error)
    {
        error_->setText(error);
        error_->show();
        return false;
    }
    bool apply()
    {
        if (!dirty_ || loading_) return true;
        auto proposed = original_;
        if (const auto issue = collect(proposed); !issue.isEmpty()) return fail(issue);
        if (proposed != original_) {
            auto draft = model_.draft();
            if (draft.communication_signals != original_) return fail(tr("通信规则已更改，请重新编辑。"));
            draft.communication_signals = proposed;
            for (const auto& rule : proposed) {
                const auto before = std::ranges::find(original_, rule.id, &Rule::id);
                if (before != original_.end() && *before == rule) continue;
                const auto result = validate_communication_signal(draft, rule);
                if (const auto* d = std::get_if<Diagnostic>(&result)) return fail(txt(d->message));
            }
            const QScopedValueRollback<bool> guard(publishing_, true);
            if (!scene_.edit_draft(view_ == SignalView::Heartbeats ? tr("编辑心跳") : tr("编辑响应"),
                [&](Solution& s) -> Result<std::monostate> {
                    s.communication_signals = proposed;
                    return std::monostate{};
                })) return fail(tr("无法应用通信规则。"));
            original_ = std::move(proposed);
        }
        dirty_ = false;
        error_->hide();
        return true;
    }
    ControlGraphModel& model_;
    ControlScene& scene_;
    bool writable_;
    std::optional<ResourceId> selected_;
    Rules original_;
    std::vector<SignalTarget> targets_;

private:
    SignalView view_;
    QScrollArea* scroll_{};
    QLabel* error_{};
    bool loading_{}, publishing_{}, dirty_{};
};

class HeartbeatSheet final : public SignalSheet {
public:
    HeartbeatSheet(QWidget* parent, ControlGraphModel& model, ControlScene& scene, RunController& controller,
        bool writable, std::optional<ResourceId> selected)
        : SignalSheet(parent, model, scene, controller, SignalView::Heartbeats, writable, selected) { reload(); }

private:
    struct Row {
        CommunicationSignalId id;
        std::string name;
        int target;
        QLabel* serial;
        QComboBox *device, *mode;
        QLineEdit *first, *second;
        QDoubleSpinBox* interval;
        QCheckBox* enabled;
    };

    QWidget* contents() override
    {
        rows_.clear();
        auto* page = new QWidget(this);
        auto* column = new QVBoxLayout(page);
        column->setContentsMargins(6, 5, 6, 0);
        column->setSpacing(7);
        table_ = new QTableWidget(0, 7);
        table_->setObjectName("communicationSignalList");
        table_->setAccessibleName(tr("心跳管理"));
        table_->setHorizontalHeaderLabels({tr("序号"), tr("设备"), tr("心跳类型"), tr("发送内容"),
            tr("时间间隔(ms)"), tr("启用/关闭"), tr("操作")});
        table_->setFrameShape(QFrame::NoFrame);
        table_->setShowGrid(false);
        table_->setSelectionMode(QAbstractItemView::NoSelection);
        table_->setEditTriggers(QAbstractItemView::NoEditTriggers);
        table_->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        table_->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        table_->verticalHeader()->hide();
        auto* header = table_->horizontalHeader();
        auto header_font = header->font();
        header_font.setWeight(QFont::DemiBold);
        header->setFont(header_font);
        header->setHighlightSections(false);
        header->setSectionResizeMode(QHeaderView::Fixed);
        header->setSectionResizeMode(3, QHeaderView::Stretch);
        header->setDefaultAlignment(Qt::AlignVCenter | Qt::AlignLeft);
        table_->setMinimumWidth(705 - 2 * 18);
        table_->setStyleSheet(QStringLiteral(
            "QTableWidget#communicationSignalList, QTableWidget#communicationSignalList QHeaderView,"
            "QTableWidget#communicationSignalList QHeaderView::section "
            "{ background: #f1f2f4; color: #282c32; border: none; } "
            "QTableWidget#communicationSignalList QHeaderView::section { padding: 5px 6px 8px; font-weight: 600; }"
            "QToolButton#removeCommunicationSignal { padding:0; border:0; background:transparent; }"
            "QToolButton#removeCommunicationSignal:hover:enabled { background:#fce9e1; }"
            "QToolButton#removeCommunicationSignal:focus { border:1px solid #ea750b; }"));
        const std::array widths{44, 195, 122, 0, 126, 80, 49};
        for (int c : {0, 1, 2, 4, 5, 6}) table_->setColumnWidth(c, widths[c]);
        table_->viewport()->installEventFilter(this);
        for (int c : {0, 5, 6}) table_->horizontalHeaderItem(c)->setTextAlignment(Qt::AlignCenter);
        column->addWidget(table_);
        for (const auto& rule : original_) if (condition(rule) == Heartbeat) append(rule);
        auto* add = new QToolButton;
        add->setProperty("commAdd", true);
        add->setObjectName("addCommunicationSignal");
        add->setIcon(prototype_icon("Plus", QColor("#46535e")));
        add->setIconSize({16, 16});
        add->setAccessibleName(tr("新增心跳"));
        add->setToolTip(add->accessibleName());
        add->setEnabled(writable_);
        auto* bar = new QHBoxLayout;
        bar->addSpacing(9);
        bar->addWidget(add);
        bar->addStretch();
        column->addLayout(bar);
        hint_ = new QLabel;
        hint_->setProperty("commMuted", true);
        hint_->setTextFormat(Qt::PlainText);
        hint_->setWordWrap(true);
        hint_->setContentsMargins(9, 11, 0, 0);
        column->addWidget(hint_);
        column->addStretch();
        connect(add, &QToolButton::clicked, this, &HeartbeatSheet::add_row);
        update_rows();
        return page;
    }
    bool eventFilter(QObject* object, QEvent* event) override
    {
        if (event->type() == QEvent::Resize && object == table_->viewport()) {
            const int width = table_->viewport()->width();
            table_->setColumnWidth(1, qRound(width * 0.24));
            table_->setColumnWidth(2, qRound(width * 0.15));
        }
        return SignalSheet::eventFilter(object, event);
    }
    void append(const Rule& rule)
    {
        const int n = table_->rowCount();
        table_->insertRow(n);
        const auto cell = [&](int column, QWidget* field, bool center = false) {
            auto* container = new QWidget;
            auto* layout = new QVBoxLayout(container);
            layout->setContentsMargins(6, 5, 6, 5);
            layout->setSpacing(5);
            if (center) {
                auto* top = new QWidget;
                top->setFixedHeight(29);
                auto* line = new QHBoxLayout(top);
                line->setContentsMargins(0, 0, 0, 0);
                line->addWidget(field, 0, Qt::AlignCenter);
                layout->addWidget(top);
            } else layout->addWidget(field);
            layout->addStretch();
            container->setEnabled(writable_);
            table_->setCellWidget(n, column, container);
            return layout;
        };
        auto* serial = new QLabel(QString::number(n + 1));
        serial->setToolTip(txt(rule.name));
        cell(0, serial, true);
        const auto target = std::ranges::find_if(targets_, [&](const auto& t) { return matches_target(t, rule); });
        auto* device = choice("heartbeatTarget", tr("心跳设备"));
        cell(1, device);
        auto* mode = choice("heartbeatMode", tr("心跳类型"));
        mode->addItems({tr("单数据"), tr("多数据")});
        const auto second_text = display_payload(rule, true);
        const auto* tcp = std::get_if<TcpSignalPayload>(&rule.output);
        const auto* plc = std::get_if<PlcSignalPayload>(&rule.output);
        const bool alternate = tcp ? bool(tcp->alternate) : (plc->alternate || plc->typed_alternate);
        mode->setCurrentIndex(alternate ? 1 : 0);
        cell(2, mode);
        auto* first = text_edit("heartbeatFirst", tr("发送内容 1"), display_payload(rule));
        auto* second = text_edit("heartbeatSecond", tr("发送内容 2"),
            alternate ? second_text : plc ? QStringLiteral("1") : QStringLiteral("HeartBeat%1").arg(n + 1));
        auto* content = cell(3, first);
        content->insertWidget(1, second);
        second->setVisible(alternate);
        auto* ms = new QDoubleSpinBox;
        ms->setObjectName("heartbeatInterval");
        ms->setAccessibleName(tr("时间间隔(ms)"));
        ms->setDecimals(0);
        ms->setRange(1, std::numeric_limits<std::uint32_t>::max());
        ms->setValue(std::get<HeartbeatSignal>(rule.source).interval_ms);
        ms->setKeyboardTracking(false);
        cell(4, ms);
        auto* on = switch_box("heartbeatEnabled", tr("启用心跳"), rule.enabled);
        cell(5, on, true);
        auto* remove = new QToolButton;
        remove->setObjectName("removeCommunicationSignal");
        remove->setAccessibleName(tr("删除心跳"));
        remove->setToolTip(remove->accessibleName());
        remove->setAutoRaise(true);
        remove->setIcon(prototype_icon("CircleX", QColor("#7e8993")));
        remove->setIconSize({15, 15});
        remove->setFixedSize(23, 23);
        cell(6, remove, true);
        rows_.push_back({rule.id, rule.name, target == targets_.end() ? -1 : int(target - targets_.begin()),
            serial, device, mode, first, second, ms, on});
        connect(remove, &QToolButton::clicked, this, [this, id = rule.id] {
            if (communication_prompt(this, tr("删除心跳"), tr("确认移除此心跳设置？")) != CommunicationAnswer::Accept) return;
            const auto it = std::ranges::find(rows_, id, &Row::id);
            if (it == rows_.end()) return;
            table_->removeRow(int(it - rows_.begin()));
            rows_.erase(it);
            update_rows();
            changed();
        });
        connect(device, &QComboBox::currentIndexChanged, this, [this, device] {
            auto it = std::ranges::find(rows_, device, &Row::device);
            if (it == rows_.end()) return;
            it->target = device->currentData(Qt::UserRole + 2).toInt();
            update_rows();
            changed();
        });
        connect(mode, &QComboBox::currentIndexChanged, this, [this] { update_rows(); changed(); });
        connect(on, &QCheckBox::toggled, this, [this] { update_hint(); changed(); });
        connect(ms, &QDoubleSpinBox::valueChanged, this, [this] { update_hint(); changed(); });
        for (auto* field : {first, second}) {
            connect(field, &QLineEdit::textChanged, this, [this] { changed(false); update_hint(); });
            connect(field, &QLineEdit::editingFinished, this, [this] { apply(); });
        }
    }
    bool used(int index) const { return std::ranges::find(rows_, index, &Row::target) != rows_.end(); }
    void add_row()
    {
        if (!apply()) return;
        int index = -1;
        for (int i = 0; i < int(targets_.size()); ++i) {
            if (used(i)) continue;
            if (index < 0) index = i;
            if (selected_ == targets_[i].device) { index = i; break; }
        }
        if (index < 0) { fail(tr("没有可选的通信目标，请新增设备或 PLC 地址。")); return; }
        auto id = IdFactory::generate<CommunicationSignalId>();
        if (const auto* issue = std::get_if<Diagnostic>(&id)) { fail(txt(issue->message)); return; }
        const auto& target = targets_[index];
        const auto name = "HeartBeat" + std::to_string(rows_.size());
        Rule rule{std::get<CommunicationSignalId>(id), name, false, target.device, HeartbeatSignal{},
            TcpSignalPayload{Bytes(name.begin(), name.end())}};
        if (target.address) plc_payload(rule, *target.address, "0");
        append(rule);
        update_rows();
        changed();
    }
    void update_rows()
    {
        int n = 0;
        table_->ensurePolished();
        int total = table_->horizontalHeader()->sizeHint().height();
        for (auto& row : rows_) {
            row.serial->setText(QString::number(n + 1));
            row.device->setAccessibleName(tr("心跳设备 %1").arg(n + 1));
            row.mode->setAccessibleName(tr("心跳类型 %1").arg(n + 1));
            row.enabled->setAccessibleName(tr("启用心跳 %1").arg(n + 1));
            const QSignalBlocker blocked(row.device);
            row.device->clear();
            row.device->setPlaceholderText(tr("请选择目标"));
            int current = -1;
            for (int i = 0; i < int(targets_.size()); ++i) {
                if (row.target != i && used(i)) continue;
                const auto& t = targets_[i];
                const int item = row.device->count();
                row.device->addItem(t.label + (t.address ? " / " + txt(t.address->name) : QString{}), key(t.device));
                if (t.address) row.device->setItemData(item, key(t.address->id), Qt::UserRole + 1);
                row.device->setItemData(item, i, Qt::UserRole + 2);
                if (row.target == i) current = item;
            }
            row.device->setCurrentIndex(current);
            const bool two = row.mode->currentIndex() == 1;
            row.second->setVisible(two);
            const auto h = std::max({28, row.first->sizeHint().height(), row.device->sizeHint().height(), row.interval->sizeHint().height()});
            table_->setRowHeight(n, 10 + h + (two ? h + 5 : 0));
            total += table_->rowHeight(n++);
        }
        table_->setFixedHeight(total + 1);
        update_hint();
    }
    void update_hint()
    {
        QStringList active;
        for (const auto& r : rows_) if (r.enabled->isChecked()) {
            active << tr("%1　%2 · %3 ms").arg(r.device->currentText(), r.first->text() +
                (r.mode->currentIndex() ? tr(" → %1 → …").arg(r.second->text()) : QString{})).arg(r.interval->value(), 0, 'f', 0);
        }
        hint_->setText(active.join('\n'));
        hint_->setVisible(!active.empty());
    }
    QString collect(Rules& rules) override
    {
        std::erase_if(rules, [&](const Rule& r) {
            return condition(r) == Heartbeat && std::ranges::find(rows_, r.id, &Row::id) == rows_.end();
        });
        for (const auto& row : rows_) {
            if (row.target < 0) return tr("请先选择通信设备。");
            const auto& target = targets_.at(row.target);
            const bool two = row.mode->currentIndex() == 1;
            Rule rule{row.id, row.name, row.enabled->isChecked(), target.device,
                HeartbeatSignal{static_cast<std::uint32_t>(row.interval->value())}, TcpSignalPayload{}};
            if (target.address) {
                const auto old = std::ranges::find(rules, rule.id, &Rule::id);
                auto issue = plc_payload(rule, *target.address, row.first->text(),
                    two ? std::optional{row.second->text()} : std::nullopt,
                    old == rules.end() ? nullptr : &*old);
                if (!issue.isEmpty()) return issue;
            } else {
                auto& out = std::get<TcpSignalPayload>(rule.output);
                auto issue = read_bytes(row.first->text(), out.bytes);
                if (issue.isEmpty() && two) issue = read_bytes(row.second->text(), out.alternate.emplace());
                if (!issue.isEmpty()) return issue;
            }
            store_rule(rules, std::move(rule));
        }
        return {};
    }

    std::vector<Row> rows_;
    QTableWidget* table_{};
    QLabel* hint_{};
};

// The rule stores milliseconds. Display whole seconds without a redundant ".000".
class ResponseDelay final : public QDoubleSpinBox {
protected:
    QString textFromValue(double value) const override
    {
        auto text = QDoubleSpinBox::textFromValue(value);
        const auto point = locale().decimalPoint();
        const auto zero = locale().zeroDigit();
        if (text.contains(point)) {
            while (!zero.isEmpty() && text.endsWith(zero)) text.chop(zero.size());
            if (text.endsWith(point)) text.chop(point.size());
        }
        return text;
    }
};

class ResponseSheet final : public SignalSheet {
public:
    ResponseSheet(QWidget* parent, ControlGraphModel& model, ControlScene& scene, RunController& controller,
        bool writable, std::optional<ResourceId> selected)
        : SignalSheet(parent, model, scene, controller, SignalView::Notifications, writable, selected) { reload(); }

private:
    struct Block {
        Condition kind;
        bool modified{};
        std::array<std::optional<CommunicationSignalId>, 2> ids;
        QCheckBox *enabled{}, *eol{};
        QComboBox *device{}, *address{}, *source{};
        QLineEdit *type{}, *tail{}, *separator{}, *wire{};
        QDoubleSpinBox* delay{};
        QFormLayout* fields{};
        QWidget *body{}, *ending{};
        QToolButton* source_title{};
        QLabel* status{};
        std::array<QLineEdit*, 2> text{};
        std::array<QLabel*, 2> preview{};
        std::array<QPushButton*, 2> simulate{};
        Condition state(int index) const { return !index ? kind : kind == Idle ? Busy : Disconnected; }
        int count() const { return kind == Loaded ? 1 : 2; }
    };

    static bool pairable(const Rule& a, const Rule& b)
    {
        if (a.device != b.device || a.enabled != b.enabled) return false;
        if (const auto* f = std::get_if<WorkflowStateSignal>(&a.source)) {
            const auto& g = std::get<WorkflowStateSignal>(b.source);
            if (f->workflow != g.workflow || f->wire_id != g.wire_id) return false;
        } else {
            const auto& c = std::get<CameraStateSignal>(a.source);
            const auto& d = std::get<CameraStateSignal>(b.source);
            if (c.camera != d.camera) return false;
        }
        if (const auto* tcp = std::get_if<TcpSignalPayload>(&a.output)) {
            const auto* other = std::get_if<TcpSignalPayload>(&b.output);
            return other && tcp->separator == other->separator && tcp->terminator == other->terminator;
        }
        const auto* other = std::get_if<PlcSignalPayload>(&b.output);
        return other && std::get<PlcSignalPayload>(a.output).address == other->address;
    }
    QWidget* contents() override
    {
        auto* page = new QWidget(this);
        auto* layout = new QHBoxLayout(page);
        layout->setSpacing(0);
        layout->setContentsMargins(12, 4, 12, 4);
        auto* config = new QWidget;
        config->setMaximumWidth(445);
        layout->addWidget(config, 4, Qt::AlignTop);
        layout->addSpacing(32);
        layout->addStretch();
        auto* column = new QVBoxLayout(config);
        column->setContentsMargins(0, 0, 0, 0);
        column->setSpacing(18);
        auto* side = new QWidget;
        side->setObjectName("responsePreview");
        side->setAttribute(Qt::WA_StyledBackground);
        side->setMaximumWidth(355);
        side->setMinimumWidth(270);
        side->setStyleSheet(QStringLiteral(
            "#responsePreview { background: white; border: 1px solid #d4d8dd; }"
            "#responsePreview QLabel[commHeading=\"true\"] { color:#282c32; background:transparent; }"
            "#responsePreview QToolButton#responseSourceTitle { background:transparent; color:#282c32;"
            " border:0; padding:0; font-size:14px; font-weight:600; }"
            "#responsePreview QToolButton#responseSourceTitle:hover, #responsePreview QToolButton#responseSourceTitle:focus,"
            "#responsePreview QToolButton#responseSourceTitle:checked { color:#ad5200; background:#fff5e9; }"
            "#responsePreview QPushButton { font-size:12px; padding:0 9px; }"
            "#responsePreview QLabel[commCode=\"true\"] { font-family:Consolas, monospace; font-size:12px; color:#186e63; }"));
        layout->addWidget(side, 3, Qt::AlignTop);
        auto* preview = new QVBoxLayout(side);
        preview->setContentsMargins(17, 14, 17, 12);
        preview->setSpacing(13);
        auto* heading = new QHBoxLayout;
        heading->setSpacing(12);
        heading->addWidget(caption(tr("响应预览 · 本地模拟")));
        auto* rule = new QWidget;
        rule->setFixedHeight(1);
        rule->setStyleSheet("background:#dde0e4;");
        heading->addWidget(rule, 1);
        preview->addLayout(heading);
        blocks_ = {};
        build(*column, *preview, blocks_[0], Loaded, "loadResponse", tr("方案加载"), tr("触发字符"), {});
        build(*column, *preview, blocks_[1], Idle, "flowResponse", tr("流程控制"), tr("空闲时触发"), tr("忙碌时触发"));
        build(*column, *preview, blocks_[2], Connected, "cameraResponse", tr("相机响应配置"), tr("连接时触发"), tr("掉线时触发"));
        auto* note = new QLabel(tr("单击状态按钮模拟一次变化。流程和相机消息按前缀、分隔符、ID 拼接。PLC 仅预览内容，不执行寄存器写入。"));
        note->setProperty("commMuted", true);
        note->setWordWrap(true);
        note->setMinimumHeight(38);
        preview->addWidget(note);
        return page;
    }
    static QLabel* caption(const QString& text)
    {
        auto* label = new QLabel(text);
        label->setProperty("commHeading", true);
        return label;
    }
    void build(QVBoxLayout& layout, QVBoxLayout& samples, Block& b, Condition kind, const char* name, const QString& title,
        const QString& first, const QString& second)
    {
        b.kind = kind;
        std::array<const Rule*, 2> saved{};
        const Rule* prior{};
        for (const auto& r : original_) {
            const int i = condition(r) == kind ? 0 : b.count() == 2 && condition(r) == b.state(1) ? 1 : -1;
            if (i < 0 || saved[i] || (prior && !pairable(*prior, r))) continue;
            saved[i] = &r;
            b.ids[i] = r.id;
            prior = &r;
        }
        auto* group = new QWidget;
        group->setObjectName(name);
        layout.addWidget(group);
        auto* left = new QVBoxLayout(group);
        left->setContentsMargins(0, 0, 0, 0);
        left->setSpacing(7);
        const int label_width = std::max(146, fontMetrics().horizontalAdvance(tr("通信超时时间(s)")));
        auto* heading = new QHBoxLayout;
        heading->setSpacing(7);
        auto* label = caption(title);
        label->setFixedWidth(label_width);
        label->setMinimumHeight(28);
        heading->addWidget(label);
        b.enabled = switch_box("responseEnabled", tr("启用%1").arg(title), prior && prior->enabled);
        heading->addWidget(b.enabled);
        heading->addStretch();
        left->addLayout(heading);
        b.body = new QWidget;
        left->addWidget(b.body);
        b.fields = new QFormLayout(b.body);
        b.fields->setContentsMargins(0, 0, 0, 0);
        b.fields->setSpacing(7);
        b.fields->setLabelAlignment(Qt::AlignLeft | Qt::AlignVCenter);
        b.fields->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
        const auto pair = [&](const QString& text, QWidget* field) {
            auto* field_label = new QLabel(text);
            field_label->setFixedWidth(label_width);
            field_label->setBuddy(field);
            field_label->setStyleSheet("QLabel:enabled { color:#46535e; } QLabel:disabled { color:#666e78; }");
            b.fields->addRow(field_label, field);
        };
        b.device = choice("responseDevice", tr("通信设备"));
        for (const auto& t : targets_) {
            if (b.device->findData(key(t.device)) < 0) b.device->addItem(t.label, key(t.device));
        }
        if (prior || selected_) {
            const auto index = b.device->findData(key(prior ? prior->device : *selected_));
            if (prior || index >= 0) b.device->setCurrentIndex(index);
        }
        b.device->setPlaceholderText(tr("请选择通信设备"));
        pair(tr("通信设备"), b.device);
        b.address = choice("responseAddress", tr("寄存器地址"));
        pair(tr("寄存器地址"), b.address);
        b.type = text_edit("responseType", tr("数据类型"), {});
        b.type->setReadOnly(true);
        b.type->setToolTip(tr("按寄存器地址的数据类型写入。"));
        pair(tr("数据类型"), b.type);
        fill_addresses(b);
        if (prior) {
            if (const auto* p = std::get_if<PlcSignalPayload>(&prior->output))
                b.address->setCurrentIndex(b.address->findData(key(p->address)));
        }
        if (kind == Loaded) {
            b.delay = new ResponseDelay;
            b.delay->setObjectName("responseDelay");
            b.delay->setAccessibleName(tr("通信超时时间(s)"));
            b.delay->setDecimals(3);
            b.delay->setRange(0, std::numeric_limits<std::uint32_t>::max() / 1000.);
            b.delay->setSingleStep(0.1);
            b.delay->setKeyboardTracking(false);
            b.delay->setToolTip(tr("方案加载后等待的秒数"));
            if (prior) b.delay->setValue(std::get<SolutionLoadedSignal>(prior->source).delay_ms / 1000.);
            pair(tr("通信超时时间(s)"), b.delay);
        }
        const auto* payload = prior ? std::get_if<TcpSignalPayload>(&prior->output) : nullptr;
        if (kind != Connected) {
            b.ending = new QWidget;
            b.ending->setMinimumHeight(28);
            auto* tail = new QHBoxLayout(b.ending);
            tail->setContentsMargins(0, 0, 0, 0);
            tail->setSpacing(10);
            const bool on = payload && !payload->terminator.empty();
            b.eol = switch_box("responseTerminatorEnabled", tr("启用结束符"), on);
            b.tail = text_edit("responseTerminator", tr("结束符"), on ? display_bytes(payload->terminator) : "\\r\\n", 20);
            b.tail->setCompleter(new QCompleter(QStringList{"\\r", "\\n", "\\r\\n"}, b.tail));
            tail->addWidget(b.eol);
            tail->addWidget(b.tail, 1);
            tail->setAlignment(b.eol, Qt::AlignLeft);
            pair(tr("结束符"), b.ending);
        }
        if (kind != Loaded) {
            b.separator = text_edit("responseSeparator", tr("分隔符"), payload ? display_bytes(payload->separator) : ",", 20);
            b.separator->setCompleter(new QCompleter(QStringList{",", ";", "#", "|"}, b.separator));
            pair(tr("分隔符"), b.separator);
        }
        const std::array defaults = kind == Loaded ? std::array{"T1", ""} :
            kind == Idle ? std::array{"free", "busy"} : std::array{"connected", "offline"};
        for (int i = 0; i < b.count(); ++i) {
            const auto text = saved[i] ? display_payload(*saved[i]) : prior ? QString{} : QString::fromLatin1(defaults[i]);
            b.text[i] = text_edit(i ? "responseSecond" : "responseFirst", i ? second : first, text);
            // The response form is built before its scroll area adopts it. Use the dialog's
            // configured UI font even for disabled fields containing short trigger values.
            b.text[i]->setFont(window()->font());
            pair(i ? second : first, b.text[i]);
        }

        if (kind != Loaded) {
            auto* divider = new QFrame;
            divider->setFixedHeight(1);
            divider->setStyleSheet(QStringLiteral("background:#d4d8dd;"));
            samples.addWidget(divider);
        }
        auto* sample = new QWidget;
        sample->setObjectName(QString::fromLatin1(name) + "Preview");
        samples.addWidget(sample);
        auto* preview = new QVBoxLayout(sample);
        preview->setContentsMargins(0, 0, 0, 0);
        preview->setSpacing(6);
        if (kind == Loaded) {
            preview->addWidget(caption(title));
        } else {
            b.source_title = new QToolButton;
            b.source_title->setObjectName("responseSourceTitle");
            b.source_title->setCheckable(true);
            b.source_title->setToolButtonStyle(Qt::ToolButtonTextOnly);
            b.source_title->setToolTip(kind == Idle ? tr("选择来源流程与报文数字 ID") : tr("选择来源相机"));
            preview->addWidget(b.source_title, 0, Qt::AlignLeft);
            auto* details = new QWidget;
            auto* head = new QHBoxLayout(details);
            head->setContentsMargins(0, 0, 0, 0);
            head->setSpacing(7);
            head->addWidget(new QLabel(kind == Idle ? tr("来源流程") : tr("来源相机")));
            b.source = choice("responseSource", kind == Idle ? tr("来源流程") : tr("来源相机"));
            QString number = "1";
            QString source;
            if (kind == Idle) {
                for (const auto& f : model_.draft().workflows) b.source->addItem(txt(f.name), key(f.id));
                if (prior) {
                    const auto& f = std::get<WorkflowStateSignal>(prior->source);
                    source = key(f.workflow);
                    number = QString::number(f.wire_id);
                }
            } else {
                for (const auto& r : model_.draft().resources) if (is_camera_resource(r))
                    b.source->addItem(txt(camera_display_name(model_.draft(), r)), key(r.id));
                if (prior) {
                    const auto& c = std::get<CameraStateSignal>(prior->source);
                    source = key(c.camera);
                }
            }
            if (prior) b.source->setCurrentIndex(b.source->findData(source));
            b.source->setPlaceholderText(kind == Idle ? tr("请选择流程") : tr("请选择相机"));
            b.source->setToolTip(b.source->accessibleName());
            head->addWidget(b.source, 1);
            if (kind == Idle) {
                head->addWidget(new QLabel("ID"));
                b.wire = text_edit("responseWireId", tr("报文数字 ID"), number, 10);
                b.wire->setToolTip(tr("对端使用的报文数字 ID"));
                b.wire->setValidator(new QRegularExpressionValidator(QRegularExpression("[0-9]{1,10}"), b.wire));
                b.wire->setMaximumWidth(65);
                head->addWidget(b.wire);
            }
            preview->addWidget(details);
            details->hide();
            connect(b.source_title, &QToolButton::toggled, details, &QWidget::setVisible);
        }
        b.status = new QLabel;
        b.status->setProperty("commMuted", true);
        b.status->setTextFormat(Qt::PlainText);
        b.status->setWordWrap(true);
        preview->addWidget(b.status);
        for (int i = 0; i < b.count(); ++i) {
            auto* row = new QHBoxLayout;
            row->setSpacing(9);
            const auto state = b.state(i);
            auto* button = new QPushButton(prototype_icon("Play", QColor("#46535e")),
                state == Idle ? tr("流程空闲") : state == Busy ? tr("流程忙碌") : tr(labels[state]));
            button->setIconSize({12, 12});
            button->setAutoDefault(false);
            row->addWidget(button);
            b.simulate[i] = button;
            auto* output = new QLabel;
            output->setProperty("commCode", true);
            output->setObjectName(i ? "responseSecondPreview" : "responseFirstPreview");
            output->setTextFormat(Qt::PlainText);
            output->setWordWrap(true);
            output->setTextInteractionFlags(Qt::TextSelectableByMouse);
            output->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
            b.preview[i] = output;
            row->addWidget(output, 1);
            preview->addLayout(row);
            connect(button, &QPushButton::clicked, button, [button, output] {
                QToolTip::showText(button->mapToGlobal(button->rect().bottomLeft()),
                    Qt::convertFromPlainText(button->text() + tr(" · 本地模拟\n") + output->text()), button);
            });
        }
        const auto update = [this, &b](bool now) { b.modified = true; refresh(b); changed(now); };
        connect(b.enabled, &QCheckBox::toggled, group, [update] { update(true); });
        if (b.eol) connect(b.eol, &QCheckBox::toggled, group, [update] { update(true); });
        if (b.delay) connect(b.delay, &QDoubleSpinBox::valueChanged, group, [update] { update(true); });
        connect(b.device, &QComboBox::currentIndexChanged, group, [this, &b, update] { fill_addresses(b); update(true); });
        for (auto* box : {b.address, b.source}) if (box)
            connect(box, &QComboBox::currentIndexChanged, group, [update] { update(true); });
        for (auto* field : {b.tail, b.separator, b.text[0], b.text[1], b.wire}) if (field) {
            connect(field, &QLineEdit::textChanged, group, [update] { update(false); });
            connect(field, &QLineEdit::editingFinished, group, [this] { apply(); });
        }
        refresh(b);
    }

    void fill_addresses(Block& b)
    {
        const QSignalBlocker blocked(b.address);
        b.address->clear();
        for (const auto& t : targets_) if (t.address && key(t.device) == b.device->currentData().toString())
            b.address->addItem(txt(t.address->name), key(t.address->id));
    }
    const SignalTarget* target(const Block& b) const
    {
        for (const auto& t : targets_) if (key(t.device) == b.device->currentData().toString() &&
            (!t.address || key(t.address->id) == b.address->currentData().toString())) return &t;
        return nullptr;
    }
    void refresh(Block& b)
    {
        const auto* to = target(b);
        const bool plc = to && to->address;
        const bool on = b.enabled->isChecked();
        const bool available = to && (!b.source || b.source->currentIndex() >= 0);
        b.enabled->setEnabled(writable_ && (available || on || b.ids[0] || b.ids[1]));
        b.body->setEnabled(writable_ && on);
        b.fields->setRowVisible(b.address, plc);
        b.fields->setRowVisible(b.type, plc);
        if (plc) b.type->setText(to->address->value_type == PlcValueType::String ? "string" :
            to->address->value_type == PlcValueType::Float32 ? "float" : "int");
        if (b.ending) {
            b.fields->setRowVisible(b.ending, !plc);
            b.tail->setVisible(b.eol->isChecked());
        }
        if (b.separator) b.fields->setRowVisible(b.separator, !plc);
        QString number;
        if (b.source) {
            if (b.wire) { number = b.wire->text(); }
            else {
                const auto source = IdFactory::parse<ResourceId>(b.source->currentData().toString().toStdString());
                if (const auto* id = std::get_if<ResourceId>(&source)) {
                    const auto resolved = resolve_camera_id(model_.draft(), *id);
                    if (const auto* value = std::get_if<CameraId>(&resolved)) { number = QString::number(*value); }
                }
            }
            const auto label = b.kind == Idle ? tr("流程控制") : tr("相机响应配置");
            b.source_title->setText(number.isEmpty() || (plc && b.wire) ? label : tr("%1 · ID %2").arg(label, number));
            b.source_title->setAccessibleName(b.source_title->text());
            b.source->setEnabled(writable_ && on);
            if (b.wire) b.wire->setEnabled(writable_ && on && !plc);
        }
        b.status->setText(!available ? !to ? tr("请选择通信设备") :
            b.kind == Idle ? tr("请选择流程") : tr("请选择相机") : !on ? tr("未启用") :
            to->label + (plc ? " / " + txt(to->address->name) + " · " + b.type->text() : QString{}) +
            (b.delay ? tr(" · 延迟 %1 s").arg(b.delay->value()) : QString{}));
        for (int i = 0; i < b.count(); ++i) {
            const bool absent = !b.ids[i] && (b.ids[0] || b.ids[1]) && b.text[i]->text().isEmpty();
            auto payload = b.text[i]->text();
            if (!plc && b.separator) payload += b.separator->text() + number;
            if (!plc && b.eol && b.eol->isChecked()) payload += b.tail->text();
            b.preview[i]->setText(absent || payload.isEmpty() ? tr("（空）") : payload);
            b.simulate[i]->setEnabled(on && available && !absent && !payload.isEmpty());
        }
    }

    QString collect(Rules& rules) override
    {
        for (auto& b : blocks_) {
            if (!b.modified) continue;
            const auto* to = target(b);
            if (!to) return tr("请选择通信设备。");
            if (b.source && b.source->currentIndex() < 0) return b.kind == Idle ? tr("请选择来源流程。") : tr("请选择来源相机。");
            const bool creating = !b.ids[0] && !b.ids[1];
            for (int i = 0; i < b.count(); ++i) {
                if (!creating && !b.ids[i] && b.text[i]->text().isEmpty()) continue;
                if (!b.ids[i]) {
                    auto id = IdFactory::generate<CommunicationSignalId>();
                    if (const auto* d = std::get_if<Diagnostic>(&id)) return txt(d->message);
                    b.ids[i] = std::get<CommunicationSignalId>(id);
                }
                const auto state = b.state(i);
                const auto old = std::ranges::find(rules, *b.ids[i], &Rule::id);
                Rule r{*b.ids[i], old == rules.end() ? tr(labels[state]).toStdString() : old->name,
                    b.enabled->isChecked(), to->device, SolutionLoadedSignal{}, TcpSignalPayload{}};
                if (b.delay) r.source = SolutionLoadedSignal{static_cast<std::uint32_t>(std::llround(b.delay->value() * 1000.))};
                else {
                    const auto source = b.source->currentData().toString().toStdString();
                    if (b.kind == Idle) {
                        bool ok{};
                        const auto wire = b.wire->text().toUInt(&ok);
                        if (!ok && !to->address) return tr("请填写对端识别的报文数字 ID（0～4294967295）。");
                        const auto id = IdFactory::parse<WorkflowId>(source);
                        if (const auto* d = std::get_if<Diagnostic>(&id)) return txt(d->message);
                        r.source = WorkflowStateSignal{state == Idle ? WorkflowSignalState::Idle : WorkflowSignalState::Busy,
                            std::get<WorkflowId>(id), wire};
                    } else {
                        const auto id = IdFactory::parse<ResourceId>(source);
                        if (const auto* d = std::get_if<Diagnostic>(&id)) return txt(d->message);
                        r.source = CameraStateSignal{state == Connected ? CameraSignalState::Connected : CameraSignalState::Disconnected,
                            std::get<ResourceId>(id)};
                    }
                }
                const auto text = b.text[i]->text();
                if (to->address) {
                    const auto issue = plc_payload(r, *to->address, text, {}, old == rules.end() ? nullptr : &*old);
                    if (!issue.isEmpty()) return issue;
                } else {
                    auto& out = std::get<TcpSignalPayload>(r.output);
                    auto issue = read_bytes(text, out.bytes);
                    if (issue.isEmpty() && b.separator) issue = read_bytes(b.separator->text(), out.separator);
                    if (issue.isEmpty() && b.eol && b.eol->isChecked()) {
                        issue = read_bytes(b.tail->text(), out.terminator);
                        if (issue.isEmpty() && out.terminator.empty()) issue = tr("请填写结束符。");
                    }
                    if (!issue.isEmpty()) return issue;
                }
                store_rule(rules, std::move(r));
            }
        }
        return {};
    }

    std::array<Block, 3> blocks_{};
};
} // namespace

bool leave_communication_signals_page(QWidget* page)
{
    auto* sheet = dynamic_cast<SignalSheet*>(page);
    return !sheet || sheet->leave();
}

QWidget* make_communication_signals_page(QWidget* parent, ControlGraphModel& model, ControlScene& scene,
    RunController& controller, SignalView view, bool writable, std::optional<core::ResourceId> selected)
{
    if (view == SignalView::Heartbeats) return new HeartbeatSheet(parent, model, scene, controller, writable, selected);
    return new ResponseSheet(parent, model, scene, controller, writable, selected);
}
} // namespace visionpro::ui
