#pragma once

#include <visionpro/core/resource.hpp>

#include <QString>

class QWidget;
namespace visionpro::workflow { struct Solution; }

namespace visionpro::ui {

bool matches_endpoint(const core::ResourceDefinition& device, std::string_view adapter);
QString endpoint_address(const core::ResourceDefinition& resource);
std::optional<core::ResourceDefinition> edit_endpoint(QWidget* parent, std::string_view adapter,
    const core::ResourceDefinition* existing, const workflow::Solution* draft = nullptr);

} // namespace visionpro::ui
