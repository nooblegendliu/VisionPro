#pragma once

#include "camera_binding_target.hpp"
#include <visionpro/core/resource.hpp>
#include <visionpro/infrastructure/camera_profile.hpp>
#include <QDialog>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>

namespace visionpro::ui {

class ControlGraphModel;
class ControlScene;
class RunController;
class CameraTuning;

class CameraManagementDialog final : public QDialog {
    Q_OBJECT
public:
    CameraManagementDialog(QWidget* parent, ControlGraphModel&, ControlScene&, RunController&, CameraTuning&,
        bool editable, std::filesystem::path directory, std::uint64_t document_generation);
    ~CameraManagementDialog() override;
    void add_camera(const std::function<bool()>& still_current);
    bool write_from_results(const core::ResourceDefinition& device, const infrastructure::CameraFeatureSetting& change);
    void focus_resource(std::optional<core::ResourceId> selected,
        std::optional<CameraBindingTarget> origin = {});
    void accept() override;
    void reject() override;

private:
    struct State;
    std::unique_ptr<State> state_;
};

} // namespace visionpro::ui
