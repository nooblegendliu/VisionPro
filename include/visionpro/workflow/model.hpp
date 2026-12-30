#pragma once

#include <visionpro/workflow/binding.hpp>
#include <visionpro/workflow/communication_event.hpp>
#include <visionpro/workflow/communication_signal.hpp>
#include <visionpro/core/camera_mode.hpp>

#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace visionpro::workflow {

struct PublicInterface {
    core::SchemaId id;
    std::uint32_t version;
    std::vector<core::InputDescriptor> inputs;
    std::vector<core::OutputDescriptor> outputs;
    std::vector<core::ControlOutputDescriptor> control_outputs;
};
struct OutputMapping { core::OutputId output; OutputReference source; };
struct ControlOutputMapping {
    core::ControlOutputId output;
    core::NodeId source;
    std::optional<core::ControlOutputId> source_output;
};
struct ToolConfiguration {
    core::ToolTypeId type;
    std::uint32_t config_version;
    std::vector<core::SharedTargetId> shared_targets{};
    std::optional<core::SendDefinitionId> send_definition{};
};
enum class LoopExportMode { First, Last, Collect, Sum };
struct LoopExport {
    core::OutputId output;
    LoopExportMode mode;
    std::optional<core::ConfigValue> initial{};
};
struct LoopConfiguration {
    std::int64_t step{1};
    bool inclusive_end{false};
    std::int64_t interval_ms{0};
    std::vector<LoopExport> exports;
    std::optional<core::NodeId> break_source{};
};
struct GroupConfiguration {
    PublicInterface interface;
    std::vector<core::NodeId> entries;
    std::vector<OutputMapping> outputs;
    std::vector<ControlOutputMapping> control_exports;
    std::optional<LoopConfiguration> loop{};
    std::vector<core::GlobalVariableDefinition> local_variables{};
};
struct NodeResourceBinding { core::SchemaId slot; core::ResourceReference resource; };
enum class VariableScope { Global, Local };
struct ResultVariableBinding {
    core::OutputId output;
    VariableScope scope;
    core::VariableId variable;
    bool operator==(const ResultVariableBinding&) const = default;
};
[[nodiscard]] bool result_variable_compatible(const core::DataType& output, const core::DataType& variable) noexcept;
enum class JoinPolicy { AllActivated };
struct NodeExecutionPolicy {
    std::uint32_t timeout_ms{0}; // Per attempt. Zero disables the deadline.
    std::uint32_t max_retries{0}; // Additional attempts after the initial call.
    std::optional<core::ControlOutputId> error_output{};
    bool operator==(const NodeExecutionPolicy&) const = default;
};
struct ResultDisplayStyle {
    core::InputId item;
    OutputReference source;
    core::DisplayItemStyle style;
    bool operator==(const ResultDisplayStyle&) const = default;
};
struct Node {
    core::NodeId id;
    std::string name;
    std::variant<ToolConfiguration, GroupConfiguration> configuration;
    std::vector<Binding> bindings;
    std::vector<NodeResourceBinding> resources;
    bool enabled{true};
    JoinPolicy join{JoinPolicy::AllActivated};
    NodeExecutionPolicy execution_policy{};
    std::vector<ResultVariableBinding> result_variables{};
    std::vector<ResultDisplayStyle> display_styles{};
};
[[nodiscard]] core::ToolDescriptor specialize_tool(const core::ToolDescriptor& descriptor, const Node& node);
struct ControlLink {
    core::ControlLinkId id;
    core::NodeId source;
    // nullopt means unconditional success; a named outlet is selected explicitly.
    std::optional<core::ControlOutputId> output;
    core::NodeId target;
};
struct Containment { core::NodeId parent; core::NodeId child; };
enum class AdmissionOverflow { Busy, Reject };
struct WorkflowAdmission {
    std::uint32_t max_in_flight{1}; // A started run occupies a slot through physical cleanup.
    std::uint32_t queue_capacity{0}; // Accepted FIFO waiters, separate from started runs.
    AdmissionOverflow overflow{AdmissionOverflow::Busy};
    bool operator==(const WorkflowAdmission&) const = default;
};
enum class TriggerMode { Continuous, External };
struct CameraTriggerBinding {
    core::ResourceId device;
    core::InputId image_input;
    core::CoordinateSystemId coordinate_frame;
    core::CameraMode mode;
    std::uint32_t timeout_ms;
    // Legacy entries own mode/timeout. A migrated entry resolves them from its camera.
    bool settings_from_device{false};
    bool operator==(const CameraTriggerBinding&) const = default;
};
struct CameraTriggerRoute {
    core::ResourceId camera;
    // Saved order is legacy metadata. Execution candidates follow the solution workflow order.
    std::vector<core::WorkflowId> workflows;
    bool operator==(const CameraTriggerRoute&) const = default;
};
struct WorkflowTrigger {
    TriggerMode mode;
    core::SchemaId source;
    core::InputId frame_input; // The controlled source supplies this Int64 public input for each run.
    std::uint32_t interval_ms{0}; // Positive for continuous ticks, zero for external events.
    std::optional<CameraTriggerBinding> camera{};
    bool operator==(const WorkflowTrigger&) const = default;
};
struct WorkflowRunPolicy {
    static constexpr std::uint32_t max_ms = 2'147'483'647;
    std::uint32_t interval_ms{}; // Zero retains the source's existing cadence.
    bool stop_on_ng{};
    std::uint32_t timeout_ms{}; // Whole workflow, excluding admission and cleanup.
    bool operator==(const WorkflowRunPolicy&) const = default;
};
struct Workflow {
    core::WorkflowId id;
    std::string name;
    PublicInterface interface;
    std::vector<Node> nodes; // Editable order, never an identity or execution schedule.
    std::vector<ControlLink> control_links;
    std::vector<Containment> containment; // Group ownership, independent of both graphs.
    std::vector<core::NodeId> entries;
    std::vector<OutputMapping> outputs;
    bool enabled{true};
    std::vector<ControlOutputMapping> control_exports;
    WorkflowAdmission admission{};
    std::optional<WorkflowTrigger> trigger{};
    std::vector<core::GlobalVariableDefinition> local_variables{};
    WorkflowRunPolicy run_policy{};
};
struct DisplayColor {
    std::uint8_t red, green, blue;
    bool operator==(const DisplayColor&) const = default;
};
using ClassPalette = std::map<std::uint8_t, DisplayColor>;
struct OverlayLayer {
    bool visible{true};
    core::DisplayItemStyle style;
    bool operator==(const OverlayLayer&) const = default;
};
struct GraphicDisplayItem {
    core::SchemaId item;
    OverlayLayer layer;
    bool operator==(const GraphicDisplayItem&) const = default;
};
// The token is presentation text. Only the structured reference identifies the source.
struct DisplayTextField {
    std::string token;
    IndexOutputReference source;
    bool operator==(const DisplayTextField&) const = default;
};
struct TextDisplayItem {
    core::SchemaId item;
    OverlayLayer layer;
    std::string caption;
    int font_size{16}, text_x{}, text_y{};
    std::optional<IndexOutputReference> text_x_source{}, text_y_source{}, caption_source{};
    bool append_judgement{false};
    std::vector<DisplayTextField> fields{};
    bool operator==(const TextDisplayItem&) const = default;
};
struct UpstreamDisplayItem {
    IndexOutputReference source;
    core::SchemaId item;
    bool visible{true};
    std::optional<core::DisplayItemStyle> style{};
    bool operator==(const UpstreamDisplayItem&) const = default;
};
using UpstreamDisplay = std::vector<UpstreamDisplayItem>;
inline constexpr std::uint32_t module_display_version = 2;
struct ModuleDisplayConfig {
    std::vector<GraphicDisplayItem> graphics;
    std::vector<TextDisplayItem> texts;
    UpstreamDisplay upstream;
    [[nodiscard]] bool empty() const noexcept { return graphics.empty() && texts.empty() && upstream.empty(); }
    bool operator==(const ModuleDisplayConfig&) const = default;
};
// Debug exposure belongs to the owning node's presentation. Moving/copying the
// placement carries local schema IDs without embedding a second node reference.
struct DebugParameter {
    core::ParameterId id;
    std::string group;
    std::string label;
    bool operator==(const DebugParameter&) const = default;
};
struct DebugOutput {
    core::OutputId id;
    bool include_node_name{true};
    bool operator==(const DebugOutput&) const = default;
};
struct DebugPresentation {
    std::vector<DebugParameter> parameters;
    std::vector<DebugOutput> outputs;
    bool operator==(const DebugPresentation&) const = default;
};
struct NodePlacement {
    core::NodeId node;
    double x;
    double y;
    ClassPalette class_palette{};
    ModuleDisplayConfig display{};
    DebugPresentation debug{};
};
template<class Visitor>
void visit_display_references(NodePlacement& placement, Visitor visit)
{
    for (auto& display : placement.display.texts) {
        if (display.text_x_source) { visit(*display.text_x_source); }
        if (display.text_y_source) { visit(*display.text_y_source); }
        if (display.caption_source) { visit(*display.caption_source); }
        for (auto& field : display.fields) { visit(field.source); }
    }
    for (auto& entry : placement.display.upstream) { visit(entry.source); }
}
struct WorkflowLayout { core::WorkflowId workflow; std::vector<NodePlacement> nodes; };
inline constexpr std::uint32_t solution_graph_manifest_version = 2;
struct WorkflowControlLink {
    core::WorkflowId source;
    core::WorkflowId target;
    std::optional<core::ControlOutputId> output{};
    bool operator==(const WorkflowControlLink&) const = default;
};
struct WorkflowPortBinding {
    core::WorkflowId source;
    core::OutputId output;
    core::WorkflowId target;
    core::InputId input;
    bool operator==(const WorkflowPortBinding&) const = default;
};
struct SolutionGraph {
    std::vector<core::WorkflowId> entries;
    std::vector<WorkflowControlLink> links;
    std::vector<WorkflowPortBinding> bindings;
    bool operator==(const SolutionGraph&) const = default;
};
struct ImageArchivePolicy {
    static constexpr std::uint32_t max_images_per_file = 65536;
    core::ResourcePath directory;
    std::uint32_t images_per_file{64};
    bool operator==(const ImageArchivePolicy&) const = default;
};
struct SendDefinition {
    core::SendDefinitionId id;
    std::string name;
    core::ResourceId device;
    std::string pattern;
    std::optional<core::PlcAddressId> address{};
    std::optional<std::string> direct_separator{}; // Direct mode, with this literal between adjacent fields.
    std::uint32_t timeout_ms{1000};
};
// Editor-only configurations. These identities never denote device resources.
enum class HkrTriggerSource { Software, Line0, Line1, Line2, Line3 };
enum class HkrTriggerSelector { FrameBurstStart, LineStart };
enum class MatroxGainMode { Off, Once, Continuous };
struct HkrConfig {
    std::optional<std::uint32_t> width{}, height{};
    bool trigger_enabled{};
    std::optional<HkrTriggerSource> source{};
    std::optional<HkrTriggerSelector> selector{};
    bool operator==(const HkrConfig&) const = default;
};
struct DalsaConfig {
    std::optional<std::uint32_t> buffer_count{};
    bool operator==(const DalsaConfig&) const = default;
};
struct MatroxConfig {
    std::optional<double> frame_rate{}, exposure_us{}, gain{};
    std::optional<MatroxGainMode> gain_mode{};
    bool operator==(const MatroxConfig&) const = default;
};
struct FrameGrabberCamera {
    core::FrameGrabberCameraId id;
    core::CameraId camera_id;
    std::string name;
    std::uint32_t order; // Zero-based row among all cameras, independent of camera_id.
    std::optional<core::ResourcePath> file{};
    std::variant<HkrConfig, DalsaConfig, MatroxConfig> config{};
    bool operator==(const FrameGrabberCamera&) const = default;
};
struct Solution {
    core::SolutionId id;
    std::string name;
    std::uint32_t format_version;
    std::uint64_t revision;
    std::vector<Workflow> workflows;
    std::vector<core::ResourceDefinition> resources;
    std::vector<core::GlobalVariableDefinition> variables;
    std::vector<core::DataQueueDefinition> queues;
    std::vector<core::CoordinateFrameDefinition> coordinates;
    std::vector<WorkflowLayout> layouts;
    std::optional<SolutionGraph> graph{};
    std::optional<ImageArchivePolicy> image_archive{};
    std::vector<CommunicationEventRule> communication_events{};
    std::vector<CommunicationSignalRule> communication_signals{};
    std::vector<CameraTriggerRoute> camera_trigger_routes{};
    std::vector<SendDefinition> send_definitions{};
    // Offline import decisions. A published solution and its manifest must have no pending entries.
    std::vector<core::ResourceId> pending_tcp_send_review{};
    std::vector<FrameGrabberCamera> frame_grabber_cameras{};
};
[[nodiscard]] bool is_camera_resource(const core::ResourceDefinition& resource) noexcept;
using CameraIdCatalog = std::map<core::ResourceId, core::CameraId>;
// Compatibility for old, in-memory definitions without explicit numbers.
[[nodiscard]] core::Result<CameraIdCatalog> camera_id_catalog(std::span<const core::ResourceDefinition> resources);
[[nodiscard]] core::Result<CameraIdCatalog> camera_id_catalog(const Solution& solution);
[[nodiscard]] core::Result<std::monostate> validate_frame_grabber_cameras(const Solution& solution);
[[nodiscard]] core::Result<core::CameraId> resolve_camera_id(const Solution& solution, core::ResourceId id);
[[nodiscard]] core::Result<core::CameraId> resolve_camera_id(std::span<const core::ResourceDefinition> resources, core::ResourceId id);
[[nodiscard]] core::Result<core::CameraId> allocate_camera_id(const Solution& solution,
    std::span<const core::CameraId> reserved = {});
