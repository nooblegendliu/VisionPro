#pragma once

#include <visionpro/core/schema_id_factory.hpp>
#include <visionpro/workflow/model.hpp>

namespace visionpro::workflow {

// The snapshot and the device adapter must interpret the same saved light
// count. Legacy camera definitions without this field do not split frames.
[[nodiscard]] inline core::Result<unsigned> configured_strobe_channels(const core::DeviceResource& camera)
{
    static const auto key = std::get<core::FieldId>(core::SchemaIdFactory::parse<core::FieldId>("strobe_channels"));
    const auto* field = camera.configuration.field(key);
    if (!field) return 0u;
    const auto value = field->as_int64();
    if (!value || *value < 0 || *value > 3)
        return core::Diagnostic{core::ErrorCode::ConstraintViolation, core::Severity::Error, {}, "分时频闪路数必须为 0 至 3。"};
    return static_cast<unsigned>(*value);
}

} // namespace visionpro::workflow
