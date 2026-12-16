#include "roi_gestures.hpp"
#include "image_view.hpp"

#include <QGraphicsScene>
#include <QKeyEvent>
#include <QMouseEvent>
#include <QPainter>

#include <algorithm>
#include <array>
#include <cmath>
#include <numbers>
#include <type_traits>

namespace visionpro::ui {
namespace {
using namespace core;

QPointF polar(QPointF center, double radius, double angle)
{
    return center + radius * QPointF(std::cos(angle), std::sin(angle));
}

// Keep the original sweep direction when the pointer crosses the +/-pi seam.
double sweep(double angle, double previous)
{
    constexpr double turn = 2 * std::numbers::pi;
    auto delta = std::fmod(angle, turn);
    if (previous < 0) { return delta >= 0 ? delta - turn : delta; }
    return delta <= 0 ? delta + turn : delta;
}

std::array<QPointF, 4> corners(const AxisAlignedRect& box)
{
    const QRectF rect(box.x, box.y, box.width, box.height);
    return {rect.topLeft(), rect.topRight(), rect.bottomRight(), rect.bottomLeft()};
}
} // namespace

RoiGestures::RoiGestures(QObject& owner, ImageView& view, Change change)
    : view_(&view), bounds_(view.sceneRect()), change_(std::move(change))
{
    QObject::setParent(&owner);
    setZValue(100);
    setAcceptedMouseButtons(Qt::NoButton);
    view.scene()->addItem(this);
    view.viewport()->installEventFilter(this);
    view.installEventFilter(this);
}

void RoiGestures::set_shape(std::optional<RegionShape> shape, bool drawing)
{
    if (!shape || !shape_ || shape->index() != shape_->index()) { drag_.reset(); }
    shape_ = std::move(shape);
    drawing_ = drawing;
    handles_.clear();
    if (shape_) { collect_handles(); }
    setVisible(shape_.has_value());
    update();
}

QRectF RoiGestures::boundingRect() const
{
    return bounds_;
}

void RoiGestures::collect_handles()
{
    std::visit([this](const auto& shape) {
        using T = std::decay_t<decltype(shape)>;
        if constexpr (std::is_same_v<T, AxisAlignedRect>) {
            if (!(shape.width > 0 && shape.height > 0)) { return; }
            const auto points = corners(shape);
            for (std::size_t i = 0; i < points.size(); ++i) { handles_.push_back({points[i], Action::Corner, i}); }
            handles_.push_back({(points[0] + points[2]) / 2, Action::Move});
        } else if constexpr (std::is_same_v<T, PolygonRegion>) {
            for (const auto& p : shape.vertices) { handles_.push_back({{p.x, p.y}, Action::Vertex, handles_.size()}); }
        } else if constexpr (std::is_same_v<T, CircleRegion> || std::is_same_v<T, RingRegion>
            || std::is_same_v<T, SectorRingRegion>) {
            const QPointF center(shape.center_x, shape.center_y);
            handles_.push_back({center, Action::Move});
            if constexpr (std::is_same_v<T, CircleRegion>) {
                handles_.push_back({polar(center, shape.radius, 0), Action::Outer});
            } else {
                double angle{};
                if constexpr (std::is_same_v<T, SectorRingRegion>) {
                    const double start = shape.start_radians, end = start + shape.sweep_radians;
                    angle = start + shape.sweep_radians / 2;
                    handles_.push_back({polar(center, shape.outer_radius, start), Action::Start});
                    handles_.push_back({polar(center, (shape.inner_radius + shape.outer_radius) / 2, end), Action::End});
                }
                handles_.push_back({polar(center, shape.outer_radius, angle), Action::Outer});
                handles_.push_back({polar(center, shape.inner_radius, angle), Action::Inner});
            }
        }
    }, *shape_);
    std::erase_if(handles_, [](const Handle& h) {
        return !std::isfinite(h.position.x()) || !std::isfinite(h.position.y());
    });
}

void RoiGestures::paint(QPainter* painter, const QStyleOptionGraphicsItem*, QWidget*)
{
    if (!view_ || !shape_) { return; }
    QPen pen(view_->palette().color(QPalette::Highlight), 2);
    pen.setCosmetic(true);
    painter->setPen(pen);
    painter->setBrush(view_->palette().color(QPalette::Base));
    const auto r = 3.5 / view_->transform().m11();
    if (std::holds_alternative<PolygonRegion>(*shape_) && handles_.size() == 2) {
        painter->drawLine(handles_[0].position, handles_[1].position);
    }
    for (const auto& h : handles_) {
        if (h.action == Action::Start || h.action == Action::End || h.action == Action::Move) {
            painter->drawEllipse(h.position, r, r);
        } else {
            painter->drawRect(QRectF(h.position - QPointF(r, r), QSizeF(2 * r, 2 * r)));
        }
    }
}

std::optional<RoiGestures::Handle> RoiGestures::hit(const QPoint& point) const
{
    double nearest = 7;
    std::optional<Handle> found;
    for (const auto& h : handles_) {
        const auto distance = QLineF(point, view_->viewportTransform().map(h.position)).length();
        if (distance < nearest) { nearest = distance; found = h; }
    }
    if (found) { return found; }
    const auto scene_point = view_->image_coordinates(point);
    if (!scene_point) { return {}; }
    if (const auto* rect = std::get_if<AxisAlignedRect>(&*shape_)) {
        if (QRectF(rect->x, rect->y, rect->width, rect->height).contains(*scene_point)) {
            return Handle{*scene_point, Action::Move};
        }
    } else if (std::holds_alternative<PolygonRegion>(*shape_)) {
        QPolygonF outline;
        for (const auto& h : handles_) { outline.append(h.position); }
        if (!drawing_ && outline.containsPoint(*scene_point, Qt::OddEvenFill)) {
            return Handle{*scene_point, Action::Move};
        }
    } else if (drawing_) {
        return Handle{*scene_point, Action::Draw};
    }
    return {};
}

RegionShape RoiGestures::dragged(QPointF point) const
{
    auto result = drag_->before;
    const auto action = drag_->handle.action;
    const auto index = drag_->handle.index;
    const auto delta = point - drag_->origin;
    std::visit([&](auto& shape) {
        using T = std::decay_t<decltype(shape)>;
        if constexpr (std::is_same_v<T, AxisAlignedRect>) {
            if (action == Action::Move) { shape.x += delta.x(); shape.y += delta.y(); }
            else {
                const auto opposite = corners(shape)[(index + 2) % 4];
                const auto box = QRectF(opposite, point).normalized();
                if (!box.isEmpty()) { shape = {box.x(), box.y(), box.width(), box.height()}; }
            }
        } else if constexpr (std::is_same_v<T, PolygonRegion>) {
            if (action == Action::Vertex) { shape.vertices[index] = {point.x(), point.y()}; }
            else { for (auto& p : shape.vertices) { p.x += delta.x(); p.y += delta.y(); } }
        } else if constexpr (std::is_same_v<T, CircleRegion> || std::is_same_v<T, RingRegion>
            || std::is_same_v<T, SectorRingRegion>) {
            if (action == Action::Move) { shape.center_x += delta.x(); shape.center_y += delta.y(); return; }
            if (action == Action::Draw) { shape.center_x = drag_->origin.x(); shape.center_y = drag_->origin.y(); }
            const QPointF center(shape.center_x, shape.center_y);
            const auto distance = QLineF(center, point).length();
            if constexpr (std::is_same_v<T, CircleRegion>) {
                if (distance > 0) { shape.radius = distance; }
            } else {
                if (action == Action::Draw && distance > 0) {
                    shape.outer_radius = distance;
                    if (!(shape.inner_radius >= 0 && shape.inner_radius < distance)) { shape.inner_radius = distance / 2; }
                } else if (action == Action::Inner && distance < shape.outer_radius) {
                    shape.inner_radius = distance;
                } else if (action == Action::Outer && distance > shape.inner_radius) {
                    shape.outer_radius = distance;
                } else if constexpr (std::is_same_v<T, SectorRingRegion>) {
                    const double angle = std::atan2(point.y() - center.y(), point.x() - center.x());
                    if (action == Action::Start) {
                        shape.sweep_radians = sweep(shape.start_radians + shape.sweep_radians - angle, shape.sweep_radians);
                        shape.start_radians = angle;
                    } else if (action == Action::End) {
                        shape.sweep_radians = sweep(angle - shape.start_radians, shape.sweep_radians);
                    }
                }
            }
        }
    }, result);
    return result;
}

bool RoiGestures::eventFilter(QObject* watched, QEvent* event)
{
    if (!view_ || !shape_) { return false; }
    const auto type = event->type();
    if (drag_ && (type == QEvent::UngrabMouse
        || (type == QEvent::KeyPress && static_cast<QKeyEvent*>(event)->key() == Qt::Key_Escape))) {
        auto before = std::move(drag_->before);
        drag_.reset();
        change_(before, true);
        return true;
    }
    if (watched != view_->viewport()) { return false; }
    if (type == QEvent::MouseButtonPress) {
        const auto* mouse = static_cast<QMouseEvent*>(event);
        if (mouse->button() != Qt::LeftButton || drag_) { return false; }
        const auto position = mouse->position().toPoint();
        const auto handle = hit(position);
        if (!handle) { return false; }
        drag_ = Drag{*handle, view_->mapToScene(position), *shape_};
        view_->setFocus(Qt::MouseFocusReason);
        return true;
    }
    if (!drag_) { return false; }
    if (type == QEvent::Wheel) { return true; }
    if (type != QEvent::MouseMove && type != QEvent::MouseButtonRelease) { return false; }
    const auto* mouse = static_cast<QMouseEvent*>(event);
    const bool done = type == QEvent::MouseButtonRelease;
    if (done && mouse->button() != Qt::LeftButton) { return false; }
    const auto point = view_->mapToScene(mouse->position().toPoint());
    const auto updated = point == drag_->origin ? drag_->before : dragged(point);
    if (done) { drag_.reset(); }
    change_(updated, done);
    return true;
}
} // namespace visionpro::ui
