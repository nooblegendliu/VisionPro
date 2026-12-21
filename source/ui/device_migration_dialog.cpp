#include "device_migration_dialog.hpp"
#include "communication_workspace.hpp"
#include "control_scene.hpp"
#include <visionpro/infrastructure/device_migration.hpp>

#include <QDialog>
#include <QDialogButtonBox>
#include <QHeaderView>
#include <QLabel>
#include <QPushButton>
#include <QTreeWidget>
#include <QUndoStack>
#include <QVBoxLayout>
#include <algorithm>

namespace visionpro::ui {
void review_device_migration(QWidget* parent, ControlGraphModel& model, ControlScene& scene,
    MigrationScope scope, bool editable)
{
    auto candidate = model.draft();
    infrastructure::DeviceMigrationReport preview;
    if (scope != MigrationScope::Plc) { infrastructure::migrate_camera_devices(candidate, preview); }
    if (scope != MigrationScope::Camera) { infrastructure::migrate_plc_devices(candidate, preview); }
    if (scope != MigrationScope::Camera) { infrastructure::migrate_device_sends(candidate,preview); }
    infrastructure::review_device_settings(candidate,preview);
    QDialog dialog(parent);
    dialog.setObjectName("deviceMigrationPreview");
    dialog.setWindowTitle(QObject::tr("检查旧设备配置"));
    auto* frame = new QVBoxLayout(&dialog);
    auto* layout = frame;
    if (scope == MigrationScope::Plc) {
        frame->setContentsMargins(0, 0, 0, 0);
        frame->setSpacing(0);
        add_communication_title(dialog, *frame, dialog.windowTitle());
        layout = new QVBoxLayout;
        layout->setContentsMargins(21, 17, 21, 17);
        layout->setSpacing(10);
        frame->addLayout(layout, 1);
    }
    auto* hint = new QLabel(&dialog);
    hint->setWordWrap(true);
    hint->setText(QObject::tr("可迁移 %1 项，待处理 %2 项。只有点击应用才修改草稿；原文件保持不变。")
        .arg(preview.applied.size()).arg(preview.conflicts.size()));
    layout->addWidget(hint);
    auto* list = new QTreeWidget(&dialog);
    list->setObjectName("deviceMigrationDetails");
    list->setHeaderLabels({QObject::tr("状态"), QObject::tr("设备"), QObject::tr("来源"), QObject::tr("参数与原因")});
    list->setRootIsDecorated(false);
    list->setWordWrap(true);
    list->setColumnWidth(2, 230);
    list->header()->setStretchLastSection(true);
    const auto add = [&](const auto& entries, const QString& status) {
        for (const auto& item : entries) {
            auto r = item.device ? std::ranges::find(candidate.resources, *item.device, &core::ResourceDefinition::id) : candidate.resources.end();
            auto id = item.device ? QString::fromStdString(item.device->to_string()) : QObject::tr("未绑定设备");
            auto* row = new QTreeWidgetItem(list, {status, r == candidate.resources.end() ? id : QString::fromStdString(r->name),
                QString::fromStdString(item.source), QString::fromStdString(item.detail)});
            row->setToolTip(1, id);
            row->setToolTip(3, row->text(3));
        }
    };
    add(preview.conflicts, QObject::tr("待处理"));
    add(preview.applied, QObject::tr("可迁移"));
    layout->addWidget(list);
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Close, &dialog);
    auto* apply = buttons->addButton(QObject::tr("将可迁移项应用到草稿"), QDialogButtonBox::AcceptRole);
    apply->setObjectName("applyDeviceMigration");
    apply->setEnabled(editable && !preview.applied.empty());
    if (!editable) { hint->setText(QObject::tr("方案只读，可以检查配置，不能应用或覆盖原文件。")); }
    QObject::connect(&scene.undoStack(), &QUndoStack::indexChanged, &dialog, [=] {
        apply->setEnabled(false);
        hint->setText(QObject::tr("草稿已变化，请关闭窗口并重新检查。"));
    });
    QObject::connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    if (scope == MigrationScope::Plc) add_communication_footer(*frame, buttons);
    else layout->addWidget(buttons);
    dialog.resize(820, 430);
    if (dialog.exec() == QDialog::Accepted && apply->isEnabled()) {
        scene.edit_draft(QObject::tr("迁移方案设备配置"), [&](workflow::Solution& draft) -> core::Result<std::monostate> {
            draft = std::move(candidate);
            return std::monostate{};
        });
    }
}
}
