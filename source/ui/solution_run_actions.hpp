#pragma once

#include <functional>

class QAction;
class QMenu;
class QWidget;

namespace visionpro::workflow { struct Solution; struct SolutionRunReport; }

namespace visionpro::ui {
namespace runtime { struct Layout; }
class RunController;
struct RunDocument;

struct SolutionRunActions {
    QAction* start{};
    QAction* stop{};
    QAction* report{};
    QAction* continuous{};
};
SolutionRunActions add_solution_run_actions(QMenu& menu, RunController& controller,
    std::function<const workflow::Solution*()> current_draft, std::function<RunDocument()> current_document);
void show_solution_report(QWidget* owner, const workflow::SolutionRunReport& report, const runtime::Layout* layout);
}
