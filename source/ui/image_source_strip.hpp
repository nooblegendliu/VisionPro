#pragma once

#include <visionpro/infrastructure/file_resources.hpp>
#include <visionpro/workflow/model.hpp>
#include <visionpro/workflow/run.hpp>
#include <QPersistentModelIndex>
#include <QWidget>
#include <QPointer>
#include <functional>
#include <map>

class QCheckBox;
class QComboBox;
class QFileSystemWatcher;
class QLabel;
class QListWidget;
class QPushButton;
class QToolButton;

namespace visionpro::ui {

class ControlGraphModel;
class ControlScene;

class ImageSourceStrip final : public QWidget {
    Q_OBJECT
public:
    explicit ImageSourceStrip(QWidget* parent = nullptr);
    void set_selection(ControlGraphModel* model, ControlScene* scene, std::optional<workflow::NodeTarget> target,
        const std::optional<std::filesystem::path>& directory,
        std::span<const infrastructure::NamedResourceRoot> roots, bool editable,
        const std::optional<workflow::OutputReference>& displayed = {});
    void add_files(const QStringList& files);
    std::function<std::optional<QString>(const workflow::GlobalReference&)> read_folder_variable;
    void refresh_bound_folder();
    void set_preview_locked(bool locked);
    void follow_result_file(const workflow::NodeTarget& producer, const QString& path, std::optional<std::size_t> index = {});
    std::function<void(workflow::NodeTarget, int, std::optional<core::ResourceId>)> image_removed;
    void step_preview(int offset);
    struct PreviewRequest {
        core::SolutionId solution;
        workflow::NodeTarget target;
        std::uint64_t generation;
        std::uint64_t serial;
        int row;
        QString file;
        QString name;
        std::optional<core::ResourceId> resource;
        bool operator==(const PreviewRequest&) const = default;
    };
    std::optional<PreviewRequest> requested_preview() const;
    void cancel_preview() { requested_.reset(); }
    void invalidate_preview();

signals:
    void navigation_changed(int row, int count, bool locked);
    void preview_requested();
    void preview_invalidated();
    void notice(const QString& message);

private:
    const workflow::Node* selected_node() const;
    const core::ResourceDefinition* selected_resource() const;
    void load_entries(bool force = false);
    void set_paths(std::vector<core::ResourcePath> paths, QStringList resolved, bool force = false);
    void load_thumbnails(std::uint64_t generation, int start);
    QString last_directory() const;
    bool eventFilter(QObject* object, QEvent* event) override;
    void show_file_menu(QPersistentModelIndex index, QPoint position);
    void remove_entry(int index);
    core::ImageSequenceResource explicit_sequence() const;
    bool write_list(std::optional<core::ImageSequenceResource> sequence, int removed = -1,
        const QStringList& additions = {});
    void set_parameter(std::string_view name, core::ConfigValue value);
    void preview(int row);
    void update_navigation();
    void update_checks();

    QPointer<ControlGraphModel> model_;
    QPointer<ControlScene> scene_;
    std::map<core::ResourceId, workflow::NodeTarget> created_sequences_;
    std::optional<workflow::NodeTarget> consumer_;
    std::optional<workflow::NodeTarget> target_; // The local source, possibly upstream from the selected module.
    std::optional<PreviewRequest> requested_;
    std::optional<std::filesystem::path> directory_;
    std::vector<infrastructure::NamedResourceRoot> roots_;
    std::vector<core::ResourcePath> files_;
    QStringList resolved_;
    QString watched_path_;
    QString directory_pattern_;
    bool directory_descending_{};
    std::uint64_t generation_{};
    std::uint64_t preview_serial_{};
    bool editable_{};
    bool preview_locked_{};
    bool watching_{};
    QFileSystemWatcher* watcher_;
    QListWidget* list_;
    QCheckBox* next_;
    QComboBox* range_;
    QLabel* count_;
    QPushButton* add_;
    QPushButton* folder_;
    QToolButton* first_;
    QPushButton* clear_;
    int pressed_row_{-1};
    bool pressed_remove_{};
    QPersistentModelIndex pressed_thumbnail_;
};

} // namespace visionpro::ui
