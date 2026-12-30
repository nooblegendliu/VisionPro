#include "roi_editor.hpp"
#include "binding_picker.hpp"
#include "coordinate_text.hpp"
#include "collapsible_form.hpp"

#include "image_view.hpp"
#include "roi_gestures.hpp"
#include "workspace_style.hpp"

#include <visionpro/core/id_factory.hpp>
#include <visionpro/core/region_feature.hpp>
#include <visionpro/core/tool_registry.hpp>
#include <visionpro/workflow/model.hpp>
#include <visionpro/workflow/resolver.hpp>

#include <QCheckBox>
#include <QAction>
#include <QComboBox>
#include <QContextMenuEvent>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QGroupBox>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMenu>
#include <QMessageBox>
#include <QMouseEvent>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QScopedValueRollback>
#include <QScrollArea>
#include <QSignalBlocker>
#include <QStackedWidget>
#include <QTimer>
#include <QToolButton>
#include <QUndoStack>
#include <QVBoxLayout>

#include <algorithm>
#include <array>
#include <cmath>
#include <exception>
#include <limits>
#include <numbers>
#include <string_view>

namespace visionpro::ui {
namespace {
using namespace core;
using workflow::Node;
using workflow::Workflow;

constexpr double radians_per_degree = std::numbers::pi / 180.0;

QString text(std::string_view value)
{
    return QString::fromUtf8(value.data(), static_cast<qsizetype>(value.size()));
}

Diagnostic invalid(ErrorCode code, std::string message)
{
    return {code, Severity::Error, {}, std::move(message)};
}

template<class E> void add_choice(QComboBox* box, QString name, E value)
{
    box->addItem(std::move(name), static_cast<int>(value));
}

template<class E> E choice(const QComboBox* box)
{
    return static_cast<E>(box->currentData().toInt());
}

template<class E> void select(QComboBox* box, E value)
{
    box->setCurrentIndex(box->findData(static_cast<int>(value)));
}

template<class E> bool contains(const std::vector<E>& values, E value)
{
    return std::ranges::find(values, value) != values.end();
}

QComboBox* combo(QWidget* owner, const char* name)
{
    auto* control = new QComboBox(owner);
    control->setObjectName(QString::fromLatin1(name));
    return control;
}

QString number(double value)
{
    return QString::number(value, 'g', std::numeric_limits<double>::max_digits10);
}

QLineEdit* field(QWidget* owner, const char* name, const QString& value = {})
{
    auto* control = new QLineEdit(value, owner);
    control->setObjectName(QString::fromLatin1(name));
    return control;
}

double read_number(const QLineEdit* field)
{
    bool ok{};
    const auto value = field->text().toDouble(&ok);
    return ok ? value : std::numeric_limits<double>::quiet_NaN();
}

std::size_t read_size(const QLineEdit* field)
{
    bool ok{};
    const auto input = field->text().trimmed();
    if (input.startsWith(QLatin1Char('-'))) { return 0; }
    const auto value = input.toULongLong(&ok);
    return ok && value <= std::numeric_limits<std::size_t>::max() ? static_cast<std::size_t>(value) : 0;
}

QString size_text(std::size_t value)
{
    return value ? QString::number(static_cast<qulonglong>(value)) : QString{};
}

struct Frame {
    CoordinateSystemId id;
    MeasurementUnit unit;
};

QString frame_name(const Frame& frame)
{
    return QStringLiteral("%1 (%2)").arg(text(frame.id.text()), unit_symbol(frame.unit));
}

class FrameBox final : public QComboBox {
public:
    FrameBox(QWidget* owner, const char* name, const RoiEditContext& context,
        MeasurementUnit unit = MeasurementUnit::Unspecified, const std::optional<CoordinateSystemId>& fixed = {})
        : QComboBox(owner)
    {
        setObjectName(QString::fromLatin1(name));
        for (const auto& frame : context.solution.coordinates) {
            if (frame.unit != MeasurementUnit::Pixel && frame.unit != MeasurementUnit::Millimetre) { continue; }
            if ((unit != MeasurementUnit::Unspecified && frame.unit != unit) || (fixed && frame.id != *fixed)) { continue; }
            frames_.push_back({frame.id, frame.unit});
            addItem(frame_name(frames_.back()));
        }
    }

    const Frame* frame() const
    {
        return currentIndex() < 0 ? nullptr : &frames_[static_cast<std::size_t>(currentIndex())];
    }

    void find_frame(const CoordinateSystemId& id)
    {
        const auto it = std::ranges::find(frames_, id, &Frame::id);
        const QSignalBlocker blocked(this);
        setCurrentIndex(it == frames_.end() ? -1 : static_cast<int>(it - frames_.begin()));
    }

private:
    std::vector<Frame> frames_;
};

bool simple_transform(const Transform2D& value)
{
    return (value.model == TransformModel::Similarity || value.model == TransformModel::Affine)
        && !value.calibration && !value.valid_domain;
}

class TransformForm final : public QWidget {
public:
    TransformForm(QWidget* owner, const std::optional<Transform2D>& original, bool mask)
        : QWidget(owner), original_(original)
    {
        auto* layout = new QFormLayout(this);
        layout->setContentsMargins(0, 0, 0, 0);
        constexpr std::array values{1., 0., 0., 0., 1., 0.};
        constexpr std::array labels{"X from X", "X from Y", "X offset", "Y from X", "Y from Y", "Y offset"};
        constexpr std::array roi_names{"roiCorrectionXX", "roiCorrectionXY", "roiCorrectionX",
            "roiCorrectionYX", "roiCorrectionYY", "roiCorrectionY"};
        constexpr std::array mask_names{"roiMaskXX", "roiMaskXY", "roiMaskX", "roiMaskYX", "roiMaskYY", "roiMaskY"};
        for (std::size_t i = 0; i < fields_.size(); ++i) {
            fields_[i] = field(this, (mask ? mask_names : roi_names)[i], number(original ? original->matrix[i] : values[i]));
            layout->addRow(QString::fromLatin1(labels[i]), fields_[i]);
            if (original && !simple_transform(*original)) { fields_[i]->setReadOnly(true); }
        }
        if (original && !simple_transform(*original)) {
            auto* notice = new QLabel(QStringLiteral("沿用已有位置修正。"), this);
            notice->setWordWrap(true);
            layout->addRow(notice);
        }
    }

    Transform2D value(const Frame& from, const Frame& to) const
    {
        if (original_ && !simple_transform(*original_)) { return *original_; }
        auto result = original_.value_or(Transform2D{from.id, to.id, from.unit, to.unit});
        result.from = from.id;
        result.to = to.id;
        result.from_unit = from.unit;
        result.to_unit = to.unit;
        for (std::size_t i = 0; i < fields_.size(); ++i) { result.matrix[i] = read_number(fields_[i]); }
        if (result.model == TransformModel::Similarity && std::holds_alternative<Diagnostic>(validate_transform(result))) {
            result.model = TransformModel::Affine;
        }
        return result;
    }

private:
    std::optional<Transform2D> original_;
    std::array<QLineEdit*, 6> fields_{};
};

QString depth_name(PixelDepth depth)
{
    switch (depth) {
    case PixelDepth::UInt8: return QStringLiteral("UInt8");
    case PixelDepth::UInt16: return QStringLiteral("UInt16");
    case PixelDepth::Float32: return QStringLiteral("Float32");
    case PixelDepth::Float64: return QStringLiteral("Float64");
    }
    return {};
}

class MaskForm final : public QWidget {
public:
    MaskForm(QWidget* owner, const RoiEditContext& context, const MaskConfig* original)
        : QWidget(owner), context_(context), original_(original)
    {
        auto* layout = new QFormLayout(this);
        layout->setContentsMargins(0, 0, 0, 0);
        resource_ = combo(this, "roiMaskResource");
        resource_->addItem(QStringLiteral("选择掩膜资源"));
        for (const auto& resource : context.solution.resources) {
            if (resource.kind != ResourceKind::Mask) { continue; }
            resources_.push_back(resource.id);
            resource_->addItem(QStringLiteral("%1 [%2]").arg(text(resource.name), text(resource.id.to_string()).left(8)));
            if (original && original->resource.id == resource.id) { resource_->setCurrentIndex(resource_->count() - 1); }
        }
        layout->addRow(QStringLiteral("掩膜资源"), resource_);
        depth_ = combo(this, "roiMaskDepth");
        for (const auto depth : {PixelDepth::UInt8, PixelDepth::UInt16, PixelDepth::Float32, PixelDepth::Float64}) {
            if (!context.capabilities || contains(context.capabilities->mask_depths, depth)
                || (original && original->format.depth == depth)) { add_choice(depth_, depth_name(depth), depth); }
        }
        if (original) { select(depth_, original->format.depth); }
        layout->addRow(QStringLiteral("掩膜像素类型"), depth_);
        const auto width = context.image ? context.image->width() : 0;
        const auto height = context.image ? context.image->height() : 0;
        width_ = field(this, "roiMaskWidth", size_text(original ? original->width : width));
        height_ = field(this, "roiMaskHeight", size_text(original ? original->height : height));
        layout->addRow(QStringLiteral("掩膜宽度"), width_);
        layout->addRow(QStringLiteral("掩膜高度"), height_);
        sampling_ = combo(this, "roiMaskSampling");
        add_choice(sampling_, QStringLiteral("直接映射（坐标系和尺寸相同）"), MaskSampling::None);
        add_choice(sampling_, QStringLiteral("最近邻"), MaskSampling::Nearest);
        if (original) { select(sampling_, original->mapping.sampling); }
        auto* mapping_fields = new QWidget(this);
        mapping_fields_ = mapping_fields;
        auto* mapping = new QFormLayout(mapping_fields);
        mapping->setContentsMargins(0, 0, 0, 0);
        layout->addRow(mapping_fields);
        mapping->addRow(QStringLiteral("掩膜映射"), sampling_);
        mask_frame_ = new FrameBox(this, "roiMaskFrame", context, MeasurementUnit::Pixel);
        if (original) { mask_frame_->find_frame(original->mask_frame); }
        else if (context.image) { mask_frame_->find_frame(context.image->coordinate_frame()); }
        mapping->addRow(QStringLiteral("掩膜坐标系"), mask_frame_);
        target_width_ = field(this, "roiMaskTargetWidth", size_text(original ? original->mapping.target_width : width));
        target_height_ = field(this, "roiMaskTargetHeight", size_text(original ? original->mapping.target_height : height));
        mapping->addRow(QStringLiteral("映射宽度"), target_width_);
        mapping->addRow(QStringLiteral("映射高度"), target_height_);
        transform_ = new TransformForm(this, original ? original->mapping.transform : std::nullopt, true);
        mapping->addRow(QStringLiteral("掩膜到检测区域"), transform_);
        mode_ = combo(this, "roiMaskPixelRule");
        add_choice(mode_, QStringLiteral("非零"), MaskValueMode::NonZero);
        add_choice(mode_, QStringLiteral("大于等于阈值"), MaskValueMode::AtLeastThreshold);
        if (original) { select(mode_, original->valid_pixels.mode); }
        layout->addRow(QStringLiteral("有效像素"), mode_);
        threshold_ = field(this, "roiMaskThreshold", number(original ? original->valid_pixels.threshold : 0));
        layout->addRow(QStringLiteral("阈值"), threshold_);
        const auto refresh = [=, this] {
            const auto nearest = choice<MaskSampling>(sampling_) == MaskSampling::Nearest;
            mapping->setRowVisible(mask_frame_, nearest);
            mapping->setRowVisible(target_width_, nearest);
            mapping->setRowVisible(target_height_, nearest);
            mapping->setRowVisible(transform_, nearest);
            layout->setRowVisible(threshold_, choice<MaskValueMode>(mode_) == MaskValueMode::AtLeastThreshold);
        };
        connect(sampling_, &QComboBox::currentIndexChanged, this, refresh);
        connect(mode_, &QComboBox::currentIndexChanged, this, refresh);
        refresh();
        set_advanced(false);
    }

