#pragma once
class QWidget;
namespace visionpro::ui {
class ControlGraphModel;
class ControlScene;
class RunController;
void edit_named_sends(QWidget*, ControlGraphModel&, ControlScene&, bool editable,RunController&);
}
