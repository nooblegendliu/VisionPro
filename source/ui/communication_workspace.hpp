#pragma once

#include <visionpro/core/id.hpp>
#include <QWidget>
#include <functional>
#include <optional>

class QAbstractItemView;
class QButtonGroup;
class QDialog;
class QDialogButtonBox;
class QMenu;
class QVBoxLayout;
class QStackedWidget;

namespace visionpro::ui {
class ControlGraphModel;
class ControlScene;
class RunController;
class NamedSendPage;
void install_communication_row_menu(QAbstractItemView* list);
QMenu* communication_row_menu(QWidget* parent, const char* name);
void add_communication_title(QDialog& dialog, QVBoxLayout& layout, const QString& title);
void add_communication_footer(QVBoxLayout& layout, QDialogButtonBox* buttons);
std::optional<QString> communication_name_dialog(QWidget* parent, const QString& title, const QString& initial);
enum class CommunicationAnswer { Accept, Discard, Cancel };
void communication_notice(QWidget* parent, const QString& title, const QString& message);
CommunicationAnswer communication_prompt(QWidget* parent, const QString& title, const QString& message,
    const QString& accept = {}, bool allow_discard = false);

class CommunicationWorkspace final : public QWidget {
public:
    CommunicationWorkspace(QDialog* owner, ControlGraphModel&, ControlScene&, RunController&, bool editable,
        std::function<std::optional<core::ResourceId>()> selected, std::function<void()> start);
    QWidget* overview() const { return devices_; }
    bool leave_page();
    void show_devices();

private:
    enum Page { Devices, Events, Sends, Heartbeats, Responses };
    void select(Page page);
    ControlGraphModel& model_;
    ControlScene& scene_;
    RunController& controller_;
    bool editable_;
    std::function<std::optional<core::ResourceId>()> selected_;
    std::function<void()> start_;
    QButtonGroup* navigation_;
    QStackedWidget* pages_;
    QWidget* devices_;
    NamedSendPage* sends_{};
    Page current_{Devices};
};
} // namespace visionpro::ui
