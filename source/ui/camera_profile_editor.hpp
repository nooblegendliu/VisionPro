#pragma once
#include <visionpro/infrastructure/camera.hpp>
#include <functional>
#include <QStringList>
class QWidget;
namespace visionpro::ui {
using CameraCapabilitiesReader=std::function<std::optional<infrastructure::CameraCapabilities>()>;
QStringList camera_favorite_details(const infrastructure::CameraProfile&,const std::optional<infrastructure::CameraCapabilities>&);
bool edit_camera_properties(QWidget*,const CameraCapabilitiesReader&,infrastructure::CameraControlMode,
    infrastructure::CameraProfile&,bool editable_draft=true);
}
