#include "module_preview.hpp"
#include "control_graph_model.hpp"
#include "image_panel.hpp"

#include <QVBoxLayout>
#include <algorithm>

namespace visionpro::ui {
using namespace workflow;
using namespace core;

std::optional<InvocationKey> module_invocation(const RunHandle& run, const NodeTarget& target,
    std::optional<ExecutionScopeId> scope)
{
    if (run.identity().workflow != target.workflow) { return {}; }
    const auto inspected = run.inspect();
    const auto* progress = std::get_if<RunProgress>(&inspected);
    if (!progress) { return {}; }
    std::optional<InvocationKey> found;
    for (const auto& item : progress->nodes) {
        if (item.node != target.node || !item.invocation || (scope && item.invocation->scope != *scope)) { continue; }
        if (found) { return {}; }
        found = item.invocation;
    }
    return found;
}

ModulePreview::ModulePreview(QWidget* parent, const ControlGraphModel& model)
    : QWidget(parent), model_(model), panel_(new ImagePanel(this))
{
    setObjectName("modulePreview");
    panel_->setObjectName("modulePreviewImage");
    auto* column = new QVBoxLayout(this);
    column->setContentsMargins(0, 0, 0, 0);
    column->addWidget(panel_);
    connect(panel_, &ImagePanel::source_changed, this, &ModulePreview::render);
    clear();
}

void ModulePreview::clear()
{
    consumer_.reset();
    run_.reset();
    sources_.clear();
    input_.reset();
    panel_->set_sources({}, -1);
    panel_->clear_frame();
    panel_->set_provenance(tr("调试本模块或选择一次调用以查看图像"));
}

const Solution& ModulePreview::layout_source() const
{
    return live_ ? model_.draft() : run_->request().snapshot().solution();
}

void ModulePreview::present(const std::optional<RunHandle>& run, const std::optional<NodeResult>& result,
    bool live, bool previous, std::uint64_t generation)
{
    if (!result || !run || run->identity() != result->data().identity.run) {
        if (consumer_) { clear(); }
        return;
    }
    const auto& identity = result->data().identity;
    if (consumer_ == identity && live == live_ && previous == previous_ && generation == generation_) { return; }
    const bool same_node = consumer_ && consumer_->invocation.node == identity.invocation.node;
    const int index = panel_->selected_source();
    const auto old = same_node && index >= 0 && static_cast<std::size_t>(index) < sources_.size()
        ? std::optional{sources_[index]} : std::nullopt;
    run_ = run;
    consumer_ = identity;
    live_ = live;
    previous_ = previous;
    generation_ = generation;
    sources_ = workspace_image_sources(*run, *result);
    input_.reset();
    if (result->data().status == ExecutionStatus::Succeeded && std::ranges::none_of(sources_, [&](const auto& source) {
        return source.result == identity && !source.output;
    })) {
        input_ = invocation_input_image(*run, identity.invocation);
        if (input_) { sources_.push_back({identity, {}, tr("实际输入"), false}); }
    }
    QStringList names;
    int row = 0;
    for (const auto& source : sources_) {
        if (old && old->output == source.output && old->result.invocation.node == source.result.invocation.node) {
            row = static_cast<int>(names.size());
        }
        names.append(source.label);
    }
    panel_->set_sources(names, names.isEmpty() ? -1 : row, [this](int i) -> Result<QImage> {
        if (!run_ || i < 0 || static_cast<std::size_t>(i) >= sources_.size()) {
            return Diagnostic{ErrorCode::ResultIdentityMismatch, Severity::Error, {}, "Module preview expired."};
        }
        return workspace_thumbnail(*run_, sources_[i], layout_source());
    });
    render();
}

void ModulePreview::render()
{
    const auto index = panel_->selected_source();
    if (!consumer_ || !run_ || index < 0 || static_cast<std::size_t>(index) >= sources_.size()) {
        panel_->clear_frame();
        panel_->set_provenance(tr("本次调用没有可显示的图像"));
        return;
    }
    const auto& source = sources_[index];
    const auto shown = input_ && source.result == consumer_ && !source.output ? panel_->set_frame(*input_)
        : show_run_image(*panel_, *run_, source.result.invocation, source.output, &layout_source(), false, consumer_->invocation);
    if (const auto* issue = std::get_if<Diagnostic>(&shown)) {
        panel_->clear_frame();
        panel_->set_provenance(QString::fromStdString(issue->message));
        return;
    }
    auto text = tr("第 %1 轮 · 调用 %2 · %3").arg(consumer_->run.run.value())
        .arg(consumer_->invocation.invocation.value()).arg(source.label);
    if (previous_) { text += tr(" · 结果来自此前配置"); }
    panel_->set_provenance(text);
}
} // namespace visionpro::ui
