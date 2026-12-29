#include "image_source.hpp"

#include <visionpro/core/id_factory.hpp>
#include <visionpro/core/schema_id_factory.hpp>
#include <visionpro/infrastructure/camera.hpp>
#include <visionpro/infrastructure/file_resources.hpp>
#include <visionpro/infrastructure/solution_devices.hpp>
#include <visionpro/core/runtime_id_factory.hpp>
#include <visionpro/workflow/workflow_session.hpp>

#include <algorithm>
#include <array>
#include <future>
#include <iostream>
#include <source_location>
#include <stdexcept>
#include <thread>

namespace {
using namespace visionpro::core;
using namespace visionpro::infrastructure;
using namespace visionpro::workflow;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

void check(bool condition, const char* message)
{ if (!condition) { throw std::runtime_error(message); } }

template<class T> T take(Result<T> value, std::source_location where = std::source_location::current())
{
    if (const auto* failure = std::get_if<Diagnostic>(&value)) {
        throw std::runtime_error("camera_tests.cpp:" + std::to_string(where.line()) + " " + failure->message);
    }
    return std::get<T>(std::move(value));
}

template<class T> Diagnostic rejects(Result<T> value, ErrorCode code, std::source_location where = std::source_location::current())
{
    const auto* failure = std::get_if<Diagnostic>(&value);
    if (!failure || failure->code != code) {
        throw std::runtime_error("camera_tests.cpp:" + std::to_string(where.line()) + " unexpected result: " +
            (failure ? failure->message : "success"));
    }
    return *failure;
}

template<SchemaIdentity Id> Id key(std::string_view name) { return take(SchemaIdFactory::parse<Id>(name)); }
template<UuidIdentity Id> Id fresh() { return take(IdFactory::generate<Id>()); }
const auto coordinates = key<CoordinateSystemId>("camera_pixels");

ResourceDefinition device()
{
    return {fresh<ResourceId>(), "模拟相机一号", ResourceKind::Device,
        DeviceResource{key<SchemaId>("visionpro.camera.simulated"), take(camera_device_config("SIM-001"))}};
}

void pixels(const CameraFrame& frame, ResourceId source, std::uint64_t sequence, std::byte value)
{
    check(frame.image.frame == FrameId{source, sequence} && frame.device_frame_number == sequence,
        "Published identity and device frame number must use the captured source and frame.");
    check(frame.image.image.coordinate_frame() == coordinates && frame.image.image.copy_pixels() == std::vector<std::byte>(4,value),
        "The retained 2x2 Mono8 pixels changed after reuse of the device buffer.");
    check(frame.timestamp_source == "host_arrival" && frame.image.captured_at.has_value() && frame.device_ticks == sequence
        && frame.tick_frequency_hz == 100, "Device ticks and host arrival timestamps remain distinct.");
}

void camera_lease()
{
    const auto resource = device();
    auto alias = resource;
    alias.id = fresh<ResourceId>();
    auto camera = take(open_camera(resource));
    rejects(open_camera(alias), ErrorCode::InputUnavailable);
    const auto first = take(camera->capture(coordinates, CameraMode::Single, 100ms));
    const auto second = take(camera->capture(coordinates, CameraMode::Software, 100ms));
    pixels(first, resource.id, 1, std::byte{7});
    pixels(second, resource.id, 2, std::byte{31});
    check(!first.image.image.shares_storage_with(second.image.image), "SDK frame reuse did not produce independent owned bytes.");
    const auto third = take(camera->capture(coordinates, CameraMode::Continuous, 500ms));
    pixels(third, resource.id, 3, std::byte{7});

    const auto sim = simulated_camera();
    sim->set_periodic_hardware_pulses(false);
    auto capture = [&](std::stop_token token = {}) {
        return std::async(std::launch::async, [&, token] { return camera->capture(coordinates, CameraMode::Hardware, 2s, token); });
    };
    auto pending = capture();
    check(sim->wait_until_armed(Clock::now() + 1s), "Hardware trigger did not arm.");
    sim->set_connected(false);
    const auto disconnect = rejects(pending.get(), ErrorCode::ResourceNotFound);
    check(disconnect.external && disconnect.external->raw_code == 1001 && disconnect.external->mapping == ExternalCodeMapping::Mapped
        && disconnect.location.resource == resource.id, "Disconnect must preserve the device's raw status and resource ID.");
    sim->set_connected(true);
    pending = capture();
    check(sim->wait_until_armed(Clock::now() + 1s), "Reconnected camera did not arm.");
    sim->pulse();
    pixels(take(pending.get()), resource.id, 4, std::byte{31});

    std::stop_source stop;
    pending = capture(stop.get_token());
    check(sim->wait_until_armed(Clock::now() + 1s), "Pending acquisition did not arm before cancellation.");
    stop.request_stop();
    rejects(pending.get(), ErrorCode::SourceCancelled);
    sim->pulse(); // Late, after cancellation. Must not supply a frame to the next call.
    const auto timeout = rejects(camera->capture(coordinates, CameraMode::Hardware, 10ms), ErrorCode::SourceTimedOut);
    check(timeout.external && timeout.external->raw_code == 1002, "Frame wait timeout must retain its native code.");
    sim->fail_next(-493);
    const auto unknown = rejects(camera->capture(coordinates, CameraMode::Single, 100ms), ErrorCode::ExecutionBoundaryFailure);
    check(unknown.external && unknown.external->mapping == ExternalCodeMapping::Unmapped && unknown.external->raw_code == -493,
        "Unknown device errors must keep the original status and remain unmapped.");
    camera.reset();
    auto reopened = take(open_camera(alias));
    pixels(take(reopened->capture(coordinates, CameraMode::Single, 100ms)), alias.id, 5, std::byte{7});
    pixels(first, resource.id, 1, std::byte{7});
    sim->fail_next_finish(-494);
    const auto close_failure = rejects(reopened->finish(), ErrorCode::ExecutionBoundaryFailure);
    check(close_failure.external && close_failure.external->operation == "close" && close_failure.external->raw_code == -494,
        "An explicit close preserves the native shutdown status.");
    rejects(reopened->finish(), ErrorCode::ExecutionBoundaryFailure);
    rejects(reopened->capture(coordinates, CameraMode::Single, 100ms), ErrorCode::InvalidState);
    rejects(open_camera(resource), ErrorCode::InputUnavailable);
    reopened.reset();
    auto next = take(open_camera(resource));
    take(next->finish());
    take(next->finish());

    rejects(camera_device_config(std::string("bad\0serial", 10)), ErrorCode::InvalidResource);
    check(!take(camera_acquisition_settings(resource)), "Managed connection and acquisition settings are independent.");
    auto configured = device();
    auto& config = std::get<DeviceResource>(configured.location).configuration;
    config = take(camera_device_config("SIM-001", 2));
    check(!take(camera_acquisition_settings(configured)), "Strobe configuration must not imply an acquisition mode.");
    const CameraAcquisitionSettings settings{CameraMode::Software, 1200ms};
    config = take(camera_device_config("SIM-001", 2, settings));
    check(take(camera_acquisition_settings(configured)) == settings && take(camera_strobe_channels(configured)) == 2,
        "Global acquisition settings must round-trip without losing the strobe mapping.");
    rejects(camera_device_config("SIM-001", 0, CameraAcquisitionSettings{CameraMode::Single, 0ms}), ErrorCode::ConstraintViolation);
    auto wrong = device();
    auto& saved = std::get<DeviceResource>(wrong.location);
    const auto unsupported = take(DataType::record(key<SchemaId>("visionpro.camera.device"), 2, {{key<FieldId>("serial"), DataType::string()}}));
    saved.configuration = take(ConfigValue::record(unsupported, {{key<FieldId>("serial"), take(ConfigValue::string("SIM-001"))}}));
    rejects(open_camera(wrong), ErrorCode::IncompatibleSchemaVersion);
}

void workflow_capture()
{
    auto resource = device();
    std::get<DeviceResource>(resource.location).configuration =
        take(camera_device_config("SIM-001", 0, CameraAcquisitionSettings{CameraMode::Hardware, 2s}));
    const auto registry = take(ToolRegistry::create(std::array{visionpro::tools::image_source_registration()}));
    const auto type = key<ToolTypeId>("visionpro.image.source");
    const auto* descriptor = registry.find_descriptor(type);
    const auto choice = [&](std::string_view name, std::string_view member) {
        const auto id = key<ParameterId>(name);
        const auto parameter = std::ranges::find(descriptor->parameters, id, &ParameterDescriptor::id);
        return Binding{id, {take(ConfigValue::enumeration(parameter->type, key<EnumMemberId>(member)))}};
    };
    const auto fid = fresh<WorkflowId>();
    Node acquire{fresh<NodeId>(), "Acquire", ToolConfiguration{type, 1},
        {choice("source_type","Camera"), choice("camera_input","Acquire"), choice("decode_mode","Native8"),
         {key<ParameterId>("frame_origin"), {take(ConfigValue::point2d({coordinates, MeasurementUnit::Pixel, 0, 0}))}}},
        {{key<SchemaId>("camera"), {resource.id, ResourceKind::Device, {}}}}};
    const auto image = key<OutputId>("image");
    Node forward{fresh<NodeId>(), "Forward", ToolConfiguration{type, 1},
        {choice("source_type","Camera"), choice("camera_input","Delivered"), choice("decode_mode","Native8"),
         {key<InputId>("image"), {OutputReference{fid, acquire.id, image, {}}}}}, {}};
    Node second_capture = acquire;
    second_capture.id = fresh<NodeId>();
    second_capture.name = "Second capture";
    Workflow flow{fid, "Capture", {key<SchemaId>("capture"),1}, {acquire, forward, second_capture},
        {{fresh<ControlLinkId>(), acquire.id, {}, forward.id}, {fresh<ControlLinkId>(), forward.id, {}, second_capture.id}}, {}, {acquire.id}, {}};
    Solution solution{fresh<SolutionId>(), "Camera fixture",1,1, {flow}, {resource}, {}, {},
        {{coordinates,CoordinateKind::Image,MeasurementUnit::Pixel,{0,0},{1,0},{0,-1},Handedness::LeftHanded}}, {}};
    const auto files = take(FileResourceProvider::create(solution, {}));
    auto session = take(WorkflowSession::create(registry, files));
    const auto sim = simulated_camera();
    const auto before = sim->connection_counts();
    sim->set_periodic_hardware_pulses(false);
    const auto active = take(session->activate(solution));
    const auto run = [&] {
        auto request = take(RunRequest::create(active, WorkflowTarget{fid}, {}, {TriggerKind::Manual, key<SchemaId>("test")}));
        auto submitted = session->submit(request);
        if (const auto* refusal = std::get_if<RunRejected>(&submitted)) { throw std::runtime_error(refusal->diagnostic.message); }
        return std::get<RunHandle>(std::move(submitted));
    };
    const auto wait = [&](const RunHandle& h) {
        const auto result = take(h.wait(RunWaitTarget::Quiescence, Clock::now()+3s));
        check(result.outcome == RunWaitOutcome::Satisfied, "Run did not reach physical exit.");
        return result.progress;
    };
    const auto cancelled = run();
    check(sim->wait_until_armed(Clock::now()+1s), "Capture node did not arm its camera.");
    rejects(open_camera(resource), ErrorCode::InputUnavailable);
    take(cancelled.cancel());
    const auto stopped = wait(cancelled);
    const auto skipped = std::ranges::find(stopped.nodes, forward.id, &RunNodeProgress::node);
    check(stopped.status == ExecutionStatus::Cancelled && skipped != stopped.nodes.end() && !skipped->invocation,
        "Cancellation must release this acquisition without dispatching a successor.");
    sim->pulse();
    const auto completed = run();
    check(sim->wait_until_armed(Clock::now()+1s), "A fresh run could not reacquire the camera after exit.");
    sim->pulse();
    check(sim->wait_until_armed(Clock::now()+1s), "Second capture did not arm.");
    sim->pulse();
    const auto finished = wait(completed);
    check(finished.status == ExecutionStatus::Succeeded && finished.nodes.size()==3, "Camera workflow failed.");
    auto record = [&](NodeId node) {
        const auto progress = std::ranges::find(finished.nodes, node, &RunNodeProgress::node);
        return take(completed.lookup(progress->invocation.value())).value();
    };
    const auto captured = record(acquire.id);
    const auto passed = record(forward.id);
    const auto value = [&](const NodeResult& n, std::string_view name) -> const DataValue& {
        return std::get<DataValue>(std::ranges::find(n.data().outputs, key<OutputId>(name), &OutputSlot::id)->content);
    };
    const auto& first = *value(captured, "image").as_image();
    const auto& second = *value(passed, "image").as_image();
    check(first.frame == second.frame && first.image.shares_storage_with(second.image)
        && *value(captured,"frame_number").as_int64() == 1 && *value(passed,"frame_number").as_int64() == 1,
        "The receiving node must forward one owned capture with the same frame number.");
    check(std::ranges::any_of(captured.data().timings, [](const auto& t) {
        return t.source == TimingSource::AdapterReported && t.unit == TimingUnit::Microseconds && t.value == 100.0;
    }), "The acquired frame must expose its device-reported duration separately.");
    const auto next = record(second_capture.id);
    check(*value(next,"frame_number").as_int64() == 2, "The second active acquisition must retrieve a new frame.");
    rejects(open_camera(resource), ErrorCode::InputUnavailable);
    const auto after = sim->connection_counts();
    check(after.opens == before.opens + 1 && after.closes == before.closes,
        "Two capture nodes and a previously cancelled run must borrow one physical camera.");
}

void wait_for_camera(const ManagedCamera& owner, CameraPhase phase)
{
    const auto end = Clock::now() + 3s;
    while (owner.status().phase != phase) {
        if (Clock::now() >= end) { throw std::runtime_error("Camera did not reach the expected recovery state."); }
        std::this_thread::sleep_for(5ms);
    }
}

void managed_camera()
{
    const auto resource = device();
    const auto sim = simulated_camera();
    const auto before = sim->connection_counts();
    auto owner = take(ManagedCamera::create(resource));
    check(!owner->connected() && before.opens == sim->connection_counts().opens, "Preparation opened hardware.");
    take(owner->connect());
    auto a = take(owner->borrow()), b = take(owner->borrow());
    const auto first = take(a->capture(coordinates, CameraMode::Software, 200ms, {}, {.exposure_us=2000.}));
    take(a->finish());
    const auto second = take(b->capture(coordinates, CameraMode::Single, 200ms));
    check(first.image.frame != second.image.frame && owner->connected(), "A released access closed the shared device.");
    const auto nominal = [](const CameraFrame& frame) { return frame.image.frame->sequence % 2 ? 7 : 31; };
    check(std::to_integer<int>(first.image.image.copy_pixels().front()) == nominal(first)*2 &&
          std::to_integer<int>(second.image.image.copy_pixels().front()) == nominal(second),
        "A node's exposure override must not spill into the next simulated capture.");
    rejects(owner->borrow(true), ErrorCode::InputUnavailable);
    sim->set_periodic_hardware_pulses(false);
    auto waiting = take(owner->borrow());
    auto armed = std::async(std::launch::async, [&] { return waiting->capture(coordinates, CameraMode::Hardware, 2s); });
    check(sim->wait_until_armed(Clock::now()+1s), "The first shared acquisition did not arm.");
    rejects(b->capture(coordinates, CameraMode::Single, 15ms), ErrorCode::SourceTimedOut);
    sim->pulse();
    take(armed.get());
    take(waiting->finish());
    take(b->finish());

    auto trigger = take(owner->borrow(true));
    rejects(owner->borrow(), ErrorCode::InputUnavailable);
    auto pending = std::async(std::launch::async, [&] { return trigger->capture(coordinates, CameraMode::Hardware, 5s); });
    check(sim->wait_until_armed(Clock::now()+1s), "The shared trigger did not arm.");
    take(owner->disconnect());
    rejects(pending.get(), ErrorCode::SourceCancelled);
    sim->pulse(); // Late after unsubscribe.
    rejects(owner->borrow(), ErrorCode::InputUnavailable);
    check(!owner->connected() && sim->connection_counts().closes == before.closes+1, "Manual disconnect must close once.");
    take(owner->disconnect());
    take(owner->connect());
    rejects(trigger->capture(coordinates, CameraMode::Single, 100ms), ErrorCode::SourceCancelled);
    auto old = take(owner->borrow());
    auto pulse = std::async(std::launch::async, [&] { return old->capture(coordinates, CameraMode::Hardware, 2s); });
    check(sim->wait_until_armed(Clock::now()+1s), "Reconnected camera did not arm.");
    sim->set_connected(false);
    auto lost = rejects(pulse.get(), ErrorCode::ResourceNotFound);
    check(lost.external && lost.external->raw_code == 1001 && !owner->connected(), "Lost acquisition must retain device diagnostic.");
    sim->set_connected(true);
    take(owner->connect());
    rejects(old->capture(coordinates, CameraMode::Single, 100ms), ErrorCode::SourceCancelled);
    auto fresh_access = take(owner->borrow());
    const auto last = take(fresh_access->capture(coordinates, CameraMode::Single, 100ms));
    check(last.image.frame != second.image.frame, "Reconnecting did not produce a fresh frame.");
    // Recovery is asynchronous. A new borrower must see the replacement connection.
    sim->set_connected(false);
    rejects(owner->borrow(), ErrorCode::ResourceNotFound);
    wait_for_camera(*owner, CameraPhase::Reconnecting);
    sim->set_connected(true);
    wait_for_camera(*owner, CameraPhase::Connected);
    check(sim->connection_counts().opens == before.opens+4, "Automatic recovery must reopen the camera once.");
    auto resumed = take(owner->borrow());
    take(resumed->capture(coordinates, CameraMode::Software, 100ms));
    rejects(fresh_access->capture(coordinates, CameraMode::Single, 100ms), ErrorCode::SourceCancelled);
    sim->fail_next_finish(-495);
    take(fresh_access->finish());
    take(resumed->finish());
    auto failed = rejects(owner->disconnect(), ErrorCode::ExecutionBoundaryFailure);
    check(failed.external && failed.external->operation == "close" && failed.external->raw_code == -495,
        "Only the physical owner consumes/reports physical close failures.");
    const auto after = sim->connection_counts();
    check(after.opens == before.opens+4 && after.closes == before.closes+4, "Incorrect physical open/close count.");
    sim->set_periodic_hardware_pulses(true);
}

void camera_recovery_policy()
{
    auto resource = device();
    const auto configure = [&](CameraConnectionSettings policy) {
        std::get<DeviceResource>(resource.location).configuration = take(camera_device_config("SIM-001", 0, {}, policy));
        check(take(camera_connection_settings(resource)) == policy && !take(camera_acquisition_settings(resource)),
            "Device connection settings must round-trip independently of legacy node acquisition.");
        return take(ManagedCamera::create(resource));
    };
    const auto sim = simulated_camera();
    auto owner = configure({true, true, 400ms});
    const auto opens = sim->connection_counts().opens;
    check(owner->status().phase == CameraPhase::Offline && !owner->connected(), "A prepared draft connected a camera.");
    owner->activate();
    owner->activate();
    wait_for_camera(*owner, CameraPhase::Connected);
    auto stale_trigger = take(owner->borrow(true));
    sim->set_connected(false);
    wait_for_camera(*owner, CameraPhase::Reconnecting);
    sim->set_connected(true);
    wait_for_camera(*owner, CameraPhase::Connected);
    rejects(stale_trigger->capture(coordinates, CameraMode::Single, 100ms), ErrorCode::SourceCancelled);
    auto fresh_node = take(owner->borrow());
    take(fresh_node->capture(coordinates, CameraMode::Software, 100ms));
    check(sim->connection_counts().opens == opens+2, "Restoring an idle cable must open exactly one new physical connection.");

    sim->set_connected(false);
    wait_for_camera(*owner, CameraPhase::Reconnecting);
    wait_for_camera(*owner, CameraPhase::Offline);
    auto expired = owner->status();
    check(expired.reconnect_attempts > 0 && expired.last_error && expired.last_error->code == ErrorCode::SourceTimedOut,
        "The device must stop retrying at its configured total deadline.");
    sim->set_connected(true);
    rejects(owner->borrow(), ErrorCode::SourceTimedOut);
    std::this_thread::sleep_for(220ms);
    check(!owner->connected() && sim->connection_counts().opens == opens+2, "A cable return after the deadline restarted recovery.");
    take(owner->connect());
    sim->set_connected(false);
    wait_for_camera(*owner, CameraPhase::Reconnecting);
    take(owner->disconnect());
    sim->set_connected(true);
    owner->activate();
    rejects(owner->borrow(), ErrorCode::InputUnavailable);
    std::this_thread::sleep_for(220ms);
    check(owner->status().phase == CameraPhase::Disabled && sim->connection_counts().opens == opens+3,
        "Disabling recovery must win over cable return or repeated publication.");
    owner.reset();

    owner = configure({false, false, 200ms});
    owner->activate();
    check(owner->status().phase == CameraPhase::Disabled, "The saved disabled state must survive activation.");
    rejects(owner->borrow(), ErrorCode::InputUnavailable);
    take(owner->connect());
    sim->set_connected(false);
    wait_for_camera(*owner, CameraPhase::Offline);
    sim->set_connected(true);
    rejects(owner->borrow(), ErrorCode::ResourceNotFound);
    std::this_thread::sleep_for(220ms);
    check(owner->status().reconnect_attempts == 0 && !owner->connected() && sim->connection_counts().opens == opens+4,
        "Disabled automatic reconnection must leave the device offline until explicit connect.");
    take(owner->connect());
    take(owner->disconnect());

    // A driver can return success from an open already in progress after disable.
    sim->set_connect_latency(180ms);
    struct ResetLatency { ~ResetLatency() { simulated_camera()->set_connect_latency(0ms); } } reset_latency;
    owner = configure({true, true, 500ms});
    sim->set_connected(false);
    owner->activate();
    wait_for_camera(*owner, CameraPhase::Reconnecting);
    check(sim->wait_until_connecting(Clock::now()+2s), "Recovery did not enter the simulated driver.");
    sim->set_connected(true);
    take(owner->disconnect());
    rejects(owner->borrow(), ErrorCode::InputUnavailable);
    check(owner->status().phase == CameraPhase::Disabled && !sim->connected(),
        "A successful late open must be closed without re-enabling the solution camera.");
}
}

