#pragma once

#include <visionpro/workflow/model.hpp>
#include <visionpro/infrastructure/camera.hpp>

#include <QGroupBox>

class QComboBox;
class QSpinBox;

namespace visionpro::ui {

// Explicit workflow bindings can reference an existing global camera only.

class CameraTriggerEditor final : public QGroupBox {
public:
    CameraTriggerEditor(QWidget* parent, const workflow::Solution& solution, const workflow::Workflow& flow,
        bool editing_existing_entry = true);
    core::Result<workflow::CameraTriggerBinding> binding() const;
    void retain_binding(const workflow::CameraTriggerBinding& current);
    void retain_image_input(core::InputId input);

private:
    void display_acquisition();
    QComboBox* devices_;
    QComboBox* inputs_;
    QComboBox* coordinates_;
    QComboBox* modes_;
    QSpinBox* timeout_;
    std::vector<core::ResourceId> device_ids_;
    std::vector<std::optional<infrastructure::CameraAcquisitionSettings>> device_settings_;
    bool explicit_entry_{};
    bool requires_device_settings_{};
    std::vector<core::InputId> input_ids_;
    std::vector<core::CoordinateSystemId> frame_ids_;
};

} // namespace visionpro::ui
