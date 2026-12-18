#include <visionpro/infrastructure/device_migration.hpp>
#include "background_result.hpp"
#include "controller_editor.hpp"
#include "global_trigger_editor.hpp"
#include "device_reference_editor.hpp"
#include <visionpro/core/communication_adapter.hpp>
#include <QMessageBox>
#include <QInputDialog>
#include "camera_debug_panel.hpp"
#include "communication_debug.hpp"
#include "communication_package_dialog.hpp"
#include "named_send_editor.hpp"
#include "communication_automation_editor.hpp"
#include "communication_signal_editor.hpp"
#include "device_migration_dialog.hpp"
#include "camera_editor.hpp"
#include "camera_profile_editor.hpp"
#include "camera_trigger_route_editor.hpp"
#include "control_scene.hpp"
#include "data_type_text.hpp"
#include "editor_inspector.hpp"
#include "editor_window.hpp"
#include "workspace_style.hpp"
#include "image_source_fields.hpp"
#include "endpoint_editor.hpp"
#include "run_controller.hpp"
#include "run_image.hpp"
#include "run_panel.hpp"
#include "solution_device_status.hpp"

#include <visionpro/core/shared_data.hpp>
#include <visionpro/core/id_factory.hpp>
#include <visionpro/infrastructure/camera.hpp>
#include <visionpro/infrastructure/solution_devices.hpp>

#include <QComboBox>
#include <QDateTime>
#include <QDialog>
#include <QDialogButtonBox>
#include <QHeaderView>
#include <QLabel>
#include <QFormLayout>
#include <QLineEdit>
#include <QMenu>
#include <QPointer>
#include <QPushButton>
#include <QSignalBlocker>
#include <QSpinBox>
#include <limits>
#include <QTreeWidget>
#include <QVBoxLayout>
#include <QSplitter>
#include <QTabWidget>
#include <QTextEdit>
#include <QTimer>

#include <algorithm>
#include <map>

