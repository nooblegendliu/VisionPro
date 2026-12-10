#pragma once

class QWidget;
namespace visionpro::ui {
class ControlGraphModel;
class ControlScene;
enum class MigrationScope { All, Camera, Plc };
void review_device_migration(QWidget* parent, ControlGraphModel& model, ControlScene& scene,
    MigrationScope scope, bool editable);
}