    void set_advanced(bool expanded) { mapping_fields_->setVisible(expanded); }

    Result<RegionShape> value(const Frame& roi_frame, bool corrected) const
    {
        if (resource_->currentIndex() < 1 || depth_->currentIndex() < 0 || roi_frame.unit != MeasurementUnit::Pixel) {
            return invalid(ErrorCode::InvalidMask, "Select a mask resource, supported sample type and pixel coordinate frame.");
        }
        const auto id = resources_[static_cast<std::size_t>(resource_->currentIndex() - 1)];
        const auto reference = original_ && original_->resource.id == id
            ? original_->resource : ResourceReference{id, ResourceKind::Mask, std::nullopt};
        if (auto checked = validate_resource_reference(reference, context_.solution.resources);
            const auto* failure = std::get_if<Diagnostic>(&checked)) { return *failure; }
        const auto width = read_size(width_);
        const auto height = read_size(height_);
        const auto nearest = choice<MaskSampling>(sampling_) == MaskSampling::Nearest;
        const auto* from = nearest ? mask_frame_->frame() : &roi_frame;
        if (!from) { return invalid(ErrorCode::InvalidMask, "Select the mask's pixel coordinate frame."); }
        const auto mapped_width = nearest ? read_size(target_width_) : width;
        const auto mapped_height = nearest ? read_size(target_height_) : height;
        if (!corrected && context_.image && roi_frame.id == context_.image->coordinate_frame()
            && (mapped_width != context_.image->width() || mapped_height != context_.image->height())) {
            return invalid(ErrorCode::CoordinateMismatch, "Mask mapping dimensions must match the target preview image.");
        }
        const auto mode = choice<MaskValueMode>(mode_);
        return RegionShape{MaskConfig{reference, from->id, width, height, {choice<PixelDepth>(depth_), ChannelOrder::Mono},
            {roi_frame.id, mapped_width, mapped_height,
                nearest ? std::optional{transform_->value(*from, roi_frame)} : std::nullopt,
                choice<MaskSampling>(sampling_)},
            {mode, mode == MaskValueMode::NonZero ? 0.0 : read_number(threshold_)}}};
    }

private:
    const RoiEditContext& context_;
    const MaskConfig* original_{};
    QWidget* mapping_fields_{};
    std::vector<ResourceId> resources_;
    QComboBox* resource_{};
    QComboBox* depth_{};
    QComboBox* sampling_{};
    QComboBox* mode_{};
    FrameBox* mask_frame_{};
    QLineEdit* width_{};
    QLineEdit* height_{};
    QLineEdit* target_width_{};
    QLineEdit* target_height_{};
    QLineEdit* threshold_{};
    TransformForm* transform_{};
};

enum class SourceKind { FullImage, Empty, AxisAligned, Rotated, Circle, Ring, SectorRing, Polygon, Inherited, Mask, Existing };

SourceKind source_kind(const RegionSource& source)
{
    if (std::holds_alternative<InheritedRegion>(source)) { return SourceKind::Inherited; }
    const auto& geometry = std::get<RegionPrimitive>(source).geometry;
    if (std::holds_alternative<FullImageRegion>(geometry)) { return SourceKind::FullImage; }
    if (std::holds_alternative<EmptyRegionShape>(geometry)) { return SourceKind::Empty; }
    if (std::holds_alternative<AxisAlignedRect>(geometry)) { return SourceKind::AxisAligned; }
    if (std::holds_alternative<RotatedRect>(geometry)) { return SourceKind::Rotated; }
    if (std::holds_alternative<CircleRegion>(geometry)) { return SourceKind::Circle; }
    if (std::holds_alternative<RingRegion>(geometry)) { return SourceKind::Ring; }
    if (std::holds_alternative<SectorRingRegion>(geometry)) { return SourceKind::SectorRing; }
    if (std::holds_alternative<PolygonRegion>(geometry)) { return SourceKind::Polygon; }
    if (const auto* mask = std::get_if<MaskConfig>(&geometry)) {
        if (mask->mapping.sampling != MaskSampling::Linear
            && (!mask->mapping.transform || simple_transform(*mask->mapping.transform))) { return SourceKind::Mask; }
    }
    return SourceKind::Existing;
}

QString source_name(SourceKind source)
{
    switch (source) {
    case SourceKind::FullImage: return QStringLiteral("全图");
    case SourceKind::Empty: return QStringLiteral("空区域");
    case SourceKind::AxisAligned: return QStringLiteral("矩形");
    case SourceKind::Rotated: return QStringLiteral("旋转矩形");
    case SourceKind::Circle: return QStringLiteral("圆");
    case SourceKind::Ring: return QStringLiteral("圆环");
    case SourceKind::SectorRing: return QStringLiteral("圆弧");
    case SourceKind::Polygon: return QStringLiteral("多边形");
    case SourceKind::Inherited: return QStringLiteral("继承区域");
    case SourceKind::Mask: return QStringLiteral("掩膜资源");
    case SourceKind::Existing: return QStringLiteral("沿用当前区域");
    }
    return {};
}

struct OutputChoice {
    NodeId node;
    OutputId output;
    ValueSemantics semantics;
    FixedSelector selector{};
    RegionInterpretation interpretation{RegionInterpretation::Region};
};

std::vector<OutputDescriptor> outputs(const ToolRegistry& registry, const Node& node)
{
    if (const auto* group = std::get_if<workflow::GroupConfiguration>(&node.configuration)) { return group->interface.outputs; }
    const auto& configured = std::get<workflow::ToolConfiguration>(node.configuration);
    const auto* tool = registry.find_descriptor(configured.type);
    return tool && tool->config_version == configured.config_version
        ? specialize_tool(*tool, node).outputs : std::vector<OutputDescriptor>{};
}

struct GeometryFields {
    std::array<QString, 9> numbers;
    QString vertices;
    bool operator==(const GeometryFields&) const = default;
};

class EditGeometry final : public QUndoCommand {
public:
    EditGeometry(GeometryFields before, GeometryFields after, std::function<void(const GeometryFields&)> apply)
        : before_(std::move(before)), after_(std::move(after)), apply_(std::move(apply)) {}
    void undo() override { apply_(before_); }
    void redo() override { apply_(after_); }
private:
    GeometryFields before_, after_;
    std::function<void(const GeometryFields&)> apply_;
};

class SourceForm final : public QWidget {
public:
    SourceForm(QWidget* owner, const RoiEditContext& context, const RegionSource* initial, bool exclusion)
        : QWidget(owner), context_(context), original_(initial ? std::optional{*initial} : std::nullopt)
    {
        const auto* original = original_ ? &*original_ : nullptr;
        layout_ = new QFormLayout(this);
        layout_->setContentsMargins(0, 0, 0, 0);
        layout_->setRowWrapPolicy(QFormLayout::WrapLongRows);
        source_ = combo(this, "roiSource");
        frame_ = new FrameBox(this, "roiSourceFrame", context);
        inherited_ = combo(this, "roiInheritedOutput");
        inherited_->addItem(QStringLiteral("选择继承来源"));
        const auto* previous_output = original ? std::get_if<InheritedRegion>(original) : nullptr;
        add_outputs(exclusion, previous_output);
        if (previous_output && context.workflow && previous_output->workflow == context.workflow->id) {
            const auto it = std::ranges::find_if(outputs_, [&](const OutputChoice& entry) {
                return entry.node == previous_output->node && entry.output == previous_output->output
                    && entry.selector == previous_output->selector && entry.interpretation == previous_output->interpretation
                    && (entry.semantics.unit == MeasurementUnit::Unspecified || entry.semantics.unit == previous_output->unit)
                    && (!entry.semantics.coordinate_system || entry.semantics.coordinate_system == previous_output->coordinate_frame);
            });
            if (it != outputs_.end()) { inherited_->setCurrentIndex(static_cast<int>(it - outputs_.begin()) + 1); }
        }

        const auto* capabilities = context.capabilities;
        const auto add_shape = [&](SourceKind kind, RegionShapeKind shape) {
            if (!capabilities || contains(capabilities->shapes, shape)) { add_choice(source_, source_name(kind), kind); }
        };
        add_shape(SourceKind::FullImage, RegionShapeKind::FullImage);
        add_shape(SourceKind::Empty, RegionShapeKind::Empty);
        add_shape(SourceKind::AxisAligned, RegionShapeKind::AxisAlignedRect);
        add_shape(SourceKind::Rotated, RegionShapeKind::RotatedRect);
        add_shape(SourceKind::Circle, RegionShapeKind::Circle);
        add_shape(SourceKind::Ring, RegionShapeKind::Ring);
        add_shape(SourceKind::SectorRing, RegionShapeKind::SectorRing);
        add_shape(SourceKind::Polygon, RegionShapeKind::Polygon);
        if (!exclusion && context.workflow && context.node && (!capabilities || capabilities->inheritance)) {
            add_choice(source_, source_name(SourceKind::Inherited), SourceKind::Inherited);
        }
        add_shape(SourceKind::Mask, RegionShapeKind::RasterMask);
        if (original) {
            auto previous = source_kind(*original);
            if (source_->findData(static_cast<int>(previous)) < 0 || (previous_output && inherited_->currentIndex() == 0)) {
                previous = SourceKind::Existing;
                add_choice(source_, source_name(previous), previous);
            }
            select(source_, previous);
            std::visit([&](const auto& item) { frame_->find_frame(item.coordinate_frame); }, *original);
        } else if (exclusion && source_->findData(static_cast<int>(SourceKind::Polygon)) >= 0) {
            select(source_, SourceKind::Polygon);
        }
        layout_->addRow(QStringLiteral("形状或来源"), source_);
        existing_ = new QLabel(QStringLiteral("当前区域包含已有形状、映射或引用，保留原配置。"), this);
        if (previous_output && inherited_->currentIndex() == 0) {
            existing_->setText(tr("继承来源不可用：%1。请检查来源、作用域或字段类型，也可保留原引用。")
                .arg(output_field_label(context_, workflow::region_output_reference(*previous_output))));
        }
        existing_->setWordWrap(true);
        layout_->addRow(existing_);
        layout_->addRow(QStringLiteral("继承来源"), inherited_);
        auto* pick = new QPushButton(tr("选择模块结果…"), this);
        pick->setObjectName(QStringLiteral("roiFeaturePicker"));
        feature_picker_ = pick;
        layout_->addRow(pick);
        connect(pick, &QPushButton::clicked, this, [this] { pick_feature(); });
        layout_->addRow(QStringLiteral("源坐标系"), frame_);

        const auto* primitive = original ? std::get_if<RegionPrimitive>(original) : nullptr;
        const auto* axis = primitive ? std::get_if<AxisAlignedRect>(&primitive->geometry) : nullptr;
        const auto* rotated = primitive ? std::get_if<RotatedRect>(&primitive->geometry) : nullptr;
        shape_angle_ = rotated ? rotated->angle_radians : 0.0;
        QPointF position;
        if (primitive) {
            std::visit([&](const auto& shape) {
                if constexpr (requires { shape.center_x; }) { position = {shape.center_x, shape.center_y}; }
            }, primitive->geometry);
        }
        x_ = field(this, "roiX", number(axis ? axis->x : position.x()));
        y_ = field(this, "roiY", number(axis ? axis->y : position.y()));
        width_ = field(this, "roiWidth", number(axis ? axis->width : (rotated ? rotated->width : 1.0)));
        height_ = field(this, "roiHeight", number(axis ? axis->height : (rotated ? rotated->height : 1.0)));
        angle_ = field(this, "roiAngle", angle_text(shape_angle_));
        layout_->addRow(QStringLiteral("X"), x_);
        layout_->addRow(QStringLiteral("Y"), y_);
        layout_->addRow(QStringLiteral("宽度"), width_);
        layout_->addRow(QStringLiteral("高度"), height_);
        layout_->addRow(QStringLiteral("矩形角度（°）"), angle_);
        const auto* circle = primitive ? std::get_if<CircleRegion>(&primitive->geometry) : nullptr;
        const auto* ring = primitive ? std::get_if<RingRegion>(&primitive->geometry) : nullptr;
        const auto* sector = primitive ? std::get_if<SectorRingRegion>(&primitive->geometry) : nullptr;
        outer_ = field(this, "roiRadius", number(circle ? circle->radius : ring ? ring->outer_radius : sector ? sector->outer_radius : 2));
        inner_ = field(this, "roiInnerRadius", number(ring ? ring->inner_radius : sector ? sector->inner_radius : 1));
        start_angle_ = sector ? sector->start_radians : 0;
        sweep_angle_ = sector ? sector->sweep_radians : std::numbers::pi / 2;
        start_ = field(this, "roiStart", angle_text(start_angle_));
        sweep_ = field(this, "roiSweep", angle_text(sweep_angle_));
        layout_->addRow(QStringLiteral("外半径"), outer_);
        layout_->addRow(QStringLiteral("内半径"), inner_);
        layout_->addRow(QStringLiteral("起始角度（°）"), start_);
        layout_->addRow(QStringLiteral("角度范围（°）"), sweep_);
        vertices_ = new QPlainTextEdit(this);
        vertices_->setObjectName(QStringLiteral("roiVertices"));
        vertices_->setPlaceholderText(QStringLiteral("每行输入一个顶点的 X, Y"));
        vertices_->setMaximumHeight(100);
        if (const auto* polygon = primitive ? std::get_if<PolygonRegion>(&primitive->geometry) : nullptr) {
            QStringList lines;
            for (const auto& p : polygon->vertices) { lines.append(number(p.x) + QStringLiteral(", ") + number(p.y)); }
            vertices_->setPlainText(lines.join(QLatin1Char('\n')));
        }
        layout_->addRow(QStringLiteral("多边形顶点（X, Y）"), vertices_);
        mask_ = new MaskForm(this, context, primitive ? std::get_if<MaskConfig>(&primitive->geometry) : nullptr);
        layout_->addRow(mask_);
        direction_angle_ = original ? std::visit([](const auto& source) { return source.local_direction_radians; }, *original) : 0.0;
        direction_ = field(this, "roiLocalDirection", angle_text(direction_angle_));
        layout_->addRow(QStringLiteral("局部方向（°）"), direction_);
        const auto transform = original ? std::visit([](const auto& source) { return source.transform; }, *original) : std::nullopt;
        correction_ = new QCheckBox(QStringLiteral("位置修正"), this);
        correction_->setObjectName(QStringLiteral("roiCorrection"));
        correction_->setChecked(transform.has_value());
        correction_->setEnabled(!capabilities || capabilities->transforms);
        layout_->addRow(correction_);
        transform_ = new TransformForm(this, transform, false);
        layout_->addRow(QStringLiteral("源到目标"), transform_);

        connect(source_, &QComboBox::currentIndexChanged, this, [this] { update_form(); });
        connect(inherited_, &QComboBox::currentIndexChanged, this, [this] { update_form(); });
        connect(correction_, &QCheckBox::toggled, this, [this] { update_form(); });
        connect(frame_, &QComboBox::currentIndexChanged, this, [this] { update_form(); });
    }

