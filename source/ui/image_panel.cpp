#include "image_panel.hpp"
#include "preview_image.hpp"
#include "formatting_text.hpp"
#include "condition_result_model.hpp"
#include "module_display.hpp"
#include "workspace_appearance.hpp"
#include "workspace_style.hpp"
#include "workspace_icons.hpp"
#include <QKeyEvent>
#include <QMouseEvent>
#include <QStandardItemModel>
#include <QComboBox>
#include <QCache>
#include <QListView>
#include <QStyledItemDelegate>
#include <QStyle>
#include <QSignalBlocker>
#include <QRegularExpression>

#include <visionpro/core/schema_id_factory.hpp>
#include <visionpro/core/geometry_display.hpp>
#include <visionpro/core/id_factory.hpp>
#include <visionpro/infrastructure/region_text.hpp>
#include <visionpro/workflow/run.hpp>

#include <QHBoxLayout>
#include <QDialog>
#include <QMenu>
#include <QLabel>
#include <QPainter>
#include <QPushButton>
#include <QToolButton>
#include <QVBoxLayout>
#include <algorithm>

namespace visionpro::ui {
namespace {
using namespace core;
using workflow::NodeResult;

const DataValue* display_scalar(const DataValue& value, bool formatted)
{
    if (!formatted) { return &value; }
    const auto* scalar = value.type().kind() == TypeKind::Optional ? value.optional_value() : &value;
    if (const auto* list = scalar ? scalar->elements() : nullptr) {
        return list->empty() ? nullptr : &list->front();
    }
    return scalar;
}

std::optional<QPointF> text_position(const auto& display, const DisplayValueReader& read,
    const CoordinateSystemId& frame, bool formatted = false)
{
    const auto axis = [&](int fixed, const std::optional<workflow::IndexOutputReference>& bound) -> std::optional<double> {
        if (!bound) { return fixed; }
        const auto value = read ? read(*bound, {MeasurementUnit::Pixel, frame}) : std::nullopt;
        const auto* scalar = value ? display_scalar(*value, formatted) : nullptr;
        if (scalar && scalar->as_float64()) { return *scalar->as_float64(); }
        if (scalar && scalar->as_int64()) { return static_cast<double>(*scalar->as_int64()); }
        return {};
    };
    const auto x = axis(display.text_x, display.text_x_source);
    const auto y = axis(display.text_y, display.text_y_source);
    return x && y ? std::optional{QPointF(*x, *y)} : std::nullopt;
}

QString display_text(const std::optional<workflow::IndexOutputReference>& source, const DisplayValueReader& read, const QString& fixed)
{
    if (!source) { return fixed; }
    const auto projected = read ? read(*source, {}) : std::nullopt;
    return projected && projected->as_string() ? QString::fromStdString(*projected->as_string()) : QString{};
}

QString result_caption(const workflow::TextDisplayItem& display, bool ok, const std::optional<QString>& formatted,
    const DisplayValueReader& read)
{
    auto fixed = QString::fromStdString(display.caption);
    if (formatted || !display.fields.empty()) {
        // Only scan the template. A string returned by a producer can itself contain braces.
        static const QRegularExpression placeholder(QStringLiteral(R"(\{[^{}]+\})"));
        QString caption;
        qsizetype cursor = 0;
        auto matches = placeholder.globalMatch(fixed);
        while (matches.hasNext()) {
            const auto match = matches.next();
            const auto token = match.captured();
            const auto field = std::ranges::find(display.fields, token.toStdString(), &workflow::DisplayTextField::token);
            const bool result = formatted && token == QStringLiteral("{格式化结果}");
            if (!result && field == display.fields.end()) { continue; }
            caption += QStringView(fixed).sliced(cursor, match.capturedStart() - cursor);
            if (result) { caption += *formatted; }
            else {
                const auto value = read ? read(field->source, {}) : std::nullopt;
                const auto* field_value = value ? display_scalar(*value, formatted.has_value()) : nullptr;
                caption += field_value ? condition_value_text(*field_value) : QStringLiteral("—");
            }
            cursor = match.capturedEnd();
        }
        caption += fixed.mid(cursor);
        if (formatted) {
            caption.replace(QStringLiteral("\r\n"), QStringLiteral("\n"));
            caption.replace(u'\r', u'\n');
        }
        return caption;
    }
    else if (display.append_judgement) { fixed += ok ? QStringLiteral("OK") : QStringLiteral("NG"); }
    return display_text(display.caption_source, read, fixed);
}

class InfoLabel final : public QLabel {
public:
    explicit InfoLabel(QWidget* parent) : QLabel(parent)
    {
        setTextFormat(Qt::PlainText);
        setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
    }
    QSize sizeHint() const override { return {0, fontMetrics().height()}; }
protected:
    void paintEvent(QPaintEvent*) override
    {
        QPainter painter(this);
        painter.setPen(palette().color(foregroundRole()));
        painter.drawText(contentsRect(), alignment(),
            fontMetrics().elidedText(text().simplified(), Qt::ElideRight, contentsRect().width()));
    }
};

class SourceChoice final : public QComboBox {
public:
    explicit SourceChoice(QWidget* parent) : QComboBox(parent)
    {
        setFont(workspace_font(WorkspaceText::Secondary));
        setSizeAdjustPolicy(AdjustToMinimumContentsLengthWithIcon);
        setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Fixed);
        setMinimumWidth(66);
        setFixedHeight(std::max(23, fontMetrics().height() + 5));
        auto* list = new QListView(this);
        list->setPalette(workbench_palette());
        list->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        list->setMinimumWidth(210);
        list->setUniformItemSizes(true);
        list->setStyleSheet("QListView { background:#34363a; border:1px solid #696c72;"
                            " color:#e2e4e5; selection-background-color:#474b51; selection-color:#fff; }");
        setView(list);
    }

