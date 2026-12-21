#include "controller_editor.hpp"
#include "communication_workspace.hpp"
#include "workspace_style.hpp"
#include <visionpro/infrastructure/communication.hpp>
#include <visionpro/workflow/model.hpp>
#include <QCheckBox>
#include <QComboBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QGridLayout>
#include <QHeaderView>
#include <QLabel>
#include <QPointer>
#include <QPushButton>
#include <QScrollArea>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QTabBar>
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

namespace {
QComboBox* controller_sources(const workflow::Solution* draft, const std::string& selected)
{
    auto* source = choices({tr("未绑定")});
    if (draft) for (const auto& flow : draft->workflows) for (const auto& node : flow.nodes)
        source->addItem(txt(flow.name + " / " + node.name), txt(controller_node_key(flow.id, node.id)));
    if (!selected.empty()) {
        if (source->findData(txt(selected)) < 0) source->addItem(source_label(selected, draft), txt(selected));
        source->setCurrentIndex(source->findData(txt(selected)));
    }
    return source;
}

class ControllerFields final : public QWidget {
public:
    ControllerFields(QWidget* parent, const core::ResourceDefinition& resource, const workflow::Solution& draft,
        CommunicationEndpoint endpoint, const ControllerModel& model, bool editable,
        std::function<bool(core::ResourceDefinition)> save, std::function<std::shared_ptr<SimulatedController>()> console)
        : QWidget(parent), resource_(resource), draft_(draft), endpoint_(std::move(endpoint)), model_(model),
          save_(std::move(save)), console_(std::move(console)), editable_(editable && bool(save_))
    {
        setObjectName("controllerFields");
        auto* layout = new QVBoxLayout(this);
        layout->setContentsMargins(0, 0, 0, 0);
        tabs_ = new QTabWidget;
        tabs_->setDocumentMode(true);
        tabs_->setObjectName("controllerTabs");
        tabs_->tabBar()->setExpanding(false);
        tabs_->tabBar()->setDrawBase(false);
        layout->addWidget(tabs_, 1);
        error_ = new QLabel;
        error_->setObjectName("controllerFieldError");
        error_->setTextFormat(Qt::PlainText);
        error_->setWordWrap(true);
        error_->setStyleSheet("color:#b63c1e;");
        error_->hide();
        layout->addWidget(error_);
        if (model_.settings) {
            auto* page = add_page(tr("控制器参数"));
            auto* grid = fields(page);
            field(grid, 0, tr("类型"), new QLabel(txt(model_.name)), "controllerModel");
            if (endpoint_.settings)
                field(grid, 1, tr("自动重连"), toggle(endpoint_.settings->auto_reconnect), "controllerReconnect");
            if (model_.polarity) polarity(grid, 2);
            page->addStretch();
        }
        if (model_.lights) light_page();
        if (model_.outputs) output_page();
        if (model_.inputs) input_page();
        if (model_.inputs || model_.outputs) {
            connect(tabs_, &QTabWidget::currentChanged, this, [this] { refresh_io(); });
            auto* timer = new QTimer(this);
            connect(timer, &QTimer::timeout, this, [this] { if (isVisible()) refresh_io(); });
            timer->start(150);
            refresh_io();
        }
    }

private:
    QVBoxLayout* add_page(const QString& title)
    {
        auto* scroll = new QScrollArea;
        scroll->setFrameShape(QFrame::NoFrame);
        scroll->setWidgetResizable(true);
        auto* body = new QWidget;
        auto* column = new QVBoxLayout(body);
        column->setContentsMargins(5, 16, 5, 12);
        column->setSpacing(0);
        scroll->setWidget(body);
        scroll->viewport()->setAutoFillBackground(false);
        body->setAutoFillBackground(false);
        tabs_->addTab(scroll, title);
        return column;
    }

    static QGridLayout* fields(QVBoxLayout* page, QLabel* channel = nullptr)
    {
        auto* line = new QHBoxLayout;
        line->setSpacing(20);
        if (channel) {
            auto* separator = new QWidget;
            separator->setFixedHeight(1);
            separator->setStyleSheet("background:#d4d8dd;");
            page->addWidget(separator);
            channel->setFixedWidth(94);
            channel->setProperty("commHeading", true);
            line->addWidget(channel);
            line->setContentsMargins(5, 10, 5, 10);
        } else line->setContentsMargins(0, 0, 0, 16);
        auto* grid = new QGridLayout;
        grid->setVerticalSpacing(10);
        grid->setHorizontalSpacing(20);
        grid->setColumnStretch(0, 1);
        grid->setColumnStretch(1, 1);
        line->addLayout(grid, 1);
        page->addLayout(line);
        return grid;
    }

