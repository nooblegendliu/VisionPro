#include "production_tool_catalog.hpp"
#include <visionpro/core/id_factory.hpp>
#include <visionpro/core/schema_id_factory.hpp>
#include <visionpro/infrastructure/camera.hpp>
#include <visionpro/infrastructure/device_migration.hpp>
#include <visionpro/infrastructure/camera_trigger.hpp>
#include <visionpro/infrastructure/solution_file.hpp>
#include <visionpro/infrastructure/solution_devices.hpp>
#include <visionpro/workflow/copy.hpp>
#include <visionpro/workflow/validation.hpp>
#include <algorithm>
#include <condition_variable>
#include <future>
#include <initializer_list>
#include <iostream>
#include <stdexcept>

namespace {
using namespace visionpro::core;
using namespace visionpro::infrastructure;
using namespace visionpro::workflow;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
void check(bool condition, const char* message) { if (!condition) { throw std::runtime_error(message); } }
template<class T> T take(Result<T> value)
{
    if (auto* failure = std::get_if<Diagnostic>(&value)) { throw std::runtime_error(failure->message); }
    return std::get<T>(std::move(value));
}
template<class Id> Id key(std::string_view text) { return take(SchemaIdFactory::parse<Id>(text)); }

// Hold a captured image between read-only preparation and final admission.
struct CameraPreflight final : InvocationResourceProvider {
    explicit CameraPreflight(std::shared_ptr<FileResourceProvider> files) : files(std::move(files)) {}
    std::shared_ptr<FileResourceProvider> files;
    mutable std::mutex mutex;
    mutable std::condition_variable changed;
    mutable bool pause{}, arrived{}, resume{};
    void arm() { const std::lock_guard lock(mutex); pause=true; arrived=resume=false; }
    void release() { const std::lock_guard lock(mutex); resume=true; changed.notify_all(); }
    bool waiting() { std::unique_lock lock(mutex); return changed.wait_for(lock, 3s, [&]{return arrived;}); }
    std::span<const ResourceKind> kinds() const noexcept override { return files->kinds(); }
    void activate_devices(const ConfigSnapshot& snapshot) override { files->activate_devices(snapshot); }
    void release_devices(SolutionSessionId session) override { files->release_devices(session); }
    Result<std::monostate> preflight(const ExecutionPlan& plan) const override {
        std::unique_lock lock(mutex);
        if (std::exchange(pause, false)) {
            arrived=true; changed.notify_all();
            if (!changed.wait_for(lock, 4s, [&]{return resume;})) { throw std::runtime_error("Camera preflight test timed out."); }
        }
        lock.unlock();
        return files->preflight(plan);
    }
    Result<std::shared_ptr<const ResourceLease>> acquire(const ToolExecutionConfiguration& c, const ToolResourceBinding& b) override
    { return files->acquire(c,b); }
};

void route_preflight()
{
    auto registry = take(visionpro::app::make_production_tool_registry());
    auto draft = take(load_solution(VISIONPRO_CAMERA_DIRECTORY,registry)).solution();
    const auto a = draft.workflows.back().id;
    auto second = draft.workflows.back();
    const auto b = second.id = take(IdFactory::generate<WorkflowId>());
    second.trigger->source = key<SchemaId>("camera.backup");
    auto& node = second.nodes.front();
    second.entries.front() = node.id = take(IdFactory::generate<NodeId>());
    std::get<ScopedInputReference>(node.bindings.front().sources.front()).workflow = b;
    for (auto& mapping : second.outputs) { mapping.source.workflow=b; mapping.source.node=node.id; }
    draft.workflows.push_back(std::move(second));
    auto camera = draft.resources.front();
    draft.camera_trigger_routes.push_back({camera.id,{a,b}});
    const auto devices = std::make_shared<SolutionDevices>();
    auto provider = std::make_shared<CameraPreflight>(take(FileResourceProvider::create(draft, {}, {}, {}, devices)));
    std::shared_ptr<WorkflowSession> session = take(WorkflowSession::create(registry,provider));
    auto snapshot = take(session->activate(draft));
    const auto sim = simulated_camera();
    sim->set_periodic_hardware_pulses(false);
    auto open = [&]{return take(CameraTriggerStream::open_route(draft,camera.id,session,devices));};
    auto stream = open();
    auto pulse = [&](std::uint64_t frame) {
        auto f = std::async(std::launch::async,[stream]{return stream->next();});
        check(sim->wait_until_armed(Clock::now()+2s),"Camera was not ready for the controlled pulse.");
        sim->pulse(frame);
        return f;
    };
    auto expect_run = [&](const auto& result, WorkflowId target, std::uint64_t seq, std::uint64_t frame) {
        if (const auto* bad = std::get_if<Diagnostic>(&result)) { throw std::runtime_error("Pulse " + std::to_string(frame) + ": " + bad->message); }
        const auto& receipt = std::get<TriggerReceipt>(result);
        if (const auto* bad = std::get_if<RunRejected>(&receipt.submission)) { throw std::runtime_error("Rejected pulse " + std::to_string(frame) + ": " + bad->diagnostic.message); }
        check(std::holds_alternative<RunHandle>(receipt.submission),"An idle candidate unexpectedly returned busy.");
        const auto& run = std::get<RunHandle>(receipt.submission);
        check(run.identity().run.value()==seq && run.identity().workflow==target &&
            receipt.camera->device_frame_number==frame && run.admission()==RunAdmission::Immediate,
            "A late frame consumed an extra run identity or reached the wrong workflow.");
        check(take(run.wait(RunWaitTarget::Quiescence,Clock::now()+2s)).progress.status==ExecutionStatus::Succeeded,
            "Camera consumer failed.");
    };
    provider->arm();
    auto first = pulse(101);
    check(provider->waiting(),"Captured frame never entered preflight.");
    take(stream->disarm_candidate(a)); provider->release();
    expect_run(first.get(),b,1,101); // B alone remains eligible when the frame commits.

    provider->arm();
    auto stale = pulse(102);
    check(provider->waiting(),"Second frame never entered preflight.");
    take(devices->disconnect(camera)); take(devices->connect(camera)); provider->release();
    check(std::holds_alternative<Diagnostic>(stale.get()) && stream->statistics().accepted==1,
        "A captured frame crossed a physical reconnect during preflight.");
    take(stream->close());
    stream = open();
    provider->arm();
    auto stopped = pulse(103);
    check(provider->waiting(),"Third frame never entered preflight.");
    stream->request_stop(); provider->release();
    check(std::holds_alternative<Diagnostic>(stopped.get()),"A frame was committed after explicit disarm.");
    take(stream->close());
    stream=open();
    expect_run(pulse(104).get(),a,2,104);

    provider->arm();
    auto old_draft = pulse(105);
    check(provider->waiting(),"Fifth frame never entered preflight.");
    draft.name = "same camera and route";
    snapshot = take(session->publish(snapshot,draft,provider)); provider->release();
    auto skipped = take(old_draft.get());
    check(std::holds_alternative<RunRejected>(skipped.submission) && skipped.camera->device_frame_number==105,
        "A frame prepared against a replaced snapshot should be recorded once, without replay.");
    const auto captured = pulse(106).get();
    expect_run(captured,a,3,106);

    take(stream->close());
    // Exercise the source gate directly with a real simulated frame, including the
    // case where a second commit could otherwise dispatch the same pulse to B.
    const auto& receipt = std::get<TriggerReceipt>(captured);
    const auto& run = std::get<RunHandle>(receipt.submission);
    const auto& image = *run.request().input(draft.workflows.back().trigger->camera->image_input)->value.as_image();
    const std::vector controls{take(TriggerControl::start(session,a)), take(TriggerControl::start(session,b))};
    std::stop_source stop;
    const auto route = [&](const WorkflowSession::AdmissionGate& gate) {
        return TriggerControl::dispatch_camera_frame(draft.camera_trigger_routes.back(), controls,
            receipt.frame, image, *receipt.correlation, stop.get_token(), &gate);
    };
    std::optional<RunSubmission> first_commit, duplicate;
    const auto after_throw = route([&](const auto& admit) -> RunSubmission {
        first_commit = admit();
        duplicate = admit();
        throw std::runtime_error("Camera source failed after admission.");
    });
    const auto first_run = std::get<RunHandle>(first_commit.value());
    check(take(first_run.wait(RunWaitTarget::Quiescence,Clock::now()+2s)).progress.status==ExecutionStatus::Succeeded,
        "The admitted camera frame never completed.");
    const auto recovered = take(after_throw);
    check(std::get<RunHandle>(recovered.submission).identity()==first_run.identity() &&
        first_run.identity().workflow==a && first_run.identity().run.value()==4 &&
        std::get<RunRejected>(duplicate.value()).diagnostic.code==ErrorCode::InvalidRunRequest,
        "A duplicate commit or throwing source lost the original camera receipt.");
    const auto diverted = take(route([&](const auto& admit) {
        controls.front()->disarm();
        return admit();
    }));
    const auto backup = std::get<RunHandle>(diverted.submission);
    check(backup.identity().workflow==b && backup.identity().run.value()==5 &&
        diverted.trigger.source==draft.workflows.back().trigger->source,
        "The late disarm did not route exactly one frame to the remaining candidate.");
    const auto cancelled = route([&](const auto& admit) {
        stop.request_stop();
        return admit();
    });
    check(std::get<Diagnostic>(cancelled).code==ErrorCode::SourceCancelled,
        "A stopped stream entered a camera slot.");
    for (const auto& candidate : controls) {
        check(take(candidate->stop(TriggerStopMode::Drain,Clock::now()+2s))==RunWaitOutcome::Satisfied,
            "Draining the recorded camera admissions did not reach physical exit.");
    }
    check(take(backup.inspect()).quiescent && take(backup.inspect()).status==ExecutionStatus::Succeeded,
        "The backup camera candidate was not drained successfully.");

    auto legacy = draft;
    legacy.camera_trigger_routes.clear();
    snapshot = take(session->publish(snapshot,legacy,provider));
    auto control = take(TriggerControl::start(session,a));
    stream = take(CameraTriggerStream::open(legacy,a,control,devices));
    snapshot = take(session->publish(snapshot,draft,provider));
    auto obsolete = pulse(107).get();
    check(std::holds_alternative<Diagnostic>(obsolete) && stream->armed_candidates().empty(),
        "An old single-flow reader bypassed the newly published order.");
    take(stream->close());
    take(session->close());
}

void migration()
{
    const auto registry = take(visionpro::app::make_production_tool_registry());
    const auto document = take(load_solution(VISIONPRO_CAMERA_DIRECTORY, registry));
    auto original = document.solution();
    const auto camera = original.resources.front().id;
    const auto* tool = registry.find_descriptor(key<ToolTypeId>("visionpro.image.source"));
    const auto mode = std::ranges::find(tool->parameters, key<ParameterId>("mode"), &ParameterDescriptor::id);
    const auto sim = simulated_camera();
    sim->set_periodic_hardware_pulses(false);
    struct Restore { ~Restore() { simulated_camera()->set_periodic_hardware_pulses(true); } } restore;
    auto& capture = original.workflows.front().nodes.front();
    auto& trigger = *original.workflows.back().trigger->camera;
    // The published sample already shares the device's settings. Rebuild a legacy
    // camera without acquisition or connection policy and an independent trigger.
    const auto first_config = take(camera_device_config("SIM-001", 2, {}, std::nullopt));
    std::get<DeviceResource>(original.resources.front().location).configuration = first_config;
    trigger.settings_from_device = false;
    trigger.mode = CameraMode::Hardware;
    trigger.timeout_ms = 1000;
    {
        // The active node defaults to Single, while the entry uses Hardware.
        DeviceMigrationReport conflict;
        migrate_camera_devices(original, conflict);
        check(conflict.applied.empty() && conflict.conflicts.size() == 2 && !trigger.settings_from_device &&
            std::get<DeviceResource>(original.resources.front().location).configuration == first_config,
            "Conflicting node/trigger acquisition must leave the whole device unchanged.");
        check(std::ranges::any_of(conflict.conflicts, [](const auto& i) { return i.detail.find("硬触发") != std::string::npos; }) &&
            std::ranges::any_of(conflict.conflicts, [](const auto& i) { return i.detail.find("单次采集") != std::string::npos; }),
            "Both competing effective modes must be shown with their sources.");
    }
    capture.bindings.push_back({key<ParameterId>("control_exposure"), {ConfigValue::boolean(true)}});
    capture.bindings.push_back({key<ParameterId>("exposure_us"), {take(ConfigValue::real(2000.))}});
    auto reference = document.solution();
    reference.workflows.front().nodes.front().bindings = capture.bindings;
    std::get<DeviceResource>(reference.resources.front().location).configuration = take(camera_device_config("SIM-001", 2,
        CameraAcquisitionSettings{CameraMode::Hardware, 900ms}, CameraConnectionSettings{}));
    capture.bindings.push_back({key<ParameterId>("mode"), {take(ConfigValue::enumeration(mode->type, key<EnumMemberId>("Hardware")))}});
    capture.bindings.push_back({key<ParameterId>("timeout_ms"), {ConfigValue::integer(900)}});
    trigger.timeout_ms = 900;
    {
        auto multi = original;
        auto second = std::move(take(clone_solution(original, ExternalReferencePolicy::Reject)).solution.workflows.back());
        second.name = "备用采图流程";
        second.trigger->camera->device = camera;
        second.trigger->source = key<SchemaId>("backup.camera");
        second.enabled = false; // Disabled candidates must not be dropped or reordered on migration.
        multi.workflows.insert(multi.workflows.begin(), std::move(second));
        const auto main_entry = *multi.workflows.back().trigger;
        const auto backup_entry = *multi.workflows.front().trigger;
        DeviceMigrationReport routes;
        migrate_camera_devices(multi, routes);
        check(routes.applied.empty() && !take(camera_acquisition_settings(multi.resources.front())) &&
            *multi.workflows.front().trigger == backup_entry && !multi.workflows.front().enabled && *multi.workflows.back().trigger == main_entry,
            "Unordered old routes must retain their exact entry, enabled state and position.");
        for (const auto* f : {&multi.workflows.back(), &multi.workflows.front()}) {
            check(std::ranges::any_of(routes.conflicts, [&](const auto& i) {
                return i.source.find(f->id.to_string()) != std::string::npos && i.detail.find(f->trigger->source.text()) != std::string::npos &&
                    i.detail.find("保留原路由") != std::string::npos;
            }), "Every ambiguous legacy camera route must identify its actual workflow and trigger.");
        }
    }
    const auto capture_and_arm = [&](const Solution& solution, bool hardware_capture) {
        auto devices = std::make_shared<SolutionDevices>();
        auto files = take(FileResourceProvider::create(solution, {}, {}, {}, devices));
        std::shared_ptr<WorkflowSession> session = take(WorkflowSession::create(registry, files));
        const auto active = take(session->activate(solution));
        check(!sim->wait_until_armed(Clock::now()+10ms), "Activation must not implicitly arm detection.");
        const auto& flow = solution.workflows.front();
        auto request = take(RunRequest::create(active, WorkflowTarget{flow.id}, {}, {TriggerKind::Manual, key<SchemaId>("test")}));
        auto submitted = session->submit(request);
        if (auto* rejected = std::get_if<RunRejected>(&submitted)) { throw std::runtime_error(rejected->diagnostic.message); }
        const auto run = std::get<RunHandle>(submitted);
        if (hardware_capture) {
            check(sim->wait_until_armed(Clock::now()+2s), "Active source lost its hardware mode.");
            sim->pulse();
        }
        const auto progress = take(run.wait(RunWaitTarget::Quiescence, Clock::now()+3s)).progress;
        check(progress.status == ExecutionStatus::Succeeded, "Active capture failed.");
        const auto record = *take(run.lookup(*progress.nodes.front().invocation));
        const auto* image = std::get<DataValue>(record.output(key<OutputId>("image"))->content).as_image();
        check(image && image->frame && image->frame->source == camera && image->acquisition && image->acquisition->strobe_channels.size() == 2 &&
            image->image.copy_pixels().front() == static_cast<std::byte>(image->frame->sequence % 2 ? 14 : 62),
            "Physical frame identity, exposure override or strobe outputs changed after migration.");

        // The conflicting software and hardware choices require separate confirmed snapshots.
        const auto& armed_solution = hardware_capture ? solution : reference;
        if (!hardware_capture) {
            auto replacement = take(FileResourceProvider::create(armed_solution, {}, {}, {}, devices));
            take(session->publish(active, armed_solution, replacement));
        }
        const auto& armed = armed_solution.workflows.back();
        auto control = take(TriggerControl::start(session, armed.id));
        auto stream = take(CameraTriggerStream::open(armed_solution, armed.id, control, devices));
        auto pending = std::async(std::launch::async, [&] { return stream->next(); });
        check(sim->wait_until_armed(Clock::now()+2s), "Explicitly armed entry did not use its effective hardware mode.");
        sim->pulse(321);
        auto receipt = take(pending.get());
        check(receipt.camera && receipt.camera->device_frame_number == 321 && std::holds_alternative<RunHandle>(receipt.submission),
            "A hardware trigger must submit one run with the actual captured frame.");
        check(take(std::get<RunHandle>(receipt.submission).wait(RunWaitTarget::Quiescence, Clock::now()+2s)).progress.status == ExecutionStatus::Succeeded,
            "Triggered frame consumer failed.");
        take(stream->close());
        take(control->stop(TriggerStopMode::Drain, Clock::now()+2s));
        take(session->close());
    };
    check(std::holds_alternative<Diagnostic>(validate_device_design(original)), "An unconfirmed legacy camera must not run.");
    capture_and_arm(reference, true);
    auto migrated = original;
    DeviceMigrationReport report;
    auto counts = sim->connection_counts();
    migrate_camera_devices(migrated, report);
    check(!report.applied.empty() && report.conflicts.empty() && counts.opens == sim->connection_counts().opens &&
        take(camera_acquisition_settings(migrated.resources.front())) == CameraAcquisitionSettings{CameraMode::Hardware, 900ms} &&
        !take(camera_connection_settings(migrated.resources.front())) && take(camera_strobe_channels(migrated.resources.front())) == 2 &&
        migrated.workflows.back().trigger->camera->settings_from_device, "Equivalent settings did not migrate without opening the camera.");
    const auto& remaining = migrated.workflows.front().nodes.front().bindings;
    const auto exists = [&](auto field) { return std::ranges::find(remaining, BindingTarget{key<ParameterId>(field)}, &Binding::target) != remaining.end(); };
    check(!exists("mode") && !exists("timeout_ms") && exists("exposure_us") && exists("control_exposure"),
        "Only the local acquisition mode and timeout should be removed.");
    DeviceMigrationReport again;
    migrate_camera_devices(migrated, again);
    check(again.applied.empty() && again.conflicts.empty(), "Repeated migration changed an already migrated camera.");
    check(std::holds_alternative<Diagnostic>(validate_device_design(migrated)), "Connection policy still requires confirmation.");
    auto& device = migrated.resources.front();
    std::get<DeviceResource>(device.location).configuration = take(camera_device_config(take(camera_serial(device)),
        take(camera_strobe_channels(device)), take(camera_acquisition_settings(device)), CameraConnectionSettings{}));
    const auto temp = std::filesystem::temp_directory_path() / ("vp-camera-migration-" + take(IdFactory::generate<ResourceId>()).to_string());
    struct Temp { std::filesystem::path path; ~Temp() { std::error_code io; std::filesystem::remove_all(path, io); } } cleanup{temp};
    std::filesystem::create_directories(temp);
    take(write_new_solution(temp, document, migrated));
    const auto reopened = take(load_solution(temp, registry));
    check(reopened.can_save() && reopened.solution().workflows.back().trigger->camera == migrated.workflows.back().trigger->camera,
        "The typed reference to device-owned trigger settings did not survive save/load.");
    capture_and_arm(reopened.solution(), true);

    // v3 already governs the active source but must not silently change an explicit legacy trigger.
    auto configured = reference;
    configured.workflows.back().trigger = original.workflows.back().trigger;
    std::get<DeviceResource>(configured.resources.front().location).configuration = take(camera_device_config("SIM-001", 2,
        CameraAcquisitionSettings{CameraMode::Software, 700ms}, std::nullopt));
    DeviceMigrationReport old;
    migrate_camera_devices(configured, old);
    check(!old.conflicts.empty() && old.applied.empty() && !configured.workflows.back().trigger->camera->settings_from_device,
        "Existing v3 device settings must not overwrite an explicit legacy trigger.");
    check(std::holds_alternative<Diagnostic>(validate_device_design(configured)), "Conflicting settings must prevent activation.");
    auto software = reference;
    std::get<DeviceResource>(software.resources.front().location).configuration = take(camera_device_config("SIM-001", 2,
        take(camera_acquisition_settings(configured.resources.front())), CameraConnectionSettings{}));
    capture_and_arm(software, false);
    auto unknown = original;
    auto& bindings = unknown.workflows.front().nodes.front().bindings;
    const auto dynamic = std::ranges::find(bindings, BindingTarget{key<ParameterId>("timeout_ms")}, &Binding::target);
    dynamic->sources = {GlobalReference{take(IdFactory::generate<VariableId>()), {}, {}}};
    DeviceMigrationReport unsafe;
    migrate_camera_devices(unknown, unsafe);
    check(!unsafe.conflicts.empty() && unsafe.applied.empty() && !take(camera_acquisition_settings(unknown.resources.front())) &&
        std::holds_alternative<GlobalReference>(dynamic->sources.front()), "A dynamic binding must be retained and reported.");
    {
        auto mixed = original;
        mixed.workflows.front().nodes.front().resources.clear();
        const auto missing = mixed.workflows.front().nodes.front().id;
        const auto receiver = mixed.workflows.back().nodes.front().id;
        DeviceMigrationReport unbound;
        migrate_camera_devices(mixed, unbound);
        check(std::ranges::any_of(unbound.conflicts, [&](const auto& i) {
            return !i.device && i.source.find(missing.to_string()) != std::string::npos && i.detail.find("未绑定设备") != std::string::npos;
        }) && std::ranges::none_of(unbound.conflicts, [&](const auto& i) { return i.source.find(receiver.to_string()) != std::string::npos; }) &&
            mixed.workflows.front().nodes.front().resources.empty(), "Only an unbound active capture should be reported, without creating a fake device.");
    }
    {
        auto preserved = original;
        const CameraConnectionSettings policy{false, false, 3s};
        std::get<DeviceResource>(preserved.resources.front().location).configuration = take(camera_device_config("SIM-001", 2, {}, policy));
        auto& delivered = preserved.workflows.back().nodes.front();
        delivered.resources = capture.resources;
        delivered.bindings.push_back({key<ParameterId>("timeout_ms"), {ConfigValue::integer(74)}});
        DeviceMigrationReport settings;
        migrate_camera_devices(preserved, settings);
        check(settings.conflicts.empty() && !settings.applied.empty() && take(camera_connection_settings(preserved.resources.front())) == policy &&
            *std::get<ConfigValue>(delivered.bindings.back().sources.front()).as_int64() == 74,
            "A managed device's saved connection policy and an inactive delivered-frame setting must remain unchanged.");
    }
    {
        auto future = original;
        auto& config = std::get<DeviceResource>(future.resources.front().location).configuration;
        const auto type = take(DataType::record(key<SchemaId>("visionpro.camera.device"), 77, {{key<FieldId>("serial"), DataType::string()}}));
        config = take(ConfigValue::record(type, {{key<FieldId>("serial"), take(ConfigValue::string("SIM-001"))}}));
        DeviceMigrationReport unsupported;
        migrate_camera_devices(future, unsupported);
        check(unsupported.applied.empty() && !unsupported.conflicts.empty() && config.type() == type &&
            !future.workflows.back().trigger->camera->settings_from_device, "An unknown camera schema must remain intact.");
    }
}

void exercise()
{
    const auto registry = take(visionpro::app::make_production_tool_registry());
    const auto document = take(load_solution(VISIONPRO_CAMERA_DIRECTORY, registry));
    const auto& solution = document.solution();
    const auto& flow = solution.workflows.at(1);
    const auto& device = solution.resources.front();
    const auto& entry = *flow.trigger->camera;
    {
        auto modified = solution;
        auto& workflow = modified.workflows.at(1);
        auto& receiver = workflow.nodes.front();
        const auto receiver_id = receiver.id;
        const auto& acquisition = modified.workflows.front().nodes.front();
        receiver.resources = acquisition.resources;
        take(validate_camera_trigger_ownership(modified, workflow, registry.descriptors()));
        receiver = acquisition;
        receiver.id = receiver_id;
        const auto conflict = [&] {
            auto checked = validate_camera_trigger_ownership(modified, workflow, registry.descriptors());
            const auto* failure = std::get_if<Diagnostic>(&checked);
            return failure && failure->code == ErrorCode::InvalidResource && failure->location.workflow == workflow.id
                && failure->location.node == receiver_id && failure->location.resource == receiver.resources.front().resource.id;
        };
        check(conflict(), "A reachable acquisition cannot use the camera already owned by its workflow trigger.");
        auto alias = device;
        alias.id = take(IdFactory::generate<ResourceId>());
        auto& alias_device = std::get<DeviceResource>(alias.location);
        alias_device.configuration = take(camera_device_config("SIM-001", 2));
        modified.resources.push_back(alias);
        receiver.resources.front().resource.id = alias.id;
        check(conflict(), "A second catalog identity with different strobe settings still addresses the same physical camera.");
        auto prepare = take(WorkflowSession::create(registry));
        const auto activated = prepare->activate(modified);
        const auto* denied = std::get_if<Diagnostic>(&activated);
        check(denied && denied->code == ErrorCode::InvalidResource, "Planning rejects duplicate acquisition before the camera opens.");
        receiver.enabled = false;
        take(validate_camera_trigger_ownership(modified, workflow, registry.descriptors()));
        receiver.enabled = true;
        std::get<DeviceResource>(modified.resources.back().location).configuration = take(camera_device_config("SIM-OTHER"));
        take(validate_camera_trigger_ownership(modified, workflow, registry.descriptors()));
    }
    auto clone = take(clone_solution(solution, ExternalReferencePolicy::Reject));
    check(clone.solution.workflows.at(1).trigger->camera->device == clone.identities.resources.at(device.id),
        "An independent copy must remap the camera trigger resource.");
    std::shared_ptr<WorkflowSession> session = take(WorkflowSession::create(registry));
    const auto devices = std::make_shared<SolutionDevices>();
    take(activate_solution(*session, document, devices));
    auto control = take(TriggerControl::start(session, flow.id));
    auto stream = take(CameraTriggerStream::open(solution, flow.id, control, devices));
    auto simulator = simulated_camera();
    simulator->set_periodic_hardware_pulses(false);
    const auto capture = [&](const std::shared_ptr<CameraTriggerStream>& source) {
        auto waiting = std::async(std::launch::async, [source] { return source->next(); });
        check(simulator->wait_until_armed(Clock::now() + 2s), "A hardware grab must wait for its pulse.");
        return waiting;
    };
    const auto pulse = [&](const auto& source, std::optional<std::uint64_t> raw = {}) {
        auto waiting = capture(source);
        simulator->pulse(raw);
        return take(waiting.get());
    };
    const auto first = pulse(stream);
    const auto& first_run = std::get<RunHandle>(first.submission);
    take(first_run.wait(RunWaitTarget::Quiescence, Clock::now() + 2s));
    const auto second = pulse(stream);
    const auto& second_run = std::get<RunHandle>(second.submission);
    const auto& submitted = *second_run.request().input(entry.image_input)->value.as_image();
    check(second.camera && submitted.acquisition && submitted.acquisition->device_ticks == second.camera->device_ticks
        && submitted.acquisition->device_frame_number == second.camera->device_frame_number
        && submitted.acquisition->serial == "SIM-001", "Camera receipt and workflow input must carry the same capture metadata.");
    const auto read_pixels = [&](const RunHandle& run, std::byte expected) {
        const auto progress = take(run.wait(RunWaitTarget::Quiescence, Clock::now() + 2s)).progress;
        check(progress.status == ExecutionStatus::Succeeded && progress.call_order.size() == 1, "Exactly one successor should execute.");
        const auto& frame = *run.request().input(entry.image_input)->value.as_image();
        const auto bytes = frame.image.copy_pixels();
        check(bytes.size() == 4 && std::ranges::all_of(bytes, [expected](std::byte b) { return b == expected; }),
            "Published image must survive device buffer reuse and disconnect.");
    };
    read_pixels(first_run, std::byte{7});
    read_pixels(second_run, std::byte{31});
    auto interrupted = capture(stream);
    check(std::holds_alternative<Diagnostic>(open_camera(device)), "Outstanding grab retains its exclusive physical lease.");
    simulator->set_connected(false);
    const auto lost = interrupted.get();
    check(std::holds_alternative<Diagnostic>(lost) && std::get<Diagnostic>(lost).code == ErrorCode::ResourceNotFound,
        "A disconnect wakes the waiting capture with its diagnosed error.");
    take(stream->close());
    take(control->stop(TriggerStopMode::Drain, Clock::now() + 2s));
    simulator->set_connected(true);
    simulator->pulse();
    check(stream->statistics().accepted == 2 && std::holds_alternative<Diagnostic>(stream->next()),
        "Late signals on the retired subscription cannot start another run.");
    auto replacement = take(TriggerControl::start(session, flow.id));
    take(devices->connect(device));
    auto reopened = take(CameraTriggerStream::open(solution, flow.id, replacement,devices));
    const auto restored = pulse(reopened);
    check(restored.correlation != first.correlation && reopened->statistics().accepted == 1, "Reconnect uses a new subscription.");
    read_pixels(first_run, std::byte{7});
    auto cancelled = capture(reopened);
    reopened->request_stop();
    const auto outcome = cancelled.get();
    check(std::holds_alternative<Diagnostic>(outcome) && std::get<Diagnostic>(outcome).code == ErrorCode::SourceCancelled,
        "Stop cancels a pending hardware wait.");
    simulator->fail_next_restore(-497);
    for (int call = 0; call < 2; ++call) {
        const auto closed = reopened->close();
        const auto* failure = std::get_if<Diagnostic>(&closed);
        check(failure && failure->code == ErrorCode::ExecutionBoundaryFailure && failure->location.resource == device.id
            && failure->external && failure->external->operation == "restore_controls" && failure->external->raw_code == -497
            && failure->external->mapping == ExternalCodeMapping::Unmapped, "Repeated close must return the original SDK status.");
    }
    take(replacement->stop(TriggerStopMode::Cancel, Clock::now() + 2s));
    check(reopened->statistics().received == 1 && reopened->statistics().accepted == 1, "Cancellation publishes no frame.");
    take(devices->disconnect(device));
    take(devices->connect(device));

    struct Sample { std::uint64_t raw; bool newer; };
    const auto check_counters = [&](std::initializer_list<Sample> samples, std::uint64_t missing) {
        auto tracker = take(TriggerControl::start(session, flow.id));
        auto tracking = take(CameraTriggerStream::open(solution, flow.id, tracker,devices));
        std::uint64_t accepted = 0;
        for (const auto& sample : samples) {
            const auto receipt = pulse(tracking, sample.raw);
            check(receipt.camera && receipt.camera->device_frame_number == sample.raw, "Receipt lost the raw device frame number.");
            if (sample.newer) {
                const auto* run = std::get_if<RunHandle>(&receipt.submission);
                check(run, "A forward device frame must start one run.");
                const auto progress = take(run->wait(RunWaitTarget::Quiescence, Clock::now() + 2s)).progress;
                check(progress.status == ExecutionStatus::Succeeded && progress.call_order.size() == 1, "Accepted frame lost its successor.");
                ++accepted;
            } else {
                const auto* rejection = std::get_if<RunRejected>(&receipt.submission);
                check(rejection && rejection->diagnostic.code == ErrorCode::ResultIdentityMismatch,
                    "A repeated or late frame must be rejected before submitting the workflow.");
            }
        }
        const auto stats = tracking->statistics();
        check(stats.received == samples.size() && stats.accepted == accepted && stats.rejected == samples.size() - accepted
            && stats.duplicates == stats.rejected && stats.missing == missing, "Raw frame ordering or gap counts are incorrect.");
        take(tracking->close());
        take(tracker->stop(TriggerStopMode::Drain, Clock::now() + 2s));
    };
    check_counters({{0xfffffffd, true}, {0xffffffff, true}, {0xffffffff, false}, {0, true},
        {0xfffffffe, false}, {1, true}, {0x80000001, false}, {3, true}}, 2);
    constexpr auto wide = std::uint64_t{1} << 32;
    check_counters({{wide + 10, true}, {wide + 12, true}, {wide + 11, false}, {wide + 13, true}}, 1);

    take(devices->disconnect(device));
    const auto before = simulator->connection_counts();
    take(devices->connect(device));
    const auto subscriber = take(TriggerControl::start(session, flow.id));
    const auto managed = take(CameraTriggerStream::open(solution, flow.id, subscriber, devices));
    check(std::holds_alternative<Diagnostic>(devices->camera(device)), "A trigger stream reserves acquisition until disarmed.");
    auto receipt = pulse(managed);
    take(std::get<RunHandle>(receipt.submission).wait(RunWaitTarget::Quiescence, Clock::now() + 2s));
    take(managed->close());
    take(subscriber->stop(TriggerStopMode::Drain, Clock::now() + 2s));
    take(take(devices->camera(device))->finish());
    const auto reused = simulator->connection_counts();
    check(devices->status(device).phase == DevicePhase::Connected && reused.opens == before.opens + 1 && reused.closes == before.closes,
        "Disarming gives acquisition back to nodes while preserving the same physical camera connection.");

    const auto second_subscriber = take(TriggerControl::start(session, flow.id));
    const auto second_stream = take(CameraTriggerStream::open(solution, flow.id, second_subscriber, devices));
    auto waiting = capture(second_stream);
    take(devices->disconnect(device));
    check(std::holds_alternative<Diagnostic>(waiting.get()), "A manual disconnect cancels the pending hardware trigger.");
    take(second_stream->close());
    take(second_subscriber->stop(TriggerStopMode::Drain, Clock::now() + 2s));
    check(std::holds_alternative<Diagnostic>(devices->camera(device)), "A disarmed node cannot reopen a manually disconnected camera.");
    take(devices->connect(device));
    check(std::holds_alternative<Diagnostic>(second_stream->next()), "Reconnecting the device cannot restart the retired trigger.");
    const auto new_subscriber = take(TriggerControl::start(session, flow.id));
    const auto fresh = take(CameraTriggerStream::open(solution, flow.id, new_subscriber, devices));
    receipt = pulse(fresh);
    take(std::get<RunHandle>(receipt.submission).wait(RunWaitTarget::Quiescence, Clock::now() + 2s));
    check(fresh->statistics().accepted == 1, "Explicit rearming accepts exactly one new trigger on the replacement connection.");
    take(fresh->close());
    take(new_subscriber->stop(TriggerStopMode::Drain, Clock::now() + 2s));
    take(session->close());
    const auto closed = simulator->connection_counts();
    check(closed.opens == before.opens + 2 && closed.closes == before.closes + 2,
        "Only manual disconnect and solution close retire the two managed physical connections.");
}
} // namespace
int main(int argc, char** argv)
{
    try {
        if (argc == 1) { exercise(); }
        else if (argc == 2 && std::string_view(argv[1]) == "migration") { migration(); }
        else if (argc == 2 && std::string_view(argv[1]) == "route-preflight") { route_preflight(); }
        else { throw std::runtime_error("Unknown camera test group."); }
        return 0;
    }
    catch (const std::exception& failure) { std::cerr << failure.what() << '\n'; return 1; }
}
