#include <visionpro/workflow/model.hpp>
#include "endpoint_editor.hpp"
#include "plc_address_fields.hpp"
#include "controller_editor.hpp"

#include <visionpro/core/id_factory.hpp>
#include <visionpro/core/schema_id_factory.hpp>
#include <visionpro/infrastructure/communication.hpp>

#include <QCheckBox>
#include <QComboBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPushButton>
#include <QRegularExpression>
#include <QSpinBox>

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

std::optional<ResourceDefinition> edit_endpoint(QWidget* parent, std::string_view adapter, const ResourceDefinition* existing,
    const workflow::Solution* draft)
{
    using Kind=infrastructure::CommunicationTransportKind;
    if(existing)adapter=std::get<DeviceResource>(existing->location).adapter.text();
    const bool plc = is_plc_communication_adapter(adapter);
    QDialog dialog(parent);
    const bool serial=adapter.ends_with(".serial"),server=adapter=="visionpro.tcp.server",udp=adapter.ends_with(".udp");
    const bool controller=adapter=="visionpro.controller.simulated";
    const auto vendor=std::ranges::find(plc_vendor_adapters,adapter,&PlcAdapterDescriptor::id);
    const auto protocol=vendor!=plc_vendor_adapters.end()?QString::fromUtf8(vendor->label):
        controller?QObject::tr("模拟控制器"):adapter==modbus?QStringLiteral("Modbus TCP"):
        adapter=="visionpro.modbus.serial"?QObject::tr("Modbus 串口"):
        plc?QString::fromUtf8(adapter):serial?QObject::tr("串口"):server?QObject::tr("TCP 服务端"):udp?QStringLiteral("UDP"):QObject::tr("TCP 客户端");
    dialog.setWindowTitle((existing ? QStringLiteral("编辑 %1") : QStringLiteral("新建 %1")).arg(protocol));
    infrastructure::CommunicationEndpoint endpoint{"127.0.0.1", static_cast<std::uint16_t>(plc ? 502 : 9000), 1};
    if(vendor!=plc_vendor_adapters.end() && vendor->port)endpoint.port=static_cast<std::uint16_t>(vendor->port);
    endpoint.transport.kind=controller?Kind::SimulatedController:serial?Kind::Serial:server?Kind::TcpServer:udp?Kind::Udp:Kind::TcpClient;
    if(!plc)endpoint.receive_mode=infrastructure::TcpReceiveMode::ReadChunk;
    if (existing) {
        auto parsed = infrastructure::communication_endpoint(*existing);
        if (const auto* failure = std::get_if<Diagnostic>(&parsed)) {
            QMessageBox::warning(parent, dialog.windowTitle(), QString::fromStdString(failure->message));
            return {};
        }
        endpoint = std::get<infrastructure::CommunicationEndpoint>(std::move(parsed));
    }
    auto* form = new QFormLayout(&dialog);
    QCheckBox* confirm_wire=nullptr;
    if(existing && draft && std::ranges::find(draft->pending_tcp_send_review,existing->id)!=draft->pending_tcp_send_review.end()) {
        confirm_wire=new QCheckBox(QObject::tr("已确认对端接受纯正文（发送 A 的线上字节为 41）"),&dialog);
        form->addRow(QObject::tr("旧发送节点带四字节长度头"),confirm_wire);
    }
    auto* name = new QLineEdit(existing ? QString::fromStdString(existing->name) : protocol, &dialog);
    name->setObjectName(QStringLiteral("endpointName"));
    auto* host = new QLineEdit(QString::fromStdString(endpoint.host), &dialog);
    host->setObjectName(QStringLiteral("endpointHost"));
    auto* port = new QSpinBox(&dialog);
    port->setObjectName(QStringLiteral("endpointPort"));
    port->setRange(1, 65535);
    port->setValue(endpoint.port);
    auto* unit = new QSpinBox(&dialog);
    unit->setObjectName(QStringLiteral("endpointUnit"));
    unit->setRange(0, 255);
    unit->setValue(endpoint.unit);
    form->addRow(QStringLiteral("设备名称"), name);
    form->addRow(QStringLiteral("目标 IP"), host);
    form->addRow(QStringLiteral("目标端口"), port);
    form->setRowVisible(host,!controller && !serial && !server);
    form->setRowVisible(port,!controller && !serial && !server);
    if (plc && !adapter.starts_with("visionpro.melsec.3e.") && adapter!="visionpro.logix.cip.tcp") {
        form->addRow(QStringLiteral("默认站号"), unit);
    }
    else { unit->hide(); }
    auto& transport=endpoint.transport;
    auto text_field=[&](QString label,std::string& value){
        auto* edit=new QLineEdit(QString::fromStdString(value),&dialog);form->addRow(label,edit);
        QObject::connect(edit,&QLineEdit::textChanged,&dialog,[&value](const QString& x){value=x.trimmed().toStdString();});
    };
    auto number_field=[&](QString label,auto& value,int min,int max){
        auto* edit=new QSpinBox(&dialog);edit->setRange(min,max);edit->setValue(static_cast<int>(value));form->addRow(label,edit);
        QObject::connect(edit,&QSpinBox::valueChanged,&dialog,[&value](int x){value=static_cast<std::remove_reference_t<decltype(value)>>(x);});
    };
    if(server || udp){
        text_field(QObject::tr("本机 IP"),transport.local_host);number_field(QObject::tr("本机端口"),transport.local_port,1,65535);
    }
    if(server){
        text_field(QObject::tr("主动发送到客户 IP"),transport.server_target);
        number_field(QObject::tr("主动发送到客户端口"),transport.server_target_port,0,65535);
    }
    if(serial){
        auto& s=transport.serial;
        text_field(QObject::tr("串口号"),s.port);number_field(QObject::tr("波特率"),s.baud,1,4000000);
        number_field(QObject::tr("数据位"),s.data_bits,5,8);number_field(QObject::tr("停止位"),s.stop_bits,1,2);
        auto* parity=new QComboBox(&dialog);parity->addItems({QStringLiteral("N"),QStringLiteral("E"),QStringLiteral("O")});
        parity->setCurrentText(QString(QChar(s.parity)));form->addRow(QObject::tr("校验（无／偶／奇）"),parity);
        QObject::connect(parity,&QComboBox::currentTextChanged,&dialog,[&s](const QString& x){s.parity=x.at(0).toLatin1();});
        if(!plc)number_field(QObject::tr("字符间超时 (ms)"),s.character_timeout_ms,1,60000);
    }
    if(controller){
        auto* settings=new QPushButton(&dialog);form->addRow(QObject::tr("控制器型号"),settings);
        const auto title=[&transport,settings]{
            settings->setText(transport.controller.model.empty()?QObject::tr("选择型号并配置通道…"):
                QObject::tr("%1 · 配置通道…").arg(QString::fromStdString(transport.controller.model)));
        };
        title();
        QObject::connect(settings,&QPushButton::clicked,&dialog,[&,title]{ if(edit_controller_settings(&dialog,transport.controller,draft)) title(); });
    }
    if(!plc){
        auto* upload=new QCheckBox(QObject::tr("数据上传（设备消息和字符串触发）"),&dialog);
        upload->setChecked(transport.upload);form->addRow(upload);
        QObject::connect(upload,&QCheckBox::toggled,&dialog,[&](bool on){transport.upload=on;});
    }
    const bool legacy = existing && !endpoint.settings;
    if (legacy) form->addRow(new QLabel(QObject::tr("旧设备按需连接。请确认启用和掉线重连设置后保存。"), &dialog));
    const auto policy = endpoint.settings.value_or(infrastructure::CommunicationSettings{});
    auto* enabled = new QCheckBox(QStringLiteral("启用设备，方案激活时连接"), &dialog);
    enabled->setObjectName(QStringLiteral("endpointEnabled"));
    enabled->setChecked(policy.enabled);
    form->addRow(enabled);
    auto* reconnect = new QCheckBox(QStringLiteral("掉线后自动重连"), &dialog);
    reconnect->setObjectName(QStringLiteral("endpointAutoReconnect"));
    reconnect->setChecked(policy.auto_reconnect);
    form->addRow(reconnect);
    const auto update_controls = [&] {
        reconnect->setEnabled(enabled->isChecked());
    };
    QObject::connect(enabled, &QCheckBox::toggled, &dialog, update_controls);
    update_controls();
    PlcAddressFields* addresses = nullptr;
    QComboBox* delimiter = nullptr;
    QLineEdit* custom = nullptr;
    if (plc) {
        addresses = new PlcAddressFields(endpoint.addresses, endpoint.poll_interval_ms, draft, existing, &dialog,adapter);
        form->addRow(QStringLiteral("PLC 地址表"), addresses);
        dialog.resize(880, dialog.sizeHint().height());
    } else if(!controller) {
        delimiter = new QComboBox(&dialog);
        delimiter->setObjectName(QStringLiteral("tcpReceiveDelimiter"));
        delimiter->addItem(QStringLiteral("按本次读取"));
        delimiter->addItem(QStringLiteral("按结束符 · CR 回车"), QByteArray(1, '\r'));
        delimiter->addItem(QStringLiteral("按结束符 · LF 换行"), QByteArray(1, '\n'));
        delimiter->addItem(QStringLiteral("按结束符 · CRLF 回车换行"), QByteArray("\r\n"));
        delimiter->addItem(QStringLiteral("按结束符 · 自定义字节"));
        custom = new QLineEdit(&dialog);
        custom->setObjectName(QStringLiteral("tcpDelimiterBytes"));
        custom->setPlaceholderText(QStringLiteral("例如 00 FF，1～256 个十六进制字节"));
        if (endpoint.receive_delimiter) {
            const auto& bytes = *endpoint.receive_delimiter;
            const QByteArray value(reinterpret_cast<const char*>(bytes.data()), static_cast<qsizetype>(bytes.size()));
            const int index = delimiter->findData(value);
            delimiter->setCurrentIndex(index < 0 ? 4 : index);
            custom->setText(QString::fromLatin1(value.toHex(' ').toUpper()));
        }
        if (existing && endpoint.receive_mode == infrastructure::TcpReceiveMode::Unspecified) { delimiter->setPlaceholderText(QObject::tr("旧长度头：请选择对端支持的接收方式")); delimiter->setCurrentIndex(-1); }
        form->addRow(QStringLiteral("接收方式"), delimiter);
        auto* chunk_hint = new QLabel(&dialog);
        chunk_hint->setWordWrap(true);
        form->addRow(chunk_hint);
        form->addRow(QStringLiteral("结束符字节"), custom);
        const auto show_boundary=[=](int index){
            const auto description=udp ? (index==0?QObject::tr("每份 UDP 数据报单独交付。"):
                QObject::tr("在每份 UDP 数据报内按结束符拆包。不同数据报之间不拼接。")) :
                serial ? (index==0?QObject::tr("字符间停顿达到设定的超时后，交付已收到的串口数据。"):
                QObject::tr("收到完整结束符才交付一条串口报文。")) :
                (index==0?QObject::tr("TCP 每次非空读取交付一次，可能只收到半条指令，也可能收到多条。"):
                QObject::tr("TCP 按结束符交付完整报文，结束符可分次到达。"));
            chunk_hint->setText(description);
            form->setRowVisible(chunk_hint,index>=0);
            form->setRowVisible(custom,index==4);
        };
        QObject::connect(delimiter,&QComboBox::currentIndexChanged,&dialog,show_boundary);
        show_boundary(delimiter->currentIndex());
    }
    auto* error = new QLabel(&dialog);
    error->setObjectName(QStringLiteral("endpointError"));
    error->setWordWrap(true);
    form->addRow(error);
    error->hide();
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
    form->addRow(buttons);
    std::optional<ResourceDefinition> selected;
    QObject::connect(buttons, &QDialogButtonBox::accepted, &dialog, [&] {
        if(confirm_wire && !confirm_wire->isChecked()) {
            error->setText(QObject::tr("请先确认对端接受移除长度头后的报文。")); error->show(); return;
        }
        const auto title = name->text().trimmed();
        if(controller) {
            const auto issues=infrastructure::controller_issues(transport.controller,draft);
            if(!issues.empty()){error->setText(QString::fromStdString(issues.front()));error->show();return;}
        }
        const infrastructure::CommunicationSettings settings{enabled->isChecked(), reconnect->isChecked()};
        if (delimiter && delimiter->currentIndex()<0) { error->setText(QObject::tr("请先选择对端支持的接收方式。")); error->show(); return; }
        std::optional<std::vector<std::uint8_t>> bytes;
        if (delimiter && delimiter->currentIndex() > 0 && delimiter->currentIndex() < 5) {
            auto data = delimiter->currentData().toByteArray();
            if (delimiter->currentIndex() == 4) {
                const auto input = custom->text().trimmed();
                static const QRegularExpression hex(QStringLiteral("^(?:[0-9a-fA-F]{2}\\s*)+$"));
                if (!hex.match(input).hasMatch() || (data = QByteArray::fromHex(input.toLatin1())).size() > 256) {
                    error->setText(QStringLiteral("请填写 1～256 个完整的十六进制字节，例如 00 FF。"));
                    error->show();
                    custom->setFocus();
                    return;
                }
            }
            bytes.emplace(data.begin(), data.end());
        }
        endpoint.host=host->text().trimmed().toStdString();endpoint.port=static_cast<std::uint16_t>(port->value());
        endpoint.unit=static_cast<std::uint8_t>(unit->value());endpoint.settings=settings;
        endpoint.addresses=addresses?addresses->values():infrastructure::PlcAddressTable{};
        endpoint.poll_interval_ms=addresses?addresses->poll_interval():std::nullopt;endpoint.receive_delimiter=bytes;
        endpoint.receive_mode=controller || (delimiter && delimiter->currentIndex()==0)?infrastructure::TcpReceiveMode::ReadChunk:
            bytes?infrastructure::TcpReceiveMode::Delimiter:infrastructure::TcpReceiveMode::Unspecified;
        auto config=infrastructure::communication_config(endpoint);
        if (title.isEmpty() || std::holds_alternative<Diagnostic>(config)) {
            error->setText(title.isEmpty() ? QStringLiteral("请填写设备名称。") : QString::fromStdString(std::get<Diagnostic>(config).message));
            error->show();
            return;
        }
        const auto id = existing ? Result<ResourceId>{existing->id} : IdFactory::generate<ResourceId>();
        if (const auto* failure = std::get_if<Diagnostic>(&id)) {
            error->setText(QString::fromStdString(failure->message));
            error->show();
            return;
        }
        selected.emplace(ResourceDefinition{std::get<ResourceId>(id), title.toStdString(), ResourceKind::Device,
            DeviceResource{std::get<SchemaId>(SchemaIdFactory::parse<SchemaId>(adapter)), std::get<ConfigValue>(std::move(config))}});
        const auto published=infrastructure::communication_endpoint(*selected);
        if(auto* reason=std::get_if<Diagnostic>(&published)){
            error->setText(QString::fromStdString(reason->message));error->show();selected.reset();return;
        }
        dialog.accept();
    });
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    dialog.exec();
    return selected;
}

} // namespace visionpro::ui
