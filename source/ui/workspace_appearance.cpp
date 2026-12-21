#include "workspace_appearance.hpp"

#include <QApplication>
#include <QEvent>
#include <QPalette>
#include <QPointer>
#include <QStyleHints>
#include <QToolTip>
#include <QWidget>

#ifdef Q_OS_WIN
#include <qt_windows.h>
#include <dwmapi.h>
#endif

namespace visionpro::ui {
namespace {

const WorkspaceColors configuration{
    .window = 0xf1f2f4, .surface = 0xffffff, .text = 0x282c32, .secondary = 0x525862,
    .button = 0xf3f3f4, .border = 0xd4d8dd, .highlight = 0xf8ebdc, .highlightedText = 0x282c32,
    .accent = 0xad5200, .selection = 0xea750b, .positive = 0x167045, .negative = 0xaa3028,
    .disabled = 0x727881, .warning = 0x855307, .error = 0xb32c30,
};

const WorkspaceColors workbench{
    .window = 0x242527, .surface = 0x393a3c, .text = 0xeeeeee, .secondary = 0xbfc1c4,
    .button = 0x393b3d, .border = 0x525457, .highlight = 0x70401e, .highlightedText = 0xfff6ee,
    .accent = 0xffae6b, .selection = 0xf47b20, .positive = 0x89d5a7, .negative = 0xff9d93,
    .disabled = 0xa5a8ab, .warning = 0xf1c779, .error = 0xffaaa5,
};

QPalette widget_palette(const WorkspaceColors& c, bool isDark)
{
    QPalette palette;
    palette.setColor(QPalette::Window, c.window);
    palette.setColor(QPalette::Base, c.surface);
    palette.setColor(QPalette::AlternateBase, isDark ? QColor(0x424345) : c.window);
    palette.setColor(QPalette::Button, c.button);
    for (auto role : {QPalette::Text, QPalette::WindowText, QPalette::ButtonText}) {
        palette.setColor(role, c.text);
        palette.setColor(QPalette::Disabled, role, c.disabled);
    }
    palette.setColor(QPalette::PlaceholderText, c.secondary);
    palette.setColor(QPalette::Light, c.button.lighter(isDark ? 135 : 108));
    palette.setColor(QPalette::Midlight, c.border);
    palette.setColor(QPalette::Mid, c.border.darker(115));
    palette.setColor(QPalette::Dark, c.border.darker(135));
    palette.setColor(QPalette::Shadow, c.window.darker(175));
    palette.setColor(QPalette::Highlight, c.highlight);
    palette.setColor(QPalette::HighlightedText, c.highlightedText);
    palette.setColor(QPalette::BrightText, Qt::white);
    palette.setColor(QPalette::Accent, c.selection);
    palette.setColor(QPalette::Link, c.accent);
    palette.setColor(QPalette::LinkVisited, isDark ? QColor(0xeab78d) : QColor(0x834421));
    palette.setColor(QPalette::ToolTipBase, c.surface);
    palette.setColor(QPalette::ToolTipText, c.text);
    return palette;
}

#ifdef Q_OS_WIN
// Keep native resize, system menu and window controls on standard Windows dialogs.
// DWM leaves the native caption intact on systems without caption color support.
class WindowCaptions final : public QObject {
public:
    using QObject::QObject;

    bool eventFilter(QObject* object, QEvent* event) override
    {
        if (event->type() != QEvent::Show || !object->isWidgetType()) { return false; }
        auto* w = static_cast<QWidget*>(object);
        if (!w->isWindow() || w->windowFlags().testFlag(Qt::FramelessWindowHint)
            || (w->windowType() != Qt::Window && w->windowType() != Qt::Dialog && w->windowType() != Qt::Sheet)) {
            return false;
        }
        const auto handle = reinterpret_cast<HWND>(w->effectiveWinId());
        if (handle) {
            const BOOL dark = TRUE;
            const COLORREF bar = RGB(0x25, 0x28, 0x2d);
            const COLORREF text = RGB(0xff, 0xff, 0xff);
            DwmSetWindowAttribute(handle, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof(dark));
            DwmSetWindowAttribute(handle, DWMWA_CAPTION_COLOR, &bar, sizeof(bar));
            DwmSetWindowAttribute(handle, DWMWA_TEXT_COLOR, &text, sizeof(text));
        }
        return false;
    }
};
#endif

} // namespace

const WorkspaceColors& configuration_colors() { return configuration; }
const WorkspaceColors& workspace_colors() { return workbench; }
QPalette configuration_palette() { return widget_palette(configuration, false); }
QPalette workbench_palette() { return widget_palette(workbench, true); }

void initialize_workspace_appearance()
{
    static QPointer<QApplication> initialized;
    if (initialized == qApp) { return; }
    initialized = qApp;
    QApplication::setStyle(QStringLiteral("Fusion"));
    qApp->styleHints()->setColorScheme(Qt::ColorScheme::Light);
    // Stylesheet-backed children can resolve unspecified roles from the application,
    // even inside a dialog with its own palette (notably scroll areas and buttons).
    const auto defaults = configuration_palette();
    QApplication::setPalette(defaults);
    QToolTip::setPalette(defaults);
    QCoreApplication::sendPostedEvents(nullptr, QEvent::ApplicationPaletteChange);
#ifdef Q_OS_WIN
    if (QApplication::platformName() == QStringLiteral("windows")) {
        qApp->installEventFilter(new WindowCaptions(qApp));
    }
#endif
}

} // namespace visionpro::ui
