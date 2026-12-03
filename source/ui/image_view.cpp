#include "image_view.hpp"

#include <QEvent>
#include <QGraphicsPathItem>
#include <QGraphicsPixmapItem>
#include <QGraphicsRectItem>
#include <QGraphicsSimpleTextItem>
#include <QGraphicsScene>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QPainter>
#include <QScrollBar>
#include <QStyleOptionGraphicsItem>
#include <QWheelEvent>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <functional>
#include <limits>
#include <numbers>

namespace visionpro::ui {
namespace {

using namespace core;

constexpr PixelFormat mono8{PixelDepth::UInt8, ChannelOrder::Mono};
constexpr PixelFormat bgr8{PixelDepth::UInt8, ChannelOrder::BGR};
constexpr double pixel_edge = -0.5;

// One scene item per layer keeps text above Blob geometry even for large result sets.
class BlobLayerItem final : public QGraphicsRectItem {
public:
    explicit BlobLayerItem(std::function<void(QPainter&, const QRectF&)> draw) : draw_(std::move(draw))
    {
        setFlag(ItemUsesExtendedStyleOption);
        setAcceptedMouseButtons(Qt::NoButton);
        setPen(Qt::NoPen);
    }
    void paint(QPainter* painter, const QStyleOptionGraphicsItem* options, QWidget*) override
    {
        draw_(*painter, options->exposedRect);
    }
private:
    std::function<void(QPainter&, const QRectF&)> draw_;
};

Diagnostic error(ErrorCode code, std::string message)
{
    return {code, Severity::Error, {}, std::move(message)};
}

Result<QImage> copy_rows(const ImageHandle& image, QImage::Format format)
{
    if (image.width() > static_cast<std::size_t>((std::numeric_limits<int>::max)())
        || image.height() > static_cast<std::size_t>((std::numeric_limits<int>::max)())) {
        return error(ErrorCode::SizeOverflow, "Image dimensions exceed the Qt display range.");
    }
    QImage copy(static_cast<int>(image.width()), static_cast<int>(image.height()), format);
    if (copy.isNull()) {
        return error(ErrorCode::InvalidImage, "Qt could not allocate the display image.");
    }
    const auto stride = static_cast<std::size_t>(copy.bytesPerLine());
    for (int y = 0; y < copy.height(); ++y) {
        const auto row = image.row(static_cast<std::size_t>(y));
        if (const auto* invalid = std::get_if<Diagnostic>(&row)) { return *invalid; }
        const auto pixels = std::get<std::span<const std::byte>>(row);
        auto* destination = copy.scanLine(y);
        std::memcpy(destination, pixels.data(), pixels.size_bytes());
        std::memset(destination + pixels.size_bytes(), 0, stride - pixels.size_bytes());
    }
    return copy;
}

Result<QPixmap> mask_pixmap(const RasterMask& mask, const ImageHandle& image, QRgb member_color)
{
    const auto checked = validate_raster_mask(mask, image);
    if (const auto* invalid = std::get_if<Diagnostic>(&checked)) { return *invalid; }
    if (mask.mapping.transform) {
        return error(ErrorCode::InvalidMask, "Display requires an evaluated member mask in the current image's local Pixel coordinates.");
    }
    if (mask.pixels.format() != mono8) {
        return error(ErrorCode::UnsupportedPixelFormat, "The display member mask must use UInt8 Mono pixels.");
    }
    auto copied = copy_rows(mask.pixels, QImage::Format_Indexed8);
    if (const auto* invalid = std::get_if<Diagnostic>(&copied)) { return *invalid; }
    auto& indexed = std::get<QImage>(copied);
    QList<QRgb> palette(256, qRgba(0, 0, 0, 0));
    for (int i = 0; i < palette.size(); ++i) {
        const bool member = mask.valid_pixels.mode == MaskValueMode::NonZero
            ? i != 0 : i >= mask.valid_pixels.threshold;
        if (member) { palette[i] = member_color; }
    }
    indexed.setColorTable(palette);
    auto pixmap = QPixmap::fromImage(std::move(indexed));
    if (pixmap.isNull()) {
        return error(ErrorCode::InvalidMask, "Qt could not create the display member mask.");
    }
    return pixmap;
}

QRectF circle_bounds(double x, double y, double radius)
{
    return {x - radius, y - radius, 2 * radius, 2 * radius};
}

constexpr std::array<QPoint, 8> resize_axes{QPoint{-1,-1}, {0,-1}, {1,-1}, {1,0}, {1,1}, {0,1}, {-1,1}, {-1,0}};
constexpr double rotation_handle_offset = 22; // Viewport pixels, independent of zoom.

QTransform rectangle_pose(const RotatedRect& box)
{
    QTransform pose;
    pose.translate(box.center_x, box.center_y);
    return pose.rotateRadians(box.angle_radians);
}

QPointF handle_position(const RotatedRect& box, const QPoint& axis)
{
    return {axis.x() * box.width / 2, axis.y() * box.height / 2};
}

void add_ring(QPainterPath& path, double x, double y, double outer, double inner)
{
    path.addEllipse(circle_bounds(x, y, outer));
    if (inner > 0) { path.addEllipse(circle_bounds(x, y, inner)); }
}

Result<QPainterPath> outline(const RegionSource& source, const ImageHandle& image)
{
    const auto* primitive = std::get_if<RegionPrimitive>(&source);
    if (!primitive) {
        return error(ErrorCode::MissingRequiredValue, "The inherited region must be resolved before it can be displayed.");
    }
    if (primitive->transform
        && ((primitive->transform->model != TransformModel::Similarity && primitive->transform->model != TransformModel::Affine)
            || primitive->transform->valid_domain || primitive->transform->calibration)) {
        return error(ErrorCode::UnsupportedConversion, "Display requires an unbounded Similarity or Affine region correction.");
    }
    const auto& geometry = primitive->geometry;
    QPainterPath path;
    if (std::holds_alternative<EmptyRegionShape>(geometry) || std::holds_alternative<MaskConfig>(geometry)) {
        // Raster masks have no independent vector outline. Their membership is drawn separately.
        return QPainterPath{};
    }
    if (std::holds_alternative<FullImageRegion>(geometry)) {
        path.addRect(0, 0, static_cast<double>(image.width()), static_cast<double>(image.height()));
    } else if (const auto* aligned = std::get_if<AxisAlignedRect>(&geometry)) {
        path.addRect(aligned->x, aligned->y, aligned->width, aligned->height);
    } else if (const auto* rotated = std::get_if<RotatedRect>(&geometry)) {
        path.addRect(-rotated->width / 2, -rotated->height / 2, rotated->width, rotated->height);
        QTransform pose;
        pose.translate(rotated->center_x, rotated->center_y);
        pose.rotateRadians(rotated->angle_radians);
        path = pose.map(path);
    } else if (const auto* circle = std::get_if<CircleRegion>(&geometry)) {
        path.addEllipse(circle_bounds(circle->center_x, circle->center_y, circle->radius));
    } else if (const auto* ring = std::get_if<RingRegion>(&geometry)) {
        add_ring(path, ring->center_x, ring->center_y, ring->outer_radius, ring->inner_radius);
    } else if (const auto* sector = std::get_if<SectorRingRegion>(&geometry)) {
        const auto x = sector->center_x, y = sector->center_y;
        if (std::abs(sector->sweep_radians) == 2 * std::numbers::pi) {
            add_ring(path, x, y, sector->outer_radius, sector->inner_radius);
        } else {
            // Qt arc angles run towards -y. ROI angles run towards +y.
            constexpr auto degrees = -180.0 / std::numbers::pi;
            const auto angle = sector->start_radians;
            const auto start = std::atan2(std::sin(angle), std::cos(angle)) * degrees;
            const auto sweep = sector->sweep_radians * degrees;
            const auto outer = circle_bounds(x, y, sector->outer_radius);
            path.arcMoveTo(outer, start);
            path.arcTo(outer, start, sweep);
            if (sector->inner_radius > 0) {
                path.arcTo(circle_bounds(x, y, sector->inner_radius), start + sweep, -sweep);
            } else { path.lineTo(x, y); }
            path.closeSubpath();
        }
    } else if (const auto* polygon = std::get_if<PolygonRegion>(&geometry)) {
        const auto& first = polygon->vertices.front();
        path.moveTo(first.x, first.y);
        for (const auto& vertex : std::span(polygon->vertices).subspan(1)) { path.lineTo(vertex.x, vertex.y); }
        path.closeSubpath();
    } else {
        return error(ErrorCode::UnsupportedRegion, "This region shape has no display adapter.");
    }
    if (primitive->transform) {
        const auto& m = primitive->transform->matrix;
        path = QTransform(m[0], m[3], m[1], m[4], m[2], m[5]).map(path);
    }
    return path;
}

QPen overlay_pen(const QColor& color, double width, Qt::PenStyle style = Qt::SolidLine)
{
    QPen pen(color, width, style);
    pen.setCosmetic(true);
    return pen;
}

Result<std::monostate> validate_blob(const ImageHandle& image, const BlobAnnotation& blob)
{
    const auto& center = blob.centroid;
    if (center.coordinate_frame != image.coordinate_frame() || center.unit != MeasurementUnit::Pixel) {
        return error(ErrorCode::CoordinateMismatch, "Blob geometry must use the current image's local Pixel coordinates.");
    }
    const auto checked = validate_point(center);
    if (const auto* invalid = std::get_if<Diagnostic>(&checked)) { return *invalid; }
    const auto& b = blob.bounds;
    if (!std::isfinite(b.x) || !std::isfinite(b.y) || !std::isfinite(b.width) || !std::isfinite(b.height)
        || b.x < 0 || b.y < 0 || b.width < 1 || b.height < 1
        || b.x + b.width > static_cast<double>(image.width()) || b.y + b.height > static_cast<double>(image.height())
        || center.x < b.x || center.y < b.y || center.x > b.x + b.width - 1 || center.y > b.y + b.height - 1
        || blob.area_pixels <= 0 || static_cast<double>(blob.area_pixels) > b.width * b.height) {
        return error(ErrorCode::InvalidGeometry, "Blob bounds, centroid, or area do not match the image pixel extent.");
    }
    return std::monostate{};
}

} // namespace

QColor overlay_color(const core::DisplayItemStyle& style, const char* fallback, bool ok)
{
    const auto& status = ok ? style.ok_color : style.ng_color;
    const auto& color = status.empty() ? style.color : status;
    return QColor(color.empty() ? QString::fromLatin1(fallback) : QString::fromStdString(color));
}

core::Result<QImage> to_display_image(const core::ImageHandle& image)
{
    if (image.format() == mono8) { return copy_rows(image, QImage::Format_Grayscale8); }
    if (image.format() == bgr8) { return copy_rows(image, QImage::Format_BGR888); }
    if (image.format() == PixelFormat{PixelDepth::UInt8, ChannelOrder::RGB}) { return copy_rows(image, QImage::Format_RGB888); }
    return error(ErrorCode::UnsupportedPixelFormat, "Display supports UInt8 Mono, BGR and RGB images.");
}

ImageView::ImageView(QWidget* parent)
    : QGraphicsView(parent)
{
    auto* display_scene = new QGraphicsScene(this);
    setScene(display_scene);
    setBackgroundBrush(QColor(25, 29, 36));
    setRenderHint(QPainter::Antialiasing);
    setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    setTransformationAnchor(QGraphicsView::NoAnchor);
    setResizeAnchor(QGraphicsView::AnchorViewCenter);
    setFocusPolicy(Qt::StrongFocus);
    viewport()->setMouseTracking(true);

    image_item_ = display_scene->addPixmap({});
    upstream_blobs_ = new BlobLayerItem([this](QPainter& painter, const QRectF& rect) {
        for (const auto& overlay : extra_blobs_) { overlay.draw(painter, rect, {}); }
    });
    own_blobs_ = new BlobLayerItem([this](QPainter& painter, const QRectF& rect) {
        blob_graphics_.draw(painter, rect, palette().color(QPalette::Highlight));
    });
    for (auto* layer : {upstream_blobs_, own_blobs_}) { display_scene->addItem(layer); }
    upstream_blobs_->setZValue(0.75);
    own_blobs_->setZValue(3.5);
    mask_item_ = display_scene->addPixmap({});
    image_item_->setOffset(pixel_edge, pixel_edge);
    mask_item_->setOffset(pixel_edge, pixel_edge);
    mask_item_->setZValue(1);
    inclusion_item_ = display_scene->addPath({}, overlay_pen(QColor(255, 209, 85), 2));
    inclusion_item_->setZValue(2);
    exclusions_item_ = display_scene->addPath({}, overlay_pen(QColor(251, 124, 135), 2, Qt::DashLine));
    exclusions_item_->setZValue(3);
    blob_bounds_item_ = display_scene->addPath({}, overlay_pen(QColor(123, 194, 255), 1.5));
    blob_bounds_item_->setZValue(4);
    drawing_item_ = display_scene->addRect({}, overlay_pen(QColor(245, 247, 251), 1, Qt::DashLine));
    drawing_item_->setZValue(5);
    drawing_item_->hide();
    caption_item_ = display_scene->addSimpleText({});
    caption_item_->setZValue(4);
}

core::Result<std::monostate> ImageView::set_image(const core::ImageHandle& image, const QList<QRgb>& palette, bool same_source)
{
    if (!palette.empty() && (image.format() != mono8 || palette.size() != 256)) {
        return error(ErrorCode::InvalidImage, "Class display requires Mono8 labels and a 256-color palette.");
    }
    auto displayed = palette.empty() ? to_display_image(image) : copy_rows(image, QImage::Format_Indexed8);
    if (const auto* invalid = std::get_if<Diagnostic>(&displayed)) { return *invalid; }
    auto pixels = std::get<QImage>(std::move(displayed));
    if (!palette.empty()) { pixels.setColorTable(palette); }
    auto pixmap = palette.empty() ? QPixmap::fromImage(std::move(pixels)) : QPixmap::fromImage(pixels);
    if (pixmap.isNull()) {
        return error(ErrorCode::InvalidImage, "Qt could not create the display pixmap.");
    }
    const ViewGeometry geometry{image.width(), image.height(), image.origin_x(), image.origin_y(),
        image.coordinate_frame(), image.root_frame()};
    const bool same_view = same_source && geometry_ == geometry;
    geometry_ = geometry;
    editable_rectangle_.reset();
    rectangle_gesture_.reset();
    image_ = image;
    labels_ = palette.empty() ? QImage{} : std::move(pixels);
    image_item_->setPixmap(pixmap);
    upstream_blobs_->setRect(image_bounds());
    own_blobs_->setRect(image_bounds());
    clear_overlays();
    finish_gesture();
    if (!same_view || fit_on_resize_) {
        setSceneRect(image_bounds());
        fit_image();
    }
    if (!same_view) {
        sampled_pixel_.reset();
        keyboard_sample_ = false;
    }
    describe_pixel(sampled_pixel_ ? read_pixel(*sampled_pixel_) : std::nullopt);
    return std::monostate{};
}

core::Result<std::monostate> ImageView::recolor_labels(const QList<QRgb>& palette)
{
    if (labels_.isNull() || palette.size() != 256) { return error(ErrorCode::InvalidImage, "No class raster is displayed."); }
    labels_.setColorTable(palette);
    const auto pixmap = QPixmap::fromImage(labels_);
    if (pixmap.isNull()) { return error(ErrorCode::InvalidImage, "Qt could not recolor the class raster."); }
    image_item_->setPixmap(pixmap);
    return std::monostate{};
}

void ImageView::set_roi_visible(bool visible)
{
    roi_visible_ = visible;
    inclusion_item_->setVisible(visible && display_.detection.visible);
    exclusions_item_->setVisible(visible && display_.shields.visible);
    mask_item_->setVisible(visible && display_.mask.visible);
}

core::Result<std::monostate> ImageView::set_threshold_display(const workflow::ThresholdDisplay& display, bool ok,
    std::optional<QPointF> caption_position)
{
    const auto mask_color = overlay_color(display.mask.style, "#10D3A6", ok);
    if (image_ && displayed_mask_ && mask_color != overlay_color(display_.mask.style, "#10D3A6", display_ok_)) {
        auto pixmap = mask_pixmap(*displayed_mask_, *image_, mask_color.rgb());
        if (auto* failure = std::get_if<Diagnostic>(&pixmap)) { return *failure; }
        mask_item_->setPixmap(std::get<QPixmap>(std::move(pixmap)));
    }
    display_ = display;
    display_ok_ = ok;
    const auto outline_style = [&](QGraphicsPathItem* item, const DisplayItemStyle& style, const char* fallback, Qt::PenStyle line) {
        item->setPen(overlay_pen(overlay_color(style, fallback, ok), style.thickness, line));
        item->setOpacity(style.opacity / 100.0);
    };
    outline_style(inclusion_item_, display.detection.style, "#FFD155", Qt::SolidLine);
    outline_style(exclusions_item_, display.shields.style, "#FB7C87", Qt::DashLine);
    mask_item_->setOpacity(display.mask.style.opacity / 100.0);
    caption_item_->setText(QString::fromStdString(display.caption));
    caption_item_->setVisible(caption_position.has_value() && display.text.visible && !display.caption.empty());
    caption_item_->setBrush(overlay_color(display.text.style, "#FFFFFF", ok));
    caption_item_->setOpacity(display.text.style.opacity / 100.0);
    auto font = this->font();
    font.setPixelSize(display.font_size);
    caption_item_->setFont(font);
    if (caption_position) { caption_item_->setPos(*caption_position + QPointF(pixel_edge, pixel_edge)); }
    set_roi_visible(roi_visible_);
    return std::monostate{};
}

void ImageView::set_condition_display(const workflow::ConditionDisplay& display, std::optional<bool> ok, const QString& text, QPointF position)
{
    if (!image_ || !display.text.visible || !ok.has_value()) {
        delete condition_caption_;
        condition_caption_ = nullptr;
        return;
    }
    if (!condition_caption_) {
        condition_caption_ = scene()->addSimpleText({});
        condition_caption_->setZValue(5);
    }
    style_condition_caption(*condition_caption_, display, *ok, text, position);
}

void ImageView::append_text(const QString& text, const workflow::ConditionDisplay& display, bool ok, QPointF position)
{
    if (!image_ || !display.text.visible) { return; }
    auto* label = scene()->addSimpleText({});
    extra_captions_.push_back(label);
    label->setZValue(5);
    style_condition_caption(*label, display, ok, text, position);
}

void ImageView::style_condition_caption(QGraphicsSimpleTextItem& label, const workflow::ConditionDisplay& display, bool ok,
    const QString& text, QPointF position)
{
    label.setText(text);
    label.setBrush(overlay_color(display.text.style, "#FFFFFF", ok));
    label.setOpacity(display.text.style.opacity / 100.0);
    auto font = this->font();
    font.setPixelSize(display.font_size);
    label.setFont(font);
    label.setPos(position + QPointF(pixel_edge, pixel_edge));
}

core::Result<std::monostate> ImageView::set_overlays(
    const std::optional<core::RegionDefinition>& effective_region,
    const std::optional<core::RasterMask>& member_mask,
    std::span<const BlobAnnotation> blobs, bool append, bool bounds, bool centers, const DisplayItemStyle& style, bool ok)
{
    if (!image_) {
        if (!effective_region && !member_mask && blobs.empty()) { return std::monostate{}; }
        return error(ErrorCode::MissingRequiredValue, "Display an image before setting overlays.");
    }

    QPainterPath inclusion;
    QPainterPath exclusions;
    if (effective_region) {
        const auto& region = *effective_region;
        if (region.coordinate_frame != image_->coordinate_frame() || region.unit != MeasurementUnit::Pixel) {
            auto invalid = error(ErrorCode::CoordinateMismatch, "The effective region must use the current image's local Pixel coordinates.");
            invalid.location.region = region.id;
            return invalid;
        }
        const auto checked = validate_region(region);
        if (const auto* invalid = std::get_if<Diagnostic>(&checked)) { return *invalid; }
        auto source_outline = outline(region.source, *image_);
        if (auto* invalid = std::get_if<Diagnostic>(&source_outline)) {
            invalid->location.region = region.id;
            return *invalid;
        }
        inclusion = std::get<QPainterPath>(std::move(source_outline));
        for (const auto& exclusion : region.exclusions) {
            auto path = outline(exclusion, *image_);
            if (auto* invalid = std::get_if<Diagnostic>(&path)) {
                invalid->location.region = region.id;
                return *invalid;
            }
            exclusions.addPath(std::get<QPainterPath>(path));
        }
    }

    QPainterPath blob_bounds;
    QPolygonF centroids;
    if (blobs.size() > static_cast<std::size_t>((std::numeric_limits<int>::max)())) {
        return error(ErrorCode::SizeOverflow, "Blob count exceeds the Qt display range.");
    }
    centroids.reserve(static_cast<qsizetype>(blobs.size()));
    for (const auto& blob : blobs) {
        const auto checked = validate_blob(*image_, blob);
        if (const auto* invalid = std::get_if<Diagnostic>(&checked)) { return *invalid; }
        const auto& b = blob.bounds;
        // Blob origins are pixel indices. The outline encloses the entire pixel footprint.
        if (bounds) { blob_bounds.addRect(b.x + pixel_edge, b.y + pixel_edge, b.width, b.height); }
        if (centers) { centroids.append({blob.centroid.x, blob.centroid.y}); }
    }

    QPixmap mask;
    if (member_mask) {
        const auto color = append ? overlay_color(style, "#10D3A6", ok).rgb() : overlay_color(display_.mask.style, "#10D3A6", display_ok_).rgb();
        auto converted = mask_pixmap(*member_mask, *image_, color);
        if (const auto* invalid = std::get_if<Diagnostic>(&converted)) { return *invalid; }
        mask = std::get<QPixmap>(std::move(converted));
    }
    if (append) {
        inclusion.addPath(exclusions);
        inclusion.addPath(blob_bounds);
        for (auto center : centroids) {
            inclusion.moveTo(center - QPointF(2, 0)); inclusion.lineTo(center + QPointF(2, 0));
            inclusion.moveTo(center - QPointF(0, 2)); inclusion.lineTo(center + QPointF(0, 2));
        }
        append_path(inclusion, style, ok);
        if (!mask.isNull()) {
            auto* layer = scene()->addPixmap(mask);
            layer->setOffset(pixel_edge,pixel_edge);
            layer->setZValue(mask_item_->zValue());
            layer->stackBefore(mask_item_);
            layer->setOpacity(style.opacity / 100.0);
            extra_masks_.push_back(layer);
        }
        return std::monostate{};
    } else {
        qDeleteAll(extra_masks_);
        extra_masks_.clear();
        mask_item_->setPixmap(mask);
        displayed_mask_ = member_mask;
    }
    inclusion_item_->setPath(inclusion);
    exclusions_item_->setPath(exclusions);
    blob_bounds_item_->setPath(blob_bounds);
    blob_centroids_ = std::move(centroids);
    viewport()->update();
    return std::monostate{};
}

void ImageView::append_path(const QPainterPath& path, const DisplayItemStyle& style, bool ok)
{
    if (path.isEmpty()) { return; }
    auto* layer = scene()->addPath(path, overlay_pen(overlay_color(style, "#7BC2FF", ok), style.thickness));
    layer->setZValue(0.5);
    layer->setOpacity(style.opacity / 100.0);
    extra_paths_.push_back(layer);
}

core::Result<std::monostate> ImageView::append_geometry(const DataValue& value, const DisplayItemStyle& style, bool ok)
{
    if (!image_) { return error(ErrorCode::InvalidImage,"Select an image before adding geometry."); }
    const auto local = [&](const Point2D& p) -> std::optional<QPointF> {
        if (p.unit != MeasurementUnit::Pixel) { return {}; }
        if (p.coordinate_frame == image_->coordinate_frame()) { return QPointF(p.x,p.y); }
        if (p.coordinate_frame == image_->root_frame()) { return QPointF(p.x-image_->origin_x(),p.y-image_->origin_y()); }
        return {};
    };
    QPainterPath outline;
    if (const auto* p = value.as_point2d()) {
        if (auto xy = local(*p)) {
            outline.moveTo(*xy - QPointF(2, 0)); outline.lineTo(*xy + QPointF(2, 0));
            outline.moveTo(*xy - QPointF(0, 2)); outline.lineTo(*xy + QPointF(0, 2));
        }
    } else if (const auto* line = value.as_line2d()) {
        const auto a = local(line->start), b = local(line->end);
        if (a && b) { outline.moveTo(*a); outline.lineTo(*b); }
    } else if (const auto* circle = value.as_circle2d()) {
        if (auto xy = local(circle->center)) {
            outline.addEllipse(*xy,circle->radius,circle->radius);
        }
    }
    if (outline.isEmpty()) { return error(ErrorCode::CoordinateMismatch,"The graphic does not use the selected image's pixel frame."); }
    append_path(outline, style, ok);
    return std::monostate{};
}

Result<std::monostate> ImageView::set_shields(std::span<const RegionSource> shields)
{
    QPainterPath exclusions;
    for (const auto& shield : shields) {
        auto path = outline(shield, *image_);
        if (const auto* failure = std::get_if<Diagnostic>(&path)) { return *failure; }
        exclusions.addPath(std::get<QPainterPath>(path));
    }
    exclusions_item_->setPath(exclusions);
    return std::monostate{};
}

Result<std::monostate> ImageView::append_blob_layer(const workflow::NodeResult& result, std::string_view layer,
    const DisplayItemStyle& style)
{
    auto found = std::ranges::find(extra_blobs_, std::optional{result.data().identity}, &BlobGraphics::identity);
    if (found == extra_blobs_.end()) {
        BlobGraphics overlay;
        auto loaded = overlay.load(result, image_->coordinate_frame());
        if (std::holds_alternative<Diagnostic>(loaded)) { return loaded; }
        overlay.display.bounds.visible = overlay.display.centroid.visible = overlay.display.contours.visible = false;
        extra_blobs_.push_back(std::move(overlay));
        found = std::prev(extra_blobs_.end());
    }
    if (layer == "blob_centroids") { found->display.centroid = {true, style}; }
    else if (layer == "blob_aabbs") { found->display.bounds = {true, style}; }
    else if (layer == "blob_boxes") { found->display.rotated_box = {true, style}; }
    else if (layer == "blob_contours") { found->display.contours = {true, style}; }
    viewport()->update();
    return std::monostate{};
}

void ImageView::clear_blob_layers()
{
    blob_graphics_.clear();
    extra_blobs_.clear();
    viewport()->update();
}

void ImageView::clear_image(bool retain_view)
{
    editable_rectangle_.reset();
    rectangle_gesture_.reset();
    image_.reset();
    sampled_pixel_.reset();
    keyboard_sample_ = false;
    labels_ = {};
    image_item_->setPixmap({});
    clear_overlays();
    finish_gesture();
    if (!retain_view) {
        geometry_.reset();
        setSceneRect({});
        resetTransform();
    }
    emit pixel_changed({});
}

void ImageView::fit_image()
{
    if (!image_) { return; }
    resetTransform();
    fitInView(image_bounds(), Qt::KeepAspectRatio);
    fitted_scale_ = transform().m11();
    fit_on_resize_ = true;
    emit zoom_changed(fitted_scale_ * viewport()->devicePixelRatioF());
}

void ImageView::zoom_at(double target_scale, const QPoint& position)
{
    if (!image_ || drag_ != Drag::None) { return; }
    const auto anchor = mapToScene(position);
    const auto actual = 1.0 / viewport()->devicePixelRatioF();
    const auto bounded = std::clamp(target_scale, std::min(fitted_scale_ / 16, actual), std::max(fitted_scale_ * 32, actual));
    const auto factor = bounded / transform().m11();
    scale(factor, factor);
    centerOn(mapToScene(viewport()->rect().center()) + anchor - mapToScene(position));
    fit_on_resize_ = false;
    emit zoom_changed(transform().m11() * viewport()->devicePixelRatioF());
}

void ImageView::zoom_by(double factor)
{
    zoom_at(transform().m11() * factor, viewport()->rect().center());
}

void ImageView::actual_size()
{
    zoom_at(1.0 / viewport()->devicePixelRatioF(), viewport()->rect().center());
}

void ImageView::set_drawing_mode(DrawingMode mode)
{
    if (mode == drawing_mode_) { return; }
    drawing_mode_ = mode;
    finish_gesture();
}

void ImageView::set_editable_rectangle(std::optional<RotatedRect> rectangle)
{
    if (rectangle_gesture_) { finish_gesture(); }
    editable_rectangle_ = std::move(rectangle);
    viewport()->update();
}

bool ImageView::begin_rectangle_edit(const QPoint& position)
{
    if (!editable_rectangle_) { return false; }
    const auto& box = *editable_rectangle_;
    const auto pose = rectangle_pose(box);
    const auto hit = [&](QPointF local) {
        return QLineF(position, mapFromScene(pose.map(local))).length() <= 7;
    };
    const auto start = mapToScene(position);
    RectangleAction action = RectangleAction::Move;
    QPoint axis;
    if (hit({0, -box.height / 2 - rotation_handle_offset / transform().m11()})) {
        action = RectangleAction::Rotate;
    } else {
        const auto handle = std::ranges::find_if(resize_axes, [&](QPoint a) { return hit(handle_position(box, a)); });
        if (handle != resize_axes.end()) {
            axis = *handle;
            action = RectangleAction::Resize;
        } else if (!QRectF(-box.width / 2, -box.height / 2, box.width, box.height).contains(pose.inverted().map(start))) {
            return false;
        }
    }
    rectangle_gesture_ = RectangleGesture{box, start, action, axis};
    drag_ = Drag::EditRectangle;
    return true;
}

void ImageView::move_rectangle_handle(const QPoint& position)
{
    const auto& [original, start, action, axis] = *rectangle_gesture_;
    const auto current = mapToScene(position);
    if (current == start) {
        editable_rectangle_ = original;
        viewport()->update();
        return;
    }
    const auto pose = rectangle_pose(original);
    auto box = original;
    if (action == RectangleAction::Move) {
        box.center_x += current.x() - start.x();
        box.center_y += current.y() - start.y();
    } else if (action == RectangleAction::Rotate) {
        const QPointF center(box.center_x, box.center_y);
        const auto before = start - center, after = current - center;
        if (!after.isNull()) {
            box.angle_radians += std::atan2(after.y(), after.x()) - std::atan2(before.y(), before.x());
            box.angle_radians = std::remainder(box.angle_radians, 2 * std::numbers::pi);
        }
    } else {
        const auto inverse = pose.inverted();
        const auto delta = inverse.map(current) - inverse.map(start);
        // The opposite edge stays fixed. Do not flip the local axes when the pointer crosses it.
        box.width = std::max(std::min(1.0, original.width), original.width + axis.x() * delta.x());
        box.height = std::max(std::min(1.0, original.height), original.height + axis.y() * delta.y());
        const auto center = pose.map(QPointF(axis.x() * (box.width - original.width) / 2,
            axis.y() * (box.height - original.height) / 2));
        box.center_x = center.x();
        box.center_y = center.y();
    }
    editable_rectangle_ = box;
    viewport()->update();
}

std::optional<QPointF> ImageView::image_coordinates(const QPoint& viewport_position) const
{
    if (!image_ || !viewport()->rect().contains(viewport_position)) { return std::nullopt; }
    const auto position = mapToScene(viewport_position);
    const auto bounds = image_bounds();
    if (position.x() < bounds.left() || position.y() < bounds.top()
        || position.x() >= bounds.right() || position.y() >= bounds.bottom()) {
        return std::nullopt;
    }
    return position;
}

std::optional<ImagePixel> ImageView::pixel_at(const QPoint& viewport_position) const
{
    const auto position = image_coordinates(viewport_position);
    if (!position) { return std::nullopt; }
    return read_pixel({static_cast<int>(std::floor(position->x() - pixel_edge)),
        static_cast<int>(std::floor(position->y() - pixel_edge))});
}

std::optional<ImagePixel> ImageView::read_pixel(const QPoint& local) const
{
    if (!image_ || local.x() < 0 || local.y() < 0) { return std::nullopt; }
    const auto x = static_cast<std::size_t>(local.x());
    const auto y = static_cast<std::size_t>(local.y());
    const auto order = image_->format().order;
    const auto channels = order == ChannelOrder::Mono ? 1u : 3u;
    const auto row = image_->row(y);
    const auto* pixels = std::get_if<std::span<const std::byte>>(&row);
    if (!pixels || x >= image_->width()) { return std::nullopt; }
    ImagePixel pixel{x, y, x + image_->origin_x(), y + image_->origin_y(), order, {}};
    for (std::size_t channel = 0; channel < channels; ++channel) {
        pixel.samples[channel] = std::to_integer<std::uint8_t>((*pixels)[x * channels + channel]);
    }
    return pixel;
}

void ImageView::drawForeground(QPainter* painter, const QRectF& rect)
{
    QGraphicsView::drawForeground(painter, rect);
    painter->save();
    if (!blob_centroids_.isEmpty()) {
        auto pen = overlay_pen(QColor(123, 194, 255), 5);
        pen.setCapStyle(Qt::RoundCap);
        painter->setPen(pen);
        painter->drawPoints(blob_centroids_);
    }
    if (keyboard_sample_ && sampled_pixel_) {
        const auto center = mapFromScene(*sampled_pixel_);
        painter->resetTransform();
        for (const auto& pen : {QPen(Qt::black, 3), QPen(Qt::white, 1)}) {
            painter->setPen(pen);
            painter->drawLine(center - QPoint(6, 0), center + QPoint(6, 0));
            painter->drawLine(center - QPoint(0, 6), center + QPoint(0, 6));
        }
    }
    painter->restore();
    if (editable_rectangle_) {
        const auto& box = *editable_rectangle_;
        const double scale = transform().m11();
        painter->save();
        painter->setTransform(rectangle_pose(box), true);
        painter->setPen(overlay_pen(palette().color(QPalette::Highlight), 2));
        painter->setBrush(Qt::NoBrush);
        painter->drawRect(QRectF(-box.width / 2, -box.height / 2, box.width, box.height));
        const QPointF top(0, -box.height / 2), rotation = top - QPointF(0, rotation_handle_offset / scale);
        painter->drawLine(top, rotation);
        painter->setBrush(palette().color(QPalette::Base));
        const double r = 3.5 / scale;
        for (const auto& axis : resize_axes) {
            painter->drawRect(QRectF(handle_position(box, axis) - QPointF(r,r), QSizeF(2*r, 2*r)));
        }
        painter->drawEllipse(rotation, r, r);
        painter->restore();
    }
}

void ImageView::mousePressEvent(QMouseEvent* event)
{
    const auto button = event->button();
    const auto position = event->position().toPoint();
    if (image_ && drag_ == Drag::None) {
        if (button == Qt::LeftButton && drawing_mode_ == DrawingMode::Vertex) {
            if (const auto point = image_coordinates(position)) { emit vertex_picked(*point); }
            event->accept();
            return;
        }
        if (button == Qt::LeftButton && begin_rectangle_edit(position)) {
            drag_button_ = button;
            event->accept();
            return;
        }
        if (button == Qt::MiddleButton || (button == Qt::LeftButton && drawing_mode_ == DrawingMode::Off)) {
            drag_ = Drag::Pan;
            pan_position_ = position;
        } else if (button == Qt::LeftButton && drawing_mode_ == DrawingMode::Rectangle && image_coordinates(position)) {
            drag_ = Drag::Rectangle;
            rectangle_start_ = rectangle_point(position);
            drawing_item_->setRect(QRectF(rectangle_start_, rectangle_start_));
            drawing_item_->show();
        }
        if (drag_ != Drag::None) {
            drag_button_ = button;
            update_cursor();
            event->accept();
            return;
        }
    }
    QGraphicsView::mousePressEvent(event);
}

void ImageView::mouseMoveEvent(QMouseEvent* event)
{
    const auto position = event->position().toPoint();
    if (drag_ == Drag::Pan) {
        const auto delta = position - pan_position_;
        horizontalScrollBar()->setValue(horizontalScrollBar()->value() - delta.x());
        verticalScrollBar()->setValue(verticalScrollBar()->value() - delta.y());
        pan_position_ = position;
        fit_on_resize_ = false;
    } else if (drag_ == Drag::EditRectangle) {
        move_rectangle_handle(position);
    } else if (drag_ == Drag::Rectangle) {
        drawing_item_->setRect(QRectF(rectangle_start_, rectangle_point(position)).normalized());
    } else {
        QGraphicsView::mouseMoveEvent(event);
    }
    update_pixel(position);
}

void ImageView::mouseReleaseEvent(QMouseEvent* event)
{
    if (drag_ != Drag::None && event->button() == drag_button_) {
        const auto point = event->position().toPoint();
        if (drag_ == Drag::EditRectangle) {
            move_rectangle_handle(point);
            const auto result = *editable_rectangle_;
            const bool changed = result != rectangle_gesture_->original;
            rectangle_gesture_.reset();
            finish_gesture();
            event->accept();
            if (changed) { emit rectangle_edited(result); }
            return;
        }
        const bool drew_rectangle = drag_ == Drag::Rectangle;
        const auto rectangle = drew_rectangle
            ? QRectF(rectangle_start_, rectangle_point(point)).normalized() : QRectF{};
        finish_gesture();
        event->accept();
        update_pixel(point);
        if (drew_rectangle && !rectangle.isEmpty()) { emit rectangle_drawn(rectangle); }
        return;
    }
    QGraphicsView::mouseReleaseEvent(event);
}

void ImageView::wheelEvent(QWheelEvent* event)
{
    const int delta = event->angleDelta().y() != 0 ? event->angleDelta().y() : event->pixelDelta().y();
    if (!image_ || delta == 0) {
        QGraphicsView::wheelEvent(event);
        return;
    }
    if (drag_ == Drag::None) {
        const auto position = event->position().toPoint();
        zoom_at(transform().m11() * std::pow(1.2, delta / 120.0), position);
        update_pixel(position);
    }
    event->accept();
}

void ImageView::keyPressEvent(QKeyEvent* event)
{
    if (event->key() == Qt::Key_Escape && drag_ != Drag::None) {
        finish_gesture();
        event->accept();
        return;
    }
    if (!image_ || drag_ != Drag::None || event->modifiers() & (Qt::AltModifier | Qt::ControlModifier | Qt::MetaModifier)) {
        QGraphicsView::keyPressEvent(event);
        return;
    }
    QPoint step;
    switch (event->key()) {
    case Qt::Key_Plus: case Qt::Key_Equal: zoom_by(1.2); return;
    case Qt::Key_Minus: zoom_by(1 / 1.2); return;
    case Qt::Key_1: actual_size(); return;
    case Qt::Key_Left: step.setX(-1); break;
    case Qt::Key_Right: step.setX(1); break;
    case Qt::Key_Up: step.setY(-1); break;
    case Qt::Key_Down: step.setY(1); break;
    default: QGraphicsView::keyPressEvent(event); return;
    }
    auto point = sampled_pixel_.value_or(mapToScene(viewport()->rect().center()).toPoint()) + step;
    point.setX(std::clamp(point.x(), 0, static_cast<int>(image_->width() - 1)));
    point.setY(std::clamp(point.y(), 0, static_cast<int>(image_->height() - 1)));
    sampled_pixel_ = point;
    keyboard_sample_ = true;
    ensureVisible(QRectF(point.x() + pixel_edge, point.y() + pixel_edge, 1, 1), 8, 8);
    viewport()->update();
    describe_pixel(read_pixel(point));
}

void ImageView::resizeEvent(QResizeEvent* event)
{
    QGraphicsView::resizeEvent(event);
    if (image_ && fit_on_resize_) { fit_image(); }
}

bool ImageView::viewportEvent(QEvent* event)
{
    if (event->type() == QEvent::Leave && !keyboard_sample_) {
        sampled_pixel_.reset();
        emit pixel_changed({});
    }
    if (event->type() == QEvent::UngrabMouse && drag_ != Drag::None) { finish_gesture(); }
    return QGraphicsView::viewportEvent(event);
}

QRectF ImageView::image_bounds() const
{
    return {pixel_edge, pixel_edge, static_cast<double>(image_->width()), static_cast<double>(image_->height())};
}

QPointF ImageView::rectangle_point(const QPoint& viewport_position) const
{
    const auto position = mapToScene(viewport_position);
    return {std::clamp(position.x(), 0.0, static_cast<double>(image_->width())),
        std::clamp(position.y(), 0.0, static_cast<double>(image_->height()))};
}

void ImageView::clear_overlays()
{
    qDeleteAll(extra_paths_);
    extra_paths_.clear();
    qDeleteAll(extra_masks_);
    extra_masks_.clear();
    mask_item_->setPixmap({});
    displayed_mask_.reset();
    (void)set_threshold_display({}, true);
    set_condition_display({}, {});
    qDeleteAll(extra_captions_);
    extra_captions_.clear();
    inclusion_item_->setPath({});
    exclusions_item_->setPath({});
    blob_bounds_item_->setPath({});
    blob_centroids_.clear();
    clear_blob_layers();
    viewport()->update();
}

void ImageView::update_pixel(const QPoint& viewport_position)
{
    const auto pixel = pixel_at(viewport_position);
    if (keyboard_sample_) { viewport()->update(); }
    keyboard_sample_ = false;
    sampled_pixel_ = pixel ? std::optional{QPoint(static_cast<int>(pixel->x), static_cast<int>(pixel->y))} : std::nullopt;
    describe_pixel(pixel);
}

void ImageView::describe_pixel(const std::optional<ImagePixel>& pixel)
{
    if (!pixel) {
        emit pixel_changed({});
        return;
    }
    auto description = tr("像素 (%1, %2)")
        .arg(static_cast<qulonglong>(pixel->x)).arg(static_cast<qulonglong>(pixel->y));
    if (image_->coordinate_frame() != image_->root_frame()) {
        description += tr(" · 根坐标 (%1, %2)")
            .arg(static_cast<qulonglong>(pixel->root_x)).arg(static_cast<qulonglong>(pixel->root_y));
    }
    const auto& value = pixel->samples;
    description += pixel->order == ChannelOrder::Mono
        ? (labels_.isNull() ? tr(" · 灰度 %1") : tr(" · 类别 ID %1")).arg(static_cast<int>(value[0]))
        : pixel->order == ChannelOrder::RGB
        ? tr(" · R %1, G %2, B %3").arg(static_cast<int>(value[0])).arg(static_cast<int>(value[1])).arg(static_cast<int>(value[2]))
        : tr(" · B %1, G %2, R %3").arg(static_cast<int>(value[0])).arg(static_cast<int>(value[1])).arg(static_cast<int>(value[2]));
    emit pixel_changed(description);
}

void ImageView::finish_gesture()
{
    if (rectangle_gesture_) {
        editable_rectangle_ = rectangle_gesture_->original;
        rectangle_gesture_.reset();
        viewport()->update();
    }
    drag_ = Drag::None;
    drag_button_ = Qt::NoButton;
    drawing_item_->hide();
    update_cursor();
}

void ImageView::update_cursor()
{
    if (!image_) { viewport()->unsetCursor(); }
    else if (drag_ == Drag::Pan) { viewport()->setCursor(Qt::ClosedHandCursor); }
    else { viewport()->setCursor(drawing_mode_ == DrawingMode::Off ? Qt::OpenHandCursor : Qt::CrossCursor); }
}

} // namespace visionpro::ui
