#include "run_controller.hpp"
#include "../workflow/solution_preflight.hpp"
#include "background_result.hpp"
#include "image_source_fields.hpp"
#include <visionpro/core/shared_data.hpp>
#include <visionpro/core/id_factory.hpp>
#include <visionpro/core/runtime_id_factory.hpp>
#include <visionpro/core/schema_id_factory.hpp>
#include <visionpro/infrastructure/device_migration.hpp>
#include <visionpro/infrastructure/file_resources.hpp>
#include <visionpro/infrastructure/camera_trigger_route.hpp>

#ifdef VISIONPRO_WITH_OPENCV
#include "visual_preview.hpp"
#endif

#include <QThread>
#include <QThreadPool>

#include <algorithm>
#include <exception>
#include <type_traits>
#include <utility>

namespace visionpro::ui {
std::optional<core::Diagnostic> check_fixed_images(std::span<const core::LocalImagePick> picks)
{
    for (const auto& pick : picks) {
        const auto path = std::filesystem::path(std::u8string(pick.path.begin(), pick.path.end()));
        if (!pick.version || infrastructure::local_image_version(path) != pick.version) {
            core::Diagnostic error{core::ErrorCode::ResourceVersionMismatch, core::Severity::Error, {},
                "固定图片已删除或更改，请重新选择图片：" + pick.path};
            error.location.node = pick.node;
            error.location.workflow = pick.workflow;
            return error;
        }
    }
    return {};
}

namespace {
using namespace core;
using namespace workflow;
using namespace infrastructure;

constexpr std::chrono::milliseconds solution_period{100};

Diagnostic issue(ErrorCode code, std::string message) { return {code, Severity::Error, {}, std::move(message)}; }

Diagnostic request_issue(Diagnostic failure, const Solution& draft, const RunTarget& target)
{
    failure.location.solution = draft.id;
    std::visit([&](const auto& concrete) {
        failure.location.workflow = concrete.workflow;
        if constexpr (std::is_same_v<std::decay_t<decltype(concrete)>, NodeTarget>) {
            failure.location.node = concrete.node;
        }
    }, target);
    return failure;
}

Result<std::monostate> read_inputs(std::vector<RunInput>& values, const std::vector<RunImageInput>& images)
{
#ifdef VISIONPRO_WITH_OPENCV
    for (const auto& input : images) {
        auto image = app::read_preview_image(input.file, input.frame, input.grayscale);
        if (auto* failure = std::get_if<Diagnostic>(&image)) {
            failure->location.input = input.id;
            return std::move(*failure);
        }
        auto value = DataValue::image({std::get<ImageHandle>(std::move(image)), {}, {}});
        if (auto* failure = std::get_if<Diagnostic>(&value)) {
            failure->location.input = input.id;
            return std::move(*failure);
        }
        values.push_back({input.id, std::get<DataValue>(std::move(value))});
    }
#else
    if (!images.empty()) {
        auto failure = issue(ErrorCode::MissingCapability, "File image input requires OpenCV.");
        failure.location.input = images.front().id;
        return failure;
    }
    Q_UNUSED(values);
#endif
    return std::monostate{};
}

struct Admission {
    RunSubmission submission;
    std::optional<RunObservation> observation{};
};

Admission prepare_run(WorkflowSession& session, const Solution& draft, const RunDocument& document,
    RunArguments arguments, const std::vector<RunImageInput>& images, std::size_t subscribe_capacity)
{
    if (auto bad = check_fixed_images(arguments.trigger.local_images)) { return {RunRejected{*bad}}; }
    if (!supports_solution_format(draft.format_version) || (document.source && !document.source->can_save())) {
        return {RunRejected{request_issue(issue(ErrorCode::UnsupportedSolutionContent,
            "This solution contains content that cannot be submitted from the editor."), draft, arguments.target)}};
    }
    if (auto checked = read_inputs(arguments.inputs, images); auto* failure = std::get_if<Diagnostic>(&checked)) {
        return {RunRejected{request_issue(std::move(*failure), draft, arguments.target)}};
    }
    auto base = session.inspect().active;
    if (!base) {
        // Establish the solution identity. Publication validates the requested
        // scope so an unrelated invalid workflow does not block a debug call.
        const Solution baseline{draft.id, draft.name, draft.format_version, draft.revision, {}, {}, {}, {}, {}, {}};
        auto activated = session.activate(baseline);
        if (auto* failure = std::get_if<Diagnostic>(&activated)) { return {RunRejected{std::move(*failure)}}; }
        base = std::get<ConfigSnapshot>(std::move(activated));
    }
    std::optional<RunObservation> observation;
    if (subscribe_capacity != 0) {
        auto subscribed = session.observe(subscribe_capacity);
        if (auto* observer = std::get_if<RunObservation>(&subscribed)) { observation.emplace(std::move(*observer)); }
    }
    if (document.source) {
        return {publish_solution_run(session, *base, *document.source, draft, arguments, document.archives, document.devices), std::move(observation)};
    }
    auto provider = FileResourceProvider::create(draft, document.directory, document.roots, document.archives, document.devices);
    if (auto* failure = std::get_if<Diagnostic>(&provider)) {
        return {RunRejected{std::move(*failure)}, std::move(observation)};
    }
    return {session.publish_and_submit(*base, draft, arguments, std::get<std::shared_ptr<FileResourceProvider>>(std::move(provider))),
        std::move(observation)};
}

bool same_series_variable(const GlobalVariableDefinition& a, const GlobalVariableDefinition& b)
{
    return a.id == b.id && a.type == b.type && a.initial_value == b.initial_value;
}

bool same_series_input(const InputDescriptor& a, const InputDescriptor& b)
{
    const auto same_range = [](const auto& x, const auto& y) {
        return x && y ? x->minimum == y->minimum && x->maximum == y->maximum : !x && !y;
    };
    const auto& x = a.binding;
    const auto& y = b.binding;
    return a.id == b.id && a.type == b.type && a.required == b.required && a.default_value == b.default_value
        && a.semantics == b.semantics && same_range(a.constraints.integer_range, b.constraints.integer_range)
        && same_range(a.constraints.real_range, b.constraints.real_range)
        && a.constraints.allowed_values == b.constraints.allowed_values && a.constraints.max_length == b.constraints.max_length
        && x.allowed_sources == y.allowed_sources && x.cardinality == y.cardinality && x.time == y.time
        && x.allowed_conversions == y.allowed_conversions && x.allow_dynamic_index == y.allow_dynamic_index
        && x.allow_bound_none == y.allow_bound_none && x.required_absence == y.required_absence;
}

// Both workflow and group boundaries retain their public contracts and mappings.
template<class Scope>
bool same_series_scope(const Scope& a, const Scope& b)
{
    const auto& x = a.interface;
    const auto& y = b.interface;
    return x.id == y.id && x.version == y.version && a.entries == b.entries
        && std::ranges::equal(x.inputs, y.inputs, same_series_input)
        && std::ranges::equal(x.outputs, y.outputs, [](const OutputDescriptor& p, const OutputDescriptor& q) {
            return p.id == q.id && p.type == q.type && p.required == q.required && p.semantics == q.semantics
                && p.allowed_absence == q.allowed_absence && p.display_items == q.display_items;
        })
        && std::ranges::equal(x.control_outputs, y.control_outputs, std::ranges::equal_to{},
            &ControlOutputDescriptor::id, &ControlOutputDescriptor::id)
        && std::ranges::equal(a.outputs, b.outputs, [](const OutputMapping& p, const OutputMapping& q) {
            return p.output == q.output && p.source == q.source;
        })
        && std::ranges::equal(a.control_exports, b.control_exports, [](const ControlOutputMapping& p, const ControlOutputMapping& q) {
            return p.output == q.output && p.source == q.source && p.source_output == q.source_output;
        })
        && std::ranges::equal(a.local_variables, b.local_variables, same_series_variable);
}

// ROI geometry is tunable, but its upstream producers and mask resources are dependencies.
void series_region_references(const ConfigValue& value, std::vector<BindingSource>& references)
{
    const auto* region = value.optional_value() ? value.optional_value()->as_region2d() : value.as_region2d();
    if (!region) { return; }
    const auto collect = [&](const RegionSource& source) {
        if (const auto* inherited = std::get_if<InheritedRegion>(&source)) {
            references.emplace_back(region_output_reference(*inherited));
        } else if (const auto* mask = std::get_if<MaskConfig>(&std::get<RegionPrimitive>(source).geometry)) {
            references.emplace_back(mask->resource);
        }
    };
    collect(region->source);
    for (const auto& exclusion : region->exclusions) { collect(exclusion); }
}

bool same_series_node(const Node& a, const Node& b, const ToolRegistry& registry)
{
    if (a.id != b.id || a.enabled != b.enabled || a.join != b.join || a.execution_policy != b.execution_policy
        || a.result_variables != b.result_variables || a.configuration.index() != b.configuration.index()
        || !std::ranges::equal(a.resources, b.resources, [](const NodeResourceBinding& x, const NodeResourceBinding& y) {
            return x.slot == y.slot && x.resource == y.resource;
        })) { return false; }
    const ToolDescriptor* descriptor = nullptr;
    if (const auto* tool = std::get_if<ToolConfiguration>(&a.configuration)) {
        const auto& next = std::get<ToolConfiguration>(b.configuration);
        if (tool->type != next.type || tool->config_version != next.config_version
            || tool->shared_targets != next.shared_targets || tool->send_definition != next.send_definition) { return false; }
        descriptor = registry.find_descriptor(tool->type);
    } else {
        const auto& x = std::get<GroupConfiguration>(a.configuration);
        const auto& y = std::get<GroupConfiguration>(b.configuration);
        if (!same_series_scope(x, y) || x.loop.has_value() != y.loop.has_value()) { return false; }
        if (x.loop && (x.loop->step != y.loop->step || x.loop->inclusive_end != y.loop->inclusive_end
            || x.loop->interval_ms != y.loop->interval_ms || x.loop->break_source != y.loop->break_source
            || !std::ranges::equal(x.loop->exports, y.loop->exports, [](const LoopExport& p, const LoopExport& q) {
                return p.output == q.output && p.mode == q.mode && p.initial == q.initial;
            }))) { return false; }
    }

    // A draft may add or remove an explicit tuning value in place of a default.
    // Keep subscriptions, structural parameters and external operations fixed.
    const auto fixed_bindings = [descriptor](const Node& node) {
        std::vector<const Binding*> fixed;
        std::vector<BindingSource> references;
        for (const auto& binding : node.bindings) {
            const auto* id = std::get_if<ParameterId>(&binding.target);
            if (descriptor && descriptor->execution.effects != ToolEffects::External && id && binding.sources.size() == 1
                && std::holds_alternative<ConfigValue>(binding.sources.front())) {
                const auto& parameters = descriptor->parameters;
                const auto field = std::ranges::find(parameters, *id, &ParameterDescriptor::id);
                if (field != parameters.end() && !field->structural && field->type.kind() != TypeKind::ResourceReference) {
                    series_region_references(std::get<ConfigValue>(binding.sources.front()), references);
                    continue;
                }
            }
            fixed.push_back(&binding);
        }
        return std::pair{std::move(fixed), std::move(references)};
    };
    const auto [left, left_refs] = fixed_bindings(a);
    const auto [right, right_refs] = fixed_bindings(b);
    return left_refs == right_refs && std::ranges::equal(left, right, [](const Binding* x, const Binding* y) {
        return x->target == y->target && x->sources == y->sources && x->cardinality == y->cardinality
            && x->conversion == y->conversion && x->availability.accepted_absence == y->availability.accepted_absence;
    });
}

bool compatible_series(const Solution& old, const Solution& updated, const ToolRegistry& registry)
{
    if (old.id != updated.id || old.format_version != updated.format_version || old.graph != updated.graph
        || old.image_archive != updated.image_archive || old.coordinates != updated.coordinates
        || old.camera_trigger_routes != updated.camera_trigger_routes || old.communication_events != updated.communication_events
        || old.communication_signals != updated.communication_signals || old.pending_tcp_send_review != updated.pending_tcp_send_review
        || !std::ranges::equal(old.variables, updated.variables, same_series_variable)) { return false; }
    if (!std::ranges::equal(old.queues, updated.queues, [](const DataQueueDefinition& a, const DataQueueDefinition& b) {
            return a.id == b.id && a.message_schema == b.message_schema && a.capacity == b.capacity && a.overflow == b.overflow
                && a.receive.empty == b.receive.empty && a.receive.maximum_batch_size == b.receive.maximum_batch_size
                && a.receive.consumers == b.receive.consumers && a.receive.batch == b.receive.batch;
        })) { return false; }
    if (!std::ranges::equal(old.send_definitions, updated.send_definitions, [](const SendDefinition& a, const SendDefinition& b) {
            return a.id == b.id && a.device == b.device && a.address == b.address && a.pattern == b.pattern
                && a.direct_separator == b.direct_separator && a.timeout_ms == b.timeout_ms;
        })) { return false; }
    if (!std::ranges::equal(old.resources, updated.resources, [](const ResourceDefinition& a, const ResourceDefinition& b) {
            return a.id == b.id && a.kind == b.kind && a.location == b.location;
        })) { return false; }
    return std::ranges::equal(old.workflows, updated.workflows, [&](const Workflow& a, const Workflow& b) {
        return a.id == b.id && a.trigger == b.trigger && a.enabled == b.enabled && a.admission == b.admission
            && a.run_policy == b.run_policy && same_series_scope(a, b)
            && std::ranges::equal(a.control_links, b.control_links, [](const ControlLink& x, const ControlLink& y) {
                return x.id == y.id && x.source == y.source && x.output == y.output && x.target == y.target;
            })
            && std::ranges::equal(a.containment, b.containment, [](const Containment& x, const Containment& y) {
                return x.parent == y.parent && x.child == y.child;
            })
            && std::ranges::equal(a.nodes, b.nodes, [&](const Node& x, const Node& y) {
                return same_series_node(x, y, registry);
            });
    });
}
} // namespace

// One owner for the series. Only the worker reads its input files and publishes a
// snapshot. The host may replace the draft only after every child has quiesced.
struct RunController::SolutionSeries {
    Solution draft;
    RunDocument document;
    std::vector<SolutionEntryInputs> entries;
    bool repeat;
    std::vector<LocalImagePick> fixed_images{};
    std::optional<ConfigSnapshot> capture{};
    std::chrono::steady_clock::time_point started{};
    SolutionSeriesTiming timing{};

