#pragma once

#include <visionpro/infrastructure/camera.hpp>
#include <QWidget>
#include <functional>
#include <memory>

namespace visionpro::ui {

// The results pane, management page, feature tree and favourites all use the
// same typed input and permission checks. A field never owns a camera session.
class CameraFeatureEditor final : public QWidget {
public:
    CameraFeatureEditor(std::string key, const char* object_name, QWidget* parent = nullptr);
    ~CameraFeatureEditor() override;

    void display(const infrastructure::CameraCapabilities* capabilities, bool editable, bool pending);
    void discard_edit();
    std::function<void(infrastructure::CameraFeatureSetting)> write_feature;
    std::function<void(QString)> validation_error;

private:
    struct State;
    std::unique_ptr<State> state_;
};

} // namespace visionpro::ui