    QSize sizeHint() const override
    {
        return {std::clamp(fontMetrics().horizontalAdvance(currentText()) + 38, 125, 244), height()};
    }

protected:
    void paintEvent(QPaintEvent*) override
    {
        QPainter painter(this);
        painter.fillRect(rect(), QColor("#222327"));
        painter.setPen(hasFocus() ? QColor("#ef8820") : QColor("#54565a"));
        painter.drawRect(rect().adjusted(0,0,-1,-1));
        const auto area = rect().adjusted(8, 0, -12, 0);
        painter.setPen(isEnabled() ? QColor("#d3d4d6") : QColor("#a9acb0"));
        const QString label = currentIndex() < 0 ? placeholderText() : currentText();
        painter.drawText(area, Qt::AlignLeft | Qt::AlignVCenter, fontMetrics().elidedText(label, Qt::ElideMiddle, area.width()));
        painter.setPen(Qt::NoPen);
        painter.setBrush(QColor("#b9babc"));
        painter.drawPolygon(QPolygon{QPoint(width()-8,height()-3), QPoint(width()-3,height()-8), QPoint(width()-3,height()-3)});
    }
};

class SourceChoiceDelegate final : public QStyledItemDelegate {
public:
    using QStyledItemDelegate::QStyledItemDelegate;
    QSize sizeHint(const QStyleOptionViewItem& option, const QModelIndex& index) const override
    {
        return {std::clamp(option.fontMetrics.horizontalAdvance(index.data().toString()) + 62, 210, 480),
                std::max(28, option.fontMetrics.height() + 8)};
    }
    void paint(QPainter* painter, const QStyleOptionViewItem& option, const QModelIndex& index) const override
    {
        const auto area = option.rect;
        painter->save();
        painter->fillRect(area, option.state & QStyle::State_Selected ? QColor("#474b51") : QColor("#34363a"));
        const auto state = index.data(Qt::CheckStateRole);
        const int mid = area.center().y();
        if (state.isValid()) {
            const bool checked = state.toInt() == Qt::Checked;
            const QRect box(area.left()+6, mid-6, 12, 12);
            painter->setPen(checked ? QColor("#f47c00") : QColor("#9b9d9e"));
            if (checked) { painter->setBrush(QColor("#f47c00")); }
            painter->drawRect(box);
            if (checked) {
                painter->setPen(QPen(Qt::white, 1.6));
                painter->setRenderHint(QPainter::Antialiasing);
                painter->drawPolyline(QPolygon{box.topLeft()+QPoint(2,6), box.topLeft()+QPoint(5,9), box.topLeft()+QPoint(10,3)});
            }
        }
        painter->setPen(option.state & QStyle::State_Enabled ? QColor("#e1e4e6") : QColor("#adb1b5"));
        const auto text = area.adjusted(state.isValid() ? 26 : 8,0,-28,0);
        painter->drawText(text, Qt::AlignLeft | Qt::AlignVCenter,
                          option.fontMetrics.elidedText(index.data().toString(), Qt::ElideMiddle, text.width()));
        painter->setPen(QColor("#a9abae"));
        painter->setBrush(Qt::NoBrush);
        painter->translate(area.right()-20, mid-5);
        painter->drawRect(0,0,13,10);
        painter->drawPolyline(QPolygon{{1,9},{5,4},{8,7},{10,5},{13,9}});
        painter->drawPoint(9,2);
        painter->restore();
    }
};

class NavigationButton final : public QToolButton {
public:
    NavigationButton(bool previous, QWidget* owner) : QToolButton(owner), previous_(previous)
    {
        setObjectName(previous ? "viewportPreviousImage" : "viewportNextImage");
        setAccessibleName(previous ? tr("上一张图像") : tr("下一张图像"));
        setToolTip(accessibleName());
        setCursor(Qt::PointingHandCursor);
        setFixedSize(28, 48);
        hide();
    }
protected:
    void paintEvent(QPaintEvent*) override
    {
        QPainter painter(this);
        if (underMouse() && isEnabled()) { painter.fillRect(rect(), QColor(16, 17, 18, 140)); }
        painter.setRenderHint(QPainter::Antialiasing);
        if (!previous_) { painter.translate(width(), 0); painter.scale(-1,1); }
        const QPolygon arrow{{18,14},{8,24},{18,34}};
        painter.setPen(QPen(QColor(0,0,0,95),4));
        painter.drawPolyline(arrow);
        painter.setPen(QPen(QColor(240,240,240,isEnabled() ? 215 : 95),2));
        painter.drawPolyline(arrow);
    }
private:
    bool previous_;
};

template<class Id>
Id key(std::string_view name) { return std::get<Id>(SchemaIdFactory::parse<Id>(name)); }

Diagnostic issue(ErrorCode code, std::string message) { return {code, Severity::Error, {}, std::move(message)}; }

const DataValue* output_value(const NodeResult& result, const OutputId& output)
{
    const auto* slot = result.output(output);
    return slot ? std::get_if<DataValue>(&slot->content) : nullptr;
}

Result<std::vector<BlobAnnotation>> read_blobs(const NodeResult& result, const OutputId& port)
{
    const auto* value = output_value(result, port);
    const auto* components = value ? value->elements() : nullptr;
    if (!components) { return issue(ErrorCode::InvalidValue, "The selected result has no Blob component list."); }
    const auto bounds_id = key<FieldId>("bounds");
    const auto origin_id = key<FieldId>("origin");
    const auto width_id = key<FieldId>("width");
    const auto height_id = key<FieldId>("height");
    const auto centroid_id = key<FieldId>("centroid");
    const auto area_id = key<FieldId>("area_pixels");
    std::vector<BlobAnnotation> blobs;
    blobs.reserve(components->size());
    for (const auto& component : *components) {
        const auto* bounds = component.field(bounds_id);
        const auto* origin = bounds ? bounds->field(origin_id) : nullptr;
        const auto* width = bounds ? bounds->field(width_id) : nullptr;
        const auto* height = bounds ? bounds->field(height_id) : nullptr;
        const auto* centroid = component.field(centroid_id);
        const auto* area = component.field(area_id);
        if (!origin || !origin->as_point2d() || !width || !width->as_int64() || !height || !height->as_int64()
            || !centroid || !centroid->as_point2d() || !area || !area->as_int64()) {
            return issue(ErrorCode::InvalidValue, "The selected result contains an invalid Blob component.");
        }
        const auto& corner = *origin->as_point2d();
        const auto& center = *centroid->as_point2d();
        if (corner.unit != MeasurementUnit::Pixel || corner.coordinate_frame != center.coordinate_frame) {
            return issue(ErrorCode::CoordinateMismatch, "Blob bounds and centroid must use the same Pixel frame.");
        }
        blobs.push_back({{corner.x, corner.y, static_cast<double>(*width->as_int64()),
            static_cast<double>(*height->as_int64())}, center, *area->as_int64()});
    }
    return blobs;
}
} // namespace

class SourceThumbnailDelegate final : public QStyledItemDelegate {
public:
    explicit SourceThumbnailDelegate(QListView* view) : QStyledItemDelegate(view), view_(view) {}

