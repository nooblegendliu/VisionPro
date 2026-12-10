#pragma once
#include <visionpro/workflow/model.hpp>
#include <optional>
class QWidget;

namespace visionpro::ui {
struct EventFieldSetup {
    workflow::DelimitedEventText parser;
    std::vector<workflow::CommunicationEventTarget> targets;
    std::optional<std::string> reply_pattern{};
};
std::optional<EventFieldSetup> edit_event_fields(QWidget* parent,const workflow::Solution&,const EventFieldSetup* saved, bool plc = false,
    const workflow::TcpEventReply* fixed_reply = nullptr);
}
