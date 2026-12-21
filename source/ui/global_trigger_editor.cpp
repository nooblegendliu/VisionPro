#include "global_trigger_editor.hpp"
#include "communication_workspace.hpp"
#include "prototype_icons.hpp"
#include "control_scene.hpp"
#include "run_controller.hpp"
#include <visionpro/core/communication_adapter.hpp>
#include <visionpro/core/id_factory.hpp>
#include <visionpro/infrastructure/communication_event_validation.hpp>
#include <QCheckBox>
#include <QComboBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFileDialog>
#include <QFormLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QPushButton>
#include <QSignalBlocker>
#include <QScreen>
#include <QTabBar>
#include <QTableWidget>
#include <QVBoxLayout>
#include <algorithm>

namespace visionpro::ui
{
namespace
{
using namespace core;
using namespace workflow;
QString q(const std::string &value)
{
    return QString::fromStdString(value);
}
bool is_trigger_device(const ResourceDefinition &resource)
{
    const auto *device = std::get_if<DeviceResource>(&resource.location);
    return device && (is_byte_communication_adapter(device->adapter.text()) ||
                      is_plc_communication_adapter(device->adapter.text()));
}
QString label(const Solution &s, const CommunicationEventTarget &t)
{
    const auto *flow = find_workflow(s, t.workflow);
    if (!flow)
        return QObject::tr("已移除的流程");
    if (!t.node)
        return q(flow->name);
    const auto *node = find_node(*flow, *t.node);
    return q(flow->name) + QStringLiteral(" / ") + (node ? q(node->name) : QObject::tr("已移除的模块")) +
           (t.reset_state ? QObject::tr(" · 重置状态") : QString{});
}
std::optional<CommunicationEventTarget> choose_target(QWidget *parent, const ControlGraphModel &model,
                                                      const std::variant<TcpFrameEvent, PlcPollEvent> &event_source,
                                                      const CommunicationEventTarget *prior)
{
    QDialog dialog(parent);
    auto* frame = new QVBoxLayout(&dialog);
    frame->setSpacing(0);
    frame->setContentsMargins(0, 0, 0, 0);
    add_communication_title(dialog, *frame, QObject::tr("配置触发目标和本次输入"));
    auto* layout = new QFormLayout;
    layout->setContentsMargins(21, 17, 21, 17);
    layout->setHorizontalSpacing(16);
    layout->setVerticalSpacing(9);
    frame->addLayout(layout, 1);
    auto *flow_box = new QComboBox(&dialog);
    auto *target_box = new QComboBox(&dialog);
    auto *action = new QComboBox(&dialog);
    action->addItem(QObject::tr("运行"));
    action->addItem(QObject::tr("重置模块状态"));
    layout->addRow(QObject::tr("流程"), flow_box);
    layout->addRow(QObject::tr("目标"), target_box);
    layout->addRow(QObject::tr("动作"), action);
    auto *table = new QTableWidget(0, 2, &dialog);
    table->setObjectName("triggerInputTable");
    table->verticalHeader()->setDefaultSectionSize(36);
    table->setHorizontalHeaderLabels({QObject::tr("本次输入"), QObject::tr("取值来源")});
    table->horizontalHeader()->setSectionResizeMode(QHeaderView::Stretch);
    layout->addRow(table);
    const auto &flows = model.draft().workflows;
    const auto *tcp = std::get_if<TcpFrameEvent>(&event_source);
    const auto *fields =
        tcp ? (tcp->parser ? &tcp->parser->columns : nullptr) : &std::get<PlcPollEvent>(event_source).columns;
    const auto schema = [&]() -> const std::vector<InputDescriptor> * {
        if (flow_box->currentIndex() < 0 || target_box->currentIndex() < 0)
            return nullptr;
        const auto &flow = flows[flow_box->currentIndex()];
        if (target_box->currentIndex() == 0)
            return &flow.interface.inputs;
        const auto &node = flow.nodes[target_box->currentData().toInt()];
        if (const auto *group = std::get_if<GroupConfiguration>(&node.configuration))
            return &group->interface.inputs;
        const auto *desc = model.tool_registry().find_descriptor(std::get<ToolConfiguration>(node.configuration).type);
        return desc ? &desc->inputs : nullptr;
    };
    const auto resettable = [&] {
        if (flow_box->currentIndex() < 0 || target_box->currentIndex() <= 0)
            return false;
        const auto &n = flows[flow_box->currentIndex()].nodes[target_box->currentData().toInt()];
        return supports_explicit_reset(n, model.tool_registry());
    };
    auto fill_inputs = [&] {
        table->setRowCount(0);
        const bool allow_reset = resettable();
        if (!allow_reset)
            action->setCurrentIndex(0);
        action->setEnabled(allow_reset);
        const auto *inputs = schema();
        if (!inputs || action->currentIndex() != 0)
            return;
        for (const auto &input : *inputs)
        {
            const auto row = table->rowCount();
            table->insertRow(row);
            auto *name = new QTableWidgetItem(q(input.display_name));
            name->setFlags(name->flags() & ~Qt::ItemIsEditable);
            table->setItem(row, 0, name);
            auto *source = new QComboBox(table);
            source->addItem(QObject::tr("使用配置值"), -2);
            if (!fields || fields->empty())
            {
                if (input.type == (tcp ? DataType::binary() : DataType::integer()))
                    source->addItem(QObject::tr("收到的正文或寄存器值"), -1);
            }
            else
            {
                for (std::size_t i = 0; i < fields->size(); ++i)
                {
                    const auto &field = (*fields)[i];
                    if (input.type == event_column_type(field.type))
                        source->addItem(q(field.name), static_cast<int>(i));
                }
            }
            if (prior)
            {
                if (prior->input == input.id)
                    source->setCurrentIndex(source->findData(-1));
                else if (fields)
                    for (const auto &map : prior->fields)
                        if (map.input == input.id)
                        {
                            auto field = std::ranges::find(*fields, map.field, &EventColumn::id);
                            if (field != fields->end())
                                source->setCurrentIndex(source->findData(static_cast<int>(field - fields->begin())));
                        }
            }
            table->setCellWidget(row, 1, source);
        }
    };
    auto fill_nodes = [&] {
        QSignalBlocker blocked(target_box);
        target_box->clear();
        target_box->addItem(QObject::tr("整条流程"), -1);
        if (flow_box->currentIndex() >= 0)
        {
            const auto &flow = flows[flow_box->currentIndex()];
            for (std::size_t i = 0; i < flow.nodes.size(); ++i)
            {
                const auto &node = flow.nodes[i];
                const auto *group = std::get_if<GroupConfiguration>(&node.configuration);
                if (!node.enabled || (group && group->loop))
                    continue;
                target_box->addItem(q(node.name), static_cast<int>(i));
                if (prior && prior->workflow == flow.id && prior->node == node.id)
                    target_box->setCurrentIndex(target_box->count() - 1);
            }
        }
        if (prior && prior->reset_state && resettable())
            action->setCurrentIndex(1);
        fill_inputs();
    };
    for (const auto &flow : flows)
    {
        flow_box->addItem(q(flow.name));
        if (prior && prior->workflow == flow.id)
            flow_box->setCurrentIndex(flow_box->count() - 1);
    }
    QObject::connect(flow_box, &QComboBox::currentIndexChanged, &dialog, fill_nodes);
    QObject::connect(target_box, &QComboBox::currentIndexChanged, &dialog, fill_inputs);
    QObject::connect(action, &QComboBox::currentIndexChanged, &dialog, fill_inputs);
    fill_nodes();
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
    buttons->button(QDialogButtonBox::Ok)->setText(QObject::tr("确定"));
    buttons->button(QDialogButtonBox::Cancel)->setText(QObject::tr("取消"));
    auto *warning = new QLabel(&dialog);
    warning->setProperty("commError", true);
    layout->addRow(warning);
    add_communication_footer(*frame, buttons);
    dialog.resize(610, 440);
    QObject::connect(buttons, &QDialogButtonBox::accepted, &dialog, [&] {
        int raw_inputs{};
        for (int i = 0; i < table->rowCount(); ++i)
        {
            if (static_cast<QComboBox *>(table->cellWidget(i, 1))->currentData().toInt() == -1)
                ++raw_inputs;
        }
        if (raw_inputs > 1)
        {
            warning->setText(QObject::tr("整条原文只可绑定给一个输入。"));
            return;
        }
        dialog.accept();
    });
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    if (dialog.exec() != QDialog::Accepted || flow_box->currentIndex() < 0)
        return {};
    const auto &flow = flows[flow_box->currentIndex()];
    CommunicationEventTarget target{flow.id};
    if (target_box->currentIndex() > 0)
        target.node = flow.nodes[target_box->currentData().toInt()].id;
    target.reset_state = action->currentIndex() == 1;
    if (const auto *inputs = schema(); inputs && !target.reset_state)
    {
        for (int row = 0; row < table->rowCount(); ++row)
        {
            auto *source = static_cast<QComboBox *>(table->cellWidget(row, 1));
            const int index = source->currentData().toInt();
            if (index == -1)
                target.input = inputs->at(row).id;
            else if (index >= 0 && fields)
                target.fields.push_back({fields->at(index).id, inputs->at(row).id});
        }
    }
    return target;
}

std::optional<CommunicationEventRule> edit_binding(QWidget *parent, const ControlGraphModel &model,
                                                   const CommunicationEventRule *prior)
{
    QDialog d(parent);
    auto* shell = new QVBoxLayout(&d);
    shell->setSpacing(0);
    shell->setContentsMargins(0, 0, 0, 0);
    add_communication_title(d, *shell, QObject::tr("全局触发配置"));
    auto* form = new QFormLayout;
    form->setContentsMargins(21, 17, 21, 17);
    form->setHorizontalSpacing(16);
    form->setVerticalSpacing(9);
    shell->addLayout(form, 1);
    const auto *frame = prior ? std::get_if<TcpFrameEvent>(&prior->source) : nullptr;
    const bool raw = !prior || (frame && frame->uploaded);
    auto *name = new QLineEdit(prior ? q(prior->name) : QObject::tr("字符串触发"), &d);
    form->addRow(raw ? QObject::tr("触发名称") : QObject::tr("来源接收事件"), name);
    name->setReadOnly(!raw);
    auto *dev = new QComboBox(&d);
    std::vector<ResourceId> devices;
    auto *mode = new QComboBox(&d);
    auto *text = new QLineEdit(&d);
    if (raw)
    {
        for (const auto &r : model.draft().resources)
        {
            if (!is_trigger_device(r))
                continue;
            const auto &device = std::get<DeviceResource>(r.location);
            devices.push_back(r.id);
            const auto parsed=infrastructure::communication_endpoint(r);
            const auto* endpoint=std::get_if<infrastructure::CommunicationEndpoint>(&parsed);
            QString status;
            if(endpoint && is_plc_communication_adapter(device.adapter.text())) {
                const auto count=endpoint->addresses?std::ranges::count(*endpoint->addresses,true,&infrastructure::PlcAddressItem::upload):0;
                status=QObject::tr(" · %1 个地址上传").arg(count);
            } else if(endpoint) {
                status=endpoint->transport.upload?QObject::tr(" · 上传已开"):QObject::tr(" · 上传已关");
            }
            dev->addItem(q(r.name)+status);
            if (prior && prior->device == r.id)
                dev->setCurrentIndex(dev->count() - 1);
        }
        form->addRow(QObject::tr("上传来源设备"), dev);
        mode->addItems({QObject::tr("完全匹配"), QObject::tr("包含"), QObject::tr("收到即触发")});
        mode->setCurrentIndex(frame ? static_cast<int>(*frame->uploaded) : 0);
        if (frame && frame->equals)
            text->setText(
                QString::fromUtf8(reinterpret_cast<const char *>(frame->equals->data()), frame->equals->size()));
        form->addRow(QObject::tr("字符串条件"), mode);
        form->addRow(QObject::tr("匹配内容"), text);
        const auto visible = [&] { form->setRowVisible(text, mode->currentIndex() != 2); };
        QObject::connect(mode, &QComboBox::currentIndexChanged, &d, visible);
        visible();
    }
    else
    {
        dev->hide();
        mode->hide();
        text->hide();
    }
    auto *enabled = new QCheckBox(QObject::tr("启用"), &d);
    enabled->setChecked(!prior || prior->enabled);
    if (raw)
        form->addRow(enabled);
    else
        enabled->hide();
    auto *all = new QCheckBox(QObject::tr("运行所有已启用流程"), &d);
    all->setChecked(prior && prior->all_workflows);
    form->addRow(all);
    auto *list = new QListWidget(&d);
    list->setObjectName("triggerTargets");
    form->addRow(QObject::tr("指定目标"), list);
    auto targets = prior ? prior->targets : std::vector<CommunicationEventTarget>{};
    auto redraw = [&] {
        list->clear();
        for (const auto &target : targets)
            list->addItem(label(model.draft(), target));
    };
    redraw();
    auto *ops = new QHBoxLayout;
    ops->setSpacing(8);
    auto *add = new QPushButton(QObject::tr("添加目标"), &d);
    auto *edit = new QPushButton(QObject::tr("编辑输入和动作"), &d);
    auto *remove = new QPushButton(QObject::tr("删除目标"), &d);
    ops->addWidget(add);
    ops->addWidget(edit);
    ops->addWidget(remove);
    form->addRow(ops);
    auto edit_target = [&](bool existing) {
        if ((raw && dev->currentIndex() < 0) || (existing && list->currentRow() < 0))
            return;
        const int row = list->currentRow();
        const auto target =
            choose_target(&d, model, prior ? prior->source : decltype(CommunicationEventRule::source){TcpFrameEvent{}},
                          existing ? &targets[row] : nullptr);
        if (!target)
            return;
        if (existing)
            targets[row] = *target;
        else
            targets.push_back(*target);
        redraw();
    };
    QObject::connect(add, &QPushButton::clicked, &d, [&] { edit_target(false); });
    QObject::connect(edit, &QPushButton::clicked, &d, [&] { edit_target(true); });
    QObject::connect(remove, &QPushButton::clicked, &d, [&] {
        int row = list->currentRow();
        if (row >= 0)
        {
            targets.erase(targets.begin() + row);
            redraw();
        }
    });
    auto *path = new QLineEdit(prior && prior->switch_solution ? q(*prior->switch_solution) : QString{}, &d);
    auto *browse = new QPushButton(QObject::tr("选择方案"), &d);
    auto *file = new QHBoxLayout;
    file->setSpacing(8);
    file->addWidget(path);
    file->addWidget(browse);
    form->addRow(QObject::tr("切换至方案"), file);
    QObject::connect(browse, &QPushButton::clicked, &d, [&] {
        const auto chosen = QFileDialog::getOpenFileName(&d, QObject::tr("选择目标方案"), {},
                                                         QStringLiteral("VisionPro (solution.json)"));
        if (!chosen.isEmpty())
            path->setText(chosen);
    });
    auto *warning = new QLabel(&d);
    warning->setProperty("commError", true);
    warning->setWordWrap(true);
    form->addRow(warning);
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &d);
    buttons->button(QDialogButtonBox::Ok)->setText(QObject::tr("确定"));
    buttons->button(QDialogButtonBox::Cancel)->setText(QObject::tr("取消"));
    add_communication_footer(*shell, buttons);
    d.resize(580, raw ? 565 : 435);
    std::optional<CommunicationEventRule> result;
    QObject::connect(buttons, &QDialogButtonBox::accepted, &d, [&] {
        if (raw && (name->text().trimmed().isEmpty() || dev->currentIndex() < 0))
        {
            warning->setText(QObject::tr("请选择来源设备并填写名称。"));
            return;
        }
        auto generated = prior ? Result<CommunicationEventId>(prior->id) : IdFactory::generate<CommunicationEventId>();
        if (auto *e = std::get_if<Diagnostic>(&generated))
        {
            warning->setText(q(e->message));
            return;
        }
        auto rule = prior ? *prior
                          : CommunicationEventRule{std::get<CommunicationEventId>(generated),
                                                   {},
                                                   true,
                                                   devices[dev->currentIndex()],
                                                   TcpFrameEvent{}};
        if (raw)
        {
            rule.name = name->text().trimmed().toStdString();
            rule.device = devices[dev->currentIndex()];
            rule.enabled = enabled->isChecked();
            TcpFrameEvent source;
            source.uploaded = static_cast<TcpFrameEvent::StringMatch>(mode->currentIndex());
            if (*source.uploaded != TcpFrameEvent::StringMatch::Any)
            {
                const auto chars = text->text().toUtf8();
                if (chars.isEmpty())
                {
                    warning->setText(QObject::tr("请输入要匹配的字符串。"));
                    return;
                }
                source.equals.emplace(chars.begin(), chars.end());
            }
            rule.source = std::move(source);
        }
        rule.targets = targets;
        rule.all_workflows = all->isChecked();
        rule.switch_solution.reset();
        if (!path->text().trimmed().isEmpty())
            rule.switch_solution = path->text().trimmed().toStdString();
        auto checked = infrastructure::validate_communication_event(model.draft(), rule);
        if (auto *e = std::get_if<Diagnostic>(&checked))
        {
            warning->setText(q(e->message));
            return;
        }
        result = std::move(rule);
        d.accept();
    });
    QObject::connect(buttons, &QDialogButtonBox::rejected, &d, &QDialog::reject);
    d.exec();
    return result;
}
} // namespace
void edit_global_triggers(QWidget *parent, ControlGraphModel &model, ControlScene &scene, RunController &controller,
                          bool editable, std::optional<core::CommunicationEventId> selected)
{
    QDialog dialog(parent);
    dialog.setObjectName("globalTriggerDialog");
    auto *layout = new QVBoxLayout(&dialog);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);
    add_communication_title(dialog, *layout, QObject::tr("全局触发"));
    auto* tabs = new QTabBar(&dialog);
    tabs->setObjectName("globalTriggerTabs");
    tabs->setExpanding(false);
    tabs->setDrawBase(false);
    tabs->addTab(QObject::tr("事件触发"));
    tabs->addTab(QObject::tr("字符串触发"));
    layout->addWidget(tabs);
    const auto is_string = [](const CommunicationEventRule& r) {
        const auto* tcp = std::get_if<TcpFrameEvent>(&r.source);
        return tcp && tcp->uploaded;
    };
    const auto& initial = model.draft().communication_events;
    const auto first = std::ranges::find_if(initial, [&](const auto& r) { return r.id == selected; });
    if (first != initial.end() ? is_string(*first) : !initial.empty() && std::ranges::all_of(initial, is_string))
        tabs->setCurrentIndex(1);
    auto *hint = new QLabel(&dialog);
    hint->setWordWrap(true);
    hint->setProperty("commMuted", true);
    auto *table = new QTableWidget(0, 7, &dialog);
    table->setObjectName("globalTriggerList");
    table->setAccessibleName(QObject::tr("全局触发来源与目标"));
    table->setStyleSheet(QStringLiteral(R"(
        QTableWidget#globalTriggerList { border:0; background:#f1f2f4; padding:9px 16px; outline:0; }
        #globalTriggerList QHeaderView::section { background:#f1f2f4; border:0; font-weight:600; padding:7px; }
        #globalTriggerList::item { padding:4px 7px; }
    )"));
    table->setShowGrid(false);
    table->horizontalHeader()->setDefaultAlignment(Qt::AlignLeft | Qt::AlignVCenter);
    table->horizontalHeader()->setSectionResizeMode(QHeaderView::Stretch);
    table->horizontalHeader()->setSectionResizeMode(0, QHeaderView::ResizeToContents);
    table->horizontalHeader()->setSectionResizeMode(6, QHeaderView::ResizeToContents);
    table->verticalHeader()->setDefaultSectionSize(36);
    table->verticalHeader()->hide();
    table->setSelectionBehavior(QAbstractItemView::SelectRows);
    table->setSelectionMode(QAbstractItemView::SingleSelection);
    table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    layout->addWidget(table, 1);
    auto *bar = new QDialogButtonBox(QDialogButtonBox::Close, &dialog);
    bar->button(QDialogButtonBox::Close)->setText(QObject::tr("关闭"));
    auto *add = bar->addButton(QObject::tr("新建字符串触发"), QDialogButtonBox::ActionRole);
    add->setIcon(prototype_icon("Plus", QColor("#58616c")));
    auto *edit = bar->addButton(QObject::tr("配置所选触发"), QDialogButtonBox::ActionRole);
    auto *remove = bar->addButton(QObject::tr("移除字符串触发"), QDialogButtonBox::ActionRole);
    add->setObjectName("addStringTrigger");
    edit->setObjectName("editGlobalTrigger");
    remove->setObjectName("removeStringTrigger");
    const bool has_device = std::ranges::any_of(model.draft().resources, is_trigger_device);
    add->setEnabled(editable && has_device);
    const auto update_actions = [&] {
        const int row = table->currentRow();
        const auto &rules = model.draft().communication_events;
        const bool valid = row >= 0 && static_cast<std::size_t>(row) < rules.size() && !table->isRowHidden(row);
        const auto *source = valid ? std::get_if<TcpFrameEvent>(&rules[row].source) : nullptr;
        edit->setEnabled(editable && valid);
        remove->setEnabled(editable && source && source->uploaded);
    };
    QObject::connect(table, &QTableWidget::currentCellChanged, &dialog, update_actions);
    const auto update_hint = [&] {
        if (!editable)
            hint->setText(QObject::tr("当前方案只读。可查看通信设备与执行目标的关联。"));
        else if (!has_device)
            hint->setText(QObject::tr("请先在「通信管理」中添加设备，再配置接收事件或字符串触发。"));
        else if (controller.communication_events_running())
            hint->setText(QObject::tr("通信监听中。当前修改将在下次启动监听时生效。"));
        else if (tabs->currentIndex() == 1)
            hint->setText(QObject::tr("字符串触发依赖设备的“数据上传”。完全匹配要求收到的整条字符串与触发字符相同。"));
        else
            hint->setText(QObject::tr("双击接收事件配置执行目标和输入参数。在「通信管理 → 接收事件」中添加事件或启动监听。"));
    };
    update_hint();
    QObject::connect(&controller, &RunController::changed, &dialog, update_hint);
    auto refresh = [&] {
        const QSignalBlocker guard(table);
        table->setRowCount(0);
        const bool strings = tabs->currentIndex() == 1;
        add->setVisible(strings);
        remove->setVisible(strings);
        table->setHorizontalHeaderLabels({QObject::tr("序号"), strings ? QObject::tr("触发字符") : QObject::tr("触发事件"),
            QObject::tr("匹配模式"), QObject::tr("触发命令类型"), QObject::tr("触发配置"), QObject::tr("设备"), QObject::tr("启用")});
        table->setColumnHidden(2, !strings);
        int visible = 0;
        int preferred = -1;
        for (const auto &r : model.draft().communication_events)
        {
            int row = table->rowCount();
            table->insertRow(row);
            // Keep table indices aligned with the draft, including the other tab's rules.
            table->setRowHidden(row, is_string(r) != strings);
            if (table->isRowHidden(row)) continue;
            if (preferred < 0 || selected == r.id) preferred = row;
            const auto *text = std::get_if<TcpFrameEvent>(&r.source);
            const auto &devices = model.draft().resources;
            const auto device = std::ranges::find(devices, r.device, &ResourceDefinition::id);
            const auto cell = [&](int column, const QString &value) {
                auto *item = new QTableWidgetItem(value);
                item->setToolTip(value);
                table->setItem(row, column, item);
            };
            cell(0, QString::number(++visible));
            cell(5, device != devices.end() ? q(device->name) : QObject::tr("设备已移除"));
            cell(6, r.enabled ? QObject::tr("是") : QObject::tr("否"));
            if (strings) {
                cell(1, text->equals ? QString::fromUtf8(reinterpret_cast<const char*>(text->equals->data()),
                    text->equals->size()) : QStringLiteral("—"));
                table->item(row, 1)->setToolTip(q(r.name) + "\n" + table->item(row, 1)->text());
                cell(2, *text->uploaded == TcpFrameEvent::StringMatch::Exact ? QObject::tr("完全匹配") :
                    *text->uploaded == TcpFrameEvent::StringMatch::Contains ? QObject::tr("部分匹配") : QObject::tr("不匹配"));
            } else cell(1, q(r.name));
            QStringList names;
            if (r.all_workflows)
                names << QObject::tr("所有启用流程");
            for (const auto &t : r.targets)
                names << label(model.draft(), t);
            if (r.switch_solution)
                names << q(*r.switch_solution);
            QStringList commands;
            if (r.all_workflows) commands << QObject::tr("执行流程");
            for (const auto& target : r.targets) {
                const auto command = target.reset_state ? QObject::tr("重置模块状态")
                    : target.node ? QObject::tr("执行模块") : QObject::tr("执行流程");
                if (!commands.contains(command)) commands << command;
            }
            if (r.switch_solution) commands << QObject::tr("切换方案");
            if (commands.isEmpty()) commands << (r.reply ? QObject::tr("仅回复") : QObject::tr("仅观察"));
            cell(3, commands.join(QStringLiteral("、")));
            cell(4, names.isEmpty() ? QStringLiteral("—") : names.join(QStringLiteral("、")));
        }
        if (preferred >= 0) table->setCurrentCell(preferred, 0);
        update_actions();
        update_hint();
    };
    QObject::connect(tabs, &QTabBar::currentChanged, &dialog, refresh);
    refresh();
    auto change = [&](bool create) {
        const int row = table->currentRow();
        if (!create && row < 0)
            return;
        const auto out = edit_binding(&dialog, model, create ? nullptr : &model.draft().communication_events[row]);
        if (!out)
            return;
        if (scene.edit_draft(QObject::tr("编辑全局触发"), [&](Solution &s) -> Result<std::monostate> {
            const auto it = std::ranges::find(s.communication_events, out->id, &CommunicationEventRule::id);
            if (it == s.communication_events.end())
                s.communication_events.push_back(*out);
            else
                *it = *out;
            return std::monostate{};
        }))
            selected = out->id;
        refresh();
    };
    QObject::connect(add, &QPushButton::clicked, &dialog, [&] { change(true); });
    QObject::connect(edit, &QPushButton::clicked, &dialog, [&] { change(false); });
    QObject::connect(table, &QTableWidget::cellDoubleClicked, edit, &QPushButton::click);
    QObject::connect(remove, &QPushButton::clicked, &dialog, [&] {
        const int row = table->currentRow();
        if (row < 0)
            return;
        auto r = model.draft().communication_events[row];
        const auto *tcp = std::get_if<TcpFrameEvent>(&r.source);
        if (!tcp || !tcp->uploaded)
            return;
        scene.edit_draft(QObject::tr("移除字符串触发"), [&](Solution &s) -> Result<std::monostate> {
            std::erase_if(s.communication_events, [&](const auto &x) { return x.id == r.id; });
            return std::monostate{};
        });
        refresh();
    });
    QObject::connect(bar, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    hint->setContentsMargins(14, 4, 14, 4);
    layout->addWidget(hint);
    add_communication_footer(*layout, bar);
    dialog.resize(QSize(1120, 500).boundedTo(dialog.screen()->availableGeometry().size() - QSize(48, 48)));
    dialog.exec();
}
} // namespace visionpro::ui
