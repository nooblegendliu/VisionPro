#include "run_image.hpp"

#include "condition_inputs.hpp"
#include "image_panel.hpp"
#include "module_config.hpp"
#include "preview_image.hpp"
#include "module_display.hpp"
#include "image_output_settings.hpp"
#include "image_source_fields.hpp"
#include "toolbox_catalog.hpp"

#include <condition_detection.hpp>
#include <visionpro/core/schema_id_factory.hpp>
#include <visionpro/core/tool_execution.hpp>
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

Result<DataValue> available_output(const OutputSlot* slot)
{
    if (!slot) { return issue(ErrorCode::UnknownTarget, "The selected result has no such output."); }
    if (const auto* invalid = std::get_if<InvalidOutput>(&slot->content)) { return invalid->diagnostic; }
    if (const auto* value = std::get_if<DataValue>(&slot->content)) {
        if (const auto* data = preview_value(*value)) { return *data; }
        return issue(ErrorCode::InputUnavailable, "本次调用没有该端口的输出图像");
    }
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

const ToolDescriptor* run_descriptor(const RunHandle& run, NodeId id)
{
    const auto& snapshot = run.request().snapshot();
    const auto* flow = find_workflow(snapshot.solution(), run.identity().workflow);
    const auto* node = flow ? find_node(*flow, id) : nullptr;
    return node ? snapshot.find_tool(*node) : nullptr;
}

const InputId* display_input(const RunHandle& run, NodeId id)
{
    const auto* tool = run_descriptor(run, id);
    return tool ? preview_image_input(*tool) : nullptr;
}

// A single viewable port may be inferred. Alignment always requires the
// descriptor's explicit reference, even when WrapOptional traced a plain Image.
const InputId* geometry_input(const RunHandle& run, NodeId id)
{
    const auto* tool = run_descriptor(run, id);
    return tool && tool->image_geometry ? std::get_if<InputId>(&tool->image_geometry->reference) : nullptr;
}

QString input_name(const ToolDescriptor& tool, const InputDescriptor& port)
{
    auto name = QString::fromStdString(port.display_name);
    if (std::ranges::any_of(tool.inputs, [&](const auto& other) {
            return other.id != port.id && is_preview_channel(other.type) && other.display_name == port.display_name;
        })) { name += QStringLiteral(" (%1)").arg(QString::fromUtf8(port.id.text())); }
    return name;
}

Result<ImageHandle> consumed_pixels(const RunHandle& run, const RunProgress& progress, const InvocationKey& call, InputId port)
{
    const auto read = traced_input_value(run, progress, call, port);
    if (const auto* failure = std::get_if<Diagnostic>(&read)) { return *failure; }
    if (const auto* pixels = preview_pixels(std::get<TracedValue>(read).value)) { return *pixels; }
    return issue(ErrorCode::InputUnavailable, "本次调用没有该端口的输入图像");
}

Result<ImageHandle> consumed_pixels(const RunHandle& run, const WorkspaceImageSource& source)
{
    const auto inspected = run.inspect();
    if (const auto* failure = std::get_if<Diagnostic>(&inspected)) { return *failure; }
    return consumed_pixels(run, std::get<RunProgress>(inspected), source.result.invocation, *source.input);
}

const ToolDescriptor* graphic_tool(const RunHandle& run, NodeId id)
{
    const auto* config = run_tool(run, id);
    if (is_blob_analysis(config) || is_image_threshold(config)) { return nullptr; }
    const auto* descriptor = run_descriptor(run, id);
    return descriptor && module_display::has_output_graphics(*descriptor) ? descriptor : nullptr;
}

Result<TracedImage> traced_input_image(const RunHandle& run, InvocationKey call)
{
    const auto* port = display_input(run, call.node);
    if (!port) { return issue(ErrorCode::InputUnavailable, "The tool has no reference image input."); }
    const auto inspected = run.inspect();
    if (const auto* failure = std::get_if<Diagnostic>(&inspected)) { return *failure; }
    const auto traced = traced_input_value(run, std::get<RunProgress>(inspected), call, *port);
    if (const auto* failure = std::get_if<Diagnostic>(&traced)) { return *failure; }
    const auto& value = std::get<TracedValue>(traced);
    const auto* pixels = preview_value(value.value);
    if (!pixels) { return issue(ErrorCode::InputUnavailable, "本次调用没有该端口的输入图像"); }
    const auto* frame = pixels->as_image();
    if (!frame) { return issue(ErrorCode::TypeMismatch, "The recorded input does not select an Image."); }
    return TracedImage{frame->image, value.source};
}

const OutputSlot* display_output(const NodeResult& result)
{
    const auto& outputs = result.data().outputs;
    const auto found = std::ranges::find_if(outputs, [](const OutputSlot& output) {
        const auto* value = std::get_if<DataValue>(&output.content);
        return value && preview_pixels(*value);
    });
    return found != outputs.end() ? &*found : nullptr;
}

Result<QImage> sample_thumbnail(const ImageHandle& image, const RasterMask* mask,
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
                color = qRgb(gray, gray, gray);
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

struct LayerPixels {
    ImageHandle image;
    std::optional<FrameId> frame;
};

std::optional<LayerPixels> input_pixels(const RunHandle& run, const RunProgress& progress, const InvocationKey& call, InputId port)
{
    const auto traced = traced_input_value(run, progress, call, port);
    const auto* value = std::get_if<TracedValue>(&traced);
    if (!value || !value->value.as_image()) { return {}; }
    const auto& input = *value->value.as_image();
    return LayerPixels{input.image, input.frame};
}

// Derived pixels retain their origin. For a feature or a region, get its
// reference image from the selected invocation, never from a later call.
std::optional<LayerPixels> reference_pixels(const RunHandle& run, const RunProgress& progress, const InvocationKey& call)
{
    const auto* tool = run_descriptor(run, call.node);
    if (!tool || !tool->image_geometry) { return {}; }
    const auto& reference = tool->image_geometry->reference;
    if (const auto* port = std::get_if<InputId>(&reference)) { return input_pixels(run, progress, call, *port); }
    const auto found = run.lookup(call);
    const auto* record = std::get_if<std::optional<NodeResult>>(&found);
    if (!record || !*record) { return {}; }
    const auto* slot = (*record)->output(std::get<OutputId>(reference));
    const auto* data = slot ? std::get_if<DataValue>(&slot->content) : nullptr;
    if (!data || !data->as_image()) { return {}; }
    return LayerPixels{data->as_image()->image, data->as_image()->frame};
}

Result<std::monostate> aligned_layers(const LayerPixels& base, const LayerPixels& layer)
{
    if (!base.image.shares_origin_with(layer.image) || (base.frame && layer.frame && base.frame != layer.frame)) {
        return issue(ErrorCode::ResultIdentityMismatch, "底图和叠加图来自不同图像，无法确认同帧。");
    }
    if (!base.image.same_geometry_as(layer.image)) {
        return issue(ErrorCode::CoordinateMismatch, "图像尺寸、坐标系或根图偏移不同，请使用双画面对照。");
    }
    return std::monostate{};
}

std::set<NodeId> reached_predecessors(const Workflow& flow, const RunProgress& progress, const InvocationKey& call)
{
    std::set<ControlLinkId> arrived;
    for (const auto& link : progress.control_links) {
        const bool same_scope = link.scope ? *link.scope == call.scope : call.scope.value() == 0;
        if (same_scope && link.status == ControlLinkStatus::Arrived) { arrived.insert(link.link); }
    }
    return preceding_nodes(flow, call.node, &arrived);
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
        if (!reached_predecessors(*flow, *progress, selected).contains(source.node)) { return {}; }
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

namespace {
std::optional<DataValue> condition_number(const DataValue& value)
{
    const auto* scalar = value.type().kind() == TypeKind::Optional ? value.optional_value() : &value;
    return scalar && (scalar->as_int64() || scalar->as_float64()) ? std::optional{*scalar} : std::nullopt;
}

std::optional<DataValue> condition_constant(const ConfigValue& fixed)
{
    const auto read = materialize_constant(fixed);
    const auto* value = std::get_if<DataValue>(&read);
    return value ? condition_number(*value) : std::nullopt;
}

// A new subscription has no trace yet. Read only a unique source reached in the
// selected scope or a value frozen by that request. Never query live variables.
std::optional<DataValue> condition_reference(const RunHandle& run, const InvocationKey& call,
                                            const RunProgress& progress, const IndexSource& source)
{
    if (const auto* port = std::get_if<IndexOutputReference>(&source)) {
        return display_value(run, call, *port, {});
    }
    const auto select = [&](const DataValue& raw) -> std::optional<DataValue> {
        const auto read = selected_value(raw, source);
        if (const auto* traced = std::get_if<TracedValue>(&read)) { return traced->value; }
        return {};
    };
    if (const auto* global = std::get_if<IndexGlobalReference>(&source)) {
        const auto globals = run.request().globals();
        const auto item = std::ranges::find(globals, global->variable, &GlobalVariableEntry::variable);
        if (item == globals.end() || (global->required_revision && *global->required_revision != item->revision)) { return {}; }
        return select(item->current_value);
    }
    const auto& input = std::get<IndexInputReference>(source);
    if (input.workflow != run.identity().workflow) { return {}; }
    const auto group = std::ranges::find(progress.groups, call.scope, &RunGroupCall::scope);
    const auto loop = std::ranges::find(progress.iterations, call.scope, &RunLoopIteration::scope);
    const auto* owner = group != progress.groups.end() ? &group->group : loop != progress.iterations.end() ? &loop->loop : nullptr;
    if (owner && input.group == owner->node) {
        const auto read = traced_input_value(run, progress, *owner, input.input);
        if (const auto* traced = std::get_if<TracedValue>(&read)) { return select(traced->value); }
    } else if (!owner && !input.group && std::holds_alternative<WorkflowTarget>(run.request().target())) {
        if (const auto* fixed = run.request().input(input.input)) { return select(fixed->value); }
    }
    return {};
}

std::string condition_origin(const BindingSource& source, const Workflow* flow)
{
    if (const auto* port = std::get_if<OutputReference>(&source)) {
        const auto* node = flow ? find_node(*flow, port->node) : nullptr;
        const auto* output = std::get_if<OutputId>(&port->output);
        return (node ? node->name : "上游模块") + std::string(" · ") + (output ? std::string(output->text()) : "系统字段");
    }
    if (const auto* input = std::get_if<ScopedInputReference>(&source)) {
        return (input->group ? "分组输入 · " : "流程输入 · ") + std::string(input->input.text());
    }
    if (const auto* global = std::get_if<GlobalReference>(&source)) { return "变量 · " + global->variable.to_string(); }
    return "常量";
}
} // namespace

std::optional<DataValue> condition_source_value(const RunHandle& run, const InvocationKey& call, const BindingSource& source)
{
    if (const auto* fixed = std::get_if<ConfigValue>(&source)) { return condition_constant(*fixed); }
    if (call.workflow_run != run.identity().run) { return {}; }
    const auto inspected = run.inspect();
    const auto* progress = std::get_if<RunProgress>(&inspected);
    if (!progress || std::ranges::find(progress->nodes, std::optional{call}, &RunNodeProgress::invocation) == progress->nodes.end()) { return {}; }
    const auto* selector = binding_selector(source);
    if (!selector) { return {}; }
    FixedSelector path;
    for (const auto& step : *selector) {
        if (const auto* field = std::get_if<FieldSelection>(&step)) { path.emplace_back(*field); }
        else if (const auto* index = std::get_if<ElementSelection>(&step)) { path.emplace_back(*index); }
        else {
            const auto read = condition_reference(run, call, *progress, std::get<DynamicElementSelection>(step).source);
            if (!read || !read->as_int64() || !std::in_range<std::size_t>(*read->as_int64())) { return {}; }
            path.emplace_back(ElementSelection{static_cast<std::size_t>(*read->as_int64())});
        }
    }
    std::optional<IndexSource> reference;
    if (const auto* port = std::get_if<OutputReference>(&source)) {
        reference = IndexOutputReference{port->workflow, port->node, port->output, path};
    } else if (const auto* input = std::get_if<ScopedInputReference>(&source)) {
        reference = IndexInputReference{input->workflow, input->group, input->input, path};
    } else if (const auto* global = std::get_if<GlobalReference>(&source)) {
        reference = IndexGlobalReference{global->variable, global->required_revision, path};
    }
    const auto value = reference ? condition_reference(run, call, *progress, *reference) : std::nullopt;
    return value ? condition_number(*value) : std::nullopt;
}

Result<std::vector<RunInput>> condition_debug_inputs(const Node& node, const std::optional<RunHandle>& run,
                                                    const std::optional<InvocationKey>& call)
{
    using namespace tools::condition_detection;
    const auto* flow = run ? find_workflow(run->request().snapshot().solution(), run->identity().workflow) : nullptr;
    const auto* saved = flow ? find_node(*flow, node.id) : nullptr;
    std::optional<RunProgress> progress;
    if (saved && call && call->node == node.id && call->workflow_run == run->identity().run) {
        auto state = run->inspect();
        if (auto* current = std::get_if<RunProgress>(&state)) { progress.emplace(std::move(*current)); }
    }
    const auto read = [&](const InputId& id, const Binding& binding) -> std::optional<DataValue> {
        const auto& source = binding.sources.front();
        if (const auto* fixed = std::get_if<ConfigValue>(&source)) { return condition_constant(*fixed); }
        if (!run || !call || call->workflow_run != run->identity().run) { return {}; }
        if (saved && call->node == node.id) {
            const auto previous = std::ranges::find(saved->bindings, binding.target, &Binding::target);
            if (previous != saved->bindings.end() && previous->sources == binding.sources && previous->conversion == binding.conversion) {
                if (!progress) { return {}; }
                const auto traced = traced_input_value(*run, *progress, *call, id);
                const auto* value = std::get_if<TracedValue>(&traced);
                return value ? condition_number(value->value) : std::nullopt;
            }
        }
        return condition_source_value(*run, *call, source);
    };
    if (is_integer_branch(&node)) {
        const auto id = source_key<InputId>("value");
        const auto binding = std::ranges::find(node.bindings, BindingTarget{id}, &Binding::target);
        const auto value = binding != node.bindings.end() && binding->sources.size() == 1 ? read(id, *binding) : std::nullopt;
        if (!value || !value->as_int64()) {
            auto error = issue(ErrorCode::InputUnavailable, "本轮没有可用的整数条件输入。");
            error.location.node = node.id;
            error.location.input = id;
            return error;
        }
        return std::vector<RunInput>{{id, *value}};
    }
    const auto* configured = source_value(node, "conditions");
    if (!configured) { return issue(ErrorCode::MissingRequiredValue, "请添加判断条件。"); }
    const auto decoded = decode_rows(*configured);
    if (const auto* error = std::get_if<Diagnostic>(&decoded)) { return *error; }
    const auto& rows = std::get<std::vector<Row>>(decoded);
    std::vector<InputId> bound;
    for (const auto& field : node.bindings) {
        if (const auto* id = std::get_if<InputId>(&field.target)) { bound.push_back(*id); }
    }
    const auto checked = validate_rows(rows, bound);
    if (const auto* error = std::get_if<Diagnostic>(&checked)) { return *error; }
    std::vector<RunInput> inputs;
    for (const auto& row : rows) {
        for (const auto& id : {row.id, minimum_input(row.id), maximum_input(row.id)}) {
            const auto binding = std::ranges::find(node.bindings, BindingTarget{id}, &Binding::target);
            if (binding == node.bindings.end() && id != row.id) { continue; }
            const bool linked = binding != node.bindings.end() && binding->sources.size() == 1;
            const auto value = linked ? read(id, *binding) : std::nullopt;
            if (!value || (std::holds_alternative<IntegerRange>(row.range) ? !value->as_int64() : !value->as_float64())) {
                const auto origin = linked ? condition_origin(binding->sources.front(), flow) : "未订阅";
                const auto label = id == row.id ? "实测值" : id == minimum_input(row.id) ? "下限" : "上限";
                auto error = issue(ErrorCode::InputUnavailable, row.name + " 的" + label + "（" + origin + "）本轮没有可用数值。");
                error.location.node = node.id;
                error.location.input = row.id;
                return error;
            }
            inputs.push_back({id, DataValue::some(*value)});
        }
    }
    return inputs;
}

std::optional<ImageHandle> invocation_input_image(const RunHandle& run, const InvocationKey& invocation)
{
    const auto traced = traced_input_image(run, invocation);
    const auto* input = std::get_if<TracedImage>(&traced);
    return input ? std::optional{input->image} : std::nullopt;
}

std::vector<PreviewInput> preview_inputs(const ToolDescriptor& tool)
{
    if (const auto* reference = preview_image_input(tool)) {
        return {{*reference, QObject::tr("实际输入")}};
    }
    std::vector<PreviewInput> ports;
    for (const auto& port : tool.inputs) {
        if (!is_preview_image_input(tool, port) && preview_kind(port.type) != TypeKind::RasterMask) { continue; }
        ports.push_back({port.id, QObject::tr("输入 · %1").arg(input_name(tool, port))});
    }
    return ports;
}

std::vector<std::pair<QString, ImageHandle>> invocation_image_inputs(const RunHandle& run, const InvocationKey& invocation)
{
    std::vector<std::pair<QString, ImageHandle>> images;
    if (invocation.workflow_run != run.identity().run) { return images; }
    const auto& snapshot = run.request().snapshot();
    const auto* flow = find_workflow(snapshot.solution(), run.identity().workflow);
    const auto* node = flow ? find_node(*flow, invocation.node) : nullptr;
    const auto* tool = node ? snapshot.find_tool(*node) : nullptr;
    const auto status = run.inspect();
    const auto* progress = std::get_if<RunProgress>(&status);
    if (!tool || !progress) { return images; }
    // Use only consumed ports from this invocation. Predecessors in the right
    // pane may include other images, even on the same camera or canvas branch.
    for (const auto& port : tool->inputs) {
        if (!is_preview_channel(port.type)) { continue; }
        const auto read = consumed_pixels(run, *progress, invocation, port.id);
        const auto* pixels = std::get_if<ImageHandle>(&read);
        if (!pixels) { continue; }
        images.emplace_back(QString::fromStdString(node->name) + "." + input_name(*tool, port), *pixels);
    }
    return images;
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
    const auto found = run.lookup(*producer);
    const auto* result = std::get_if<std::optional<NodeResult>>(&found);
    if (!result || !*result || (recorded && (**result).data().identity != *recorded)) { return {}; }
    const auto* slot = (**result).output(source.output);
    const auto* value = slot ? std::get_if<DataValue>(&slot->content) : nullptr;
    const auto* input = geometry_input(run, consumer.node);
    if (!value || !input) { return {}; }
    const auto traced = traced_input_value(run, *progress, consumer, *input);
    const auto* target = std::get_if<TracedValue>(&traced);
    if (!target || std::holds_alternative<Diagnostic>(validate_region_reference(
            source, value->image_provenance().get(), target->value.as_image()))) { return {}; }
    return *value;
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

namespace {
enum class SourceList { Results, Workspace, Module };

std::vector<WorkspaceImageSource> image_sources(const RunHandle& run, const NodeResult& selected, SourceList list,
    const Solution* display_layout = nullptr)
{
    const bool include_preceding = list == SourceList::Workspace;
    std::vector<WorkspaceImageSource> sources;
    const auto& identity = selected.data().identity;
    const auto* flow = find_workflow(run.request().snapshot().solution(), run.identity().workflow);
    if (!flow || identity.run != run.identity() || (!include_preceding && selected.data().status != ExecutionStatus::Succeeded)) { return sources; }
    const auto* graphics = graphic_tool(run, identity.invocation.node);
    const auto append = [&](const NodeResult& record, const OutputSlot* referenced, bool upstream, bool input = false) {
        const auto& result = record.data();
        const auto* node = find_node(*flow, result.identity.invocation.node);
        if (!node || result.status != ExecutionStatus::Succeeded) { return; }
        auto name = QString::fromStdString(node->name);
        if (upstream) { name.prepend(QStringLiteral("来源图 · ")); }
        const auto* tool = std::get_if<ToolConfiguration>(&node->configuration);
        const auto add_reference = [&] {
            if (const auto* port = display_input(run, node->id)) {
                sources.push_back({result.identity, {}, name + QObject::tr(" · 实际输入"), upstream, !upstream, {}, *port});
            }
        };
        if (is_blob_analysis(node) && !referenced) {
            add_reference();
            for (const auto& [id, label] : {std::pair{"binary_image", "二值图"}, {"blob_image", "Blob 图"}, {"mask_image", "区域掩膜"}}) {
                const auto port = source_key<OutputId>(id);
                const auto* slot = record.output(port);
                const auto published = slot && std::holds_alternative<DataValue>(slot->content);
                sources.push_back({result.identity, port, name + QStringLiteral(" · ") + QObject::tr(label)
                    + (published ? QString{} : QObject::tr("（未启用或未产出）")), upstream});
            }
            return;
        }
        if (!upstream && graphics && std::holds_alternative<InputId>(graphics->image_geometry->reference)) {
            add_reference();
        }
        for (const auto& slot : result.outputs) {
            if (referenced && &slot != referenced) { continue; }
            const auto* value = std::get_if<DataValue>(&slot.content);
            if (value && preview_pixels(*value)) {
                auto channel = QString::fromUtf8(slot.id.text());
                QString local_path;
                if (is_image_threshold(tool)) {
                    // The image and geometry ports share the same ROI membership pixels.
                    if (!referenced && slot.id.text() == "roi_mask" && record.output(source_key<OutputId>("mask_image"))) { continue; }
                    channel = display_field(channel);
                } else if (is_image_source(node)) {
                    channel = slot.id.text() == "image" ? QObject::tr("输出图像") : display_field(channel);
                    const auto* path = record.output(source_key<OutputId>("file_path"));
                    const auto* path_value = path ? std::get_if<DataValue>(&path->content) : nullptr;
                    if (path_value && path_value->as_string()) { local_path = QString::fromUtf8(*path_value->as_string()); }
                    const auto* filename = record.output(source_key<OutputId>("file_name"));
                    const auto* file_value = filename ? std::get_if<DataValue>(&filename->content) : nullptr;
                    const auto* style_flow = display_layout ? find_workflow(*display_layout, flow->id) : nullptr;
                    const auto* style = style_flow ? find_node(*style_flow, node->id) : nullptr;
                    if (source_flag(style ? *style : *node, "show_name", true) && file_value && file_value->as_string()) {
                        channel += QStringLiteral(" · ") + QString::fromUtf8(*file_value->as_string());
                    }
                } else if (const auto* descriptor = run.request().snapshot().find_tool(*node)) {
                    const auto port = std::ranges::find(descriptor->outputs, slot.id, &OutputDescriptor::id);
                    if (port != descriptor->outputs.end()) { channel = QString::fromStdString(port->display_name); }
                }
                sources.push_back({result.identity, slot.id, name + QStringLiteral(" · ") + channel, upstream, input, local_path});
            }
        }
    };
    append(selected, nullptr, false);
    const auto* consumer = find_node(*flow, identity.invocation.node);
    const auto* tool = run_descriptor(run, identity.invocation.node);
    if (tool && tool->image_geometry) {
        if (const auto* primary = std::get_if<OutputId>(&tool->image_geometry->reference)) {
            const auto it = std::ranges::find(sources, std::optional{*primary}, &WorkspaceImageSource::output);
            if (it != sources.end()) { std::rotate(sources.begin(), it, std::next(it)); }
        }
    }
    if (list == SourceList::Results && (is_image_output(consumer) || !sources.empty())) { return sources; }
    const auto inspected = run.inspect();
    const auto* progress = std::get_if<RunProgress>(&inspected);
    if (!progress) { return sources; }
    // The module preview can also switch from a published result to the actual input.
    // For a measurement without pictures, resolve the consumer's ports before considering predecessors.
    if (tool && consumer && selected.data().status == ExecutionStatus::Succeeded
        && (list == SourceList::Module || (!is_image_output(consumer) && (sources.empty() || !preview_image_input(*tool))))
        && std::ranges::none_of(sources, [](const auto& source) { return source.input.has_value(); })) {
        for (const auto& port : preview_inputs(*tool)) {
            const auto actual = consumed_pixels(run, *progress, identity.invocation, port.port);
            if (!std::holds_alternative<ImageHandle>(actual)) { continue; }
            sources.push_back({identity, {}, QString::fromStdString(consumer->name) + QStringLiteral(" · ") + port.label,
                false, true, {}, port.port});
        }
    }
    if (list == SourceList::Module || (!include_preceding && (!sources.empty() || (tool && has_image_preview(*tool))))) {
        return sources;
    }
    const auto call = std::ranges::find(progress->nodes, std::optional{identity.invocation}, &RunNodeProgress::invocation);
    if (call == progress->nodes.end()) { return sources; }
    const auto* reference = display_input(run, identity.invocation.node);
    for (const auto& binding : call->bindings) {
        const auto* port = std::get_if<InputId>(&binding.target);
        if (include_preceding && port && reference && *port == *reference && consumer) {
            // A public, independent or projected image may have no addressable
            // output slot. Its exact call is still a valid source in its own right.
            const auto traced = traced_input_value(run, *progress, identity.invocation, *port);
            const auto* input = std::get_if<TracedValue>(&traced);
            if (input && preview_pixels(input->value) && (!input->producer || std::visit(
                    [](const auto& ref) { return !ref.selector.empty(); }, input->source))) {
                sources.push_back({identity, {}, QString::fromStdString(consumer->name) + QObject::tr(" · 实际输入"), false, true, {}, *port});
            }
        }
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
                // A subscribed scalar can identify an image from the exact producing invocation.
                append(**found, module_display::result_text(consumer) ? nullptr : slot, true,
                    port && trace->reference.selector.empty());
            }
        }
    }
    if (include_preceding && selected.data().status == ExecutionStatus::Succeeded) {
        const auto preceding = reached_predecessors(*flow, *progress, identity.invocation);
        for (const auto& producer : progress->nodes) {
            if (!producer.invocation || producer.status != ExecutionStatus::Succeeded
                || producer.invocation->scope != identity.invocation.scope || !preceding.contains(producer.node)) { continue; }
            const auto queried = run.lookup(*producer.invocation);
            const auto* record = std::get_if<std::optional<NodeResult>>(&queried);
            if (!record || !*record) { continue; }
            append(**record, nullptr, true);
        }
    }
    // A producer can supply several measured scalars to the same judgement.
    std::vector<WorkspaceImageSource> unique;
    for (auto& source : sources) {
        const auto match = std::ranges::find_if(unique, [&](const auto& prior) {
                return prior.result == source.result && prior.same_channel(source);
            });
        if (match == unique.end()) { unique.push_back(std::move(source)); }
        else { match->subscribed_input |= source.subscribed_input; }
    }
    return unique;
}
} // namespace

std::vector<WorkspaceImageSource> workspace_image_sources(const RunHandle& run, const NodeResult& selected, bool include_preceding,
    const Solution* display_layout)
{
    return image_sources(run, selected, include_preceding ? SourceList::Workspace : SourceList::Results, display_layout);
}

std::vector<WorkspaceImageSource> module_image_sources(const RunHandle& run, const NodeResult& selected)
{
    return image_sources(run, selected, SourceList::Module);
}

int preferred_image_source(const RunHandle& run, std::span<const WorkspaceImageSource> sources)
{
    if (sources.empty()) { return -1; }
    const auto& first = sources.front();
    if (first.input && !display_input(run, first.result.invocation.node)) { return -1; }
    return 0;
}

namespace {
Result<NodeResult> image_record(const RunHandle& run, const WorkspaceImageSource& source)
{
    if (source.result.run != run.identity()) {
        return issue(ErrorCode::ResultIdentityMismatch, "图像来源与浏览轮次不一致。");
    }
    const auto queried = run.lookup(source.result.invocation);
    if (const auto* error = std::get_if<Diagnostic>(&queried)) { return *error; }
    const auto& record = std::get<std::optional<NodeResult>>(queried);
    if (!record || record->data().identity != source.result) {
        return issue(ErrorCode::ResultIdentityMismatch, "图像来源的调用或尝试不匹配。");
    }
    return *record;
}

Result<LayerPixels> resolve_layer(const RunHandle& run, const RunProgress& progress, const WorkspaceImageSource& source)
{
    const auto& invocation = source.result.invocation;
    const auto result = image_record(run, source);
    if (const auto* error = std::get_if<Diagnostic>(&result)) { return *error; }
    if (!source.output) {
        const auto* port = geometry_input(run, invocation.node);
        const auto image = port && (!source.input || *port == *source.input)
            ? input_pixels(run, progress, invocation, *port) : std::nullopt;
        if (!image) { return issue(ErrorCode::InputUnavailable, "无法确定所选调用的参考图像。"); }
        return *image;
    }
    const auto value = available_output(std::get<NodeResult>(result).output(*source.output));
    if (const auto* error = std::get_if<Diagnostic>(&value)) { return *error; }
    const auto& data = std::get<DataValue>(value);
    if (const auto* image = data.as_image()) { return LayerPixels{image->image, image->frame}; }
    if (const auto* mask = data.as_raster_mask()) {
        if (mask->mapping.transform) { return issue(ErrorCode::CoordinateMismatch, "掩膜需要坐标变换，无法直接叠加。"); }
        const auto reference = reference_pixels(run, progress, invocation);
        if (!reference || !reference->image.shares_origin_with(mask->pixels)) {
            return issue(ErrorCode::ResultIdentityMismatch, "无法确认掩膜的图像来源。");
        }
        return LayerPixels{mask->pixels, reference->frame};
    }
    return issue(ErrorCode::TypeMismatch, "所选图层不是图像或掩膜。");
}

} // namespace

Result<ImageHandle> aligned_workspace_pixels(const RunHandle& run, const WorkspaceImageSource& base, const WorkspaceImageSource& layer)
{
    if (base.result.invocation.scope != layer.result.invocation.scope) {
        return issue(ErrorCode::ResultIdentityMismatch, "不同执行作用域的图像不能直接叠加。");
    }
    const auto inspected = run.inspect();
    if (const auto* failure = std::get_if<Diagnostic>(&inspected)) { return *failure; }
    const auto& progress = std::get<RunProgress>(inspected);
    const auto background = resolve_layer(run, progress, base);
    if (const auto* failure = std::get_if<Diagnostic>(&background)) { return *failure; }
    const auto foreground = resolve_layer(run, progress, layer);
    if (const auto* failure = std::get_if<Diagnostic>(&foreground)) { return *failure; }
    const auto& pixels = std::get<LayerPixels>(foreground);
    const auto aligned = aligned_layers(std::get<LayerPixels>(background), pixels);
    if (const auto* failure = std::get_if<Diagnostic>(&aligned)) { return *failure; }
    return pixels.image;
}

Result<QImage> workspace_layer(const RunHandle& run, const WorkspaceImageSource& base, const WorkspaceImageSource& layer)
{
    const auto aligned = aligned_workspace_pixels(run, base, layer);
    if (const auto* failure = std::get_if<Diagnostic>(&aligned)) { return *failure; }
    return to_display_image(std::get<ImageHandle>(aligned));
}

Result<QImage> workspace_thumbnail(const RunHandle& run, const WorkspaceImageSource& source, const Solution& display_config)
{
    const auto result = image_record(run, source);
    if (const auto* error = std::get_if<Diagnostic>(&result)) { return *error; }
    const auto& record = std::get<NodeResult>(result);
    if (source.input) {
        const auto image = consumed_pixels(run, source);
        if (const auto* error = std::get_if<Diagnostic>(&image)) { return *error; }
        return sample_thumbnail(std::get<ImageHandle>(image), nullptr);
    }
    if (!source.output) {
        auto traced = traced_input_image(run, source.result.invocation);
        if (const auto* error = std::get_if<Diagnostic>(&traced)) { return *error; }
        return sample_thumbnail(std::get<TracedImage>(traced).image, nullptr);
    }
    const auto available = available_output(record.output(*source.output));
    if (const auto* error = std::get_if<Diagnostic>(&available)) { return *error; }
    const auto& value = std::get<DataValue>(available);
    if (const auto* image = value.as_image()) {
        if (source.output->text() == "binary" && is_image_threshold(run_tool(run, source.result.invocation.node))) {
            const auto* placement = find_placement(display_config, source.result.run.workflow, source.result.invocation.node);
            const auto layer = module_display::layer(module_display::config(placement), module_display::mask);
            auto tint = overlay_color(layer.style, "#10D3A6", record.data().status == ExecutionStatus::Succeeded);
            tint.setAlphaF(layer.style.opacity / 100.0F);
            const auto* slot = layer.visible ? record.output(source_key<OutputId>("roi_mask")) : nullptr;
            const auto* mask = slot ? std::get_if<DataValue>(&slot->content) : nullptr;
            return sample_thumbnail(image->image, mask ? mask->as_raster_mask() : nullptr, tint.rgba());
        }
        return sample_thumbnail(image->image, nullptr);
    }
    if (const auto* raster = value.as_raster_mask()) { return sample_thumbnail(raster->pixels, nullptr); }
    return issue(ErrorCode::TypeMismatch, "The selected result has no preview image.");
}

static Result<std::monostate> show_image_channel(ImagePanel& panel, const RunHandle& run, const InvocationKey& invocation,
    std::optional<OutputId>& output, const Solution* display_config, bool exact_port, bool background)
{
    const auto queried = run.lookup(invocation);
    if (const auto* failure = std::get_if<Diagnostic>(&queried)) { return *failure; }
    const auto& selected = std::get<std::optional<NodeResult>>(queried);
    if (!selected) { return issue(ErrorCode::InputUnavailable, "The selected invocation has no published result."); }
    const auto* tool = run_tool(run, invocation.node);
    if (background) {
        if (!output) {
            const auto input = traced_input_image(run, invocation);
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
    if (is_blob_analysis(tool) && (!exact_port || output)) {
        Result<std::monostate> shown;
        if (!output) {
            const auto input = traced_input_image(run, invocation);
            if (const auto* failure = std::get_if<Diagnostic>(&input)) { return *failure; }
            const auto& traced = std::get<TracedImage>(input);
            shown = panel.present_image(traced.image,
                {run.identity().snapshot.session, run.identity().workflow, invocation.node, traced.source}, &*selected);
        } else if (output->text() == "roi_mask") {
            const auto mask = available_output(selected->output(*output));
            if (const auto* failure = std::get_if<Diagnostic>(&mask)) { return *failure; }
            const auto& pixels = std::get<DataValue>(mask).as_raster_mask()->pixels;
            shown = panel.present_image(pixels, {run.identity().snapshot.session, run.identity().workflow, invocation.node, *output}, &*selected);
        } else {
            if (!selected->output(*output)) { return issue(ErrorCode::InputUnavailable, "此调用未启用所选图像输出。"); }
            shown = panel.present_result(*selected, *output, &*selected);
        }
        if (std::holds_alternative<Diagnostic>(shown)) { return shown; }
        const auto& layout = display_config ? *display_config : run.request().snapshot().solution();
        return panel.set_blob_display(layout, *selected, display_value_reader(run, invocation));
    }
    const auto* slot = output ? selected->output(*output) : display_output(*selected);
    if (!slot && !output) { return issue(ErrorCode::InputUnavailable, "The selected result has no published image or raster mask."); }
    const auto value = available_output(slot);
    if (const auto* failure = std::get_if<Diagnostic>(&value)) { return *failure; }
    output = slot->id;
    const auto& data = std::get<DataValue>(value);
    if (data.as_image()) {
        const bool threshold = is_image_threshold(tool) && slot->id.text() == "binary";
        auto shown = panel.present_result(*selected, slot->id, threshold ? &*selected : nullptr);
        if (!threshold || std::holds_alternative<Diagnostic>(shown)) { return shown; }
        const auto& layout = display_config ? *display_config : run.request().snapshot().solution();
        return panel.set_region_display(layout, selected->data().status == ExecutionStatus::Succeeded,
            display_value_reader(run, invocation));
    }
    if (const auto* mask = data.as_raster_mask()) {
        return panel.set_frame(mask->pixels, RunImageSource{run.identity().snapshot.session, run.identity().workflow, invocation.node, slot->id});
    }
    return issue(ErrorCode::TypeMismatch, "The selected output is not an Image or RasterMask.");
}

QStringList append_run_graphics(ImagePanel& panel, const RunHandle& run, const RunProgress& progress,
    const WorkspaceImageSource& background, std::span<const RunGraphic> graphics, const Solution& layout)
{
    QStringList unavailable;
    const auto& snapshot = run.request().snapshot();
    const auto* flow = find_workflow(snapshot.solution(), run.identity().workflow);
    if (!flow || graphics.empty()) { return unavailable; }
    const auto resolved = resolve_layer(run, progress, background);
    const auto* base = std::get_if<LayerPixels>(&resolved);
    std::map<InvocationKey, std::optional<LayerPixels>> source_images;
    for (const auto& entry : graphics) {
        const auto* producer = find_node(*flow, entry.invocation.node);
        const auto* description = producer ? snapshot.find_tool(*producer) : nullptr;
        const auto* group = producer ? std::get_if<GroupConfiguration>(&producer->configuration) : nullptr;
        const auto* ports = description ? &description->outputs : group ? &group->interface.outputs : nullptr;
        if (!ports || entry.invocation.scope != background.result.invocation.scope) { continue; }
        const auto declared = std::ranges::find(*ports, entry.port, &OutputDescriptor::id);
        if (declared == ports->end() || std::ranges::find(declared->display_items, entry.item) == declared->display_items.end()) { continue; }
        const auto result = run.lookup(entry.invocation);
        const auto* record = std::get_if<std::optional<NodeResult>>(&result);
        if (!record || !*record || (*record)->data().status != ExecutionStatus::Succeeded) { continue; }
        const auto* slot = (*record)->output(entry.port);
        const auto* value = slot ? std::get_if<DataValue>(&slot->content) : nullptr;
        const auto name = QString::fromStdString(producer->name);
        if (!value) {
            if (background.result.invocation != entry.invocation) { unavailable << QObject::tr("%1 本轮未产出图层").arg(name); }
            continue;
        }
        if (entry.item.text() != "text" || !value->as_string()) {
            auto [origin, inserted] = source_images.try_emplace(entry.invocation);
            if (inserted) { origin->second = reference_pixels(run, progress, entry.invocation); }
            if (!origin->second || !base || panel.frame() != base->image
                || std::holds_alternative<Diagnostic>(aligned_layers(*base, *origin->second))
                || (value->as_raster_mask() && !value->as_raster_mask()->pixels.shares_origin_with(base->image))) {
                unavailable << QObject::tr("%1 的图形与底图来自不同图像").arg(name);
                continue;
            }
        }
        const auto overlay = panel.append_graphic(**record, entry.port, entry.item, layout, entry.style,
            display_value_reader(run, entry.invocation));
        if (const auto* error = std::get_if<Diagnostic>(&overlay)) {
            unavailable << name + QStringLiteral(" · ") + QString::fromStdString(error->message);
        }
    }
    unavailable.removeDuplicates();
    return unavailable;
}

Result<std::monostate> show_image_source(ImagePanel& panel, const RunHandle& run, const WorkspaceImageSource& source,
    const InvocationKey& consumer, const Solution* layout, bool exact_output)
{
    const auto& call = source.result.invocation;
    const auto result = image_record(run, source);
    if (const auto* error = std::get_if<Diagnostic>(&result)) { return *error; }
    if (source.input) {
        const auto* reference = geometry_input(run, call.node);
        if (!reference || *reference != *source.input) {
            // A manually selected input is view-only and grants no overlay alignment.
            const auto pixels = consumed_pixels(run, source);
            if (const auto* error = std::get_if<Diagnostic>(&pixels)) { return *error; }
            return panel.set_frame(std::get<ImageHandle>(pixels));
        }
    }
    return show_run_image(panel, run, call, source.output, layout, exact_output && source.output.has_value(), consumer);
}

Result<std::monostate> show_run_image(ImagePanel& panel, const RunHandle& run, const InvocationKey& invocation,
    const std::optional<OutputId>& output, const Solution* display_config, bool exact_port,
    const std::optional<InvocationKey>& display_consumer)
{
    const auto& consumer = display_consumer.value_or(invocation);
    const auto& snapshot = run.request().snapshot();
    const auto& layout = display_config ? *display_config : snapshot.solution();
    const auto* graphics = exact_port ? nullptr : graphic_tool(run, consumer.node);
    const bool reference_input = graphics && std::holds_alternative<InputId>(graphics->image_geometry->reference);
    const bool input = !output && (display_consumer || reference_input) && !is_blob_analysis(run_tool(run, invocation.node));
    auto displayed_output = output;
    if (!displayed_output && !display_consumer && graphics && !reference_input) {
        displayed_output = std::get<OutputId>(graphics->image_geometry->reference);
    }
    QStringList unavailable;
    const auto show = [&]() -> Result<std::monostate> {
        if (!exact_port && consumer != invocation && consumer.scope == invocation.scope && output
            && is_blob_analysis(run_tool(run, consumer.node))) {
            // The displayed background may be an earlier grey image. Only apply
            // this Blob invocation's geometry when both paths reach one frame.
            const auto selected = run.lookup(consumer);
            const auto source = run.lookup(invocation);
            const auto* record = std::get_if<std::optional<NodeResult>>(&selected);
            const auto* original = std::get_if<std::optional<NodeResult>>(&source);
            const auto inspected = run.inspect();
            const auto* progress = std::get_if<RunProgress>(&inspected);
            if (progress && record && *record && (*record)->data().status == ExecutionStatus::Succeeded && original && *original) {
                const auto background = resolve_layer(run, *progress, {(*original)->data().identity, output, {}});
                const auto actual = resolve_layer(run, *progress, {(*record)->data().identity, {}, {}});
                const auto* pixels = std::get_if<LayerPixels>(&background);
                const auto* traced = std::get_if<LayerPixels>(&actual);
                if (pixels && traced && std::holds_alternative<std::monostate>(aligned_layers(*pixels, *traced))) {
                    auto shown = panel.present_image(pixels->image, {run.identity().snapshot.session,
                        run.identity().workflow, consumer.node, *output}, &**record);
                    if (std::holds_alternative<Diagnostic>(shown)) { return shown; }
                    return panel.set_blob_display(layout, **record, display_value_reader(run, consumer));
                }
                unavailable << QObject::tr("底图与 Blob 输入无法确认同帧，未绘制检测图形");
            }
        }
        return show_image_channel(panel, run, invocation, displayed_output, display_config, exact_port, consumer != invocation || input);
    };
    auto shown = show();
    if (exact_port || std::holds_alternative<Diagnostic>(shown)) { return shown; }
    if (!unavailable.isEmpty()) { panel.set_overlay_notice(unavailable.front()); }
    const auto* placement = find_placement(layout, run.identity().workflow, consumer.node);
    const auto* flow = find_workflow(snapshot.solution(), run.identity().workflow);
    if (!flow || (!graphics && (!placement || placement->display.upstream.empty()))
        || consumer.workflow_run != invocation.workflow_run || consumer.scope != invocation.scope) {
        return shown;
    }
    const auto inspected = run.inspect();
    const auto* progress = std::get_if<RunProgress>(&inspected);
    if (!progress) { return shown; }
    const auto selected = run.lookup(invocation);
    const auto* record = std::get_if<std::optional<NodeResult>>(&selected);
    if (!record || !*record) { return shown; }
    const auto& display = module_display::config(placement);
    std::vector<RunGraphic> layers;
    if (graphics) {
        for (const auto& port : graphics->outputs) {
            for (const auto& item : port.display_items) {
                const auto* spec = module_display::output_graphic(item);
                if (!spec) { continue; }
                const auto layer = module_display::layer(display, *spec);
                if (layer.visible) { layers.push_back({consumer, port.id, item, layer.style}); }
            }
        }
    }
    const auto upstream = display.upstream.empty() ? std::set<NodeId>{} : reached_predecessors(*flow, *progress, consumer);
    std::set<std::tuple<NodeId, OutputId, SchemaId>> drawn;
    for (const auto& entry : display.upstream) {
        const auto* port = std::get_if<OutputId>(&entry.source.output);
        if (!entry.visible || !port || entry.source.workflow != flow->id || !entry.source.selector.empty()
            || !upstream.contains(entry.source.node) || !drawn.emplace(entry.source.node, *port, entry.item).second) { continue; }
        const auto* call = display_call(*progress, entry.source.node, consumer.scope);
        if (!call || call->status != ExecutionStatus::Succeeded) { continue; }
        layers.push_back({*call->invocation, *port, entry.item, entry.style});
    }
    unavailable.append(append_run_graphics(panel, run, *progress, {(*record)->data().identity, displayed_output, {}}, layers, layout));
    unavailable.removeDuplicates();
    panel.set_overlay_notice(unavailable.join(QStringLiteral(" / ")));
    return shown;
}

} // namespace visionpro::ui