namespace visionpro::ui {
namespace {
using namespace core;
using namespace workflow;
using ObjectId = std::variant<ResourceId, VariableId, QueueId, WorkflowId>;
using Values = std::map<ObjectId, QString>;
struct DeviceView {
    infrastructure::DeviceStatus status;
    std::vector<infrastructure::PlcPollStatus> polls;
    bool matches{};
};
using DeviceViews = std::map<ResourceId, DeviceView>;

QString text(const std::string& value) { return QString::fromStdString(value); }

QString dialog_name(ResourceView view)
{
    if (view == ResourceView::Cameras) { return QStringLiteral("cameraManagementDialog"); }
    if (view == ResourceView::Communication) { return QStringLiteral("communicationManagementDialog"); }
    return QStringLiteral("solutionResourcesDialog");
}
} // namespace

QString device_state(const infrastructure::DeviceStatus& state)
{
    using infrastructure::DevicePhase;
    QString label;
    switch (state.phase) {
    case DevicePhase::Unpublished: label = QObject::tr("草稿尚未发布"); break;
    case DevicePhase::Offline: label = QObject::tr("未连接"); break;
    case DevicePhase::InitializationFailed: label=QObject::tr("已连接 · 初始化失败"); break;
    case DevicePhase::Disabled: label = QObject::tr("已停用"); break;
    case DevicePhase::Connecting: label = QObject::tr("正在连接"); break;
    case DevicePhase::Connected: label = QObject::tr("已连接"); break;
    case DevicePhase::Reconnecting: label = QObject::tr("正在重连"); break;
    }
    if (state.phase==DevicePhase::Connected && state.transport) {
        using Kind=infrastructure::CommunicationTransportKind;
        switch(*state.transport){
        case Kind::TcpServer: label=QObject::tr("已监听 · %1 个客户端").arg(state.peers);break;
        case Kind::Udp: label=QObject::tr("UDP 已绑定本机地址");break;
        case Kind::Serial: label=QObject::tr("串口已打开");break;
        default: break;
        }
    }
    if (state.retries) { label += QObject::tr(" · 重连 %1 次").arg(state.retries); }
    if (state.camera_loading) label+=QObject::tr(" · 已等 %1 / %2 秒")
        .arg(state.camera_loading->elapsed.count()/1000.,0,'f',1).arg(state.camera_loading->limit.count()/1000.,0,'f',1);
    if (state.error) { label += QStringLiteral(" · ") + run_diagnostic_text(*state.error); }
    return label;
}

namespace {
std::optional<bool> configured_enabled(const ResourceDefinition& resource)
{
    if (is_camera_device(resource)) {
        const auto settings = infrastructure::camera_connection_settings(resource);
        const auto* policy = std::get_if<std::optional<infrastructure::CameraConnectionSettings>>(&settings);
        if (policy && *policy) { return (**policy).enabled; }
    } else if (matches_endpoint(resource, "visionpro.tcp") || matches_endpoint(resource, "visionpro.modbus.tcp")) {
        const auto parsed = infrastructure::communication_endpoint(resource);
        const auto* endpoint = std::get_if<infrastructure::CommunicationEndpoint>(&parsed);
        if (endpoint && endpoint->settings) { return endpoint->settings->enabled; }
    }
    return {};
}

struct DeviceCommand {
    bool accepted;
    std::optional<Diagnostic> failure;
};

bool record_enable_setting(ControlScene& scene, const Solution& current, const ResourceDefinition& original, bool enabled)
{
    const auto found = std::ranges::find(current.resources, original.id, &ResourceDefinition::id);
    if (found == current.resources.end() || found->kind != original.kind || found->name != original.name) { return false; }
    const auto* device = std::get_if<DeviceResource>(&found->location);
    if (!device || *device != std::get<DeviceResource>(original.location)) { return false; }
    return scene.edit_draft(enabled ? QObject::tr("启用方案设备") : QObject::tr("停用方案设备"), [&](Solution& draft) -> Result<std::monostate> {
        auto entry = std::ranges::find(draft.resources, original.id, &ResourceDefinition::id);
        auto& config = std::get<DeviceResource>(entry->location).configuration;
        if(infrastructure::is_communication_adapter(std::get<DeviceResource>(entry->location).adapter)) {
            auto parsed=infrastructure::communication_endpoint(*entry);
            if(auto* error=std::get_if<Diagnostic>(&parsed)) return *error;
            auto& endpoint=std::get<infrastructure::CommunicationEndpoint>(parsed);
            if(!endpoint.settings) return Diagnostic{ErrorCode::InvalidResource,Severity::Error,{},"设备未托管启用设置。"};
            if(config.type().schema_id() && config.type().schema_id()->text()=="visionpro.communication.transport") {
                endpoint.settings->enabled=enabled;
                auto encoded=infrastructure::communication_config(endpoint);
                if(auto* error=std::get_if<Diagnostic>(&encoded)) return *error;
                config=std::get<ConfigValue>(std::move(encoded));return std::monostate{};
            }
        }
        auto fields = *config.fields();
        const auto field = std::ranges::find_if(fields, [](const auto& f) { return f.id.text() == "enabled"; });
        if (field == fields.end()) { return Diagnostic{ErrorCode::InvalidResource, Severity::Error, {}, "Device has no enable setting."}; }
        field->value = ConfigValue::boolean(enabled);
        auto changed = ConfigValue::record(config.type(), fields);
        if (const auto* error = std::get_if<Diagnostic>(&changed)) { return *error; }
        config = std::get<ConfigValue>(std::move(changed));
        return std::monostate{};
    });
}

QString resource_definition(const ResourceDefinition& resource)
{
    if (is_camera_device(resource)) {
        const auto serial = infrastructure::camera_serial(resource);
        if (const auto* issue = std::get_if<Diagnostic>(&serial)) { return text(issue->message); }
        return QObject::tr("序列号 %1").arg(text(std::get<std::string>(serial)));
    }
    if (matches_endpoint(resource, "visionpro.tcp") || matches_endpoint(resource, "visionpro.modbus.tcp")) {
        return endpoint_address(resource);
    }
    if (const auto* file = std::get_if<ManagedResource>(&resource.location)) { return text(file->path.path); }
    if (const auto* file = std::get_if<ExternalFileResource>(&resource.location)) { return text(file->path.path); }
    if (const auto* out = std::get_if<OutputPathResource>(&resource.location)) { return text(out->directory.path); }
    if (const auto* device = std::get_if<DeviceResource>(&resource.location)) { return QString::fromUtf8(device->adapter.text()); }
    const auto& sequence = std::get<ImageSequenceResource>(resource.location);
    if (const auto* dir = std::get_if<DirectorySelection>(&sequence.selection)) { return text(dir->directory.path); }
    return QObject::tr("序列 · %1 个文件").arg(std::get<std::vector<ResourcePath>>(sequence.selection).size());
}

class ResourceRow final : public QTreeWidgetItem {
public:
    ResourceRow(QTreeWidgetItem* parent, ObjectId key, QStringList columns)
        : QTreeWidgetItem(parent, columns), id(std::move(key)) {}
    ObjectId id;
};

class ResourceDialog final : public QDialog {
public:
    ResourceDialog(QWidget* parent, ControlGraphModel& model, ControlScene& scene, EditorInspector& inspector,
        RunController& controller, const ToolRegistry& registry, bool editable, ResourceView view, std::filesystem::path directory, std::function<void()> start_events)
        : QDialog(parent), model_(model), scene_(scene), inspector_(inspector), controller_(controller), registry_(registry), editable_(editable), view_(view), directory_(std::move(directory))
    {
        setObjectName(dialog_name(view));
        setWindowTitle((view == ResourceView::Cameras ? tr("全局相机管理 · %1") :
            view == ResourceView::Communication ? tr("通信管理 · %1") : tr("方案资源 · %1")).arg(text(model_.draft().name)));
        setWindowModality(Qt::WindowModal);
        setAttribute(Qt::WA_DeleteOnClose);
        auto* layout = new QVBoxLayout(this);
        session_ = new QLabel(this);
        session_->setObjectName(QStringLiteral("resourceSession"));
        session_->setTextFormat(Qt::PlainText);
        session_->setWordWrap(true);
        layout->addWidget(session_);
        tree_ = new QTreeWidget(this);
        tree_->setObjectName(QStringLiteral("solutionResourceTree"));
        tree_->setHeaderLabels({tr("资源"), tr("草稿定义"), tr("会话值 / 状态"), tr("引用位置")});
        tree_->setAccessibleName(tr("方案资源定义、运行状态和引用"));
        tree_->setAlternatingRowColors(true);
        tree_->setContextMenuPolicy(Qt::CustomContextMenu);
        connect(tree_,&QTreeWidget::customContextMenuRequested,this,[this](const QPoint& pos){
            tree_->setCurrentItem(tree_->itemAt(pos));
            auto* r=current_device();
            if(!editable_ || !r || r->kind!=ResourceKind::Device) return;
            const auto id=r->id;const auto name=text(r->name);
            QMenu menu(this);auto* rename=menu.addAction(tr("重命名…"));auto* remove=menu.addAction(tr("删除或改绑设备…"));
            auto* action=menu.exec(tree_->viewport()->mapToGlobal(pos));
            if(action==rename){
                bool ok=false;const auto value=QInputDialog::getText(this,tr("重命名设备"),tr("设备名称"),QLineEdit::Normal,name,&ok).trimmed();
                if(ok && !value.isEmpty() && value!=name) scene_.edit_draft(tr("重命名设备"),[&](Solution& draft)->Result<std::monostate>{
                    const auto device=std::ranges::find(draft.resources,id,&ResourceDefinition::id);
                    if(device==draft.resources.end()) return Diagnostic{ErrorCode::UnknownTarget,Severity::Error,{},"设备已移除。"};
                    device->name=value.toStdString();return std::monostate{};
                });
            } else if(action==remove) edit_device_removal(this,model_,scene_,id);
            focus_resource(id);
        });
        tree_->setColumnWidth(0, 175);
        tree_->setColumnWidth(1, 220);
        tree_->setColumnWidth(2, 175);
        if (view == ResourceView::All) { layout->addWidget(tree_, 1); }
        else {
            auto* split = new QSplitter(Qt::Horizontal, this);
            split->addWidget(tree_);
            tree_->setColumnHidden(1, true);
            tree_->setColumnWidth(0, 120); tree_->setColumnWidth(2, 95);
            auto* tabs = make_workspace_tab_widget(split);
            detail_tabs_ = tabs;
            details_ = new QTextEdit(tabs);
            details_->setReadOnly(true); details_->setAccessibleName(tr("所选设备完整参数"));
            if(view==ResourceView::Communication){
                auto* page=new QWidget(tabs);
                auto* content=new QVBoxLayout(page);
                auto* selection=new QHBoxLayout;
                plc_address_=new QComboBox(page);plc_address_->setAccessibleName(tr("查看 PLC 地址"));
                plc_master_=new QPushButton(tr("定位主地址"),page);
                selection->addWidget(plc_address_,1);selection->addWidget(plc_master_);
                content->addLayout(selection);content->addWidget(details_);
                connect(plc_address_,&QComboBox::currentIndexChanged,this,[this]{update_edit();});
                connect(plc_master_,&QPushButton::clicked,this,[this]{
                    plc_address_->setCurrentIndex(plc_address_->findData(plc_master_->property("address")));
                });
                tabs->addTab(page,tr("设备详情"));
            } else tabs->addTab(details_, tr("设备详情"));
            if (view == ResourceView::Cameras) {
                camera_debug_ = new CameraDebugPanel(tabs);
                tabs->addTab(camera_debug_, tr("试拍与画面"));
                camera_split_ = split;
                empty_camera_ = new QWidget(this);
                auto* empty = new QVBoxLayout(empty_camera_);
                empty->addStretch();
                empty->addWidget(new QLabel(tr("此方案尚未添加相机"), empty_camera_), 0, Qt::AlignCenter);
                add_first_camera_ = new QPushButton(tr("添加相机…"), empty_camera_);
                add_first_camera_->setEnabled(editable_);
                empty->addWidget(add_first_camera_, 0, Qt::AlignCenter);
                empty->addStretch();
                layout->addWidget(empty_camera_, 1);
            }
            split->addWidget(tabs); split->setSizes({390, 510});
            layout->addWidget(split, 1);
            auto* timer = new QTimer(this);
            timer->setInterval(500);
            connect(timer, &QTimer::timeout, this, [this]{ if (isVisible()) refresh_devices(); });
            connect(&controller_, &RunController::changed, this, [this]{ if (isVisible()) refresh_devices(); });
            connect(&model_, &QtNodes::AbstractGraphModel::modelReset, this, [this]{ if (isVisible()) rebuild(); }, Qt::QueuedConnection);
            timer->start();
        }
        poll_results_ = new QTreeWidget(this);
        poll_results_->setObjectName(QStringLiteral("plcPollResults"));
        poll_results_->setAccessibleName(tr("所选设备的后台轮询记录"));
        poll_results_->setHeaderLabels({tr("轮询地址"), tr("寄存器"), tr("状态"), tr("最近读值"), tr("成功读取"), tr("更新"), tr("最近诊断"), tr("最近读取时间")});
        poll_results_->setRootIsDecorated(false);
        poll_results_->setAlternatingRowColors(true);
        poll_results_->header()->setSectionResizeMode(QHeaderView::ResizeToContents);
        poll_results_->setMaximumHeight(150);
        poll_results_->setToolTip(tr("刷新只显示后台已有记录，不会立即读取寄存器。读取次数统计成功读取，更新次数按该地址的去重设置统计。"));
        poll_results_->hide();
        layout->addWidget(poll_results_);
        capability_ = new QLabel(this);
        capability_->setWordWrap(true);
        layout->addWidget(capability_);
        feedback_ = new QLabel(this);
        feedback_->setObjectName("deviceCommandFeedback");
        feedback_->setTextFormat(Qt::PlainText);
        feedback_->setTextInteractionFlags(Qt::TextSelectableByMouse | Qt::TextSelectableByKeyboard);
        feedback_->setWordWrap(true);
        layout->addWidget(feedback_);
        if (view == ResourceView::Cameras) {
            camera_controls_ = new QWidget(this);
            auto* camera_layout = new QVBoxLayout(camera_controls_);
            camera_layout->setContentsMargins(0, 0, 0, 0);
            layout->addWidget(camera_controls_);
            auto* owners=new QHBoxLayout;
            camera_owners_=new QComboBox(this);camera_owners_->setObjectName("armedCameraWorkflows");
            camera_owners_->setPlaceholderText(tr("无已布防流程"));
            owners->addWidget(new QLabel(tr("本机已布防"),this));owners->addWidget(camera_owners_,1);
            locate_owner_=new QPushButton(tr("定位流程"),this);
            disarm_owner_=new QPushButton(tr("撤防此流程"),this);disarm_owner_->setObjectName("disarmCameraWorkflow");
            owners->addWidget(locate_owner_);owners->addWidget(disarm_owner_);camera_layout->addLayout(owners);
            const auto selected_owner=[this]() -> std::optional<WorkflowId> {
                const auto* r=current_device();if(!r)return {};
                const auto key=camera_owners_->currentData().toString();
                for(const auto& [id,name]:controller_.armed_camera_flows(r->id))if(text(id.to_string())==key)return id;
                return {};
            };
            connect(locate_owner_,&QPushButton::clicked,this,[this,selected_owner]{
                if(auto id=selected_owner();id && scene_.select_workflow(*id))close();
            });
            connect(disarm_owner_,&QPushButton::clicked,this,[this,selected_owner]{
                if(auto id=selected_owner())controller_.stop_trigger(*id,TriggerStopMode::Drain);
                update_edit();
            });
            camera_route_ = new QPushButton(tr("硬触发流程顺序…"), this);
            camera_route_->setObjectName("manageCameraTriggerRoute");
            auto* actions = new QHBoxLayout;
            camera_properties_=new QPushButton(tr("自定义参数与收藏…"),this);
            actions->addWidget(camera_properties_);
            connect(camera_properties_,&QPushButton::clicked,this,[this]{
                auto* r=current_device();if(!r || !is_camera_device(*r))return;
                auto copy=*r;
                auto manager=controller_.existing_device_manager();
                if(editable_) save_device(edit_camera_device(this,&copy,&model_.draft(),manager,directory_,true));
                else {
                    auto base=infrastructure::camera_draft_base_settings(copy);
                    if(auto* setup=std::get_if<std::optional<infrastructure::CameraBaseSettings>>(&base)){
                        auto saved=setup->value_or(infrastructure::CameraBaseSettings{});
                        edit_camera_properties(this,[&]{return manager ? manager->camera_capabilities(copy):std::nullopt;},
                            saved.gain.mode,saved.setup.profile,false);
                    }
                }
            });
            actions->addWidget(camera_route_); actions->addStretch(); camera_layout->addLayout(actions);
            connect(camera_route_, &QPushButton::clicked, this, [this] {
                if (const auto* r = current_device(); r && is_camera_device(*r)) {
                    edit_camera_trigger_route(this, model_, scene_, r->id, editable_); rebuild();
                }
            });
        }
        auto* buttons = new QDialogButtonBox(QDialogButtonBox::Close, this);
        QHBoxLayout* device_actions = nullptr;
        if (view == ResourceView::Communication) {
            device_actions = new QHBoxLayout;
            device_actions->addWidget(new QLabel(tr("当前设备"), this));
            layout->addLayout(device_actions);
            auto* events = new QPushButton(tr("接收事件…"), this);
            events->setObjectName("manageCommunicationEvents");
            auto* controls = new QHBoxLayout;
            controls->addWidget(new QLabel(tr("方案通信规则"), this));
            controls->addWidget(events);
            auto* triggers=new QPushButton(tr("全局触发…"),this);controls->addWidget(triggers);
            connect(triggers,&QPushButton::clicked,this,[this]{edit_global_triggers(this,model_,scene_,controller_,editable_);rebuild();});
            auto* templates = new QPushButton(tr("发送定义…"), this);
            controls->addWidget(templates);
            connect(templates, &QPushButton::clicked, this, [this] {
                edit_named_sends(this, model_, scene_, editable_,controller_); rebuild();
            });
            comm_debug_ = new QPushButton(tr("试收发与报文监视…"), this);
            comm_debug_->setObjectName("openCommunicationDebug");
            connect(comm_debug_, &QPushButton::clicked, this, [this] { open_debug(); });
            for (auto page : {SignalView::Notifications, SignalView::Heartbeats}) {
                const bool heartbeat = page == SignalView::Heartbeats;
                auto* button = new QPushButton(heartbeat ? tr("心跳管理…") : tr("状态通知…"),this);
                button->setObjectName(heartbeat ? "manageCommunicationHeartbeats" : "manageCommunicationNotifications");
                controls->addWidget(button);
                connect(button,&QPushButton::clicked,this,[this,page] {
                    const auto* device = current_device();
                    edit_communication_signals(this,model_,scene_,controller_,page,editable_,
                        device ? std::optional{device->id} : std::nullopt);
                    rebuild();
                });
            }
            auto* packageButton=new QPushButton(tr("配置包"),this);
            auto* packageMenu=new QMenu(packageButton);
            add_communication_package_actions(*packageMenu,this,model_,scene_,editable_);
            packageButton->setMenu(packageMenu);
            controls->addWidget(packageButton);
            controls->addStretch();
            layout->addLayout(controls);
            connect(events, &QPushButton::clicked, this, [this, start_events=std::move(start_events)] {
                const auto* device = current_device();
                edit_communication_events(this, model_, scene_, controller_, editable_,
                    device ? std::optional{device->id} : std::nullopt, start_events);
                rebuild();
            });
        }
        auto* refresh = buttons->addButton(tr("刷新"), QDialogButtonBox::ActionRole);
        refresh->setObjectName(QStringLiteral("refreshResources"));
        auto* create = buttons->addButton(tr("添加设备"), QDialogButtonBox::ActionRole);
        auto* menu = new QMenu(create);
        if (view == ResourceView::Cameras) {
            add_camera_ = create;
            create->setText(tr("添加相机…"));
            create->setObjectName(QStringLiteral("addManagedCamera"));
            connect(create, &QPushButton::clicked, this, [this] { save_device(edit_camera_device(this,nullptr,&model_.draft(),nullptr,directory_)); });
            connect(add_first_camera_, &QPushButton::clicked, create, &QPushButton::click);
        } else {
            if (view == ResourceView::All) { menu->addAction(tr("相机…"), this, [this] { save_device(edit_camera_device(this,nullptr,&model_.draft(),nullptr,directory_)); }); }
            menu->addAction(tr("TCP 连接…"), this, [this] { save_device(edit_endpoint(this, "visionpro.tcp", nullptr)); });
            const auto add_endpoint=[&](QMenu* parent,QString title,std::string_view adapter){
                parent->addAction(title,this,[this,adapter]{save_device(edit_endpoint(this,adapter,nullptr,&model_.draft()));});
            };
            add_endpoint(menu,tr("TCP 服务端…"),"visionpro.tcp.server");
            add_endpoint(menu,tr("UDP…"),"visionpro.udp");
            add_endpoint(menu,tr("串口…"),"visionpro.serial");
            add_endpoint(menu,tr("模拟 IO／光源控制器…"),"visionpro.controller.simulated");
            add_endpoint(menu,tr("Modbus 串口…"),"visionpro.modbus.serial");
            auto* protocols=menu->addMenu(tr("其他 PLC 协议"));
            for(const auto& protocol:core::plc_vendor_adapters) add_endpoint(protocols,QString::fromUtf8(protocol.label),protocol.id);
            menu->addAction(tr("Modbus TCP 连接…"), this, [this] { save_device(edit_endpoint(this, "visionpro.modbus.tcp", nullptr)); });
            if (view == ResourceView::All) {
                create->setText(tr("添加资源"));
                menu->addAction(tr("数据队列…"), this, [this] { add_queue(); });
            } else { create->setText(tr("添加通信设备…")); }
            create->setMenu(menu);
        }
        create->setEnabled(editable_);
        const auto device_action = [&](const QString& name) {
            if (!device_actions) { return buttons->addButton(name, QDialogButtonBox::ActionRole); }
            auto* button = new QPushButton(name, this);
            device_actions->addWidget(button);
            return button;
        };
        edit_ = device_action(tr("编辑定义…"));
        edit_->setObjectName(QStringLiteral("editResourceDefinition"));
        connect_ = device_action(tr("连接"));
        disconnect_ = device_action(tr("断开"));
        if (device_actions) {
            device_actions->addWidget(comm_debug_);
            device_actions->addStretch();
        }
        connect_->setObjectName(QStringLiteral("connectSolutionDevice"));
        disconnect_->setObjectName(QStringLiteral("disconnectSolutionDevice"));
        connect(connect_, &QPushButton::clicked, this, [this] { device_command(true); });
        connect(disconnect_, &QPushButton::clicked, this, [this] { device_command(false); });
        auto* migrate = buttons->addButton(tr("检查旧配置…"), QDialogButtonBox::ActionRole);
        migrate->setObjectName("reviewDeviceMigration");
        connect(migrate, &QPushButton::clicked, this, [this] {
            review_device_migration(this, model_, scene_, view_ == ResourceView::Cameras ? MigrationScope::Camera :
                view_ == ResourceView::Communication ? MigrationScope::Plc : MigrationScope::All, editable_);
            rebuild();
        });
        layout->addWidget(buttons);
        connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::close);
        connect(refresh, &QPushButton::clicked, this, [this] { rebuild(); });
        connect(edit_, &QPushButton::clicked, this, [this] { edit_current(); });
        connect(tree_, &QTreeWidget::currentItemChanged, this, [this] { update_edit(); });
        resize(view_==ResourceView::All ? 880 : 1050, view_==ResourceView::All ? 490 : 640);
    }
    void focus_resource(std::optional<ResourceId> selected)
    {
        rebuild();
        if (!selected) { return; }
        const auto row = rows_.find(*selected);
        tree_->setCurrentItem(row == rows_.end() ? nullptr : row->second);
        if (row != rows_.end()) { tree_->scrollToItem(row->second); }
    }
private:
    QTreeWidgetItem* group(const QString& title)
    {
        auto* item = new QTreeWidgetItem(tree_, {title});
        item->setExpanded(true);
        return item;
    }
    ResourceRow* append(QTreeWidgetItem* group, ObjectId id, const QString& name, const QString& definition)
    {
        auto* row = new ResourceRow(group, id, {name, definition, tr("—"), tr("—")});
        std::visit([row](auto key) { row->setToolTip(0, text(key.to_string())); }, id);
        row->setToolTip(1, definition);
        rows_.emplace(id, row);
        return row;
    }
    void append_device_details(QStringList& lines, const ResourceDefinition& r)
    {
        const auto* device=std::get_if<DeviceResource>(&r.location);
        if(!device)return;
        lines << tr("适配器  %1").arg(QString::fromUtf8(device->adapter.text()));
        static const std::map<std::string_view,QString> names{
            {"serial",tr("序列号")},{"strobe_channels",tr("频闪通道数")},{"mode",tr("采集模式")},
            {"timeout_ms",tr("取帧超时 (ms)")},{"enabled",tr("启用")},{"auto_reconnect",tr("自动重连")},
            {"reconnect_timeout_ms",tr("重连时限 (ms)")},{"use_device_acquisition",tr("方案统一采集参数")},
            {"managed",tr("方案管理连接")},{"host",tr("IPv4 地址")},{"port",tr("端口")},{"unit",tr("单元号")},{"poll_interval_ms",tr("轮询间隔 (ms)")},
            {"receive_delimiter",tr("接收结束符")},{"exposure_mode",tr("曝光模式")},{"gain_mode",tr("增益模式")},
            {"exposure_us",tr("曝光 (µs)")},{"gain",tr("增益")},{"trigger_line",tr("硬触发输入线")}};
        const bool wrapped=device->configuration.type().schema_id() && device->configuration.type().schema_id()->text()=="visionpro.communication.transport";
        if(const auto* fields=device->configuration.fields(); fields && !wrapped) for(const auto& f:*fields){
            if(f.id.text()=="addresses" || f.id.text()=="receive_delimiter" || f.id.text()=="read_chunk")continue;
            if (device->adapter.text()=="visionpro.tcp" && (f.id.text()=="unit" || f.id.text()=="poll_interval_ms")) continue;
            auto it=names.find(f.id.text());
            const auto* value=f.value.optional_value();
            auto display=value ? shared_value_text(*value) : shared_value_text(f.value);
            if(f.value.type().kind()==TypeKind::Optional && !value)display=tr("未指定");
            if(auto* on=f.value.as_bool())display=*on?tr("是"):tr("否");
            if(f.id.text()=="exposure_mode" || f.id.text()=="gain_mode"){
                if(display=="Current")display=tr("沿用设备设置");
                else if(display=="Fixed")display=tr("固定值");
                else if(display=="Once")display=tr("一次自动");
                else if(display=="Continuous")display=tr("连续自动");
            }
            lines << (it==names.end()?QString::fromUtf8(f.id.text()):it->second)+QStringLiteral("  ")+display;
        }
        if(matches_endpoint(r,"visionpro.tcp")) {
            auto parsed=infrastructure::communication_endpoint(r);
            if (auto* ep=std::get_if<infrastructure::CommunicationEndpoint>(&parsed)) {
                using Kind=infrastructure::CommunicationTransportKind;
                const auto& transport=ep->transport;
                switch(transport.kind){
                case Kind::TcpClient: lines<<tr("角色  TCP 客户端");break;
                case Kind::TcpServer: lines<<tr("角色  TCP 服务端");break;
                case Kind::Udp: lines<<tr("角色  UDP");break;
                case Kind::Serial: lines<<tr("角色  串口");break;
                case Kind::SimulatedController: lines<<controller_details(transport.controller,&model_.draft());return;
                }
                if(wrapped)lines<<endpoint_address(r);
                lines<<tr("数据上传  %1").arg(transport.upload?tr("开"):tr("关"));
                if(ep->receive_delimiter) {
                    const auto& bytes=*ep->receive_delimiter;
                    auto hex=QByteArray(reinterpret_cast<const char*>(bytes.data()),qsizetype(bytes.size())).toHex(' ').toUpper();
                    lines<<tr("接收结束符（HEX）  %1").arg(QString::fromLatin1(hex));
                } else if(ep->receive_mode == infrastructure::TcpReceiveMode::ReadChunk) lines<<tr("接收格式  按本次读取");
                else lines<<tr("旧长度头待迁移，请选择对端支持的接收方式");
            }
        }
        if(matches_endpoint(r,"visionpro.modbus.tcp")) {
            auto parsed=infrastructure::communication_endpoint(r);
            auto* ep=std::get_if<infrastructure::CommunicationEndpoint>(&parsed);
            if(wrapped && ep)lines<<endpoint_address(r);
            if(!ep || !ep->addresses || ep->addresses->empty()){
                if(plc_address_){plc_address_->hide();plc_master_->hide();}
                return;
            }
            using namespace infrastructure;
            const auto& addresses=*ep->addresses;
            bool can_follow=false;
            if(plc_address_){
                QSignalBlocker blocked(plc_address_);
                const auto selected=plc_address_->currentData();
                bool changed=plc_address_->count()!=int(addresses.size()+1);
                for(int i=0;!changed && i<int(addresses.size());++i)
                    changed=plc_address_->itemData(i+1)!=text(addresses[i].id.to_string()) || plc_address_->itemText(i+1)!=text(addresses[i].name);
                if(changed){
                    plc_address_->clear();plc_address_->addItem(tr("所有 PLC 地址"));
                    for(const auto& address:addresses)plc_address_->addItem(text(address.name),text(address.id.to_string()));
                    plc_address_->setCurrentIndex(std::max(0,plc_address_->findData(selected)));
                }
                plc_address_->show();
            }
            const auto adapter=device->adapter.text();
            const bool modbus=adapter.starts_with("visionpro.modbus.");
            const bool station=!adapter.starts_with("visionpro.melsec.3e.") && adapter!="visionpro.logix.cip.tcp";
            for(const auto& a:addresses){
                if(plc_address_ && plc_address_->currentIndex()>0 && plc_address_->currentData()!=text(a.id.to_string()))continue;
                const auto operation=a.function==PlcFunction::ReadHolding?(modbus?tr("读（FC03）"):tr("读")):
                    a.function==PlcFunction::WriteSingle?(modbus?tr("写（FC06）"):tr("写")):(modbus?tr("写（FC16）"):tr("写"));
                const QStringList types{"UInt16","Int16","UInt32","Int32","Float32","String"},orders{"ABCD","BADC","CDAB","DCBA"};
                auto area=a.area.empty()?(modbus?tr("保持寄存器"):tr("默认区")):text(a.area);
                lines<<tr("%1 · %2 · %3 · 地址 %4 × %5 · %6 · 字序 %7").arg(text(a.name),operation,area).arg(a.address)
                    .arg(a.quantity).arg(types.at(int(a.value_type)),orders.at(int(a.order)));
                QStringList options;
                if(station) options<<tr("站号 %1（%2）").arg(a.unit.value_or(ep->unit)).arg(a.unit?tr("地址指定"):tr("设备默认"));
                options<<(a.response_timeout_ms?tr("应答超时 %1 ms").arg(*a.response_timeout_ms):tr("应答超时未单设（后台轮询默认 1000 ms）"));
                if(a.value_type==PlcValueType::String) options<<(a.encoding==PlcTextEncoding::Utf8?"UTF-8":"ASCII")
                    <<(a.string_nul?tr("结尾加 NUL"):tr("结尾无 NUL"));
                if(adapter=="visionpro.modbus.serial") options<<(a.serial_mode==PlcSerialMode::Rtu?"RTU":"ASCII");
                lines<<"    "+options.join(" · ");
                QString schedule=tr("未轮询");
                if(a.follows){
                    const auto master=std::ranges::find(addresses,*a.follows,&PlcAddressItem::id);
                    schedule=tr("跟随主地址 %1").arg(master==addresses.end()?text(a.follows->to_string()):text(master->name));
                    if(plc_address_ && plc_address_->currentIndex()>0 && master!=addresses.end()){
                        plc_master_->setProperty("address",text(master->id.to_string()));can_follow=true;
                    }
                } else if(a.poll_interval_ms) schedule=tr("独立，每 %1 ms").arg(*a.poll_interval_ms);
                lines<<tr("    %1 · 上传%2 · 去重%3").arg(schedule,a.upload?tr("开"):tr("关"),a.suppress_duplicates?tr("开"):tr("关"));
            }
            if(plc_master_)plc_master_->setVisible(can_follow);
        }
    }
    void show_references(const Solution& draft)
    {
        std::map<ObjectId, QStringList> references;
        for (const auto& d : draft.send_definitions) references[d.device] << tr("发送定义 / %1").arg(text(d.name));
        for (const auto& rule : draft.communication_events) {
            const auto label = tr("接收事件 / %1").arg(text(rule.name));
            references[rule.device] << label;
            for (const auto& target : rule.targets) { references[target.workflow] << label; }
        }
        for (const auto& rule : draft.communication_signals) {
            const auto label = (std::holds_alternative<HeartbeatSignal>(rule.source) ? tr("心跳 / ") : tr("状态通知 / ")) + text(rule.name);
            references[rule.device] << label;
            if (auto* flow = std::get_if<WorkflowStateSignal>(&rule.source)) { references[flow->workflow] << label; }
            if (auto* camera = std::get_if<CameraStateSignal>(&rule.source)) { references[camera->camera] << label; }
        }
        for(const auto& route:draft.camera_trigger_routes) references[route.camera]<<tr("硬触发流程顺序");
        for (const auto& flow : draft.workflows) {
            const auto flow_name = text(flow.name);
            if (flow.trigger && flow.trigger->camera) {
                references[flow.trigger->camera->device] << tr("%1 / 流程触发").arg(flow_name);
            }
            for (const auto& node : flow.nodes) {
                const auto path = flow_name + QStringLiteral(" / ") + text(node.name);
                for (const auto& mapping : node.result_variables) {
                    if (mapping.scope == VariableScope::Global) { references[mapping.variable] << path; }
                }
                for (const auto& slot : node.resources) { references[slot.resource.id] << path; }
                if (const auto* tool = std::get_if<ToolConfiguration>(&node.configuration)) {
                    if(tool->send_definition) {
                        const auto d=std::ranges::find(draft.send_definitions,*tool->send_definition,&SendDefinition::id);
                        if(d!=draft.send_definitions.end()) references[d->device]<<path;
                    }
                    for (const auto& id : tool->shared_targets) { std::visit([&](auto key) { references[key] << path; }, id); }
                }
                for (const auto& binding : node.bindings) {
                    for (const auto& source : binding.sources) {
                        if (const auto* ref = std::get_if<ResourceReference>(&source)) { references[ref->id] << path; }
                        if (const auto* ref = std::get_if<GlobalReference>(&source)) { references[ref->variable] << path; }
                        if (const auto* selector = binding_selector(source)) {
                            for (const auto& step : *selector) {
                                const auto* dynamic = std::get_if<DynamicElementSelection>(&step);
                                if (const auto* ref = dynamic ? std::get_if<IndexGlobalReference>(&dynamic->source) : nullptr) {
                                    references[ref->variable] << path;
                                }
                            }
                        }
                    }
                }
            }
        }
        for (auto& [id, uses] : references) {
            const auto row = rows_.find(id);
            if (row == rows_.end()) { continue; }
            uses.removeDuplicates();
            row->second->setText(3, uses.join(QStringLiteral("、")));
            row->second->setToolTip(3, uses.join(u'\n'));
        }
    }
    void rebuild()
    {
        const auto* selected = dynamic_cast<ResourceRow*>(tree_->currentItem());
        const auto old = selected ? std::optional{selected->id} : std::nullopt;
        ++refresh_;
        const QSignalBlocker tree_blocker(tree_);
        const auto previous_devices = device_rows_;
        rows_.clear();
        tree_->clear();
        const auto& draft = model_.draft();
        auto* cameras = group(tr("相机"));
        auto* endpoints = group(tr("通信连接"));
        auto* controllers=group(tr("控制器"));
        auto* variables = group(tr("全局变量"));
        auto* queues = group(tr("数据队列"));
        auto* triggers = group(tr("流程触发"));
        auto* files = group(tr("其他方案资源"));
        if (view_ != ResourceView::All) {
            for (auto* item : {variables, queues, triggers, files}) { item->setHidden(true); }
            cameras->setHidden(view_ != ResourceView::Cameras);
            endpoints->setHidden(view_ != ResourceView::Communication);
            controllers->setHidden(view_ != ResourceView::Communication);
        }
        std::vector<ResourceDefinition> device_rows;
        for (const auto& resource : draft.resources) {
            const bool endpoint = matches_endpoint(resource, "visionpro.tcp") || matches_endpoint(resource, "visionpro.modbus.tcp");
            auto* section = is_camera_device(resource) ? cameras : matches_endpoint(resource,"visionpro.controller.simulated") ? controllers : endpoint ? endpoints : files;
            if (section->isHidden()) { continue; }
            auto description = resource_definition(resource);
            if (const auto enabled = configured_enabled(resource)) {
                description += *enabled ? tr(" · 配置已启用") : tr(" · 配置已停用");
            }
            auto* row = append(section, resource.id, text(resource.name), description);
            if (section == cameras || section == endpoints || section == controllers) {
                row->setText(2, tr("未连接"));
                device_rows.push_back(resource);
            }
        }
        std::erase_if(device_views_, [&](const auto& entry) {
            auto before=std::ranges::find(previous_devices,entry.first,&ResourceDefinition::id);
            auto now=std::ranges::find(device_rows,entry.first,&ResourceDefinition::id);
            return before==previous_devices.end() || now==device_rows.end() || before->location!=now->location;
        });
        device_rows_ = std::move(device_rows);
        if (empty_camera_) {
            const bool empty = device_rows_.empty();
            empty_camera_->setVisible(empty);
            for (auto* w : std::initializer_list<QWidget*>{camera_split_, camera_controls_, add_camera_, edit_, connect_, disconnect_}) {
                w->setVisible(!empty);
            }
        }
        refresh_devices();
        for (const auto& variable : draft.variables) {
            append(variables, variable.id, text(variable.name), tr("初值 %1").arg(shared_value_text(variable.initial_value)));
        }
        for (const auto& queue : draft.queues) {
            append(queues, queue.id, text(queue.name), tr("容量 %1").arg(queue.capacity));
        }
        for (const auto& flow : draft.workflows) {
            auto mode = tr("手动运行");
            if (flow.trigger) {
                mode = flow.trigger->camera ? tr("相机帧") : flow.trigger->mode == TriggerMode::External
                    ? tr("外部帧") : tr("时钟 · %1 ms").arg(flow.trigger->interval_ms);
                mode += QStringLiteral(" · ") + QString::fromUtf8(flow.trigger->source.text());
            }
            auto* row = append(triggers, flow.id, text(flow.name), mode);
            const auto camera = controller_.camera_status(flow.id);
            row->setText(2, camera.isEmpty() ? controller_.trigger_status(flow.id) : camera);
        }
        show_references(draft);
        for (int i = 0; i < tree_->topLevelItemCount(); ++i) {
            auto* section = tree_->topLevelItem(i);
            if (!section->childCount()) { section->setText(1, tr("尚无定义")); }
        }
        if (old && rows_.contains(*old)) { tree_->setCurrentItem(rows_.at(*old)); }
        else if (view_ != ResourceView::All && !device_rows_.empty()) { tree_->setCurrentItem(rows_.at(device_rows_.front().id)); }
        update_edit();
        auto preview = controller_.shared_preview();
        if (const auto* issue = std::get_if<Diagnostic>(&preview)) { session_->setText(run_diagnostic_text(*issue)); return; }
        const auto& live = std::get<std::optional<SessionSharedPreview>>(preview);
        if (!live) { session_->setText(tr("草稿定义 · 尚无活动运行快照")); return; }
        session_->setText(tr("草稿定义 · 会话快照 %1（刷新时）").arg(live->snapshot.identity().snapshot.value()));
        if (view_ != ResourceView::All || (draft.variables.empty() && draft.queues.empty())) { return; }
        on_worker(this, [live = *live]() -> Result<Values> {
            Values values;
            auto globals = live.data->read_all();
            if (const auto* issue = std::get_if<Diagnostic>(&globals)) { return *issue; }
            for (const auto& entry : std::get<std::vector<GlobalVariableEntry>>(globals)) {
                values.emplace(entry.variable, shared_value_text(entry.current_value));
            }
            for (const auto& queue : live.snapshot.solution().queues) {
                auto contents = live.data->preview(queue.id);
                if (const auto* issue = std::get_if<Diagnostic>(&contents)) { values.emplace(queue.id, run_diagnostic_text(*issue)); }
                else { values.emplace(queue.id, tr("待取 %1 条").arg(std::get<QueuePreview>(contents).messages.size())); }
            }
            return values;
        }, [this, generation = refresh_](Result<Values> outcome) {
            if (generation != refresh_) { return; }
            if (const auto* issue = std::get_if<Diagnostic>(&outcome)) { session_->setText(run_diagnostic_text(*issue)); return; }
            const auto& values = std::get<Values>(outcome);
            for (const auto& [id, row] : rows_) {
                if (!std::holds_alternative<VariableId>(id) && !std::holds_alternative<QueueId>(id)) { continue; }
                const auto found = values.find(id);
                row->setText(2, found == values.end() ? tr("该快照无此定义") : found->second);
            }
        });
    }
    void refresh_devices()
    {
        auto manager = controller_.existing_device_manager();
        if (!manager || device_rows_.empty()) { if (details_) update_edit(); return; }
        if (reading_) return;
        reading_ = true;
        on_worker(this, [manager, devices = device_rows_]() -> Result<DeviceViews> {
            DeviceViews values;
            for (const auto& r : devices) {
                DeviceView view{manager->status(r), {}, manager->matches_running_settings(r)};
                if (matches_endpoint(r, "visionpro.modbus.tcp")) { view.polls = manager->poll_status(r); }
                values.emplace(r.id, std::move(view));
            }
            return values;
        }, [this, generation = refresh_, manager](Result<DeviceViews> result) {
            reading_ = false;
            if (generation != refresh_ || controller_.existing_device_manager() != manager) { refresh_devices(); return; }
            if (auto* views = std::get_if<DeviceViews>(&result)) {
                device_views_ = std::move(*views);
                for (const auto& [id, value] : device_views_) {
                    auto* row = rows_.at(id);
                    row->setText(2, device_state(value.status)); row->setToolTip(2, row->text(2));
                }
                update_edit();
            }
        });
    }
    bool matches_active_definition(const ResourceDefinition* r) const
    {
        if (!r || !controller_.existing_device_manager()) return false;
        const auto it = device_views_.find(r->id);
        return it != device_views_.end() && it->second.matches;
    }
    void open_debug()
    {
        auto* r = current_device();
        auto manager = controller_.existing_device_manager();
        if (!r || !manager) return;
        auto definition = *r;
        if (auto* dialog=findChild<QDialog*>("communicationDebugDialog")) {
            if (debug_device_==definition.id) {
                if(auto* page=detail_tabs_->findChild<QWidget*>("communicationDebugPage")) detail_tabs_->setCurrentWidget(page);
                return;
            }
            dialog->close();
        }
        on_worker(this, [manager, definition]() -> Result<std::shared_ptr<const infrastructure::CommunicationLease>> {
                if (!manager->matches_running_settings(definition)) return Diagnostic{ErrorCode::ResourceVersionMismatch,Severity::Error,{},"设备定义已变更，请先发布当前配置。"};
                return manager->communication(definition);
            },
            [this, manager, definition](Result<std::shared_ptr<const infrastructure::CommunicationLease>> result) {
                if (controller_.existing_device_manager() != manager) return;
                if (auto* d = std::get_if<Diagnostic>(&result)) { report_device(definition, tr("试收发"), run_diagnostic_text(*d)); return; }
                const auto* selected=current_device();
                if (!selected || selected->id!=definition.id || selected->location!=definition.location || !matches_active_definition(selected)) return;
                if(auto simulation=std::get<std::shared_ptr<const infrastructure::CommunicationLease>>(result)->simulated_controller()){
                    show_controller_console(this,std::move(simulation));return;
                }
                debug_device_=definition.id;
                show_communication_debug(this, definition, std::get<std::shared_ptr<const infrastructure::CommunicationLease>>(result), {}, detail_tabs_,
                    [this,id=definition.id] {
                        std::vector<CommunicationEventRule> rules;
                        for(const auto& rule:model_.draft().communication_events) if(rule.device==id) rules.push_back(rule);
                        return rules;
                    });
            });
    }
    const ResourceDefinition* current_device() const
    {
        const auto* row = dynamic_cast<ResourceRow*>(tree_->currentItem());
        const auto* id = row ? std::get_if<ResourceId>(&row->id) : nullptr;
        if (!id) { return nullptr; }
        const auto& resources = model_.draft().resources;
        const auto pos = std::ranges::find(resources, *id, &ResourceDefinition::id);
        return pos != resources.end() ? &*pos : nullptr;
    }
    void show_poll_results(const ResourceDefinition* resource)
    {
        using namespace infrastructure;
        auto clear=[&]{poll_results_->clear();poll_results_->hide();};
        if (!resource || !matches_endpoint(*resource, "visionpro.modbus.tcp")) { clear(); return; }
        const auto parsed = communication_endpoint(*resource);
        const auto* endpoint = std::get_if<CommunicationEndpoint>(&parsed);
        if (!endpoint || !endpoint->addresses) { clear(); return; }
        int index=0;
        const auto found = device_views_.find(resource->id);
        const auto* view = found == device_views_.end() ? nullptr : &found->second;
        for (const auto& address : *endpoint->addresses) {
            if (!address.poll_interval_ms && !address.follows) { continue; }
            const PlcPollStatus* sample = nullptr;
            if (view) {
                const auto item = std::ranges::find(view->polls, address.id, &PlcPollStatus::id);
                if (item != view->polls.end()) { sample = &*item; }
            }
            const auto phase = view ? view->status.phase : DevicePhase::Offline;
            const bool online = phase == DevicePhase::Connected;
            QString state;
            if (!view && controller_.existing_device_manager()) { state = tr("正在查看会话记录"); }
            else if (phase == DevicePhase::Unpublished) { state = tr("草稿尚未发布"); }
            else if (!online) { state = sample && sample->sampled_at ? tr("离线 · 历史值") : tr("离线 · 未读"); }
            else if (!sample) { state = tr("当前会话无此轮询项"); }
            else if (sample && sample->error) { state = tr("读取失败"); }
            else { state = sample && sample->sampled_at ? tr("在线") : tr("在线 · 未读"); }
            const auto error = sample && sample->error ? run_diagnostic_text(*sample->error) : QString{};
            auto* row = poll_results_->topLevelItem(index++);
            if (!row) row=new QTreeWidgetItem(poll_results_);
            QString value = tr("—"), time;
            if (sample && sample->sampled_at) {
                const auto& bytes = sample->bytes;
                value = sample->value ? QString::number(*sample->value) :
                    QString::fromLatin1(QByteArray(reinterpret_cast<const char*>(bytes.data()), qsizetype(bytes.size())).toHex(' ').toUpper());
                const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(sample->sampled_at->time_since_epoch()).count();
                time = QDateTime::fromMSecsSinceEpoch(ms).toString("HH:mm:ss.zzz");
            }
            const QStringList fields{text(address.name), QString::number(address.address), state,
                value, QString::number(sample ? sample->reads : 0), QString::number(sample ? sample->updates : 0), error, time};
            for(int col=0;col<fields.size();++col) if(row->text(col)!=fields[col]) row->setText(col,fields[col]);
            row->setToolTip(0, text(address.id.to_string()));
            row->setToolTip(6, error);
        }
        while(poll_results_->topLevelItemCount()>index) delete poll_results_->takeTopLevelItem(index);
        poll_results_->setVisible(index != 0);
    }
    void update_edit()
    {
        const auto* row = dynamic_cast<ResourceRow*>(tree_->currentItem());
        const auto* device = current_device();
        display_feedback(device);
        if(plc_address_ && (!device || !matches_endpoint(*device,"visionpro.modbus.tcp"))){
            plc_address_->hide();plc_master_->hide();
        }
        show_poll_results(device);
        const bool supported = (row && std::holds_alternative<WorkflowId>(row->id)) || (device &&
            (is_camera_device(*device) || matches_endpoint(*device, "visionpro.tcp") || matches_endpoint(*device, "visionpro.modbus.tcp")));
        edit_->setEnabled(editable_ && supported);
        if (camera_route_) {
            const bool camera=device && is_camera_device(*device);
            camera_route_->setEnabled(camera);camera_properties_->setEnabled(camera);
            const auto owners=camera ? controller_.armed_camera_flows(device->id) : decltype(shown_owners_){};
            if(owners!=shown_owners_){
                const auto previous=camera_owners_->currentData();
                camera_owners_->clear();
                for(const auto& [id,name]:owners)camera_owners_->addItem(name,text(id.to_string()));
                if(!owners.empty())camera_owners_->setCurrentIndex(std::max(0,camera_owners_->findData(previous)));
                shown_owners_=owners;
            }
            locate_owner_->setEnabled(camera_owners_->count()>0);disarm_owner_->setEnabled(camera_owners_->count()>0);
        }
        using infrastructure::DevicePhase;
        const auto state = device ? device_views_.find(device->id) : device_views_.end();
        const auto phase = state == device_views_.end() ? DevicePhase::Unpublished : state->second.status.phase;
        const bool usable = device && supported && !device_busy_ && phase != DevicePhase::Unpublished && configured_enabled(*device).has_value();
        connect_->setEnabled(usable && (phase == DevicePhase::Offline || phase == DevicePhase::Disabled || phase == DevicePhase::InitializationFailed));
        disconnect_->setEnabled(usable && phase != DevicePhase::Disabled && (phase != DevicePhase::Offline || configured_enabled(*device).value_or(true)));
        const bool published = matches_active_definition(device);
        if (comm_debug_) {
            comm_debug_->setEnabled(published && phase == DevicePhase::Connected);
            if (debug_device_ && (!device || *debug_device_!=device->id || !published)) {
                if (auto* w=findChild<QDialog*>("communicationDebugDialog")) w->close();
                debug_device_.reset();
            }
        }
        if (camera_debug_) camera_debug_->set_device(controller_.existing_device_manager(),
            published && phase==DevicePhase::Connected && device ? std::optional{*device} : std::nullopt,editable_);
        if (details_) {
            QStringList lines;
            if (device) {
                lines << text(device->name) << tr("配置意图  %1").arg(configured_enabled(*device)
                    ? (*configured_enabled(*device) ? tr("启用") : tr("停用")) : tr("待确认启用和重连设置"))
                      << tr("连接状态  %1").arg(row->text(2));
                if (!published) lines << tr("此草稿与当前运行设备不同或尚未生效。");
                if (is_camera_device(*device)) {
                    auto manager=controller_.existing_device_manager();
                    const auto caps=manager && published ? manager->camera_capabilities(*device):std::nullopt;
                    if(caps) lines << (caps->stream_use==infrastructure::CameraStreamUse::Idle ? tr("采集状态  已停止采集") : tr("采集状态  正在采集"));
                    auto base=infrastructure::camera_draft_base_settings(*device);
                    if(auto saved=std::get_if<std::optional<infrastructure::CameraBaseSettings>>(&base);saved && *saved){
                        lines<<camera_favorite_details((*saved)->setup.profile,caps);
                    }else lines<<tr("自定义参数  尚未收藏");
                    for(const auto& [id,name]:controller_.armed_camera_flows(device->id)){
                        lines<<tr("占用流程  %1 仍在使用").arg(name);
                        auto timing=controller_.camera_status(id);if(!timing.isEmpty())lines<<timing;
                    }
                    for (const auto& route : model_.draft().camera_trigger_routes) {
                        if (route.camera == device->id) {
                            QStringList ordered;
                            for (auto id : route.workflows) if (auto* f=find_workflow(model_.draft(),id)) ordered << text(f->name);
                            lines << tr("硬触发顺序  %1").arg(ordered.join(QStringLiteral(" → ")));
                        }
                    }
                }
                append_device_details(lines, *device);
                lines << tr("引用位置  %1").arg(row->text(3));
            }
            const auto content = lines.join(u'\n');
            if (details_->toPlainText() != content) details_->setPlainText(content);
        }
        edit_->setToolTip(!editable_ ? tr("方案为只读") : supported ? tr("编辑草稿定义") : tr("此处只读查看"));
        if (!row) { capability_->clear(); }
        else if (device && supported) {
            if (!editable_) { capability_->setText(tr("方案为只读。连接和断开仅影响本次会话。")); }
            else if (!configured_enabled(*device)) { capability_->setText(tr("请编辑设备，确认方案加载时的启用和重连设置。")); }
            else { capability_->setText(tr("连接或断开会更新草稿中的启用设置，影响所有引用该设备的节点。保存方案后，下次打开时沿用此设置。")); }
        }
        else if (!editable_) { capability_->setText(tr("方案为只读。")); }
        else if (supported) { capability_->setText(tr("可编辑此流程的触发设置。启动和停止位于该流程的工具栏。")); }
        else { capability_->setText(tr("只读查看定义、会话值和引用。")); }
    }
    void display_feedback(const ResourceDefinition* device)
    {
        const auto it = device ? receipts_.find(device->id) : receipts_.end();
        feedback_->setText(it == receipts_.end() ? QString{} : it->second);
        feedback_->setVisible(it != receipts_.end());
    }
    void report_device(const ResourceDefinition& device, const QString& operation, const QString& message)
    {
        receipts_[device.id] = tr("%1 · %2 · %3 · %4").arg(QTime::currentTime().toString("HH:mm:ss"), text(device.name), operation, message);
        display_feedback(current_device());
    }
    void device_command(bool connecting)
    {
        const auto* device = current_device();
        if (!device || device_busy_) { return; }
        const auto operation = connecting ? tr("连接") : tr("断开");
        if(connecting) {
            const auto valid=infrastructure::validate_device_design(model_.draft());
            if(const auto* issue=std::get_if<Diagnostic>(&valid)) {report_device(*device, operation, text(issue->message));return;}
        }
        auto manager = controller_.device_manager();
        if (!manager) { report_device(*device, operation, tr("方案正在切换，暂时无法操作设备。")); return; }
        device_busy_ = true;
        update_edit();
        report_device(*device, operation, tr("正在处理…"));
        const auto definition = *device;
        // Closing the dialog keeps a requested edit. Replacing the document
        // destroys the scene and invalidates delivery to the old draft.
        on_worker(&scene_, [manager, definition, connecting]() -> Result<DeviceCommand> {
            bool accepted{};
            auto result = connecting ? manager->connect(definition, &accepted) : manager->disconnect(definition, &accepted);
            const auto* failure = std::get_if<Diagnostic>(&result);
            return DeviceCommand{accepted, failure ? std::optional{*failure} : std::nullopt};
        }, [dialog = QPointer<ResourceDialog>(this), scene = &scene_, model = &model_,
                controller = QPointer<RunController>(&controller_), manager, definition, connecting, operation, editable = editable_](Result<DeviceCommand> result) {
            const auto* command = std::get_if<DeviceCommand>(&result);
            const bool same_session = controller && controller->existing_device_manager() == manager;
            const auto enabled = configured_enabled(definition);
            const bool edit = same_session && command && command->accepted && editable && enabled && *enabled != connecting;
            const bool skipped = edit && !record_enable_setting(*scene, model->draft(), definition, connecting);
            if (!dialog) { return; }
            dialog->device_busy_ = false;
            if (!dialog->isVisible() || !same_session) { return; }
            dialog->rebuild();
            QString message;
            if (const auto* failure = std::get_if<Diagnostic>(&result)) { message = run_diagnostic_text(*failure); }
            else if (command->failure) { message = run_diagnostic_text(*command->failure); }
            else { message = command->accepted ? tr("命令已受理") : tr("命令未受理"); }
            if (skipped) { message += tr(" · 草稿已变更或暂不可编辑，未改写启用设置。"); }
            dialog->report_device(definition, operation, message);
        });
    }
    void edit_current()
    {
        const auto* row = dynamic_cast<ResourceRow*>(tree_->currentItem());
        if (!row) { return; }
        if (const auto* flow = std::get_if<WorkflowId>(&row->id)) {
            inspector_.edit_workflow_trigger(this, *flow);
            rebuild();
        } else if (const auto* selected = current_device()) {
            const auto copy = *selected;
            auto manager = controller_.existing_device_manager();
            save_device(is_camera_device(copy) ? edit_camera_device(this, &copy, &model_.draft(), manager,directory_)
                : edit_endpoint(this, std::get<DeviceResource>(copy.location).adapter.text(), &copy, &model_.draft()));
        }
    }
    void add_queue()
    {
        QDialog dialog(this);
        dialog.setWindowTitle(tr("添加队列"));
        auto* form = new QFormLayout(&dialog);
        auto* name = new QLineEdit(&dialog);
        form->addRow(tr("队列名称"), name);
        auto* schema = new QComboBox(&dialog);
        std::vector<DataType> schemas;
        const auto add = [&](const DataType& type) {
            if (type.kind() != TypeKind::Record || std::ranges::find(schemas, type) != schemas.end()) { return; }
            schemas.push_back(type);
            QStringList fields;
            for (const auto& field : type.fields()) { fields << QString::fromUtf8(field.id.text()) + u' ' + type_text(field.type); }
            schema->addItem(type_text(type) + QStringLiteral(" · ") + fields.join(QStringLiteral(", ")));
        };
        for (const auto& queue : model_.draft().queues) { add(queue.message_schema); }
        for (const auto& tool : registry_.descriptors()) {
            if (tool.shared_target && tool.shared_target->kind == SharedTargetKind::Queue) { add(tool.shared_target->type); }
        }
        form->addRow(tr("消息结构"), schema);
        auto* cap = new QSpinBox(&dialog);
        cap->setRange(1, std::numeric_limits<int>::max());
        cap->setValue(32);
        form->addRow(tr("容量"), cap);
        auto* overflow = new QComboBox(&dialog);
        overflow->addItems({tr("等待空间"), tr("拒绝新消息"), tr("丢弃最旧消息")});
        overflow->setCurrentIndex(1);
        form->addRow(tr("队列满时"), overflow);
        auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
        form->addRow(buttons);
        buttons->button(QDialogButtonBox::Ok)->setEnabled(false);
        connect(name, &QLineEdit::textChanged, &dialog, [&](const QString& value) {
            buttons->button(QDialogButtonBox::Ok)->setEnabled(!value.trimmed().isEmpty() && schema->currentIndex() >= 0);
        });
        connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
        connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
        if (dialog.exec() != QDialog::Accepted) { return; }
        scene_.edit_draft(tr("添加方案队列"), [&](Solution& draft) -> Result<std::monostate> {
            auto id = IdFactory::generate<QueueId>();
            if (const auto* issue = std::get_if<Diagnostic>(&id)) { return *issue; }
            DataQueueDefinition queue{std::get<QueueId>(id), name->text().trimmed().toStdString(), schemas.at(schema->currentIndex()),
                static_cast<std::size_t>(cap->value()), static_cast<QueueOverflowPolicy>(overflow->currentIndex()),
                {EmptyQueuePolicy::Wait, 1, QueueConsumerPolicy::SingleConsumer, QueueBatchPolicy::UpToLimit}};
            if (auto check = validate_queue_definition(queue); std::holds_alternative<Diagnostic>(check)) { return check; }
            draft.queues.push_back(std::move(queue));
            return std::monostate{};
        });
        rebuild();
    }

