#pragma once
#include <visionpro/workflow/model.hpp>

namespace visionpro::workflow {
core::Result<std::monostate> validate_send_definitions(const Solution&);
core::Result<std::monostate> project_named_sends(Solution&);
core::Result<std::monostate> project_named_send(Node&, const Solution&);
}
