#pragma once

#include <visionpro/core/value.hpp>
#include <visionpro/core/resource.hpp>
#include <visionpro/core/state.hpp>
#include <visionpro/core/tool_output.hpp>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace visionpro::core {

enum class BindingSourceKind { Constant, RunOutput, PublicInput, Resource, GlobalRead };
enum class BindingCardinality { SingleSource, MultipleSources, CollectionSource };
enum class BindingTime { SnapshotBuild, BeforeInvocation };
enum class ConversionKind { Exact, WrapOptional, Int64ToFloat64Explicit };
enum class MissingReason { NotSelected, Disabled, ToolDidNotProduce, ConditionNotMet };

struct DisplayItemStyle {
    std::string ok_color;
    std::string ng_color;
    int opacity{100};
    int thickness{1};
    std::string color{};
    [[nodiscard]] bool valid() const noexcept;
    bool operator==(const DisplayItemStyle&) const = default;
};

struct BindingPolicy {
    std::vector<BindingSourceKind> allowed_sources{BindingSourceKind::Constant};
    BindingCardinality cardinality{BindingCardinality::SingleSource};
    BindingTime time{BindingTime::BeforeInvocation};
    std::vector<ConversionKind> allowed_conversions{ConversionKind::Exact, ConversionKind::WrapOptional};
    bool allow_dynamic_index{false};
    // An unbound input can still use its declared None default.
    bool allow_bound_none{true};
    // Some inputs give an absent value one specific meaning at execution time.
    std::optional<std::vector<MissingReason>> required_absence{};
    [[nodiscard]] bool accepts_bound_value(const DataValue& value) const
    { return allow_bound_none || value.type().kind() != TypeKind::Optional || value.optional_value(); }
};

struct IntegerRange { std::int64_t minimum; std::int64_t maximum; };
struct RealRange { double minimum; double maximum; };

struct ValueConstraints {
    std::optional<IntegerRange> integer_range;
    std::optional<RealRange> real_range;
    std::vector<ConfigValue> allowed_values;
    // String: UTF-8 bytes; Binary: bytes; List: number of elements. Never truncates.
    std::optional<std::size_t> max_length;
};


struct ParameterDescriptor {
    ParameterId id;
    std::string display_name;
    DataType type;
    bool required{true};
    std::optional<ConfigValue> default_value;
    ValueConstraints constraints;
    BindingPolicy binding;
    ValueSemantics semantics;
    bool subscribable{false};
    bool structural{false};
    // Additional invariants of a typed configuration value, e.g. ordered bounds in a record.
    Result<std::monostate> (*validate_value)(const ConfigValue&){};
};

struct InputDescriptor {
    InputId id;
    std::string display_name;
    DataType type;
    bool required{true};
    std::optional<ConfigValue> default_value;
    ValueConstraints constraints;
    BindingPolicy binding;
    ValueSemantics semantics;
};

// Direction and data/control identity are encoded by these distinct structures.
struct OutputDescriptor {
    OutputId id;
    std::string display_name;
    DataType type;
    ValueSemantics semantics;
    bool required{true};
    // A successful non-required output still reports its declared omission explicitly.
    std::vector<OutputAbsenceReason> allowed_absence{};
    // Stable display item identifiers supported by this output's producer.
    std::vector<SchemaId> display_items{};
};

struct ControlOutputDescriptor { ControlOutputId id; std::string display_name; };

struct ToolSchema {
    SchemaId id;
    std::uint32_t version;
    std::vector<CapabilityId> required_capabilities;
    bool complete{true};
};

enum class ToolExecutionMode { Synchronous, Asynchronous };
enum class ToolInstanceLifetime { Invocation, WorkflowRun, SolutionSession };
enum class ToolReentrancy { Serialized, Reentrant };
enum class ToolEffects { None, State, External };
enum class ToolCancellation { Unsupported, Cooperative };
// Idempotent is for pure computation. ProtocolDeduplicated requires an external
// endpoint that deduplicates by logical operation across delivery attempts.
enum class ToolRetry { Never, Idempotent, ProtocolDeduplicated, StagedState };
struct ToolExecutionPolicy {
    ToolExecutionMode mode{ToolExecutionMode::Synchronous};
    ToolInstanceLifetime lifetime{ToolInstanceLifetime::Invocation};
    ToolReentrancy reentrancy{ToolReentrancy::Serialized};
    ToolEffects effects{ToolEffects::None};
    ToolCancellation cancellation{ToolCancellation::Unsupported};
    ToolRetry retry{ToolRetry::Never};
    bool operator==(const ToolExecutionPolicy&) const = default;
};

struct StatePolicyChoice {
    EnumMemberId choice;
    StateScope scope;
    StateResetPolicy reset;
    bool operator==(const StatePolicyChoice&) const = default;
};
struct StatePolicyParameter {
    ParameterId id;
    std::vector<StatePolicyChoice> choices;
    bool operator==(const StatePolicyParameter&) const = default;
};
// Unmapped fields keep their values from the tool's state definition.
// The referenced parameters are validated and fixed before invocation.
struct StateParameterProjection {
    std::optional<ParameterId> initial_value;
    std::optional<StatePolicyParameter> policy;
    bool operator==(const StateParameterProjection&) const = default;
};

