#pragma once

#include <visionpro/core/schema_id.hpp>

#include <cstddef>
#include <variant>
#include <vector>

namespace visionpro::core {

struct FieldSelection { FieldId field; bool operator==(const FieldSelection&) const = default; };
struct ElementSelection { std::size_t index; bool operator==(const ElementSelection&) const = default; };
using FixedSelectionStep = std::variant<FieldSelection, ElementSelection>;
using FixedSelector = std::vector<FixedSelectionStep>;

} // namespace visionpro::core
