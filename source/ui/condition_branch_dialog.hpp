#pragma once

#include "condition_editor.hpp"
#include <condition_branch.hpp>
#include <visionpro/workflow/run.hpp>
#include <QDialog>

class QScrollArea;

namespace visionpro::ui {

class ControlGraphModel;
class ControlScene;

class ConditionBranchDialog final : public QDialog {
public:
    using Sources = std::function<ConditionSources(const workflow::Workflow&, const workflow::Node&)>;
    using Subscribe = std::function<void(QWidget*, core::InputId, const QString&)>;
    ConditionBranchDialog(QWidget* owner, ControlGraphModel& model, ControlScene& scene, workflow::NodeTarget target,
        bool editable, Sources sources, Subscribe subscribe);

private:
    using Row = tools::condition_branch::Row;
    void refresh();
    void add();
    void write(std::vector<Row> next, std::optional<core::InputId> removed = {});
    void done(int result) override;
    ControlGraphModel& model_;
    ControlScene& scene_;
    workflow::NodeTarget target_;
    Sources sources_;
    Subscribe subscribe_;
    QScrollArea* scroll_{};
    std::vector<Row> rows_;
    bool integer_{true};
    bool updating_{};
};

} // namespace visionpro::ui
