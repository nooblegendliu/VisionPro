#pragma once

#include <QColor>
#include <QIcon>

namespace visionpro::ui {

enum class WorkspaceIcon { New, Open, Save, Undo, Redo, Parent, Run, RunSolution, Repeat, Stop, Properties, Details, Search, Link, Camera,
    Clear, Configure, Design, Runtime, Crosshair, Compare, Fit, Fullscreen, ZoomIn, ZoomOut, Filter, Copy };
enum class ToolboxCategory;

QIcon workspace_icon(WorkspaceIcon glyph, QColor foreground = {});
QIcon workspace_category_icon(ToolboxCategory category);

} // namespace visionpro::ui
