#include <visionpro/infrastructure/camera.hpp>
#include "camera_profile_codec.hpp"
#include <visionpro/infrastructure/mvs_camera.hpp>

#include <visionpro/core/schema_id_factory.hpp>
#include <visionpro/core/text.hpp>

#include <algorithm>
#include <array>
#include <climits>
#include <condition_variable>
#include <cmath>
#include <limits>
#include <mutex>
#include <set>
#include <thread>
#include <atomic>

namespace visionpro::infrastructure {
namespace {
using namespace core;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;
constexpr std::string_view simulator_id = "visionpro.camera.simulated";
constexpr std::string_view mvs_id = "visionpro.camera.mvs";

template<SchemaIdentity Id> Id key(std::string_view name)
{ return std::get<Id>(SchemaIdFactory::parse<Id>(name)); }

Diagnostic error(ErrorCode code, std::string message)
{ return {code, Severity::Error, {}, std::move(message)}; }

Diagnostic simulated_error(std::int64_t native_code)
{
    ErrorCode code = ErrorCode::ExecutionBoundaryFailure;
    ExternalCodeMapping mapping = ExternalCodeMapping::Mapped;
    std::string message;
    switch (native_code) {
    case 1001: code = ErrorCode::ResourceNotFound; message = "Simulated camera is disconnected."; break;
    case 1002: code = ErrorCode::SourceTimedOut; message = "Timed out waiting for a simulated camera frame."; break;
    case 1003: code = ErrorCode::SourceCancelled; message = "Simulated camera capture was cancelled."; break;
    default: mapping = ExternalCodeMapping::Unmapped; message = "Unrecognized status from the simulated camera."; break;
    }
    return {code, Severity::Error, {}, std::move(message),
        ExternalDiagnostic{key<SchemaId>(simulator_id), "capture", ExternalStatusDomain::Call,
            native_code, mapping, {}, {}, "1"}};
}

const DataType& config_type()
{
    static const auto type = std::get<DataType>(DataType::record(key<SchemaId>("visionpro.camera.device"), 1,
        {{key<FieldId>("serial"), DataType::string()}}));
    return type;
}

const DataType& strobe_config_type()
{
    static const auto type = std::get<DataType>(DataType::record(key<SchemaId>("visionpro.camera.device"), 2,
        {{key<FieldId>("serial"), DataType::string()}, {key<FieldId>("strobe_channels"), DataType::integer()}}));
    return type;
}

constexpr std::pair<CameraMode, std::string_view> capture_modes[] = {
    {CameraMode::Single, "Single"}, {CameraMode::Continuous, "Continuous"},
    {CameraMode::Software, "Software"}, {CameraMode::Hardware, "Hardware"}
};

const DataType& capture_mode_type()
{
    static const auto type = [] {
        std::vector<EnumMember> members;
        for (const auto& entry : capture_modes) { members.push_back({key<EnumMemberId>(entry.second), std::string(entry.second)}); }
        return std::get<DataType>(DataType::enumeration(key<SchemaId>("visionpro.camera.device.mode"), 1, members));
    }();
    return type;
}

const DataType& acquisition_config_type()
{
    static const auto type = std::get<DataType>(DataType::record(key<SchemaId>("visionpro.camera.device"), 3,
        {{key<FieldId>("serial"), DataType::string()}, {key<FieldId>("strobe_channels"), DataType::integer()},
         {key<FieldId>("mode"), capture_mode_type()}, {key<FieldId>("timeout_ms"), DataType::integer()}}));
    return type;
}

const DataType& managed_config_type()
{
    static const auto type = [] {
        auto fields = acquisition_config_type().fields();
        fields.insert(fields.end(), {{key<FieldId>("use_device_acquisition"), DataType::boolean()},
            {key<FieldId>("enabled"), DataType::boolean()}, {key<FieldId>("auto_reconnect"), DataType::boolean()},
            {key<FieldId>("reconnect_timeout_ms"), DataType::integer()}});
        return std::get<DataType>(DataType::record(key<SchemaId>("visionpro.camera.device"), 4, fields));
    }();
    return type;
}

bool valid_serial(std::string_view serial)
{ return !serial.empty() && serial.find('\0') == std::string_view::npos && is_valid_utf8(serial); }

constexpr std::array<std::string_view,4> control_modes{"Current","Fixed","Once","Continuous"};
const DataType& control_mode_type()
{
    static const auto type=[] {
        std::vector<EnumMember> members;
        for (auto mode:control_modes) { members.push_back({key<EnumMemberId>(mode),std::string(mode)}); }
        return std::get<DataType>(DataType::enumeration(key<SchemaId>("visionpro.camera.control.mode"),1,members));
    }();
    return type;
}
const DataType& base_config_type()
{
    static const auto type = [] {
        auto fields = managed_config_type().fields();
        fields.insert(fields.end(), {{key<FieldId>("managed"), DataType::boolean()}, {key<FieldId>("exposure_mode"), control_mode_type()},
            {key<FieldId>("exposure_us"), DataType::optional(DataType::real())}, {key<FieldId>("gain_mode"), control_mode_type()},
            {key<FieldId>("gain"), DataType::optional(DataType::real())}, {key<FieldId>("trigger_line"), DataType::optional(DataType::string())}});
        return std::get<DataType>(DataType::record(key<SchemaId>("visionpro.camera.device"), 5, fields));
    }();
    return type;
}
const DataType& setup_config_type()
{
    static const auto type=[] {
        auto fields=base_config_type().fields();
        for (const auto* name : {"width","height"})
            fields.push_back({key<FieldId>(name),DataType::optional(DataType::integer())});
        fields.push_back({key<FieldId>("pixel_format"),DataType::optional(DataType::string())});
        for (const auto* name : {"frame_rate","trigger_delay_us"})
            fields.push_back({key<FieldId>(name),DataType::optional(DataType::real())});
        fields.push_back({key<FieldId>("batch_size"),DataType::integer()});
        fields.push_back({key<FieldId>("batch_wait_ms"),DataType::integer()});
        fields.push_back({key<FieldId>("load_user_set"),DataType::boolean()});
        return std::get<DataType>(DataType::record(key<SchemaId>("visionpro.camera.device"),6,fields));
    }();
    return type;
}
const DataType& extended_config_type()
{
    static const auto type=[] {
        auto fields=setup_config_type().fields();
        fields.push_back({key<FieldId>("profile"),camera_profile_type()});
        return std::get<DataType>(DataType::record(key<SchemaId>("visionpro.camera.device"),7,fields));
    }();
    return type;
}
Result<std::monostate> validate_base(const CameraBaseSettings& base,bool check_role=true)
{
    for (auto* c : {&base.exposure, &base.gain}) {
        if (static_cast<unsigned>(c->mode) >= control_modes.size() || (c->mode == CameraControlMode::Fixed) != c->value.has_value() ||
            (c->value && (!std::isfinite(*c->value) || (c == &base.exposure && *c->value <= 0)))) {
            return error(ErrorCode::ConstraintViolation, "固定曝光需要正数，固定增益需要有限数值，其他模式不携带固定值。");
        }
    }
    const auto& setup=base.setup;
    if (setup.width.value_or(1)<=0 || setup.height.value_or(1)<=0 || setup.batch_size<1 ||
        setup.batch_wait<1ms || setup.batch_wait>60s || (setup.frame_rate && (!std::isfinite(*setup.frame_rate) || *setup.frame_rate<=0)) ||
        (setup.trigger_delay_us && (!std::isfinite(*setup.trigger_delay_us) || *setup.trigger_delay_us<0)) ||
        (setup.pixel_format && *setup.pixel_format!="Mono8" && *setup.pixel_format!="RGB8Packed" && *setup.pixel_format!="BGR8Packed" && *setup.pixel_format!="BayerRG8" && *setup.pixel_format!="BayerBG8" && *setup.pixel_format!="BayerGR8" && *setup.pixel_format!="BayerGB8"))
        return error(ErrorCode::ConstraintViolation,"相机尺寸、像素格式、帧率、触发延迟或条件触发配置无效。");
    const auto& profile=setup.profile;
    if(check_role && profile.locator.role==CameraAccessRole::MulticastMonitor){
        const auto writes=camera_monitor_writes(base);
        if(!writes.empty())return error(ErrorCode::ConstraintViolation,"组播监听者不能写入相机参数："+writes.front());
    }
    std::optional<double> lower,upper;
    for(const auto& property:profile.settings) {
        if(property.key=="AutoGainLowerLimit" || property.key=="AutoGainUpperLimit"){
            const auto* value=std::get_if<double>(&property.value);
            if(!value || base.gain.mode!=CameraControlMode::Continuous)return error(ErrorCode::ConstraintViolation,"增益上下限需要连续自动增益模式。");
            (property.key=="AutoGainLowerLimit" ? lower : upper)=*value;
        }
    }
    if(lower && upper && *lower>*upper)return error(ErrorCode::ConstraintViolation,"连续增益下限不能高于上限。");
    if (base.trigger_line && (!valid_serial(*base.trigger_line) || base.trigger_line->size() > 64)) {
        return error(ErrorCode::ConstraintViolation, "硬触发线名称无效。");
    }
    return std::monostate{};
}

using Endpoint = std::pair<std::string, std::string>;
struct Reservations {
    std::mutex mutex;
    std::set<Endpoint> active;
};

Reservations& reservations()
{
    static Reservations table;
    return table;
}
} // namespace

std::vector<std::string> camera_monitor_writes(const CameraBaseSettings& base)
{
    std::vector<std::string> items;
    if(base.exposure.mode!=CameraControlMode::Current)items.emplace_back("曝光");
    if(base.gain.mode!=CameraControlMode::Current)items.emplace_back("增益");
    if(base.trigger_line)items.emplace_back("硬触发输入线");
    if(base.setup.width)items.emplace_back("图像宽度");
    if(base.setup.height)items.emplace_back("图像高度");
    if(base.setup.pixel_format)items.emplace_back("像素格式");
    if(base.setup.frame_rate)items.emplace_back("目标帧率");
    if(base.setup.trigger_delay_us)items.emplace_back("触发延迟");
    if(base.setup.load_user_set)items.emplace_back("加载机内用户集");
    for(const auto& setting:base.setup.profile.settings)items.push_back(setting.key);
    return items;
}

Result<std::monostate> CameraDevice::start_stream(CameraMode)
{ return error(ErrorCode::MissingCapability,"设备未提供独立采集控制。"); }
Result<std::monostate> CameraDevice::pulse_output()
{ return error(ErrorCode::MissingCapability,"设备未提供软件 IO 输出。"); }
Result<std::monostate> CameraDevice::user_set(bool)
{ return error(ErrorCode::MissingCapability,"此设备未提供用户集 1。"); }

struct SimulatedCamera::State {
    std::mutex capture_mutex;
    std::mutex mutex;
    std::condition_variable_any changed;
    std::uint64_t sequence{};
    std::uint64_t generation{};
    std::uint64_t acquisition_failures{};
    bool connected{true};
    bool opened{}, valid{}, acquiring{};
    std::uint64_t output_pulses{};
    std::chrono::milliseconds connect_latency{};
    bool connecting{};
    ConnectionCounts counts;
    CameraBaseSettings base;
    CameraSetup hardware;
    std::string trigger_source{"Line0"};
    std::optional<std::string> loaded_line;
    struct UserSet {
        CameraSetup hardware;
        double exposure{1000},gain{};
        bool continuous_exposure{},continuous_gain{};
        std::string trigger_source{"Line0"};
    } user_set;
    std::uint64_t stream_frames{};
    Clock::time_point previous_frame_time{};
    double exposure{1000.0}, gain{};
    bool continuous_exposure{}, continuous_gain{};
    std::uint64_t exposure_once_commands{}, gain_once_commands{};
    Observation observation;
    bool periodic{true};
    bool waiting{};
    bool pulse{};
    std::optional<std::uint64_t> pulse_number;
    std::optional<std::int64_t> failure;
    std::optional<std::int64_t> finish_failure;
    std::optional<std::int64_t> restore_failure;
    // The next capture overwrites this SDK-owned buffer in place.
    std::vector<std::byte> buffer;
};

SimulatedCamera::SimulatedCamera(bool line_scan) : state_(std::make_unique<State>()),line_scan_(line_scan) {}
SimulatedCamera::~SimulatedCamera() = default;

void SimulatedCamera::set_connected(bool connected)
{
    std::lock_guard lock(state_->mutex);
    if (connected != state_->connected) {
        if (connected) { state_->acquisition_failures = 0; }
        state_->connected = connected;
        if (!connected) { state_->valid = state_->acquiring = false; }
        ++state_->generation;
        state_->pulse = false;
        state_->changed.notify_all();
    }
}

void SimulatedCamera::set_periodic_hardware_pulses(bool enabled)
{
    std::lock_guard lock(state_->mutex);
    state_->periodic = enabled;
    state_->changed.notify_all();
}

void SimulatedCamera::pulse(std::optional<std::uint64_t> device_frame_number)
{
    std::lock_guard lock(state_->mutex);
    if (state_->connected && state_->waiting && !state_->pulse) {
        state_->pulse_number = device_frame_number;
        state_->pulse = true;
        state_->changed.notify_all();
    }
}

bool SimulatedCamera::wait_until_armed(Clock::time_point deadline)
{
    std::unique_lock lock(state_->mutex);
    return state_->changed.wait_until(lock, deadline, [&] { return state_->waiting && !state_->pulse; });
}

void SimulatedCamera::fail_next(std::int64_t native_code)
{
    std::lock_guard lock(state_->mutex);
    state_->failure = native_code;
    state_->changed.notify_all();
}

void SimulatedCamera::fail_next_finish(std::int64_t native_code)
{
    std::lock_guard lock(state_->mutex);
    state_->finish_failure = native_code;
}
void SimulatedCamera::fail_next_restore(std::int64_t native_code)
{
    std::lock_guard lock(state_->mutex);
    state_->restore_failure=native_code;
}
bool SimulatedCamera::acquiring() const {const std::lock_guard lock(state_->mutex);return state_->acquiring;}
Result<std::monostate> SimulatedCamera::start_stream(CameraMode) {
    std::lock_guard lock(state_->mutex);
    if(!state_->valid)return simulated_error(1001);
    state_->acquiring=true;
    return std::monostate{};
}
Result<std::monostate> SimulatedCamera::pulse_output(){
    std::lock_guard lock(state_->mutex);
    if(!state_->valid)return simulated_error(1001);
    if(state_->base.setup.profile.locator.role==CameraAccessRole::MulticastMonitor)
        return error(ErrorCode::InputUnavailable,"监听角色不能控制相机输出。");
    const auto& settings=state_->base.setup.profile.settings;
    auto source=std::ranges::find(settings,"LineSource",&CameraFeatureSetting::key);
    if(source==settings.end() || source->value!=CameraFeatureValue{std::string("SoftwareTrigger")})
        return error(ErrorCode::InvalidState,"请先选择软件触发的输出线。");
    ++state_->output_pulses;return std::monostate{};
}
Result<std::monostate> SimulatedCamera::stop_stream()
{
    std::lock_guard lock(state_->mutex);
    state_->acquiring=false;
    state_->stream_frames=0;
    if (auto f=std::exchange(state_->restore_failure,{})) {
        auto e=simulated_error(*f); e.external->operation="restore_controls"; return e;
    }
    return std::monostate{};
}
SimulatedCamera::Observation SimulatedCamera::observation() const
{
    std::lock_guard lock(state_->mutex); return state_->observation;
}

Result<std::monostate> SimulatedCamera::finish()
{
    close();
    std::lock_guard lock(state_->mutex);
    if (const auto failure = std::exchange(state_->finish_failure, {})) {
        auto diagnostic = simulated_error(*failure);
        diagnostic.external->operation = "close";
        return diagnostic;
    }
    return std::monostate{};
}

void SimulatedCamera::close() noexcept
{
    std::lock_guard lock(state_->mutex);
    state_->acquiring=false;
    if (state_->opened) { ++state_->counts.closes; }
    state_->opened = state_->valid = false;
    ++state_->generation;
    state_->pulse = false;
    state_->changed.notify_all();
}

Result<std::monostate> SimulatedCamera::connect()
{
    std::unique_lock lock(state_->mutex);
    if (!state_->valid && state_->connect_latency > 0ms) {
        state_->connecting = true;
        state_->changed.notify_all();
        state_->changed.wait_for(lock, state_->connect_latency, [] { return false; });
        state_->connecting = false;
    }
    if (!state_->connected) { return simulated_error(1001); }
    if (!state_->valid) {
        if (state_->opened) { ++state_->counts.closes; }
        ++state_->counts.opens;
        state_->opened = state_->valid = true;
        state_->base = {};
        state_->loaded_line.reset(); state_->stream_frames=0;
    }
    return std::monostate{};
}

void SimulatedCamera::set_connect_latency(std::chrono::milliseconds latency)
{
    std::lock_guard lock(state_->mutex);
    state_->connect_latency = latency;
}

bool SimulatedCamera::wait_until_connecting(Clock::time_point deadline)
{
    std::unique_lock lock(state_->mutex);
    return state_->changed.wait_until(lock, deadline, [&] { return state_->connecting; });
}

bool SimulatedCamera::connected() const
{
    const std::lock_guard lock(state_->mutex);
    return state_->valid;
}

SimulatedCamera::ConnectionCounts SimulatedCamera::connection_counts() const
{
    const std::lock_guard lock(state_->mutex);
    return state_->counts;
}
namespace {
CameraCapabilities simulated_capabilities(const CameraBaseSettings& base,bool line_scan)
{
    CameraCapabilities caps{{10.0,1000000.0,"µs",true,true},{-12.0,48.0,"dB",true,true},{"Line0","Line1","Line2"},true,
        CameraAxis{1,4096,1},CameraAxis{1,4096,1},{"Mono8","RGB8Packed","BGR8Packed","BayerRG8","BayerBG8","BayerGR8","BayerGB8"},{1,1000,"Hz"},{0,1000000,"µs"},true,true};
    caps.role=base.setup.profile.locator.role;
    caps.features=simulated_camera_features();caps.multicast=true;caps.software_output=!line_scan;
    std::erase_if(caps.features,[&](const CameraFeature& f){
        const bool line=f.key=="AcquisitionLineRate"||f.key=="ResultingLineRate";
        const bool smart=f.key.starts_with("Light")||f.key=="LineSource"||f.key=="LineInverter"||f.key=="ActiveHigh";
        return (!line_scan && line)||(line_scan && smart);
    });
    for(auto& f:caps.features){
        auto saved=std::ranges::find(base.setup.profile.settings,f.key,&CameraFeatureSetting::key);
        if(saved!=base.setup.profile.settings.end())f.current=saved->value;
        if(base.setup.profile.locator.role==CameraAccessRole::MulticastMonitor)f.writable=false;
    }
    // Base parameters are edited on the acquisition form and can also be bookmarked.
    caps.features.push_back({"Width","图像宽度","px",double(base.setup.width.value_or(2)),false});
    caps.features.push_back({"Height","图像高度","px",double(base.setup.height.value_or(2)),false});
    caps.features.push_back({"PixelFormat","像素格式","",base.setup.pixel_format.value_or("Mono8"),false});
    caps.features.push_back({"Gain","增益","dB",base.gain.value.value_or(1),false});
    caps.features.push_back({"ExposureTime","曝光","µs",base.exposure.value.value_or(1000),false});
    if(base.setup.profile.locator.role==CameraAccessRole::MulticastMonitor){caps.user_set_load=caps.user_set_save=caps.software_output=false;}
    if(line_scan){
        auto target=std::ranges::find(caps.features,"AcquisitionLineRate",&CameraFeature::key);
        auto actual=std::ranges::find(caps.features,"ResultingLineRate",&CameraFeature::key);
        actual->current=target->current;
    }
    return caps;
}
}
CameraCapabilities SimulatedCamera::capabilities() const
{
    std::lock_guard lock(state_->mutex);return simulated_capabilities(state_->base,line_scan_);
}
CameraCurrentSettings SimulatedCamera::current_settings() const
{
    std::lock_guard lock(state_->mutex);
    const auto& s=state_->hardware;
    return {state_->exposure,state_->gain,s.frame_rate.value_or(100),s.trigger_delay_us.value_or(0),
        s.width.value_or(2),s.height.value_or(2),s.pixel_format.value_or("Mono8")};
}
Result<std::monostate> SimulatedCamera::user_set(bool save)
{
    std::lock_guard lock(state_->mutex);
    if (!state_->valid) return simulated_error(1001);
    if(state_->base.setup.profile.locator.role==CameraAccessRole::MulticastMonitor)return error(ErrorCode::InputUnavailable,"监听角色不能保存或加载用户集。");
    if (save) {
        state_->user_set={state_->hardware,state_->exposure,state_->gain,state_->continuous_exposure,state_->continuous_gain,state_->trigger_source};
    } else {
        state_->exposure=state_->user_set.exposure; state_->gain=state_->user_set.gain;
        state_->continuous_exposure=state_->user_set.continuous_exposure;
        state_->continuous_gain=state_->user_set.continuous_gain;
        state_->hardware=state_->user_set.hardware;
        state_->trigger_source=state_->user_set.trigger_source;
        state_->loaded_line=state_->trigger_source.starts_with("Line") ? std::optional{state_->trigger_source} : std::nullopt;
        state_->base={};
    }
    return std::monostate{};
}

Result<std::monostate> SimulatedCamera::apply_base(const CameraBaseSettings& base)
{
    const std::lock_guard lock(state_->mutex);
    if (!state_->valid) { return simulated_error(1001); }
    auto valid = validate_base(base);
    if (std::holds_alternative<Diagnostic>(valid)) { return valid; }
    auto caps = simulated_capabilities(CameraBaseSettings{},line_scan_);
    const auto& profile=base.setup.profile;
    for(const auto& setting:profile.settings){
        auto feature=std::ranges::find(caps.features,setting.key,&CameraFeature::key);
        if(feature==caps.features.end()||!feature->writable||feature->current.index()!=setting.value.index())
            return error(ErrorCode::MissingCapability,"属性不可写或类型不匹配："+setting.key);
        if(auto v=std::get_if<double>(&setting.value);v && ((feature->minimum && *v<*feature->minimum)||(feature->maximum && *v>*feature->maximum)))
            return error(ErrorCode::ConstraintViolation,"属性数值超出设备范围："+setting.key);
        if(auto v=std::get_if<std::string>(&setting.value);v && std::ranges::find(feature->choices,*v)==feature->choices.end())
            return error(ErrorCode::ConstraintViolation,"设备不支持该选项："+setting.key);
    }
    const auto outside = [](const CameraControlSetting& val, const CameraControlCapability& cap) {
        return val.value && (*val.value < *cap.minimum || *val.value > *cap.maximum);
    };
    if (outside(base.exposure, caps.exposure) || outside(base.gain, caps.gain) ||
        (base.trigger_line && std::ranges::find(caps.trigger_lines,*base.trigger_line) == caps.trigger_lines.end())) {
        return error(ErrorCode::ConstraintViolation, "模拟相机不支持指定的值或触发线。");
    }
    const auto apply = [&](const CameraControlSetting& selected, const CameraControlSetting& previous, double& value,
        bool& continuous,std::uint64_t& once,double automatic) {
        if (selected==previous || selected.mode==CameraControlMode::Current) { return; }
        continuous=selected.mode==CameraControlMode::Continuous;
        if (selected.mode == CameraControlMode::Fixed) { value = *selected.value; }
        else { value=automatic; if (selected.mode==CameraControlMode::Once) { ++once; } }
    };
    apply(base.exposure,state_->base.exposure,state_->exposure,state_->continuous_exposure,state_->exposure_once_commands,1200.0+state_->sequence%100);
    apply(base.gain,state_->base.gain,state_->gain,state_->continuous_gain,state_->gain_once_commands,1.0);
    auto& h=state_->hardware;
    const auto& s=base.setup;
    if (s.width.value_or(1)>4096 || s.height.value_or(1)>4096 || s.frame_rate.value_or(100)>1000 ||
        s.frame_rate.value_or(100)<1 || s.trigger_delay_us.value_or(0)>1000000)
        return error(ErrorCode::ConstraintViolation,"参数超出模拟相机能力。");
    if (s.width) h.width=s.width;
    if (s.height) h.height=s.height;
    if (s.pixel_format) h.pixel_format=s.pixel_format;
    if (s.frame_rate) h.frame_rate=s.frame_rate;
    if (s.trigger_delay_us) h.trigger_delay_us=s.trigger_delay_us;
    state_->base = base;
    return std::monostate{};
}

Result<CameraFrame> SimulatedCamera::capture(const CameraCaptureRequest& request, std::stop_token stop)
{
    if (request.strobe_channels > 3) { return error(ErrorCode::ConstraintViolation, "Simulated strobe mapping supports up to three channels."); }
    std::unique_lock capture_lock(state_->capture_mutex, std::try_to_lock);
    if (!capture_lock) { return error(ErrorCode::InputUnavailable, "Simulated camera already has a pending capture."); }
    std::unique_lock lock(state_->mutex);
    const auto capture_failure = [&](std::int64_t code) {
        if (code != 1003 && state_->acquisition_failures != UINT64_MAX) { ++state_->acquisition_failures; }
        return simulated_error(code);
    };
    if (!state_->connected || !state_->valid) { return capture_failure(1001); }
    if(state_->base.setup.profile.locator.role==CameraAccessRole::MulticastMonitor &&
       (request.mode==CameraMode::Software||request.controls.exposure_us||request.controls.gain))return error(ErrorCode::InputUnavailable,"监听角色不能触发或写参数。");
    state_->acquiring=true;
    if (request.mode==CameraMode::Software) state_->trigger_source="Software";
    if (request.mode==CameraMode::Hardware) state_->trigger_source=state_->base.trigger_line.value_or(
        state_->base.setup.load_user_set ? state_->loaded_line.value_or("Line0") : "Line0");
    const auto generation = state_->generation;
    const auto start = Clock::now();
    const auto deadline = start + request.timeout;
    std::optional<std::uint64_t> device_frame_number;
    // Single/software capture is immediate. The simulated continuous clock
    // and periodic hardware pulse each produce one frame after 10 ms.
    if (request.mode == CameraMode::Continuous || request.mode == CameraMode::Hardware) {
        state_->waiting = request.mode == CameraMode::Hardware;
        state_->changed.notify_all();
        while (!stop.stop_requested() && !state_->failure && generation == state_->generation && !state_->pulse) {
            const bool timed = request.mode == CameraMode::Continuous || state_->periodic;
            const auto interval=std::chrono::microseconds(std::llround(1000000.0/state_->hardware.frame_rate.value_or(100)));
            const auto ready_at = timed ? start + interval : Clock::time_point::max();
            const auto now = Clock::now();
            if (ready_at <= deadline && now >= ready_at) { break; }
            if (now >= deadline) { state_->waiting = false; return capture_failure(1002); }
            const bool periodic = state_->periodic;
            state_->changed.wait_until(lock, stop, std::min(deadline, ready_at), [&] {
                return generation != state_->generation || state_->failure || state_->pulse || state_->periodic != periodic;
            });
        }
        state_->waiting = false;
        if (state_->pulse) { device_frame_number = state_->pulse_number; }
        state_->pulse = false;
    }
    if (request.mode==CameraMode::Hardware && state_->hardware.trigger_delay_us.value_or(0)>0) {
        const auto exposed=Clock::now()+std::chrono::microseconds(std::llround(*state_->hardware.trigger_delay_us));
        state_->changed.wait_until(lock,stop,std::min(exposed,deadline),[&]{return state_->generation!=generation;});
        if (exposed>deadline && !stop.stop_requested() && generation==state_->generation) return capture_failure(1002);
    }
    if (stop.stop_requested()) { return simulated_error(1003); }
    if (state_->generation != generation || !state_->connected) { return capture_failure(1001); }
    if (state_->failure) {
        const auto code = *std::exchange(state_->failure, {});
        return capture_failure(code);
    }
    if (state_->sequence == std::numeric_limits<std::uint64_t>::max()) {
        return error(ErrorCode::IdentityExhausted, "Simulated camera frame sequence exhausted.");
    }
    const auto sequence = ++state_->sequence;
    const auto nominal = sequence % 2 ? 7.0 : 31.0;
    state_->observation={request.controls.exposure_us.value_or(state_->exposure),request.controls.gain.value_or(state_->gain),
        !request.controls.exposure_us && state_->continuous_exposure,!request.controls.gain && state_->continuous_gain,
        state_->exposure_once_commands,state_->gain_once_commands,request.mode==CameraMode::Hardware ?
        std::optional{state_->trigger_source} : std::nullopt};
    const auto level = nominal * (state_->observation.exposure_us / 1000.0) * std::pow(10.0,state_->observation.gain /20.0);
    const auto width=state_->hardware.width.value_or(2),height=state_->hardware.height.value_or(2);
    const auto fmt=state_->hardware.pixel_format.value_or("Mono8");
    const auto order=fmt=="Mono8" ? ChannelOrder::Mono : fmt=="RGB8Packed" ? ChannelOrder::RGB : ChannelOrder::BGR;
    const auto stride=static_cast<std::size_t>(width)*(order==ChannelOrder::Mono ? 1 : 3);
    const ImageLayout layout{static_cast<unsigned>(width),static_cast<unsigned>(height),stride,{PixelDepth::UInt8,order}};
    state_->buffer.assign(stride*height,static_cast<std::byte>(static_cast<unsigned>(std::min(level,255.0)+0.5)));
    if (width>2) for (int row=0;row<height;++row) {
        std::fill_n(state_->buffer.begin()+row*stride,stride/2,std::byte{0});
    }
    if(fmt.starts_with("Bayer")){
        // The simulator publishes the BGR result of a constant-colour mosaic.
        for(std::size_t i=0;i<state_->buffer.size();i+=3){
            state_->buffer[i]=std::byte{20};state_->buffer[i+1]=std::byte{80};state_->buffer[i+2]=std::byte{180};
        }
    }
    auto image=ImageHandle::copy(layout,state_->buffer,request.coordinates);
    if (auto* failure = std::get_if<Diagnostic>(&image)) { return std::move(*failure); }
    // One tick per simulated frame. Host arrival is tracked independently.
    CameraFrame frame{{std::get<ImageHandle>(std::move(image)), FrameId{request.source, sequence}, std::chrono::system_clock::now()},
        "host_arrival", sequence, 100, 100.0, TimingUnit::Microseconds, device_frame_number.value_or(sequence)};
    frame.acquire_failures = state_->acquisition_failures;
    frame.received_in_stream=++state_->stream_frames;
    const auto observed=Clock::now();
    if (state_->stream_frames>1 && observed>state_->previous_frame_time)
        frame.actual_fps=1.0/std::chrono::duration<double>(observed-state_->previous_frame_time).count();
    state_->previous_frame_time=observed;
    for (unsigned channel = 0; channel < request.strobe_channels; ++channel) {
        // Simulate a distinct exposure at each light position. Preserve the shared capture identity.
        std::fill(state_->buffer.begin(),state_->buffer.end(),static_cast<std::byte>((sequence+53*(channel+1))%256));
        auto captured=ImageHandle::copy(layout,state_->buffer,request.coordinates);
        if (auto* issue = std::get_if<Diagnostic>(&captured)) { return *issue; }
        frame.strobe_images.push_back({std::get<ImageHandle>(std::move(captured)), frame.image.frame, frame.image.captured_at});
    }
    return frame;
}

std::shared_ptr<SimulatedCamera> simulated_camera()
{
    static auto camera = std::make_shared<SimulatedCamera>();
    return camera;
}

std::shared_ptr<SimulatedCamera> simulated_camera(std::string_view serial){
    if(serial=="SIM-001")return simulated_camera();
    static auto second=std::make_shared<SimulatedCamera>(true);
    return serial=="SIM-002" ? second : nullptr;
}
Result<ConfigValue> camera_device_config(std::string_view serial, unsigned strobe_channels,
    std::optional<CameraAcquisitionSettings> acquisition, std::optional<CameraConnectionSettings> connection, std::optional<CameraBaseSettings> base)
{
    if (!valid_serial(serial)) { return error(ErrorCode::InvalidResource, "Camera serial must be nonempty UTF-8 text without embedded nulls."); }
    const auto name = std::get<ConfigValue>(ConfigValue::string(serial));
    if (strobe_channels > 3) { return error(ErrorCode::ConstraintViolation, "Camera strobe mapping supports at most three channels."); }
    if (acquisition || connection || base) {
        const bool managed = connection.has_value();
        const bool use_device_acquisition = acquisition.has_value();
        if (!acquisition) { acquisition.emplace(); }
        const auto mode = std::ranges::find_if(capture_modes, [&](const auto& entry) { return entry.first == acquisition->mode; });
        if (mode == std::end(capture_modes)) { return error(ErrorCode::InvalidEnumValue, "Unknown camera acquisition mode."); }
        if (acquisition->timeout < 1ms || acquisition->timeout > 60s) {
            return error(ErrorCode::ConstraintViolation, "Camera timeout must be between 1 and 60000 ms.");
        }
        std::vector<BasicFieldValue<ValueDomain::Config>> fields{{key<FieldId>("serial"), name},
            {key<FieldId>("strobe_channels"), ConfigValue::integer(strobe_channels)},
            {key<FieldId>("mode"), std::get<ConfigValue>(ConfigValue::enumeration(capture_mode_type(), key<EnumMemberId>(mode->second)))},
            {key<FieldId>("timeout_ms"), ConfigValue::integer(acquisition->timeout.count())}};
        if (!connection && !base) { return ConfigValue::record(acquisition_config_type(), fields); }
        if (!connection) { connection.emplace(); }
        if (connection->reconnect_timeout < 1ms || connection->reconnect_timeout.count() > INT_MAX) {
            return error(ErrorCode::ConstraintViolation, "Camera reconnect timeout must be a positive 32-bit millisecond value.");
        }
        fields.insert(fields.end(), {{key<FieldId>("use_device_acquisition"), ConfigValue::boolean(use_device_acquisition)},
            {key<FieldId>("enabled"), ConfigValue::boolean(connection->enabled)},
            {key<FieldId>("auto_reconnect"), ConfigValue::boolean(connection->auto_reconnect)},
            {key<FieldId>("reconnect_timeout_ms"), ConfigValue::integer(connection->reconnect_timeout.count())}});
        if (!base) { return ConfigValue::record(managed_config_type(), fields); }
        auto valid = validate_base(*base);
        if (auto* d = std::get_if<Diagnostic>(&valid)) { return *d; }
        const auto mode_name = [](const CameraControlSetting& c) { return std::get<ConfigValue>(
            ConfigValue::enumeration(control_mode_type(),key<EnumMemberId>(control_modes[static_cast<unsigned>(c.mode)]))); };
        const auto number = [](const CameraControlSetting& c) { return c.value ? ConfigValue::some(std::get<ConfigValue>(ConfigValue::real(*c.value))) : ConfigValue::none(DataType::real()); };
        fields.insert(fields.end(), {{key<FieldId>("managed"), ConfigValue::boolean(managed)},
           {key<FieldId>("exposure_mode"), mode_name(base->exposure)}, {key<FieldId>("exposure_us"), number(base->exposure)},
           {key<FieldId>("gain_mode"), mode_name(base->gain)}, {key<FieldId>("gain"), number(base->gain)},
           {key<FieldId>("trigger_line"), base->trigger_line ? ConfigValue::some(std::get<ConfigValue>(ConfigValue::string(*base->trigger_line))) : ConfigValue::none(DataType::string())}});
        const auto& s=base->setup;
        if (s==CameraSetup{}) return ConfigValue::record(base_config_type(), fields);
        const auto integer=[](auto n) {return n ? ConfigValue::some(ConfigValue::integer(*n)) : ConfigValue::none(DataType::integer());};
        const auto real=[](auto n) {return n ? ConfigValue::some(std::get<ConfigValue>(ConfigValue::real(*n))) : ConfigValue::none(DataType::real());};
        fields.insert(fields.end(), {
            {key<FieldId>("width"),integer(s.width)}, {key<FieldId>("height"),integer(s.height)},
            {key<FieldId>("pixel_format"),s.pixel_format ? ConfigValue::some(std::get<ConfigValue>(ConfigValue::string(*s.pixel_format))) : ConfigValue::none(DataType::string())},
            {key<FieldId>("frame_rate"),real(s.frame_rate)}, {key<FieldId>("trigger_delay_us"),real(s.trigger_delay_us)},
            {key<FieldId>("batch_size"),ConfigValue::integer(s.batch_size)}, {key<FieldId>("batch_wait_ms"),ConfigValue::integer(s.batch_wait.count())},
            {key<FieldId>("load_user_set"),ConfigValue::boolean(s.load_user_set)}});
        if (s.profile==CameraProfile{}) return ConfigValue::record(setup_config_type(),fields);
        auto profile=encode_camera_profile(s.profile);
        if(auto* failure=std::get_if<Diagnostic>(&profile))return *failure;
        fields.push_back({key<FieldId>("profile"),std::get<ConfigValue>(std::move(profile))});
        return ConfigValue::record(extended_config_type(),fields);
    }
    if (!strobe_channels) { return ConfigValue::record(config_type(), {{key<FieldId>("serial"), name}}); }
    return ConfigValue::record(strobe_config_type(), {{key<FieldId>("serial"), name},
        {key<FieldId>("strobe_channels"), ConfigValue::integer(strobe_channels)}});
}

Result<std::string> camera_serial(const ResourceDefinition& resource)
{
    const auto* device = std::get_if<DeviceResource>(&resource.location);
    if (resource.kind != ResourceKind::Device || !device) { return error(ErrorCode::ResourceKindMismatch, "Expected a camera device resource."); }
    if (device->adapter.text() != simulator_id && device->adapter.text() != mvs_id) {
        return error(ErrorCode::MissingCapability, "No adapter was registered for this device type.");
    }
    if (device->configuration.type() != config_type() && device->configuration.type() != strobe_config_type()
        && device->configuration.type() != acquisition_config_type() && device->configuration.type() != managed_config_type() && device->configuration.type() != base_config_type() && device->configuration.type() != setup_config_type() && device->configuration.type()!=extended_config_type()) {
        return error(ErrorCode::IncompatibleSchemaVersion, "Expected visionpro.camera.device version 1 through 7.");
    }
    const auto& serial = *device->configuration.field(key<FieldId>("serial"))->as_string();
    if (!valid_serial(serial)) { return error(ErrorCode::InvalidResource, "Saved camera serial is empty or contains an embedded null."); }
    return serial;
}

Result<unsigned> camera_strobe_channels(const ResourceDefinition& resource)
{
    const auto serial = camera_serial(resource);
    if (const auto* failure = std::get_if<Diagnostic>(&serial)) { return *failure; }
    const auto& config = std::get<DeviceResource>(resource.location).configuration;
    const auto* channels = config.field(key<FieldId>("strobe_channels"));
    const auto count = channels ? *channels->as_int64() : 0;
    if (count < 0 || count > 3) { return error(ErrorCode::ConstraintViolation, "Camera strobe channel count is outside 0–3."); }
    return static_cast<unsigned>(count);
}

Result<std::optional<CameraAcquisitionSettings>> camera_acquisition_settings(const ResourceDefinition& resource)
{
    const auto serial = camera_serial(resource);
    if (const auto* failure = std::get_if<Diagnostic>(&serial)) { return *failure; }
    const auto& config = std::get<DeviceResource>(resource.location).configuration;
    if (config.type() != acquisition_config_type() && config.type() != managed_config_type() && config.type() != base_config_type() && config.type() != setup_config_type() && config.type()!=extended_config_type()) { return std::optional<CameraAcquisitionSettings>{}; }
    const auto name = config.field(key<FieldId>("mode"))->as_enum()->text();
    const auto mode = std::ranges::find_if(capture_modes, [&](const auto& entry) { return entry.second == name; });
    if (mode == std::end(capture_modes)) { return error(ErrorCode::InvalidEnumValue, "Unknown camera acquisition mode."); }
    const std::chrono::milliseconds timeout{*config.field(key<FieldId>("timeout_ms"))->as_int64()};
    if (timeout < 1ms || timeout > 60s) { return error(ErrorCode::ConstraintViolation, "Camera timeout must be between 1 and 60000 ms."); }
    if (config.type() != acquisition_config_type() && !*config.field(key<FieldId>("use_device_acquisition"))->as_bool()) {
        return std::optional<CameraAcquisitionSettings>{};
    }
    return std::optional{CameraAcquisitionSettings{mode->first, timeout}};
}

Result<std::optional<CameraConnectionSettings>> camera_connection_settings(const ResourceDefinition& resource)
{
    const auto serial = camera_serial(resource);
    if (const auto* failure = std::get_if<Diagnostic>(&serial)) { return *failure; }
    const auto& config = std::get<DeviceResource>(resource.location).configuration;
    if (config.type() != managed_config_type() && ((config.type() != base_config_type() && config.type() != setup_config_type() && config.type()!=extended_config_type()) || !*config.field(key<FieldId>("managed"))->as_bool())) {
        return std::optional<CameraConnectionSettings>{};
    }
    const auto timeout = *config.field(key<FieldId>("reconnect_timeout_ms"))->as_int64();
    if (timeout < 1 || timeout > INT_MAX) {
        return error(ErrorCode::ConstraintViolation, "Camera reconnect timeout must be a positive 32-bit millisecond value.");
    }
    return std::optional{CameraConnectionSettings{*config.field(key<FieldId>("enabled"))->as_bool(),
        *config.field(key<FieldId>("auto_reconnect"))->as_bool(), std::chrono::milliseconds{timeout}}};
}

Result<std::optional<CameraBaseSettings>> camera_draft_base_settings(const ResourceDefinition& resource)
{
    auto serial = camera_serial(resource);
    if (auto* d = std::get_if<Diagnostic>(&serial)) { return *d; }
    const auto& config = std::get<DeviceResource>(resource.location).configuration;
    if (config.type() != base_config_type() && config.type()!=setup_config_type() && config.type()!=extended_config_type()) { return std::optional<CameraBaseSettings>{}; }
    CameraBaseSettings result;
    const auto read = [&](const char* name, const char* field, CameraControlSetting& out) {
        const auto text = config.field(key<FieldId>(name))->as_enum()->text();
        auto i = std::ranges::find(control_modes, text);
        out.mode = static_cast<CameraControlMode>(i - control_modes.begin());
        if (auto v = config.field(key<FieldId>(field))->optional_value()) { out.value = *v->as_float64(); }
    };
    read("exposure_mode","exposure_us",result.exposure); read("gain_mode","gain",result.gain);
    if (auto v = config.field(key<FieldId>("trigger_line"))->optional_value()) { result.trigger_line = *v->as_string(); }
    if (config.type()==setup_config_type() || config.type()==extended_config_type()) {
        auto& s=result.setup;
        for (auto [name,out] : {std::pair{"width",&s.width},std::pair{"height",&s.height}}) {
            if (auto v=config.field(key<FieldId>(name))->optional_value()) {
                const auto n=*v->as_int64();
                if (n<=0 || n>INT_MAX) return error(ErrorCode::ConstraintViolation,"相机尺寸超出有效范围。");
                *out=static_cast<int>(n);
            }
        }
        if (auto v=config.field(key<FieldId>("pixel_format"))->optional_value()) s.pixel_format=*v->as_string();
        if (auto v=config.field(key<FieldId>("frame_rate"))->optional_value()) s.frame_rate=*v->as_float64();
        if (auto v=config.field(key<FieldId>("trigger_delay_us"))->optional_value()) s.trigger_delay_us=*v->as_float64();
        const auto n=*config.field(key<FieldId>("batch_size"))->as_int64();
        if (n<1 || n>INT_MAX) return error(ErrorCode::ConstraintViolation,"收图张数超出有效范围。");
        s.batch_size=static_cast<int>(n);
        s.batch_wait=std::chrono::milliseconds(*config.field(key<FieldId>("batch_wait_ms"))->as_int64());
        s.load_user_set=*config.field(key<FieldId>("load_user_set"))->as_bool();
        if(const auto* field=config.field(key<FieldId>("profile"))){
            auto profile=decode_camera_profile(*field);
            if(auto* failure=std::get_if<Diagnostic>(&profile))return *failure;
            s.profile=std::get<CameraProfile>(std::move(profile));
        }
    }
    auto valid = validate_base(result,false);
    if (auto* d = std::get_if<Diagnostic>(&valid)) { d->location.resource = resource.id; return *d; }
    return std::optional{result};
}

Result<std::optional<CameraBaseSettings>> camera_base_settings(const ResourceDefinition& resource)
{
    auto decoded=camera_draft_base_settings(resource);
    if(auto base=std::get_if<std::optional<CameraBaseSettings>>(&decoded);base && *base &&
       (*base)->setup.profile.locator.role==CameraAccessRole::MulticastMonitor){
        auto writes=camera_monitor_writes(**base);
        if(!writes.empty()){
            auto issue=error(ErrorCode::ConstraintViolation,"组播监听者不能写入相机参数："+writes.front());
            issue.location.resource=resource.id;return issue;
        }
    }
    return decoded;
}

struct CameraLease::Connection {
    Endpoint endpoint;
    std::shared_ptr<CameraDevice> device;
    unsigned strobe_channels{};
    std::optional<CameraAcquisitionSettings> acquisition;
    std::optional<CameraBaseSettings> base;
    bool base_applied{};
    std::function<void(const CameraFrame&)> preview{};
    bool reserved{};
    std::function<bool(const std::function<void()>&)> stream_gate{};
    std::mutex capture_mutex;
    std::mutex delivery_mutex;
    bool delivery_closed{};
    std::optional<Result<std::monostate>> finished;
    ~Connection()
    {
        if (!reserved) { return; }
        if (device) {
            if (!finished || std::holds_alternative<Diagnostic>(*finished)) { device->close(); }
            device.reset();
        }
        auto& table = reservations();
        std::lock_guard lock(table.mutex);
        table.active.erase(endpoint);
    }
};

CameraLease::CameraLease(ResourceReference ref, std::unique_ptr<Connection> connection)
    : ResourceLease(std::move(ref)), connection_(std::move(connection)) {}
CameraLease::~CameraLease() = default;
const std::string& CameraLease::serial() const noexcept { return connection_->endpoint.second; }
const std::optional<CameraAcquisitionSettings>& CameraLease::acquisition_settings() const noexcept { return connection_->acquisition; }
bool CameraLease::while_stream_current(const std::function<void()>& admit) const
{
    std::lock_guard lease(connection_->delivery_mutex);
    if (connection_->delivery_closed) return false;
    if (connection_->stream_gate) return connection_->stream_gate(admit);
    if (!connection_->device->connected()) return false;
    admit(); return true;
}

Result<std::monostate> CameraLease::finish() const
{
    std::lock_guard lock(connection_->capture_mutex);
    if (!connection_->finished) {
        { std::lock_guard closed(connection_->delivery_mutex); connection_->delivery_closed=true; }
        try { connection_->finished = connection_->device->finish(); }
        catch (...) { connection_->finished = error(ErrorCode::ExecutionBoundaryFailure, "Camera adapter failed while closing."); }
        if (auto* failure = std::get_if<Diagnostic>(&*connection_->finished)) { failure->location.resource = reference().id; }
    }
    return *connection_->finished;
}

Result<std::shared_ptr<CameraLease>> open_camera(const ResourceDefinition& resource,const std::filesystem::path& directory)
{
    auto invalid = [&](Diagnostic failure) { failure.location.resource = resource.id; return failure; };
    auto serial = camera_serial(resource);
    if (auto* failure = std::get_if<Diagnostic>(&serial)) { return invalid(*failure); }
    auto c = std::make_unique<CameraLease::Connection>();
    c->endpoint = {std::string(std::get<DeviceResource>(resource.location).adapter.text()), std::get<std::string>(std::move(serial))};
    auto channels = camera_strobe_channels(resource);
    if (const auto* failure = std::get_if<Diagnostic>(&channels)) { return invalid(*failure); }
    c->strobe_channels = std::get<unsigned>(channels);
    auto acquisition = camera_acquisition_settings(resource);
    if (const auto* failure = std::get_if<Diagnostic>(&acquisition)) { return invalid(*failure); }
    c->acquisition = std::get<std::optional<CameraAcquisitionSettings>>(acquisition);
    auto base = camera_base_settings(resource);
    if (const auto* d = std::get_if<Diagnostic>(&base)) { return invalid(*d); }
    c->base = std::get<std::optional<CameraBaseSettings>>(base);
    if (c->strobe_channels && c->endpoint.first != simulator_id) {
        return invalid(error(ErrorCode::MissingCapability, "No verified strobe light-channel mapping is available for this camera adapter."));
    }
    {
        auto& table = reservations();
        std::lock_guard lock(table.mutex);
        if (!table.active.insert(c->endpoint).second) { return invalid(error(ErrorCode::InputUnavailable, "Camera is already reserved by another acquisition.")); }
        c->reserved = true;
    }
    if (c->endpoint.first == simulator_id) {
        c->device=simulated_camera(c->endpoint.second);
        if (!c->device) return invalid(simulated_error(1001));
    } else {
        auto locator = c->base ? c->base->setup.profile.locator : CameraLocator{};
        if (locator.method==CameraConnectionMethod::GenTL) {
            auto resolved=resolve_gentl_producer(locator.cti_path,directory);
            if (auto* failure=std::get_if<Diagnostic>(&resolved)) return invalid(*failure);
            locator.cti_path=std::get<std::string>(std::move(resolved));
        }
        auto opened = open_mvs_camera(c->endpoint.second,locator);
        if (auto* failure = std::get_if<Diagnostic>(&opened)) { return invalid(*failure); }
        c->device = std::get<std::shared_ptr<CameraDevice>>(std::move(opened));
    }
    return std::shared_ptr<CameraLease>(new CameraLease({resource.id, ResourceKind::Device, {}}, std::move(c)));
}

Result<CameraFrame> CameraLease::capture(const CoordinateSystemId& coordinates, CameraMode mode,
    std::chrono::milliseconds timeout, std::stop_token stop, CameraCaptureControls controls) const
{
    const auto invalid = [&](Diagnostic failure) { failure.location.resource = reference().id; return failure; };
    if (mode < CameraMode::Single || mode > CameraMode::Hardware) { return invalid(error(ErrorCode::InvalidEnumValue, "Unknown camera acquisition mode.")); }
    if (timeout < 1ms || timeout > 60s) { return invalid(error(ErrorCode::ConstraintViolation, "Camera timeout must be between 1 and 60000 ms.")); }
    if ((controls.exposure_us && (!std::isfinite(*controls.exposure_us) || *controls.exposure_us <= 0))
        || (controls.gain && !std::isfinite(*controls.gain))) {
        return invalid(error(ErrorCode::ConstraintViolation, "Exposure must be positive and gain must be finite."));
    }
    std::unique_lock lock(connection_->capture_mutex, std::try_to_lock);
    if (!lock) { return invalid(error(ErrorCode::InputUnavailable, "Another capture is active on this camera lease.")); }
    if (connection_->finished) { return invalid(error(ErrorCode::InvalidState, "Camera lease has already been closed.")); }
    if (stop.stop_requested()) { return invalid(error(ErrorCode::SourceCancelled, "Camera capture cancelled before acquisition.")); }
    try {
        // Independent owners retain lazy opening. A managed borrower has no
        // physical reservation and cannot reopen an invalidated connection.
        if (connection_->reserved) {
            auto opened = connection_->device->connect();
            if (auto* failure = std::get_if<Diagnostic>(&opened)) { return invalid(*failure); }
            if (!connection_->base_applied && connection_->base) {
                if (connection_->base->setup.load_user_set) {
                    auto loaded=connection_->device->user_set(false);
                    if (auto* failure=std::get_if<Diagnostic>(&loaded)) return invalid(*failure);
                }
                auto set = connection_->device->apply_base(*connection_->base);
                if (auto* d = std::get_if<Diagnostic>(&set)) { return invalid(*d); }
                connection_->base_applied = true;
            }
        }
        auto captured = connection_->device->capture({reference().id, coordinates, mode, timeout, controls, connection_->strobe_channels}, stop);
        if (auto* failure = std::get_if<Diagnostic>(&captured)) { return invalid(std::move(*failure)); }
        if (stop.stop_requested()) { return invalid(error(ErrorCode::SourceCancelled, "Camera capture cancelled before publication.")); }
        auto& frame = std::get<CameraFrame>(captured);
        if (!frame.image.frame || frame.image.frame->source != reference().id || frame.image.image.coordinate_frame() != coordinates
            || frame.timestamp_source.empty() || frame.tick_frequency_hz == 0) {
            return invalid(error(ErrorCode::InvalidImage, "Camera returned inconsistent frame identity, coordinates or time metadata."));
        }
        ImageAcquisitionInfo info{serial(), frame.timestamp_source, frame.device_frame_number, frame.device_ticks,
            frame.tick_frequency_hz, frame.lost_frames, frame.lost_packets, frame.acquire_failures, {}};
        for (const auto& channel : frame.strobe_images) {
            if (channel.frame != frame.image.frame) {
                return invalid(error(ErrorCode::ResultIdentityMismatch, "Strobe channel and main image come from different camera captures."));
            }
            info.strobe_channels.push_back(channel.image);
        }
        frame.image.acquisition = std::move(info);
        if (connection_->preview) { connection_->preview(frame); }
        return captured;
    } catch (...) {
        return invalid(error(ErrorCode::ExecutionBoundaryFailure, "Camera adapter failed during capture."));
    }
}

struct ManagedCamera::State {
    struct Epoch {
        std::shared_ptr<CameraLease> physical;
        std::stop_source stopped;
        std::mutex admissions;
        void invalidate() { std::lock_guard lock(admissions); stopped.request_stop(); }
        std::timed_mutex operations;
        std::mutex users;
        size_t borrowers{};
        bool streaming{};
        std::atomic_bool manual_acquisition{};
        std::size_t watchers{};
        std::optional<CameraFrame> latest;
        std::uint64_t published{};
        std::uint64_t captured{}; // Ordered by physical acquisition, independent of driver counters.
        std::atomic_uint64_t configuration_generation{};
        std::optional<std::stop_source> diagnostic;
        std::shared_ptr<int> preview_owner;
        // Called with operations held, after an individual capture has relinquished its requested mode.
        Result<std::monostate> restore_acquisition(bool preview=false) {
            auto& device=*physical->connection_->device;
            if (!manual_acquisition) return preview ? device.stop_preview() : device.stop_stream();
            const auto& policy=physical->connection_->acquisition;
            return device.start_stream(policy ? policy->mode : CameraMode::Continuous);
        }
        // Caller holds operations. Only end a diagnostic stream, never a production stream.
        Result<std::monostate> stop_preview(const std::shared_ptr<int>& expected = {}) {
            {
                std::lock_guard lock(users);
                if (!preview_owner || (expected && preview_owner!=expected)) { return std::monostate{}; }
                preview_owner.reset();
            }
            if (!physical || stopped.stop_requested()) { return std::monostate{}; }
            auto result=restore_acquisition(true);
            if (std::holds_alternative<Diagnostic>(result)) { invalidate(); }
            return result;
        }
        CameraCapabilities capabilities;
        std::uint64_t disconnected_generation{};
    };

