#include "tool_catalog.hpp"
#include "production_tool_catalog.hpp"

#include <visionpro/core/id_factory.hpp>
#include <visionpro/core/schema_id_factory.hpp>
#include <visionpro/workflow/model.hpp>
#ifdef VISIONPRO_WITH_OPENCV
#include <visionpro/core/runtime_id_factory.hpp>
#include <visionpro/infrastructure/solution_file.hpp>
#include <visionpro/workflow/tool_execution.hpp>
#endif

#include <algorithm>
#include <iostream>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {
using namespace visionpro::core;
using namespace visionpro::workflow;

void check(bool condition, std::string_view message)
{
    if (!condition) { throw std::runtime_error(std::string(message)); }
}

template<class T> T take(Result<T> result)
{
    if (const auto* error = std::get_if<Diagnostic>(&result)) { throw std::runtime_error(error->message); }
    return std::get<T>(std::move(result));
}

template<class Id> Id key(std::string_view text) { return take(SchemaIdFactory::parse<Id>(text)); }

void product_catalog(const ToolRegistry& registry, const ToolRegistry& production)
{
    std::set<std::string_view> standard;
    std::set<std::string_view> demo;
    std::set<std::string_view> experimental;
    for (const auto& tool : registry.descriptors()) {
        const auto maturity = visionpro::app::catalog_maturity(tool.id);
        check(maturity && *maturity == tool.catalog.maturity, "Missing or incorrect product classification for " + std::string(tool.id.text()));
        check(is_tool_discoverable(*maturity, ToolCatalogView::Developer), "Development view lost a registered type.");
        if (is_tool_discoverable(*maturity, ToolCatalogView::Standard)) { standard.insert(tool.id.text()); }
        if (*maturity == ToolMaturity::Demo) { demo.insert(tool.id.text()); }
        if (*maturity == ToolMaturity::Experimental) { experimental.insert(tool.id.text()); }
        check(*maturity != ToolMaturity::Legacy, "Migration-only types should not be registered.");
        take(registry.validate(tool));
    }
    check(demo == std::set<std::string_view>{"visionpro.sim.file_byte", "visionpro.sim.add", "visionpro.sim.select",
        "visionpro.sim.collect", "visionpro.sim.deliver", "visionpro.sim.call_count"}, "Unexpected simulation catalog.");
    // The release count alone cannot detect one experimental ID replacing another.
    check(experimental == std::set<std::string_view>{
        "visionpro.tcp.send", "visionpro.tcp.receive", "visionpro.plc.read", "visionpro.plc.write",
        "visionpro.text.encode_utf8", "visionpro.calc.int64", "visionpro.calc.int64_accumulate",
        "visionpro.logic.and", "visionpro.logic.condition", "visionpro.format.int64_list", "visionpro.format.float64_list",
        "visionpro.shared.global_read_int64", "visionpro.shared.global_write_int64", "visionpro.shared.global_read_many_int64",
        "visionpro.shared.join_dimensions", "visionpro.shared.queue_send_fragment", "visionpro.shared.queue_receive_fragment",
        "visionpro.shared.queue_send_dimensions", "visionpro.shared.queue_receive_dimensions",
        "visionpro.shared.queue_send_text", "visionpro.shared.queue_receive_text",
        "visionpro.list.int64_at", "visionpro.judge.integer_range", "visionpro.judge.float_range",
#ifdef VISIONPRO_WITH_OPENCV
        "visionpro.list.blob_at", "visionpro.image.blob", "visionpro.calibration.fit", "visionpro.geometry.map_point",
        "visionpro.measure.distance", "visionpro.locate.template_translation", "visionpro.measure.color_mean", "visionpro.image.class_map",
#endif
    }, "Unexpected experimental catalog.");
#ifdef VISIONPRO_WITH_OPENCV
    check(registry.descriptors().size() == 46 && standard == std::set<std::string_view>{
        "visionpro.image.source", "visionpro.image.output", "visionpro.image.threshold", "visionpro.locate.blob_analysis",
        "visionpro.logic.condition_detection", "visionpro.logic.branch", "visionpro.logic.format", "visionpro.communication.send_data"},
        "Unexpected OpenCV product catalog.");
#else
    check(registry.descriptors().size() == 35 && standard == std::set<std::string_view>{
        "visionpro.image.source", "visionpro.logic.condition_detection", "visionpro.logic.branch", "visionpro.logic.format",
        "visionpro.communication.send_data"},
        "Unexpected product catalog without OpenCV.");
#endif
    std::set<std::string_view> independent;
    for (const auto& tool : production.descriptors()) {
        independent.insert(tool.id.text());
        const auto* full = registry.find_descriptor(tool.id);
        check(full && full->display_name == tool.display_name && tool.catalog.maturity == ToolMaturity::Production,
            "Production registration differs for " + std::string(tool.id.text()));
        // Registry validation compares versions, ports, bindings, effects, styles and specialization callbacks.
        take(registry.validate(tool));
        take(production.validate(*full));
        const auto& a = *registry.find_support(tool.id);
        const auto& b = *production.find_support(tool.id);
        check(a.id == b.id && a.minimum_version == b.minimum_version && a.maximum_version == b.maximum_version
            && std::ranges::is_permutation(a.capabilities, b.capabilities), "Schema support differs for " + std::string(tool.id.text()));
    }
    check(independent == standard, "Independent production catalog differs from the standard view.");
    for (const auto id : {"visionpro.image.read_file", "visionpro.camera.acquire", "visionpro.camera.frame", "test.unknown"}) {
        const auto type = key<ToolTypeId>(id);
        check(!registry.find_descriptor(type) && !visionpro::app::catalog_maturity(type), "Unexpected registration or classification.");
    }
}

