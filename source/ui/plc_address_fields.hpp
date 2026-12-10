#pragma once

#include <visionpro/infrastructure/communication.hpp>
#include <visionpro/workflow/model.hpp>
#include <QWidget>
#include <QStringList>
#include <functional>
#include <map>
#include <set>

class QComboBox;
class QTableWidget;
class QPushButton;
class QSpinBox;
namespace visionpro::ui {

class PlcAddressFields final : public QWidget {
public:
    PlcAddressFields(const infrastructure::PlcAddressTable& addresses, std::optional<std::uint32_t> interval, const workflow::Solution* draft,
        const core::ResourceDefinition* device, QWidget* parent, std::string_view adapter="visionpro.modbus.tcp");
    infrastructure::PlcAddressTable values() const;
    std::optional<std::uint32_t> poll_interval() const;
private:
    void append(const infrastructure::PlcAddressItem& item);
    void update_poll_interval();
    void edit_options(int row);
    void show_options(int row);
    bool had_table_;
    std::string adapter_;
    QTableWidget* table_;
    QPushButton* remove_;
    QSpinBox* interval_;
    std::vector<core::PlcAddressId> ids_;
    std::vector<infrastructure::PlcAddressItem> options_;
    std::map<core::PlcAddressId, QStringList> references_;
    std::set<core::PlcAddressId> polling_sources_;
    std::map<core::PlcAddressId, QStringList> scalar_sources_;
};

QComboBox* plc_address_selector(QWidget* parent, const core::ResourceDefinition* device,
    infrastructure::PlcFunction function, std::optional<core::PlcAddressId> selected,
    std::function<void(std::optional<core::PlcAddressId>)> change);
}