    void set_target(const Frame* frame)
    {
        target_ = frame ? std::optional{*frame} : std::nullopt;
        update_form();
    }

    void set_advanced(bool expanded)
    {
        advanced_ = expanded;
        mask_->set_advanced(expanded);
        update_form();
    }

    void monitor_drawing(ImageView& view)
    {
        view_ = &view;
        history_ = new QUndoStack(this);
        auto* row = new QHBoxLayout;
        draw_ = new QCheckBox(this);
        draw_->setObjectName(QStringLiteral("roiDrawRectangle"));
        row->addWidget(draw_, 1);
        const auto shortcut = [this, row](QAction* action, QKeySequence::StandardKey key) {
            action->setToolTip(tr("%1 (%2)").arg(action->text(), QKeySequence(key).toString(QKeySequence::NativeText)));
            auto* button = new QToolButton(this);
            button->setDefaultAction(action);
            row->addWidget(button);
        };
        shortcut(history_->createUndoAction(this, tr("撤销")), QKeySequence::Undo);
        shortcut(history_->createRedoAction(this, tr("重做")), QKeySequence::Redo);
        layout_->insertRow(1, row);
        gestures_ = new RoiGestures(*this, view, [this](const RegionShape& shape, bool finished) {
            change_shape(shape, finished);
        });
        connect(draw_, &QCheckBox::toggled, this, [this] { update_drawing(); });
        connect(view_, &ImageView::rectangle_drawn, this, [this](const QRectF& rectangle) {
            if (!active_) { return; }
            if (kind() == SourceKind::AxisAligned) {
                change_shape(AxisAlignedRect{rectangle.x(), rectangle.y(), rectangle.width(), rectangle.height()}, true);
            } else if (kind() == SourceKind::Rotated) {
                change_shape(RotatedRect{rectangle.center().x(), rectangle.center().y(),
                    rectangle.width(), rectangle.height(), read_angle(angle_, shape_angle_)}, true);
            }
        });
        connect(view_, &ImageView::vertex_picked, this, [this](const QPointF& point) {
            if (!active_ || kind() != SourceKind::Polygon) { return; }
            auto after = fields();
            if (!after.vertices.isEmpty()) { after.vertices += QLatin1Char('\n'); }
            after.vertices += number(point.x()) + QStringLiteral(", ") + number(point.y());
            record(fields(), std::move(after));
        });
        connect(view_, &ImageView::rectangle_edited, this, [this](const RotatedRect& box) {
            if (active_) { change_shape(box, true); }
        });
        const auto changed = [this] {
            if (updating_) { return; }
            history_->clear();
            update_drawing();
        };
        for (auto* field : number_fields()) { connect(field, &QLineEdit::textChanged, this, changed); }
        connect(vertices_, &QPlainTextEdit::textChanged, this, changed);
        set_editing(true);
    }

