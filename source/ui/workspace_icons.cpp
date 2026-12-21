#include "workspace_icons.hpp"
#include "workspace_appearance.hpp"

#include <QApplication>
#include <QIconEngine>
#include <QPainter>
#include <QPainterPath>
#include <QPalette>

namespace visionpro::ui {
namespace {

// The toolbar and menus request the same icon at different sizes and pixel densities.
class WorkspaceIconEngine final : public QIconEngine {
public:
    explicit WorkspaceIconEngine(WorkspaceIcon glyph, QColor foreground = {}) : glyph_(glyph), foreground_(foreground) {}
    QIconEngine* clone() const override { return new WorkspaceIconEngine(glyph_, foreground_); }

    QPixmap pixmap(const QSize& size, QIcon::Mode mode, QIcon::State state) override
    {
        return scaledPixmap(size, mode, state, 1.0);
    }

    QPixmap scaledPixmap(const QSize& size, QIcon::Mode mode, QIcon::State state, qreal scale) override
    {
        QPixmap image(size * scale);
        image.fill(Qt::transparent);
        image.setDevicePixelRatio(scale);
        QPainter painter(&image);
        paint(&painter, QRect(QPoint{}, size), mode, state);
        return image;
    }

    void paint(QPainter* painter, const QRect& rect, QIcon::Mode mode, QIcon::State) override
    {
        const auto group = mode == QIcon::Disabled ? QPalette::Disabled : QPalette::Active;
        const auto role = mode == QIcon::Selected ? QPalette::HighlightedText : QPalette::ButtonText;
        const bool image_tool = glyph_ == WorkspaceIcon::Crosshair || glyph_ == WorkspaceIcon::Compare
            || glyph_ == WorkspaceIcon::Fit || glyph_ == WorkspaceIcon::Fullscreen
            || glyph_ == WorkspaceIcon::ZoomIn || glyph_ == WorkspaceIcon::ZoomOut;
        auto ink = image_tool ? (mode == QIcon::Disabled ? workspace_colors().disabled : QColor(0xc4c7ca))
                              : QApplication::palette().color(group, role);
        if (foreground_.isValid()) {
            ink = foreground_;
            if (mode == QIcon::Disabled) { ink.setAlpha(125); }
        }
        const int side = qMin(rect.width(), rect.height());
        painter->save();
        painter->setRenderHint(QPainter::Antialiasing);
        painter->translate(rect.x() + (rect.width() - side) / 2.0, rect.y() + (rect.height() - side) / 2.0);
        painter->scale(side / 20.0, side / 20.0);
        painter->setBrush(Qt::NoBrush);
        painter->setPen(QPen(ink, image_tool ? 1.3 : 1.6, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
        draw_glyph(*painter, glyph_);
        painter->restore();
    }

private:
    static void draw_glyph(QPainter& p, WorkspaceIcon glyph)
    {
        switch (glyph) {
        case WorkspaceIcon::Camera:
            p.drawPolygon(QPolygonF{{2, 6}, {6, 6}, {8, 3}, {12, 3}, {14, 6}, {18, 6}, {18, 16}, {2, 16}});
            p.drawEllipse(QPointF(10, 11), 3, 3); break;
        case WorkspaceIcon::Communication:
            p.drawLine(2,6,17,6); p.drawPolyline(QPolygonF{{13,2},{17,6},{13,10}});
            p.drawLine(18,14,3,14); p.drawPolyline(QPolygonF{{7,10},{3,14},{7,18}}); break;
        case WorkspaceIcon::Trigger:
            p.drawPolygon(QPolygonF{{11, 1}, {3, 11}, {9, 11}, {8, 19}, {17, 8}, {11, 8}}); break;
        case WorkspaceIcon::Receive:
            p.drawPolyline(QPolygonF{{2, 11}, {2, 17}, {18, 17}, {18, 11}});
            p.drawLine(10, 2, 10, 12); p.drawPolyline(QPolygonF{{6, 8}, {10, 12}, {14, 8}}); break;
        case WorkspaceIcon::Send:
            p.drawPolygon(QPolygonF{{2, 8}, {18, 2}, {12, 18}, {9, 11}});
            p.drawLine(9, 11, 18, 2); break;
        case WorkspaceIcon::Heartbeat:
            p.drawPolyline(QPolygonF{{1, 10}, {5, 10}, {8, 3}, {12, 17}, {15, 10}, {19, 10}}); break;
        case WorkspaceIcon::Response:
            p.drawPolyline(QPolygonF{{8, 3}, {2, 8}, {8, 13}});
            p.drawPolyline(QPolygonF{{2, 8}, {13, 8}, {18, 13}, {18, 17}}); break;
        case WorkspaceIcon::Clear:
            p.drawLine(2, 5, 18, 5); p.drawLine(7, 2, 13, 2); p.drawRect(5, 5, 10, 13);
            p.drawLine(8, 8, 8, 15); p.drawLine(12, 8, 12, 15); break;
        case WorkspaceIcon::Configure:
            p.drawRect(1, 3, 18, 14); p.drawLine(4, 8, 16, 8); p.drawLine(4, 12, 16, 12);
            p.drawLine(7, 6, 7, 9); p.drawLine(13, 11, 13, 14); break;
        case WorkspaceIcon::Design:
            p.drawPolyline(QPolygonF{{8,17},{2,17},{2,2},{16,2},{16,6}});
            p.drawPolygon(QPolygonF{{9,18},{10,14},{17,7},{19,9},{12,17}}); p.drawLine(6,6,12,6); break;
        case WorkspaceIcon::Runtime:
            p.drawRect(1, 2, 18, 13); p.drawLine(6,18,14,18);
            p.drawPolygon(QPolygonF{{8,5},{13,8.5},{8,12}}); break;
        case WorkspaceIcon::Crosshair:
            p.drawRect(1,3,18,14); p.drawLine(1,10,19,10); p.drawLine(10,3,10,17); break;
        case WorkspaceIcon::Compare:
            p.drawRect(1,3,18,14); p.drawLine(10,3,10,17); break;
        case WorkspaceIcon::Fit:
            p.drawRect(1,3,18,14); p.drawLine(6,7,6,13); p.drawLine(14,7,14,13);
            p.drawPoint(10,8); p.drawPoint(10,12); break;
        case WorkspaceIcon::Fullscreen:
            p.drawRect(1,3,18,14);
            p.drawPolyline(QPolygonF{{4,11},{4,14},{8,14}}); p.drawPolyline(QPolygonF{{12,6},{16,6},{16,9}});
            p.drawLine(4,14,16,6); break;
        case WorkspaceIcon::ZoomIn:
        case WorkspaceIcon::ZoomOut:
            p.drawEllipse(QPointF(8,8),6,6); p.drawLine(13,13,18,18); p.drawLine(5,8,11,8);
            if (glyph == WorkspaceIcon::ZoomIn) { p.drawLine(8,5,8,11); }
            break;
        case WorkspaceIcon::Filter:
            p.drawPolygon(QPolygonF{{2,3},{18,3},{12,10},{12,17},{8,15},{8,10}}); break;
        case WorkspaceIcon::Link:
            p.translate(10, 10); p.rotate(-45);
            p.drawRoundedRect(QRectF(-9, -3, 8, 6), 3, 3);
            p.drawRoundedRect(QRectF(1, -3, 8, 6), 3, 3);
            p.drawLine(-4, 0, 4, 0); break;
        case WorkspaceIcon::Search:
            p.drawEllipse(QPointF(8.5,8.5),5.5,5.5); p.drawLine(13,13,18,18); break;
        case WorkspaceIcon::New:
            p.drawPolygon(QPolygonF{{4, 2}, {11, 2}, {16, 7}, {16, 18}, {4, 18}});
            p.drawPolyline(QPolygonF{{11, 2}, {11, 7}, {16, 7}});
            break;
        case WorkspaceIcon::Open:
            p.drawPolyline(QPolygonF{{2, 16}, {2, 4}, {8, 4}, {10, 6}, {16, 6}, {16, 8}});
            p.drawPolygon(QPolygonF{{2, 16}, {5, 9}, {18, 9}, {15, 16}});
            break;
        case WorkspaceIcon::Save:
            p.drawPolygon(QPolygonF{{3, 3}, {14, 3}, {17, 6}, {17, 17}, {3, 17}});
            p.drawPolyline(QPolygonF{{6, 3}, {6, 7}, {12, 7}, {12, 3}});
            p.drawPolyline(QPolygonF{{6, 17}, {6, 11}, {14, 11}, {14, 17}});
            break;
        case WorkspaceIcon::Undo:
        case WorkspaceIcon::Redo: {
            if (glyph == WorkspaceIcon::Redo) { p.translate(20, 0); p.scale(-1, 1); }
            p.drawPolyline(QPolygonF{{7, 4}, {3, 8}, {7, 12}});
            QPainterPath turn({3, 8});
            turn.lineTo(11, 8);
            turn.quadTo(17, 8, 17, 15);
            p.drawPath(turn);
            break;
        }
        case WorkspaceIcon::Parent:
            p.drawPolyline(QPolygonF{{16, 15}, {8, 15}, {8, 4}});
            p.drawPolyline(QPolygonF{{4, 8}, {8, 4}, {12, 8}});
            break;
        case WorkspaceIcon::Run:
            p.drawPolygon(QPolygonF{{5, 3}, {17, 10}, {5, 17}});
            break;
        case WorkspaceIcon::RunSolution:
            p.drawRoundedRect(QRectF(2, 2, 13, 12), 1, 1);
            p.drawPolygon(QPolygonF{{6, 5}, {11, 8}, {6, 11}});
            p.drawPolyline(QPolygonF{{5, 17}, {18, 17}, {18, 5}});
            break;
        case WorkspaceIcon::Repeat:
            p.drawPolyline(QPolygonF{{3, 10}, {3, 6}, {16, 6}});
            p.drawPolyline(QPolygonF{{13, 3}, {16, 6}, {13, 9}});
            p.drawPolyline(QPolygonF{{17, 10}, {17, 14}, {4, 14}});
            p.drawPolyline(QPolygonF{{7, 11}, {4, 14}, {7, 17}});
            break;
        case WorkspaceIcon::Stop:
            p.drawRoundedRect(QRectF(4, 4, 12, 12), 1, 1);
            break;
        case WorkspaceIcon::Properties:
            p.drawLine(3, 6, 7, 6); p.drawLine(11, 6, 17, 6);
            p.drawLine(3, 14, 11, 14); p.drawLine(15, 14, 17, 14);
            p.drawEllipse(QPointF(9, 6), 2, 2); p.drawEllipse(QPointF(13, 14), 2, 2);
            break;
        case WorkspaceIcon::Copy:
            p.drawRoundedRect(QRectF(7, 7, 10, 10), 1, 1);
            p.drawPolyline(QPolygon{{4,13},{3,13},{3,3},{13,3},{13,4}});
            break;
        case WorkspaceIcon::Details:
            p.drawRoundedRect(QRectF(3, 3, 14, 14), 1, 1);
            p.drawLine(6, 7, 14, 7); p.drawLine(6, 10, 14, 10); p.drawLine(6, 13, 11, 13);
            break;
        }
    }
    WorkspaceIcon glyph_;
    QColor foreground_;
};

} // namespace

QIcon workspace_icon(WorkspaceIcon glyph, QColor foreground) { return QIcon(new WorkspaceIconEngine(glyph, foreground)); }
QIcon workspace_toolbar_icon(WorkspaceIcon glyph)
{
    switch (glyph) {
    case WorkspaceIcon::Run:
    case WorkspaceIcon::RunSolution:
    case WorkspaceIcon::Repeat: return workspace_icon(glyph, QColor(0x7fd79e));
    case WorkspaceIcon::Stop: return workspace_icon(glyph, QColor(0xff9d93));
    case WorkspaceIcon::Communication:
    case WorkspaceIcon::Trigger:
    case WorkspaceIcon::Camera: return workspace_icon(glyph, QColor(0xffa864));
    default: return workspace_icon(glyph, QColor(0xe0e2e5));
    }
}

} // namespace visionpro::ui
