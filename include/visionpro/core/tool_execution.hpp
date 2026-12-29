#pragma once

#include <visionpro/core/local_image.hpp>
#include <visionpro/core/timing.hpp>
#include <visionpro/core/tool_descriptor.hpp>

#include <chrono>
#include <functional>
#include <atomic>
#include <thread>
#include <memory>
#include <span>

namespace visionpro::core {

class SharedData;
class CorrelationJoinAccess;

struct ToolExecutionConfigurationData {
    SolutionSessionId session;
    ConfigSnapshotId snapshot;
    WorkflowId workflow;
    NodeId node;
    ToolDescriptor tool;
    // Exactly the SnapshotBuild parameters, already fixed by the workflow layer.
    std::vector<FixedToolParameter> parameters;
    std::vector<ToolResourceBinding> resources;
    std::vector<SharedTargetId> shared_targets{};
    std::optional<SendDefinitionId> send_definition{};
    std::vector<ControlTarget> control_targets{};
};
class ToolExecutionConfiguration final {
public:
    ToolExecutionConfiguration(const ToolExecutionConfiguration&) noexcept = default;
    ToolExecutionConfiguration& operator=(const ToolExecutionConfiguration&) noexcept = default;
    ToolExecutionConfiguration(ToolExecutionConfiguration&& other) noexcept : data_(other.data_) {}
    ToolExecutionConfiguration& operator=(ToolExecutionConfiguration&& other) noexcept { data_ = other.data_; return *this; }
    [[nodiscard]] static Result<ToolExecutionConfiguration> create(const ToolExecutionConfigurationData& data);
    [[nodiscard]] const ToolExecutionConfigurationData& data() const noexcept;
    // Immutable node-specific state specification, derived from fixed parameters.
    [[nodiscard]] const std::optional<NodeStateDefinition>& effective_state() const noexcept;
private:
    struct Storage;
    explicit ToolExecutionConfiguration(std::shared_ptr<const Storage> data) : data_(std::move(data)) {}
    std::shared_ptr<const Storage> data_;
};

struct ToolInvocationIdentity {
    SolutionSessionId session;
    ConfigSnapshotId snapshot;
    InvocationKey invocation;
    AttemptId attempt;
    auto operator<=>(const ToolInvocationIdentity&) const = default;
};

// One protocol operation per logical invocation. Endpoints issuing multiple commands
// also need their own command index when constructing protocol deduplication keys.
[[nodiscard]] inline SessionInvocationKey operation_key(const ToolInvocationIdentity& identity) noexcept
{ return {identity.session, identity.invocation}; }

namespace detail { struct InvocationState; }
// One invocation's access to initialized state. Writes stop at logical
// completion, and reads remain available through backend cleanup.
class ToolStateAccess {
public:
    virtual ~ToolStateAccess() = default;
    [[nodiscard]] virtual const NodeStateKey& key() const noexcept = 0;
    [[nodiscard]] virtual const ToolInvocationIdentity& identity() const noexcept = 0;
    [[nodiscard]] virtual Result<DataValue> read() const = 0;
    [[nodiscard]] virtual Result<std::monostate> write(const DataValue& value) = 0;
private:
    friend class InvocationCompletion;
    friend class InvocationOperation;
    friend struct detail::InvocationState;
    // Implemented by the state service. These hooks must not reenter the
    // operation. Sealing closes writes, and finish revokes backend access.
    virtual void seal() noexcept = 0;
    virtual void finish() noexcept = 0;
    std::atomic<bool> started_{false};
};

struct FixedToolInput { InputId id; DataValue value; };
struct FixedInvocationParameter { ParameterId id; DataValue value; };
[[nodiscard]] bool message_filtered(const ToolDescriptor& descriptor, std::span<const FixedInvocationParameter> parameters);
using ToolValueTarget = std::variant<InputId, ParameterId>;
enum class ToolJudgement { NotEvaluated, OK, NG };
struct ResolvedDisplayItem {
    ToolValueTarget target;
    std::size_t element_index;
    ToolJudgement judgement;
    std::optional<DisplayItemStyle> style;
};
struct ResolvedRegionInput {
    ToolValueTarget target;
    InheritedRegion reference;
    RegionDefinition value;
    ToolInvocationIdentity producer;
    std::size_t source_index{0};
    std::vector<DiagnosticPathStep> path;
    std::shared_ptr<const ImageProvenance> provenance{};
};

// A spatial transform maps coordinates. It cannot establish acquisition identity.
[[nodiscard]] Result<std::monostate> validate_region_reference(const InheritedRegion& reference,
    const ImageProvenance* source, const ImageFrame* target);

// Adapter-owned RAII lease. Concrete capabilities stay in typed adapter interfaces;
// no opaque device handle or service lookup is exposed through the invocation ABI.
class ResourceLease {
public:
    virtual ~ResourceLease() = default;
    [[nodiscard]] const ResourceReference& reference() const noexcept { return reference_; }
protected:
    explicit ResourceLease(ResourceReference reference) : reference_(std::move(reference)) {}
private:
    ResourceReference reference_;
};
struct InvocationResourceLease { SchemaId slot; std::shared_ptr<const ResourceLease> lease; };
class ImageArchiveWriter;
struct InvocationContextData {
    ToolExecutionConfiguration configuration;
    ToolInvocationIdentity identity;
    // Complete resolved values, including materialized defaults. No binding lookup
    // or fallback occurs here. Workflow validates runtime domains and constraints.
    std::vector<FixedToolInput> inputs;
    std::vector<FixedInvocationParameter> parameters;
    std::vector<ResolvedRegionInput> regions;
    std::vector<InvocationResourceLease> resources;
    // Attached by the state service after preparation and initialization.
    std::shared_ptr<ToolStateAccess> state{};
    std::shared_ptr<SharedData> shared_data{};
    std::shared_ptr<CorrelationJoinAccess> correlation_join{};
    std::optional<std::vector<std::string>> changed_image_files{};
    std::shared_ptr<ImageArchiveWriter> image_archive_writer{};
    std::shared_ptr<ImageArchiveWriter> image_storage_writer{};
    std::vector<ResolvedDisplayItem> display_items{};
    // Side-effecting calls can recheck admission just before issuing a device command.
    std::function<bool()> still_enabled{};
    std::optional<LocalImagePick> local_image{};
    std::optional<LocalImageVersion> directory_version{};
};
class InvocationContext final {
public:
    InvocationContext(const InvocationContext&) noexcept = default;
    InvocationContext& operator=(const InvocationContext&) noexcept = default;
    InvocationContext(InvocationContext&& other) noexcept : data_(other.data_) {}
    InvocationContext& operator=(InvocationContext&& other) noexcept { data_ = other.data_; return *this; }
    [[nodiscard]] static Result<InvocationContext> create(const InvocationContextData& data);
    [[nodiscard]] const InvocationContextData& data() const noexcept { return *data_; }
private:
    explicit InvocationContext(std::shared_ptr<const InvocationContextData> data) : data_(std::move(data)) {}
    std::shared_ptr<const InvocationContextData> data_;
};

enum class ToolCompletionStatus { Succeeded, Failed, Cancelled, TimedOut };
struct ToolOutput { OutputId id; OutputContent content; };
struct ToolCompletion {
    ToolInvocationIdentity identity;
    ToolCompletionStatus status;
    ToolJudgement judgement;
    std::vector<ToolOutput> outputs;
    std::vector<Diagnostic> diagnostics;
    std::optional<std::chrono::nanoseconds> elapsed{};
    std::vector<ControlOutputId> selected_control_outputs{};
    std::vector<TimingMeasurement> timings{};
    InvocationFlow flow{InvocationFlow::Continue};
    std::optional<std::size_t> local_image_index{};
};
[[nodiscard]] Result<std::monostate> validate_tool_completion(const InvocationContext& context,
    const ToolCompletion& result);
// Borrows the declared reference from this exact invocation or its completion.
[[nodiscard]] const ImageFrame* reference_image(const InvocationContext& context, const ToolCompletion& result);
// No provenance for image-independent tools. Missing references on image tools
// yield a non-null, unverified provenance so they cannot become static guides.
[[nodiscard]] std::shared_ptr<const ImageProvenance> result_image_provenance(
    const InvocationContext& context, const ToolCompletion& result);

class InvocationOperation;
class InvocationControl;
class ToolInstanceFactory;
class InvocationCompletion final {
public:
    InvocationCompletion(const InvocationCompletion&) noexcept = default;
    InvocationCompletion& operator=(const InvocationCompletion&) noexcept = default;
    InvocationCompletion(InvocationCompletion&& other) noexcept : state_(other.state_) {}
    InvocationCompletion& operator=(InvocationCompletion&& other) noexcept { state_ = other.state_; return *this; }
    // A backend retains this token until it can prove no callback/worker still
    // accesses the context, instance or leases. Completion alone does not release them.
    // Before start returns its observable operation, a startup failure takes
    // precedence over a provisional callback completion from that startup.
    // Register control BEFORE launching asynchronous activity. Until registration,
    // begin failure promises there is no asynchronous activity needing cleanup.
    [[nodiscard]] Result<std::monostate> register_control(std::shared_ptr<InvocationControl> control) const;
    [[nodiscard]] Result<std::monostate> complete(const ToolCompletion& result) const;
    // Report that backend work has stopped. PhysicalExit is published after
    // startup and any in-flight cancellation callback have returned and the
    // operation has released its owned invocation state.
    [[nodiscard]] Result<std::monostate> mark_exited() const;
    [[nodiscard]] bool cancellation_requested() const;
private:
    friend class InvocationOperation;
    explicit InvocationCompletion(std::shared_ptr<detail::InvocationState> state) : state_(std::move(state)) {}
    std::shared_ptr<detail::InvocationState> state_;
};
class InvocationControl {
public:
    virtual ~InvocationControl() = default;
    // Called outside operation locks. May report completion and backend exit
    // synchronously; the operation defers cleanup until this callback returns.
    virtual void request_cancel() = 0;
};
struct AsynchronousInvocation { std::shared_ptr<InvocationControl> control; };
using InvocationStart = std::variant<ToolCompletion, AsynchronousInvocation>;
class ToolInstance {
public:
    virtual ~ToolInstance() = default;
    [[nodiscard]] const ToolExecutionConfiguration& configuration() const noexcept { return configuration_; }
protected:
    explicit ToolInstance(ToolExecutionConfiguration configuration) : configuration_(std::move(configuration)) {}
    // The state service invokes this once per state domain and generation,
    // with the prepared inputs but without a state access lease.
    [[nodiscard]] virtual Result<DataValue> initialize_state(const InvocationContext&, const DataValue& initial)
    { return initial; }
    // Returning ToolCompletion promises physical exit. Asynchronous work first
    // registers control and retains completion; its returned control must match.
    [[nodiscard]] virtual Result<InvocationStart> begin(std::shared_ptr<const InvocationContext> context,
        InvocationCompletion completion) = 0;
private:
    friend class InvocationOperation;
    friend class InvocationCompletion;
    friend struct detail::InvocationState;
    friend Result<std::shared_ptr<ToolInstance>> create_tool_instance(ToolInstanceFactory&, const ToolExecutionConfiguration&);
    friend Result<DataValue> initialize_tool_state(ToolInstance&, const InvocationContext&, const DataValue&);
    ToolExecutionConfiguration configuration_;
    std::atomic<std::size_t> active_{0};
    std::atomic<bool> issued_{false};
};
class ToolInstanceFactory {
public:
    virtual ~ToolInstanceFactory() = default;
    // The registry is shared by concurrent runs. Distinct invocations may
    // call create concurrently and must receive separately owned instances.
    // Each successful call creates an independent instance for this fixed configuration.
    [[nodiscard]] virtual Result<std::shared_ptr<ToolInstance>> create(const ToolExecutionConfiguration& configuration) = 0;
};
[[nodiscard]] Result<std::shared_ptr<ToolInstance>> create_tool_instance(ToolInstanceFactory& factory,
    const ToolExecutionConfiguration& configuration);
[[nodiscard]] Result<DataValue> initialize_tool_state(ToolInstance& instance, const InvocationContext& context,
    const DataValue& initial);

struct InvocationProgress {
    std::optional<ToolCompletion> completion;
    bool physically_exited{false};
    bool cancellation_requested{false};
    std::optional<std::chrono::steady_clock::time_point> completed_at{};
};
enum class InvocationWaitTarget { LogicalCompletion, PhysicalExit };
enum class InvocationWaitOutcome { Reached, TimedOut };
struct InvocationWaitResult { InvocationWaitOutcome outcome; InvocationProgress progress; };
enum class CancellationRequest { Requested, AlreadyRequested, AlreadyExited, CleanupInProgress };

class InvocationWakeup {
public:
    virtual ~InvocationWakeup() = default;
    // Called outside operation locks on the registering or backend thread.
    // Implementations should enqueue a wakeup and return promptly. Concurrent
    // signals for different targets need not arrive in transition order.
    virtual void signal(const ToolInvocationIdentity& identity, InvocationWaitTarget target) noexcept = 0;
};

class InvocationOperation final {
public:
    InvocationOperation(const InvocationOperation&) noexcept = default;
    InvocationOperation& operator=(const InvocationOperation&) noexcept = default;
    InvocationOperation(InvocationOperation&& other) noexcept : state_(other.state_) {}
    InvocationOperation& operator=(InvocationOperation&& other) noexcept { state_ = other.state_; return *this; }
    // An empty worker runs begin on an owned thread so the scheduler can arbitrate
    // its deadline while begin is blocked. The owner joins it at physical exit.
    [[nodiscard]] static Result<InvocationOperation> start(std::shared_ptr<ToolInstance> instance,
        const InvocationContext& context, std::jthread* begin_worker = nullptr);
    // Blocking session close must reject reentry from either begin or a cancellation callback.
    [[nodiscard]] static bool on_backend_thread(SolutionSessionId session) noexcept;
    [[nodiscard]] InvocationProgress poll() const;
    [[nodiscard]] bool physically_exited() const;
    // One weakly held, one-shot notification per target. If the target has
    // already been reached, signal synchronously before returning.
    [[nodiscard]] Result<std::monostate> notify_when(InvocationWaitTarget target,
        std::weak_ptr<InvocationWakeup> wakeup) const;
    [[nodiscard]] Result<InvocationWaitResult> wait_for(InvocationWaitTarget target, std::chrono::milliseconds timeout) const;
    [[nodiscard]] Result<CancellationRequest> request_cancel() const;
private:
    static void begin(const std::shared_ptr<detail::InvocationState>& state);
    explicit InvocationOperation(std::shared_ptr<detail::InvocationState> state) : state_(std::move(state)) {}
    std::shared_ptr<detail::InvocationState> state_;
};

} // namespace visionpro::core
