#pragma once

#include <visionpro/workflow/model.hpp>
#include <QDialog>
#include <QStackedWidget>
#include <functional>
#include <memory>

namespace visionpro::ui {

enum class HkrCameraClass { Unknown, Area, Line };

// Holds a local value, never a pointer into the resizable list of camera drafts.
class CameraCardForms final : public QStackedWidget {
public:
    explicit CameraCardForms(QWidget* parent = nullptr);
    ~CameraCardForms() override;
    void show_card(const workflow::FrameGrabberCamera& card, const QString& directory,
                   bool editable, HkrCameraClass sensor = HkrCameraClass::Unknown);
    std::function<void(const workflow::FrameGrabberCamera&)> changed;
    std::function<void(const QString&)> feedback;
private:
    struct State;
    std::unique_ptr<State> state_;
};

class MatroxSerialDialog final : public QDialog {
public:
    explicit MatroxSerialDialog(QWidget* parent = nullptr);
};

} // namespace visionpro::ui
