#include "editor_window.hpp"
#include "editor_inspector.hpp"
#include "run_image.hpp"
#include "workspace_results.hpp"
#include "run_controller.hpp"

#include "control_scene.hpp"
#include "image_panel.hpp"
#include "image_source_fields.hpp"
#include "image_source_strip.hpp"
#include "module_history_panel.hpp"

#ifdef VISIONPRO_WITH_OPENCV
#include "visual_preview.hpp"
#endif

#include <QAction>
#include <QFileDialog>
#include <QFile>
#include <QCryptographicHash>
#include <QFileInfo>
#include <QDockWidget>
#include <QInputDialog>
#include <QLineEdit>
#include <QStringList>
#include <QThread>
#include <QTabBar>
#include <QTimer>
#include <QUndoStack>

#include <visionpro/core/schema_id_factory.hpp>
#include <visionpro/infrastructure/subgraph_package.hpp>

#include <algorithm>
#include <exception>
#include <iterator>
#include <type_traits>

namespace visionpro::ui {
namespace {
using namespace core;
using namespace infrastructure;
using namespace workflow;
namespace fs = std::filesystem;

QString path_text(const fs::path& path) { return QString::fromStdWString(path.native()); }
fs::path file_path(const QString& text) { return fs::path{text.toStdWString()}; }

Diagnostic file_error(ErrorCode code, std::string message)
{ return {code, Severity::Error, {}, std::move(message)}; }

std::vector<QString> file_issues(const SolutionDocument& source)
{
    std::vector<QString> issues;
    if (!source.can_save()) {
        issues.push_back(QStringLiteral("This solution contains unsupported content and is open read-only."));
    }
    for (const auto& diagnostic : source.diagnostics()) {
        if (diagnostic.location.resource || diagnostic.code == ErrorCode::UnsupportedSolutionContent) {
            issues.push_back(QString::fromStdString(diagnostic.message));
        }
    }
    return issues;
}

Result<SolutionDocument> current_baseline(std::optional<SolutionDocument> source, const fs::path& directory,
    const std::optional<Solution>& expected, const ToolRegistry& registry, std::span<const NamedResourceRoot> roots)
{
    if (source) { return std::move(*source); }
    if (expected) { return reload_saved_solution(directory, *expected, registry, roots); }
    return file_error(ErrorCode::SolutionSaveConflict, "The document has no confirmed save baseline. Open the saved solution again.");
}

Result<std::monostate> resolve_provenance(std::optional<SolutionDocument>& source, const std::optional<fs::path>& directory,
    const std::optional<Solution>& expected, const ToolRegistry& registry, std::span<const NamedResourceRoot> roots)
{
    if (source || !directory) { return std::monostate{}; }
    auto loaded = current_baseline({}, *directory, expected, registry, roots);
    if (auto* issue = std::get_if<Diagnostic>(&loaded)) { return std::move(*issue); }
    source = std::get<SolutionDocument>(std::move(loaded));
    return std::monostate{};
}

#ifdef VISIONPRO_WITH_OPENCV
struct PreviewSettings {
    CoordinateSystemId frame;
    bool grayscale;
};

std::optional<PreviewSettings> image_settings(QWidget* owner, const Solution& solution,
    const std::optional<ImageHandle>& current)
{
    QStringList labels;
    std::vector<CoordinateSystemId> frames;
    int initial = 0;
    for (const auto& frame : solution.coordinates) {
        if (frame.kind != CoordinateKind::Image || frame.unit != MeasurementUnit::Pixel) { continue; }
        if (current && current->coordinate_frame() == frame.id) { initial = labels.size(); }
        labels.push_back(QString::fromStdString(std::string(frame.id.text())));
        frames.push_back(frame.id);
    }
    if (frames.empty()) {
        frames.push_back(std::get<CoordinateSystemId>(SchemaIdFactory::parse<CoordinateSystemId>("visionpro.image.pixels")));
        labels.push_back(QStringLiteral("本地预览像素"));
    }
    bool accepted = true;
    const auto frame = labels.size() == 1 ? labels.front() : QInputDialog::getItem(owner, QStringLiteral("打开图像"),
        QStringLiteral("像素坐标系"), labels, initial, false, &accepted);
    if (!accepted) { return std::nullopt; }
    const QStringList modes{QStringLiteral("原始 UInt8（灰度或 BGR）"), QStringLiteral("灰度 UInt8")};
    const auto mode = QInputDialog::getItem(owner, QStringLiteral("打开图像"), QStringLiteral("图像格式"),
        modes, 0, false, &accepted);
    if (!accepted) { return std::nullopt; }
    return PreviewSettings{frames[static_cast<std::size_t>(labels.indexOf(frame))], mode == modes.back()};
}

const RegionDefinition* configured_region(const Node& node, const ParameterDescriptor& target)
{
    const auto binding = std::ranges::find(node.bindings, BindingTarget{target.id}, &Binding::target);
    const auto* value = target.default_value ? &*target.default_value : nullptr;
    if (binding != node.bindings.end()) {
        value = binding->sources.size() == 1 ? std::get_if<ConfigValue>(&binding->sources.front()) : nullptr;
    }
    if (value && value->type().kind() == TypeKind::Optional) { value = value->optional_value(); }
    return value ? value->as_region2d() : nullptr;
}
#endif
} // namespace

struct EditorWindow::CommittedDocument {
    explicit CommittedDocument(SolutionDocument confirmed)
        : saved(confirmed.solution()), directory(confirmed.directory()), source(std::move(confirmed)),
          notices(file_issues(*source)) {}

