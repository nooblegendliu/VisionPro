#pragma once

#include <QWidget>

class QMenuBar;
class QToolBar;

namespace visionpro::ui {

// A single logo spans the menu row and the row of quick commands.
class WorkspaceRibbon final : public QWidget {
public:
    explicit WorkspaceRibbon(QWidget* parent);
    QMenuBar* menu;
    QWidget* title;
    QToolBar* commands;
private:
    bool eventFilter(QObject* watched, QEvent* event) override;
    void update_metrics();
    QWidget* brand_;
    bool narrow_{};
    bool compact_{};
};

} // namespace visionpro::ui