    // Each borrower is bound to precisely one physical connection generation.
    struct Access final : CameraDevice {
        Access(std::shared_ptr<Epoch> current, bool stream) : epoch(std::move(current)), trigger(stream) {}
        ~Access() override { close(); }
        Result<std::monostate> connect() override
        { return error(ErrorCode::InvalidState, "Only the solution may connect a camera."); }
        Result<std::monostate> apply_base(const CameraBaseSettings&) override
        { return error(ErrorCode::InvalidState, "Only the solution may change camera settings."); }
        bool connected() const override { return !epoch->stopped.stop_requested(); }
        Result<CameraFrame> capture(const CameraCaptureRequest& req, std::stop_token caller) override
        {
            std::stop_source combined;
            const auto cancel = [&] { combined.request_stop(); };
            std::stop_callback stop_caller(caller, cancel);
            std::stop_callback stop_session(epoch->stopped.get_token(), cancel);
            const auto capture_deadline = Clock::now() + req.timeout;
            std::unique_lock gate(epoch->operations, std::defer_lock);
            do {
                if (combined.stop_requested()) { return error(ErrorCode::SourceCancelled, "Camera access was cancelled."); }
                if (gate.try_lock_until(std::min(capture_deadline, Clock::now() + 10ms))) { break; }
            } while (Clock::now() < capture_deadline);
            const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(capture_deadline - Clock::now());
            if (!gate.owns_lock() || remaining <= 0ms) { return error(ErrorCode::SourceTimedOut, "Timed out waiting for the shared camera."); }
            if (combined.stop_requested() || !epoch->physical) { return error(ErrorCode::SourceCancelled, "Camera connection has ended."); }
            auto& backend = *epoch->physical->connection_->device;
            if (!backend.connected()) {
                epoch->invalidate();
                return error(ErrorCode::ResourceNotFound, "Camera disconnected before capture.");
            }
            // The outer CameraLease performs identity/metadata validation and publishes the frame.
            auto request = req;
            request.timeout = remaining;
            auto result = [&]() -> Result<CameraFrame> {
                try { return backend.capture(request,combined.get_token()); }
                catch (...) { return error(ErrorCode::ExecutionBoundaryFailure,"相机驱动取图失败。"); }
            }();
            if (auto* issue = std::get_if<Diagnostic>(&result); issue && (issue->code == ErrorCode::ResourceNotFound || !backend.connected())) {
                epoch->invalidate();
                return *issue;
            }
            if (!trigger) {
                auto halted = epoch->restore_acquisition();
                if (auto* issue = std::get_if<Diagnostic>(&halted)) { epoch->invalidate(); return *issue; }
            }
            if (combined.stop_requested()) { return error(ErrorCode::SourceCancelled, "Camera capture was cancelled before delivery."); }
            if (std::holds_alternative<CameraFrame>(result)) { last_capture=++epoch->captured; }
            return result;
        }
        Result<std::monostate> finish() override
        {
            if (finished) { return std::monostate{}; }
            finished = true;
            Result<std::monostate> result = std::monostate{};
            if (trigger) {
                std::lock_guard gate(epoch->operations);
                if (epoch->physical && !epoch->stopped.stop_requested()) {
                    result = epoch->restore_acquisition();
                    if (std::holds_alternative<Diagnostic>(result)) { epoch->invalidate(); }
                }
            }
            std::lock_guard users(epoch->users);
            --epoch->borrowers;
            if (trigger) { epoch->streaming = false; }
            return result;
        }
        void close() noexcept override { try { (void)finish(); } catch (...) {} }
        std::shared_ptr<Epoch> epoch;
        std::uint64_t last_capture{};
        bool trigger{}, finished{};
    };

