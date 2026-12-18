#pragma once

#include <formatting.hpp>
#include <QWidget>
#include <functional>
#include <map>

class QComboBox;
class QTreeWidget;
class QLabel;
class QPushButton;

namespace visionpro::ui {

class FormattingTextView;
struct FormatSelection {
    QString group;
    QString rule;
    bool escaped{true};
};

class FormattingEditor final : public QWidget {
    Q_OBJECT
public:
    using Save = std::function<void(const tools::formatting::Configuration&)>;
    using Subscribe = std::function<void(core::InputId)>;
    FormattingEditor(tools::formatting::Configuration config, std::map<core::InputId, QString> sources,
        FormatSelection selection, Save save, Subscribe subscribe, QWidget* parent);
    FormatSelection selection() const { return selection_; }
    void set_preview_inputs(std::vector<core::FixedToolInput> inputs);
    bool focus_diagnostic(const core::DiagnosticLocation& location);

private:
    void show_group();
    void update_actions();
    void edit_rule(bool existing);
    void move_rule(int offset);
    void move_group(int offset);
    void preview();

    tools::formatting::Configuration config_;
    core::Result<tools::formatting::FormatProgram> program_;
    std::map<core::InputId, QString> sources_;
    FormatSelection selection_;
    Save save_;
    Subscribe subscribe_;
    QComboBox* groups_;
    QTreeWidget* rows_;
    QPushButton *group_up_, *group_down_, *group_remove_, *group_rename_;
    QPushButton *row_up_, *row_down_, *row_remove_, *row_edit_, *row_subscribe_;
    QLabel* validation_;
    QLabel* preview_state_;
    QLabel* sample_;
    FormattingTextView* preview_text_;
    std::vector<core::FixedToolInput> inputs_;
};

} // namespace visionpro::ui
