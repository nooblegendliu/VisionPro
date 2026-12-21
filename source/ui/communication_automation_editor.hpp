#pragma once

#include <visionpro/core/id.hpp>
#include <functional>
#include <optional>

class QWidget;
class QLabel;
class QPushButton;
class QString;
class QTableWidget;
class QDialogButtonBox;
class QVBoxLayout;
namespace visionpro::ui {
class ControlGraphModel;
class ControlScene;
class RunController;
namespace event_ui {
enum class Direction { Receive, Send };
enum class EventKind { Parse, Compare, Byte, Direct, Pack };
QString event_title(EventKind kind);
std::optional<EventKind> choose_kind(QWidget* parent, Direction direction);
QWidget* section(const QString& title);
void format_table(QTableWidget* table);
QDialogButtonBox* editor_buttons(QVBoxLayout& layout, bool editable = true);
QLabel* heading(const QString& label);
QLabel* table_heading(const QString& title, int width, bool centered = false);
QPushButton* plus_button(const char* name, const QString& title, bool enabled = true);
}
QWidget* make_communication_events_page(QWidget* parent, ControlGraphModel& model, ControlScene& scene,
    RunController& controller, bool editable, std::optional<core::ResourceId> selected_device, std::function<void()> start);
}
