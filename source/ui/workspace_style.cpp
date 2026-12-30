#include "workspace_style.hpp"
#include "workspace_appearance.hpp"

#include <QFontDatabase>
#include <QMenu>
#include <QMenuBar>
#include <QPainter>
#include <QPalette>
#include <QSplitter>
#include <QStatusBar>
#include <QStringList>
#include <QTabBar>
#include <QTabWidget>
#include <QToolBar>

#include <algorithm>

namespace visionpro::ui {
namespace {

class WorkspaceTabBar final : public QTabBar {
public:
    using QTabBar::QTabBar;

protected:
    void paintEvent(QPaintEvent* event) override
    {
        QTabBar::paintEvent(event);
        if (currentIndex() < 0) { return; }
        auto underline = tabRect(currentIndex()).adjusted(3, 0, -3, 0);
        underline.setTop(underline.bottom() - 1);
        QPainter(this).fillRect(underline, palette().accent());
    }
};

class WorkspaceTabWidget final : public QTabWidget {
public:
    explicit WorkspaceTabWidget(QWidget* parent) : QTabWidget(parent)
    {
        setTabBar(new WorkspaceTabBar(this));
    }
};

} // namespace

QTabBar* make_workspace_tab_bar(QWidget* parent) { return new WorkspaceTabBar(parent); }
QTabWidget* make_workspace_tab_widget(QWidget* parent) { return new WorkspaceTabWidget(parent); }

QFont workspace_font(WorkspaceText role)
{
    auto font = QFontDatabase::systemFont(QFontDatabase::GeneralFont);
#ifdef Q_OS_WIN
    static const auto chinese_ui = QStringLiteral("Microsoft YaHei UI");
    static const bool available = QFontDatabase::hasFamily(chinese_ui);
    if (available) { font.setFamilies({chinese_ui, font.family()}); }
#endif
    const auto body = std::max(10.0, font.pointSizeF());
    font.setPointSizeF(body);
    font.setWeight(QFont::Normal);
    switch (role) {
    case WorkspaceText::Heading:
        font.setPointSizeF(body + 1);
        [[fallthrough]];
    case WorkspaceText::NodeTitle: font.setWeight(QFont::DemiBold); break;
    case WorkspaceText::Category: font.setWeight(QFont::Medium); break;
    case WorkspaceText::Secondary: font.setPointSizeF(body - 1); break;
    case WorkspaceText::Technical:
        font = QFontDatabase::systemFont(QFontDatabase::FixedFont);
        font.setPointSizeF(body - 1);
        break;
    case WorkspaceText::Body: break;
    }
    return font;
}

void style_context_menu(QMenu& menu)
{
    menu.setFont(workspace_font());
    menu.setPalette(configuration_palette());
    menu.setMinimumWidth(166);
    menu.setStyleSheet(QStringLiteral(R"(
        QMenu { background: #ffffff; color: #393b3e; border: 1px solid #c7c9cc; }
        QMenu::item { padding: 6px 28px 6px 20px; border-bottom: 1px solid transparent; }
        QMenu::item:selected:enabled { background: #e9e7e6; border-bottom-color: #ef7915; }
        QMenu::item:disabled { color: #83858a; }
        QMenu::separator { height: 1px; margin: 6px 5px; background: #d4d1ce; }
    )"));
}

void style_workspace_bars(QMenuBar& menu, QToolBar& commands, QStatusBar& status)
{
    menu.setStyleSheet(QStringLiteral(R"(
        QMenuBar { background: #202123; color: #d5d6d9; font-size: 13px; spacing: 2px; }
        QMenuBar::item { background: transparent; padding: 4px 12px; }
        QMenuBar::item:selected, QMenuBar::item:pressed { background: #424346; color: white; }
        QToolButton, #documentRole {
            color: #d5d6d9; background: transparent; border: 1px solid transparent;
            padding: 2px 7px; font-size: 12px;
        }
        #documentRole { border-left-color: #515253; border-right-color: #515253; }
        QToolButton:hover { background: #424346; }
        QToolButton:focus { border-color: #ff9e56; }
        #solutionName:disabled { color: #bfc1c4; }
        #closeWorkspace:hover { background: #c83422; }
    )"));
    commands.setStyleSheet(QStringLiteral(R"(
        QToolBar {
            background: #202123; border: none; border-top: 1px solid #383838;
            padding: 0 8px 0 4px; spacing: 2px;
        }
        QToolBar::separator { width: 1px; border-right: 1px dashed #69696a; margin: 10px 4px; }
        QToolButton {
            background: transparent; color: #f8f8f8; border: none; font-size: 13px;
            border-radius: 1px; padding: 0 4px; height: 34px; min-width: 24px;
        }
        #guideButton { color: #f3b87b; padding: 0 8px; }
        QToolButton:disabled { color: #979a9f; }
        QToolButton:hover { background: #424346; }
        QToolButton:pressed, QToolButton:checked { background: #44464a; border-bottom: 2px solid #ef8623; }
        QToolButton:focus { outline: 1px solid #ff9e56; }
    )"));
    status.setStyleSheet(QStringLiteral(R"(
        QStatusBar { background: #303235; color: #dedfe1; border-top: 1px solid #212225; }
        QStatusBar::item { border: none; }
        QLabel { color: #dedfe1; padding: 0 5px; }
        QToolButton {
            color: #dedfe1; background: transparent; border: 1px solid transparent; padding: 3px 7px;
        }
        QToolButton:hover, QToolButton:pressed { background: #4c4f53; }
        QToolButton:focus { border-color: #ff9e56; }
        QToolButton:disabled { color: #979a9f; }
    )"));
}

void style_debug_workspace(QSplitter& workspace)
{
    auto palette = workbench_palette();
    palette.setColor(QPalette::Window, QColor(0x3c3d3f));
    palette.setColor(QPalette::Base, QColor(0x393a3c));
    palette.setColor(QPalette::AlternateBase, QColor(0x424345));
    palette.setColor(QPalette::Button, QColor(0x393b3d));
    palette.setColor(QPalette::Mid, QColor(0x313234));
    palette.setColor(QPalette::Midlight, QColor(0x2a2b2d));
    palette.setColor(QPalette::Light, QColor(0x656769));
    palette.setColor(QPalette::Dark, QColor(0x222324));
    palette.setColor(QPalette::Highlight, QColor(0x595b5e));
    palette.setColor(QPalette::Accent, QColor(0xf47b20));
    palette.setColor(QPalette::HighlightedText, QColor(0xffffff));
    palette.setColor(QPalette::PlaceholderText, QColor(0xb2b5b8));
    workspace.setPalette(palette);
    workspace.setAutoFillBackground(true);
    workspace.setStyleSheet(QStringLiteral(R"(
        QSplitter#resultsSplitter::handle { background: #27282a; }
        QSplitter#resultsSplitter::handle:hover { background: #da742d; }
        QDockWidget#imagesDock, QDockWidget#moduleHistoryDock { border: none; }
        #workspaceImagesSurface, #workspaceResultsSurface { background: #3c3d3f; color: #ededed; }
        #workspacePanelHeader { background: #393b3d; border-bottom: 1px solid #292b2d; }
        #workspaceOutputTabs::tab, #workspaceResultTabs::tab {
            color: #e7e7e7; background: #393b3d; border-right: 1px solid #303234;
            border-bottom: 2px solid transparent; padding: 0 12px; min-height: 29px;
        }
        #workspaceOutputTabs::tab { min-width: 79px; }
        #workspaceResultTabs::tab { min-width: 51px; }
        #workspaceOutputTabs::tab:hover, #workspaceResultTabs::tab:hover { background: #4b4d4f; }
        #workspaceOutputTabs::tab:selected, #workspaceResultTabs::tab:selected {
            background: #5b5d60; border-bottom-color: #f47b20; color: white;
        }
        #collapseResults { border: none; background: transparent; padding: 4px; color: #c8c8c8; }
        #collapseResults:hover, #collapseResults:focus { background: #545658; }
        QTreeView, QTableView {
            border: 1px solid #303133; gridline-color: #38393b; outline: none;
            background: #3e3f41; alternate-background-color: #464749;
            color: #ededed; selection-background-color: #595b5e; selection-color: white;
        }
        QHeaderView::section {
            background: #38393b; color: #eeeeee; padding: 5px 7px;
            border: none; border-right: 1px solid #303133; border-bottom: 1px solid #303133;
        }
        #moduleHistoryTable QHeaderView { background: #38393b; }
        #moduleOutputTree QHeaderView::section { background: #66686b; border-color: #515357; }
        QTreeView::item { padding: 4px; border-bottom: 1px solid #38393b; }
        QTreeView::item:hover, QTableView::item:hover { background: #525457; }
        QTreeView::item:selected, QTableView::item:selected { background: #5b5c5e; color: white; border-bottom: 1px solid #f47b20; }
        #moduleOutputTree { border: none; background: #44474a; alternate-background-color: #414448; }
        #moduleOutputTree QPushButton, #copySourceReference {
            background: transparent; border: none; color: #d5d7da; padding: 1px 4px;
        }
        #moduleOutputTree QPushButton:hover, #copySourceReference:hover { color: #ff9647; background: #535659; }
        #sourceOutputReference { background: #252627; color: #e0e1e2; border: none; padding: 3px 6px; }
        #moduleHistoryDock QLabel, #resultContext, #currentDetectionResult,
        #moduleOutputOrigin, #imageSourceTitle { color: #ededed; }
        #moduleHelpScroll, #moduleHelpScroll > QWidget, #moduleHelp {
            background: #3c3d3f; color: #eeeeee; border: none;
        }
        #moduleHistoryDock QToolButton, #moduleHistoryDock QPushButton, #moduleHistoryDock QComboBox {
            color: #ededed; border: 1px solid #323336; background: #47484b; padding: 3px 7px;
        }
        #moduleHistoryDock QCheckBox { color: #ededed; }
        #moduleHistoryDock QToolButton:hover, #moduleHistoryDock QPushButton:hover { background: #5b5c60; }
        #moduleHistoryDock #collapseResults { background: transparent; border: none; }
        #moduleHistoryDock #collapseResults:hover { background: #55575a; }
        #blobColumnPicker::menu-indicator { width: 0; image: none; }
        #moduleHistoryDock QScrollBar:horizontal, #moduleOutputTree QScrollBar:horizontal {
            background: #343537; height: 10px; margin: 0;
        }
        #moduleHistoryDock QScrollBar::handle:horizontal, #moduleOutputTree QScrollBar::handle:horizontal {
            background: #707275; min-width: 20px; border-radius: 3px;
        }
        #moduleHistoryDock QScrollBar::add-line:horizontal, #moduleHistoryDock QScrollBar::sub-line:horizontal,
        #moduleOutputTree QScrollBar::add-line:horizontal, #moduleOutputTree QScrollBar::sub-line:horizontal { width: 0; }
        #resultContextMenu { background: #343638; color: #eeeeee; border: 1px solid #262728; padding: 3px; }
        #resultContextMenu::item { padding: 5px 24px; }
        #resultContextMenu::item:selected { background: #595b5e; color: white; }
        #moduleHistoryDock QScrollBar:vertical, #moduleOutputTree QScrollBar:vertical {
            background: #343537; width: 10px; margin: 0;
        }
        #moduleHistoryDock QScrollBar::handle:vertical, #moduleOutputTree QScrollBar::handle:vertical {
            background: #707275; min-height: 20px; border-radius: 3px;
        }
        #moduleHistoryDock QScrollBar::add-line:vertical, #moduleHistoryDock QScrollBar::sub-line:vertical,
        #moduleOutputTree QScrollBar::add-line:vertical, #moduleOutputTree QScrollBar::sub-line:vertical { height: 0; }
    )"));
}

} // namespace visionpro::ui
