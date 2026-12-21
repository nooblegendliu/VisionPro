#pragma once

#include <visionpro/core/resource.hpp>
#include <QWidget>
#include <vector>
#include <optional>

class QComboBox;
class QFormLayout;
class QLabel;
class QLineEdit;
class QListWidget;
class QPlainTextEdit;
class QPushButton;
class QSpinBox;
class QTabWidget;
class QVBoxLayout;

namespace visionpro::ui {
class ControlGraphModel;
class ControlScene;
class RunController;

class NamedSendPage final : public QWidget {
public:
    NamedSendPage(QWidget*, ControlGraphModel&, ControlScene&, bool editable, RunController&,
        std::optional<core::ResourceId> selected_device);
    bool can_leave();
private:
    void refresh(std::optional<core::SendDefinitionId>, bool keep_form = false);
    void load(int row);
    void create_event();
    void event_menu(QPoint position);
    void mark_changed();
    void reload_addresses();
    void update_mode();
    void read_pattern();
    void write_pattern();
    void render_inputs();
    void render_outputs();
    void add_row(bool output);
    QString check_rows() const;
    void compose();
    void show_sent(bool clear = false);
    bool apply();
    void remove_selected();

    ControlGraphModel& model_;
    ControlScene& scene_;
    RunController& controller_;
    bool editable_;
    std::vector<core::ResourceDefinition> endpoints_;
    std::vector<core::SendDefinitionId> ids_;
    std::optional<core::SendDefinitionId> selected_;
    std::optional<std::string> direct_separator_;
    struct Input {
        QString name, type;
        QLabel *value{}, *status{};
    };
    struct Output {
        int source{-1};
        QString type, constant;
    };
    std::vector<Input> inputs_;
    std::vector<Output> outputs_;
    QWidget *details_, *basic_, *advanced_;
    QTabWidget* tabs_;
    QVBoxLayout *input_page_, *output_page_, *input_rows_, *output_rows_;
    QFormLayout* form_;
    QListWidget* list_;
    QLineEdit *name_, *pattern_;
    QComboBox *devices_, *address_, *separator_;
    QSpinBox* timeout_;
    QPlainTextEdit* sent_;
    QLabel *error_, *empty_;
    QPushButton *compose_, *save_, *add_input_;
    bool plc_{};
    bool loading_{};
    bool dirty_{};
};
} // namespace visionpro::ui