    void field(QGridLayout* grid, int index, const QString& label, QWidget* control, const QString& name)
    {
        auto* row = new QHBoxLayout;
        row->setSpacing(5);
        auto* caption = new QLabel(label);
        caption->setMinimumWidth(88);
        caption->setStyleSheet("color:#525862;");
        caption->setBuddy(control);
        row->addWidget(caption);
        control->setObjectName(name);
        control->setAccessibleName(label);
        if (!qobject_cast<QLabel*>(control)) control->setEnabled(editable_);
        if (auto* spin = qobject_cast<QSpinBox*>(control)) spin->setKeyboardTracking(false);
        if (auto* box = qobject_cast<QComboBox*>(control)) {
            box->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
            box->setMinimumContentsLength(4);
        }
        row->addWidget(control, 1);
        grid->addLayout(row, index / 2, index % 2);
    }

    QCheckBox* toggle(bool& value)
    {
        auto* box = new QCheckBox;
        box->setProperty("commSwitch", true);
        box->setChecked(value);
        connect(box, &QCheckBox::toggled, this, [this, &value](bool checked) { value = checked; apply(); });
        return box;
    }

    QSpinBox* quantity(unsigned& value, int maximum = 60000, int minimum = 0)
    {
        auto* spin = number(int(value), maximum, minimum);
        connect(spin, &QSpinBox::valueChanged, this, [this, &value](int v) { value = unsigned(v); apply(); });
        return spin;
    }

    QComboBox* binary(bool& value, const QString& first, const QString& second, bool first_value = false)
    {
        auto* box = choices({first, second}, int(value != first_value));
        connect(box, &QComboBox::currentIndexChanged, this, [this, &value, first_value](int v) {
            value = v == 0 ? first_value : !first_value;
            apply();
        });
        return box;
    }

    void polarity(QGridLayout* grid, int index)
    {
        field(grid, index, tr("IO 输出极性"), binary(endpoint_.transport.controller.pnp, "NPN", "PNP"), "controllerPolarity");
    }

    void light_page()
    {
        auto* page = add_page(tr("光源参数"));
        for (unsigned i = 0; i < model_.lights; ++i) {
            const auto suffix = QString::number(i + 1);
            auto* grid = fields(page, new QLabel("CH " + suffix));
            auto& c = endpoint_.transport.controller.channels[i];
            field(grid, 0, tr("亮度"), quantity(c.brightness, 255), "controllerBrightness" + suffix);
            if (model_.light >= ControllerLight::State)
                field(grid, 1, tr("光源状态"), binary(c.light_normally_on, tr("触发后灭"), tr("触发后亮"), true), "controllerLightState" + suffix);
            if (model_.light == ControllerLight::Timed) {
                field(grid, 2, tr("沿定义"), binary(c.falling_light_edge, tr("上升沿"), tr("下降沿")), "controllerLightEdge" + suffix);
                field(grid, 3, tr("持续时间(ms)"), quantity(c.light_duration_ms), "controllerLightDuration" + suffix);
            }
        }
        page->addStretch();
    }

