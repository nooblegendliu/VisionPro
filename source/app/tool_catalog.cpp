#include "tool_catalog.hpp"

#include "simulation.hpp"
#include "image_source.hpp"
#include "communication_tools.hpp"
#include "send_data.hpp"
#include "list_item.hpp"
#include "logic_tools.hpp"
#include "shared_tools.hpp"
#include "vision/integer_range.hpp"
#ifdef VISIONPRO_WITH_OPENCV
#include "vision/blob_component_contract.hpp"
#include "vision/vision_tools.hpp"
#endif

#include <algorithm>
#include <iterator>
#include <string_view>
#include <utility>

namespace visionpro::app {
namespace {
using core::ToolMaturity;
struct Classification {
    std::string_view type;
    ToolMaturity maturity;
};

constexpr Classification classifications[] = {
    {"visionpro.image.source", ToolMaturity::Production},
    {"visionpro.sim.file_byte", ToolMaturity::Demo},
    {"visionpro.sim.add", ToolMaturity::Demo},
    {"visionpro.sim.select", ToolMaturity::Demo},
    {"visionpro.sim.collect", ToolMaturity::Demo},
    {"visionpro.sim.deliver", ToolMaturity::Demo},
    {"visionpro.sim.call_count", ToolMaturity::Demo},
    {"visionpro.tcp.send", ToolMaturity::Experimental},
    {"visionpro.communication.send_data", ToolMaturity::Production},
    {"visionpro.tcp.receive", ToolMaturity::Experimental},
    {"visionpro.plc.read", ToolMaturity::Experimental},
    {"visionpro.plc.write", ToolMaturity::Experimental},
    {"visionpro.text.encode_utf8", ToolMaturity::Experimental},
    {"visionpro.calc.int64", ToolMaturity::Experimental},
    {"visionpro.calc.int64_accumulate", ToolMaturity::Experimental},
    {"visionpro.logic.and", ToolMaturity::Experimental},
    {"visionpro.logic.condition", ToolMaturity::Experimental},
    {"visionpro.logic.condition_detection", ToolMaturity::Production},
    {"visionpro.logic.branch", ToolMaturity::Production},
    {"visionpro.logic.format", ToolMaturity::Production},
    {"visionpro.format.int64_list", ToolMaturity::Experimental},
    {"visionpro.format.float64_list", ToolMaturity::Experimental},
    {"visionpro.shared.global_read_int64", ToolMaturity::Experimental},
    {"visionpro.shared.global_write_int64", ToolMaturity::Experimental},
    {"visionpro.shared.global_read_many_int64", ToolMaturity::Experimental},
    {"visionpro.shared.join_dimensions", ToolMaturity::Experimental},
    {"visionpro.shared.queue_send_fragment", ToolMaturity::Experimental},
    {"visionpro.shared.queue_receive_fragment", ToolMaturity::Experimental},
    {"visionpro.shared.queue_send_dimensions", ToolMaturity::Experimental},
    {"visionpro.shared.queue_receive_dimensions", ToolMaturity::Experimental},
    {"visionpro.shared.queue_send_text", ToolMaturity::Experimental},
    {"visionpro.shared.queue_receive_text", ToolMaturity::Experimental},
    {"visionpro.list.int64_at", ToolMaturity::Experimental},
    {"visionpro.judge.integer_range", ToolMaturity::Experimental},
    {"visionpro.judge.float_range", ToolMaturity::Experimental},
#ifdef VISIONPRO_WITH_OPENCV
    {"visionpro.image.output", ToolMaturity::Production},
    {"visionpro.image.threshold", ToolMaturity::Production},
    {"visionpro.list.blob_at", ToolMaturity::Experimental},
    {"visionpro.locate.blob_analysis", ToolMaturity::Production},
    {"visionpro.image.blob", ToolMaturity::Experimental},
    {"visionpro.calibration.fit", ToolMaturity::Experimental},
    {"visionpro.geometry.map_point", ToolMaturity::Experimental},
    {"visionpro.measure.distance", ToolMaturity::Experimental},
    {"visionpro.locate.template_translation", ToolMaturity::Experimental},
    {"visionpro.measure.color_mean", ToolMaturity::Experimental},
    {"visionpro.image.class_map", ToolMaturity::Experimental},
#endif
};

static_assert([] {
    for (std::size_t i = 0; i < std::size(classifications); ++i) {
        for (std::size_t j = 0; j < i; ++j) {
            if (classifications[i].type == classifications[j].type) { return false; }
        }
    }
    return true;
}(), "Each product tool must have a unique maturity classification.");
} // namespace

std::optional<core::ToolMaturity> catalog_maturity(const core::ToolTypeId& type) noexcept
{
    const auto it = std::ranges::find(classifications, type.text(), &Classification::type);
    if (it == std::end(classifications)) { return std::nullopt; }
    return it->maturity;
}

core::Result<core::ToolRegistry> make_tool_registry()
{
    auto registrations = tools::simulation_registrations();
    registrations.push_back(tools::image_source_registration());
    registrations.push_back(tools::send_data::registration());
    for (auto& registration : tools::communication_registrations()) { registrations.push_back(std::move(registration)); }
    for (auto& registration : tools::logic_registrations()) { registrations.push_back(std::move(registration)); }
    for (auto& registration : tools::shared_registrations()) { registrations.push_back(std::move(registration)); }
    registrations.push_back(tools::list_item_registration("visionpro.list.int64_at", "Integer list item",
        core::DataType::integer()));
#ifdef VISIONPRO_WITH_OPENCV
    registrations.push_back(tools::list_item_registration("visionpro.list.blob_at", "Blob component by index",
        tools::vision::blob_component_type()));
    for (auto& registration : tools::vision::registrations()) {
        if (registration.descriptor.id.text() == "visionpro.image.read_file") { continue; }
        registrations.push_back(std::move(registration));
    }
#else
    registrations.push_back(tools::vision::integer_range_registration(tools::vision::integer_range_descriptor()));
    registrations.push_back(tools::vision::float_range_registration(tools::vision::float_range_descriptor()));
#endif
    for (auto& registration : registrations) {
        registration.descriptor.catalog.maturity =
            catalog_maturity(registration.descriptor.id).value_or(core::ToolMaturity::Experimental);
    }
    return core::ToolRegistry::create(registrations);
}

} // namespace visionpro::app
