#pragma once

#include <visionpro/workflow/model.hpp>

#include <map>
#include <span>

namespace visionpro::workflow {

enum class ExternalReferencePolicy { Preserve, Reject };
struct IdentityRemap {
    std::map<core::SolutionId, core::SolutionId> solutions;
    std::map<core::WorkflowId, core::WorkflowId> workflows;
    std::map<core::NodeId, core::NodeId> nodes;
    std::map<core::ControlLinkId, core::ControlLinkId> control_links;
    std::map<core::ResourceId, core::ResourceId> resources;
    std::map<core::VariableId, core::VariableId> variables;
    std::map<core::QueueId, core::QueueId> queues;
    std::map<core::RegionId, core::RegionId> regions;
    std::map<core::SendDefinitionId, core::SendDefinitionId> send_definitions;
    std::map<core::CommunicationEventId, core::CommunicationEventId> communication_events;
    std::map<core::CommunicationSignalId, core::CommunicationSignalId> communication_signals;
    std::map<core::FrameGrabberCameraId, core::FrameGrabberCameraId> frame_grabber_cameras;
};
struct ControlExportReference { core::WorkflowId workflow; ControlOutputMapping mapping; };
using ExternalCopyReference = std::variant<OutputReference, ScopedInputReference,
    core::ResourceReference, GlobalReference, Containment, ControlExportReference, core::QueueId, core::SendDefinitionId>;
struct PreservedReference {
    // Source node identity when applicable; other references retain their own
    // structured location (for example Containment carries its original child).
    std::optional<core::NodeId> owner;
    ExternalCopyReference reference;
};
struct CopyReport {
    std::vector<PreservedReference> preserved_references;
    // Original boundary edges are deliberately not inserted into the copied fragment.
    std::vector<ControlLink> omitted_control_links;
};
struct SubgraphCopy {
    core::WorkflowId workflow;
    std::vector<Node> nodes;
    std::vector<ControlLink> control_links;
    std::vector<Containment> containment;
    IdentityRemap identities;
    CopyReport report;
};
struct SolutionCopy {
    Solution solution;
    IdentityRemap identities;
    CopyReport report;
};
struct WorkflowCopy {
    Workflow workflow;
    std::optional<WorkflowLayout> layout;
};

// Produces a detached fragment for insertion into the SAME workflow. Selecting a
// Group includes all descendants. Parent relationships outside the selection are
// retained only by an explicit Preserve policy. Workflow entries/exports/layout
// are not implicitly duplicated; boundary control links are reported and omitted.
[[nodiscard]] core::Result<SubgraphCopy> clone_subgraph(const Workflow& workflow,
    std::span<const core::NodeId> selected, ExternalReferencePolicy external_policy);
// Configuration-only copy: remaps owned identities/references and layout; does
// not copy resource files, execute nodes or transfer runtime state/results.
// A destination workflow rebases references in a single, detached scope for insertion.
[[nodiscard]] core::Result<SolutionCopy> clone_solution(const Solution& solution,
    ExternalReferencePolicy external_policy, std::optional<core::WorkflowId> destination_workflow = {});
// Detached, disabled duplicate for insertion into the same solution. Host services
// stay shared. The caller validates the merged draft, including derived camera routes.
[[nodiscard]] core::Result<WorkflowCopy> clone_workflow(const Solution& solution, core::WorkflowId source);

} // namespace visionpro::workflow
