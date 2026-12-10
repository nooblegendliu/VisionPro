#include "global_trigger_editor.hpp"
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
    dialog.setWindowTitle(QObject::tr("配置触发目标和本次输入"));
    auto *layout = new QFormLayout(&dialog);
    auto *flow_box = new QComboBox(&dialog);
    auto *target_box = new QComboBox(&dialog);
    auto *action = new QComboBox(&dialog);
    action->addItem(QObject::tr("运行"));
    action->addItem(QObject::tr("重置模块状态"));
    layout->addRow(QObject::tr("流程"), flow_box);
    layout->addRow(QObject::tr("目标"), target_box);
    layout->addRow(QObject::tr("动作"), action);
    auto *table = new QTableWidget(0, 2, &dialog);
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
    layout->addRow(buttons);
    auto *warning = new QLabel(&dialog);
    layout->addRow(warning);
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
    d.setWindowTitle(QObject::tr("全局触发配置"));
    auto *form = new QFormLayout(&d);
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
            const auto *device = std::get_if<DeviceResource>(&r.location);
            if (!device || (!is_byte_communication_adapter(device->adapter.text()) &&
                            !is_plc_communication_adapter(device->adapter.text())))
                continue;
            devices.push_back(r.id);
            const auto parsed=infrastructure::communication_endpoint(r);
            const auto* endpoint=std::get_if<infrastructure::CommunicationEndpoint>(&parsed);
            QString status;
            if(endpoint && is_plc_communication_adapter(device->adapter.text())) {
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
    form->addRow(QObject::tr("指定目标"), list);
    auto targets = prior ? prior->targets : std::vector<CommunicationEventTarget>{};
    auto redraw = [&] {
        list->clear();
        for (const auto &target : targets)
            list->addItem(label(model.draft(), target));
    };
    redraw();
    auto *ops = new QHBoxLayout;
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
    warning->setWordWrap(true);
    form->addRow(warning);
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &d);
    form->addRow(buttons);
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
void edit_global_triggers(QWidget *parent, ControlGraphModel &model, ControlScene &scene, RunController &,
                          bool editable, std::optional<core::CommunicationEventId> selected)
{
    QDialog dialog(parent);
    dialog.setWindowTitle(QObject::tr("全局触发"));
    dialog.setObjectName("globalTriggerDialog");
    auto *layout = new QVBoxLayout(&dialog);
    auto *table = new QTableWidget(0, 2, &dialog);
    table->setHorizontalHeaderLabels({QObject::tr("来源"), QObject::tr("执行目标")});
    table->horizontalHeader()->setSectionResizeMode(QHeaderView::Stretch);
    table->setSelectionBehavior(QAbstractItemView::SelectRows);
    table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    layout->addWidget(table);
    auto refresh = [&] {
        table->setRowCount(0);
        for (const auto &r : model.draft().communication_events)
        {
            int row = table->rowCount();
            table->insertRow(row);
            const auto *text = std::get_if<TcpFrameEvent>(&r.source);
            table->setItem(
                row, 0,
                new QTableWidgetItem((text && text->uploaded ? QObject::tr("字符串 · ") : QObject::tr("事件 · ")) +
                                     q(r.name)));
            QStringList names;
            if (r.all_workflows)
                names << QObject::tr("所有启用流程");
            for (const auto &t : r.targets)
                names << label(model.draft(), t);
            if (r.switch_solution)
                names << q(*r.switch_solution);
            if(names.empty()) names << (r.reply ? QObject::tr("仅回复") : QObject::tr("仅观察"));
            table->setItem(row, 1, new QTableWidgetItem(names.join(QStringLiteral("、"))));
            if (selected == r.id)
                table->setCurrentCell(row, 0);
        }
    };
    refresh();
    auto *bar = new QDialogButtonBox(QDialogButtonBox::Close, &dialog);
    auto *add = bar->addButton(QObject::tr("新建字符串触发"), QDialogButtonBox::ActionRole);
    auto *edit = bar->addButton(QObject::tr("配置所选触发"), QDialogButtonBox::ActionRole);
    auto *remove = bar->addButton(QObject::tr("移除字符串触发"), QDialogButtonBox::ActionRole);
    for (auto *b : {add, edit, remove})
        b->setEnabled(editable);
    auto change = [&](bool create) {
        const int row = table->currentRow();
        if (!create && row < 0)
            return;
        const auto out = edit_binding(&dialog, model, create ? nullptr : &model.draft().communication_events[row]);
        if (!out)
            return;
        scene.edit_draft(QObject::tr("编辑全局触发"), [&](Solution &s) -> Result<std::monostate> {
            const auto it = std::ranges::find(s.communication_events, out->id, &CommunicationEventRule::id);
            if (it == s.communication_events.end())
                s.communication_events.push_back(*out);
            else
                *it = *out;
            return std::monostate{};
        });
        refresh();
    };
    QObject::connect(add, &QPushButton::clicked, &dialog, [&] { change(true); });
    QObject::connect(edit, &QPushButton::clicked, &dialog, [&] { change(false); });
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
    layout->addWidget(bar);
    dialog.resize(700, 430);
    dialog.exec();
}
} // namespace visionpro::ui
