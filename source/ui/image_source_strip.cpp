#include "image_source_strip.hpp"
#include "background_result.hpp"
#include "control_scene.hpp"
#include "image_source_fields.hpp"
#include "../infrastructure/solution_images.hpp"
#include <visionpro/core/id_factory.hpp>
#include <QAction>
#include <QCheckBox>
#include <QComboBox>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QFileSystemWatcher>
#include <QHBoxLayout>
#include <QImageReader>
#include <QLabel>
#include <QListWidget>
#include <QMenu>
#include <QPushButton>
#include <QSignalBlocker>
#include <QThread>
#include <QToolButton>
#include <QVBoxLayout>

namespace visionpro::ui {
namespace {
using namespace core;
using namespace workflow;

QString path_text(const std::filesystem::path& path) { return QString::fromStdU16String(path.u16string()); }

QString absolute_file(const ResourcePath& path, const std::optional<std::filesystem::path>& base,
    std::span<const infrastructure::NamedResourceRoot> roots)
{
    const auto name = QString::fromStdString(path.path);
    if (path.base == PathBase::Absolute) { return name; }
    if (path.base == PathBase::SolutionDirectory) {
        return base ? QDir(path_text(*base)).filePath(name) : QString{};
    }
    const auto found = std::ranges::find_if(roots, [&](const auto& root) { return root.id == path.named_root; });
    return found == roots.end() ? QString{} : QDir(path_text(found->directory)).filePath(name);
}

QStringList folder_images(const QString& path, const QString& pattern = {})
{
    QDir dir(path);
    const QStringList filters = pattern.isEmpty() || pattern == QStringLiteral("*")
        ? QStringList{"*.bmp","*.png","*.jpg","*.jpeg","*.tif","*.tiff","*.pgm","*.ppm","*.webp"} : QStringList{pattern};
    QStringList result;
    for (const auto& file : dir.entryList(filters, QDir::Files | QDir::Readable, QDir::Name)) {
        result.push_back(dir.filePath(file));
    }
    return result;
}

Node* edit_target(Solution& solution, const NodeTarget& target)
{
    const auto flow = std::ranges::find(solution.workflows, target.workflow, &Workflow::id);
    if (flow == solution.workflows.end()) { return nullptr; }
    const auto node = std::ranges::find(flow->nodes, target.node, &Node::id);
    return node != flow->nodes.end() && is_image_source(&*node) ? &*node : nullptr;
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

template<class Work, class Apply>
void read_images(QWidget* owner, Work work, Apply apply)
{
    using Value = std::invoke_result_t<Work>;
    auto result = std::make_shared<Value>();
    auto* thread = QThread::create([result, work = std::move(work)] {
        try { *result = work(); } catch (...) { *result = {}; }
    });
    QObject::connect(thread, &QThread::finished, owner, [result, apply = std::move(apply)]() mutable { apply(std::move(*result)); });
    QObject::connect(thread, &QThread::finished, thread, &QObject::deleteLater);
    thread->start();
}

std::vector<ConfigValue> checked_indices(const QListWidget& list, int omit = -1)
{
    std::vector<ConfigValue> indices;
    for (int i = 0; i < list.count(); ++i) {
        if (i != omit && list.item(i)->checkState() == Qt::Checked) {
            indices.emplace_back(ConfigValue::integer(omit >= 0 && i > omit ? i - 1 : i));
        }
    }
    return indices;
}
} // namespace

ImageSourceStrip::ImageSourceStrip(QWidget* parent) : QWidget(parent), watcher_(new QFileSystemWatcher(this))
{
    setObjectName(QStringLiteral("imageSourceStrip"));
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(2, 2, 2, 2);
    layout->setSpacing(2);
    auto* bar = new QHBoxLayout;
    bar->setSpacing(3);
    count_ = new QLabel(tr("图像源"), this);
    next_ = new QCheckBox(tr("自动切换"), this);
    next_->setObjectName("imageSourceAutoNext");
    range_ = new QComboBox(this);
    range_->addItems({tr("运行全部"), tr("运行选中")});
    range_->setAccessibleName(tr("图像源运行范围"));
    range_->setObjectName("imageSourceRange");
    add_ = new QPushButton(tr("添加图片"), this);
    add_->setObjectName("addSourceImages");
    folder_ = new QPushButton(tr("添加文件夹"), this);
    folder_->setObjectName("addSourceFolder");
    auto* more = new QToolButton(this);
    more->setText(tr("更多")); more->setPopupMode(QToolButton::InstantPopup);
    auto* menu = new QMenu(more);
    more->setMenu(menu);
    const auto menu_button = [&](const QString& label, auto fn) {
        return menu->addAction(label, this, std::move(fn));
    };
    connect(folder_, &QPushButton::clicked, this, [this] {
        const auto path = QFileDialog::getExistingDirectory(this, tr("添加文件夹内的图像"));
        if (path.isEmpty()) { return; }
        const auto target = target_;
        read_images(this, [path] { return folder_images(path); }, [this, target](QStringList files) {
            if (target != target_ || !editable_) { return; }
            if (files.empty()) { emit notice(tr("文件夹内没有可读图像")); return; }
            add_files(files);
        });
    });
    menu_button(tr("显示首张"), [this] { if (list_->count()) { list_->setCurrentRow(0); preview(0); } });
    start_ = menu_button(tr("从当前图像开始运行"), [this] {
        const int row = list_->currentRow();
        const auto* resource = selected_resource();
        const auto* current = resource ? std::get_if<ImageSequenceResource>(&resource->location) : nullptr;
        if (!current || row < 0 || current->initial_index == static_cast<std::size_t>(row)) { return; }
        auto next = *current;
        next.initial_index = static_cast<std::size_t>(row);
        write_list(std::move(next));
    });
    remove_ = menu_button(tr("移除当前项"), [this] {
        const int i = list_->currentRow();
        if (i < 0 || static_cast<std::size_t>(i) >= files_.size()) { return; }
        if (files_.size() == 1) { write_list({}); return; }
        auto sequence = explicit_sequence();
        auto& paths = std::get<std::vector<ResourcePath>>(sequence.selection);
        paths.erase(paths.begin() + i);
        auto& hashes = sequence.embedded_sha256;
        if (!hashes.empty()) {
            if (hashes.size() != files_.size()) { emit notice(tr("图像清单与摘要数量不一致。")); return; }
            hashes.erase(hashes.begin() + i);
        }
        if (sequence.initial_index > static_cast<std::size_t>(i)) { --sequence.initial_index; }
        sequence.initial_index = std::min(sequence.initial_index, paths.size() - 1);
        write_list(std::move(sequence), i);
    });
    clear_ = menu_button(tr("清空图像清单"), [this] { write_list({}); });
    for (QWidget* w : std::initializer_list<QWidget*>{count_,next_,range_,add_,folder_,more}) { bar->addWidget(w); }
    bar->addStretch();
    layout->addLayout(bar);
    list_ = new QListWidget(this);
    list_->setObjectName("imageSourceThumbnails");
    list_->setAccessibleName(tr("本地图像缩略图与运行选择"));
    list_->setFlow(QListView::LeftToRight);
    list_->setViewMode(QListView::IconMode);
    list_->setWrapping(false);
    list_->setMovement(QListView::Static);
    list_->setIconSize({64, 38});
    list_->setGridSize({88, 64});
    list_->setFixedHeight(80);
    auto* navigator = new QHBoxLayout;
    navigator->setSpacing(2);
    const auto arrow = [&](Qt::ArrowType type, int offset, const QString& label) {
        auto* button = new QToolButton(this);
        button->setArrowType(type);
        button->setAccessibleName(label);
        button->setToolTip(label);
        connect(button, &QToolButton::clicked, this, [this,offset] {
            const int row = list_->currentRow() + offset;
            if (row >= 0 && row < list_->count()) { list_->setCurrentRow(row); preview(row); }
        });
        return button;
    };
    navigator->addWidget(arrow(Qt::LeftArrow,-1,tr("预览上一张图像")));
    navigator->addWidget(list_,1);
    navigator->addWidget(arrow(Qt::RightArrow,1,tr("预览下一张图像")));
    layout->addLayout(navigator);
    connect(add_, &QPushButton::clicked, this, [this] {
        add_files(QFileDialog::getOpenFileNames(this, tr("添加图像"), {}, tr("图像 (*.png *.jpg *.jpeg *.bmp *.tif *.tiff *.pgm *.ppm *.webp);;所有文件 (*)")));
    });
    connect(next_, &QCheckBox::toggled, this, [this](bool on) { set_parameter("auto_next", ConfigValue::boolean(on)); });
    connect(range_, &QComboBox::activated, this, [this](int index) { set_parameter("selected_only", ConfigValue::boolean(index == 1)); });
    connect(list_, &QListWidget::itemChanged, this, [this](QListWidgetItem*) {
        const auto* node = selected_node();
        if (node && source_flag(*node, "subscribe_folder")) {
            std::vector<ConfigValue> names;
            for (int i = 0; i < list_->count(); ++i) {
                if (list_->item(i)->checkState() == Qt::Checked) {
                    names.push_back(std::get<ConfigValue>(ConfigValue::string(QFileInfo(resolved_.at(i)).fileName().toStdString())));
                }
            }
            set_parameter("selected_files",std::get<ConfigValue>(ConfigValue::list(DataType::string(),names)));
        } else { set_parameter("selected_indices", std::get<ConfigValue>(ConfigValue::list(DataType::integer(), checked_indices(*list_)))); }
    });
    connect(list_, &QListWidget::itemClicked, this, [this](QListWidgetItem* item) { preview(list_->row(item)); });
    connect(list_, &QListWidget::itemActivated, this, [this](QListWidgetItem* item) { preview(list_->row(item)); });
    connect(watcher_, &QFileSystemWatcher::directoryChanged, this, [this] { if (watching_) { load_entries(true); } });
    hide();
}

const Node* ImageSourceStrip::selected_node() const
{
    const auto* flow = target_ && model_ ? find_workflow(model_->draft(), target_->workflow) : nullptr;
    return flow ? find_node(*flow, target_->node) : nullptr;
}

const ResourceDefinition* ImageSourceStrip::selected_resource() const
{
    const auto* node = selected_node();
    if (!node) { return nullptr; }
    const auto& catalog = model_->draft().resources;
    for (const auto& slot : node->resources) {
        if (slot.slot.text() != "sequence" && slot.slot.text() != "source") { continue; }
        const auto found = std::ranges::find(catalog, slot.resource.id, &ResourceDefinition::id);
        if (found != catalog.end()) { return &*found; }
    }
    return nullptr;
}

void ImageSourceStrip::set_selection(ControlGraphModel* model, ControlScene* scene, std::optional<NodeTarget> target,
    const std::optional<std::filesystem::path>& directory, std::span<const infrastructure::NamedResourceRoot> roots, bool editable)
{
    const bool changed = target_ != target || model_ != model;
    if (model_ != model) { created_sequences_.clear(); }
    model_ = model; scene_ = scene; target_ = target; directory_ = directory; roots_.assign(roots.begin(), roots.end());
    const auto* node = selected_node();
    const bool local = is_image_source(node) && source_enum(*node, "source_type", "Local") == "Local";
    editable_ = editable && local;
    setVisible(local);
    const bool previously_watching = watching_;
    watching_ = local && source_flag(*node, "subscribe_folder") && source_flag(*node, "refresh_thumbnails");
    if (!local || changed) {
        if (!files_.empty() || requested_) { invalidate_preview(); }
        ++generation_;
        if (!watcher_->directories().isEmpty()) { watcher_->removePaths(watcher_->directories()); }
        watched_path_.clear(); files_.clear(); resolved_.clear(); list_->clear();
    }
    if (!local) { return; }
    const QSignalBlocker a(next_), b(range_);
    next_->setChecked(source_flag(*node, "auto_next", true));
    range_->setCurrentIndex(source_flag(*node, "selected_only") ? 1 : 0);
    const bool files_editable = editable_ && !source_flag(*node, "subscribe_folder");
    next_->setEnabled(editable_); range_->setEnabled(editable_); add_->setEnabled(files_editable);
    folder_->setEnabled(files_editable); clear_->setEnabled(files_editable); remove_->setEnabled(files_editable);
    start_->setEnabled(files_editable);
    load_entries(watching_ && !previously_watching);
}

void ImageSourceStrip::load_entries(bool force)
{
    const auto* node = selected_node();
    if (!node || !is_image_source(node)) { return; }
    std::vector<ResourcePath> paths;
    QString folder, pattern;
    bool descending = false;
    if (source_flag(*node, "subscribe_folder")) {
        const auto* value = source_value(*node, "folder_path");
        std::optional<QString> current;
        if (!value) {
            const auto binding = std::ranges::find(node->bindings, BindingTarget{source_key<ParameterId>("folder_path")}, &Binding::target);
            const auto* ref = binding != node->bindings.end() && binding->sources.size()==1
                ? std::get_if<GlobalReference>(&binding->sources.front()) : nullptr;
            if (ref && ref->selector.empty()) {
                if (read_folder_variable) { current = read_folder_variable(*ref); }
                if (!current && (!ref->required_revision || *ref->required_revision == 0)) {
                    const auto& vars = model_->draft().variables;
                    const auto it = std::ranges::find(vars,ref->variable,&GlobalVariableDefinition::id);
                    if (it != vars.end()) { value = &it->initial_value; }
                }
            }
        }
        if (current) { folder = *current; }
        else if (value && value->as_string()) { folder = QString::fromUtf8(*value->as_string()); }
        if (!QDir::isAbsolutePath(folder)) { folder.clear(); }
    } else {
        const auto& resources = model_->draft().resources;
        for (const auto& binding : node->resources) {
            if (binding.slot.text() != "source" && binding.slot.text() != "sequence") { continue; }
            const auto it = std::ranges::find(resources, binding.resource.id, &ResourceDefinition::id);
            if (it == resources.end()) { continue; }
            if (const auto* file = std::get_if<ManagedResource>(&it->location)) { paths.push_back(file->path); }
            if (const auto* file = std::get_if<ExternalFileResource>(&it->location)) { paths.push_back(file->path); }
            if (const auto* seq = std::get_if<ImageSequenceResource>(&it->location)) {
                if (const auto* files = std::get_if<std::vector<ResourcePath>>(&seq->selection)) { paths = *files; }
                else {
                    const auto& dir = std::get<DirectorySelection>(seq->selection);
                    folder = absolute_file(dir.directory, directory_, roots_); pattern = QString::fromStdString(dir.filename_pattern);
                    descending = seq->sort == SequenceSort::NameDescending;
                }
            }
        }
    }
    const bool changed = watched_path_ != folder || directory_pattern_ != pattern || directory_descending_ != descending;
    if (changed || (!watching_ && !watcher_->directories().isEmpty())) {
        if (!watcher_->directories().isEmpty()) { watcher_->removePaths(watcher_->directories()); }
        watched_path_ = folder;
        directory_pattern_ = pattern;
        directory_descending_ = descending;
    }
    if (watching_ && !folder.isEmpty() && !watcher_->directories().contains(folder)) { watcher_->addPath(folder); }
    if (!folder.isEmpty()) {
        if (!changed && !force) { update_checks(); return; }
        const auto generation = ++generation_;
        read_images(this, [folder,pattern,descending] {
            auto files = folder_images(folder, pattern); if (descending) { std::ranges::reverse(files); } return files;
        }, [this,generation](QStringList files) {
            if (generation != generation_) { return; }
            std::vector<ResourcePath> entries;
            for (const auto& f : files) { entries.push_back({PathBase::Absolute, f.toStdString(), {}}); }
            set_paths(std::move(entries), std::move(files));
        });
    } else {
        if (changed) { ++generation_; }
        QStringList resolved;
        for (const auto& path : paths) { resolved.push_back(absolute_file(path, directory_, roots_)); }
        set_paths(std::move(paths), std::move(resolved));
    }
}

void ImageSourceStrip::set_paths(std::vector<ResourcePath> paths, QStringList resolved)
{
    const auto* node = selected_node();
    const auto* stored = node && !source_flag(*node, "subscribe_folder") ? source_value(*node, "source_names") : nullptr;
    const auto* names = stored ? stored->elements() : nullptr;
    files_ = std::move(paths);
    const bool same_files = resolved_ == resolved && list_->count() == resolved.size();
    if (!same_files) { invalidate_preview(); }
    const auto previous = resolved_.value(list_->currentRow());
    resolved_ = std::move(resolved);
    const QSignalBlocker block(list_);
    if (!same_files) { list_->clear(); }
    for (std::size_t i = 0; i < files_.size(); ++i) {
        const auto* name = names && i < names->size() ? (*names)[i].as_string() : nullptr;
        const auto shown = QString::fromStdString(files_[i].path);
        auto* item = same_files ? list_->item(static_cast<int>(i)) : new QListWidgetItem(list_);
        item->setText(name && !name->empty() ? QString::fromStdString(*name) : QFileInfo(shown).fileName());
        item->setToolTip(shown);
    }
    if (same_files) { update_checks(); return; }
    const auto generation = ++generation_;
    list_->setCurrentRow(std::max(0, static_cast<int>(resolved_.indexOf(previous))));
    update_checks();
    if (resolved_.isEmpty()) { return; }
    read_images(this, [files = resolved_] {
        QList<QImage> images;
        for (const auto& path : files) {
            QImageReader reader(path); const auto size = reader.size();
            if (size.isValid()) { reader.setScaledSize(size.scaled(64, 38, Qt::KeepAspectRatio)); }
            images << reader.read();
        }
        return images;
    }, [this, generation](QList<QImage> icons) {
        if (generation != generation_) { return; }
        const QSignalBlocker blocked(list_);
        for (int i = 0; i < list_->count() && i < icons.size(); ++i) {
            if (!icons[i].isNull()) { list_->item(i)->setIcon(QPixmap::fromImage(icons[i])); }
        }
    });
}

void ImageSourceStrip::refresh_bound_folder()
{
    const auto* node = selected_node();
    if (watching_ && node && !source_value(*node, "folder_path")) { load_entries(); }
}

void ImageSourceStrip::update_checks()
{
    const auto* node = selected_node(); if (!node) { return; }
    const bool folder = source_flag(*node,"subscribe_folder");
    const auto* value = source_value(*node, folder ? "selected_files" : "selected_indices");
    const auto* indices = value ? value->elements() : nullptr;
    const QSignalBlocker block(list_);
    for (int i = 0; i < list_->count(); ++i) {
        auto* item = list_->item(i);
        item->setFlags(item->flags().setFlag(Qt::ItemIsUserCheckable, editable_));
        const auto name = QFileInfo(resolved_.value(i)).fileName().toStdString();
        const bool checked = indices && std::ranges::any_of(*indices, [i,&name,folder](const auto& v) {
            return folder ? v.as_string() && *v.as_string() == name : v.as_int64() && *v.as_int64() == i;
        });
        item->setCheckState(checked ? Qt::Checked : Qt::Unchecked);
    }
    count_->setText(tr("图像 %1/%2").arg(list_->currentRow() + 1).arg(list_->count()));
}

void ImageSourceStrip::set_parameter(std::string_view name, ConfigValue value)
{
    if (!editable_ || !target_) { return; }
    const auto target = *target_;
    scene_->edit_draft(tr("编辑图像序列设置"), [&](Solution& draft) -> Result<std::monostate> {
        if (auto* node = edit_target(draft, target)) { set_source_value(*node, name, value); }
        return std::monostate{};
    });
}

ImageSequenceResource ImageSourceStrip::explicit_sequence() const
{
    const auto* source = selected_resource();
    if (const auto* sequence = source ? std::get_if<ImageSequenceResource>(&source->location) : nullptr) {
        auto next = *sequence;
        if (std::holds_alternative<DirectorySelection>(next.selection)) {
            // Editing individual members freezes the visible directory order.
            next.selection = files_;
            next.sort = SequenceSort::ExplicitOrder;
        }
        return next;
    }
    return {files_, SequenceSort::ExplicitOrder, SequenceAdvance::PerInvocation,
        SequenceRepeat::Loop, SequenceMissing::Fail, SequenceTrigger::Manual, 0};
}

void ImageSourceStrip::add_files(const QStringList& files)
{
    const auto* node = selected_node();
    if (files.isEmpty() || !editable_ || !node || source_flag(*node, "subscribe_folder")) { return; }
    std::vector<ResourcePath> added;
    added.reserve(files.size());
    for (const auto& file : files) {
        if (!QDir::isAbsolutePath(file)) { emit notice(tr("请选择具有绝对路径的图片")); return; }
        added.push_back({PathBase::Absolute, file.toStdString(), {}});
    }
    const auto* resource = selected_resource();
    const auto* sequence = resource ? std::get_if<ImageSequenceResource>(&resource->location) : nullptr;
    const auto* external = resource ? std::get_if<ExternalFileResource>(&resource->location) : nullptr;
    const bool immutable = resource && (std::holds_alternative<ManagedResource>(resource->location)
        || (sequence && !sequence->embedded_sha256.empty()) || (external && external->expected_sha256));
    if ((immutable || source_flag(*node, "embed_images")) && files_.size() + added.size() > 120) {
        emit notice(tr("方案存图最多支持 120 张图片。"));
        return;
    }
    if (!immutable) {
        auto next = explicit_sequence();
        auto& paths = std::get<std::vector<ResourcePath>>(next.selection);
        paths.insert(paths.end(), added.begin(), added.end());
        write_list(std::move(next));
        return;
    }
    if (!directory_) { emit notice(tr("请先保存方案，再追加内嵌图片。")); return; }
    namespace storage = infrastructure::detail;
    // The worker owns all staged files until the GUI accepts the edit. If the
    // document closes or the sequence changes, rollback also runs off the GUI.
    auto transaction = std::shared_ptr<storage::PackageAssets>(new storage::PackageAssets(model_->draft().id),
        [](storage::PackageAssets* assets) {
            QThreadPool::globalInstance()->start([owned = std::unique_ptr<storage::PackageAssets>(assets)] {});
        });
    using Prepared = Result<ImageSequenceResource>;
    const auto before = std::make_shared<const ResourceDefinition>(*resource);
    on_worker(this, [before, directory = directory_, roots = roots_, added = std::move(added), transaction]() mutable -> Prepared {
        auto paths = storage::resource_paths(directory, roots);
        if (const auto* error = std::get_if<Diagnostic>(&paths)) { return *error; }
        return storage::stage_image_append(*before, std::move(added), std::get<storage::ResourcePaths>(paths), *transaction);
    }, [this, before, transaction, generation = generation_, target = target_, directory = directory_](Prepared result) {
        if (target != target_ || directory != directory_) { return; }
        if (const auto* error = std::get_if<Diagnostic>(&result)) {
            emit notice(QString::fromStdString(error->message));
            return;
        }
        const auto* current = selected_resource();
        if (generation != generation_ || !editable_ || !current || current->id != before->id || current->location != before->location
            || source_flag(*selected_node(), "subscribe_folder")) {
            emit notice(tr("图像清单已更改或不可编辑，请重新追加图片。"));
            return;
        }
        if (write_list(std::get<ImageSequenceResource>(std::move(result)))) { transaction->confirm_publication(); }
    });
}

bool ImageSourceStrip::write_list(std::optional<ImageSequenceResource> sequence, int removed)
{
    if (!editable_ || !target_ || !scene_) { return false; }
    const auto target = *target_;
    std::optional<ResourceId> created;
    const bool edited = scene_->edit_draft(tr("编辑本地图像清单"), [&](Solution& draft) -> Result<std::monostate> {
        auto* node = edit_target(draft, target);
        if (!node) { return Diagnostic{ErrorCode::UnknownTarget, Severity::Error, {}, "The image source no longer exists."}; }
        const auto name = "图像源序列 · " + target.node.to_string();
        const auto bound = std::ranges::find_if(node->resources, [](const auto& slot) { return slot.slot.text() == "sequence"; });
        auto existing = bound == node->resources.end() ? draft.resources.end() : std::ranges::find(draft.resources, bound->resource.id, &ResourceDefinition::id);
        std::erase_if(node->resources, [](const auto& x) { return x.slot.text() == "source" || x.slot.text() == "sequence"; });
        if (existing != draft.resources.end() && (existing->kind != ResourceKind::DirectorySequence
            || existing->name != name || sequence_in_use(draft, existing->id))) {
            existing = draft.resources.end();
        }

        const auto* paths = sequence ? std::get_if<std::vector<ResourcePath>>(&sequence->selection) : nullptr;
        const auto count = sequence ? (paths ? paths->size() : files_.size()) : 0;
        if (!sequence || count != files_.size()) {
            auto checked = sequence ? checked_indices(*list_, removed) : std::vector<ConfigValue>{};
            for (std::size_t i = files_.size(); i < count; ++i) {
                checked.push_back(ConfigValue::integer(static_cast<std::int64_t>(i)));
            }
            set_source_value(*node, "selected_indices", std::get<ConfigValue>(ConfigValue::list(DataType::integer(), checked)));
            if (const auto* stored = source_value(*node, "source_names"); stored && stored->elements()) {
                auto names = *stored->elements();
                if (names.size() > files_.size()) { names.erase(names.begin() + files_.size(), names.end()); }
                if (removed >= 0 && static_cast<std::size_t>(removed) < names.size()) { names.erase(names.begin() + removed); }
                if (!sequence || names.empty()) {
                    const BindingTarget id{source_key<ParameterId>("source_names")};
                    std::erase_if(node->bindings, [&](const auto& binding) { return binding.target == id; });
                } else {
                    set_source_value(*node, "source_names", std::get<ConfigValue>(ConfigValue::list(DataType::string(), names)));
                }
            }
        }
        if (!sequence) {
            if (existing != draft.resources.end()) {
                const auto owned = created_sequences_.find(existing->id);
                if (owned != created_sequences_.end() && owned->second == target) { draft.resources.erase(existing); }
            }
            return std::monostate{};
        }
        if (existing == draft.resources.end()) {
            auto id = IdFactory::generate<ResourceId>();
            if (const auto* fail = std::get_if<Diagnostic>(&id)) { return *fail; }
            created = std::get<ResourceId>(id);
            draft.resources.push_back({*created, name, ResourceKind::DirectorySequence, std::move(*sequence)});
            existing = std::prev(draft.resources.end());
        } else { existing->location = std::move(*sequence); }
        node->resources.push_back({source_key<SchemaId>("sequence"), {existing->id, ResourceKind::DirectorySequence, {}}});
        return std::monostate{};
    });
    if (edited && created) { created_sequences_.emplace(*created, target); }
    return edited;
}

std::optional<ImageSourceStrip::PreviewRequest> ImageSourceStrip::requested_preview() const
{
    if (!requested_ || !model_ || requested_->solution != model_->draft().id || requested_->target != target_
        || requested_->generation != generation_ || requested_->row != list_->currentRow()
        || requested_->file != resolved_.value(requested_->row)) { return {}; }
    return requested_;
}

void ImageSourceStrip::invalidate_preview()
{
    cancel_preview();
    emit preview_invalidated();
}

void ImageSourceStrip::preview(int row)
{
    const auto* node = selected_node();
    if (!node || row < 0 || row >= resolved_.size()) { return; }
    const auto* value = source_value(*node, "frame_origin");
    const auto* origin = value ? value->as_point2d() : nullptr;
    if (!origin || resolved_[row].isEmpty()) {
        invalidate_preview();
        emit notice(tr("请检查图像路径和像素坐标系"));
        return;
    }
    count_->setText(tr("图像 %1/%2").arg(row + 1).arg(list_->count()));
    requested_ = PreviewRequest{model_->draft().id, *target_, generation_, ++preview_serial_, row, resolved_[row],
        source_flag(*node, "show_name", true) ? list_->item(row)->text() : QString{},
        origin->coordinate_frame, source_enum(*node, "decode_mode", "Gray8") == "Gray8"};
    emit preview_requested();
}

} // namespace visionpro::ui
