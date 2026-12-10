#pragma once

#include <visionpro/workflow/model.hpp>
#include <visionpro/infrastructure/camera.hpp>
#include <visionpro/infrastructure/solution_devices.hpp>

#include <QGroupBox>

class QComboBox;
class QPushButton;
class QSpinBox;

namespace visionpro::ui {

bool is_camera_device(const core::ResourceDefinition& definition);
std::optional<core::ResourceDefinition> edit_camera_device(QWidget* parent, const core::ResourceDefinition* existing = nullptr,
    const workflow::Solution* draft = nullptr, std::shared_ptr<infrastructure::SolutionDevices> manager = {},
    const std::filesystem::path& solution_directory = {},bool show_properties=false);

class CameraTriggerEditor final : public QGroupBox {
public:
    CameraTriggerEditor(QWidget* parent, const workflow::Solution& solution, const workflow::Workflow& flow,
        bool editing_existing_entry = true);
    core::Result<workflow::CameraTriggerBinding> binding() const;
    const core::ResourceDefinition* new_device() const;
    void retain_binding(const workflow::CameraTriggerBinding& current);
    void retain_image_input(core::InputId input);

private:
    void display_acquisition();
    QComboBox* devices_;
    QComboBox* inputs_;
    QComboBox* coordinates_;
    QComboBox* modes_;
    QSpinBox* timeout_;
    QPushButton* add_device_;
    std::vector<core::ResourceId> device_ids_;
    std::vector<std::optional<infrastructure::CameraAcquisitionSettings>> device_settings_;
    bool explicit_entry_{};
    bool requires_device_settings_{};
    std::vector<core::InputId> input_ids_;
    std::vector<core::CoordinateSystemId> frame_ids_;
    std::optional<core::ResourceDefinition> created_;
};

} // namespace visionpro::ui
