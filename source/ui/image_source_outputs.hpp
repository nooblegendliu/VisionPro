#pragma once

#include "image_source_fields.hpp"
#include <visionpro/infrastructure/camera.hpp>

namespace visionpro::ui {

// Configuration determines which fields may be newly subscribed. Historical
// result trees additionally use the planes actually present in that call.
class ImageSourceOutputs {
public:
    ImageSourceOutputs(const workflow::Solution& solution, const workflow::Node& node)
        : source_(source_enum(node, "source_type", "Local")), mono_(source_flag(node, "output_mono8")),
          color_(source_ != "Local" || source_enum(node, "decode_mode", "Gray8") != "Gray8")
    {
        if (source_ != "Camera") { return; }
        for (const auto& slot : node.resources) {
            if (slot.slot.text() != "camera") { continue; }
            const auto device = std::ranges::find(solution.resources, slot.resource.id, &core::ResourceDefinition::id);
            if (device == solution.resources.end()) { break; }
            const auto count = infrastructure::camera_strobe_channels(*device);
            if (const auto* planes = std::get_if<unsigned>(&count)) { planes_ = *planes; }
            break;
        }
    }

    bool allows(std::string_view id) const
    {
        if (id.starts_with("gray_image")) { return color_ && mono_ && !planes_; }
        if (id.starts_with("image_") && id.size() > 6 && id[6] >= '1' && id[6] <= '3') {
            return !mono_ && planes_ >= static_cast<unsigned>(id[6] - '0');
        }
        if (id == "file_name" || id == "file_path") { return source_ == "Local"; }
        if (id == "camera_frame_number" || id == "lost_frames" || id == "lost_packets" ||
            id == "acquire_failures" || std::ranges::find(camera_diagnostic_outputs, id) != camera_diagnostic_outputs.end()) {
            return source_ == "Camera";
        }
        return true;
    }

private:
    std::string_view source_;
    bool mono_;
    bool color_;
    unsigned planes_{};
};

} // namespace visionpro::ui
