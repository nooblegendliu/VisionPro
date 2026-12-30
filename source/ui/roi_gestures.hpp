#pragma once

#include <visionpro/core/geometry.hpp>

#include <QGraphicsObject>
#include <QPointer>

#include <functional>
#include <optional>
#include <vector>

namespace visionpro::ui {
class ImageView;

// Only present while a source is being edited. Display overlays remain owned by ImageView.
class RoiGestures final : public QGraphicsObject {
public:
    using Change = std::function<void(const core::RegionShape&, bool finished)>;
    RoiGestures(QObject& owner, ImageView& view, Change change);
    void set_shape(std::optional<core::RegionShape> shape, bool drawing);
    bool dragging() const noexcept { return drag_.has_value(); }

private:
    enum class Action { Move, Corner, Vertex, Draw, Outer, Inner, Start, End };
    struct Handle {
        QPointF position;
        Action action;
        std::size_t index{};
    };
    struct Drag {
        Handle handle;
        QPointF origin;
        core::RegionShape before;
    };
    QRectF boundingRect() const override;
    void paint(QPainter*, const QStyleOptionGraphicsItem*, QWidget*) override;
    bool eventFilter(QObject* watched, QEvent* event) override;
    void collect_handles();
    std::optional<Handle> hit(const QPoint& point) const;
    core::RegionShape dragged(QPointF point) const;

    QPointer<ImageView> view_;
    QRectF bounds_;
    Change change_;
    std::optional<core::RegionShape> shape_;
    std::vector<Handle> handles_;
    bool drawing_{};
    std::optional<Drag> drag_;
};

} // namespace visionpro::ui