[[nodiscard]] std::string camera_display_name(core::CameraId id, std::string_view name);
[[nodiscard]] std::string camera_display_name(const Solution& solution, const core::ResourceDefinition& resource);
[[nodiscard]] core::Result<std::monostate> validate_camera_trigger_route_shape(const Solution& solution, const CameraTriggerRoute& route);

[[nodiscard]] core::Result<std::monostate> validate_communication_event_shape(const Solution& solution,
    const CommunicationEventRule& rule);
[[nodiscard]] core::Result<std::monostate> validate_communication_signal_shape(const Solution& solution,
    const CommunicationSignalRule& rule);

// Borrowed pointers remain valid only while their editable owner is unchanged/alive.
[[nodiscard]] const Workflow* find_workflow(const Solution& solution, const core::WorkflowId& id) noexcept;
[[nodiscard]] const Node* find_node(const Workflow& workflow, const core::NodeId& id) noexcept;
[[nodiscard]] const std::vector<core::GlobalVariableDefinition>& local_variable_definitions(const Workflow& workflow, core::NodeId node) noexcept;
[[nodiscard]] const NodePlacement* find_placement(const Solution& solution, const core::WorkflowId& workflow,
    const core::NodeId& node) noexcept;
[[nodiscard]] core::Result<std::vector<core::NodeId>> children(const Workflow& workflow,
    std::optional<core::NodeId> parent = std::nullopt);
[[nodiscard]] core::Result<std::vector<core::NodeId>> descendants(const Workflow& workflow, const core::NodeId& group);
[[nodiscard]] core::Result<std::monostate> validate_public_interface(const PublicInterface& interface);
[[nodiscard]] core::Result<std::monostate> validate_solution_graph(const Solution& solution);
[[nodiscard]] core::Result<std::monostate> validate_workflow_admission(const WorkflowAdmission& admission);
[[nodiscard]] core::Result<std::monostate> validate_workflow_trigger(const Workflow& workflow);
[[nodiscard]] core::Result<std::monostate> validate_node_execution_policy(const NodeExecutionPolicy& policy,
    const core::ToolDescriptor& tool);
// Solution envelope, stable identities and the shared definition catalogs.
[[nodiscard]] core::Result<std::monostate> validate_global_invariants(const Solution& solution);
// Local shape, identity and containment checks only. Not proof of executability:
// references, boundary/type compatibility and control/data cycles are checked in S2.5.
[[nodiscard]] core::Result<std::monostate> validate_model_shape(const Solution& solution);

} // namespace visionpro::workflow
