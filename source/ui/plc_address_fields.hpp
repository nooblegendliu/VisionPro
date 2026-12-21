#pragma once

#include <visionpro/infrastructure/communication.hpp>
#include <visionpro/workflow/model.hpp>
#include <QByteArray>
#include <QWidget>
#include <QStringList>
#include <functional>
#include <map>
#include <set>

class QTableWidget;
class QFormLayout;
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
    friend class PlcRegisterPanel;
    void append(const infrastructure::PlcAddressItem& item);
    QString removal_block(int row) const;
    void update_poll_interval();
    void edit_options(int row);
    std::function<void()> address_form(QFormLayout* form, int row, bool complete);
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

class PlcRegisterPanel final : public QWidget {
public:
    PlcRegisterPanel(QWidget* parent, const core::ResourceDefinition& resource, const workflow::Solution& draft,
        bool editable, std::function<void(core::ResourceDefinition)> save, std::function<void(bool sync)> command);
    void refresh(const std::vector<infrastructure::PlcPollStatus>& polls, bool online);
    void select_address(const QString& id);

private:
    enum class Action { Add, Edit, Remove, Clear };
    void update_grid();
    void update_selection();
    void edit(Action action);
    std::optional<core::ResourceDefinition> edit_dialog(Action action);
    const workflow::Solution& draft_;
    core::ResourceDefinition resource_;
    infrastructure::CommunicationEndpoint endpoint_{};
    std::function<void(core::ResourceDefinition)> save_;
    QSpinBox* first_{};
    QTableWidget* grid_{};
    QPushButton *edit_{}, *remove_{}, *sync_{}, *test_{};
    int selected_{-1};
    bool can_sync_{};
    std::map<core::PlcAddressId, QByteArray> samples_;
};
}
