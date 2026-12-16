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
    rejects(monitor->save_user_set(),ErrorCode::InputUnavailable);
    auto lease=take(devices.camera(resource));rejects(lease->capture(coordinates,CameraMode::Software,100ms),ErrorCode::InputUnavailable);
    take(lease->finish());take(devices.disconnect(resource));
}
}

int main(int argc, char** argv)
{
    try {
        if (argc != 2) { throw std::runtime_error("Expected camera test group."); }
        if (std::string_view(argv[1]) == "lease") { camera_lease(); managed_camera(); camera_recovery_policy(); base_and_preview(); extended_shared_profile(); }
        else if (std::string_view(argv[1]) == "workflow") { workflow_capture(); }
        else { throw std::runtime_error("Unknown camera test group."); }
        return 0;
    } catch (const std::exception& failure) { std::cerr << failure.what() << '\n'; return 1; }
}
