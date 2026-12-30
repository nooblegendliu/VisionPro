#pragma once

#include "camera_binding_target.hpp"
#include "device_reference_editor.hpp"
#include <visionpro/infrastructure/camera.hpp>
#include <visionpro/workflow/model.hpp>

namespace visionpro::ui {

enum class CameraKind { Hkr, Global, Dalsa, Matrox };
QString camera_kind_name(CameraKind);

// Incomplete locators and frame-grabber pages must never enter the device catalog.
struct CameraDraft {
    CameraKind kind;
    core::CameraId number;
    QString name;
    std::optional<core::ResourceId> id{};
    std::optional<core::ResourceDefinition> original{};
    std::optional<core::Diagnostic> invalid{};
    std::string serial;
    infrastructure::CameraConnectionSettings connection;
    std::optional<infrastructure::CameraAcquisitionSettings> acquisition;
    infrastructure::CameraBaseSettings base;
    unsigned strobe{};
    bool simulated{}, edited{}, removed{};
    std::optional<workflow::FrameGrabberCamera> card{};

    core::Result<core::ResourceDefinition> definition() const;
    void set_target(std::string serial, infrastructure::CameraLocator locator);
};

class CameraManagementModel {
public:
    explicit CameraManagementModel(const workflow::Solution& initial);
    const std::vector<CameraDraft>& entries() const { return entries_; }
    CameraDraft* find(core::CameraId);
    CameraDraft* find(core::ResourceId);
    void sync_unchanged(const core::ResourceDefinition& device);
    static core::Result<core::ResourceDefinition> with_feature(const core::ResourceDefinition& device,
        const infrastructure::CameraFeatureSetting& change, const infrastructure::CameraCapabilities& readback);
    core::Result<core::CameraId> add(CameraKind, const workflow::Solution& current);
    QString check_name(core::CameraId, const QString& name) const;
    QString rename(core::CameraId, const QString& name);
    bool erase(QWidget* parent, core::CameraId, const workflow::Solution& current);
    bool has_device_edits() const;
    // Apply only this window's changes to a fresh copy of the live editor draft.
    core::Result<bool> apply(workflow::Solution& draft, const std::optional<CameraBindingTarget>& origin,
        std::optional<core::ResourceId> selected, bool partial = false) const;
private:
    std::vector<CameraDraft> entries_;
    std::vector<workflow::FrameGrabberCamera> original_cards_;
    std::vector<DeviceRemovalEdit> removals_;
};

} // namespace visionpro::ui