    void output_page()
    {
        auto* page = add_page(tr("IO 输出"));
        auto* grid = fields(page);
        auto& settings = endpoint_.transport.controller;
        auto* channel = new QComboBox;
        for (unsigned i = 0; i < settings.output_count; ++i) channel->addItem(tr("IO %1").arg(i + 1));
        field(grid, 0, tr("输出通道"), channel, "controllerOutputChannel");
        channel->setEnabled(true);
        auto* condition = choices({tr("手动"), "OK", "NG"});
        field(grid, 1, tr("输出类型"), condition, "controllerOutputCondition");
        auto* delay = number(0, 60000);
        field(grid, 2, tr("延迟时间(ms)"), delay, "controllerOutputDelay");
        auto* interval = model_.output_interval ? number(0, 60000) : nullptr;
        if (interval) field(grid, 3, tr("发送间隔(ms)"), interval, "controllerOutputInterval");
        auto* source = controller_sources(&draft_, {});
        field(grid, interval ? 4 : 3, tr("判定来源模块"), source, "controllerOutputSource");
        if (model_.polarity && !model_.settings) polarity(grid, interval ? 5 : 4);
        // Output timing and OK/NG bindings are independent for each channel.
        const auto select = [this, condition, delay, interval, source](int index) {
            if (index < 0) return;
            const auto& c = endpoint_.transport.controller.channels[index];
            const QSignalBlocker block_type(condition), block_delay(delay), block_source(source);
            condition->setCurrentIndex(int(c.condition));
            delay->setValue(int(c.delay_ms));
            if (interval) {
                const QSignalBlocker blocked(interval);
                interval->setValue(int(c.interval_ms));
            }
            if (!c.source_node.empty() && source->findData(txt(c.source_node)) < 0)
                source->addItem(source_label(c.source_node, &draft_), txt(c.source_node));
            source->setCurrentIndex(c.source_node.empty() ? 0 : source->findData(txt(c.source_node)));
        };
        select(0);
        connect(channel, &QComboBox::currentIndexChanged, this, select);
        const auto change = [this, channel, condition, delay, interval, source] {
            if (channel->currentIndex() < 0 || condition->currentIndex() < 0) return;
            auto& c = endpoint_.transport.controller.channels[channel->currentIndex()];
            c.condition = static_cast<OutputCondition>(condition->currentIndex());
            c.delay_ms = unsigned(delay->value());
            if (interval) c.interval_ms = unsigned(interval->value());
            c.source_node = source->currentData().toString().toStdString();
            apply();
        };
        connect(condition, &QComboBox::currentIndexChanged, this, change);
        connect(source, &QComboBox::currentIndexChanged, this, change);
        connect(delay, &QSpinBox::valueChanged, this, change);
        if (interval) connect(interval, &QSpinBox::valueChanged, this, change);
        for (unsigned i = 0; i < settings.output_count; ++i) {
            const auto suffix = QString::number(i + 1);
            auto* state = new QLabel;
            state->setObjectName("controllerOutputState" + suffix);
            outputs_.push_back(state);
            auto* controls = fields(page, state);
            auto& c = settings.channels[i];
            field(controls, 0, tr("有效电平"), binary(c.active_high, tr("高电平"), tr("低电平"), true), "controllerActiveLevel" + suffix);
            field(controls, 1, tr("持续时间(ms)"), quantity(c.duration_ms), "controllerOutputDuration" + suffix);
        }
        page->addStretch();
    }

    void input_page()
    {
        auto* page = add_page(tr("IO 输入"));
        auto* grid = fields(page);
        auto& settings = endpoint_.transport.controller;
        field(grid, 0, tr("轮询开关"), toggle(settings.poll), "controllerPoll");
        field(grid, 1, tr("轮询间隔(μs)"), quantity(settings.poll_us, 60'000'000, 1), "controllerPollUs");
        auto* buttons = new QGridLayout;
        buttons->setAlignment(Qt::AlignLeft | Qt::AlignTop);
        buttons->setSpacing(8);
        page->addLayout(buttons);
        for (unsigned i = 0; i < settings.input_count; ++i) {
            auto* bit = new QPushButton;
            bit->setAutoDefault(false);
            bit->setObjectName("controllerInput" + QString::number(i + 1));
            bit->setCheckable(true);
            bit->setStyleSheet("QPushButton {padding:0 8px;} QPushButton:checked {background:#278b55; color:white;}");
            buttons->addWidget(bit, int(i / 4), int(i % 4));
            inputs_.push_back(bit);
            connect(bit, &QPushButton::clicked, this, [this, i](bool high) {
                const auto active = console_ ? console_() : nullptr;
                if (active && active->settings() == endpoint_.transport.controller && active->settings().poll)
                    active->set_input(i + 1, high);
                refresh_io();
            });
        }
        auto* note = new QLabel(tr("单击切换模拟输入电平。IO 1 至 IO %1 分别对应字节 0 至 %2，可绑定至接收事件。")
            .arg(settings.input_count).arg(settings.input_count - 1));
        note->setProperty("commMuted", true);
        note->setContentsMargins(0, 16, 0, 0);
        note->setWordWrap(true);
        page->addWidget(note);
        page->addStretch();
    }

