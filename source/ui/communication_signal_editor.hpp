#pragma once
#include <visionpro/core/id.hpp>
#include <optional>
class QWidget;
namespace visionpro::ui {
class ControlScene;
class ControlGraphModel;
class RunController;
enum class SignalView { Notifications, Heartbeats };
void edit_communication_signals(QWidget* parent,ControlGraphModel& model,ControlScene& scene,RunController& controller,
    SignalView view,bool writable,std::optional<core::ResourceId> selected);
}
