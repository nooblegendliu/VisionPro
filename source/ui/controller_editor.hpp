#pragma once
#include <visionpro/core/resource.hpp>
#include <visionpro/infrastructure/simulated_controller.hpp>
#include <functional>
#include <memory>
#include <QStringList>
class QWidget;
namespace visionpro::workflow {struct Solution;}
namespace visionpro::ui {
QWidget* controller_fields(QWidget* parent, const core::ResourceDefinition& resource, const workflow::Solution& draft,
    bool editable, std::function<bool(core::ResourceDefinition)> save,
    std::function<std::shared_ptr<infrastructure::SimulatedController>()> console);
bool edit_controller_settings(QWidget*,infrastructure::ControllerSettings&,const workflow::Solution* draft=nullptr);
QStringList controller_details(const infrastructure::ControllerSettings&,const workflow::Solution*);
void show_controller_console(QWidget*,std::shared_ptr<infrastructure::SimulatedController>);
}
