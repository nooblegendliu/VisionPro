#pragma once

#include "camera_management_model.hpp"
#include <QCheckBox>
#include <QComboBox>
#include <QDoubleSpinBox>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QStackedWidget>
#include <QSpinBox>
#include <QTabWidget>
#include <QToolButton>
#include <functional>
#include <memory>

class QAbstractItemView;

namespace visionpro::ui {

class CameraCardForms;

struct CameraReadback {
    infrastructure::CameraCapabilities capabilities;
    bool acquiring{};
    infrastructure::CameraControlState io{};
};

class CameraManagementForms final : public QStackedWidget {
public:
    explicit CameraManagementForms(QWidget* parent);
    ~CameraManagementForms() override;
    static void prepare_context_view(QAbstractItemView& view);
    void show_camera(const CameraDraft* draft);
    void show_method(infrastructure::CameraConnectionMethod method, bool simulated);
    void show_readback(const CameraDraft& draft, const CameraReadback* live, bool editable, bool pending);
    void discard_edit();
    void show_feature_error(const QString& message);
    std::function<void(infrastructure::CameraFeatureSetting)> write_feature;
    std::function<void(std::vector<infrastructure::CameraFavoriteGroup>)> edit_favorites;
    std::function<std::optional<quint64>()> favorite_revision;
    std::function<void(QString)> validation_error;
    std::function<void(infrastructure::CameraControlChange)> write_control;

    QTabWidget* tabs;
    CameraCardForms* cards;
    QCheckBox *gentl, *connectIp, *reconnect, *loadSet, *acquire;
    QComboBox *method, *devices;
    QLineEdit *cti, *local, *remote;
    QToolButton *scan, *browse;
    QDoubleSpinBox* reconnectSeconds;
    QDoubleSpinBox *timeout, *delay;
    QSpinBox *batch, *batchWait, *buffer, *connectionWait;
    QComboBox* triggerSource;
    QCheckBox* triggerMode;
    QComboBox *category, *ioLine, *outputLine;
    QCheckBox* split;
    QSpinBox* splitCount;
    QPushButton* pulse;
    QPushButton *preview, *customPreview, *saveSet;
    QLabel* connectionError;
private:
    QWidget* blank_;
    QWidget *methodRow_, *deviceRow_, *ctiRow_, *localRow_, *remoteRow_, *connectRow_;
    QCheckBox *inverted_, *light_;
    QComboBox *mode_, *source_, *level_, *lightMode_;
    QDoubleSpinBox *lightDelay_, *duration_, *advance_;
    QWidget *splitRow_, *lineRow_, *modeRow_, *outputRow_, *sourceRow_, *invertedRow_, *pulseRow_;
    QWidget *lightGroup_, *lightRow_, *lightModeRow_, *delayRow_, *durationRow_, *advanceRow_;
    void show_controls(const CameraDraft&, const CameraReadback*, bool writable, bool pending);
    QWidget *batchRow_, *batchWaitRow_;
    struct Features;
    std::unique_ptr<Features> features_;
};

} // namespace visionpro::ui