    struct Debug final : CameraDebugSession {
        Debug(std::shared_ptr<Epoch> e, ResourceId source) : epoch(std::move(e)), id(source),
            device(epoch->physical->connection_->device), caps(epoch->capabilities),config_generation(epoch->configuration_generation.load()) {
            std::lock_guard lock(epoch->users);
            ++epoch->watchers;
            cursor = epoch->published;
        }
        ~Debug() override {
            {
                std::lock_guard lock(epoch->users);
                if (!--epoch->watchers) { epoch->latest.reset(); }
                if (epoch->preview_owner!=owner) { return; }
            }
            std::lock_guard gate(epoch->operations);
            (void)epoch->stop_preview(owner);
        }
        bool same_connection() const override { return !epoch->stopped.stop_requested() &&
            config_generation==epoch->configuration_generation.load(); }
        bool current() const override { return same_connection() && device->connected(); }
        CameraCapabilities capabilities() const override { return caps; }
        bool acquiring() const override { return current() && device->acquiring(); }
        Result<std::monostate> set_acquisition(bool start) override {
            std::unique_lock io(epoch->operations,std::try_to_lock);
            if(!io || !current())return error(ErrorCode::InputUnavailable,"相机忙或已断开。");
            std::lock_guard users(epoch->users);
            if(epoch->borrowers || epoch->diagnostic || epoch->preview_owner)return error(ErrorCode::InputUnavailable,"请先停止占用相机的流程、布防或预览。");
            const auto& cfg=epoch->physical->connection_->acquisition;
            auto result=start ? device->start_stream(cfg ? cfg->mode : CameraMode::Continuous) : device->stop_stream();
            if(std::holds_alternative<std::monostate>(result))epoch->manual_acquisition=start;
            return result;
        }
        Result<std::monostate> pulse_output() override {
            std::unique_lock io(epoch->operations,std::try_to_lock);
            if(!io || !current())return error(ErrorCode::InputUnavailable,"相机忙或已断开。");
            return device->pulse_output();
        }
        Result<CameraCurrentSettings> current_settings() const override {
            std::unique_lock io(epoch->operations,std::try_to_lock);
            if (!io || !current()) return error(ErrorCode::InputUnavailable,"相机正在采集或已离线。");
            std::lock_guard users(epoch->users);
            if (epoch->borrowers || epoch->diagnostic || epoch->preview_owner)
                return error(ErrorCode::InputUnavailable,"请先停止本相机的流程、布防和调试预览，再保存用户集。");
            return device->current_settings();
        }
        Result<std::monostate> save_user_set() override {
            std::unique_lock io(epoch->operations,std::try_to_lock);
            if (!io || !current()) return error(ErrorCode::InputUnavailable,"请先停止相机采集并确认连接。");
            std::lock_guard users(epoch->users);
            if (epoch->borrowers || epoch->diagnostic || epoch->preview_owner)
                return error(ErrorCode::InputUnavailable,"请先停止本相机的流程、布防和调试预览，再保存用户集。");
            return device->user_set(true);
        }
        Result<CameraDebugFrame> next(CameraMode mode, std::chrono::milliseconds timeout, bool continuous,
            std::stop_token caller) override {
            if (!current() || caller.stop_requested()) { return error(ErrorCode::SourceCancelled,"相机调试已结束。"); }
            if (mode<CameraMode::Single || mode>CameraMode::Hardware) { return error(ErrorCode::InvalidEnumValue,"未知的调试采集模式。"); }
            if (timeout <= 0ms || timeout > 60000ms) { return error(ErrorCode::ConstraintViolation,"取帧超时必须在 1 到 60000 毫秒之间。"); }
            std::stop_source preempt;
            {
                std::lock_guard users(epoch->users);
                if (epoch->published != cursor && epoch->latest) {
                    cursor = epoch->published;
                    return CameraDebugFrame{epoch->latest, true};
                }
                if (epoch->borrowers || epoch->diagnostic || (epoch->preview_owner && epoch->preview_owner!=owner) ||
                    (continuous && !caps.independent_preview)) {
                    return CameraDebugFrame{{},true};
                }
                epoch->diagnostic = preempt;
            }
            struct Release {
                Epoch& e;
                ~Release() { std::lock_guard users(e.users); e.diagnostic.reset(); }
            } release{*epoch};
            std::unique_lock gate(epoch->operations,std::try_to_lock);
            if (!gate) { return CameraDebugFrame{{},true}; }
            const auto cancel = [&] { preempt.request_stop(); };
            std::stop_callback user_cancel(caller,cancel);
            std::stop_callback disconnect(epoch->stopped.get_token(),cancel);
            if (!current() || caller.stop_requested()) { return error(ErrorCode::SourceCancelled,"相机调试已结束。"); }
            if (preempt.stop_requested()) { return CameraDebugFrame{{},true}; }
            auto frame = [&]() -> Result<CameraFrame> {
                const auto capture_mode=continuous && mode==CameraMode::Single ? CameraMode::Continuous : mode;
                try { return device->capture({id,key<CoordinateSystemId>("camera.preview"),capture_mode,timeout},preempt.get_token()); }
                catch (...) { return error(ErrorCode::ExecutionBoundaryFailure,"相机调试取图失败。"); }
            }();
            bool keep_stream=false;
            {
                std::lock_guard users(epoch->users);
                keep_stream=continuous && !epoch->borrowers && !preempt.stop_requested() && std::holds_alternative<CameraFrame>(frame);
                if (keep_stream) { epoch->preview_owner=owner; }
                else if (epoch->preview_owner==owner) { epoch->preview_owner.reset(); }
            }
            if (!keep_stream) {
                auto stopped = epoch->restore_acquisition(true);
                if (auto* e = std::get_if<Diagnostic>(&stopped)) { epoch->invalidate(); return *e; }
            }
            if (!current() || caller.stop_requested()) { return error(ErrorCode::SourceCancelled,"相机已离线或调试已停止。"); }
            if (preempt.stop_requested()) { return CameraDebugFrame{{},true}; }
            if (auto* e = std::get_if<Diagnostic>(&frame)) { return *e; }
            return CameraDebugFrame{std::get<CameraFrame>(std::move(frame)),false};
        }
        std::shared_ptr<Epoch> epoch;
        ResourceId id;
        std::shared_ptr<CameraDevice> device;
        CameraCapabilities caps;
        std::uint64_t config_generation{};
        std::uint64_t cursor{};
        std::shared_ptr<int> owner=std::make_shared<int>(0);
    };

