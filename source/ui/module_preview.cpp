#include "module_preview.hpp"
#include "preview_image.hpp"
#include "control_graph_model.hpp"
#include "image_panel.hpp"
#include "run_panel.hpp"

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

std::vector<DisplayReading> display_readings(const Solution& layout, const Workflow& flow,
    const ToolRegistry& registry, const std::optional<RunHandle>& run, std::optional<ExecutionScopeId> scope)
{
    std::vector<DisplayReading> readings;
    for (const auto& node : flow.nodes) {
        const auto* placement = find_placement(layout, flow.id, node.id);
        if (!placement || placement->debug.outputs.empty()) { continue; }
        const auto* config = std::get_if<ToolConfiguration>(&node.configuration);
        const auto* tool = config ? registry.find_descriptor(config->type) : nullptr;
        if (!tool || tool->config_version != config->config_version) { continue; }
        const auto schema = specialize_tool(*tool, node);
        std::optional<NodeResult> result;
        if (run) {
            if (const auto call = module_invocation(*run, {flow.id, node.id}, scope)) {
                const auto record = run->lookup(*call);
                if (const auto* value = std::get_if<std::optional<NodeResult>>(&record)) { result = *value; }
            }
        }
        for (const auto& output : placement->debug.outputs) {
            const auto port = std::ranges::find_if(schema.outputs, [&](const auto& field) { return field.id == output.id; });
            if (port == schema.outputs.end() || is_preview_channel(port->type)) { continue; }
            QString name = QString::fromStdString(port->display_name);
            if (output.include_node_name) { name.prepend(QString::fromStdString(node.name) + "."); }
            QString text = run ? QObject::tr("无有效输出") : QObject::tr("等待执行");
            if (result && result->data().status == ExecutionStatus::Succeeded) {
                const auto& values = result->data().outputs;
                const auto slot = std::ranges::find(values, output.id, &OutputSlot::id);
                if (slot != values.end()) {
                    if (const auto* data = std::get_if<DataValue>(&slot->content)) { text = shared_value_text(*data); }
                }
            }
            readings.push_back({node.id, output.id, name, text});
        }
    }
    return readings;
}

ModulePreview::ModulePreview(QWidget* parent, const ControlGraphModel& model)
    : QWidget(parent), model_(model), panel_(new ImagePanel(this))
{
    setObjectName("modulePreview");
    panel_->setObjectName("modulePreviewImage");
    panel_->enable_narrow_preview();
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
    const bool same_node = consumer_ && consumer_->run.snapshot.session == identity.run.snapshot.session
        && consumer_->run.workflow == identity.run.workflow
        && consumer_->invocation.node == identity.invocation.node;
    const int index = panel_->selected_source();
    const auto old = same_node && index >= 0 && static_cast<std::size_t>(index) < sources_.size()
        ? std::optional{sources_[index]} : std::nullopt;
    run_ = run;
    consumer_ = identity;
    live_ = live;
    previous_ = previous;
    generation_ = generation;
    sources_ = module_image_sources(*run, *result);
    QStringList names;
    int row = preferred_image_source(*run, sources_);
    for (const auto& source : sources_) {
        if (old && old->same_channel(source)) { row = static_cast<int>(names.size()); }
        names.append(source.label);
    }
    panel_->set_sources(names, row, [this](int i) -> Result<QImage> {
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
        panel_->set_provenance(sources_.empty() ? tr("本次调用没有可显示的图像") : tr("未指定参考图，请选择要查看的输入图像"));
        return;
    }
    const auto& source = sources_[index];
    const auto shown = show_image_source(*panel_, *run_, source, consumer_->invocation, &layout_source());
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
