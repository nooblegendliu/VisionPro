#include <visionpro/infrastructure/device_migration.hpp>
#include <visionpro/infrastructure/communication.hpp>
#include <visionpro/infrastructure/camera.hpp>
#include <visionpro/infrastructure/camera_trigger_route.hpp>
#include "windows_path.hpp"
#include <visionpro/infrastructure/solution_file.hpp>
#include <visionpro/infrastructure/solution_devices.hpp>
#include <visionpro/core/id_factory.hpp>
#include <visionpro/core/runtime_id_factory.hpp>
#include <visionpro/workflow/validation.hpp>

#include "solution_codec.hpp"
#include "solution_image_source.hpp"
#include "solution_images.hpp"
#include "solution_storage.hpp"

#include <algorithm>
#include <map>
#include <set>

namespace visionpro::infrastructure {
namespace {
using namespace core;
using namespace workflow;
namespace fs = std::filesystem;

Diagnostic error(ErrorCode code, std::string message, std::optional<SolutionId> solution = {})
{
    DiagnosticLocation location;
    location.solution = solution;
    return {code, Severity::Error, std::move(location), std::move(message)};
}

Diagnostic unknown_content(const SolutionDocument& document)
{
    return error(ErrorCode::UnsupportedSolutionContent,
        "The loaded solution contains unknown manifest fields.", document.solution().id);
}

// Work on the captured legacy manifest so nested typed resource constants, bindings and
// camera/communication rule references all keep their original revision and other fields.
bool reconcile_identical_devices(detail::Json& manifest, const Solution& model, bool legacy,
    std::vector<Diagnostic>& notes)
{
    std::map<ResourceId, ResourceId> aliases;
    std::set<ResourceId> seen;
    // Two logical cameras can describe the same physical endpoint in an old
    // file. Never collapse their wire-number claims before conflict detection.
    std::set<ResourceId> numbered_cameras;
    for (const auto& rule : model.communication_signals) {
        const auto* edge = std::get_if<CameraStateSignal>(&rule.source);
        if (edge && std::holds_alternative<TcpSignalPayload>(rule.output)) { numbered_cameras.insert(edge->camera); }
    }
    // An ambiguous identity must reach validation without any rows being removed.
    for (const auto& resource : model.resources) {
        if (!seen.insert(resource.id).second) { return false; }
    }
    for(auto it=model.resources.begin();it!=model.resources.end();++it) {
        const auto* device=std::get_if<DeviceResource>(&it->location);
        if(!device || (!is_communication_adapter(device->adapter) && !(legacy && device->adapter.text().starts_with("visionpro.camera."))) ||
           device->adapter.text()=="visionpro.controller.simulated") continue;
        const auto match=std::find_if(model.resources.begin(),it,[&](const ResourceDefinition& other){
            return other.id!=it->id && other.kind==it->kind && other.location==it->location &&
                !it->camera_id && !other.camera_id &&
                !numbered_cameras.contains(it->id) && !numbered_cameras.contains(other.id);
        });
        if(match==it) continue;
        if (!legacy) {
            DiagnosticLocation location;
            location.solution = model.id;
            location.resource = it->id;
            notes.push_back({ErrorCode::InvalidResource, Severity::Warning, std::move(location),
                "通信设备「" + it->name + "」与「" + match->name + "」(" + match->id.to_string() +
                ") 配置相同。两个设备保留独立标识，启用后将分别连接。"});
            continue;
        }
        aliases.emplace(it->id,match->id);
        notes.push_back({ErrorCode::InvalidResource,Severity::Info,{},"合并相同设备「"+it->name+"」到「"+match->name+"」，引用改用 "+match->id.to_string()+"。"});
    }
    if(aliases.empty()) return false;
    const auto replacement = [&](const detail::Json& value) -> std::optional<ResourceId> {
        const auto* text = value.get_ptr<const std::string*>();
        if (!text) { return {}; }
        const auto parsed = IdFactory::parse<ResourceId>(*text);
        if (const auto* id = std::get_if<ResourceId>(&parsed)) {
            const auto it = aliases.find(*id);
            if (it != aliases.end()) { return it->second; }
        }
        return {};
    };
    auto& catalog=manifest.at("resources");
    catalog.erase(std::remove_if(catalog.begin(),catalog.end(),[&](const auto& entry) {
        return replacement(entry.at("id")).has_value();
    }),catalog.end());
    const auto rebind=[&](detail::Json& value) {
        if (const auto id = replacement(value)) { value = id->to_string(); }
    };
    const auto visit=[&](auto&& self,detail::Json& item)->void {
        if(item.is_object()) {
            if(item.contains("kind") && item["kind"]=="device" && item.contains("revision") && item.contains("id")) rebind(item["id"]);
            for(const auto key:{"device","camera"}) if(item.contains(key)) rebind(item[key]);
        }
        if(item.is_array() || item.is_object()) for(auto& child:item) self(self,child);
    };
    visit(visit,manifest);
    return true;
}

void diagnose_tool_support(const Solution& solution, const ToolRegistry& registry, std::vector<Diagnostic>& diagnostics)
{
    for (const auto& flow : solution.workflows) {
        std::set<ToolTypeId> checked;
        for (const auto& node : flow.nodes) {
            const auto* configured = std::get_if<ToolConfiguration>(&node.configuration);
            if (!configured || !checked.insert(configured->type).second) { continue; }
            const auto* descriptor = registry.find_descriptor(configured->type);
            if (!descriptor) { continue; } // diagnose_solution reports missing tools.
            auto supported = registry.validate(*descriptor);
            if (auto* failure = std::get_if<Diagnostic>(&supported)) {
                failure->location.solution = solution.id;
                failure->location.workflow = flow.id;
                failure->location.node = node.id;
                diagnostics.push_back(std::move(*failure));
            }
        }
    }
}

template<class Descriptor, class Id>
std::string field_name(const std::vector<Descriptor>& fields, const Id& id)
{
    const auto field = std::ranges::find(fields, id, &Descriptor::id);
    return field == fields.end() || field->display_name.empty() ? std::string{id.text()} : field->display_name;
}

// Inspect typed references only. A port with the same name on another tool,
// an execution-status field, or a new node is unaffected.
void diagnose_changed_output(Solution& solution, const detail::LegacyToolNodes& legacy,
    std::string_view port, const ToolRegistry& registry, std::vector<Diagnostic>& diagnostics)
{
    if (legacy.empty()) { return; }
    const auto report = [&](WorkflowId flow, NodeId node, OutputId output, DiagnosticLocation where, const std::string& use) {
        if (output.text() != port) { return; }
        const auto source = legacy.find({flow, node});
        if (source == legacy.end()) { return; }
        if (!where.node) { where.node = node; }
        std::string target = use;
        if (where.input || where.parameter) {
            const auto* workflow = find_workflow(solution, *where.workflow);
            const auto* consumer = workflow ? find_node(*workflow, *where.node) : nullptr;
            const auto* tool = consumer ? std::get_if<ToolConfiguration>(&consumer->configuration) : nullptr;
            const auto* descriptor = tool ? registry.find_descriptor(tool->type) : nullptr;
            std::string name{where.input ? where.input->text() : where.parameter->text()};
            if (descriptor) {
                const auto configured = specialize_tool(*descriptor, *consumer);
                name = where.input ? field_name(configured.inputs, *where.input)
                                   : field_name(configured.parameters, *where.parameter);
            } else if (where.input && consumer && !tool) {
                name = field_name(std::get<GroupConfiguration>(consumer->configuration).interface.inputs, *where.input);
            }
            target += "「" + name + "」";
        }
        const auto change = port == "branch_route"
            ? "分支模块「" + source->second + "」的分支路线已由分路名称改为直连模块 ID，多个 ID 以英文逗号分隔。请核对"
            : "条件检测「" + source->second + "」的模块状态已按判定输出，NG 时由 1 变为 0。使用位置为";
        diagnostics.push_back({ErrorCode::IncompatibleSchemaVersion, Severity::Warning, std::move(where), change + target + "。"});
    };
    const auto inspect = [&](const auto& ref, const DiagnosticLocation& where, const std::string& use) {
        if (const auto* output = std::get_if<OutputId>(&ref.output)) { report(ref.workflow, ref.node, *output, where, use); }
    };
    const auto inspect_indices = [&](const Selector& selector, const DiagnosticLocation& where, const std::string& use) {
        for (const auto& step : selector) {
            if (const auto* index = std::get_if<DynamicElementSelection>(&step)) {
                if (const auto* ref = std::get_if<IndexOutputReference>(&index->source)) { inspect(*ref, where, use + "的索引"); }
            }
        }
    };
    for (const auto& flow : solution.workflows) {
        const auto inspect_exports = [&](const auto& scope, const DiagnosticLocation& where, const std::string& name) {
            for (const auto& mapping : scope.outputs) {
                const auto use = name + "的输出「" + field_name(scope.interface.outputs, mapping.output) + "」";
                inspect(mapping.source, where, use);
                inspect_indices(mapping.source.selector, where, use);
            }
        };
        const auto flow_name = "流程「" + flow.name + "」";
        inspect_exports(flow, {solution.id, flow.id}, flow_name);
        for (const auto& node : flow.nodes) {
            const auto owner = flow_name + "中的「" + node.name + "」";
            const auto* group = std::get_if<GroupConfiguration>(&node.configuration);
            if (group) { inspect_exports(*group, {solution.id, flow.id, node.id}, owner); }
            for (const auto& binding : node.bindings) {
                DiagnosticLocation where{solution.id, flow.id, node.id};
                if (const auto* id = std::get_if<InputId>(&binding.target)) { where.input = *id; }
                else { where.parameter = std::get<ParameterId>(binding.target); }
                for (const auto& source : binding.sources) {
                    if (const auto* ref = std::get_if<OutputReference>(&source)) { inspect(*ref, where, owner); }
                    if (const auto* selector = binding_selector(source)) { inspect_indices(*selector, where, owner); }
                }
            }
            for (const auto& mapping : node.result_variables) {
                const bool global = mapping.scope == VariableScope::Global;
                const auto& variables = global ? solution.variables : local_variable_definitions(flow, node.id);
                const auto variable = std::ranges::find(variables, mapping.variable, &GlobalVariableDefinition::id);
                const auto name = variable == variables.end() ? mapping.variable.to_string() : variable->name;
                DiagnosticLocation where{solution.id, flow.id, node.id};
                where.output = mapping.output;
                where.variable = mapping.variable;
                report(flow.id, node.id, mapping.output, where, (global ? "全局变量「" : "局部变量「") + name + "」");
            }
            for (const auto& display : node.display_styles) {
                inspect(display.source, {solution.id, flow.id, node.id}, owner + "的结果样式");
                inspect_indices(display.source.selector, {solution.id, flow.id, node.id}, owner + "的结果样式");
            }
        }
    }
    for (auto& layout : solution.layouts) {
        const auto* flow = find_workflow(solution, layout.workflow);
        for (auto& placement : layout.nodes) {
            if (placement.display.empty() && placement.debug.outputs.empty()) { continue; }
            const auto* node = flow ? find_node(*flow, placement.node) : nullptr;
            if (!node) { continue; }
            const DiagnosticLocation where{solution.id, layout.workflow, node->id};
            visit_display_references(placement, [&](const IndexOutputReference& ref) {
                inspect(ref, where, "「" + node->name + "」的结果显示");
            });
            for (const auto& output : placement.debug.outputs) {
                report(layout.workflow, node->id, output.id, where, "「" + node->name + "」的调试输出");
            }
        }
    }
}

struct TemporaryManifest {
    fs::path directory;
    fs::path file;
    ~TemporaryManifest()
    {
        std::error_code ignored;
        fs::remove(detail::windows_access_path(file), ignored);
        fs::remove(detail::windows_access_path(directory), ignored);
    }
};

bool manifest_exists(const fs::path& manifest)
{
    std::error_code ignored;
    return fs::exists(fs::symlink_status(detail::windows_access_path(manifest), ignored));
}

Result<std::monostate> publish_manifest(const fs::path& directory, const std::string& text)
{
    fs::create_directories(detail::windows_access_path(directory));
    const auto manifest = directory / solution_manifest_name;
    const auto exists = [] {
        return error(ErrorCode::SolutionAlreadyExists, "The destination already contains a solution manifest.");
    };
    if (manifest_exists(manifest)) { return exists(); }
    auto issued = IdFactory::generate<MessageId>();
    if (auto* failure = std::get_if<Diagnostic>(&issued)) { return std::move(*failure); }
    auto staging = directory / (".visionpro-manifest-" + std::get<MessageId>(issued).to_string());
    auto file = staging / solution_manifest_name;
    if (!fs::create_directory(detail::windows_access_path(staging))) {
        return error(ErrorCode::SolutionIoFailure, "Could not reserve the temporary manifest directory.");
    }
    const TemporaryManifest temporary{std::move(staging), std::move(file)};
    auto written = detail::write_staged_file(temporary.file, std::as_bytes(std::span{text.data(), text.size()}));
    if (auto* failure = std::get_if<Diagnostic>(&written)) { return std::move(*failure); }
    return detail::publish_file(temporary.file, manifest, false);
}

} // namespace

core::Result<SolutionDocument> load_solution(const fs::path& directory, const ToolRegistry& registry,
    std::span<const NamedResourceRoot> roots)
{
    try {
        if (!directory.is_absolute()) {
            return error(ErrorCode::InvalidPath, "The solution directory must be absolute.");
        }
        auto base = detail::windows_display_path(fs::canonical(detail::windows_access_path(directory)));
        const auto manifest = base / solution_manifest_name;
        auto bytes = detail::read_manifest(manifest);
        if (auto* failure = std::get_if<Diagnostic>(&bytes)) { return std::move(*failure); }
        auto& text = std::get<std::string>(bytes);
        auto json = detail::parse_manifest(text);
        std::vector<Diagnostic> diagnostics;
        detail::LegacyToolNodes legacy_conditions;
        LegacyCameraNumbers legacy_camera_numbers;
        auto solution = detail::decode_solution(detail::Reader{json, diagnostics}, &legacy_conditions, &legacy_camera_numbers);
        const bool complete = std::ranges::all_of(diagnostics,[](const auto& item){return item.severity==Severity::Info;});
        const bool devices = has_solution_devices(solution);
        const bool offline_devices = devices && !json.contains("device_format_version");
        if (devices && complete) {
            std::vector<Diagnostic> notes;
            if (reconcile_identical_devices(json, solution, offline_devices, notes)) {
                diagnostics.clear();
                legacy_conditions.clear();
                solution = detail::decode_solution(detail::Reader{json, diagnostics}, &legacy_conditions, &legacy_camera_numbers);
            }
            diagnostics.insert(diagnostics.end(), notes.begin(), notes.end());
        }
        if(offline_devices) {
            // Older TCP send nodes always added a length header, independently of the receive delimiter.
            for(const auto& flow:solution.workflows) for(const auto& node:flow.nodes) {
                const auto* tool=std::get_if<ToolConfiguration>(&node.configuration);
                if(!tool || tool->type.text()!="visionpro.tcp.send") continue;
                for(const auto& binding:node.resources) {
                    if(binding.slot.text()!="endpoint") continue;
                    const auto id=binding.resource.id;
                    if(std::ranges::find(solution.pending_tcp_send_review,id)==solution.pending_tcp_send_review.end())
                        solution.pending_tcp_send_review.push_back(id);
                }
            }
            DeviceMigrationReport report;
            for(auto& resource:solution.resources) migrate_plc_read_order(resource,report);
            migrate_camera_devices(solution,report);
            migrate_plc_devices(solution,report);
            migrate_device_sends(solution,report);
            review_device_settings(solution,report);
            for(const auto& item:report.applied) diagnostics.push_back({ErrorCode::InvalidResource,Severity::Info,{},item.source+"："+item.detail});
            for(const auto& item:report.conflicts) diagnostics.push_back({ErrorCode::InvalidResource,Severity::Error,{},item.source+"："+item.detail});
            diagnostics.push_back({ErrorCode::InvalidResource,Severity::Info,{},"设备配置已作为离线迁移草稿打开。确认后保存新版方案。"});
        }
        auto numbered = migrate_camera_ids(solution, legacy_camera_numbers, json.value("device_format_version", 0u) == 3);
        if (auto* failure = std::get_if<Diagnostic>(&numbered)) { return std::move(*failure); }
        detail::migrate_persisted_tools(solution, &registry);
        // Only explicitly packaged manual images are executable after opening.
        // Resolve file leases after projecting path-only records out of the catalog.
        solution = detail::persisted_image_sources(std::move(solution));
        std::vector<Diagnostic> branch_notices;
        const auto legacy_branches = detail::migrate_integer_branches(solution, branch_notices);
        auto diagnosed = diagnose_solution(solution, registry.descriptors());
        if (auto* failure = std::get_if<Diagnostic>(&diagnosed)) { return std::move(*failure); }
        const auto& edit = std::get<std::vector<Diagnostic>>(diagnosed);
        diagnostics.insert(diagnostics.end(), edit.begin(), edit.end());
        diagnose_tool_support(solution, registry, diagnostics);
        if (!solution.camera_trigger_routes.empty()) {
            auto execution = solution;
            auto checked = derive_camera_triggers(execution, registry, &diagnostics);
            if (auto* d = std::get_if<Diagnostic>(&checked)) { diagnostics.push_back(std::move(*d)); }
        }
        auto resolved = FileResourceProvider::create(solution, base, roots, {}, {}, true);
        if (auto* failure = std::get_if<Diagnostic>(&resolved)) { return std::move(*failure); }
        auto provider = std::get<std::shared_ptr<FileResourceProvider>>(std::move(resolved));
        const auto resource_diagnostics = provider->diagnostics();
        diagnostics.insert(diagnostics.end(), resource_diagnostics.begin(), resource_diagnostics.end());
        diagnose_changed_output(solution, legacy_branches, "branch_route", registry, branch_notices);
        diagnostics.insert(diagnostics.end(), branch_notices.begin(), branch_notices.end());
        const auto before_notices = diagnostics.size();
        diagnose_changed_output(solution, legacy_conditions, "module_status", registry, diagnostics);
        const auto notice_count = diagnostics.size() - before_notices;

        // A concurrent save can retire old files after replacing the
        // manifest. Publish only a capture that matches the revision read
        // after fixed resource bytes were acquired.
        auto confirmed = detail::read_manifest(manifest);
        if (auto* failure = std::get_if<Diagnostic>(&confirmed)) { return std::move(*failure); }
        if (std::get<std::string>(confirmed) != text) {
            return error(ErrorCode::SolutionSaveConflict, "The manifest changed while its resources were being loaded.", solution.id);
        }
        return SolutionDocument{std::move(solution), std::move(base), std::move(diagnostics), complete, std::move(provider),
            std::move(text), roots, offline_devices, branch_notices.size(), notice_count};
    } catch (detail::CodecError& failure) {
        return std::move(failure.diagnostic);
    } catch (const detail::Json::parse_error& failure) {
        return error(ErrorCode::InvalidSolutionManifest, "Invalid JSON near byte " + std::to_string(failure.byte) + ".");
    } catch (const detail::Json::exception&) {
        return error(ErrorCode::InvalidSolutionManifest, "The solution manifest cannot be decoded.");
    } catch (...) {
        return error(ErrorCode::SolutionIoFailure, "Could not load the solution directory.");
    }
}

core::Result<std::monostate> write_new_solution(const fs::path& directory, const Solution& solution)
{
    try {
        if (!directory.is_absolute()) {
            return error(ErrorCode::InvalidPath, "The destination solution directory must be absolute.", solution.id);
        }
        if (!supports_solution_format(solution.format_version)) {
            return error(ErrorCode::UnsupportedSolutionFormat, "The model's solution format version is unsupported.", solution.id);
        }
        auto checked = validate_model_shape(solution);
        if (auto* failure = std::get_if<Diagnostic>(&checked)) { return std::move(*failure); }
        auto model = solution;
        detail::prepare_image_imports(model);
        model = detail::persisted_image_sources(std::move(model));
        const auto embed = detail::embedded_image_resources(model);
        if (embed.empty()) { return publish_manifest(directory, detail::serialize_manifest(detail::encode_solution(model))); }
        auto paths = detail::resource_paths(directory, {}, false);
        if (auto* failure = std::get_if<Diagnostic>(&paths)) { return std::move(*failure); }
        detail::PackageAssets assets(solution.id);
        for (auto& resource : model.resources) {
            if (!embed.contains(resource.id)) { continue; }
            auto staged = detail::stage_image_resource(resource, std::get<detail::ResourcePaths>(paths), directory, assets, false);
            if (auto* failure = std::get_if<Diagnostic>(&staged)) { return std::move(*failure); }
        }
        auto written = publish_manifest(directory, detail::serialize_manifest(detail::encode_solution(model)));
        if (std::holds_alternative<std::monostate>(written)) { assets.confirm_publication(); }
        return written;
    } catch (detail::CodecError& failure) {
        return std::move(failure.diagnostic);
    } catch (const detail::Json::exception&) {
        return error(ErrorCode::InvalidSolutionManifest, "The model cannot be represented as a UTF-8 manifest.", solution.id);
    } catch (...) {
        return error(ErrorCode::SolutionIoFailure, "Could not write the solution directory.", solution.id);
    }
}

core::Result<std::monostate> write_new_solution(const fs::path& directory, const SolutionDocument& source,
    const Solution& edited)
{
    if (!source.can_save()) { return unknown_content(source); }
    return write_new_solution(directory, edited);
}

core::Result<SolutionDocument> load_communication_switch(const fs::path& current_directory,
    const fs::path& target, const ToolRegistry& registry, std::span<const NamedResourceRoot> roots)
{
    if (target.empty() || (!target.is_absolute() && !current_directory.is_absolute())) {
        return error(ErrorCode::InvalidPath,"相对切换路径需要当前方案已保存的目录。");
    }
    auto directory=current_directory/target;
    if (directory.filename()==solution_manifest_name) { directory=directory.parent_path(); }
    auto loaded=load_solution(directory,registry,roots);
    if (auto* doc=std::get_if<SolutionDocument>(&loaded)) {
        if (!doc->can_save()) { return unknown_content(*doc); }
        const auto issues=doc->diagnostics();
        const auto issue=std::ranges::find(issues,Severity::Error,&Diagnostic::severity);
        if (issue!=issues.end()) { return *issue; }
    }
    return loaded;
}

core::Result<SolutionDocument> reload_saved_solution(const fs::path& directory,
    const Solution& saved, const ToolRegistry& registry, std::span<const NamedResourceRoot> roots)
{
    try {
        const auto expected = detail::serialize_manifest(detail::encode_solution(detail::persisted_image_sources(saved)));
        auto loaded = load_solution(directory, registry, roots);
        if (auto* failure = std::get_if<Diagnostic>(&loaded)) { return std::move(*failure); }
        if (!std::get<SolutionDocument>(loaded).matches_manifest(expected)) {
            return error(ErrorCode::SolutionSaveConflict, "The manifest changed before refreshing the save baseline.", saved.id);
        }
        return loaded;
    } catch (detail::CodecError& failure) {
        return std::move(failure.diagnostic);
    } catch (...) {
        return error(ErrorCode::SolutionIoFailure, "Could not refresh the saved solution baseline.", saved.id);
    }
}

std::shared_ptr<FileResourceProvider> SolutionDocument::execution_resources() const
{
    // Share file provenance and the archive writer, never live devices across executions.
    auto provider = resources_->with_devices(std::make_shared<SolutionDevices>());
    provider->notify_loaded_on_activation_ = std::ranges::none_of(diagnostics_,
        [](const auto& d) { return d.severity == Severity::Error; });
    return provider;
}

core::Result<LoadedSolutionExecution> open_solution_execution(const SolutionDocument& document,
    const ToolRegistry& registry, WorkflowEngineOptions options)
{
    if (!document.can_save()) { return unknown_content(document); }
    if(auto valid=validate_device_design(document.solution()); auto* issue=std::get_if<Diagnostic>(&valid)) return *issue;
    if(document.offline_device_draft()) return error(ErrorCode::InvalidResource,"请先保存已确认的设备迁移草稿。",document.solution().id);
    auto execution = document.solution();
    auto projected = derive_camera_triggers(execution, registry);
    if (auto* d = std::get_if<Diagnostic>(&projected)) { return *d; }
    auto created = WorkflowEngine::create(registry, document.execution_resources(), options);
    if (auto* failure = std::get_if<Diagnostic>(&created)) { return std::move(*failure); }
    auto engine = std::get<std::unique_ptr<WorkflowEngine>>(std::move(created));
    const auto version = std::get<ConfigSnapshotId>(RuntimeIdFactory::from_value<ConfigSnapshotId>(1));
    auto snapshot = ConfigSnapshot::capture(execution, registry.descriptors(), {engine->session(), version});
    if (auto* failure = std::get_if<Diagnostic>(&snapshot)) { return std::move(*failure); }
    return LoadedSolutionExecution{std::get<ConfigSnapshot>(std::move(snapshot)), std::move(engine)};
}

workflow::RunSubmission publish_solution_run(WorkflowSession& session, const ConfigSnapshot& base,
    const SolutionDocument& source, const Solution& draft, const RunArguments& run,
    std::shared_ptr<ImageArchivePool> archives, std::shared_ptr<SolutionDevices> devices)
{
    try {
        if (!source.can_save()) { return RunRejected{unknown_content(source)}; }
        if (draft.id != source.solution().id || base.solution().id != source.solution().id) {
            return RunRejected{error(ErrorCode::ResultIdentityMismatch,
                "The draft, active capture and source document must belong to the same solution.", draft.id)};
        }
        if (!supports_solution_format(draft.format_version)) {
            return RunRejected{error(ErrorCode::UnsupportedSolutionFormat,
                "The draft's solution format version is unsupported.", draft.id)};
        }
        if (!devices) {
            auto previous = session.resource_provider(base);
            if (auto* failure = std::get_if<Diagnostic>(&previous)) { return RunRejected{std::move(*failure)}; }
            if (auto files = std::dynamic_pointer_cast<const FileResourceProvider>(
                    std::get<std::shared_ptr<const InvocationResourceProvider>>(previous))) {
                devices = files->device_manager();
            }
        }
        if (!devices) { devices = std::make_shared<SolutionDevices>(); }
        auto execution = draft;
        auto projected = derive_camera_triggers(execution, session.registry());
        if (auto* d = std::get_if<Diagnostic>(&projected)) { return RunRejected{*d}; }
        auto prepared = FileResourceProvider::create(execution, source.directory(), source.resource_roots(), std::move(archives), std::move(devices));
        if (auto* failure = std::get_if<Diagnostic>(&prepared)) { return RunRejected{std::move(*failure)}; }
        return session.publish_and_submit(base, execution, run, std::get<std::shared_ptr<FileResourceProvider>>(std::move(prepared)));
    } catch (...) {
        return RunRejected{error(ErrorCode::ExecutionBoundaryFailure, "Could not publish the file-backed draft run.", draft.id)};
    }
}

core::Result<workflow::ConfigSnapshot> activate_solution(WorkflowSession& session, const SolutionDocument& document,
    std::shared_ptr<SolutionDevices> devices, std::stop_token lifetime)
{
    if (!document.can_save()) { return unknown_content(document); }
    if(auto valid=validate_device_design(document.solution()); auto* issue=std::get_if<Diagnostic>(&valid)) return *issue;
    if(document.offline_device_draft()) return error(ErrorCode::InvalidResource,"请先保存已确认的设备迁移草稿。",document.solution().id);
    const auto resources = document.resources_->diagnostics();
    const auto failed = std::ranges::find(resources, Severity::Error, &Diagnostic::severity);
    if (failed != resources.end()) { return *failed; }
    if (!devices) { devices = std::make_shared<SolutionDevices>(); }
    if (lifetime.stop_requested()) { return error(ErrorCode::SourceCancelled, "方案安装已取消。", document.solution().id); }
    auto execution = document.solution();
    auto projected = derive_camera_triggers(execution, session.registry());
    if (auto* d = std::get_if<Diagnostic>(&projected)) { return *d; }
    auto snapshot = session.activate(execution, document.resources_->with_devices(devices, lifetime));
    if (const auto* installed = std::get_if<ConfigSnapshot>(&snapshot); installed && !lifetime.stop_requested()) {
        devices->solution_loaded(installed->identity());
    }
    return snapshot;
}

core::Result<workflow::ConfigSnapshot> load_and_activate_solution(WorkflowSession& session, const fs::path& directory,
    const ToolRegistry& registry, std::span<const NamedResourceRoot> roots)
{
    auto candidate = load_solution(directory, registry, roots);
    if (auto* failure = std::get_if<Diagnostic>(&candidate)) { return std::move(*failure); }
    return activate_solution(session, std::get<SolutionDocument>(candidate));
}

} // namespace visionpro::infrastructure
