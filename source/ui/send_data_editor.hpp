#pragma once

#include <send_data.hpp>
#include <visionpro/workflow/model.hpp>

#include <QWidget>
#include <functional>
#include <map>

class QPushButton;
class QPlainTextEdit;
class QTreeWidget;
class QVBoxLayout;

namespace visionpro::workflow { class NodeResult; }
namespace visionpro::ui {

struct SendDraft {
    tools::send_data::Configuration settings;
    std::vector<core::SharedTargetId> targets;
    std::optional<core::ResourceReference> endpoint;
};

class SendDataEditor final : public QWidget {
    Q_OBJECT
public:
    using Save = std::function<void(const SendDraft&)>;
    using Source = std::function<void(core::InputId, bool constant)>;
    SendDataEditor(SendDraft draft, const workflow::Solution& solution, std::map<core::InputId, QString> sources,
        std::vector<core::FixedToolInput> constants, QString selected, Save save, Source source,
        std::function<void()> manage, QWidget* parent);
    QString selected_row() const;
    void set_preview_inputs(std::vector<core::FixedToolInput> inputs);

private:
    void device(QVBoxLayout& layout, const workflow::Solution& solution);
    void queues(QVBoxLayout& layout, const workflow::Solution& solution);
    void variables(QVBoxLayout& layout, const workflow::Solution& solution);
    int row_index() const;
    void edit_processing();

    SendDraft draft_;
    Save save_;
    Source source_;
    std::vector<core::FixedToolInput> constants_;
    std::map<core::InputId, QString> sources_;
    QString selection_;
    QTreeWidget* rows_{};
    std::vector<QString> labels_;
    std::vector<core::DataType> target_types_;
    QStringList target_names_;
    QPlainTextEdit* preview_{};
    QPushButton* payload_button_{};
    std::optional<core::DataValue> payload_;
};

QString send_result_text(const workflow::NodeResult& result);
std::optional<core::DataValue> send_result_payload(const workflow::NodeResult& result);
std::vector<core::FixedToolInput> send_constant_inputs(const workflow::Node& node, const core::ToolDescriptor& tool);

} // namespace visionpro::ui
