#include "run_image.hpp"

#include "image_panel.hpp"
#include "image_output_settings.hpp"
#include "image_source_fields.hpp"
#include "toolbox_catalog.hpp"
#include "class_palette.hpp"

#include <visionpro/core/schema_id_factory.hpp>
#include <visionpro/workflow/run_handle.hpp>

#include <algorithm>
#include <limits>
#include <ranges>
#include <tuple>
#include <unordered_set>
#include <utility>

namespace visionpro::ui {
namespace {
using namespace core;
using namespace workflow;

Diagnostic issue(ErrorCode code, std::string text) { return {code, Severity::Error, {}, std::move(text)}; }

const ToolConfiguration* run_tool(const RunHandle& run, const NodeId& node)
{
    const auto* flow = find_workflow(run.request().snapshot().solution(), run.identity().workflow);
    const auto* configured = flow ? find_node(*flow, node) : nullptr;
    return configured ? std::get_if<ToolConfiguration>(&configured->configuration) : nullptr;
}

bool version_one_tool(const ToolConfiguration* tool, std::string_view type)
{
    return tool && tool->config_version == 1 && tool->type.text() == type;
}

Result<DataValue> available_output(const OutputSlot* slot)
{
    if (!slot) { return issue(ErrorCode::UnknownTarget, "The selected result has no such output."); }
    if (const auto* invalid = std::get_if<InvalidOutput>(&slot->content)) { return invalid->diagnostic; }
    if (const auto* value = std::get_if<DataValue>(&slot->content)) { return *value; }
    return issue(ErrorCode::InputUnavailable, "The selected output was not produced by this invocation.");
}

struct TracedImage {
    ImageHandle image;
    IndexSource source;
};

struct TracedValue {
    DataValue value;
    IndexSource source;
    std::optional<InvocationKey> producer{};
};

Result<TracedValue> selected_value(const DataValue& input, IndexSource source)
{
    // The resolver applies these steps without implicitly unwrapping Optional values.
    const auto& selector = std::visit([](const auto& ref) -> const FixedSelector& { return ref.selector; }, source);
    auto selected = std::optional{input};
    for (const auto& step : selector) {
        if (const auto* field = std::get_if<FieldSelection>(&step)) { selected = selected->select_field(field->field); }
        else {
            const auto index = std::get<ElementSelection>(step).index;
            const auto* list = selected->elements();
            selected = list && index < list->size() ? std::optional{(*list)[index]} : std::nullopt;
        }
        if (!selected) { return issue(ErrorCode::InvalidSelector, "The recorded input selector no longer resolves."); }
    }
    return TracedValue{*selected, std::move(source)};
}

Result<TracedValue> produced_value(const RunHandle& run, const ResultTrace& trace, const FixedSelector& path)
{
    if (trace.run != run.identity() || trace.reference.workflow != run.identity().workflow) {
        return issue(ErrorCode::ResultIdentityMismatch, "The recorded image comes from another run.");
    }
    if (!trace.invocation || !trace.attempt) {
        return issue(ErrorCode::InputUnavailable, "The recorded image has no exact output, invocation and attempt.");
    }
    const InvocationKey producer{trace.run.run, trace.reference.node, trace.scope, *trace.invocation};
    const auto queried = run.lookup(producer);
    if (const auto* failure = std::get_if<Diagnostic>(&queried)) { return *failure; }
    const auto& source = std::get<std::optional<NodeResult>>(queried);
    if (!source) { return issue(ErrorCode::InputUnavailable, "The recorded image source has no published result."); }
    // RunHandle::lookup checks the run, node, scope and invocation key.
    if (source->data().identity.attempt != *trace.attempt) {
        return issue(ErrorCode::ResultIdentityMismatch, "The published image does not match the recorded attempt.");
    }
    const IndexOutputReference ref{trace.reference.workflow, trace.reference.node, trace.reference.output, path};
    if (const auto* output = std::get_if<OutputId>(&ref.output)) {
        const auto* slot = source->output(*output);
        if (slot) { if (const auto* invalid = std::get_if<InvalidOutput>(&slot->content)) { return invalid->diagnostic; } }
    }
    const auto value = project_output_value(*source, std::get<OutputReference>(index_binding_source(ref)));
    if (const auto* failure = std::get_if<Diagnostic>(&value)) { return *failure; }
    return TracedValue{std::get<DataValue>(value), ref, producer};
}

Result<TracedValue> fixed_value(const RunHandle& run, IndexInputReference source, InputOrigin origin)
{
    const auto* fixed = run.request().input(source.input);
    if (!fixed || fixed->origin != origin) {
        return issue(ErrorCode::InputUnavailable, "The recorded image does not match a fixed run input.");
    }
    return selected_value(fixed->value, std::move(source));
}

Result<FixedSelector> traced_selector(const Selector& selector, const RunBindingTrace& binding, std::size_t source_index)
{
    FixedSelector result;
    for (std::size_t i = 0; i < selector.size(); ++i) {
        const auto& step = selector[i];
        if (const auto* field = std::get_if<FieldSelection>(&step)) { result.emplace_back(*field); }
        else if (const auto* fixed = std::get_if<ElementSelection>(&step)) { result.emplace_back(*fixed); }
        else {
            const auto trace = std::ranges::find_if(binding.sources, [&](const SourceTrace& entry) {
                return entry.source_index == source_index && entry.selector_step == i;
            });
            if (trace == binding.sources.end() || !trace->index_value || !std::in_range<std::size_t>(*trace->index_value)) {
                return issue(ErrorCode::InvalidSelector, "The input has no recorded index for this image selector.");
            }
            result.emplace_back(ElementSelection{static_cast<std::size_t>(*trace->index_value)});
        }
    }
    return result;
}

Result<const SourceTrace*> input_source(const RunNodeProgress& node, const Workflow& flow, const InputId& input, FixedSelector& path)
{
    const auto binding = std::ranges::find(node.bindings, BindingTarget{input}, &RunBindingTrace::target);
    if (binding == node.bindings.end() || binding->sources.empty()) {
        return issue(ErrorCode::InputUnavailable, "The selected input has no recorded source.");
    }
    const auto* configured = find_node(flow, node.node);
    if (!configured) { return issue(ErrorCode::UnknownTarget, "The image consumer is absent from the snapshot."); }
    const auto policy = std::ranges::find(configured->bindings, BindingTarget{input}, &Binding::target);
    std::size_t position = 0;
    if (!std::holds_alternative<IndependentInputTrace>(binding->sources.front().origin) && policy != configured->bindings.end()
        && policy->cardinality == BindingCardinality::MultipleSources) {
        const auto* index = path.empty() ? nullptr : std::get_if<ElementSelection>(&path.front());
        if (!index) { return issue(ErrorCode::InvalidSelector, "The image path requires a list index."); }
        position = index->index;
        path.erase(path.begin());
    }
    std::unordered_set<std::size_t> omitted;
    for (const auto& source : binding->sources) {
        if (source.accepted_absence) { omitted.insert(source.source_index); }
    }
    for (const auto& source : binding->sources) {
        if (!source.selector_step && !omitted.contains(source.source_index)) {
            if (position == 0) {
                const Selector* selector = nullptr;
                if (const auto* result = std::get_if<ResultTrace>(&source.origin)) { selector = &result->reference.selector; }
                if (const auto* capture = std::get_if<PublicInputTrace>(&source.origin)) { selector = &capture->reference.selector; }
                if (const auto* global = std::get_if<GlobalReadTrace>(&source.origin)) { selector = &global->selector; }
                if (selector) {
                    auto fixed = traced_selector(*selector, *binding, source.source_index);
                    if (const auto* failure = std::get_if<Diagnostic>(&fixed)) { return *failure; }
                    const auto& steps = std::get<FixedSelector>(fixed);
                    path.insert(path.begin(), steps.begin(), steps.end());
                }
                return &source;
            }
            --position;
        }
    }
    return issue(ErrorCode::InputUnavailable, "The selected image has no available source.");
}

Result<TracedValue> traced_input_value(const RunHandle& run, const RunProgress& progress, InvocationKey call, InputId input)
{
    const auto* flow = find_workflow(run.request().snapshot().solution(), run.identity().workflow);
    if (!flow) { return issue(ErrorCode::UnknownTarget, "The image workflow is absent from the snapshot."); }
    FixedSelector path;
    for (std::size_t depth = 0; depth <= progress.groups.size() + progress.iterations.size(); ++depth) {
        const auto node = std::ranges::find(progress.nodes, std::optional{call}, &RunNodeProgress::invocation);
        if (node == progress.nodes.end()) { return issue(ErrorCode::InputUnavailable, "The image invocation has no recorded inputs."); }
        const auto source = input_source(*node, *flow, input, path);
        if (const auto* failure = std::get_if<Diagnostic>(&source)) { return *failure; }
        const auto& origin = std::get<const SourceTrace*>(source)->origin;
        if (const auto* constant = std::get_if<ConstantTrace>(&origin)) {
            const auto* owner = find_node(*flow, node->node);
            const ConfigValue* fixed = nullptr;
            if (constant->defaulted && owner) {
                const auto* tool = run.request().snapshot().find_tool(*owner);
                if (tool) {
                    const auto port = std::ranges::find(tool->inputs, input, &InputDescriptor::id);
                    if (port != tool->inputs.end() && port->default_value) { fixed = &*port->default_value; }
                }
            } else if (owner) {
                const auto binding = std::ranges::find(owner->bindings, BindingTarget{input}, &Binding::target);
                const auto index = std::get<const SourceTrace*>(source)->source_index;
                if (binding != owner->bindings.end() && index < binding->sources.size()) {
                    fixed = std::get_if<ConfigValue>(&binding->sources[index]);
                }
            }
            if (!fixed) { return issue(ErrorCode::InputUnavailable, "The recorded constant is unavailable."); }
            const auto value = materialize_constant(*fixed);
            if (const auto* failure = std::get_if<Diagnostic>(&value)) { return *failure; }
            return selected_value(std::get<DataValue>(value), IndexInputReference{flow->id, call.node, input, path});
        }
        if (const auto* result = std::get_if<ResultTrace>(&origin)) { return produced_value(run, *result, path); }
        if (const auto* global = std::get_if<GlobalReadTrace>(&origin)) {
            const auto values = run.request().globals();
            const auto entry = std::ranges::find(values, global->variable, &GlobalVariableEntry::variable);
            if (entry == values.end() || entry->revision != global->revision) {
                return issue(ErrorCode::ResultIdentityMismatch, "The recorded global image does not match the run's global snapshot.");
            }
            return selected_value(entry->current_value, IndexGlobalReference{global->variable, {}, path});
        }
        if (const auto* fixed = std::get_if<IndependentInputTrace>(&origin)) {
            const auto* target = std::get_if<NodeTarget>(&run.request().target());
            if (!target || target->node != call.node || fixed->run != run.identity() || fixed->input != input) {
                return issue(ErrorCode::ResultIdentityMismatch, "The recorded debug image does not match the selected target.");
            }
            return fixed_value(run, {flow->id, call.node, input, path}, fixed->origin);
        }
        const auto* capture = std::get_if<PublicInputTrace>(&origin);
        if (!capture) { return issue(ErrorCode::InputUnavailable, "The recorded input source cannot provide a display image."); }
        if (capture->run != run.identity() || capture->reference.workflow != flow->id || capture->scope != call.scope) {
            return issue(ErrorCode::ResultIdentityMismatch, "The recorded public image is outside this invocation's scope.");
        }
        input = capture->reference.input;
        if (!capture->reference.group && std::holds_alternative<WorkflowTarget>(run.request().target())) {
            return fixed_value(run, {flow->id, {}, input, path}, capture->origin);
        }
        const auto group = std::ranges::find(progress.groups, call.scope, &RunGroupCall::scope);
        const auto loop = std::ranges::find(progress.iterations, call.scope, &RunLoopIteration::scope);
        if (group != progress.groups.end() && group->group.node == capture->reference.group) { call = group->group; }
        else if (loop != progress.iterations.end() && loop->loop.node == capture->reference.group) { call = loop->loop; }
        else { return issue(ErrorCode::ResultIdentityMismatch, "The public input has no matching enclosing invocation."); }
    }
    return issue(ErrorCode::InvalidContainment, "The recorded image scope path contains a cycle.");
}

Result<TracedImage> traced_input_image(const RunHandle& run, InvocationKey call, std::string_view port)
{
    const auto inspected = run.inspect();
    if (const auto* failure = std::get_if<Diagnostic>(&inspected)) { return *failure; }
    const auto traced = traced_input_value(run, std::get<RunProgress>(inspected), call, source_key<InputId>(port));
    if (const auto* failure = std::get_if<Diagnostic>(&traced)) { return *failure; }
    const auto& value = std::get<TracedValue>(traced);
    const auto* frame = value.value.as_image();
    if (!frame) { return issue(ErrorCode::TypeMismatch, "The recorded input does not select an Image."); }
    return TracedImage{frame->image, value.source};
}

const OutputSlot* display_output(const NodeResult& result)
{
    const auto& outputs = result.data().outputs;
    const auto found = std::ranges::find_if(outputs, [](const OutputSlot& output) {
        const auto* value = std::get_if<DataValue>(&output.content);
        return value && (value->as_image() || value->as_raster_mask() || value->type() == class_map_type());
    });
    return found != outputs.end() ? &*found : nullptr;
}

Result<QImage> sample_thumbnail(const ImageHandle& image, const RasterMask* mask, const ClassPalette* palette,
    QRgb tint = qRgba(16, 211, 166, 100))
{
    const bool mono = image.format() == PixelFormat{PixelDepth::UInt8, ChannelOrder::Mono};
    const bool rgb = image.format() == PixelFormat{PixelDepth::UInt8, ChannelOrder::RGB};
    if (!mono && !rgb && image.format() != PixelFormat{PixelDepth::UInt8, ChannelOrder::BGR}) {
        return issue(ErrorCode::UnsupportedPixelFormat, "Preview supports Mono8, BGR8 and RGB24 images.");
    }
    if (image.width() > (std::numeric_limits<int>::max)() || image.height() > (std::numeric_limits<int>::max)()) {
        return issue(ErrorCode::SizeOverflow, "Preview dimensions exceed the display range.");
    }
    if (mask) {
        auto checked = validate_raster_mask(*mask, image);
        if (const auto* error = std::get_if<Diagnostic>(&checked)) { return *error; }
        if (mask->mapping.transform || mask->pixels.format() != PixelFormat{PixelDepth::UInt8, ChannelOrder::Mono}) {
            return issue(ErrorCode::InvalidMask, "Preview requires a directly mapped Mono8 member mask.");
        }
    }
    const QSize source_size(static_cast<int>(image.width()), static_cast<int>(image.height()));
    auto size = source_size.scaled({80, 48}, Qt::KeepAspectRatio).expandedTo({1, 1});
    QImage preview(size, QImage::Format_RGB32);
    if (preview.isNull()) { return issue(ErrorCode::InvalidImage, "Could not allocate the preview image."); }
    const auto blend = [alpha = qAlpha(tint)](int base, int layer) { return (base * (255 - alpha) + layer * alpha + 127) / 255; };
    for (int y = 0; y < size.height(); ++y) {
        const auto sy = static_cast<std::size_t>(y) * image.height() / size.height();
        const auto row = image.row(sy);
        if (const auto* error = std::get_if<Diagnostic>(&row)) { return *error; }
        const auto pixels = std::get<std::span<const std::byte>>(row);
        std::span<const std::byte> members;
        if (mask) {
            const auto member_row = mask->pixels.row(sy);
            if (const auto* error = std::get_if<Diagnostic>(&member_row)) { return *error; }
            members = std::get<std::span<const std::byte>>(member_row);
        }
        auto* target = reinterpret_cast<QRgb*>(preview.scanLine(y));
        for (int x = 0; x < size.width(); ++x) {
            const auto sx = static_cast<std::size_t>(x) * image.width() / size.width();
            QRgb color;
            if (mono) {
                const auto gray = std::to_integer<std::uint8_t>(pixels[sx]);
                color = palette ? class_color(*palette, gray).rgb() : qRgb(gray, gray, gray);
            } else {
                const auto* channels = pixels.data() + sx * 3;
                color = qRgb(std::to_integer<int>(channels[rgb ? 0 : 2]), std::to_integer<int>(channels[1]), std::to_integer<int>(channels[rgb ? 2 : 0]));
            }
            if (mask) {
                const auto value = std::to_integer<std::uint8_t>(members[sx]);
                if (mask->valid_pixels.mode == MaskValueMode::NonZero ? value != 0 : value >= mask->valid_pixels.threshold) {
                    color = qRgb(blend(qRed(color), qRed(tint)), blend(qGreen(color), qGreen(tint)), blend(qBlue(color), qBlue(tint)));
                }
            }
            target[x] = color;
        }
    }
    return preview;
}
// Pixel-preserving tools may publish different buffers for the same acquisition.
// Follow their recorded input identities to distinguish two cameras using the same frame name.
std::optional<ImageHandle> display_image_origin(const RunHandle& run, const RunProgress& progress, InvocationKey call,
    std::optional<ImageHandle> image = {})
{
    std::set<InvocationKey> visited;
    while (visited.insert(call).second) {
        const auto* tool = run_tool(run, call.node);
        const bool binary = version_one_tool(tool, "visionpro.image.blob");
        if (!binary && !is_image_threshold(tool) && !version_one_tool(tool, "visionpro.locate.blob_analysis")
            && !version_one_tool(tool, "visionpro.measure.color_mean")) { break; }
        auto traced = traced_input_value(run, progress, call, source_key<InputId>(binary ? "binary" : "image"));
        const auto* value = std::get_if<TracedValue>(&traced);
        if (!value || !value->value.as_image()) { return {}; }
        image = value->value.as_image()->image;
        if (!value->producer) { break; }
        call = *value->producer;
    }
    return image;
}

const RunNodeProgress* display_call(const RunProgress& progress, const NodeId& node, const ExecutionScopeId& scope)
{
    const RunNodeProgress* found = nullptr;
    for (const auto& row : progress.nodes) {
        if (row.node != node || !row.invocation || row.invocation->scope != scope) { continue; }
        if (found) { return nullptr; }
        found = &row;
    }
    return found;
}

std::optional<DataValue> display_value(const RunHandle& run, const InvocationKey& selected,
    const IndexOutputReference& source, const ValueSemantics& semantics)
{
    if (run.identity().workflow != source.workflow) { return {}; }
    auto call = selected;
    if (source.node != selected.node) {
        const auto* flow = find_workflow(run.request().snapshot().solution(), source.workflow);
        const auto inspected = run.inspect();
        const auto* progress = std::get_if<RunProgress>(&inspected);
        if (!flow || !progress) { return {}; }
        std::set<ControlLinkId> arrived;
        for (const auto& link : progress->control_links) {
            const bool same_scope = link.scope ? *link.scope == selected.scope : selected.scope.value() == 0;
            if (same_scope && link.status == ControlLinkStatus::Arrived) { arrived.insert(link.link); }
        }
        if (!preceding_nodes(*flow, selected.node, &arrived).contains(source.node)) { return {}; }
        const auto* producer = display_call(*progress, source.node, selected.scope);
        if (!producer) { return {}; }
        call = *producer->invocation;
    }
    const auto record = run.lookup(call);
    const auto* published = std::get_if<std::optional<NodeResult>>(&record);
    if (!published || !*published) { return {}; }
    const auto reference = std::get<OutputReference>(index_binding_source(source));
    const auto projected = project_output_value(**published, reference, semantics);
    const auto* value = std::get_if<DataValue>(&projected);
    return value ? std::optional{*value} : std::nullopt;
}
} // namespace

DisplayValueReader display_value_reader(const RunHandle& run, const InvocationKey& consumer)
{
    return [run, consumer](const IndexOutputReference& source, const ValueSemantics& semantics) {
        return display_value(run, consumer, source, semantics);
    };
}

std::optional<ImageHandle> invocation_input_image(const RunHandle& run, const InvocationKey& invocation)
{
    const auto traced = traced_input_image(run, invocation, "image");
    const auto* input = std::get_if<TracedImage>(&traced);
    return input ? std::optional{input->image} : std::nullopt;
}

std::optional<DataValue> inherited_preview_output(const RunHandle& run, const InvocationKey& consumer,
    const InheritedRegion& source)
{
    if (source.workflow != run.identity().workflow || consumer.workflow_run != run.identity().run) { return {}; }
    const auto state = run.inspect();
    const auto* progress = std::get_if<RunProgress>(&state);
    if (!progress) { return {}; }
    const auto call = std::ranges::find(progress->nodes, std::optional{consumer}, &RunNodeProgress::invocation);
    if (call == progress->nodes.end()) { return {}; }
    std::optional<ResultIdentity> recorded;
    for (const auto& binding : call->bindings) {
        const auto region = std::ranges::find(binding.regions, source, &ResolvedRegionReference::reference);
        if (region != binding.regions.end()) { recorded = region->identity; break; }
    }
    std::optional<InvocationKey> producer;
    if (recorded) { producer = recorded->invocation; }
    else {
        // A newly edited reference has no binding trace yet. Require a unique producer in this call's scope.
        for (const auto& row : progress->nodes) {
            if (row.node != source.node || row.status != ExecutionStatus::Succeeded
                || !row.invocation || row.invocation->scope != consumer.scope) { continue; }
            if (producer) { return {}; }
            producer = row.invocation;
        }
    }
    if (!producer) { return {}; }
    if (!source.transform) {
        const auto source_image = display_image_origin(run, *progress, *producer);
        if (source_image && source_image != display_image_origin(run, *progress, consumer)) { return {}; }
    }
    const auto found = run.lookup(*producer);
    const auto* result = std::get_if<std::optional<NodeResult>>(&found);
    if (!result || !*result || (recorded && (**result).data().identity != *recorded)) { return {}; }
    const auto* slot = (**result).output(source.output);
    const auto* value = slot ? std::get_if<DataValue>(&slot->content) : nullptr;
    return value ? std::optional{*value} : std::nullopt;
}

std::vector<FixedToolInput> formatting_preview_inputs(const RunHandle& run, const InvocationKey& invocation, const Node& draft_node)
{
    std::vector<FixedToolInput> inputs;
    const auto& snapshot = run.request().snapshot();
    const auto* flow = find_workflow(snapshot.solution(), run.identity().workflow);
    const auto* saved = flow ? find_node(*flow, invocation.node) : nullptr;
    const bool compatible = (is_formatting(saved) && is_formatting(&draft_node)) || (is_send_data(saved) && is_send_data(&draft_node));
    if (!compatible || draft_node.id != invocation.node) { return inputs; }
    const auto inspected = run.inspect();
    const auto* progress = std::get_if<RunProgress>(&inspected);
    if (!progress) { return inputs; }
    const auto call = std::ranges::find(progress->nodes, std::optional{invocation}, &RunNodeProgress::invocation);
    if (call == progress->nodes.end() || call->status != ExecutionStatus::Succeeded) { return inputs; }
    const auto* descriptor = snapshot.find_tool(*saved);
    if (!descriptor) { return inputs; }
    for (const auto& port : descriptor->inputs) {
        const BindingTarget target{port.id};
        const auto before = std::ranges::find(saved->bindings, target, &Binding::target);
        const auto after = std::ranges::find(draft_node.bindings, target, &Binding::target);
        if ((before == saved->bindings.end()) != (after == draft_node.bindings.end())) { continue; }
        if (before != saved->bindings.end() && (before->sources != after->sources || before->conversion != after->conversion
            || before->cardinality != after->cardinality || before->availability.accepted_absence != after->availability.accepted_absence)) { continue; }
        const auto binding = std::ranges::find(call->bindings, target, &RunBindingTrace::target);
        if (binding == call->bindings.end()) { continue; }
        if (port.type.kind() == TypeKind::Optional && std::ranges::any_of(binding->sources, [](const SourceTrace& s) { return !s.selector_step && s.accepted_absence.has_value(); })) {
            inputs.push_back({port.id, DataValue::none(*port.type.element_type())});
            continue;
        }
        const auto traced = traced_input_value(run, *progress, invocation, port.id);
        const auto* value = std::get_if<TracedValue>(&traced);
        if (!value) { continue; }
        if (port.type.kind() == TypeKind::Optional && value->value.type() == *port.type.element_type()) { inputs.push_back({port.id, DataValue::some(value->value)}); }
        else if (value->value.type() == port.type) { inputs.push_back({port.id, value->value}); }
    }
    return inputs;
}

std::vector<WorkspaceImageSource> workspace_image_sources(const RunHandle& run, const NodeResult& selected)
{
    std::vector<WorkspaceImageSource> sources;
    const auto& identity = selected.data().identity;
    const auto* flow = find_workflow(run.request().snapshot().solution(), run.identity().workflow);
    if (!flow || selected.data().status != ExecutionStatus::Succeeded) { return sources; }
    const auto append = [&](const NodeResult& record, const OutputSlot* referenced, bool upstream) {
        const auto& result = record.data();
        const auto* node = find_node(*flow, result.identity.invocation.node);
        if (!node || result.status != ExecutionStatus::Succeeded) { return; }
        auto name = QString::fromStdString(node->name);
        if (upstream) { name.prepend(QStringLiteral("来源图 · ")); }
        const auto* tool = std::get_if<ToolConfiguration>(&node->configuration);
        if (is_blob_analysis(node) && !referenced) {
            sources.push_back({result.identity, {}, name + QObject::tr(" · 实际输入"), upstream});
            for (const auto& [id, label] : {std::pair{"binary_image", "二值图"}, {"blob_image", "Blob 图"}, {"mask_image", "区域掩膜"}}) {
                const auto port = source_key<OutputId>(id);
                const auto* slot = record.output(port);
                const auto published = slot && std::holds_alternative<DataValue>(slot->content);
                sources.push_back({result.identity, port, name + QStringLiteral(" · ") + QObject::tr(label)
                    + (published ? QString{} : QObject::tr("（未启用或未产出）")), upstream});
            }
            return;
        }
        if (version_one_tool(tool, "visionpro.image.blob") || version_one_tool(tool, "visionpro.measure.color_mean")) {
            sources.push_back({result.identity, {}, name + QStringLiteral(" · 检测图"), upstream});
            return;
        }
        for (const auto& slot : result.outputs) {
            if (referenced && &slot != referenced) { continue; }
            const auto* value = std::get_if<DataValue>(&slot.content);
            if (value && (value->as_image() || value->as_raster_mask() || value->type() == class_map_type())) {
                auto channel = QString::fromUtf8(slot.id.text());
                if (is_image_threshold(tool)) {
                    // The image and geometry ports share the same ROI membership pixels.
                    if (!referenced && slot.id.text() == "roi_mask" && record.output(source_key<OutputId>("mask_image"))) { continue; }
                    channel = display_field(channel);
                } else if (is_image_source(node)) {
                    channel = display_field(channel);
                    const auto* filename = record.output(source_key<OutputId>("file_name"));
                    const auto* file_value = filename ? std::get_if<DataValue>(&filename->content) : nullptr;
                    if (source_flag(*node, "show_name", true) && file_value && file_value->as_string()) {
                        channel += QStringLiteral(" · ") + QString::fromUtf8(*file_value->as_string());
                    }
                }
                sources.push_back({result.identity, slot.id, name + QStringLiteral(" · ") + channel, upstream});
            }
        }
    };
    append(selected, nullptr, false);
    const auto* consumer = find_node(*flow, identity.invocation.node);
    if (is_image_output(consumer)) { return sources; }
    if (!sources.empty()) { return sources; }
    const auto inspected = run.inspect();
    const auto* progress = std::get_if<RunProgress>(&inspected);
    if (!progress) { return sources; }
    const auto call = std::ranges::find(progress->nodes, std::optional{identity.invocation}, &RunNodeProgress::invocation);
    if (call == progress->nodes.end()) { return sources; }
    for (const auto& binding : call->bindings) {
        for (const auto& source : binding.sources) {
            const auto* trace = std::get_if<ResultTrace>(&source.origin);
            if (source.selector_step || source.accepted_absence || !trace || trace->run != run.identity()
                || trace->reference.workflow != flow->id || !trace->attempt || !trace->invocation) { continue; }
            const auto* output = std::get_if<OutputId>(&trace->reference.output);
            if (!output) { continue; }
            const auto producer = run.lookup({run.identity().run, trace->reference.node, trace->scope, *trace->invocation});
            const auto* found = std::get_if<std::optional<NodeResult>>(&producer);
            if (!found || !*found || (*found)->data().identity.attempt != *trace->attempt) { continue; }
            const auto* slot = (*found)->output(*output);
            if (slot && std::holds_alternative<DataValue>(slot->content)) {
                // A numeric condition's source refers to a measurement on this exact producer call.
                append(**found, is_condition_detection(consumer) ? nullptr : slot, true);
            }
        }
    }
    // A producer can supply several measured scalars to the same judgement.
    std::vector<WorkspaceImageSource> unique;
    for (auto& source : sources) {
        if (std::ranges::none_of(unique, [&](const auto& prior) {
                return prior.result == source.result && prior.output == source.output;
            })) { unique.push_back(std::move(source)); }
    }
    return unique;
}

Result<QImage> workspace_thumbnail(const RunHandle& run, const WorkspaceImageSource& source, const Solution& display_config)
{
    const auto queried = run.lookup(source.result.invocation);
    if (const auto* error = std::get_if<Diagnostic>(&queried)) { return *error; }
    const auto& record = std::get<std::optional<NodeResult>>(queried);
    if (!record || record->data().identity != source.result) {
        return issue(ErrorCode::ResultIdentityMismatch, "The image preview has no matching result.");
    }
    const auto mask = [&]() -> const RasterMask* {
        const auto* slot = record->output(std::get<OutputId>(SchemaIdFactory::parse<OutputId>("roi_mask")));
        const auto* value = slot ? std::get_if<DataValue>(&slot->content) : nullptr;
        return value ? value->as_raster_mask() : nullptr;
    };
    const auto* tool = run_tool(run, source.result.invocation.node);
    if (!source.output) {
        const bool blob = version_one_tool(tool, "visionpro.image.blob");
        auto traced = traced_input_image(run, source.result.invocation, blob ? "binary" : "image");
        if (const auto* error = std::get_if<Diagnostic>(&traced)) { return *error; }
        const bool analysis = version_one_tool(tool, "visionpro.locate.blob_analysis");
        return sample_thumbnail(std::get<TracedImage>(traced).image, blob || analysis ? nullptr : mask(), nullptr);
    }
    const auto available = available_output(record->output(*source.output));
    if (const auto* error = std::get_if<Diagnostic>(&available)) { return *error; }
    const auto& value = std::get<DataValue>(available);
    if (const auto* image = value.as_image()) {
        const bool threshold = is_image_threshold(tool) && source.output->text() == "binary";
        if (threshold) {
            const auto* placement = find_placement(display_config, source.result.run.workflow, source.result.invocation.node);
            const auto layer = placement && placement->threshold_display ? placement->threshold_display->mask : ThresholdDisplay{}.mask;
            auto tint = overlay_color(layer.style, "#10D3A6", record->data().status == ExecutionStatus::Succeeded);
            tint.setAlphaF(layer.style.opacity / 100.0F);
            return sample_thumbnail(image->image, layer.visible ? mask() : nullptr, nullptr, tint.rgba());
        }
        return sample_thumbnail(image->image, nullptr, nullptr);
    }
    if (const auto* raster = value.as_raster_mask()) { return sample_thumbnail(raster->pixels, nullptr, nullptr); }
    if (value.type() == class_map_type()) {
        const auto* pixels = value.field(std::get<FieldId>(SchemaIdFactory::parse<FieldId>("pixels")));
        if (pixels && pixels->as_image()) {
            const auto* placement = find_placement(display_config, source.result.run.workflow, source.result.invocation.node);
            static const ClassPalette defaults;
            return sample_thumbnail(pixels->as_image()->image, nullptr, placement ? &placement->class_palette : &defaults);
        }
    }
    return issue(ErrorCode::TypeMismatch, "The selected result has no preview image.");
}

static Result<std::monostate> show_image_channel(ImagePanel& panel, const RunHandle& run, const InvocationKey& invocation,
    const std::optional<OutputId>& output, const Solution* display_config, bool exact_port, bool background)
{
    const auto queried = run.lookup(invocation);
    if (const auto* failure = std::get_if<Diagnostic>(&queried)) { return *failure; }
    const auto& selected = std::get<std::optional<NodeResult>>(queried);
    if (!selected) { return issue(ErrorCode::InputUnavailable, "The selected invocation has no published result."); }
    const auto* tool = run_tool(run, invocation.node);
    if (background) {
        if (!output) {
            const auto input = traced_input_image(run, invocation, version_one_tool(tool, "visionpro.image.blob") ? "binary" : "image");
            if (const auto* failure = std::get_if<Diagnostic>(&input)) { return *failure; }
            const auto& traced = std::get<TracedImage>(input);
            return panel.set_frame(traced.image, RunImageSource{run.identity().snapshot.session, run.identity().workflow, invocation.node, traced.source});
        }
        const auto raw = available_output(selected->output(*output));
        if (const auto* failure = std::get_if<Diagnostic>(&raw)) { return *failure; }
        const auto& value = std::get<DataValue>(raw);
        const RunImageSource channel{run.identity().snapshot.session, run.identity().workflow, invocation.node, *output};
        if (const auto* image = value.as_image()) { return panel.set_frame(image->image, channel); }
        if (const auto* mask = value.as_raster_mask()) { return panel.set_frame(mask->pixels, channel); }
    }
    if (version_one_tool(tool, "visionpro.locate.blob_analysis") && (!exact_port || output)) {
        Result<std::monostate> shown;
        if (!output) {
            const auto input = traced_input_image(run, invocation, "image");
            if (const auto* failure = std::get_if<Diagnostic>(&input)) { return *failure; }
            const auto& traced = std::get<TracedImage>(input);
            shown = panel.present_image(traced.image,
                {run.identity().snapshot.session, run.identity().workflow, invocation.node, traced.source}, &*selected, nullptr);
        } else if (output->text() == "roi_mask") {
            const auto mask = available_output(selected->output(*output));
            if (const auto* failure = std::get_if<Diagnostic>(&mask)) { return *failure; }
            const auto& pixels = std::get<DataValue>(mask).as_raster_mask()->pixels;
            shown = panel.present_image(pixels, {run.identity().snapshot.session, run.identity().workflow, invocation.node, *output}, &*selected, nullptr);
        } else {
            if (!selected->output(*output)) { return issue(ErrorCode::InputUnavailable, "此调用未启用所选图像输出。"); }
            shown = panel.present_result(*selected, *output, &*selected, nullptr);
        }
        if (std::holds_alternative<Diagnostic>(shown)) { return shown; }
        const auto& layout = display_config ? *display_config : run.request().snapshot().solution();
        return panel.set_blob_display(layout, *selected, display_value_reader(run, invocation));
    }
    const bool blob = version_one_tool(tool, "visionpro.image.blob");
    if (!exact_port && (blob || version_one_tool(tool, "visionpro.measure.color_mean"))) {
        if (output) {
            const auto value = available_output(selected->output(*output));
            if (const auto* failure = std::get_if<Diagnostic>(&value)) { return *failure; }
        }
        const auto input = traced_input_image(run, invocation, blob ? "binary" : "image");
        if (const auto* failure = std::get_if<Diagnostic>(&input)) { return *failure; }
        const auto& traced = std::get<TracedImage>(input);
        const RunImageSource source{run.identity().snapshot.session, run.identity().workflow, invocation.node, traced.source};
        return panel.present_image(traced.image, source, blob ? nullptr : &*selected, blob ? &*selected : nullptr);
    }

    const auto* slot = output ? selected->output(*output) : display_output(*selected);
    if (!slot && !output) { return issue(ErrorCode::InputUnavailable, "The selected result has no published image or raster mask."); }
    const auto value = available_output(slot);
    if (const auto* failure = std::get_if<Diagnostic>(&value)) { return *failure; }
    const auto& data = std::get<DataValue>(value);
    if (data.type() == class_map_type()) {
        auto map = read_class_map(data);
        if (const auto* failure = std::get_if<Diagnostic>(&map)) { return *failure; }
        const auto& layout = display_config ? *display_config : run.request().snapshot().solution();
        const auto* placement = find_placement(layout, run.identity().workflow, invocation.node);
        return panel.present_class_map(std::get<ClassMap>(map),
            {run.identity().snapshot.session, run.identity().workflow, invocation.node, slot->id},
            placement ? placement->class_palette : ClassPalette{});
    }
    if (data.as_image()) {
        const bool threshold = is_image_threshold(tool) && slot->id.text() == "binary";
        auto shown = panel.present_result(*selected, slot->id, threshold ? &*selected : nullptr, nullptr);
        if (!threshold || std::holds_alternative<Diagnostic>(shown)) { return shown; }
        const auto& layout = display_config ? *display_config : run.request().snapshot().solution();
        return panel.set_threshold_display(layout, selected->data().status == ExecutionStatus::Succeeded,
            display_value_reader(run, invocation));
    }
    if (const auto* mask = data.as_raster_mask()) {
        return panel.set_frame(mask->pixels, RunImageSource{run.identity().snapshot.session, run.identity().workflow, invocation.node, slot->id});
    }
    return issue(ErrorCode::TypeMismatch, "The selected output is not an Image or RasterMask.");
}

Result<std::monostate> show_run_image(ImagePanel& panel, const RunHandle& run, const InvocationKey& invocation,
    const std::optional<OutputId>& output, const Solution* display_config, bool exact_port,
    const std::optional<InvocationKey>& display_consumer)
{
    auto shown = show_image_channel(panel, run, invocation, output, display_config, exact_port, display_consumer && *display_consumer != invocation);
    if (exact_port || std::holds_alternative<Diagnostic>(shown)) { return shown; }
    const auto& consumer = display_consumer.value_or(invocation);
    const auto& snapshot = run.request().snapshot();
    const auto& layout = display_config ? *display_config : snapshot.solution();
    const auto* placement = find_placement(layout, run.identity().workflow, consumer.node);
    const auto* flow = find_workflow(snapshot.solution(), run.identity().workflow);
    if (!flow || !placement || !placement->upstream_display || consumer.workflow_run != invocation.workflow_run || consumer.scope != invocation.scope) {
        return shown;
    }
    const auto inspected = run.inspect();
    const auto* progress = std::get_if<RunProgress>(&inspected);
    if (!progress) { return shown; }
    std::set<ControlLinkId> arrived;
    for (const auto& link : progress->control_links) {
        const bool same_scope = link.scope ? *link.scope == consumer.scope : consumer.scope.value() == 0;
        if (same_scope && link.status == ControlLinkStatus::Arrived) { arrived.insert(link.link); }
    }
    const auto upstream = preceding_nodes(*flow, consumer.node, &arrived);
    const auto base_origin = display_image_origin(run, *progress, invocation, panel.frame());
    std::map<InvocationKey, std::optional<ImageHandle>> source_images;
    std::set<std::tuple<NodeId, OutputId, SchemaId>> drawn;
    QStringList unavailable;
    for (const auto& entry : *placement->upstream_display) {
        const auto* port = std::get_if<OutputId>(&entry.source.output);
        if (!entry.visible || !port || entry.source.workflow != flow->id || !entry.source.selector.empty()
            || !upstream.contains(entry.source.node) || !drawn.emplace(entry.source.node, *port, entry.item).second) { continue; }
        const auto* producer = find_node(*flow, entry.source.node);
        const auto* description = producer ? snapshot.find_tool(*producer) : nullptr;
        const auto* group = producer ? std::get_if<GroupConfiguration>(&producer->configuration) : nullptr;
        const auto* ports = description ? &description->outputs : group ? &group->interface.outputs : nullptr;
        if (!ports) { continue; }
        const auto declared = std::ranges::find(*ports, *port, &OutputDescriptor::id);
        if (declared == ports->end() || std::ranges::find(declared->display_items, entry.item) == declared->display_items.end()) { continue; }
        const auto* call = display_call(*progress, entry.source.node, consumer.scope);
        if (!call || call->status != ExecutionStatus::Succeeded) { continue; }
        if (entry.item.text() != "text") {
            auto [origin, inserted] = source_images.try_emplace(*call->invocation);
            if (inserted) { origin->second = display_image_origin(run, *progress, *call->invocation); }
            if (origin->second && (!base_origin || *origin->second != *base_origin)) {
                unavailable << QObject::tr("%1 的图形与底图来自不同图像").arg(QString::fromStdString(producer->name));
                continue;
            }
        }
        const auto result = run.lookup(*call->invocation);
        const auto* value = std::get_if<std::optional<NodeResult>>(&result);
        if (!value || !*value) { continue; }
        const auto overlay = panel.append_graphic(**value, *port, entry.item, layout, entry.style,
            display_value_reader(run, *call->invocation));
        if (const auto* error = std::get_if<Diagnostic>(&overlay)) {
            unavailable << QString::fromStdString(producer->name) + QStringLiteral(" · ") + QString::fromStdString(error->message);
        }
    }
    unavailable.removeDuplicates();
    panel.set_overlay_notice(unavailable.join(QStringLiteral(" / ")));
    return shown;
}

} // namespace visionpro::ui
