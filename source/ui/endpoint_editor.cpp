#include <visionpro/workflow/model.hpp>
#include "endpoint_editor.hpp"
#include "communication_workspace.hpp"
#include <QGridLayout>
#include <QSignalBlocker>
#include <QStandardItemModel>
#include "plc_address_fields.hpp"
#include "controller_editor.hpp"

#include <visionpro/core/id_factory.hpp>
#include <visionpro/core/schema_id_factory.hpp>
#include <visionpro/infrastructure/communication.hpp>

#include <QCheckBox>
#include <QComboBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QGroupBox>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QRegularExpression>
#include <QScreen>
#include <QScrollArea>
#include <QSpinBox>
#include <QVBoxLayout>

#include <algorithm>

namespace visionpro::ui {
namespace {
using namespace core;
constexpr std::string_view tcp = "visionpro.tcp", modbus = "visionpro.modbus.tcp";
}

bool matches_endpoint(const ResourceDefinition& device, std::string_view adapter)
{
    const auto* location = std::get_if<DeviceResource>(&device.location);
    if(device.kind!=ResourceKind::Device || !location)return false;
    if(adapter==tcp)return is_byte_communication_adapter(location->adapter.text());
    if(adapter==modbus)return is_plc_communication_adapter(location->adapter.text());
    return location->adapter.text()==adapter;
}

QString endpoint_address(const ResourceDefinition& resource)
{
    const auto parsed = infrastructure::communication_endpoint(resource);
    if (const auto* issue = std::get_if<Diagnostic>(&parsed)) { return QString::fromStdString(issue->message); }
    const auto& endpoint = std::get<infrastructure::CommunicationEndpoint>(parsed);
    using Kind=infrastructure::CommunicationTransportKind;
    const auto& t=endpoint.transport;
    if(t.kind==Kind::SimulatedController)return QObject::tr("模拟控制器 · %1").arg(
        t.controller.model.empty()?QObject::tr("尚未选型"):QString::fromStdString(t.controller.model));
    if(t.kind==Kind::Serial)return QStringLiteral("%1 · %2 %3%4%5").arg(QString::fromStdString(t.serial.port)).arg(t.serial.baud)
        .arg(t.serial.data_bits).arg(QChar(t.serial.parity)).arg(t.serial.stop_bits);
    if(t.kind==Kind::TcpServer)return QObject::tr("监听 %1:%2").arg(QString::fromStdString(t.local_host)).arg(t.local_port);
    auto address = QStringLiteral("%1:%2").arg(QString::fromStdString(endpoint.host)).arg(endpoint.port);
    if(t.kind==Kind::Udp)address=QStringLiteral("UDP %1:%2 → %3").arg(QString::fromStdString(t.local_host)).arg(t.local_port).arg(address);
    if (matches_endpoint(resource, modbus)) { address += QStringLiteral(" · 站号 %1").arg(endpoint.unit); }
    return address;
}

namespace {
using infrastructure::CommunicationEndpoint;
using infrastructure::CommunicationTransportKind;
using infrastructure::TcpReceiveMode;

void populate_protocols(QComboBox& protocols, bool creating)
{
    const auto add = [&](std::string_view id, const QString& label) {
        protocols.addItem(label, QString::fromUtf8(id));
    };
    add(tcp, QObject::tr("TCP客户端"));
    add("visionpro.tcp.server", QObject::tr("TCP服务端"));
    add("visionpro.udp", QStringLiteral("UDP"));
    add("visionpro.serial", QObject::tr("串口"));
    if (creating) {
        const auto unavailable = [&](const QString& name) {
            protocols.addItem(name);
            auto* item = static_cast<QStandardItemModel*>(protocols.model())->item(protocols.count() - 1);
            item->setEnabled(false);
            item->setToolTip(QObject::tr("当前版本没有此协议的驱动"));
        };
        unavailable(QObject::tr("汇川H2U"));
        unavailable(QObject::tr("基恩士KV"));
        add("visionpro.panasonic.mewtocol.serial", QObject::tr("松下MewTocol"));
        add("visionpro.melsec.3e.binary.tcp", QObject::tr("三菱MC"));
        add("visionpro.melsec.fx1.serial", QObject::tr("三菱FX"));
        add(modbus, QObject::tr("ModBus通信"));
        unavailable(QStringLiteral("EtherNet/IP CIP"));
        add("visionpro.logix.cip.tcp", QStringLiteral("AB EtherNet/IP CIP"));
        add("visionpro.omron.fins.tcp", QObject::tr("欧姆龙Fins TCP"));
        add("visionpro.omron.hostlink.serial", QObject::tr("欧姆龙HostLink"));
        add("visionpro.omron.fins.udp", QObject::tr("欧姆龙Fins UDP"));
        add("visionpro.yokogawa.pclink.ascii.tcp", QObject::tr("横河PClink"));
        unavailable(QObject::tr("西门子S7"));
        unavailable(QObject::tr("西门子S7-200Smart"));
        return;
    }
    add("visionpro.controller.simulated", QObject::tr("模拟控制器"));
    add(modbus, QStringLiteral("Modbus TCP"));
    add("visionpro.modbus.serial", QObject::tr("Modbus 串口"));
    for (const auto& protocol : plc_vendor_adapters) {
        add(protocol.id, QString::fromUtf8(protocol.label));
    }
}

void populate_modes(QComboBox& modes, std::string_view family)
{
    const QSignalBlocker block(&modes);
    modes.clear();
    if (!is_plc_communication_adapter(family)) return;
    if (family == modbus) {
        modes.addItem(QStringLiteral("TcpClient"), QString::fromUtf8(modbus));
        modes.addItem(QObject::tr("串口"), QStringLiteral("visionpro.modbus.serial"));
        return;
    }
    for (const auto& protocol : plc_vendor_adapters) {
        const auto id = protocol.id;
        if (id == family ||
            (family.starts_with("visionpro.melsec.3") && (id.starts_with("visionpro.melsec.3") || id.starts_with("visionpro.melsec.4"))) ||
            (family.starts_with("visionpro.melsec.fx") && id.starts_with("visionpro.melsec.fx")) ||
            (family.starts_with("visionpro.yokogawa.") && id.starts_with("visionpro.yokogawa."))) {
            modes.addItem(QString::fromUtf8(protocol.label), QString::fromUtf8(id));
        }
    }
    if (modes.count() == 1) {
        modes.setItemText(0, family.ends_with(".serial") ? QObject::tr("串口") :
            family.ends_with(".udp") ? QStringLiteral("UDP") : QStringLiteral("TcpClient"));
    }
}

CommunicationEndpoint default_endpoint(std::string_view adapter)
{
    using Kind = CommunicationTransportKind;
    const bool plc = is_plc_communication_adapter(adapter);
    CommunicationEndpoint endpoint{"127.0.0.1", static_cast<std::uint16_t>(plc ? 502 : 9000), 1};
    const auto vendor = std::ranges::find(plc_vendor_adapters, adapter, &PlcAdapterDescriptor::id);
    if (vendor != plc_vendor_adapters.end() && vendor->port) { endpoint.port = static_cast<std::uint16_t>(vendor->port); }
    if (adapter == "visionpro.controller.simulated") { endpoint.transport.kind = Kind::SimulatedController; }
    else if (adapter.ends_with(".serial")) { endpoint.transport.kind = Kind::Serial; }
    else if (adapter == "visionpro.tcp.server") { endpoint.transport.kind = Kind::TcpServer; }
    else if (adapter.ends_with(".udp")) { endpoint.transport.kind = Kind::Udp; }
    if (!plc) { endpoint.receive_mode = TcpReceiveMode::ReadChunk; }
    return endpoint;
}

class EndpointParameters final : public QGroupBox {
public:
    EndpointParameters(QWidget* parent, std::string_view adapter, CommunicationEndpoint initial,
        const ResourceDefinition* existing, const workflow::Solution* draft, bool embedded = false, bool creating = false);
    std::optional<ConfigValue> configuration(const workflow::Solution* draft, QLabel& error);

private:
    CommunicationEndpoint endpoint;
    QCheckBox* confirm_wire{};
    QCheckBox* enabled{};
    QCheckBox* reconnect{};
    PlcAddressFields* addresses{};
    QComboBox* delimiter{};
    QLineEdit* custom{};
};

EndpointParameters::EndpointParameters(QWidget* parent, std::string_view adapter, CommunicationEndpoint initial,
    const ResourceDefinition* existing, const workflow::Solution* draft, bool embedded, bool creating)
    : QGroupBox(embedded ? QString{} : tr("通信参数"), parent), endpoint(std::move(initial))
{
    const bool plc = is_plc_communication_adapter(adapter);
    auto& transport = endpoint.transport;
    const bool server = transport.kind == CommunicationTransportKind::TcpServer;
    const bool udp = transport.kind == CommunicationTransportKind::Udp;
    const bool serial = transport.kind == CommunicationTransportKind::Serial;
    const bool controller = transport.kind == CommunicationTransportKind::SimulatedController;
    if (!embedded) setObjectName("endpointGroup");
    else setStyleSheet("QGroupBox { border:none; padding:0; margin:0; background:transparent; }");
    auto* grid = new QGridLayout(this);
    grid->setAlignment(Qt::AlignTop);
    grid->setContentsMargins(embedded ? 5 : 12, embedded ? 0 : 12, embedded ? 5 : 12, 8);
    grid->setHorizontalSpacing(5);
    grid->setVerticalSpacing(10);
    if (embedded) {
        grid->setColumnStretch(0, 47);
        grid->setColumnStretch(1, 6);
        grid->setColumnStretch(2, 47);
        setMaximumWidth(810);
    } else {
        grid->setColumnMinimumWidth(0, 113);
        grid->setColumnStretch(1, 1);
    }
    int index = 0;
    const auto field = [&](const QString& caption, QWidget* editor) {
        auto* label = new QLabel(caption, this);
        label->setStyleSheet("color:#525862");
        label->setMinimumHeight(29);
        label->setBuddy(editor);
        if (auto* box = qobject_cast<QCheckBox*>(editor)) {
            box->setToolTip(box->text());
            box->setText({});
            box->setAccessibleName(caption);
            box->setProperty("commSwitch", true);
            box->setFixedWidth(35);
        }
        if (embedded) {
            auto* pair = new QHBoxLayout;
            pair->setSpacing(5);
            label->setMinimumWidth(79);
            pair->addWidget(label, 35);
            if (qobject_cast<QCheckBox*>(editor)) {
                auto* slot = new QHBoxLayout;
                slot->addWidget(editor);
                slot->addStretch();
                pair->addLayout(slot, 65);
            } else {
                editor->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
                pair->addWidget(editor, 65);
            }
            grid->addLayout(pair, index / 2, index % 2 * 2);
        } else {
            grid->addWidget(label, index, 0);
            grid->addWidget(editor, index, 1);
        }
        ++index;
        return label;
    };
    if (existing && draft && std::ranges::find(draft->pending_tcp_send_review, existing->id) != draft->pending_tcp_send_review.end()) {
        confirm_wire = new QCheckBox(tr("已确认对端接受纯正文（发送 A 的线上字节为 41）"), this);
        grid->addWidget(confirm_wire, index++, 0, 1, 2);
    }
    const auto text_field = [&](const QString& label, std::string& value) {
        auto* edit = new QLineEdit(QString::fromStdString(value), this);
        field(label, edit);
        connect(edit, &QLineEdit::textChanged, this, [&value](const QString& x) { value = x.trimmed().toStdString(); });
        return edit;
    };
    const auto number_field = [&](const QString& label, auto& value, int min, int max) {
        auto* edit = new QSpinBox(this);
        edit->setRange(min, max);
        edit->setValue(static_cast<int>(value));
        field(label, edit);
        connect(edit, &QSpinBox::valueChanged, this, [&value](int x) { value = static_cast<std::remove_reference_t<decltype(value)>>(x); });
        return edit;
    };
    if (embedded && plc) {
        auto* mode = new QComboBox(this);
        mode->addItem(serial ? tr("串口") : udp ? QStringLiteral("UDP") : QStringLiteral("TcpClient"));
        mode->setObjectName("endpointTransport");
        mode->setToolTip(QString::fromUtf8(adapter));
        field(tr("通信方式"), mode);
    }
    if (server || udp) {
        text_field(tr("本机IP"), transport.local_host)->setObjectName("endpointLocalHost");
        number_field(tr("本机端口"), transport.local_port, 1, 65535)->setObjectName("endpointLocalPort");
    }
    if (!controller && !serial && !server) {
        text_field(tr("目标IP"), endpoint.host)->setObjectName("endpointHost");
        number_field(tr("目标端口"), endpoint.port, 1, 65535)->setObjectName("endpointPort");
    }
    if (plc && !creating && !embedded && !adapter.starts_with("visionpro.melsec.3e.") && adapter != "visionpro.logix.cip.tcp") {
        number_field(tr("默认站号"), endpoint.unit, 0, 255)->setObjectName("endpointUnit");
    }
    if (server && !embedded && !creating) {
        text_field(tr("主动发送到客户 IP"), transport.server_target);
        number_field(tr("主动发送到客户端口"), transport.server_target_port, 0, 65535);
    }
    if (serial) {
        auto& s = transport.serial;
        text_field(tr("串口号"), s.port)->setObjectName("endpointSerialPort");
        number_field(tr("波特率"), s.baud, 1, 4000000);
        number_field(tr("数据位"), s.data_bits, 5, 8);
        number_field(tr("停止位"), s.stop_bits, 1, 2);
        auto* parity = new QComboBox(this);
        parity->addItem(tr("无"), "N");
        parity->addItem(tr("奇"), "O");
        parity->addItem(tr("偶"), "E");
        parity->setCurrentIndex(parity->findData(QString(QChar(s.parity))));
        field(tr("校验位"), parity);
        connect(parity, &QComboBox::currentIndexChanged, this, [&s, parity] { s.parity = parity->currentData().toString().at(0).toLatin1(); });
        if (!plc) { number_field(tr("字符超时(ms)"), s.character_timeout_ms, 1, 60000); }
    }
    if (controller) {
        auto* settings = new QPushButton(this);
        field(tr("控制器型号"), settings);
        const auto title = [this, settings] {
            const auto& model = endpoint.transport.controller.model;
            settings->setText(model.empty() ? tr("选择型号并配置通道…") :
                tr("%1 · 配置通道…").arg(QString::fromStdString(model)));
        };
        title();
        connect(settings, &QPushButton::clicked, this, [this, draft, title] {
            if (edit_controller_settings(this, endpoint.transport.controller, draft)) { title(); }
        });
    }
    if (plc && (embedded || creating)) {
        auto* interval = new QSpinBox(this);
        interval->setObjectName("plcPollInterval");
        const bool polling = endpoint.addresses && std::ranges::any_of(*endpoint.addresses,
            [](const auto& address) { return address.poll_interval_ms.has_value(); });
        interval->setRange(polling || creating ? 1 : 0, 60000);
        if (!interval->minimum()) interval->setSpecialValueText(tr("未设置"));
        interval->setValue(static_cast<int>(endpoint.poll_interval_ms.value_or(0)));
        field(tr("轮询间隔(ms)"), interval);
        connect(interval, &QSpinBox::valueChanged, this, [this](int ms) {
            if (ms) endpoint.poll_interval_ms = static_cast<std::uint32_t>(ms);
            else endpoint.poll_interval_ms.reset();
            if (endpoint.addresses) {
                for (auto& row : *endpoint.addresses)
                    if (row.poll_interval_ms) row.poll_interval_ms = endpoint.poll_interval_ms;
            }
        });
    }
    if (!plc) {
        auto* upload = new QCheckBox(tr("设备消息和字符串触发"), this);
        upload->setObjectName("endpointUpload");
        upload->setChecked(transport.upload);
        field(tr("数据上传"), upload);
        connect(upload, &QCheckBox::toggled, this, [this](bool on) { endpoint.transport.upload = on; });
    }
    if (existing && !endpoint.settings && !embedded) {
        grid->addWidget(new QLabel(tr("旧设备按需连接。请确认启用和掉线重连设置后保存。"), this), index++, 0, 1, 2);
    }
    const auto policy = endpoint.settings.value_or(infrastructure::CommunicationSettings{});
    enabled = new QCheckBox(tr("方案激活时连接"), this);
    enabled->setObjectName(QStringLiteral("endpointEnabled"));
    enabled->setChecked(policy.enabled);
    if (embedded || creating) enabled->hide();
    else field(tr("启用设备"), enabled);
    reconnect = new QCheckBox(tr("掉线后尝试恢复连接"), this);
    reconnect->setObjectName(QStringLiteral("endpointAutoReconnect"));
    reconnect->setChecked(policy.auto_reconnect);
    field(tr("自动重连"), reconnect);
    if (!embedded && !creating) {
        connect(enabled, &QCheckBox::toggled, reconnect, &QWidget::setEnabled);
        reconnect->setEnabled(enabled->isChecked());
    }
    if (plc) {
        if (!embedded && !creating) {
            addresses = new PlcAddressFields(endpoint.addresses, endpoint.poll_interval_ms, draft, existing, this, adapter);
            grid->addWidget(new QLabel(tr("PLC 地址表"), this), index++, 0, 1, 2);
            grid->addWidget(addresses, index++, 0, 1, 2);
        }
    } else if (!controller) {
        auto* ending = new QCheckBox(this);
        ending->setObjectName("endpointUseDelimiter");
        field(tr("接收结束符"), ending);
        delimiter = new QComboBox(this);
        delimiter->setObjectName(QStringLiteral("tcpReceiveDelimiter"));
        delimiter->addItem(udp ? tr("无 · 按数据报") : serial ? tr("无 · 按字符间超时") : tr("无 · 按本次读取"));
        delimiter->addItem(QStringLiteral("\\r"), QByteArray(1, '\r'));
        delimiter->addItem(QStringLiteral("\\n"), QByteArray(1, '\n'));
        delimiter->addItem(QStringLiteral("\\r\\n"), QByteArray("\r\n"));
        delimiter->addItem(tr("自定义"));
        custom = new QLineEdit(this);
        custom->setObjectName(QStringLiteral("tcpDelimiterBytes"));
        custom->setPlaceholderText(QStringLiteral("例如 00 FF，1～256 个十六进制字节"));
        if (endpoint.receive_delimiter) {
            const auto& bytes = *endpoint.receive_delimiter;
            const QByteArray value(reinterpret_cast<const char*>(bytes.data()), static_cast<qsizetype>(bytes.size()));
            const int mode = delimiter->findData(value);
            delimiter->setCurrentIndex(mode < 0 ? 4 : mode);
            custom->setText(QString::fromLatin1(value.toHex(' ').toUpper()));
        }
        if (existing && endpoint.receive_mode == TcpReceiveMode::Unspecified) {
            delimiter->setPlaceholderText(tr("旧长度头：请选择对端支持的接收方式"));
            delimiter->setCurrentIndex(-1);
        }
        auto* caption = field(tr("结束符"), delimiter);
        auto* custom_caption = field(tr("自定义结束符"), custom);
        const auto show_boundary = [this, caption, custom_caption, ending](int mode) {
            const QSignalBlocker block(ending);
            ending->setChecked(mode > 0);
            caption->setVisible(mode != 0);
            delimiter->setVisible(mode != 0);
            custom_caption->setVisible(mode == 4);
            custom->setVisible(mode == 4);
            ending->setToolTip(delimiter->itemText(mode));
        };
        connect(ending, &QCheckBox::toggled, this, [this](bool on) {
            delimiter->setCurrentIndex(on ? 3 : 0);
        });
        connect(delimiter, &QComboBox::currentIndexChanged, this, show_boundary);
        show_boundary(delimiter->currentIndex());
    }
}

std::optional<ConfigValue> EndpointParameters::configuration(const workflow::Solution* draft, QLabel& error)
{
    if (confirm_wire && !confirm_wire->isChecked()) {
        error.setText(tr("请先确认对端接受移除长度头后的报文。"));
        return {};
    }
    if (endpoint.transport.kind == CommunicationTransportKind::SimulatedController) {
        const auto issues = infrastructure::controller_issues(endpoint.transport.controller, draft);
        if (!issues.empty()) { error.setText(QString::fromStdString(issues.front())); return {}; }
        endpoint.receive_mode = TcpReceiveMode::ReadChunk;
        endpoint.receive_delimiter.reset();
    }
    endpoint.settings = infrastructure::CommunicationSettings{enabled->isChecked(), reconnect->isChecked()};
    if (addresses) {
        endpoint.addresses = addresses->values();
        endpoint.poll_interval_ms = addresses->poll_interval();
    }
    if (delimiter) {
        if (delimiter->currentIndex() < 0) {
            error.setText(tr("请先选择对端支持的接收方式。"));
            return {};
        }
        endpoint.receive_delimiter.reset();
        endpoint.receive_mode = TcpReceiveMode::ReadChunk;
        if (delimiter->currentIndex() > 0) {
            auto bytes = delimiter->currentData().toByteArray();
            if (delimiter->currentIndex() == 4) {
                const auto input = custom->text().trimmed();
                static const QRegularExpression hex(QStringLiteral("^(?:[0-9a-fA-F]{2}\\s*)+$"));
                if (!hex.match(input).hasMatch() || (bytes = QByteArray::fromHex(input.toLatin1())).size() > 256) {
                    error.setText(tr("请填写 1～256 个完整的十六进制字节，例如 00 FF。"));
                    custom->setFocus();
                    return {};
                }
            }
            endpoint.receive_mode = TcpReceiveMode::Delimiter;
            endpoint.receive_delimiter.emplace(bytes.begin(), bytes.end());
        }
    }
    auto config = infrastructure::communication_config(endpoint);
    if (const auto* failure = std::get_if<Diagnostic>(&config)) {
        error.setText(QString::fromStdString(failure->message));
        return {};
    }
    return std::get<ConfigValue>(std::move(config));
}
} // namespace

QWidget* endpoint_fields(QWidget* parent, const ResourceDefinition& device, bool editable,
    std::function<bool(ResourceDefinition)> save)
{
    auto parsed = infrastructure::communication_endpoint(device);
    const auto* endpoint = std::get_if<CommunicationEndpoint>(&parsed);
    if (!endpoint || endpoint->transport.kind == CommunicationTransportKind::SimulatedController) return nullptr;
    const auto adapter = std::get<DeviceResource>(device.location).adapter.text();
    auto* panel = new QWidget(parent);
    panel->setObjectName("endpointFields");
    auto* layout = new QVBoxLayout(panel);
    layout->setContentsMargins(0, 0, 0, 0);
    auto* fields = new EndpointParameters(panel, adapter, *endpoint, &device, nullptr, true);
    layout->addWidget(fields);
    auto* error = new QLabel(panel);
    error->setObjectName("endpointError");
    error->setWordWrap(true);
    error->hide();
    layout->addWidget(error);
    layout->addStretch();
    const bool locked = !editable || !endpoint->settings || (endpoint->receive_mode == TcpReceiveMode::Unspecified
        && !is_plc_communication_adapter(adapter));
    fields->setEnabled(!locked);
    if (locked) return panel;

    const auto apply = [fields, error, device, save = std::move(save)] {
        auto config = fields->configuration(nullptr, *error);
        if (!config) { error->show(); return; }
        auto changed = device;
        std::get<DeviceResource>(changed.location).configuration = std::move(*config);
        const auto check = infrastructure::communication_endpoint(changed);
        if (const auto* issue = std::get_if<Diagnostic>(&check)) {
            error->setText(QString::fromStdString(issue->message));
            error->show();
            return;
        }
        if (!save(std::move(changed))) error->setText(QObject::tr("未能保存设备参数。"));
        else error->clear();
        error->setVisible(!error->text().isEmpty());
    };
    const bool on = endpoint->settings->enabled;
    for (auto* edit : fields->findChildren<QLineEdit*>(Qt::FindDirectChildrenOnly)) {
        if (edit->objectName() != "tcpDelimiterBytes") edit->setDisabled(on);
        QObject::connect(edit, &QLineEdit::editingFinished, fields, [edit, apply] {
            if (edit->isModified()) { edit->setModified(false); apply(); }
        });
    }
    for (auto* number : fields->findChildren<QSpinBox*>()) {
        number->setDisabled(on);
        number->setKeyboardTracking(false);
        QObject::connect(number, &QSpinBox::valueChanged, fields, apply);
    }
    for (auto* combo : fields->findChildren<QComboBox*>()) {
        if (combo->objectName() != "tcpReceiveDelimiter") combo->setDisabled(on || combo->objectName() == "endpointTransport");
        QObject::connect(combo, &QComboBox::currentIndexChanged, fields, apply);
    }
    for (auto* box : fields->findChildren<QCheckBox*>()) {
        if (box->objectName() != "endpointUseDelimiter") QObject::connect(box, &QCheckBox::toggled, fields, apply);
    }
    return panel;
}

std::optional<ResourceDefinition> create_controller_endpoint(QWidget* parent, const workflow::Solution& draft)
{
    QDialog dialog(parent);
    dialog.setObjectName("controllerEditor");
    auto* root = new QVBoxLayout(&dialog);
    root->setContentsMargins(0, 0, 0, 0);
    root->setSpacing(0);
    add_communication_title(dialog, *root, QObject::tr("控制器管理"));
    auto* body = new QVBoxLayout;
    body->setContentsMargins(21, 17, 21, 17);
    root->addLayout(body);
    auto* group = new QGroupBox(QObject::tr("控制器协议"));
    group->setObjectName("endpointGroup");
    body->addWidget(group);
    auto* grid = new QGridLayout(group);
    grid->setColumnMinimumWidth(0, 113);
    grid->setColumnStretch(1, 1);
    grid->setHorizontalSpacing(5);
    grid->setVerticalSpacing(10);
    auto* brand = new QComboBox;
    brand->setObjectName("controllerBrand");
    for (const auto& model : infrastructure::controller_models()) {
        const auto id = QString::fromUtf8(model.name);
        brand->addItem(model.name == "HKR" ? QObject::tr("HKR光源控制器") : id, id);
    }
    auto* name = new QLineEdit;
    name->setObjectName("endpointName");
    grid->addWidget(new QLabel(QObject::tr("品牌")), 0, 0);
    grid->addWidget(brand, 0, 1);
    grid->addWidget(new QLabel(QObject::tr("设备名称")), 1, 0);
    grid->addWidget(name, 1, 1);
    auto* hint = new QLabel(QObject::tr("光源与 IO 参数仅用于模拟。"));
    hint->setProperty("commMuted", true);
    grid->addWidget(hint, 2, 0, 1, 2);
    auto* error = new QLabel;
    error->setObjectName("endpointError");
    error->setTextFormat(Qt::PlainText);
    error->setWordWrap(true);
    error->hide();
    body->addWidget(error);
    const auto used = [&draft](const QString& text) {
        return std::ranges::any_of(draft.resources, [&](const auto& d) {
            return d.kind == ResourceKind::Device && QString::fromStdString(d.name) == text;
        });
    };
    QString suggestion;
    const auto suggest = [&] {
        if (suggestion != name->text()) return;
        suggestion = brand->currentText();
        for (int i = 2; used(suggestion); ++i) suggestion = brand->currentText() + QString::number(i);
        name->setText(suggestion);
    };
    suggest();
    QObject::connect(brand, &QComboBox::currentIndexChanged, &dialog, suggest);
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    buttons->button(QDialogButtonBox::Ok)->setText(QObject::tr("创建"));
    buttons->button(QDialogButtonBox::Cancel)->setText(QObject::tr("取消"));
    add_communication_footer(*root, buttons);
    std::optional<ResourceDefinition> result;
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    QObject::connect(buttons, &QDialogButtonBox::accepted, &dialog, [&] {
        const auto title = name->text().trimmed();
        if (title.isEmpty() || used(title)) {
            error->setText(title.isEmpty() ? QObject::tr("请填写设备名称。") : QObject::tr("设备名称已存在。"));
            error->show();
            name->setFocus();
            name->selectAll();
            return;
        }
        constexpr std::string_view id = "visionpro.controller.simulated";
        auto endpoint = default_endpoint(id);
        endpoint.settings = infrastructure::CommunicationSettings{false, false};
        auto& settings = endpoint.transport.controller;
        settings.model = brand->currentData().toString().toStdString();
        const auto* model = infrastructure::controller_model(settings.model);
        if (!model) return;
        settings.input_count = model->inputs ? 4 : 0;
        settings.output_count = model->outputs ? 4 : 0;
        settings.poll = false;
        settings.channels.resize(std::max(model->lights, settings.output_count));
        auto config = infrastructure::communication_config(endpoint);
        auto key = IdFactory::generate<ResourceId>();
        if (const auto* issue = std::get_if<Diagnostic>(&config)) {
            error->setText(QString::fromStdString(issue->message));
            error->show();
            return;
        }
        if (const auto* issue = std::get_if<Diagnostic>(&key)) {
            error->setText(QString::fromStdString(issue->message));
            error->show();
            return;
        }
        result.emplace(ResourceDefinition{std::get<ResourceId>(key), title.toStdString(), ResourceKind::Device,
            DeviceResource{std::get<SchemaId>(SchemaIdFactory::parse<SchemaId>(id)), std::get<ConfigValue>(std::move(config))}});
        dialog.accept();
    });
    dialog.setFixedWidth(422);
    dialog.exec();
    return result;
}

std::optional<ResourceDefinition> edit_endpoint(QWidget* parent, std::string_view adapter, const ResourceDefinition* existing,
    const workflow::Solution* draft)
{
    if (existing) { adapter = std::get<DeviceResource>(existing->location).adapter.text(); }
    const bool choose_protocol = adapter.empty() && !existing;
    QDialog dialog(parent);
    dialog.setObjectName("endpointEditor");
    auto* outer = new QVBoxLayout(&dialog);
    outer->setContentsMargins(0, 0, 0, 0);
    outer->setSpacing(0);
    add_communication_title(dialog, *outer, QObject::tr("设备管理"));
    auto* layout = new QVBoxLayout;
    layout->setContentsMargins(14, 10, 14, 12);
    layout->setSpacing(8);
    outer->addLayout(layout);
    auto* identity = new QGroupBox(QObject::tr("通信协议"), &dialog);
    identity->setObjectName("endpointGroup");
    auto* form = new QGridLayout(identity);
    form->setContentsMargins(12, 12, 12, 8);
    form->setHorizontalSpacing(5);
    form->setVerticalSpacing(10);
    form->setColumnMinimumWidth(0, 113);
    form->setColumnStretch(1, 1);
    auto* protocols = new QComboBox(identity);
    protocols->setObjectName("endpointProtocol");
    populate_protocols(*protocols, choose_protocol);
    protocols->setMaxVisibleItems(14);
    if (!choose_protocol) {
        const int index = protocols->findData(QString::fromUtf8(adapter));
        if (index < 0) {
            communication_notice(parent, QObject::tr("设备管理"), QObject::tr("不支持的通信协议 %1").arg(QString::fromUtf8(adapter)));
            return {};
        }
        protocols->setCurrentIndex(index);
        protocols->setEnabled(false);
    }
    dialog.setWindowTitle(choose_protocol ? QObject::tr("设备管理") :
        (existing ? QObject::tr("编辑 %1") : QObject::tr("新建 %1")).arg(protocols->currentText()));
    auto* name = new QLineEdit(identity);
    name->setObjectName("endpointName");
    const auto row = [form, identity](int index, const QString& title, QWidget* field) {
        auto* label = new QLabel(title, identity);
        label->setStyleSheet("color:#525862");
        label->setBuddy(field);
        form->addWidget(label, index, 0);
        form->addWidget(field, index, 1);
        return label;
    };
    row(0, QObject::tr("协议类型"), protocols);
    row(1, QObject::tr("设备名称"), name);
    auto* modes = new QComboBox(identity);
    modes->setObjectName("endpointTransport");
    auto* mode_label = row(2, QObject::tr("通信方式"), modes);
    mode_label->hide();
    modes->hide();
    const auto protocol_id = [=] {
        return (modes->count() ? modes : protocols)->currentData().toString().toStdString();
    };
    identity->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Fixed);
    layout->addWidget(identity);
    auto* scroll = new QScrollArea(&dialog);
    scroll->viewport()->setAutoFillBackground(false);
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setWidgetResizable(true);
    layout->addWidget(scroll, 1);
    auto* error = new QLabel(&dialog);
    error->setObjectName("endpointError");
    error->setTextFormat(Qt::PlainText);
    error->setWordWrap(true);
    layout->addWidget(error);
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
    buttons->button(QDialogButtonBox::Ok)->setText(existing ? QObject::tr("确定") : QObject::tr("创建"));
    buttons->button(QDialogButtonBox::Cancel)->setText(QObject::tr("取消"));
    add_communication_footer(*outer, buttons);