    void reset(ImagePanel::ThumbnailProvider provider) {
        provider_ = std::move(provider);
        icons_.clear();
    }
    void invalidate() { icons_.clear(); view_->viewport()->update(); }
    QSize sizeHint(const QStyleOptionViewItem&, const QModelIndex&) const override { return view_->gridSize(); }

    void paint(QPainter* painter, const QStyleOptionViewItem& options, const QModelIndex& index) const override
    {
        QStyleOptionViewItem item(options);
        initStyleOption(&item, index);
        if (item.text.startsWith(QStringLiteral("来源图 · "))) {
            item.text.remove(0, QStringLiteral("来源图 · ").size());
            if (item.text.endsWith(QStringLiteral(" · 检测图"))) { item.text.chop(QStringLiteral(" · 检测图").size()); }
        } else if (const auto split = item.text.lastIndexOf(QStringLiteral(" · ")); split >= 0) {
            item.text = item.text.mid(split + 3);
        }
        if (provider_) {
            auto* icon = icons_.object(index.row());
            if (!icon) {
                QIcon rendered;
                try {
                    const auto preview = provider_(index.row());
                    if (const auto* image = std::get_if<QImage>(&preview)) { rendered = QPixmap::fromImage(*image); }
                } catch (...) {
                    // Selecting an unavailable preview still opens the full source diagnostic.
                }
                if (rendered.isNull()) { rendered = view_->style()->standardIcon(QStyle::SP_MessageBoxWarning); }
                icon = new QIcon(std::move(rendered));
                icons_.insert(index.row(), icon);
            }
            item.icon = *icon;
            item.features |= QStyleOptionViewItem::HasDecoration;
            item.decorationPosition = QStyleOptionViewItem::Top;
            item.decorationAlignment = Qt::AlignCenter;
            item.decorationSize = view_->iconSize();
            item.displayAlignment = Qt::AlignHCenter | Qt::AlignVCenter;
        }
        view_->style()->drawControl(QStyle::CE_ItemViewItem, &item, painter, view_);
    }
private:
    QListView* view_;
    ImagePanel::ThumbnailProvider provider_;
    mutable QCache<int, QIcon> icons_{24};
};

