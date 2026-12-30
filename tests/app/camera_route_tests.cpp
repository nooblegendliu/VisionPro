#include "image_source.hpp"
#include <visionpro/core/id_factory.hpp>
#include <visionpro/core/schema_id_factory.hpp>
#include <visionpro/infrastructure/camera_trigger.hpp>
#include <visionpro/infrastructure/camera_trigger_route.hpp>
#include <visionpro/infrastructure/solution_devices.hpp>
#include <visionpro/infrastructure/solution_file.hpp>
#include <visionpro/workflow/copy.hpp>
#include <algorithm>
#include <condition_variable>
#include <future>
#include <iostream>
#include <set>

namespace {
using namespace visionpro::core;
using namespace visionpro::workflow;
using namespace visionpro::infrastructure;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
void check(bool value,const char* message) { if (!value) { throw std::runtime_error(message); } }
template<class T> T take(Result<T> result) {
    if (const auto* d=std::get_if<Diagnostic>(&result)) { throw std::runtime_error(d->message); }
    return std::get<T>(std::move(result));
}
template<class T> T key(std::string_view s) { return take(SchemaIdFactory::parse<T>(s)); }

// A terminal consumer holds selected frames after the production Delivered image source.
struct Gate {
    std::mutex mutex;
    std::condition_variable changed;
    std::set<std::uint64_t> blocked{101,102};
    std::vector<std::uint64_t> seen;
    void release(std::uint64_t n) { std::lock_guard lock(mutex); blocked.erase(n); changed.notify_all(); }
};
class Consumer final : public ToolInstance {
public:
    Consumer(const ToolExecutionConfiguration& config,std::shared_ptr<Gate> gate) : ToolInstance(config),gate_(std::move(gate)) {}
private:
    Result<InvocationStart> begin(std::shared_ptr<const InvocationContext> ctx,InvocationCompletion) override {
        const auto& call=ctx->data();
        const auto& data=call.inputs.front().value;
        const auto* frame=data.as_image();
        if (!frame || !frame->frame || !frame->acquisition || !frame->acquisition->device_frame_number) {
            return Diagnostic{ErrorCode::InvalidImage,Severity::Error,{},"Missing simulated camera frame."};
        }
        const auto raw=*frame->acquisition->device_frame_number;
        std::unique_lock lock(gate_->mutex);
        gate_->seen.push_back(raw);
        if (!gate_->changed.wait_for(lock,5s,[&] { return !gate_->blocked.contains(raw); })) {
            return Diagnostic{ErrorCode::SourceTimedOut,Severity::Error,{},"Fixture failed to release its selected frame."};
        }
        const auto judgement=raw==101 ? ToolJudgement::NG : ToolJudgement::NotEvaluated;
        return InvocationStart{ToolCompletion{call.identity,ToolCompletionStatus::Succeeded,judgement,
            {{key<OutputId>("image"),data},{key<OutputId>("frame_number"),DataValue::integer(static_cast<std::int64_t>(frame->frame->sequence))}}, {}}};
    }
    std::shared_ptr<Gate> gate_;
};
struct Factory final : ToolInstanceFactory {
    std::shared_ptr<Gate> gate=std::make_shared<Gate>();
    Result<std::shared_ptr<ToolInstance>> create(const ToolExecutionConfiguration& config) override {
        return std::shared_ptr<ToolInstance>(std::make_shared<Consumer>(config,gate));
    }
};
void finished(const RunHandle& handle) {
    const auto r=take(handle.wait(RunWaitTarget::Quiescence,Clock::now()+3s));
    check(r.outcome==RunWaitOutcome::Satisfied && r.progress.status==ExecutionStatus::Succeeded,"Expected a successful physical exit.");
}
RunHandle received(const TriggerReceipt& r,const Workflow& expected,ResourceId camera,std::uint64_t raw) {
    const auto* run=std::get_if<RunHandle>(&r.submission);
    check(run && run->identity().workflow==expected.id && run->admission()==RunAdmission::Immediate,
        "Frame was queued or assigned to the wrong candidate.");
    const auto& entry=*expected.trigger;
    const auto& image=*run->request().input(entry.camera->image_input)->value.as_image();
    check(r.trigger.source==entry.source && r.frame_input==entry.frame_input && run->request().correlation()==r.correlation &&
        image.frame && image.frame->source==camera && image.frame->sequence==static_cast<std::uint64_t>(r.frame) &&
        image.acquisition && image.acquisition->serial=="SIM-001" && image.acquisition->device_frame_number==raw &&
        r.camera && r.camera->device_frame_number==raw && image.acquisition->device_ticks==r.camera->device_ticks &&
        *run->request().input(entry.frame_input)->value.as_int64()==r.frame && image.image.coordinate_frame()==entry.camera->coordinate_frame,
        "Candidate did not receive the original pulse identity, sequence, coordinates or correlation.");
    const auto bytes=image.image.copy_pixels();
    const auto pixel=std::byte{static_cast<unsigned char>(r.frame%2 ? 7 : 31)};
    check(bytes.size()==4 && std::ranges::all_of(bytes,[&](auto b){return b==pixel;}),"The candidate received different SIM-001 pixels.");
    return *run;
}
void exercise() {
    auto factory=std::make_shared<Factory>();
    const auto consumer_type=key<ToolTypeId>("test.route.consumer");
    const auto schema=key<SchemaId>("test.route.consumer");
    const ValueSemantics pixels{MeasurementUnit::Pixel,{}};
    InputDescriptor input{key<InputId>("image"), "Image", DataType::image(),true,{},{},{},pixels};
    input.binding.allowed_sources={BindingSourceKind::RunOutput};
    ToolDescriptor consumer{consumer_type, "Test frame consumer", 1, {schema,1}, {}, {input},
        {{key<OutputId>("image"),"Image",DataType::image(),pixels},
         {key<OutputId>("frame_number"),"Frame number",DataType::integer()}}};
    consumer.image_formats={{PixelDepth::UInt8,ChannelOrder::Mono},{PixelDepth::UInt8,ChannelOrder::BGR}};
    std::vector<ToolRegistration> entries{visionpro::tools::image_source_registration(), {consumer,{schema,1,1},factory}};
    const auto registry=take(ToolRegistry::create(entries));
    auto s=take(load_solution(VISIONPRO_CAMERA_DIRECTORY,registry)).solution();
    const auto resource=s.resources.front();
    auto b=take(clone_solution(s,ExternalReferencePolicy::Reject)).solution.workflows.back();
    b.name="B"; b.trigger->source=key<SchemaId>("camera.backup"); b.trigger->camera->device=resource.id;
    auto a=s.workflows.back(); a.name="A";
    a.run_policy={WorkflowRunPolicy::max_ms,true,0};
    for(auto* flow:{&a,&b}){
        const auto source=flow->nodes.back().id;
        const auto observer=take(IdFactory::generate<NodeId>());
        flow->nodes.push_back({observer,"模拟工件处理",ToolConfiguration{consumer_type,1},
            {{key<InputId>("image"),{OutputReference{flow->id,source,key<OutputId>("image"),{}}}}}});
        flow->control_links.push_back({take(IdFactory::generate<ControlLinkId>()),source,{},observer});
    }
    s.workflows={a,b};
    s.layouts.clear();
    s.camera_trigger_routes={{resource.id,{b.id,a.id}}};
    take(derive_camera_triggers(s,registry));
    check(s.camera_trigger_routes.front().workflows==std::vector{a.id,b.id},"Legacy order overrode the solution's order.");
    const auto devices=std::make_shared<SolutionDevices>();
    const auto files=take(FileResourceProvider::create(s,{}, {},{},devices));
    std::shared_ptr<WorkflowSession> session=take(WorkflowSession::create(registry,files));
    auto sim=simulated_camera(); sim->set_periodic_hardware_pulses(false);
    struct Restore { ~Restore(){ simulated_camera()->set_connected(true); simulated_camera()->set_periodic_hardware_pulses(true); } } restore;
    const auto baseline=sim->connection_counts();
    const auto active=take(session->activate(s));
    auto stream=take(CameraTriggerStream::open_route(s,resource.id,session,devices));
    check(session->workflow_enabled(a.id) && session->workflow_enabled(b.id) && sim->connection_counts().opens==baseline.opens+1,
        "Ordered candidates did not share one physical camera.");
    check(std::holds_alternative<Diagnostic>(devices->camera(resource)) &&
        std::holds_alternative<Diagnostic>(CameraTriggerStream::open_route(s,resource.id,session,devices)),"Another owner stole the active stream.");
    check(std::holds_alternative<Diagnostic>(CameraTriggerStream::open(s,a.id,take(TriggerControl::start(session,a.id)),devices)),
        "Single-workflow arming bypassed the explicit shared route.");
    auto waiting=[&] {
        auto wait=std::async(std::launch::async,[stream]{return stream->next();});
        if (!sim->wait_until_armed(Clock::now()+2s)) {
            stream->request_stop();
            throw std::runtime_error("Shared camera did not enter pulse wait.");
        }
        return wait;
    };
    auto pulse=[&](std::uint64_t raw) { auto wait=waiting(); sim->pulse(raw); return take(wait.get()); };
    auto quiet=waiting();
    check(quiet.wait_for(1150ms)==std::future_status::timeout && stream->statistics().received==0,
        "An ordinary hardware wait timeout stopped the stream or invented a frame.");
    if (!sim->wait_until_armed(Clock::now()+2s)) {
        stream->request_stop();
        throw std::runtime_error("The reader failed to resume after a pulse timeout.");
    }
    sim->pulse(101);
    const auto first=take(quiet.get()); const auto arun=received(first,a,resource.id,101);
    const auto second=pulse(102); const auto brun=received(second,b,resource.id,102);
    const auto lost=pulse(103);
    check(std::holds_alternative<RunBusy>(lost.submission) && lost.camera && lost.camera->device_frame_number==103 &&
        stream->statistics().all_busy==1,"A frame delivered while all candidates were busy was cached or hidden.");
    factory->gate->release(101); finished(arun);
    const auto stopped=take(arun.inspect()).policy_stop;
    check(stopped && stopped->reason==WorkflowStopReason::BusinessNG && session->workflow_enabled(a.id) &&
        session->workflow_enabled(b.id),"An NG frame must leave both candidates armed for the next pulse.");
    const auto back=pulse(104); finished(received(back,a,resource.id,104));
    const auto duplicate=pulse(104);
    check(std::holds_alternative<RunRejected>(duplicate.submission) && stream->statistics().duplicates==1,
        "A duplicate device frame was dispatched.");
    factory->gate->release(102); finished(brun);
    take(session->set_workflow_enabled(active,a.id,false));
    check(!session->workflow_enabled(a.id) && session->workflow_enabled(b.id),"Disabling A disabled B.");
    finished(received(pulse(105),b,resource.id,105));
    check(stream->statistics().received==6 && stream->statistics().accepted==4 && stream->statistics().rejected==2,
        "Per-frame routing counts disagree with the physical pulses.");
    take(session->set_workflow_enabled(active,a.id,true));
    finished(received(pulse(106),a,resource.id,106));
    check(sim->connection_counts().opens==baseline.opens+1 && sim->connection_counts().software_triggers==baseline.software_triggers,
        "Workflow toggles reopened the camera or sent software triggers.");
    auto blocked=waiting();
    take(session->set_workflow_enabled(active,a.id,false));
    check(session->workflow_enabled(b.id) && sim->wait_until_armed(Clock::now()+2s),
        "Disabling A stopped the shared receiver while B was still enabled.");
    take(session->set_workflow_enabled(active,b.id,false));
    check(take(stream->stop_candidates(TriggerStopMode::Drain,Clock::now()+2s))==RunWaitOutcome::Satisfied &&
        blocked.wait_for(2s)==std::future_status::ready && std::holds_alternative<Diagnostic>(blocked.get()),
        "Stopping all candidates did not wake the blocked reader and drain accepted work.");
    take(stream->close());
    check(sim->connection_counts().closes==baseline.closes && sim->connected(),"Stopping reception closed a session-owned camera.");
    check(std::holds_alternative<Diagnostic>(CameraTriggerStream::open_route(s,resource.id,session,devices)),
        "A shared receiver started with all workflows disabled.");
    take(session->set_workflow_enabled(active,a.id,true));
    take(session->set_workflow_enabled(active,b.id,true));
    stream=take(CameraTriggerStream::open_route(s,resource.id,session,devices));
    auto interrupted=waiting(); sim->set_connected(false);
    check(std::holds_alternative<Diagnostic>(interrupted.get()),"Link loss did not interrupt the shared receiver.");
    const auto sealed=stream->next();
    check(std::holds_alternative<Diagnostic>(sealed) && std::get<Diagnostic>(sealed).code==ErrorCode::SourceCancelled,
        "Link loss did not seal the shared receiver.");
    take(stream->close());
    sim->set_connected(true); sim->pulse(106);
    take(devices->connect(resource));
    check(std::holds_alternative<Diagnostic>(stream->next()),"An old route resumed after reconnect.");
    stream=take(CameraTriggerStream::open_route(s,resource.id,session,devices));
    const auto restored=pulse(101); finished(received(restored,a,resource.id,101));
    check(restored.correlation!=first.correlation && stream->statistics().received==1,"New stream reused the old frame identity or replayed a pulse.");
    take(stream->close());
    { std::lock_guard lock(factory->gate->mutex); auto actual=factory->gate->seen; std::ranges::sort(actual);
      check(actual==std::vector<std::uint64_t>{101,101,102,104,105,106},"Busy, duplicate or disconnected frames reached the consumer."); }
    // One camera, one slow workflow: one batch running, one waiting, overflow traced.
    a.run_policy={};
    s.camera_trigger_routes.clear(); s.workflows={a};
    CameraBaseSettings base; base.setup.batch_size=5; base.setup.batch_wait=200ms;
    base.setup.profile.buffer_capacity=9; // Four pending active frames and five in the waiting batch.
    auto& cfg=std::get<DeviceResource>(s.resources.front().location);
    cfg.configuration=take(camera_device_config("SIM-001",0,CameraAcquisitionSettings{CameraMode::Hardware,1s},CameraConnectionSettings{},base));
    auto publish=[&] {
        auto provider=take(FileResourceProvider::create(s,{},{},{},devices));
        take(session->publish(*session->inspect().active,s,provider));
    };
    publish();
    auto single=[&] {return take(CameraTriggerStream::open(s,a.id,take(TriggerControl::start(session,a.id)),devices));};
    stream=single();
    auto next_async=[&]{return std::async(std::launch::async,[stream]{return stream->next();});};
    auto send=[&](std::uint64_t n) {
        check(sim->wait_until_armed(Clock::now()+2s),"Batch reader did not arm.");
        sim->pulse(n);
        check(sim->wait_until_armed(Clock::now()+2s),"Batch reader did not acquire the pulse.");
    };
    { std::lock_guard lock(factory->gate->mutex); factory->gate->blocked.insert(201); }
    auto first_batch=next_async();
    send(201); send(202); send(203);
    check(first_batch.wait_for(0ms)==std::future_status::timeout,"Dispatched before reaching count or timeout.");
    send(204); send(205);
    auto first_run=received(take(first_batch.get()),a,resource.id,201);
    auto second_batch_frame=next_async();
    for (auto n=206;n<=212;++n) send(n);
    check(second_batch_frame.wait_for(0ms)==std::future_status::timeout &&
        stream->statistics().rejected==2 && stream->statistics().skipped_batches.size()==1 &&
        stream->statistics().capacity_hits==2 && stream->statistics().last_capacity_frame==212 &&
        stream->statistics().buffer_peak==9 && stream->statistics().reached_capacity==1 &&
        stream->statistics().last_full_frame==210,
        "Sequential admission or one-waiting-batch capacity was violated.");
    factory->gate->release(201); finished(first_run);
    finished(received(take(second_batch_frame.get()),a,resource.id,202));
    for (auto n=203;n<=210;++n) finished(received(take(stream->next()),a,resource.id,n));
    auto partial=next_async();
    send(213); send(214); send(215);
    finished(received(take(partial.get()),a,resource.id,213));
    finished(received(take(stream->next()),a,resource.id,214));
    finished(received(take(stream->next()),a,resource.id,215));
    auto interrupted_batch=next_async();
    send(216); send(217); sim->set_connected(false);
    check(std::holds_alternative<Diagnostic>(interrupted_batch.get()),"Disconnected partial batch was delivered.");
    take(stream->close());
    check(stream->statistics().accepted==13 && stream->statistics().rejected==4,"Did not trace discarded partial batch.");
    sim->set_connected(true); take(devices->connect(s.resources.front()));

    stream=single();
    auto complete=next_async();
    send(301); send(302); send(303);
    check(complete.wait_for(0ms)==std::future_status::timeout,"A reconnect combined three new frames with two discarded ones.");
    send(304); send(305);
    finished(received(take(complete.get()),a,resource.id,301));
    for (auto n=302;n<=305;++n) finished(received(take(stream->next()),a,resource.id,n));
    auto broken=next_async();
    send(306); send(307); sim->set_connected(false);
    check(std::holds_alternative<Diagnostic>(broken.get()),"The second broken connection delivered an unfinished batch.");
    take(stream->close());
    sim->set_connected(true); take(devices->connect(s.resources.front()));
    stream=single();
    auto reduced=next_async();
    send(311); send(312); send(313);
    check(reduced.wait_for(0ms)==std::future_status::timeout,"The old deadline sealed a batch on the new connection.");
    finished(received(take(reduced.get()),a,resource.id,311));
    finished(received(take(stream->next()),a,resource.id,312));
    finished(received(take(stream->next()),a,resource.id,313));
    auto empty=next_async();
    check(empty.wait_for(250ms)==std::future_status::timeout && stream->statistics().accepted==3 &&
        stream->statistics().received==3,"A zero-frame batch ran after the partial batch timed out.");
    const auto installed=*session->inspect().active;
    send(314); send(315);
    take(session->set_workflow_enabled(installed,a.id,false));
    take(session->set_workflow_enabled(installed,a.id,true));
    send(316); send(317); send(318);
    check(empty.wait_for(0ms)==std::future_status::timeout && stream->statistics().rejected==2,
        "A disabled workflow replayed its pre-disable partial batch.");
    send(319); send(320);
    finished(received(take(empty.get()),a,resource.id,316));
    for (auto n=317;n<=320;++n) finished(received(take(stream->next()),a,resource.id,n));
    auto stopping=next_async();
    stream->request_stop();
    check(std::holds_alternative<Diagnostic>(stopping.get()),"An empty batch could not be cancelled.");
    take(stream->close());

    // Shared burst, no saved route. All five frames arrived while a candidate
    // was available. Dispatching the first two must not discard the other three.
    s.workflows={a,b};
    take(derive_camera_triggers(s,registry));
    check(s.camera_trigger_routes.size()==1 && s.camera_trigger_routes.front().workflows==std::vector{a.id,b.id},
        "Missing legacy order prevented automatic routing.");
    publish();
    stream=take(CameraTriggerStream::open_route(s,resource.id,session,devices));
    { std::lock_guard lock(factory->gate->mutex); factory->gate->blocked.insert(401); factory->gate->blocked.insert(402); }
    auto routed=next_async();
    for (auto n=401;n<=405;++n) send(n);
    const auto first_receipt=take(routed.get());
    // Republishing replaces the route but retains the same physical camera.
    const auto first_sequence=static_cast<std::uint64_t>(first_receipt.frame);
    auto r1=received(first_receipt,a,resource.id,401);
    auto r2=received(take(stream->next()),b,resource.id,402);
    auto held=next_async();
    send(406); send(407);
    const auto blocked_stats=stream->statistics();
    check(held.wait_for(30ms)==std::future_status::timeout && blocked_stats.ready==3 &&
        blocked_stats.collecting==0 && blocked_stats.received==7 && blocked_stats.accepted==2 &&
        blocked_stats.rejected==2 && blocked_stats.all_busy==2 && blocked_stats.missing==0 &&
        blocked_stats.skipped_batches.size()==1 && blocked_stats.skipped_batches.front().first==first_sequence+5 &&
        blocked_stats.skipped_batches.front().last==first_sequence+6,
        "A shared burst lost accepted frames or buffered fresh all-busy pulses.");
    factory->gate->release(402); finished(r2);
    finished(received(take(held.get()),b,resource.id,403));
    for (auto n=404;n<=405;++n) finished(received(take(stream->next()),b,resource.id,n));
    factory->gate->release(401); finished(r1);

    // A batch closed by its first-frame timeout obeys the same rule.
    { std::lock_guard lock(factory->gate->mutex); factory->gate->blocked.insert({408,409}); }
    auto timed=next_async();
    send(408); send(409); send(410);
    check(timed.wait_for(20ms)==std::future_status::timeout,"An incomplete burst ignored its deadline.");
    auto early=received(take(timed.get()),a,resource.id,408);
    auto late=received(take(stream->next()),b,resource.id,409);
    auto last=next_async();
    send(411);
    check(last.wait_for(30ms)==std::future_status::timeout && stream->statistics().all_busy==3 &&
        stream->statistics().ready==1 && stream->statistics().collecting==0,
        "A timed burst was dropped or included a later all-busy pulse.");
    factory->gate->release(408); finished(early);
    finished(received(take(last.get()),a,resource.id,410));
    factory->gate->release(409); finished(late);

    auto shared=next_async();
    send(412); send(413);
    const auto published=*session->inspect().active;
    take(session->set_workflow_enabled(published,a.id,false));
    take(session->set_workflow_enabled(published,a.id,true));
    send(414); send(415); send(416);
    finished(received(take(shared.get()),b,resource.id,412));
    finished(received(take(stream->next()),b,resource.id,413));
    for (auto n=414;n<=416;++n) finished(received(take(stream->next()),a,resource.id,n));
    check(stream->statistics().received==16 && stream->statistics().accepted==13 &&
        stream->statistics().rejected==3 && stream->statistics().missing==0,
        "Per-pulse accounting changed across an enable cycle.");

    // Work admitted outside this stream occupies the very same scheduler slots.
    // Block both candidates before the next burst starts.
    const auto occupy=[&](const Workflow& target,const RunHandle& prior) {
        const auto& trigger=*target.trigger;
        const std::vector inputs{RunInput{trigger.frame_input,prior.request().input(trigger.frame_input)->value},
            RunInput{trigger.camera->image_input,prior.request().input(trigger.camera->image_input)->value}};
        auto request=take(RunRequest::create(published,WorkflowTarget{target.id},inputs,
            {TriggerKind::Manual,key<SchemaId>("test.external")}));
        return std::get<RunHandle>(session->submit(request));
    };
    { std::lock_guard lock(factory->gate->mutex); factory->gate->blocked.insert({101,102,418,419}); }
    const auto external_a=occupy(a,arun), external_b=occupy(b,brun);
    auto fresh=next_async();
    send(417);
    const auto missed=stream->statistics();
    factory->gate->release(101); factory->gate->release(102);
    finished(external_a); finished(external_b);
    check(missed.all_busy==4 && !missed.collecting,"External work failed to block a new shared pulse.");
    for (auto n=418;n<=422;++n) send(n);
    auto older=received(take(fresh.get()),a,resource.id,418);
    auto newer=received(take(stream->next()),b,resource.id,419);
    auto retained=next_async();
    take(session->set_workflow_enabled(published,a.id,false));
    factory->gate->release(418);
    check(take(older.wait(RunWaitTarget::Quiescence,Clock::now()+2s)).outcome==RunWaitOutcome::Satisfied,
        "Disabled candidate did not exit.");
    take(session->set_workflow_enabled(published,a.id,true));
    check(retained.wait_for(30ms)==std::future_status::timeout,
        "A re-enabled candidate reclaimed a buffered frame from its old generation.");
    factory->gate->release(419); finished(newer);
    finished(received(take(retained.get()),b,resource.id,420));
    for (auto n=421;n<=422;++n) finished(received(take(stream->next()),b,resource.id,n));

    // Stop and disconnect also wake the reader when it is waiting for an
    // idle slot rather than waiting for the next physical frame.
    for (const bool disconnect : {false,true}) {
        if (disconnect) stream=take(CameraTriggerStream::open_route(s,resource.id,session,devices));
        const unsigned start=disconnect ? 428 : 423;
        { std::lock_guard lock(factory->gate->mutex); factory->gate->blocked.insert({start,start+1}); }
        auto pending=next_async();
        for (auto n=start;n<start+5;++n) send(n);
        auto left=received(take(pending.get()),a,resource.id,start);
        auto right=received(take(stream->next()),b,resource.id,start+1);
        auto waiting_for_slot=next_async();
        check(waiting_for_slot.wait_for(30ms)==std::future_status::timeout,"The full batch did not wait for a receiver.");
        if (disconnect) sim->set_connected(false);
        else stream->request_stop();
        check(waiting_for_slot.wait_for(2s)==std::future_status::ready &&
            std::holds_alternative<Diagnostic>(waiting_for_slot.get()),"Stopped route admitted a buffered pulse.");
        factory->gate->release(start); factory->gate->release(start+1);
        finished(left); finished(right);
        take(stream->close());
        const auto stats=stream->statistics();
        check(stats.accepted==(disconnect ? 2u : 20u) && stats.rejected==(disconnect ? 3u : 7u) &&
            !stats.ready && !stats.collecting && stats.received==stats.accepted+stats.rejected,
            "Stopping a shared batch hid or replayed waiting frames.");
    }
    take(session->close());
}
}
int main() {
    try { exercise(); } catch(const std::exception& e) { std::cerr<<e.what()<<'\n'; return 1; } return 0;
}
