#pragma once

#include <QtNodes/GraphicsView>
#include <QPointer>
#include <QWidget>

#include <visionpro/core/tool_registry.hpp>

#include <functional>
#include <optional>
#include <vector>

class QButtonGroup;
class QFrame;
class QGridLayout;
class QLabel;
class QLineEdit;
class QMenu;
class QMimeData;
class QScrollArea;
class QSlider;
class QToolButton;

namespace visionpro::ui {

class WorkspaceToolbox final : public QWidget {
    Q_OBJECT
public:
    explicit WorkspaceToolbox(const core::ToolRegistry& registry, QWidget* parent = nullptr);
    static constexpr int rail_width = 46;
    QToolButton* make_search_button(QWidget* owner);
    QString selected_type() const;
    void populate_tool_menu(QMenu& menu) const;
    void filter(const QString& query);
    void attach_to_slot(QWidget& slot);
    void close_drawer();
    bool accepts_drag(const QObject* source, const QMimeData* payload) const;

signals:
    void selectionChanged();
    void toolActivated();
    void toolDropped(const QObject* source, QPoint global_position);

private:
    bool eventFilter(QObject* watched, QEvent* event) override;
    void resizeEvent(QResizeEvent* event) override;
    void changeEvent(QEvent* event) override;
    struct Section {
        QToolButton* header;
        QLabel* label;
        std::vector<QToolButton*> tiles;
    };
    void update_sections();
    void position_drawer();
    int panel_width() const;
    void place_panel();
    std::vector<Section> sections_;
    QButtonGroup* selection_;
    QWidget* rail_;
    QWidget* drawer_;
    QPointer<QToolButton> search_button_;
    QPointer<QWidget> slot_;
    QLineEdit* search_;
    QLabel* title_;
    QLabel* empty_;
    QScrollArea* tools_;
    QGridLayout* grid_;
    std::optional<std::size_t> category_;
    bool browsing_all_{};
};

class CanvasOverview;

class WorkflowCanvas final : public QtNodes::GraphicsView {
public:
    using AddTool = std::function<void(const QString&, QPointF)>;
    WorkflowCanvas(QtNodes::BasicGraphicsScene* scene, WorkspaceToolbox* toolbox, AddTool add);
    bool drop_tool(const QObject* source, const QMimeData* payload, QPoint viewport_position);
    void open_at_actual_size(const QRectF& entry);
    QPointF view_center() const;
    void restore_view(qreal scale, QPointF center);

protected:
    void mouseMoveEvent(QMouseEvent* event) override;
    void dragEnterEvent(QDragEnterEvent* event) override;
    void dragMoveEvent(QDragMoveEvent* event) override;
    void dropEvent(QDropEvent* event) override;
    void showEvent(QShowEvent* event) override;
    void resizeEvent(QResizeEvent* event) override;
    void drawBackground(QPainter* painter, const QRectF& exposed) override;

private:
    bool accepts(const QDropEvent& event) const;
    void fit_workflow();
    void place_zoom_controls();
    WorkspaceToolbox* toolbox_;
    AddTool add_;
    std::optional<QRectF> pending_entry_;
    QFrame* zoom_controls_;
    QSlider* zoom_slider_;
    QToolButton* search_button_;
    CanvasOverview* overview_;
};

} // namespace visionpro::ui
