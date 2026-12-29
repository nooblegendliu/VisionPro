#pragma once

#include "binding_result_tree.hpp"
#include "camera_binding_target.hpp"

#include <visionpro/workflow/run.hpp>

#include <QWidget>
#include <functional>
#include <map>

class QDialog;

namespace visionpro::ui {

class ControlGraphModel;
class ControlScene;
class RunController;

// A replacement subscription must not destroy the operator's last custom
// value. This is document editor state only, never a second runtime binding.
using SourceConstants = std::map<std::pair<core::NodeId, core::ParameterId>, core::ConfigValue>;

struct SourceEditorContext {
    ControlGraphModel& model;
    ControlScene& scene;
    workflow::NodeTarget target;
    SourceConstants& constants;
    RunController* runs{};
    std::function<void(CameraBindingTarget)> manage;
    std::function<QString(const workflow::BindingSource&)> describe;
    std::function<SourceChoices(const core::ParameterDescriptor&, const workflow::BindingSource*)> choices;
    std::function<void()> refresh;
};

QWidget* image_source_editor(QWidget* parent, SourceEditorContext context, const core::ToolDescriptor& tool);
void configure_source_window(QDialog& dialog, bool enabled, const QString& title = {});
void resize_source_window(QDialog& dialog);

} // namespace visionpro::ui