namespace {
DeviceStatus wait_for_setup(const SolutionDevices& devices, const ResourceDefinition& camera, DevicePhase phase)
{
    const auto until = Clock::now() + 3s;
    do {
        auto status = devices.status(camera);
        if (status.phase == phase) { return status; }
        std::this_thread::sleep_for(5ms);
    } while (Clock::now() < until);
    throw std::runtime_error("Camera setup did not reach the expected connection state.");
}

void setup_ownership()
{
    const auto sim = simulated_camera();
    const auto before = sim->connection_counts();
    auto resource = device();
    std::get<DeviceResource>(resource.location).configuration = take(camera_device_config(
        "SIM-001", 0, {}, CameraConnectionSettings{}, CameraBaseSettings{{CameraControlMode::Fixed, 2500.0}}));
    SolutionDevices devices;
    auto setup = take(devices.begin_camera_setup(resource, {}, 0));
    const auto identity = take(setup->identity());
    check(setup->temporary() && setup->same_connection() && identity.serial == "SIM-001" && !identity.model.empty() &&
        take(setup->current_settings()).exposure_us == 2500.0, "Setup did not read the open camera's identity and exposure.");
    rejects(devices.camera(resource), ErrorCode::ResourceVersionMismatch);
    rejects(devices.camera_stream(resource), ErrorCode::ResourceVersionMismatch);
    rejects(devices.camera_debug(resource), ErrorCode::ResourceVersionMismatch);
    const auto output = devices.output_status();
    check(devices.status(resource).phase == DevicePhase::Connected && !sim->acquiring() &&
        !output.sent && !output.failed && !output.skipped && !output.last_error,
        "Opening setup started acquisition or emitted a workflow signal.");
    auto alias = resource;
    alias.id = fresh<ResourceId>();
    alias.name = "Other logical camera";
    check(rejects(devices.begin_camera_setup(alias, {}, 0), ErrorCode::InputUnavailable).location.resource == alias.id,
        "Reservation conflict did not identify the requesting camera.");
    take(setup->close());
    check(!setup->same_connection() && devices.status(resource).phase == DevicePhase::Unpublished,
        "Closed setup still refers to a live connection.");
    setup.reset();
    const auto closed = sim->connection_counts();
    check(!sim->connected() && closed.opens == before.opens + 1 && closed.closes == before.closes + 1,
        "Abandoning a temporary endpoint must release exactly one physical connection.");

    const SnapshotIdentity revision{fresh<SolutionSessionId>(), take(RuntimeIdFactory::from_value<ConfigSnapshotId>(1))};
    devices.activate(revision, std::span<const ResourceDefinition>(&resource, 1));
    wait_for_setup(devices, resource, DevicePhase::Connected);
    auto production = take(devices.camera(resource, revision));
    auto borrowed = take(devices.begin_camera_setup(resource, {}, 0));
    check(!borrowed->temporary() && borrowed->same_connection(), "Setup did not reuse the published camera.");
    rejects(borrowed->current_settings(), ErrorCode::InputUnavailable);
    borrowed.reset();
    take(production->capture(coordinates, CameraMode::Single, 1s, {}));
    take(production->finish());
    const auto after = sim->connection_counts();
    check(sim->connected() && after.opens == closed.opens + 1 && after.closes == closed.closes,
        "Closing borrowed setup changed the published connection.");
    take(take(devices.camera(resource, revision))->finish());
}

void setup_reselection()
{
    const auto first = simulated_camera();
    const auto second = simulated_camera("SIM-002");
    auto a = device(), b = a;
    std::get<DeviceResource>(b.location).configuration = take(camera_device_config("SIM-002"));
    SolutionDevices devices;
    std::stop_source cancel;
    first->set_connect_latency(300ms);
    auto opening = std::async(std::launch::async, [&] {
        return devices.begin_camera_setup(a, {}, 3, cancel.get_token());
    });
    check(first->wait_until_connecting(Clock::now() + 2s), "Camera A never started opening.");
    check(devices.status(a).phase == DevicePhase::Connecting, "Pending setup did not expose its opening state.");
    cancel.request_stop();
    auto selected = take(devices.begin_camera_setup(b, {}, 3));
    rejects(opening.get(), ErrorCode::SourceCancelled);
    first->set_connect_latency(0ms);
    check(!first->connected() && second->connected() && take(selected->identity()).serial == "SIM-002",
        "The late open for A affected the replacement selection B.");
    take(devices.reconcile_camera_setups(std::span<const ResourceDefinition>(&a, 1), 3));
    check(!second->connected() && !selected->same_connection(), "An obsolete target kept its reservation.");
    rejects(devices.commit_camera_setup(selected, 3), ErrorCode::ResourceVersionMismatch);
    auto current = take(devices.begin_camera_setup(a, {}, 3));
    devices.close();
    check(!first->connected() && !current->same_connection(), "Closing a document left a live setup.");
    take(open_camera(a));
    take(open_camera(b));
}

void setup_explicit_disconnect()
{
    const auto resource = device();
    const auto sim = simulated_camera();
    SolutionDevices devices;
    auto cancelled = take(devices.begin_camera_setup(resource, {}, 1));
    take(devices.disconnect(resource));
    check(!cancelled->same_connection() && !sim->connected(), "Explicit disconnect did not close temporary setup.");
    auto setup = take(devices.begin_camera_setup(resource, {}, 1));
    const auto opens = sim->connection_counts().opens;
    take(devices.commit_camera_setup(setup, 1));
    check(sim->connected() && sim->connection_counts().opens == opens, "Commit reopened the device.");
    take(devices.disconnect(resource));
    auto retry = take(devices.begin_camera_setup(resource, {}, 1));
    take(devices.commit_camera_setup(retry, 1));
    check(sim->connected() && sim->connection_counts().opens == opens + 1 && !sim->acquiring(),
        "Selecting a disconnected camera failed to keep the new connection.");
    const SnapshotIdentity current{fresh<SolutionSessionId>(), take(RuntimeIdFactory::from_value<ConfigSnapshotId>(1))};
    devices.activate(current, {&resource, 1});
    auto view = take(devices.camera_debug(resource));
    take(devices.disconnect(resource, nullptr, true));
    auto reopened = take(devices.begin_camera_setup(resource, {}, 1));
    take(devices.commit_camera_setup(reopened, 1));
    devices.activate(current, {&resource, 1});
    take(take(devices.camera(resource, current))->finish());
    check(!view->same_connection() && sim->connection_counts().opens == opens + 2,
        "Reconnecting without a draft edit lost the current publication or revived an old view.");
}

void setup_open_failures()
{
    const auto sim = simulated_camera();
    const auto before = sim->connection_counts();
    const auto exposure = sim->current_settings().exposure_us;
    auto resource = device();
    auto& config = std::get<DeviceResource>(resource.location).configuration;
    config = take(camera_device_config("SIM-001", 0, {}, CameraConnectionSettings{},
        CameraBaseSettings{{CameraControlMode::Once, {}}}));
    SolutionDevices devices;
    std::stop_source cancel;
    sim->set_connect_latency(200ms);
    bool opening{};
    std::jthread stopper([&] {
        opening = sim->wait_until_connecting(Clock::now() + 2s);
        cancel.request_stop();
    });
    auto late = devices.begin_camera_setup(resource, {}, 7, cancel.get_token());
    stopper.join();
    sim->set_connect_latency(0ms);
    check(opening, "Setup did not enter the delayed driver open.");
    rejects(std::move(late), ErrorCode::SourceCancelled);
    const auto cancelled = sim->connection_counts();
    check(cancelled.opens == before.opens + 1 && cancelled.closes == before.closes + 1 &&
        !sim->connected() && sim->current_settings().exposure_us == exposure,
        "A cancelled late open applied ONCE or leaked its handle.");

    // Config validation accepts this width, but the open simulator cannot apply it.
    CameraBaseSettings invalid;
    invalid.setup.width = 5000;
    config = take(camera_device_config("SIM-001", 0, {}, CameraConnectionSettings{}, invalid));
    const auto error = rejects(devices.begin_camera_setup(resource, {}, 7), ErrorCode::ConstraintViolation);
    check(error.location.resource == resource.id && !error.message.empty(), "Initialization error lost its context.");
    const auto failed = sim->connection_counts();
    check(!sim->connected() && failed.opens == cancelled.opens + 1 && failed.closes == cancelled.closes + 1,
        "Setup initialization failure retained the physical camera.");
    config = take(camera_device_config("SIM-001"));
    auto retry = take(devices.begin_camera_setup(resource, {}, 7));
    rejects(devices.commit_camera_setup(retry, 6), ErrorCode::ResourceVersionMismatch);
    retry.reset();
    check(!sim->connected(), "A stale commit retained the temporary camera.");
    auto closing = take(devices.begin_camera_setup(resource, {}, 7));
    sim->fail_next_finish(1001);
    auto result = closing->close();
    auto* failure = std::get_if<Diagnostic>(&result);
    check(failure && failure->location.resource == resource.id && !closing->same_connection(),
        "A failed close did not invalidate setup and report the correct camera.");
    take(closing->close());
    take(open_camera(resource));
}

void setup_recovery(bool reconnect)
{
    const auto sim = simulated_camera();
    auto resource = device();
    std::get<DeviceResource>(resource.location).configuration = take(camera_device_config(
        "SIM-001", 0, {}, CameraConnectionSettings{true, reconnect, 600ms}));
    SolutionDevices devices;
    auto setup = take(devices.begin_camera_setup(resource, {}, 7));
    take(devices.commit_camera_setup(setup, 7));
    check(!setup->same_connection(), "Commit did not consume the setup session.");
    setup.reset();
    rejects(devices.begin_camera_setup(resource, {}, 6), ErrorCode::ResourceVersionMismatch);
    rejects(devices.reconcile_camera_setups({}, 6), ErrorCode::ResourceVersionMismatch);
    take(devices.reconcile_camera_setups(std::span<const ResourceDefinition>(&resource, 1), 7));
    check(devices.status(resource).phase == DevicePhase::Connected && sim->connected(),
        "The committed camera did not survive its setup window.");
    rejects(devices.camera(resource), ErrorCode::ResourceVersionMismatch);
    rejects(devices.camera_stream(resource), ErrorCode::ResourceVersionMismatch);
    const auto opens = sim->connection_counts().opens;
    auto old = take(devices.begin_camera_setup(resource, {}, 7));
    check(!old->temporary() && old->same_connection(), "Reopening setup must borrow the committed camera.");
    sim->set_connected(false);
    if (reconnect) {
        wait_for_setup(devices, resource, DevicePhase::Reconnecting);
        sim->set_connected(true);
        wait_for_setup(devices, resource, DevicePhase::Connected);
        check(sim->connection_counts().opens == opens + 1 && !sim->acquiring() && !old->same_connection() &&
            std::holds_alternative<Diagnostic>(old->current_settings()), "An old setup session crossed a reconnect.");
        auto current = take(devices.begin_camera_setup(resource, {}, 7));
        check(!current->temporary() && take(current->identity()).serial == "SIM-001",
            "Setup could not borrow the recovered camera.");
        sim->set_connected(false);
    }
    const auto offline = wait_for_setup(devices, resource, DevicePhase::Offline);
    if (reconnect) {
        check(offline.retries > 0 && offline.error && offline.error->code == ErrorCode::SourceTimedOut,
            "The committed camera did not report its recovery deadline.");
    } else {
        check(offline.retries == 0 && !old->same_connection() && sim->connection_counts().opens == opens,
            "A committed camera retried despite disabled automatic reconnection.");
    }
    sim->set_connected(true);
    take(devices.connect(resource));
    check(sim->connected() && !sim->acquiring(), "Explicit reconnect started an unsolicited stream.");
}

void setup_stop_during_retry()
{
    const auto sim = simulated_camera();
    const auto resource = device();
    for (const auto expected : {DevicePhase::Disabled, DevicePhase::Unpublished, DevicePhase::Offline}) {
        SolutionDevices devices;
        auto setup = take(devices.begin_camera_setup(resource, {}, 0));
        take(devices.commit_camera_setup(setup, 0));
        sim->set_connect_latency(200ms);
        sim->set_connected(false);
        check(sim->wait_until_connecting(Clock::now() + 2s), "Recovery never entered the simulated open.");
        sim->set_connected(true);
        if (expected == DevicePhase::Disabled) { take(devices.disconnect(resource)); }
        else if (expected == DevicePhase::Unpublished) { take(devices.reconcile_camera_setups({}, 0)); }
        else { devices.close(); }
        sim->set_connect_latency(0ms);
        check(devices.status(resource).phase == expected && !sim->connected(),
            "Late recovery resurrected a disconnected, removed or closed camera.");
        take(open_camera(resource)); // A fresh owner can reserve the endpoint again.
    }
    std::stop_source lifetime;
    SolutionDevices devices(lifetime.get_token());
    auto setup = take(devices.begin_camera_setup(resource, {}, 4));
    take(devices.commit_camera_setup(setup, 4));
    auto borrowed = take(devices.begin_camera_setup(resource, {}, 4));
    lifetime.request_stop();
    check(!borrowed->same_connection(), "A cancelled document kept its setup access.");
    wait_for_setup(devices, resource, DevicePhase::Disabled);
    devices.close();
    check(!sim->connected(), "Document stop failed to release the confirmed handle.");
    rejects(devices.begin_camera_setup(resource, {}, 4), ErrorCode::SourceCancelled);
    take(open_camera(resource));
}

void trigger_controls_and_recovery()
{
    const auto sim = simulated_camera();
    sim->set_periodic_hardware_pulses(false);
    struct Restore {
        ~Restore() {
            simulated_camera()->set_periodic_hardware_pulses(true);
            simulated_camera()->set_multicast_supported(true);
            simulated_camera()->set_connected(true);
        }
    } restore;
    auto resource = device();
    auto& config = std::get<DeviceResource>(resource.location).configuration;
    CameraBaseSettings base;
    base.setup.load_user_set = true;
    CameraAcquisitionSettings acquisition{CameraMode::Software, 1s};
    const auto encode = [&] {
        config = take(camera_device_config("SIM-001", 0, acquisition, CameraConnectionSettings{true,true,2s}, base));
    };
    encode();
    std::stop_source document;
    SolutionDevices devices(document.get_token());
    auto setup = take(devices.begin_camera_setup(resource, {}, 10));
    const auto initial = sim->connection_counts();
    auto caps = take(setup->refresh_features());
    check(caps.trigger_writable && caps.trigger_software && caps.trigger_delay.minimum == 0. &&
        caps.trigger_delay.maximum == 1000000., "Trigger permissions or actual delay range are missing.");
    sim->set_multicast_supported(false);
    check(!take(setup->refresh_features()).multicast, "Unverified multicast was advertised.");
    rejects(setup->preview(CameraMode::Software, 1s), ErrorCode::MissingCapability);
    sim->set_multicast_supported(true);
    take(setup->refresh_features());
    take(setup->set_acquisition(true));
    auto preview = take(setup->preview(CameraMode::Software, 1s));
    check(preview.frame && preview.frame->received_in_stream && !preview.frame->lost_packets &&
        sim->connection_counts().software_triggers == initial.software_triggers,
        "Preview triggered software capture or fabricated network statistics.");
    take(setup->stop_preview());
    const auto missing = rejects(setup->preview(CameraMode::Hardware, 15ms), ErrorCode::SourceTimedOut);
    check(!missing.software_trigger_timeout && setup->acquiring() && sim->acquiring(),
        "A missing preview pulse returned an old frame or stopped independent acquisition.");
    acquisition.mode = CameraMode::Hardware;
    check(sim->acquiring() && !take(setup->refresh_features()).trigger_writable,
        "Preview retired manual capture or allowed a streaming trigger change.");
    rejects(setup->set_trigger(acquisition, "Line1", 20.), ErrorCode::InputUnavailable);
    take(setup->set_acquisition(false));
    rejects(setup->set_trigger(acquisition, "Line99", 20.), ErrorCode::MissingCapability);
    rejects(setup->set_trigger(acquisition, "Line2", 1000001.), ErrorCode::ConstraintViolation);
    caps = take(setup->set_trigger(acquisition, "Line2", 30.));
    check(caps.trigger_source == "Line2" && caps.trigger_mode == CameraMode::Hardware && caps.trigger_delay_us == 30.,
        "Saved trigger settings were not based on device readback.");
    base.trigger_line = caps.trigger_source;
    base.setup.trigger_delay_us = caps.trigger_delay_us;
    base.setup.profile.buffer_capacity = 5;
    base.setup.profile.load_wait_ms = 150;
    base.setup.batch_size = 5;
    base.setup.batch_wait = 400ms;
    acquisition.timeout = 180ms;
    encode();
    auto batch = take(devices.prepare_camera_setups({&setup,1}, {&resource,1}, 10));
    batch->commit();
    take(batch->cleanup());
    const SnapshotIdentity snapshot{fresh<SolutionSessionId>(), take(RuntimeIdFactory::from_value<ConfigSnapshotId>(1))};
    devices.activate(snapshot, {&resource,1});
    auto status = wait_for_setup(devices, resource, DevicePhase::Connected);
    check(status.camera_generation && !status.acquisition_enabled && sim->connection_counts().opens == initial.opens &&
        sim->connection_counts().applications == initial.applications && sim->connection_counts().loads == initial.loads,
        "Publishing a trigger edit restarted the camera, repeated initialization or lost an explicit stop.");
    rejects(devices.camera_stream(resource, snapshot), ErrorCode::InputUnavailable);
    auto debug = take(devices.camera_debug(resource));
    take(debug->set_acquisition(true));
    auto stream = take(devices.camera_stream(resource, snapshot));
    check(stream->acquisition_settings() == acquisition, "Published trigger or timeout was not adopted.");
    auto wait = rejects(stream->capture(coordinates, CameraMode::Hardware, 10ms), ErrorCode::SourceTimedOut);
    check(!wait.software_trigger_timeout && stream->while_stream_current([] {}) && sim->acquiring(),
        "An idle external input became a software timeout or ended reception.");
    rejects(debug->set_trigger(acquisition, "Line1", 2.), ErrorCode::InputUnavailable);
    auto pending = std::async(std::launch::async, [&] { return stream->capture(coordinates, CameraMode::Hardware, 3s); });
    check(sim->wait_until_armed(Clock::now() + 1s), "Hardware trigger did not arm before a stop.");
    take(devices.stop_camera_acquisition(resource));
    rejects(pending.get(), ErrorCode::SourceCancelled);
    check(!stream->while_stream_current([] {}) && sim->connected() && !sim->acquiring() &&
        !devices.status(resource).acquisition_enabled, "Stopping left a receiver active or disconnected the device.");
    take(debug->set_acquisition(true));
    auto active = take(devices.camera_stream(resource, snapshot));
    take(stream->finish());
    check(active->while_stream_current([] {}) && sim->acquiring(), "Old stream cleanup retired the new receiver.");
    sim->set_connected(false);
    wait_for_setup(devices, resource, DevicePhase::Reconnecting);
    sim->set_connected(true);
    auto resumed = wait_for_setup(devices, resource, DevicePhase::Connected);
    check(resumed.camera_generation != status.camera_generation && resumed.manual_acquisition && sim->acquiring() &&
        !active->while_stream_current([] {}) && sim->connection_counts().loads == initial.loads + 1,
        "Manual capture was not restored exactly once on a fresh camera generation.");
    auto fresh_stream = take(devices.camera_stream(resource, snapshot));
    pending = std::async(std::launch::async, [&] { return fresh_stream->capture(coordinates, CameraMode::Hardware, 3s); });
    check(sim->wait_until_armed(Clock::now() + 1s), "Reconnected receiver did not wait for a new pulse.");
    sim->pulse(708);
    check(take(pending.get()).device_frame_number == 708 && sim->observation().hardware_line == "Line2" &&
        sim->connection_counts().software_triggers == initial.software_triggers, "Reconnected hardware source changed.");
    sim->set_connected(false);
    wait_for_setup(devices, resource, DevicePhase::Reconnecting);
    take(devices.stop_camera_acquisition(resource));
    sim->set_connected(true);
    resumed = wait_for_setup(devices, resource, DevicePhase::Connected);
    check(!resumed.manual_acquisition && !resumed.acquisition_enabled && !sim->acquiring(),
        "A stop while offline was undone when the device returned.");
    rejects(devices.camera_stream(resource, snapshot), ErrorCode::InputUnavailable);
}

void setup_device_controls()
{
    using Field = CameraControlField;
    const auto sim = simulated_camera();
    auto resource = device();
    const CameraAcquisitionSettings hardware{CameraMode::Hardware, 1s};
    CameraBaseSettings base;
    base.trigger_line = "Line0";
    base.setup.height = 2;
    auto& profile = base.setup.profile;
    profile.category = CameraCategory::Smart;
    profile.settings = {{"LineSource", std::string{"SoftwareTrigger"}}, {"ActiveHigh", false}};
    auto& controls = profile.controls;
    controls.lines = {{"Line1", CameraLineMode::Input, CameraOutputSource::Off, false},
                      {"Line2", CameraLineMode::Input, CameraOutputSource::Off, false}};
    controls.light = {false, CameraLightMode::Constant};
    const auto initial = base;
    const auto configure = [&](const CameraBaseSettings& settings) {
        std::get<DeviceResource>(resource.location).configuration =
            take(camera_device_config("SIM-001", 0, hardware, CameraConnectionSettings{}, settings));
    };
    configure(base);
    const auto before = sim->connection_counts();
    SolutionDevices devices;
    auto setup = take(devices.begin_camera_setup(resource, {}, 5));
    const auto write = [&](std::string_view line, Field field, CameraFeatureValue value) {
        const CameraControlChange change{field, std::move(value)};
        auto state = take(setup->device_controls(line, change));
        take(merge_camera_control(controls, change, state));
        return state;
    };
    const auto trigger_can_use = [&](std::string_view line) {
        const auto caps = take(setup->refresh_features());
        return std::ranges::find(caps.trigger_lines, line) != caps.trigger_lines.end();
    };
    const auto inventory = take(setup->device_controls(""));
    const auto input = take(setup->device_controls("Line0"));
    check(inventory.lines.size() == 3 && inventory.outputs == std::vector<std::string>{"Line1", "Line2"} &&
        !inventory.mode && input.mode && !input.mode->writable && !input.source && !input.can_pulse,
        "Line inventory invented a selection or made an input-only line writable.");
    rejects(setup->device_controls("Line9"), ErrorCode::MissingCapability);
    const auto off = take(setup->device_controls("Line1"));
    check(off.source && std::get<std::string>(off.source->current) == "Off" && !off.can_pulse &&
        off.inverted && !off.inverted->writable && !off.active_high, "Legacy settings leaked into the selected line.");
    rejects(setup->pulse_output("Line1"), ErrorCode::InputUnavailable);
    rejects(setup->device_controls("Line1", CameraControlChange{Field::Inverted, true}), ErrorCode::InputUnavailable);
    take(setup->set_trigger(hardware, "Line1", {}));
    const auto writes = sim->connection_counts().writes;
    // Line0 is now free of trigger ownership, so its own read-only capability is decisive.
    rejects(setup->device_controls("Line0", CameraControlChange{Field::Mode, std::string{"Strobe"}}),
        ErrorCode::InputUnavailable);
    rejects(setup->device_controls("Line1", CameraControlChange{Field::Mode, std::string{"Strobe"}}),
        ErrorCode::ConstraintViolation);
    rejects(setup->device_controls("Line1", CameraControlChange{Field::Source, std::string{"SoftwareTrigger"}}),
        ErrorCode::ConstraintViolation);
    check(sim->connection_counts().writes == writes && trigger_can_use("Line1"),
        "Changing the active hardware trigger to an output reached the camera.");
    take(setup->set_trigger(hardware, "Line0", {}));
    write("Line1", Field::Mode, std::string{"Strobe"});
    check(!trigger_can_use("Line1") && trigger_can_use("Line2"), "Strobe did not remove just its own trigger candidate.");
    rejects(setup->set_trigger(hardware, "Line1", {}), ErrorCode::MissingCapability);
    write("Line1", Field::Mode, std::string{"Input"});
    check(trigger_can_use("Line1"), "Restoring Input did not restore the trigger candidate.");
    write("Line1", Field::Source, std::string{"SoftwareTrigger"});
    write("Line1", Field::Inverted, true);
    write("Line1", Field::ActiveHigh, false);
    write("Line2", Field::Source, std::string{"SoftwareTrigger"});
    const auto second = write("Line2", Field::Inverted, false);
    const auto first = take(setup->device_controls("Line1"));
    check(first.can_pulse && second.can_pulse && first.inverted && second.inverted &&
        std::get<bool>(first.inverted->current) && !std::get<bool>(second.inverted->current) &&
        first.active_high && !std::get<bool>(first.active_high->current) &&
        controls.active_line == "Line1" && controls.active_high == false && !trigger_can_use("Line1") &&
        !trigger_can_use("Line2"), "Changing output selection crossed line identities or changed polarity.");
    std::stop_source cancel;
    cancel.request_stop();
    rejects(setup->pulse_output("Line1", cancel.get_token()), ErrorCode::SourceCancelled);
    check(sim->connection_counts().output_commands == before.output_commands,
        "Line configuration, OFF or a cancelled request sent an output command.");
    take(setup->pulse_output("Line1"));
    check(sim->observation().last_output_line == "Line1" && sim->observation().last_output_inverted &&
        sim->connection_counts().output_commands == before.output_commands + 1, "Inverted pulse used the wrong line or count.");
    take(setup->pulse_output("Line2"));
    check(sim->observation().last_output_line == "Line2" && !sim->observation().last_output_inverted &&
        sim->connection_counts().output_commands == before.output_commands + 2 &&
        sim->connection_counts().software_triggers == before.software_triggers,
        "A non-inverted output targeted the wrong line, was repeated or issued an image trigger.");
    sim->fail_next_output_command(-804);
    const auto unknown = rejects(setup->pulse_output("Line2"), ErrorCode::ExecutionBoundaryFailure);
    check(unknown.location.resource == resource.id && unknown.external && unknown.external->operation == "LineTriggerSoftware" &&
        unknown.external->raw_code == -804 && unknown.message.find("结果未知") != std::string::npos &&
        sim->observation().last_output_line == "Line2" && !sim->observation().last_output_inverted &&
        sim->connection_counts().output_commands == before.output_commands + 3,
        "An uncertain pulse lost its native status, used the wrong inversion or was retried.");
    const auto disabled = write("Line2", Field::Source, std::string{"Off"});
    check(!disabled.can_pulse && trigger_can_use("Line2") && !trigger_can_use("Line1"),
        "Disabling one output did not restore that line alone.");
    rejects(setup->pulse_output("Line2"), ErrorCode::InputUnavailable);

    check(inventory.light_enabled && !std::get<bool>(inventory.light_enabled->current) &&
        inventory.light_mode && !inventory.light_mode->writable, "Disabled light exposed writable subordinate controls.");
    rejects(setup->device_controls("", CameraControlChange{Field::LightMode, std::string{"Strobe"}}),
        ErrorCode::InputUnavailable);
    const auto constant = write("", Field::LightEnabled, true);
    check(constant.light_mode && constant.light_mode->writable && constant.duration_us && !constant.duration_us->writable,
        "Constant light unlocked strobe timing.");
    rejects(setup->device_controls("", CameraControlChange{Field::Duration, 15.}), ErrorCode::InputUnavailable);
    const auto strobe = write("", Field::LightMode, std::string{"Strobe"});
    check(strobe.duration_us && strobe.duration_us->writable && strobe.duration_us->minimum == 1. &&
        strobe.duration_us->maximum == 1000000., "Light timing lost its measured limits.");
    rejects(setup->device_controls("", CameraControlChange{Field::Duration, 0.}), ErrorCode::ConstraintViolation);
    rejects(setup->device_controls("", CameraControlChange{Field::Advance, 1000001.}), ErrorCode::ConstraintViolation);
    write("", Field::Delay, 11.);
    write("", Field::Duration, 55.);
    write("", Field::Advance, 7.);
    const auto observed = take(setup->device_controls("Line2"));
    check(observed.delay_us && std::get<double>(observed.delay_us->current) == 11. &&
        observed.duration_us && std::get<double>(observed.duration_us->current) == 55. &&
        observed.advance_us && std::get<double>(observed.advance_us->current) == 7.,
        "The global light changed when selecting a different line.");
    configure(base);
    // A software-only split must still match the actual layout at handoff.
    check(take(setup->refresh_features()).strobe_counts == std::vector<unsigned>{1, 2},
        "The two-row device reported the wrong split modes.");
    auto split = resource;
    std::get<DeviceResource>(split.location).configuration =
        take(camera_device_config("SIM-001", 3, hardware, CameraConnectionSettings{}, base));
    rejects(devices.prepare_camera_setups({&setup, 1}, {&split, 1}, 5), ErrorCode::MissingCapability);
    check(setup->same_connection() && sim->connection_counts().output_commands == before.output_commands + 3,
        "Rejecting an unsupported split disturbed the session or replayed a pulse.");
    auto batch = take(devices.prepare_camera_setups({&setup, 1}, {&resource, 1}, 5));
    batch->commit();
    take(batch->cleanup());
    rejects(setup->pulse_output("Line1"), ErrorCode::SourceCancelled);
    auto retired = take(devices.begin_camera_setup(resource, {}, 5));
    check(take(retired->device_controls("Line1")).can_pulse, "The saved line cannot be used before reconnect.");
    sim->set_connected(false);
    wait_for_setup(devices, resource, DevicePhase::Reconnecting);
    sim->set_connected(true);
    wait_for_setup(devices, resource, DevicePhase::Connected);
    check(!retired->same_connection() && std::holds_alternative<Diagnostic>(retired->pulse_output("Line1")),
        "A delayed pulse reached the new connection.");
    auto recovered = take(devices.begin_camera_setup(resource, {}, 5));
    const auto after = take(recovered->device_controls("Line1"));
    check(after.can_pulse && after.active_high && !std::get<bool>(after.active_high->current) &&
        sim->connection_counts().output_commands == before.output_commands + 3 &&
        sim->connection_counts().software_triggers == before.software_triggers,
        "Reconnect lost the idle level, replayed an output or triggered acquisition.");
    take(recovered->close());
    devices.close();

    // Overwrite device state so retained hardware values cannot mask a missing recipe replay.
    SolutionDevices reopened;
    auto reset = initial;
    reset.setup.profile.controls.lines.front().mode = CameraLineMode::Strobe;
    reset.setup.profile.controls.active_line = "Line1";
    reset.setup.profile.controls.active_high = true;
    reset.setup.profile.controls.light = {false, CameraLightMode::Constant, 0., 1., 0.};
    configure(reset);
    auto clearing = take(reopened.begin_camera_setup(resource, {}, 6));
    const auto cleared = take(clearing->device_controls("Line1"));
    check(!cleared.can_pulse && cleared.active_high && std::get<bool>(cleared.active_high->current),
        "Fixture did not clear the previous output and change polarity.");
    take(clearing->close());
    configure(base);
    auto restored = take(reopened.begin_camera_setup(resource, {}, 6));
    const auto actual = take(restored->device_controls("Line1"));
    check(actual.can_pulse && actual.inverted && std::get<bool>(actual.inverted->current) &&
        actual.active_high && !std::get<bool>(actual.active_high->current) &&
        actual.light_enabled && std::get<bool>(actual.light_enabled->current) &&
        actual.duration_us && actual.duration_us->writable && std::get<double>(actual.duration_us->current) == 55. &&
        !take(restored->device_controls("Line2")).can_pulse &&
        sim->connection_counts().output_commands == before.output_commands + 3 &&
        sim->connection_counts().software_triggers == before.software_triggers,
        "Opening a saved configuration lost line/light settings or replayed a manual pulse.");
    take(restored->close());
}

void setup_device_control_permissions()
{
    using Field = CameraControlField;
    SolutionDevices devices;
    auto resource = device();
    auto& config = std::get<DeviceResource>(resource.location).configuration;
    CameraBaseSettings monitor;
    auto& locator = monitor.setup.profile.locator;
    locator.role = CameraAccessRole::MulticastMonitor;
    locator.multicast_ip = "239.192.1.23";
    locator.multicast_port = 1042;
    config = take(camera_device_config("SIM-001", 0, {}, CameraConnectionSettings{}, monitor));
    const auto before = simulated_camera()->connection_counts();
    auto readonly = take(devices.begin_camera_setup(resource, {}, 7));
    const auto line = take(readonly->device_controls("Line1"));
    check(line.mode && !line.mode->writable && line.source && !line.source->writable && !line.can_pulse &&
        line.light_enabled && !line.light_enabled->writable, "A multicast listener exposed writable device controls.");
    rejects(readonly->device_controls("Line1", CameraControlChange{Field::Inverted, true}), ErrorCode::InputUnavailable);
    rejects(readonly->device_controls("", CameraControlChange{Field::LightEnabled, true}), ErrorCode::InputUnavailable);
    rejects(readonly->pulse_output("Line1"), ErrorCode::InputUnavailable);
    check(simulated_camera()->connection_counts().writes == before.writes &&
        simulated_camera()->connection_counts().output_commands == before.output_commands,
        "Monitor controls reached the physical write or output path.");
    take(readonly->close());

    config = take(camera_device_config("SIM-002"));
    auto limited = take(devices.begin_camera_setup(resource, {}, 7));
    const auto head = take(limited->device_controls("Line2"));
    check(head.mode && head.mode->writable && !head.light_enabled && !head.light_mode && !head.delay_us &&
        !head.duration_us && !head.advance_us && !head.source && !head.inverted && !head.can_pulse,
        "The second camera inherited smart light or software output capabilities.");
    rejects(limited->device_controls("", CameraControlChange{Field::LightEnabled, true}), ErrorCode::InputUnavailable);
    rejects(limited->pulse_output("Line2"), ErrorCode::InputUnavailable);
    take(limited->close());
}

void preview_disconnect()
{
    const auto sim = simulated_camera();
    sim->set_periodic_hardware_pulses(false);
    struct Restore {
        ~Restore() {
            simulated_camera()->set_periodic_hardware_pulses(true);
            simulated_camera()->set_connected(true);
        }
    } restore;
    auto resource = device();
    std::stop_source document;
    SolutionDevices devices(document.get_token());
    auto setup = take(devices.begin_camera_setup(resource, {}, 11));
    auto first = take(setup->preview(CameraMode::Continuous, 1s));
    check(first.frame && !setup->acquiring(), "A preview changed manual acquisition state.");
    const auto retained = first.frame->image.image.copy_pixels();
    auto waiting = std::async(std::launch::async, [&] { return setup->preview(CameraMode::Hardware, 3s); });
    check(sim->wait_until_armed(Clock::now() + 1s), "The second preview request did not wait for a pulse.");
    sim->set_connected(false);
    const auto interrupted = waiting.get();
    const auto* failure = std::get_if<Diagnostic>(&interrupted);
    check(failure && (failure->code == ErrorCode::SourceCancelled || failure->code == ErrorCode::ResourceNotFound) &&
        !failure->software_trigger_timeout && first.frame->image.image.copy_pixels() == retained,
        "A disconnected preview replayed a stale frame or lost ownership of the last valid pixels.");
    take(setup->close());
    sim->set_connected(true);
    auto next = take(devices.begin_camera_setup(resource, {}, 11));
    rejects(setup->preview(CameraMode::Continuous, 1s), ErrorCode::SourceCancelled);
    auto second = take(next->preview(CameraMode::Continuous, 1s));
    check(second.frame && second.frame->image.frame != first.frame->image.frame &&
        first.frame->image.image.copy_pixels() == retained, "A new preview revived a retired generation.");
    take(next->stop_preview());
    check(!sim->acquiring(), "Closing the last independent preview retained an orphaned stream.");
}

void software_trigger_isolation()
{
    const auto sim = simulated_camera();
    const auto resource = device();
    SolutionDevices devices;
    devices.activate({fresh<SolutionSessionId>(), take(RuntimeIdFactory::from_value<ConfigSnapshotId>(1))}, {&resource,1});
    auto lease = take(devices.camera(resource));
    const auto before = sim->connection_counts();
    const auto disabled = rejects(lease->capture(coordinates, CameraMode::Software, 1s, {}, {}, [] { return false; }),
        ErrorCode::SourceCancelled);
    check(!disabled.software_trigger_timeout && sim->connection_counts().software_triggers == before.software_triggers,
        "A disabled workflow still issued a command.");
    const auto first = take(lease->capture(coordinates, CameraMode::Software, 1s));
    sim->fail_next(1002);
    auto failed = rejects(lease->capture(coordinates, CameraMode::Software, 630ms), ErrorCode::SourceTimedOut);
    check(failed.software_trigger_timeout && failed.software_trigger_timeout->timeout == 630ms &&
        failed.location.resource == resource.id && failed.external && failed.external->raw_code == 1002,
        "Post-command timeout lost the request's duration or original status.");
    const auto next = take(lease->capture(coordinates, CameraMode::Software, 1s));
    const auto counts = sim->connection_counts();
    check(first.device_frame_number && next.device_frame_number == *first.device_frame_number + 2 &&
        counts.discarded_software_frames == before.discarded_software_frames + 1 && counts.opens == before.opens &&
        counts.software_triggers == before.software_triggers + 3, "Late frame was reused, retriggered or caused a reconnect.");
    sim->fail_next_software_command(1002);
    auto rejected = rejects(lease->capture(coordinates, CameraMode::Software, 1s), ErrorCode::InvalidResource);
    check(!rejected.software_trigger_timeout && rejected.external && rejected.external->operation == "TriggerSoftware",
        "Command rejection was classified as a post-trigger frame timeout.");
    sim->fail_next(1002);
    sim->fail_next_restore(-312);
    failed = rejects(lease->capture(coordinates, CameraMode::Software, 1s), ErrorCode::SourceTimedOut);
    check(failed.software_trigger_timeout && failed.related.size() == 1 && failed.related[0].external &&
        failed.related[0].external->raw_code == -312 && failed.related[0].location.resource == resource.id,
        "Cleanup concealed the primary timeout or dropped the secondary diagnostic.");
}

void setup_handover()
{
    const auto sim = simulated_camera();
    sim->set_periodic_hardware_pulses(false);
    struct Restore { ~Restore() { simulated_camera()->set_periodic_hardware_pulses(true); } } restore;
    auto resource = device();
    auto& config = std::get<DeviceResource>(resource.location).configuration;
    CameraBaseSettings base{{CameraControlMode::Fixed, 2300.0}, {CameraControlMode::Once, {}}};
    CameraAcquisitionSettings acquisition{CameraMode::Continuous, 1s};
    base.setup.load_user_set = true;
    config = take(camera_device_config("SIM-001", 0, acquisition, CameraConnectionSettings{}, base));
    const auto before = sim->connection_counts();
    std::stop_source document;
    SolutionDevices devices(document.get_token());
    rejects(devices.begin_camera_setup(resource, {}, 2, {}, true), ErrorCode::InputUnavailable);
    auto setup = take(devices.begin_camera_setup(resource, {}, 2));
    auto waiting = std::async(std::launch::async, [&] { return setup->preview(CameraMode::Hardware, 3s); });
    check(sim->wait_until_armed(Clock::now() + 1s), "Setup did not arm hardware preview.");
    take(setup->stop_preview());
    rejects(waiting.get(), ErrorCode::SourceCancelled);
    check(take(setup->preview(CameraMode::Continuous, 1s)).frame.has_value(), "Preview failed after cancelling a wait.");
    const auto once = sim->observation().gain_once_commands;
    take(devices.commit_camera_setup(setup, 2));
    check(!sim->acquiring(), "Confirming a setup left its preview stream running.");
    setup = take(devices.begin_camera_setup(resource, {}, 2, {}, true));
    take(setup->set_acquisition(true));
    take(setup->preview(CameraMode::Continuous, 1s));
    base.setup.load_user_set = false;
    config = take(camera_device_config("SIM-001", 0, acquisition, CameraConnectionSettings{true, false, 1s}, base));
    auto edit = take(devices.prepare_camera_setups({&setup, 1}, {&resource, 1}, 2));
    edit->commit();
    take(edit->cleanup());
    check(sim->acquiring() && !setup->same_connection(), "Confirmation stopped independent acquisition.");
    rejects(devices.camera(resource), ErrorCode::ResourceVersionMismatch);

    auto session = fresh<SolutionSessionId>();
    const auto revision = [&](unsigned n) {
        return SnapshotIdentity{session, take(RuntimeIdFactory::from_value<ConfigSnapshotId>(n))};
    };
    const auto first = revision(1);
    devices.activate(first, {&resource, 1});
    auto a = take(devices.camera(resource, first));
    auto b = take(devices.camera(resource, first));
    take(a->capture(coordinates, CameraMode::Single, 1s));
    take(b->capture(coordinates, CameraMode::Single, 1s));
    take(a->finish());
    const auto original = resource;
    resource.name = "Renamed";
    acquisition.timeout = 900ms;
    config = take(camera_device_config("SIM-001", 0, acquisition, CameraConnectionSettings{true, true, 700ms}, base));
    devices.activate(revision(2), {&resource, 1});
    check(b->acquisition_settings()->timeout == 1s, "A timeout edit changed an admitted borrower.");
    take(b->finish());
    rejects(devices.camera(original, first), ErrorCode::ResourceVersionMismatch);
    auto previous = take(devices.camera_stream(resource, revision(2)));
    check(previous->acquisition_settings() == acquisition, "Timeout edit did not reach the next admission.");
    auto pending = std::async(std::launch::async, [&] { return previous->capture(coordinates, CameraMode::Hardware, 3s); });
    check(sim->wait_until_armed(Clock::now() + 1s), "Published camera did not arm.");
    devices.release(session);
    rejects(pending.get(), ErrorCode::SourceCancelled);
    check(!previous->while_stream_current([] {}) && sim->connected() && sim->acquiring(),
        "Release retained the old trigger route or lost the independent stream.");
    rejects(devices.camera(resource, first), ErrorCode::ResourceVersionMismatch);
    session = fresh<SolutionSessionId>();
    devices.activate(revision(1), {&resource, 1});
    rejects(devices.camera(resource, first), ErrorCode::ResourceVersionMismatch);
    rejects(previous->capture(coordinates, CameraMode::Single, 1s), ErrorCode::SourceCancelled);
    auto next = take(devices.camera_stream(resource, revision(1)));
    take(previous->finish());
    check(next->while_stream_current([] {}), "A retired stream invalidated its replacement.");
    take(next->capture(coordinates, CameraMode::Single, 1s));
    take(next->finish());
    auto view = take(devices.begin_camera_setup(resource, {}, 2, {}, true));
    check(view->acquiring() && take(view->current_settings()).exposure_us == 2300.0 &&
        sim->connection_counts().opens == before.opens + 1 && sim->connection_counts().closes == before.closes &&
        sim->observation().gain_once_commands == once, "Handover reopened the device or replayed settings.");
    take(view->set_acquisition(false));
    take(view->close());
    take(devices.reconcile_camera_setups({}, 2, {}, false));
    check(!sim->connected() && sim->connection_counts().closes == before.closes + 1,
        "Undo of a published camera did not release exactly one physical handle.");
    rejects(devices.camera(resource, revision(1)), ErrorCode::ResourceVersionMismatch);

    SolutionDevices cli;
    cli.activate(first, {&resource, 1});
    wait_for_setup(cli, resource, DevicePhase::Connected);
    cli.release(first.session);
    check(!sim->connected(), "A standalone execution session retained a physical device.");
}

void setup_batch()
{
    const auto first = simulated_camera(), second = simulated_camera("SIM-002");
    std::array resources{device(), device()};
    std::get<DeviceResource>(resources[1].location).configuration = take(camera_device_config("SIM-002"));
    SolutionDevices devices;
    std::array pending{take(devices.begin_camera_setup(resources[0], {}, 3)),
        take(devices.begin_camera_setup(resources[1], {}, 3))};
    take(devices.reconcile_camera_setups({}, 3, {}, false));
    auto wrong = resources;
    std::get<DeviceResource>(wrong[1].location).configuration = take(camera_device_config("SIM-001"));
    rejects(devices.prepare_camera_setups(pending, wrong, 3), ErrorCode::ResourceVersionMismatch);
    check(pending[0]->same_connection() && pending[1]->same_connection(),
        "One invalid target caused partial ownership transfer.");
    {
        auto cancelled = take(devices.prepare_camera_setups(pending, resources, 3));
        rejects(pending[0]->close(), ErrorCode::InputUnavailable);
        // Draft editing failed after preflight. Discard the transaction.
    }
    rejects(devices.camera_debug(resources[0]), ErrorCode::ResourceVersionMismatch);
    check(pending[0]->same_connection() && pending[1]->same_connection(), "Discarding preflight lost pending cameras.");
    auto batch = take(devices.prepare_camera_setups(pending, resources, 3));
    batch->commit();
    take(batch->cleanup());
    check(first->connected() && second->connected() && !pending[0]->same_connection() && !pending[1]->same_connection(),
        "Successful ownership transfer did not consume both sessions.");
    take(devices.disconnect(resources[0]));
    check(!first->connected() && second->connected(), "Disconnecting one camera interrupted a different endpoint.");
    take(devices.reconcile_camera_setups({resources.data(), 1}, 3, {}, false));
    check(!second->connected() && !first->connected(), "Removing a camera retained it or reconnected its neighbour.");
}

void setup_replacement()
{
    const auto original = simulated_camera(), replacement = simulated_camera("SIM-002");
    auto a = device(), b = a;
    std::get<DeviceResource>(b.location).configuration = take(camera_device_config("SIM-002"));
    SolutionDevices devices;
    const SnapshotIdentity revision{fresh<SolutionSessionId>(), take(RuntimeIdFactory::from_value<ConfigSnapshotId>(1))};
    devices.activate(revision, {&a, 1});
    wait_for_setup(devices, a, DevicePhase::Connected);
    auto active = take(devices.camera(a, revision));
    rejects(devices.begin_camera_setup(b, {}, 4), ErrorCode::InputUnavailable);
    bool accepted = true;
    rejects(devices.disconnect(a, &accepted, true), ErrorCode::InputUnavailable);
    check(!accepted && original->connected(), "Camera management interrupted a production borrower.");
    take(active->finish());
    auto candidate = take(devices.begin_camera_setup(b, {}, 4));
    check(candidate->temporary() && original->connected() && replacement->connected(), "Selecting B first disconnected A.");
    active = take(devices.camera(a, revision));
    rejects(devices.prepare_camera_setups({&candidate, 1}, {&b, 1}, 4), ErrorCode::InputUnavailable);
    take(active->capture(coordinates, CameraMode::Single, 1s));
    take(active->finish());
    take(candidate->close());
    check(original->connected() && !replacement->connected(), "Cancelling replacement affected the original.");
    candidate = take(devices.begin_camera_setup(b, {}, 4));
    auto batch = take(devices.prepare_camera_setups({&candidate, 1}, {&b, 1}, 4));
    rejects(devices.camera(a, revision), ErrorCode::InputUnavailable);
    original->fail_next_finish(1001);
    batch->commit();
    rejects(devices.camera(a, revision), ErrorCode::ResourceVersionMismatch);
    rejects(devices.camera(b, revision), ErrorCode::ResourceVersionMismatch);
    const auto failed = rejects(batch->cleanup(), ErrorCode::ResourceNotFound);
    check(failed.location.resource == a.id && !original->connected() && replacement->connected(),
        "A cleanup failure was hidden or damaged the new camera.");
    take(open_camera(a));
    const SnapshotIdentity next{revision.session, take(RuntimeIdFactory::from_value<ConfigSnapshotId>(2))};
    devices.activate(next, {&b, 1});
    take(take(devices.camera(b, next))->finish());
    devices.close();
    check(!replacement->connected(), "Closing a switched document retained its camera.");
}

const CameraFeature& feature(const CameraCapabilities& caps, std::string_view name)
{
    const auto it = std::ranges::find(caps.features, name, &CameraFeature::key);
    if (it == caps.features.end()) { throw std::runtime_error("Missing live feature: " + std::string(name)); }
    return *it;
}

void live_features()
{
    const auto sim = simulated_camera();
    auto resource = device();
    CameraBaseSettings base{{CameraControlMode::Fixed, 3000.0}, {CameraControlMode::Fixed, 2.0}};
    base.setup.width = 8;
    base.setup.height = 6;
    base.setup.pixel_format = "Mono8";
    base.setup.load_user_set = true;
    const auto configure = [&] {
        std::get<DeviceResource>(resource.location).configuration =
            take(camera_device_config("SIM-001", 0, {}, CameraConnectionSettings{}, base));
    };
    configure();
    SolutionDevices devices;
    const auto before = sim->connection_counts();
    auto setup = take(devices.begin_camera_setup(resource, {}, 3));
    const auto initial = take(setup->refresh_features());
    check(std::get<double>(feature(initial, "ExposureTime").current) == 3000.0 &&
        feature(initial, "Width").integral && feature(initial, "Width").increment == 1 &&
        !feature(initial, "BayerQuality").writable && !feature(initial, "ResultingFrameRate").writable &&
        sim->connection_counts().loads == before.loads + 1 && sim->connection_counts().writes == before.writes,
        "Opening and reading must apply the recipe after one load, without interactive writes.");
    sim->fail_next_user_set(-701);
    auto failed = rejects(setup->save_user_set(), ErrorCode::ExecutionBoundaryFailure);
    check(failed.external && failed.external->operation == "UserSetSave" && failed.location.resource == resource.id &&
        sim->connection_counts().saves == before.saves + 1, "A failed save lost its identity or was retried.");
    take(setup->save_user_set());

    const auto apply = [&](CameraFeatureSetting change) {
        auto result = take(setup->write_feature(change));
        take(merge_camera_feature(base, change, result));
        return result;
    };
    std::stop_source stop;
    stop.request_stop();
    rejects(setup->write_feature({"ExposureTime", 4000.0}, stop.get_token()), ErrorCode::SourceCancelled);
    rejects(setup->write_feature({"Width", 4.5}), ErrorCode::ConstraintViolation);
    rejects(setup->write_feature({"ExposureTime", -2.0}), ErrorCode::ConstraintViolation);
    rejects(setup->write_feature({"LineSelector", std::string("Line1")}), ErrorCode::ConstraintViolation);
    check(sim->connection_counts().writes == before.writes, "Invalid or cancelled writes reached the driver.");
    sim->fail_next_feature(-702);
    failed = rejects(setup->write_feature({"ExposureTime", 4700.0}), ErrorCode::ExecutionBoundaryFailure);
    check(failed.external && failed.external->operation == "ExposureTime" &&
        std::get<double>(feature(take(setup->refresh_features()), "ExposureTime").current) == 3000 &&
        sim->connection_counts().writes == before.writes + 1, "The driver rejection was hidden or retried.");
    take(setup->set_acquisition(true));
    rejects(setup->save_user_set(), ErrorCode::InputUnavailable);
    rejects(setup->write_feature({"Width", 10.0}), ErrorCode::ConstraintViolation);
    auto caps = apply({"ExposureAuto", std::string("Continuous")});
    check(!feature(caps, "ExposureTime").writable && setup->acquiring(), "Auto exposure allowed manual writes or stopped acquisition.");
    rejects(setup->write_feature({"ExposureTime", 4700.0}), ErrorCode::ConstraintViolation);
    apply({"ExposureAuto", std::string("Off")});
    take(setup->preview(CameraMode::Continuous, 1s));
    apply({"ExposureTime", 3400.0});
    rejects(setup->write_feature({"Width", 12.0}), ErrorCode::ConstraintViolation);
    auto adjusted = take(setup->preview(CameraMode::Continuous, 1s));
    check(adjusted.frame && adjusted.frame->image.image.width() == 8 && sim->observation().exposure_us == 3400. &&
        setup->acquiring(), "A streaming edit ignored exposure, changed width or ended manual acquisition.");
    rejects(setup->write_feature({"PixelFormat", std::string("RGB8Packed")}), ErrorCode::ConstraintViolation);
    take(setup->stop_preview());
    take(setup->set_acquisition(false));
    apply({"GainAuto", std::string("Continuous")});
    apply({"AutoGainLowerLimit", 0.0});
    rejects(setup->write_feature({"AutoGainUpperLimit", -1.0}), ErrorCode::ConstraintViolation);
    apply({"AutoGainUpperLimit", 10.0});
    caps = apply({"GainAuto", std::string("Once")});
    check(std::get<std::string>(feature(caps, "GainAuto").current) == "Off" &&
        base.gain.mode == CameraControlMode::Fixed && base.gain.value == 1.0 &&
        !feature(caps, "AutoGainLowerLimit").writable &&
        std::ranges::none_of(base.setup.profile.settings, [](const auto& f) { return f.key.starts_with("AutoGain"); }),
        "Once was persisted as a command or retained continuous-only settings.");
    apply({"GammaEnable", true});
    apply({"GammaSelector", std::string("sRGB")});
    rejects(setup->write_feature({"Gamma", 1.3}), ErrorCode::ConstraintViolation);
    apply({"GammaSelector", std::string("User")});
    apply({"Gamma", 1.3});
    apply({"Width", 10.0});
    apply({"Height", 12.0});
    apply({"PixelFormat", std::string("BayerBG8")});
    const auto writes = sim->connection_counts().writes;
    apply({"BayerQuality", std::string("Optimal")});
    check(sim->connection_counts().writes == writes && base.setup.profile.bayer == BayerQuality::Optimal,
        "A Bayer conversion preference was treated as a device write.");
    apply({"DeviceUserID", std::string("检验 A")});
    apply({"AcquisitionFrameRate", 125.0});
    const auto shot = take(setup->preview(CameraMode::Continuous, 1s));
    check(shot.frame && shot.frame->image.image.width() == 10 && shot.frame->image.image.height() == 12 &&
        shot.frame->image.image.format().order == ChannelOrder::BGR, "Live geometry did not reach the next frame.");
    const auto once = sim->observation().gain_once_commands;
    const auto edited = sim->connection_counts();
    rejects(devices.prepare_camera_setups({&setup, 1}, {&resource, 1}, 3), ErrorCode::ResourceVersionMismatch);
    configure();
    auto transaction = take(devices.prepare_camera_setups({&setup, 1}, {&resource, 1}, 3));
    transaction->commit();
    take(transaction->cleanup());
    const auto session = fresh<SolutionSessionId>();
    const auto revision = [&](unsigned n) { return SnapshotIdentity{session, take(RuntimeIdFactory::from_value<ConfigSnapshotId>(n))}; };
    const auto publish = [&](unsigned n) { devices.activate(revision(n), {&resource, 1}); };
    publish(1);
    setup = take(devices.begin_camera_setup(resource, {}, 3, {}, true));
    auto active = take(devices.camera(resource, revision(1)));
    auto occupied = take(setup->refresh_features());
    check(occupied.stream_use == CameraStreamUse::Production &&
        std::ranges::none_of(occupied.features, &CameraFeature::writable) && !occupied.user_set_save,
        "The live directory exposed writes while production owned the camera.");
    rejects(setup->write_feature({"Gain", 3.0}), ErrorCode::InputUnavailable);
    take(active->capture(coordinates, CameraMode::Single, 1s));
    take(active->finish());
    check(sim->connection_counts().applications == edited.applications && sim->connection_counts().loads == edited.loads &&
        sim->connection_counts().saves == before.saves + 2 && sim->connection_counts().opens == edited.opens &&
        sim->connection_counts().writes == edited.writes && sim->observation().gain_once_commands == once,
        "Confirm, publish or borrow reopened the camera or replayed an operation.");
    take(setup->write_feature({"ExposureTime", 5000.0}));
    take(setup->close());
    publish(2);
    auto view = take(devices.camera_debug(resource));
    check(take(view->current_settings()).exposure_us == 5000, "Abandoning edits rewrote the original exposure.");
    const auto accepted = resource;
    const auto previous_base = base;
    auto untouched = take(devices.begin_camera_setup(resource, {}, 3, {}, true));
    CameraFeatureSetting compact{"ExposureTime", 5200.0};
    caps = take(view->write_feature(compact));
    take(merge_camera_feature(base, compact, caps));
    configure();
    // The direct results panel can run before its queued draft reconciliation.
    check(take(take(devices.camera_debug(resource))->current_settings()).exposure_us == 5200,
        "A draft could not read the same published camera.");
    rejects(devices.camera(resource, revision(2)), ErrorCode::ResourceVersionMismatch);
    auto concurrent = take(devices.prepare_camera_setups({&untouched, 1}, {&resource, 1}, 3));
    concurrent->commit();
    publish(3);
    take(concurrent->cleanup());
    resource = accepted;
    base = previous_base;
    take(devices.reconcile_camera_setups({&resource, 1}, 3, {}, false));
    publish(4);
    check(take(view->current_settings()).exposure_us == 5200 && sim->connection_counts().applications == edited.applications,
        "Results-panel publication or undo replayed hardware values.");
    setup = take(devices.begin_camera_setup(resource, {}, 3, {}, true));
    apply({"Gain", 4.0});
    configure();
    transaction = take(devices.prepare_camera_setups({&setup, 1}, {&resource, 1}, 3));
    transaction->commit();
    take(transaction->cleanup());
    rejects(devices.camera(resource, revision(4)), ErrorCode::ResourceVersionMismatch);
    publish(5);
    check(take(view->current_settings()).exposure_us == 5200 && take(view->current_settings()).gain == 4.0 &&
        sim->connection_counts().applications == edited.applications,
        "Confirming a borrowed camera replayed an unrelated field or invalidated the live view.");
    sim->set_connected(false);
    wait_for_setup(devices, resource, DevicePhase::Reconnecting);
    sim->set_connected(true);
    wait_for_setup(devices, resource, DevicePhase::Connected);
    rejects(view->write_feature({"Gain", 5.0}), ErrorCode::SourceCancelled);
    view = take(devices.camera_debug(resource));
    check(take(view->current_settings()).exposure_us == 3400 &&
        std::get<std::string>(feature(take(view->refresh_features()), "DeviceUserID").current) == "检验 A" &&
        sim->connection_counts().loads == edited.loads + 1,
        "Reconnection did not load exactly once and restore only confirmed explicit values.");
    base.setup.load_user_set = false;
    configure();
    publish(6);
    take(devices.disconnect(resource));
    take(devices.connect(resource));
    auto again = take(devices.camera(resource, revision(6)));
    take(again->capture(coordinates, CameraMode::Continuous, 1s));
    take(again->finish());
    check(sim->connection_counts().loads == edited.loads + 1 && sim->connection_counts().saves == before.saves + 2 &&
        sim->observation().gain_once_commands == once && sim->connection_counts().applications == edited.applications + 2,
        "Disabling load replayed a user-set operation or a one-shot command.");
    base.setup.load_user_set = true;
    configure();
    publish(7);
    take(devices.disconnect(resource));
    sim->fail_next_user_set(-703);
    rejects(devices.connect(resource), ErrorCode::ExecutionBoundaryFailure);
    check(devices.status(resource).phase == DevicePhase::InitializationFailed &&
        sim->connection_counts().loads == edited.loads + 2, "Load failure was retried or reported as ready.");
    rejects(devices.camera(resource, revision(7)), ErrorCode::ExecutionBoundaryFailure);
    devices.close();
    SolutionDevices reopened;
    reopened.activate(revision(7), {&resource, 1});
    wait_for_setup(reopened, resource, DevicePhase::Connected);
    check(sim->connection_counts().loads == edited.loads + 3 &&
        take(take(reopened.camera_debug(resource))->current_settings()).gain == 4.0,
        "Opening a new document did not restore explicit values after one user-set load.");
}

void base_and_preview()
{
    auto sim=simulated_camera();
    sim->set_connected(true); sim->set_periodic_hardware_pulses(false);
    struct Reset { ~Reset(){ simulated_camera()->set_connected(true); simulated_camera()->set_periodic_hardware_pulses(true); } } reset;
    auto resource=device();
    check(!take(camera_base_settings(resource)), "Legacy camera must not invent a base profile.");
    auto set=[&](CameraBaseSettings base) {
        const CameraConnectionSettings policy{false,false,1s};
        std::get<DeviceResource>(resource.location).configuration=take(camera_device_config("SIM-001",0,{},policy,base));
        check(take(camera_base_settings(resource))==base && take(camera_connection_settings(resource))==policy &&
            !take(camera_acquisition_settings(resource)), "Base settings changed the saved connection or acquisition policy.");
    };
    CameraBaseSettings base{{CameraControlMode::Fixed,2000.0},{CameraControlMode::Continuous,{}},"Line2"};
    set(base);
    rejects(camera_device_config("SIM-001",0,{},{},CameraBaseSettings{{CameraControlMode::Once,1.0}}),ErrorCode::ConstraintViolation);
    auto session=fresh<SolutionSessionId>();
    const auto revision=[&](unsigned n){return SnapshotIdentity{session,take(RuntimeIdFactory::from_value<ConfigSnapshotId>(n))};};
    SolutionDevices devices;
    auto publish=[&](unsigned n){ devices.activate(revision(n),std::span<const ResourceDefinition>(&resource,1)); };
    auto before=sim->connection_counts();
    publish(1);
    rejects(devices.camera_debug(resource),ErrorCode::InputUnavailable);
    check(sim->connection_counts().opens==before.opens,"Preview started a disabled camera.");
    take(devices.connect(resource));
    auto debug=take(devices.camera_debug(resource));
    auto shot=take(debug->next(CameraMode::Single,1s,false,{}));
    check(shot.frame && !shot.passive && sim->observation().exposure_us==2000 && sim->observation().continuous_gain,
        "Idle shot must use the published exposure/gain and an owned frame.");
    auto free_running=take(debug->next(CameraMode::Single,1s,true,{}));
    check(free_running.frame && !free_running.passive && free_running.frame->image.frame!=shot.frame->image.frame,
        "An idle camera with continuous capability must use its existing handle for fresh preview frames.");
    // Production admission preempts a diagnostic external-trigger wait, without any soft pulse.
    auto trying=std::async(std::launch::async,[&]{return debug->next(CameraMode::Hardware,3s,true,{});});
    check(sim->wait_until_armed(Clock::now()+1s),"Standalone preview did not wait for an external pulse.");
    auto production=take(devices.camera_stream(resource,revision(1)));
    auto yielded=take(trying.get());
    check(!yielded.frame && yielded.passive,"Preview did not yield its hardware wait to production.");
    for (unsigned workpiece : {71u,72u,73u}) {
        auto waiting=std::async(std::launch::async,[&]{return production->capture(coordinates,CameraMode::Hardware,2s);});
        check(sim->wait_until_armed(Clock::now()+1s),"Production was unable to arm after preview.");
        auto none=take(debug->next(CameraMode::Hardware,50ms,true,{}));
        check(!none.frame && none.passive,"A passive subscriber fabricated an extra frame.");
        sim->pulse(workpiece);
        auto captured=take(waiting.get());
        auto seen=take(debug->next(CameraMode::Hardware,50ms,true,{}));
        check(captured.device_frame_number==workpiece && seen.frame && seen.passive && seen.frame->image.frame==captured.image.frame &&
            seen.frame->image.image.shares_storage_with(captured.image.image) && sim->observation().hardware_line=="Line2",
            "Preview must observe the same production frame, source line and number.");
    }
    const auto previous=resource;
    base.exposure.value=3000; set(base); publish(2);
    check(devices.status(resource).phase==DevicePhase::Unpublished && devices.status(resource).error &&
        devices.status(previous).phase==DevicePhase::Connected && production->while_stream_current([]{}),
        "Publication while armed interrupted production or claimed settings were applied.");
    take(production->finish());
    publish(2);
    check(!debug->current() && devices.status(resource).phase==DevicePhase::Connected &&
        sim->connection_counts().opens==before.opens+1,"Applying base settings must retain the physical connection and discard old debug views.");
    rejects(devices.camera(previous,revision(1)),ErrorCode::ResourceVersionMismatch);
    auto a=take(devices.camera(resource,revision(2)));
    auto b=take(devices.camera(resource,revision(2)));
    auto capture=[&](auto& camera,CameraCaptureControls controls={}) {
        return take(camera->capture(coordinates,CameraMode::Single,1s,{},controls));
    };
    const auto triggers=sim->connection_counts().software_triggers;
    rejects(a->capture(coordinates,CameraMode::Software,1s,{},{9.0,3.0}),ErrorCode::ConstraintViolation);
    rejects(a->capture(coordinates,CameraMode::Software,1s,{},{2000.0,49.0}),ErrorCode::ConstraintViolation);
    check(sim->connection_counts().software_triggers==triggers,"Invalid overrides sent a software command.");
    capture(a,{8000,6});
    check(sim->observation().exposure_us==8000 && sim->observation().gain==6 && !sim->observation().continuous_gain,
        "A overrides each selected control only for its own capture.");
    capture(b);
    check(sim->observation().exposure_us==3000 && sim->observation().continuous_gain && sim->observation().gain==1,
        "B did not recover the fixed exposure and continuous gain.");
    std::stop_source cancel;
    auto w=std::async(std::launch::async,[&]{ return a->capture(coordinates,CameraMode::Hardware,2s,cancel.get_token(),{8000,3}); });
    check(sim->wait_until_armed(Clock::now()+1s),"Temporary override never entered the driver.");
    cancel.request_stop(); rejects(w.get(),ErrorCode::SourceCancelled);
    capture(b); check(sim->observation().exposure_us==3000 && sim->observation().continuous_gain,"Cancellation leaked an override.");
    take(a->finish()); take(b->finish());
    base.gain={CameraControlMode::Once,{}}; set(base); publish(3);
    auto c=take(devices.camera(resource,revision(3))); capture(c);
    const auto once=sim->observation().gain_once_commands; check(once>0,"Expected one-shot auto gain to execute.");
    capture(c,{{},3}); capture(c); take(c->finish());
    base.exposure.value=4000; set(base); publish(4);
    c=take(devices.camera(resource,revision(4))); capture(c);
    check(sim->observation().gain_once_commands==once && sim->observation().exposure_us==4000,
        "A node or unrelated base edit re-issued one-shot auto.");
    debug=take(devices.camera_debug(resource));
    sim->fail_next_restore(-299);
    auto failure=rejects(c->capture(coordinates,CameraMode::Single,1s,{},{8000,6}),ErrorCode::ExecutionBoundaryFailure);
    check(failure.external && failure.external->operation=="restore_controls" && !debug->current(),
        "A failed restore must reject this frame and fence the old generation.");
    take(c->finish()); take(devices.connect(resource));
    check(!debug->current(),"Reconnect must not revive the old preview.");
    auto fresh=take(devices.camera_debug(resource));
    sim->set_connected(false);
    check(!fresh->current(),"A disconnected camera still advertised its preview generation.");
    sim->set_connected(true); take(devices.connect(resource));
    auto reconnected=take(devices.camera_debug(resource));
    auto arm=take(devices.camera_stream(resource,revision(4)));
    check(!take(reconnected->next(CameraMode::Hardware,20ms,true,{})).frame && !fresh->current(),
        "Reconnecting replayed a cached image or revived an old subscriber.");
    rejects(reconnected->save_user_set(),ErrorCode::InputUnavailable);
    take(arm->finish());
    base.exposure={CameraControlMode::Fixed,4000};
    base.setup.width=12; base.setup.height=7; base.setup.pixel_format="RGB8Packed";
    base.setup.frame_rate=50; base.setup.trigger_delay_us=200;
    set(base); publish(5);
    auto writer=take(devices.camera(resource,revision(5)));
    auto overridden=capture(writer,{8000,{}});
    check(overridden.image.image.width()==12 && overridden.image.image.height()==7 &&
        overridden.image.image.format().order==ChannelOrder::RGB,"Saved size/format did not reach acquisition.");
    take(writer->finish());
    auto line_source=take(devices.camera_stream(resource,revision(5)));
    auto external=std::async(std::launch::async,[&]{return line_source->capture(coordinates,CameraMode::Hardware,500ms);});
    check(sim->wait_until_armed(Clock::now()+1s),"Could not set physical input before saving user set.");
    sim->pulse(8999); take(external.get()); take(line_source->finish());
    auto saver=take(devices.camera_debug(resource));
    take(saver->save_user_set());
    base.setup.load_user_set=true; base.trigger_line.reset(); base.exposure.value=2000;
    set(base); publish(6); take(devices.disconnect(resource)); take(devices.connect(resource));
    auto check_loaded=[&](int revision_number,double expected) {
        auto lease=take(devices.camera(resource,revision(revision_number)));
        capture(lease);
        check(sim->observation().exposure_us==expected,"Incorrect user set and explicit base precedence or a persisted temporary override.");
        take(lease->finish());
    };
    check_loaded(6,2000);
    base.exposure={}; set(base); publish(7);
    take(devices.disconnect(resource)); take(devices.connect(resource));
    check_loaded(7,4000);
    auto software=take(devices.camera(resource,revision(7)));
    take(software->capture(coordinates,CameraMode::Software,500ms)); take(software->finish());
    auto hw=take(devices.camera_stream(resource,revision(7)));
    auto after_soft=std::async(std::launch::async,[&]{return hw->capture(coordinates,CameraMode::Hardware,500ms);});
    check(sim->wait_until_armed(Clock::now()+1s),"Could not return to inherited hard input after a soft trigger.");
    sim->pulse(9000); take(after_soft.get()); take(hw->finish());
    check(sim->observation().hardware_line=="Line2","Soft trigger changed the inherited user set hard input.");
    take(devices.disconnect(resource));
    base.setup.width=5000; set(base); publish(8);
    rejects(devices.connect(resource),ErrorCode::ConstraintViolation);
    check(devices.status(resource).phase==DevicePhase::InitializationFailed && sim->connected(),
        "Physical connection and initialization failure must remain distinguishable.");
    const auto failed_opens=sim->connection_counts().opens;
    rejects(devices.camera(resource),ErrorCode::ConstraintViolation);
    check(sim->connection_counts().opens==failed_opens,"A node retried initialization on its own.");
    base.setup.width=12; set(base); publish(9); take(devices.connect(resource));
    check_loaded(9,4000);
    // A device-side delay larger than the hardware exposure timeout must not deliver an early image.
    base.setup.trigger_delay_us=80000; set(base); publish(10);
    auto source=take(devices.camera_stream(resource,revision(10)));
    auto delayed=std::async(std::launch::async,[&]{return source->capture(coordinates,CameraMode::Hardware,30ms);});
    check(sim->wait_until_armed(Clock::now()+1s),"Trigger-delay test failed to arm.");
    sim->pulse(9001); rejects(delayed.get(),ErrorCode::SourceTimedOut); take(source->finish());
    base.setup.trigger_delay_us=0; set(base); publish(11);
    source=take(devices.camera_stream(resource,revision(11)));
    auto immediate=std::async(std::launch::async,[&]{return source->capture(coordinates,CameraMode::Hardware,200ms);});
    check(sim->wait_until_armed(Clock::now()+1s),"Zero-delay test failed to arm.");
    sim->pulse(9002); check(take(immediate.get()).device_frame_number==9002,"Zero-delay capture lost its new pulse.");
    check(sim->observation().hardware_line=="Line2","The legacy Line0 default replaced the loaded hardware input.");
    take(source->finish());
    take(devices.disconnect(resource));
    check(!reconnected->current(),"Manual disconnect must invalidate diagnostic sessions.");
}

void extended_shared_profile(){
    auto resource=device();
    const auto sim=simulated_camera("SIM-002");
    CameraBaseSettings base{};
    auto& profile=base.setup.profile;
    profile.favorites={{"镜头调试",{"Gamma","ResultingLineRate"}}};
    profile.settings={{"AcquisitionLineRate",2000.0},{"GammaEnable",true},{"GammaSelector",std::string("User")},{"Gamma",1.2}};
    profile.buffer_capacity=2;profile.load_wait_ms=20;profile.bayer=BayerQuality::Optimal;
    auto& config=std::get<DeviceResource>(resource.location).configuration;
    config=take(camera_device_config("SIM-002",0,CameraAcquisitionSettings{},CameraConnectionSettings{},base));
    check(config.type().schema_version()==7 && take(camera_base_settings(resource))==base,"Extended camera settings lost in the saved resource.");
    auto session=fresh<SolutionSessionId>();
    const auto rev=[&](unsigned n){return SnapshotIdentity{session,take(RuntimeIdFactory::from_value<ConfigSnapshotId>(n))};};
    auto before=sim->connection_counts();sim->set_connect_latency(150ms);
    SolutionDevices devices;devices.activate(rev(1),std::span<const ResourceDefinition>(&resource,1));
    devices.solution_loaded(rev(1));
    check(sim->wait_until_connecting(Clock::now()+2s),"Simulated camera did not start connecting.");
    std::this_thread::sleep_for(35ms);
    auto initial=devices.status(resource);
    check(initial.phase==DevicePhase::Connecting && initial.error && initial.error->code==ErrorCode::SourceTimedOut,
        "Loaded solution did not report its independent initial connect deadline.");
    sim->set_connect_latency(0ms);
    auto a=take(devices.camera(resource));auto b=take(devices.camera(resource));
    check(sim->connection_counts().opens==before.opens+1,"Two nodes opened two physical sessions.");
    auto debug=take(devices.camera_debug(resource));
    rejects(debug->set_acquisition(false),ErrorCode::InputUnavailable);
    take(a->finish());take(b->finish());
    take(debug->set_acquisition(true));check(debug->acquiring(),"Explicit stream did not start.");
    take(debug->set_acquisition(false));check(!debug->acquiring() && sim->connected(),"Stopping the stream closed the camera.");
    auto caps=debug->capabilities();
    auto readback=std::ranges::find(caps.features,"ResultingLineRate",&CameraFeature::key);
    check(readback!=caps.features.end() && !readback->writable && std::get<double>(readback->current)==2000,"Line scan capability or readback lost.");
    auto updated = take(debug->write_feature({"AcquisitionLineRate", 2500.0}));
    check(std::get<double>(feature(updated, "ResultingLineRate").current) == 2500,
        "A line-rate write did not refresh the actual line rate.");
    rejects(debug->write_feature({"ResultingLineRate", 700.0}), ErrorCode::ConstraintViolation);
    profile.favorites[0].name="常用";config=take(camera_device_config("SIM-002",0,CameraAcquisitionSettings{},CameraConnectionSettings{},base));
    devices.activate(rev(2),std::span<const ResourceDefinition>(&resource,1));
    check(debug->current() && sim->connection_counts().opens==before.opens+1,"Changing a favourite restarted a shared camera.");
    take(devices.disconnect(resource));check(!debug->current(),"Disconnected camera still accepted old debug access.");
    rejects(debug->set_acquisition(true),ErrorCode::InputUnavailable);
    take(devices.connect(resource));check(sim->connection_counts().opens==before.opens+2,"Reconnect did not create exactly one new handle.");
    take(devices.disconnect(resource));
    base.setup.profile.settings.clear();profile.locator.role=CameraAccessRole::MulticastMonitor;
    profile.locator.multicast_ip="239.192.1.23";profile.locator.multicast_port=1042;
    config=take(camera_device_config("SIM-002",0,CameraAcquisitionSettings{},CameraConnectionSettings{false,true,1s},base));
    devices.activate(rev(3),std::span<const ResourceDefinition>(&resource,1));take(devices.connect(resource));
    auto monitor=take(devices.camera_debug(resource));auto monitor_caps=monitor->capabilities();
    check(std::ranges::none_of(monitor_caps.features,&CameraFeature::writable),"Multicast monitor exposed writable properties.");
    rejects(monitor->write_feature({"GammaEnable", true}), ErrorCode::ConstraintViolation);
    rejects(monitor->save_user_set(),ErrorCode::InputUnavailable);
    rejects(monitor->set_trigger({CameraMode::Hardware, 1s}, "Line0", 0.), ErrorCode::InputUnavailable);
    auto lease=take(devices.camera(resource));rejects(lease->capture(coordinates,CameraMode::Software,100ms),ErrorCode::InputUnavailable);
    take(lease->finish());take(devices.disconnect(resource));
}
}

int main(int argc, char** argv)
{
    try {
        if (argc != 2) { throw std::runtime_error("Expected camera test group."); }
        if (std::string_view(argv[1]) == "lease") { camera_lease(); managed_camera(); camera_recovery_policy(); base_and_preview(); extended_shared_profile(); }
        else if (std::string_view(argv[1]) == "setup") {
            setup_ownership();
            setup_reselection();
            setup_explicit_disconnect();
            setup_open_failures();
            setup_recovery(true);
            setup_recovery(false);
            setup_stop_during_retry();
            setup_handover();
            setup_batch();
            setup_replacement();
            live_features();
            trigger_controls_and_recovery();
            preview_disconnect();
            software_trigger_isolation();
            setup_device_controls();
            setup_device_control_permissions();
        }
        else if (std::string_view(argv[1]) == "workflow") { workflow_capture(); }
        else { throw std::runtime_error("Unknown camera test group."); }
        return 0;
    } catch (const std::exception& failure) { std::cerr << failure.what() << '\n'; return 1; }
}
