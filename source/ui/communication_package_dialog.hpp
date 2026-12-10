#pragma once

class QMenu;
class QWidget;
namespace visionpro::ui {
class ControlGraphModel;
class ControlScene;
void add_communication_package_actions(QMenu&,QWidget*,ControlGraphModel&,ControlScene&,bool editable);
}
