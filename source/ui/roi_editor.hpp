#pragma once

#include <visionpro/core/value.hpp>

#include <functional>
#include <optional>

class QWidget;

namespace visionpro {
namespace core { class ToolRegistry; }
namespace workflow { struct Solution; struct Workflow; struct Node; }

namespace ui {

class ImageView;

struct RoiEditContext {
    const workflow::Solution& solution;
    const core::ToolRegistry& registry;
    const workflow::Workflow* workflow{};
    const workflow::Node* node{};
    const core::RegionCapabilities* capabilities{};
    core::ValueSemantics semantics{};
    const core::ImageHandle* image{};
    bool shields_only{};
    std::function<std::optional<core::DataValue>(const core::InheritedRegion&)> inherited_output{};
};

[[nodiscard]] std::optional<core::RegionDefinition> edit_roi(QWidget* parent, const RoiEditContext& context,
    const core::RegionDefinition* current);

// The panel owns a snapshot of the model and borrows the preview for the edit.
// The host removes the panel and restores its preview on completion (nullopt on cancel).
[[nodiscard]] QWidget* make_roi_editor(QWidget* parent, ImageView& view, const RoiEditContext& context,
    const core::RegionDefinition* current, std::function<void(std::optional<core::RegionDefinition>)> finished);

} // namespace ui
} // namespace visionpro
