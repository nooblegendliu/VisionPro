#pragma once

#include <QColor>
#include <QIcon>

namespace visionpro::ui {

enum class WorkspaceIcon { New, Open, Save, Undo, Redo, Parent, Run, RunSolution, Repeat, Stop, Properties, Details, Search, Link, Camera,
    Communication, Trigger, Receive, Send, Heartbeat, Response,
    Clear, Configure, Design, Runtime, Crosshair, Compare, Fit, Fullscreen, ZoomIn, ZoomOut, Filter, Copy };

QIcon workspace_icon(WorkspaceIcon glyph, QColor foreground = {});
QIcon workspace_toolbar_icon(WorkspaceIcon glyph);

} // namespace visionpro::ui
