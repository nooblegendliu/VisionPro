#include <visionpro/infrastructure/camera.hpp>
#include "camera_profile_codec.hpp"
#include <visionpro/infrastructure/mvs_camera.hpp>
#include <visionpro/workflow/camera_strobe.hpp>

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
const DataType& extended_config_type(bool controls)
{
    const auto make_type=[](bool with_controls) {
        auto fields=setup_config_type().fields();
        fields.push_back({key<FieldId>("profile"),camera_profile_type(with_controls)});
        return std::get<DataType>(DataType::record(key<SchemaId>("visionpro.camera.device"),with_controls ? 8 : 7,fields));
    };
    static const auto legacy=make_type(false);
    static const auto current=make_type(true);
    return controls ? current : legacy;
}
bool has_setup_config(const DataType& type)
{
    return type==setup_config_type() || type==extended_config_type(false) || type==extended_config_type(true);
}
bool has_base_config(const DataType& type)
{
    return type==base_config_type() || has_setup_config(type);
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
    if (base.setup.profile.controls != CameraDeviceControls{}) items.emplace_back("设备控制");
    for(const auto& setting:base.setup.profile.settings)
        if (!camera_control_legacy_key(setting.key)) items.push_back(setting.key);
    return items;
}

Result<std::monostate> CameraDevice::start_stream(CameraMode)
{ return error(ErrorCode::MissingCapability,"设备未提供独立采集控制。"); }
Result<std::monostate> CameraDevice::pulse_output()
{ return error(ErrorCode::MissingCapability,"设备未提供软件 IO 输出。"); }
Result<std::monostate> CameraDevice::user_set(bool)
{ return error(ErrorCode::MissingCapability,"此设备未提供用户集 1。"); }
Result<CameraCapabilities> CameraDevice::refresh_features() const
{ return error(ErrorCode::MissingCapability, "此设备未提供实时属性目录。"); }
Result<std::monostate> CameraDevice::write_feature(const CameraFeatureSetting&, std::stop_token)
{ return error(ErrorCode::MissingCapability, "此设备不支持实时修改属性。"); }
Result<std::monostate> CameraDevice::set_trigger(CameraMode, const std::optional<std::string>&,
    std::optional<double>, std::stop_token)
{ return error(ErrorCode::MissingCapability, "此设备不支持触发配置。"); }

