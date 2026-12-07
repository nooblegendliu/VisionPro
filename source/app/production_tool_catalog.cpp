#include "production_tool_catalog.hpp"

#include "condition_detection.hpp"
#include "formatting.hpp"
#include "image_source.hpp"
#include "integer_branch.hpp"
#include "send_data.hpp"

#ifdef VISIONPRO_WITH_OPENCV
#include "vision/blob_analysis_registration.hpp"
#include "vision/image_output.hpp"
#include "vision/threshold.hpp"
#endif

#include <array>

namespace visionpro::app {

core::Result<core::ToolRegistry> make_production_tool_registry()
{
    std::array registrations{
        tools::image_source_registration(),
        tools::condition_detection::registration(),
        tools::integer_branch::registration(),
        tools::formatting::registration(),
        tools::send_data::registration(),
#ifdef VISIONPRO_WITH_OPENCV
        tools::vision::threshold_registration(tools::vision::threshold_descriptor()),
        tools::vision::blob_analysis_registration(tools::vision::blob_analysis_descriptor()),
        tools::vision::image_output_registration(tools::vision::image_output_descriptor()),
#endif
    };
    for (auto& entry : registrations) { entry.descriptor.catalog.maturity = core::ToolMaturity::Production; }
    return core::ToolRegistry::create(registrations);
}

} // namespace visionpro::app