    void set_editing(bool active)
    {
        if (!view_ || active == active_) { return; }
        active_ = active;
        if (active) {
            update_drawing();
        } else {
            if (gestures_) { gestures_->set_shape({}, false); }
            view_->set_drawing_mode(ImageView::DrawingMode::Off);
            view_->set_editable_rectangle({});
            view_->setToolTip({});
            before_.reset();
        }
    }

    void step_history(bool undo)
    {
        if (!active_ || before_) { return; }
        if (undo) { history_->undo(); }
        else { history_->redo(); }
    }

    bool drawing() const
    {
        return (gestures_ && gestures_->dragging())
            || (draw_ && draw_->isChecked() && kind() == SourceKind::Polygon);
    }

    bool allows_full_image() const
    {
        return source_->findData(static_cast<int>(SourceKind::FullImage)) >= 0;
    }

    void restore_full_image()
    {
        if (draw_) { draw_->setChecked(false); }
        correction_->setChecked(false);
        direction_->setText(QStringLiteral("0"));
        select(source_, SourceKind::FullImage);
    }

    Result<RegionSource> value() const
    {
        if (!target_ || source_->currentIndex() < 0) {
            return invalid(ErrorCode::InvalidGeometry, "Select a supported ROI source and declared target coordinate frame.");
        }
        if (kind() == SourceKind::Existing && original_) { return *original_; }
        const auto* frame = frame_->frame();
        if (!frame) { return invalid(ErrorCode::InvalidCoordinate, "Select a declared source coordinate frame."); }
        const auto direction = read_angle(direction_, direction_angle_);
        const auto correction = correction_->isChecked() ? std::optional{transform_->value(*frame, *target_)} : std::nullopt;
        if (kind() == SourceKind::Inherited) {
            const auto* output = inherited_output();
            if (!output) { return invalid(ErrorCode::InvalidBinding, "Select a region or a supported geometric result."); }
            if (output->semantics.unit != MeasurementUnit::Unspecified && frame->unit != output->semantics.unit) {
                return invalid(ErrorCode::CoordinateMismatch, "The source frame unit must match the inherited output's unit.");
            }
            return RegionSource{InheritedRegion{context_.workflow->id, output->node, output->output,
                frame->id, frame->unit, direction, correction, output->selector, output->interpretation}};
        }
        auto shape = geometry(*frame);
        if (const auto* failure = std::get_if<Diagnostic>(&shape)) { return *failure; }
        return RegionSource{RegionPrimitive{frame->id, frame->unit, std::get<RegionShape>(std::move(shape)), direction, correction}};
    }

private:
    static QString angle_text(double radians) { return number(radians / radians_per_degree); }

    static double read_angle(const QLineEdit* edit, double original)
    {
        return edit->text() == angle_text(original) ? original : read_number(edit) * radians_per_degree;
    }

    std::array<QLineEdit*, 9> number_fields() const
    {
        return {x_, y_, width_, height_, angle_, outer_, inner_, start_, sweep_};
    }

    GeometryFields fields() const
    {
        GeometryFields result;
        const auto controls = number_fields();
        for (std::size_t i = 0; i < controls.size(); ++i) { result.numbers[i] = controls[i]->text(); }
        result.vertices = vertices_->toPlainText();
        return result;
    }

    void record(GeometryFields before, GeometryFields after)
    {
        if (before == after) { return; }
        history_->push(new EditGeometry(std::move(before), std::move(after), [this](const GeometryFields& value) {
            QScopedValueRollback guard(updating_, true);
            const auto controls = number_fields();
            for (std::size_t i = 0; i < controls.size(); ++i) {
                if (value.numbers[i] != controls[i]->text()) { controls[i]->setText(value.numbers[i]); }
            }
            if (value.vertices != vertices_->toPlainText()) { vertices_->setPlainText(value.vertices); }
            update_drawing();
        }));
    }

    void change_shape(const RegionShape& shape, bool finished)
    {
        if (!before_) { before_ = fields(); }
        QScopedValueRollback guard(updating_, true);
        std::visit([this](const auto& item) {
            if constexpr (requires { item.center_x; }) {
                x_->setText(number(item.center_x));
                y_->setText(number(item.center_y));
            } else if constexpr (requires { item.x; }) {
                x_->setText(number(item.x));
                y_->setText(number(item.y));
            }
            if constexpr (requires { item.width; item.height; item.x; } || requires { item.angle_radians; }) {
                width_->setText(number(item.width));
                height_->setText(number(item.height));
                if constexpr (requires { item.angle_radians; }) { angle_->setText(angle_text(item.angle_radians)); }
            } else if constexpr (requires { item.radius; }) {
                outer_->setText(number(item.radius));
            } else if constexpr (requires { item.outer_radius; }) {
                outer_->setText(number(item.outer_radius));
                inner_->setText(number(item.inner_radius));
                if constexpr (requires { item.start_radians; }) {
                    start_->setText(angle_text(item.start_radians));
                    sweep_->setText(angle_text(item.sweep_radians));
                }
            } else if constexpr (requires { item.vertices; }) {
                QStringList lines;
                for (const auto& p : item.vertices) { lines.append(number(p.x) + QStringLiteral(", ") + number(p.y)); }
                vertices_->setPlainText(lines.join(QLatin1Char('\n')));
            }
        }, shape);
        update_drawing();
        if (finished) {
            record(std::move(*before_), fields());
            before_.reset();
        }
    }

    void add_outputs(bool exclusion, const InheritedRegion* previous)
    {
        if (exclusion || !context_.workflow || !context_.node) { return; }
        const auto allowed = workflow::binding_producers(context_.solution, *context_.workflow,
            context_.node->id, context_.registry.descriptors());
        for (const auto& node : context_.workflow->nodes) {
            if (!allowed.contains(node.id)) { continue; }
            for (const auto& output : outputs(context_.registry, node)) {
                if (previous && previous->workflow == context_.workflow->id && previous->node == node.id
                    && previous->output == output.id && (!previous->selector.empty() || previous->interpretation != RegionInterpretation::Region)) {
                    const auto selected = workflow::selected_output_type(output.type, previous->selector);
                    const auto* type = std::get_if<DataType>(&selected);
                    if (type && accepts_feature(*type) && region_interpretation(*type) == previous->interpretation) {
                        auto semantics = output.semantics;
                        if (previous->interpretation == RegionInterpretation::RotatedBox || previous->interpretation == RegionInterpretation::Bounds) {
                            semantics.unit = MeasurementUnit::Pixel;
                        }
                        outputs_.push_back({node.id, output.id, semantics, previous->selector, previous->interpretation});
                        inherited_->addItem(output_field_label(context_, workflow::region_output_reference(*previous)));
                    }
                }
                if (output.type != DataType::region2d() || (output.semantics.unit != MeasurementUnit::Pixel
                    && output.semantics.unit != MeasurementUnit::Millimetre)) { continue; }
                outputs_.push_back({node.id, output.id, output.semantics});
                inherited_->addItem(QStringLiteral("%1 [%2] → %3").arg(text(node.name), text(node.id.to_string()).left(8),
                    text(output.display_name)));
            }
        }
    }

    bool accepts_feature(const DataType& type) const
    {
        const auto kind = region_interpretation(type);
        if (!kind) { return false; }
        const auto shape = interpreted_shape(*kind);
        return !context_.capabilities || !shape || contains(context_.capabilities->shapes, *shape);
    }

    void pick_feature()
    {
        std::optional<workflow::OutputReference> current;
        if (const auto* item = inherited_output()) {
            current = workflow::OutputReference{context_.workflow->id, item->node, item->output,
                workflow::expand_selector(item->selector)};
        }
        auto picked = choose_output_field(this, context_, current ? &*current : nullptr,
            [this](const auto& type) { return accepts_feature(type); });
        if (!picked) { return; }
        auto fixed = workflow::make_index_source(picked->reference);
        const auto* index = std::get_if<workflow::IndexSource>(&fixed);
        if (!index) { return; }
        const auto& reference = std::get<workflow::IndexOutputReference>(*index);
        auto unit = picked->semantics;
        const auto kind = *region_interpretation(picked->type);
        if (kind == RegionInterpretation::RotatedBox || kind == RegionInterpretation::Bounds) { unit.unit = MeasurementUnit::Pixel; }
        const auto output = std::get<OutputId>(reference.output);
        const auto previous = std::ranges::find_if(outputs_, [&](const OutputChoice& choice) {
            return choice.node == reference.node && choice.output == output && choice.selector == reference.selector && choice.interpretation == kind;
        });
        if (previous != outputs_.end()) { inherited_->setCurrentIndex(static_cast<int>(previous - outputs_.begin()) + 1); return; }
        outputs_.push_back({reference.node, output, unit, reference.selector, kind});
        inherited_->addItem(output_field_label(context_, picked->reference));
        inherited_->setCurrentIndex(inherited_->count() - 1);
    }