enum class SharedTargetKind { Variable, Queue };
using SharedTargetId = std::variant<VariableId, QueueId>;
struct SharedTargetRequirement {
    SharedTargetKind kind;
    DataType type;
    bool multiple{false};
    // An explicit writer owns this destination; result-variable mappings may not also write it.
    bool writes{false};
    bool operator==(const SharedTargetRequirement&) const = default;
};

struct FixedToolParameter { ParameterId id; ConfigValue value; };
struct ToolResourceBinding { SchemaId slot; ResourceReference resource; };
struct ToolMessageFilter {
    ParameterId input;
    ParameterId expected;
    bool operator==(const ToolMessageFilter&) const = default;
};
enum class ToolMaturity { Production, Experimental, Legacy, Demo };
enum class ToolCatalogView { Standard, Developer };
struct ToolCatalogMetadata {
    ToolMaturity maturity{ToolMaturity::Experimental};
};
struct ToolDescriptor {
    ToolTypeId id;
    std::string display_name;
    std::uint32_t config_version;
    ToolSchema schema;
    std::vector<ParameterDescriptor> parameters;
    std::vector<InputDescriptor> inputs;
    std::vector<OutputDescriptor> outputs;
    std::vector<ControlOutputDescriptor> control_outputs;
    std::optional<NodeStateDefinition> state;
    std::vector<ResourceRequirement> resources;
    std::optional<RegionCapabilities> region_capabilities;
    std::vector<PixelFormat> image_formats;
    ToolExecutionPolicy execution;
    StateParameterProjection state_parameters;
    std::optional<SharedTargetRequirement> shared_target{};
    bool requires_correlation_join{false};
    // Selects the node's active ports and execution policy from its fixed configuration.
    void (*specialize)(ToolDescriptor&, std::span<const FixedToolParameter>, std::span<const ToolResourceBinding>){};
    bool may_end_continuous{};
    std::optional<ToolMessageFilter> message_filter{};
    // Runs reaching this shared state must advance it in admission order.
    bool state_in_admission_order{};
    // An optional integer output exposes module completion to bindings on an error route.
    std::optional<OutputId> module_status_output{};
    bool uses_display_item_styles{};
    // Product discovery metadata. It does not participate in the execution contract.
    ToolCatalogMetadata catalog{};
    // Every successful control link or export from this tool must name a declared outlet.
    bool named_success_only{};
    // Ordered one-to-one contracts for heterogeneous shared targets.
    std::vector<SharedTargetRequirement> shared_target_specs{};
    [[nodiscard]] bool has_shared_targets() const noexcept
    { return shared_target.has_value() || !shared_target_specs.empty(); }
    [[nodiscard]] const SharedTargetRequirement& shared_requirement(std::size_t index) const
    { return shared_target ? *shared_target : shared_target_specs.at(index); }
};

[[nodiscard]] constexpr bool is_tool_discoverable(ToolMaturity maturity, ToolCatalogView view) noexcept
{
    return view == ToolCatalogView::Developer || maturity == ToolMaturity::Production;
}

struct SchemaSupport {
    SchemaId id;
    std::uint32_t minimum_version;
    std::uint32_t maximum_version;
    std::vector<CapabilityId> capabilities;
};

[[nodiscard]] Result<std::monostate> validate_descriptor(const ToolDescriptor& descriptor);
[[nodiscard]] Result<std::monostate> validate_shared_targets(const ToolDescriptor& descriptor,
    std::span<const SharedTargetId> targets);
[[nodiscard]] Result<std::monostate> validate_input_descriptor(const InputDescriptor& descriptor);
[[nodiscard]] Result<std::monostate> validate_output_descriptor(const OutputDescriptor& descriptor);
[[nodiscard]] bool allows_output_absence(const OutputDescriptor& descriptor, OutputAbsenceReason reason);
[[nodiscard]] Result<std::monostate> validate_image_support(const ToolDescriptor& descriptor, const ImageHandle& image);
[[nodiscard]] Result<std::monostate> validate_schema_support(
    const ToolDescriptor& descriptor, const SchemaSupport& support);

[[nodiscard]] Result<ConfigValue> validate_parameter_value(
    const ParameterDescriptor& descriptor, const std::optional<ConfigValue>& configured);
[[nodiscard]] Result<ConfigValue> validate_input_value(
    const InputDescriptor& descriptor, const std::optional<ConfigValue>& configured);

// nullopt means an UNCONFIGURED source, not Pending or a missing runtime result.
// Only an unconfigured source may use a declared default. A failed source never does.
[[nodiscard]] Result<ConfigValue> resolve_parameter_value(
    const ParameterDescriptor& descriptor, const std::optional<Result<ConfigValue>>& source);
[[nodiscard]] Result<ConfigValue> resolve_input_value(
    const InputDescriptor& descriptor, const std::optional<Result<ConfigValue>>& source);

// Metadata checks only. MultipleSources checks one source against the list element;
// scheduling, aggregation, runtime resource resolution and conversion execution are later work.
[[nodiscard]] Result<std::monostate> validate_binding(const ParameterDescriptor& target,
    BindingSourceKind source, const DataType& source_type, ConversionKind conversion);
[[nodiscard]] Result<std::monostate> validate_binding(const InputDescriptor& target,
    BindingSourceKind source, const DataType& source_type, ConversionKind conversion);

} // namespace visionpro::core
