#include "workspace_toolbox.hpp"
#include "canvas_overview.hpp"
#include "prototype_icons.hpp"
#include "workspace_appearance.hpp"
#include "toolbox_catalog.hpp"
#include "workspace_style.hpp"

#include <QApplication>
#include <QButtonGroup>
#include <QDragEnterEvent>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QScrollArea>
#include <QScrollBar>
#include <QMimeData>
#include <QMouseEvent>
#include <QSignalBlocker>
#include <QSlider>
#include <QPainter>
#include <QToolButton>
#include <QVBoxLayout>

#include <algorithm>
#include <cmath>
#include <map>
#include <optional>
#include <utility>

namespace visionpro::ui {
namespace {

const QString mime_type = QStringLiteral("application/x-visionpro-tool-type");
constexpr int panel_width = 199;

struct PaletteSection {
    const char* title;
    const char* icon;
    ToolboxCategory category;
};
constexpr PaletteSection palette_sections[] = {
    {QT_TR_NOOP("采集"), "Camera", ToolboxCategory::Acquisition},
    {QT_TR_NOOP("定位"), "Crosshair", ToolboxCategory::Location},
    {QT_TR_NOOP("测量"), "Measure", ToolboxCategory::Measurement},
    {QT_TR_NOOP("识别"), "ScanLine", ToolboxCategory::Recognition},
    {QT_TR_NOOP("缺陷检测"), "ScanSearch", ToolboxCategory::Defect},
    {QT_TR_NOOP("深度学习"), "Network", ToolboxCategory::DeepLearning},
    {QT_TR_NOOP("标定"), "Target", ToolboxCategory::Calibration},
    {QT_TR_NOOP("坐标转换"), "Axes", ToolboxCategory::Coordinates},
    {QT_TR_NOOP("图像处理"), "Sun", ToolboxCategory::ImageProcessing},
    {QT_TR_NOOP("颜色处理"), "Drops", ToolboxCategory::Color},
    {QT_TR_NOOP("逻辑工具"), "Branch", ToolboxCategory::Logic},
    {QT_TR_NOOP("通信"), "MessagesSquare", ToolboxCategory::Communication},
    {QT_TR_NOOP("变量"), "Braces", ToolboxCategory::Variables}
};

class CategoryButton final : public QToolButton {
public:
    CategoryButton(const QString& glyph, bool available, QWidget* parent)
        : QToolButton(parent), normal_(prototype_icon(glyph, QColor(available ? 0xc7c9cc : 0x929497))),
          highlighted_(prototype_icon(glyph, Qt::white))
    {
        setIcon(normal_);
    }

protected:
    void enterEvent(QEnterEvent* event) override
    {
        setIcon(highlighted_);
        QToolButton::enterEvent(event);
    }

    void leaveEvent(QEvent* event) override
    {
        setIcon(normal_);
        QToolButton::leaveEvent(event);
    }

private:
    QIcon normal_;
    QIcon highlighted_;
};

class ToolTile final : public QToolButton {
    Q_OBJECT
public:
    explicit ToolTile(QWidget* parent) : QToolButton(parent)
    {
        setCheckable(true);
        setAutoRaise(true);
        setFocusPolicy(Qt::StrongFocus);
        setIconSize({18, 18});
        setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
    }

    QSize sizeHint() const override { return {panel_width - 2, std::max(18, fontMetrics().height()) + 16}; }
    QSize minimumSizeHint() const override { return {0, sizeHint().height()}; }
    bool is_dragging() const { return dragging_; }

signals:
    void activated();
    void dropped(QPoint global_position);

protected:
    void paintEvent(QPaintEvent*) override
    {
        QPainter painter(this);
        if (underMouse() || isDown() || isChecked()) { painter.fillRect(rect(), QColor(0x505357)); }
        if (isChecked()) { painter.fillRect(0, 0, 2, height(), QColor(0xeb8213)); }
        if (hasFocus()) {
            painter.setPen(QColor(0xffae6b));
            painter.drawRect(rect().adjusted(1, 1, -2, -2));
        }
        const int side = iconSize().height();
        icon().paint(&painter, QRect(12, (height() - side) / 2, side, side), Qt::AlignCenter,
            isEnabled() ? QIcon::Normal : QIcon::Disabled);
        const auto label = rect().adjusted(22 + side, 0, -10, 0);
        painter.setPen(isEnabled() ? QColor(0xf2f3f4) : QColor(0xabadb1));
        painter.drawText(label, Qt::AlignLeft | Qt::AlignVCenter,
            fontMetrics().elidedText(text(), Qt::ElideRight, label.width()));
    }