ImagePanel::ImagePanel(QWidget* parent)
    : QWidget(parent), view_(new ImageView(this)), image_info_(new InfoLabel(this)), provenance_(new InfoLabel(this)),
      pixel_info_(new InfoLabel(this))
{
    setPalette(workbench_palette());
    setAutoFillBackground(true);
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(0,0,0,0);
    layout->setSpacing(0);
    auto* toolbar = new QWidget(this);
    toolbar->setObjectName("imageControls");
    toolbar->setAttribute(Qt::WA_StyledBackground);
    toolbar->setStyleSheet(QStringLiteral(
        "QWidget#imageControls { background:#3b3e41; border:0; }"
        "#imageControls QToolButton, #imageControls QPushButton { background:transparent; color:#e4e5e6; border:0; padding:0; }"
        "#imageControls QToolButton:hover:enabled, #imageControls QPushButton:hover:enabled { background:#515457; }"
        "#imageControls QToolButton:disabled, #imageControls QPushButton:disabled { color:#a5a9ae; }"
        "#imageControls QToolButton:checked, #imageControls QToolButton:pressed { background:#252729; border-bottom:2px solid #f58220; }"
        "#imageControls QToolButton:focus { border:1px solid #ed8b37; }"
        "#imageControls QComboBox { color:#d3d4d6; background:#222327; border:0; }"
        "#imageControls QCheckBox { color:#e4e5e6; }"));
    auto* controls = controls_ = new QHBoxLayout(toolbar);
    controls->setContentsMargins(8, 3, 4, 3);
    controls->setSpacing(2);
    auto* fit = new QToolButton(toolbar);
    fit->setIcon(workspace_icon(WorkspaceIcon::Fit));
    fit->setAccessibleName(tr("自适应"));
    fit->setObjectName(QStringLiteral("fitImage"));
    fit->setToolTip(QStringLiteral("适应图像窗口。滚轮缩放，拖动平移。"));
    connect(fit, &QToolButton::clicked, this, [this] { active_view()->fit_image(); });
    image_info_->setObjectName(QStringLiteral("imageInfo"));
    provenance_->setObjectName(QStringLiteral("imageProvenance"));
    pixel_info_->setObjectName(QStringLiteral("imagePixel"));
    const auto secondary = workspace_font(WorkspaceText::Secondary);
    image_info_->setFont(secondary);
    provenance_->setFont(secondary);
    pixel_info_->setFont(secondary);
    pixel_info_->hide();
    image_info_->hide();
    view_->setObjectName(QStringLiteral("imageView"));
    view_->enable_image_readout();
    view_->setAccessibleName(tr("输出图像"));
    view_->setAccessibleDescription(tr("方向键逐像素取样，加号和减号缩放，数字 1 恢复原始像素大小。"));
    view_->setToolTip(view_->accessibleDescription());
    view_->setMinimumSize(260, 170);
    sources_ = new SourceChoice(toolbar);
    sources_->setItemDelegate(new SourceChoiceDelegate(sources_));
    sources_->setObjectName(QStringLiteral("workspaceImageSource"));
    sources_->setAccessibleName(QStringLiteral("输出图来源"));
    sources_->setMinimumContentsLength(7);
    sources_->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    sources_->setPlaceholderText(QStringLiteral("选择来源图"));
    sources_->hide();
    follow_ = new QPushButton(QStringLiteral("返回运行输出"), toolbar);
    follow_->setObjectName(QStringLiteral("resumeWorkspaceImage"));
    follow_->hide();
    connect(sources_, &QComboBox::currentTextChanged, sources_, &QWidget::setToolTip);
    sources_->view()->viewport()->installEventFilter(this);
    sources_->view()->installEventFilter(this);
    connect(follow_, &QPushButton::clicked, this, &ImagePanel::follow_requested);
    controls->addWidget(sources_);
    controls->addWidget(follow_);
    controls->addStretch(1);
    layout->addWidget(toolbar);
    screens_=new QWidget(this);
    screens_->setObjectName("imageScreens");
    screens_->setStyleSheet("QWidget#imageScreens { background:#121416; border:0; }");
    screens_->setAttribute(Qt::WA_StyledBackground);
    auto* pair=new QHBoxLayout(screens_);
    pair->setContentsMargins(0,0,0,0);
    pair->setSpacing(2);
    pair->addWidget(view_,1);
    previous_ = new NavigationButton(true, screens_);
    next_ = new NavigationButton(false, screens_);
    connect(previous_, &QToolButton::clicked, this, &ImagePanel::previous_requested);
    connect(next_, &QToolButton::clicked, this, &ImagePanel::next_requested);
    provenance_->setParent(screens_);
    image_name_ = new QLabel(view_->viewport());
    image_name_->setObjectName("sourceImageName");
    image_name_->setFont(secondary);
    image_name_->setTextFormat(Qt::PlainText);
    image_name_->setStyleSheet("QLabel { color:#ededed; background:rgba(17,18,19,176); padding:2px 5px; border:0; }");
    image_name_->hide();
    view_->viewport()->installEventFilter(this);
    provenance_->setAttribute(Qt::WA_StyledBackground);
    provenance_->setAlignment(Qt::AlignCenter);
    provenance_->setStyleSheet("QLabel#imageProvenance { color:#dedfe1; background:rgba(17,18,19,165); border:0; }");
    screens_->installEventFilter(this);
    layout->addWidget(screens_, 1);
    thumbnails_ = new QListView(this);
    thumbnails_->setObjectName(QStringLiteral("workspaceImageThumbnails"));
    thumbnails_->setStyleSheet(QStringLiteral(
        "QListView#workspaceImageThumbnails { background:#2d2f31; color:#e1e3e6; border:0;"
        " selection-color:#fff; selection-background-color:#515459; }"));
    thumbnails_->setAccessibleName(tr("来源图缩略图"));
    thumbnails_->setFont(secondary);
    thumbnails_->setViewMode(QListView::IconMode);
    thumbnails_->setFlow(QListView::LeftToRight);
    thumbnails_->setWrapping(false);
    thumbnails_->setMovement(QListView::Static);
    thumbnails_->setUniformItemSizes(true);
    thumbnails_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    thumbnails_->setHorizontalScrollMode(QAbstractItemView::ScrollPerPixel);
    thumbnails_->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    thumbnails_->setIconSize({80, 48});
    const int row_height = thumbnails_->iconSize().height() + thumbnails_->fontMetrics().height() + 8;
    thumbnails_->setGridSize({100, row_height});
    thumbnails_->setFixedHeight(row_height + thumbnails_->style()->pixelMetric(QStyle::PM_ScrollBarExtent)
        + 2 * thumbnails_->frameWidth());
    thumbnails_->setModel(sources_->model());
    thumbnail_delegate_ = new SourceThumbnailDelegate(thumbnails_);
    thumbnails_->setItemDelegate(thumbnail_delegate_);
    thumbnails_->hide();
    layout->addWidget(thumbnails_);
    connect(thumbnails_->selectionModel(), &QItemSelectionModel::currentChanged, this, [this](const QModelIndex& current) {
        if (current.isValid()) { sources_->setCurrentIndex(current.row()); }
    });
    connect(sources_, &QComboBox::currentIndexChanged, this, [this](int row) {
        sources_->setToolTip(sources_->currentText());
        sources_->updateGeometry();
        if (mode_==Mode::Module) { restore_overlay_rows({}); }
        thumbnails_->setCurrentIndex(sources_->model()->index(row, 0));
        emit source_changed();
    });
    zoom_level_ = zoom_caption(view_, "imageZoomLevel");
    roi_toggle_ = new QToolButton(toolbar);
    roi_toggle_->setObjectName(QStringLiteral("showDetectionRoi"));
    roi_toggle_->setText(tr("检测区"));
    roi_toggle_->setToolTip(tr("显示或隐藏检测区、屏蔽区和区域掩膜"));
    roi_toggle_->setAccessibleName(roi_toggle_->toolTip());
    roi_toggle_->setCheckable(true);
    roi_toggle_->setChecked(true);
    connect(roi_toggle_, &QToolButton::toggled, view_, &ImageView::set_roi_visible);
    controls->addWidget(roi_toggle_);
    fit->setIconSize({16,16});
    fit->setFixedSize(28, 26);
    connect(view_, &ImageView::zoom_changed, zoom_level_, [fit](double ratio) {
        fit->setToolTip(tr("自适应图像（当前 %1%） · 按 1 恢复原始大小").arg(qRound(100 * ratio)));
    });
    connect(this, &ImagePanel::frame_changed, this, [this, fit] {
        fit->setEnabled(frame_.has_value());
        refresh_zoom_labels();
    });
    view_->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(view_, &QWidget::customContextMenuRequested, this, [this](const QPoint& point) {
        if (!frame_) { return; }
        auto* menu = view_->make_image_menu();
        if (roi_toggle_->isEnabled() && mode_ == Mode::Module) {
            auto* roi = menu->addAction(tr("显示检测区"));
            roi->setObjectName("toggleDetectionRoiHere");
            roi->setCheckable(true);
            roi->setChecked(roi_toggle_->isChecked());
            connect(roi, &QAction::triggered, this, [this, revision = view_->image_revision()](bool checked) {
                if (revision == view_->image_revision() && frame_ && mode_ == Mode::Module && roi_toggle_->isEnabled()) {
                    roi_toggle_->setChecked(checked);
                }
            });
        }
        menu->popup(view_->viewport()->mapToGlobal(point));
    });
    const auto button = [&](const QString& name, WorkspaceIcon icon, const QString& description, auto invoke) {
        auto* control = new QToolButton(toolbar);
        control->setObjectName(name);
        control->setIcon(workspace_icon(icon));
        control->setAutoRaise(true);
        control->setAccessibleName(description);
        control->setToolTip(description);
        control->setFixedSize(28,26);
        control->setIconSize({16,16});
        controls->addWidget(control);
        connect(control, &QToolButton::clicked, this, invoke);
        connect(this, &ImagePanel::frame_changed, control, [this, control] { control->setEnabled(frame_.has_value()); });
        return control;
    };
    dual_=button("imageDual",WorkspaceIcon::Compare,tr("单画面或双画面，左侧为订阅输入"),[this] {
        update_input_view();
    });
    dual_->setCheckable(true);
    dual_->hide();
    cross_=button("imageCrosshair",WorkspaceIcon::Crosshair,tr("十字辅助线"),[this]{active_view()->configure_crosshairs();});
    button("imageZoomIn", WorkspaceIcon::ZoomIn, tr("放大图像 (+)"), [this] { active_view()->zoom_by(1.2); });
    button("imageZoomOut", WorkspaceIcon::ZoomOut, tr("缩小图像 (−)"), [this] { active_view()->zoom_by(1 / 1.2); });
    fit->setAutoRaise(true);
    controls->addWidget(fit);
    button("imageFullscreen",WorkspaceIcon::Fullscreen,tr("全屏查看图像"),[this,layout] {
        if (auto* open = findChild<QDialog*>("fullScreenImage"); open && open->isVisible()) { open->raise(); return; }
        auto* full = new QDialog(this);
        full->setPalette(workbench_palette());
        full->setObjectName("fullScreenImage");
        full->setAttribute(Qt::WA_DeleteOnClose);
        full->setWindowTitle(tr("全屏图像"));
        auto* content = new QVBoxLayout(full);
        content->setContentsMargins(0,0,0,0);
        content->setSpacing(0);
        auto* close = new QPushButton(tr("退出全屏（Esc）"),full);
        const int position = layout->indexOf(screens_);
        content->addWidget(screens_,1);
        content->addWidget(close,0,Qt::AlignRight);
        connect(close,&QPushButton::clicked,full,&QDialog::accept);
        connect(full,&QDialog::finished,this,[this,layout,position] {
            layout->insertWidget(position,screens_,1);
            screens_->show();
            view_->fit_image();
            if (input_view_ && input_view_->isVisible()) { input_view_->fit_image(); }
        });
        full->showFullScreen();
        screens_->show();
        view_->fit_image();
        if (input_view_ && input_view_->isVisible()) { input_view_->fit_image(); }
    });
    connect(view_, &ImageView::pixel_changed, this, [this](const QString& sample) {
        pixel_info_->setText(sample);
        pixel_info_->setToolTip(sample);
    });
    clear_frame();
}

