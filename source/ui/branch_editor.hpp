#pragma once

#include <integer_branch.hpp>
#include <visionpro/workflow/model.hpp>

#include <QString>
#include <functional>
#include <set>

class QVBoxLayout;

namespace visionpro::ui {

using BranchRoute = tools::integer_branch::Route;
using BranchMode = tools::integer_branch::Mode;
using RouteTargets = std::set<core::NodeId>;
using EditBranchRoute = std::function<void(const std::vector<BranchRoute>& routes, core::ControlOutputId edited,
    const RouteTargets& targets)>;

void branch_route_editor(QVBoxLayout& page, const workflow::Workflow& flow, const workflow::Node& node,
    BranchMode mode, const std::function<void(BranchMode)>& set_mode, const std::vector<BranchRoute>& routes,
    const EditBranchRoute& save, const QString& selected);

} // namespace visionpro::ui
