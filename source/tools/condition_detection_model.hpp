#pragma once

#include "condition_detection.hpp"
#include <visionpro/core/schema_id_factory.hpp>

namespace visionpro::tools::condition_detection {

template<core::SchemaIdentity Id> Id key(std::string_view name)
{ return std::get<Id>(core::SchemaIdFactory::parse<Id>(name)); }

struct Types {
    core::DataType mode, kind, integer_range, real_range, definition, integer_values, real_values, detail;
};
const Types& types();
core::ToolDescriptor descriptor();

} // namespace visionpro::tools::condition_detection
