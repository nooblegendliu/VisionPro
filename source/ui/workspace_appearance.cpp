#include "workspace_appearance.hpp"

#include <QApplication>
#include <QEvent>
#include <QPalette>
#include <QPointer>
#include <QSettings>
#include <QStyleHints>
#include <QToolTip>

namespace visionpro::ui {
namespace {

// Text, solid markers and selected surfaces need different orange tones.
// The workflow canvas stays dark in both modes, like the image workspace.
const WorkspaceColors light{
    .window = 0xf3f3f4, .surface = 0xffffff, .text = 0x242527, .secondary = 0x575a5e,
    .button = 0xeeeeef, .border = 0xc8c9cb, .highlight = 0xf9dbc7, .highlightedText = 0x392313,
    .accent = 0xa34200, .canvas = 0x343537, .grid = 0x404143, .node = 0xeeeeef,
    .nodeText = 0x242527, .nodeBorder = 0xadafb1, .nodePortFilled = 0xc85400, .selection = 0xd45b00,
    .connection = 0xff9749, .connectionSelected = 0xffe4c5, .positive = 0x167045, .negative = 0xaa3028,
    .disabled = 0x737579, .warning = 0x855307, .error = 0xb32c30,
};

const WorkspaceColors dark{
    .window = 0x242527, .surface = 0x2d2e30, .text = 0xeeeeee, .secondary = 0xbfc1c4,
    .button = 0x393b3d, .border = 0x525457, .highlight = 0x70401e, .highlightedText = 0xfff6ee,
    .accent = 0xffae6b, .canvas = 0x1e1f21, .grid = 0x2e2f31, .node = 0x3c3d3f,
    .nodeText = 0xeeeeee, .nodeBorder = 0x818387, .nodePortFilled = 0xffa45c, .selection = 0xff913b,
    .connection = 0xff9749, .connectionSelected = 0xffe4c5, .positive = 0x89d5a7, .negative = 0xff9d93,
    .disabled = 0x929498, .warning = 0xf1c779, .error = 0xffaaa5,
};

QSettings user_settings()
{
    return QSettings(QSettings::defaultFormat(), QSettings::UserScope,
        QStringLiteral("VisionPro"), QStringLiteral("VisionPro"));
}

QPalette widget_palette(const WorkspaceColors& c, bool isDark)
{
    QPalette palette;
    palette.setColor(QPalette::Window, c.window);
    palette.setColor(QPalette::Base, c.surface);
    palette.setColor(QPalette::AlternateBase, c.button);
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

} // namespace

WorkspaceAppearance& WorkspaceAppearance::instance()
{
    static QPointer<WorkspaceAppearance> current;
    if (!current) {
        current = new WorkspaceAppearance(qApp);
        current->initialize();
    }
    return *current;
}

WorkspaceAppearance::WorkspaceAppearance(QObject* parent) : QObject(parent) {}

void WorkspaceAppearance::initialize()
{
    const auto saved = user_settings().value(QStringLiteral("appearance/mode")).toString();
    if (saved == QStringLiteral("dark")) { mode_ = AppearanceMode::Dark; }
    else if (saved == QStringLiteral("light")) { mode_ = AppearanceMode::Light; }

    platformDefaultDark_ = QApplication::palette().window().color().lightness() < 128;
    // Fusion consistently uses the application palette for menus, editors and scrollbars.
    QApplication::setStyle(QStringLiteral("Fusion"));
    connect(qApp->styleHints(), &QStyleHints::colorSchemeChanged, this, &WorkspaceAppearance::applyScheme);
    // Windows resets Qt's separate tooltip palette after delivering the scheme signal.
    connect(qApp->styleHints(), &QStyleHints::colorSchemeChanged, this, [] {
        QToolTip::setPalette(QApplication::palette());
    }, Qt::QueuedConnection);
    requestScheme();
}

void WorkspaceAppearance::setMode(AppearanceMode mode)
{
    if (mode == mode_) { return; }
    mode_ = mode;
    const auto value = mode == AppearanceMode::System ? QStringLiteral("system")
        : mode == AppearanceMode::Dark ? QStringLiteral("dark") : QStringLiteral("light");
    user_settings().setValue(QStringLiteral("appearance/mode"), value);
    requestScheme();
    emit modeChanged(mode_);
}

void WorkspaceAppearance::requestScheme()
{
    // Native file and color pickers can use the OS appearance despite an app override.
    QCoreApplication::setAttribute(Qt::AA_DontUseNativeDialogs, mode_ != AppearanceMode::System);
    auto* hints = qApp->styleHints();
    switch (mode_) {
    case AppearanceMode::System: hints->unsetColorScheme(); break;
    case AppearanceMode::Light: hints->setColorScheme(Qt::ColorScheme::Light); break;
    case AppearanceMode::Dark: hints->setColorScheme(Qt::ColorScheme::Dark); break;
    }
    applyScheme(hints->colorScheme());
    QToolTip::setPalette(QApplication::palette());
}

void WorkspaceAppearance::applyScheme(Qt::ColorScheme scheme)
{
    const bool isDark = mode_ == AppearanceMode::System
        ? (scheme == Qt::ColorScheme::Unknown ? platformDefaultDark_ : scheme == Qt::ColorScheme::Dark)
        : mode_ == AppearanceMode::Dark;
    if (paletteApplied_ && dark_ == isDark) { return; }
    dark_ = isDark;
    paletteApplied_ = true;
    const auto palette = widget_palette(dark_ ? dark : light, dark_);
    QApplication::setPalette(palette);
    // Qt posts this event to each window. Let its controls adopt the palette
    // before repainting cached nodes, tool icons and existing history rows.
    QCoreApplication::sendPostedEvents(nullptr, QEvent::ApplicationPaletteChange);
    emit colorsChanged();
}

bool workspace_is_dark() { return WorkspaceAppearance::instance().isDark(); }
const WorkspaceColors& workspace_colors() { return workspace_is_dark() ? dark : light; }

} // namespace visionpro::ui