    CommittedDocument(Solution saved_model, fs::path destination, const ToolRegistry& registry,
        std::span<const NamedResourceRoot> roots, std::vector<QString> messages)
        : saved(std::move(saved_model)), directory(std::move(destination)), notices(std::move(messages))
    {
        auto loaded = reload_saved_solution(directory, saved, registry, roots);
        if (const auto* issue = std::get_if<Diagnostic>(&loaded)) {
            notices.push_back(QStringLiteral("Saved, but the save baseline could not be refreshed: %1")
                .arg(QString::fromStdString(issue->message)));
        } else {
            source = std::get<SolutionDocument>(std::move(loaded));
            directory = source->directory();
            auto issues = file_issues(*source);
            notices.insert(notices.end(), std::make_move_iterator(issues.begin()), std::make_move_iterator(issues.end()));
        }
    }

    Solution saved;
    fs::path directory;
    std::optional<SolutionDocument> source;
    std::vector<QString> notices;
    bool current_edit{true};
};

template<class Task, class Apply>
void EditorWindow::start_file_task(const QString& status, Task task, Apply apply)
{
    if (busy_) { return; }
    using Outcome = std::invoke_result_t<Task&>;
    auto outcome = std::make_shared<std::optional<Outcome>>();
    auto* worker = QThread::create([outcome, task = std::move(task)]() mutable {
        try { outcome->emplace(task()); }
        catch (const std::exception& failure) {
            outcome->emplace(file_error(ErrorCode::SolutionIoFailure, failure.what()));
        } catch (...) {
            outcome->emplace(file_error(ErrorCode::SolutionIoFailure, "The file operation failed."));
        }
    });
    connect(worker, &QThread::finished, this, [this, outcome, apply = std::move(apply)]() mutable {
        busy_ = false;
        refresh_actions();
        try {
            // A preview may be superseded during decoding. Its completion must
            // check the request identity before reporting either kind of result.
            if constexpr (std::is_invocable_v<Apply, Outcome>) {
                apply(std::move(outcome->value()));
            } else if (auto* issue = std::get_if<Diagnostic>(&outcome->value())) {
                auto message = QString::fromStdString(issue->message);
                const auto& location = issue->location;
                QStringList identifiers;
                if (location.workflow) { identifiers.append(QStringLiteral("Workflow %1").arg(QString::fromStdString(location.workflow->to_string()))); }
                if (location.node) { identifiers.append(QStringLiteral("Node %1").arg(QString::fromStdString(location.node->to_string()))); }
                if (location.resource) { identifiers.append(QStringLiteral("Resource %1").arg(QString::fromStdString(location.resource->to_string()))); }
                if (location.variable) { identifiers.append(QStringLiteral("Variable %1").arg(QString::fromStdString(location.variable->to_string()))); }
                if (!identifiers.empty()) { message += QStringLiteral("  ·  ") + identifiers.join(QStringLiteral(" / ")); }
                report_error(message);
            } else {
                apply(std::get<0>(std::move(outcome->value())));
            }
        } catch (const std::exception& failure) {
            report_error(QString::fromUtf8(failure.what()));
        } catch (...) {
            report_error(QStringLiteral("Could not update the editor after the file operation."));
        }
        refresh_actions();
        if (close_when_idle_ && !busy_) {
            close_when_idle_ = false;
            QTimer::singleShot(0, this, [this] { close(); });
        }
    });
    connect(worker, &QThread::finished, worker, &QObject::deleteLater);
    busy_ = true;
    refresh_actions();
    show_status(status);
    worker->start();
}

void EditorWindow::choose_open()
{
    const auto selected = QFileDialog::getOpenFileName(this, QStringLiteral("打开方案"),
        directory_ ? path_text(*directory_) : QString{}, QStringLiteral("VisionPro 方案 (solution.json)"));
    if (selected.isEmpty()) { return; }
    const QFileInfo file(selected);
    if (file.fileName().compare(QStringLiteral("solution.json"), Qt::CaseInsensitive) != 0) {
        report_error(QStringLiteral("Select the solution.json manifest for the solution."));
        return;
    }
    const auto directory = file_path(file.absolutePath());
    confirm_replacement([this, directory] { open_document(directory); });
}

void EditorWindow::open_document(const fs::path& directory)
{
    start_file_task(QStringLiteral("正在打开方案…"),
        [directory, registry = registry_, roots = roots_] { return load_solution(directory, registry, roots); },
        [this](SolutionDocument source) { accept_opened(std::move(source)); });
}

void EditorWindow::open_triggered_document(const infrastructure::CommunicationSolutionSwitch& request)
{
    if (busy_ || close_when_idle_ || close_confirmed_ || !request.current()) { return; }
    if (!request.machine_rule.empty()) { handle_machine_switch(request); return; }
    const auto target = file_path(QString::fromStdString(request.path));
    start_file_task(tr("正在读取通信触发指定的方案…"),
        [target, base=directory_.value_or(fs::path{}), registry = registry_, roots = roots_] {
            return load_communication_switch(base,target,registry,roots);
        },
        [this, current = request.current](SolutionDocument source) {
            if (!current() || close_when_idle_ || close_confirmed_) { return; }
            confirm_replacement([this, current, source = std::move(source)]() mutable {
                if (current() && !close_confirmed_) { accept_opened(std::move(source)); }
            });
        });
}

void EditorWindow::accept_opened(SolutionDocument source, bool station_switch)
{
    if(source.offline_device_draft() && (source_ || run_controller_->has_session_work())) {
        auto* editor=new EditorWindow(source.solution(),registry_);
        editor->setAttribute(Qt::WA_DeleteOnClose);
        editor->accept_opened(std::move(source));
        editor->show();
        return;
    }
    auto notices = file_issues(source);
    replace_canvas(source.solution(), source.can_save());
    directory_ = source.directory();
    source_ = std::move(source);
    pending_baseline_.reset();
    file_notices_ = std::move(notices);
    render_diagnostics();
    const auto affected = source_->condition_status_notices().size();
    if (!source_->branch_migration_notices().empty()) {
        diagnostics_dock_->show();
        diagnostics_dock_->raise();
        show_status(tr("已升级分支配置。请查看诊断并核对分支路线的使用处，保存方案后写入文件。"));
    } else if (affected) {
        diagnostics_dock_->show();
        diagnostics_dock_->raise();
        show_status(tr("条件检测的模块状态已按判定输出，NG 时由 1 变为 0。共 %1 处使用，双击诊断可定位。").arg(affected));
    } else {
        show_status(QStringLiteral("已打开 %1").arg(path_text(*directory_)));
    }
    if (!source_->offline_device_draft() && !close_when_idle_ && !close_confirmed_) {
        run_controller_->document_installed(*source_, workspace_image_selection_->edit_generation, station_switch);
    }
}

void EditorWindow::save_document() { begin_save(); }

void EditorWindow::begin_save(Continuation after)
{
    if (busy_ || !writable()) { return; }
    if (!directory_) {
        choose_transfer(SolutionTransfer::SaveAs, std::move(after));
        return;
    }
    start_file_task(QStringLiteral("正在保存方案…"),
        [directory = *directory_, source = source_, baseline = pending_baseline_, candidate = draft(),
            registry = registry_, roots = roots_, dirty = !scene_->undoStack().isClean()]() mutable -> Result<CommittedDocument> {
            auto confirmed = current_baseline(std::move(source), directory, baseline, registry, roots);
            if (auto* issue = std::get_if<Diagnostic>(&confirmed)) { return std::move(*issue); }
            auto current = std::get<SolutionDocument>(std::move(confirmed));
            // A retry after a successful commit may only need the exact
            // baseline refresh. It need not publish another revision.
            if (!dirty && !current.offline_device_draft() && current.migration_notices().empty()) {
                CommittedDocument unchanged{std::move(current)};
                unchanged.saved = candidate;
                return unchanged;
            }
            auto saved = save_solution(current, candidate);
            if (auto* issue = std::get_if<Diagnostic>(&saved)) { return std::move(*issue); }
            auto result = std::get<SolutionSaveResult>(std::move(saved));
            std::vector<QString> notices;
            for (const auto& issue : result.cleanup.diagnostics) {
                notices.push_back(QStringLiteral("Saved. Resource cleanup: %1").arg(QString::fromStdString(issue.message)));
            }
            if (result.cleanup.deferred) {
                notices.push_back(QStringLiteral("Saved. Cleanup of %1 resource file(s) was deferred.").arg(result.cleanup.deferred));
            }
            return CommittedDocument{std::move(result.solution), directory, registry, roots, std::move(notices)};
        },
        [this, generation = workspace_image_selection_->edit_generation, after = std::move(after)](CommittedDocument committed) {
            committed.current_edit = generation == workspace_image_selection_->edit_generation;
            accept_committed(std::move(committed), std::nullopt, after);
        });
}

void EditorWindow::choose_transfer(SolutionTransfer operation, Continuation after)
{
    if (busy_ || !writable()) { return; }
    const auto title = operation == SolutionTransfer::SaveAs
        ? QStringLiteral("选择方案文件夹") : QStringLiteral("选择独立副本文件夹");
    const auto selected = QFileDialog::getExistingDirectory(this, title,
        directory_ ? path_text(directory_->parent_path()) : QString{});
    if (!selected.isEmpty()) { begin_transfer(file_path(selected), operation, std::move(after)); }
}

void EditorWindow::transfer_document(const fs::path& directory, SolutionTransfer operation)
{ begin_transfer(directory, operation, {}); }

std::function<bool()> EditorWindow::document_edit_guard(bool check_selection) const
{
    return [this, scene = QPointer(scene_.get()), revision = scene_->revision(), workflow = model_->workflow_id(),
            scope = model_->scope(), overview = overview_action_->isChecked(),
            selection = check_selection ? std::optional{scene_->selected_nodes()} : std::nullopt] {
        return scene && scene == scene_.get() && scene->revision() == revision && writable()
            && !busy_ && !close_confirmed_ && !close_when_idle_ && workflow == model_->workflow_id()
            && scope == model_->scope() && overview == overview_action_->isChecked()
            && (!selection || std::ranges::is_permutation(*selection, scene->selected_nodes()));
    };
}

bool EditorWindow::can_export_subgraph(WorkflowId workflow, std::optional<NodeId> group) const
{
    if (busy_ || close_confirmed_ || !writable()) { return false; }
    const auto* flow = find_workflow(draft(), workflow);
    if (!flow || !group) { return flow != nullptr; }
    const auto* node = find_node(*flow, *group);
    const auto* config = node ? std::get_if<GroupConfiguration>(&node->configuration) : nullptr;
    return config && !config->loop;
}

void EditorWindow::choose_subgraph_export(WorkflowId workflow, std::optional<NodeId> group)
{
    if (!can_export_subgraph(workflow, group)) { return; }
    const auto valid = document_edit_guard(group.has_value());
    const auto target = QFileDialog::getExistingDirectory(this, tr("选择子图包文件夹"),
        directory_ ? path_text(directory_->parent_path()) : QString{});
    if (!target.isEmpty() && valid()) { export_subgraph(file_path(target), workflow, group); }
}

void EditorWindow::choose_subgraph_import(std::optional<SubgraphKind> kind, std::optional<QPointF> at)
{
    const auto valid = document_edit_guard();
    if (!valid()) { return; }
    const auto target = QFileDialog::getExistingDirectory(this, tr("打开子图包"),
        directory_ ? path_text(directory_->parent_path()) : QString{});
    if (!target.isEmpty() && valid()) { import_subgraph(file_path(target), kind, at); }
}

void EditorWindow::export_subgraph(const fs::path& directory, std::optional<NodeId> group)
{
    if (const auto flow = model_->workflow_id()) { export_subgraph(directory, *flow, group); }
}

void EditorWindow::export_subgraph(const fs::path& directory, WorkflowId workflow, std::optional<NodeId> group)
{
    if (!can_export_subgraph(workflow, group)) { return; }
    const auto valid = document_edit_guard(group.has_value());
    start_file_task(QStringLiteral("正在导出子图…"),
        [directory, candidate = draft(), workflow, group, registry = registry_, source = source_,
            current = directory_, expected = pending_baseline_, roots = roots_]() mutable -> Result<std::monostate> {
            auto ready = resolve_provenance(source, current, expected, registry, roots);
            if (auto* issue = std::get_if<Diagnostic>(&ready)) { return std::move(*issue); }
            return export_subgraph_package(directory, candidate, workflow, group, registry, source ? &*source : nullptr);
        },
        [this, directory, valid](std::monostate) {
            if (valid()) { show_status(tr("已导出子图包至 %1").arg(path_text(directory))); }
        });
}

void EditorWindow::import_subgraph(const fs::path& directory)
{
    import_subgraph(directory, {}, {});
}

void EditorWindow::import_subgraph(const fs::path& directory, std::optional<SubgraphKind> kind, std::optional<QPointF> at)
{
    const auto valid = document_edit_guard();
    if (!valid() || (kind == SubgraphKind::Group && (!at || !model_->workflow_id()))) { return; }
    start_file_task(QStringLiteral("正在导入子图…"),
        [directory, kind, candidate = draft(), workflow = model_->workflow_id(), parent = model_->scope(), registry = registry_,
            source = source_, current = directory_, expected = pending_baseline_, roots = roots_]() mutable -> Result<SubgraphImport> {
            auto ready = resolve_provenance(source, current, expected, registry, roots);
            if (auto* issue = std::get_if<Diagnostic>(&ready)) { return std::move(*issue); }
            return import_subgraph_package(directory, candidate, workflow, parent, registry, source ? &*source : nullptr,
                {}, {kind, true});
        },
        [this, directory, valid, at, kind](SubgraphImport imported) {
            if (!valid()) { return; }
            if (!scene_->edit_draft(QStringLiteral("Import subgraph"), [&](Solution& candidate) -> Result<std::monostate> {
                candidate = std::move(imported.solution);
                if (at && imported.group) {
                    auto layout = std::ranges::find(candidate.layouts, imported.workflow, &WorkflowLayout::workflow);
                    if (layout == candidate.layouts.end()) {
                        layout = candidate.layouts.insert(layout, WorkflowLayout{imported.workflow, {}});
                    }
                    layout->nodes.push_back({*imported.group, at->x(), at->y()});
                }
                return std::monostate{};
            })) { return; }
            imported.confirm_publication();
            if (!kind) { scene_->select_workflow(imported.workflow); }
            if (imported.group) { scene_->reveal_node(*imported.group); }
            show_status(tr("已从 %1 导入子图包").arg(path_text(directory)));
        });
}

void EditorWindow::begin_transfer(const fs::path& directory, SolutionTransfer operation, Continuation after)
{
    if (busy_ || !writable()) { return; }
    start_file_task(QStringLiteral("正在准备方案文件…"),
        [directory, operation, old_directory = directory_, source = source_, baseline = pending_baseline_,
            candidate = draft(), registry = registry_, roots = roots_]() mutable -> Result<CommittedDocument> {
            auto ready = resolve_provenance(source, old_directory, baseline, registry, roots);
            if (auto* issue = std::get_if<Diagnostic>(&ready)) { return std::move(*issue); }
            auto transfer = transfer_solution(directory, candidate, operation, source ? &*source : nullptr, roots);
            if (auto* issue = std::get_if<Diagnostic>(&transfer)) { return std::move(*issue); }
            auto result = std::get<SolutionTransferResult>(std::move(transfer));
            std::vector<QString> notices;
            for (const auto& external : result.external_dependencies) {
                notices.push_back(QStringLiteral("External resource: %1").arg(path_text(external)));
            }
            for (const auto& root : result.unresolved_roots) {
                notices.push_back(QStringLiteral("Named root requires a directory: %1")
                    .arg(QString::fromStdString(std::string(root.text()))));
            }
            return CommittedDocument{std::move(result.solution), directory, registry, roots, std::move(notices)};
        },
        [this, operation, after = std::move(after)](CommittedDocument committed) {
            accept_committed(std::move(committed), operation, after);
        });
}

void EditorWindow::accept_committed(CommittedDocument committed, std::optional<SolutionTransfer> transfer,
    const Continuation& after)
{
    const bool replace = transfer.has_value();
    const bool first_install=replace || !source_ || source_->offline_device_draft();
    if (replace) {
        const bool same = transfer == SolutionTransfer::SaveAs && committed.saved.id == draft().id;
        replace_canvas(committed.saved, true, same);
    }
    model_->accept_saved_revision(committed.saved, committed.current_edit && !replace);
    if (committed.current_edit) { scene_->undoStack().setClean(); }
    else { scene_->undoStack().resetClean(); }
    directory_ = std::move(committed.directory);
    source_ = std::move(committed.source);
    pending_baseline_ = source_ ? std::nullopt : std::optional<Solution>{std::move(committed.saved)};
    file_notices_ = std::move(committed.notices);
    render_diagnostics();
    if (!committed.current_edit) {
        show_status(tr("已保存提交时的版本，后续编辑尚未保存。"));
        return;
    }
    refresh_workspace_selection();
    if(first_install && source_ && !close_when_idle_ && !close_confirmed_) {
        run_controller_->document_installed(*source_,workspace_image_selection_->edit_generation);
    }
    show_status(QStringLiteral("已保存 %1").arg(path_text(*directory_)));
    if (after) { after(); }
}

void EditorWindow::choose_resource_copy()
{
    if (busy_ || !source_ || !writable()) { return; }
    QStringList labels;
    std::vector<const ResourceDefinition*> resources;
    for (const auto& resource : draft().resources) {
        if (std::holds_alternative<ExternalFileResource>(resource.location)) {
            labels.push_back(QStringLiteral("%1  [%2]").arg(QString::fromStdString(resource.name),
                QString::fromStdString(resource.id.to_string())));
            resources.push_back(&resource);
        }
    }
    if (resources.empty()) { return; }
    bool accepted = false;
    const auto selected = QInputDialog::getItem(this, QStringLiteral("将资源复制到方案"),
        QStringLiteral("外部文件"), labels, 0, false, &accepted);
    if (!accepted) { return; }
    const auto row = labels.indexOf(selected);
    if (row < 0) { return; }
    const auto& resource = *resources[static_cast<std::size_t>(row)];
    const auto id = resource.id;
    start_file_task(QStringLiteral("Copying resource…"),
        [source = *source_, file = std::get<ExternalFileResource>(resource.location)] {
            return copy_external_resource_into_solution(source, file);
        },
        [this, id](ResourcePath path) {
            if (scene_->edit_draft(QStringLiteral("Point resource to copied file"), [id, path](Solution& candidate) -> Result<std::monostate> {
                    auto resource = std::ranges::find(candidate.resources, id, &ResourceDefinition::id);
                    if (resource != candidate.resources.end()) {
                        if (auto* file = std::get_if<ExternalFileResource>(&resource->location)) {
                            file->path = path;
                            return std::monostate{};
                        }
                    }
                    return file_error(ErrorCode::ResourceNotFound, "The resource to update is missing from the draft.");
                })) {
                show_status(QStringLiteral("Copied resource. Save to publish the new reference."));
            }
        });
}

void EditorWindow::hash_resource_file(const QString& path, std::function<void(std::string)> apply)
{
    start_file_task(QStringLiteral("Reading resource fingerprint…"), [path]() -> Result<std::string> {
        QFile file(path);
        QCryptographicHash hash(QCryptographicHash::Sha256);
        if (!file.open(QIODevice::ReadOnly) || !hash.addData(&file) || file.error() != QFileDevice::NoError) {
            return file_error(ErrorCode::SolutionIoFailure, file.errorString().toStdString());
        }
        return hash.result().toHex().toStdString();
    }, std::move(apply));
}

void EditorWindow::choose_resource_root()
{
    if (busy_) { return; }
    bool accepted = false;
    const auto key = QInputDialog::getText(this, QStringLiteral("设置命名资源根目录"), QStringLiteral("根目录 ID"),
        QLineEdit::Normal, {}, &accepted).trimmed();
    if (!accepted || key.isEmpty()) { return; }
    const auto parsed = SchemaIdFactory::parse<SchemaId>(key.toStdString());
    if (const auto* issue = std::get_if<Diagnostic>(&parsed)) {
        report_error(QString::fromStdString(issue->message));
        return;
    }
    const auto folder = QFileDialog::getExistingDirectory(this, QStringLiteral("选择资源根目录"));
    if (folder.isEmpty()) { return; }
    auto mappings = roots_;
    const auto id = std::get<SchemaId>(parsed);
    const auto existing = std::ranges::find(mappings, id, &NamedResourceRoot::id);
    if (existing == mappings.end()) { mappings.push_back({id, file_path(folder)}); }
    else { existing->directory = file_path(folder); }
    if (!directory_) {
        roots_ = std::move(mappings);
        if (!showing_run_image_) { images_->clear_overlays(); }
        show_status(QStringLiteral("Named root configured."));
        return;
    }
    const auto new_roots = mappings;
    start_file_task(QStringLiteral("Checking named resource root…"),
        [directory = *directory_, registry = registry_, mappings = new_roots, previous = source_, expected = pending_baseline_]()
            -> Result<SolutionDocument> {
            if (!previous && expected) { return reload_saved_solution(directory, *expected, registry, mappings); }
            auto loaded = load_solution(directory, registry, mappings);
            if (const auto* source = std::get_if<SolutionDocument>(&loaded); source && previous && !source->same_manifest(*previous)) {
                return file_error(ErrorCode::SolutionSaveConflict, "The saved manifest changed. Reopen it before changing resource roots.");
            }
            return loaded;
        },
        [this, mappings = std::move(mappings)](SolutionDocument source) {
            file_notices_ = file_issues(source);
            roots_ = std::move(mappings);
            if (!showing_run_image_) { images_->clear_overlays(); }
            source_ = std::move(source);
            pending_baseline_.reset();
            render_diagnostics();
            show_status(QStringLiteral("Named root configured."));
        });
}

void EditorWindow::choose_preview_image()
{
#ifdef VISIONPRO_WITH_OPENCV
    if (busy_) { return; }
    const auto path = QFileDialog::getOpenFileName(this, QStringLiteral("打开图像"), {},
        QStringLiteral("Images (*.bmp *.png *.jpg *.jpeg *.tif *.tiff *.pgm *.ppm);;All files (*)"));
    if (path.isEmpty()) { return; }
    if (const auto settings = image_settings(this, draft(), images_->frame())) {
        open_preview_image(file_path(path), settings->frame, settings->grayscale);
    }
#endif
}

void EditorWindow::choose_preview_resource()
{
#ifdef VISIONPRO_WITH_OPENCV
    if (busy_) { return; }
    QStringList labels;
    std::vector<ResourceId> ids;
    for (const auto& resource : draft().resources) {
        if (resource.kind != ResourceKind::Image) { continue; }
        labels.push_back(QStringLiteral("%1  [%2]").arg(QString::fromStdString(resource.name),
            QString::fromStdString(resource.id.to_string())));
        ids.push_back(resource.id);
    }
    if (ids.empty()) { return; }
    bool accepted = false;
    const auto label = QInputDialog::getItem(this, QStringLiteral("Open Image Resource"), QStringLiteral("Image resource"),
        labels, 0, false, &accepted);
    if (!accepted) { return; }
    if (const auto settings = image_settings(this, draft(), images_->frame())) {
        open_preview_resource({ids[static_cast<std::size_t>(labels.indexOf(label))], ResourceKind::Image, {}},
            settings->frame, settings->grayscale);
    }
#endif
}

void EditorWindow::open_preview_image(const fs::path& file, CoordinateSystemId frame, bool grayscale)
{
#ifdef VISIONPRO_WITH_OPENCV
    start_file_task(QStringLiteral("Opening image…"),
        [file, frame = std::move(frame), grayscale] { return app::read_preview_image(file, frame, grayscale); },
        [this](ImageHandle image) { accept_preview_frame(image); });
#else
    Q_UNUSED(file);
    Q_UNUSED(frame);
    Q_UNUSED(grayscale);
#endif
}

void EditorWindow::open_source_preview()
{
#ifdef VISIONPRO_WITH_OPENCV
    if (busy_ || close_confirmed_ || !module_history_->following_latest()) { return; }
    const auto request = image_source_strip_->requested_preview();
    if (!request) { return; }
    auto& display = *workspace_image_selection_;
    auto snapshot = display.last_publication;
    if (snapshot && (!display.capture_generations.contains(*snapshot)
        || display.capture_generations.at(*snapshot) != display.edit_generation)) { snapshot.reset(); }
    const auto generation = display.edit_generation;
    LocalImagePick pick{request->target.workflow, request->target.node, request->resource,
        static_cast<std::size_t>(request->row), request->file.toStdString(), true, request->generation, request->serial};
    run_controller_->debug_local_image(draft(), {source_, directory_, roots_, generation}, std::move(pick), snapshot,
        [this, request = *request, generation](const Result<RunHandle>& result) {
        auto& current = *workspace_image_selection_;
        if (image_source_strip_->requested_preview() != request || generation != current.edit_generation
            || close_when_idle_ || close_confirmed_ || !module_history_->following_latest()) { return false; }
        image_source_strip_->cancel_preview();
        const auto* run = std::get_if<RunHandle>(&result);
        if (!run) {
            if (current.mode != WorkspaceImageSelection::Mode::DraftPreview) {
                current.mode = WorkspaceImageSelection::Mode::SourcePreview;
                images_->clear_frame();
            }
            show_status(tr("%1 · %2，请重新选择图片").arg(request.file,
                QString::fromStdString(std::get<Diagnostic>(result).message)));
            return true;
        }
        current.capture_generations.insert_or_assign(run->identity().snapshot, generation);
        const auto inspected = run->inspect();
        const auto* progress = std::get_if<RunProgress>(&inspected);
        std::optional<NodeResult> record;
        if (progress && progress->nodes.size() == 1 && progress->nodes.front().invocation) {
            auto value = run->lookup(*progress->nodes.front().invocation);
            if (auto* entry = std::get_if<std::optional<NodeResult>>(&value)) { record = *entry; }
        }
        const auto* slot = record ? record->output(source_key<OutputId>("image")) : nullptr;
        const auto* data = slot ? std::get_if<DataValue>(&slot->content) : nullptr;
        const auto* frame = data ? data->as_image() : nullptr;
        if (!frame) {
            const auto reason = record && !record->data().diagnostics.empty()
                ? QString::fromStdString(record->data().diagnostics.front().message) : tr("本次调用未输出图像");
            show_status(tr("%1 · %2，请重新选择图片").arg(request.file, reason));
            if (current.mode == WorkspaceImageSelection::Mode::DraftPreview) { return true; }
        }
        if (frame) { show_status(tr("已读取 %1 · 图像源调试").arg(QFileInfo(request.file).fileName())); }
        if (current.workflow == request.target.workflow && current.node == request.target.node) {
            current.mode = WorkspaceImageSelection::Mode::Follow;
            current.rendered_index = -2;
            images_->set_manual_view(false);
        } else if (frame) {
            // A downstream consumer keeps its own result and never runs for this navigation.
            accept_preview_frame(frame->image, request.name.isEmpty() ? tr("图像源调试") : tr("图像源调试 · %1").arg(request.name));
            images_->set_image_name(request.name);
        } else {
            current.mode = WorkspaceImageSelection::Mode::SourcePreview;
            images_->clear_frame();
        }
        return true;
    });
#else
    show_status(tr("当前构建未启用图像解码。"));
#endif
}

void EditorWindow::open_preview_resource(ResourceReference resource, CoordinateSystemId frame, bool grayscale)
{
#ifdef VISIONPRO_WITH_OPENCV
    start_file_task(QStringLiteral("Opening image resource…"),
        [solution = draft(), resource, frame = std::move(frame), grayscale, directory = directory_, roots = roots_] {
            return app::read_preview_resource(solution, resource, frame, grayscale, directory, roots);
        },
        [this](ImageHandle image) { accept_preview_frame(image); });
#else
    Q_UNUSED(resource);
    Q_UNUSED(frame);
    Q_UNUSED(grayscale);
#endif
}

void EditorWindow::accept_preview_frame(const ImageHandle& image, std::optional<QString> source_label)
{
    if (!source_label) {
        inspect_flow_->setChecked(false);
        results_->image_tabs()->setCurrentIndex(0);
    }
    if (const auto shown = images_->set_frame(image); const auto* failure = std::get_if<Diagnostic>(&shown)) {
        if (source_label) { image_source_strip_->invalidate_preview(); }
        report_error(QString::fromStdString(failure->message));
        return;
    }
    showing_run_image_ = false;
    workspace_image_selection_->mode = source_label ? WorkspaceImageSelection::Mode::SourcePreview
                                                   : WorkspaceImageSelection::Mode::DraftPreview;
    images_->set_manual_view(true);
    images_->set_provenance(source_label.value_or(QStringLiteral("手动预览")));
    images_dock_->show();
    images_dock_->raise();
    show_status(tr("图像已加载"));
}

void EditorWindow::preview_selected_roi()
{
#ifdef VISIONPRO_WITH_OPENCV
    if (busy_ || !images_->frame()) { return; }
    const auto selected = scene_->selected_nodes();
    const auto id = model_->workflow_id();
    const auto& solution = draft();
    const auto* flow = id ? find_workflow(solution, *id) : nullptr;
    const auto* node = flow && selected.size() == 1 ? find_node(*flow, selected.front()) : nullptr;
    const auto* tool = node ? std::get_if<ToolConfiguration>(&node->configuration) : nullptr;
    const auto* descriptor = tool ? registry_.find_descriptor(tool->type) : nullptr;
    if (!showing_run_image_) { images_->clear_overlays(); }
    if (!descriptor || !descriptor->region_capabilities || descriptor->config_version != tool->config_version) {
        report_error(QStringLiteral("Select a vision tool with ROI settings."));
        return;
    }
    const auto active = specialize_tool(*descriptor, *node);
    const auto parameter = std::ranges::find_if(active.parameters, [&](const ParameterDescriptor& target) {
        if (active.region_inputs) { return target.id == active.region_inputs->region; }
        return active.image_geometry && active.image_geometry->region
            ? target.id == active.image_geometry->region->parameter : target.id.text() == "roi";
    });
    const auto* region = parameter != active.parameters.end() ? configured_region(*node, *parameter) : nullptr;
    if (!region) {
        report_error(QStringLiteral("The selected ROI has no configured region available for preview."));
        return;
    }
    std::optional<DataValue> inherited_output;
    if (const auto* inherited = std::get_if<InheritedRegion>(&region->source); inherited && showing_run_image_) {
        const auto& selection = *workspace_image_selection_;
        const auto index = selection.rendered_index;
        if (selection.mode == WorkspaceImageSelection::Mode::Follow && selection.consumer
            && selection.consumer->invocation.node == node->id && index >= 0 && std::size_t(index) < selection.sources.size()) {
            const auto run = module_history_->selected_run();
            if (!run || run->identity() != selection.consumer->run) { return; }
            const auto aligned = aligned_workspace_pixels(*run, {*selection.consumer, {}, {}}, selection.sources[index]);
            if (const auto* failure = std::get_if<Diagnostic>(&aligned)) {
                report_error(QString::fromStdString(failure->message));
                return;
            }
            if (std::get<ImageHandle>(aligned) != images_->frame()) { return; }
            inherited_output = inherited_preview_output(*run, selection.consumer->invocation, *inherited);
        } else if (inspector_->roi_input(node->id) == images_->frame()) {
            const auto read = inspector_->roi_output(*id, node->id);
            if (read) { inherited_output = read(*inherited); }
        }
    }
    start_file_task(QStringLiteral("Evaluating ROI…"),
        [image = *images_->frame(), solution, flow = *id, registry = registry_, node = node->id, target = parameter->id,
            region = *region, directory = directory_, roots = roots_, inherited_output] {
            return app::preview_roi(image, solution, flow, registry, node, target, region, directory, roots, inherited_output);
        },
        [this, id = *id, selected, source_frame = *images_->frame(),
            consumer = workspace_image_selection_->consumer](app::RoiPreview preview) {
            if (model_->workflow_id() != id || scene_->selected_nodes() != selected
                || workspace_image_selection_->consumer != consumer || images_->frame() != source_frame) { return; }
            const auto shown = images_->set_overlays(preview.effective_region, preview.mask);
            if (const auto* failure = std::get_if<Diagnostic>(&shown)) {
                report_error(QString::fromStdString(failure->message));
                return;
            }
            showing_run_image_ = false;
            workspace_image_selection_->mode = WorkspaceImageSelection::Mode::DraftPreview;
            images_->set_manual_view(true);
            images_->set_provenance(tr("手动预览 · 草稿 ROI"));
            images_dock_->show();
            images_dock_->raise();
            auto summary = QStringLiteral("ROI contains %1 pixels.").arg(preview.member_count);
            if (preview.outline_issue) { summary += QStringLiteral(" %1").arg(QString::fromStdString(preview.outline_issue->message)); }
            show_status(summary);
        });
#endif
}

} // namespace visionpro::ui
