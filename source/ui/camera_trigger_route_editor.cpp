#include "camera_trigger_route_editor.hpp"
#include "workspace_appearance.hpp"
#include "control_graph_model.hpp"
#include "control_scene.hpp"
#include <visionpro/core/id_factory.hpp>
#include <visionpro/infrastructure/camera_trigger_route.hpp>
#include <QCheckBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QLabel>
#include <QListWidget>
#include <QPushButton>
#include <QVBoxLayout>
#include <algorithm>
#include <set>

namespace visionpro::ui {
using namespace core;
using namespace workflow;

void edit_camera_trigger_route(QWidget* parent, ControlGraphModel& model, ControlScene& scene, ResourceId camera, bool editable)
{
    const auto& initial = model.draft();
    const auto resource = std::ranges::find(initial.resources, camera, &ResourceDefinition::id);
    if (resource == initial.resources.end()) { return; }
    QDialog dialog(parent);
    dialog.setPalette(configuration_palette());
    dialog.setObjectName("cameraTriggerRouteDialog");
    dialog.setWindowTitle(QObject::tr("硬触发流程顺序 · %1").arg(QString::fromStdString(resource->name)));
    auto* layout = new QVBoxLayout(&dialog);
    auto* enable = new QCheckBox(QObject::tr("为此相机指定硬触发流程顺序"), &dialog);
    enable->setObjectName("useCameraTriggerRoute");
    layout->addWidget(enable);
    auto* help = new QLabel(QObject::tr("勾选接收这台相机硬触发的流程，从上到下按优先顺序排列。每帧只交给第一个已布防且可立即运行的流程。关闭此选项会恢复原有入口。"), &dialog);
    help->setWordWrap(true);
    layout->addWidget(help);
    auto* list = new QListWidget(&dialog);
    list->setObjectName("cameraTriggerCandidates");
    list->setAccessibleName(QObject::tr("硬触发候选流程和顺序"));
    layout->addWidget(list, 1);
    auto* move = new QHBoxLayout;
    auto* up = new QPushButton(QObject::tr("上移"), &dialog);
    auto* down = new QPushButton(QObject::tr("下移"), &dialog);
    up->setObjectName("cameraTriggerRouteUp"); down->setObjectName("cameraTriggerRouteDown");
    move->addWidget(up); move->addWidget(down); move->addStretch(); layout->addLayout(move);
    auto* status = new QLabel(&dialog);
    status->setObjectName("cameraTriggerRouteStatus");
    status->setWordWrap(true); status->setTextFormat(Qt::PlainText); layout->addWidget(status);
    auto* buttons = new QDialogButtonBox(editable ? QDialogButtonBox::Ok | QDialogButtonBox::Cancel : QDialogButtonBox::Close, &dialog);
    layout->addWidget(buttons);
    const auto saved = std::ranges::find(initial.camera_trigger_routes, camera, &CameraTriggerRoute::camera);
    const std::optional<CameraTriggerRoute> baseline = saved != initial.camera_trigger_routes.end() ? std::optional{*saved} : std::nullopt;
    enable->setChecked(saved != initial.camera_trigger_routes.end());
    enable->setEnabled(editable);
    std::set<WorkflowId> shown;
    const auto add = [&](WorkflowId id, bool checked) {
        if (!shown.insert(id).second) { return; }
        const auto* flow = find_workflow(initial, id);
        const auto uuid = QString::fromStdString(id.to_string());
        auto name = flow ? QString::fromStdString(flow->name) : QObject::tr("流程不存在");
        QString hint = uuid;
        if (flow) {
            const auto cfg = infrastructure::camera_route_acquisition(initial, *flow);
            if (const auto* invalid = std::get_if<Diagnostic>(&cfg)) {
                name += QObject::tr("（设置无效）"); hint += "\n" + QString::fromStdString(invalid->message);
            }
        }
        auto* entry = new QListWidgetItem(name + QStringLiteral("  ·  ") + uuid.left(8), list);
        entry->setToolTip(hint); entry->setData(Qt::UserRole, uuid);
        entry->setFlags(entry->flags() | Qt::ItemIsUserCheckable);
        entry->setCheckState(checked ? Qt::Checked : Qt::Unchecked);
        if (!editable) { entry->setFlags(entry->flags() & ~Qt::ItemIsUserCheckable); }
    };
    if (saved != initial.camera_trigger_routes.end()) { for (auto id : saved->workflows) { add(id, true); } }
    for (const auto& flow : initial.workflows) {
        if (flow.trigger && flow.trigger->camera && flow.trigger->camera->device == camera) { add(flow.id, false); }
    }
    const auto chosen = [&] {
        CameraTriggerRoute route{camera, {}};
        for (int i = 0; i < list->count(); ++i) {
            auto* item = list->item(i);
            if (item->checkState() == Qt::Checked) {
                const auto id = IdFactory::parse<WorkflowId>(item->data(Qt::UserRole).toString().toStdString());
                route.workflows.push_back(std::get<WorkflowId>(id));
            }
        }
        return route;
    };
    const auto refresh = [&] {
        const bool on = enable->isChecked();
        list->setEnabled(!editable || on);
        const auto i = list->currentRow();
        up->setEnabled(editable && on && i > 0);
        down->setEnabled(editable && on && i >= 0 && i + 1 < list->count());
        QString feedback;
        bool valid = true;
        if (!on) {
            feedback = QObject::tr("保留原有入口。本窗口不会连接相机或开始布防。");
        } else if (!list->count()) {
            feedback = QObject::tr("请先在流程中配置这台相机的外部硬触发入口。"); valid = false;
        } else {
            const auto route = chosen();
            const auto checked = infrastructure::validate_camera_trigger_route(model.draft(), route);
            if (const auto* d = std::get_if<Diagnostic>(&checked)) {
                feedback = QString::fromStdString(d->message); valid = false;
            } else { feedback = QObject::tr("已选 %1 个流程。保存顺序不会启动采集或布防。").arg(route.workflows.size()); }
        }
        status->setText(feedback);
        if (auto* ok = buttons->button(QDialogButtonBox::Ok)) { ok->setEnabled(valid); }
    };
    const auto shift = [&](int delta) {
        const auto i = list->currentRow(), next = i + delta;
        if (i < 0 || next < 0 || next >= list->count()) { return; }
        auto* item = list->takeItem(i); list->insertItem(next, item); list->setCurrentRow(next); refresh();
    };
    QObject::connect(up, &QPushButton::clicked, &dialog, [&] { shift(-1); });
    QObject::connect(down, &QPushButton::clicked, &dialog, [&] { shift(1); });
    QObject::connect(enable, &QCheckBox::toggled, &dialog, refresh);
    QObject::connect(list, &QListWidget::currentRowChanged, &dialog, refresh);
    QObject::connect(list, &QListWidget::itemChanged, &dialog, refresh);
    QObject::connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    if (list->count()) { list->setCurrentRow(0); }
    refresh(); dialog.resize(485, 380);
    if (dialog.exec() != QDialog::Accepted || !editable) { return; }
    const auto use = enable->isChecked();
    const auto route = chosen();
    if ((!use && !baseline) || (use && baseline && *baseline == route)) { return; }
    scene.edit_draft(QObject::tr("编辑相机硬触发流程顺序"), [&](Solution& draft) -> Result<std::monostate> {
        auto& routes = draft.camera_trigger_routes;
        const auto it = std::ranges::find(routes, camera, &CameraTriggerRoute::camera);
        if ((it == routes.end()) != !baseline || (baseline && *it != *baseline)) {
            return Diagnostic{ErrorCode::SolutionSaveConflict, Severity::Error, {}, "此相机的候选顺序已变更，请重新打开后编辑。"};
        }
        if (use) {
            auto valid = infrastructure::validate_camera_trigger_route(draft, route);
            if (std::holds_alternative<Diagnostic>(valid)) { return valid; }
        }
        if (!use) { if (it != routes.end()) { routes.erase(it); } }
        else if (it != routes.end()) { *it = route; }
        else { routes.push_back(route); }
        return std::monostate{};
    });
}
}