    void mousePressEvent(QMouseEvent* event) override
    {
        if (event->button() == Qt::LeftButton) { press_point_ = event->position().toPoint(); }
        QToolButton::mousePressEvent(event);
    }

    void mouseMoveEvent(QMouseEvent* event) override
    {
        if (press_point_ && event->buttons().testFlag(Qt::LeftButton)
            && (event->position().toPoint() - *press_point_).manhattanLength() >= QApplication::startDragDistance()) {
            press_point_.reset();
            setChecked(true);
            setDown(false);
            dragging_ = true;
            setCursor(Qt::DragCopyCursor);
        }
        if (dragging_) { event->accept(); }
        else { QToolButton::mouseMoveEvent(event); }
    }

    void mouseReleaseEvent(QMouseEvent* event) override
    {
        press_point_.reset();
        if (dragging_ && event->button() == Qt::LeftButton) {
            dragging_ = false;
            unsetCursor();
            emit dropped(event->globalPosition().toPoint());
            event->accept();
            return;
        }
        QToolButton::mouseReleaseEvent(event);
    }

    void mouseDoubleClickEvent(QMouseEvent* event) override
    {
        if (event->button() == Qt::LeftButton) {
            press_point_.reset();
            setChecked(true);
            emit activated();
            event->accept();
        } else { QToolButton::mouseDoubleClickEvent(event); }
    }

    void keyPressEvent(QKeyEvent* event) override
    {
        if (event->key() == Qt::Key_Escape && dragging_) {
            cancel_drag();
            event->accept();
            return;
        }
        if (event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter) {
            setChecked(true);
            if (!event->isAutoRepeat()) { emit activated(); }
            event->accept();
        } else { QToolButton::keyPressEvent(event); }
    }

private:
    void cancel_drag()
    {
        press_point_.reset();
        dragging_ = false;
        unsetCursor();
        setDown(false);
    }

    bool event(QEvent* event) override
    {
        if (dragging_ && (event->type() == QEvent::UngrabMouse || event->type() == QEvent::Hide
            || event->type() == QEvent::WindowDeactivate || (event->type() == QEvent::EnabledChange && !isEnabled()))) {
            cancel_drag();
        }
        return QToolButton::event(event);
    }

