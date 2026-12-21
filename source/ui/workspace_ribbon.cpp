#include "workspace_ribbon.hpp"

#include <QMenuBar>
#include <QPainter>
#include <QPainterPath>
#include <QResizeEvent>
#include <QToolBar>
#include <QVBoxLayout>

namespace visionpro::ui {
namespace {
class Brand final : public QWidget {
public:
    using QWidget::QWidget;
private:
    void paintEvent(QPaintEvent*) override
    {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        const double scale = height() < 40 ? 0.65 : width() < 147 ? 0.9 : 1.0;
        p.translate((width() - scale * 106) / 2, (height() - scale * 43) / 2);
        p.scale(scale, scale);
        // The two paths use the prototype's 38 x 43 view box.
        QPainterPath right;
        right.moveTo(15, 33);
        right.lineTo(28, 1);
        right.lineTo(37, 1);
        right.lineTo(23, 36);
        right.quadTo(20, 42, 15, 35);
        right.closeSubpath();
        p.fillPath(right, QColor(0xe3e3e3));
        QPainterPath left;
        left.moveTo(1, 1);
        left.lineTo(11, 1);
        left.lineTo(21, 31);
        left.quadTo(23, 36, 25, 34);
        left.quadTo(18, 47, 12, 34);
        left.closeSubpath();
        p.fillPath(left, QColor(0xff8416));
        p.translate(41, 21);
        p.shear(-0.287, 0);
        p.setPen(QColor(0xdfdedc));
        QFont font(QStringLiteral("Arial"));
        font.setBold(true);
        font.setPixelSize(21);
        font.setLetterSpacing(QFont::AbsoluteSpacing, 0.5);
        p.setFont(font);
        p.drawText(0, -1, QStringLiteral("vision"));
        font.setBold(false);
        font.setPixelSize(17);
        font.setLetterSpacing(QFont::AbsoluteSpacing, 0.25);
        p.setFont(font);
        p.drawText(0, 15, QStringLiteral("pro"));
    }
};
} // namespace

WorkspaceRibbon::WorkspaceRibbon(QWidget* parent)
    : QWidget(parent), menu(new QMenuBar(this)), title(new QWidget(this)), commands(new QToolBar(tr("工作区工具栏"), this)),
      brand_(new Brand(this)), narrow_(parent->width() <= 1180), compact_(parent->height() <= 760)
{
    setObjectName("workspaceRibbon");
    setAttribute(Qt::WA_StyledBackground);
    setStyleSheet(QStringLiteral("#workspaceRibbon { background: #202123; border-top: 2px solid #d33c2c; border-bottom: 1px solid #16171a; }"));
    brand_->setObjectName("workspaceBrand");
    brand_->setAccessibleName(QStringLiteral("VisionPro"));
    auto* layout = new QHBoxLayout(this);
    layout->setContentsMargins(0, 2, 0, 1);
    layout->setSpacing(0);
    layout->addWidget(brand_);
    auto* rows = new QVBoxLayout;
    rows->setSpacing(0);
    layout->addLayout(rows, 1);
    menu->setNativeMenuBar(false);
    // Keep the window controls right-aligned as the document name changes.
    auto* top = new QHBoxLayout;
    top->setSpacing(0);
    top->addWidget(menu, 1);
    top->addWidget(title);
    rows->addLayout(top);
    commands->setObjectName("workspaceToolbar");
    commands->setMovable(false);
    commands->setFloatable(false);
    commands->setToolButtonStyle(Qt::ToolButtonIconOnly);
    rows->addWidget(commands);
    parent->installEventFilter(this);
    update_metrics();
}

bool WorkspaceRibbon::eventFilter(QObject* watched, QEvent* event)
{
    if (watched == parentWidget() && event->type() == QEvent::WindowStateChange) {
        if (auto* close = title->findChild<QWidget*>("closeWorkspace")) {
            close->setVisible(parentWidget()->isFullScreen());
        }
    }
    if (watched == parentWidget() && event->type() == QEvent::Resize) {
        const auto size = static_cast<QResizeEvent*>(event)->size();
        if (narrow_ != (size.width() <= 1180) || compact_ != (size.height() <= 760)) {
            narrow_ = size.width() <= 1180;
            compact_ = size.height() <= 760;
            update_metrics();
        }
    }
    return QWidget::eventFilter(watched, event);
}

void WorkspaceRibbon::update_metrics()
{
    brand_->setFixedWidth(narrow_ ? 121 : 147);
    menu->setFixedHeight(compact_ ? 28 : 31);
    title->setFixedHeight(menu->height());
    commands->setFixedHeight(compact_ ? 37 : 42);
    const int side = narrow_ ? 27 : 31;
    commands->setIconSize({side, side});
}
} // namespace visionpro::ui
