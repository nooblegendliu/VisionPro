#pragma once

#include "formatting_source.hpp"
#include "run_image.hpp"
#include <QDialog>

class QLabel;
class QTabBar;
namespace visionpro::ui {
class ControlGraphModel;
class ControlScene;
class FormattingEditor;
class FormattingDisplay;

class FormattingDialog final : public QDialog {
public:
    FormattingDialog(QWidget* parent, ControlGraphModel& model, ControlScene& scene, workflow::NodeTarget target,
        const DisplayValueReader& read, int canvas_width, bool editable = true);

private:
    ControlGraphModel& model_;
    ControlScene& scene_;
    workflow::NodeTarget target_;
    FormatSources sources_;
    FormattingEditor* editor_{};
    FormattingDisplay* display_{};
    QTabBar* tabs_{};
    QLabel* hint_{};

    void message(const QString& text);
    void diagnose(const core::Diagnostic& failure);
    void error_message(const QString& text);
    void preview();
    void save();
};
} // namespace visionpro::ui
