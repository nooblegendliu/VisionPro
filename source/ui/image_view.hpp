#pragma once
#include "blob_graphics.hpp"

#include <visionpro/core/geometry.hpp>
#include <visionpro/core/value.hpp>
#include <visionpro/workflow/model.hpp>

#include <QGraphicsView>
#include <QImage>
#include <QPixmap>
#include <QPointer>

#include <array>
#include <cstdint>

class QGraphicsPathItem;
class QGraphicsPixmapItem;
class QGraphicsRectItem;
class QGraphicsSimpleTextItem;
class QLabel;
class QMenu;

namespace visionpro::ui {

struct BlobAnnotation {
    core::AxisAlignedRect bounds;
    core::Point2D centroid;
    std::int64_t area_pixels;
};

struct ImagePixel {
    std::size_t x;
    std::size_t y;
    std::size_t root_x;
    std::size_t root_y;
    core::ChannelOrder order;
    std::array<std::uint8_t, 3> samples;
};

// Copies each visible row into Qt-owned storage in source channel order.
[[nodiscard]] core::Result<QImage> to_display_image(const core::ImageHandle& image);
[[nodiscard]] QColor overlay_color(const core::DisplayItemStyle& style, const char* fallback, bool ok);

class ImageView final : public QGraphicsView {
    Q_OBJECT

public:
    enum class DrawingMode { Off, Rectangle, Vertex };
    enum class BlobMarker { Bounds, Centroids };
    explicit ImageView(QWidget* parent = nullptr);
    void enable_image_readout();
    void configure_crosshairs();
    void append_image_layer(const QImage& image);

    [[nodiscard]] core::Result<std::monostate> set_image(const core::ImageHandle& image, bool same_source = false);
    [[nodiscard]] core::Result<std::monostate> set_overlays(
        const std::optional<core::RegionDefinition>& effective_region,
        const std::optional<core::RasterMask>& member_mask,
        bool append = false, const core::DisplayItemStyle& style = {}, bool ok = true);
    [[nodiscard]] core::Result<std::monostate> append_blob_annotations(
        std::span<const BlobAnnotation> blobs, BlobMarker marker, const core::DisplayItemStyle& style, bool ok);
    [[nodiscard]] core::Result<std::monostate> append_geometry(const core::DataValue& value, const core::DisplayItemStyle& style, bool ok);
    void set_roi_visible(bool visible);
    BlobGraphics& blob_graphics() { return blob_graphics_; }
    core::Result<std::monostate> append_blob_layer(const workflow::NodeResult& result, std::string_view layer,
        const core::DisplayItemStyle& style);
    void clear_blob_layers();
    core::Result<std::monostate> set_shields(std::span<const core::RegionSource> shields);
    [[nodiscard]] core::Result<std::monostate> set_region_display(const module_display::RegionOverlay& display, bool ok,
        std::optional<QPointF> caption_position = {});
    void set_text_display(const workflow::TextDisplayItem* display, std::optional<bool> ok, const QString& text = {}, QPointF position = {});
    void append_text(const QString& text, const workflow::TextDisplayItem& display, bool ok, QPointF position);
    void clear_image(bool retain_view = false);
    void clear_overlays();
    void fit_image();
    void zoom_by(double factor);
    void actual_size();
    void set_drawing_mode(DrawingMode mode);
    void set_editable_rectangle(std::optional<core::RotatedRect> rectangle);
    [[nodiscard]] QMenu* make_image_menu();
    [[nodiscard]] quint64 image_revision() const noexcept { return image_revision_; }
    [[nodiscard]] bool dragging() const noexcept { return drag_ != Drag::None; }
    [[nodiscard]] bool hits_region(const core::RegionSource& source, const QPoint& viewport_position) const;