    Result<SolutionRunReport> execute(WorkflowSession& session, const ToolRegistry& registry, std::stop_token stop);
};

Result<SolutionRunReport> RunController::SolutionSeries::execute(
    WorkflowSession& session, const ToolRegistry& registry, std::stop_token stop)
{
    if (auto bad = check_fixed_images(fixed_images)) { return *bad; }
    if (!supports_solution_format(draft.format_version) || (document.source && !document.source->can_save())) {
        return issue(ErrorCode::UnsupportedSolutionContent, "The editor cannot run this solution format or its unknown fields.");
    }
    if (document.source && document.source->solution().id != draft.id) {
        return issue(ErrorCode::ResultIdentityMismatch, "The draft and source document belong to different solutions.");
    }
    std::vector<WorkflowRunInputs> inputs;
    for (const auto& [workflow, entered] : entries) {
        auto values = entered.values;
        if (auto decoded = read_inputs(values, entered.images); auto* failure = std::get_if<Diagnostic>(&decoded)) {
            failure->location.workflow = workflow;
            return *failure;
        }
        inputs.push_back({workflow, std::move(values)});
    }
    RunTrigger trigger{TriggerKind::Manual, std::get<SchemaId>(SchemaIdFactory::parse<SchemaId>(
        repeat ? "visionpro.editor.series" : "visionpro.editor.solution"))};
    trigger.local_images = fixed_images;
    if (capture) { return session.run_solution(*capture, inputs, trigger, stop, {}, repeat ? &timing : nullptr); }
    const auto base = session.inspect().active;
    const auto owner = base ? Result<SolutionSessionId>{base->identity().session} : IdFactory::generate<SolutionSessionId>();
    if (const auto* failure = std::get_if<Diagnostic>(&owner)) { return *failure; }
    const auto identity = base ? base->identity() : SnapshotIdentity{std::get<SolutionSessionId>(owner),
        std::get<ConfigSnapshotId>(RuntimeIdFactory::from_value<ConfigSnapshotId>(1))};
    if (auto failure = workflow::detail::preflight_solution_inputs(draft, registry.descriptors(), identity, inputs, trigger)) {
        return std::move(failure->diagnostic);
    }
    if (stop.stop_requested()) { return issue(ErrorCode::SourceCancelled, "方案启动已取消。"); }
    auto provider = document.source ? FileResourceProvider::create(draft, document.source->directory(), document.source->resource_roots(), document.archives, document.devices)
                                    : FileResourceProvider::create(draft, document.directory, document.roots, document.archives, document.devices);
    if (auto* failure = std::get_if<Diagnostic>(&provider)) { return std::move(*failure); }
    auto resources = std::get<std::shared_ptr<FileResourceProvider>>(std::move(provider));
    auto published = base ? session.publish(*base, draft, resources) : session.activate(draft, resources);
    if (auto* failure = std::get_if<Diagnostic>(&published)) { return std::move(*failure); }
    capture = std::get<ConfigSnapshot>(std::move(published));
    return session.run_solution(*capture, inputs, trigger, stop, {}, repeat ? &timing : nullptr);
}

RunController::RunController(ToolRegistry registry, QObject* parent)
    : QObject(parent), registry_(std::move(registry))
{
    setObjectName(QStringLiteral("runController"));
    solution_timer_.setSingleShot(true);
    solution_timer_.setTimerType(Qt::PreciseTimer);
    connect(&solution_timer_, &QTimer::timeout, this, [this] {
        auto series = continuous_;
        if (!series || retiring_) { return; }
        if (std::chrono::steady_clock::now() < series->started + solution_period) {
            schedule_solution_round();
            return;
        }
        if (preparing_ || !active_.empty() || !triggers_.empty()) {
            stop_continuous_solution();
            emit operation_failed(issue(ErrorCode::InvalidState, "运行状态已改变，停止连续方案。"));
            return;
        }
        if (current_solution_) {
            if (auto updated = current_solution_(series->document.edit_generation)) {
                if (continuous_ != series || retiring_) { return; }
                auto& [draft, document] = *updated;
                if (auto projected = derive_camera_triggers(draft, registry_); auto* d = std::get_if<Diagnostic>(&projected)) {
                    stop_continuous_solution();
                    emit operation_failed(*d);
                    return;
                }
                if (!compatible_series(series->draft, draft, registry_)) {
                    stop_continuous_solution();
                    emit operation_failed(issue(ErrorCode::InvalidState, "方案结构、执行策略、触发或设备资源已改变，请重新确认后运行。"));
                    return;
                }
                series->fixed_images.clear();
                if (!fixed_images(draft, {}, {}, series->fixed_images)) { stop_continuous_solution(); return; }
                document.archives = archives_;
                document.devices = devices_;
                series->draft = std::move(draft);
                series->document = std::move(document);
                series->capture.reset();
            }
        }
        if (continuous_ == series && !retiring_) { submit_solution_round(series); }
    });
    camera_refresh_.setInterval(100);
    connect(&camera_refresh_, &QTimer::timeout, this, &RunController::reconcile_camera_reception);
    connect(this, &RunController::snapshot_published, this, &RunController::update_reception_plan);
    connect(this, &RunController::snapshot_published, this, [this] {
        if (triggers_.empty()) { return; }
        QTimer::singleShot(0, this, [this, generation = document_generation_] {
            if (document_generation_ == generation) { refresh_trigger_timers(); }
        });
    });
    refresh_.setInterval(50);
    connect(&refresh_, &QTimer::timeout, this, &RunController::refresh_progress);
    connect(&communication_refresh_, &QTimer::timeout, this, [this] {
        if (!communication_events_) { return; }
        auto state = communication_events_->status();
        for (auto& run : communication_events_->take_runs()) { record_submission(run, RunOrigin::Trigger); }
        if (!state.listening) { stop_communication_events(); return; }
        if (!switch_available_ || switch_available_()) {
            if (auto change = communication_events_->take_solution_switch()) {
                emit communication_switch_requested(*change);
                return;
            }
        }
        auto text = tr("监听中 · 收到 %1 · 匹配 %2 · 流程受理 %3 · 已回复 %4")
            .arg(state.received).arg(state.matches).arg(state.accepted).arg(state.replies);
        if (state.last_error) { text += tr(" · 最近诊断：%1").arg(QString::fromStdString(state.last_error->message)); }
        if (state.omitted_history) { text += tr(" · 省略的历史记录 %1").arg(state.omitted_history); }
        if (communication_status_ != text) { communication_status_ = std::move(text); emit changed(); }
    });
}

bool RunController::workflow_active(WorkflowId workflow) const noexcept
{
    return std::ranges::any_of(active_, [&](const auto& entry) { return entry.first.workflow == workflow; });
}

bool RunController::can_submit(const Workflow& flow) const noexcept
{
    // Reserve publications one at a time. Accepted work continues independently.
    return flow.enabled && station_phase_ == StationPhase::Idle && !preparing_ && !retiring_ && !continuous_ && !picking_
        && (flow.admission != WorkflowAdmission{} || !workflow_active(flow.id));
}

bool RunController::can_cancel(const RunHandle& run) const noexcept
{
    const auto found = active_.find(run.identity());
    return found != active_.end() && found->second.cancellable();
}

std::vector<RunHandle> RunController::cancellable_workflow_runs(WorkflowId workflow) const
{
    std::vector<RunHandle> targets;
    for (const auto& [identity, run] : active_) {
        if (identity.workflow == workflow && run.origin == RunOrigin::Manual && run.cancellable()
            && std::holds_alternative<WorkflowTarget>(run.handle.request().target())) {
            targets.push_back(run.handle);
        }
    }
    return targets;
}

SolutionActivity RunController::solution_activity() const noexcept
{
    if (retiring_) { return SolutionActivity::Idle; }
    if (solution_stop_) {
        return solution_stop_->stop_requested() ? SolutionActivity::CancelRequested : SolutionActivity::Running;
    }
    const bool cleaning = std::ranges::any_of(active_, [](const auto& entry) {
        return entry.second.origin == RunOrigin::Solution;
    });
    if (cleaning) { return SolutionActivity::CleaningUp; }
    return continuous_ ? SolutionActivity::Running : SolutionActivity::Idle;
}

bool RunController::ensure_session()
{
    if (!session_) {
        // The window owns current results and bounded history separately.
        auto created = WorkflowSession::create(registry_, {}, {0});
        if (auto* failure = std::get_if<Diagnostic>(&created)) {
            emit operation_failed(*failure);
            return false;
        }
        // Normal closing drains the session explicitly. Direct destruction of
        // a window also releases the session away from the GUI thread.
        if (!install_lifetime_) { install_lifetime_.emplace(); }
        if (!devices_) { devices_ = std::make_shared<SolutionDevices>(install_lifetime_->get_token()); }
        session_ = std::shared_ptr<WorkflowSession>(std::get<std::unique_ptr<WorkflowSession>>(std::move(created)).release(),
            [devices = devices_, lifetime = install_lifetime_->get_token()](WorkflowSession* session) {
                QThreadPool::globalInstance()->start([owner = std::unique_ptr<WorkflowSession>(session), devices, lifetime] {
                    (void)owner->close();
                    if (lifetime.stop_requested()) { devices->close(); }
                });
            });
        archives_ = std::shared_ptr<ImageArchivePool>(new ImageArchivePool, [](ImageArchivePool* pool) {
            QThreadPool::globalInstance()->start([owner = std::unique_ptr<ImageArchivePool>(pool)] {});
        });
    }
    return true;
}

std::shared_ptr<SolutionDevices> RunController::device_manager()
{
    return !retiring_ && ensure_session() ? devices_ : nullptr;
}

bool RunController::local_images_available() const
{
    return station_phase_ == StationPhase::Idle && !preparing_ && !retiring_ && !continuous_
        && !solution_stop_ && active_.empty() && triggers_.empty();
}

void RunController::cancel_image_picks()
{
    image_jobs_.clear();
    if (picking_) { picking_->request_stop(); }
}

void RunController::image_removed(NodeTarget target, int row, std::optional<ResourceId> replacement)
{
    const auto found = selections_.find({target.workflow, target.node, false});
    if (!replacement) {
        if (found != selections_.end()) { found->second.valid = false; }
        unavailable_sources_.insert({target.workflow, target.node});
        emit changed();
        return;
    }
    if (found == selections_.end()) { return; }
    auto& selection = found->second;
    if (row >= 0 && static_cast<std::size_t>(row) == selection.pick.index) {
        selection.valid = false;
        unavailable_sources_.insert({target.workflow, target.node});
        emit changed();
    } else {
        if (row >= 0 && static_cast<std::size_t>(row) < selection.pick.index) { --selection.pick.index; }
        selection.pick.resource = replacement;
    }
}

bool RunController::fixed_images(const Solution& solution, std::optional<WorkflowId> workflow,
    std::optional<NodeId> node, std::vector<LocalImagePick>& picks)
{
    for (auto& [key, selection] : selections_) {
        auto& pick = selection.pick;
        if ((workflow && pick.workflow != *workflow) || (node && pick.node != *node)) { continue; }
        const auto* flow = find_workflow(solution, pick.workflow);
        const auto* source = flow && flow->enabled ? find_node(*flow, pick.node) : nullptr;
        if (!is_image_source(source) || !source->enabled || source_enum(*source, "source_type", "Local") != "Local"
            || source_flag(*source, "auto_next", true) || source_flag(*source, "subscribe_folder") == pick.resource.has_value()) { continue; }
        if (selection.valid && source_flag(*source, "selected_only")) {
            const auto* items = source_value(*source, pick.resource ? "selected_indices" : "selected_files");
            const auto filename = std::filesystem::path(std::u8string(pick.path.begin(), pick.path.end())).filename().generic_u8string();
            selection.valid = items && items->elements() && std::ranges::any_of(*items->elements(), [&](const auto& item) {
                return pick.resource ? item.as_int64() && *item.as_int64() == static_cast<std::int64_t>(pick.index)
                    : item.as_string() && *item.as_string() == std::string(filename.begin(), filename.end());
            });
        }
        if (!selection.valid) {
            auto error = issue(ErrorCode::InputUnavailable, "固定图片读取失败、已移除或未勾选，请重新选择图片：" + pick.path);
            error.location.node = pick.node;
            error.location.workflow = pick.workflow;
            emit operation_failed(error);
            emit trigger_notice(QString::fromStdString(error.message));
            return false;
        }
        picks.push_back(pick);
        picks.back().debug = false;
    }
    return true;
}

void RunController::debug_local_image(Solution draft, RunDocument document, LocalImagePick pick,
    std::optional<SnapshotIdentity> current, PickReceiver receive)
{
    if (!local_images_available()) { emit trigger_notice(tr("正在运行，暂时无法调试图片。")); return; }
    // Invalidate the previous successful choice as soon as the user picks a new occurrence.
    selections_.insert_or_assign({pick.workflow, pick.node, !pick.resource}, ManualSelection{pick});
    image_jobs_.push_back({std::move(draft), std::move(document), std::move(pick), current, std::move(receive)});
    dispatch_image_pick();
}

void RunController::dispatch_image_pick()
{
    if (picking_ || image_jobs_.empty()) { return; }
    auto job = std::move(image_jobs_.front());
    image_jobs_.pop_front();
    const auto generation = document_generation_;
    if (!image_session_) {
        auto created = WorkflowSession::create(registry_, {}, {0});
        if (const auto* error = std::get_if<Diagnostic>(&created)) { job.receive(*error); return; }
        image_session_ = std::shared_ptr<WorkflowSession>(std::get<std::unique_ptr<WorkflowSession>>(std::move(created)).release(),
            [](WorkflowSession* owner) { QThreadPool::globalInstance()->start([owner] { delete owner; }); });
    }
    const auto token = picking_.emplace().get_token();
    auto receive = std::move(job.receive);
    const auto requested = std::make_shared<LocalImagePick>(std::move(job.pick));
    on_worker(this, [job = std::move(job), requested, isolated = image_session_, production = session_, token]() mutable -> Result<RunHandle> {
        auto& pick = *requested;
        pick.version = local_image_version(std::filesystem::path(std::u8string(pick.path.begin(), pick.path.end())));
        const auto* flow = find_workflow(job.draft, pick.workflow);
        const auto* source = flow && flow->enabled ? find_node(*flow, pick.node) : nullptr;
        if (!source || !source->enabled || !is_image_source(source) || source_enum(*source, "source_type", "Local") != "Local") {
            return issue(ErrorCode::InvalidRunRequest, "未找到启用的本地图像源。");
        }
        auto session = production;
        auto active = session ? session->inspect().active : std::nullopt;
        const bool same_variables = active && active->solution().id == job.draft.id
            && std::ranges::equal(active->solution().variables, job.draft.variables,
                [](const auto& a, const auto& b) { return a.id == b.id && a.type == b.type; });
        if (!active || !job.current || *job.current != active->identity()) {
            // Never publish an editor draft or install a device in the production session.
            // Only a local file resource, this node and its variable/coordinate declarations are needed.
            session = isolated;
            auto child = pick.node;
            std::set<NodeId> visited{child};
            for (;;) {
                const auto link = std::ranges::find(flow->containment, child, &Containment::child);
                if (link == flow->containment.end()) { break; }
                const auto* owner = find_node(*flow, link->parent);
                if (!owner || !owner->enabled || !std::holds_alternative<GroupConfiguration>(owner->configuration)
                    || !visited.insert(owner->id).second) {
                    return issue(ErrorCode::InvalidRunRequest, "图像源所在的组已禁用或不可用。");
                }
                child = owner->id;
            }
            Workflow local{flow->id, flow->name, {flow->interface.id, flow->interface.version}, {*source}, {}, {}, {pick.node}};
            local.local_variables = local_variable_definitions(*flow, pick.node);
            auto& node = local.nodes.front();
            std::erase_if(node.resources, [&](const auto& slot) { return slot.resource.id != pick.resource; });
            std::erase_if(node.bindings, [](const Binding& binding) { return std::holds_alternative<InputId>(binding.target); });
            Solution reduced{job.draft.id, job.draft.name, job.draft.format_version, job.draft.revision,
                {std::move(local)}, {}, job.draft.variables, {}, job.draft.coordinates};
            for (const auto& resource : job.draft.resources) {
                if (resource.id != pick.resource || (resource.kind != ResourceKind::Image && resource.kind != ResourceKind::DirectorySequence)) { continue; }
                auto& entry = reduced.resources.emplace_back(resource);
                // A missing, unrelated list member cannot veto this single explicit occurrence.
                if (auto* list = std::get_if<ImageSequenceResource>(&entry.location); list && list->embedded_sha256.empty()) {
                    list->missing = SequenceMissing::Skip;
                }
            }
            auto built = FileResourceProvider::create(reduced, job.document.directory, job.document.roots);
            if (const auto* bad = std::get_if<Diagnostic>(&built)) { return *bad; }
            auto provider = std::get<std::shared_ptr<FileResourceProvider>>(std::move(built));
            const auto base = session->inspect().active;
            auto published = base ? session->publish(*base, reduced, provider) : session->activate(reduced, provider);
            if (const auto* bad = std::get_if<Diagnostic>(&published)) { return *bad; }
            active = std::get<ConfigSnapshot>(std::move(published));
        }
        std::vector<GlobalVariableEntry> globals;
        if (!active->solution().variables.empty()) {
            auto view = (same_variables ? production : session)->shared_preview();
            if (const auto* bad = std::get_if<Diagnostic>(&view)) { return *bad; }
            auto values = std::get<std::shared_ptr<const SharedData>>(view)->read_all();
            if (const auto* bad = std::get_if<Diagnostic>(&values)) { return *bad; }
            globals = std::get<std::vector<GlobalVariableEntry>>(std::move(values));
        }
        RunTrigger trigger{TriggerKind::Debug, source_key<SchemaId>("visionpro.editor.local_image")};
        trigger.local_images.push_back(pick);
        auto request = RunRequest::create(*active, NodeTarget{pick.workflow,pick.node}, {}, trigger, {},
            DebugStatePolicy::IsolatedSession, globals);
        if (const auto* bad = std::get_if<Diagnostic>(&request)) { return *bad; }
        if (token.stop_requested()) { return issue(ErrorCode::SourceCancelled, "指定图片调试已取消。"); }
        auto submitted = session->submit(std::get<RunRequest>(request));
        if (const auto* bad = std::get_if<RunRejected>(&submitted)) { return bad->diagnostic; }
        const auto* run = std::get_if<RunHandle>(&submitted);
        if (!run) { return issue(ErrorCode::InvalidState, "当前流程正在运行，请稍后再试。"); }
        std::stop_callback stop(token, [&] { (void)run->cancel(); });
        auto waited = run->wait(RunWaitTarget::Quiescence, std::chrono::steady_clock::time_point::max());
        if (const auto* bad = std::get_if<Diagnostic>(&waited)) { return *bad; }
        return *run;
    }, [this, receive = std::move(receive), requested, generation, token](Result<RunHandle> result) {
        const auto& selected = *requested;
        picking_.reset();
        if (generation == document_generation_) {
            const bool current = !token.stop_requested() && receive(result);
            if (current && std::holds_alternative<Diagnostic>(result)) {
                unavailable_sources_.insert({selected.workflow, selected.node});
            }
            if (const auto* run = std::get_if<RunHandle>(&result)) {
                if (current) {
                    const auto found = selections_.find({selected.workflow, selected.node, !selected.resource});
                    if (found != selections_.end() && found->second.pick.serial == selected.serial) {
                        auto inspected = run->inspect();
                        const auto* status = std::get_if<RunProgress>(&inspected);
                        if (status && status->nodes.size() == 1 && status->nodes.front().invocation) {
                            auto value = run->lookup(*status->nodes.front().invocation);
                            auto* record = std::get_if<std::optional<NodeResult>>(&value);
                            found->second.valid = record && *record && (*record)->data().local_image_index.has_value();
                            found->second.pick.version = selected.version;
                        }
                    }
                    record_submission(*run, RunOrigin::Manual);
                    refresh_progress();
                } else {
                    runs_.push_back(*run);
                    trim_history();
                }
            }
        }
        dispatch_image_pick();
        emit changed();
    });
    emit changed();
}

void RunController::start(Solution draft, RunDocument document, RunArguments arguments, std::vector<RunImageInput> images)
{
    if (station_phase_ != StationPhase::Idle || preparing_ || retiring_ || continuous_ || picking_ || !ensure_session()) { return; }
    if (auto derived = derive_camera_triggers(draft, registry_); auto* failure = std::get_if<Diagnostic>(&derived)) {
        emit operation_failed(*failure);
        return;
    }
    const auto target = std::visit([](const auto& t) { return t.workflow; }, arguments.target);
    const auto* target_node = std::get_if<NodeTarget>(&arguments.target);
    if (!fixed_images(draft, target, target_node ? std::optional{target_node->node} : std::nullopt, arguments.trigger.local_images)) { return; }
    const auto* selected = find_workflow(draft, target);
    if (!selected || !selected->enabled) {
        emit operation_failed(issue(ErrorCode::InvalidRunRequest, "当前流程不存在或已禁用。"));
        return;
    }
    if (selected->trigger && selected->trigger->camera &&
        std::holds_alternative<CameraAcquisitionSettings>(camera_route_acquisition(draft, *selected))) {
        emit trigger_notice(tr("该流程由外部信号触发，请确认相机已开始采集。"));
        return;
    }
    if (arguments.debug_state && arguments.debug_state != DebugStatePolicy::Active) {
        if (!camera_routes_compatible(draft)) {
            emit operation_failed(issue(ErrorCode::InvalidState,"相机绑定已改变，请先使新方案生效。"));
            return;
        }
        for (const auto& [id, source] : triggers_) {
            if (!source.camera || source.stopping) { continue; }
            const auto* flow = find_workflow(draft, id);
            if (flow && flow->enabled && flow->trigger && flow->trigger->camera) {
                const auto device = std::ranges::find(draft.resources, flow->trigger->camera->device, &ResourceDefinition::id);
                if (device != draft.resources.end() && source.control->matches_camera(id, *flow->trigger, *device)) { continue; }
            }
            auto failure = issue(ErrorCode::InvalidState, "调试草稿会替换正在采集的相机，请先停止采集。");
            failure.location.solution = draft.id;
            failure.location.workflow = id;
            emit operation_failed(failure);
            return;
        }
    }
    document.archives = archives_;
    document.devices = devices_;
    auto outcome = std::make_shared<std::optional<Admission>>();
    const auto subscribe_capacity = observing_ && !observation_ ? observation_capacity_ : 0;
    const auto generation = observation_generation_;
    const auto edit_generation = document.edit_generation;
    auto* worker = QThread::create([outcome, session = session_, draft = std::move(draft), document = std::move(document),
        arguments = std::move(arguments), images = std::move(images), subscribe_capacity]() mutable {
        try {
            outcome->emplace(prepare_run(*session, draft, document, std::move(arguments), images, subscribe_capacity));
        } catch (const std::exception& failure) {
            outcome->emplace(Admission{RunRejected{issue(ErrorCode::ExecutionBoundaryFailure, failure.what())}});
        } catch (...) {
            outcome->emplace(Admission{RunRejected{issue(ErrorCode::ExecutionBoundaryFailure, "Could not prepare the run.")}});
        }
    });
    connect(worker, &QThread::finished, this, [this, outcome, generation, edit_generation] {
        preparing_ = false;
        auto& admitted = outcome->value();
        if (retiring_) {
            admitted.observation.reset();
            close_session();
            return;
        }
        if (observing_ && generation == observation_generation_ && admitted.observation) {
            observation_ = std::move(admitted.observation);
        } else {
            subscribe();
        }
        if (const auto* run = std::get_if<RunHandle>(&admitted.submission)) {
            emit snapshot_published(run->identity().snapshot, edit_generation);
        }
        record_submission(admitted.submission, RunOrigin::Manual);
        emit changed();
    });
    connect(worker, &QThread::finished, worker, &QObject::deleteLater);
    preparing_ = true;
    emit changed();
    worker->start();
}

void RunController::start_solution(Solution draft, RunDocument document, std::vector<SolutionEntryInputs> inputs, bool continuous)
{
    if (!can_start() || !ensure_session()) { return; }
    std::vector<LocalImagePick> picks;
    if (!fixed_images(draft, {}, {}, picks)) { return; }
    if (auto derived = derive_camera_triggers(draft, registry_); auto* failure = std::get_if<Diagnostic>(&derived)) {
        emit operation_failed(*failure);
        return;
    }
    if (continuous && !triggers_.empty()) {
        emit operation_failed(issue(ErrorCode::InvalidState, "请先停止流程触发，再连续运行方案。"));
        return;
    }
    document.archives = archives_;
    document.devices = devices_;
    solution_report_.reset();
    displayed_workflows_.clear();
    displayed_debug_.clear();
    emit solution_started(draft.id);
    auto series = std::make_shared<SolutionSeries>(std::move(draft), std::move(document), std::move(inputs), continuous);
    series->fixed_images = std::move(picks);
    if (continuous) { continuous_ = series; }
    submit_solution_round(series);
}

void RunController::submit_solution_round(const std::shared_ptr<SolutionSeries>& series)
{
    series->started = std::chrono::steady_clock::now();
    solution_stop_.emplace();
    auto outcome = std::make_shared<std::optional<Result<SolutionRunReport>>>();
    const auto edit_generation = series->document.edit_generation;
    auto* worker = QThread::create([outcome, session = session_, series, registry = registry_, stop = solution_stop_->get_token()] {
        try { *outcome = series->execute(*session, registry, stop); }
        catch (...) { *outcome = issue(ErrorCode::ExecutionBoundaryFailure, "Unable to execute the solution round."); }
    });
    connect(worker, &QThread::finished, this, [this, outcome, edit_generation] {
        preparing_ = false;
        solution_stop_.reset();
        if (retiring_) { close_session(); return; }
        // Replace the complete set at a round boundary, including skipped or failed flows.
        displayed_workflows_.clear();
        displayed_debug_.clear();
        if (auto* failure = std::get_if<Diagnostic>(&outcome->value())) {
            solution_report_.reset();
            continuous_.reset();
            emit operation_failed(*failure);
        } else {
            solution_report_ = std::get<SolutionRunReport>(std::move(outcome->value()));
            if (solution_report_->status != ExecutionStatus::Succeeded || solution_report_->policy_stop || solution_report_->runs.empty()) {
                continuous_.reset();
            }
            for (const auto& child : solution_report_->runs) { record_submission(child, RunOrigin::Solution); }
            // Direct signal handlers may retire this document or clear the report.
            const auto snapshot = solution_report_->snapshot;
            const auto sequence = solution_report_->sequence;
            const auto current = [&] {
                return solution_report_ && solution_report_->snapshot == snapshot && solution_report_->sequence == sequence;
            };
            emit snapshot_published(snapshot, edit_generation);
            if (!current()) { return; }
            const auto diagnostics = solution_report_->diagnostics;
            for (const auto& diagnostic : diagnostics) {
                emit operation_failed(diagnostic);
                if (!current()) { return; }
            }
            if (solution_report_->status == ExecutionStatus::Succeeded && solution_report_->policy_stop) {
                emit trigger_notice(tr("整方案第 %1 轮因 NG 停止。").arg(solution_report_->sequence));
            } else if (solution_report_->diagnostics.empty()) {
                emit trigger_notice(tr("已收到整方案第 %1 轮报告。").arg(solution_report_->sequence));
            }
            if (!current()) { return; }
            subscribe();
            refresh_progress();
            return;
        }
        emit changed();
    });
    connect(worker, &QThread::finished, worker, &QObject::deleteLater);
    preparing_ = true;
    emit changed();
    if (!solution_report_) { emit trigger_notice(tr("整方案正在运行…")); }
    worker->start();
}

void RunController::cancel_solution()
{
    ++stop_generation_;
    const bool repeating = solution_continuous();
    continuous_.reset();
    solution_timer_.stop();
    if ((solution_stop_ && solution_stop_->request_stop()) || repeating) { emit changed(); }
}

void RunController::stop_continuous_solution()
{
    ++stop_generation_;
    if (!continuous_) { return; }
    continuous_.reset();
    solution_timer_.stop();
    emit trigger_notice(solution_stop_ || !active_.empty() ? tr("已停止发起新轮，等待当前轮结束。") : tr("已停止连续运行。"));
    emit changed();
}

void RunController::schedule_solution_round()
{
    if (!continuous_ || solution_stop_ || retiring_ || !active_.empty() || solution_timer_.isActive()) { return; }
    if (!solution_report_ || solution_report_->status != ExecutionStatus::Succeeded || solution_report_->policy_stop) {
        continuous_.reset();
        return;
    }
    using namespace std::chrono;
    const auto remaining = continuous_->started + solution_period - steady_clock::now();
    solution_timer_.start(std::max(milliseconds{0}, ceil<milliseconds>(remaining)));
}

std::optional<RunHandle> RunController::displayed_workflow(WorkflowId id) const
{
    const auto current = displayed_workflows_.find(id);
    if (current == displayed_workflows_.end()) { return {}; }
    return current->second;
}

std::optional<RunHandle> RunController::displayed_module(WorkflowId flow, std::optional<NodeId> node) const
{
    if (node) {
        if (unavailable_sources_.contains({flow, *node})) { return {}; }
        const auto debug = displayed_debug_.find({flow, *node});
        if (debug != displayed_debug_.end()) { return debug->second; }
    }
    return displayed_workflow(flow);
}

std::vector<RunHandle> RunController::displayed_runs() const
{
    std::vector<RunHandle> result;
    result.reserve(displayed_workflows_.size() + displayed_debug_.size());
    for (const auto& entry : displayed_workflows_) { result.push_back(entry.second); }
    for (const auto& entry : displayed_debug_) { result.push_back(entry.second); }
    std::ranges::sort(result, {}, [](const auto& run) { return run.identity().run.value(); });
    return result;
}

bool RunController::displaying_snapshot(const SnapshotIdentity& snapshot) const
{
    const auto matches = [&](const auto& entry) { return entry.second.identity().snapshot == snapshot; };
    return std::ranges::any_of(displayed_workflows_, matches) || std::ranges::any_of(displayed_debug_, matches);
}

void RunController::prune_display(const Solution& draft)
{
    const auto removed = std::erase_if(displayed_workflows_, [&](const auto& entry) {
        return !find_workflow(draft, entry.first);
    });
    const auto debug = std::erase_if(displayed_debug_, [&](const auto& entry) {
        const auto* flow = find_workflow(draft, entry.first.first);
        return !flow || !find_node(*flow, entry.first.second);
    });
    if (removed || debug) { emit changed(); }
}

bool RunController::clear_retained_results()
{
    if (!can_design_runtime() || !can_start_communication_events()) { return false; }
    runs_.clear();
    displayed_workflows_.clear();
    displayed_debug_.clear();
    solution_report_.reset();
    emit changed();
    return true;
}

void RunController::record_submission(const RunSubmission& submission, RunOrigin origin, std::string description)
{
    if (const auto* handle = std::get_if<RunHandle>(&submission)) {
        active_.emplace(handle->identity(), ActiveRun{*handle, origin});
        runs_.push_back(*handle);
        const auto flow = handle->identity().workflow;
        if (const auto* debug = std::get_if<NodeTarget>(&handle->request().target())) {
            unavailable_sources_.erase({flow, debug->node});
            displayed_debug_.insert_or_assign({flow, debug->node}, *handle);
        } else {
            std::erase_if(unavailable_sources_, [flow](const auto& id) { return id.first == flow; });
            std::erase_if(displayed_debug_, [flow](const auto& entry) { return entry.first.first == flow; });
            displayed_workflows_.insert_or_assign(flow, *handle);
        }
        if (!refresh_.isActive()) { refresh_.start(); }
    } else if (const auto* rejected = std::get_if<RunRejected>(&submission)) {
        auto failure = rejected->diagnostic;
        failure.message = std::move(description) + failure.message;
        emit operation_failed(failure);
    } else {
        const auto& busy = std::get<RunBusy>(submission);
        auto failure = issue(ErrorCode::InvalidState, std::move(description) + "Workflow is busy (active run "
            + std::to_string(busy.active.run.value()) + ").");
        failure.location.workflow = busy.active.workflow;
        emit operation_failed(failure);
    }
}

void RunController::cancel(const RunHandle& run)
{
    if (!can_cancel(run)) { return; }
    auto cancelled = run.cancel();
    if (const auto* failure = std::get_if<Diagnostic>(&cancelled)) {
        emit operation_failed(*failure);
        return;
    }
    active_.at(run.identity()).cancelling = true;
    emit changed();
}

Result<std::optional<SessionSharedPreview>> RunController::shared_preview() const
{
    if (preparing_ || retiring_) { return issue(ErrorCode::InvalidState, "Shared data is changing sessions. Refresh after publication."); }
    const auto active = session_ ? session_->inspect().active : std::nullopt;
    if (!active) { return std::optional<SessionSharedPreview>{}; }
    auto view = session_->shared_preview();
    if (const auto* failure = std::get_if<Diagnostic>(&view)) { return *failure; }
    auto joins = session_->correlation_preview();
    if (const auto* failure = std::get_if<Diagnostic>(&joins)) { return *failure; }
    return std::optional{SessionSharedPreview{*active, std::get<std::shared_ptr<const SharedData>>(std::move(view)),
        std::get<std::shared_ptr<const CorrelationJoinAccess>>(std::move(joins))}};
}

bool RunController::can_reset_state(const NodeTarget& target) const
{
    if (!session_ || preparing_ || retiring_ || workflow_active(target.workflow)) { return false; }
    const auto active = session_->inspect().active;
    const auto* flow = active ? find_workflow(active->solution(), target.workflow) : nullptr;
    const auto* node = flow ? find_node(*flow, target.node) : nullptr;
    return node && supports_explicit_reset(*node,registry_);
}
bool supports_explicit_reset(const Node& node,const ToolRegistry& registry)
{
    const auto* configuration = std::get_if<ToolConfiguration>(&node.configuration);
    const auto* tool = configuration ? registry.find_descriptor(configuration->type) : nullptr;
    if (!tool || !tool->state) { return false; }
    const auto resettable = [](StateScope scope, StateResetPolicy reset) {
        return scope == StateScope::SolutionSession && reset == StateResetPolicy::DomainStartAndExplicit;
    };
    const auto& policy = tool->state_parameters.policy;
    if (!policy) { return resettable(tool->state->scope, tool->state->reset); }
    const auto parameter = std::ranges::find(tool->parameters, policy->id, &ParameterDescriptor::id);
    const auto binding = std::ranges::find(node.bindings, BindingTarget{policy->id}, &Binding::target);
    const ConfigValue* value = nullptr;
    if (binding == node.bindings.end()) {
        if (parameter != tool->parameters.end() && parameter->default_value) { value = &*parameter->default_value; }
    } else if (binding->sources.size() == 1) { value = std::get_if<ConfigValue>(&binding->sources.front()); }
    if (!value || !value->as_enum()) { return false; }
    const auto choice = std::ranges::find(policy->choices, *value->as_enum(), &StatePolicyChoice::choice);
    return choice != policy->choices.end() && resettable(choice->scope, choice->reset);
}

Result<std::monostate> RunController::reset_state(const NodeTarget& target)
{
    if (!session_ || preparing_ || retiring_) { return issue(ErrorCode::InvalidState, "State reset requires an active session."); }
    return session_->reset_node_state(target);
}

void RunController::flush_archive()
{
    if (!can_flush_archive()) { return; }
    preparing_ = true;
    emit changed();
    on_worker(this,[pool=archives_] { return pool->flush(); },[this](infrastructure::ArchiveCheck result) {
        preparing_ = false;
        if (const auto* failure = std::get_if<Diagnostic>(&result)) { emit operation_failed(*failure); }
        else { emit trigger_notice(tr("存图队列已完成写入。")); }
        if (retiring_) { close_session(); } else { emit changed(); }
    });
}

bool RunController::can_retry_station() const noexcept
{
    return station_phase_ == StationPhase::Faulted && !preparing_ && !retiring_ && active_.empty()
        && !communication_attaching_ && !communication_stopping_ && !communication_events_;
}

void RunController::station_failed(QString reason)
{
    pending_install_.reset();
    station_phase_ = StationPhase::Faulted;
    station_fault_ = std::move(reason);
    stop_communication_events();
    emit trigger_notice(station_fault_);
    emit changed();
}

void RunController::station_ready()
{
    station_phase_ = StationPhase::Idle;
    station_fault_.clear();
    emit changed();
}

void RunController::retry_station(const SolutionDocument& document, std::uint64_t edit_generation)
{
    if (!can_retry_station()) { return; }
    station_fault_.clear();
    // A listener failure must not replay the document-loaded notification.
    const auto active = session_ ? session_->inspect().active : std::nullopt;
    if (active && active->solution().id == document.solution().id &&
        active->solution().revision == document.solution().revision) {
        reconnect_station_ = true;
        station_phase_ = StationPhase::Listening;
        emit changed();
    } else {
        if (active) { reset_document(); }
        document_installed(document, edit_generation, true);
    }
}

void RunController::document_installed(const SolutionDocument& document, std::uint64_t edit_generation, bool station_switch)
{
    if (!document.can_save() || document.offline_device_draft()) return;
    const auto& solution=document.solution();
    if (!has_solution_devices(solution) &&
        std::ranges::none_of(solution.communication_signals,&CommunicationSignalRule::enabled)) return;
    if (station_switch) {
        station_phase_ = retiring_ ? StationPhase::Releasing : StationPhase::Installing;
        station_fault_.clear();
        reconnect_station_ = false;
    }
    pending_install_.emplace(document,edit_generation);
    if (!retiring_) { activate_installed_document(); }
    else if (station_switch) { emit changed(); }
}

void RunController::activate_installed_document()
{
    if (!pending_install_ || retiring_) { return; }
    auto [document, generation] = std::move(*pending_install_);
    pending_install_.reset();
    if (station_phase_ == StationPhase::Releasing) { station_phase_ = StationPhase::Installing; }
    if (!ensure_session()) {
        if (station_phase_ == StationPhase::Installing) { station_failed(tr("无法为目标方案创建会话。")); }
        return;
    }
    preparing_ = true;
    const auto token = install_lifetime_->get_token();
    emit changed();
    on_worker(this, [session=session_, devices=devices_, document=std::move(document),token] {
        return activate_solution(*session,document,devices,token);
    }, [this,generation,token](Result<ConfigSnapshot> outcome) {
        preparing_ = false;
        if (!token.stop_requested() && !retiring_) {
            if (const auto* failure = std::get_if<Diagnostic>(&outcome)) {
                if (station_phase_ == StationPhase::Installing || station_phase_ == StationPhase::Faulted) {
                    // activate() can commit the capture before its device installation
                    // fails. Do not reuse that capture on a listener-only retry.
                    cancel_installed_document();
                    retiring_ = true;
                    station_failed(tr("目标设备安装失败　%1").arg(QString::fromStdString(failure->message)));
                }
                emit operation_failed(*failure);
            } else {
                if (station_phase_ == StationPhase::Installing) { station_phase_ = StationPhase::Listening; }
                emit snapshot_published(std::get<ConfigSnapshot>(outcome).identity(),generation);
            }
        }
        if (retiring_) { close_session(); }
        emit changed();
    });
}

void RunController::cancel_installed_document()
{
    pending_install_.reset();
    if (install_lifetime_) { install_lifetime_->request_stop(); install_lifetime_.reset(); }
}

void RunController::reconcile_cameras(const Solution& draft, const std::filesystem::path& directory)
{
    refresh_camera_flows(draft);
    std::vector<ResourceDefinition> catalog;
    for (const auto& resource : draft.resources) {
        if (is_camera_resource(resource)) { catalog.push_back(resource); }
    }
    if (std::ranges::equal(camera_catalog_, catalog, [](const auto& a, const auto& b) {
        return a.id == b.id && a.location == b.location;
    })) { return; }
    camera_catalog_ = std::move(catalog);
    camera_catalog_update_.request_stop();
    camera_catalog_update_ = {};
    const auto token = camera_catalog_update_.get_token();
    // indexChanged also fires inside edit_draft. Let the window finish its
    // connection handoff first, and collapse changes within the same event.
    QTimer::singleShot(0, this, [this, token, directory] {
        if (token.stop_requested() || !devices_ || retiring_) { return; }
        const auto generation = document_generation();
        on_worker(this, [owner = devices_, catalog = camera_catalog_, generation, directory, token] {
            return owner->reconcile_camera_setups(catalog, generation, directory, false, token);
        }, [this, token](Result<std::monostate> result) {
            if (token.stop_requested()) { return; }
            if (auto* failure = std::get_if<Diagnostic>(&result)) { emit operation_failed(*failure); }
        });
    });
}

void RunController::reset_document(bool same_document)
{
    cancel_image_picks();
    unavailable_sources_.clear();
    image_session_.reset();
    if (!same_document) { selections_.clear(); }
    camera_catalog_update_.request_stop();
    camera_catalog_.clear();
    pending_install_.reset();
    if (!same_document) {
        ++camera_document_generation_;
        cancel_installed_document();
        if (retiring_ && !session_ && devices_) {
            QThreadPool::globalInstance()->start([owner = std::exchange(devices_, {})] { owner->close(); });
        }
    }
    retain_devices_ = same_document && devices_ && install_lifetime_;
    station_phase_ = StationPhase::Idle;
    station_fault_.clear();
    reconnect_station_ = false;
    ++stop_generation_;
    if (retiring_) { return; }
    continuous_.reset();
    solution_timer_.stop();
    if (solution_stop_) { solution_stop_->request_stop(); }
    solution_report_.reset();
    ++document_generation_;
    disarm_triggers();
    ++reception_revision_;
    camera_refresh_.stop();
    camera_snapshot_.reset();
    reception_.clear();
    draft_camera_receivers_.clear();
    flow_flags_.clear();
    camera_opening_.clear();
    stale_bindings_.clear();
    reception_faults_.clear();
    observing_cameras_ = false;
    camera_status_.clear();
    unsubscribe();
    dropped_ = 0;
    refresh_.stop();
    active_.clear();
    runs_.clear();
    displayed_workflows_.clear();
    displayed_debug_.clear();
    retiring_ = session_ || preparing_;
    if (!retiring_ && !same_document && devices_) {
        QThreadPool::globalInstance()->start([owner = std::exchange(devices_, {})] { owner->close(); });
    }
    if (retiring_ && !preparing_) { close_session(); }
    emit changed();
}

void RunController::close_session()
{
    if (!session_) {
        retiring_ = false;
        emit changed();
        return;
    }
    std::vector<std::shared_ptr<TriggerControl>> retired;
    std::vector<std::shared_ptr<CameraTriggerStream>> cameras;
    for (const auto& [id,route] : camera_routes_) { cameras.push_back(route->stream); }
    camera_routes_.clear();
    for (auto& entry : triggers_) {
        retired.push_back(std::move(entry.second.control));
        if (entry.second.camera) { cameras.push_back(std::move(entry.second.camera)); }
    }
    triggers_.clear(); // Timers are GUI-thread objects.
    auto failure = std::make_shared<std::optional<Diagnostic>>();
    const bool retain = std::exchange(retain_devices_, false);
    auto* worker = QThread::create([session = std::exchange(session_, {}), retain,
            devices = retain ? devices_ : std::exchange(devices_, {}),
            archives = std::exchange(archives_, {}), retired = std::move(retired),
            cameras = std::move(cameras), failure] {
        for (const auto& camera : cameras) {
            auto released = camera->close();
            if (auto* diagnostic = std::get_if<Diagnostic>(&released)) { *failure = std::move(*diagnostic); }
        }
        auto closed = session->close();
        if (auto* diagnostic = std::get_if<Diagnostic>(&closed)) { *failure = std::move(*diagnostic); }
        // A disarmed event can still be returning from a resource preflight.
        // It owns no run, so closing the session alone cannot wait for it.
        for (const auto& source : retired) {
            auto stopped = source->stop(TriggerStopMode::Drain, std::chrono::steady_clock::time_point::max());
            if (auto* diagnostic = std::get_if<Diagnostic>(&stopped)) { *failure = std::move(*diagnostic); }
        }
        if (!retain) { devices->close(); }
        if (archives) {
            auto flushed = archives->flush();
            if (auto* error = std::get_if<Diagnostic>(&flushed)) { *failure = std::move(*error); }
        }
    });
    connect(worker, &QThread::finished, this, [this, failure] {
        retiring_ = false;
        if (*failure) {
            if (station_phase_ == StationPhase::Releasing) {
                station_failed(tr("旧方案清理失败　%1").arg(QString::fromStdString((*failure)->message)));
            }
            emit operation_failed(**failure);
        }
        activate_installed_document();
        emit changed();
    });
    connect(worker, &QThread::finished, worker, &QObject::deleteLater);
    worker->start();
}

void RunController::set_observing(bool visible)
{
    if (observing_ == visible) { return; }
    observing_ = visible;
    if (visible) { subscribe(); }
    else { unsubscribe(); }
}

void RunController::set_limits(std::size_t history, std::size_t notifications)
{
    history_limit_ = history;
    trim_history();
    const auto capacity = std::max<std::size_t>(1, notifications);
    if (observation_capacity_ != capacity) {
        unsubscribe();
        observation_capacity_ = capacity;
        subscribe();
    }
    emit changed();
}

void RunController::subscribe()
{
    if (!observing_ || observation_ || !session_ || preparing_ || retiring_) { return; }
    auto observed = session_->observe(observation_capacity_);
    if (auto* observer = std::get_if<RunObservation>(&observed)) { observation_.emplace(std::move(*observer)); }
}

void RunController::unsubscribe()
{
    if (observation_) {
        const auto state = observation_->wait(std::chrono::steady_clock::now());
        dropped_ += state.dropped - subscription_dropped_;
    }
    observation_.reset();
    subscription_dropped_ = 0;
    ++observation_generation_;
}

void RunController::trim_history()
{
    const auto completed = runs_.size() - active_.size();
    if (completed > history_limit_) {
        auto excess = completed - history_limit_;
        std::erase_if(runs_, [&](const RunHandle& run) {
            if (!excess || active_.contains(run.identity())) { return false; }
            --excess;
            return true;
        });
    }
}

void RunController::refresh_progress()
{
    std::vector<Diagnostic> failures;
    std::vector<std::pair<RunHandle, ExecutionStatus>> finished;
    for (auto it = active_.begin(); it != active_.end();) {
        auto& tracked = it->second;
        auto inspected = tracked.handle.inspect();
        if (const auto* progress = std::get_if<RunProgress>(&inspected)) {
            tracked.inspection_failed = false;
            tracked.status = progress->status;
            if (tracked.origin == RunOrigin::Solution && (progress->end_continuous || progress->policy_stop)) {
                continuous_.reset();
            }
            if (progress->quiescent) {
                finished.emplace_back(tracked.handle, tracked.status);
                it = active_.erase(it);
                continue;
            }
        } else if (!std::exchange(tracked.inspection_failed, true)) {
            if (tracked.origin == RunOrigin::Solution) { continuous_.reset(); }
            failures.push_back(std::get<Diagnostic>(std::move(inspected)));
        }
        ++it;
    }
    trim_history();
    if (active_.empty()) { refresh_.stop(); }
    schedule_solution_round();
    // A single refresh covers the buffered notifications. Inspecting the
    // admitted handles also recovers exact progress after overflow or
    // while the panel is detached.
    if (observation_) {
        for (std::size_t count = 0; count < observation_capacity_; ++count) {
            const auto next = observation_->wait(std::chrono::steady_clock::now());
            dropped_ += next.dropped - subscription_dropped_;
            subscription_dropped_ = next.dropped;
            if (next.closed || !next.event) { break; }
        }
    }
    for (const auto& [handle, status] : finished) { emit run_finished(handle, status); }
    for (const auto& failure : failures) { emit operation_failed(failure); }
    refresh_trigger_timers();
    emit changed();
}

} // namespace visionpro::ui
