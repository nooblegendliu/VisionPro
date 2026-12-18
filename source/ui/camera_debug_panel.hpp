#pragma once
#include <visionpro/infrastructure/solution_devices.hpp>
#include <QWidget>
#include <QImage>
class QScrollArea;
class QComboBox;

class QLabel;
class QPushButton;
class QTimer;
namespace visionpro::ui {
class CameraDebugPanel final : public QWidget {
public:
    explicit CameraDebugPanel(QWidget* parent = nullptr);
    ~CameraDebugPanel() override;
    void set_device(std::shared_ptr<infrastructure::SolutionDevices> manager,
        std::optional<core::ResourceDefinition> resource, bool allow_save = true);
protected:
    bool eventFilter(QObject*,QEvent*) override;
    void hideEvent(QHideEvent* event) override;
private:
    void render_frame();
    void show_frame_origin(bool previous);
    void save_user_set();
    void control_device(int action);
    void start(bool continuous);
    void stop(const QString& message);
    void poll();
    std::shared_ptr<infrastructure::SolutionDevices> manager_;
    std::optional<core::ResourceDefinition> resource_;
    std::shared_ptr<infrastructure::CameraDebugSession> session_;
    std::stop_source stop_;
    infrastructure::CameraAcquisitionSettings settings_;
    std::chrono::steady_clock::time_point deadline_;
    std::uint64_t generation_{};
    bool active_{}, pending_{}, continuous_{};
    QLabel* status_;
    QLabel* acquisition_status_;
    QLabel* image_;
    QLabel* frame_info_;
    QString frame_origin_;
    QScrollArea* viewport_;
    QImage original_;
    QComboBox* zoom_;
    QPushButton* save_;
    QPushButton *start_acquisition_,*stop_acquisition_,*pulse_;
    QPushButton* shot_;
    QPushButton* preview_;
    QPushButton* halt_;
    QTimer* timer_;
};
}
