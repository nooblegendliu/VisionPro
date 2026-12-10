#pragma once

#include <visionpro/infrastructure/communication.hpp>
#include <visionpro/workflow/communication_event.hpp>
#include <functional>

class QWidget;
class QTabWidget;
namespace visionpro::ui {
void show_communication_debug(QWidget* parent, const core::ResourceDefinition& published,
    std::shared_ptr<const infrastructure::CommunicationLease> lease, std::stop_token document_lifetime = {}, QTabWidget* tabs = nullptr,
    std::function<std::vector<workflow::CommunicationEventRule>()> preview_rules = {});
}
