#pragma once
#include <visionpro/infrastructure/simulated_controller.hpp>
#include <memory>
#include <QStringList>
class QWidget;
namespace visionpro::workflow {struct Solution;}
namespace visionpro::ui {
bool edit_controller_settings(QWidget*,infrastructure::ControllerSettings&,const workflow::Solution* draft=nullptr);
QStringList controller_details(const infrastructure::ControllerSettings&,const workflow::Solution*);
void show_controller_console(QWidget*,std::shared_ptr<infrastructure::SimulatedController>);
}
