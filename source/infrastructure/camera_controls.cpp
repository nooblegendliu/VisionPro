#include <visionpro/infrastructure/camera.hpp>

#include <algorithm>
#include <cmath>

namespace visionpro::infrastructure {
using namespace core;

bool camera_control_legacy_key(std::string_view key)
{
    // A flat saved property has no verified selector context. Keep the value
    // in the file, but never replay it on the device's current selector.
    return key.starts_with("Line") || key.starts_with("Light") || key.starts_with("Strobe") ||
        key.starts_with("UserOutput") || key.starts_with("MultiLight") || key == "ActiveHigh";
}

const CameraFeature* camera_control_field(const CameraControlState& state, CameraControlField field)
{
    const auto get = [](const std::optional<CameraFeature>& value) -> const CameraFeature* {
        return value && value->readable ? &*value : nullptr;
    };
    using enum CameraControlField;
    switch (field) {
    case Mode: return get(state.mode);
    case Source: return get(state.source);
    case Inverted: return get(state.inverted);
    case ActiveHigh: return get(state.active_high);
    case LightEnabled: return get(state.light_enabled);
    case LightMode: return get(state.light_mode);
    case Delay: return get(state.delay_us);
    case Duration: return get(state.duration_us);
    case Advance: return get(state.advance_us);
    }
    return nullptr;
}

Result<std::monostate> merge_camera_control(CameraDeviceControls& target, const CameraControlChange& change,
    const CameraControlState& observed)
{
    const auto* field = camera_control_field(observed, change.field);
    const auto invalid = [] {
        return Diagnostic{ErrorCode::ResultIdentityMismatch, Severity::Error, {}, "无法确认所选线路或设备控制参数的回读值。"};
    };
    if (!field || field->current.index() != change.value.index()) return invalid();
    const auto* flag = std::get_if<bool>(&field->current);
    const auto* choice = std::get_if<std::string>(&field->current);
    const auto* number = std::get_if<double>(&field->current);
    if (!number && change.value != field->current) return invalid();
    if (number && (!std::isfinite(*number) || *number < 0.)) return invalid();
    const auto& id = observed.line;
    if (change.field <= CameraControlField::ActiveHigh && id.empty()) return invalid();
    const auto line = [&]() -> CameraLineSettings& {
        auto it = std::ranges::find(target.lines, id, &CameraLineSettings::id);
        return it == target.lines.end() ? target.lines.emplace_back(CameraLineSettings{id}) : *it;
    };
    using enum CameraControlField;
    switch (change.field) {
    case Mode:
        if (!choice || (*choice != "Input" && *choice != "Strobe")) return invalid();
        line().mode = *choice == "Input" ? CameraLineMode::Input : CameraLineMode::Strobe;
        if (*choice == "Input") {
            line().source.reset();
            line().inverted.reset();
            if (target.active_line == id) {
                target.active_high.reset();
                target.active_line.reset();
            }
        }
        break;
    case Source:
        if (!choice || (*choice != "Off" && *choice != "SoftwareTrigger")) return invalid();
        line().source = *choice == "Off" ? CameraOutputSource::Off : CameraOutputSource::SoftwareTrigger;
        if (line().mode == CameraLineMode::Input) line().mode.reset();
        if (*choice == "Off" && target.active_line == id && !observed.active_high) {
            target.active_line.reset();
            target.active_high.reset();
        }
        break;
    case Inverted:
        if (!flag) return invalid();
        line().inverted = *flag;
        break;
    case ActiveHigh:
        if (!flag) return invalid();
        target.active_line = id;
        target.active_high = *flag;
        break;
    case LightEnabled:
        if (!flag) return invalid();
        target.light.enabled = *flag;
        break;
    case LightMode:
        if (!choice || (*choice != "Strobe" && *choice != "Constant")) return invalid();
        target.light.mode = *choice == "Strobe" ? CameraLightMode::Strobe : CameraLightMode::Constant;
        break;
    case Delay: case Duration: case Advance:
        if (!number) return invalid();
        if (change.field == Delay) target.light.delay_us = *number;
        if (change.field == Duration) target.light.duration_us = *number;
        if (change.field == Advance) target.light.advance_us = *number;
        break;
    default: return invalid();
    }
    return std::monostate{};
}

Result<CameraControlState> CameraDevice::device_controls(std::string_view, std::optional<CameraControlChange> change,
    std::stop_token)
{
    if (change) return Diagnostic{ErrorCode::MissingCapability, Severity::Error, {}, "相机不支持设备控制。"};
    return CameraControlState{};
}

Result<std::monostate> CameraDevice::pulse_output(std::string_view, std::stop_token)
{
    return Diagnostic{ErrorCode::MissingCapability, Severity::Error, {}, "相机不支持指定线路的手动输出。"};
}
} // namespace visionpro::infrastructure
