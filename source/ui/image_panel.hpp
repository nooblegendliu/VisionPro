#pragma once

#include "image_view.hpp"
#include "run_image.hpp"
#include <visionpro/workflow/model.hpp>

#include <QWidget>
#include <QImage>
#include <functional>

class QLabel;
class QHBoxLayout;
class QToolButton;
class QComboBox;
class QListView;
class QPushButton;

namespace visionpro {
namespace workflow { class NodeResult; }
namespace ui {
class SourceThumbnailDelegate;

// Run and invocation numbers change between frames. The displayed channel and its
// resolved input path (for an overlay) identify what the operator is inspecting.
struct RunImageSource {
    core::SolutionSessionId session;
    core::WorkflowId workflow;
    core::NodeId node;
    std::variant<core::OutputId, workflow::IndexSource> channel;
    bool operator==(const RunImageSource&) const = default;
};

class ImagePanel final : public QWidget {
    Q_OBJECT

public:
    explicit ImagePanel(QWidget* parent = nullptr);
    enum class Mode { Standard, Module, Configuration };
    void set_mode(Mode mode);
    void enable_narrow_preview();
    QHBoxLayout* image_controls() const noexcept { return controls_; }
    void set_navigation(int row, int count, bool locked);
    void set_input_view(const std::optional<core::ImageHandle>& input);
    void set_input_views(std::vector<std::pair<QString, core::ImageHandle>> inputs);
    std::vector<int> overlay_rows() const;
    void restore_overlay_rows(const std::vector<int>& rows);
    void append_image_layer(const QImage& image) { view_->append_image_layer(image); }

    const std::optional<core::ImageHandle>& frame() const noexcept { return frame_; }
    [[nodiscard]] core::Result<std::monostate> set_frame(const core::ImageHandle& image,
        const std::optional<RunImageSource>& source = {});
    [[nodiscard]] core::Result<std::monostate> refresh_display(const workflow::Solution& draft);
    [[nodiscard]] core::Result<std::monostate> set_region_display(const workflow::Solution& draft, bool ok,
        DisplayValueReader read);
    [[nodiscard]] core::Result<std::monostate> set_blob_display(const workflow::Solution& draft,
        const workflow::NodeResult& result, DisplayValueReader read);
    void select_blob(std::optional<workflow::ResultIdentity> identity, int row);
    void set_text_result(const std::optional<workflow::NodeResult>& result, const workflow::Solution& layout,
        DisplayValueReader read = {});
    [[nodiscard]] core::Result<std::monostate> set_overlays(const std::optional<core::RegionDefinition>& region,
        const std::optional<core::RasterMask>& mask);
    [[nodiscard]] core::Result<std::monostate> present_result(const workflow::NodeResult& image_result,
        const core::OutputId& image_output, const workflow::NodeResult* roi_result);
    [[nodiscard]] core::Result<std::monostate> present_image(const core::ImageHandle& image,
        const RunImageSource& source, const workflow::NodeResult* roi_result);
    void set_provenance(const QString& text);
    void set_image_name(const QString& name);
    void set_overlay_notice(const QString& text);
    using ThumbnailProvider = std::function<core::Result<QImage>(int)>;
    void set_sources(const QStringList& labels, int selected, ThumbnailProvider thumbnail = {});
    int selected_source() const;
    void select_source(int index);
    void set_manual_view(bool manual);
    void clear_overlays();
    [[nodiscard]] core::Result<std::monostate> append_graphic(const workflow::NodeResult& source,
        core::OutputId port, core::SchemaId item, const workflow::Solution& snapshot,
        const std::optional<core::DisplayItemStyle>& override_style = {}, const DisplayValueReader& read = {});
    void clear_frame(bool retain_view = false);
    void reset_view_source() { source_.reset(); }

signals:
    void frame_changed();
    void source_changed();
    void layers_changed();
    void follow_requested();
    void previous_requested();
    void next_requested();

private:
    bool eventFilter(QObject*, QEvent*) override;
    void position_overlays();
    QLabel* zoom_caption(ImageView* view, const char* name);
    void refresh_zoom_labels();
    void update_input_view();
    ImageView* active_view() const;
    Mode mode_{Mode::Standard};
    QHBoxLayout* controls_{};
    QWidget* screens_{};
    QToolButton* previous_{};
    QToolButton* next_{};
    ImageView* input_view_{};
    QLabel* input_zoom_level_{};
    QLabel* zoom_level_{};
    QComboBox* input_sources_{};
    std::vector<std::pair<QString, core::ImageHandle>> inputs_;
    QToolButton* dual_{};
    QToolButton* cross_{};
    void update_text_display(const workflow::Solution& layout);
    ImageView* view_;
    QLabel* image_info_;
    QLabel* provenance_;
    QLabel* image_name_{};
    QString overlay_notice_;
    QLabel* pixel_info_;
    QComboBox* sources_;
    QListView* thumbnails_;
    SourceThumbnailDelegate* thumbnail_delegate_;
    QPushButton* follow_;
    QToolButton* roi_toggle_;
    struct RegionPresentation { bool ok; DisplayValueReader read; };
    std::optional<RegionPresentation> region_presentation_;
    struct TextPresentation {
        workflow::NodeTarget target;
        bool ok;
        std::optional<QString> formatted;
        DisplayValueReader read;
    };
    std::optional<TextPresentation> text_presentation_;
    std::optional<workflow::NodeResult> blob_result_;
    std::optional<workflow::ResultIdentity> selected_blob_result_;
    int selected_blob_row_{-1};
    std::optional<core::ImageHandle> frame_;
    std::optional<RunImageSource> source_;
};

} // namespace ui
} // namespace visionpro