    const auto name_used = [draft](const QString& title) {
        return draft && std::ranges::any_of(draft->resources, [&](const ResourceDefinition& r) {
            return (matches_endpoint(r, tcp) || matches_endpoint(r, modbus)) && QString::fromStdString(r.name) == title;
        });
    };
    QString suggestion;
    EndpointParameters* parameters{};
    const auto show_parameters = [&](CommunicationEndpoint endpoint) {
        const auto id = protocol_id();
        if (!existing && name->text() == suggestion) {
            const auto base = protocols->currentText();
            suggestion = base;
            for (int i = 2; name_used(suggestion); ++i) { suggestion = base + QString::number(i); }
            name->setText(suggestion);
        }
        error->hide();
        // Replacing the scroll widget also drops all fields and connections of the previous protocol.
        parameters = new EndpointParameters(scroll, id, std::move(endpoint), existing, draft, false, choose_protocol);
        scroll->setWidget(parameters);
        parameters->setAutoFillBackground(false);
        const auto available = dialog.screen()->availableGeometry();
        const bool plc = !choose_protocol && is_plc_communication_adapter(id);
        const auto resize_dialog = [&, plc] {
            identity->ensurePolished();
            parameters->ensurePolished();
            form->invalidate();
            parameters->layout()->invalidate();
            const int height = parameters->sizeHint().height() + identity->sizeHint().height()
                + outer->itemAt(0)->sizeHint().height() + outer->itemAt(2)->sizeHint().height()
                + layout->contentsMargins().top() + layout->contentsMargins().bottom() + layout->spacing();
            dialog.resize(QSize(plc ? 950 : 422, height).boundedTo(dialog.screen()->availableGeometry().size() - QSize(32, 64)));
        };
        if (auto* delimiter = parameters->findChild<QComboBox*>("tcpReceiveDelimiter"))
            QObject::connect(delimiter, &QComboBox::currentIndexChanged, parameters, resize_dialog);
        resize_dialog();
        if (dialog.isVisible()) {
            const auto frame = dialog.frameGeometry();
            const QPoint overflow(std::max(0, frame.right() - available.right()), std::max(0, frame.bottom() - available.bottom()));
            if (!overflow.isNull()) { dialog.move(frame.topLeft() - overflow); }
        }
    };
    if (existing) {
        auto parsed = infrastructure::communication_endpoint(*existing);
        if (const auto* failure = std::get_if<Diagnostic>(&parsed)) {
            communication_notice(parent, dialog.windowTitle(), QString::fromStdString(failure->message));
            return {};
        }
        name->setText(QString::fromStdString(existing->name));
        show_parameters(std::get<CommunicationEndpoint>(std::move(parsed)));
    } else {
        const auto choose = [&] {
            const auto id = protocol_id();
            auto endpoint = default_endpoint(id);
            if (choose_protocol) {
                endpoint.settings = infrastructure::CommunicationSettings{false, false};
                if (is_plc_communication_adapter(id)) {
                    endpoint.poll_interval_ms = 10;
                } else {
                    endpoint.transport.upload = true;
                    endpoint.transport.local_port = 7920;
                    endpoint.transport.serial.character_timeout_ms = 50;
                    endpoint.port = 7920;
                }
            }
            show_parameters(std::move(endpoint));
        };
        choose();
        if (choose_protocol) {
            QObject::connect(protocols, &QComboBox::currentIndexChanged, &dialog, [&, choose] {
                populate_modes(*modes, protocols->currentData().toString().toStdString());
                mode_label->setVisible(modes->count() != 0);
                modes->setVisible(modes->count() != 0);
                choose();
            });
            QObject::connect(modes, &QComboBox::currentIndexChanged, &dialog, choose);
        }
    }
    std::optional<ResourceDefinition> selected;
    QObject::connect(buttons, &QDialogButtonBox::accepted, &dialog, [&] {
        const auto title = name->text().trimmed();
        if (title.isEmpty() || (!existing && name_used(title))) {
            error->setText(title.isEmpty() ? QObject::tr("请填写设备名称。") : QObject::tr("设备名称已存在，请更换名称。"));
            error->show();
            name->setFocus();
            name->selectAll();
            return;
        }
        auto config = parameters->configuration(draft, *error);
        if (!config) { error->show(); return; }
        const auto id = existing ? Result<ResourceId>{existing->id} : IdFactory::generate<ResourceId>();
        if (const auto* failure = std::get_if<Diagnostic>(&id)) {
            error->setText(QString::fromStdString(failure->message));
            error->show();
            return;
        }
        const auto protocol = choose_protocol ? protocol_id() : std::string(adapter);
        selected.emplace(ResourceDefinition{std::get<ResourceId>(id), title.toStdString(), ResourceKind::Device,
            DeviceResource{std::get<SchemaId>(SchemaIdFactory::parse<SchemaId>(protocol)), std::move(*config)}});
        const auto published = infrastructure::communication_endpoint(*selected);
        if (const auto* reason = std::get_if<Diagnostic>(&published)) {
            error->setText(QString::fromStdString(reason->message));
            error->show();
            selected.reset();
            return;
        }
        dialog.accept();
    });
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    dialog.exec();
    return selected;
}

} // namespace visionpro::ui