struct SimulatedCamera::State {
    std::mutex capture_mutex;
    std::mutex mutex;
    std::condition_variable_any changed;
    std::uint64_t sequence{};
    std::uint64_t generation{};
    std::uint64_t acquisition_failures{};
    bool connected{true};
    bool opened{}, valid{}, acquiring{};
    std::optional<std::int64_t> output_failure;
    std::optional<std::string> last_output_line;
    bool last_output_inverted{};
    CameraControlState controls(std::string_view line, bool line_scan) const;
    std::chrono::milliseconds connect_latency{};
    bool connecting{};
    ConnectionCounts counts;
    CameraBaseSettings base;
    CameraSetup hardware;
    CameraMode trigger_mode{CameraMode::Continuous};
    std::string trigger_source{"Line0"};
    std::optional<std::int64_t> software_command_failure;
    std::optional<std::uint64_t> pending_software_frame;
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
    bool multicast_supported{true};
    bool waiting{};
    bool pulse{};
    std::optional<std::uint64_t> pulse_number;
    std::optional<std::int64_t> failure;
    std::optional<std::int64_t> finish_failure;
    std::optional<std::int64_t> restore_failure;
    std::optional<std::int64_t> feature_failure, user_set_failure;
    CameraCapabilities directory(bool line_scan) const;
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
void SimulatedCamera::fail_next_feature(std::int64_t native_code)
{
    std::lock_guard lock(state_->mutex);
    state_->feature_failure = native_code;
}
void SimulatedCamera::fail_next_user_set(std::int64_t native_code)
{
    std::lock_guard lock(state_->mutex);
    state_->user_set_failure = native_code;
}
void SimulatedCamera::fail_next_software_command(std::int64_t native_code)
{
    std::lock_guard lock(state_->mutex);
    state_->software_command_failure = native_code;
}
void SimulatedCamera::set_multicast_supported(bool supported)
{
    std::lock_guard lock(state_->mutex);
    state_->multicast_supported = supported;
}
bool SimulatedCamera::acquiring() const {const std::lock_guard lock(state_->mutex);return state_->acquiring;}
Result<std::monostate> SimulatedCamera::start_stream(CameraMode mode) {
    std::lock_guard lock(state_->mutex);
    if(!state_->valid)return simulated_error(1001);
    if (mode == CameraMode::Software && state_->base.setup.profile.locator.role == CameraAccessRole::MulticastMonitor) {
        return error(ErrorCode::InputUnavailable, "监听角色不能发出软件触发。");
    }
    state_->trigger_mode = mode;
    if (mode == CameraMode::Hardware) {
        state_->trigger_source = state_->base.trigger_line.value_or(state_->loaded_line.value_or("Line0"));
    } else if (mode == CameraMode::Software) { state_->trigger_source = "Software"; }
    state_->acquiring=true;
    return std::monostate{};
}
CameraControlState SimulatedCamera::State::controls(std::string_view selected, bool line_scan) const
{
    CameraControlState result;
    result.lines = {"Line0", "Line1", "Line2"};
    result.outputs = {"Line1", "Line2"};
    result.line = selected;
    const auto& profile = hardware.profile.controls;
    const bool editable = base.setup.profile.locator.role != CameraAccessRole::MulticastMonitor;
    if (!selected.empty()) {
        const auto it = std::ranges::find(profile.lines, selected, &CameraLineSettings::id);
        const CameraLineSettings empty{};
        const auto& line = it == profile.lines.end() ? empty : *it;
        const bool output = std::ranges::find(result.outputs, selected) != result.outputs.end();
        const bool strobe = line.mode == CameraLineMode::Strobe;
        const bool software = line.source == CameraOutputSource::SoftwareTrigger;
        result.mode = CameraFeature{"LineMode","IO 模式","",std::string(strobe ? "Strobe" : "Input"),
            editable && output && !acquiring, {}, {}, {"Input", "Strobe"}};
        if (output) {
            if (strobe || software) {
                const bool high = profile.active_line != selected || profile.active_high.value_or(true);
                result.active_high = CameraFeature{"ActiveHigh","有效电平","",high,editable && !acquiring};
            }
            if (!line_scan) {
                result.source = CameraFeature{"LineSource","输出源","",std::string(software ? "SoftwareTrigger" : "Off"),
                    editable && !acquiring, {}, {}, {"Off", "SoftwareTrigger"}};
                result.inverted = CameraFeature{"LineInverter","反相输出","",line.inverted.value_or(false),
                    editable && software && !acquiring};
                result.can_pulse = editable && software;
            }
        }
    }
    if (!line_scan) {
        const auto& light = profile.light;
        const bool on = light.enabled.value_or(false);
        const bool strobe = light.mode == CameraLightMode::Strobe;
        result.light_enabled = CameraFeature{"LightEnable","光源使能","",on,editable};
        result.light_mode = CameraFeature{"LightMode","光源模式","",std::string(strobe ? "Strobe" : "Constant"),
            editable && on, {}, {}, {"Strobe", "Constant"}};
        const bool timing = editable && on && strobe;
        result.delay_us = CameraFeature{"LightDelay","延迟时间","µs",light.delay_us.value_or(0.),timing,0,1000000};
        result.duration_us = CameraFeature{"LightDuration","持续时间","µs",light.duration_us.value_or(1.),timing,1,1000000};
        result.advance_us = CameraFeature{"LightAdvance","提前时间","µs",light.advance_us.value_or(0.),timing,0,1000000};
    }
    return result;
}

Result<CameraControlState> SimulatedCamera::device_controls(std::string_view line,
    std::optional<CameraControlChange> change, std::stop_token stop)
{
    std::lock_guard lock(state_->mutex);
    if (!state_->valid) return simulated_error(1001);
    if (stop.stop_requested()) return simulated_error(1003);
    auto state = state_->controls(line, line_scan_);
    if (!line.empty() && std::ranges::find(state.lines, line) == state.lines.end())
        return error(ErrorCode::MissingCapability, "线路不存在。");
    if (!change) return state;
    const auto* field = camera_control_field(state, change->field);
    if (!field || !field->writable) return error(ErrorCode::InputUnavailable, "当前设备控制参数不可写。");
    const auto& value = change->value;
    if (const auto* n = std::get_if<double>(&value); n && (!std::isfinite(*n) ||
        (field->minimum && *n < *field->minimum) || (field->maximum && *n > *field->maximum)))
        return error(ErrorCode::ConstraintViolation, "光源时间超出设备范围。");
    if (const auto* choice = std::get_if<std::string>(&value); choice &&
        (std::ranges::find(field->choices, *choice) == field->choices.end() ||
            ((*choice == "Strobe" || *choice == "SoftwareTrigger") && change->field != CameraControlField::LightMode &&
                state_->trigger_mode == CameraMode::Hardware && state_->trigger_source == line)))
        return error(ErrorCode::ConstraintViolation, "不支持该选项或线路已用作触发源：" + std::string(line));
    if (auto code = std::exchange(state_->feature_failure, {})) return simulated_error(*code);
    if (value.index() != field->current.index()) return error(ErrorCode::ConstraintViolation, "参数类型错误。");
    // Model the device write separately from the software recipe.
    using enum CameraControlField;
    switch (change->field) {
    case Mode: state.mode->current = value; break;
    case Source: state.source->current = value; break;
    case Inverted: state.inverted->current = value; break;
    case ActiveHigh: state.active_high->current = value; break;
    case LightEnabled: state.light_enabled->current = value; break;
    case LightMode: state.light_mode->current = value; break;
    case Delay: state.delay_us->current = value; break;
    case Duration: state.duration_us->current = value; break;
    case Advance: state.advance_us->current = value; break;
    }
    auto& physical = state_->hardware.profile.controls;
    auto result = merge_camera_control(physical, *change, state);
    if (auto* failure = std::get_if<Diagnostic>(&result)) return *failure;
    ++state_->counts.writes;
    return state_->controls(line, line_scan_);
}

void SimulatedCamera::fail_next_output_command(std::int64_t code)
{
    std::lock_guard lock(state_->mutex);
    state_->output_failure = code;
}

Result<std::monostate> SimulatedCamera::pulse_output()
{
    return error(ErrorCode::InputUnavailable, "手动输出必须指定线路。");
}

Result<std::monostate> SimulatedCamera::pulse_output(std::string_view line, std::stop_token stop)
{
    std::lock_guard lock(state_->mutex);
    if (!state_->valid) return simulated_error(1001);
    const auto actual = state_->controls(line, line_scan_);
    if (!actual.can_pulse) return error(ErrorCode::InputUnavailable, "当前线路不允许手动输出。");
    if (stop.stop_requested()) return simulated_error(1003);
    ++state_->counts.output_commands;
    state_->last_output_line = line;
    state_->last_output_inverted = std::get<bool>(actual.inverted->current);
    if (auto code = std::exchange(state_->output_failure, {})) {
        auto failure = simulated_error(*code);
        failure.external->operation = "LineTriggerSoftware";
        failure.message = "电平触发结果未知，未重试。";
        return failure;
    }
    return std::monostate{};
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
    std::lock_guard lock(state_->mutex);
    auto observed = state_->observation;
    observed.last_output_line = state_->last_output_line;
    observed.last_output_inverted = state_->last_output_inverted;
    return observed;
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
    state_->pending_software_frame.reset();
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

CameraIdentity SimulatedCamera::identity() const
{
    if (!connected()) { return {}; }
    return {line_scan_ ? "SIM-002" : "SIM-001", "SimulatedCamera"};
}

SimulatedCamera::ConnectionCounts SimulatedCamera::connection_counts() const
{
    const std::lock_guard lock(state_->mutex);
    return state_->counts;
}
namespace {
constexpr std::array<std::string_view, 4> bayer_qualities{"Quick", "Balance", "Optimal", "OptimalPlus"};
bool supports_strobe(const CameraCapabilities& caps, unsigned count)
{
    return !count || std::ranges::find(caps.strobe_counts, count) != caps.strobe_counts.end();
}

const CameraControlCapability simulated_exposure{10.0,1000000.0,"µs",true,true};
const CameraControlCapability simulated_gain{-12.0,48.0,"dB",true,true};

bool outside_range(const std::optional<double>& value, const CameraControlCapability& limits)
{
    return value && (!std::isfinite(*value) || (limits.minimum && *value < *limits.minimum) ||
        (limits.maximum && *value > *limits.maximum));
}

CameraCapabilities simulated_capabilities(const CameraBaseSettings& base,bool line_scan)
{
    CameraCapabilities caps{simulated_exposure,simulated_gain,{"Line0","Line1","Line2"},true,
        CameraAxis{1,4096,1},CameraAxis{1,4096,1},{"Mono8","RGB8Packed","BGR8Packed","BayerRG8","BayerBG8","BayerGR8","BayerGB8"},{1,1000,"Hz"},{0,1000000,"µs"},true,true};
    caps.role=base.setup.profile.locator.role;
    for (unsigned count : {1u, 2u, 3u}) {
        if (base.setup.height.value_or(2) % count == 0) caps.strobe_counts.push_back(count);
    }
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
    caps.features.push_back({"DeviceUserID", "设备用户标识", "", std::string{}, true});
    caps.features.push_back({"Width", "图像宽度", "px", double(base.setup.width.value_or(2)), true, 1, 4096, {}, true, 1});
    caps.features.push_back({"Height", "图像高度", "px", double(base.setup.height.value_or(2)), true, 1, 4096, {}, true, 1});
    caps.features.push_back({"PixelFormat", "像素格式", "", base.setup.pixel_format.value_or("Mono8"),
        true, {}, {}, caps.pixel_formats});
    caps.features.push_back({"BayerQuality", "Bayer 插值", "",
        std::string(bayer_qualities[static_cast<unsigned>(base.setup.profile.bayer)]),
        base.setup.pixel_format.value_or("").starts_with("Bayer"), {}, {}, {"Quick","Balance","Optimal","OptimalPlus"}});
    if (!line_scan) {
        const auto rate = base.setup.frame_rate.value_or(100);
        caps.features.push_back({"AcquisitionFrameRate", "目标帧率", "Hz", rate, true, 1, 1000});
        caps.features.push_back({"ResultingFrameRate", "实际帧率", "Hz", rate, false});
    }
    const auto automatic = [&](const char* name, const char* label, CameraControlMode mode) {
        caps.features.push_back({name, label, "", std::string(mode == CameraControlMode::Continuous ? "Continuous" : "Off"),
            true, {}, {}, {"Off","Once","Continuous"}});
    };
    automatic("ExposureAuto", "自动曝光", base.exposure.mode);
    caps.features.push_back({"ExposureTime", "曝光", "µs", base.exposure.value.value_or(1000),
        base.exposure.mode != CameraControlMode::Continuous, caps.exposure.minimum, caps.exposure.maximum});
    automatic("GainAuto", "自动增益", base.gain.mode);
    caps.features.push_back({"Gain", "增益", "dB", base.gain.value.value_or(0),
        base.gain.mode != CameraControlMode::Continuous, caps.gain.minimum, caps.gain.maximum});
    for (auto& f : caps.features) {
        if (f.key == "DeviceUserID") {
            const auto setting = std::ranges::find(base.setup.profile.settings, f.key, &CameraFeatureSetting::key);
            if (setting != base.setup.profile.settings.end()) { f.current = setting->value; }
            f.category = "DeviceControl";
        } else if (f.key == "Width" || f.key == "Height" || f.key == "PixelFormat" || f.key == "BayerQuality") {
            f.category = "ImageFormatControl";
        } else if (f.key.starts_with("Line") || f.key.starts_with("Light") || f.key == "ActiveHigh") {
            f.category = "DigitalIOControl";
        } else {
            f.category = f.key.starts_with("Acquisition") || f.key.starts_with("Resulting") ?
                "AcquisitionControl" : "AnalogControl";
        }
        if (caps.role == CameraAccessRole::MulticastMonitor) { f.writable = false; }
    }
    if (caps.role == CameraAccessRole::MulticastMonitor) {
        caps.user_set_load = caps.user_set_save = caps.software_output = false;
    }
    if (line_scan) {
        auto target = std::ranges::find(caps.features, "AcquisitionLineRate", &CameraFeature::key);
        auto actual = std::ranges::find(caps.features, "ResultingLineRate", &CameraFeature::key);
        actual->current = target->current;
    }
    return caps;
}

void set_property(std::vector<CameraFeatureSetting>& settings, const CameraFeatureSetting& change)
{
    auto found = std::ranges::find(settings, change.key, &CameraFeatureSetting::key);
    if (found == settings.end()) { settings.push_back(change); }
    else { found->value = change.value; }
}
}

CameraCapabilities SimulatedCamera::State::directory(bool line_scan) const
{
    CameraBaseSettings values;
    values.setup = hardware;
    values.setup.profile.locator = base.setup.profile.locator;
    values.setup.profile.bayer = base.setup.profile.bayer;
    values.exposure = {continuous_exposure ? CameraControlMode::Continuous : CameraControlMode::Fixed, exposure};
    values.gain = {continuous_gain ? CameraControlMode::Continuous : CameraControlMode::Fixed, gain};
    auto caps = simulated_capabilities(values, line_scan);
    caps.multicast = multicast_supported;
    caps.stream_use = acquiring ? CameraStreamUse::Manual : CameraStreamUse::Idle;
    caps.trigger_mode = trigger_mode;
    if (trigger_mode == CameraMode::Software || trigger_mode == CameraMode::Hardware) {
        caps.trigger_source = trigger_source;
    }
    caps.trigger_delay_us = hardware.trigger_delay_us.value_or(0.);
    std::erase_if(caps.trigger_lines, [&](const auto& id) {
        const auto& lines = hardware.profile.controls.lines;
        auto found = std::ranges::find(lines, id, &CameraLineSettings::id);
        return found != lines.end() && (found->mode == CameraLineMode::Strobe ||
            found->source == CameraOutputSource::SoftwareTrigger);
    });
    caps.trigger_software = caps.role != CameraAccessRole::MulticastMonitor;
    caps.trigger_writable = caps.trigger_software && !acquiring;
    if (!caps.trigger_writable) { caps.trigger_delay = {}; }
    caps.user_set_save &= !acquiring;
    const auto gamma = std::ranges::find(caps.features, "GammaEnable", &CameraFeature::key);
    const auto selector = std::ranges::find(caps.features, "GammaSelector", &CameraFeature::key);
    const bool enabled = std::get<bool>(gamma->current);
    const bool user = std::get<std::string>(selector->current) == "User";
    for (auto& f : caps.features) {
        if (f.key == "Gamma") { f.writable &= enabled && user; }
        if (f.key == "GammaSelector") { f.writable &= enabled; }
        if (f.key.starts_with("AutoGain")) { f.writable &= continuous_gain; }
        if (f.key == "Width" || f.key == "Height" || f.key == "PixelFormat") { f.writable &= !acquiring; }
        if (f.category == "DigitalIOControl") { f.writable = false; }
    }
    return caps;
}

CameraCapabilities SimulatedCamera::capabilities() const
{
    std::lock_guard lock(state_->mutex);
    return state_->directory(line_scan_);
}

Result<CameraCapabilities> SimulatedCamera::refresh_features() const
{
    std::lock_guard lock(state_->mutex);
    if (!state_->valid) { return simulated_error(1001); }
    return state_->directory(line_scan_);
}

Result<std::monostate> SimulatedCamera::set_trigger(CameraMode mode, const std::optional<std::string>& line,
    std::optional<double> delay, std::stop_token stop)
{
    std::lock_guard lock(state_->mutex);
    if (!state_->valid) { return simulated_error(1001); }
    if (stop.stop_requested()) { return simulated_error(1003); }
    const auto caps = state_->directory(line_scan_);
    if (!caps.trigger_writable) { return error(ErrorCode::InputUnavailable, "当前连接不能修改触发设置。"); }
    if (mode == CameraMode::Hardware) {
        if (!line || std::ranges::find(caps.trigger_lines, *line) == caps.trigger_lines.end()) {
            return error(ErrorCode::MissingCapability, "该相机不支持指定的硬触发源。");
        }
        if (delay && (!std::isfinite(*delay) || *delay < 0 || *delay > 1000000)) {
            return error(ErrorCode::ConstraintViolation, "触发延迟超出相机范围。");
        }
        state_->trigger_source = *line;
        state_->base.trigger_line = line;
        if (delay) { state_->hardware.trigger_delay_us = state_->base.setup.trigger_delay_us = delay; }
    } else if (mode == CameraMode::Software) { state_->trigger_source = "Software"; }
    else if (mode != CameraMode::Continuous && mode != CameraMode::Single) {
        return error(ErrorCode::InvalidEnumValue, "相机触发模式无效。");
    }
    state_->trigger_mode = mode;
    return std::monostate{};
}

Result<std::monostate> SimulatedCamera::write_feature(const CameraFeatureSetting& change, std::stop_token stop)
{
    std::lock_guard lock(state_->mutex);
    auto& s = *state_;
    if (!s.valid) { return simulated_error(1001); }
    if (stop.stop_requested()) { return simulated_error(1003); }
    const auto checked = validate_camera_feature(s.directory(line_scan_), change);
    if (const auto* d = std::get_if<Diagnostic>(&checked)) { return *d; }
    const auto& [name, value] = change;
    if (name == "BayerQuality") {
        auto selected = std::ranges::find(bayer_qualities, std::get<std::string>(value));
        s.base.setup.profile.bayer = static_cast<BayerQuality>(selected - bayer_qualities.begin());
        return std::monostate{};
    }
    ++s.counts.writes;
    if (const auto failure = std::exchange(s.feature_failure, {})) {
        auto d = simulated_error(*failure);
        d.external->operation = name;
        return d;
    }
    if (name == "ExposureAuto" || name == "GainAuto") {
        const auto& mode = std::get<std::string>(value);
        const bool exposure = name == "ExposureAuto";
        auto& continuous = exposure ? s.continuous_exposure : s.continuous_gain;
        auto& level = exposure ? s.exposure : s.gain;
        continuous = mode == "Continuous";
        if (mode == "Once") { ++(exposure ? s.exposure_once_commands : s.gain_once_commands); }
        if (mode != "Off") { level = exposure ? 1200.0 + s.sequence % 100 : 1.0; }
    } else if (name == "ExposureTime") { s.exposure = std::get<double>(value); }
    else if (name == "Gain") { s.gain = std::get<double>(value); }
    else if (name == "Width") { s.hardware.width = static_cast<int>(std::get<double>(value)); }
    else if (name == "Height") { s.hardware.height = static_cast<int>(std::get<double>(value)); }
    else if (name == "PixelFormat") { s.hardware.pixel_format = std::get<std::string>(value); }
    else if (name == "AcquisitionFrameRate") { s.hardware.frame_rate = std::get<double>(value); }
    else { set_property(s.hardware.profile.settings, change); }
    return merge_camera_feature(s.base, change, s.directory(line_scan_));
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
    if (state_->acquiring) { return error(ErrorCode::InputUnavailable, "请先停止采集。"); }
    ++(save ? state_->counts.saves : state_->counts.loads);
    if (const auto failure = std::exchange(state_->user_set_failure, {})) {
        auto d = simulated_error(*failure);
        d.external->operation = save ? "UserSetSave" : "UserSetLoad";
        return d;
    }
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
    ++state_->counts.applications;
    auto valid = validate_base(base);
    if (std::holds_alternative<Diagnostic>(valid)) { return valid; }
    auto caps = simulated_capabilities(CameraBaseSettings{},line_scan_);
    const auto& profile=base.setup.profile;
    auto controls = state_->hardware.profile.controls;
    const auto& requested = profile.controls;
    const auto output = [](const std::string& id) { return id == "Line1" || id == "Line2"; };
    for (const auto& line : requested.lines) {
        if (!output(line.id) || (line_scan_ && (line.source || line.inverted)))
            return error(ErrorCode::MissingCapability, "相机线路不支持指定的设置：" + line.id);
        auto it = std::ranges::find(controls.lines, line.id, &CameraLineSettings::id);
        auto& actual = it == controls.lines.end() ? controls.lines.emplace_back(CameraLineSettings{line.id}) : *it;
        if (line.mode) actual.mode = line.mode;
        if (line.source) actual.source = line.source;
        if (line.inverted) actual.inverted = line.inverted;
    }
    if (requested.active_line) {
        if (!output(*requested.active_line)) return error(ErrorCode::MissingCapability, "无可用的有效电平控制线路。");
        controls.active_high = requested.active_high;
        controls.active_line = requested.active_line;
    }
    const auto& light = requested.light;
    if (line_scan_ && light != CameraLightSettings{}) return error(ErrorCode::MissingCapability, "设备不支持光源控制。");
    if (light.delay_us.value_or(0.) > 1000000 || light.advance_us.value_or(0.) > 1000000 ||
        light.duration_us.value_or(1.) < 1 || light.duration_us.value_or(1.) > 1000000)
        return error(ErrorCode::ConstraintViolation, "光源时间超出设备范围。");
    if (light.enabled) controls.light.enabled = light.enabled;
    if (light.mode) controls.light.mode = light.mode;
    if (light.delay_us) controls.light.delay_us = light.delay_us;
    if (light.duration_us) controls.light.duration_us = light.duration_us;
    if (light.advance_us) controls.light.advance_us = light.advance_us;
    for(const auto& setting:profile.settings){
        if (camera_control_legacy_key(setting.key)) continue;
        auto feature=std::ranges::find(caps.features,setting.key,&CameraFeature::key);
        if(feature==caps.features.end()||!feature->writable||feature->current.index()!=setting.value.index())
            return error(ErrorCode::MissingCapability,"属性不可写或类型不匹配："+setting.key);
        if(auto v=std::get_if<double>(&setting.value);v && ((feature->minimum && *v<*feature->minimum)||(feature->maximum && *v>*feature->maximum)))
            return error(ErrorCode::ConstraintViolation,"属性数值超出设备范围："+setting.key);
        if(auto v=std::get_if<std::string>(&setting.value);v && !feature->choices.empty() && std::ranges::find(feature->choices,*v)==feature->choices.end())
            return error(ErrorCode::ConstraintViolation,"设备不支持该选项："+setting.key);
    }
    if (outside_range(base.exposure.value, caps.exposure) || outside_range(base.gain.value, caps.gain) ||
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
    h.profile.controls = std::move(controls);
    for (const auto& property : profile.settings)
        if (!camera_control_legacy_key(property.key)) set_property(h.profile.settings, property);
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
    if (request.strobe_channels && state_->hardware.height.value_or(2) % request.strobe_channels) {
        return error(ErrorCode::InvalidImage, "模拟频闪帧高度不能按所选路数整分。");
    }
    if(state_->base.setup.profile.locator.role==CameraAccessRole::MulticastMonitor &&
       (request.mode==CameraMode::Software||request.controls.exposure_us||request.controls.gain))return error(ErrorCode::InputUnavailable,"监听角色不能触发或写参数。");
    if (outside_range(request.controls.exposure_us, simulated_exposure) || outside_range(request.controls.gain, simulated_gain))
        return error(ErrorCode::ConstraintViolation, "本轮曝光或增益超出设备支持的范围。");
    state_->acquiring=true;
    state_->trigger_mode = request.mode;
    if (request.mode == CameraMode::Software) {
        if (stop.stop_requested()) { return simulated_error(1003); }
        state_->trigger_source = "Software";
        if (state_->pending_software_frame) {
            ++state_->counts.discarded_software_frames;
            state_->pending_software_frame.reset();
        }
        if (stop.stop_requested() || (request.still_enabled && !request.still_enabled())) {
            return error(ErrorCode::SourceCancelled, "流程已停用，未发送软触发命令。");
        }
        ++state_->counts.software_triggers;
        if (auto failed = std::exchange(state_->software_command_failure, {})) {
            auto issue = simulated_error(*failed);
            issue.code = ErrorCode::InvalidResource;
            issue.external->operation = "TriggerSoftware";
            return issue;
        }
    }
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
        auto issue = capture_failure(code);
        if (code == 1002 && request.mode == CameraMode::Software) {
            issue.location.resource = request.source;
            issue.software_trigger_timeout = SoftwareTriggerFrameTimeout{request.timeout};
            state_->pending_software_frame = state_->counts.software_triggers;
        }
        return issue;
    }
    if (state_->sequence == std::numeric_limits<std::uint64_t>::max()) {
        return error(ErrorCode::IdentityExhausted, "Simulated camera frame sequence exhausted.");
    }
    const auto sequence = ++state_->sequence;
    if (request.mode == CameraMode::Software) {
        device_frame_number = sequence + state_->counts.discarded_software_frames;
    }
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
    // Model a single line-interleaved sensor buffer. Each exposure has a
    // distinct intensity, and the unsplit main image retains every line.
    const auto count = request.strobe_channels;
    if (count > 1) {
        for (std::size_t row = 0; row < layout.height; ++row) {
            const auto offset = static_cast<std::byte>((row % count) * 53);
            for (auto& pixel : std::span(state_->buffer).subspan(row * stride, stride)) pixel ^= offset;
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
    for (unsigned channel = 0; channel < count; ++channel) {
        const ImageLayout plane{layout.width, layout.height / count, stride, layout.format};
        std::vector<std::byte> pixels(plane.height * stride);
        for (std::size_t row = 0; row < plane.height; ++row) {
            std::copy_n(state_->buffer.data() + (row * count + channel) * stride, stride, pixels.data() + row * stride);
        }
        auto captured=ImageHandle::copy(plane,pixels,request.coordinates);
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
        const bool controls=std::get<ConfigValue>(profile).type()==camera_profile_type(true);
        fields.push_back({key<FieldId>("profile"),std::get<ConfigValue>(std::move(profile))});
        return ConfigValue::record(extended_config_type(controls),fields);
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
        && device->configuration.type() != acquisition_config_type() && device->configuration.type() != managed_config_type()
        && !has_base_config(device->configuration.type())) {
        return error(ErrorCode::IncompatibleSchemaVersion, "Expected visionpro.camera.device version 1 through 8.");
    }
    const auto& serial = *device->configuration.field(key<FieldId>("serial"))->as_string();
    if (!valid_serial(serial)) { return error(ErrorCode::InvalidResource, "Saved camera serial is empty or contains an embedded null."); }
    return serial;
}

Result<unsigned> camera_strobe_channels(const ResourceDefinition& resource)
{
    const auto serial = camera_serial(resource);
    if (const auto* failure = std::get_if<Diagnostic>(&serial)) { return *failure; }
    return workflow::configured_strobe_channels(std::get<DeviceResource>(resource.location));
}

Result<std::optional<CameraAcquisitionSettings>> camera_acquisition_settings(const ResourceDefinition& resource)
{
    const auto serial = camera_serial(resource);
    if (const auto* failure = std::get_if<Diagnostic>(&serial)) { return *failure; }
    const auto& config = std::get<DeviceResource>(resource.location).configuration;
    if (config.type() != acquisition_config_type() && config.type() != managed_config_type() && !has_base_config(config.type())) { return std::optional<CameraAcquisitionSettings>{}; }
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
    if (config.type() != managed_config_type() && (!has_base_config(config.type()) || !*config.field(key<FieldId>("managed"))->as_bool())) {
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
    if (!has_base_config(config.type())) { return std::optional<CameraBaseSettings>{}; }
    CameraBaseSettings result;
    const auto read = [&](const char* name, const char* field, CameraControlSetting& out) {
        const auto text = config.field(key<FieldId>(name))->as_enum()->text();
        auto i = std::ranges::find(control_modes, text);
        out.mode = static_cast<CameraControlMode>(i - control_modes.begin());
        if (auto v = config.field(key<FieldId>(field))->optional_value()) { out.value = *v->as_float64(); }
    };
    read("exposure_mode","exposure_us",result.exposure); read("gain_mode","gain",result.gain);
    if (auto v = config.field(key<FieldId>("trigger_line"))->optional_value()) { result.trigger_line = *v->as_string(); }
    if (has_setup_config(config.type())) {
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
    std::chrono::milliseconds timeout, std::stop_token stop, CameraCaptureControls controls,
    std::function<bool()> still_enabled) const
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
        auto captured = connection_->device->capture({reference().id, coordinates, mode, timeout, controls,
            connection_->strobe_channels, std::move(still_enabled)}, stop);
        if (auto* failure = std::get_if<Diagnostic>(&captured)) {
            if (failure->software_trigger_timeout) { failure->software_trigger_timeout->timeout = timeout; }
            for (auto& secondary : failure->related) { secondary.location.resource = reference().id; }
            return invalid(std::move(*failure));
        }
        if (stop.stop_requested() || (!connection_->reserved && !connection_->device->connected())) {
            return invalid(error(ErrorCode::SourceCancelled, "Camera capture cancelled before publication."));
        }
        auto& frame = std::get<CameraFrame>(captured);
        if (!frame.image.frame || frame.image.frame->source != reference().id || frame.image.image.coordinate_frame() != coordinates
            || frame.timestamp_source.empty() || frame.tick_frequency_hz == 0) {
            return invalid(error(ErrorCode::InvalidImage, "Camera returned inconsistent frame identity, coordinates or time metadata."));
        }
        ImageAcquisitionInfo info{serial(), frame.timestamp_source, frame.device_frame_number, frame.device_ticks,
            frame.tick_frequency_hz, frame.lost_frames, frame.lost_packets, frame.acquire_failures, {}};
        const auto count = connection_->strobe_channels;
        const auto& main = frame.image.image;
        if (frame.strobe_images.size() != count || (count && main.height() % count)) {
            return invalid(error(ErrorCode::InvalidImage, "频闪帧路数或图像高度与相机配置不符。"));
        }
        for (const auto& channel : frame.strobe_images) {
            if (channel.frame != frame.image.frame || channel.captured_at != frame.image.captured_at) {
                return invalid(error(ErrorCode::ResultIdentityMismatch, "Strobe channel and main image come from different camera captures."));
            }
            const auto& plane = channel.image;
            if (plane.width() != main.width() || plane.height() != main.height() / count ||
                plane.format() != main.format() || plane.coordinate_frame() != main.coordinate_frame() ||
                plane.shares_storage_with(main) || std::ranges::any_of(info.strobe_channels,
                    [&](const auto& other) { return plane.shares_storage_with(other); })) {
                return invalid(error(ErrorCode::InvalidImage, "频闪子图格式、尺寸或缓冲区不符合逐行拆图要求。"));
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
    struct AcquisitionIntent {
        std::atomic_bool enabled{true};
        std::atomic_bool manual{};
    };
    struct Epoch {
        std::shared_ptr<CameraLease> physical;
        CameraIdentity identity;
        std::stop_source stopped;
        std::stop_source execution;
        std::mutex admissions;
        void invalidate() { std::lock_guard lock(admissions); stopped.request_stop(); }
        std::timed_mutex operations;
        std::mutex users;
        size_t borrowers{};
        bool streaming{};
        std::atomic_bool manual_acquisition{};
        std::shared_ptr<AcquisitionIntent> intent;
        std::atomic<CameraMode> manual_mode{CameraMode::Continuous};
        std::uint64_t generation{};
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
            return device.start_stream(manual_mode.load());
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
        // Guarded by users. The software recipe is independent of live values:
        // discarding a dialog never sends compensating commands to the camera.
        CameraBaseSettings software;
        std::uint64_t software_revision{};
        std::optional<CameraBaseSettings> readback;
        std::optional<CameraMode> live_trigger;
        bool matches_recipe(const CameraBaseSettings& next) const {
            const auto matches = [&](CameraBaseSettings prior) {
                prior.setup.load_user_set = next.setup.load_user_set;
                prior.setup.profile.favorites = next.setup.profile.favorites;
                prior.setup.profile.category = next.setup.profile.category;
                prior.setup.profile.load_wait_ms = next.setup.profile.load_wait_ms;
                prior.setup.batch_size = next.setup.batch_size;
                prior.setup.batch_wait = next.setup.batch_wait;
                prior.setup.profile.buffer_capacity = next.setup.profile.buffer_capacity;
                return prior == next;
            };
            return matches(software) || (readback && matches(*readback));
        }
        CameraStreamUse use() const {
            return borrowers ? CameraStreamUse::Production : preview_owner || diagnostic ? CameraStreamUse::Preview :
                manual_acquisition ? CameraStreamUse::Manual : CameraStreamUse::Idle;
        }
        CameraCapabilities permissions() const {
            auto caps = capabilities;
            caps.stream_use = use();
            const bool restricted = caps.role == CameraAccessRole::MulticastMonitor ||
                caps.stream_use == CameraStreamUse::Production;
            if (restricted || caps.stream_use != CameraStreamUse::Idle) {
                caps.user_set_save = false;
                caps.trigger_writable = false;
                caps.trigger_delay = {};
            }
            for (auto& f : caps.features) {
                if (restricted || !f.readable || (caps.stream_use != CameraStreamUse::Idle &&
                    (f.key == "Width" || f.key == "Height" || f.key == "PixelFormat"))) { f.writable = false; }
            }
            return caps;
        }
        std::uint64_t disconnected_generation{};
    };

    // Each borrower is bound to precisely one physical connection generation.
    struct Access final : CameraDevice {
        Access(std::shared_ptr<Epoch> current, bool stream)
            : epoch(std::move(current)), execution(epoch->execution.get_token()), trigger(stream) {}
        ~Access() override { close(); }
        Result<std::monostate> connect() override
        { return error(ErrorCode::InvalidState, "Only the solution may connect a camera."); }
        Result<std::monostate> apply_base(const CameraBaseSettings&) override
        { return error(ErrorCode::InvalidState, "Only the solution may change camera settings."); }
        bool connected() const override { return !execution.stop_requested() && !epoch->stopped.stop_requested(); }
        Result<CameraFrame> capture(const CameraCaptureRequest& req, std::stop_token caller) override
        {
            std::stop_source combined;
            const auto cancel = [&] { combined.request_stop(); };
            std::stop_callback stop_caller(caller, cancel);
            std::stop_callback stop_session(epoch->stopped.get_token(), cancel);
            std::stop_callback stop_execution(execution, cancel);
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
            request.first_stream_wait = trigger && std::exchange(first_wait, false);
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
                if (auto* issue = std::get_if<Diagnostic>(&halted)) {
                    epoch->invalidate();
                    if (auto* primary = std::get_if<Diagnostic>(&result)) {
                        primary->related.push_back(*issue);
                        return *primary;
                    }
                    return *issue;
                }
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
                if (epoch->physical && connected()) {
                    result = epoch->restore_acquisition();
                    if (std::holds_alternative<Diagnostic>(result)) { epoch->invalidate(); }
                }
            }
            std::lock_guard users(epoch->users);
            if (execution.stop_requested()) { return result; }
            --epoch->borrowers;
            if (trigger) { epoch->streaming = false; }
            return result;
        }
        void close() noexcept override { try { (void)finish(); } catch (...) {} }
        std::shared_ptr<Epoch> epoch;
        std::stop_token execution;
        std::uint64_t last_capture{};
        bool trigger{}, finished{}, first_wait{true};
    };

    struct Debug final : CameraDebugSession {
        Debug(std::shared_ptr<Epoch> e, ResourceId source) : epoch(std::move(e)), id(source),
            device(epoch->physical->connection_->device), config_generation(epoch->configuration_generation.load()) {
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
        CameraIdentity identity() const override { return epoch->identity; }
        bool current() const override { return same_connection() && device->connected(); }
        CameraCapabilities capabilities() const override {
            std::lock_guard lock(epoch->users);
            return epoch->permissions();
        }
        Diagnostic failure(ErrorCode code, std::string reason) const {
            auto d = error(code, std::move(reason));
            d.location.resource = id;
            return d;
        }
        Result<CameraCapabilities> read_locked() const {
            if (!current()) { return failure(ErrorCode::SourceCancelled, "当前相机连接已失效。"); }
            auto result = device->refresh_features();
            if (auto* d = std::get_if<Diagnostic>(&result)) { d->location.resource = id; return *d; }
            if (!current()) { return failure(ErrorCode::SourceCancelled, "读取相机属性时连接已失效。"); }
            epoch->capabilities = std::get<CameraCapabilities>(std::move(result));
            return epoch->permissions();
        }
        Result<CameraCapabilities> refresh_features() const override {
            std::unique_lock io(epoch->operations, std::defer_lock);
            if (!io.try_lock_for(30ms)) {
                // A frame wait can span several refresh ticks. Keep the last
                // measured values and re-evaluate access against the live owner.
                std::lock_guard users(epoch->users);
                if (same_connection() && (epoch->borrowers || epoch->diagnostic || epoch->preview_owner))
                    return epoch->permissions();
                return failure(ErrorCode::InputUnavailable, "相机正忙，请在取帧间隙刷新。");
            }
            std::lock_guard users(epoch->users);
            return read_locked();
        }
        Result<CameraCapabilities> write_feature(const CameraFeatureSetting& change, std::stop_token stop) override {
            std::stop_source interruption;
            const auto cancel = [&] { interruption.request_stop(); };
            std::stop_callback stopped(stop, cancel);
            std::stop_callback disconnected(epoch->stopped.get_token(), cancel);
            const auto cancelled = [&] { return failure(ErrorCode::SourceCancelled, "相机参数写入已取消或连接已失效。"); };
            const auto busy = [&] { return failure(ErrorCode::InputUnavailable, "生产采集期间不能写入相机参数。"); };
            std::unique_lock io(epoch->operations, std::defer_lock);
            do {
                if (!same_connection() || interruption.stop_requested()) { return cancelled(); }
                std::lock_guard users(epoch->users);
                if (epoch->borrowers) { return busy(); }
            } while (!io.try_lock_for(10ms));
            std::lock_guard users(epoch->users);
            if (interruption.stop_requested() || !same_connection()) { return cancelled(); }
            if (epoch->borrowers) { return busy(); }
            auto before = read_locked();
            if (auto* d = std::get_if<Diagnostic>(&before)) { return *d; }
            auto checked = validate_camera_feature(std::get<CameraCapabilities>(before), change);
            if (auto* d = std::get_if<Diagnostic>(&checked)) { d->location.resource = id; return *d; }
            if (interruption.stop_requested()) { return cancelled(); }
            auto written = device->write_feature(change, interruption.get_token());
            // A device may have accepted a command even if its acknowledgement
            // failed. Read again while still serialized, never resend the write.
            if (!same_connection()) { return cancelled(); }
            auto after = read_locked();
            if (auto* d = std::get_if<Diagnostic>(&written)) { d->location.resource = id; return *d; }
            if (auto* d = std::get_if<Diagnostic>(&after)) { return *d; }
            if (interruption.stop_requested()) { return cancelled(); }
            auto projected = edit_revision == epoch->software_revision && edited ? *edited : epoch->software;
            auto merged = merge_camera_feature(projected, change, std::get<CameraCapabilities>(after));
            if (auto* d = std::get_if<Diagnostic>(&merged)) { d->location.resource = id; return *d; }
            edit_revision = epoch->software_revision;
            edited = projected;
            epoch->readback = std::move(projected);
            epoch->latest.reset();
            return after;
        }
        Result<CameraCapabilities> set_trigger(const CameraAcquisitionSettings& request,
            std::optional<std::string> line, std::optional<double> delay, std::stop_token stop) override {
            std::unique_lock io(epoch->operations, std::try_to_lock);
            if (!io) { return failure(ErrorCode::InputUnavailable, "相机取帧中，请先停止采集。"); }
            std::lock_guard users(epoch->users);
            if (epoch->use() != CameraStreamUse::Idle) {
                return failure(ErrorCode::InputUnavailable, "请先停止生产接收、预览及手动采集，再修改触发设置。");
            }
            if (request.mode < CameraMode::Single || request.mode > CameraMode::Hardware ||
                request.timeout < 1ms || request.timeout > 60s) {
                return failure(ErrorCode::ConstraintViolation, "触发模式或取帧超时无效。");
            }
            std::stop_source interruption;
            const auto cancel = [&] { interruption.request_stop(); };
            std::stop_callback stopped(stop, cancel);
            std::stop_callback disconnected(epoch->stopped.get_token(), cancel);
            const auto cancelled = [&] { return failure(ErrorCode::SourceCancelled, "相机触发设置已取消。"); };
            if (interruption.stop_requested() || !same_connection()) { return cancelled(); }
            auto before = read_locked();
            if (auto* d = std::get_if<Diagnostic>(&before)) { return *d; }
            const auto& caps = std::get<CameraCapabilities>(before);
            if (!caps.trigger_writable || caps.role == CameraAccessRole::MulticastMonitor) {
                return failure(ErrorCode::InputUnavailable, "当前设备或访问角色不能修改触发模式。");
            }
            if (request.mode == CameraMode::Hardware) {
                if (!line || std::ranges::find(caps.trigger_lines, *line) == caps.trigger_lines.end()) {
                    return failure(ErrorCode::MissingCapability, "硬触发源不可用。");
                }
                if (delay && (!caps.trigger_delay.minimum || !caps.trigger_delay.maximum ||
                    !std::isfinite(*delay) || *delay < 0 || *delay < *caps.trigger_delay.minimum ||
                    *delay > *caps.trigger_delay.maximum)) {
                    return failure(ErrorCode::ConstraintViolation, "触发延迟超出可写范围。");
                }
            } else {
                line.reset();
                delay.reset();
                if (request.mode == CameraMode::Software && !caps.trigger_software) {
                    return failure(ErrorCode::MissingCapability, "软件触发源不可用。");
                }
            }
            if (interruption.stop_requested()) { return cancelled(); }
            auto written = device->set_trigger(request.mode, line, delay, interruption.get_token());
            if (!same_connection()) { return cancelled(); }
            auto after = read_locked();
            if (auto* d = std::get_if<Diagnostic>(&written)) { d->location.resource = id; return *d; }
            if (auto* d = std::get_if<Diagnostic>(&after)) { return *d; }
            if (interruption.stop_requested()) { return cancelled(); }
            const auto& actual = std::get<CameraCapabilities>(after);
            if (actual.trigger_mode != request.mode || (line && actual.trigger_source != line) ||
                (delay && !actual.trigger_delay_us)) {
                return failure(ErrorCode::InvalidResource, "触发配置的实际回读与请求不符。");
            }
            auto projected = edit_revision == epoch->software_revision && edited ? *edited : epoch->software;
            if (line) { projected.trigger_line = actual.trigger_source; }
            if (delay) { projected.setup.trigger_delay_us = actual.trigger_delay_us; }
            edit_revision = epoch->software_revision;
            edited = projected;
            epoch->readback = std::move(projected);
            epoch->live_trigger = request.mode;
            epoch->manual_mode = request.mode;
            epoch->latest.reset();
            return after;
        }
        bool acquiring() const override { return current() && device->acquiring(); }
        bool manual_acquisition() const override { return same_connection() && epoch->manual_acquisition; }
        Result<std::monostate> stop_preview() override {
            {
                std::lock_guard users(epoch->users);
                if (epoch->preview_owner != owner) { return std::monostate{}; }
            }
            std::lock_guard gate(epoch->operations);
            return epoch->stop_preview(owner);
        }
        Result<std::monostate> set_acquisition(bool start) override {
            std::unique_lock io(epoch->operations,std::try_to_lock);
            if(!io || !current())return error(ErrorCode::InputUnavailable,"相机忙或已断开。");
            std::lock_guard users(epoch->users);
            if(epoch->borrowers || epoch->diagnostic || epoch->preview_owner)return error(ErrorCode::InputUnavailable,"请先停止占用相机的流程或预览。");
            auto result=start ? device->start_stream(epoch->manual_mode.load()) : device->stop_stream();
            if (std::holds_alternative<std::monostate>(result)) {
                std::lock_guard fence(epoch->admissions);
                if (!same_connection()) { return failure(ErrorCode::SourceCancelled, "相机连接已失效。"); }
                epoch->intent->enabled = start;
                epoch->intent->manual = start;
                epoch->manual_acquisition = start;
            }
            return result;
        }
        Result<CameraControlState> device_controls(std::string_view line, std::optional<CameraControlChange> change,
            std::stop_token stop) override {
            std::unique_lock io(epoch->operations, std::defer_lock);
            if (!io.try_lock_for(30ms)) return failure(ErrorCode::InputUnavailable, "取帧期间无法切换设备控制线路。");
            std::lock_guard users(epoch->users);
            if (stop.stop_requested() || !current()) return failure(ErrorCode::SourceCancelled, "相机连接已失效。");
            if (epoch->borrowers || epoch->diagnostic)
                return failure(ErrorCode::InputUnavailable, "相机正在取帧。");
            auto projected = edit_revision == epoch->software_revision && edited ? *edited : epoch->software;
            if (change) {
                if (epoch->capabilities.role == CameraAccessRole::MulticastMonitor || epoch->preview_owner)
                    return failure(ErrorCode::InputUnavailable, "监听或预览期间无法写入设备控制参数。");
                if (change->field <= CameraControlField::ActiveHigh && line.empty())
                    return failure(ErrorCode::ConstraintViolation, "请先选择线路。");
                const auto& saved = epoch->physical->connection_->acquisition;
                const auto effective = epoch->live_trigger.value_or(saved ? saved->mode : CameraMode::Continuous);
                if (effective == CameraMode::Hardware &&
                    ((change->field == CameraControlField::Mode && change->value == CameraFeatureValue{std::string("Strobe")}) ||
                     (change->field == CameraControlField::Source && change->value == CameraFeatureValue{std::string("SoftwareTrigger")})) &&
                    projected.trigger_line.value_or(epoch->capabilities.trigger_source.value_or("")) == line)
                    return failure(ErrorCode::ConstraintViolation, "线路 " + std::string(line) + " 正用作外部触发源。");
            }
            std::stop_source cancel;
            const auto interrupt = [&] { cancel.request_stop(); };
            std::stop_callback caller(stop, interrupt);
            std::stop_callback disconnected(epoch->stopped.get_token(), interrupt);
            auto result = device->device_controls(line, change, cancel.get_token());
            if (auto* d = std::get_if<Diagnostic>(&result)) { d->location.resource = id; return *d; }
            if (!same_connection() || cancel.stop_requested()) return failure(ErrorCode::SourceCancelled, "相机连接已失效。");
            const auto& actual = std::get<CameraControlState>(result);
            if (actual.line != line) return failure(ErrorCode::ResultIdentityMismatch, "设备返回了其他线路的信息。");
            if (change) {
                auto merged = merge_camera_control(projected.setup.profile.controls, *change, actual);
                if (auto* d = std::get_if<Diagnostic>(&merged)) { d->location.resource = id; return *d; }
                edit_revision = epoch->software_revision;
                edited = projected;
                epoch->readback = std::move(projected);
                epoch->latest.reset();
            }
            return result;
        }
        Result<std::monostate> pulse_output(std::string_view line, std::stop_token stop) override {
            std::unique_lock io(epoch->operations, std::try_to_lock);
            if (!io) return failure(ErrorCode::InputUnavailable, "相机正忙，未发出电平触发命令。");
            std::lock_guard users(epoch->users);
            if (line.empty() || !current() || epoch->borrowers || epoch->diagnostic || epoch->preview_owner ||
                epoch->capabilities.role == CameraAccessRole::MulticastMonitor)
                return failure(ErrorCode::InputUnavailable, "当前相机或线路不可输出。");
            std::stop_source cancel;
            const auto interrupt = [&] { cancel.request_stop(); };
            std::stop_callback caller(stop, interrupt);
            std::stop_callback disconnected(epoch->stopped.get_token(), interrupt);
            auto sent = device->pulse_output(line, cancel.get_token());
            if (auto* d = std::get_if<Diagnostic>(&sent)) d->location.resource = id;
            return sent;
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
                return error(ErrorCode::InputUnavailable,"相机正由流程或预览使用，暂时无法读取当前参数。");
            return device->current_settings();
        }
        Result<std::monostate> save_user_set() override {
            std::unique_lock io(epoch->operations,std::try_to_lock);
            if (!io || !current()) return failure(ErrorCode::InputUnavailable,"请先停止相机采集并确认连接。");
            std::lock_guard users(epoch->users);
            if (epoch->use() != CameraStreamUse::Idle)
                return failure(ErrorCode::InputUnavailable,"请先停止本相机的采集和预览，再保存用户集。");
            auto fresh = read_locked();
            if (auto* d = std::get_if<Diagnostic>(&fresh)) { return *d; }
            if (!std::get<CameraCapabilities>(fresh).user_set_save) {
                return failure(ErrorCode::InputUnavailable, "当前设备或访问角色不允许保存用户集 1。");
            }
            auto result = device->user_set(true);
            if (auto* d = std::get_if<Diagnostic>(&result)) { d->location.resource = id; return *d; }
            if (!same_connection()) { return failure(ErrorCode::SourceCancelled, "保存用户集时连接已失效。"); }
            return result;
        }
        Result<CameraDebugFrame> next(CameraMode mode, std::chrono::milliseconds timeout, bool continuous,
            std::stop_token caller) override {
            if (!current() || caller.stop_requested()) { return error(ErrorCode::SourceCancelled,"相机调试已结束。"); }
            if (mode<CameraMode::Single || mode>CameraMode::Hardware) { return error(ErrorCode::InvalidEnumValue,"未知的调试采集模式。"); }
            if (timeout <= 0ms || timeout > 60000ms) { return error(ErrorCode::ConstraintViolation,"取帧超时必须在 1 到 60000 毫秒之间。"); }
            std::stop_source preempt;
            {
                std::lock_guard users(epoch->users);
                if (continuous && !epoch->capabilities.multicast) {
                    return failure(ErrorCode::MissingCapability, "当前相机未证实组播支持，无法实时取流。");
                }
                if (epoch->published != cursor && epoch->latest) {
                    cursor = epoch->published;
                    return CameraDebugFrame{epoch->latest, true};
                }
                if (epoch->borrowers || epoch->diagnostic || (epoch->preview_owner && epoch->preview_owner!=owner) ||
                    (continuous && !epoch->capabilities.independent_preview)) {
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
                const auto capture_mode = continuous && (mode == CameraMode::Single || mode == CameraMode::Software)
                    ? CameraMode::Continuous : mode;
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
        std::uint64_t edit_revision{};
        std::optional<CameraBaseSettings> edited;
        std::uint64_t config_generation{};
        std::uint64_t cursor{};
        std::shared_ptr<int> owner=std::make_shared<int>(0);
    };

    explicit State(ResourceDefinition def, CameraConnectionSettings policy, std::filesystem::path directory,
        std::stop_token lifetime)
        : resource(std::move(def)), solution_directory(std::move(directory)), settings(policy),
          document_lifetime(lifetime), enabled(policy.enabled)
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
        if (epoch) { next.camera_generation = epoch->generation; }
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
    Result<std::monostate> ensure_connected(std::stop_token stop)
    {
        if (live()) { return std::monostate{}; }
        if (auto old = retire(); const auto* issue = std::get_if<Diagnostic>(&old)) { return *issue; }
        initialization_failure.reset();
        auto lease = open_camera(resource,solution_directory);
        if (auto* issue = std::get_if<Diagnostic>(&lease)) { return *issue; }
        auto next = std::make_shared<Epoch>();
        next->disconnected_generation = disconnect_generation;
        next->physical = std::get<std::shared_ptr<CameraLease>>(std::move(lease));
        const auto cancelled = [&] {
            return !enabled || stop.stop_requested() || document_lifetime.stop_requested() ||
                next->disconnected_generation != disconnect_generation || (deadline && Clock::now() >= *deadline);
        };
        const auto superseded = [&] { return diagnostic(ErrorCode::SourceCancelled, "Camera open was superseded."); };
        if (cancelled()) { return superseded(); }
        auto& backend = *next->physical->connection_->device;
        auto opened = backend.connect();
        // OpenDevice may return after the operator changed selection. Do not
        // load a user set or apply settings to a late or substituted device.
        if (cancelled()) { return superseded(); }
        if (auto* issue = std::get_if<Diagnostic>(&opened)) { issue->location.resource = resource.id; return *issue; }
        next->identity = backend.identity();
        if (next->identity.serial.empty() || next->identity.model.empty() ||
            (!pinned_serial.empty() && pinned_serial != next->identity.serial)) {
            return diagnostic(ErrorCode::InvalidResource, "相机身份缺失或与原连接不符，已停止初始化。");
        }
        if (cancelled()) { return superseded(); }
        if (const auto& profile = next->physical->connection_->base) {
            auto result=profile->setup.load_user_set ? backend.user_set(false) : Result<std::monostate>{std::monostate{}};
            if (cancelled()) { return superseded(); }
            if (std::holds_alternative<std::monostate>(result)) result=backend.apply_base(*profile);
            if (auto* d=std::get_if<Diagnostic>(&result)) { d->location.resource=resource.id; initialization_failure=*d; }
            else next->physical->connection_->base_applied=true;
        }
        if (cancelled()) { return superseded(); }
        next->capabilities = backend.capabilities();
        const auto count = next->physical->connection_->strobe_channels;
        if (!initialization_failure && !supports_strobe(next->capabilities, count)) {
            initialization_failure = diagnostic(ErrorCode::MissingCapability, "当前相机未确认配置的分时频闪映射及路数。");
        }
        next->software = next->physical->connection_->base.value_or(CameraBaseSettings{});
        static std::atomic_uint64_t connection_sequence{};
        next->generation = ++connection_sequence;
        next->intent = stream_intent;
        const auto& policy = next->physical->connection_->acquisition;
        next->manual_mode = policy ? policy->mode : CameraMode::Continuous;
        acquisition_failure.reset();
        if (!initialization_failure && stream_intent->manual && stream_intent->enabled && !cancelled()) {
            auto resumed = backend.start_stream(next->manual_mode.load());
            if (auto* d = std::get_if<Diagnostic>(&resumed)) {
                d->location.resource = resource.id;
                acquisition_failure = *d;
                stream_intent->manual = stream_intent->enabled = false;
            } else {
                next->manual_acquisition = true;
            }
        }
        {
            std::lock_guard intent(intent_mutex);
            if (cancelled()) { return superseded(); }
            pinned_serial = next->identity.serial;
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
    Result<std::monostate> attempt(bool retry, std::stop_token stop = {})
    {
        const auto retries = retry ? status().reconnect_attempts + 1 : 0;
        const auto generation = disconnect_generation.load();
        auto opened = ensure_connected(stop);
        // An SDK open can finish after disable or the recovery deadline. Discard its handle.
        if (!enabled || generation != disconnect_generation || stop.stop_requested() || document_lifetime.stop_requested()) {
            (void)retire();
            publish({CameraPhase::Disabled});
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
        else { deadline.reset(); publish({CameraPhase::Connected, retries, acquisition_failure}); }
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
    void monitor(std::stop_token worker_stop)
    {
        // A document can be cancelled on the GUI thread. Only wake the worker
        // there; the worker owns blocking SDK cleanup.
        std::stop_source shutdown;
        const auto wake = [&] { shutdown.request_stop(); };
        std::stop_callback on_exit(worker_stop, wake);
        std::stop_callback on_close(document_lifetime, wake);
        const auto stop = shutdown.get_token();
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
        if (document_lifetime.stop_requested()) {
            enabled = false;
            deadline.reset();
            (void)retire();
            publish({CameraPhase::Disabled});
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
    const std::stop_token document_lifetime;
    std::string pinned_serial;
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
    std::optional<Diagnostic> acquisition_failure;
    std::shared_ptr<AcquisitionIntent> stream_intent = std::make_shared<AcquisitionIntent>();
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

Result<std::shared_ptr<ManagedCamera>> ManagedCamera::create(const ResourceDefinition& resource,
    const std::filesystem::path& directory, std::stop_token document_lifetime)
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
    return std::shared_ptr<ManagedCamera>(new ManagedCamera(std::make_unique<State>(resource,*policy,directory,document_lifetime)));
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
Result<std::monostate> ManagedCamera::connect(std::stop_token stop)
{
    std::uint64_t command;
    {
        std::lock_guard intent(state_->intent_mutex);
        if (stop.stop_requested() || state_->document_lifetime.stop_requested()) {
            return state_->diagnostic(ErrorCode::SourceCancelled, "Camera setup cancelled before connection.");
        }
        command = ++state_->command;
        if (!state_->enabled.exchange(true)) { state_->stream_intent->enabled = true; }
    }
    std::lock_guard lock(state_->management);
    {
        std::lock_guard intent(state_->intent_mutex);
        if (command != state_->command) { return state_->diagnostic(ErrorCode::SourceCancelled, "Camera connect command was superseded."); }
    }
    state_->deadline.reset();
    state_->start_worker();
    state_->detect_loss();
    state_->publish({CameraPhase::Connecting});
    // An unsuccessful first setup must not start retries behind the caller's back.
    if (!stop.stop_possible()) { state_->activated = true; }
    auto result = state_->attempt(false, stop);
    if (std::holds_alternative<std::monostate>(result)) { state_->activated = true; }
    return result;
}

Result<std::monostate> ManagedCamera::disconnect(bool require_idle, bool* accepted)
{
    std::unique_lock lock(state_->management, std::defer_lock);
    if (require_idle) {
        // Hold the same admission lock as borrow() from the check through retirement.
        lock.lock();
        if (state_->epoch) {
            std::lock_guard users(state_->epoch->users);
            if (state_->epoch->borrowers) {
                if (accepted) { *accepted = false; }
                return state_->diagnostic(ErrorCode::InputUnavailable, "请先停止占用这台相机的生产采集。");
            }
        }
    }
    if (accepted) { *accepted = true; }
    std::uint64_t command;
    {
        std::lock_guard intent(state_->intent_mutex);
        command = ++state_->command;
        state_->enabled = false;
        ++state_->disconnect_generation;
        if (auto e = state_->active_epoch.lock()) { e->invalidate(); }
        state_->stream_intent->enabled = false;
        state_->stream_intent->manual = false;
    }
    if (!lock.owns_lock()) { lock.lock(); }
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
    result.acquisition_enabled = state_->stream_intent->enabled;
    result.manual_acquisition = result.phase == CameraPhase::Connected && state_->stream_intent->manual;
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
    return borrow_snapshot(trigger_stream, nullptr);
}
Result<std::shared_ptr<CameraLease>> ManagedCamera::borrow_snapshot(bool trigger_stream, const ResourceDefinition* published)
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
    if (trigger_stream && !epoch->intent->enabled) {
        return at_device(error(ErrorCode::InputUnavailable, "该相机已主动停止采集。"));
    }
    auto c = std::make_unique<CameraLease::Connection>();
    const auto& source = *epoch->physical->connection_;
    c->endpoint = source.endpoint;
    c->acquisition = source.acquisition;
    // An accepted dialog may already have changed the next-open policy. A
    // running solution must still see the settings of its published snapshot.
    if (published) {
        auto acquisition = camera_acquisition_settings(*published);
        if (auto* d = std::get_if<Diagnostic>(&acquisition)) return at_device(*d);
        c->acquisition = std::get<std::optional<CameraAcquisitionSettings>>(acquisition);
        auto count = camera_strobe_channels(*published);
        if (auto* d = std::get_if<Diagnostic>(&count)) return at_device(*d);
        c->strobe_channels = std::get<unsigned>(count);
    } else {
        c->strobe_channels = source.strobe_channels;
    }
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
            if (epoch->watchers && access->connected() && access->last_capture>epoch->published) {
                epoch->latest = frame; epoch->published=access->last_capture;
            }
        };
        c->device = std::move(access);
        if (trigger_stream) {
            c->stream_gate = [epoch, execution=epoch->execution.get_token()](const std::function<void()>& admit) {
                const std::lock_guard fence(epoch->admissions);
                if (execution.stop_requested() || epoch->stopped.stop_requested() || !epoch->intent->enabled ||
                    !epoch->physical->connection_->device->connected()) { return false; }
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
bool ManagedCamera::in_production() const
{
    std::lock_guard lock(state_->management);
    if (!state_->epoch) { return false; }
    std::lock_guard users(state_->epoch->users);
    return state_->epoch->borrowers != 0;
}

Result<std::monostate> ManagedCamera::stop_acquisition()
{
    // Stop requests received while OpenDevice is pending take precedence over
    // restoration of the previous manual stream.
    const auto phase = state_->status().phase;
    if (phase == CameraPhase::Connecting || phase == CameraPhase::Reconnecting) {
        state_->stream_intent->enabled = false;
        state_->stream_intent->manual = false;
    }
    std::lock_guard lock(state_->management);
    if (!state_->epoch) {
        state_->stream_intent->enabled = false;
        state_->stream_intent->manual = false;
        return std::monostate{};
    }
    auto& epoch = *state_->epoch;
    bool retire_stream{};
    {
        std::lock_guard users(epoch.users);
        if (epoch.borrowers && !epoch.streaming) {
            return state_->diagnostic(ErrorCode::InputUnavailable, "请先等待当前取图结束。");
        }
        retire_stream = epoch.streaming;
        if (epoch.diagnostic) { epoch.diagnostic->request_stop(); }
    }
    {
        std::lock_guard fence(epoch.admissions);
        epoch.intent->enabled = false;
        epoch.intent->manual = false;
        epoch.manual_acquisition = false;
        if (retire_stream) { epoch.execution.request_stop(); }
    }
    std::lock_guard io(epoch.operations);
    std::lock_guard users(epoch.users);
    if (retire_stream) {
        epoch.execution = std::stop_source{};
        epoch.borrowers = 0;
        epoch.streaming = false;
    }
    epoch.latest.reset();
    if (epoch.stopped.stop_requested() || epoch.preview_owner) { return std::monostate{}; }
    auto result = epoch.physical->connection_->device->stop_stream();
    if (auto* d = std::get_if<Diagnostic>(&result)) { d->location.resource = state_->resource.id; }
    return result;
}

void ManagedCamera::retire_borrowers()
{
    std::lock_guard lock(state_->management);
    if (!state_->epoch) { return; }
    auto& epoch = *state_->epoch;
    {
        std::lock_guard users(epoch.users);
        if (!epoch.borrowers) {
            epoch.latest.reset();
            return;
        }
    }
    {
        std::lock_guard fence(epoch.admissions);
        epoch.execution.request_stop();
    }
    // The session token fences late finish() calls as well as in-flight captures.
    // A fresh borrower on the same physical handle must not lose its stream.
    std::lock_guard gate(epoch.operations);
    bool streaming{};
    {
        std::lock_guard users(epoch.users);
        epoch.execution = std::stop_source{};
        epoch.borrowers = 0;
        streaming = std::exchange(epoch.streaming, false);
        epoch.latest.reset();
    }
    if (streaming && !epoch.stopped.stop_requested()) {
        if (auto restored = epoch.restore_acquisition(); std::holds_alternative<Diagnostic>(restored)) {
            epoch.invalidate();
        }
    }
}

Result<std::shared_ptr<CameraDebugSession>> ManagedCamera::debug()
{
    std::lock_guard lock(state_->management);
    if (!state_->enabled || !state_->live()) { return state_->diagnostic(ErrorCode::InputUnavailable,"相机尚未连接或初始化未完成。"); }
    return std::shared_ptr<CameraDebugSession>(std::make_shared<State::Debug>(state_->epoch,state_->resource.id));
}
std::optional<CameraCapabilities> ManagedCamera::capabilities() const
{
    std::unique_lock lock(state_->management,std::try_to_lock);
    if (!lock || !state_->enabled || !state_->epoch || state_->epoch->stopped.stop_requested()) { return {}; }
    auto& epoch=*state_->epoch;
    std::unique_lock users(epoch.users,std::try_to_lock);
    if (!users) return {};
    return epoch.permissions();
}
bool ManagedCamera::matches_live_recipe(const ResourceDefinition& resource) const
{
    const auto base = camera_base_settings(resource);
    const auto* requested = std::get_if<std::optional<CameraBaseSettings>>(&base);
    if (!requested) { return false; }
    std::lock_guard lock(state_->management);
    if (!state_->epoch || state_->epoch->stopped.stop_requested()) { return false; }
    std::lock_guard users(state_->epoch->users);
    return state_->epoch->matches_recipe(requested->value_or(CameraBaseSettings{}));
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
        auto& c = *epoch.physical->connection_;
        const auto& requested = std::get<std::optional<CameraAcquisitionSettings>>(acquisition);
        const auto next = base.value_or(CameraBaseSettings{});
        const bool same_mode = c.acquisition == requested || (requested && epoch.live_trigger == requested->mode) ||
            (c.acquisition && requested && c.acquisition->mode == requested->mode);
        const auto count = std::get<unsigned>(strobe);
        if (same_mode && epoch.matches_recipe(next)) {
            if (!supports_strobe(epoch.capabilities, count)) {
                return state_->diagnostic(ErrorCode::MissingCapability, "当前相机未确认配置的分时频闪映射及路数。");
            }
            c.strobe_channels = count;
            // Publishing can beat the editor's queued reconcile. Either its
            // acknowledged recipe or this epoch's real readback is sufficient.
            state_->resource = resource;
            c.acquisition = requested;
            epoch.software = next;
            ++epoch.software_revision;
            state_->load_wait_ms = next.setup.profile.load_wait_ms;
            return std::monostate{};
        }
        std::unique_lock gate(epoch.operations, std::try_to_lock);
        if (!gate || epoch.borrowers || epoch.diagnostic || epoch.preview_owner || epoch.manual_acquisition) {
            return state_->diagnostic(ErrorCode::InputUnavailable,"基础参数尚未应用。请先停止本相机的采集和预览，再应用配置。");
        }
        auto applied = c.device->apply_base(base.value_or(CameraBaseSettings{}));
        if (auto* e = std::get_if<Diagnostic>(&applied)) {
            epoch.invalidate(); e->location.resource = resource.id; return *e;
        }
        auto caps = c.device->capabilities();
        if (!supports_strobe(caps, count)) {
            epoch.invalidate();
            return state_->diagnostic(ErrorCode::MissingCapability, "应用基础参数后，相机不支持所选的分时频闪路数。");
        }
        c.base = base;
        c.base_applied = true;
        epoch.software = next;
        ++epoch.software_revision;
        epoch.readback.reset();
        epoch.live_trigger.reset();
        epoch.manual_mode = requested ? requested->mode : CameraMode::Continuous;
        c.acquisition=std::get<std::optional<CameraAcquisitionSettings>>(acquisition);
        c.strobe_channels = count;
        epoch.capabilities = std::move(caps);
        ++epoch.configuration_generation;
        epoch.latest.reset();
    }
    state_->load_wait_ms=base ? base->setup.profile.load_wait_ms : 0;
    state_->resource = resource;
    return std::monostate{};
}
Result<std::monostate> ManagedCamera::update_policy(const ResourceDefinition& resource,
    const std::filesystem::path& directory)
{
    auto policy = camera_connection_settings(resource);
    if (auto* e = std::get_if<Diagnostic>(&policy)) { return *e; }
    auto decoded = camera_base_settings(resource);
    if (auto* e = std::get_if<Diagnostic>(&decoded)) { return *e; }
    auto acquisition = camera_acquisition_settings(resource);
    if (auto* e = std::get_if<Diagnostic>(&acquisition)) { return *e; }
    auto count = camera_strobe_channels(resource);
    if (auto* e = std::get_if<Diagnostic>(&count)) { return *e; }
    const auto& settings = std::get<std::optional<CameraConnectionSettings>>(policy);
    const auto& base = std::get<std::optional<CameraBaseSettings>>(decoded);
    std::lock_guard lock(state_->management);
    if (!settings || resource.id != state_->resource.id ||
        std::get<DeviceResource>(resource.location).adapter != std::get<DeviceResource>(state_->resource.location).adapter ||
        std::get<std::string>(camera_serial(resource)) != std::get<std::string>(camera_serial(state_->resource))) {
        return state_->diagnostic(ErrorCode::InvalidResource, "相机配置或物理目标已失效，无法更新重连设置。");
    }
    std::unique_lock<std::mutex> users;
    if (state_->epoch) {
        users = std::unique_lock(state_->epoch->users);
        if (!supports_strobe(state_->epoch->capabilities, std::get<unsigned>(count)))
            return state_->diagnostic(ErrorCode::MissingCapability, "当前设备不支持所选拆图数量。");
    }
    if (state_->deadline) {
        const auto start = *state_->deadline - state_->settings.reconnect_timeout;
        if (!settings->auto_reconnect) {
            state_->deadline.reset();
            const auto previous = state_->status();
            state_->publish({CameraPhase::Offline, previous.reconnect_attempts, previous.last_error});
        } else {
            state_->deadline = start + settings->reconnect_timeout;
            state_->next_attempt = std::min(state_->next_attempt, *state_->deadline);
        }
    }
    // Borrowers snapshot their timeout at admission. The physical stream only
    // uses the mode, so a new timeout needs no stream restart or feature write.
    if (state_->epoch) {
        auto& epoch = *state_->epoch;
        if (auto next = base.value_or(CameraBaseSettings{}); epoch.software != next) {
            epoch.software = std::move(next);
            ++epoch.software_revision;
        }
        epoch.physical->connection_->strobe_channels = std::get<unsigned>(count);
        auto& current = state_->epoch->physical->connection_->acquisition;
        const auto& requested = std::get<std::optional<CameraAcquisitionSettings>>(acquisition);
        if (requested && ((current && current->mode == requested->mode) || epoch.live_trigger == requested->mode)) {
            current = requested;
        }
    }
    state_->settings = *settings;
    state_->load_wait_ms = base ? base->setup.profile.load_wait_ms : 0;
    state_->resource = resource;
    state_->solution_directory = directory;
    state_->changed.notify_all();
    return std::monostate{};
}
} // namespace visionpro::infrastructure