    SourceKind kind() const { return choice<SourceKind>(source_); }

    const OutputChoice* inherited_output() const
    {
        return inherited_->currentIndex() > 0 ? &outputs_[static_cast<std::size_t>(inherited_->currentIndex() - 1)] : nullptr;
    }

    void update_form()
    {
        if (history_) { history_->clear(); }
        const auto source = kind();
        const bool existing = source == SourceKind::Existing;
        const bool inherited = source == SourceKind::Inherited;
        const bool rectangle = source == SourceKind::AxisAligned || source == SourceKind::Rotated;
        const bool rotated = source == SourceKind::Rotated;
        const bool corrected = correction_->isChecked();
        const auto* output = inherited ? inherited_output() : nullptr;
        const auto fixed_frame = output ? output->semantics.coordinate_system : std::nullopt;
        if (fixed_frame) { frame_->find_frame(*fixed_frame); }
        else if (!corrected && target_) { frame_->find_frame(target_->id); }
        frame_->setEnabled(corrected && !fixed_frame);
        layout_->setRowVisible(existing_, existing);
        layout_->setRowVisible(inherited_, inherited);
        layout_->setRowVisible(feature_picker_, inherited);
        layout_->setRowVisible(frame_, advanced_ && !existing && (corrected || inherited));
        const bool annular = source == SourceKind::Ring || source == SourceKind::SectorRing;
        const bool radial = source == SourceKind::Circle || annular;
        for (auto* field : {x_, y_}) { layout_->setRowVisible(field, rectangle || radial); }
        for (auto* field : {width_, height_}) { layout_->setRowVisible(field, rectangle); }
        layout_->setRowVisible(angle_, rotated);
        static_cast<QLabel*>(layout_->labelForField(x_))->setText(rotated || radial ? QStringLiteral("中心 X") : QStringLiteral("X"));
        static_cast<QLabel*>(layout_->labelForField(y_))->setText(rotated || radial ? QStringLiteral("中心 Y") : QStringLiteral("Y"));
        static_cast<QLabel*>(layout_->labelForField(outer_))->setText(annular ? QStringLiteral("外半径") : QStringLiteral("半径"));
        layout_->setRowVisible(outer_, radial);
        layout_->setRowVisible(inner_, annular);
        layout_->setRowVisible(start_, source == SourceKind::SectorRing);
        layout_->setRowVisible(sweep_, source == SourceKind::SectorRing);
        layout_->setRowVisible(vertices_, source == SourceKind::Polygon);
        layout_->setRowVisible(mask_, source == SourceKind::Mask);
        layout_->setRowVisible(direction_, advanced_ && !existing);
        layout_->setRowVisible(correction_, advanced_ && !existing);
        layout_->setRowVisible(transform_, advanced_ && !existing && corrected);
        update_drawing();
    }

    void update_drawing()
    {
        if (!view_ || !active_) { return; }
        const bool polygon = kind() == SourceKind::Polygon;
        const bool radial = kind() == SourceKind::Circle || kind() == SourceKind::Ring || kind() == SourceKind::SectorRing;
        const bool drawable = (kind() == SourceKind::AxisAligned || kind() == SourceKind::Rotated || radial || polygon)
            && target_ && context_.image && target_->unit == MeasurementUnit::Pixel
            && target_->id == context_.image->coordinate_frame() && !correction_->isChecked();
        draw_->setEnabled(drawable);
        draw_->setText(polygon ? tr("点击添加顶点") : radial ? tr("从圆心拖动绘制") : tr("拖动绘制矩形"));
        const bool drawing = drawable && draw_->isChecked();
        view_->set_drawing_mode(!drawing ? ImageView::DrawingMode::Off
            : polygon || radial ? ImageView::DrawingMode::Vertex : ImageView::DrawingMode::Rectangle);
        std::optional<RegionShape> handles;
        if (drawable && kind() != SourceKind::Rotated) {
            auto shape = geometry(*target_);
            if (auto* valid = std::get_if<RegionShape>(&shape)) { handles = std::move(*valid); }
        }
        if (gestures_) { gestures_->set_shape(std::move(handles), drawing); }
        std::optional<RotatedRect> editable;
        if (drawable && kind() == SourceKind::Rotated) {
            const RotatedRect box{read_number(x_), read_number(y_), read_number(width_), read_number(height_),
                read_angle(angle_, shape_angle_)};
            if (std::isfinite(box.center_x) && std::isfinite(box.center_y) && std::isfinite(box.angle_radians)
                && std::isfinite(box.width) && box.width > 0 && std::isfinite(box.height) && box.height > 0) {
                editable = box;
            }
            view_->setToolTip(tr("拖动框内平移，拖动边角调整尺寸，拖动圆形手柄旋转。按 %1 撤销拖动。")
                .arg(QKeySequence(QKeySequence::Undo).toString(QKeySequence::NativeText)));
        } else if (drawable && radial) {
            view_->setToolTip(tr("拖动圆心平移，方形手柄调整半径，弧线两端的圆形手柄调整角度。"));
        } else if (drawable && polygon) {
            view_->setToolTip(tr("拖动顶点调整多边形，关闭添加顶点后可拖动内部平移。"));
        } else { view_->setToolTip({}); }
        view_->set_editable_rectangle(editable);
    }

    Result<RegionShape> geometry(const Frame& frame) const
    {
        switch (kind()) {
        case SourceKind::FullImage: return RegionShape{FullImageRegion{}};
        case SourceKind::Empty: return RegionShape{EmptyRegionShape{}};
        case SourceKind::AxisAligned:
            return RegionShape{AxisAlignedRect{read_number(x_), read_number(y_), read_number(width_), read_number(height_)}};
        case SourceKind::Rotated:
            return RegionShape{RotatedRect{read_number(x_), read_number(y_), read_number(width_), read_number(height_),
                read_angle(angle_, shape_angle_)}};
        case SourceKind::Circle:
            return RegionShape{CircleRegion{read_number(x_), read_number(y_), read_number(outer_)}};
        case SourceKind::Ring:
            return RegionShape{RingRegion{read_number(x_), read_number(y_), read_number(inner_), read_number(outer_)}};
        case SourceKind::SectorRing:
            return RegionShape{SectorRingRegion{read_number(x_), read_number(y_), read_number(inner_), read_number(outer_),
                read_angle(start_, start_angle_), read_angle(sweep_, sweep_angle_)}};
        case SourceKind::Polygon: {
            PolygonRegion polygon;
            for (const auto& line : vertices_->toPlainText().trimmed().split(QLatin1Char('\n'))) {
                const auto pair = line.split(QLatin1Char(','));
                bool x_ok{}, y_ok{};
                const double x = pair.value(0).toDouble(&x_ok), y = pair.value(1).toDouble(&y_ok);
                if (pair.size() != 2 || !x_ok || !y_ok) {
                    return invalid(ErrorCode::InvalidGeometry, "Enter one polygon vertex per line as x, y.");
                }
                polygon.vertices.push_back({x, y});
            }
            return RegionShape{std::move(polygon)};
        }
        case SourceKind::Mask: return mask_->value(frame, correction_->isChecked());
        default: return invalid(ErrorCode::InvalidGeometry, "Select a local ROI geometry.");
        }
    }

