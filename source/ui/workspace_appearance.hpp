#pragma once

#include <QColor>
#include <QPalette>

namespace visionpro::ui {

struct WorkspaceColors {
    QColor window, surface, text, secondary, button, border, highlight, highlightedText, accent;
    QColor selection, positive, negative, disabled, warning, error;

    // Fixed canvas and node colors, including in configuration previews.
    QColor canvas = 0x3c3e42, grid = 0x373a3e, node = 0xeeeeee, nodeText = 0x202328;
    QColor nodeBorder = 0x818387, nodePortFilled = 0xefa12d, connection = 0xef9a26, connectionSelected = 0xffe4c5;
};

// Dialogs start with the configuration palette. Work surfaces opt into dark colors locally.
void initialize_workspace_appearance();
const WorkspaceColors& configuration_colors();
const WorkspaceColors& workspace_colors();
QPalette configuration_palette();
QPalette workbench_palette();

} // namespace visionpro::ui
