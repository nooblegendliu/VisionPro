#pragma once

#include <visionpro/core/result.hpp>
#include <QWidget>
#include <optional>
#include <span>
#include <string_view>

namespace visionpro::workflow { class NodeResult; struct Node; struct RunBindingTrace; }
class QComboBox;
class QLabel;
class QPlainTextEdit;
class QPushButton;

namespace visionpro::ui {

QString visible_format_text(const QString& raw);
core::Result<QString> parse_visible_format_text(const QString& visible);
std::optional<std::string_view> formatting_output(const workflow::NodeResult& result);
QString formatting_snapshot_text(const workflow::Node& node, std::span<const workflow::RunBindingTrace> bindings = {});

class FormattingTextView final : public QWidget {
public:
    explicit FormattingTextView(QWidget* parent = nullptr);
    void set_text(std::optional<std::string_view> utf8);

private:
    void refresh();
    std::optional<QString> raw_;
    QComboBox* mode_;
    QLabel* size_;
    QPlainTextEdit* text_;
    QPushButton* copy_raw_;
    QPushButton* copy_visible_;
};

} // namespace visionpro::ui
