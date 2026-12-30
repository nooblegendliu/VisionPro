#include "image_source_strip.hpp"
#include "background_result.hpp"
#include "control_scene.hpp"
#include "image_source_fields.hpp"
#include "workspace_appearance.hpp"
#include "workspace_style.hpp"
#include "../infrastructure/solution_images.hpp"
#include <visionpro/core/id_factory.hpp>
#include <QAction>
#include <QCheckBox>
#include <QComboBox>
#include <QDesktopServices>
#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QFileSystemWatcher>
#include <QHBoxLayout>
#include <QImageReader>
#include <QKeyEvent>
#include <QLabel>
#include <QListWidget>
#include <QMenu>
#include <QSettings>
#include <QMouseEvent>
#include <QPainter>
#include <QPushButton>
#include <QSignalBlocker>
#include <QStyledItemDelegate>
#include <QStyleOptionViewItem>
#include <QScrollBar>
#include <QTimer>
#include <QToolButton>
#include <QUrl>
#include <QVBoxLayout>
#include <set>
#include <utility>

namespace visionpro::ui {
namespace {
using namespace core;
using namespace workflow;

constexpr int thumb_width = 68;
constexpr int thumb_height = 50;

// Keep the text, keyboard handling and accessibility of the original checkbox.
class AutoAdvance final : public QCheckBox {
public:
    explicit AutoAdvance(QWidget* parent) : QCheckBox(tr("自动切换"), parent) {}
    QSize sizeHint() const override
    {
        return {fontMetrics().horizontalAdvance(text()) + 50, std::max(fontMetrics().height() + 4, 24)};
    }
    QSize minimumSizeHint() const override { return sizeHint(); }
    bool hitButton(const QPoint& point) const override { return rect().contains(point); }
    void paintEvent(QPaintEvent*) override
    {
        QPainter p(this);
        p.setPen(isEnabled() ? QColor(0xd4d5d6) : QColor(0x96989a));
        p.drawText(rect().adjusted(1, 0, -40, 0), Qt::AlignVCenter | Qt::AlignLeft, text());
        const QRect track(width() - 36, (height() - 16) / 2, 34, 16);
        p.fillRect(track, !isEnabled() ? QColor(0x555657) : isChecked() ? QColor(0xe17115) : QColor(0x171819));
        const QRect knob(track.left() + (isChecked() ? 20 : 0), track.top() - 1, 14, 18);
        QLinearGradient gradient(knob.topLeft(), knob.bottomLeft());
        gradient.setColorAt(0, QColor(0xeeeeee));
        gradient.setColorAt(1, QColor(0x9b9b9b));
        p.fillRect(knob, gradient);
        if (hasFocus()) { p.setPen(QColor(0xff9b47)); p.drawRect(rect().adjusted(0, 0, -1, -1)); }
    }
};

class RunRange final : public QComboBox {
public:
    using QComboBox::QComboBox;
protected:
    void paintEvent(QPaintEvent* event) override
    {
        QComboBox::paintEvent(event);
        QPainter painter(this);
        painter.setPen(Qt::NoPen);
        painter.setBrush(isEnabled() ? QColor(0xbfc1c3) : QColor(0x87898b));
        painter.drawPolygon(QPolygon{{width()-9, height()-3}, {width()-3, height()-9}, {width()-3, height()-3}});
    }
};

class SourceThumbnails final : public QStyledItemDelegate {
public:
    explicit SourceThumbnails(QListWidget* parent) : QStyledItemDelegate(parent), list_(parent) {}
    static QRect check_rect(QRect rect) { return {rect.topLeft() + QPoint{3, 3}, QSize{16, 16}}; }
    static QRect remove_rect(QRect rect) { return {rect.topRight() + QPoint{-19, 3}, QSize{16, 16}}; }
    QSize sizeHint(const QStyleOptionViewItem&, const QModelIndex&) const override
    { return {thumb_width + 4, thumb_height + 2}; }

    void paint(QPainter* p, const QStyleOptionViewItem& option, const QModelIndex& index) const override
    {
        const auto area = option.rect.adjusted(1, 1, -3, -1);
        const bool current = option.state.testFlag(QStyle::State_Selected);
        const bool hovered = option.state.testFlag(QStyle::State_MouseOver);
        const bool checked = index.data(Qt::CheckStateRole).toInt() == Qt::Checked;
        p->save();
        p->fillRect(area, QColor(0x161718));
        const auto icon = qvariant_cast<QIcon>(index.data(Qt::DecorationRole));
        if (!icon.isNull()) {
            icon.paint(p, area.adjusted(1, 1, -1, -1));
        } else {
            p->setPen(QColor(0xcacbcd));
            p->drawText(area, Qt::AlignCenter, QString::number(index.row() + 1));
        }
        p->setPen(current ? QColor(0xff821f) : hovered ? QColor(0xb7b8ba) : QColor(0x454647));
        p->drawRect(area.adjusted(0, 0, -1, -1));
        if (list_->property("showChecks").toBool()) {
            const auto box = check_rect(option.rect);
            p->fillRect(box, checked ? QColor(0xd65c08) : QColor(0x292a2c));
            p->setPen(QColor(0xbcbdbf));
            p->drawRect(box.adjusted(0, 0, -1, -1));
            if (checked) {
                p->save();
                p->translate(box.topLeft());
                p->setRenderHint(QPainter::Antialiasing);
                p->setPen(QPen(Qt::white, 1.8));
                p->drawPolyline(QPolygonF{{3, 8}, {6, 11}, {12, 4}});
                p->restore();
            }
        }
        if (hovered && list_->isEnabled() && list_->property("removable").toBool()) {
            const auto box = remove_rect(option.rect);
            p->fillRect(box, QColor(0x282a2c));
            p->setRenderHint(QPainter::Antialiasing);
            p->setPen(QPen(Qt::white, 1.4));
            p->drawLine(box.topLeft() + QPoint(4,4), box.bottomRight() - QPoint(4,4));
            p->drawLine(box.topRight() + QPoint(-4,4), box.bottomLeft() + QPoint(4,-4));
        }
        p->restore();
    }

