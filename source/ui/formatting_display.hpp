#pragma once

#include "formatting_source.hpp"
#include <visionpro/workflow/run.hpp>
#include <QColor>
#include <QWidget>

class QLabel;

namespace visionpro::ui {

// Changes stay in the parent parameter window's draft until Save.
class FormattingDisplay final : public QWidget {
    Q_OBJECT
public:
    FormattingDisplay(workflow::ModuleDisplayConfig display, const FormatSources& sources,
        workflow::NodeTarget target, const QString& module, QWidget* parent);
    workflow::ModuleDisplayConfig display() const { return display_; }
    bool validate(QString& message);
    void set_image_size(QSize size);

private:
    bool missing(const std::optional<workflow::IndexOutputReference>& source) const;
    void update_warning();
    workflow::ModuleDisplayConfig display_;
    std::vector<workflow::IndexOutputReference> numeric_sources_;
    QSize image_size_;
    QLabel* warning_;
};

QColor formatting_display_color(QWidget* owner, const QString& title, const QColor& initial);

} // namespace visionpro::ui
