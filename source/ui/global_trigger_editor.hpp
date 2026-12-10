#pragma once
#include <visionpro/core/id.hpp>
#include <optional>
class QWidget;
namespace visionpro::ui
{
class ControlGraphModel;
class ControlScene;
class RunController;
void edit_global_triggers(QWidget *, ControlGraphModel &, ControlScene &, RunController &, bool editable,
                          std::optional<core::CommunicationEventId> selected = {});
} // namespace visionpro::ui