    void refresh_io()
    {
        auto active = console_ ? console_() : nullptr;
        if (active && active->settings() != endpoint_.transport.controller) active.reset();
        const auto levels = active ? active->input_levels() : std::nullopt;
        for (std::size_t i = 0; i < inputs_.size(); ++i) {
            auto* button = inputs_[i];
            const bool known = levels && i < levels->size();
            const bool high = known && (*levels)[i];
            button->setEnabled(known && endpoint_.transport.controller.poll);
            button->setChecked(high);
            button->setText(tr("IO %1 · %2").arg(i + 1).arg(known ? (high ? tr("高") : tr("低")) : tr("未知")));
            button->setToolTip(button->isEnabled() ? tr("切换模拟输入电平") : tr("请先启用控制器与轮询开关"));
        }
        if (outputs_.empty()) return;
        std::vector<QString> states(outputs_.size(), tr("未知"));
        if (levels) for (const auto& change : active->transitions()) {
            if (!change.light && change.channel && change.channel <= states.size())
                states[change.channel - 1] = change.value ? tr("高") : tr("低");
        }
        for (std::size_t i = 0; i < outputs_.size(); ++i)
            outputs_[i]->setText(tr("IO %1 · %2").arg(i + 1).arg(states[i]));
    }

    void apply()
    {
        if (!editable_) return;
        auto fail = [this](const QString& text) {
            error_->setText(text);
            error_->show();
        };
        const auto issues = controller_issues(endpoint_.transport.controller, &draft_);
        if (!issues.empty()) return fail(txt(issues.front()));
        auto config = communication_config(endpoint_);
        if (const auto* error = std::get_if<core::Diagnostic>(&config)) return fail(txt(error->message));
        auto changed = resource_;
        std::get<core::DeviceResource>(changed.location).configuration = std::get<core::ConfigValue>(std::move(config));
        const auto check = communication_endpoint(changed);
        if (const auto* error = std::get_if<core::Diagnostic>(&check)) return fail(txt(error->message));
        error_->clear();
        error_->hide();
        refresh_io();
        // Applying a patch may replace this panel in the resource view.
        const QPointer<ControllerFields> guard(this);
        const auto save = save_;
        if (!save(std::move(changed)) && guard) fail(tr("未能保存控制器参数。"));
    }

    core::ResourceDefinition resource_;
    const workflow::Solution& draft_;
    CommunicationEndpoint endpoint_;
    const ControllerModel& model_;
    std::function<bool(core::ResourceDefinition)> save_;
    std::function<std::shared_ptr<SimulatedController>()> console_;
    bool editable_{};
    QTabWidget* tabs_{};
    QLabel* error_{};
    std::vector<QLabel*> outputs_;
    std::vector<QPushButton*> inputs_;
};
} // namespace

QWidget* controller_fields(QWidget* parent, const core::ResourceDefinition& resource, const workflow::Solution& draft,
    bool editable, std::function<bool(core::ResourceDefinition)> save,
    std::function<std::shared_ptr<SimulatedController>()> console)
{
    auto parsed = communication_endpoint(resource);
    auto* endpoint = std::get_if<CommunicationEndpoint>(&parsed);
    if (!endpoint || endpoint->transport.kind != CommunicationTransportKind::SimulatedController) return nullptr;
    const auto& settings = endpoint->transport.controller;
    const auto* model = controller_model(settings.model);
    if (!model || model->inputs != (settings.input_count != 0) || model->outputs != (settings.output_count != 0)
        || settings.channels.size() != std::max(model->lights, settings.output_count)) return nullptr;
    return new ControllerFields(parent, resource, draft, std::move(*endpoint), *model, editable, std::move(save), std::move(console));
}

