#pragma once

#include <QColor>
#include <QIcon>

namespace visionpro::ui {
QIcon prototype_icon(const QString& name, QColor color = QColor(0xc7c9cc));
QIcon prototype_toolbar_icon(const QString& name, int side = 0);
} // namespace visionpro::ui
