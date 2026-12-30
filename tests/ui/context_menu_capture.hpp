#pragma once

#include <QDir>
#include <QMenu>
#include <QPainter>
#include <QTest>

namespace visionpro::ui {

inline void capture_context_menu(QWidget& window, const QString& name)
{
    const auto path = qEnvironmentVariable("VISIONPRO_CONTEXT_CAPTURE_DIR");
    if (path.isEmpty()) { return; }
    QCoreApplication::processEvents();
    // QMenu popups have their own native windows, so QWidget::grab excludes them.
    auto shot = window.grab();
    QPainter painter(&shot);
    for (auto* menu : window.findChildren<QMenu*>()) {
        if (menu->isVisible()) {
            painter.drawPixmap(window.mapFromGlobal(menu->mapToGlobal(QPoint{})), menu->grab());
        }
    }
    painter.end();
    QVERIFY(shot.save(QDir(path).filePath(name + ".png")));
}

} // namespace visionpro::ui