    bool editorEvent(QEvent* event, QAbstractItemModel* model, const QStyleOptionViewItem&,
        const QModelIndex& index) override
    {
        if (event->type() != QEvent::KeyPress || static_cast<QKeyEvent*>(event)->key() != Qt::Key_Space
            || !index.flags().testFlag(Qt::ItemIsUserCheckable) || !list_->isEnabled()) { return false; }
        const bool checked = index.data(Qt::CheckStateRole).toInt() == Qt::Checked;
        return model->setData(index, checked ? Qt::Unchecked : Qt::Checked, Qt::CheckStateRole);
    }

private:
    QListWidget* list_;
};

enum class SourceIcon { Add, Folder, Clear };

QIcon source_icon(SourceIcon type)
{
    QPixmap glyph(40, 40);
    glyph.setDevicePixelRatio(2.);
    glyph.fill(Qt::transparent);
    QPainter paint(&glyph);
    paint.setRenderHint(QPainter::Antialiasing);
    paint.setPen(QPen(QColor(0xd0d1d3), 1.5, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
    if (type == SourceIcon::Clear) {
        paint.drawLine(3, 5, 17, 5);
        paint.drawLine(8, 2, 12, 2);
        paint.drawPolyline(QPolygonF{{5, 5}, {6, 17}, {14, 17}, {15, 5}});
        paint.drawLine(8, 8, 8, 14);
        paint.drawLine(12, 8, 12, 14);
    } else {
        if (type == SourceIcon::Folder) {
            paint.drawPolygon(QPolygonF{{2, 4}, {8, 4}, {10, 6}, {18, 6}, {18, 17}, {2, 17}});
            paint.translate(0, 1);
        } else { paint.drawEllipse(QPointF{10, 10}, 8, 8); }
        paint.drawLine(7, 10, 13, 10);
        paint.drawLine(10, 7, 10, 13);
    }
    paint.end();
    return QIcon(glyph);
}

QString path_text(const std::filesystem::path& path) { return QString::fromStdU16String(path.u16string()); }

QString absolute_file(const ResourcePath& path, const std::optional<std::filesystem::path>& base,
    std::span<const infrastructure::NamedResourceRoot> roots)
{
    const auto name = QString::fromStdString(path.path);
    if (path.base == PathBase::Absolute) { return name; }
    if (path.base == PathBase::SolutionDirectory) {
        return base ? QDir(path_text(*base)).filePath(name) : QString{};
    }
    const auto found = std::ranges::find_if(roots, [&](const auto& root) { return root.id == path.named_root; });
    return found == roots.end() ? QString{} : QDir(path_text(found->directory)).filePath(name);
}

QStringList folder_images(const QString& path, const QString& pattern = {})
{
    QDir dir(path);
    const QStringList filters = pattern.isEmpty() || pattern == QStringLiteral("*")
        ? QStringList{"*.bmp","*.png","*.jpg","*.jpeg","*.tif","*.tiff","*.pgm","*.ppm","*.webp"} : QStringList{pattern};
    QStringList result;
    for (const auto& file : dir.entryList(filters, QDir::Files | QDir::Readable, QDir::Name)) {
        result.push_back(dir.filePath(file));
    }
    return result;
}

Node* edit_target(Solution& solution, const NodeTarget& target)
{
    const auto flow = std::ranges::find(solution.workflows, target.workflow, &Workflow::id);
    if (flow == solution.workflows.end()) { return nullptr; }
    const auto node = std::ranges::find(flow->nodes, target.node, &Node::id);
    return node != flow->nodes.end() && is_image_source(&*node) ? &*node : nullptr;
}

bool image_port(const DataType& type)
{
    auto* item = &type;
    while (item->element_type()) { item = item->element_type(); }
    return item->kind() == TypeKind::Image || item->kind() == TypeKind::RasterMask;
}

// Trace only typed data subscriptions. A control predecessor, scalar binding or
// unrelated image offered by the viewer is never authority to edit a sequence.
std::optional<NodeTarget> local_image_source(const ControlGraphModel& model, NodeTarget consumer,
    const std::optional<OutputReference>& displayed)
{
    const auto* flow = find_workflow(model.draft(), consumer.workflow);
    if (!flow) { return {}; }
    using Port = std::variant<std::monostate, InputId, OutputId>;
    struct Endpoint {
        NodeId node;
        Port port;
        bool selected;
        auto operator<=>(const Endpoint&) const = default;
    };
    struct Origins {
        std::set<NodeId> local;
        bool unknown{};
    } all, chosen;
    std::set<Endpoint> visited;
    std::vector<Endpoint> pending{{consumer.node, {}, false}};
    while (!pending.empty()) {
        const auto edge = pending.back();
        pending.pop_back();
        if (!visited.emplace(edge).second) { continue; }
        auto& origins = edge.selected ? chosen : all;
        const auto* node = find_node(*flow, edge.node);
        if (!node) { origins.unknown = true; continue; }
        const auto* group = std::get_if<GroupConfiguration>(&node->configuration);
        const auto* config = std::get_if<ToolConfiguration>(&node->configuration);
        const auto* tool = config ? model.tool_registry().find_descriptor(config->type) : nullptr;
        if (!group && !tool) { origins.unknown = true; continue; }
        std::optional<ToolDescriptor> specialized;
        if (tool && tool->specialize) { specialized = specialize_tool(*tool, *node); tool = &*specialized; }
        const auto follow = [&](const OutputReference& ref) {
            const auto* id = std::get_if<OutputId>(&ref.output);
            if (ref.workflow != flow->id || !id) { origins.unknown = true; return; }
            const bool matches = displayed && displayed->workflow == flow->id && displayed->node == ref.node
                && displayed->output == ref.output;
            pending.push_back({ref.node, *id, edge.selected || matches});
        };
        if (const auto* output = std::get_if<OutputId>(&edge.port)) {
            const auto& ports = group ? group->interface.outputs : tool->outputs;
            const auto port = std::ranges::find(ports, *output, &OutputDescriptor::id);
            if (port == ports.end() || !image_port(port->type)) { origins.unknown = true; continue; }
            if (group) {
                const auto mapping = std::ranges::find(group->outputs, *output, &OutputMapping::output);
                if (mapping != group->outputs.end()) { follow(mapping->source); }
                else { origins.unknown = true; }
                continue;
            }
        }
        if (is_image_source(node)) {
            if (source_enum(*node, "source_type", "Local") == "Local") { origins.local.insert(node->id); }
            else { origins.unknown = true; }
            continue;
        }
        const auto* scoped = std::get_if<InputId>(&edge.port);
        const auto& inputs = group ? group->interface.inputs : tool->inputs;
        bool bound = false;
        for (const auto& binding : node->bindings) {
            const auto* input = std::get_if<InputId>(&binding.target);
            if (!input || (scoped && *scoped != *input)) { continue; }
            const auto port = std::ranges::find(inputs, *input, &InputDescriptor::id);
            if (port == inputs.end() || !image_port(port->type)) { continue; }
            for (const auto& source : binding.sources) {
                bound = true;
                if (const auto* ref = std::get_if<OutputReference>(&source)) { follow(*ref); }
                else if (const auto* from = std::get_if<ScopedInputReference>(&source);
                    from && from->workflow == flow->id && from->group) {
                    pending.push_back({*from->group, from->input, edge.selected});
                } else { origins.unknown = true; }
            }
        }
        if (!bound) { origins.unknown = true; }
    }
    const auto& origins = chosen.unknown || !chosen.local.empty() ? chosen : all;
    if (origins.unknown || origins.local.size() != 1) { return {}; }
    return NodeTarget{flow->id, *origins.local.begin()};
}

using visionpro::infrastructure::detail::sequence_in_use;

struct Thumbnail {
    int row;
    QString file;
    int revision;
    QImage pixels{};
    QString error{};
};
constexpr int thumbnail_revision = Qt::UserRole + 1;
constexpr int thumbnail_queued = Qt::UserRole + 2;

std::vector<ConfigValue> checked_indices(const QListWidget& list, int omit = -1)
{
    std::vector<ConfigValue> indices;
    for (int i = 0; i < list.count(); ++i) {
        if (i != omit && list.item(i)->checkState() == Qt::Checked) {
            indices.emplace_back(ConfigValue::integer(omit >= 0 && i > omit ? i - 1 : i));
        }
    }
    return indices;
}
} // namespace

ImageSourceStrip::ImageSourceStrip(QWidget* parent) : QWidget(parent), watcher_(new QFileSystemWatcher(this))
{
    setObjectName(QStringLiteral("imageSourceStrip"));
    setPalette(workbench_palette());
    setAttribute(Qt::WA_StyledBackground);
    // File pickers opened from this strip remain light. Scope rules to the strip's own controls.
    setStyleSheet(QStringLiteral(R"(
        QWidget#imageSourceStrip { background:#2d2f31; border-top:1px solid #252729; }
        #imageSourceCount { color:#d4d5d6; background:transparent; border:none; }
        #imageSourceThumbnails { background:#2d2f31; border:none; outline:none; }
        #imageSourceThumbnails QScrollBar:horizontal { background:#242527; height:6px; margin:0; }
        #imageSourceThumbnails QScrollBar::handle:horizontal { background:#74777b; min-width:24px; }
        #imageSourceThumbnails QScrollBar::add-line:horizontal,
        #imageSourceThumbnails QScrollBar::sub-line:horizontal { width:0; }
        #imageSourceRange { color:#d8dbdf; background:#222427; border:1px solid #515358; padding:1px 5px; }
        #imageSourceRange::drop-down { width:15px; border:none; }
        #imageSourceRange:disabled { color:#a8abaf; }
        #imageSourceRange QAbstractItemView {
            color:#e1e1e2; background:#313234; selection-background-color:#565759; selection-color:white;
        }
        #imageSourceStrip > QPushButton, #imageSourceStrip > QToolButton, QToolButton#firstSourceImage {
            color:#c5c6c8; border:none; padding:0; background:transparent;
        }
        QToolButton#firstSourceImage { background:#3d3e40; }
        #imageSourceStrip > QPushButton:hover:enabled, #imageSourceStrip > QToolButton:hover:enabled,
        QToolButton#firstSourceImage:hover:enabled { background:#505154; }
        #imageSourceStrip > QPushButton:focus, #imageSourceStrip > QToolButton:focus,
        #firstSourceImage:focus, #imageSourceRange:focus { border:1px solid #ed812f; }
    )"));
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(6, 2, 4, 3);
    layout->setSpacing(1);
    auto* bar = new QHBoxLayout;
    bar->setSpacing(4);
    count_ = new QLabel(tr("图像源"), this);
    count_->setObjectName("imageSourceCount");
    count_->setMinimumWidth(62);
    count_->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Preferred);
    next_ = new AutoAdvance(this);
    next_->setObjectName("imageSourceAutoNext");
    range_ = new RunRange(this);
    range_->addItems({tr("运行全部"), tr("运行选中")});
    range_->setAccessibleName(tr("图像源运行范围"));
    range_->setObjectName("imageSourceRange");
    auto command = [this](SourceIcon icon, const QString& title) {
        auto* button = new QPushButton(source_icon(icon), QString{}, this);
        button->setToolTip(title);
        button->setAccessibleName(title);
        button->setIconSize({17, 17});
        button->setFixedSize(23, 23);
        return button;
    };
    add_ = command(SourceIcon::Add, tr("添加图片"));
    add_->setObjectName("addSourceImages");
    folder_ = command(SourceIcon::Folder, tr("添加文件夹"));
    folder_->setObjectName("addSourceFolder");
    const auto import_files = [this](QStringList chosen, QString folder) {
        on_worker(this, [chosen = std::move(chosen), folder]() mutable -> Result<QStringList> {
            if (!folder.isEmpty()) {
                auto listed = infrastructure::image_directory_files(std::filesystem::path(folder.toStdU16String()));
                if (const auto* bad = std::get_if<Diagnostic>(&listed)) { return *bad; }
                for (const auto& path : std::get<std::vector<std::filesystem::path>>(listed)) {
                    chosen.push_back(QDir::fromNativeSeparators(path_text(path)));
                }
            }
            static const QStringList supported{"bmp", "png", "jpg", "jpeg", "tif", "tiff", "pgm", "ppm", "webp"};
            QStringList invalid;
            for (auto& path : chosen) {
                path = QDir::cleanPath(path);
                QFile file(path);
                if (!supported.contains(QFileInfo(path).suffix(), Qt::CaseInsensitive)) { invalid << path + tr("（格式不支持）"); }
                else if (!file.open(QIODevice::ReadOnly) || file.size() <= 0) { invalid << path + tr("（文件为空或无法读取）"); }
            }
            if (!invalid.isEmpty()) {
                return Diagnostic{ErrorCode::InputUnavailable, Severity::Error, {},
                    tr("本次未导入，以下图片不可用：%1").arg(invalid.join(QStringLiteral("、"))).toStdString()};
            }
            return chosen;
        }, [this, target = target_, generation = generation_](Result<QStringList> result) {
            if (target != target_ || generation != generation_ || !editable_ || preview_locked_) { return; }
            if (const auto* bad = std::get_if<Diagnostic>(&result)) { emit notice(QString::fromStdString(bad->message)); return; }
            const auto& files = std::get<QStringList>(result);
            if (files.empty()) { emit notice(tr("文件夹内没有可读图像")); return; }
            add_files(files);
        });
    };
    connect(folder_, &QPushButton::clicked, this, [this, import_files] {
        const auto path = QFileDialog::getExistingDirectory(this, tr("添加文件夹内的图像"), last_directory());
        if (!path.isEmpty()) { import_files({}, path); }
    });
    clear_ = command(SourceIcon::Clear, tr("清空图像清单"));
    clear_->setObjectName("clearSourceImages");
    connect(clear_, &QPushButton::clicked, this, [this] { write_list({}); });
    bar->addWidget(count_);
    bar->addStretch();
    bar->addWidget(next_);
    bar->addSpacing(8);
    bar->addWidget(range_);
    bar->addSpacing(6);
    bar->addWidget(add_);
    bar->addWidget(folder_);
    bar->addWidget(clear_);
    auto* collapse = new QToolButton(this);
    collapse->setObjectName("collapseImageSourceStrip");
    collapse->setAutoRaise(true);
    collapse->setCheckable(true);
    collapse->setArrowType(Qt::DownArrow);
    collapse->setFixedSize(20, 23);
    collapse->setAccessibleName(tr("收起或展开缩略图"));
    collapse->setToolTip(collapse->accessibleName());
    bar->addWidget(collapse);
    layout->addLayout(bar);
    list_ = new QListWidget(this);
    list_->setObjectName("imageSourceThumbnails");
    list_->setAccessibleName(tr("本地图像缩略图与运行选择"));
    list_->setFlow(QListView::LeftToRight);
    list_->setViewMode(QListView::IconMode);
    list_->setWrapping(false);
    list_->setMovement(QListView::Static);
    list_->setItemDelegate(new SourceThumbnails(list_));
    list_->setMouseTracking(true);
    list_->installEventFilter(this);
    list_->viewport()->installEventFilter(this);
    list_->setUniformItemSizes(true);
    list_->setHorizontalScrollMode(QAbstractItemView::ScrollPerPixel);
    list_->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    list_->setIconSize({thumb_width, thumb_height});
    list_->setGridSize({thumb_width + 4, thumb_height + 2});
    list_->setFixedHeight(thumb_height + 9);
    auto* thumbnails = new QWidget(this);
    auto* navigator = new QHBoxLayout(thumbnails);
    navigator->setContentsMargins(0, 0, 0, 0);
    navigator->setSpacing(2);
    first_ = new QToolButton(thumbnails);
    first_->setObjectName("firstSourceImage");
    first_->setArrowType(Qt::RightArrow);
    first_->setFixedSize(15, thumb_height);
    first_->setToolTip(tr("调试首张图像"));
    first_->setAccessibleName(first_->toolTip());
    connect(first_, &QToolButton::clicked, this, [this] {
        if (!preview_locked_ && list_->count()) { list_->setCurrentRow(0); preview(0); }
    });
    navigator->addWidget(first_, 0, Qt::AlignTop);
    navigator->addWidget(list_,1);
    connect(list_, &QListWidget::currentRowChanged, this, [this] { update_navigation(); });
    layout->addWidget(thumbnails);
    connect(collapse, &QToolButton::toggled, this, [thumbnails,collapse](bool folded) {
        thumbnails->setVisible(!folded);
        collapse->setArrowType(folded ? Qt::RightArrow : Qt::DownArrow);
    });
    connect(add_, &QPushButton::clicked, this, [this, import_files] {
        auto files = QFileDialog::getOpenFileNames(this, tr("添加图像"), last_directory(), tr("图像 (*.png *.jpg *.jpeg *.bmp *.tif *.tiff *.pgm *.ppm *.webp);;所有文件 (*)"));
        if (!files.empty()) { import_files(std::move(files), {}); }
    });
    connect(next_, &QCheckBox::toggled, this, [this](bool on) { set_parameter("auto_next", ConfigValue::boolean(on)); });
    connect(range_, &QComboBox::activated, this, [this](int index) { set_parameter("selected_only", ConfigValue::boolean(index == 1)); });
    connect(list_, &QListWidget::itemChanged, this, [this](QListWidgetItem*) {
        const auto* node = selected_node();
        if (node && source_flag(*node, "subscribe_folder")) {
            std::vector<ConfigValue> names;
            for (int i = 0; i < list_->count(); ++i) {
                if (list_->item(i)->checkState() == Qt::Checked) {
                    names.push_back(std::get<ConfigValue>(ConfigValue::string(QFileInfo(resolved_.at(i)).fileName().toStdString())));
                }
            }
            set_parameter("selected_files",std::get<ConfigValue>(ConfigValue::list(DataType::string(),names)));
        } else { set_parameter("selected_indices", std::get<ConfigValue>(ConfigValue::list(DataType::integer(), checked_indices(*list_)))); }
    });
    connect(list_, &QListWidget::itemClicked, this, [this](QListWidgetItem* item) { preview(list_->row(item)); });
    connect(watcher_, &QFileSystemWatcher::directoryChanged, this, [this] { if (watching_) { load_entries(true); } });
    connect(watcher_, &QFileSystemWatcher::fileChanged, this, [this](const QString& file) {
        if (!watching_ && !watched_path_.isEmpty()) { return; }
        const QSignalBlocker blocked(list_);
        int first = -1;
        for (int i = 0; i < list_->count(); ++i) {
            if (resolved_.at(i) != file) { continue; }
            if (first < 0) { first = i; }
            auto* item = list_->item(i);
            item->setData(thumbnail_revision, item->data(thumbnail_revision).toInt() + 1);
            item->setData(thumbnail_queued, false);
            item->setIcon({});
        }
        if (first >= 0) { load_thumbnails(generation_, first); }
    });
    hide();
}

QString ImageSourceStrip::last_directory() const
{
    const auto* node = selected_node();
    const auto* stored = node ? source_value(*node, "import_paths") : nullptr;
    const auto* paths = stored ? stored->elements() : nullptr;
    if (files_.empty() && paths && !paths->empty() && paths->front().as_string()) {
        const QFileInfo hint(QString::fromStdString(*paths->front().as_string()));
        if (hint.isAbsolute()) { return hint.absolutePath(); }
        if (directory_) { return QFileInfo(QDir(path_text(*directory_)), hint.filePath()).absolutePath(); }
    }
    return QSettings().value("imageSource/lastDirectory").toString();
}

bool ImageSourceStrip::eventFilter(QObject* object, QEvent* event)
{
    if (object == list_ && event->type() == QEvent::KeyPress) {
        const auto key = static_cast<QKeyEvent*>(event)->key();
        if (key == Qt::Key_Return || key == Qt::Key_Enter) { preview(list_->currentRow()); return true; }
    }
    if (object != list_->viewport()) { return false; }
    if (event->type() == QEvent::ContextMenu) { return true; }
    if (event->type() != QEvent::MouseButtonPress && event->type() != QEvent::MouseButtonDblClick
        && event->type() != QEvent::MouseButtonRelease) { return false; }
    const auto* mouse = static_cast<QMouseEvent*>(event);
    const auto point = mouse->position().toPoint();
    // QListWidget can change its current item on press. Own both edges of the
    // right click, including blank space and the check/remove overlays.
    if (mouse->button() == Qt::RightButton) {
        if (event->type() == QEvent::MouseButtonRelease) {
            const auto index = std::exchange(pressed_thumbnail_, QPersistentModelIndex{});
            if (mouse->buttons() == Qt::NoButton && index.isValid() && index == list_->indexAt(point)) {
                show_file_menu(index, mouse->globalPosition().toPoint());
            }
        } else {
            pressed_thumbnail_ = list_->indexAt(point);
        }
        return true;
    }
    if (mouse->button() != Qt::LeftButton) { return false; }
    auto* item = list_->itemAt(point);
    const auto rect = item ? list_->visualItemRect(item) : QRect{};
    const bool remove = item && list_->property("removable").toBool() && SourceThumbnails::remove_rect(rect).contains(point);
    const bool check = item && list_->property("showChecks").toBool() && SourceThumbnails::check_rect(rect).contains(point);
    // Both edges belong to the overlay. Neither may change the current row or generate a pick.
    if (event->type() != QEvent::MouseButtonRelease) {
        pressed_row_ = (remove || check) ? list_->row(item) : -1;
        pressed_remove_ = remove;
        return pressed_row_ >= 0;
    }
    const int row = std::exchange(pressed_row_, -1);
    if (row < 0) { return false; }
    if (!preview_locked_ && item && list_->row(item) == row) {
        if (remove && pressed_remove_) { remove_entry(row); }
        if (check && !pressed_remove_ && item->flags().testFlag(Qt::ItemIsUserCheckable)) {
            item->setCheckState(item->checkState() == Qt::Checked ? Qt::Unchecked : Qt::Checked);
        }
    }
    return true;
}

void ImageSourceStrip::show_file_menu(QPersistentModelIndex index, QPoint position)
{
    if (preview_locked_ || !selected_node() || !list_->isVisible()) { return; }
    const int row = index.row();
    const auto path = resolved_.value(row);
    const QFileInfo file(path);
    auto* menu = new QMenu(this);
    menu->setObjectName("sourceThumbnailMenu");
    menu->setAttribute(Qt::WA_DeleteOnClose);
    style_context_menu(*menu);
    auto* open = menu->addAction(tr("打开文件所在目录"));
    open->setObjectName("openSourceImageDirectory");
    open->setEnabled(file.isAbsolute() && file.isFile());
    const auto revision = scene_ ? std::optional{scene_->revision()} : std::nullopt;
    connect(open, &QAction::triggered, this, [this, index, row, path, revision, scene = scene_, model = model_,
        solution = model_->draft().id, flow = model_->workflow_id(), scope = model_->scope(),
        target = target_, consumer = consumer_, generation = generation_] {
        if (!model || model != model_ || model->draft().id != solution || scene != scene_
            || (revision && (!scene || *revision != scene->revision())) || model->workflow_id() != flow
            || model->scope() != scope || target != target_ || consumer != consumer_
            || preview_locked_ || !list_->isVisible() || !selected_node()) { return; }
        if (generation != generation_ || !index.isValid() || index.row() != row || resolved_.value(row) != path) {
            emit notice(tr("图像清单已更新，请重新选择图像。"));
            return;
        }
        const QFileInfo current(path);
        if (!current.isAbsolute() || !current.isFile()) {
            emit notice(tr("图像文件不存在或无法访问：%1").arg(path));
            return;
        }
        if (!QDesktopServices::openUrl(QUrl::fromLocalFile(current.absolutePath()))) {
            emit notice(tr("无法打开文件所在目录：%1").arg(current.absolutePath()));
        }
    });
    menu->popup(position);
}

void ImageSourceStrip::remove_entry(int i)
{
    if (i < 0 || static_cast<std::size_t>(i) >= files_.size() || !clear_->isEnabled()) { return; }
    if (files_.size() == 1) { write_list({}); return; }
    auto sequence = explicit_sequence();
    auto& paths = std::get<std::vector<ResourcePath>>(sequence.selection);
    paths.erase(paths.begin() + i);
    auto& hashes = sequence.embedded_sha256;
    if (!hashes.empty()) {
        if (hashes.size() != files_.size()) { emit notice(tr("图像清单与摘要数量不一致。")); return; }
        hashes.erase(hashes.begin() + i);
    }
    if (sequence.initial_index > static_cast<std::size_t>(i)) { --sequence.initial_index; }
    sequence.initial_index = std::min(sequence.initial_index, paths.size() - 1);
    write_list(std::move(sequence), i);
}

const Node* ImageSourceStrip::selected_node() const
{
    const auto* flow = target_ && model_ ? find_workflow(model_->draft(), target_->workflow) : nullptr;
    return flow ? find_node(*flow, target_->node) : nullptr;
}

const ResourceDefinition* ImageSourceStrip::selected_resource() const
{
    const auto* node = selected_node();
    if (!node) { return nullptr; }
    const auto& catalog = model_->draft().resources;
    for (const auto& slot : node->resources) {
        if (slot.slot.text() != "sequence" && slot.slot.text() != "source") { continue; }
        const auto found = std::ranges::find(catalog, slot.resource.id, &ResourceDefinition::id);
        if (found != catalog.end()) { return &*found; }
    }
    return nullptr;
}

void ImageSourceStrip::set_selection(ControlGraphModel* model, ControlScene* scene, std::optional<NodeTarget> consumer,
    const std::optional<std::filesystem::path>& directory, std::span<const infrastructure::NamedResourceRoot> roots, bool editable,
    const std::optional<OutputReference>& displayed)
{
    const auto target = model && consumer ? local_image_source(*model, *consumer, displayed) : std::nullopt;
    const bool changed = target_ != target || model_ != model;
    if (consumer != consumer_) { cancel_preview(); }
    consumer_ = consumer;
    if (model_ != model) { created_sequences_.clear(); }
    model_ = model; scene_ = scene; target_ = target; directory_ = directory; roots_.assign(roots.begin(), roots.end());
    const auto* node = selected_node();
    const bool local = is_image_source(node) && source_enum(*node, "source_type", "Local") == "Local";
    editable_ = editable && local;
    setVisible(local);
    const bool previously_watching = watching_;
    watching_ = local && source_flag(*node, "subscribe_folder") && source_flag(*node, "refresh_thumbnails");
    if (!local || changed) {
        if (!files_.empty() || requested_) { invalidate_preview(); }
        ++generation_;
        if (!watcher_->directories().isEmpty()) { watcher_->removePaths(watcher_->directories()); }
        if (!watcher_->files().isEmpty()) { watcher_->removePaths(watcher_->files()); }
        watched_path_.clear(); files_.clear(); resolved_.clear(); list_->clear();
    }
    if (!local) { update_navigation(); return; }
    const QSignalBlocker a(next_), b(range_);
    next_->setChecked(source_flag(*node, "auto_next", true));
    range_->setCurrentIndex(source_flag(*node, "selected_only") ? 1 : 0);
    count_->setToolTip(QString::fromStdString(node->name));
    const bool managing = consumer_ == target_;
    add_->setVisible(managing);
    folder_->setVisible(managing);
    clear_->setVisible(managing);
    update_navigation();
    load_entries(watching_ && !previously_watching);
}

void ImageSourceStrip::load_entries(bool force)
{
    const auto* node = selected_node();
    if (!node || !is_image_source(node)) { return; }
    std::vector<ResourcePath> paths;
    QString folder, pattern;
    bool descending = false;
    if (source_flag(*node, "subscribe_folder")) {
        const auto* value = source_value(*node, "folder_path");
        std::optional<QString> current;
        if (!value) {
            const auto binding = std::ranges::find(node->bindings, BindingTarget{source_key<ParameterId>("folder_path")}, &Binding::target);
            const auto* ref = binding != node->bindings.end() && binding->sources.size()==1
                ? std::get_if<GlobalReference>(&binding->sources.front()) : nullptr;
            if (ref && ref->selector.empty()) {
                if (read_folder_variable) { current = read_folder_variable(*ref); }
                if (!current && (!ref->required_revision || *ref->required_revision == 0)) {
                    const auto& vars = model_->draft().variables;
                    const auto it = std::ranges::find(vars,ref->variable,&GlobalVariableDefinition::id);
                    if (it != vars.end()) { value = &it->initial_value; }
                }
            }
        }
        if (current) { folder = *current; }
        else if (value && value->as_string()) { folder = QString::fromUtf8(*value->as_string()); }
        if (!QDir::isAbsolutePath(folder)) { folder.clear(); }
    } else {
        const auto& resources = model_->draft().resources;
        for (const auto& binding : node->resources) {
            if (binding.slot.text() != "source" && binding.slot.text() != "sequence") { continue; }
            const auto it = std::ranges::find(resources, binding.resource.id, &ResourceDefinition::id);
            if (it == resources.end()) { continue; }
            if (const auto* file = std::get_if<ManagedResource>(&it->location)) { paths.push_back(file->path); }
            if (const auto* file = std::get_if<ExternalFileResource>(&it->location)) { paths.push_back(file->path); }
            if (const auto* seq = std::get_if<ImageSequenceResource>(&it->location)) {
                if (const auto* files = std::get_if<std::vector<ResourcePath>>(&seq->selection)) { paths = *files; }
                else {
                    const auto& dir = std::get<DirectorySelection>(seq->selection);
                    folder = absolute_file(dir.directory, directory_, roots_); pattern = QString::fromStdString(dir.filename_pattern);
                    descending = seq->sort == SequenceSort::NameDescending;
                }
            }
        }
    }
    const bool changed = watched_path_ != folder || directory_pattern_ != pattern || directory_descending_ != descending;
    if (changed || (!watching_ && !watcher_->directories().isEmpty())) {
        if (!watcher_->directories().isEmpty()) { watcher_->removePaths(watcher_->directories()); }
        watched_path_ = folder;
        directory_pattern_ = pattern;
        directory_descending_ = descending;
    }
    if (watching_ && !folder.isEmpty() && !watcher_->directories().contains(folder)) { watcher_->addPath(folder); }
    if (!folder.isEmpty()) {
        if (!changed && !force) { update_checks(); return; }
        if (changed && !resolved_.empty()) { set_paths({}, {}); }
        const auto generation = ++generation_;
        on_worker(this, [folder,pattern,descending]() -> Result<QStringList> {
            QStringList files;
            if (pattern.isEmpty()) {
                auto result = infrastructure::image_directory_files(std::filesystem::path(folder.toStdU16String()));
                if (const auto* bad = std::get_if<Diagnostic>(&result)) { return *bad; }
                for (const auto& file : std::get<std::vector<std::filesystem::path>>(result)) {
                    files << QDir::fromNativeSeparators(path_text(file));
                }
            } else { files = folder_images(folder, pattern); }
            if (descending) { std::ranges::reverse(files); }
            return files;
        }, [this,generation](Result<QStringList> result) {
            if (generation != generation_) { return; }
            if (std::holds_alternative<Diagnostic>(result)) {
                if (!property("folderOffline").toBool()) { emit notice(tr("订阅目录暂不可用：%1").arg(watched_path_)); }
                setProperty("folderOffline", true);
                QTimer::singleShot(1000, this, [this,generation] {
                    if (watching_ && generation_ == generation) { load_entries(true); }
                });
                return;
            }
            setProperty("folderOffline", false);
            auto files = std::get<QStringList>(std::move(result));
            std::vector<ResourcePath> entries;
            for (const auto& f : files) { entries.push_back({PathBase::Absolute, f.toStdString(), {}}); }
            set_paths(std::move(entries), std::move(files), true);
        });
    } else {
        if (changed) { ++generation_; }
        QStringList resolved;
        for (const auto& path : paths) { resolved.push_back(absolute_file(path, directory_, roots_)); }
        set_paths(std::move(paths), std::move(resolved));
    }
}

void ImageSourceStrip::set_paths(std::vector<ResourcePath> paths, QStringList resolved, bool force)
{
    const auto* node = selected_node();
    const auto* stored = node && !source_flag(*node, "subscribe_folder") ? source_value(*node, "source_names") : nullptr;
    const auto* names = stored ? stored->elements() : nullptr;
    files_ = std::move(paths);
    const bool same_files = !force && resolved_ == resolved && list_->count() == resolved.size();
    if (!same_files) { pressed_row_ = -1; invalidate_preview(); }
    const auto row = list_->currentRow();
    const auto previous = resolved_.value(list_->currentRow());
    resolved_ = std::move(resolved);
    const QSignalBlocker block(list_);
    if (!same_files) { list_->clear(); }
    for (std::size_t i = 0; i < files_.size(); ++i) {
        const auto* name = names && i < names->size() ? (*names)[i].as_string() : nullptr;
        const auto shown = QString::fromStdString(files_[i].path);
        auto* item = same_files ? list_->item(static_cast<int>(i)) : new QListWidgetItem(list_);
        item->setText(name && !name->empty() ? QString::fromStdString(*name) : QFileInfo(shown).fileName());
        item->setToolTip(item->text() + "\n" + resolved_.value(static_cast<int>(i), shown));
    }
    if (same_files) { update_checks(); return; }
    const auto generation = ++generation_;
    if (!watcher_->files().isEmpty()) { watcher_->removePaths(watcher_->files()); }
    if ((watching_ || watched_path_.isEmpty()) && !resolved_.isEmpty()) {
        auto watched = resolved_;
        watched.removeAll(QString{});
        watched.removeDuplicates();
        if (!watched.empty()) { watcher_->addPaths(watched); }
    }
    list_->setCurrentRow(row >= 0 && resolved_.value(row) == previous ? row : std::max(0, static_cast<int>(resolved_.indexOf(previous))));
    update_checks();
    load_thumbnails(generation, 0);
}

void ImageSourceStrip::load_thumbnails(std::uint64_t generation, int start)
{
    if (generation != generation_ || start >= resolved_.size()) { return; }
    const QSignalBlocker quiet(list_);
    std::vector<Thumbnail> batch;
    const auto enqueue = [&](int row) {
        auto* item = list_->item(row);
        if (!item || item->data(thumbnail_queued).toBool()) { return; }
        item->setData(thumbnail_queued, true);
        batch.push_back({row, resolved_.at(row), item->data(thumbnail_revision).toInt()});
    };
    const int width = list_->gridSize().width();
    const int first = list_->horizontalScrollBar()->value() / width;
    const int last = std::min(list_->count(), first + list_->viewport()->width() / width + 2);
    for (int row = first; row < last; ++row) { enqueue(row); }
    while (start < list_->count() && batch.size() < 20) { enqueue(start++); }
    if (batch.empty()) { return; }
    using Loaded = Result<std::vector<Thumbnail>>;
    on_worker(this, [batch = std::move(batch)]() mutable -> Loaded {
        for (auto& item : batch) {
            const auto path = std::filesystem::path(item.file.toStdU16String());
            const auto before = infrastructure::local_image_version(path);
            if (!before) { item.error = tr("文件不可访问"); continue; }
            QImageReader reader(item.file);
            const auto size = reader.size();
            if (size.isValid()) { reader.setScaledSize(size.scaled(thumb_width, thumb_height, Qt::KeepAspectRatio)); }
            item.pixels = reader.read();
            if (item.pixels.isNull()) { item.error = reader.errorString(); }
            else if (infrastructure::local_image_version(path) != before) {
                item.pixels = {};
                item.error = tr("图片正在更改");
            }
        }
        return std::move(batch);
    }, [this, generation, start](Loaded result) {
        if (generation != generation_) { return; }
        if (const auto* bad = std::get_if<Diagnostic>(&result)) { emit notice(QString::fromStdString(bad->message)); return; }
        const QSignalBlocker blocked(list_);
        for (const auto& entry : std::get<std::vector<Thumbnail>>(result)) {
            auto* item = list_->item(entry.row);
            if (!item || item->data(thumbnail_revision).toInt() != entry.revision) { continue; }
            item->setToolTip(item->text() + "\n" + entry.file + (entry.error.isEmpty() ? QString{} : "\n" + entry.error));
            if (!entry.pixels.isNull()) { item->setIcon(QPixmap::fromImage(entry.pixels)); }
        }
        load_thumbnails(generation, start);
    });
}

void ImageSourceStrip::refresh_bound_folder()
{
    const auto* node = selected_node();
    if (watching_ && node && !source_value(*node, "folder_path")) { load_entries(); }
}

void ImageSourceStrip::update_checks()
{
    const auto* node = selected_node(); if (!node) { return; }
    const bool folder = source_flag(*node,"subscribe_folder");
    const auto* value = source_value(*node, folder ? "selected_files" : "selected_indices");
    const auto* indices = value ? value->elements() : nullptr;
    const QSignalBlocker block(list_);
    for (int i = 0; i < list_->count(); ++i) {
        auto* item = list_->item(i);
        item->setFlags(item->flags().setFlag(Qt::ItemIsUserCheckable, editable_ && range_->currentIndex() == 1));
        const auto name = QFileInfo(resolved_.value(i)).fileName().toStdString();
        const bool checked = indices && std::ranges::any_of(*indices, [i,&name,folder](const auto& v) {
            return folder ? v.as_string() && *v.as_string() == name : v.as_int64() && *v.as_int64() == i;
        });
        item->setCheckState(checked ? Qt::Checked : Qt::Unchecked);
    }
    update_navigation();
}

void ImageSourceStrip::set_preview_locked(bool locked)
{
    if (preview_locked_ == locked) { return; }
    preview_locked_ = locked;
    if (locked) { cancel_preview(); }
    list_->setEnabled(!locked);
    update_navigation();
}

void ImageSourceStrip::update_navigation()
{
    const int row = list_->currentRow();
    const bool available = target_ && !preview_locked_ && row >= 0 && row < list_->count();
    const auto* node = selected_node();
    const bool managing = node && editable_ && !preview_locked_ && consumer_ == target_;
    const bool files_editable = managing && !source_flag(*node, "subscribe_folder");
    next_->setEnabled(node && editable_ && !preview_locked_);
    range_->setEnabled(node && editable_ && !preview_locked_);
    add_->setEnabled(files_editable);
    folder_->setEnabled(files_editable);
    clear_->setEnabled(files_editable && !files_.empty());
    list_->setProperty("removable", files_editable);
    list_->setProperty("showChecks", range_->currentIndex() == 1);
    count_->setText(tr("图像源 (%1/%2)").arg(row + 1).arg(list_->count()));
    first_->setEnabled(available);
    emit navigation_changed(row, list_->count(), preview_locked_ || !target_);
}

void ImageSourceStrip::follow_result_file(const NodeTarget& producer, const QString& path, std::optional<std::size_t> index)
{
    if (producer != target_ || requested_ || path.isEmpty() || resolved_.size() < 2) { return; }
    const auto file = QDir::cleanPath(path);
    int match = -1;
    if (index && *index < static_cast<std::size_t>(resolved_.size()) && QDir::cleanPath(resolved_[static_cast<int>(*index)]) == file) {
        match = static_cast<int>(*index);
    }
    else for (int i = 0; i < resolved_.size(); ++i) {
        if (QDir::cleanPath(resolved_[i]) != file) { continue; }
        if (match != -1) { return; } // Repeated file paths do not identify a unique sequence entry.
        match = i;
    }
    if (match < 0 || match == list_->currentRow()) { return; }
    // Change only the browsing position. Do not start a manual preview or change the run selection.
    list_->setCurrentRow(match);
    list_->scrollToItem(list_->item(match));
}

void ImageSourceStrip::step_preview(int offset)
{
    if (preview_locked_ || !target_ || (offset != -1 && offset != 1)) { return; }
    const int row = list_->currentRow() + offset;
    if (row < 0 || row >= list_->count()) { return; }
    list_->setCurrentRow(row);
    list_->scrollToItem(list_->item(row));
    preview(row);
}

void ImageSourceStrip::set_parameter(std::string_view name, ConfigValue value)
{
    if (!editable_ || preview_locked_ || !target_) { return; }
    const auto target = *target_;
    scene_->edit_draft(tr("编辑图像序列设置"), [&](Solution& draft) -> Result<std::monostate> {
        if (auto* node = edit_target(draft, target)) { set_source_value(*node, name, value); }
        return std::monostate{};
    });
}

ImageSequenceResource ImageSourceStrip::explicit_sequence() const
{
    const auto* source = selected_resource();
    if (const auto* sequence = source ? std::get_if<ImageSequenceResource>(&source->location) : nullptr) {
        auto next = *sequence;
        if (std::holds_alternative<DirectorySelection>(next.selection)) {
            // Editing individual members freezes the visible directory order.
            next.selection = files_;
            next.sort = SequenceSort::ExplicitOrder;
        }
        return next;
    }
    return {files_, SequenceSort::ExplicitOrder, SequenceAdvance::PerInvocation,
        SequenceRepeat::Loop, SequenceMissing::Fail, SequenceTrigger::Manual, 0};
}

void ImageSourceStrip::add_files(const QStringList& files)
{
    const auto* node = selected_node();
    if (files.isEmpty() || preview_locked_ || consumer_ != target_ || !editable_ || !node || source_flag(*node, "subscribe_folder")) { return; }
    std::vector<ResourcePath> added;
    added.reserve(files.size());
    for (const auto& file : files) {
        if (!QDir::isAbsolutePath(file)) { emit notice(tr("请选择具有绝对路径的图片")); return; }
        added.push_back({PathBase::Absolute, QDir::cleanPath(file).toStdString(), {}});
    }
    const auto* resource = selected_resource();
    const auto* sequence = resource ? std::get_if<ImageSequenceResource>(&resource->location) : nullptr;
    const auto* external = resource ? std::get_if<ExternalFileResource>(&resource->location) : nullptr;
    const bool immutable = resource && (std::holds_alternative<ManagedResource>(resource->location)
        || (sequence && !sequence->embedded_sha256.empty()) || (external && external->expected_sha256));
    if ((immutable || source_flag(*node, "embed_images")) && files_.size() + added.size() > 120) {
        emit notice(tr("方案存图最多支持 120 张图片。"));
        return;
    }
    if (!immutable) {
        auto next = explicit_sequence();
        auto& paths = std::get<std::vector<ResourcePath>>(next.selection);
        paths.insert(paths.end(), added.begin(), added.end());
        write_list(std::move(next), -1, files);
        return;
    }
    if (!directory_) { emit notice(tr("请先保存方案，再追加内嵌图片。")); return; }
    namespace storage = infrastructure::detail;
    // The worker owns all staged files until the GUI accepts the edit. If the
    // document closes or the sequence changes, rollback also runs off the GUI.
    auto transaction = std::shared_ptr<storage::PackageAssets>(new storage::PackageAssets(model_->draft().id),
        [](storage::PackageAssets* assets) {
            QThreadPool::globalInstance()->start([owned = std::unique_ptr<storage::PackageAssets>(assets)] {});
        });
    using Prepared = Result<ImageSequenceResource>;
    const auto before = std::make_shared<const ResourceDefinition>(*resource);
    on_worker(this, [before, directory = directory_, roots = roots_, added = std::move(added), transaction]() mutable -> Prepared {
        auto paths = storage::resource_paths(directory, roots);
        if (const auto* error = std::get_if<Diagnostic>(&paths)) { return *error; }
        return storage::stage_image_append(*before, std::move(added), std::get<storage::ResourcePaths>(paths), *transaction);
    }, [this, before, transaction, files, generation = generation_, target = target_, directory = directory_](Prepared result) {
        if (target != target_ || directory != directory_) { return; }
        if (const auto* error = std::get_if<Diagnostic>(&result)) {
            emit notice(QString::fromStdString(error->message));
            return;
        }
        const auto* current = selected_resource();
        if (generation != generation_ || !editable_ || !current || current->id != before->id || current->location != before->location
            || source_flag(*selected_node(), "subscribe_folder")) {
            emit notice(tr("图像清单已更改或不可编辑，请重新追加图片。"));
            return;
        }
        if (write_list(std::get<ImageSequenceResource>(std::move(result)), -1, files)) { transaction->confirm_publication(); }
    });
}

bool ImageSourceStrip::write_list(std::optional<ImageSequenceResource> sequence, int removed, const QStringList& additions)
{
    if (preview_locked_ || !editable_ || !target_ || consumer_ != target_ || !scene_) { return false; }
    const auto row = list_->currentRow();
    std::optional<ResourceId> replacement;
    const auto target = *target_;
    std::optional<ResourceId> created;
    const bool edited = scene_->edit_draft(tr("编辑本地图像清单"), [&](Solution& draft) -> Result<std::monostate> {
        auto* node = edit_target(draft, target);
        if (!node) { return Diagnostic{ErrorCode::UnknownTarget, Severity::Error, {}, "The image source no longer exists."}; }
        const auto name = "图像源序列 · " + target.node.to_string();
        const auto bound = std::ranges::find_if(node->resources, [](const auto& slot) { return slot.slot.text() == "sequence"; });
        auto existing = bound == node->resources.end() ? draft.resources.end() : std::ranges::find(draft.resources, bound->resource.id, &ResourceDefinition::id);
        std::erase_if(node->resources, [](const auto& x) { return x.slot.text() == "source" || x.slot.text() == "sequence"; });
        if (existing != draft.resources.end() && (existing->kind != ResourceKind::DirectorySequence
            || existing->name != name || sequence_in_use(draft, existing->id))) {
            existing = draft.resources.end();
        }

        const auto* paths = sequence ? std::get_if<std::vector<ResourcePath>>(&sequence->selection) : nullptr;
        const auto count = sequence ? (paths ? paths->size() : files_.size()) : 0;
        if (!sequence || count != files_.size()) {
            auto checked = sequence ? checked_indices(*list_, removed) : std::vector<ConfigValue>{};
            for (std::size_t i = files_.size(); i < count; ++i) {
                checked.push_back(ConfigValue::integer(static_cast<std::int64_t>(i)));
            }
            set_source_value(*node, "selected_indices", std::get<ConfigValue>(ConfigValue::list(DataType::integer(), checked)));
            for (const auto key : {"source_names", "import_paths"}) {
                if (!sequence) {
                    const BindingTarget id{source_key<ParameterId>(key)};
                    std::erase_if(node->bindings, [&](const auto& binding) { return binding.target == id; });
                    continue;
                }
                const auto* stored = source_value(*node, key);
                const auto* old = stored ? stored->elements() : nullptr;
                const bool names = std::string_view(key) == "source_names";
                std::vector<ConfigValue> values;
                for (int i=0; i<resolved_.size(); ++i) {
                    if (i == removed) { continue; }
                    const auto path = QDir::cleanPath(resolved_.at(i));
                    if (old && static_cast<std::size_t>(i) < old->size()) { values.push_back((*old)[i]); }
                    else {
                        values.push_back(std::get<ConfigValue>(ConfigValue::string((names ? QFileInfo(path).fileName() : path).toStdString())));
                    }
                }
                for (const auto& added : additions) {
                    const auto value = names ? QFileInfo(added).fileName() : QDir::cleanPath(added);
                    values.push_back(std::get<ConfigValue>(ConfigValue::string(value.toStdString())));
                }
                set_source_value(*node, key, std::get<ConfigValue>(ConfigValue::list(DataType::string(), values)));
            }
        }
        if (!sequence) {
            if (existing != draft.resources.end()) {
                const auto owned = created_sequences_.find(existing->id);
                if (owned != created_sequences_.end() && owned->second == target) { draft.resources.erase(existing); }
            }
            return std::monostate{};
        }
        if (existing == draft.resources.end()) {
            auto id = IdFactory::generate<ResourceId>();
            if (const auto* fail = std::get_if<Diagnostic>(&id)) { return *fail; }
            created = std::get<ResourceId>(id);
            draft.resources.push_back({*created, name, ResourceKind::DirectorySequence, std::move(*sequence)});
            existing = std::prev(draft.resources.end());
        } else { existing->location = std::move(*sequence); }
        replacement = existing->id;
        node->resources.push_back({source_key<SchemaId>("sequence"), {existing->id, ResourceKind::DirectorySequence, {}}});
        return std::monostate{};
    });
    if (edited && created) { created_sequences_.emplace(*created, target); }
    if (edited && image_removed) { image_removed(target, removed, replacement); }
    if (edited && (!sequence || removed >= 0)) {
        if (sequence && list_->count()) {
            list_->setCurrentRow(std::clamp(row - (removed < row), 0, list_->count() - 1));
        }
    }
    if (edited && !additions.isEmpty()) {
        QSettings().setValue("imageSource/lastDirectory", QFileInfo(additions.front()).absolutePath());
    }
    return edited;
}

std::optional<ImageSourceStrip::PreviewRequest> ImageSourceStrip::requested_preview() const
{
    if (!requested_ || !model_ || requested_->solution != model_->draft().id || requested_->target != target_
        || requested_->generation != generation_ || requested_->row != list_->currentRow()
        || requested_->file != resolved_.value(requested_->row)) { return {}; }
    return requested_;
}

void ImageSourceStrip::invalidate_preview()
{
    cancel_preview();
    emit preview_invalidated();
}

void ImageSourceStrip::preview(int row)
{
    const auto* node = selected_node();
    if (preview_locked_ || !node || row < 0 || row >= resolved_.size()) { return; }
    const auto* resource = source_flag(*node, "subscribe_folder") ? nullptr : selected_resource();
    list_->scrollToItem(list_->item(row));
    update_navigation();
    requested_ = PreviewRequest{model_->draft().id, *target_, generation_, ++preview_serial_, row, resolved_[row],
        source_flag(*node, "show_name", true) ? list_->item(row)->text() : QString{},
        resource ? std::optional{resource->id} : std::nullopt};
    emit preview_requested();
}

} // namespace visionpro::ui