    std::optional<QPoint> press_point_;
    bool dragging_{};
};

} // namespace

WorkspaceToolbox::WorkspaceToolbox(const core::ToolRegistry& registry, QWidget* parent)
    : QWidget(parent), selection_(new QButtonGroup(this)), rail_(new QWidget(this)), drawer_(new QWidget(this))
{
    setObjectName(QStringLiteral("toolList"));
    rail_->setObjectName(QStringLiteral("toolCategoryRail"));
    rail_->setAccessibleName(tr("模块箱"));
    rail_->setStyleSheet(QStringLiteral(R"(
        #toolCategoryRail, #categoryList, QScrollArea { background: #202123; }
        #toolCategoryRail { border-right: 1px solid #191a1d; }
        QToolButton { background: transparent; border: none; border-left: 2px solid transparent; }
        QToolButton:hover, QToolButton:checked { background: #393a3d; border-left-color: #eb8213; }
        QToolButton:focus { outline: 1px solid #ffae6b; outline-offset: -2px; }
    )"));
    auto* rail_layout = new QVBoxLayout(rail_);
    rail_layout->setContentsMargins(0, 3, 0, 3);
    rail_layout->setSpacing(0);
    const auto scroll = [](QWidget* parent) {
        auto* area = new QScrollArea(parent);
        area->setWidgetResizable(true);
        area->setFrameShape(QFrame::NoFrame);
        area->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        area->setFocusPolicy(Qt::NoFocus);
        area->verticalScrollBar()->setStyleSheet(QStringLiteral(R"(
            QScrollBar:vertical { background: #292a2e; width: 5px; }
            QScrollBar::handle:vertical { background: #74777b; min-height: 20px; }
            QScrollBar::add-line:vertical, QScrollBar::sub-line:vertical { height: 0; }
        )"));
        return area;
    };
    auto* categories = scroll(rail_);
    rail_layout->addWidget(categories, 1);
    auto* category_list = new QWidget;
    category_list->setObjectName("categoryList");
    category_list->setMaximumHeight(static_cast<int>(std::size(palette_sections)) * 54 - 1);
    auto* rail_buttons = new QVBoxLayout(category_list);
    rail_buttons->setContentsMargins(0, 0, 0, 0);
    rail_buttons->setSpacing(1);
    categories->setWidget(category_list);
    if (!parent) { rail_layout->addWidget(make_search_button(rail_)); }

    drawer_->setObjectName(QStringLiteral("toolDrawer"));
    drawer_->setStyleSheet(QStringLiteral(R"(
        #toolDrawer { background: #393b3f; border: 1px solid #1f2123; }
        #toolDrawerHeading { background: #292a2e; }
        #toolDrawerHeading QLabel { color: white; }
        #toolDrawerHeading QToolButton {
            background: transparent; border: 1px solid transparent; padding: 3px;
        }
        #toolDrawerHeading QToolButton:hover, #toolDrawerHeading QToolButton:checked { background: #505357; }
        #toolDrawerHeading QToolButton:checked { border-bottom-color: #eb8213; }
        #toolDrawerHeading QToolButton:focus, QLineEdit:focus { border-color: #ffae6b; }
        QLineEdit { background: #393b3f; color: #fafafa; border: 1px solid #6b6e73; padding: 2px; }
        QScrollArea, #toolDrawerList { background: #393b3f; }
        QLabel { color: #c4c6cb; }
    )"));
    drawer_->hide();
    auto* drawer_layout = new QVBoxLayout(drawer_);
    drawer_layout->setContentsMargins(0, 0, 0, 4);
    drawer_layout->setSpacing(0);
    auto* heading = new QWidget(drawer_);
    heading->setObjectName(QStringLiteral("toolDrawerHeading"));
    auto* actions = new QHBoxLayout(heading);
    actions->setContentsMargins(12, 4, 6, 4);
    actions->setSpacing(2);
    title_ = new QLabel(heading);
    title_->setFont(workspace_font(WorkspaceText::Category));
    actions->addWidget(title_, 1);
    search_ = new QLineEdit(heading);
    search_->setObjectName(QStringLiteral("toolSearch"));
    search_->setPlaceholderText(tr("搜索模块…"));
    search_->setClearButtonEnabled(true);
    search_->setAccessibleName(tr("搜索模块"));
    search_->installEventFilter(this);
    actions->addWidget(search_, 1);
    const auto header_button = [&](const char* name, const char* icon, const QString& label) {
        auto* button = new QToolButton(heading);
        button->setObjectName(QString::fromLatin1(name));
        button->setIcon(prototype_icon(QString::fromLatin1(icon), QColor(0xe1e3e6)));
        button->setToolTip(label);
        button->setAccessibleName(label);
        button->setFocusPolicy(Qt::StrongFocus);
        button->installEventFilter(this);
        actions->addWidget(button);
        return button;
    };
    pin_ = header_button("pinToolDrawer", "Pin", tr("固定或取消固定模块箱"));
    pin_->setCheckable(true);
    connect(pin_, &QToolButton::toggled, this, [this](bool pinned) {
        emit drawerChanged(pinned && !drawer_->isHidden());
        position_drawer();
    });
    auto* close = header_button("closeToolDrawer", "X", tr("关闭模块箱"));
    connect(close, &QToolButton::clicked, this, &WorkspaceToolbox::close_drawer);
    drawer_layout->addWidget(heading);
    tools_ = scroll(drawer_);
    tools_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Ignored);
    drawer_layout->addWidget(tools_, 1);
    auto* content = new QWidget;
    content->setObjectName("toolDrawerList");
    auto* list = new QVBoxLayout(content);
    list->setContentsMargins(0, 0, 0, 0);
    list->setSpacing(0);
    tools_->setWidget(content);
    struct TileSpec {
        QString id;
        QString original;
        QString status;
        ToolboxEntry entry;
    };
    std::map<ToolboxCategory, std::vector<TileSpec>> groups;
    for (const auto& tool : registry.descriptors()) {
        auto entry = toolbox_entry(tool);
        groups[entry.category].push_back({QString::fromUtf8(tool.id.text()), QString::fromStdString(tool.display_name),
            tr("正式节点"), std::move(entry)});
    }
    for (const auto* type : {"@group", "@loop"}) {
        auto entry = toolbox_entry(type, {});
        groups[entry.category].push_back({QString::fromUtf8(type), {}, tr("结构节点"), std::move(entry)});
    }
    for (const auto& section : palette_sections) {
        const auto title = tr(section.title);
        const auto icon = QString::fromLatin1(section.icon);
        const auto& tiles = groups[section.category];
        auto* header = new CategoryButton(icon, !tiles.empty(), category_list);
        header->setText(title);
        header->setAccessibleName(title);
        header->setToolTip(tiles.empty() ? tr("%1 · 暂无可用模块").arg(title) : tr("%1（%2 个模块）").arg(title).arg(tiles.size()));
        header->setIconSize({22, 22});
        header->setToolButtonStyle(Qt::ToolButtonIconOnly);
        header->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Expanding);
        header->setMinimumHeight(32);
        header->setMaximumHeight(53);
        header->setFocusPolicy(Qt::StrongFocus);
        header->setCheckable(true);
        header->installEventFilter(this);
        rail_buttons->addWidget(header, 1);
        auto* label = new QLabel(title, content);
        label->setMargin(6);
        label->setFont(workspace_font(WorkspaceText::Secondary));
        list->addWidget(label);
        const auto index = sections_.size();
        sections_.push_back({header, label, {}});
        connect(header, &QToolButton::clicked, this, [this, index] {
            const bool closing = category_ == index;
            category_ = closing ? std::nullopt : std::optional{index};
            browsing_all_ = false;
            const QSignalBlocker block(search_);
            search_->clear();
            update_sections();
        });
        for (const auto& [id, original, status, entry] : tiles) {
            auto* tile = new ToolTile(content);
            tile->installEventFilter(this);
            tile->setText(entry.name);
            tile->setAccessibleName(entry.name);
            tile->setAccessibleDescription(status + tr("。双击或 Enter 添加，拖动定位。"));
            const QColor ink(0x7fe994);
            tile->setIcon(prototype_icon(entry.glyph, ink));
            tile->setProperty("toolType", id);
            QStringList tip{entry.name, status};
            if (!original.isEmpty() && original != entry.name) { tip << original; }
            tip << id;
            tile->setToolTip(tip.join(u'\n'));
            list->addWidget(tile);
            selection_->addButton(tile);
            sections_.back().tiles.push_back(tile);
            connect(tile, &ToolTile::activated, this, &WorkspaceToolbox::toolActivated);
            connect(tile, &ToolTile::dropped, this, [this, tile](QPoint position) { emit toolDropped(tile, position); });
        }
    }
    empty_ = new QLabel(content);
    empty_->setObjectName(QStringLiteral("toolDrawerEmpty"));
    empty_->setMargin(9);
    empty_->setWordWrap(true);
    list->addWidget(empty_);
    list->addStretch();
    hint_ = new QLabel(tr("双击或 Enter 添加，拖动定位"), drawer_);
    hint_->setMargin(7);
    hint_->setWordWrap(true);
    hint_->setFont(workspace_font(WorkspaceText::Secondary));
    drawer_layout->addWidget(hint_);
    connect(search_, &QLineEdit::textChanged, this, &WorkspaceToolbox::filter);
    connect(categories->verticalScrollBar(), &QScrollBar::valueChanged, this, &WorkspaceToolbox::place_panel);
    update_sections();
    connect(selection_, &QButtonGroup::buttonToggled, this, [this](QAbstractButton*, bool checked) {
        if (checked) { emit selectionChanged(); }
    });
}

QToolButton* WorkspaceToolbox::make_search_button(QWidget* owner)
{
    auto* button = new QToolButton(owner);
    button->setObjectName(QStringLiteral("searchToolbox"));
    button->setIcon(prototype_icon(QStringLiteral("Search"), QColor(0xc7c9cc)));
    button->setIconSize({16, 16});
    button->setFixedSize(32, 24);
    button->setStyleSheet(QStringLiteral(R"(
        QToolButton { background: #35373b; border: none; }
        QToolButton:hover { background: #505357; }
        QToolButton:focus { border: 1px solid #ffae6b; }
    )"));
    button->setText(tr("搜索"));
    button->setToolTip(tr("搜索模块"));
    button->setAccessibleName(button->toolTip());
    button->setFocusPolicy(Qt::StrongFocus);
    button->setEnabled(isEnabled());
    button->installEventFilter(this);
    connect(button, &QToolButton::clicked, this, [this] {
        browsing_all_ = !browsing_all_;
        category_.reset();
        const QSignalBlocker block(search_);
        search_->clear();
        update_sections();
        if (browsing_all_) { search_->setFocus(Qt::ShortcutFocusReason); }
    });
    search_button_ = button;
    return button;
}

QString WorkspaceToolbox::selected_type() const
{
    const auto* selected = selection_->checkedButton();
    return selected && selected->isVisibleTo(this) ? selected->property("toolType").toString() : QString{};
}

bool WorkspaceToolbox::eventFilter(QObject* watched, QEvent* event)
{
    if (slot_ && (watched == slot_ || watched == slot_->parentWidget())) {
        if (event->type() == QEvent::Move || event->type() == QEvent::Resize || event->type() == QEvent::Show) {
            position_drawer();
        }
        return false;
    }
    if ((event->type() == QEvent::ShortcutOverride || event->type() == QEvent::KeyPress) && !drawer_->isHidden()) {
        const auto* key = static_cast<QKeyEvent*>(event);
        if (key->key() == Qt::Key_Escape && key->modifiers() == Qt::NoModifier) {
            if (event->type() == QEvent::ShortcutOverride) {
                // Only claim Escape when a toolbox control receives it, including during a tile drag.
                event->accept();
                return true;
            }
            if (const auto* tile = qobject_cast<ToolTile*>(watched); tile && tile->is_dragging()) {
                return false;
            }
            close_drawer();
            event->accept();
            return true;
        }
    }
    return QWidget::eventFilter(watched, event);
}

void WorkspaceToolbox::close_drawer()
{
    auto* focus = category_ ? sections_[*category_].header : search_button_.data();
    category_.reset();
    browsing_all_ = false;
    const QSignalBlocker block(search_);
    search_->clear();
    update_sections();
    if (focus) { focus->setFocus(Qt::ShortcutFocusReason); }
}

void WorkspaceToolbox::filter(const QString& query)
{
    if (query != search_->text()) {
        search_->setText(query);
        return;
    }
    update_sections();
}

void WorkspaceToolbox::attach_to_slot(QWidget& slot)
{
    slot_ = &slot;
    slot_->installEventFilter(this);
    slot_->parentWidget()->installEventFilter(this);
    position_drawer();
}

void WorkspaceToolbox::position_drawer()
{
    if (slot_) {
        const auto origin = slot_->mapTo(parentWidget(), QPoint{});
        const int width = pinned() || drawer_->isHidden() ? slot_->width() : rail_width + panel_width;
        setGeometry(QRect(origin, QSize(std::min(width, parentWidget()->width() - origin.x()), slot_->height())));
        raise();
    }
    place_panel();
}

void WorkspaceToolbox::resizeEvent(QResizeEvent* event)
{
    QWidget::resizeEvent(event);
    rail_->setGeometry(0, 0, rail_width, height());
    place_panel();
}

void WorkspaceToolbox::changeEvent(QEvent* event)
{
    QWidget::changeEvent(event);
    if (event->type() == QEvent::EnabledChange && search_button_) { search_button_->setEnabled(isEnabled()); }
}

void WorkspaceToolbox::place_panel()
{
    if (drawer_->isHidden()) {
        clearMask();
        return;
    }
    const int room = std::max(0, width() - rail_width);
    const int width = docked() ? room : std::min(panel_width, room);
    int top = 0;
    int extent = height();
    if (!pinned() && category_ && !title_->isHidden()) {
        const auto* header = sections_[*category_].header;
        const int desired = title_->parentWidget()->sizeHint().height() + tools_->widget()->sizeHint().height()
            + (hint_->isHidden() ? 0 : hint_->sizeHint().height()) + 6;
        extent = std::min(desired, height());
        top = std::clamp(header->mapTo(this, QPoint{}).y(), 0, std::max(0, height() - extent - 4));
    }
    drawer_->setGeometry(rail_width, top, width, extent);
    // Only the floating panel covers the canvas. The space above and below still accepts drops.
    if (slot_ && !pinned()) { setMask(QRegion(rail_->geometry()).united(drawer_->geometry())); }
    else { clearMask(); }
}

bool WorkspaceToolbox::pinned() const { return pin_->isChecked(); }

void WorkspaceToolbox::set_pinned(bool pinned)
{
    category_.reset();
    browsing_all_ = pinned;
    search_->clear();
    pin_->setChecked(pinned);
    update_sections();
}

void WorkspaceToolbox::set_drawer_width(int width) { drawer_width_ = std::max(240, width); }

void WorkspaceToolbox::update_sections()
{
    const auto term = search_->text().trimmed();
    const bool searching = !term.isEmpty();
    const bool listing = searching || browsing_all_;
    const bool open = listing || category_.has_value();
    search_->setVisible(listing);
    title_->setVisible(!listing);
    if (category_) { title_->setText(sections_[*category_].header->text()); }
    bool found = false;
    for (std::size_t i = 0; i < sections_.size(); ++i) {
        auto& section = sections_[i];
        const bool selected = category_ == i;
        const bool by_name = section.header->text().contains(term, Qt::CaseInsensitive);
        section.header->setChecked(selected);
        bool shown = false;
        for (auto* tile : section.tiles) {
            const bool visible = (selected || listing) && (by_name || tile->toolTip().contains(term, Qt::CaseInsensitive));
            tile->setVisible(visible);
            shown |= visible;
        }
        section.label->setVisible(listing && shown);
        found |= shown;
    }
    empty_->setText(searching ? tr("没有匹配的模块") : tr("此分类暂无可用模块"));
    empty_->setVisible(!found);
    hint_->setVisible(found);
    tools_->verticalScrollBar()->setValue(0);
    const bool was_open = !drawer_->isHidden();
    drawer_->setVisible(open);
    if (was_open != open) {
        emit drawerChanged(open && pinned());
    }
    position_drawer();
    emit selectionChanged();
}

bool WorkspaceToolbox::accepts_drag(const QObject* source, const QMimeData* payload) const
{
    const auto* tile = qobject_cast<const QAbstractButton*>(source);
    return tile && tile->group() == selection_ && tile->isEnabled() && tile->isVisibleTo(this)
        && payload && payload->hasFormat(mime_type)
        && payload->data(mime_type) == tile->property("toolType").toString().toUtf8();
}

WorkflowCanvas::WorkflowCanvas(QtNodes::BasicGraphicsScene* scene, WorkspaceToolbox* toolbox, AddTool add)
    : QtNodes::GraphicsView(scene), toolbox_(toolbox), add_(std::move(add)), zoom_controls_(new QFrame(this)),
      zoom_slider_(new QSlider(Qt::Horizontal, zoom_controls_)), search_button_(toolbox_->make_search_button(this)),
      overview_(new CanvasOverview(*this, *scene))
{
    setAcceptDrops(true);
    setBackgroundBrush(workspace_colors().canvas);
    setResizeAnchor(QGraphicsView::AnchorViewCenter);
    zoom_controls_->setAutoFillBackground(true);
    zoom_controls_->setObjectName("canvasZoomControls");
    zoom_controls_->setStyleSheet(QStringLiteral(R"(
        #canvasZoomControls { background: #282a2d; border: 1px solid #57595d; border-radius: 3px; }
        QLabel, QToolButton { color: #eeeeef; }
        QToolButton { background: transparent; border: 1px solid transparent; padding: 3px; }
        QToolButton:hover, QToolButton:focus { background: #47494d; border-color: #ff913b; }
        QSlider::groove:horizontal { height: 3px; background: #72767c; }
        QSlider::sub-page:horizontal { background: #ff913b; }
        QSlider::handle:horizontal { background: #eeeeef; width: 10px; margin: -4px 0; border-radius: 4px; }
        QSlider::handle:horizontal:focus { background: #ff913b; }
    )"));
    auto* row = new QHBoxLayout(zoom_controls_);
    row->setContentsMargins(3, 1, 3, 1);
    row->setSpacing(1);
    const auto button = [&](const char* name, const QString& text, const QString& description) {
        auto* item = new QToolButton(zoom_controls_);
        item->setObjectName(QString::fromLatin1(name));
        item->setText(text);
        item->setAccessibleName(description);
        item->setToolTip(description);
        item->setAutoRaise(true);
        row->addWidget(item);
        return item;
    };
    auto* smaller = button("canvasZoomOut", QStringLiteral("−"), tr("缩小流程画布"));
    zoom_slider_->setObjectName(QStringLiteral("canvasZoomSlider"));
    zoom_slider_->setAccessibleName(tr("流程画布缩放百分比"));
    zoom_slider_->setToolTip(tr("仅缩放流程画布"));
    zoom_slider_->setRange(30, 200);
    zoom_slider_->setSingleStep(5);
    zoom_slider_->setValue(100);
    zoom_slider_->setFixedWidth(94);
    row->addWidget(zoom_slider_);
    auto* scale = new QLabel(QStringLiteral("100%"), zoom_controls_);
    scale->setObjectName(QStringLiteral("canvasZoomPercent"));
    scale->setAlignment(Qt::AlignCenter);
    scale->setMinimumWidth(scale->fontMetrics().horizontalAdvance(QStringLiteral("200%")));
    row->addWidget(scale);
    auto* larger = button("canvasZoomIn", QStringLiteral("+"), tr("放大流程画布"));
    auto* actual = button("canvasActualSize", QStringLiteral("1:1"), tr("恢复 100% 编辑倍率"));
    auto* fit = button("canvasFitAll", tr("全图"), tr("适应全图"));
    const auto zoom_at_center = [this](bool in) {
        const auto center = view_center();
        if (in) { scaleUp(); } else { scaleDown(); }
        centerOn(center);
    };
    connect(smaller, &QToolButton::clicked, this, [zoom_at_center] { zoom_at_center(false); });
    connect(larger, &QToolButton::clicked, this, [zoom_at_center] { zoom_at_center(true); });
    connect(actual, &QToolButton::clicked, this, [this] {
        restore_view(1.0, view_center());
    });
    connect(fit, &QToolButton::clicked, this, &WorkflowCanvas::fit_workflow);
    connect(zoom_slider_, &QSlider::valueChanged, this, [this](int percent) {
        restore_view(percent / 100.0, view_center());
    });
    connect(this, &WorkflowCanvas::scaleChanged, scale, [this, scale](double factor) {
        const auto percent = qRound(100 * factor);
        const QSignalBlocker blocker(zoom_slider_);
        zoom_slider_->setMinimum(std::clamp(percent, 1, 30));
        zoom_slider_->setValue(percent);
        scale->setText(QObject::tr("%1%").arg(factor < 0.01 ? QStringLiteral("<1") : QString::number(percent)));
    });
    connect(toolbox_, &WorkspaceToolbox::toolDropped, this, [this](const QObject* source, QPoint global_position) {
        auto* target = QApplication::widgetAt(global_position);
        if (!target || (target != viewport() && !viewport()->isAncestorOf(target))) { return; }
        QMimeData payload;
        payload.setData(mime_type, source->property("toolType").toString().toUtf8());
        drop_tool(source, &payload, viewport()->mapFromGlobal(global_position));
    });
}

void WorkflowCanvas::open_at_actual_size(const QRectF& entry)
{
    if (!isVisible()) {
        pending_entry_ = entry;
        return;
    }
    restore_view(1.0, scene()->itemsBoundingRect().center());
    if (!entry.isEmpty()) { ensureVisible(entry, 24, 24); }
}

QPointF WorkflowCanvas::view_center() const
{
    return viewportTransform().inverted().map(QRectF(viewport()->rect()).center());
}

void WorkflowCanvas::restore_view(qreal scale, QPointF center)
{
    pending_entry_.reset();
    // An explicit overview of a large graph may fall below the usual wheel limit.
    setScaleRange(std::min(scale, 0.3), 2.0);
    setupScale(scale);
    centerOn(center);
}

void WorkflowCanvas::fit_workflow()
{
    const QRectF bounds = scene()->itemsBoundingRect().adjusted(-18, -18, 18, 18);
    const int footer = zoom_controls_->sizeHint().height() + 8;
    const qreal scale = std::min({1.0, viewport()->width() / bounds.width(),
        (viewport()->height() - footer) / bounds.height()});
    if (scale > 0.0) { restore_view(scale, bounds.center() + QPointF(0, footer / (2 * scale))); }
}

void WorkflowCanvas::showEvent(QShowEvent* event)
{
    // QtNodes fits the whole scene on every show, discarding the user's zoom.
    QGraphicsView::showEvent(event);
    place_zoom_controls();
    if (const auto entry = pending_entry_) { open_at_actual_size(*entry); }
}

void WorkflowCanvas::resizeEvent(QResizeEvent* event)
{
    QGraphicsView::resizeEvent(event);
    place_zoom_controls();
}

void WorkflowCanvas::place_zoom_controls()
{
    // Viewport children scroll with the scene; this sibling stays in view coordinates.
    const QRect viewport_area = viewport()->geometry();
    search_button_->move(viewport_area.right() - search_button_->width() - 3, viewport_area.top() + 4);
    search_button_->raise();
    const QRect area = viewport()->geometry().adjusted(8, 8, -8, -8);
    zoom_slider_->setVisible(area.width() >= 320);
    QRect bar(QPoint{}, zoom_controls_->sizeHint());
    bar.moveBottomRight(area.bottomRight());
    zoom_controls_->setGeometry(bar);
    zoom_controls_->raise();
    overview_->place_above(bar, area);
}

void WorkflowCanvas::drawBackground(QPainter* painter, const QRectF& exposed)
{
    QGraphicsView::drawBackground(painter, exposed);
    const qreal pixel = 1.0 / getScale();
    const qreal step = 7.0 * pixel;
    painter->save();
    painter->setRenderHint(QPainter::Antialiasing, false);
    painter->setPen(QPen(workspace_colors().grid, pixel));
    for (qreal x = std::ceil(exposed.left() / step) * step; x < exposed.right(); x += step) {
        painter->drawLine(QLineF(x, exposed.top(), x, exposed.bottom()));
    }
    for (qreal y = std::ceil(exposed.top() / step) * step; y < exposed.bottom(); y += step) {
        painter->drawLine(QLineF(exposed.left(), y, exposed.right(), y));
    }
    painter->restore();
}

bool WorkflowCanvas::accepts(const QDropEvent& event) const
{
    return toolbox_->accepts_drag(event.source(), event.mimeData());
}

void WorkflowCanvas::dragEnterEvent(QDragEnterEvent* event)
{
    if (accepts(*event)) { event->acceptProposedAction(); }
    else { event->ignore(); }
}

void WorkflowCanvas::dragMoveEvent(QDragMoveEvent* event)
{
    if (accepts(*event)) { event->acceptProposedAction(); }
    else { event->ignore(); }
}

bool WorkflowCanvas::drop_tool(const QObject* source, const QMimeData* payload, QPoint viewport_position)
{
    if (!toolbox_->accepts_drag(source, payload)) { return false; }
    add_(QString::fromUtf8(payload->data(mime_type)), mapToScene(viewport_position));
    return true;
}

void WorkflowCanvas::dropEvent(QDropEvent* event)
{
    if (drop_tool(event->source(), event->mimeData(), event->position().toPoint())) { event->acceptProposedAction(); }
    else { event->ignore(); }
}

} // namespace visionpro::ui

#include "workspace_toolbox.moc"
