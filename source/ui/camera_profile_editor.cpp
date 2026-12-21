#include "camera_profile_editor.hpp"
#include "workspace_appearance.hpp"
#include <QCheckBox>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QDialog>
#include <QCloseEvent>
#include <QTimer>
#include <QDoubleSpinBox>
#include <QHeaderView>
#include <QInputDialog>
#include <QPushButton>
#include <QHBoxLayout>
#include <QVBoxLayout>
#include <QTreeWidget>
#include <QLabel>
#include <QMessageBox>
#include <algorithm>
#include <cmath>
#include <set>
namespace visionpro::ui {
using namespace infrastructure;
namespace {
class PropertyDialog final : public QDialog {
public:
    using QDialog::QDialog;
    bool closed_by_title{};
    void closeEvent(QCloseEvent* event) override {
        closed_by_title=true;
        QDialog::closeEvent(event);
    }
};
QString q(const std::string& s){return QString::fromStdString(s);}
QString display(const CameraFeatureValue& value){
    if(auto flag=std::get_if<bool>(&value))return *flag ? QObject::tr("开") : QObject::tr("关");
    if(auto n=std::get_if<double>(&value))return QString::number(*n,'g',12);
    return q(std::get<std::string>(value));
}
std::optional<bool> base_writable(const CameraCapabilities& caps,const std::string& key){
    if(key=="ExposureTime")return caps.exposure.minimum.has_value();
    if(key=="Gain")return caps.gain.minimum.has_value();
    if(key=="Width")return caps.width.has_value();
    if(key=="Height")return caps.height.has_value();
    if(key=="PixelFormat")return !caps.pixel_formats.empty();
    if(key=="TriggerSource")return !caps.trigger_lines.empty();
    if(key=="TriggerDelay")return caps.trigger_delay.minimum.has_value();
    if(key=="AcquisitionFrameRate")return caps.frame_rate.minimum.has_value();
    return {};
}
}
QStringList camera_favorite_details(const CameraProfile& profile,const std::optional<CameraCapabilities>& caps){
    if(profile.favorites.empty())return {QObject::tr("自定义参数  尚未收藏")};
    QStringList lines;
    for(const auto& group:profile.favorites){
        lines<<QObject::tr("自定义参数 · %1").arg(q(group.name));
        for(const auto& key:group.features){
            QString label=q(key),current=QObject::tr("待连接");
            if(caps){
                const auto feature=std::ranges::find(caps->features,key,&CameraFeature::key);
                if(feature==caps->features.end())current=QObject::tr("不可用");
                else {label=q(feature->label);current=display(feature->current)+" "+q(feature->unit);}
            }
            auto setting=std::ranges::find(profile.settings,key,&CameraFeatureSetting::key);
            auto entry=QStringLiteral("    %1  %2").arg(label,current.trimmed());
            if(setting!=profile.settings.end())entry+=QObject::tr(" · 方案设置 %1").arg(display(setting->value));
            lines<<entry;
        }
    }
    return lines;
}
bool edit_camera_properties(QWidget* parent,const CameraCapabilitiesReader& read_caps,CameraControlMode gain,CameraProfile& profile,bool editable_draft){
    PropertyDialog dialog(parent);dialog.setWindowTitle(QObject::tr("相机属性与收藏"));dialog.resize(760,500);
    dialog.setPalette(configuration_palette());
    auto caps=read_caps().value_or(CameraCapabilities{});
    auto draft=profile;
    auto* layout=new QVBoxLayout(&dialog);
    auto* tree=new QTreeWidget(&dialog);
    tree->setObjectName("cameraPropertyTree");
    tree->setAlternatingRowColors(true);
    tree->setHeaderLabels({QObject::tr("属性 / 收藏组"),QObject::tr("生效值"),QObject::tr("方案设置"),QObject::tr("可写范围")});
    tree->setSelectionMode(QAbstractItemView::ExtendedSelection);
    tree->header()->setSectionResizeMode(0,QHeaderView::Stretch);layout->addWidget(tree);
    auto* controls=new QHBoxLayout;layout->addLayout(controls);
    auto button=[&](const QString& label){auto* b=new QPushButton(label,&dialog);controls->addWidget(b);return b;};
    auto* edit=button(QObject::tr("设置值"));auto* restore=button(QObject::tr("沿用设备值"));
    auto* favorite=button(QObject::tr("收藏到默认组"));auto* move=button(QObject::tr("移至组…"));
    auto* groups=button(QObject::tr("新建组"));auto* remove=button(QObject::tr("移除收藏或组"));
    for (auto* b:{edit,restore,favorite,move,groups,remove}) b->setVisible(editable_draft);
    auto buttons=new QDialogButtonBox(QDialogButtonBox::Ok|QDialogButtonBox::Cancel,&dialog);
    layout->addWidget(buttons);
    QObject::connect(buttons,&QDialogButtonBox::accepted,&dialog,&QDialog::accept);
    QObject::connect(buttons,&QDialogButtonBox::rejected,&dialog,&QDialog::reject);
    const auto setting=[&](const std::string& k){return std::ranges::find(draft.settings,k,&CameraFeatureSetting::key);};
    const auto value=[&](const std::string& k)->CameraFeatureValue{
        auto s=setting(k);if(s!=draft.settings.end())return s->value;
        auto f=std::ranges::find(caps.features,k,&CameraFeature::key);return f==caps.features.end()?CameraFeatureValue{false}:f->current;
    };
    const auto editable=[&](const CameraFeature& f){
        if(!editable_draft || !f.writable || draft.locator.role==CameraAccessRole::MulticastMonitor ||
            caps.stream_use!=CameraStreamUse::Idle)return false;
        if(f.key=="AutoGainLowerLimit" || f.key=="AutoGainUpperLimit")return gain==CameraControlMode::Continuous;
        if(f.key=="Gamma" || f.key=="GammaSelector"){
            if(std::ranges::find(caps.features,"GammaEnable",&CameraFeature::key)!=caps.features.end() && value("GammaEnable")!=CameraFeatureValue{true})return false;
            if(f.key=="Gamma" && value("GammaSelector")==CameraFeatureValue{std::string("sRGB")})return false;
        }
        return true;
    };
    const auto fill=[&]{
        tree->clear();
        auto* all=new QTreeWidgetItem(tree,{QObject::tr("设备属性")});
        auto row=[&](QTreeWidgetItem* parent,const std::string& name){
            auto f=std::ranges::find(caps.features,name,&CameraFeature::key);
            auto s=setting(name);
            auto* item=new QTreeWidgetItem(parent);
            item->setText(0,f==caps.features.end()?q(name):q(f->label));item->setToolTip(0,q(name));item->setData(0,Qt::UserRole,q(name));
            item->setText(1,f==caps.features.end()?QObject::tr("设备未提供"):display(f->current)+(f->unit.empty()?QString{}:" "+q(f->unit)));
            item->setText(2,s==draft.settings.end()?QObject::tr("沿用设备值"):display(s->value));
            if(f!=caps.features.end()){
                const auto type=std::holds_alternative<bool>(f->current)?QObject::tr("布尔") :
                    std::holds_alternative<double>(f->current)?(f->integral?QObject::tr("整数"):QObject::tr("浮点数")) :
                    f->choices.empty()?QObject::tr("文本 / 命令"):QObject::tr("枚举");
                item->setToolTip(1,type);
                if(f->integral && f->increment>1)item->setToolTip(3,QObject::tr("步进 %1").arg(f->increment));
            }
            if(name=="Gamma" && value("GammaSelector")==CameraFeatureValue{std::string("sRGB")})
                item->setText(2,QObject::tr("sRGB · 由设备确定"));
            if(f==caps.features.end()) item->setText(3,QObject::tr("不可用"));
            else if(draft.locator.role==CameraAccessRole::MulticastMonitor) item->setText(3,QObject::tr("监听角色，只读"));
            else if(const auto base=base_writable(caps,name);base.has_value())
                item->setText(3,!*base?QObject::tr("只读"):caps.stream_use!=CameraStreamUse::Idle ?
                    QObject::tr("需停止采集 · 固定参数"):QObject::tr("在固定参数中设置"));
            else if(f->writable && caps.stream_use!=CameraStreamUse::Idle) item->setText(3,QObject::tr("需停止采集"));
            else item->setText(3,!editable(*f)?QObject::tr("只读"):f->minimum && f->maximum ?
                QString("%1 … %2").arg(*f->minimum).arg(*f->maximum):QObject::tr("可写"));
        };
        std::set<std::string> present;
        for(const auto& f:caps.features){row(all,f.key);present.insert(f.key);}
        for(const auto& s:draft.settings)if(!present.contains(s.key))row(all,s.key);
        for(const auto& g:draft.favorites){
            auto* section=new QTreeWidgetItem(tree,{q(g.name)});section->setData(0,Qt::UserRole+1,q(g.name));
            for(const auto& key:g.features)row(section,key);
        }
        tree->expandAll();
    };
    const auto selected=[&](bool include_groups=false){
        std::vector<std::string> keys;
        const auto add=[&](std::string key){
            if(!key.empty() && std::ranges::find(keys,key)==keys.end())keys.push_back(std::move(key));
        };
        for(auto* row:tree->selectedItems()){
            add(row->data(0,Qt::UserRole).toString().toStdString());
            if(include_groups && row->data(0,Qt::UserRole+1).isValid())
                for(int i=0;i<row->childCount();++i)add(row->child(i)->data(0,Qt::UserRole).toString().toStdString());
        }return keys;
    };
    QObject::connect(edit,&QPushButton::clicked,&dialog,[&]{
        auto keys=selected();if(keys.size()!=1)return;
        const auto found=std::ranges::find(caps.features,keys.front(),&CameraFeature::key);if(found==caps.features.end()||!editable(*found))return;
        const auto feature=*found;
        const auto* it=&feature; // The capability snapshot can refresh during the value dialog.
        auto v=value(it->key);bool accepted{};
        if(auto n=std::get_if<double>(&v)){
            v=QInputDialog::getDouble(&dialog,q(it->label),q(it->unit),*n,it->minimum.value_or(-1e12),it->maximum.value_or(1e12),
                it->integral?0:6,&accepted,{},it->increment>0 ? it->increment : 1);
            if(accepted && it->integral && it->increment>1 && it->minimum &&
                std::fmod(std::get<double>(v)-*it->minimum,it->increment)!=0){
                QMessageBox::information(&dialog,q(it->label),QObject::tr("该属性的步进为 %1。").arg(it->increment));return;
            }
        }else if(std::holds_alternative<std::string>(v) && it->choices.empty()){
            v=QInputDialog::getText(&dialog,q(it->label),QObject::tr("设置值"),QLineEdit::Normal,display(v),&accepted).toStdString();
        }else{
            QStringList options;
            if(std::holds_alternative<bool>(v))options<<QObject::tr("关")<<QObject::tr("开");
            else for(const auto& choice:it->choices)options<<q(choice);
            auto out=QInputDialog::getItem(&dialog,q(it->label),QObject::tr("设置值"),options,std::max(0,int(options.indexOf(display(v)))),false,&accepted);
            if(std::holds_alternative<bool>(v))v=(out==QObject::tr("开"));else v=out.toStdString();
        }
        const auto current=std::ranges::find(caps.features,it->key,&CameraFeature::key);
        if(!accepted || current==caps.features.end() || *current!=feature || !editable(*current))return;
        auto s=setting(it->key);if(s!=draft.settings.end())s->value=v;else draft.settings.push_back({it->key,v});
        fill();
    });
    QObject::connect(restore,&QPushButton::clicked,&dialog,[&]{const auto keys=selected();std::erase_if(draft.settings,[&](const auto& s){return std::ranges::find(keys,s.key)!=keys.end();});fill();});
    QObject::connect(groups,&QPushButton::clicked,&dialog,[&]{
        bool ok{};auto name=QInputDialog::getText(&dialog,QObject::tr("新建收藏组"),QObject::tr("组名"),QLineEdit::Normal,{},&ok).trimmed().toStdString();
        if(!ok || name.empty() || std::ranges::find(draft.favorites,name,&CameraFavoriteGroup::name)!=draft.favorites.end())return;
        draft.favorites.push_back({name,{}});fill();
    });
    const auto move_to=[&](const std::vector<std::string>& keys,const std::string& group){
        if(keys.empty())return;
        for(auto& g:draft.favorites)if(g.name!=group)
            std::erase_if(g.features,[&](const auto& k){return std::ranges::find(keys,k)!=keys.end();});
        auto g=std::ranges::find(draft.favorites,group,&CameraFavoriteGroup::name);
        if(g==draft.favorites.end()){draft.favorites.push_back({group,{}});g=std::prev(draft.favorites.end());}
        for(const auto& key:keys)if(std::ranges::find(g->features,key)==g->features.end())g->features.push_back(key);
        fill();
    };
    QObject::connect(favorite,&QPushButton::clicked,&dialog,[&]{move_to(selected(),QObject::tr("默认组").toStdString());});
    QObject::connect(move,&QPushButton::clicked,&dialog,[&]{
        const auto keys=selected(true);
        QStringList names{QObject::tr("默认组")};for(const auto& g:draft.favorites)if(!names.contains(q(g.name)))names<<q(g.name);
        bool ok{};auto group=QInputDialog::getItem(&dialog,QObject::tr("移动收藏"),QObject::tr("目标组"),names,0,false,&ok).toStdString();
        if(ok)move_to(keys,group);
    });
    QObject::connect(remove,&QPushButton::clicked,&dialog,[&]{
        for(auto* row:tree->selectedItems()){
            auto group=row->data(0,Qt::UserRole+1).toString().toStdString();
            if(!group.empty()){std::erase_if(draft.favorites,[&](const auto& g){return g.name==group;});continue;}
            if(auto* p=row->parent()){
                auto g=std::ranges::find(draft.favorites,p->data(0,Qt::UserRole+1).toString().toStdString(),&CameraFavoriteGroup::name);
                if(g!=draft.favorites.end())std::erase(g->features,row->data(0,Qt::UserRole).toString().toStdString());
            }
        }fill();
    });
    QObject::connect(tree,&QTreeWidget::itemSelectionChanged,&dialog,[&]{
        auto keys=selected();auto it=keys.size()==1 ? std::ranges::find(caps.features,*keys.begin(),&CameraFeature::key):caps.features.end();
        edit->setEnabled(it!=caps.features.end() && editable(*it));
        restore->setEnabled(draft.locator.role!=CameraAccessRole::MulticastMonitor && caps.stream_use==CameraStreamUse::Idle &&
            std::ranges::any_of(keys,[&](const auto& key){return setting(key)!=draft.settings.end();}));
        favorite->setEnabled(!keys.empty());move->setEnabled(!selected(true).empty());
    });
    QTimer refresh;
    QObject::connect(&refresh,&QTimer::timeout,&dialog,[&]{
        auto next=read_caps().value_or(CameraCapabilities{});
        if(caps!=next){caps=std::move(next);fill();}
    });
    refresh.start(500);
    fill();edit->setEnabled(false);restore->setEnabled(false);favorite->setEnabled(false);move->setEnabled(false);
    const auto result=dialog.exec();
    if(!editable_draft)return false;
    if(result==QDialog::Accepted){profile=std::move(draft);return true;}
    if(dialog.closed_by_title && profile.favorites!=draft.favorites){
        profile.favorites=std::move(draft.favorites);return true;
    }
    return false;
}
}
