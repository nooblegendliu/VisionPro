#pragma once

#include <visionpro/infrastructure/communication.hpp>
#include <visionpro/workflow/model.hpp>

namespace visionpro::infrastructure {

[[nodiscard]] core::Result<std::monostate> validate_send_addresses(const workflow::Solution&);

// The device binding and this device-local item selection together name the address.
[[nodiscard]] core::Result<std::optional<core::PlcAddressId>> plc_node_address(const workflow::Node& node);
void set_plc_node_address(workflow::Node& node, core::PlcAddressId id);
[[nodiscard]] core::ParameterDescriptor plc_address_parameter();
[[nodiscard]] core::Result<std::optional<core::PlcAddressId>> plc_address_selection(std::span<const core::FixedToolParameter> parameters);

} // namespace visionpro::infrastructure
