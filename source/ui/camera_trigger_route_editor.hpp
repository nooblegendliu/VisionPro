#pragma once
#include <visionpro/core/id.hpp>
class QWidget;
namespace visionpro::ui {
class ControlGraphModel;
class ControlScene;
void edit_camera_trigger_route(QWidget* parent, ControlGraphModel& model, ControlScene& scene, core::ResourceId camera, bool editable);
}
