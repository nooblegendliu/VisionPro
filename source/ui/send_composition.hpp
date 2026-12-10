#pragma once
#include <visionpro/infrastructure/communication.hpp>
#include <QString>
class QWidget;
namespace visionpro::ui {
std::optional<QString> edit_send_composition(QWidget*,const QString& original,bool editable,bool plc,
    const std::optional<infrastructure::PlcAddressItem>& target,std::optional<std::string>* direct_separator=nullptr);
}
