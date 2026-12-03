#pragma once

#include <visionpro/core/value.hpp>

namespace visionpro::core {

// Public record schemas used by both the producer and consumers. Their existing
// identities, versions and field types are part of the saved solution contract.
[[nodiscard]] const DataType& rotated_box_record_type();
[[nodiscard]] const DataType& pixel_bounds_record_type();
[[nodiscard]] std::optional<RegionInterpretation> region_interpretation(const DataType& type);
[[nodiscard]] Result<RegionDefinition> adapt_region_feature(const DataValue& value,
    const InheritedRegion& reference, const RegionDefinition& consumer);

} // namespace visionpro::core
