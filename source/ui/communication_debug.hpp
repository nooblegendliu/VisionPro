#pragma once

#include <visionpro/infrastructure/communication.hpp>
#include <visionpro/workflow/communication_event.hpp>
#include <QWidget>
#include <functional>

namespace visionpro::ui {
class CommunicationDebug : public QWidget {
public:
    using QWidget::QWidget;
    virtual void attach(std::shared_ptr<const infrastructure::CommunicationLease>) = 0;
    virtual void show_command(bool synchronize = false) = 0;
    virtual void set_connection_hint(const QString& hint) = 0;
};

CommunicationDebug* make_communication_debug(QWidget* parent, const core::ResourceDefinition& device,
    std::function<std::vector<workflow::CommunicationEventRule>()> preview_rules);
} // namespace visionpro::ui
