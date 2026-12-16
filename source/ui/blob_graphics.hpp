#pragma once
#include "module_display.hpp"
#include <visionpro/core/tool_execution.hpp>
#include <visionpro/workflow/run.hpp>
#include <QPainterPath>
#include <QPolygonF>

class QPainter;

namespace visionpro::ui {

class BlobGraphics {
public:
    core::Result<std::monostate> load(const workflow::NodeResult& result, const core::CoordinateSystemId& frame);
    void draw(QPainter& painter, QRectF visible, const QColor& highlight) const;
    void select(const std::optional<workflow::ResultIdentity>& result, int row);
    void clear();
    const std::optional<workflow::ResultIdentity>& identity() const { return identity_; }
    module_display::BlobOverlay display{module_display::blob_overlay()};

private:
    struct Shape {
        QRectF bounds;
        QPointF centroid;
        QPolygonF box;
        QPainterPath rings;
        QPolygonF points;
        double area{};
        core::ToolJudgement judgement{};
    };
    std::vector<Shape> shapes_;
    std::optional<workflow::ResultIdentity> identity_;
    int selected_{-1};
};
} // namespace visionpro::ui
