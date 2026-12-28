#include "communication_package_dialog.hpp"
#include "communication_workspace.hpp"
#include "background_result.hpp"
#include "control_scene.hpp"
#include <visionpro/workflow/model.hpp>
#include "endpoint_editor.hpp"
#include <visionpro/infrastructure/communication_package.hpp>
#include <visionpro/infrastructure/communication.hpp>
#include <visionpro/core/id_factory.hpp>
#include <visionpro/core/schema_id_factory.hpp>

#include <QComboBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFileDialog>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QAction>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QSaveFile>
#include <QTreeWidget>
#include <QVBoxLayout>
#include <algorithm>

namespace visionpro::ui {
namespace {
using namespace core;
using namespace workflow;
using namespace infrastructure;
QString q(const std::string& s) { return QString::fromStdString(s); }
const char* filter="VisionPro 通信配置 (*.vpcomm)";
Diagnostic file_error(const QFileDevice& file)
{
    return {ErrorCode::SolutionIoFailure,Severity::Error,{},file.errorString().toStdString()};
}
QString state_name(CommunicationImportState s)
{
    using S=CommunicationImportState;
    switch(s) {
    case S::Add:return QObject::tr("新增");
    case S::Reuse:return QObject::tr("可复用");
    case S::Conflict:return QObject::tr("冲突");
    case S::Unbound:return QObject::tr("待关联");
    case S::Skip:return QObject::tr("跳过");
    }
    return {};
}
class PackageReview final:public QDialog {
public:
    PackageReview(QWidget* parent,const Solution& host,const CommunicationPackage& package)
        :QDialog(parent),host_(host),package_(package)
    {
        setObjectName("communicationPackageReview");
        auto* frame = new QVBoxLayout(this);
        frame->setContentsMargins(0, 0, 0, 0);
        frame->setSpacing(0);
        add_communication_title(*this, *frame, tr("导入通信配置"));
        auto* layout = new QVBoxLayout;
        layout->setContentsMargins(21, 17, 21, 17);
        layout->setSpacing(9);
        frame->addLayout(layout, 1);
        auto* note = new QLabel(tr("核对设备、流程和公开输入。选中一行查看差异，确认后写入当前方案草稿。"),this);
        note->setWordWrap(true);
        layout->addWidget(note);
        tree_=new QTreeWidget(this);
        tree_->setObjectName("communicationImportItems");
        tree_->setHeaderLabels({tr("配置项"),tr("状态"),tr("导入方式")});
        tree_->setRootIsDecorated(false);
        tree_->setColumnWidth(0,260); tree_->setColumnWidth(1,85);
        layout->addWidget(tree_,2);
        details_=new QPlainTextEdit(this);
        details_->setObjectName("communicationImportDetail");
        details_->setReadOnly(true);
        layout->addWidget(details_,1);
        auto* buttons=new QDialogButtonBox(QDialogButtonBox::Cancel,this);
        buttons->button(QDialogButtonBox::Cancel)->setText(tr("取消"));
        apply_=buttons->addButton(tr("应用到草稿"),QDialogButtonBox::AcceptRole);
        connect(buttons,&QDialogButtonBox::accepted,this,&QDialog::accept);
        connect(buttons,&QDialogButtonBox::rejected,this,&QDialog::reject);
        connect(tree_,&QTreeWidget::currentItemChanged,this,[this](QTreeWidgetItem* item){
            details_->setPlainText(item?item->data(0,Qt::UserRole+1).toString():QString{});
        });
        add_communication_footer(*frame, buttons);
        resize(840,550);
        refresh();
    }
    CommunicationImportPreview preview(const Solution& current) const {return preview_communication_import(current,package_,choices); }
    CommunicationImportChoices choices;
private:
    template<class Id>
    static void add_target(QComboBox& combo,const auto& map,const Id& source,const Id& target,const std::string& name)
    {
        QString id;
        if constexpr(UuidIdentity<Id>) id=q(target.to_string());
        else id=QString::fromUtf8(target.text());
        combo.addItem(q(name)+"  ["+id+"]",id);
        auto found=map.find(source);
        if(found!=map.end() && found->second==target) combo.setCurrentIndex(combo.count()-1);
    }
    void refresh()
    {
        const auto report=preview_communication_import(host_,package_,choices);
        QString selected;
        if(auto* row=tree_->currentItem()) selected=row->data(0,Qt::UserRole).toString();
        tree_->clear();
        for(const auto& row:report.rows) {
            const auto key=row.key;
            auto* item=new QTreeWidgetItem(tree_,{q(row.name),state_name(row.state)});
            item->setData(0,Qt::UserRole,q(key));
            item->setData(0,Qt::UserRole+1,q(key+"\n"+row.detail));
            item->setToolTip(1,q(row.detail));
            if(key.starts_with("note/")) continue;
            if (key.starts_with("path/") || key.starts_with("serial/")) {
                auto* field = new QLineEdit(q(row.detail),tree_);
                tree_->setItemWidget(item,2,field);
                connect(field,&QLineEdit::editingFinished,this,[this,field,key,old=row.detail]{
                    const auto text=field->text().trimmed().toStdString();
                    if (text.empty()) { field->setText(q(old));return; }
                    if(text==old)return;
                    if(key.starts_with("path/")) {
                        choices.solution_paths.insert_or_assign(std::get<CommunicationEventId>(IdFactory::parse<CommunicationEventId>(key.substr(5))),text);
                    } else {
                        choices.serial_ports.insert_or_assign(std::get<ResourceId>(IdFactory::parse<ResourceId>(key.substr(7))),text);
                    }
                    apply_->setEnabled(false);
                    QMetaObject::invokeMethod(this,[this]{refresh();},Qt::QueuedConnection);
                });
                continue;
            }
            auto* combo=new QComboBox(tree_);
            combo->addItem(tr("按标识匹配"));
            combo->addItem(tr("跳过此项及依赖"));
            std::function<void(const QString&)> set_target;
            if(key.starts_with("device/")) {
                const auto src=std::ranges::find_if(package_.devices,[&](const auto& d){return key=="device/"+d.id.to_string();});
                for(const auto& d:host_.resources) {
                    if(compatible_import_device(*src,d))
                        add_target(*combo,choices.devices,src->id,d.id,d.name+" "+communication_import_target(d));
                }
                combo->addItem(tr("编辑包内设备设置…"),QStringLiteral("edit"));
                const auto prior=choices.new_devices.find(src->id);
                combo->addItem(prior==choices.new_devices.end()?tr("另建设备并命名…"):tr("另建 %1").arg(q(prior->second.second)),QStringLiteral("create"));
                if(prior!=choices.new_devices.end()) combo->setCurrentIndex(combo->count()-1);
                set_target=[this,id=src->id,name=src->name](const QString& value){
                    if(value==QStringLiteral("edit")) {
                        auto from=std::ranges::find(package_.devices,id,&ResourceDefinition::id);
                        const auto adapter=std::get<DeviceResource>(from->location).adapter;
                        if(auto updated=edit_endpoint(this,adapter.text(),&*from,&host_)) *from=std::move(*updated);
                        return;
                    }
                    if(value==QStringLiteral("create")) {
                        const auto title = communication_name_dialog(this, tr("另建设备"), q(name));
                        if (!title) return;
                        const auto busy=std::ranges::find(host_.resources,id,&ResourceDefinition::id)!=host_.resources.end();
                        const auto generated=busy?IdFactory::generate<ResourceId>():Result<ResourceId>{id};
                        if(const auto* error=std::get_if<Diagnostic>(&generated)) { communication_notice(this,tr("另建失败"),q(error->message));return; }
                        choices.devices.erase(id);
                        choices.new_devices.insert_or_assign(id,std::pair{std::get<ResourceId>(generated),title->toStdString()});
                    } else {
                        choices.new_devices.erase(id);
                        set_uuid(choices.devices,id,value);
                    }
                    std::erase_if(choices.addresses,[&](const auto& entry){return entry.first.first==id;});
                };
            } else if(key.starts_with("address/")) {
                const auto src=std::ranges::find_if(package_.devices,[&](const auto& d){return key.starts_with("address/"+d.id.to_string()+"/");});
                const auto ep=std::get<CommunicationEndpoint>(communication_endpoint(*src));
                const auto row_id=std::ranges::find_if(*ep.addresses,[&](const auto& a){return key.ends_with("/"+a.id.to_string());});
                const CommunicationAddressKey source{src->id,row_id->id};
                const auto mapping=choices.devices.find(src->id);
                const auto added=choices.new_devices.find(src->id);
                const auto device_id=added!=choices.new_devices.end()?added->second.first:mapping==choices.devices.end()?src->id:mapping->second;
                const auto target=std::ranges::find(report.draft.resources,device_id,&ResourceDefinition::id);
                if(target!=report.draft.resources.end()) {
                    const auto parsed=communication_endpoint(*target);
                    const auto* dest=std::get_if<CommunicationEndpoint>(&parsed);
                    if(dest && dest->addresses) for(const auto& a:*dest->addresses) {
                        if(a.function!=row_id->function || a.quantity!=row_id->quantity || a.value_type!=row_id->value_type) continue;
                        combo->addItem(q(a.name)+" @"+QString::number(a.address)+"  ["+q(a.id.to_string())+"]",q(a.id.to_string()));
                        const auto choice=choices.addresses.find(source);
                        if(choice!=choices.addresses.end() && choice->second==a.id) combo->setCurrentIndex(combo->count()-1);
                    }
                }
                set_target=[this,source](const QString& value) {
                    choices.addresses.erase(source);
                    if(!value.isEmpty()) choices.addresses.emplace(source,std::get<PlcAddressId>(IdFactory::parse<PlcAddressId>(value.toStdString())));
                };
            } else if(key.starts_with("node/")) {
                const auto flow=std::ranges::find_if(package_.flows,[&](const auto& f){return key.starts_with("node/"+f.id.to_string()+"/");});
                const auto node=std::ranges::find_if(flow->nodes,[&](const auto& n){return key.ends_with("/"+n.id.to_string());});
                const auto source=std::pair{flow->id,node->id};
                const auto mapped=choices.flows.find(flow->id);
                if(const auto* target=find_workflow(host_,mapped==choices.flows.end()?flow->id:mapped->second)) {
                    for(const auto& n:target->nodes) if(communication_node_contract(n)==node->contract) {
                        combo->addItem(q(n.name)+"  ["+q(n.id.to_string())+"]",q(n.id.to_string()));
                        const auto choice=choices.nodes.find(source);
                        if(choice!=choices.nodes.end() && choice->second==n.id)combo->setCurrentIndex(combo->count()-1);
                    }
                }
                set_target=[this,source](const QString& value){
                    choices.nodes.erase(source);
                    if(!value.isEmpty())choices.nodes.emplace(source,std::get<NodeId>(IdFactory::parse<NodeId>(value.toStdString())));
                };
            } else if(key.starts_with("camera/")) {
                const auto src=std::ranges::find_if(package_.cameras,[&](const auto& d){return key=="camera/"+d.id.to_string();});
                for(const auto& d:host_.resources) if(is_camera_resource(d)) add_target(*combo,choices.cameras,src->id,d.id,camera_display_name(host_,d));
                set_target=[this,id=src->id](const QString& value){set_uuid(choices.cameras,id,value);};
            } else if(key.starts_with("flow/")) {
                const auto src=std::ranges::find_if(package_.flows,[&](const auto& f){return key.starts_with("flow/"+f.id.to_string());});
                const auto prefix="flow/"+src->id.to_string();
                if(key==prefix) {
                    for(const auto& f:host_.workflows) add_target(*combo,choices.flows,src->id,f.id,f.name);
                    set_target=[this,id=src->id](const QString& v){
                        set_uuid(choices.flows,id,v); std::erase_if(choices.inputs,[&](const auto& entry){return entry.first.first==id;});
                        std::erase_if(choices.nodes,[&](const auto& entry){return entry.first.first==id;});
                    };
                } else {
                    const auto input=std::ranges::find_if(src->inputs,[&](const auto& i){return key==prefix+"/"+std::string(i.id.text());});
                    const auto choice=choices.flows.find(src->id);
                    const auto f=std::ranges::find(host_.workflows,choice==choices.flows.end()?src->id:choice->second,&Workflow::id);
                    const CommunicationInputKey source{src->id,input->id};
                    if(f!=host_.workflows.end()) for(const auto& i:f->interface.inputs) if(i.type==input->type) {
                        combo->addItem(q(i.display_name)+"  ["+QString::fromUtf8(i.id.text())+"]",QString::fromUtf8(i.id.text()));
                        const auto found=choices.inputs.find(source);
                        if(found!=choices.inputs.end() && found->second==i.id) combo->setCurrentIndex(combo->count()-1);
                    }
                    set_target=[this,source](const QString& v){
                        choices.inputs.erase(source);
                        if(!v.isEmpty()) choices.inputs.emplace(source,std::get<InputId>(SchemaIdFactory::parse<InputId>(v.toStdString())));
                    };
                }
            }
            if(choices.skipped.contains(key)) combo->setCurrentIndex(1);
            tree_->setItemWidget(item,2,combo);
            connect(combo,&QComboBox::currentIndexChanged,this,[this,combo,key,set_target](int index){
                if(index==1) choices.skipped.insert(key); else choices.skipped.erase(key);
                if(set_target) set_target(combo->currentData().toString());
                // Rebuild after the active combo has finished dispatching its selection.
                apply_->setEnabled(false);
                QMetaObject::invokeMethod(this,[this]{refresh();},Qt::QueuedConnection);
            });
            if(selected==q(key)) tree_->setCurrentItem(item);
        }
        if(!tree_->currentItem() && tree_->topLevelItemCount()) tree_->setCurrentItem(tree_->topLevelItem(0));
        apply_->setEnabled(report.ready() && report.changed());
    }
    template<class Id> static void set_uuid(std::map<Id,Id>& map,Id id,const QString& target)
    {
        map.erase(id);
        if(!target.isEmpty()) map.emplace(id,std::get<Id>(IdFactory::parse<Id>(target.toStdString())));
    }
    const Solution& host_;
    CommunicationPackage package_;
    QTreeWidget* tree_;
    QPlainTextEdit* details_;
    QPushButton* apply_;
};
}

CommunicationPackageActions communication_package_actions(QWidget* parent,ControlGraphModel& model,ControlScene& scene,bool editable,
    std::function<bool(bool importing)> prepare)
{
    auto* save = new QAction(QObject::tr("导出通信配置…"),parent);
    QObject::connect(save,&QAction::triggered,parent,[parent,&model,prepare]{
        const auto filename=QFileDialog::getSaveFileName(parent,QObject::tr("导出通信配置"),"communication.vpcomm",QString::fromUtf8(filter));
        if(filename.isEmpty() || !prepare(false)) return;
        on_worker(parent,[draft=model.draft(),filename]()->Result<std::monostate>{
            auto data=export_communication_package(draft);
            if(auto* error=std::get_if<Diagnostic>(&data)) return *error;
            const auto& bytes=std::get<std::string>(data);
            QSaveFile file(filename);
            if(!file.open(QIODevice::WriteOnly) || file.write(bytes.data(),bytes.size())!=static_cast<qint64>(bytes.size()) || !file.commit())
                return file_error(file);
            return std::monostate{};
        },[parent](Result<std::monostate> result){
            if(auto* d=std::get_if<Diagnostic>(&result)) communication_notice(parent,QObject::tr("导出失败"),q(d->message));
        });
    });
    auto* load = new QAction(QObject::tr("导入通信配置…"),parent);
    QObject::connect(load,&QAction::triggered,parent,[parent,&model,&scene,prepare]{
        const auto filename=QFileDialog::getOpenFileName(parent,QObject::tr("导入通信配置"),{},QString::fromUtf8(filter));
        if(filename.isEmpty()) return;
        on_worker(parent,[filename]()->Result<CommunicationPackage>{
            QFile file(filename);
            if(!file.open(QIODevice::ReadOnly)) return file_error(file);
            const auto bytes=file.readAll();
            if(file.error()!=QFileDevice::NoError) return file_error(file);
            return read_communication_package({bytes.constData(),static_cast<std::size_t>(bytes.size())});
        },[parent,&model,&scene,prepare](Result<CommunicationPackage> loaded){
            if(auto* d=std::get_if<Diagnostic>(&loaded)) {
                communication_notice(parent,QObject::tr("导入失败"),q(d->message)); return;
            }
            if (!prepare(true)) return;
            const auto& p=std::get<CommunicationPackage>(loaded);
            const auto host=model.draft();
            PackageReview review(parent,host,p);
            if(review.exec()!=QDialog::Accepted) return;
            scene.edit_draft(QObject::tr("导入通信配置"),[&](Solution& draft)->Result<std::monostate>{
                auto report=review.preview(draft);
                if(!report.ready()) return Diagnostic{ErrorCode::InvalidResource,Severity::Error,{},"当前草稿仍有未解决的通信配置冲突。"};
                draft=std::move(report.draft); return std::monostate{};
            });
        });
    });
    load->setEnabled(editable);
    return {load, save};
}
}