    void save_device(std::optional<ResourceDefinition> device)
    {
        if (!device) { return; }
        const auto id = device->id;
        scene_.edit_draft(tr("编辑方案设备"), [&device](Solution& draft) -> Result<std::monostate> {
            auto it = std::ranges::find(draft.resources, device->id, &ResourceDefinition::id);
            if (it == draft.resources.end()) { draft.resources.push_back(*device); }
            else { *it = *device; }
            std::erase(draft.pending_tcp_send_review,device->id);
            return std::monostate{};
        });
        rebuild();
        if (rows_.contains(id)) { tree_->setCurrentItem(rows_.at(id)); }
    }
    ControlGraphModel& model_;
    ControlScene& scene_;
    EditorInspector& inspector_;
    RunController& controller_;
    const ToolRegistry& registry_;
    bool editable_;
    ResourceView view_;
    std::filesystem::path directory_;
    QLabel* session_{};
    QLabel* capability_{};
    QLabel* feedback_{};
    std::map<ResourceId, QString> receipts_;
    QTreeWidget* tree_{};
    QTreeWidget* poll_results_{};
    DeviceViews device_views_;
    std::vector<ResourceDefinition> device_rows_;
    QTextEdit* details_{};
    QComboBox* plc_address_{};
    QPushButton* plc_master_{};
    QTabWidget* detail_tabs_{};
    CameraDebugPanel* camera_debug_{};
    QWidget *camera_split_{}, *camera_controls_{}, *empty_camera_{};
    QPushButton *add_first_camera_{}, *add_camera_{};
    QPushButton* comm_debug_{};
    std::optional<ResourceId> debug_device_;
    bool reading_{};
    QPushButton* edit_{};
    QPushButton* camera_route_{};
    QComboBox* camera_owners_{};
    std::vector<std::pair<WorkflowId,QString>> shown_owners_;
    QPushButton *locate_owner_{},*disarm_owner_{},*camera_properties_{};
    QPushButton* connect_{};
    QPushButton* disconnect_{};
    bool device_busy_{};
    std::size_t refresh_{};
    std::map<ObjectId, ResourceRow*> rows_;
};
} // namespace

