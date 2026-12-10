#pragma once

#include <visionpro/core/id.hpp>
#include <functional>
#include <optional>

class QWidget;
namespace visionpro::ui {
class ControlGraphModel;
class ControlScene;
class RunController;
void edit_communication_events(QWidget* parent, ControlGraphModel& model, ControlScene& scene,
    RunController& controller, bool editable, std::optional<core::ResourceId> selected_device, std::function<void()> start);
}