    const RoiEditContext& context_;
    std::optional<RegionSource> original_;
    std::optional<Frame> target_;
    bool advanced_{};
    std::vector<OutputChoice> outputs_;
    double shape_angle_{};
    double direction_angle_{};
    double start_angle_{};
    double sweep_angle_{};
    QFormLayout* layout_{};
    QComboBox* source_{};
    QComboBox* inherited_{};
    QPushButton* feature_picker_{};
    QLabel* existing_{};
    FrameBox* frame_{};
    QLineEdit* x_{};
    QLineEdit* y_{};
    QLineEdit* width_{};
    QLineEdit* height_{};
    QLineEdit* angle_{};
    QLineEdit* outer_{};
    QLineEdit* inner_{};
    QLineEdit* start_{};
    QLineEdit* sweep_{};
    QPlainTextEdit* vertices_{};
    QLineEdit* direction_{};
    QCheckBox* correction_{};
    TransformForm* transform_{};
    MaskForm* mask_{};
    QCheckBox* draw_{};
    QPointer<ImageView> view_;
    QPointer<RoiGestures> gestures_;
    QUndoStack* history_{};
    std::optional<GeometryFields> before_;
    bool active_{};
    bool updating_{};
};

QString source_summary(const RegionSource& source)
{
    if (const auto* inherited = std::get_if<InheritedRegion>(&source)) {
        return QStringLiteral("继承区域 %1").arg(text(inherited->output.text()));
    }
    const auto& geometry = std::get<RegionPrimitive>(source).geometry;
    if (const auto* rectangle = std::get_if<AxisAlignedRect>(&geometry)) {
        return QStringLiteral("矩形 (%1, %2)，%3 × %4").arg(number(rectangle->x), number(rectangle->y),
            number(rectangle->width), number(rectangle->height));
    }
    if (const auto* rectangle = std::get_if<RotatedRect>(&geometry)) {
        return QStringLiteral("旋转矩形 (%1, %2)，%3 × %4").arg(number(rectangle->center_x),
            number(rectangle->center_y), number(rectangle->width), number(rectangle->height));
    }
    return source_name(source_kind(source));
}

QLabel* validation_label(QWidget* owner)
{
    auto* error = new QLabel(owner);
    error->setObjectName(QStringLiteral("roiValidation"));
    error->setWordWrap(true);
    error->hide();
    return error;
}

void show_error(QLabel* label, const Diagnostic& failure)
{
    label->setText(text(failure.message));
    label->show();
}

template<class Callback> void guarded(QLabel* label, const Callback& callback)
{
    try { callback(); }
    catch (const std::exception& failure) {
        label->setText(text(failure.what()));
        label->show();
    }
}

QScrollArea* scroll_contents(QWidget& contents, QWidget* owner)
{
    auto* scroll = new QScrollArea(owner);
    scroll->setWidgetResizable(true);
    scroll->setWidget(&contents);
    return scroll;
}

class RoiPanel final : public QWidget {
public:
    using Completion = std::function<void(std::optional<RegionDefinition>)>;
    RoiPanel(QWidget* parent, ImageView* external, const RoiEditContext& input, const RegionDefinition* current,
        Completion finished)
        : QWidget(parent), solution_(input.solution), registry_(input.registry),
          capabilities_(input.capabilities ? std::optional{*input.capabilities} : std::nullopt),
          image_(input.image ? std::optional{*input.image} : std::nullopt),
          context_{solution_, registry_, nullptr, nullptr, capabilities_ ? &*capabilities_ : nullptr, input.semantics,
              image_ ? &*image_ : nullptr, input.shields_only, input.inherited_output},
          current_(current ? std::optional{*current} : std::nullopt), finished_(std::move(finished)),
          exclusions_(current ? current->exclusions : std::vector<RegionSource>{}),
          id_(current ? Result<RegionId>{current->id} : IdFactory::generate<RegionId>())
    {
        if (input.workflow) { context_.workflow = workflow::find_workflow(solution_, input.workflow->id); }
        if (context_.workflow && input.node) { context_.node = workflow::find_node(*context_.workflow, input.node->id); }
        const auto& context = context_;
        if (external) { setObjectName(QStringLiteral("roiInlineEditor")); }
        auto* layout = new QVBoxLayout(this);
        layout->setContentsMargins(0, 0, 0, 0);
        auto* panels = new QHBoxLayout;
        layout->addLayout(panels, 1);
        pages_ = new QStackedWidget(this);
        panels->addWidget(pages_, 2);
        auto* editor = new QWidget;
        auto* editor_layout = new QVBoxLayout(editor);
        frame_ = new FrameBox(editor, "roiFrame", context, context.semantics.unit, context.semantics.coordinate_system);
        if (current) { frame_->find_frame(current->coordinate_frame); }
        else if (context.image && !context.semantics.coordinate_system) {
            frame_->find_frame(context.image->coordinate_frame());
            if (frame_->currentIndex() < 0 && frame_->count() > 0) { frame_->setCurrentIndex(0); }
        }
        auto* origin = new QLabel(editor);
        origin->setWordWrap(true);
        origin->setTextFormat(Qt::PlainText);
        const auto update_origin = [this, origin] {
            const auto input = image_ ? tr("实际输入 %1 × %2 px").arg(image_->width()).arg(image_->height()) : tr("手动输入坐标");
            origin->setText(tr("%1 · %2\n坐标系 · %3").arg(context_.shields_only ? tr("屏蔽区") : tr("检测区与屏蔽区"),
                input, frame_->currentText().isEmpty() ? tr("请在高级设置中选择") : frame_->currentText()));
        };
        connect(frame_, &QComboBox::currentIndexChanged, origin, update_origin);
        update_origin();
        editor_layout->addWidget(origin);
        source_ = new SourceForm(editor, context, current ? &current->source : nullptr, false);
        editor_layout->addWidget(source_);
        inherited_state_ = new QLabel(editor);
        inherited_state_->setObjectName(QStringLiteral("roiInheritedState"));
        inherited_state_->setWordWrap(true);
        editor_layout->addWidget(inherited_state_);
        if (context.shields_only) { source_->hide(); }

        setup_exclusions(*editor_layout, editor);
        auto* policies = collapsible_form(*editor_layout, tr("高级区域设置"), "roiAdvanced", advanced_);
        auto* toggle = editor->findChild<QToolButton*>("roiAdvanced");
        connect(toggle, &QToolButton::toggled, source_, &SourceForm::set_advanced);
        policies->addRow(QStringLiteral("区域坐标系"), frame_);
        boundary_ = combo(editor, "roiBoundary");
        add_boundary(RegionBoundaryPolicy::Reject, QStringLiteral("越界时报错"));
        add_boundary(RegionBoundaryPolicy::Intersect, QStringLiteral("与图像取交集"));
        add_boundary(RegionBoundaryPolicy::Fill, QStringLiteral("填充图像外区域"));
        if (current) { select(boundary_, current->boundary_policy); }
        policies->addRow(QStringLiteral("边界处理"), boundary_);
        fill_mode_ = combo(editor, "roiFillMode");
        add_choice(fill_mode_, QStringLiteral("常量"), RegionFillMode::Constant);
        add_choice(fill_mode_, QStringLiteral("复制边缘"), RegionFillMode::Replicate);
        add_choice(fill_mode_, QStringLiteral("反射"), RegionFillMode::Reflect);
        if (current && current->fill) { select(fill_mode_, current->fill->mode); }
        policies->addRow(QStringLiteral("填充方式"), fill_mode_);
        fill_value_ = field(editor, "roiFillValue", number(current && current->fill ? current->fill->value : 0));
        policies->addRow(QStringLiteral("填充值"), fill_value_);
        const auto refresh_fill = [this, policies] {
            const bool fill = choice<RegionBoundaryPolicy>(boundary_) == RegionBoundaryPolicy::Fill;
            policies->setRowVisible(fill_mode_, fill);
            policies->setRowVisible(fill_value_, fill && choice<RegionFillMode>(fill_mode_) == RegionFillMode::Constant);
        };
        connect(boundary_, &QComboBox::currentIndexChanged, this, refresh_fill);
        connect(fill_mode_, &QComboBox::currentIndexChanged, this, refresh_fill);
        refresh_fill();
        empty_ = combo(editor, "roiEmpty");
        add_choice(empty_, QStringLiteral("报错"), EmptyRegionPolicy::Error);
        if (!context.capabilities || context.capabilities->valid_empty_output
            || (current && current->empty_policy == EmptyRegionPolicy::ValidEmptyOutput)) {
            add_choice(empty_, QStringLiteral("允许空结果"), EmptyRegionPolicy::ValidEmptyOutput);
        }
        if (current) { select(empty_, current->empty_policy); }
        policies->addRow(QStringLiteral("空区域"), empty_);
        editor_layout->addStretch();

        auto* scroll = scroll_contents(*editor, pages_);
        if (!external) { scroll->setMinimumWidth(360); }
        pages_->addWidget(scroll);
        if (context.image) { setup_preview(*panels, external); }
        else if (external) {
            external->clear_image();
            auto* hint = new QLabel(tr("暂无输入图像，可直接填写区域坐标。"), this);
            hint->setWordWrap(true);
            layout->addWidget(hint);
        }
        connect(frame_, &QComboBox::currentIndexChanged, this, [this] { source_->set_target(frame_->frame()); });
        source_->set_target(frame_->frame());
        error_ = validation_label(this);
        layout->addWidget(error_);
        buttons_ = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, this);
        buttons_->button(QDialogButtonBox::Ok)->setObjectName(QStringLiteral("roiApply"));
        buttons_->button(QDialogButtonBox::Cancel)->setObjectName(QStringLiteral("roiCancel"));
        buttons_->button(QDialogButtonBox::Ok)->setText(tr("应用整个区域"));
        buttons_->button(QDialogButtonBox::Cancel)->setText(tr("取消区域编辑"));
        layout->addWidget(buttons_);
        connect(buttons_, &QDialogButtonBox::rejected, this, [this] { cancel(); });
        connect(buttons_, &QDialogButtonBox::accepted, this, [this] {
            guarded(error_, [this] {
                if (shield_) { apply_exclusion(); return; }
                auto value = candidate();
                if (const auto* failure = std::get_if<Diagnostic>(&value)) {
                    show_error(error_, *failure);
                    return;
                }
                finish(std::get<RegionDefinition>(std::move(value)));
            });
        });
        watch_preview(*editor);
    }

    ~RoiPanel() override { detach_preview(); }

private:
    void detach_preview()
    {
        if (!preview_) { return; }
        if (shield_) { shield_->set_editing(false); }
        source_->set_editing(false);
        preview_->removeEventFilter(this);
        preview_->viewport()->removeEventFilter(this);
        preview_->setToolTip(previous_tooltip_);
        preview_->clear_overlays();
        preview_.clear();
    }

    void cancel()
    {
        if (shield_) { close_exclusion(); }
        else { finish(std::nullopt); }
    }

    void finish(std::optional<RegionDefinition> result)
    {
        if (done_) { return; }
        done_ = true;
        detach_preview();
        auto notify = std::move(finished_);
        if (notify) { notify(std::move(result)); }
    }