void EditorWindow::show_solution_resources(ResourceView view, std::optional<ResourceId> selected)
{
    const auto name = dialog_name(view);
    for (auto* item : findChildren<QDialog*>(name)) {
        if (auto* dialog = dynamic_cast<ResourceDialog*>(item); dialog && dialog->isVisible()) {
            dialog->focus_resource(selected);
            dialog->raise();
            dialog->activateWindow();
            return;
        }
    }
    auto* dialog = new ResourceDialog(this, *model_, *scene_, *inspector_, *run_controller_, registry_, writable(), view, directory_.value_or(std::filesystem::path{}), [this] {
        run_controller_->start_communication_events(draft(), {source_, directory_, roots_, workspace_image_selection_->edit_generation});
    });
    dialog->focus_resource(selected);
    dialog->show();
}

namespace {
ConfigValue variable_initial_value(const DataType& type)
{
    switch (type.kind()) {
    case TypeKind::Bool: return ConfigValue::boolean(false);
    case TypeKind::Int64: return ConfigValue::integer(0);
    case TypeKind::Float64: return std::get<ConfigValue>(ConfigValue::real(0));
    case TypeKind::String: return std::get<ConfigValue>(ConfigValue::string(""));
    case TypeKind::Optional: return ConfigValue::none(*type.element_type());
    default: return ConfigValue::none(type);
    }
}
} // namespace