void ImagePanel::enable_narrow_preview()
{
    // Wrap the inspector toolbar below the source selector in a narrow splitter.
    view_->setMinimumWidth(120);
    auto* source = new QHBoxLayout;
    auto* tools = new QHBoxLayout;
    source->setSpacing(controls_->spacing());
    tools->setSpacing(controls_->spacing());
    const int split = controls_->indexOf(roi_toggle_) + 1;
    for (int i = 0; auto* item = controls_->takeAt(0); ++i) {
        (i < split ? source : tools)->addItem(item);
    }
    controls_->addLayout(source, 1);
    controls_->addLayout(tools);
    controls_->parentWidget()->installEventFilter(this);
}

QLabel* ImagePanel::zoom_caption(ImageView* view, const char* name)
{
    auto* label = new QLabel(view->viewport());
    label->setObjectName(name);
    label->setFont(workspace_font(WorkspaceText::Secondary));
    label->setAttribute(Qt::WA_TransparentForMouseEvents);
    label->setStyleSheet("QLabel { color:#ededed; background:rgba(17,18,19,176); padding:2px 5px; border:0; }");
    label->move(4, 4);
    label->hide();
    connect(view, &ImageView::zoom_changed, this, &ImagePanel::refresh_zoom_labels);
    return label;
}

void ImagePanel::refresh_zoom_labels()
{
    const bool dual = input_view_ && !input_view_->isHidden();
    const auto update = [](ImageView* view, QLabel* label, const QString& title, bool visible) {
        const auto ratio = view->transform().m11() * view->viewport()->devicePixelRatioF();
        label->setText(title + (ratio < .01 ? QStringLiteral("<1%") : QString::number(qRound(100 * ratio)) + u'%'));
        label->adjustSize();
        label->setVisible(visible);
    };
    update(view_, zoom_level_, dual ? tr("右 · 结果　") : QString{}, frame_.has_value());
    if (input_view_) { update(input_view_, input_zoom_level_, tr("左 · 输入　"), dual); }
}

void ImagePanel::set_mode(Mode mode)
{
    mode_=mode;
    dual_->setVisible(mode==Mode::Module);
    cross_->setVisible(mode!=Mode::Configuration);
    if (mode!=Mode::Standard) { thumbnails_->hide(); }
    if (mode==Mode::Module && !input_view_) {
        input_view_=new ImageView(screens_);
        input_zoom_level_ = zoom_caption(input_view_, "inputZoomLevel");
        input_view_->enable_image_readout();
        input_view_->setObjectName("subscribedInputImage");
        input_view_->setAccessibleName(tr("实际订阅的输入图像"));
        input_view_->setMinimumWidth(100);
        view_->setMinimumWidth(120);
        static_cast<QHBoxLayout*>(screens_->layout())->insertWidget(0,input_view_,1);
        input_view_->hide();
        input_sources_ = new SourceChoice(controls_->parentWidget());
        input_sources_->setObjectName("subscribedInputs");
        input_sources_->setAccessibleName(tr("左画面 · 订阅输入"));
        input_sources_->hide();
        controls_->insertWidget(0, input_sources_);
        connect(input_sources_, &QComboBox::currentIndexChanged, this, [this]{ update_input_view(); });
        connect(this,&ImagePanel::frame_changed,this,[this] {
            dual_->setEnabled(frame_ && !inputs_.empty() && follow_->isHidden());
        });
    }
}

ImageView* ImagePanel::active_view() const
{
    if (input_view_ && input_view_->isVisible() && (input_view_->hasFocus() || input_sources_->hasFocus())) {
        return input_view_;
    }
    return view_;
}

void ImagePanel::set_input_view(const std::optional<ImageHandle>& input)
{
    if (input) { set_input_views({{tr("实际输入"), *input}}); }
    else { set_input_views({}); }
}

void ImagePanel::set_input_views(std::vector<std::pair<QString, ImageHandle>> inputs)
{
    if (!input_sources_) { return; }
    const QSignalBlocker block(input_sources_);
    const auto previous = input_sources_->currentIndex();
    const bool same_ports = std::ranges::equal(inputs_, inputs, [](const auto& a, const auto& b) {
        return a.first == b.first;
    });
    inputs_ = std::move(inputs);
    if (!same_ports) {
        input_sources_->clear();
        for (const auto& input : inputs_) { input_sources_->addItem(input.first); }
    } else { input_sources_->setCurrentIndex(previous); }
    dual_->setEnabled(frame_ && !inputs_.empty() && follow_->isHidden());
    update_input_view();
}

void ImagePanel::update_input_view()
{
    if (!input_sources_) { return; }
    const int index = input_sources_->currentIndex();
    const bool dual = dual_->isEnabled() && dual_->isChecked() && index >= 0 && std::size_t(index) < inputs_.size();
    input_sources_->setVisible(dual);
    input_view_->setVisible(dual);
    refresh_zoom_labels();
    if (!dual) { input_view_->clear_image(); return; }
    input_sources_->setToolTip(input_sources_->currentText());
    auto result = input_view_->set_image(inputs_[index].second);
    if (const auto* failure = std::get_if<Diagnostic>(&result)) {
        input_view_->clear_image();
        input_view_->setToolTip(QString::fromStdString(failure->message));
    } else {
        input_view_->setToolTip(input_sources_->currentText());
    }
    position_overlays();
}

