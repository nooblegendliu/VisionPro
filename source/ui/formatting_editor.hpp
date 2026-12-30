#pragma once

#include "formatting_source.hpp"
#include <formatting.hpp>
#include <QWidget>
#include <array>
#include <deque>

class QComboBox;
class QHBoxLayout;
class QPushButton;
class QScrollArea;

namespace visionpro::ui {

class FormattingEditor final : public QWidget {
    Q_OBJECT
public:
    FormattingEditor(tools::formatting::Configuration config, FormatBindings bindings,
        const FormatSources& sources, QWidget* parent);
    const tools::formatting::Configuration& config() const { return draft_.config; }
    const FormatBindings& bindings() const { return draft_.bindings; }
    QString hint() const;
    bool focus_diagnostic(const core::DiagnosticLocation& location);

signals:
    void message(const QString& text);

private:
    struct Draft {
        tools::formatting::Configuration config;
        FormatBindings bindings;
        int row{-1};
        int part{-1}; // Whole row, or the selected fragment (parts.size() is the line ending).
    };
    const FormatSources& sources_;
    Draft draft_;
    quint64 revision_{}; // Row and fragment indices are valid only within this draft and selection.
    std::deque<Draft> undo_, redo_;
    std::array<QPushButton*, 3> insert_{}, ends_{};
    std::array<QPushButton*, 4> moves_{};
    QPushButton* clear_{};
    QScrollArea* grid_{};
    QHBoxLayout* tools_{};
    QHBoxLayout* options_{};
    QComboBox* separator_{};
    QComboBox* groups_{};
    QComboBox* editing_separator_{};
    std::vector<QPushButton*> numbers_;

    tools::formatting::Row* row();
    tools::formatting::Part* part();
    void remember();
    void restore(bool redo);
    void add();
    void edit(tools::formatting::Part value, bool existing);
    void edit_selected();
    void move_selection(int direction);
    void remove_selection(bool contents_only = false);
    void refresh();
    void size_rows();
    void resizeEvent(QResizeEvent* event) override;
    void show_selection();
    void select(int row, int part = -1);
    void menu(int row, int part, const QPoint& pos);
    bool eventFilter(QObject* object, QEvent* event) override;
};
} // namespace visionpro::ui
