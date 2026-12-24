#pragma once

#include "formatting.hpp"
#include <visionpro/core/schema_id_factory.hpp>

namespace visionpro::tools::formatting::detail {
template<core::SchemaIdentity Id> Id key(std::string_view text)
{ return std::get<Id>(core::SchemaIdFactory::parse<Id>(text)); }

core::Diagnostic issue(core::ErrorCode code, std::string message,
    std::optional<std::size_t> row = {}, std::optional<std::size_t> part = {}, std::string_view field = {});
} // namespace visionpro::tools::formatting::detail
