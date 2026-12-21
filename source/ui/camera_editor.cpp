#include "camera_editor.hpp"
#include "workspace_appearance.hpp"
#include "device_reference_editor.hpp"
#include "camera_profile_editor.hpp"
#include <QFileDialog>
#include <QDir>
#include <QSignalBlocker>
#include <QTimer>
#include "background_result.hpp"

#include <visionpro/core/id_factory.hpp>
#include <visionpro/core/schema_id_factory.hpp>
#include <visionpro/infrastructure/camera.hpp>
#include <visionpro/infrastructure/mvs_camera.hpp>

#include <QCheckBox>
#include <QComboBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QScrollArea>
#include <QVBoxLayout>
#include <QDoubleSpinBox>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QLineEdit>
#include <QLabel>
#include <QStandardItemModel>
#include <QMessageBox>
#include <QPushButton>
#include <QSpinBox>
#include <limits>
#include <cmath>

namespace visionpro::ui {
namespace {
using namespace core;
using namespace workflow;
constexpr auto simulated = "visionpro.camera.simulated";
constexpr auto mvs = "visionpro.camera.mvs";

void add_modes(QComboBox* combo, CameraMode selected)
{
    for (const auto& [name, mode] : {std::pair{"单次采集", CameraMode::Single}, {"连续采集", CameraMode::Continuous},
             {"软触发", CameraMode::Software}, {"硬触发", CameraMode::Hardware}}) {
        combo->addItem(QString::fromUtf8(name), static_cast<int>(mode));
    }
    combo->setCurrentIndex(combo->findData(static_cast<int>(selected)));
}

void add_device(QComboBox& combo, const ResourceDefinition& resource)
{
    const auto& device = std::get<DeviceResource>(resource.location);
    const auto serial = infrastructure::camera_serial(resource);
    combo.addItem(QStringLiteral("%1 · %2 · %3").arg(QString::fromStdString(resource.name),
        QString::fromUtf8(device.adapter.text()), std::holds_alternative<std::string>(serial)
            ? QString::fromStdString(std::get<std::string>(serial)) : QStringLiteral("配置无效")));
}
}

bool is_camera_device(const ResourceDefinition& definition)
{
    const auto* device = std::get_if<DeviceResource>(&definition.location);
    return definition.kind == ResourceKind::Device && device && (device->adapter.text() == simulated || device->adapter.text() == mvs);
}

std::optional<ResourceDefinition> edit_camera_device(QWidget* parent, const ResourceDefinition* existing, const Solution* draft,
    std::shared_ptr<infrastructure::SolutionDevices> manager,const std::filesystem::path& solution_directory,bool show_properties)
{
    QDialog dialog(parent);
    dialog.setPalette(configuration_palette());
    dialog.setWindowTitle(existing ? QStringLiteral("编辑全局相机") : QStringLiteral("添加全局相机"));
    auto* page=new QVBoxLayout(&dialog);
    auto* scroll=new QScrollArea(&dialog); scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    auto* body=new QWidget(scroll); auto* form=new QFormLayout(body);
    body->setBackgroundRole(QPalette::Window);
    scroll->setWidget(body); page->addWidget(scroll); dialog.resize(590,640);
    auto* name = new QLineEdit(existing ? QString::fromStdString(existing->name) : QStringLiteral("相机"), &dialog);
    name->setObjectName(QStringLiteral("cameraDeviceName"));
    auto* adapter = new QComboBox(&dialog);
    adapter->setObjectName(QStringLiteral("cameraAdapter"));
    adapter->addItem(QStringLiteral("模拟相机"), QString::fromLatin1(simulated));
    adapter->addItem(QStringLiteral("Hikrobot MVS"), QString::fromLatin1(mvs));
    auto* serial = new QLineEdit(&dialog);
    serial->setObjectName(QStringLiteral("cameraSerial"));
    serial->setPlaceholderText(QStringLiteral("设备序列号"));
    auto* channels = new QSpinBox(&dialog);
    channels->setObjectName(QStringLiteral("cameraStrobeChannels"));
    channels->setRange(0, 3);
    channels->setSpecialValueText(QStringLiteral("关闭"));
    std::optional<infrastructure::CameraAcquisitionSettings> settings{std::in_place};
    std::optional<infrastructure::CameraConnectionSettings> connection{std::in_place};
    std::optional<infrastructure::CameraBaseSettings> base;
    if (existing) {
        const auto& device = std::get<DeviceResource>(existing->location);
        adapter->setCurrentIndex(adapter->findData(QString::fromUtf8(device.adapter.text())));
        const auto value = infrastructure::camera_serial(*existing);
        if (const auto* failure = std::get_if<Diagnostic>(&value); failure && failure->code == ErrorCode::IncompatibleSchemaVersion) {
            QMessageBox::warning(parent, dialog.windowTitle(), QString::fromStdString(failure->message));
            return {};
        }
        if (const auto* number = std::get_if<std::string>(&value)) { serial->setText(QString::fromStdString(*number)); }
        const auto strobe = infrastructure::camera_strobe_channels(*existing);
        if (const auto* count = std::get_if<unsigned>(&strobe)) { channels->setValue(static_cast<int>(*count)); }
        const auto acquisition = infrastructure::camera_acquisition_settings(*existing);
        if (const auto* failure = std::get_if<Diagnostic>(&acquisition)) {
            QMessageBox::warning(parent, dialog.windowTitle(), QString::fromStdString(failure->message));
            return {};
        }
        settings = std::get<std::optional<infrastructure::CameraAcquisitionSettings>>(acquisition);
        const auto policy = infrastructure::camera_connection_settings(*existing);
        if (const auto* failure = std::get_if<Diagnostic>(&policy)) {
            QMessageBox::warning(parent, dialog.windowTitle(), QString::fromStdString(failure->message));
            return {};
        }
        connection = std::get<std::optional<infrastructure::CameraConnectionSettings>>(policy);
        const auto decoded = infrastructure::camera_draft_base_settings(*existing);
        if (const auto* e = std::get_if<Diagnostic>(&decoded)) {
            QMessageBox::warning(parent,dialog.windowTitle(),QString::fromStdString(e->message)); return {};
        }
        base=std::get<std::optional<infrastructure::CameraBaseSettings>>(decoded);
    } else { serial->setText(QStringLiteral("SIM-001")); }
    QObject::connect(adapter, &QComboBox::currentIndexChanged, serial, [serial](int index) {
        if (index == 1 && serial->text() == QStringLiteral("SIM-001")) { serial->clear(); }
        if (index == 0 && serial->text().isEmpty()) { serial->setText(QStringLiteral("SIM-001")); }
    });
    form->addRow(QStringLiteral("相机名称"), name);
    form->addRow(QStringLiteral("驱动"), adapter);
    form->addRow(QStringLiteral("设备序列号"), serial);
    form->addRow(QStringLiteral("模拟分时频闪通道数"), channels);
    const auto channel_visibility = [form, channels](int index) { form->setRowVisible(channels, index == 0); };
    channel_visibility(adapter->currentIndex());
    QObject::connect(adapter, &QComboBox::currentIndexChanged, channels, channel_visibility);
    using namespace infrastructure;
    CameraProfile profile=base ? base->setup.profile : CameraProfile{};
    auto* method=new QComboBox(&dialog);method->setObjectName("cameraConnectionMethod");
    method->addItems({QStringLiteral("按序列号枚举"),QStringLiteral("跨网段 IP"),QStringLiteral("GenTL 生产者")});
    method->setCurrentIndex(int(profile.locator.method));form->addRow(QStringLiteral("连接方式"),method);
    auto* local=new QLineEdit(QString::fromStdString(profile.locator.local_ip),&dialog);
    auto* remote=new QLineEdit(QString::fromStdString(profile.locator.camera_ip),&dialog);
    form->addRow(QStringLiteral("本机网卡 IPv4"),local);form->addRow(QStringLiteral("相机 IPv4"),remote);
    auto* ctiRow=new QWidget(&dialog);auto* ctiLayout=new QHBoxLayout(ctiRow);ctiLayout->setContentsMargins(0,0,0,0);
    auto* cti=new QLineEdit(QString::fromStdString(profile.locator.cti_path),ctiRow);
    auto* choose=new QPushButton(QStringLiteral("选择…"),ctiRow);ctiLayout->addWidget(cti);ctiLayout->addWidget(choose);
    form->addRow(QStringLiteral("CTI 文件"),ctiRow);
    QObject::connect(choose,&QPushButton::clicked,&dialog,[cti,&dialog,solution_directory]{
        const QDir base(QString::fromStdWString(solution_directory.wstring()));
        auto path=QFileDialog::getOpenFileName(&dialog,QStringLiteral("选择 GenTL 生产者"),
            solution_directory.empty()?cti->text():base.filePath(cti->text()),QStringLiteral("GenTL (*.cti)"));
        if(path.isEmpty())return;
        if(!solution_directory.empty()){
            auto relative=base.relativeFilePath(path);
            if(!QDir::isAbsolutePath(relative) && !relative.startsWith("../"))path=relative;
        }
        cti->setText(path);
    });
    auto* iface=new QComboBox(&dialog);auto* deviceId=new QComboBox(&dialog);
    iface->setEditable(true);deviceId->setEditable(true);
    iface->setCurrentText(QString::fromStdString(profile.locator.interface_id));deviceId->setCurrentText(QString::fromStdString(profile.locator.device_id));
    form->addRow(QStringLiteral("GenTL 接口"),iface);form->addRow(QStringLiteral("GenTL 设备"),deviceId);
    auto* role=new QComboBox(&dialog);role->addItems({QStringLiteral("独占控制"),QStringLiteral("组播控制"),QStringLiteral("组播监听（只读）")});
    role->setCurrentIndex(int(profile.locator.role));form->addRow(QStringLiteral("访问角色"),role);
    auto* groupIp=new QLineEdit(QString::fromStdString(profile.locator.multicast_ip.empty()?"239.192.1.23":profile.locator.multicast_ip),&dialog);
    auto* port=new QSpinBox(&dialog);port->setRange(1,65535);port->setValue(profile.locator.multicast_port?int(profile.locator.multicast_port):1042);
    form->addRow(QStringLiteral("组播地址"),groupIp);form->addRow(QStringLiteral("组播端口"),port);
    auto* discovery = new QWidget(&dialog);
    auto* row = new QHBoxLayout(discovery);
    row->setContentsMargins(0, 0, 0, 0);
    auto* detected = new QComboBox(discovery);
    detected->setObjectName(QStringLiteral("detectedMvsCameras"));
    detected->setPlaceholderText(QStringLiteral("可用设备"));
    auto* scan = new QPushButton(QStringLiteral("枚举设备"), discovery);
    scan->setObjectName(QStringLiteral("scanMvsCameras"));
    row->addWidget(detected, 1);
    row->addWidget(scan);
    form->addRow(discovery);
    auto visibility=[=]{
        const bool vendor=adapter->currentIndex()==1;
        auto kind=vendor ? static_cast<CameraConnectionMethod>(method->currentIndex()) : CameraConnectionMethod::Enumerate;
        form->setRowVisible(method,vendor);form->setRowVisible(local,kind==CameraConnectionMethod::Ip);form->setRowVisible(remote,kind==CameraConnectionMethod::Ip);
        form->setRowVisible(ctiRow,kind==CameraConnectionMethod::GenTL);form->setRowVisible(iface,kind==CameraConnectionMethod::GenTL);form->setRowVisible(deviceId,kind==CameraConnectionMethod::GenTL);
        form->setRowVisible(serial,kind!=CameraConnectionMethod::Ip);
        form->setRowVisible(discovery,kind!=CameraConnectionMethod::Ip);
        form->setRowVisible(groupIp,role->currentIndex()!=0);form->setRowVisible(port,role->currentIndex()!=0);
        auto connected_caps=manager && existing ? manager->camera_capabilities(*existing) : std::nullopt;
        const bool supports=!vendor || (connected_caps && connected_caps->multicast) || profile.locator.role!=CameraAccessRole::Exclusive;
        role->setEnabled(supports);
    };
    QObject::connect(adapter,&QComboBox::currentIndexChanged,&dialog,visibility);
    QObject::connect(method,&QComboBox::currentIndexChanged,&dialog,visibility);
    QObject::connect(role,&QComboBox::currentIndexChanged,&dialog,visibility);visibility();
    auto inventory=std::make_shared<std::vector<MvsCameraInfo>>();
    QObject::connect(detected, &QComboBox::activated, serial, [=](int index) {
        if(adapter->currentIndex()==1 && method->currentIndex()==2 && index>=0 && size_t(index)<inventory->size()){
            const auto& found=inventory->at(size_t(index));
            iface->setCurrentText(QString::fromStdString(found.interface_id));
            deviceId->setCurrentText(QString::fromStdString(found.device_id));
        }
        serial->setText(detected->itemData(index).toString());
    });
    QObject::connect(iface,&QComboBox::currentTextChanged,&dialog,[=](const QString& selected){
        deviceId->clear();for(const auto& item:*inventory)if(item.interface_id==selected.toStdString())deviceId->addItem(QString::fromStdString(item.device_id),QString::fromStdString(item.serial));});
    QObject::connect(deviceId,&QComboBox::activated,&dialog,[=](int i){if(i>=0)serial->setText(deviceId->itemData(i).toString());});
    QObject::connect(scan, &QPushButton::clicked, &dialog, [=] {
        scan->setEnabled(false);
        detected->clear();
        detected->setPlaceholderText(QStringLiteral("正在枚举…"));
        const bool gentl=adapter->currentIndex()==1 && method->currentIndex()==2;
        const bool sim=adapter->currentIndex()==0;const auto path=cti->text().toStdString();
        on_worker(scan,[gentl,sim,path,solution_directory]() -> Result<MvsCameraInventory> {
            if(sim)return MvsCameraInventory{"SIM",{{"SIM-001","模拟相机",{},"SIM"},{"SIM-002","模拟相机",{},"SIM"}}};
            return gentl ? query_gentl_cameras(path,solution_directory) : query_mvs_cameras();
        }, [=](Result<infrastructure::MvsCameraInventory> result) {
            scan->setEnabled(true);
            if (const auto* failure = std::get_if<Diagnostic>(&result)) {
                detected->setPlaceholderText(QString::fromStdString(failure->message));
                detected->setToolTip(QString::fromStdString(failure->message));
                return;
            }
            if (sim!=(adapter->currentIndex()==0) || gentl!=(adapter->currentIndex()==1 && method->currentIndex()==2) || (gentl && path!=cti->text().toStdString()))return;
            const auto& found = std::get<infrastructure::MvsCameraInventory>(result);
            if(gentl){
                *inventory=found.devices;
                const auto selected_interface=iface->currentText(),selected_device=deviceId->currentText();
                const QSignalBlocker block_interface(iface),block_device(deviceId);
                iface->clear();deviceId->clear();
                for(const auto& v:found.interfaces)iface->addItem(QString::fromStdString(v));
                iface->setCurrentText(selected_interface);
                for(const auto& v:found.devices)if(v.interface_id==selected_interface.toStdString())
                    deviceId->addItem(QString::fromStdString(v.device_id),QString::fromStdString(v.serial));
                deviceId->setCurrentText(selected_device);
            }
            detected->setToolTip(QStringLiteral("MVS SDK %1").arg(QString::fromStdString(found.sdk_version)));
            detected->setPlaceholderText(found.devices.empty() ? QStringLiteral("未发现相机") : QStringLiteral("请选择设备"));
            for (const auto& device : found.devices) {
                detected->addItem(QStringLiteral("%1 · %2 · %3").arg(QString::fromStdString(device.serial),
                    QString::fromStdString(device.model), QString::fromStdString(device.transport)), QString::fromStdString(device.serial));
            }
            detected->setCurrentIndex(-1);
        });
    });
    if (!connection) form->addRow(new QLabel(QStringLiteral("旧配置使用时才连接。请确认发布后的启用和重连设置。"),&dialog));
    const auto policy = connection.value_or(infrastructure::CameraConnectionSettings{});
    auto* enable = new QCheckBox(QStringLiteral("启用相机"), &dialog);
    enable->setObjectName(QStringLiteral("cameraConnectionEnabled"));
    enable->setChecked(policy.enabled);
    auto* reconnect = new QCheckBox(QStringLiteral("断线后自动重连"), &dialog);
    reconnect->setObjectName(QStringLiteral("cameraAutoReconnect"));
    reconnect->setChecked(policy.auto_reconnect);
    auto* limit = new QDoubleSpinBox(&dialog);
    limit->setObjectName(QStringLiteral("cameraReconnectTimeout"));
    limit->setDecimals(3);
    limit->setRange(0.001, std::numeric_limits<int>::max() / 1000.0);
    limit->setValue(policy.reconnect_timeout.count() / 1000.0);
    form->addRow(enable);
    form->addRow(reconnect);
    form->addRow(QStringLiteral("重连总时限（秒）"), limit);
    const auto show_connection = [=] {
        reconnect->setEnabled(enable->isChecked());
        limit->setEnabled(enable->isChecked() && reconnect->isChecked());
    };
    show_connection();
    QObject::connect(enable, &QCheckBox::toggled, &dialog, show_connection);
    QObject::connect(reconnect, &QCheckBox::toggled, &dialog, show_connection);
    auto* use_settings = new QCheckBox(QStringLiteral("由相机统一设置采集模式和取帧超时"), &dialog);
    use_settings->setObjectName(QStringLiteral("cameraAcquisitionFromDevice"));
    const auto required = existing && draft && std::ranges::any_of(draft->workflows, [&](const auto& flow) {
        return flow.trigger && flow.trigger->camera && flow.trigger->camera->device == existing->id &&
            flow.trigger->camera->settings_from_device;
    });
    use_settings->setToolTip(required ? QStringLiteral("流程触发入口正在使用这些参数。可以修改其值，移除引用后才能关闭统一设置。") :
        QStringLiteral("适用于主动采图节点，以及使用相机参数的触发入口。旧流程中单独配置的触发入口保持原设置。"));
    use_settings->setEnabled(!required);
    use_settings->setChecked(settings.has_value() || required);
    form->addRow(use_settings);
    const auto current = settings.value_or(infrastructure::CameraAcquisitionSettings{});
    auto* modes = new QComboBox(&dialog);
    modes->setObjectName(QStringLiteral("cameraAcquisitionMode"));
    add_modes(modes, current.mode);
    auto* timeout = new QSpinBox(&dialog);
    timeout->setObjectName(QStringLiteral("cameraAcquisitionTimeout"));
    timeout->setRange(1, 60000);
    timeout->setValue(static_cast<int>(current.timeout.count()));
    form->addRow(QStringLiteral("采集模式"), modes);
    form->addRow(QStringLiteral("取帧超时（ms）"), timeout);
    const auto show_settings = [form, modes, timeout](bool enabled) {
        form->setRowVisible(modes, enabled);
        form->setRowVisible(timeout, enabled);
    };
    show_settings(use_settings->isChecked());
    QObject::connect(use_settings, &QCheckBox::toggled, &dialog, show_settings);
    using namespace infrastructure;
    const auto initial=base.value_or(CameraBaseSettings{});
    struct Control { QComboBox* mode; QDoubleSpinBox* value; QLabel* range; std::optional<double> original; double initial_display{}; };
    const auto control = [&](const QString& label,const QString& key,const CameraControlSetting& saved,double suggested) {
        Control c{new QComboBox(&dialog),new QDoubleSpinBox(&dialog),new QLabel(&dialog),saved.value};
        c.mode->setObjectName("cameraBase"+key+"Mode"); c.value->setObjectName("cameraBase"+key);
        c.mode->addItems({QStringLiteral("沿用设备当前设置"),QStringLiteral("固定值"),QStringLiteral("一次自动"),QStringLiteral("连续自动")});
        c.mode->setCurrentIndex(static_cast<int>(saved.mode));
        c.value->setDecimals(8); c.value->setRange(-1e30,1e30); c.value->setValue(saved.value.value_or(suggested));
        c.initial_display=c.value->value();
        auto* row=new QHBoxLayout; row->addWidget(c.mode); row->addWidget(c.value); row->addWidget(c.range);
        form->addRow(label,row);
        const auto visible=[c](int mode){ c.value->setVisible(mode==static_cast<int>(CameraControlMode::Fixed)); };
        visible(c.mode->currentIndex()); QObject::connect(c.mode,&QComboBox::currentIndexChanged,&dialog,visible);
        return c;
    };
    const auto exposure=control(QStringLiteral("方案曝光（µs）"),"Exposure",initial.exposure,1000.0);
    const auto gain=control(QStringLiteral("方案增益"),"Gain",initial.gain,0.0);
    auto* line=new QComboBox(&dialog); line->setObjectName("cameraTriggerLine");
    form->addRow(QStringLiteral("硬触发输入线"),line);
    const auto& setup=initial.setup;
    auto* delay=new QDoubleSpinBox(&dialog);
    auto* rate=new QDoubleSpinBox(&dialog);
    for (auto* spin:{delay,rate}) { spin->setRange(-1,1e7); spin->setDecimals(3); spin->setSpecialValueText(QStringLiteral("沿用设备当前设置")); }
    delay->setMaximum(std::max(delay->maximum(),setup.trigger_delay_us.value_or(0)));
    rate->setMaximum(std::max(rate->maximum(),setup.frame_rate.value_or(0)));
    delay->setValue(setup.trigger_delay_us.value_or(-1)); rate->setValue(setup.frame_rate.value_or(-1));
    const double original_delay_display=delay->value(),original_rate_display=rate->value();
    delay->setObjectName("cameraTriggerDelay"); form->addRow(QStringLiteral("触发延迟（µs）"),delay);
    auto* batch=new QSpinBox(&dialog); batch->setRange(1,INT_MAX); batch->setValue(setup.batch_size);
    batch->setObjectName("cameraBatchSize"); form->addRow(QStringLiteral("收齐几张后运行"),batch);
    auto* wait=new QSpinBox(&dialog); wait->setRange(1,60000); wait->setValue(static_cast<int>(setup.batch_wait.count()));
    wait->setObjectName("cameraBatchWait"); form->addRow(QStringLiteral("最长等待（ms）"),wait);
    const auto show_hardware=[=] {
        const bool hardware=use_settings->isChecked() && static_cast<CameraMode>(modes->currentData().toInt())==CameraMode::Hardware;
        form->setRowVisible(line,hardware); form->setRowVisible(delay,hardware);
        form->setRowVisible(batch,hardware); form->setRowVisible(wait,hardware && batch->value()>1);
    };
    QObject::connect(use_settings,&QCheckBox::toggled,&dialog,show_hardware);
    QObject::connect(modes,&QComboBox::currentIndexChanged,&dialog,show_hardware);
    QObject::connect(batch,&QSpinBox::valueChanged,&dialog,show_hardware); show_hardware();
    auto* width=new QSpinBox(&dialog); auto* height=new QSpinBox(&dialog);
    for(auto* axis:{width,height}) { axis->setRange(0,INT_MAX); axis->setSpecialValueText(QStringLiteral("沿用设备当前设置")); }
    width->setValue(setup.width.value_or(0)); height->setValue(setup.height.value_or(0));
    form->addRow(QStringLiteral("图像宽度（px）"),width); form->addRow(QStringLiteral("图像高度（px）"),height);
    auto* formats=new QComboBox(&dialog); form->addRow(QStringLiteral("像素格式"),formats);
    form->addRow(QStringLiteral("目标帧率（Hz）"),rate);
    auto* user_set=new QCheckBox(QStringLiteral("连接时加载机内用户集 1"),&dialog);
    user_set->setChecked(setup.load_user_set); form->addRow(user_set);
    auto* capacity=new QSpinBox(&dialog);capacity->setRange(0,INT_MAX);capacity->setSpecialValueText(QStringLiteral("沿用原采集策略"));capacity->setValue(int(profile.buffer_capacity));
    form->addRow(QStringLiteral("软件图像缓存（张）"),capacity);
    auto* loadWait=new QSpinBox(&dialog);loadWait->setRange(0,INT_MAX);loadWait->setSpecialValueText(QStringLiteral("沿用原连接策略"));loadWait->setValue(int(profile.load_wait_ms));
    form->addRow(QStringLiteral("加载后等待连接（ms）"),loadWait);
    auto* bayer=new QComboBox(&dialog);bayer->addItems({"Quick","Balance","Optimal","OptimalPlus"});bayer->setCurrentIndex(int(profile.bayer));form->addRow(QStringLiteral("Bayer 插值"),bayer);
    auto* properties=new QPushButton(QStringLiteral("相机属性与自定义收藏…"),&dialog);properties->setObjectName("cameraProperties");form->addRow(properties);
    const auto saved_adapter=adapter->currentIndex();
    const auto original_serial=serial->text();
    const auto read_caps=[&]() -> std::optional<CameraCapabilities> {
        const auto& locator=initial.setup.profile.locator;
        const auto method_id=static_cast<CameraConnectionMethod>(method->currentIndex());
        const bool same_locator=method_id==locator.method &&
            (method_id!=CameraConnectionMethod::Ip || (remote->text().toStdString()==locator.camera_ip && local->text().toStdString()==locator.local_ip)) &&
            (method_id!=CameraConnectionMethod::GenTL || (cti->text().toStdString()==locator.cti_path &&
              iface->currentText().toStdString()==locator.interface_id && deviceId->currentText().toStdString()==locator.device_id));
        if(existing && manager && adapter->currentIndex()==saved_adapter && serial->text()==original_serial &&
            (!saved_adapter || same_locator)) return manager->camera_capabilities(*existing);
        if(!adapter->currentIndex())if(auto sim=simulated_camera(serial->text().trimmed().toStdString()))return sim->capabilities();
        return {};
    };
    QObject::connect(properties,&QPushButton::clicked,&dialog,[&]{
        profile.locator.role=static_cast<CameraAccessRole>(role->currentIndex());
        (void)edit_camera_properties(&dialog,read_caps,static_cast<CameraControlMode>(gain.mode->currentIndex()),profile);
    });
    auto* access_hint=new QLabel(&dialog);form->addRow(access_hint);
    std::optional<CameraCapabilities> caps;
    const auto rebuild=[&] {
        caps=read_caps();
        const bool monitor=role->currentIndex()==int(CameraAccessRole::MulticastMonitor);
        const bool busy=caps && caps->stream_use!=CameraStreamUse::Idle;
        const bool write=!monitor && !busy;
        const auto access=[&](bool supported) -> QString {
            if(monitor)return QStringLiteral("监听角色，只读");
            if(!caps)return QStringLiteral("待连接设备确认能力");
            if(!supported)return QStringLiteral("设备未提供可写能力");
            if(busy)return QStringLiteral("需停止采集");
            return {};
        };
        access_hint->setText(monitor ? QStringLiteral("组播监听，只读。可以查看参数和管理收藏。") :
            busy ? QStringLiteral("正在采集。可写的方案参数需停采后修改，已布防的流程可在相机管理中撤防。") :
            !caps ? QStringLiteral("尚未取得相机能力，请连接后设置设备参数。") : QString{});
        access_hint->setVisible(!access_hint->text().isEmpty());
        for (auto [box,axis] : {std::pair{width,caps ? caps->width : std::optional<CameraAxis>{}},std::pair{height,caps ? caps->height : std::optional<CameraAxis>{}}}) {
            box->setEnabled(write && axis.has_value()); box->setProperty("minPx",axis ? axis->minimum : 0);
            box->setProperty("maxPx",axis ? axis->maximum : INT_MAX); box->setSingleStep(axis ? axis->increment : 1);
            auto reason=access(axis.has_value());
            box->setToolTip(reason.isEmpty() ? QStringLiteral("%1 … %2，步进 %3").arg(axis->minimum).arg(axis->maximum).arg(axis->increment) : reason);
        }
        const auto previous_format=formats->count() ? formats->currentData().toString() : QString::fromStdString(setup.pixel_format.value_or(""));
        formats->clear(); formats->addItem(QStringLiteral("沿用设备当前设置"),QString{});
        if(caps) for(const auto& f:caps->pixel_formats) formats->addItem(QString::fromStdString(f),QString::fromStdString(f));
        if(!previous_format.isEmpty() && formats->findData(previous_format)<0) formats->addItem(previous_format+QStringLiteral("（已保存）"),previous_format);
        formats->setCurrentIndex(std::max(0,formats->findData(previous_format))); formats->setEnabled(write && caps && !caps->pixel_formats.empty());
        formats->setToolTip(access(caps && !caps->pixel_formats.empty()));
        for (auto [box,cap] : {std::pair{rate,caps ? &caps->frame_rate : nullptr},std::pair{delay,caps ? &caps->trigger_delay : nullptr}}) {
            box->setEnabled(write && cap && cap->minimum && cap->maximum);
            box->setProperty("minValue",cap && cap->minimum ? QVariant(*cap->minimum) : QVariant{});
            box->setProperty("maxValue",cap && cap->maximum ? QVariant(*cap->maximum) : QVariant{});
            auto reason=access(cap && cap->minimum && cap->maximum);
            box->setToolTip(reason.isEmpty() ? QStringLiteral("%1 … %2").arg(*cap->minimum).arg(*cap->maximum) : reason);
        }
        user_set->setEnabled(write && caps && caps->user_set_load);
        user_set->setToolTip(access(caps && caps->user_set_load));
        const auto describe=[&](Control c,const CameraControlCapability* cap) {
            auto* model=static_cast<QStandardItemModel*>(c.mode->model());
            const bool fixed=cap && cap->minimum && cap->maximum;
            model->item(1)->setEnabled(fixed);
            c.mode->setEnabled(write && cap && (fixed || cap->once || cap->continuous));
            c.value->setEnabled(write && fixed);
            model->item(2)->setEnabled(cap && cap->once); model->item(3)->setEnabled(cap && cap->continuous);
            c.value->setProperty("deviceMin",cap && cap->minimum ? QVariant(*cap->minimum) : QVariant{});
            c.value->setProperty("deviceMax",cap && cap->maximum ? QVariant(*cap->maximum) : QVariant{});
            const auto unit=cap ? QString::fromStdString(cap->unit) : QString{};
            const auto reason=access(fixed);
            c.range->setText(reason.isEmpty()?QStringLiteral("%1 … %2 %3").arg(*cap->minimum).arg(*cap->maximum).arg(unit):reason);
            c.range->setToolTip(unit.isEmpty() ? QStringLiteral("设备未报告单位；按设备原始数值设置。") : unit);
        };
        describe(exposure,caps ? &caps->exposure : nullptr); describe(gain,caps ? &caps->gain : nullptr);
        const auto keep=line->count() ? line->currentData().toString() :
            initial.trigger_line ? QString::fromStdString(*initial.trigger_line) : QString{};
        line->clear(); line->addItem(QStringLiteral("沿用默认 Line0"),QString{});
        if (caps) { for (const auto& l:caps->trigger_lines) { auto q=QString::fromStdString(l); line->addItem(q,q); } }
        if (!keep.isEmpty() && line->findData(keep)<0) { line->addItem(keep+QStringLiteral("（已保存，待核实）"),keep); }
        line->setCurrentIndex(std::max(0,line->findData(keep)));
        line->setEnabled(write && caps && !caps->trigger_lines.empty());
        line->setToolTip(access(caps && !caps->trigger_lines.empty()));
    };
    rebuild(); QObject::connect(adapter,&QComboBox::currentIndexChanged,&dialog,rebuild);
    QObject::connect(serial,&QLineEdit::textChanged,&dialog,rebuild);
    const auto read_base=[&] {
        const auto selected_control=[](Control c) {
            CameraControlSetting v{static_cast<CameraControlMode>(c.mode->currentIndex())};
            if(v.mode==CameraControlMode::Fixed)
                v.value=c.original && c.initial_display==c.value->value() ? c.original : std::optional{c.value->value()};
            return v;
        };
        CameraBaseSettings setting{selected_control(exposure),selected_control(gain)};
        if(!line->currentData().toString().isEmpty()) setting.trigger_line=line->currentData().toString().toStdString();
        auto& advanced=setting.setup;
        if(width->value()) advanced.width=width->value();
        if(height->value()) advanced.height=height->value();
        if(!formats->currentData().toString().isEmpty()) advanced.pixel_format=formats->currentData().toString().toStdString();
        if(rate->value()!=-1) advanced.frame_rate=rate->value()==original_rate_display && setup.frame_rate ? setup.frame_rate : std::optional{rate->value()};
        if(delay->value()!=-1) advanced.trigger_delay_us=delay->value()==original_delay_display && setup.trigger_delay_us ? setup.trigger_delay_us : std::optional{delay->value()};
        advanced.batch_size=batch->value();advanced.batch_wait=std::chrono::milliseconds(wait->value());
        advanced.load_user_set=user_set->isChecked();advanced.profile=profile;
        return setting;
    };
    const auto resolve_monitor=[&] {
        QStringList items;
        for(const auto& item:camera_monitor_writes(read_base()))items<<QString::fromStdString(item);
        if(items.empty())return true;
        if(QMessageBox::question(&dialog,QStringLiteral("监听角色无法写入以下参数"),
            QStringLiteral("%1\n\n从本次草稿移除这些写入设置并使用监听角色？").arg(items.join(QStringLiteral("、"))),
            QMessageBox::Yes|QMessageBox::Cancel,QMessageBox::Cancel)!=QMessageBox::Yes)return false;
        exposure.mode->setCurrentIndex(0);gain.mode->setCurrentIndex(0);line->setCurrentIndex(0);
        width->setValue(0);height->setValue(0);formats->setCurrentIndex(0);rate->setValue(-1);delay->setValue(-1);
        user_set->setChecked(false);profile.settings.clear();
        return true;
    };
    QObject::connect(role,&QComboBox::currentIndexChanged,&dialog,[&](int index){
        auto chosen=static_cast<CameraAccessRole>(index);
        if(chosen==CameraAccessRole::MulticastMonitor && !resolve_monitor()){
            const QSignalBlocker block(role);role->setCurrentIndex(int(profile.locator.role));visibility();
        } else profile.locator.role=chosen;
        rebuild();
    });
    QTimer refresh;
    QObject::connect(&refresh,&QTimer::timeout,&dialog,[&]{if(read_caps()!=caps){rebuild();visibility();}});
    refresh.start(500);
    if(show_properties)QTimer::singleShot(0,properties,&QPushButton::click);
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
    QObject::connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    page->addWidget(buttons);
    while (dialog.exec() == QDialog::Accepted) {
        const auto title = name->text().trimmed();
        const auto channels_count = adapter->currentIndex() == 0 ? static_cast<unsigned>(channels->value()) : 0U;
        std::optional<infrastructure::CameraAcquisitionSettings> selected_settings;
        if (use_settings->isChecked()) {
            selected_settings = infrastructure::CameraAcquisitionSettings{
                static_cast<CameraMode>(modes->currentData().toInt()), std::chrono::milliseconds{timeout->value()}};
        }
        const CameraConnectionSettings selected_connection{enable->isChecked(),reconnect->isChecked(),
            std::chrono::milliseconds{std::llround(limit->value()*1000)}};
        if(role->currentIndex()==int(CameraAccessRole::MulticastMonitor) && !resolve_monitor())continue;
        auto setting=read_base();
        bool valid_dimensions=true;
        for (const auto* box:{width,height}) {
            const int n=box->value(), lo=box->property("minPx").toInt();
            if (box->isEnabled() && n && (n<lo || n>box->property("maxPx").toInt() || (n-lo)%box->singleStep()!=0)) valid_dimensions=false;
        }
        for (const auto* box:{rate,delay}) {
            if (box->isEnabled() && box->value()!=-1 &&
                (box->value()<box->property("minValue").toDouble() || box->value()>box->property("maxValue").toDouble())) valid_dimensions=false;
        }
        if (!valid_dimensions) { QMessageBox::warning(&dialog,dialog.windowTitle(),QStringLiteral("输入值超出相机报告的范围或步进。")); continue; }
        auto& loc=profile.locator;
        loc.method=adapter->currentIndex() ? static_cast<CameraConnectionMethod>(method->currentIndex()) : CameraConnectionMethod::Enumerate;
        loc.local_ip=loc.method==CameraConnectionMethod::Ip ? local->text().trimmed().toStdString() : "";
        loc.camera_ip=loc.method==CameraConnectionMethod::Ip ? remote->text().trimmed().toStdString() : "";
        loc.cti_path=loc.method==CameraConnectionMethod::GenTL ? cti->text().trimmed().toStdString() : "";
        loc.interface_id=loc.method==CameraConnectionMethod::GenTL ? iface->currentText().toStdString() : "";
        loc.device_id=loc.method==CameraConnectionMethod::GenTL ? deviceId->currentText().toStdString() : "";
        loc.role=static_cast<CameraAccessRole>(role->currentIndex());loc.multicast_ip=loc.role==CameraAccessRole::Exclusive ? "" : groupIp->text().toStdString();
        loc.multicast_port=loc.role==CameraAccessRole::Exclusive ? 0u : unsigned(port->value());
        profile.buffer_capacity=unsigned(capacity->value());profile.load_wait_ms=unsigned(loadWait->value());profile.bayer=static_cast<BayerQuality>(bayer->currentIndex());
        setting.setup.profile=profile;
        const auto outside=[](const CameraControlSetting& s, Control c) {
            if (!s.value) { return false; }
            const auto lo=c.value->property("deviceMin"), hi=c.value->property("deviceMax");
            return (lo.isValid() && *s.value<lo.toDouble()) || (hi.isValid() && *s.value>hi.toDouble());
        };
        if (outside(setting.exposure,exposure) || outside(setting.gain,gain)) {
            QMessageBox::warning(&dialog,dialog.windowTitle(),QStringLiteral("固定值超出设备报告的范围，请按右侧范围修改。")); continue;
        }
        auto physical_serial=serial->text().trimmed().toStdString();
        if(loc.method==CameraConnectionMethod::Ip)physical_serial="ip:"+loc.camera_ip;
        if(loc.method==CameraConnectionMethod::GenTL && physical_serial.empty())
            physical_serial="gentl:"+loc.interface_id+"/"+loc.device_id;
        auto configuration = infrastructure::camera_device_config(physical_serial, channels_count,
            selected_settings, selected_connection, base || setting!=CameraBaseSettings{} ? std::optional{setting} : std::nullopt);
        if (title.isEmpty() || std::holds_alternative<Diagnostic>(configuration)) {
            QMessageBox::warning(&dialog, dialog.windowTitle(), title.isEmpty() ? QStringLiteral("请输入相机名称。")
                : QString::fromStdString(std::get<Diagnostic>(configuration).message));
            continue;
        }
        auto id = existing ? Result<ResourceId>{existing->id} : IdFactory::generate<ResourceId>();
        if (const auto* failure = std::get_if<Diagnostic>(&id)) {
            QMessageBox::warning(&dialog, dialog.windowTitle(), QString::fromStdString(failure->message));
            return {};
        }
        auto selected = std::get<SchemaId>(SchemaIdFactory::parse<SchemaId>(adapter->currentData().toString().toStdString()));
        if (existing && draft) {
            const auto& before=std::get<DeviceResource>(existing->location);
            const auto original=base.value_or(CameraBaseSettings{}).setup.profile.locator;
            const auto previous_serial=camera_serial(*existing);
            const auto* serial_value=std::get_if<std::string>(&previous_serial);
            const bool replaced=before.adapter!=selected || !serial_value || *serial_value!=physical_serial ||
                loc.method!=original.method || loc.cti_path!=original.cti_path || loc.interface_id!=original.interface_id || loc.device_id!=original.device_id;
            if (replaced) {
                auto used=device_reference_names(*draft,existing->id);
                if (!used.empty() && QMessageBox::question(&dialog,QStringLiteral("更换物理相机"),
                    QStringLiteral("发布后，以下位置将使用新的相机：\n%1\n将更换写入草稿？").arg(used.join(QStringLiteral("\n"))))!=QMessageBox::Yes) continue;
            }
        }
        return ResourceDefinition{std::get<ResourceId>(id), title.toStdString(), ResourceKind::Device,
            DeviceResource{selected, std::get<ConfigValue>(std::move(configuration))}};
    }
    return {};
}

CameraTriggerEditor::CameraTriggerEditor(QWidget* parent, const Solution& solution, const Workflow& flow, bool editing_existing_entry)
    : QGroupBox(QStringLiteral("相机采集"), parent), devices_(new QComboBox(this)), inputs_(new QComboBox(this)),
      coordinates_(new QComboBox(this)), modes_(new QComboBox(this)), timeout_(new QSpinBox(this)),
      add_device_(new QPushButton(QStringLiteral("添加相机…"), this))
{
    const auto current = flow.trigger ? flow.trigger->camera : std::nullopt;
    explicit_entry_ = editing_existing_entry && current && !current->settings_from_device;
    requires_device_settings_ = editing_existing_entry && current && current->settings_from_device;
    auto* form = new QFormLayout(this);
    devices_->setObjectName(QStringLiteral("triggerCameraDevice"));
    inputs_->setObjectName(QStringLiteral("triggerCameraImage"));
    coordinates_->setObjectName(QStringLiteral("triggerCameraCoordinate"));
    modes_->setObjectName(QStringLiteral("triggerCameraMode"));
    timeout_->setObjectName(QStringLiteral("triggerCameraTimeout"));
    for (const auto& resource : solution.resources) {
        if (!is_camera_device(resource)) { continue; }
        add_device(*devices_, resource);
        device_ids_.push_back(resource.id);
        const auto settings = infrastructure::camera_acquisition_settings(resource);
        const auto* value = std::get_if<std::optional<infrastructure::CameraAcquisitionSettings>>(&settings);
        device_settings_.push_back(value ? *value : std::nullopt);
        if (current && current->device == resource.id) { devices_->setCurrentIndex(devices_->count() - 1); }
    }
    add_device_->setObjectName(QStringLiteral("newTriggerCameraDevice"));
    connect(add_device_, &QPushButton::clicked, this, [this] {
        auto device = edit_camera_device(this);
        if (!device) { return; }
        if (created_) { devices_->removeItem(devices_->count() - 1); device_ids_.pop_back(); device_settings_.pop_back(); }
        created_ = std::move(device);
        add_device(*devices_, *created_);
        device_ids_.push_back(created_->id);
        device_settings_.push_back(std::get<std::optional<infrastructure::CameraAcquisitionSettings>>(
            infrastructure::camera_acquisition_settings(*created_)));
        devices_->setCurrentIndex(devices_->count() - 1);
        display_acquisition();
    });
    auto* row = new QHBoxLayout;
    row->addWidget(devices_, 1);
    row->addWidget(add_device_);
    form->addRow(QStringLiteral("关联相机"), row);
    for (const auto& port : flow.interface.inputs) {
        if (port.type != DataType::image() || (port.semantics.unit != MeasurementUnit::Unspecified && port.semantics.unit != MeasurementUnit::Pixel)) {
            continue;
        }
        inputs_->addItem(QStringLiteral("%1 (%2)").arg(QString::fromStdString(port.display_name), QString::fromUtf8(port.id.text())),
            port.semantics.coordinate_system ? QString::fromUtf8(port.semantics.coordinate_system->text()) : QString{});
        input_ids_.push_back(port.id);
        if (current && current->image_input == port.id) { inputs_->setCurrentIndex(inputs_->count() - 1); }
    }
    for (const auto& frame : solution.coordinates) {
        if (frame.unit != MeasurementUnit::Pixel) { continue; }
        coordinates_->addItem(QString::fromUtf8(frame.id.text()));
        frame_ids_.push_back(frame.id);
        if (current && current->coordinate_frame == frame.id) { coordinates_->setCurrentIndex(coordinates_->count() - 1); }
    }
    const auto select_coordinates = [this] {
        const auto required = inputs_->currentData().toString();
        coordinates_->setEnabled(required.isEmpty());
        if (!required.isEmpty()) { coordinates_->setCurrentIndex(coordinates_->findText(required)); }
    };
    connect(inputs_, &QComboBox::currentIndexChanged, this, select_coordinates);
    select_coordinates();
    add_modes(modes_, current ? current->mode : CameraMode::Single);
    timeout_->setRange(1, 60000);
    timeout_->setValue(current ? static_cast<int>(current->timeout_ms) : 1000);
    form->addRow(QStringLiteral("流程图像输入"), inputs_);
    form->addRow(QStringLiteral("图像坐标系"), coordinates_);
    form->addRow(QStringLiteral("采集模式"), modes_);
    form->addRow(QStringLiteral("取帧超时（ms）"), timeout_);
    connect(devices_, &QComboBox::currentIndexChanged, this, &CameraTriggerEditor::display_acquisition);
    display_acquisition();
}

void CameraTriggerEditor::display_acquisition()
{
    const auto index = devices_->currentIndex();
    if (index < 0 || static_cast<std::size_t>(index) >= device_settings_.size()) { return; }
    const auto& shared = device_settings_[index];
    const bool locked = !explicit_entry_ && (requires_device_settings_ || shared.has_value());
    modes_->setEnabled(!locked);
    timeout_->setEnabled(!locked);
    if (locked && shared) {
        modes_->setCurrentIndex(modes_->findData(static_cast<int>(shared->mode)));
        timeout_->setValue(static_cast<int>(shared->timeout.count()));
    }
    const auto hint = !locked ? QString{} : shared ? tr("采集参数由相机管理统一设置。") : tr("关联的相机缺少统一采集参数。");
    modes_->setToolTip(hint);
    timeout_->setToolTip(hint);
}

Result<CameraTriggerBinding> CameraTriggerEditor::binding() const
{
    if (devices_->currentIndex() < 0 || inputs_->currentIndex() < 0 || coordinates_->currentIndex() < 0) {
        return Diagnostic{ErrorCode::MissingRequiredValue, Severity::Error, {},
            "Select a camera device, an Image public input and a pixel coordinate frame."};
    }
    const auto& settings = device_settings_.at(devices_->currentIndex());
    if (requires_device_settings_ && !settings) {
        return Diagnostic{ErrorCode::InvalidResource, Severity::Error, {}, "请在相机管理设置采集模式和取帧超时后再关联此相机。"};
    }
    const bool shared = !explicit_entry_ && settings.has_value();
    return CameraTriggerBinding{device_ids_.at(devices_->currentIndex()), input_ids_.at(inputs_->currentIndex()),
        frame_ids_.at(coordinates_->currentIndex()), shared ? CameraMode::Single : static_cast<CameraMode>(modes_->currentData().toInt()),
        shared ? 1000u : static_cast<std::uint32_t>(timeout_->value()), shared};
}

void CameraTriggerEditor::retain_image_input(InputId input)
{
    const auto found = std::ranges::find(input_ids_, input);
    inputs_->setCurrentIndex(found == input_ids_.end() ? -1 : static_cast<int>(found - input_ids_.begin()));
    inputs_->setEnabled(false);
}

void CameraTriggerEditor::retain_binding(const CameraTriggerBinding& current)
{
    retain_image_input(current.image_input);
    const auto device = std::ranges::find(device_ids_, current.device);
    devices_->setCurrentIndex(device == device_ids_.end() ? -1 : static_cast<int>(device - device_ids_.begin()));
    const auto coordinates = std::ranges::find(frame_ids_, current.coordinate_frame);
    coordinates_->setCurrentIndex(coordinates == frame_ids_.end() ? -1 : static_cast<int>(coordinates - frame_ids_.begin()));
    devices_->setEnabled(false);
    add_device_->setEnabled(false);
    coordinates_->setEnabled(false);
}

const ResourceDefinition* CameraTriggerEditor::new_device() const
{
    return created_ && devices_->currentIndex() == devices_->count() - 1 ? &*created_ : nullptr;
}

} // namespace visionpro::ui
