#include "controller_editor.hpp"
#include "workspace_style.hpp"
#include <visionpro/workflow/model.hpp>
#include <QCheckBox>
#include <QComboBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QGridLayout>
#include <QHeaderView>
#include <QLabel>
#include <QMessageBox>
#include <QPushButton>
#include <QSpinBox>
#include <QTableWidget>
#include <QTabWidget>
#include <QTimer>
#include <QVBoxLayout>
#include <algorithm>
#include <array>

namespace visionpro::ui {
using namespace infrastructure;
namespace {
QString tr(const char* text){return QObject::tr(text);}
QString txt(std::string_view text){return QString::fromUtf8(text);}
QString source_label(const std::string& key,const workflow::Solution* draft)
{
    if(key.empty()) return tr("未绑定");
    if(draft) for(const auto& flow:draft->workflows) for(const auto& node:flow.nodes) {
        if(controller_node_key(flow.id,node.id)==key) return txt(flow.name+" / "+node.name);
    }
    return tr("模块不存在 · %1").arg(txt(key));
}
QStringList channel_types(const ControllerModel& model)
{
    QStringList names;
    if(model.settings) names<<tr("控制器参数");
    if(model.inputs) names<<tr("IO 输入");
    if(model.outputs) names<<tr("IO 输出");
    if(model.lights) names<<tr("光源");
    return names;
}
QString model_note(const ControllerModel& m)
{
    auto note=channel_types(m).join("、");
    if(m.inputs || m.outputs) note+=tr("。IO 路数为模拟设置，实际端口以设备资料为准。");
    if(m.output_details_unconfirmed) note+=tr(" IO 输出按表 5-5 提供模拟；具体参数与手册正文列举不一致，型号资料待核。");
    return note;
}
QComboBox* choices(const QStringList& labels,int current=0)
{
    auto* box=new QComboBox;
    box->addItems(labels);
    box->setCurrentIndex(current);
    return box;
}
QSpinBox* number(int value,int maximum,int minimum=0)
{
    auto* spin=new QSpinBox;
    spin->setRange(minimum,maximum);spin->setValue(value);
    return spin;
}
struct ChannelFields {
    QComboBox *condition,*source,*active,*edge,*state;
    QSpinBox *delay,*duration,*interval,*brightness,*light_duration;
    ControllerChannel value() const {
        return {static_cast<OutputCondition>(condition->currentIndex()),bool(active->currentIndex()),bool(edge->currentIndex()),
            bool(state->currentIndex()),unsigned(delay->value()),unsigned(duration->value()),unsigned(interval->value()),
            unsigned(brightness->value()),unsigned(light_duration->value()),source->currentData().toString().toStdString()};
    }
};
}

QStringList controller_details(const ControllerSettings& s,const workflow::Solution* draft)
{
    const auto* model=controller_model(s.model);
    QStringList lines{tr("模拟控制器 · %1").arg(s.model.empty()?tr("尚未选型"):txt(s.model))};
    if(model) lines<<model_note(*model);
    if(!model || model->inputs) lines<<tr("模拟 IO 输入 %1 路 · 轮询%2 · 间隔 %3 µs")
        .arg(s.input_count).arg(s.poll?tr("开"):tr("关")).arg(s.poll_us);
    if(!model || model->outputs) lines<<tr("模拟 IO 输出 %1 路").arg(s.output_count);
    if(model && model->polarity) lines<<tr("输出极性  %1").arg(s.pnp?"PNP":"NPN");
    for(unsigned i=0;i<s.channels.size();++i){
        const auto& c=s.channels[i];
        if(i<s.output_count){
            const auto condition=c.condition==OutputCondition::Ok?"OK":c.condition==OutputCondition::Ng?"NG":tr("手动");
            auto line=tr("IO%1 · %2 · %3 · %4有效 · 延时 %5 ms · 持续 %6 ms").arg(i+1)
                .arg(condition,source_label(c.source_node,draft),c.active_high?tr("高电平"):tr("低电平")).arg(c.delay_ms).arg(c.duration_ms);
            if(!model || model->output_interval) line+=tr(" · 最小间隔 %1 ms").arg(c.interval_ms);
            lines<<line;
        }
        if(i<(model?model->lights:s.legacy_light_count.value_or(0))){
            auto line=tr("光源 %1 · 亮度 %2").arg(i+1).arg(c.brightness);
            if(!model || model->light>=ControllerLight::State) line+=c.light_normally_on?tr(" · 常亮"):tr(" · 常灭");
            if(!model || model->light==ControllerLight::Timed) line+=tr(" · %1 · 持续 %2 ms")
                .arg(c.falling_light_edge?tr("下降沿"):tr("上升沿")).arg(c.light_duration_ms);
            lines<<line;
        }
    }
    for(const auto& issue:controller_issues(s,draft)) lines<<txt(issue);
    return lines;
}

bool edit_controller_settings(QWidget* parent,ControllerSettings& settings,const workflow::Solution* draft)
{
    QDialog dialog(parent);dialog.setWindowTitle(tr("模拟控制器配置"));
    auto* layout=new QVBoxLayout(&dialog);
    auto* form=new QFormLayout;layout->addLayout(form);
    auto* model_box=new QComboBox;
    model_box->addItem(tr("请选择型号"));
    for(const auto& model:controller_models()) model_box->addItem(txt(model.name),txt(model.name));
    model_box->setCurrentIndex(std::max(0,model_box->findData(txt(settings.model))));
    form->addRow(tr("控制器型号"),model_box);
    auto* capability=new QLabel;capability->setWordWrap(true);form->addRow(capability);
    auto* inputs=number(int(settings.input_count?settings.input_count:4),16,1);
    auto* outputs=number(int(settings.output_count?settings.output_count:4),16,1);
    form->addRow(tr("模拟输入路数"),inputs);form->addRow(tr("模拟输出路数"),outputs);
    auto* pnp=choices({"NPN","PNP"},settings.pnp);
    form->addRow(tr("IO 输出极性"),pnp);
    auto* poll=new QCheckBox(tr("轮询 IO 输入"));poll->setChecked(settings.poll);form->addRow(poll);
    auto* interval=number(int(settings.poll_us),60'000'000,1);form->addRow(tr("输入轮询间隔（µs）"),interval);
    auto* tabs=make_workspace_tab_widget(&dialog);layout->addWidget(tabs);
    auto* io=new QTableWidget(16,6);tabs->addTab(io,tr("IO 输出"));
    io->setHorizontalHeaderLabels({tr("条件"),tr("判定来源模块"),tr("有效电平"),tr("延时 ms"),tr("持续 ms"),tr("最小间隔 ms")});
    auto* lights=new QTableWidget(16,4);tabs->addTab(lights,tr("光源"));
    lights->setHorizontalHeaderLabels({tr("亮度"),tr("平时状态"),tr("触发沿"),tr("持续 ms")});
    for(auto* table:{io,lights}) table->horizontalHeader()->setSectionResizeMode(QHeaderView::ResizeToContents);
    std::vector<ChannelFields> rows;
    for(int i=0;i<16;++i){
        const auto c=std::size_t(i)<settings.channels.size()?settings.channels[i]:ControllerChannel{};
        io->setVerticalHeaderItem(i,new QTableWidgetItem(tr("IO%1").arg(i+1)));
        lights->setVerticalHeaderItem(i,new QTableWidgetItem(tr("光源 %1").arg(i+1)));
        auto* source=choices({tr("未绑定")});
        if(draft) for(const auto& flow:draft->workflows) for(const auto& n:flow.nodes)
            source->addItem(txt(flow.name+" / "+n.name),txt(controller_node_key(flow.id,n.id)));
        if(!c.source_node.empty()){
            int index=source->findData(txt(c.source_node));
            if(index<0) {source->addItem(source_label(c.source_node,draft),txt(c.source_node));index=source->count()-1;}
            source->setCurrentIndex(index);
        }
        auto& row=rows.emplace_back(ChannelFields{
            choices({tr("手动"),"OK","NG"},int(c.condition)),source,choices({tr("低"),tr("高")},c.active_high),
            choices({tr("上升沿"),tr("下降沿")},c.falling_light_edge),choices({tr("常灭"),tr("常亮")},c.light_normally_on),
            number(c.delay_ms,60000),number(c.duration_ms,60000),number(c.interval_ms,60000),
            number(c.brightness,255),number(c.light_duration_ms,60000)});
        const std::array<QWidget*,6> output_fields{row.condition,row.source,row.active,row.delay,row.duration,row.interval};
        const std::array<QWidget*,4> light_fields{row.brightness,row.state,row.edge,row.light_duration};
        for(int col=0;col<output_fields.size();++col)io->setCellWidget(i,col,output_fields[col]);
        for(int col=0;col<light_fields.size();++col)lights->setCellWidget(i,col,light_fields[col]);
    }
    auto* issues=new QLabel;issues->setWordWrap(true);layout->addWidget(issues);
    const auto selected=[&]{return controller_model(model_box->currentData().toString().toStdString());};
    const auto refresh=[&]{
        const auto* m=selected();
        capability->setText(m?model_note(*m):tr("选择型号后可配置模拟端口和对应光源。"));
        form->setRowVisible(inputs,m && m->inputs);form->setRowVisible(outputs,m && m->outputs);
        form->setRowVisible(poll,m && m->inputs);form->setRowVisible(interval,m && m->inputs && poll->isChecked());
        form->setRowVisible(pnp,m && (m->polarity || pnp->currentIndex()));
        bool any_io=false,any_light=false,show_interval=false,show_state=false,show_time=false;
        const ControllerChannel def;
        for(unsigned i=0;i<rows.size();++i){
            const auto& row=rows[i];const auto c=row.value();
            const bool output=m && m->outputs && i<unsigned(outputs->value());
            const bool io_conflict=c.condition!=def.condition || !c.source_node.empty() || c.active_high!=def.active_high ||
                c.delay_ms || c.duration_ms!=def.duration_ms || c.interval_ms;
            const bool light=m && i<m->lights;
            const bool light_conflict=c.brightness || c.light_normally_on || c.falling_light_edge || c.light_duration_ms!=def.light_duration_ms;
            io->setRowHidden(i,!output && !io_conflict);lights->setRowHidden(i,!light && !light_conflict);
            any_io|=output || io_conflict;any_light|=light || light_conflict;
            row.interval->setEnabled((output && m->output_interval) || c.interval_ms);
            row.state->setEnabled((light && m->light>=ControllerLight::State) || c.light_normally_on);
            row.edge->setEnabled((light && m->light==ControllerLight::Timed) || c.falling_light_edge);
            row.light_duration->setEnabled((light && m->light==ControllerLight::Timed) || c.light_duration_ms!=def.light_duration_ms);
            show_interval|=row.interval->isEnabled();show_state|=row.state->isEnabled();show_time|=row.edge->isEnabled() || row.light_duration->isEnabled();
        }
        tabs->setTabVisible(0,any_io);tabs->setTabVisible(1,any_light);
        io->setColumnHidden(5,!show_interval);lights->setColumnHidden(1,!show_state);
        lights->setColumnHidden(2,!show_time);lights->setColumnHidden(3,!show_time);
    };
    auto* clear=new QPushButton(tr("清除所选通道中不适用的参数"));
    layout->addWidget(clear);
    QObject::connect(clear,&QPushButton::clicked,&dialog,[&]{
        const auto* model=selected();
        const bool output=tabs->currentWidget()==io;
        const auto idx=(output?io:lights)->currentRow();
        if(!model || idx<0){issues->setText(tr("先选择型号，并选中需要处理的通道。"));return;}
        const ControllerChannel defaults;
        const auto& row=rows[idx];
        if(output){
            if(!model->outputs || idx>=outputs->value()){
                row.condition->setCurrentIndex(0);row.source->setCurrentIndex(0);row.active->setCurrentIndex(defaults.active_high);
                row.delay->setValue(0);row.duration->setValue(defaults.duration_ms);row.interval->setValue(0);
            } else if(!model->output_interval) row.interval->setValue(0);
        } else {
            const auto light=unsigned(idx)<model->lights?model->light:ControllerLight::None;
            if(light==ControllerLight::None) row.brightness->setValue(0);
            if(light<ControllerLight::State) row.state->setCurrentIndex(0);
            if(light!=ControllerLight::Timed){row.edge->setCurrentIndex(0);row.light_duration->setValue(defaults.light_duration_ms);}
        }
        refresh();
    });
    QObject::connect(model_box,&QComboBox::currentIndexChanged,&dialog,refresh);
    QObject::connect(inputs,&QSpinBox::valueChanged,&dialog,refresh);QObject::connect(outputs,&QSpinBox::valueChanged,&dialog,refresh);
    QObject::connect(poll,&QCheckBox::toggled,&dialog,refresh);
    const auto saved_issues=controller_issues(settings,draft);
    if(settings.legacy_light_count || !settings.model.empty()) {
        QStringList items;for(const auto& issue:saved_issues)items<<txt(issue);
        issues->setText(items.join("\n"));
    }
    auto* buttons=new QDialogButtonBox(QDialogButtonBox::Ok|QDialogButtonBox::Cancel);layout->addWidget(buttons);
    QObject::connect(buttons,&QDialogButtonBox::rejected,&dialog,&QDialog::reject);
    QObject::connect(buttons,&QDialogButtonBox::accepted,&dialog,[&]{
        const auto* m=selected();
        if(!m){issues->setText(tr("请先选择控制器型号。"));return;}
        ControllerSettings result;
        result.model=m->name;result.input_count=m->inputs?inputs->value():0;result.output_count=m->outputs?outputs->value():0;
        result.pnp=pnp->currentIndex()!=0;result.poll=m->inputs && poll->isChecked();result.poll_us=interval->value();
        result.channels.clear();
        for(const auto& row:rows)result.channels.push_back(row.value());
        const auto count=std::max(result.output_count,m->lights);
        while(result.channels.size()>count && result.channels.back()==ControllerChannel{}) result.channels.pop_back();
        const auto errors=controller_issues(result,draft);
        if(!errors.empty()){
            QStringList items;
            for(const auto& issue:errors) items<<txt(issue);
            issues->setText(items.join("\n")+tr("\n可重新选择型号或路数，也可手动清除对应通道中列出的设置。"));
            refresh();return;
        }
        if(settings.legacy_light_count || (!settings.model.empty() && (settings.model!=result.model ||
                result.input_count<settings.input_count || result.output_count<settings.output_count))){
            const auto summary=tr("采用 %1，模拟输入 %2 路，输出 %3 路，光源 %4 路。是否采用此通道配置？")
                .arg(txt(m->name)).arg(result.input_count).arg(result.output_count).arg(m->lights);
            if(QMessageBox::question(&dialog,tr("确认型号及通道"),summary)!=QMessageBox::Yes) return;
        }
        settings=std::move(result);dialog.accept();
    });
    refresh();dialog.resize(840,530);return dialog.exec()==QDialog::Accepted;
}
void show_controller_console(QWidget* parent,std::shared_ptr<SimulatedController> controller)
{
    QDialog dialog(parent);dialog.setWindowTitle(tr("模拟控制器 · 输入与输出"));
    auto* layout=new QVBoxLayout(&dialog);
    auto* state=new QLabel;layout->addWidget(state);
    auto* input_grid=new QGridLayout;layout->addLayout(input_grid);
    std::vector<QCheckBox*> inputs;
    for(unsigned i=1;i<=controller->settings().input_count;++i){
        auto* bit=new QCheckBox;input_grid->addWidget(bit,(i-1)/8,(i-1)%8);inputs.push_back(bit);
        bit->setToolTip(tr("切换模拟 IO 输入。具有同号触发光源时，模拟器也将这个边沿送给该光源。"));
        QObject::connect(bit,&QCheckBox::clicked,&dialog,[controller,i](bool high){controller->set_input(i,high);});
    }
    const auto* model=controller_model(controller->settings().model);
    auto* light_grid=new QGridLayout;layout->addLayout(light_grid);
    std::vector<QLabel*> lights;
    for(unsigned i=0;model && i<model->lights;++i){
        auto* level=new QLabel;lights.push_back(level);light_grid->addWidget(level,2*(i/4),i%4);
        if(model->light>=ControllerLight::State){
            auto* trigger=new QPushButton(tr("触发光源 %1").arg(i+1));light_grid->addWidget(trigger,2*(i/4)+1,i%4);
            QObject::connect(trigger,&QPushButton::pressed,&dialog,[controller,i]{controller->set_light_trigger(i+1,true);});
            QObject::connect(trigger,&QPushButton::released,&dialog,[controller,i]{controller->set_light_trigger(i+1,false);});
        }
    }
    auto* log=new QTableWidget(0,4);log->setHorizontalHeaderLabels({tr("本段时间 ms"),tr("通道"),tr("输出"),tr("值")});
    log->setEditTriggers(QAbstractItemView::NoEditTriggers);layout->addWidget(log);
    const auto refresh=[&]{
        const auto levels=controller->input_levels();
        state->setText(levels?tr("模拟设备已连接"):tr("模拟设备离线 · 当前电平未知"));
        for(unsigned i=0;i<inputs.size();++i){
            auto* input=inputs[i];
            const bool high=levels && (*levels)[i]!=0;
            input->setEnabled(levels.has_value());
            input->setChecked(high);
            input->setText(tr("IO%1 · %2").arg(i+1).arg(levels?(high?tr("高"):tr("低")):tr("未知")));
        }
        const auto brightness=controller->light_levels();
        for(unsigned i=0;i<lights.size();++i)
            lights[i]->setText(tr("光源 %1 · %2").arg(i+1).arg(i<brightness.size()?QString::number(brightness[i]):tr("未知")));
        for(int i=0;i<light_grid->count();++i) light_grid->itemAt(i)->widget()->setEnabled(levels.has_value());
        const auto records=controller->transitions();log->setRowCount(int(records.size()));
        for(int i=0;i<log->rowCount();++i){const auto& c=records[i];
            const QStringList cells{QString::number(std::chrono::duration_cast<std::chrono::milliseconds>(c.time-records.front().time).count()),
                QString::number(c.channel),c.light?tr("光源"):tr("IO"),QString::number(c.value)};
            for(int col=0;col<cells.size();++col){if(!log->item(i,col)) log->setItem(i,col,new QTableWidgetItem);log->item(i,col)->setText(cells[col]);}
        }
    };
    refresh();
    QTimer timer;QObject::connect(&timer,&QTimer::timeout,&dialog,refresh);timer.start(100);
    dialog.resize(680,380);dialog.exec();
}
}
