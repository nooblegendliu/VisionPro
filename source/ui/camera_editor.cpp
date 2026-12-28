#include "camera_editor.hpp"
#include <QComboBox>
#include <QFormLayout>
#include <QSpinBox>
#include <algorithm>

namespace visionpro::ui {
namespace {
using namespace core;
using namespace workflow;

void add_modes(QComboBox* combo, CameraMode selected)
{
    for (const auto& [name, mode] : {std::pair{"单次采集", CameraMode::Single}, {"连续采集", CameraMode::Continuous},
             {"软触发", CameraMode::Software}, {"硬触发", CameraMode::Hardware}}) {
        combo->addItem(QString::fromUtf8(name), static_cast<int>(mode));
    }
    combo->setCurrentIndex(combo->findData(static_cast<int>(selected)));
}

void add_device(QComboBox& combo, const ResourceDefinition& resource, const QString& name)
{
    const auto& device = std::get<DeviceResource>(resource.location);
    const auto serial = infrastructure::camera_serial(resource);
    combo.addItem(QStringLiteral("%1 · %2 · %3").arg(name,
        QString::fromUtf8(device.adapter.text()), std::holds_alternative<std::string>(serial)
            ? QString::fromStdString(std::get<std::string>(serial)) : QStringLiteral("配置无效")),
        QString::fromStdString(resource.id.to_string()));
}
}


CameraTriggerEditor::CameraTriggerEditor(QWidget* parent, const Solution& solution, const Workflow& flow, bool editing_existing_entry)
    : QGroupBox(QStringLiteral("相机采集"), parent), devices_(new QComboBox(this)), inputs_(new QComboBox(this)),
      coordinates_(new QComboBox(this)), modes_(new QComboBox(this)), timeout_(new QSpinBox(this))
{
    const auto current = flow.trigger ? flow.trigger->camera : std::nullopt;
    explicit_entry_ = editing_existing_entry && current && !current->settings_from_device;
    requires_device_settings_ = editing_existing_entry && current && current->settings_from_device;
    auto* form = new QFormLayout(this);
    devices_->setObjectName(QStringLiteral("triggerCameraDevice"));
    inputs_->setObjectName(QStringLiteral("triggerCameraImage"));
    coordinates_->setObjectName(QStringLiteral("triggerCameraCoordinate"));
    modes_->setObjectName(QStringLiteral("triggerCameraMode"));
    timeout_->setObjectName(QStringLiteral("triggerCameraTimeout"));
    for (const auto& resource : solution.resources) {
        if (!is_camera_resource(resource)) { continue; }
        add_device(*devices_, resource, QString::fromStdString(camera_display_name(solution, resource)));
        device_ids_.push_back(resource.id);
        const auto settings = infrastructure::camera_acquisition_settings(resource);
        const auto* value = std::get_if<std::optional<infrastructure::CameraAcquisitionSettings>>(&settings);
        device_settings_.push_back(value ? *value : std::nullopt);
        if (current && current->device == resource.id) { devices_->setCurrentIndex(devices_->count() - 1); }
    }
    form->addRow(QStringLiteral("关联相机"), devices_);
    for (const auto& port : flow.interface.inputs) {
        if (port.type != DataType::image() || (port.semantics.unit != MeasurementUnit::Unspecified && port.semantics.unit != MeasurementUnit::Pixel)) {
            continue;
        }
        inputs_->addItem(QStringLiteral("%1 (%2)").arg(QString::fromStdString(port.display_name), QString::fromUtf8(port.id.text())),
            port.semantics.coordinate_system ? QString::fromUtf8(port.semantics.coordinate_system->text()) : QString{});
        input_ids_.push_back(port.id);
        if (current && current->image_input == port.id) { inputs_->setCurrentIndex(inputs_->count() - 1); }
    }
    for (const auto& frame : solution.coordinates) {
        if (frame.unit != MeasurementUnit::Pixel) { continue; }
        coordinates_->addItem(QString::fromUtf8(frame.id.text()));
        frame_ids_.push_back(frame.id);
        if (current && current->coordinate_frame == frame.id) { coordinates_->setCurrentIndex(coordinates_->count() - 1); }
    }
    const auto select_coordinates = [this] {
        const auto required = inputs_->currentData().toString();
        coordinates_->setEnabled(required.isEmpty());
        if (!required.isEmpty()) { coordinates_->setCurrentIndex(coordinates_->findText(required)); }
    };
    connect(inputs_, &QComboBox::currentIndexChanged, this, select_coordinates);
    select_coordinates();
    add_modes(modes_, current ? current->mode : CameraMode::Single);
    timeout_->setRange(1, 60000);
    timeout_->setValue(current ? static_cast<int>(current->timeout_ms) : 1000);
    form->addRow(QStringLiteral("流程图像输入"), inputs_);
    form->addRow(QStringLiteral("图像坐标系"), coordinates_);
    form->addRow(QStringLiteral("采集模式"), modes_);
    form->addRow(QStringLiteral("取帧超时（ms）"), timeout_);
    connect(devices_, &QComboBox::currentIndexChanged, this, &CameraTriggerEditor::display_acquisition);
    display_acquisition();
}

void CameraTriggerEditor::display_acquisition()
{
    const auto index = devices_->currentIndex();
    if (index < 0 || static_cast<std::size_t>(index) >= device_settings_.size()) { return; }
    const auto& shared = device_settings_[index];
    const bool locked = !explicit_entry_ && (requires_device_settings_ || shared.has_value());
    modes_->setEnabled(!locked);
    timeout_->setEnabled(!locked);
    if (locked && shared) {
        modes_->setCurrentIndex(modes_->findData(static_cast<int>(shared->mode)));
        timeout_->setValue(static_cast<int>(shared->timeout.count()));
    }
    const auto hint = !locked ? QString{} : shared ? tr("采集参数由相机管理统一设置。") : tr("关联的相机缺少统一采集参数。");
    modes_->setToolTip(hint);
    timeout_->setToolTip(hint);
}

Result<CameraTriggerBinding> CameraTriggerEditor::binding() const
{
    if (devices_->currentIndex() < 0 || inputs_->currentIndex() < 0 || coordinates_->currentIndex() < 0) {
        return Diagnostic{ErrorCode::MissingRequiredValue, Severity::Error, {},
            "Select a camera device, an Image public input and a pixel coordinate frame."};
    }
    const auto& settings = device_settings_.at(devices_->currentIndex());
    if (requires_device_settings_ && !settings) {
        return Diagnostic{ErrorCode::InvalidResource, Severity::Error, {}, "请在相机管理设置采集模式和取帧超时后再关联此相机。"};
    }
    const bool shared = !explicit_entry_ && settings.has_value();
    return CameraTriggerBinding{device_ids_.at(devices_->currentIndex()), input_ids_.at(inputs_->currentIndex()),
        frame_ids_.at(coordinates_->currentIndex()), shared ? CameraMode::Single : static_cast<CameraMode>(modes_->currentData().toInt()),
        shared ? 1000u : static_cast<std::uint32_t>(timeout_->value()), shared};
}

void CameraTriggerEditor::retain_image_input(InputId input)
{
    const auto found = std::ranges::find(input_ids_, input);
    inputs_->setCurrentIndex(found == input_ids_.end() ? -1 : static_cast<int>(found - input_ids_.begin()));
    inputs_->setEnabled(false);
}

void CameraTriggerEditor::retain_binding(const CameraTriggerBinding& current)
{
    retain_image_input(current.image_input);
    const auto device = std::ranges::find(device_ids_, current.device);
    devices_->setCurrentIndex(device == device_ids_.end() ? -1 : static_cast<int>(device - device_ids_.begin()));
    const auto coordinates = std::ranges::find(frame_ids_, current.coordinate_frame);
    coordinates_->setCurrentIndex(coordinates == frame_ids_.end() ? -1 : static_cast<int>(coordinates - frame_ids_.begin()));
    devices_->setEnabled(false);
    coordinates_->setEnabled(false);
}


} // namespace visionpro::ui