void ImagePanel::set_navigation(int row, int count, bool locked)
{
    const bool valid = row >= 0 && row < count;
    previous_->setEnabled(valid && !locked && row > 0);
    next_->setEnabled(valid && !locked && row + 1 < count);
    previous_->setVisible(valid);
    next_->setVisible(valid);
    position_overlays();
}

void ImagePanel::set_image_name(const QString& name)
{
    image_name_->setToolTip(name);
    image_name_->setText(image_name_->fontMetrics().elidedText(name, Qt::ElideMiddle,
        std::max(0, view_->viewport()->width() - 20)));
    image_name_->adjustSize();
    image_name_->move(4, view_->viewport()->height() - image_name_->height() - 4);
    image_name_->setVisible(frame_ && !name.isEmpty());
}

void ImagePanel::position_overlays()
{
    previous_->move(0, (screens_->height() - previous_->height()) / 2);
    next_->move(screens_->width() - next_->width(), (screens_->height() - next_->height()) / 2);
    previous_->raise();
    next_->raise();
    const int width = std::min(std::max(0, screens_->width() - 64),
        provenance_->fontMetrics().horizontalAdvance(provenance_->text()) + 14);
    const int height = provenance_->fontMetrics().height() + 6;
    provenance_->setGeometry((screens_->width() - width)/2, frame_ ? 4 : (screens_->height() - height)/2, width, height);
    provenance_->raise();
}

bool ImagePanel::eventFilter(QObject* object,QEvent* event)
{
    if (object == view_->viewport() && event->type() == QEvent::Resize && image_name_) {
        set_image_name(image_name_->toolTip());
    }
    if (event->type() == QEvent::Resize && object == controls_->parentWidget()) {
        const auto width = controls_->parentWidget()->width();
        const auto minimum = controls_->itemAt(0)->minimumSize().width() + controls_->itemAt(1)->minimumSize().width()
            + controls_->contentsMargins().left() + controls_->contentsMargins().right() + controls_->spacing();
        controls_->setDirection(width < minimum ? QBoxLayout::TopToBottom : QBoxLayout::LeftToRight);
        return false;
    }
    if (object == screens_) {
        if (event->type() == QEvent::Resize) { position_overlays(); }
        return false;
    }
    if (mode_!=Mode::Module) { return QWidget::eventFilter(object,event); }
    auto* popup=sources_->view();
    QModelIndex index;
    if (object==popup->viewport() && (event->type()==QEvent::MouseButtonRelease || event->type()==QEvent::MouseButtonPress)) {
        auto* mouse=static_cast<QMouseEvent*>(event);
        index=popup->indexAt(mouse->position().toPoint());
        if (!index.isValid() || mouse->button()!=Qt::LeftButton
            || mouse->position().x()>popup->visualRect(index).left()+24) { return false; }
        if (event->type()==QEvent::MouseButtonPress) { return true; }
    } else if (object==popup && event->type()==QEvent::KeyPress && static_cast<QKeyEvent*>(event)->key()==Qt::Key_Space) {
        index=popup->currentIndex();
    }
    if (!index.isValid()) { return false; }
    if (index.row()!=sources_->currentIndex()) {
        sources_->setItemData(index.row(),index.data(Qt::CheckStateRole).toInt()==Qt::Checked ? Qt::Unchecked : Qt::Checked,Qt::CheckStateRole);
        emit layers_changed();
    }
    return true;
}

void ImagePanel::restore_overlay_rows(const std::vector<int>& rows)
{
    for (int i=0;i<sources_->count();++i) {
        const bool checked=i==sources_->currentIndex() || std::ranges::find(rows,i)!=rows.end();
        sources_->setItemData(i,checked?Qt::Checked:Qt::Unchecked,Qt::CheckStateRole);
    }
}

std::vector<int> ImagePanel::overlay_rows() const
{
    std::vector<int> rows;
    for (int i=0;i<sources_->count();++i) {
        if (i!=sources_->currentIndex() && sources_->itemData(i,Qt::CheckStateRole).toInt()==Qt::Checked) { rows.push_back(i); }
    }
    return rows;
}

Result<std::monostate> ImagePanel::set_frame(const ImageHandle& image, const std::optional<RunImageSource>& source)
{
    auto shown = view_->set_image(image, source && source == source_);
    if (const auto* failure = std::get_if<Diagnostic>(&shown)) { return *failure; }
    source_ = source;
    overlay_notice_.clear();
    region_presentation_.reset();
    text_presentation_.reset();
    blob_result_.reset();
    roi_toggle_->hide();
    roi_toggle_->setEnabled(false);
    view_->set_roi_visible(true);
    frame_ = image;
    set_image_name({});
    const auto frame = image.coordinate_frame().text();
    image_info_->setText(QStringLiteral("%1 × %2 · %3").arg(image.width()).arg(image.height())
        .arg(image.format().order == ChannelOrder::Mono ? QStringLiteral("Mono8")
            : image.format().order == ChannelOrder::RGB ? QStringLiteral("RGB24") : QStringLiteral("BGR8")));
    image_info_->setToolTip(image_info_->text() + QStringLiteral(" · ") + QString::fromUtf8(frame));
    set_provenance({});
    emit frame_changed();
    return std::monostate{};
}

Result<std::monostate> ImagePanel::set_region_display(const workflow::Solution& draft, bool ok, DisplayValueReader read)
{
    if (!source_) { return std::monostate{}; }
    region_presentation_.emplace(RegionPresentation{ok, std::move(read)});
    return refresh_display(draft);
}

Result<std::monostate> ImagePanel::refresh_display(const workflow::Solution& draft)
{
    // A draft edit can recolor a thumbnail even when another source occupies the main view.
    thumbnail_delegate_->invalidate();
    if (text_presentation_) { update_text_display(draft); }
    if (region_presentation_ && source_) {
        const auto* placement = workflow::find_placement(draft, source_->workflow, source_->node);
        const auto& config = module_display::config(placement);
        auto display = module_display::region_overlay(config);
        auto& text = display.text;
        if (blob_result_) {
            auto& graphics = view_->blob_graphics();
            graphics.display = module_display::blob_overlay(config);
            auto caption = QString::fromStdString(text.caption);
            const auto* count = output_value(*blob_result_, key<OutputId>("count"));
            const auto* area = output_value(*blob_result_, key<OutputId>("total_area"));
            const auto* judgement = output_value(*blob_result_, key<OutputId>("judgement_text"));
            if (count && area && judgement) {
                caption.replace("{count}", QString::number(*count->as_int64()))
                    .replace("{total_area}", QString::number(*area->as_float64()))
                    .replace("{judgement}", QString::fromStdString(*judgement->as_string()));
                text.caption = caption.toStdString();
            } else { text.caption.clear(); }
            view_->viewport()->update();
        }
        const auto& read = region_presentation_->read;
        if (text.caption_source) { text.caption = display_text(text.caption_source, read, {}).toStdString(); }
        const auto position = text.layer.visible && !text.caption.empty()
            ? text_position(text, read, frame_->coordinate_frame()) : std::nullopt;
        return view_->set_region_display(display, region_presentation_->ok, position);
    }
    return std::monostate{};
}