    // Scene coordinates coincide with local Pixel coordinates. Integer positions are pixel centers.
    [[nodiscard]] std::optional<QPointF> image_coordinates(const QPoint& viewport_position) const;
    [[nodiscard]] std::optional<ImagePixel> pixel_at(const QPoint& viewport_position) const;

signals:
    void pixel_changed(const QString& pixel);
    void zoom_changed(double ratio);
    void rectangle_drawn(const QRectF& rectangle);
    void rectangle_edited(const core::RotatedRect& rectangle);
    void vertex_picked(const QPointF& position);
    void crosshair_changed(int index);

protected:
    void drawBackground(QPainter* painter, const QRectF& rect) override;
    void drawForeground(QPainter* painter, const QRectF& rect) override;
    void mousePressEvent(QMouseEvent* event) override;
    void mouseMoveEvent(QMouseEvent* event) override;
    void mouseReleaseEvent(QMouseEvent* event) override;
    void wheelEvent(QWheelEvent* event) override;
    void keyPressEvent(QKeyEvent* event) override;
    void resizeEvent(QResizeEvent* event) override;
    bool viewportEvent(QEvent* event) override;

private:
    enum class Drag { None, Pan, Rectangle, EditRectangle, Crosshair };
    struct Crosshair {
        QColor color;
        QPointF center{-1,-1};
        int width{1};
        bool enabled{};
        bool locked{};
    };
    std::array<Crosshair,2> crosshairs_{{{QColor(255,128,32)}, {QColor(231,219,28)}}};
    int moving_crosshair_{};
    std::vector<QGraphicsPixmapItem*> image_layers_;
    enum class RectangleAction { Move, Resize, Rotate };
    struct RectangleGesture {
        core::RotatedRect original;
        QPointF start;
        RectangleAction action;
        QPoint axis;
    };
    bool begin_rectangle_edit(const QPoint& position);
    void move_rectangle_handle(const QPoint& position);

    [[nodiscard]] QRectF image_bounds() const;
    [[nodiscard]] QPointF rectangle_point(const QPoint& viewport_position) const;
    void append_path(const QPainterPath& path, const core::DisplayItemStyle& style, bool ok);
    void update_pixel(const QPoint& viewport_position);
    [[nodiscard]] std::optional<ImagePixel> read_pixel(const QPoint& local) const;
    void describe_pixel(const std::optional<ImagePixel>& pixel);
    void update_readout(const std::optional<ImagePixel>& pixel);
    void style_caption(QGraphicsSimpleTextItem& label, const workflow::TextDisplayItem& display, bool ok,
        const QString& text, QPointF position);
    void zoom_at(double scale, const QPoint& viewport_position);
    void finish_gesture();
    void update_cursor();
    void dismiss_image_menu();

    QPointer<QMenu> image_menu_;
    quint64 image_revision_{};
    std::optional<core::ImageHandle> image_;
    QLabel* readout_{};
    QPixmap checkerboard_;
    struct ViewGeometry {
        std::size_t width, height, origin_x, origin_y;
        core::CoordinateSystemId local, root;
        bool operator==(const ViewGeometry&) const = default;
    };
    std::optional<ViewGeometry> geometry_;
    QGraphicsPixmapItem* image_item_;
    QGraphicsPixmapItem* mask_item_;
    std::vector<QGraphicsPixmapItem*> extra_masks_;
    std::vector<QGraphicsPathItem*> extra_paths_;
    QGraphicsRectItem* upstream_blobs_;
    QGraphicsRectItem* own_blobs_;
    QGraphicsPathItem* inclusion_item_;
    QGraphicsPathItem* exclusions_item_;
    QGraphicsRectItem* drawing_item_;
    QGraphicsSimpleTextItem* caption_item_;
    QGraphicsSimpleTextItem* text_caption_{};
    std::vector<QGraphicsSimpleTextItem*> extra_captions_;
    std::optional<core::RasterMask> displayed_mask_;
    module_display::RegionOverlay display_{module_display::region_overlay()};
    bool roi_visible_{true};
    bool display_ok_{true};
    BlobGraphics blob_graphics_;
    std::vector<BlobGraphics> extra_blobs_;
    bool fit_on_resize_{true};
    double fitted_scale_{1};
    std::optional<QPoint> sampled_pixel_;
    bool keyboard_sample_{false};
    DrawingMode drawing_mode_{DrawingMode::Off};
    Drag drag_{Drag::None};
    Qt::MouseButton drag_button_{Qt::NoButton};
    QPoint pan_position_;
    QPointF rectangle_start_;
    std::optional<core::RotatedRect> editable_rectangle_;
    std::optional<RectangleGesture> rectangle_gesture_;
};

} // namespace visionpro::ui
