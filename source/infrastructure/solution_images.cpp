#include "solution_images.hpp"
#include "json_codec.hpp"
#include <visionpro/core/schema_id_factory.hpp>
#include <algorithm>

namespace visionpro::infrastructure::detail {
namespace {
using namespace core;
using namespace workflow;
using Check = Result<std::monostate>;

template<class T> T checked(Result<T> result)
{
    if (auto* failure = std::get_if<Diagnostic>(&result)) { throw CodecError{std::move(*failure)}; }
    return std::get<T>(std::move(result));
}

const ConfigValue* constant(const Node& node, std::string_view field)
{
    for (const auto& binding : node.bindings) {
        const auto* parameter = std::get_if<ParameterId>(&binding.target);
        if (parameter && parameter->text() == field && binding.sources.size() == 1) {
            return std::get_if<ConfigValue>(&binding.sources.front());
        }
    }
    return nullptr;
}

// Directory sequences can also be passed as values, including inside a record,
// list or optional. Other typed resource slots (cameras, ROI masks) cannot own one.
bool references_sequence(const ConfigValue& value, const ResourceId& id)
{
    if (const auto* ref = value.as_resource_reference()) { return ref->id == id; }
    if (const auto* item = value.optional_value()) { return references_sequence(*item, id); }
    if (const auto* items = value.elements()) {
        return std::ranges::any_of(*items, [&](const auto& item) { return references_sequence(item, id); });
    }
    if (const auto* fields = value.fields()) {
        return std::ranges::any_of(*fields, [&](const auto& field) { return references_sequence(field.value, id); });
    }
    return false;
}

ResourcePath relative_path(const fs::path& file)
{
    const auto utf8 = file.generic_u8string();
    return {PathBase::SolutionDirectory, {utf8.begin(), utf8.end()}, {}};
}
} // namespace

bool sequence_in_use(const Solution& solution, const ResourceId& id)
{
    const auto variable = [&](const GlobalVariableDefinition& item) { return references_sequence(item.initial_value, id); };
    const auto uses = [&](const PublicInterface& ports, const auto& variables) {
        if (std::ranges::any_of(variables, variable)) { return true; }
        for (const auto& input : ports.inputs) {
            if (input.default_value && references_sequence(*input.default_value, id)) { return true; }
            for (const auto& value : input.constraints.allowed_values) {
                if (references_sequence(value, id)) { return true; }
            }
        }
        return false;
    };
    if (std::ranges::any_of(solution.variables, variable)) { return true; }
    for (const auto& resource : solution.resources) {
        const auto* device = std::get_if<DeviceResource>(&resource.location);
        if (device && references_sequence(device->configuration, id)) { return true; }
    }
    for (const auto& flow : solution.workflows) {
        if (uses(flow.interface, flow.local_variables)) { return true; }
        for (const auto& node : flow.nodes) {
            for (const auto& slot : node.resources) { if (slot.resource.id == id) { return true; } }
            for (const auto& binding : node.bindings) {
                for (const auto& source : binding.sources) {
                    if (const auto* ref = std::get_if<ResourceReference>(&source); ref && ref->id == id) { return true; }
                    if (const auto* value = std::get_if<ConfigValue>(&source); value && references_sequence(*value, id)) { return true; }
                }
            }
            if (const auto* group = std::get_if<GroupConfiguration>(&node.configuration)) {
                if (uses(group->interface, group->local_variables)) { return true; }
                if (group->loop) {
                    for (const auto& item : group->loop->exports) {
                        if (item.initial && references_sequence(*item.initial, id)) { return true; }
                    }
                }
            }
        }
    }
    return false;
}

namespace {
bool image_source_node(const Node& node)
{
    const auto* tool = std::get_if<ToolConfiguration>(&node.configuration);
    return tool && tool->type.text() == "visionpro.image.source" && tool->config_version == 1;
}

bool save_images(const Node& node)
{
    const auto* embed = constant(node, "embed_images");
    return embed && embed->as_bool() && *embed->as_bool();
}

bool file_slot(const NodeResourceBinding& slot)
{
    return slot.slot.text() == "source" || slot.slot.text() == "sequence";
}

void remember_paths(Node& node, const ResourceDefinition& resource)
{
    if (constant(node, "import_paths")) { return; }
    std::vector<ConfigValue> paths;
    const auto add = [&](const ResourcePath& path) { paths.push_back(checked(ConfigValue::string(path.path))); };
    if (const auto* sequence = std::get_if<ImageSequenceResource>(&resource.location)) {
        if (const auto* list = std::get_if<std::vector<ResourcePath>>(&sequence->selection)) {
            for (const auto& path : *list) { add(path); }
        } else { add(std::get<DirectorySelection>(sequence->selection).directory); }
    } else if (const auto* file = std::get_if<ExternalFileResource>(&resource.location)) { add(file->path); }
    else if (const auto* stored = std::get_if<ManagedResource>(&resource.location)) { add(stored->path); }
    if (paths.empty()) { return; }
    node.bindings.push_back({checked(SchemaIdFactory::parse<ParameterId>("import_paths")),
        {checked(ConfigValue::list(DataType::string(), std::move(paths)))}});
}
}

void prepare_image_imports(Solution& model)
{
    // Store the original paths before replacing them with package members.
    // A shared external list must remain external for its other consumers.
    for (auto& flow : model.workflows) {
        for (auto& node : flow.nodes) {
            if (!image_source_node(node)) { continue; }
            for (auto& slot : node.resources) {
                if (!file_slot(slot)) { continue; }
                const auto resource = std::ranges::find(model.resources, slot.resource.id, &ResourceDefinition::id);
                if (resource == model.resources.end()) { continue; }
                remember_paths(node, *resource);
                if (!save_images(node) || std::holds_alternative<ManagedResource>(resource->location)) { continue; }
                const auto* list = std::get_if<ImageSequenceResource>(&resource->location);
                if (list && !list->embedded_sha256.empty()) { continue; }
                const auto original = slot.resource.id;
                slot.resource.id = checked(IdFactory::generate<ResourceId>());
                if (!sequence_in_use(model, original)) {
                    slot.resource.id = original;
                    continue;
                }
                auto isolated = *resource;
                isolated.id = slot.resource.id;
                isolated.name += " · " + isolated.id.to_string();
                model.resources.push_back(std::move(isolated));
            }
        }
    }
}

Solution persisted_image_sources(Solution model)
{
    std::set<ResourceId> detached;
    for (auto& flow : model.workflows) {
        for (auto& node : flow.nodes) {
            if (!image_source_node(node) || save_images(node)) { continue; }
            for (const auto& slot : node.resources) {
                if (!file_slot(slot)) { continue; }
                const auto resource = std::ranges::find(model.resources, slot.resource.id, &ResourceDefinition::id);
                if (resource == model.resources.end()) { continue; }
                remember_paths(node, *resource);
                detached.insert(resource->id);
            }
            std::erase_if(node.resources, file_slot);
            std::erase_if(node.bindings, [](const Binding& binding) {
                const auto* id = std::get_if<ParameterId>(&binding.target);
                return id && (id->text() == "selected_indices" || id->text() == "source_names");
            });
        }
    }
    for (const auto id : detached) {
        if (sequence_in_use(model, id)) { continue; }
        std::erase_if(model.resources, [&](const auto& resource) { return resource.id == id; });
    }
    return model;
}

std::set<core::ResourceId> embedded_image_resources(const workflow::Solution& model)
{
    std::set<ResourceId> resources;
    for (const auto& flow : model.workflows) {
        for (const auto& node : flow.nodes) {
            if (!image_source_node(node) || !save_images(node)) { continue; }
            for (const auto& binding : node.resources) {
                if (file_slot(binding)) { resources.insert(binding.resource.id); }
            }
        }
    }
    return resources;
}

Check stage_image_resource(ResourceDefinition& resource, const ResourcePaths& from, const fs::path& destination,
    PackageAssets& transaction, bool relocate)
{
    try {
        checked(validate_resource_definition(resource));
        const auto failure = [&](ErrorCode code, std::string message) -> Check {
            DiagnosticLocation where; where.resource = resource.id;
            return Diagnostic{code, Severity::Error, std::move(where), std::move(message)};
        };
        auto* sequence = std::get_if<ImageSequenceResource>(&resource.location);
        auto* external = std::get_if<ExternalFileResource>(&resource.location);
        const auto* managed = std::get_if<ManagedResource>(&resource.location);
        const bool immutable = managed || (sequence && !sequence->embedded_sha256.empty());
        std::vector<fs::path> files;
        if (sequence) {
            if (const auto* selection = std::get_if<DirectorySelection>(&sequence->selection)) {
                const auto directory = checked(existing_path(selection->directory, from, false, true));
                files = checked(sequence_files(directory, selection->filename_pattern));
                std::ranges::sort(files);
                if (sequence->sort == SequenceSort::NameDescending) { std::ranges::reverse(files); }
            } else {
                const auto& paths = std::get<std::vector<ResourcePath>>(sequence->selection);
                if (paths.size() > 120) { return failure(ErrorCode::InvalidResource, "At most 120 images can be embedded per image source."); }
                for (const auto& path : paths) { files.push_back(checked(existing_path(path, from, immutable))); }
            }
            if (files.empty() || files.size() > 120 || sequence->initial_index >= files.size()) {
                return failure(ErrorCode::InvalidResource, "An embedded image sequence needs 1 to 120 files and a valid initial selection.");
            }
        } else if ((external || managed) && resource.kind == ResourceKind::Image) {
            files.push_back(checked(existing_path(managed ? managed->path : external->path, from, immutable)));
        } else { return failure(ErrorCode::ResourceKindMismatch, "Only image files and image sequences can be embedded by an image source."); }

        const bool copy = relocate || !immutable;
        const auto directory = fs::path("images-" + checked(IdFactory::generate<MessageId>()).to_string());
        if (copy) {
            checked(transaction.create_directory(destination, false));
            checked(transaction.create_directory(destination / directory, true));
        }
        std::vector<ResourcePath> paths;
        std::vector<std::string> digests;
        for (std::size_t index = 0; index < files.size(); ++index) {
            const auto bytes = checked(read_file_bytes(files[index]));
            const auto digest = checked(sha256(*bytes));
            const auto* expected = managed ? &managed->sha256 : (sequence && immutable ? &sequence->embedded_sha256[index]
                : (external && external->expected_sha256 ? &*external->expected_sha256 : nullptr));
            if (expected && !std::ranges::equal(digest, *expected, {}, std::identity{}, [](char c) {
                return c >= 'A' && c <= 'F' ? static_cast<char>(c - 'A' + 'a') : c;
            })) { return failure(ErrorCode::ResourceVersionMismatch, "The image differs from its saved SHA-256 digest."); }
            if (copy) {
                const auto parent = directory / std::to_string(index + 1);
                checked(transaction.create_directory(destination / parent, true));
                const auto relative = parent / files[index].filename();
                checked(transaction.write(destination / relative, *bytes));
                paths.push_back(relative_path(relative));
                digests.push_back(digest);
            }
        }
        if (copy && sequence) {
            sequence->selection = std::move(paths);
            sequence->sort = SequenceSort::ExplicitOrder;
            sequence->embedded_sha256 = std::move(digests);
        } else if (copy) {
            const auto revision = managed ? managed->revision : external->revision.value_or(1);
            resource.location = ManagedResource{std::move(paths.front()), revision, std::move(digests.front())};
        }
        return std::monostate{};
    } catch (CodecError& error) {
        error.diagnostic.location.resource = resource.id;
        return std::move(error.diagnostic);
    }
}
Result<ImageSequenceResource> stage_image_append(ResourceDefinition current, std::vector<ResourcePath> additions,
    const ResourcePaths& from, PackageAssets& transaction)
{
    auto verified = stage_image_resource(current, from, from.directory, transaction, false);
    if (auto* error = std::get_if<Diagnostic>(&verified)) { return *error; }
    if (const auto* file = std::get_if<ManagedResource>(&current.location)) {
        current.location = ImageSequenceResource{std::vector{file->path}, SequenceSort::ExplicitOrder,
            SequenceAdvance::PerInvocation, SequenceRepeat::Loop, SequenceMissing::Fail, SequenceTrigger::Manual, 0,
            {file->sha256}};
    }
    auto& sequence = std::get<ImageSequenceResource>(current.location);
    auto& paths = std::get<std::vector<ResourcePath>>(sequence.selection);
    if (additions.empty() || paths.size() + additions.size() > 120) {
        return Diagnostic{ErrorCode::InvalidResource, Severity::Error, {}, "An embedded sequence needs 1 to 120 images."};
    }
    ResourceDefinition extra{current.id, current.name, ResourceKind::DirectorySequence,
        ImageSequenceResource{std::move(additions), SequenceSort::ExplicitOrder, sequence.advance,
            sequence.repeat, sequence.missing, sequence.trigger, 0}};
    auto staged = stage_image_resource(extra, from, from.directory, transaction, false);
    if (auto* error = std::get_if<Diagnostic>(&staged)) { return *error; }
    auto& batch = std::get<ImageSequenceResource>(extra.location);
    const auto& members = std::get<std::vector<ResourcePath>>(batch.selection);
    paths.insert(paths.end(), members.begin(), members.end());
    sequence.embedded_sha256.insert(sequence.embedded_sha256.end(), batch.embedded_sha256.begin(), batch.embedded_sha256.end());
    return std::move(sequence);
}
} // namespace visionpro::infrastructure::detail
