#pragma once
#include <functional>

class QAction;
class QWidget;
namespace visionpro::ui {
class ControlGraphModel;
class ControlScene;
struct CommunicationPackageActions { QAction* load; QAction* save; };
CommunicationPackageActions communication_package_actions(QWidget*,ControlGraphModel&,ControlScene&,bool editable,
    std::function<bool(bool importing)> prepare);
}
