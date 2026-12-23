#pragma once

#include "condition_editor.hpp"
#include <integer_branch.hpp>
#include <QWidget>

class QLabel;
class QLineEdit;
class QPushButton;
class QRadioButton;

namespace visionpro::ui {

// The form owns a private edit buffer. Neither a trial nor a row move edits the canvas.
class BranchEditor final : public QWidget {
    Q_OBJECT
public:
    using Subscribe = std::function<bool(workflow::Node&)>;
    using Source = std::function<ConditionSource(const workflow::Node&)>;
    BranchEditor(const workflow::Workflow& flow, const workflow::Node& node,
        Source source, Subscribe subscribe, QWidget* parent);

    bool changed() const { return changed_; }
    QString apply(workflow::Node& destination);
    QWidget* field(const core::DiagnosticLocation& location) const;

private:
    struct Row {
        std::size_t slot;
        QString module;
        QLabel* label;
        QLineEdit* value;
    };
    void move_row(std::size_t from, std::size_t to);
    void validate_fields();
    workflow::Node draft_;
    std::vector<tools::integer_branch::Route> routes_;
    std::vector<Row> rows_;
    QRadioButton* bit_{};
    QPushButton* source_{};
    QString error_;
    bool changed_{};
};

} // namespace visionpro::ui
