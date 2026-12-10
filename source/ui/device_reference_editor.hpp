#pragma once
#include <visionpro/core/id.hpp>
#include <QStringList>
namespace visionpro::workflow { struct Solution; }
class QWidget;
namespace visionpro::ui {
class ControlGraphModel;
class ControlScene;
QStringList device_reference_names(const workflow::Solution&,core::ResourceId);
void edit_device_removal(QWidget*,ControlGraphModel&,ControlScene&,core::ResourceId);
}
