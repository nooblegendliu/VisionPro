#pragma once

#include <visionpro/infrastructure/camera_profile.hpp>

#include <algorithm>
#include <cmath>
#include <initializer_list>
#include <string_view>

namespace visionpro::infrastructure::mvs_detail {

// Accept case variants of the exact symbols. Multi-purpose output signals
// (for example ExposureStartActive) are never aliases for software pulses.
inline bool same_symbol(std::string_view a, std::string_view b)
{
    const auto lower = [](char c) { return c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : int(c); };
    return std::ranges::equal(a, b, {}, lower, lower);
}

inline void control_choices(CameraFeature& field, std::initializer_list<std::string_view> allowed)
{
    const auto normalize = [&](std::string_view value) -> std::string {
        for (auto choice : allowed) if (same_symbol(value, choice)) return std::string(choice);
        return {};
    };
    const auto* value = std::get_if<std::string>(&field.current);
    auto current = value ? normalize(*value) : std::string{};
    std::vector<std::string> choices;
    for (const auto& raw : field.choices) {
        auto symbol = normalize(raw);
        if (symbol.empty()) continue;
        if (std::ranges::find(choices, symbol) != choices.end()) field.writable = false;
        else choices.push_back(std::move(symbol));
    }
    if (current.empty()) field.writable = false;
    else field.current = std::move(current);
    if (choices.empty()) field.writable = false;
    field.choices = std::move(choices);
}

inline std::optional<double> microseconds_per_unit(std::string_view unit)
{
    if (unit == "ns") return 0.001;
    if (unit == "us" || unit == "µs" || unit == "μs") return 1.;
    if (unit == "ms") return 1000.;
    if (unit == "s") return 1000000.;
    return {};
}

inline bool microsecond_field(CameraFeature& field)
{
    const auto scale = microseconds_per_unit(field.unit);
    auto* number = std::get_if<double>(&field.current);
    if (!scale || !number || !std::isfinite(*number * *scale)) return false;
    *number *= *scale;
    field.unit = "µs";
    if (!field.minimum || !field.maximum || !std::isfinite(*field.minimum * *scale) ||
        !std::isfinite(*field.maximum * *scale)) {
        field.minimum.reset();
        field.maximum.reset();
        field.writable = false;
    } else {
        *field.minimum *= *scale;
        *field.maximum *= *scale;
    }
    if (field.integral && !field.increment) field.increment = 1.;
    field.increment *= *scale;
    if (!std::isfinite(field.increment)) return false;
    if (*scale < 1.) field.integral = false;
    return true;
}

inline std::optional<double> native_time(const CameraFeature& raw, double microseconds)
{
    const auto scale = microseconds_per_unit(raw.unit);
    if (!scale || !std::isfinite(microseconds) || !raw.minimum || !raw.maximum) return {};
    const double value = microseconds / *scale;
    if (!std::isfinite(value)) return {};
    // Restrict roundoff tolerance to much less than one physical step.
    const auto aligned = [](double steps) {
        return std::isfinite(steps) && std::abs(steps - std::round(steps)) < 1.e-6;
    };
    if (raw.integral && !aligned(value)) return {};
    const auto exact = raw.integral ? std::round(value) : value;
    if (exact < *raw.minimum || exact > *raw.maximum ||
        (raw.increment > 0 && !aligned((exact - *raw.minimum) / raw.increment))) return {};
    return exact;
}

} // namespace visionpro::infrastructure::mvs_detail