    bool eventFilter(QObject* object, QEvent* event) override
    {
        if (preview_ && object == preview_->viewport()) {
            if (event->type() == QEvent::MouseButtonPress || event->type() == QEvent::MouseButtonDblClick) {
                const auto* mouse = static_cast<QMouseEvent*>(event);
                if (mouse->button() == Qt::RightButton) {
                    suppress_context_ = mouse->buttons() != Qt::RightButton || drawing();
                    event->accept();
                    return true;
                }
            }
            if (event->type() == QEvent::MouseButtonRelease
                && static_cast<QMouseEvent*>(event)->button() == Qt::RightButton) {
                event->accept();
                return true;
            }
            if (event->type() == QEvent::ContextMenu) {
                auto* menu = static_cast<QContextMenuEvent*>(event);
                bool consumed = true;
                if (!(menu->reason() == QContextMenuEvent::Mouse && suppress_context_) && !drawing()) {
                    guarded(error_, [&] { consumed = show_menu(*menu); });
                }
                if (consumed) { menu->accept(); return true; }
            }
        }
        if (object == preview_ && (event->type() == QEvent::KeyPress || event->type() == QEvent::ShortcutOverride)) {
            auto* key = static_cast<QKeyEvent*>(event);
            // Consume even an empty local undo so it cannot undo an unrelated workflow change.
            const bool undo = key->matches(QKeySequence::Undo);
            if (undo || key->matches(QKeySequence::Redo)) {
                key->accept();
                if (event->type() == QEvent::KeyPress) { (shield_ ? shield_ : source_)->step_history(undo); }
                return true;
            }
            if (event->type() == QEvent::KeyPress && key->key() == Qt::Key_Escape
                && QGuiApplication::mouseButtons() == Qt::NoButton) {
                cancel();
                return true;
            }
        }
        return QWidget::eventFilter(object, event);
    }

    bool drawing() const { return preview_->dragging() || (shield_ ? shield_ : source_)->drawing(); }

    void remove_exclusion(int index)
    {
        if (index < 0 || index >= list_->count()) { return; }
        exclusions_.erase(exclusions_.begin() + index);
        delete list_->takeItem(index);
        if (shield_) { close_exclusion(); }
        else { queue_preview(); }
    }

    bool show_menu(const QContextMenuEvent& event)
    {
        if (!isVisible() || !isEnabled() || preview_->image_revision() != image_revision_) { return true; }
        // Only the editor's successfully rendered local draft is editable. Do
        // not hit-test resolved inherited shapes, masks or historical overlays.
        std::optional<int> shield;
        bool main = false;
        if (painted_ && !preview_pending_) {
            if (shield_) {
                const auto edited = shield_->value();
                const auto* source = std::get_if<RegionSource>(&edited);
                if (shield_index_ >= 0 && source && preview_->hits_region(*source, event.pos())) { shield = shield_index_; }
            } else {
                for (int i = list_->count() - 1; i >= 0; --i) {
                    if (preview_->hits_region(exclusions_[i], event.pos())) { shield = i; break; }
                }
                if (!shield && !context_.shields_only) {
                    const auto value = source_->value();
                    const auto* source = std::get_if<RegionSource>(&value);
                    main = source && preview_->hits_region(*source, event.pos());
                }
            }
        }
        if (!shield && !main) {
            if (preview_->contextMenuPolicy() == Qt::CustomContextMenu) { return false; }
            preview_->make_image_menu()->popup(event.globalPos());
            return true;
        }
        auto* menu = new QMenu(this);
        menu->setObjectName("roiContextMenu");
        menu->setAttribute(Qt::WA_DeleteOnClose);
        style_context_menu(*menu);
        const auto current = [this, revision = revision_] {
            return preview_ && !done_ && isVisible() && isEnabled() && !drawing()
                && preview_->image_revision() == image_revision_ && revision_ == revision;
        };
        auto* remove = menu->addAction(tr("删除"), this, [this, shield, current] {
            if (!current()) { return; }
            if (shield) { remove_exclusion(*shield); return; }
            if (!source_->allows_full_image()) { return; }
            auto* confirm = new QMessageBox(QMessageBox::Question, tr("删除检测区"),
                tr("删除后检测范围将扩大为全图，已有屏蔽区仍然有效。确定删除吗？"),
                QMessageBox::Yes | QMessageBox::Cancel, this);
            confirm->setDefaultButton(QMessageBox::Cancel);
            confirm->setAttribute(Qt::WA_DeleteOnClose);
            connect(confirm, &QMessageBox::finished, this, [this, current](int result) {
                if (result == QMessageBox::Yes && current()) { source_->restore_full_image(); }
            });
            confirm->open();
        });
        remove->setObjectName("deleteRoiHere");
        remove->setEnabled(shield.has_value() || source_->allows_full_image());
        menu->popup(event.globalPos());
        return true;
    }

    void keyPressEvent(QKeyEvent* event) override
    {
        if (event->key() == Qt::Key_Escape) { cancel(); return; }
        QWidget::keyPressEvent(event);
    }

    void add_boundary(RegionBoundaryPolicy value, QString name)
    {
        if (!context_.capabilities || contains(context_.capabilities->boundary_policies, value)
            || (current_ && current_->boundary_policy == value)) { add_choice(boundary_, std::move(name), value); }
    }

    Result<RegionDefinition> candidate() const
    {
        const auto* frame = frame_->frame();
        if (!frame) { return invalid(ErrorCode::InvalidCoordinate, "Select a declared ROI coordinate frame."); }
        auto source = context_.shields_only && current_ ? Result<RegionSource>{current_->source} : source_->value();
        if (const auto* failure = std::get_if<Diagnostic>(&source)) { return *failure; }
        if (const auto* failure = std::get_if<Diagnostic>(&id_)) { return *failure; }
        const auto boundary = choice<RegionBoundaryPolicy>(boundary_);
        const auto fill_mode = choice<RegionFillMode>(fill_mode_);
        const auto fill = boundary == RegionBoundaryPolicy::Fill
            ? std::optional{RegionFill{fill_mode, fill_mode == RegionFillMode::Constant ? read_number(fill_value_) : 0.0}}
            : std::nullopt;
        RegionDefinition region{std::get<RegionId>(id_), frame->id, frame->unit, std::get<RegionSource>(std::move(source)),
            exclusions_, boundary, fill, choice<EmptyRegionPolicy>(empty_)};
        if (auto checked = validate_region_frames(region, context_.solution.coordinates);
            const auto* failure = std::get_if<Diagnostic>(&checked)) { return *failure; }
        if (context_.capabilities) {
            if (auto checked = validate_region(region, *context_.capabilities);
                const auto* failure = std::get_if<Diagnostic>(&checked)) { return *failure; }
        }
        return region;
    }

    void setup_exclusions(QVBoxLayout& parent, QWidget* owner)
    {
        auto* group = new QGroupBox(tr("屏蔽区"), owner);
        parent.addWidget(group);
        auto* layout = new QVBoxLayout(group);
        list_ = new QListWidget(group);
        list_->setObjectName(QStringLiteral("roiExclusions"));
        list_->setMinimumHeight(65);
        list_->setMaximumHeight(110);
        layout->addWidget(list_);
        auto* row = new QHBoxLayout;
        layout->addLayout(row);
        auto* add = new QPushButton(tr("添加…"), group);
        add->setObjectName(QStringLiteral("addRoiExclusion"));
        auto* edit = new QPushButton(tr("编辑…"), group);
        edit->setObjectName(QStringLiteral("editRoiExclusion"));
        auto* remove = new QPushButton(tr("删除"), group);
        remove->setObjectName(QStringLiteral("removeRoiExclusion"));
        row->addWidget(add);
        row->addWidget(edit);
        row->addWidget(remove);
        row->addStretch();
        const auto update_selection = [edit, remove](int index) {
            edit->setEnabled(index >= 0);
            remove->setEnabled(index >= 0);
        };
        connect(list_, &QListWidget::currentRowChanged, this, update_selection);
        const auto edit_selected = [this] { guarded(error_, [this] { edit_exclusion(list_->currentRow()); }); };
        connect(add, &QPushButton::clicked, this, [this] { guarded(error_, [this] { edit_exclusion(-1); }); });
        connect(edit, &QPushButton::clicked, this, edit_selected);
        connect(list_, &QListWidget::itemDoubleClicked, this, edit_selected);
        connect(remove, &QPushButton::clicked, this, [this] {
            guarded(error_, [this] { remove_exclusion(list_->currentRow()); });
        });
        for (const auto& source : exclusions_) { list_->addItem(source_summary(source)); }
        update_selection(list_->currentRow());
    }

    void edit_exclusion(int index)
    {
        const auto* target = frame_->frame();
        if (!target) {
            show_error(error_, invalid(ErrorCode::InvalidCoordinate, "Select a declared ROI coordinate frame before editing exclusions."));
            return;
        }
        const auto* original = index < 0 ? nullptr : &exclusions_[static_cast<std::size_t>(index)];
        error_->hide();
        source_->set_editing(false);
        shield_index_ = index;
        auto* fields = new QWidget;
        fields->setObjectName(QStringLiteral("roiExclusionEditor"));
        auto* layout = new QVBoxLayout(fields);
        auto* hint = new QLabel(tr("编辑屏蔽区 · %1\n确认子项后，需再应用整个区域。").arg(frame_->currentText()), fields);
        hint->setWordWrap(true);
        hint->setTextFormat(Qt::PlainText);
        layout->addWidget(hint);
        shield_ = new SourceForm(fields, context_, original, true);
        shield_->set_target(target);
        layout->addWidget(shield_);
        auto* advanced = new QCheckBox(tr("高级区域设置"), fields);
        layout->addWidget(advanced);
        connect(advanced, &QCheckBox::toggled, shield_, &SourceForm::set_advanced);
        layout->addStretch();
        auto* page = scroll_contents(*fields, pages_);
        pages_->addWidget(page);
        pages_->setCurrentWidget(page);
        if (preview_) { shield_->monitor_drawing(*preview_); }
        buttons_->button(QDialogButtonBox::Ok)->setText(tr("确认子项"));
        buttons_->button(QDialogButtonBox::Cancel)->setText(tr("取消子项"));
        watch_preview(*fields);
    }