Result<std::monostate> ImagePanel::set_blob_display(const workflow::Solution& draft,
    const workflow::NodeResult& result, DisplayValueReader read)
{
    auto& graphics = view_->blob_graphics();
    auto loaded = graphics.load(result, frame_->coordinate_frame());
    if (std::holds_alternative<Diagnostic>(loaded)) { return loaded; }
    if (!output_value(result, key<OutputId>("effective_roi"))) {
        const auto* shields = output_value(result, key<OutputId>("shield_string"));
        if (shields && !shields->as_string()->empty()) {
            const auto frame = frame_->coordinate_frame();
            auto id = IdFactory::generate<RegionId>();
            if (const auto* failure = std::get_if<Diagnostic>(&id)) { return *failure; }
            RegionDefinition region{std::get<RegionId>(id), frame, MeasurementUnit::Pixel,
                RegionPrimitive{frame, MeasurementUnit::Pixel, FullImageRegion{}}};
            auto decoded = infrastructure::append_shield_regions(*shields->as_string(), region);
            if (const auto* failure = std::get_if<Diagnostic>(&decoded)) { return *failure; }
            auto shown = view_->set_shields(region.exclusions);
            if (std::holds_alternative<Diagnostic>(shown)) { return shown; }
        }
    }
    blob_result_ = result;
    graphics.select(selected_blob_result_, selected_blob_row_);
    return set_region_display(draft, result.data().judgement != workflow::Judgement::NG, std::move(read));
}

void ImagePanel::set_text_result(const std::optional<workflow::NodeResult>& result, const workflow::Solution& layout,
    DisplayValueReader read)
{
    using workflow::Judgement;
    text_presentation_.reset();
    if (frame_ && result && result->data().status == workflow::ExecutionStatus::Succeeded) {
        const auto& id = result->data().identity;
        const auto* flow = workflow::find_workflow(layout, id.run.workflow);
        const auto* node = flow ? workflow::find_node(*flow, id.invocation.node) : nullptr;
        const workflow::NodeTarget target{id.run.workflow, id.invocation.node};
        const auto* spec = module_display::result_text(node);
        if (spec == &module_display::format_text) {
            if (const auto value = formatting_output(*result)) {
                text_presentation_ = TextPresentation{target, true, QString::fromUtf8(*value), std::move(read)};
            }
        } else if (spec == &module_display::condition_text && result->data().judgement != Judgement::NotEvaluated) {
            text_presentation_ = TextPresentation{target, result->data().judgement == Judgement::OK, {}, std::move(read)};
        }
    }
    update_text_display(layout);
}

void ImagePanel::update_text_display(const workflow::Solution& layout)
{
    if (!text_presentation_) { view_->set_text_display(nullptr, {}); return; }
    const auto& [target, ok, formatted, read] = *text_presentation_;
    const auto* placement = workflow::find_placement(layout, target.workflow, target.node);
    auto display = module_display::text(module_display::config(placement),
        formatted ? module_display::format_text : module_display::condition_text);
    const auto position = text_position(display, read, frame_->coordinate_frame(), formatted.has_value());
    const auto text = result_caption(display, ok, formatted, read);
    view_->set_text_display(&display, position && !text.isEmpty() ? std::optional{ok} : std::nullopt, text, position.value_or(QPointF{}));
}

void ImagePanel::select_blob(std::optional<workflow::ResultIdentity> identity, int row)
{
    selected_blob_result_ = std::move(identity);
    selected_blob_row_ = row;
    view_->blob_graphics().select(selected_blob_result_, row);
    view_->viewport()->update();
}

Result<std::monostate> ImagePanel::set_overlays(const std::optional<RegionDefinition>& region,
    const std::optional<RasterMask>& mask)
{
    return view_->set_overlays(region, mask);
}

Result<std::monostate> ImagePanel::present_result(const NodeResult& image_result, const OutputId& image_output,
    const NodeResult* roi_result)
{
    if (roi_result && roi_result->data().identity.run != image_result.data().identity.run) {
        return issue(ErrorCode::InvalidValue, "Image and overlays must come from the same run.");
    }
    const auto* value = output_value(image_result, image_output);
    const auto* image = value ? preview_value(*value) : nullptr;
    const auto* frame = image ? image->as_image() : nullptr;
    if (!frame) { return issue(ErrorCode::InvalidValue, "The selected result has no image at this output."); }
    const auto& id = image_result.data().identity;
    return present_image(frame->image, {id.run.snapshot.session, id.run.workflow, id.invocation.node, image_output},
        roi_result);
}

Result<std::monostate> ImagePanel::present_image(const ImageHandle& image, const RunImageSource& source, const NodeResult* roi_result)
{
    std::optional<RegionDefinition> region;
    std::optional<RasterMask> mask;
    if (roi_result) {
        const auto* outline = output_value(*roi_result, key<OutputId>("effective_roi"));
        const auto* members = output_value(*roi_result, key<OutputId>("roi_mask"));
        if ((outline && !outline->as_region2d()) || !members || !members->as_raster_mask()) {
            return issue(ErrorCode::InvalidValue, "The selected result has no valid ROI or member mask.");
        }
        if (outline) { region = *outline->as_region2d(); }
        mask = *members->as_raster_mask();
    }
    if (auto shown = set_frame(image, source); std::holds_alternative<Diagnostic>(shown)) { return shown; }
    auto shown = view_->set_overlays(region, mask);
    if (roi_result && !std::holds_alternative<Diagnostic>(shown)) {
        roi_toggle_->setEnabled(true);
        roi_toggle_->setVisible(mode_ == Mode::Standard);
        view_->set_roi_visible(roi_toggle_->isChecked());
    }
    return shown;
}

