#pragma once

#include <visionpro/infrastructure/camera.hpp>
#include <QObject>
#include <QPointer>
#include <set>

namespace visionpro::ui {
class CameraManagementDialog;
class ControlGraphModel;
class ControlScene;
class RunController;

// Owned by the editing scene. Both surfaces dispatch through this gate. The
// camera session serializes device I/O with preview and production acquisition.
class CameraTuning final : public QObject {
    Q_OBJECT
public:
    using Change = infrastructure::CameraFeatureSetting;
    using Features = infrastructure::CameraCapabilities;
    using Completion = std::function<void(const Features*, const QString&)>;
    using Setup = std::shared_ptr<infrastructure::CameraSetupSession>;
    using Access = std::shared_ptr<infrastructure::CameraDebugSession>;

    CameraTuning(ControlScene&, ControlGraphModel&, RunController&);
    ~CameraTuning() override;
    void attach(CameraManagementDialog*);
    bool busy(core::ResourceId id) const { return pending_.contains(id); }
    void write_result(const core::ResourceDefinition& observed, const Access&, const Change&);
    void submit(core::ResourceId, const Setup&, std::optional<Change>, std::stop_token, Completion);
signals:
    void started(core::ResourceId id);
    void finished(core::ResourceId id, const QString& message);
private:
    template<class Session>
    void execute(core::ResourceId, Session, std::optional<Change>, std::stop_token, Completion);
    const core::ResourceDefinition* current(core::ResourceId id) const;
    ControlScene& scene_;
    ControlGraphModel& model_;
    RunController& controller_;
    std::set<core::ResourceId> pending_;
    std::stop_source stop_;
    QPointer<CameraManagementDialog> dialog_;
};

} // namespace visionpro::ui