    void close_exclusion()
    {
        shield_->set_editing(false);
        auto* page = pages_->currentWidget();
        pages_->setCurrentIndex(0);
        pages_->removeWidget(page);
        shield_ = nullptr;
        delete page;
        error_->hide();
        buttons_->button(QDialogButtonBox::Ok)->setText(tr("应用整个区域"));
        buttons_->button(QDialogButtonBox::Cancel)->setText(tr("取消区域编辑"));
        source_->set_editing(true);
        queue_preview();
    }

    void apply_exclusion()
    {
        auto value = shield_->value();
        if (const auto* failure = std::get_if<Diagnostic>(&value)) { show_error(error_, *failure); return; }
        if (const auto* failure = std::get_if<Diagnostic>(&id_)) { show_error(error_, *failure); return; }
        auto exclusion = std::get<RegionSource>(std::move(value));
        const auto* target = frame_->frame();
        const RegionDefinition probe{std::get<RegionId>(id_), target->id, target->unit, exclusion, {},
            RegionBoundaryPolicy::Reject, std::nullopt, EmptyRegionPolicy::ValidEmptyOutput};
        if (auto checked = validate_region_frames(probe, context_.solution.coordinates);
            const auto* failure = std::get_if<Diagnostic>(&checked)) { show_error(error_, *failure); return; }
        if (shield_index_ < 0) {
            exclusions_.push_back(std::move(exclusion));
            list_->addItem(source_summary(exclusions_.back()));
            list_->setCurrentRow(list_->count() - 1);
        } else {
            auto& item = exclusions_[static_cast<std::size_t>(shield_index_)];
            item = std::move(exclusion);
            list_->item(shield_index_)->setText(source_summary(item));
        }
        close_exclusion();
    }

    void setup_preview(QHBoxLayout& panels, ImageView* external)
    {
        auto* view = external;
        if (!view) {
            view = new ImageView(this);
            view->setObjectName(QStringLiteral("roiImageView"));
            panels.addWidget(view, 3);
        }
        if (auto loaded = view->set_image(*context_.image); const auto* failure = std::get_if<Diagnostic>(&loaded)) {
            auto* notice = validation_label(this);
            layout()->addWidget(notice);
            show_error(notice, *failure);
            return;
        }
        preview_ = view;
        image_revision_ = view->image_revision();
        previous_tooltip_ = view->toolTip();
        view->set_roi_visible(true);
        view->installEventFilter(this);
        view->viewport()->installEventFilter(this);
        if (!context_.shields_only) { source_->monitor_drawing(*view); }
        QTimer::singleShot(0, this, [this] { if (preview_) { preview_->fit_image(); } });
    }

    void watch_preview(const QWidget& editor)
    {
        const auto refresh = [this] { queue_preview(); };
        for (auto* control : editor.findChildren<QComboBox*>()) { connect(control, &QComboBox::currentIndexChanged, this, refresh); }
        for (auto* control : editor.findChildren<QLineEdit*>()) { connect(control, &QLineEdit::textChanged, this, refresh); }
        for (auto* control : editor.findChildren<QPlainTextEdit*>()) { connect(control, &QPlainTextEdit::textChanged, this, refresh); }
        for (auto* control : editor.findChildren<QCheckBox*>()) { connect(control, &QCheckBox::toggled, this, refresh); }
        queue_preview();
    }

    void queue_preview()
    {
        ++revision_;
        if (done_ || preview_pending_) { return; }
        preview_pending_ = true;
        QTimer::singleShot(0, this, [this] {
            preview_pending_ = false;
            painted_ = false;
            if (done_) { return; }
            guarded(error_, [this] {
                if (preview_) { (void)preview_->set_overlays({}, {}); }
                if (shield_) {
                    if (!preview_) { return; }
                    auto edited = shield_->value();
                    const auto* shape = std::get_if<RegionSource>(&edited);
                    const auto* id = std::get_if<RegionId>(&id_);
                    const auto* target = frame_->frame();
                    if (!shape || !id || !target) { return; }
                    RegionDefinition outline{*id, target->id, target->unit,
                        RegionPrimitive{target->id, target->unit, EmptyRegionShape{}}, exclusions_,
                        RegionBoundaryPolicy::Intersect, {}, EmptyRegionPolicy::ValidEmptyOutput};
                    if (shield_index_ < 0) { outline.exclusions.push_back(*shape); }
                    else { outline.exclusions[static_cast<std::size_t>(shield_index_)] = *shape; }
                    if (std::holds_alternative<std::monostate>(validate_region(outline))) {
                        painted_ = std::holds_alternative<std::monostate>(preview_->set_overlays(outline, {}));
                    }
                    return;
                }
                auto draft = candidate();
                inherited_state_->hide();
                auto* region = std::get_if<RegionDefinition>(&draft);
                if (!region) { return; }
                if (context_.shields_only) {
                    // The preview hides the dormant main shape. Permit this
                    // synthetic empty outline without changing the draft's policy.
                    region->source = RegionPrimitive{region->coordinate_frame, region->unit, EmptyRegionShape{}};
                    region->empty_policy = EmptyRegionPolicy::ValidEmptyOutput;
                } else if (const auto* ref = std::get_if<InheritedRegion>(&region->source)) {
                    inherited_state_->show();
                    const auto raw = context_.inherited_output ? context_.inherited_output(*ref) : std::nullopt;
                    if (!raw) { inherited_state_->setText(tr("待运行：当前图像没有匹配的来源结果。")); return; }
                    auto adapted = workflow::resolve_region_output(*raw, *ref, *region);
                    if (const auto* issue = std::get_if<Diagnostic>(&adapted)) {
                        inherited_state_->setText(tr("本轮继承区域不可用：%1").arg(text(issue->message))); return;
                    }
                    auto& source = std::get<RegionDefinition>(adapted);
                    // Feature records are already in the producer's output frame.
                    // Only an explicit correction on this reference changes their placement.
                    const auto correct = [&](RegionSource& item) {
                        auto* shape = std::get_if<RegionPrimitive>(&item);
                        if (!shape || (shape->transform && ref->transform)) { return false; }
                        if (ref->transform) { shape->transform = ref->transform; }
                        return true;
                    };
                    if (!correct(source.source) || !std::ranges::all_of(source.exclusions, correct)) {
                        inherited_state_->setText(tr("该区域含多级修正，请查看本轮运行的有效区域。")); return;
                    }
                    region->exclusions.insert(region->exclusions.end(), source.exclusions.begin(), source.exclusions.end());
                    region->source = std::move(source.source);
                    inherited_state_->setText(tr("本轮继承区域（只读）"));
                }
                if (!preview_) { return; }
                auto painted = preview_->set_overlays(*region, {});
                painted_ = std::holds_alternative<std::monostate>(painted);
                if (const auto* failure = std::get_if<Diagnostic>(&painted); failure && inherited_state_->isVisible()) {
                    inherited_state_->setText(text(failure->message));
                }
            });
        });
    }

    workflow::Solution solution_;
    ToolRegistry registry_;
    std::optional<RegionCapabilities> capabilities_;
    std::optional<ImageHandle> image_;
    RoiEditContext context_;
    std::optional<RegionDefinition> current_;
    Completion finished_;
    bool done_{};
    bool advanced_{};
    std::vector<RegionSource> exclusions_;
    Result<RegionId> id_;
    QStackedWidget* pages_{};
    QDialogButtonBox* buttons_{};
    SourceForm* shield_{};
    int shield_index_{-1};
    FrameBox* frame_{};
    SourceForm* source_{};
    QLabel* inherited_state_{};
    QComboBox* boundary_{};
    QComboBox* fill_mode_{};
    QComboBox* empty_{};
    QLineEdit* fill_value_{};
    QListWidget* list_{};
    QLabel* error_{};
    QPointer<ImageView> preview_;
    quint64 image_revision_{};
    quint64 revision_{};
    bool painted_{};
    bool suppress_context_{};
    QString previous_tooltip_;
    bool preview_pending_{false};
};
} // namespace

std::optional<core::RegionDefinition> edit_roi(QWidget* parent, const RoiEditContext& context,
    const core::RegionDefinition* current)
{
    QDialog editor(parent);
    editor.setObjectName(QStringLiteral("roiEditor"));
    editor.setWindowTitle(context.shields_only ? QObject::tr("编辑屏蔽区") : QObject::tr("编辑检测区域"));
    auto* layout = new QVBoxLayout(&editor);
    std::optional<RegionDefinition> result;
    layout->addWidget(new RoiPanel(&editor, nullptr, context, current, [&](auto value) {
        result = std::move(value);
        editor.done(result ? QDialog::Accepted : QDialog::Rejected);
    }));
    editor.resize(context.image ? 900 : 490, 610);
    if (editor.exec() != QDialog::Accepted) { return std::nullopt; }
    return result;
}

QWidget* make_roi_editor(QWidget* parent, ImageView& view, const RoiEditContext& context,
    const core::RegionDefinition* current, std::function<void(std::optional<core::RegionDefinition>)> finished)
{
    return new RoiPanel(parent, &view, context, current, std::move(finished));
}

} // namespace visionpro::ui
