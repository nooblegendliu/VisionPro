#pragma once

#include "control_scene.hpp"
#include "editor_inspector.hpp"
#include <QDialog>
#include <QTimer>

class QLabel;
class QPushButton;

namespace visionpro::ui {

class ConditionDialog final : public QDialog {
public:
    ConditionDialog(QWidget* parent, const workflow::Solution& draft, workflow::NodeTarget target,
        const core::ToolRegistry& registry, ControlScene& destination);
    ~ConditionDialog() override;
    const workflow::NodeTarget& target() const { return target_; }
    const workflow::Solution& staged() const { return model_.draft(); }
    EditorInspector& inspector() { return *inspector_; }
    std::optional<workflow::RunHandle> input_run;
    std::optional<core::InvocationKey> input_call;
    std::function<bool()> execute;
    std::function<void()> preview;
    bool prepare(workflow::Solution& draft);
    void failure(const QString& message, const QString& row = {});
    void finished_run(const workflow::RunHandle& run, workflow::ExecutionStatus status);
    bool running() const { return pending_; }
    void accept() override;
    void reject() override;

private:
    void stop();
    void run_once();
    void toggle();
    workflow::NodeTarget target_;
    ControlGraphModel model_;
    ControlScene scene_;
    ControlScene& destination_;
    EditorInspector* inspector_{};
    QLabel* error_{};
    QPushButton* continuous_{};
    QPushButton* once_{};
    QTimer timer_;
    bool branch_{};
    bool repeating_{};
    bool pending_{};
};

} // namespace visionpro::ui
