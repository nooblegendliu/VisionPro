#pragma once

#include <visionpro/core/value.hpp>

namespace visionpro::tools::vision {

// Persisted geometry overlays consume the original component and bounds record schemas.
[[nodiscard]] core::DataType blob_component_type();

} // namespace visionpro::tools::vision
