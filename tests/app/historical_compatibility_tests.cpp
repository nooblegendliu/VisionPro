#include "production_tool_catalog.hpp"

#include <visionpro/core/id_factory.hpp>
#include <visionpro/infrastructure/solution_file.hpp>
#include <visionpro/workflow/threshold_migration.hpp>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <string_view>

namespace {
using namespace visionpro::core;
using namespace visionpro::infrastructure;
using namespace visionpro::workflow;
using Json = nlohmann::json;
namespace fs = std::filesystem;

void check(bool ok, const std::string& message)
{
    if (!ok) { throw std::runtime_error(message); }
}

template<class T> T take(Result<T> result)
{
    if (const auto* error = std::get_if<Diagnostic>(&result)) {
        throw std::runtime_error(std::string(error_code_name(error->code)) + " " + error->message);
    }
    return std::get<T>(std::move(result));
}

struct Scratch {
    fs::path root = fs::temp_directory_path() / ("visionpro-history-" + take(IdFactory::generate<MessageId>()).to_string());
    Scratch() { check(fs::create_directory(root), "Cannot create a temporary package directory."); }
    ~Scratch() { std::error_code ignored; fs::remove_all(root, ignored); }
};

std::string read(const fs::path& path)
{
    std::ifstream input(path, std::ios::binary);
    check(input.good(), "Cannot open a historical fixture.");
    return {std::istreambuf_iterator<char>(input), {}};
}

fs::path utf8_path(std::string_view text)
{
    return std::u8string(text.begin(), text.end());
}

void check_images(const SolutionDocument& document)
{
    const auto inputs = Json::parse(read(document.directory() / "inputs.json"));
    const auto& model = document.solution();
    check(inputs.at("solution").at("id") == model.id.to_string() && inputs.at("resources").size() == 2
        && model.resources.size() == 2, "S4 image metadata does not match the saved solution.");
    for (const auto& image : inputs.at("resources")) {
        const auto id = take(IdFactory::parse<ResourceId>(image.at("id").get<std::string>()));
        const auto lease = take(FileResourceProvider::read_resource(model, {id, ResourceKind::Image, {}}, document.directory()));
        const auto file = document.directory() / utf8_path(image.at("path").get<std::string>());
        check(fs::equivalent(lease->path(), file) && lease->bytes().size() == image.at("encoded_size_bytes").get<std::size_t>(),
            "S4 lost a package-relative image or its encoded data.");
    }
}

void check_draft(const SolutionDocument& document, const Json& original, const ToolRegistry& registry, bool saved)
{
    const auto& model = document.solution();
    check(document.can_save() && !document.offline_device_draft(), "Expected a losslessly editable draft.");
    check(original.at("id") == model.id.to_string() && model.workflows.size() == original.at("workflows").size(),
        "Wrong solution identity or workflow count.");
    for (const auto& issue : document.diagnostics()) {
        check(issue.severity != Severity::Error || issue.code == ErrorCode::UnknownTool, issue.message);
    }
    for (const auto& source : original.at("workflows")) {
        const auto flow_id = take(IdFactory::parse<WorkflowId>(source.at("id").get<std::string>()));
        const auto* flow = find_workflow(model, flow_id);
        check(flow && flow->nodes.size() == source.at("nodes").size(), "Lost a workflow or node.");
        bool diagnosed = false;
        for (const auto& old : source.at("nodes")) {
            const auto id = take(IdFactory::parse<NodeId>(old.at("id").get<std::string>()));
            const auto* node = find_node(*flow, id);
            check(node != nullptr, "Lost node " + id.to_string());
            const auto& config = old.at("configuration");
            if (config.at("kind") == "loop") {
                check(std::get<GroupConfiguration>(node->configuration).loop.has_value(), "Lost the S6 loop.");
                continue;
            }
            const auto& tool = std::get<ToolConfiguration>(node->configuration);
            const auto type = config.at("type").get<std::string>();
            const bool reader = type == "visionpro.image.read_file";
            const bool threshold = type == "visionpro.image.threshold";
            check(tool.type.text() == (reader ? "visionpro.image.source" : type), "Changed tool identity for " + id.to_string());
            bool available = reader;
#ifdef VISIONPRO_WITH_OPENCV
            available = available || threshold;
#endif
            check((registry.find_descriptor(tool.type) != nullptr) == available, "Unexpected registration for " + type);
            // Without OpenCV load retains v1, but an explicit save always writes the current format.
            const bool migrated = threshold && (available || saved);
            check(tool.config_version == (migrated ? threshold_config_version : 1u), "Wrong version for " + type);
            if (!available && !diagnosed) {
                diagnosed = std::ranges::any_of(document.diagnostics(), [&](const Diagnostic& issue) {
                    const auto& at = issue.location;
                    return issue.code == ErrorCode::UnknownTool && issue.severity == Severity::Error
                        && at.solution == model.id && at.workflow == flow_id && at.node == id && at.tool == tool.type;
                });
            }
        }
        check(diagnosed, "Missing located UnknownTool in workflow " + flow_id.to_string());
    }
}

// Only the reader and threshold have a defined upgrade. Check their new constants
// before comparing the remaining configuration, bindings and topology as JSON.
void check_saved(Json original, Json saved)
{
    original["revision"] = std::to_string(std::stoull(original.at("revision").get<std::string>()) + 1);
    for (auto& flow : saved.at("workflows")) {
        for (auto& node : flow.at("nodes")) {
            auto& config = node.at("configuration");
            auto& bindings = node.at("bindings");
            const auto remove_constant = [&](const char* name, const Json& expected) {
                const auto found = std::find_if(bindings.begin(), bindings.end(), [&](const auto& binding) {
                    return binding.at("target").at("id") == name;
                });
                check(found != bindings.end() && found->at("target").at("kind") == "parameter"
                    && found->at("sources").size() == 1 && found->at("sources").at(0).at("kind") == "constant"
                    && found->at("sources").at(0).at("value").at("value") == expected, std::string("Bad migration of ") + name);
                bindings.erase(found);
            };
            if (config.value("type", "") == "visionpro.image.source") {
                remove_constant("source_type", "Local");
                remove_constant("auto_next", false);
                remove_constant("stop_at_end", false);
                config["type"] = "visionpro.image.read_file";
                for (auto& binding : bindings) {
                    if (binding.at("target").at("id") != "decode_mode") { continue; }
                    auto& type = binding.at("sources").at(0).at("value").at("type");
                    check(type.at("schema") == "visionpro.image.source.decode_mode"
                        && type.at("members").back().at("id") == "RGB24", "Reader decode schema was not upgraded.");
                    type["schema"] = "visionpro.image.read_file.decode_mode";
                    type.at("members").erase(type.at("members").end() - 1);
                }
            } else if (config.value("type", "") == "visionpro.image.threshold") {
                remove_constant("method", "Legacy");
                config["config_version"] = 1;
            }
        }
    }
    if (saved != original) {
        throw std::runtime_error("Unexpected change during save " + Json::diff(original, saved).at(0).dump());
    }
}

void exercise(const ToolRegistry& registry, const fs::path& root, const std::string& sample)
{
    const auto source = utf8_path(VISIONPRO_HISTORICAL_SAMPLES) / sample;
    const auto directory = root / sample;
    fs::copy(source, directory, fs::copy_options::recursive);
    const auto manifest = directory / solution_manifest_name;
    const auto bytes = read(manifest);
    const auto original = Json::parse(bytes);
    // The communication fixture contains enabled devices. Stay on the draft
    // load/save path throughout, without creating a session or activating devices.
    const auto draft = take(load_solution(directory, registry));
    check_draft(draft, original, registry, false);
    if (sample == "s4") { check_images(draft); }
    check(read(manifest) == bytes, "Load rewrote the historical manifest.");
    const auto saved = take(save_solution(draft, draft.solution()));
    const auto reopened = take(reload_saved_solution(directory, saved.solution, registry));
    check_draft(reopened, original, registry, true);
    if (sample == "s4") { check_images(reopened); }
    check_saved(original, Json::parse(read(manifest)));
    check(read(source / solution_manifest_name) == bytes, "Original fixture changed.");
}
} // namespace

int main()
{
    try {
        const Scratch scratch;
        const auto registry = take(visionpro::app::make_production_tool_registry());
        for (const auto* sample : {"s4", "s6-calculation", "s6-concurrency", "s6-communication"}) {
            std::cout << "Checking " << sample << '\n';
            exercise(registry, scratch.root, sample);
        }
    } catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
    return 0;
}
