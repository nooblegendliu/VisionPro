#include "blob_graphics.hpp"
#include "image_source_fields.hpp"
#include <visionpro/tools/blob_overlay.hpp>
#ifdef VISIONPRO_WITH_OPENCV
#include "vision/blob_analysis_result_contract.hpp"
#endif
#include <QPainter>

namespace visionpro::ui {
using namespace core;
using tools::vision::blob_field;

void BlobGraphics::clear()
{
    identity_.reset();
    shapes_.clear();
    selected_ = -1;
}

Result<std::monostate> BlobGraphics::load(const workflow::NodeResult& result, const CoordinateSystemId& frame)
{
    clear();
    const auto* slot = result.output(source_key<OutputId>("items"));
    const auto* published = slot ? std::get_if<DataValue>(&slot->content) : nullptr;
    if (!published) { return std::monostate{}; }
#ifdef VISIONPRO_WITH_OPENCV
    static const auto expected = DataType::list(tools::vision::blob_analysis_item_type());
    if (published->type() != expected) {
        return Diagnostic{ErrorCode::TypeMismatch, Severity::Error, {}, "Blob analysis layers require BlobItem v1."};
    }
    std::vector<Shape> shapes;
    shapes.reserve(published->elements()->size());
    for (const auto& item : *published->elements()) {
        const tools::vision::BlobOverlay blob{item};
        const auto& center = blob.centroid();
        if (center.coordinate_frame != frame || center.unit != MeasurementUnit::Pixel) {
            return Diagnostic{ErrorCode::CoordinateMismatch, Severity::Error, {}, "Blob and image pixel coordinates differ."};
        }
        Shape shape;
        shape.centroid = {center.x, center.y};
        shape.area = *blob_field(item, "area").as_float64();
        shape.judgement = blob.judgement();
        const auto& bounds = blob.bounds();
        const auto& origin = *blob_field(bounds, "origin").as_point2d();
        shape.bounds = {origin.x - .5, origin.y - .5,
            static_cast<double>(*blob_field(bounds, "width").as_int64()),
            static_cast<double>(*blob_field(bounds, "height").as_int64())};
        for (const auto& corner : blob.corners()) { shape.box.append({corner.x, corner.y}); }
        auto read = tools::vision::visit_blob_contours(blob.contours(),
            [&](const auto& values, bool connected, bool closed) -> Result<std::monostate> {
                QPolygonF polygon;
                polygon.reserve(static_cast<qsizetype>(values.size()));
                for (const auto& value : values) {
                    const auto& p = *value.as_point2d();
                    polygon.append({p.x, p.y});
                }
                if (connected) {
                    shape.rings.addPolygon(polygon);
                    if (closed) { shape.rings.closeSubpath(); }
                } else { shape.points = std::move(polygon); }
                return std::monostate{};
            });
        if (const auto* failure = std::get_if<Diagnostic>(&read)) { return *failure; }
        shapes.push_back(std::move(shape));
    }
    shapes_ = std::move(shapes);
    identity_ = result.data().identity;
    return std::monostate{};
#else
    return Diagnostic{ErrorCode::TypeMismatch, Severity::Error, {}, "Blob analysis layers are unavailable in this build."};
#endif
}

void BlobGraphics::select(const std::optional<workflow::ResultIdentity>& result, int row)
{
    selected_ = result == identity_ ? row : -1;
}

void BlobGraphics::draw(QPainter& painter, QRectF visible, const QColor& highlight) const
{
    if (shapes_.empty()) { return; }
    painter.save();
    painter.setBrush(Qt::NoBrush);
    auto font = painter.font();
    font.setPixelSize(display.labels.font_size);
    painter.setFont(font);
    const auto scale = painter.transform().m11();
    const double radius = 4.0 / scale;
    const auto pens = [&](const workflow::OverlayLayer& layer) {
        const auto& s = layer.style;
        const auto pen = [&](const std::string& override_color) {
            const auto& name = override_color.empty() ? s.color : override_color;
            QColor ink = name.empty() ? painter.pen().color() : QColor(QString::fromStdString(name));
            ink.setAlphaF(s.opacity / 100.0F);
            QPen line{ink};
            line.setWidth(s.thickness);
            line.setCosmetic(true);
            return line;
        };
        return std::array{pen(s.color), pen(s.ok_color), pen(s.ng_color)};
    };
    const auto bounds = pens(display.bounds), boxes = pens(display.rotated_box), contours = pens(display.contours);
    const auto centers = pens(display.centroid), labels = pens(display.labels.layer);
    const auto label_template = QString::fromStdString(display.labels.caption);
    for (std::size_t i = 0; i < shapes_.size(); ++i) {
        const auto& shape = shapes_[i];
        if (!visible.intersects(shape.bounds)) { continue; }
        const auto status = static_cast<std::size_t>(shape.judgement);
        if (display.bounds.visible) { painter.setPen(bounds[status]); painter.drawRect(shape.bounds); }
        if (display.rotated_box.visible) { painter.setPen(boxes[status]); painter.drawPolygon(shape.box); }
        if (display.contours.visible) {
            painter.setPen(contours[status]);
            painter.drawPath(shape.rings);
            painter.drawPoints(shape.points);
        }
        if (display.centroid.visible) {
            painter.setPen(centers[status]);
            painter.drawLine(shape.centroid - QPointF(radius, 0), shape.centroid + QPointF(radius, 0));
            painter.drawLine(shape.centroid - QPointF(0, radius), shape.centroid + QPointF(0, radius));
        }
        if (display.labels.layer.visible) {
            painter.setPen(labels[status]);
            QString label = label_template;
            label.replace("{ordinal}", QString::number(i)).replace("{area}", QString::number(shape.area));
            painter.save();
            const auto position = painter.transform().map(shape.centroid);
            painter.resetTransform();
            painter.drawText(position + QPointF(6, -6), label);
            painter.restore();
        }
    }
    if (selected_ >= 0 && static_cast<std::size_t>(selected_) < shapes_.size()) {
        QPen pen{highlight, 3, Qt::DashLine};
        pen.setCosmetic(true);
        painter.setPen(pen);
        painter.drawRect(shapes_[selected_].bounds.adjusted(-radius, -radius, radius, radius));
    }
    painter.restore();
}
} // namespace visionpro::ui