void ImagePanel::set_provenance(const QString& text)
{
    auto description = text;
    if (!overlay_notice_.isEmpty()) {
        if (!description.isEmpty()) { description += QStringLiteral(" · "); }
        description += overlay_notice_;
    }
    provenance_->setText(description);
    provenance_->setToolTip(description);
    QStringList hint{description, image_info_->toolTip(), view_->accessibleDescription()};
    hint.removeAll(QString{});
    view_->setToolTip(hint.join(u'\n'));
    provenance_->setVisible(!description.isEmpty() && (!frame_ || !overlay_notice_.isEmpty() || !follow_->isHidden()));
    position_overlays();
}

void ImagePanel::set_overlay_notice(const QString& text)
{
    overlay_notice_ = text;
    set_provenance({});
}

Result<std::monostate> ImagePanel::append_graphic(const NodeResult& source, OutputId port, SchemaId item,
    const workflow::Solution& snapshot, const std::optional<DisplayItemStyle>& override_style, const DisplayValueReader& read)
{
    const auto* value = output_value(source,port);
    if (!value) { return issue(ErrorCode::InputUnavailable,"The selected graphic was not produced."); }
    const auto& identity = source.data().identity;
    const auto* placement = workflow::find_placement(snapshot, identity.run.workflow, identity.invocation.node);
    const bool ok = source.data().judgement == workflow::Judgement::OK;
    const auto* flow = workflow::find_workflow(snapshot, identity.run.workflow);
    const auto* producer = flow ? workflow::find_node(*flow, identity.invocation.node) : nullptr;
    if (!frame_) { return issue(ErrorCode::InvalidImage, "Select an image before adding graphics."); }
    if (item.text() == "text") {
        if (!value->as_string()) { return issue(ErrorCode::TypeMismatch, "Text layers require a string output."); }
        const bool condition = module_display::result_text(producer) == &module_display::condition_text;
        auto display = module_display::text(module_display::config(placement),
            condition ? module_display::condition_text : module_display::format_text);
        display.layer.visible = true;
        if (override_style) { display.layer.style = *override_style; }
        if (condition && source.data().judgement == workflow::Judgement::NotEvaluated) { return std::monostate{}; }
        // The formatter's text may contain "NG". Its color follows execution, not that payload.
        const bool text_ok = condition ? ok : source.data().status == workflow::ExecutionStatus::Succeeded;
        const auto formatted = condition ? std::nullopt : std::optional{QString::fromStdString(*value->as_string())};
        const auto text = result_caption(display, text_ok, formatted, read);
        const auto position = text_position(display, read, frame_->coordinate_frame(), formatted.has_value());
        if (position && !text.isEmpty()) { view_->append_text(text, display, text_ok, *position); }
        return std::monostate{};
    }
    auto style = override_style ? *override_style : module_display::upstream_style(placement, producer, item);
    if (item.text() == "blob_centroids" || item.text() == "blob_aabbs" || item.text() == "blob_boxes" || item.text() == "blob_contours") {
        if (port.text() != "items") { return issue(ErrorCode::TypeMismatch, "Blob layers require the items output."); }
        return view_->append_blob_layer(source, item.text(), style);
    }
    if (item.text() == "bounds" || item.text() == "centroids") {
        auto blobs = read_blobs(source,port);
        if (auto* error = std::get_if<Diagnostic>(&blobs)) { return *error; }
        const auto marker = item.text() == "bounds" ? ImageView::BlobMarker::Bounds : ImageView::BlobMarker::Centroids;
        return view_->append_blob_annotations(std::get<std::vector<BlobAnnotation>>(blobs), marker, style, ok);
    }
    if (geometry_display_item(value->type().kind()) != item.text()) {
        return issue(ErrorCode::TypeMismatch, "The output does not match the selected graphic layer.");
    }
    if (source.data().judgement == workflow::Judgement::NotEvaluated) { style.ok_color.clear(); style.ng_color.clear(); }
    if (const auto* mask = value->as_raster_mask()) { return view_->set_overlays({}, *mask, true, style, ok); }
    if (const auto* region = value->as_region2d()) { return view_->set_overlays(*region, {}, true, style, ok); }
    return view_->append_geometry(*value, style, ok);
}

void ImagePanel::set_sources(const QStringList& labels, int selected, ThumbnailProvider thumbnail)
{
    const QSignalBlocker block(sources_);
    const QSignalBlocker selection(thumbnails_->selectionModel());
    thumbnail_delegate_->reset(std::move(thumbnail));
    sources_->clear();
    sources_->addItems(labels);
    if (mode_==Mode::Module) {
        for (int i=0;i<sources_->count();++i) { sources_->setItemData(i,i==selected?Qt::Checked:Qt::Unchecked,Qt::CheckStateRole); }
    }
    for (int row = 0; row < sources_->count(); ++row) { sources_->setItemData(row, labels[row], Qt::ToolTipRole); }
    sources_->setCurrentIndex(selected);
    sources_->updateGeometry();
    thumbnails_->setCurrentIndex(sources_->model()->index(selected, 0));
    sources_->setToolTip(sources_->currentText());
    sources_->setVisible(!labels.isEmpty());
    thumbnails_->setVisible(mode_==Mode::Standard && labels.size() > 1);
}

int ImagePanel::selected_source() const { return sources_->currentIndex(); }
void ImagePanel::select_source(int index) { sources_->setCurrentIndex(index); }

void ImagePanel::set_manual_view(bool manual)
{
    follow_->setVisible(manual);
    sources_->setVisible(!manual && sources_->count() > 0);
    thumbnails_->setVisible(mode_==Mode::Standard && !manual && sources_->count() > 1);
    if (manual) { set_input_view({}); }
}

void ImagePanel::clear_overlays()
{
    blob_result_.reset();
    text_presentation_.reset();
    region_presentation_.reset();
    overlay_notice_.clear();
    view_->clear_overlays();
    roi_toggle_->hide();
    roi_toggle_->setEnabled(false);
    view_->set_roi_visible(true);
}

void ImagePanel::clear_frame(bool retain_view)
{
    set_image_name({});
    set_input_view({});
    overlay_notice_.clear();
    view_->clear_image(retain_view);
    roi_toggle_->hide();
    roi_toggle_->setEnabled(false);
    frame_.reset();
    blob_result_.reset();
    text_presentation_.reset();
    region_presentation_.reset();
    if (!retain_view) { source_.reset(); }
    image_info_->setText(QStringLiteral("暂无图像"));
    image_info_->setToolTip({});
    set_provenance({});
    pixel_info_->clear();
    emit frame_changed();
}

} // namespace visionpro::ui
