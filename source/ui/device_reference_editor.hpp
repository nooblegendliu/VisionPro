#pragma once
#include <visionpro/core/result.hpp>
#include <QStringList>
#include <functional>
namespace visionpro::workflow { struct Solution; }
class QWidget;
namespace visionpro::ui {
class ControlGraphModel;
class ControlScene;
QStringList device_reference_names(const workflow::Solution&,core::ResourceId);
using DeviceRemovalEdit = std::function<core::Result<std::monostate>(workflow::Solution&)>;
bool edit_device_removal(QWidget*, const workflow::Solution&, core::ResourceId,
    const std::function<bool(const DeviceRemovalEdit&)>& apply);
void edit_device_removal(QWidget*,ControlGraphModel&,ControlScene&,core::ResourceId);
}
