#include <visionpro/infrastructure/camera.hpp>
#include <visionpro/core/text.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <string_view>

namespace visionpro::infrastructure {
namespace {
using namespace core;
using namespace std::literals;
using Check = Result<std::monostate>;

const CameraFeature* find_feature(const CameraCapabilities& caps, std::string_view key)
{
    auto it = std::ranges::find(caps.features, key, &CameraFeature::key);
    return it != caps.features.end() && it->readable ? &*it : nullptr;
}

template<class T> const T* read(const CameraCapabilities& caps, std::string_view key)
{
    const auto* feature = find_feature(caps, key);
    return feature ? std::get_if<T>(&feature->current) : nullptr;
}

Diagnostic invalid(const CameraFeatureSetting& change, std::string reason)
{
    return {ErrorCode::ConstraintViolation, Severity::Error, {}, change.key + " · " + std::move(reason)};
}

constexpr std::array qualities{"Quick"sv, "Balance"sv, "Optimal"sv, "OptimalPlus"sv};
constexpr std::array formats{"Mono8"sv, "RGB8Packed"sv, "BGR8Packed"sv,
    "BayerRG8"sv, "BayerBG8"sv, "BayerGR8"sv, "BayerGB8"sv};

bool valid_number(const CameraFeature& feature, double value)
{
    if (!std::isfinite(value) || (feature.minimum && value < *feature.minimum) ||
        (feature.maximum && value > *feature.maximum)) return false;
    if (feature.integral && (value != std::trunc(value) || std::abs(value) > 9007199254740991.)) return false;
    if (feature.increment > 0.) {
        const double steps = (value - feature.minimum.value_or(0.)) / feature.increment;
        if (!std::isfinite(steps) || std::abs(steps - std::round(steps)) > 1e-6) return false;
    }
    return true;
}
} // namespace

Check validate_camera_feature(const CameraCapabilities& caps, const CameraFeatureSetting& change)
{
    const auto& [key, value] = change;
    const auto* field = find_feature(caps, key);
    if (caps.role == CameraAccessRole::MulticastMonitor || caps.stream_use == CameraStreamUse::Production)
        return invalid(change, "监听或生产占用期间不能修改参数。");
    if (!field || !field->writable) return invalid(change, "当前设备不支持写入该属性。");
    if (key.starts_with("UserSet") || key.starts_with("Trigger") || camera_control_legacy_key(key) ||
        key.starts_with("Resulting") ||
        key == "AcquisitionStart" || key == "AcquisitionStop")
        return invalid(change, "该属性不可通过通用参数修改。");
    if (field->current.index() != value.index()) return invalid(change, "值类型不符。");
    if (const auto* n = std::get_if<double>(&value)) {
        if (!valid_number(*field, *n)) return invalid(change, "数值超出范围或不符合步长。");
        if ((key == "Width" || key == "Height") && (*n < 1 || *n > std::numeric_limits<int>::max() ||
            *n != std::trunc(*n))) return invalid(change, "幅面必须为正整数。");
        if ((key == "ExposureTime" || key == "AcquisitionFrameRate" || key == "AcquisitionLineRate") && *n <= 0.)
            return invalid(change, "数值必须大于零。");
        if (key == "AutoGainLowerLimit" || key == "AutoGainUpperLimit") {
            const auto* mode = read<std::string>(caps, "GainAuto");
            const bool lower = key == "AutoGainLowerLimit";
            const auto* other = read<double>(caps, lower ? "AutoGainUpperLimit" : "AutoGainLowerLimit");
            if (!mode || *mode != "Continuous" || !other || (lower ? *n > *other : *n < *other))
                return invalid(change, "请在连续自动增益下设置有效的增益上下限。");
        }
    } else if (const auto* text = std::get_if<std::string>(&value)) {
        if (!is_valid_utf8(*text) || text->find('\0') != std::string::npos ||
            (!field->choices.empty() && std::ranges::find(field->choices, *text) == field->choices.end()))
            return invalid(change, "文本或枚举选项无效。");
        if (key == "PixelFormat" && std::ranges::find(formats, *text) == formats.end())
            return invalid(change, "不支持该像素格式。");
        if (key == "BayerQuality") {
            const auto* format = read<std::string>(caps, "PixelFormat");
            if (!format || !format->starts_with("Bayer") || std::ranges::find(qualities, *text) == qualities.end())
                return invalid(change, "当前格式不支持该插值算法。");
        }
    }
    if ((key == "Width" || key == "Height" || key == "PixelFormat") && caps.stream_use != CameraStreamUse::Idle)
        return invalid(change, "请先停止采集和预览。");
    if (key == "ExposureTime" || key == "Gain") {
        const auto mode = key == "ExposureTime" ? "ExposureAuto" : "GainAuto";
        if (auto* automatic = read<std::string>(caps, mode); automatic && *automatic != "Off")
            return invalid(change, "请先关闭自动调节。");
    }
    if (key == "Gamma" || key == "GammaSelector") {
        const auto* enabled = read<bool>(caps, "GammaEnable");
        const auto* selector = read<std::string>(caps, "GammaSelector");
        if ((enabled && !*enabled) || (key == "Gamma" && selector && *selector != "User"))
            return invalid(change, "当前 Gamma 使能或选择器不允许修改。");
    }
    return std::monostate{};
}

Check merge_camera_feature(CameraBaseSettings& base, const CameraFeatureSetting& change, const CameraCapabilities& caps)
{
    const auto& key = change.key;
    const auto* field = find_feature(caps, key);
    if (!field || field->current.index() != change.value.index()) return invalid(change, "写入后未能读取实际值。");
    auto& setup = base.setup;
    auto& settings = setup.profile.settings;
    const auto* number = std::get_if<double>(&field->current);
    const auto* text = std::get_if<std::string>(&field->current);
    if (number && !std::isfinite(*number)) return invalid(change, "设备返回了无效数值。");
    if (text && (!is_valid_utf8(*text) || text->find('\0') != std::string::npos))
        return invalid(change, "设备返回了无效文本。");
    const auto remove = [&](std::string_view name) {
        std::erase_if(settings, [&](const CameraFeatureSetting& item) { return item.key == name; });
    };
    if (key == "ExposureAuto" || key == "ExposureTime" || key == "GainAuto" || key == "Gain") {
        const bool exposure = key.starts_with("Exposure");
        const auto mode_key = exposure ? "ExposureAuto" : "GainAuto";
        const auto value_key = exposure ? "ExposureTime" : "Gain";
        const auto* mode = read<std::string>(caps, mode_key);
        auto& control = exposure ? base.exposure : base.gain;
        if (mode && *mode == "Continuous") control = {CameraControlMode::Continuous};
        else {
            // Once is an edge. Only its completed, measured result can be restored.
            if (mode && *mode != "Off") return invalid(change, "自动调节尚未完成。");
            const auto* actual = read<double>(caps, value_key);
            if (!actual || !std::isfinite(*actual)) return invalid(change, "缺少手动参数回读。");
            control = {CameraControlMode::Fixed, *actual};
            if (!exposure) { remove("AutoGainLowerLimit"); remove("AutoGainUpperLimit"); }
        }
        remove(mode_key);
        remove(value_key);
    } else if (key == "Width" || key == "Height") {
        if (!number || !(*number >= 1 && *number <= std::numeric_limits<int>::max()) || std::trunc(*number) != *number)
            return invalid(change, "幅面回读无效。");
        (key == "Width" ? setup.width : setup.height) = static_cast<int>(*number);
        remove(key);
    } else if (key == "PixelFormat" && text) {
        setup.pixel_format = *text;
        remove(key);
    } else if (key == "AcquisitionFrameRate" && number) {
        setup.frame_rate = *number;
        remove(key);
    } else if (key == "BayerQuality" && text) {
        const auto found = std::ranges::find(qualities, *text);
        if (found == qualities.end()) return invalid(change, "插值算法回读无效。");
        setup.profile.bayer = static_cast<BayerQuality>(found - qualities.begin());
        remove(key);
    } else {
        if (key == "AutoGainLowerLimit" || key == "AutoGainUpperLimit") base.gain = {CameraControlMode::Continuous};
        auto found = std::ranges::find(settings, key, &CameraFeatureSetting::key);
        if (found == settings.end()) settings.push_back({key, field->current});
        else found->value = field->current;
    }
    return std::monostate{};
}
} // namespace visionpro::infrastructure
