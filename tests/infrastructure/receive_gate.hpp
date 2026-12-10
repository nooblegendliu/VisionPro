#pragma once

#include "communication_loopback.hpp"
#include "communication_worker.hpp"

#include <visionpro/core/tool_registry.hpp>

namespace visionpro::test::loopback {

// The peer releases a workflow by writing one frame. Node outputs are irrelevant to the gate.
inline constexpr std::string_view receive_gate_type = "test.loopback.receive_gate";

inline ToolRegistration receive_gate_registration()
{
    class Gate final : public ToolInstance {
    public:
        explicit Gate(const ToolExecutionConfiguration& configuration) : ToolInstance(configuration) {}
    private:
        Result<InvocationStart> begin(std::shared_ptr<const InvocationContext> call, InvocationCompletion done) override
        {
            return tools::start_communication_worker(std::move(call), done,
                [](const InvocationContextData& context, std::stop_token stop, ToolCompletion&) -> Result<std::monostate> {
                    const auto& endpoint = static_cast<const CommunicationLease&>(*context.resources.front().lease);
                    auto read = endpoint.receive_frame(std::chrono::seconds{5}, stop);
                    if (auto* error = std::get_if<Diagnostic>(&read)) { return std::move(*error); }
                    return std::monostate{};
                });
        }
    };
    class Factory final : public ToolInstanceFactory {
        Result<std::shared_ptr<ToolInstance>> create(const ToolExecutionConfiguration& configuration) override
        { return std::shared_ptr<ToolInstance>{std::make_shared<Gate>(configuration)}; }
    };
    const auto schema = take(SchemaIdFactory::parse<SchemaId>(receive_gate_type));
    ToolDescriptor descriptor{take(SchemaIdFactory::parse<ToolTypeId>(receive_gate_type)), "Wait for test peer", 1, {schema,1}};
    descriptor.resources = {{take(SchemaIdFactory::parse<SchemaId>("endpoint")), ResourceKind::Device, true, true}};
    descriptor.execution.mode = ToolExecutionMode::Asynchronous;
    descriptor.execution.cancellation = ToolCancellation::Cooperative;
    return {std::move(descriptor), {schema,1,1}, std::make_shared<Factory>()};
}

} // namespace visionpro::test::loopback
