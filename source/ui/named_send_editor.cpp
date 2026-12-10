#include <visionpro/core/communication_adapter.hpp>
#include "named_send_editor.hpp"
#include "send_composition.hpp"
#include "control_scene.hpp"
#include "run_controller.hpp"
#include <visionpro/core/id_factory.hpp>
#include <visionpro/core/send_pattern.hpp>
#include <visionpro/infrastructure/communication.hpp>
#include <QComboBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QDateTime>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QSpinBox>
#include <QVBoxLayout>
#include <algorithm>

namespace visionpro::ui {
using namespace core;
using namespace workflow;
using namespace infrastructure;
void edit_named_sends(QWidget* parent, ControlGraphModel& model, ControlScene& scene, bool editable,RunController& controller)
{
    QDialog dlg(parent); dlg.setWindowTitle(QObject::tr("方案发送定义"));
    auto* layout = new QVBoxLayout(&dlg);
    auto* list = new QListWidget(&dlg); layout->addWidget(list);
    auto* form = new QFormLayout; layout->addLayout(form);
    auto* name = new QLineEdit(&dlg); auto* devices = new QComboBox(&dlg);
    auto* address = new QComboBox(&dlg); auto* pattern = new QLineEdit(&dlg);
    form->addRow(QObject::tr("名称"),name); form->addRow(QObject::tr("目标设备"),devices);
    form->addRow(QObject::tr("PLC 写地址"),address); form->addRow(QObject::tr("发送格式"),pattern);
    auto* timeout=new QSpinBox(&dlg);timeout->setRange(1,60000);timeout->setValue(1000);timeout->setEnabled(editable);
    form->addRow(QObject::tr("操作超时（ms）"),timeout);
    pattern->setPlaceholderText(QStringLiteral("OK,{part:int},{result:text}\\r\\n"));
    auto* compose=new QPushButton(QObject::tr("直接输出 / 组装输出 · 样本预览…"),&dlg);form->addRow(compose);
    auto* hint = new QLabel(QObject::tr("报文可包含 {part:int}、{result:text}、{raw:bytes}、{size:fixed2}。PLC 使用与写地址类型一致的单个入参。"),&dlg);
    hint->setWordWrap(true); layout->addWidget(hint);
    auto* error = new QLabel(&dlg); error->setTextFormat(Qt::PlainText); error->setWordWrap(true); layout->addWidget(error);
    auto* sent=new QPlainTextEdit(&dlg);
    sent->setReadOnly(true);
    sent->setMaximumHeight(130);
    form->addRow(QObject::tr("实际发送"),sent);
    auto* clear_sent=new QPushButton(QObject::tr("清除本定义的实发显示"),&dlg);form->addRow(clear_sent);
    auto* bars = new QDialogButtonBox(QDialogButtonBox::Close,&dlg); layout->addWidget(bars);
    auto* create = bars->addButton(QObject::tr("新建"),QDialogButtonBox::ActionRole);
    auto* save = bars->addButton(QObject::tr("应用到草稿"),QDialogButtonBox::ActionRole);
    auto* remove = bars->addButton(QObject::tr("移除"),QDialogButtonBox::ActionRole);
    std::vector<ResourceDefinition> endpoints;
    for (const auto& r : model.draft().resources) {
        const auto* d = std::get_if<DeviceResource>(&r.location);
        if (d && is_communication_adapter(d->adapter)) { endpoints.push_back(r); devices->addItem(QString::fromStdString(r.name)); }
    }
    const auto reload_addresses = [&] {
        address->clear(); const int n=devices->currentIndex();
        if (n<0) return;
        const auto& r=endpoints[n]; const bool plc=is_plc_communication_adapter(std::get<DeviceResource>(r.location).adapter.text());
        address->setEnabled(editable && plc);
        if (plc) {
            auto parsed=communication_endpoint(r); auto* ep=std::get_if<CommunicationEndpoint>(&parsed);
            if (ep && ep->addresses) for (const auto& a:*ep->addresses) if(a.function!=PlcFunction::ReadHolding)
                address->addItem(QString::fromStdString(a.name)+QStringLiteral(" · %1").arg(a.address),QString::fromStdString(a.id.to_string()));
        }
    };
    QObject::connect(devices,&QComboBox::currentIndexChanged,&dlg,reload_addresses);
    std::optional<std::string> direct_separator;
    QObject::connect(pattern,&QLineEdit::textEdited,&dlg,[&]{direct_separator.reset();});
    QObject::connect(compose,&QPushButton::clicked,&dlg,[&]{
        if(devices->currentIndex()<0)return;
        const auto& device=endpoints.at(devices->currentIndex());
        const bool plc=is_plc_communication_adapter(std::get<DeviceResource>(device.location).adapter.text());
        std::optional<PlcAddressItem> target;
        auto cfg=communication_endpoint(device);
        if(auto* ep=std::get_if<CommunicationEndpoint>(&cfg);ep && ep->addresses) {
            const auto key=address->currentData().toString().toStdString();
            auto it=std::ranges::find_if(*ep->addresses,[&](const auto& a){return a.id.to_string()==key;});
            if(it!=ep->addresses->end())target=*it;
        }
        if(auto fmt=edit_send_composition(&dlg,pattern->text(),editable,plc,target,&direct_separator))pattern->setText(*fmt);
    });
    std::optional<SendDefinitionId> selected;
    const auto show_sent=[&](bool clear=false) {
        QString text=QObject::tr("尚无实际发送记录");
        const auto& draft=model.draft();
        const auto d=std::ranges::find_if(draft.send_definitions,[&](const auto& def){return selected==def.id;});
        const auto manager=controller.existing_device_manager();
        if(manager && d!=draft.send_definitions.end()) {
            if(const auto r=manager->named_send_result(d->device,d->id,clear)) {
                const auto& call=r->invocation.invocation;
                const auto* flow=find_workflow(draft,r->workflow);
                const auto* node=flow?find_node(*flow,call.node):nullptr;
                auto hex=[](const auto& bytes){return QString::fromLatin1(QByteArray(reinterpret_cast<const char*>(bytes.data()),bytes.size()).toHex(' '));};
                const QString state=r->failure ? (r->failure->code==ErrorCode::ExternalEffectUnknown?QObject::tr("效果未知"):QObject::tr("失败"))
                    : r->plc?QObject::tr("设备已确认"):r->writes.empty()?QObject::tr("空正文，写出 0 字节"):QObject::tr("本地已写出");
                const auto stamp=std::chrono::duration_cast<std::chrono::milliseconds>(r->time.time_since_epoch()).count();
                QStringList lines{QDateTime::fromMSecsSinceEpoch(stamp).toString("yyyy-MM-dd HH:mm:ss.zzz")+"　"+state,
                    QObject::tr("%1 / %2 · 运行 %3 · 调用 %4 → %5").arg(QString::fromStdString(flow?flow->name:r->workflow.to_string()),
                    QString::fromStdString(node?node->name:call.node.to_string())).arg(call.workflow_run.value()).arg(call.invocation.value()).arg(QString::fromStdString(r->target)),
                    (r->plc?QObject::tr("寄存器数据　"):QObject::tr("正文　"))+hex(r->body)};
                if(r->connection) lines<<QObject::tr("连接 %1").arg(r->connection);
                for(const auto& segment:r->writes) lines<<QObject::tr("线路写出　%1").arg(hex(segment));
                if(r->failure) lines<<QString::fromStdString(r->failure->message);
                text=lines.join('\n');
            }
        }
        if(sent->toPlainText()!=text) sent->setPlainText(text);
    };
    QObject::connect(clear_sent,&QPushButton::clicked,&dlg,[&]{show_sent(true);});
    QTimer timer(&dlg);QObject::connect(&timer,&QTimer::timeout,&dlg,[&]{show_sent();});timer.start(250);
    auto refresh = [&](std::optional<SendDefinitionId> id) {
        list->clear();
        for (const auto& d:model.draft().send_definitions) {
            list->addItem(QString::fromStdString(d.name));
            if (id && *id==d.id) list->setCurrentRow(list->count()-1);
        }
    };
    QObject::connect(list,&QListWidget::currentRowChanged,&dlg,[&](int i) {
        error->clear();
        if (i<0) { selected.reset(); direct_separator.reset(); timeout->setValue(1000);name->clear(); pattern->clear(); show_sent(); return; }
        const auto& d=model.draft().send_definitions.at(i); selected=d.id;
        direct_separator=d.direct_separator;
        timeout->setValue(d.timeout_ms);
        show_sent();
        name->setText(QString::fromStdString(d.name)); pattern->setText(QString::fromStdString(d.pattern));
        const auto it=std::ranges::find(endpoints,d.device,&ResourceDefinition::id);
        devices->setCurrentIndex(it==endpoints.end() ? -1 : static_cast<int>(it-endpoints.begin()));
        reload_addresses();
        if (d.address) address->setCurrentIndex(address->findData(QString::fromStdString(d.address->to_string())));
    });
    QObject::connect(create,&QPushButton::clicked,&dlg,[&] { list->setCurrentRow(-1); name->setFocus(); });
    QObject::connect(save,&QPushButton::clicked,&dlg,[&] {
        if (devices->currentIndex()<0 || name->text().trimmed().isEmpty()) { error->setText(QObject::tr("请填写名称并选择设备。")); return; }
        const auto& r=endpoints.at(devices->currentIndex());
        bool plc=is_plc_communication_adapter(std::get<DeviceResource>(r.location).adapter.text());
        std::optional<PlcAddressId> a;
        if (plc) {
            auto parsed=IdFactory::parse<PlcAddressId>(address->currentData().toString().toStdString());
            if (!std::holds_alternative<PlcAddressId>(parsed)) {error->setText(QObject::tr("请先在 PLC 地址表定义可写地址。"));return;}
            a=std::get<PlcAddressId>(parsed);
        }
        const auto fmt=pattern->text().toStdString(); auto checked=parse_send_pattern(fmt,plc);
        if(auto* e=std::get_if<Diagnostic>(&checked)) {error->setText(QString::fromStdString(e->message)); return;}
        auto id=selected ? Result<SendDefinitionId>{*selected} : IdFactory::generate<SendDefinitionId>();
        if (auto* e=std::get_if<Diagnostic>(&id)) {error->setText(QString::fromStdString(e->message));return;}
        SendDefinition d{std::get<SendDefinitionId>(id),name->text().trimmed().toStdString(),r.id,fmt,a,plc?std::nullopt:direct_separator,static_cast<std::uint32_t>(timeout->value())};
        if(scene.edit_draft(QObject::tr("编辑发送定义"),[&](Solution& s)->Result<std::monostate>{
            auto p=std::ranges::find(s.send_definitions,d.id,&SendDefinition::id);
            if(p==s.send_definitions.end()) s.send_definitions.push_back(d); else *p=d;
            return std::monostate{};
        })) refresh(d.id);
    });
    QObject::connect(remove,&QPushButton::clicked,&dlg,[&] {
        if(!selected)return;
        QStringList used;
        for (const auto& f:model.draft().workflows) for(const auto& n:f.nodes) {
            auto* t=std::get_if<ToolConfiguration>(&n.configuration);
            if(t && t->send_definition==selected)used<<QString::fromStdString(f.name+" / "+n.name);
        }
        if(!used.empty()){error->setText(QObject::tr("请先改绑这些节点：%1").arg(used.join(QStringLiteral("、"))));return;}
        const auto id=*selected;
        if(scene.edit_draft(QObject::tr("移除发送定义"),[&](Solution& s)->Result<std::monostate>{
            std::erase_if(s.send_definitions,[&](const auto& d){return d.id==id;}); return std::monostate{};
        }))refresh({});
    });
    for(auto* b:{create,save,remove}) b->setVisible(editable);
    devices->setEnabled(editable); name->setReadOnly(!editable); pattern->setReadOnly(!editable);
    reload_addresses(); refresh({}); if(list->count())list->setCurrentRow(0);
    QObject::connect(bars,&QDialogButtonBox::rejected,&dlg,&QDialog::reject);
    dlg.resize(570,420);dlg.exec();
}
}