    explicit State(ResourceDefinition def, CameraConnectionSettings policy,std::filesystem::path directory)
        : resource(std::move(def)), solution_directory(std::move(directory)), settings(policy), enabled(policy.enabled)
    {
        if(!enabled)state.phase=CameraPhase::Disabled;
        auto decoded=camera_base_settings(resource);
        if(auto b=std::get_if<std::optional<CameraBaseSettings>>(&decoded); b && *b)load_wait_ms=(**b).setup.profile.load_wait_ms;
    }
    ~State() {
        if (worker.joinable()) {
            worker.request_stop();
            changed.notify_all();
            worker.join();
        }
    }
    bool live() const { return !initialization_failure && physical_live(); }
    bool physical_live() const {
        return epoch && epoch->disconnected_generation == disconnect_generation && !epoch->stopped.stop_requested() &&
            epoch->physical->connection_->device->connected();
    }
    CameraStatus status() const { const std::lock_guard lock(status_mutex); return state; }
    void publish(CameraStatus next) {
        const bool now_online = next.phase == CameraPhase::Connecting ? reported_online : next.phase == CameraPhase::Connected || next.phase==CameraPhase::InitializationFailed;
        const bool edge = now_online != reported_online;
        reported_online = now_online;
        {
            const std::lock_guard lock(status_mutex);
            state = std::move(next);
            if(now_online || state.phase==CameraPhase::Disabled)loading_until.reset();
        }
        changed.notify_all();
        if (edge && observer) {
            // Notification delivery cannot change the result of a physical camera operation.
            try { observer(now_online); } catch (...) {}
        }
    }
    Diagnostic diagnostic(ErrorCode code, const char* message) const {
        auto issue = error(code, message);
        issue.location.resource = resource.id;
        return issue;
    }
    Result<std::monostate> retire()
    {
        if (!epoch) { return std::monostate{}; }
        auto old = std::exchange(epoch, {});
        old->invalidate();
        std::lock_guard gate(old->operations);
        auto status = old->physical->finish();
        old->physical.reset(); // Return adapter+serial reservation even if old borrowers still exist.
        return status;
    }
    Result<std::monostate> ensure_connected()
    {
        if (live()) { return std::monostate{}; }
        if (auto old = retire(); const auto* issue = std::get_if<Diagnostic>(&old)) { return *issue; }
        initialization_failure.reset();
        auto lease = open_camera(resource,solution_directory);
        if (auto* issue = std::get_if<Diagnostic>(&lease)) { return *issue; }
        auto next = std::make_shared<Epoch>();
        next->disconnected_generation = disconnect_generation;
        next->physical = std::get<std::shared_ptr<CameraLease>>(std::move(lease));
        auto opened = next->physical->connection_->device->connect();
        if (auto* issue = std::get_if<Diagnostic>(&opened)) { issue->location.resource = resource.id; return *issue; }
        if (const auto& profile = next->physical->connection_->base) {
            auto& backend=*next->physical->connection_->device;
            auto result=profile->setup.load_user_set ? backend.user_set(false) : Result<std::monostate>{std::monostate{}};
            if (std::holds_alternative<std::monostate>(result)) result=backend.apply_base(*profile);
            if (auto* d=std::get_if<Diagnostic>(&result)) { d->location.resource=resource.id; initialization_failure=*d; }
            else next->physical->connection_->base_applied=true;
        }
        next->capabilities = next->physical->connection_->device->capabilities();
        {
            std::lock_guard intent(intent_mutex);
            if (!enabled || next->disconnected_generation != disconnect_generation) {
                return diagnostic(ErrorCode::SourceCancelled, "Camera open was superseded.");
            }
            active_epoch = next;
            epoch = std::move(next);
        }
        if (initialization_failure) return *initialization_failure;
        return std::monostate{};
    }
    void failed(Diagnostic issue, std::size_t retries)
    {
        if (!enabled) { publish({CameraPhase::Disabled}); return; }
        if (settings.auto_reconnect && activated) {
            const auto now = Clock::now();
            const bool first = !deadline;
            if (first) { deadline = now + settings.reconnect_timeout; }
            if (now < *deadline) {
                next_attempt = first ? now : std::min(*deadline, now + 100ms);
                publish({CameraPhase::Reconnecting, retries, std::move(issue)});
                return;
            }
        }
        deadline.reset();
        publish({CameraPhase::Offline, retries, std::move(issue)});
    }
    Result<std::monostate> attempt(bool retry)
    {
        const auto retries = retry ? status().reconnect_attempts + 1 : 0;
        const auto generation = disconnect_generation.load();
        auto opened = ensure_connected();
        // An SDK open can finish after disable or the recovery deadline. Discard its handle.
        if (!enabled || generation != disconnect_generation) {
            (void)retire();
            return diagnostic(ErrorCode::SourceCancelled, "Camera connection was disabled during open.");
        }
        if (deadline && Clock::now() >= *deadline) {
            (void)retire();
            auto issue = diagnostic(ErrorCode::SourceTimedOut, "Camera reconnection time limit expired.");
            deadline.reset();
            publish({CameraPhase::Offline, retries, issue});
            return issue;
        }
        if (initialization_failure && physical_live()) { deadline.reset(); publish({CameraPhase::InitializationFailed,retries,initialization_failure}); }
        else if (auto* issue = std::get_if<Diagnostic>(&opened)) { failed(*issue, retries); }
        else { deadline.reset(); publish({CameraPhase::Connected, retries}); }
        if (epoch) start_worker();
        return opened;
    }
    void detect_loss()
    {
        if ((status().phase != CameraPhase::Connected && status().phase!=CameraPhase::InitializationFailed) || physical_live()) { return; }
        auto closed = retire();
        auto* issue = std::get_if<Diagnostic>(&closed);
        failed(issue ? *issue : diagnostic(ErrorCode::ResourceNotFound, "Camera connection was lost."), 0);
    }
    void monitor(std::stop_token stop)
    {
        std::unique_lock lock(management);
        while (!stop.stop_requested()) {
            const auto phase = status().phase;
            if (!enabled || phase == CameraPhase::Disabled || phase == CameraPhase::Offline) {
                changed.wait(lock, stop, [&] { auto p = status().phase;
                    return enabled && p != CameraPhase::Offline && p != CameraPhase::Disabled; });
            } else if (phase == CameraPhase::Connected || phase==CameraPhase::InitializationFailed) {
                detect_loss();
                changed.wait_for(lock, stop, 100ms, [&] { return status().phase != phase; });
            } else if (phase == CameraPhase::Reconnecting && Clock::now() >= *deadline) {
                auto issue = diagnostic(ErrorCode::SourceTimedOut, "Camera reconnection time limit expired.");
                deadline.reset();
                publish({CameraPhase::Offline, status().reconnect_attempts, issue});
            } else if (phase == CameraPhase::Reconnecting && Clock::now() < next_attempt) {
                changed.wait_until(lock, stop, next_attempt, [&] { return status().phase != CameraPhase::Reconnecting; });
            } else {
                (void)attempt(phase == CameraPhase::Reconnecting);
            }
        }
    }
    void start_worker() {
        if (!worker.joinable()) {
            worker = std::jthread([this](std::stop_token stop) {
                try { monitor(stop); } catch (...) {
                    std::lock_guard lock(management);
                    if (enabled) { publish({CameraPhase::Offline, 0, diagnostic(ErrorCode::ExecutionBoundaryFailure, "Camera connection monitor failed.")}); }
                }
            });
        }
    }
    ResourceDefinition resource;
    std::filesystem::path solution_directory;
    CameraConnectionSettings settings;
    std::mutex management;
    std::atomic_bool enabled;
    std::mutex intent_mutex;
    std::weak_ptr<Epoch> active_epoch;
    std::uint64_t command{};
    std::atomic_uint64_t disconnect_generation{};
    std::atomic_bool activated{};
    mutable std::mutex status_mutex;
    CameraStatus state;
    std::atomic_uint load_wait_ms{};
    std::optional<Clock::time_point> loading_until;
    std::chrono::milliseconds loading_limit{};
    bool load_announced{};
    bool reported_online{};
    std::optional<Diagnostic> initialization_failure;
    std::function<void(bool)> observer;
    std::condition_variable_any changed;
    std::optional<Clock::time_point> deadline;
    Clock::time_point next_attempt{};
    std::shared_ptr<Epoch> epoch;
    std::jthread worker;
};

ManagedCamera::ManagedCamera(std::unique_ptr<State> state) : state_(std::move(state)) {}
ManagedCamera::~ManagedCamera() { (void)disconnect(); }

void ManagedCamera::observe_connection(std::function<void(bool)> observer)
{
    std::lock_guard lock(state_->management);
    state_->observer = std::move(observer);
    state_->changed.notify_all();
}

Result<std::shared_ptr<ManagedCamera>> ManagedCamera::create(const ResourceDefinition& resource,const std::filesystem::path& directory)
{
    auto serial = camera_serial(resource);
    if (auto* issue = std::get_if<Diagnostic>(&serial)) { issue->location.resource = resource.id; return *issue; }
    auto channels = camera_strobe_channels(resource);
    if (auto* issue = std::get_if<Diagnostic>(&channels)) { issue->location.resource = resource.id; return *issue; }
    auto acquisition = camera_acquisition_settings(resource);
    if (auto* issue = std::get_if<Diagnostic>(&acquisition)) { issue->location.resource = resource.id; return *issue; }
    auto settings = camera_connection_settings(resource);
    if (auto* issue = std::get_if<Diagnostic>(&settings)) { issue->location.resource = resource.id; return *issue; }
    auto base = camera_base_settings(resource);
    if (auto* d = std::get_if<Diagnostic>(&base)) { return *d; }
    const auto policy=std::get<std::optional<CameraConnectionSettings>>(settings);
    if (!policy) {
        auto issue=error(ErrorCode::InvalidResource,"请先在方案中确认相机的启用及自动重连设置。");
        issue.location.resource=resource.id;return issue;
    }
    return std::shared_ptr<ManagedCamera>(new ManagedCamera(std::make_unique<State>(resource,*policy,directory)));
}

void ManagedCamera::activate()
{
    if (state_->activated) { return; }
    std::lock_guard lock(state_->management);
    if (state_->activated.exchange(true)) { return; }
    if (state_->enabled) { state_->publish({CameraPhase::Connecting}); state_->start_worker(); }
}

void ManagedCamera::solution_loaded()
{
    std::lock_guard lock(state_->status_mutex);
    if(std::exchange(state_->load_announced,true) || !state_->load_wait_ms || !state_->enabled) return;
    if(state_->state.phase!=CameraPhase::Connected && state_->state.phase!=CameraPhase::InitializationFailed){
        state_->loading_limit=std::chrono::milliseconds(state_->load_wait_ms.load());
        state_->loading_until=Clock::now()+state_->loading_limit;
    }
}
Result<std::monostate> ManagedCamera::connect()
{
    std::uint64_t command;
    {
        std::lock_guard intent(state_->intent_mutex);
        command = ++state_->command;
        state_->enabled = true;
    }
    std::lock_guard lock(state_->management);
    {
        std::lock_guard intent(state_->intent_mutex);
        if (command != state_->command) { return state_->diagnostic(ErrorCode::SourceCancelled, "Camera connect command was superseded."); }
    }
    state_->activated = true;
    state_->deadline.reset();
    state_->start_worker();
    state_->detect_loss();
    state_->publish({CameraPhase::Connecting});
    return state_->attempt(false);
}

Result<std::monostate> ManagedCamera::disconnect()
{
    std::uint64_t command;
    {
        std::lock_guard intent(state_->intent_mutex);
        command = ++state_->command;
        state_->enabled = false;
        ++state_->disconnect_generation;
        if (auto e = state_->active_epoch.lock()) { e->invalidate(); }
    }
    std::lock_guard lock(state_->management);
    {
        std::lock_guard intent(state_->intent_mutex);
        if (command != state_->command) { return std::monostate{}; } // A newer explicit Connect will retire the old generation.
    }
    state_->activated = true;
    state_->deadline.reset();
    state_->publish({CameraPhase::Disabled});
    return state_->retire();
}

bool ManagedCamera::connected() const
{
    std::lock_guard lock(state_->management);
    return state_->enabled && state_->live();
}

CameraStatus ManagedCamera::status() const
{
    if (!state_->enabled) { return {CameraPhase::Disabled}; }
    // The worker owns the open. Reporting the solution's wait deadline never blocks the UI or repeats an open.
    std::lock_guard lock(state_->status_mutex);
    auto result=state_->state;
    if(state_->loading_until && Clock::now()>=*state_->loading_until)
        result.last_error=error(ErrorCode::SourceTimedOut,"方案已加载，等待相机首次连接超时。");
    else if (state_->loading_until) {
        const auto limit=state_->loading_limit;
        result.loading=CameraLoadProgress{std::clamp(limit-std::chrono::ceil<std::chrono::milliseconds>(*state_->loading_until-Clock::now()),0ms,limit),limit};
    }
    return result;
}
Result<std::shared_ptr<CameraLease>> ManagedCamera::borrow(bool trigger_stream)
{
    std::lock_guard lock(state_->management);
    auto at_device = [&](Diagnostic issue) { issue.location.resource = state_->resource.id; return issue; };
    if (!state_->enabled) { return at_device(error(ErrorCode::InputUnavailable, "Camera was disconnected by the solution.")); }
    state_->detect_loss();
    const auto status = state_->status();
    if (status.phase != CameraPhase::Connected && status.phase != CameraPhase::Connecting) {
        return status.last_error.value_or(at_device(error(ErrorCode::InputUnavailable, "The solution camera is offline.")));
    }
    if (status.phase == CameraPhase::Connecting) {
        if (auto opened = state_->attempt(false); auto* issue = std::get_if<Diagnostic>(&opened)) { return *issue; }
    }
    const auto& epoch = state_->epoch;
    auto c = std::make_unique<CameraLease::Connection>();
    const auto& source = *epoch->physical->connection_;
    c->endpoint = source.endpoint;
    c->acquisition = source.acquisition;
    c->strobe_channels = source.strobe_channels;
    bool preempt_preview=false;
    {
        std::lock_guard users(epoch->users);
        if (epoch->streaming || (trigger_stream && epoch->borrowers)) {
            return at_device(error(ErrorCode::InputUnavailable, "The camera is reserved by another acquisition or trigger stream."));
        }
        if (epoch->diagnostic) { epoch->diagnostic->request_stop(); }
        preempt_preview=epoch->diagnostic.has_value() || static_cast<bool>(epoch->preview_owner);
        auto access=std::make_shared<State::Access>(epoch,trigger_stream);
        c->preview = [epoch,access](const CameraFrame& frame) {
            std::lock_guard users(epoch->users);
            if (epoch->watchers && !epoch->stopped.stop_requested() && access->last_capture>epoch->published) {
                epoch->latest = frame; epoch->published=access->last_capture;
            }
        };
        c->device = std::move(access);
        if (trigger_stream) {
            c->stream_gate = [epoch](const std::function<void()>& admit) {
                const std::lock_guard fence(epoch->admissions);
                if (epoch->stopped.stop_requested() || !epoch->physical->connection_->device->connected()) { return false; }
                admit();
                return true;
            };
        }
        ++epoch->borrowers;
        epoch->streaming = trigger_stream;
    }
    if (preempt_preview) {
        std::lock_guard gate(epoch->operations);
        auto halted=epoch->stop_preview();
        if (auto* d=std::get_if<Diagnostic>(&halted)) { return at_device(*d); }
        if (epoch->stopped.stop_requested()) { return at_device(error(ErrorCode::InputUnavailable,"调试取流未能正常停止，相机连接已失效。")); }
    }
    return std::shared_ptr<CameraLease>(new CameraLease({state_->resource.id, ResourceKind::Device, {}}, std::move(c)));
}
Result<std::shared_ptr<CameraDebugSession>> ManagedCamera::debug()
{
    std::lock_guard lock(state_->management);
    if (!state_->enabled || !state_->live()) { return state_->diagnostic(ErrorCode::InputUnavailable,"请先连接已发布的相机。"); }
    return std::shared_ptr<CameraDebugSession>(std::make_shared<State::Debug>(state_->epoch,state_->resource.id));
}
std::optional<CameraCapabilities> ManagedCamera::capabilities() const
{
    std::unique_lock lock(state_->management,std::try_to_lock);
    if (!lock || !state_->enabled || !state_->epoch || state_->epoch->stopped.stop_requested()) { return {}; }
    auto& epoch=*state_->epoch;
    std::unique_lock users(epoch.users,std::try_to_lock);
    if (!users) return {};
    auto caps=epoch.capabilities;
    caps.stream_use=epoch.borrowers ? CameraStreamUse::Production :
        epoch.preview_owner || epoch.diagnostic ? CameraStreamUse::Preview :
        epoch.manual_acquisition ? CameraStreamUse::Manual : CameraStreamUse::Idle;
    return caps;
}
Result<std::monostate> ManagedCamera::update_base(const ResourceDefinition& resource)
{
    auto decoded = camera_base_settings(resource);
    if (auto* e = std::get_if<Diagnostic>(&decoded)) { return *e; }
    auto strobe=camera_strobe_channels(resource);
    if (auto* e=std::get_if<Diagnostic>(&strobe)) { return *e; }
    auto acquisition=camera_acquisition_settings(resource);
    if (auto* e=std::get_if<Diagnostic>(&acquisition)) { return *e; }
    std::lock_guard lock(state_->management);
    if (resource.id!=state_->resource.id || std::get<DeviceResource>(resource.location).adapter!=std::get<DeviceResource>(state_->resource.location).adapter ||
        std::get<std::string>(camera_serial(resource))!=std::get<std::string>(camera_serial(state_->resource))) {
        return state_->diagnostic(ErrorCode::InvalidResource,"相机标识或物理设备已更换，不能沿用连接。");
    }
    const auto& base = std::get<std::optional<CameraBaseSettings>>(decoded);
    if (state_->live()) {
        auto& epoch = *state_->epoch;
        std::lock_guard users(epoch.users);
        std::unique_lock gate(epoch.operations, std::try_to_lock);
        if (!gate || epoch.borrowers || epoch.diagnostic || epoch.preview_owner || epoch.manual_acquisition) {
            return state_->diagnostic(ErrorCode::InputUnavailable,"基础参数尚未应用。请先停止本相机的生产采集、触发布防或调试，再应用配置。");
        }
        auto& c = *epoch.physical->connection_;
        auto applied = c.device->apply_base(base.value_or(CameraBaseSettings{}));
        if (auto* e = std::get_if<Diagnostic>(&applied)) {
            epoch.invalidate(); e->location.resource = resource.id; return *e;
        }
        c.base = base;
        c.base_applied = true;
        c.acquisition=std::get<std::optional<CameraAcquisitionSettings>>(acquisition);
        c.strobe_channels=std::get<unsigned>(strobe);
        epoch.capabilities=c.device->capabilities();
        ++epoch.configuration_generation;
        epoch.latest.reset();
    }
    state_->load_wait_ms=base ? base->setup.profile.load_wait_ms : 0;
    state_->resource = resource;
    return std::monostate{};
}
} // namespace visionpro::infrastructure