bool edit_controller_settings(QWidget* parent,ControllerSettings& settings,const workflow::Solution* draft)
{
    QDialog dialog(parent);
    dialog.setObjectName("controllerSettingsDialog");
    auto* outer = new QVBoxLayout(&dialog);
    outer->setContentsMargins(0, 0, 0, 0);
    outer->setSpacing(0);
    add_communication_title(dialog, *outer, tr("控制器管理"));
    auto* layout = new QVBoxLayout;
    layout->setContentsMargins(21, 17, 21, 17);
    layout->setSpacing(8);
    outer->addLayout(layout, 1);
    auto* form=new QFormLayout;layout->addLayout(form);
    auto* model_box=new QComboBox;
    model_box->addItem(tr("请选择型号"));
    for(const auto& model:controller_models()) model_box->addItem(txt(model.name),txt(model.name));
    model_box->setCurrentIndex(std::max(0,model_box->findData(txt(settings.model))));
    form->addRow(tr("控制器型号"),model_box);
    auto* capability=new QLabel;capability->setWordWrap(true);capability->setProperty("commMuted",true);form->addRow(capability);
    auto* inputs=number(int(settings.input_count?settings.input_count:4),16,1);
    auto* outputs=number(int(settings.output_count?settings.output_count:4),16,1);
    form->addRow(tr("模拟输入路数"),inputs);form->addRow(tr("模拟输出路数"),outputs);
    auto* pnp=choices({"NPN","PNP"},settings.pnp);
    form->addRow(tr("IO 输出极性"),pnp);
    auto* poll=new QCheckBox;
    poll->setProperty("commSwitch",true);
    poll->setAccessibleName(tr("轮询 IO 输入"));
    poll->setChecked(settings.poll);
    form->addRow(tr("轮询 IO 输入"),poll);
    auto* interval=number(int(settings.poll_us),60'000'000,1);form->addRow(tr("输入轮询间隔（µs）"),interval);
    auto* tabs=make_workspace_tab_widget(&dialog);layout->addWidget(tabs);
    auto* io=new QTableWidget(16,6);tabs->addTab(io,tr("IO 输出"));
    io->setHorizontalHeaderLabels({tr("条件"),tr("判定来源模块"),tr("有效电平"),tr("延时 ms"),tr("持续 ms"),tr("最小间隔 ms")});
    auto* lights=new QTableWidget(16,4);tabs->addTab(lights,tr("光源"));
    lights->setHorizontalHeaderLabels({tr("亮度"),tr("平时状态"),tr("触发沿"),tr("持续 ms")});
    for(auto* table:{io,lights}) {
        table->horizontalHeader()->setSectionResizeMode(QHeaderView::Stretch);
        table->horizontalHeader()->setMinimumSectionSize(85);
        table->verticalHeader()->setDefaultSectionSize(36);
        table->setSelectionBehavior(QAbstractItemView::SelectRows);
    }
    io->horizontalHeader()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
    std::vector<ChannelFields> rows;
    for(int i=0;i<16;++i){
        const auto c=std::size_t(i)<settings.channels.size()?settings.channels[i]:ControllerChannel{};
        io->setVerticalHeaderItem(i,new QTableWidgetItem(tr("IO%1").arg(i+1)));
        lights->setVerticalHeaderItem(i,new QTableWidgetItem(tr("光源 %1").arg(i+1)));
        auto* source=controller_sources(draft,c.source_node);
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
    auto* issues=new QLabel;issues->setWordWrap(true);issues->setObjectName("endpointError");layout->addWidget(issues);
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
    auto* buttons=new QDialogButtonBox(QDialogButtonBox::Ok|QDialogButtonBox::Cancel);
    buttons->button(QDialogButtonBox::Ok)->setText(tr("确定"));
    buttons->button(QDialogButtonBox::Cancel)->setText(tr("取消"));
    add_communication_footer(*outer,buttons);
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
            if (communication_prompt(&dialog, tr("确认型号及通道"), summary) != CommunicationAnswer::Accept) return;
        }
        settings=std::move(result);dialog.accept();
    });
    refresh();dialog.resize(840,612);return dialog.exec()==QDialog::Accepted;
}
void show_controller_console(QWidget* parent,std::shared_ptr<SimulatedController> controller)
{
    QDialog dialog(parent);
    dialog.setObjectName("controllerConsole");
    auto* outer = new QVBoxLayout(&dialog);
    outer->setContentsMargins(0, 0, 0, 0);
    outer->setSpacing(0);
    add_communication_title(dialog, *outer, tr("模拟控制器 · 输入与输出"));
    auto* layout = new QVBoxLayout;
    layout->setContentsMargins(21, 17, 21, 17);
    layout->setSpacing(10);
    outer->addLayout(layout, 1);
    auto* state=new QLabel;state->setProperty("commHeading",true);layout->addWidget(state);
    auto* input_grid=new QGridLayout;layout->addLayout(input_grid);
    std::vector<QCheckBox*> inputs;
    for(unsigned i=1;i<=controller->settings().input_count;++i){
        auto* bit=new QCheckBox;input_grid->addWidget(bit,(i-1)/4,(i-1)%4);inputs.push_back(bit);
        bit->setStyleSheet("QCheckBox {min-height:26px; padding:0 8px;} QCheckBox:checked {color:#176d42; background:#e0f4e8;}");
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
    log->horizontalHeader()->setSectionResizeMode(QHeaderView::Stretch);
    log->verticalHeader()->hide();
    log->verticalHeader()->setDefaultSectionSize(30);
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
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Close);
    buttons->button(QDialogButtonBox::Close)->setText(tr("关闭"));
    add_communication_footer(*outer, buttons);
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    dialog.resize(680,460);dialog.exec();
}
}
