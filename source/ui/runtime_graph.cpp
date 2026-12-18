#include "editor_window.hpp"
#include "control_scene.hpp"
#include "data_type_text.hpp"
#include "run_controller.hpp"
#include "run_image.hpp"
#include "run_panel.hpp"

#include <QComboBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QGridLayout>
#include <QLabel>
#include <QListWidget>
#include <QPushButton>
#include <QSignalBlocker>
#include <QVBoxLayout>

#include <algorithm>

namespace visionpro::ui {

void EditorWindow::show_solution_graph()
{
    using namespace workflow;
    if (!writable() || busy_ || !run_controller_->can_design_runtime()) {
        show_status(tr("请先停止运行，再设置方案入口。"));
        return;
    }
    const auto source = draft();
    const auto generation = workspace_image_selection_->edit_generation;
    auto graph = source.graph.value_or(SolutionGraph{});
    QDialog dialog(this);
    dialog.setObjectName(QStringLiteral("solutionGraphDialog"));
    dialog.setWindowTitle(tr("方案入口与映射"));
    dialog.resize(920, 620);
    auto* layout = new QVBoxLayout(&dialog);
    layout->addWidget(new QLabel(tr("勾选方案入口。控制连接决定执行顺序，数据映射只传递已执行流程的公开输出。"), &dialog));
    auto* entries = new QListWidget(&dialog);
    entries->setObjectName(QStringLiteral("solutionEntries"));
    entries->setAccessibleName(tr("方案入口"));
    layout->addWidget(entries);
    auto* selectors = new QGridLayout;
    layout->addLayout(selectors);
    auto* from = new QComboBox(&dialog);
    auto* to = new QComboBox(&dialog);
    auto* outlet = new QComboBox(&dialog);
    auto* output = new QComboBox(&dialog);
    auto* input = new QComboBox(&dialog);
    const auto combo = [&](QComboBox* field, const QString& label, int row, int column) {
        field->setAccessibleName(label);
        field->setMinimumContentsLength(14);
        field->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
        selectors->addWidget(new QLabel(label, &dialog), row, column);
        selectors->addWidget(field, row, column + 1);
    };
    combo(from, tr("前序流程"), 0, 0);
    combo(to, tr("后续流程"), 0, 2);
    combo(outlet, tr("控制出口"), 1, 0);
    combo(output, tr("公开输出"), 2, 0);
    combo(input, tr("公开输入"), 2, 2);
    for (const auto& flow : source.workflows) {
        const auto title = QString::fromStdString(flow.name);
        auto* item = new QListWidgetItem(flow.enabled ? title : tr("%1（已禁用）").arg(title), entries);
        item->setCheckState(std::ranges::find(graph.entries, flow.id) != graph.entries.end() ? Qt::Checked : Qt::Unchecked);
        item->setToolTip(QString::fromStdString(flow.id.to_string()));
        from->addItem(title);
        to->addItem(title);
    }
    if (source.workflows.size() > 1) { to->setCurrentIndex(1); }
    auto* connect_flows = new QPushButton(tr("添加控制连接"), &dialog);
    auto* bind = new QPushButton(tr("添加映射"), &dialog);
    selectors->addWidget(connect_flows, 1, 4);
    selectors->addWidget(bind, 2, 4);
    auto* mapping_hint = new QLabel(&dialog);
    mapping_hint->setObjectName(QStringLiteral("solutionMappingHint"));
    mapping_hint->setTextFormat(Qt::PlainText);
    mapping_hint->setWordWrap(true);
    layout->addWidget(mapping_hint);
    auto* columns = new QGridLayout;
    layout->addLayout(columns, 2);
    const auto make_list = [&](int column, const QString& name, const QString& title, const QString& action) {
        auto* list = new QListWidget(&dialog);
        list->setObjectName(name);
        list->setAccessibleName(title);
        auto* remove = new QPushButton(action, &dialog);
        remove->setEnabled(false);
        columns->addWidget(new QLabel(title, &dialog), 0, column);
        columns->addWidget(list, 1, column);
        columns->addWidget(remove, 2, column, Qt::AlignLeft);
        connect(list, &QListWidget::currentRowChanged, remove, [remove](int index) { remove->setEnabled(index >= 0); });
        return std::pair{list, remove};
    };
    auto [relations, remove_link] = make_list(0, QStringLiteral("solutionRelations"), tr("控制连接 · 执行顺序"), tr("删除控制连接"));
    auto [mappings, remove_binding] = make_list(1, QStringLiteral("solutionMappings"), tr("数据映射 · 公开端口"), tr("删除数据映射"));
    auto* hint = new QLabel(&dialog);
    hint->setWordWrap(true);
    hint->setTextFormat(Qt::PlainText);
    layout->addWidget(hint);
    if (!source.graph) {
        layout->addWidget(new QLabel(tr("首次设置入口将把方案升级为 v2。确认后可以撤销，保存方案时写入文件。"), &dialog));
    }
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
    buttons->button(QDialogButtonBox::Ok)->setText(tr("确定"));
    buttons->button(QDialogButtonBox::Cancel)->setText(tr("取消"));
    layout->addWidget(buttons);
    const auto selected = [&](QComboBox* field) -> const Workflow& {
        return source.workflows.at(static_cast<std::size_t>(field->currentIndex()));
    };
    const auto check_ports = [&] {
        const auto reason = [&]() -> QString {
            if (from->currentIndex() < 0 || to->currentIndex() < 0 || from->currentIndex() == to->currentIndex()) {
                return tr("请选择两个不同的流程。");
            }
            if (output->currentIndex() < 0) { return tr("前序流程尚无公开输出。请在流程属性中声明输出并指定来源。"); }
            if (input->currentIndex() < 0) { return tr("后续流程尚无公开输入。请在流程属性中添加输入。"); }
            const auto& a = selected(from);
            const auto& b = selected(to);
            const auto& out = a.interface.outputs.at(output->currentIndex());
            const auto& in = b.interface.inputs.at(input->currentIndex());
            if (std::ranges::find(a.outputs, out.id, &OutputMapping::output) == a.outputs.end()) {
                return tr("前序公开输出未指定来源，请先配置输出映射。");
            }
            if (out.type != in.type) { return tr("类型不匹配，%1 无法映射到 %2。").arg(type_text(out.type), type_text(in.type)); }
            if (std::ranges::any_of(graph.bindings, [&](const auto& entry) { return entry.target == b.id && entry.input == in.id; })) {
                return tr("后续输入已有来源。更换前请删除原数据映射。");
            }
            return {};
        }();
        bind->setEnabled(reason.isEmpty());
        mapping_hint->setText(reason.isEmpty() ? tr("确认时会检查控制链路、端口语义和必填输入。") : reason);
    };
    const auto refresh_ports = [&] {
        const QSignalBlocker block_output(output), block_input(input);
        outlet->clear();
        output->clear();
        input->clear();
        const bool pair = from->currentIndex() >= 0 && to->currentIndex() >= 0 && from->currentIndex() != to->currentIndex();
        connect_flows->setEnabled(pair);
        if (pair) {
            outlet->addItem(tr("成功后执行"));
            auto add = [](QComboBox* field, const auto& port) {
                auto label = QString::fromStdString(port.display_name) + QStringLiteral(" · ") + QString::fromUtf8(port.id.text());
                if constexpr (requires { port.type; }) { label += QStringLiteral(" · ") + type_text(port.type); }
                field->addItem(label);
            };
            for (const auto& port : selected(from).interface.control_outputs) { add(outlet, port); }
            for (const auto& port : selected(from).interface.outputs) { add(output, port); }
            for (const auto& port : selected(to).interface.inputs) { add(input, port); }
        }
        check_ports();
    };
    const auto name = [&](core::WorkflowId id) {
        const auto* flow = find_workflow(source, id);
        return QString::fromStdString(flow ? flow->name : id.to_string());
    };
    const auto render = [&] {
        relations->clear();
        mappings->clear();
        for (const auto& link : graph.links) {
            relations->addItem(tr("控制　%1 / %2  →  %3").arg(name(link.source),
                link.output ? QString::fromUtf8(link.output->text()) : tr("成功后执行"), name(link.target)));
        }
        for (const auto& binding : graph.bindings) {
            mappings->addItem(tr("%1 / %2  →  %3 / %4").arg(name(binding.source),
                QString::fromUtf8(binding.output.text()), name(binding.target), QString::fromUtf8(binding.input.text())));
        }
        if (relations->count()) { relations->setCurrentRow(relations->count() - 1); }
        if (mappings->count()) { mappings->setCurrentRow(mappings->count() - 1); }
        check_ports();
        hint->clear();
    };
    connect(from, &QComboBox::currentIndexChanged, &dialog, refresh_ports);
    connect(to, &QComboBox::currentIndexChanged, &dialog, refresh_ports);
    connect(input, &QComboBox::currentIndexChanged, &dialog, check_ports);
    connect(output, &QComboBox::currentIndexChanged, &dialog, check_ports);
    connect(connect_flows, &QPushButton::clicked, &dialog, [&] {
        WorkflowControlLink link{selected(from).id, selected(to).id};
        if (outlet->currentIndex() > 0) {
            link.output = selected(from).interface.control_outputs.at(outlet->currentIndex() - 1).id;
        }
        graph.links.push_back(link);
        render();
    });
    connect(bind, &QPushButton::clicked, &dialog, [&] {
        const auto& a = selected(from);
        const auto& b = selected(to);
        graph.bindings.push_back({a.id, a.interface.outputs.at(output->currentIndex()).id,
            b.id, b.interface.inputs.at(input->currentIndex()).id});
        render();
    });
    connect(remove_link, &QPushButton::clicked, &dialog, [&] {
        if (relations->currentRow() < 0) { return; }
        graph.links.erase(graph.links.begin() + relations->currentRow());
        render();
    });
    connect(remove_binding, &QPushButton::clicked, &dialog, [&] {
        if (mappings->currentRow() < 0) { return; }
        graph.bindings.erase(graph.bindings.begin() + mappings->currentRow());
        render();
    });
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    connect(buttons, &QDialogButtonBox::accepted, &dialog, [&] {
        if (busy_ || !writable() || generation != workspace_image_selection_->edit_generation || source.id != draft().id
            || !run_controller_->can_design_runtime()) {
            hint->setText(tr("方案或运行状态已改变，请关闭后重新打开。"));
            return;
        }
        graph.entries.clear();
        for (int i = 0; i < entries->count(); ++i) {
            if (entries->item(i)->checkState() == Qt::Checked) { graph.entries.push_back(source.workflows.at(i).id); }
        }
        auto next = source;
        next.format_version = solution_graph_manifest_version;
        next.graph = graph;
        if (auto checked = validate_solution_graph(next); const auto* failure = std::get_if<core::Diagnostic>(&checked)) {
            hint->setText((failure->location.workflow ? name(*failure->location.workflow) + QStringLiteral(" · ") : QString{})
                + run_diagnostic_text(*failure));
            return;
        }
        if (source.graph == graph || scene_->edit_draft(tr("设置方案入口与映射"),
                [&](Solution& solution) -> core::Result<std::monostate> {
                    solution.format_version = next.format_version;
                    solution.graph = graph;
                    return std::monostate{};
                })) {
            dialog.accept();
        } else { hint->setText(tr("未能设置方案入口，请检查诊断。")); }
    });
    refresh_ports();
    render();
    dialog.exec();
}

} // namespace visionpro::ui
