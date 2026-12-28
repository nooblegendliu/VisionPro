#include "device_reference_editor.hpp"
#include "communication_workspace.hpp"
#include "control_scene.hpp"
#include <visionpro/infrastructure/camera.hpp>
#include <visionpro/infrastructure/plc_address.hpp>
#include <visionpro/infrastructure/communication_event_validation.hpp>
#include <visionpro/infrastructure/communication_signal_validation.hpp>
#include <QComboBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QLabel>
#include <QListWidget>
#include <QPushButton>
#include <QScrollArea>
#include <QVBoxLayout>
#include <algorithm>
#include <map>
#include <set>

namespace visionpro::ui {
namespace {
using namespace core;
using namespace workflow;
using namespace infrastructure;
using Mapping=std::map<PlcAddressId,PlcAddressId>;
QStringList rewrite(Solution& draft,ResourceId from,ResourceId to,const Mapping& addresses,std::set<PlcAddressId>* used=nullptr)
{
    QStringList uses;
    const auto replace=[&](ResourceId& id,QString name){
        if(id!=from) return false;
        uses.push_back(std::move(name));id=to;return true;
    };
    const auto address=[&](PlcAddressId& id){if(used)used->insert(id);if(auto it=addresses.find(id);it!=addresses.end()) id=it->second;};
    for(auto& flow:draft.workflows){
        const auto name=QString::fromStdString(flow.name);
        if(flow.trigger && flow.trigger->camera) replace(flow.trigger->camera->device,name+QObject::tr(" / 硬触发"));
        for(auto& node:flow.nodes){
            const auto where=name+" / "+QString::fromStdString(node.name);
            if(const auto* tool=std::get_if<ToolConfiguration>(&node.configuration);tool && tool->send_definition){
                auto def=std::ranges::find(draft.send_definitions,*tool->send_definition,&SendDefinition::id);
                if(def!=draft.send_definitions.end() && def->device==from)
                    uses.push_back(where+QObject::tr(" / 发送定义 ")+QString::fromStdString(def->name));
            }
            bool bound=false;
            for(auto& slot:node.resources) if(replace(slot.resource.id,where)) bound=true;
            for(auto& binding:node.bindings)for(auto& source:binding.sources)
                if(auto* ref=std::get_if<ResourceReference>(&source))replace(ref->id,where);
            if(bound){
                auto a=plc_node_address(node);
                if(auto id=std::get_if<std::optional<PlcAddressId>>(&a);id && *id){
                    auto mapped=**id;address(mapped);set_plc_node_address(node,mapped);
                }
            }
        }
    }
    for(auto& route:draft.camera_trigger_routes) replace(route.camera,QObject::tr("旧方案相机触发引用"));
    for(auto& d:draft.send_definitions) if(replace(d.device,QObject::tr("发送定义 / ")+QString::fromStdString(d.name)) && d.address)address(*d.address);
    for(auto& r:draft.communication_events) if(replace(r.device,QObject::tr("接收事件和触发 / ")+QString::fromStdString(r.name))){
        if(auto* plc=std::get_if<PlcPollEvent>(&r.source))address(plc->address);
        if(r.reply) if(auto* plc=std::get_if<PlcEventReply>(&*r.reply))address(plc->address);
    }
    for(auto& s:draft.communication_signals){
        const auto where=QObject::tr("状态通知／心跳 / ")+QString::fromStdString(s.name);
        if(auto* cam=std::get_if<CameraStateSignal>(&s.source))replace(cam->camera,where);
        if(replace(s.device,where))if(auto* plc=std::get_if<PlcSignalPayload>(&s.output))address(plc->address);
    }
    uses.removeDuplicates();return uses;
}
PlcAddressTable table(const ResourceDefinition& r){
    const auto* d=std::get_if<DeviceResource>(&r.location);if(!d || !is_communication_adapter(d->adapter)) return {};
    auto parsed=communication_endpoint(r);const auto* cfg=std::get_if<CommunicationEndpoint>(&parsed);return cfg?cfg->addresses:PlcAddressTable{};
}
}
QStringList device_reference_names(const Solution& solution,ResourceId id)
{
    auto draft=solution;
    return rewrite(draft,id,id,{});
}

void edit_device_removal(QWidget* parent,ControlGraphModel& model,ControlScene& scene,ResourceId id)
{
    edit_device_removal(parent, model.draft(), id, [&](const DeviceRemovalEdit& edit) {
        return scene.edit_draft(QObject::tr("改绑并删除设备"), [&](Solution& draft) -> Result<std::monostate> {
            // Removing a global camera here also closes its gap in the mixed list.
            const auto target = std::ranges::find(draft.resources, id, &ResourceDefinition::id);
            if (!draft.frame_grabber_cameras.empty() && target != draft.resources.end() && is_camera_resource(*target)) {
                auto row = std::size_t(std::count_if(draft.resources.begin(), target, is_camera_resource));
                for (auto& card : draft.frame_grabber_cameras) {
                    if (card.order <= row) ++row;
                    else --card.order;
                }
            }
            return edit(draft);
        });
    });
}

bool edit_device_removal(QWidget* parent, const Solution& solution, ResourceId id,
    const std::function<bool(const DeviceRemovalEdit&)>& apply)
{
    auto scratch=solution;const auto original=std::ranges::find(scratch.resources,id,&ResourceDefinition::id);
    if(original==scratch.resources.end())return false;
    std::set<PlcAddressId> required;
    const auto uses=rewrite(scratch,id,id,{},&required);
    const auto old_addresses=table(*original);
    const auto adapter=std::get<DeviceResource>(original->location).adapter;
    QDialog dialog(parent);
    const bool communication = parent ? parent->window()->property("commWindow").toBool() : is_communication_adapter(adapter);
    const auto title = QObject::tr("删除设备 · %1").arg(QString::fromStdString(original->name));
    auto* frame = new QVBoxLayout(&dialog);
    auto* layout = frame;
    if (communication) {
        frame->setContentsMargins(0, 0, 0, 0);
        frame->setSpacing(0);
        add_communication_title(dialog, *frame, dialog.fontMetrics().elidedText(title, Qt::ElideRight, 440));
        layout = new QVBoxLayout;
        layout->setContentsMargins(21, 17, 21, 17);
        layout->setSpacing(10);
        frame->addLayout(layout, 1);
        dialog.resize(540, 390);
    }
    dialog.setWindowTitle(title);
    auto* list = new QListWidget;
    list->setObjectName("deviceReferences");
    layout->addWidget(list, 1);
    list->addItems(uses);
    if(uses.empty())list->addItem(QObject::tr("没有外部引用"));
    if(old_addresses)for(const auto& a:*old_addresses)list->addItem(QObject::tr("设备内地址 / ")+QString::fromStdString(a.name));
    auto* targets=new QComboBox;targets->setObjectName("remapDevice");
    auto* form = new QFormLayout;
    if (communication && !uses.empty() && old_addresses && old_addresses->size() > 3) {
        auto* scroll = new QScrollArea;
        scroll->setWidgetResizable(true);
        scroll->setFrameShape(QFrame::NoFrame);
        auto* addressPanel = new QWidget;
        addressPanel->setLayout(form);
        form->setContentsMargins(0, 0, 4, 0);
        form->setSizeConstraint(QLayout::SetMinimumSize);
        scroll->setWidget(addressPanel);
        layout->addWidget(scroll, 1);
        dialog.resize(540, 490);
    } else {
        layout->addLayout(form);
    }
    form->addRow(QObject::tr("现有引用改绑到"),targets);form->setRowVisible(targets,!uses.empty());
    std::vector<const ResourceDefinition*> candidates;
    for(const auto& r:scratch.resources){
        const auto* d=std::get_if<DeviceResource>(&r.location);
        if(d && r.id!=id && d->adapter==adapter){
            targets->addItem(QString::fromStdString(is_camera_resource(r) ? camera_display_name(scratch, r) : r.name+" · "+r.id.to_string()));
            candidates.push_back(&r);
        }
    }
    targets->setCurrentIndex(-1);
    std::map<PlcAddressId,QComboBox*> rows;
    if(!uses.empty() && old_addresses)for(const auto& a:*old_addresses){
        auto* box=new QComboBox;box->setObjectName(QString::fromStdString(a.id.to_string()));form->addRow(QString::fromStdString(a.name),box);rows.emplace(a.id,box);
    }
    const auto load=[&](int i){if(i<0 || !old_addresses)return;
        const auto next=table(*candidates[i]);
        for(const auto& a:*old_addresses){auto* box=rows.at(a.id);box->clear();box->addItem(QObject::tr("不转移此地址"));
            if(next)for(const auto& b:*next)if(a.function==b.function && a.quantity==b.quantity && a.value_type==b.value_type) {
                box->addItem(QString::fromStdString(b.name)+QString(" @%1").arg(b.address),QString::fromStdString(b.id.to_string()));
                if(a==b)box->setCurrentIndex(box->count()-1);
            }
        }
    };
    QObject::connect(targets,&QComboBox::currentIndexChanged,&dialog,load);
    auto* error=new QLabel;error->setWordWrap(true);layout->addWidget(error);
    error->setTextFormat(Qt::PlainText);
    error->setProperty("commError", communication);
    auto* buttons=new QDialogButtonBox(QDialogButtonBox::Ok|QDialogButtonBox::Cancel);
    buttons->button(QDialogButtonBox::Ok)->setText(QObject::tr("应用到草稿"));
    if (communication) {
        if (!uses.empty() && candidates.empty()) {
            error->setText(QObject::tr("没有可改绑的同协议设备，请先解除上述引用或添加兼容设备。"));
            targets->setEnabled(false);
            buttons->button(QDialogButtonBox::Ok)->setEnabled(false);
        }
        auto* cancel = buttons->button(QDialogButtonBox::Cancel);
        cancel->setText(QObject::tr("取消"));
        add_communication_footer(*frame, buttons);
        cancel->setDefault(true);
        cancel->setFocus();
    } else {
        layout->addWidget(buttons);
    }
    QObject::connect(buttons,&QDialogButtonBox::accepted,&dialog,[&]{
        if(!uses.empty() && targets->currentIndex()<0){error->setText(QObject::tr("请选择兼容设备，或取消并分别解除引用。"));return;}
        Mapping ids;
        if(!uses.empty() && old_addresses){
            auto selected=table(*candidates[targets->currentIndex()]);
            for(const auto& a:*old_addresses){
                const auto key=rows.at(a.id)->currentData().toString().toStdString();
                if(selected)for(const auto& b:*selected)if(b.id.to_string()==key)ids.emplace(a.id,b.id);
            }
        }
        for(const auto& a:required) if(!ids.contains(a)) {
            error->setText(QObject::tr("仍有引用使用地址 %1，请为它选择目标地址。").arg(QString::fromStdString(a.to_string())));return;
        }
        const auto replacement = uses.empty() ? id : candidates[targets->currentIndex()]->id;
        if(apply([id, replacement, ids, uses](Solution& draft)->Result<std::monostate>{
            if (device_reference_names(draft, id) != uses)
                return Diagnostic{ErrorCode::ResourceVersionMismatch, Severity::Error, {}, "设备引用已变化，请重新检查。"};
            if(!uses.empty())rewrite(draft,id,replacement,ids);
            std::erase_if(draft.resources,[&](const auto& r){return id==r.id;});
            auto check=validate_solution_graph(draft);if(std::holds_alternative<Diagnostic>(check))return check;
            for(auto& r:draft.communication_events){check=validate_communication_event(draft,r);if(std::holds_alternative<Diagnostic>(check))return check;}
            for(auto& s:draft.communication_signals){check=validate_communication_signal(draft,s);if(std::holds_alternative<Diagnostic>(check))return check;}
            return validate_send_addresses(draft);
        }))dialog.accept();else error->setText(QObject::tr("改绑未完成，请检查设备、地址和受影响的引用。"));
    });
    QObject::connect(buttons,&QDialogButtonBox::rejected,&dialog,&QDialog::reject);
    return dialog.exec() == QDialog::Accepted;
}
}
