#include "prototype_icons.hpp"

#include <QIconEngine>
#include <QPainter>
#include <QSvgRenderer>
#include <memory>

namespace visionpro::ui {
namespace {
struct Glyph {
    const char* name;
    const char* paths;
};

constexpr Glyph glyphs[] = {
#include "icons/glyphs.inc"
};

// Render the prototype's 24-unit paths at the requested device scale, including canvas zoom.
class GlyphEngine final : public QIconEngine {
public:
    explicit GlyphEngine(const QByteArray& svg) : svg_(std::make_shared<QSvgRenderer>(svg)) {}
    GlyphEngine* clone() const override { return new GlyphEngine(*this); }
    void paint(QPainter* painter, const QRect& rect, QIcon::Mode mode, QIcon::State) override
    {
        painter->save();
        if (mode == QIcon::Disabled) painter->setOpacity(painter->opacity() * 0.5);
        svg_->render(painter, rect);
        painter->restore();
    }
    QPixmap pixmap(const QSize& size, QIcon::Mode mode, QIcon::State state) override
    {
        return scaledPixmap(size, mode, state, 1);
    }
    QPixmap scaledPixmap(const QSize& size, QIcon::Mode mode, QIcon::State state, qreal scale) override
    {
        QPixmap image(size * scale);
        image.fill(Qt::transparent);
        image.setDevicePixelRatio(scale);
        QPainter painter(&image);
        paint(&painter, QRect(QPoint(), size), mode, state);
        return image;
    }
private:
    std::shared_ptr<QSvgRenderer> svg_;
};
} // namespace

QIcon prototype_icon(const QString& name, QColor color)
{
    for (const auto& glyph : glyphs) {
        if (name != QLatin1StringView(glyph.name)) continue;
        // Leave a clear edge around the two concentric outlines on the small run button.
        const auto bounds = name == QStringLiteral("CirclePlay") ? "-2 -2 28 28" : "0 0 24 24";
        const auto svg = QByteArrayLiteral("<svg xmlns='http://www.w3.org/2000/svg' viewBox='") + bounds + "' "
            "stroke-width='1.75' stroke-linejoin='round' stroke-linecap='round' fill='none' stroke='"
            + color.name().toLatin1() + "'>" + glyph.paths + "</svg>";
        return QIcon(new GlyphEngine(svg));
    }
    return {};
}

QIcon prototype_toolbar_icon(const QString& name, int side)
{
    // These PNGs are the unmodified ASSET entries used by the prototype's quick buttons.
    QPixmap image(QStringLiteral(":/workspace/icons/%1.png").arg(name));
    if (image.isNull()) return {};
    if (side > 0 && side < 31) {
        // Keep the original pixels and pad to the common toolbar cell.
        const int extent = qRound(qMax(image.width(), image.height()) * 31.0 / side);
        QPixmap padded(extent, extent);
        padded.fill(Qt::transparent);
        QPainter(&padded).drawPixmap((extent - image.width()) / 2, (extent - image.height()) / 2, image);
        image = padded;
    }
    QIcon icon(image);
    QPixmap dimmed(image.size());
    dimmed.fill(Qt::transparent);
    QPainter painter(&dimmed);
    painter.setOpacity(0.45);
    painter.drawPixmap(0, 0, image);
    painter.end();
    icon.addPixmap(dimmed, QIcon::Disabled);
    return icon;
}
} // namespace visionpro::ui
