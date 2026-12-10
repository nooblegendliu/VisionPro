#pragma once

#include <visionpro/workflow/model.hpp>
#include <map>
#include <set>

namespace visionpro::infrastructure {

struct CommunicationInputReference {
    core::InputId id;
    std::string name;
    core::DataType type;
};
struct CommunicationNodeReference {
    core::NodeId id;
    std::string name, contract;
};
[[nodiscard]] std::string communication_node_contract(const workflow::Node&);
struct CommunicationFlowReference {
    core::WorkflowId id;
    std::string name;
    std::vector<CommunicationInputReference> inputs;
    std::vector<CommunicationNodeReference> nodes;
};
struct CommunicationCameraReference { core::ResourceId id; std::string name; };
struct CommunicationPackage {
    std::vector<core::ResourceDefinition> devices;
    std::vector<workflow::CommunicationEventRule> events;
    std::vector<workflow::CommunicationSignalRule> notifications;
    std::vector<workflow::SendDefinition> sends;
    std::vector<CommunicationFlowReference> flows;
    std::vector<CommunicationCameraReference> cameras;
    std::vector<std::string> migration_notes{};
};

using CommunicationInputKey = std::pair<core::WorkflowId, core::InputId>;
using CommunicationAddressKey = std::pair<core::ResourceId, core::PlcAddressId>;
struct CommunicationImportChoices {
    std::map<core::ResourceId, core::ResourceId> devices, cameras;
    std::map<core::ResourceId, std::pair<core::ResourceId, std::string>> new_devices;
    std::map<core::WorkflowId, core::WorkflowId> flows;
    std::map<CommunicationInputKey, core::InputId> inputs;
    std::map<std::pair<core::WorkflowId,core::NodeId>,core::NodeId> nodes;
    std::map<core::CommunicationEventId,std::string> solution_paths;
    std::map<core::ResourceId,std::string> serial_ports;
    std::map<CommunicationAddressKey, core::PlcAddressId> addresses;
    std::set<std::string> skipped; // Stable keys shown by the preview.
};
enum class CommunicationImportState { Add, Reuse, Conflict, Unbound, Skip };
struct CommunicationImportRow {
    std::string key, name, detail;
    CommunicationImportState state;
};
struct CommunicationImportPreview {
    workflow::Solution draft;
    std::vector<CommunicationImportRow> rows;
    bool ready() const;
    bool changed() const;
};

[[nodiscard]] std::string communication_import_target(const core::ResourceDefinition&);
[[nodiscard]] bool compatible_import_device(const core::ResourceDefinition&, const core::ResourceDefinition&);
[[nodiscard]] core::Result<std::string> export_communication_package(const workflow::Solution&);
[[nodiscard]] core::Result<CommunicationPackage> read_communication_package(std::string_view);
[[nodiscard]] CommunicationImportPreview preview_communication_import(const workflow::Solution&,
    const CommunicationPackage&, const CommunicationImportChoices& choices = {});

} // namespace visionpro::infrastructure