#ifdef VISIONPRO_WITH_OPENCV
void reclassified_sample_contracts(const ToolRegistry& registry, const ToolRegistry& production)
{
    const auto document = take(visionpro::infrastructure::load_solution(VISIONPRO_BINARIZATION_SAMPLE, registry));
    const auto tools = registry.descriptors();
    std::vector<ToolDescriptor> reclassified(tools.begin(), tools.end());
    for (auto& tool : reclassified) {
        if (tool.catalog.maturity == ToolMaturity::Production) { tool.catalog.maturity = ToolMaturity::Demo; }
    }
    const auto snapshot = take(ConfigSnapshot::capture(document.solution(), reclassified,
        {take(IdFactory::generate<SolutionSessionId>()), take(RuntimeIdFactory::from_value<ConfigSnapshotId>(1))}));
    const auto& flow = snapshot.solution().workflows.at(0);
    const auto verify = [&](std::string_view type, std::uint32_t version, std::string_view image_port,
                            std::string_view slot, ResourceKind kind, bool required, ToolEffects effects) {
        const auto node = std::ranges::find_if(flow.nodes, [type](const Node& item) {
            const auto* configuration = std::get_if<ToolConfiguration>(&item.configuration);
            return configuration && configuration->type.text() == type;
        });
        check(node != flow.nodes.end(), "Missing sample node: " + std::string(type));
        const auto prepared = take(PreparedTool::create(snapshot, flow.id, node->id));
        const auto& selected = prepared.configuration().data().tool;
        check(selected.catalog.maturity == ToolMaturity::Demo && selected.config_version == version
            && selected.schema.id.text() == type && selected.schema.version == version,
            "Specialization lost the catalog or versioned schema for " + std::string(type));
        const auto output = std::ranges::find(selected.outputs, key<OutputId>(image_port), &OutputDescriptor::id);
        check(output != selected.outputs.end() && output->type == DataType::image()
            && selected.resources.size() == 1 && selected.resources.front().slot.text() == slot
            && selected.resources.front().kind == kind && selected.resources.front().required == required
            && selected.execution.effects == effects, "Sample output, resource or effect changed for " + std::string(type));

        // The factory checks the full specialized contract against its Production registration.
        take(registry.create_instance(prepared.configuration()));
        take(production.create_instance(prepared.configuration()));
    };
    verify("visionpro.image.source", 1, "image", "source", ResourceKind::Image, true, ToolEffects::State);
    verify("visionpro.image.threshold", 3, "binary", "mask", ResourceKind::Mask, false, ToolEffects::None);
    verify("visionpro.image.output", 2, "image", "original_path", ResourceKind::OutputPath, false, ToolEffects::External);
}

void threshold_specialization(const ToolRegistry& registry)
{
    const auto& tool = *registry.find_descriptor(key<ToolTypeId>("visionpro.image.threshold"));
    Node node{take(IdFactory::generate<NodeId>()), "Threshold", ToolConfiguration{tool.id, tool.config_version}};
    const auto method = std::ranges::find(tool.parameters, key<ParameterId>("method"), &ParameterDescriptor::id);
    check(method != tool.parameters.end(), "Missing method selector.");
    node.bindings = {{method->id, {take(ConfigValue::enumeration(method->type, key<EnumMemberId>("Mean")))}},
        {key<ParameterId>("output_mask"), {ConfigValue::boolean(false)}}};
    const auto selected = specialize_tool(tool, node);
    check(selected.catalog.maturity == ToolMaturity::Production && selected.execution == tool.execution
        && selected.schema.id == tool.schema.id && selected.schema.version == tool.schema.version,
        "Specializing the audited threshold must retain its maturity and execution contract.");
    check(std::ranges::find(selected.parameters, key<ParameterId>("kernel_width"), &ParameterDescriptor::id) != selected.parameters.end()
        && std::ranges::find(selected.parameters, key<ParameterId>("low_threshold"), &ParameterDescriptor::id) == selected.parameters.end()
        && std::ranges::find(selected.outputs, key<OutputId>("mask_image"), &OutputDescriptor::id) == selected.outputs.end(),
        "Mean with mask publication off must keep its original active parameters and ports.");
}
#endif
} // namespace

int main()
{
    try {
        const auto registry = take(visionpro::app::make_tool_registry());
        const auto production = take(visionpro::app::make_production_tool_registry());
        product_catalog(registry, production);
#ifdef VISIONPRO_WITH_OPENCV
        threshold_specialization(registry);
        reclassified_sample_contracts(registry, production);
#endif
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