void EditorWindow::map_source_variable(WorkflowId flow_id, NodeId source_id, OutputId port, QString field_name)
{
    if (!writable() || busy_) { return; }
    const auto* flow = find_workflow(draft(), flow_id);
    const auto* source = flow ? find_node(*flow, source_id) : nullptr;
    if (!source) { show_status(tr("当前草稿中没有对应模块")); return; }
    std::vector<OutputDescriptor> ports;
    if (const auto* group = std::get_if<GroupConfiguration>(&source->configuration)) {
        ports = group->interface.outputs;
    } else {
        const auto* descriptor = registry_.find_descriptor(std::get<ToolConfiguration>(source->configuration).type);
        if (!descriptor) { show_status(tr("工具描述缺失")); return; }
        ports = specialize_tool(*descriptor, *source).outputs;
    }
    const auto field = std::ranges::find(ports, port, &OutputDescriptor::id);
    if (field == ports.end()) { show_status(tr("当前模块未声明此输出")); return; }

    const auto mappings = source->result_variables;
    const auto existing = std::ranges::find(mappings, port, &ResultVariableBinding::output);
    const auto globals = draft().variables;
    const auto locals = local_variable_definitions(*flow, source_id);
    const auto containment = std::ranges::find(flow->containment, source_id, &Containment::child);
    const auto* group = containment == flow->containment.end() ? nullptr : find_node(*flow, containment->parent);
    QDialog dialog(this);
    dialog.setObjectName(QStringLiteral("resultVariableDialog"));
    dialog.setWindowTitle(tr("结果变量映射"));
    auto* form = new QFormLayout(&dialog);
    auto* result_label = new QLabel(tr("%1 · %2").arg(field_name, type_text(field->type)), &dialog);
    result_label->setObjectName(QStringLiteral("resultVariableField"));
    result_label->setTextFormat(Qt::PlainText);
    form->addRow(tr("结果"), result_label);
    auto* scope = new QComboBox(&dialog);
    scope->setObjectName(QStringLiteral("resultVariableScope"));
    scope->addItem(tr("全局变量 · %1").arg(text(draft().name)), static_cast<int>(VariableScope::Global));
    scope->addItem(group ? tr("组局部变量 · %1").arg(text(group->name)) : tr("流程局部变量 · %1").arg(text(flow->name)),
        static_cast<int>(VariableScope::Local));
    if (existing != mappings.end()) { scope->setCurrentIndex(scope->findData(static_cast<int>(existing->scope))); }
    form->addRow(tr("写入范围"), scope);
    auto* target = new QComboBox(&dialog);
    target->setObjectName(QStringLiteral("resultVariableTarget"));
    form->addRow(tr("目标变量"), target);
    auto* name = new QLineEdit(field_name, &dialog);
    name->setObjectName(QStringLiteral("resultVariableName"));
    form->addRow(tr("变量名称"), name);
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
    form->addRow(buttons);
    connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    const auto create = QStringLiteral("new");
    const auto update_name = [&] {
        const bool creating = target->currentData().toString() == create;
        form->setRowVisible(name, creating);
        buttons->button(QDialogButtonBox::Ok)->setEnabled(!creating || !name->text().trimmed().isEmpty());
    };
    const auto selected_scope = [&] { return static_cast<VariableScope>(scope->currentData().toInt()); };
    const auto populate = [&] {
        const QSignalBlocker guard(target);
        target->clear();
        target->addItem(tr("不绑定"), QString{});
        const auto chosen_scope = selected_scope();
        const auto& candidates = chosen_scope == VariableScope::Global ? globals : locals;
        for (const auto& variable : candidates) {
            const bool occupied = std::ranges::any_of(mappings, [&](const auto& binding) {
                return binding.output != port && binding.scope == chosen_scope && binding.variable == variable.id;
            });
            if (!occupied && result_variable_compatible(field->type, variable.type)) {
                const auto id = text(variable.id.to_string());
                target->addItem(tr("%1 · %2").arg(text(variable.name), type_text(variable.type)), id);
                target->setItemData(target->count()-1, id, Qt::ToolTipRole);
            }
        }
        target->addItem(tr("新建变量…"), create);
        if (existing != mappings.end() && existing->scope == chosen_scope) {
            target->setCurrentIndex(std::max(0, target->findData(text(existing->variable.to_string()))));
        }
        update_name();
    };
    connect(scope, &QComboBox::currentIndexChanged, &dialog, populate);
    connect(target, &QComboBox::currentIndexChanged, &dialog, update_name);
    connect(name, &QLineEdit::textChanged, &dialog, update_name);
    populate();
    if (dialog.exec() != QDialog::Accepted) { return; }
    const auto choice = target->currentData().toString();
    const auto variable_scope = selected_scope();
    if ((choice.isEmpty() && existing == mappings.end()) || (existing != mappings.end()
        && variable_scope == existing->scope && choice == text(existing->variable.to_string()))) { return; }

    scene_->edit_draft(tr("配置模块结果变量映射"), [&](Solution& candidate) -> Result<std::monostate> {
        auto current_flow = std::ranges::find(candidate.workflows, flow_id, &Workflow::id);
        if (current_flow == candidate.workflows.end()) { return Diagnostic{ErrorCode::UnknownTarget, Severity::Error, {}, "流程不存在。"}; }
        auto current = std::ranges::find(current_flow->nodes, source_id, &Node::id);
        if (current == current_flow->nodes.end()) { return Diagnostic{ErrorCode::UnknownTarget, Severity::Error, {}, "模块不存在。"}; }
        std::erase_if(current->result_variables, [&](const auto& binding) { return binding.output == port; });
        if (choice.isEmpty()) { return std::monostate{}; }
        auto* definitions = &candidate.variables;
        if (variable_scope == VariableScope::Local) {
            definitions = &current_flow->local_variables;
            const auto parent = std::ranges::find(current_flow->containment, source_id, &Containment::child);
            if (parent != current_flow->containment.end()) {
                const auto owner = std::ranges::find(current_flow->nodes, parent->parent, &Node::id);
                auto* container = owner == current_flow->nodes.end() ? nullptr : std::get_if<GroupConfiguration>(&owner->configuration);
                if (!container) { return Diagnostic{ErrorCode::UnknownTarget, Severity::Error, {}, "所属组不存在。"}; }
                definitions = &container->local_variables;
            }
        }
        auto id = choice == create ? IdFactory::generate<VariableId>() : IdFactory::parse<VariableId>(choice.toStdString());
        if (const auto* issue = std::get_if<Diagnostic>(&id)) { return *issue; }
        const auto variable = std::get<VariableId>(id);
        if (choice == create) {
            const auto initial = variable_initial_value(field->type);
            definitions->push_back({variable, name->text().trimmed().toStdString(), initial.type(), initial});
        } else {
            const auto definition = std::ranges::find(*definitions, variable, &GlobalVariableDefinition::id);
            if (definition == definitions->end() || !result_variable_compatible(field->type, definition->type)) {
                return Diagnostic{ErrorCode::UnknownTarget, Severity::Error, {}, "目标变量已更改，请重新选择。"};
            }
        }
        current->result_variables.push_back({port, variable_scope, variable});
        return std::monostate{};
    });
}
} // namespace visionpro::ui
