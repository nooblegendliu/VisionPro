#pragma once

#include <visionpro/core/resource.hpp>

#include <QString>
#include <functional>

class QWidget;
namespace visionpro::workflow { struct Solution; }

namespace visionpro::ui {

bool matches_endpoint(const core::ResourceDefinition& device, std::string_view adapter);
QString endpoint_address(const core::ResourceDefinition& resource);
std::optional<core::ResourceDefinition> create_controller_endpoint(QWidget* parent, const workflow::Solution& draft);
QWidget* endpoint_fields(QWidget* parent, const core::ResourceDefinition& device, bool editable,
    std::function<bool(core::ResourceDefinition)> save);
// An empty adapter lets the user choose a protocol for a new device.
// Existing definitions retain their adapter and resource identity.
std::optional<core::ResourceDefinition> edit_endpoint(QWidget* parent, std::string_view adapter,
    const core::ResourceDefinition* existing, const workflow::Solution* draft = nullptr);

} // namespace visionpro::ui
