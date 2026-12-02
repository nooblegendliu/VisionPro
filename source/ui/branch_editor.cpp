#include "branch_editor.hpp"
#include "image_output_settings.hpp"

#include <visionpro/core/schema_id_factory.hpp>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QGroupBox>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QPushButton>
#include <QTreeWidget>
#include <QUuid>
#include <QVBoxLayout>

#include <algorithm>
#include <map>

namespace visionpro::ui {
namespace {

struct Target {
    core::NodeId id;
    QString name;
    bool available;
};

void edit_route(QWidget* parent, std::vector<BranchRoute> routes, std::optional<std::size_t> index,
    const std::optional<core::ControlOutputId>& error_port, const std::vector<Target>& candidates,
    const RouteTargets& prior, const EditBranchRoute& save)
{
    const auto* original = index ? &routes[*index] : nullptr;
    QDialog dialog(parent);
    dialog.setWindowTitle(original ? QObject::tr("编辑分路") : QObject::tr("添加分路"));
    dialog.setObjectName("branchRouteDialog");
    auto* layout = new QVBoxLayout(&dialog);
    auto* form = new QFormLayout;
    auto* id = new QLineEdit(original ? QString::fromUtf8(original->id.text()) :
        QStringLiteral("route_") + QUuid::createUuid().toString(QUuid::WithoutBraces), &dialog);
    id->setObjectName("branchRouteId");
    id->setReadOnly(original != nullptr);
    form->addRow(QObject::tr("稳定标识"), id);
    auto* name = new QLineEdit(original ? QString::fromStdString(original->name) : QObject::tr("分路 %1").arg(routes.size() + 1), &dialog);
    name->setObjectName("branchRouteName");
    form->addRow(QObject::tr("显示名称"), name);
    std::set<std::int64_t> values;
    for (const auto& route : routes) { values.insert(route.value); }
    std::int64_t new_value = 0;
    while (!original && values.contains(new_value)) { ++new_value; }
    auto* value = new QLineEdit(QString::number(original ? original->value : new_value), &dialog);
    value->setObjectName("branchRouteValue");
    form->addRow(QObject::tr("整数匹配值"), value);
    auto* targets = new QListWidget(&dialog);
    targets->setObjectName("branchRouteTargets");
    targets->setAccessibleName(QObject::tr("连接目标"));
    for (std::size_t i = 0; i < candidates.size(); ++i) {
        const auto& target = candidates[i];
        if (!target.available && !prior.contains(target.id)) { continue; }
        auto* item = new QListWidgetItem(target.name, targets);
        item->setData(Qt::UserRole, static_cast<qulonglong>(i));
        item->setToolTip(QString::fromStdString(target.id.to_string()));
        item->setFlags(item->flags() | Qt::ItemIsUserCheckable);
        item->setCheckState(prior.contains(target.id) ? Qt::Checked : Qt::Unchecked);
    }
    form->addRow(QObject::tr("连接目标"), targets);
    layout->addLayout(form);
    auto* issue = new QLabel(&dialog);
    issue->setWordWrap(true);
    issue->setTextFormat(Qt::PlainText);
    issue->hide();
    layout->addWidget(issue);
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    RouteTargets selected;
    std::optional<core::ControlOutputId> saved_id;
    QObject::connect(buttons, &QDialogButtonBox::accepted, &dialog, [&] {
        const auto parsed = core::SchemaIdFactory::parse<core::ControlOutputId>(id->text().toStdString());
        const auto* port = std::get_if<core::ControlOutputId>(&parsed);
        bool valid_number = false;
        const auto number = value->text().toLongLong(&valid_number, 10);
        const auto label = name->text();
        const auto invalid = [&](QWidget* field, const QString& message) {
            issue->setText(message); issue->show(); field->setFocus();
        };
        if (!port) { invalid(id, QObject::tr("标识须以英文字母或下划线开头，只含字母、数字、点、下划线或连字符，最多 128 个字符。")); return; }
        if (error_port == *port) { invalid(id, QObject::tr("该标识已用于错误出口。")); return; }
        if (label.trimmed().isEmpty()) { invalid(name, QObject::tr("请输入分路名称。")); return; }
        if (!valid_number) { invalid(value, QObject::tr("请输入有效的 64 位整数。")); return; }
        for (const auto& route : routes) {
            if (original && route.id == original->id) { continue; }
            if (route.id == *port) { invalid(id, QObject::tr("分路标识已存在。")); return; }
            if (route.value == number) { invalid(value, QObject::tr("此值已分配给其他分路。")); return; }
        }
        for (int i = 0; i < targets->count(); ++i) {
            const auto* item = targets->item(i);
            if (item->checkState() == Qt::Checked) { selected.insert(candidates.at(item->data(Qt::UserRole).toULongLong()).id); }
        }
        BranchRoute edited{*port, label.toStdString(), number};
        if (original && edited == *original && selected == prior) { dialog.reject(); return; }
        saved_id = *port;
        if (index) { routes[*index] = std::move(edited); }
        else { routes.push_back(std::move(edited)); }
        dialog.accept();
    });
    layout->addWidget(buttons);
    dialog.resize(450, 360);
    name->selectAll();
    name->setFocus();
    if (dialog.exec() == QDialog::Accepted && saved_id) { save(routes, *saved_id, selected); }
}
}

void branch_route_editor(QVBoxLayout& page, const workflow::Workflow& flow, const workflow::Node& node,
    const std::vector<BranchRoute>& routes, const EditBranchRoute& save, const QString& selected)
{
    auto* group = new QGroupBox(QObject::tr("整数分路"), page.parentWidget());
    page.addWidget(group);
    auto* layout = new QVBoxLayout(group);
    auto* table = new QTreeWidget(group);
    table->setObjectName("branchRoutes");
    table->setAccessibleName(QObject::tr("分路与连接目标"));
    table->setRootIsDecorated(false);
    table->setAlternatingRowColors(true);
    table->setHeaderLabels({QObject::tr("分路名称"), QObject::tr("匹配值"), QObject::tr("连接目标")});
    table->header()->setSectionResizeMode(QHeaderView::Interactive);
    layout->addWidget(table);
    std::map<core::ControlOutputId, RouteTargets> connections;
    for (const auto& link : flow.control_links) {
        if (link.source == node.id && link.output) { connections[*link.output].insert(link.target); }
    }
    const auto parent_of = [&](core::NodeId child) -> std::optional<core::NodeId> {
        const auto found = std::ranges::find(flow.containment, child, &workflow::Containment::child);
        return found == flow.containment.end() ? std::nullopt : std::optional{found->parent};
    };
    const auto scope = parent_of(node.id);
    const auto predecessors = preceding_nodes(flow, node.id);
    std::vector<Target> candidates;
    std::map<std::string, int> counts;
    for (const auto& other : flow.nodes) { ++counts[other.name]; }
    for (const auto& other : flow.nodes) {
        const bool available = other.id != node.id && parent_of(other.id) == scope && !predecessors.contains(other.id);
        auto label = QString::fromStdString(other.name);
        if (counts[other.name] > 1) { label += QStringLiteral(" [%1]").arg(QString::fromStdString(other.id.to_string())); }
        if (!available) { label += QObject::tr("（连线无效）"); }
        candidates.push_back({other.id, label, available});
    }
    for (const auto& [_, targets] : connections) {
        for (const auto& id : targets) {
            if (!workflow::find_node(flow, id) && std::ranges::find(candidates, id, &Target::id) == candidates.end()) {
                candidates.push_back({id, QObject::tr("目标缺失 [%1]").arg(QString::fromStdString(id.to_string())), false});
            }
        }
    }
    for (const auto& route : routes) {
        QStringList targets;
        for (const auto& candidate : candidates) {
            if (connections[route.id].contains(candidate.id)) { targets.append(candidate.name); }
        }
        auto* item = new QTreeWidgetItem(table, {QString::fromStdString(route.name), QString::number(route.value),
            targets.isEmpty() ? QObject::tr("未连接") : targets.join(QStringLiteral("、"))});
        const auto id = QString::fromUtf8(route.id.text());
        item->setData(0, Qt::UserRole, id);
        item->setToolTip(0, id);
        if (!selected.isEmpty() && id == selected) { table->setCurrentItem(item); }
    }
    if (!table->currentItem() && table->topLevelItemCount()) { table->setCurrentItem(table->topLevelItem(0)); }
    auto* actions = new QHBoxLayout;
    auto* add = new QPushButton(QObject::tr("添加分路…"), group);
    add->setObjectName("branchAdd");
    auto* edit = new QPushButton(QObject::tr("编辑…"), group);
    edit->setObjectName("branchEdit");
    auto* remove = new QPushButton(QObject::tr("删除"), group);
    remove->setObjectName("branchRemove");
    actions->addWidget(add); actions->addWidget(edit); actions->addWidget(remove); actions->addStretch();
    layout->addLayout(actions);
    edit->setEnabled(!routes.empty());
    remove->setEnabled(!routes.empty());
    const auto open = [table, routes, candidates = std::move(candidates), connections = std::move(connections),
                       error_port = node.execution_policy.error_output, save](bool existing) {
        std::optional<std::size_t> index;
        if (existing) {
            const auto row = table->indexOfTopLevelItem(table->currentItem());
            if (row < 0) { return; }
            index = static_cast<std::size_t>(row);
        }
        const auto target = index ? connections.find(routes[*index].id) : connections.end();
        edit_route(table, routes, index, error_port, candidates, target == connections.end() ? RouteTargets{} : target->second,
            [table, save](const auto& next, auto route, const auto& targets) {
                table->setProperty("selectedRoute", QString::fromUtf8(route.text()));
                save(next, route, targets);
            });
    };
    QObject::connect(add, &QPushButton::clicked, table, [open] { open(false); });
    QObject::connect(edit, &QPushButton::clicked, table, [open] { open(true); });
    QObject::connect(table, &QTreeWidget::itemActivated, table, [open] { open(true); });
    QObject::connect(remove, &QPushButton::clicked, table, [table, routes, save] {
        const int row = table->indexOfTopLevelItem(table->currentItem());
        if (row < 0) { return; }
        auto next = routes;
        next.erase(next.begin() + row);
        save(next, routes[row].id, {});
    });
}

} // namespace visionpro::ui
