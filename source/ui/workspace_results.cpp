#include "workspace_results.hpp"
#include "camera_feature_widgets.hpp"
#include "camera_tuning.hpp"
#include "preview_image.hpp"
#include "background_result.hpp"
#include "run_controller.hpp"
#include "send_data_editor.hpp"
#include "blob_result_model.hpp"
#include "condition_result_model.hpp"
#include "formatting_text.hpp"
#include "image_source_fields.hpp"
#include "image_source_outputs.hpp"

#include "coordinate_text.hpp"
#include "data_type_text.hpp"
#include "image_panel.hpp"
#include "image_comparison.hpp"
#include "module_history_panel.hpp"
#include "module_preview.hpp"
#include "run_image.hpp"
#include "run_panel.hpp"
#include "toolbox_catalog.hpp"
#include "workspace_icons.hpp"
#include "workspace_appearance.hpp"
#include "workspace_style.hpp"

#include <visionpro/core/schema_id_factory.hpp>
#include <visionpro/core/shared_data.hpp>
#include <visionpro/infrastructure/camera.hpp>
#include <QAction>
#include <QApplication>
#include <QClipboard>
#include <QCheckBox>
#include <QComboBox>
#include <QContextMenuEvent>
#include <QDateTime>
#include <QDialog>
#include <QDockWidget>
#include <QDoubleSpinBox>
#include <QFormLayout>
#include <QFileDialog>
#include <QHeaderView>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QMessageBox>
#include <QMouseEvent>
#include <QPainter>
#include <QPlainTextEdit>
#include <QScrollArea>
#include <QSignalBlocker>
#include <QPushButton>
#include <QStackedWidget>
#include <QStyle>
#include <QStyledItemDelegate>
#include <QSpinBox>
#include <QTabBar>
#include <QTableView>
#include <QTextEdit>
#include <QTimer>
#include <QToolButton>
#include <QSortFilterProxyModel>
#include <QTreeWidget>
#include <QTreeWidgetItemIterator>
#include <QVBoxLayout>

#include <algorithm>
#include <iterator>
#include <limits>
#include <set>

namespace visionpro::ui {
namespace {
using namespace core;
using namespace workflow;

enum ImageTab { ImageTabView, OutputTab };
enum ImagePage { ModuleImage, FlowImage, Outputs, ResourceImage };
enum ResultPage { CurrentPage, HistoryPage, HelpPage, ResourcePage, ResourceHistory };
enum OutputRole { PortIdRole = Qt::UserRole + 3, TypeLabelRole };

class OutputValueDelegate final : public QStyledItemDelegate {
public:
    using QStyledItemDelegate::QStyledItemDelegate;

    void paint(QPainter* painter, const QStyleOptionViewItem& option, const QModelIndex& index) const override
    {
        const auto type = index.data(TypeLabelRole).toString();
        if (type.isEmpty()) { QStyledItemDelegate::paint(painter, option, index); return; }
        QStyleOptionViewItem cell(option);
        initStyleOption(&cell, index);
        const auto value = cell.text;
        cell.text.clear();
        auto* style = cell.widget ? cell.widget->style() : QApplication::style();
        style->drawControl(QStyle::CE_ItemViewItem, &cell, painter, cell.widget);
        const auto rect = cell.rect.adjusted(6, 0, -7, 0);
        const auto type_width = cell.fontMetrics.horizontalAdvance(type);
        painter->save();
        const bool show_type = rect.width() >= type_width + 52;
        if (show_type) {
            painter->setPen(workspace_colors().secondary);
            painter->drawText(rect, Qt::AlignRight | Qt::AlignVCenter, type);
        }
        painter->setPen(index.data(Qt::ForegroundRole).isValid()
            ? index.data(Qt::ForegroundRole).value<QBrush>().color() : workspace_colors().text);
        const auto available = rect.width() - (show_type ? type_width + 8 : 0);
        painter->drawText(rect, Qt::AlignLeft | Qt::AlignVCenter, cell.fontMetrics.elidedText(value, Qt::ElideRight, available));
        painter->restore();
    }
};

QString output_path(const QTreeWidgetItem* item)
{
    if (!item || item->data(0, Qt::UserRole + 1).toBool()) { return {}; } // "显示更多" is not a field.
    QString path;
    for (auto* part = item; part; part = part->parent()) {
        const auto key = part->data(0, Qt::UserRole).toString();
        const auto label = part->text(0);
        const auto segment = !key.isEmpty() ? key : label.startsWith('[') ? label : QString{};
        if (!segment.isEmpty()) {
            if (!path.isEmpty() && !path.startsWith('[')) { path.prepend('.'); }
            path.prepend(segment);
        }
        if (part->data(0, PortIdRole).isValid()) { break; }
    }
    return path;
}

QLabel* text_page(QWidget* parent)
{
    auto* label = new QLabel(parent);
    label->setTextFormat(Qt::PlainText);
    label->setAlignment(Qt::AlignLeft | Qt::AlignTop);
    label->setWordWrap(true);
    label->setMargin(8);
    label->setTextInteractionFlags(Qt::TextSelectableByMouse | Qt::TextSelectableByKeyboard);
    return label;
}

QTabBar* tabs(QWidget* parent, const char* name, const QStringList& labels)
{
    auto* bar = new QTabBar(parent);
    bar->setObjectName(QString::fromLatin1(name));
    bar->setDocumentMode(true);
    bar->setExpanding(false);
    for (const auto& label : labels) { bar->addTab(label); }
    return bar;
}

std::span<const OutputDescriptor> declarations(const Node* node, const ToolDescriptor* tool)
{
    if (node) {
        if (const auto* group = std::get_if<GroupConfiguration>(&node->configuration)) { return group->interface.outputs; }
    }
    return tool ? std::span<const OutputDescriptor>(tool->outputs) : std::span<const OutputDescriptor>{};
}

QString absence(OutputAbsenceReason reason)
{
    switch (reason) {
    case OutputAbsenceReason::NotSelected: return QObject::tr("分支未选中");
    case OutputAbsenceReason::Disabled: return QObject::tr("模块已禁用");
    case OutputAbsenceReason::ToolDidNotProduce: return QObject::tr("工具未产出");
    case OutputAbsenceReason::ConditionNotMet: return QObject::tr("条件未满足");
    case OutputAbsenceReason::Failed: return QObject::tr("执行失败");
    case OutputAbsenceReason::Cancelled: return QObject::tr("执行已取消");
    case OutputAbsenceReason::TimedOut: return QObject::tr("执行超时");
    }
    return {};
}

class ValueItem final : public QTreeWidgetItem {
public:
    ValueItem(QString label, DataValue v, bool shield_polygon = false)
        : value(std::move(v)), polygon(shield_polygon)
    {
        setText(0, std::move(label));
        const auto summary = shared_value_text(value);
        setToolTip(1, value.as_raster_mask() ? summary : type_text(value.type()));
        if (const auto* list = value.elements()) { count = list->size(); }
        else if (value.optional_value()) { count = 1; }
        else { count = value.type().selectable_fields().size(); }
        if (const auto* image = preview_pixels(value)) {
            const auto format = image->format();
            const char* orders[] = {"Mono", "RGB", "BGR", "RGBA", "BGRA"};
            const char* depths[] = {"UInt8", "UInt16", "Float32", "Float64"};
            setText(1, QStringLiteral("%1 × %2 · %3 %4").arg(image->width()).arg(image->height())
                .arg(QLatin1String(orders[static_cast<int>(format.order)]), QLatin1String(depths[static_cast<int>(format.depth)])));
        } else { setText(1, summary); }
        if (count) { setChildIndicatorPolicy(QTreeWidgetItem::ShowIndicator); }
    }
    void fetch()
    {
        if (loaded && loaded < count) { delete takeChild(childCount() - 1); }
        const auto end = std::min(count, loaded + 64);
        for (; loaded < end; ++loaded) {
            if (auto* list = value.elements()) {
                addChild(new ValueItem(QStringLiteral("[%1]").arg(loaded), (*list)[loaded], polygon));
            } else if (const auto* payload = value.optional_value()) {
                addChild(new ValueItem(QObject::tr("值"), *payload));
            } else {
                const auto& field = value.type().selectable_fields()[loaded];
                const auto id = QString::fromUtf8(field.id.text());
                QString label = display_field(id);
                if (polygon && id == "points") { label = QObject::tr("多边形点集"); }
                else if (polygon && id == "count") { label = QObject::tr("多边形点数"); }
                else if (polygon && id == "x") { label = QObject::tr("多边形点X"); }
                else if (polygon && id == "y") { label = QObject::tr("多边形点Y"); }
                const auto* members = value.fields();
                const auto datum = members ? (*members)[loaded].value : *value.select_field(field.id);
                auto* child = new ValueItem(label, datum, polygon);
                child->setData(0, Qt::UserRole, id);
                child->setToolTip(0, id);
                addChild(child);
            }
        }
        if (loaded < count) {
            auto* next = new QTreeWidgetItem(this, {QObject::tr("显示更多（剩余 %1）").arg(count - loaded)});
            next->setData(0, Qt::UserRole + 1, true);
        }
    }
    DataValue value;
    bool polygon;
    std::size_t count{};
    std::size_t loaded{};
};

void configure_combo(QComboBox& combo, const char* name, const QString& prompt)
{
    combo.setObjectName(QString::fromLatin1(name));
    combo.setAccessibleName(prompt);
    combo.setPlaceholderText(prompt);
    combo.setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    combo.setMinimumContentsLength(8);
}

struct SourceResultField {
    std::string_view id;
    const char* name;
};

// Direct subscriptions and exported ports must remain repairable even if a
// source change or strobe setting has made the field temporarily unavailable.
std::set<OutputId> referenced_source_fields(const Workflow& flow, const Node& node)
{
    std::set<OutputId> fields;
    const auto track = [&](const auto& ref) {
        if (ref.workflow == flow.id && ref.node == node.id) {
            if (const auto* id = std::get_if<OutputId>(&ref.output)) { fields.insert(*id); }
        }
    };
    for (const auto& mapping : node.result_variables) { fields.insert(mapping.output); }
    for (const auto& output : flow.outputs) { track(output.source); }
    for (const auto& consumer : flow.nodes) {
        if (const auto* group = std::get_if<GroupConfiguration>(&consumer.configuration)) {
            for (const auto& output : group->outputs) { track(output.source); }
        }
        for (const auto& binding : consumer.bindings) {
            for (const auto& source : binding.sources) {
                if (const auto* ref = std::get_if<OutputReference>(&source)) { track(*ref); }
                if (const auto* path = binding_selector(source)) {
                    for (const auto& step : *path) {
                        const auto* index = std::get_if<DynamicElementSelection>(&step);
                        if (!index) { continue; }
                        if (const auto* ref = std::get_if<IndexOutputReference>(&index->source)) { track(*ref); }
                    }
                }
            }
        }
    }
    return fields;
}

// The result tree follows the handbook. Port IDs are shared with saved bindings and the run API.
constexpr SourceResultField source_result_fields[] = {
    {"elapsed_ms", "耗时（ms）"}, {"image", "图像"}, {"image_1", "图像 1"},
    {"image_2", "图像 2"}, {"image_3", "图像 3"}, {"gray_image", "灰度图像"},
    {"file_path", "当前图像路径"}, {"file_name", "当前图像名称"},
    {"camera_frame_number", "帧号"}, {"lost_frames", "丢帧数"},
    {"lost_packets", "丢包数"}, {"acquire_failures", "相机获取失败次数"}, {"sn", "SN 码"}
};
} // namespace

// This compact view only borrows existing connections. Selection never opens a
// device, publishes a snapshot or modifies an image source binding.
class CameraCommonForm final : public QScrollArea {
public:
    explicit CameraCommonForm(QWidget* parent) : QScrollArea(parent)
    {
        setObjectName("resourceCameraParameters");
        setWidgetResizable(true);
        setFrameShape(QFrame::NoFrame);
        auto* content = new QWidget(this);
        auto* form = new QFormLayout(content);
        form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
        form->setRowWrapPolicy(QFormLayout::WrapLongRows);
        form->setContentsMargins(10, 8, 10, 8);
        form->setVerticalSpacing(7);
        selector = new QComboBox(content);
        selector->setObjectName("resourceCameraSelection");
        selector->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
        selector->setMinimumContentsLength(6);
        form->addRow(tr("选择相机"), selector);
        const auto add = [&](const char* key, const char* name, const QString& label) {
            auto* field = new CameraFeatureEditor(key, name, content);
            field->write_feature = [this](const auto& change) {
                if (tuning && definition && session && editable && !tuning->busy(definition->id))
                    tuning->write_result(*definition, session, change);
            };
            field->validation_error = [this](const auto& reason) { if (report) report(reason); };
            fields_.push_back(field);
            form->addRow(label, field);
        };
        add("Width", "resourceCameraWidth", tr("图像宽度"));
        add("Height", "resourceCameraHeight", tr("图像高度"));
        add("ExposureTime", "resourceCameraExposure", tr("曝光时间"));
        add("Gain", "resourceCameraGain", tr("增益"));
        add("PixelFormat", "resourceCameraPixelFormat", tr("像素格式"));
        setWidget(content);
    }

    void select(const Solution& solution, ResourceId id)
    {
        const QSignalBlocker block(selector);
        int row = 0, active = -1;
        ids_.clear();
        for (const auto& r : solution.resources) {
            if (!is_camera_resource(r)) { continue; }
            const auto label = QString::fromStdString(camera_display_name(solution, r));
            const auto key = QString::fromStdString(r.id.to_string());
            if (row >= selector->count()) { selector->addItem(label, key); }
            else if (selector->itemText(row) != label || selector->itemData(row).toString() != key) {
                selector->setItemText(row, label);
                selector->setItemData(row, key);
            }
            ids_.push_back(r.id);
            if (r.id == id) { active = row; }
            ++row;
        }
        while (selector->count() > row) { selector->removeItem(row); }
        selector->setCurrentIndex(active);
        selector->setToolTip(selector->currentText());
    }

    std::optional<ResourceId> camera_at(int index) const
    {
        if (index < 0 || static_cast<std::size_t>(index) >= ids_.size()) { return {}; }
        return ids_[index];
    }

    void render()
    {
        const bool pending = tuning && definition && tuning->busy(definition->id);
        for (auto* field : fields_) {
            field->display(features ? &*features : nullptr, editable && tuning && session, pending);
        }
    }

    void clear_device()
    {
        for (auto* field : fields_) field->discard_edit();
        definition.reset();
        features.reset();
        session.reset();
        render();
    }

    QComboBox* selector;
    QPointer<CameraTuning> tuning;
    std::optional<ResourceDefinition> definition;
    std::shared_ptr<infrastructure::CameraDebugSession> session;
    std::optional<infrastructure::CameraCapabilities> features;
    std::function<void(const QString&)> report;
    bool editable{};
private:
    std::vector<ResourceId> ids_;
    std::vector<CameraFeatureEditor*> fields_;
};

WorkspaceResults::WorkspaceResults(QDockWidget& upper, QDockWidget& lower, ImagePanel& image, ModuleHistoryPanel& history)
    : QObject(&upper), history_(history)
{
    image_tabs_ = tabs(&upper, "workspaceOutputTabs", {tr("图像"), tr("模块结果")});
    result_tabs_ = tabs(&lower, "workspaceResultTabs", {tr("当前结果"), tr("历史结果"), tr("帮助")});
    auto* top = top_ = new QStackedWidget(&upper);
    top->setObjectName("workspaceImagesSurface");
    top->addWidget(&image);
    auto* flow = new QWidget(top);
    auto* flow_layout = new QVBoxLayout(flow);
    flow_layout->setContentsMargins(0, 0, 0, 0);
    flow_image_ = new ImagePanel(flow);
    flow_image_->setObjectName(QStringLiteral("flowImagePanel"));
    flow_layout->addWidget(flow_image_, 1);
    auto* selectors = flow_image_->image_controls();
    source_ = new QComboBox(flow);
    configure_combo(*source_, "flowImageChannel", tr("选择流程图像来源"));
    call_ = new QComboBox(flow);
    configure_combo(*call_, "flowImageCall", tr("选择来源调用"));
    call_->hide();
    source_->setMaximumWidth(204);
    call_->setMaximumWidth(140);
    connect(source_, &QComboBox::currentTextChanged, source_, &QWidget::setToolTip);
    selectors->insertWidget(0, source_, 1);
    selectors->insertWidget(1, call_);
    compare_mode_ = new QToolButton(flow);
    compare_mode_->setObjectName("flowImageComparison");
    compare_mode_->setCheckable(true);
    compare_mode_->setAutoRaise(true);
    compare_mode_->setIcon(workspace_icon(WorkspaceIcon::Compare));
    compare_mode_->setToolTip(tr("双画面对照（1×2）"));
    compare_mode_->setAccessibleName(compare_mode_->toolTip());
    selectors->insertWidget(2, compare_mode_);
    connect(compare_mode_,&QToolButton::toggled,this,[this,flow_layout,flow](bool on) {
        if (on && !comparison_) {
            comparison_ = new ImageComparison(flow);
            flow_layout->addWidget(comparison_,1);
            auto* pane = comparison_->findChild<ImagePanel*>("comparisonImage1");
            auto* restore = new QToolButton(pane);
            restore->setObjectName("exitFlowComparison");
            restore->setAutoRaise(true);
            restore->setIcon(compare_mode_->icon());
            restore->setToolTip(tr("返回单画面"));
            restore->setAccessibleName(restore->toolTip());
            pane->image_controls()->insertWidget(0, restore);
            connect(restore, &QToolButton::clicked, compare_mode_, [this] { compare_mode_->setChecked(false); });
        }
        if (comparison_) {
            comparison_->setVisible(on);
            if (!on) { comparison_->suspend(); }
        }
        source_->setVisible(!on);
        if (on) { call_->hide(); }
        if (flow_image_) { flow_image_->setVisible(!on); }
        emit view_changed();
    });
    top->addWidget(flow);

    auto* output_page = new QWidget(top);
    auto* output_layout = new QVBoxLayout(output_page);
    output_layout->setContentsMargins(0, 0, 0, 0);
    output_layout->setSpacing(0);
    output_origin_ = text_page(output_page);
    output_origin_->setMargin(1);
    output_origin_->setObjectName(QStringLiteral("moduleOutputOrigin"));
    output_origin_->hide();
    output_layout->addWidget(output_origin_);
    outputs_ = new QTreeWidget(output_page);
    outputs_->setObjectName(QStringLiteral("moduleOutputTree"));
    outputs_->setAccessibleName(tr("模块输出数据"));
    outputs_->setHeaderLabels({tr("结果名称"), tr("当前值"), tr("变量管理")});
    outputs_->setItemDelegateForColumn(1, new OutputValueDelegate(outputs_));
    outputs_->setUniformRowHeights(true);
    outputs_->setAlternatingRowColors(true);
    outputs_->setIndentation(15);
    outputs_->setHorizontalScrollMode(QAbstractItemView::ScrollPerPixel);
    outputs_->header()->setDefaultAlignment(Qt::AlignVCenter | Qt::AlignLeft);
    outputs_->header()->setStretchLastSection(false);
    outputs_->header()->setSectionResizeMode(1, QHeaderView::Stretch);
    outputs_->header()->resizeSection(0, 185);
    outputs_->header()->resizeSection(2, 120);
    camera_variable_menu_ = new QMenu(tr("设备诊断变量"), outputs_);
    style_context_menu(*camera_variable_menu_);
    outputs_->addAction(camera_variable_menu_->menuAction());
    camera_variable_menu_->menuAction()->setVisible(false);
    connect(outputs_, &QTreeWidget::itemExpanded, this, [](QTreeWidgetItem* row) {
        if (auto* value = dynamic_cast<ValueItem*>(row); value && !value->loaded) { value->fetch(); }
    });
    connect(outputs_, &QTreeWidget::itemActivated, this, [this](QTreeWidgetItem* row) {
        if (source_page_ && row->data(0, Qt::UserRole + 2).toBool()) { row = row->parent(); }
        if (row->data(0, Qt::UserRole + 1).toBool()) {
            static_cast<ValueItem*>(row->parent())->fetch();
            return;
        }
        const auto diagnostic = row->data(1, Qt::UserRole).toString();
        if (!diagnostic.isEmpty()) {
            if (output_detail_) { output_detail_->close(); }
            auto* details = new QMessageBox(QMessageBox::Information, tr("输出诊断"), diagnostic, QMessageBox::Close, outputs_);
            output_detail_ = details;
            details->setTextFormat(Qt::PlainText);
            details->setAttribute(Qt::WA_DeleteOnClose);
            details->show();
            return;
        }
        const auto* value = dynamic_cast<ValueItem*>(row);
        if (!value || !row->data(0, PortIdRole).isValid() || !preview_pixels(value->value) || !output_run_ || !output_call_) { return; }
        const auto id = row->data(0, Qt::UserRole).toString();
        const auto record = output_run_->lookup(*output_call_);
        const auto* found = std::get_if<std::optional<NodeResult>>(&record);
        if (!found || !*found) { return; }
        const auto& ports = (*found)->data().outputs;
        const auto slot = std::ranges::find_if(ports, [&](const auto& entry) { return QString::fromUtf8(entry.id.text()) == id; });
        if (slot == ports.end()) { return; }
        if (source_page_) {
            image_tabs_->setCurrentIndex(0);
            const auto mask_image = source_key<OutputId>("mask_image");
            emit source_preview_requested(slot->id.text() == "roi_mask" && (*found)->output(mask_image) ? mask_image : slot->id);
            return;
        }
        if (output_detail_) { output_detail_->close(); }
        auto* dialog = new QDialog(outputs_);
        output_detail_ = dialog;
        dialog->setAttribute(Qt::WA_DeleteOnClose);
        dialog->setWindowTitle(row->text(0));
        auto* panel = new ImagePanel(dialog);
        auto* layout = new QVBoxLayout(dialog);
        layout->addWidget(panel);
        const auto shown = show_run_image(*panel, *output_run_, *output_call_, slot->id, nullptr, true);
        panel->set_provenance(std::holds_alternative<Diagnostic>(shown)
            ? run_diagnostic_text(std::get<Diagnostic>(shown)) : output_origin_->text());
        dialog->resize(640, 420);
        dialog->show();
    });
    output_layout->addWidget(outputs_, 1);
    branch_detail_ = text_page(output_page);
    branch_detail_->setObjectName("branchResultDetail");
    branch_detail_->hide();
    output_layout->addWidget(branch_detail_);
    output_reference_ = new QWidget(output_page);
    auto* ref = new QHBoxLayout(output_reference_);
    ref->setContentsMargins(6, 0, 3, 0);
    reference_ = text_page(output_page);
    reference_->setText(tr("选择输出查看 C++ 取值表达式"));
    reference_->setToolTip(tr("run 是所选轮次的 RunHandle，call 是该轮对应节点和作用域的 InvocationKey。"));
    reference_->setMargin(1);
    reference_->setWordWrap(false);
    reference_->setAlignment(Qt::AlignVCenter | Qt::AlignLeft);
    reference_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    reference_->setObjectName(QStringLiteral("sourceOutputReference"));
    auto* copy_ref = new QPushButton(output_page);
    copy_ref->setFlat(true);
    copy_ref->setFixedSize(26, 26);
    copy_ref->setIcon(workspace_icon(WorkspaceIcon::Copy, QColor(0xc9cbcd)));
    copy_ref->setToolTip(tr("复制取值表达式"));
    copy_ref->setAccessibleName(copy_ref->toolTip());
    copy_ref->setObjectName(QStringLiteral("copySourceReference"));
    copy_ref->setEnabled(false);
    ref->addWidget(reference_, 1); ref->addWidget(copy_ref);
    output_layout->addWidget(output_reference_);
    connect(copy_ref, &QPushButton::clicked, this, [this] { QApplication::clipboard()->setText(reference_->text()); });
    connect(outputs_, &QTreeWidget::currentItemChanged, this, [this, copy_ref](QTreeWidgetItem* row) {
        const auto id = row ? row->data(0, PortIdRole).toString() : QString{};
        if (id.isEmpty()) {
            const auto path = output_path(row);
            reference_->setText(path.isEmpty() ? tr("选择输出查看 C++ 取值表达式") : tr("字段路径 %1（右键复制）").arg(path));
        } else if (source_node_) {
            reference_->setText(QStringLiteral("run.lookup_output(call, \"%1\", \"%2\")").arg(QString::fromStdString(source_node_->node.to_string()), id));
        } else {
            reference_->setText(QStringLiteral("run.public_result() /* OutputId: %1 */").arg(id));
        }
        copy_ref->setEnabled(!id.isEmpty());
        reference_->setToolTip(reference_->text());
    });
    top->addWidget(output_page);
    upper.setWidget(top);
    camera_image_ = new ImagePanel(top);
    camera_image_->setObjectName("resourceImage");
    top->addWidget(camera_image_);
    connect(image_tabs_, &QTabBar::currentChanged, this, &WorkspaceResults::view_changed);
    connect(source_, &QComboBox::currentIndexChanged, this, [this](int index) {
        if (!workflow_ || index < 0) { return; }
        if (index == 0) { chosen_.erase(*workflow_); }
        else { chosen_.insert_or_assign(*workflow_, std::pair{ports_[index - 1], source_->itemText(index)}); }
        chosen_call_.reset();
        emit view_changed();
    });
    connect(call_, &QComboBox::currentIndexChanged, this, [this](int index) {
        if (index >= 0 && static_cast<std::size_t>(index) < calls_.size()) {
            chosen_call_ = calls_[index];
            emit view_changed();
        }
    });
    auto* bottom = new QWidget(&lower);
    bottom->setObjectName("workspaceResultsSurface");
    auto* bottom_layout = new QVBoxLayout(bottom);
    bottom_layout->setContentsMargins(0, 0, 0, 0);
    bottom_layout->setSpacing(1);
    context_ = new QLabel(bottom);
    context_->setTextFormat(Qt::PlainText);
    context_->setObjectName(QStringLiteral("resultContext"));
    context_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    bottom_layout->addWidget(context_);
    auto* pages = pages_ = new QStackedWidget(bottom);
    auto* current_page = new QWidget(pages);
    auto* current_layout = new QVBoxLayout(current_page);
    current_layout->setContentsMargins(0, 0, 0, 0);
    current_ = text_page(current_page);
    current_->setObjectName(QStringLiteral("currentDetectionResult"));
    auto* current_header = new QHBoxLayout;
    current_header->setContentsMargins(2, 0, 6, 0);
    current_header->addWidget(current_, 1);
    current_layout->addLayout(current_header);
    blob_controls_ = new QWidget(current_page);
    auto* blob_layout = new QVBoxLayout(blob_controls_);
    blob_layout->setContentsMargins(0, 0, 0, 0);
    auto* fields = blob_fields_ = new QToolButton(current_page);
    fields->setObjectName("blobColumnPicker");
    fields->setText(tr("显示列"));
    fields->setPopupMode(QToolButton::InstantPopup);
    auto* menu = new QMenu(fields);
    fields->setMenu(menu);
    current_header->addWidget(fields);
    fields->hide();
    auto* table = new QTableView(blob_controls_);
    table->setObjectName("blobResults");
    table->setAccessibleName(tr("所选调用的 Blob 结果"));
    blob_model_ = new BlobResultModel(table);
    auto* sorted = new QSortFilterProxyModel(table);
    sorted->setSortRole(Qt::UserRole);
    sorted->setSourceModel(blob_model_);
    table->setModel(sorted);
    table->setSelectionBehavior(QAbstractItemView::SelectRows);
    table->setSelectionMode(QAbstractItemView::SingleSelection);
    table->setSortingEnabled(true);
    table->sortByColumn(-1, Qt::AscendingOrder);
    table->verticalHeader()->hide();
    table->setAlternatingRowColors(true);
    table->horizontalHeader()->setDefaultSectionSize(90);
    for (int i = 0; i < sorted->columnCount(); ++i) {
        auto* action = menu->addAction(sorted->headerData(i, Qt::Horizontal).toString());
        action->setCheckable(true);
        action->setChecked(i < 9);
        table->setColumnHidden(i, i >= 9);
        connect(action, &QAction::toggled, table, [table, i](bool on) { table->setColumnHidden(i, !on); });
    }
    connect(table->selectionModel(), &QItemSelectionModel::currentRowChanged, table, [this, sorted, &image](const QModelIndex& index) {
        image.select_blob(blob_model_->identity(), sorted->mapToSource(index).row());
    });
    connect(blob_model_, &QAbstractItemModel::modelReset, &image, [&image] { image.select_blob({}, -1); });
    blob_layout->addWidget(table, 1);
    current_layout->addWidget(blob_controls_, 1);
    blob_controls_->hide();
    condition_table_ = new QTableView(output_page);
    condition_table_->setObjectName("conditionResults");
    connect(&history_, &ModuleHistoryPanel::condition_requested, this, &WorkspaceResults::condition_requested);
    condition_table_->setAccessibleName(tr("所选调用的逐项条件结果"));
    condition_table_->setToolTip(tr("双击或按 Enter 定位当前配置中的条件"));
    condition_table_->setSelectionBehavior(QAbstractItemView::SelectRows);
    condition_table_->setSelectionMode(QAbstractItemView::SingleSelection);
    condition_table_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    condition_table_->setWordWrap(false);
    condition_table_->verticalHeader()->hide();
    condition_table_->verticalHeader()->setDefaultSectionSize(27);
    condition_model_ = new ConditionResultModel(condition_table_);
    auto* condition_sort = new QSortFilterProxyModel(condition_table_);
    condition_sort->setSortRole(Qt::UserRole);
    condition_sort->setSourceModel(condition_model_);
    condition_table_->setModel(condition_sort);
    condition_table_->setSortingEnabled(true);
    condition_table_->sortByColumn(-1, Qt::AscendingOrder);
    constexpr int widths[] = {72, 87, 55, 74, 65, 65, 85};
    for (int col = 0; col < 7; ++col) { condition_table_->setColumnWidth(col, widths[col]); }
    condition_table_->horizontalHeader()->setStretchLastSection(true);
    connect(condition_table_, &QTableView::activated, this, [this, condition_sort](const QModelIndex& index) {
        const auto id = condition_model_->condition_id(condition_sort->mapToSource(index).row());
        if (!id.isEmpty() && condition_model_->result()) {
            const auto& result = condition_model_->result()->data().identity;
            emit condition_requested(result.run.workflow, result.invocation.node, id);
        }
    });
    output_layout->insertWidget(output_layout->count() - 1, condition_table_, 1);
    condition_table_->hide();
    formatting_text_ = new FormattingTextView(output_page);
    formatting_text_->setObjectName("formattingRunText");
    output_layout->insertWidget(output_layout->count() - 1, formatting_text_, 1);
    formatting_text_->hide();
    formatting_details_ = new QPlainTextEdit(output_page);
    formatting_details_->setObjectName("formattingRunDetails");
    formatting_details_->setAccessibleName(tr("此调用的配置与输入来源"));
    formatting_details_->setReadOnly(true);
    formatting_details_->setMaximumHeight(formatting_details_->fontMetrics().lineSpacing() * 5 + 12);
    output_layout->insertWidget(output_layout->count() - 1, formatting_details_);
    formatting_details_->hide();
    pages->addWidget(current_page);
    pages->addWidget(&history);
    auto* help_scroll = new QScrollArea(pages);
    help_scroll->setObjectName("moduleHelpScroll");
    help_scroll->setFrameShape(QFrame::NoFrame);
    help_scroll->setWidgetResizable(true);
    help_ = text_page(help_scroll);
    help_->setObjectName(QStringLiteral("moduleHelp"));
    help_->setContentsMargins(14, 6, 14, 6);
    help_scroll->setWidget(help_);
    pages->addWidget(help_scroll);
    auto* resource = new QWidget(pages);
    auto* resource_layout = new QVBoxLayout(resource);
    resource_layout->setContentsMargins(0, 0, 0, 0);
    auto* row = new QHBoxLayout;
    resource_status_ = new QLabel(resource);
    resource_status_->setObjectName("resourceResultStatus");
    resource_status_->setTextFormat(Qt::PlainText);
    resource_status_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    row->addWidget(resource_status_, 1);
    resource_page_ = new QSpinBox(resource);
    resource_page_->setObjectName("queuePage");
    resource_page_->setRange(1, 1);
    resource_page_->setPrefix(tr("第 "));
    resource_page_->setSuffix(tr(" 页"));
    row->addWidget(resource_page_);
    connect(resource_page_, &QSpinBox::valueChanged, this, [this] {
        // A previous page's asynchronous read may still be in flight.
        ++resource_generation_;
        resource_reading_ = false;
        resource_timer_->stop();
        missing_queue_message_.clear();
        resource_table_->clear();
        resource_status_->setText(tr("正在读取队列…"));
        emit view_changed();
    });
    camera_form_ = new CameraCommonForm(resource);
    camera_form_->report = [this](const QString& message) {
        camera_error_ = message;
        resource_status_->setText(message);
        resource_status_->setToolTip(message);
    };
    connect(camera_form_->selector, &QComboBox::activated, this, [this](int index) {
        if (const auto id = camera_form_->camera_at(index)) { set_resource(controller_, *id); }
    });
    resource_layout->addLayout(row);
    resource_layout->addWidget(camera_form_, 1);
    resource_table_ = new QTreeWidget(resource);
    resource_table_->setObjectName("resourceResultTable");
    resource_table_->setRootIsDecorated(false);
    resource_table_->setAlternatingRowColors(true);
    resource_layout->addWidget(resource_table_, 1);
    resource_history_ = new QTreeWidget(pages);
    resource_history_->setObjectName("resourceHistoryTable");
    resource_history_->setRootIsDecorated(false);
    resource_history_->setAlternatingRowColors(true);
    for (auto* resource_view : {resource_table_, resource_history_}) {
        connect(resource_view, &QTreeWidget::itemSelectionChanged, this, &WorkspaceResults::show_queue_selection);
    }
    pages->addWidget(resource);
    pages->addWidget(resource_history_);
    resource_timer_ = new QTimer(this);
    resource_timer_->setInterval(500);
    resource_timer_->setSingleShot(true);
    connect(resource_timer_, &QTimer::timeout, this, &WorkspaceResults::view_changed);
    bottom_layout->addWidget(pages, 1);
    lower.setWidget(bottom);
    lower_ = &lower;
    records_menu_ = new QMenu(&lower);
    records_menu_->setObjectName("resultContextMenu");
    style_context_menu(*records_menu_);
    records_menu_->setToolTipsVisible(true);
    records_menu_->addAction(tr("清空"), this, &WorkspaceResults::clear_records)->setObjectName("clearResultRecords");
    auto* save = records_menu_->addAction(tr("保存…"), this, [this] {
        auto* dialog = new QFileDialog(lower_, tr("保存保留的运行结果和队列观察摘要"), QString{}, tr("CSV 摘要 (*.csv)"));
        dialog->setAttribute(Qt::WA_DeleteOnClose);
        dialog->setAcceptMode(QFileDialog::AcceptSave);
        dialog->setDefaultSuffix("csv");
        connect(dialog, &QFileDialog::fileSelected, this, [this, generation = resource_generation_](const QString& path) {
            if (generation == resource_generation_) { history_.save_records(path, queue_history_); }
        });
        dialog->open();
    });
    save->setObjectName("saveResultRecords");
    save->setToolTip(tr("将保留的运行结果和队列观察记录保存为 CSV 摘要，不包含原图。"));
    auto* separator = records_menu_->addSeparator();
    auto* follow = records_menu_->addAction(tr("跟随最新"));
    follow->setObjectName("followLatestResult");
    follow->setCheckable(true);
    connect(follow, &QAction::triggered, &history_, &ModuleHistoryPanel::set_following);
    auto* details = records_menu_->addAction(tr("显示详情"));
    details->setObjectName("showResultDetails");
    details->setCheckable(true);
    connect(details, &QAction::toggled, &history_, &ModuleHistoryPanel::set_details_visible);
    connect(details, &QAction::toggled, this, [this] { emit view_changed(); });
    connect(records_menu_, &QMenu::aboutToShow, this, [this, follow, details, separator] {
        for (auto* action : records_menu_->actions()) { action->setEnabled(true); }
        const bool module = source_node_ && pages_->currentIndex() == HistoryPage
            && std::holds_alternative<std::monostate>(resource_);
        separator->setVisible(module);
        follow->setVisible(module);
        follow->setChecked(history_.following_latest());
        const auto current = history_.selected_run();
        const auto retained = history_.retained_runs();
        follow->setEnabled(!history_.following_latest() || (current &&
            std::ranges::find(retained, current->identity(), &RunHandle::identity) != retained.end()));
        details->setVisible(module);
        const QSignalBlocker sync(details);
        details->setChecked(history_.details_visible());
    });
    connect(pages_, &QStackedWidget::currentChanged, this, &WorkspaceResults::invalidate_records_menu);
    qApp->installEventFilter(this);
    connect(result_tabs_, &QTabBar::currentChanged, this, &WorkspaceResults::view_changed);
}

void WorkspaceResults::show_output_menu(const QPoint& point, bool keyboard)
{
    const auto* row = keyboard ? outputs_->currentItem() : outputs_->itemAt(point);
    const auto path = output_path(row);
    if (path.isEmpty()) { return; }
    const QPersistentModelIndex field(outputs_->indexFromItem(row));
    auto* menu = new QMenu(outputs_);
    menu->setObjectName("outputContextMenu");
    menu->setAttribute(Qt::WA_DeleteOnClose);
    style_context_menu(*menu);
    auto* copy = menu->addAction(tr("复制字段路径"), this, [this, field, path] {
        if (outputs_->isVisible() && field.isValid() && output_path(outputs_->itemFromIndex(field)) == path) {
            QApplication::clipboard()->setText(path);
        }
    });
    copy->setObjectName("copyOutputPathHere");
    if (camera_variable_menu_->menuAction()->isVisible()) { menu->addMenu(camera_variable_menu_); }
    connect(outputs_->model(), &QAbstractItemModel::modelAboutToBeReset, menu, &QMenu::close);
    menu->popup(outputs_->viewport()->mapToGlobal(keyboard ? outputs_->visualItemRect(row).center() : point));
}

void WorkspaceResults::invalidate_records_menu()
{
    if (!records_menu_->isVisible()) { return; }
    for (auto* action : records_menu_->actions()) { action->setEnabled(false); }
    records_menu_->close();
}

bool WorkspaceResults::eventFilter(QObject* watched, QEvent* event)
{
    // The window also binds Ctrl+C to copying nodes. Claim the shortcut before
    // Qt resolves window actions, only while the tree itself has focus.
    if (watched == outputs_ && (event->type() == QEvent::ShortcutOverride || event->type() == QEvent::KeyPress)
        && outputs_->hasFocus() && static_cast<QKeyEvent*>(event)->matches(QKeySequence::Copy)) {
        event->accept();
        if (event->type() == QEvent::KeyPress) {
            const auto path = output_path(outputs_->currentItem());
            if (!path.isEmpty()) { QApplication::clipboard()->setText(path); }
        }
        return true;
    }
    if (event->type() == QEvent::MouseButtonPress || event->type() == QEvent::MouseButtonRelease
        || event->type() == QEvent::MouseButtonDblClick) {
        if (static_cast<QMouseEvent*>(event)->button() != Qt::RightButton) { return false; }
        // A right press must not change the expression, pin an old run or switch queue messages.
        auto* tree = qobject_cast<QTreeWidget*>(watched->parent());
        return tree && watched == tree->viewport() && (tree == outputs_ || history_.isAncestorOf(tree)
            || tree == resource_history_ || tree == resource_table_);
    }
    if (event->type() != QEvent::ContextMenu) { return false; }
    auto* widget = qobject_cast<QWidget*>(watched);
    const auto* menu = static_cast<QContextMenuEvent*>(event);
    if (widget == outputs_->viewport() || widget == outputs_) {
        show_output_menu(outputs_->viewport()->mapFromGlobal(menu->globalPos()), menu->reason() == QContextMenuEvent::Keyboard);
        return true;
    }
    if (!widget || widget->window() != lower_->window() || (widget != lower_ && !lower_->isAncestorOf(widget))
        || pages_->currentIndex() == HelpPage) { return false; }
    for (auto* parent = widget; parent && parent != lower_; parent = parent->parentWidget()) {
        if (qobject_cast<QLineEdit*>(parent) || qobject_cast<QAbstractSpinBox*>(parent)
            || qobject_cast<QTextEdit*>(parent) || qobject_cast<QPlainTextEdit*>(parent)
            || qobject_cast<QComboBox*>(parent) || parent->contextMenuPolicy() != Qt::DefaultContextMenu) {
            return false;
        }
    }
    records_menu_->popup(menu->reason() == QContextMenuEvent::Keyboard
        ? widget->mapToGlobal(widget->rect().center()) : menu->globalPos());
    return true;
}

void WorkspaceResults::set_flow_inspection(bool enabled)
{
    inspect_flow_ = enabled;
    image_tabs_->setCurrentIndex(ImageTabView);
    emit view_changed();
}

void WorkspaceResults::clear_records()
{
    invalidate_records_menu();
    ++resource_generation_;
    resource_reading_ = false;
    resource_timer_->stop();
    missing_history_message_.clear();
    resource_history_->clear();
    queue_history_.clear();
    camera_image_->clear_frame();
    camera_frame_.reset();
    history_.clear_records();
    emit view_changed();
}

void WorkspaceResults::show_pages(bool flow, QString current_label)
{
    const bool resource = !std::holds_alternative<std::monostate>(resource_);
    const bool camera = std::holds_alternative<ResourceId>(resource_);
    const bool queue = std::holds_alternative<QueueId>(resource_);
    const auto output_label = queue ? tr("消息详情") : tr("模块结果");
    if (image_tabs_->tabText(OutputTab) != output_label) {
        image_tabs_->setTabText(OutputTab, output_label);
        outputs_->setColumnHidden(2, queue);
        outputs_->headerItem()->setText(1, queue ? tr("消息值") : tr("当前值"));
        outputs_->setAccessibleName(queue ? tr("所选队列消息") : tr("模块输出数据"));
        output_reference_->setVisible(!queue);
    }
    const auto image_label = camera ? tr("全局图像") : flow ? tr("流程图像") : tr("图像");
    if (image_tabs_->tabText(ImageTabView) != image_label) { image_tabs_->setTabText(ImageTabView, image_label); }
    top_->setCurrentIndex(image_tabs_->currentIndex() == OutputTab ? Outputs : resource ? ResourceImage : flow ? FlowImage : ModuleImage);
    const QSignalBlocker guard(result_tabs_);
    if (current_label.isEmpty()) {
        if (result_tabs_->count() == 3) { result_tabs_->removeTab(0); }
    } else if (result_tabs_->count() == 2 || result_tabs_->tabText(0) != current_label) {
        if (result_tabs_->count() == 2) { result_tabs_->insertTab(0, current_label); }
        else { result_tabs_->setTabText(0, current_label); }
        result_tabs_->setCurrentIndex(0);
    }
    const int page = result_tabs_->currentIndex() + (current_label.isEmpty() ? 1 : 0);
    pages_->setCurrentIndex(!resource || page == HelpPage ? page : page == HistoryPage ? ResourceHistory : ResourcePage);
}

void WorkspaceResults::reset_document()
{
    invalidate_records_menu();
    source_node_.reset();
    ++resource_generation_;
    resource_ = {};
    controller_.clear();
    resource_timer_->stop();
    resource_table_->clear();
    resource_history_->clear();
    queue_history_.clear();
    queue_last_seen_.clear();
    queue_session_.reset();
    camera_frame_.reset();
    camera_image_->clear_frame();
    rendered_flow_.reset();
    inspect_flow_ = false;
    formatting_text_->set_text({});
    formatting_details_->clear();
    formatting_call_.reset();
    blob_model_->set_result({});
    condition_model_->set_result({}, nullptr);
    if (comparison_) { comparison_->reset_document(); }
    const QSignalBlocker block(compare_mode_);
    compare_mode_->setChecked(false);
    if (comparison_) { comparison_->hide(); }
    if (flow_image_) { flow_image_->show(); }
    source_->show();
    if (output_detail_) { output_detail_->close(); }
    chosen_.clear();
    workflow_.reset();
    source_generation_.reset();
    source_snapshot_.reset();
    calls_run_.reset();
    chosen_call_.reset();
    rendered_image_.reset();
    if (flow_image_) { flow_image_->clear_frame(); }
    output_run_.reset();
    output_call_.reset();
    rendered_outputs_.reset();
    rendered_source_.reset();
    outputs_->clear();
}

void WorkspaceResults::update(const Solution& draft, const Workflow* draft_flow, const Node* draft_node,
    const ToolRegistry& registry, std::uint64_t edit_generation, const QString& context, bool editable)
{
    if (controller_ && !std::holds_alternative<std::monostate>(resource_)) {
        update_resource(draft, edit_generation, editable);
        return;
    }
    const auto run = history_.selected_run();
    context_->setText(history_.following_latest() ? context : tr("历史已锁定 · %1").arg(context));
    context_->setToolTip(context);
    context_->setVisible(history_.details_visible() && !context_->text().isEmpty());
    const auto* flow = run ? find_workflow(run->request().snapshot().solution(), run->identity().workflow) : draft_flow;
    const auto* node = draft_node && flow ? find_node(*flow, draft_node->id) : nullptr;
    const auto* tool_config = node ? std::get_if<ToolConfiguration>(&node->configuration) : nullptr;
    const auto* tool = tool_config ? (run ? run->request().snapshot().find_tool(*node)
                                         : registry.find_descriptor(tool_config->type)) : nullptr;
    const bool image_source = is_image_source(node);
    const bool image_output = is_image_output(node);
    const bool threshold = is_image_threshold(node);
    const bool blob = is_blob_analysis(node);
    const bool condition = is_condition_detection(node);
    const bool formatting = is_formatting(node);
    const bool branch = is_integer_branch(node) || is_condition_branch(node);
    const bool send = is_send_data(node);
    const bool has_current = tool_config && !image_source && !image_output && !condition && !formatting && !branch;
    show_pages(inspect_flow_, has_current ? tr("当前结果") : QString{});
    if (pages_->currentIndex() == CurrentPage) { current_->setText(history_.current_result()); }
    std::optional<NodeResult> detail_result;
    const auto call = history_.selected_invocation();
    if ((blob || condition || formatting || send) && run && call && call->node == node->id) {
        const auto found = run->lookup(*call);
        if (const auto* record = std::get_if<std::optional<NodeResult>>(&found)) { detail_result = *record; }
    }
    blob_model_->set_result(blob ? detail_result : std::nullopt);
    condition_model_->set_result(condition ? detail_result : std::nullopt, run ? &*run : nullptr);
    if (condition) {
        const auto row_height = condition_table_->verticalHeader()->defaultSectionSize();
        const auto content_height = condition_table_->horizontalHeader()->sizeHint().height()
            + std::clamp(condition_model_->rowCount(), 1, 6) * row_height + 2 * condition_table_->frameWidth();
        condition_table_->setMaximumHeight(content_height);
    }
    blob_controls_->setVisible(blob);
    blob_fields_->setVisible(blob);
    branch_detail_->setVisible(branch);
    if (branch) { branch_detail_->setText(history_.current_result()); }
    condition_table_->setVisible(condition);
    formatting_text_->setVisible(formatting);
    const auto raw = formatting && detail_result ? formatting_output(*detail_result) : std::nullopt;
    const auto format_id = raw ? std::optional{detail_result->data().identity} : std::nullopt;
    if (format_id != formatting_call_) {
        formatting_call_ = format_id;
        formatting_text_->set_text(raw);
        QStringList details;
        if (format_id) {
            const auto inspected = run->inspect();
            if (const auto* progress = std::get_if<RunProgress>(&inspected)) {
                const auto invocation = std::ranges::find(progress->nodes, call, &RunNodeProgress::invocation);
                if (invocation != progress->nodes.end()) {
                    details.append(formatting_snapshot_text(*node, invocation->bindings));
                    for (const auto& binding : invocation->bindings) {
                        const auto* input = std::get_if<InputId>(&binding.target);
                        if (!input) { continue; }
                        for (const auto& source : binding.sources) {
                            auto label = run_source_label(source, flow);
                            if (source.accepted_absence == MissingReason::NotSelected) { label += tr("（本轮分支未选中）"); }
                            details.append(tr("%1 · %2").arg(QString::fromUtf8(input->text()), label));
                        }
                    }
                }
            }
            if (details.isEmpty()) { details.append(formatting_snapshot_text(*node)); }
        }
        formatting_details_->setPlainText(details.join(u'\n'));
    }
    formatting_details_->setVisible(format_id.has_value());
    if (send && detail_result) { current_->setText(send_result_text(*detail_result)); }
    if (blob) { current_->setText(blob_model_->summary()); }
    std::optional<ToolDescriptor> projected;
    if (!run && tool && tool->specialize) { projected = specialize_tool(*tool, *node); tool = &*projected; }
    const auto target = node ? std::optional{NodeTarget{flow->id,node->id}} : std::nullopt;
    if (target != source_node_) { invalidate_records_menu(); }
    source_node_ = target;
    source_page_ = image_source || image_output || threshold || blob || condition;
    condition_outputs_ = condition;
    output_origin_->setVisible(history_.details_visible());
    if (pages_->currentIndex() == HelpPage) {
        QString text;
        if (blob) {
            text = tr("功能　提取图像中的连通区域，测量每个 Blob 的面积、周长和质心。\n操作\n"
                      "1. 订阅输入图像。\n2. 设置检测区和屏蔽区。\n3. 设置二值化、筛选和排序参数。\n4. 运行后选择结果行，在图像中定位目标。");
        } else if (image_source) {
            text = tr("功能　从本地文件、相机或 SDK 获取输入图像。\n操作\n"
                      "1. 双击模块并选择图像来源。\n2. 添加本地图像或配置采集参数。\n3. 执行流程，在历史结果中复核图像尺寸。");
        } else if (image_output) {
            text = tr("功能　将检测图形与文字绘制到输出图像。\n操作\n"
                      "1. 订阅底图。\n2. 选择渲染来源并设置样式。\n3. 执行流程，在模块结果中查看输出图像和文件路径。");
        } else if (threshold) {
            text = tr("功能　按灰度阈值分离目标和背景。\n操作\n"
                      "1. 订阅输入图像。\n2. 设置检测区、二值化模式和阈值。\n3. 执行流程，查看二值图和掩膜。");
        } else if (condition) {
            text = tr("功能　逐项检查实测值是否满足设定条件。\n操作\n"
                      "1. 订阅待判定的数据。\n2. 设置各项范围和判定方式。\n3. 运行后在模块结果中双击条件，定位对应配置。");
        } else if (formatting) {
            text = tr("功能　将输入数据按指定格式组合成文本。\n操作\n"
                      "1. 配置数据来源。\n2. 设置格式规则。\n3. 执行流程，在模块结果中核对文本。");
        } else if (branch) {
            text = tr("功能　根据整数输入选择执行分支。\n操作\n"
                      "1. 设置整数来源和模式。\n2. 配置分支规则及后续模块。\n3. 查看历史结果中实际命中的分支。");
        } else if (send) {
            text = tr("功能　向指定通信设备发送消息。\n操作\n"
                      "1. 选择发送目标。\n2. 设置消息内容并核对数据来源。\n3. 执行后查看发送回执。");
        } else if (!node) {
            text = tr("功能　查看流程图像及输出数据。\n操作\n"
                      "1. 在流程设置中配置输出和显示来源。\n2. 执行流程。\n3. 切换流程图像与模块结果进行复核。");
        } else {
            text = tr("功能　%1\n操作\n1. 双击模块，配置输入与输出。\n2. 执行流程并查看历史结果。")
                .arg(tool ? toolbox_entry(tool->id.text(), QString::fromStdString(tool->display_name)).name
                     : tool_config ? tr("缺少该工具的描述。") : tr("通过公开接口组合执行多个模块。"));
        }
        if (help_->text() != text) { help_->setText(text); }
    }
    const bool comparing = top_->currentIndex() == FlowImage && compare_mode_->isChecked() && comparison_;
    if (comparing) { comparison_->update_run(flow,registry,run,history_.selected_scope()); }
    else if (comparison_) { comparison_->suspend(); }
    if (top_->currentIndex() == FlowImage && !comparing) {
        const auto& layout = run && !history_.following_latest() ? run->request().snapshot().solution() : draft;
        update_flow_image(flow, registry, run, edit_generation, layout, condition || formatting ? call : std::nullopt);
        const auto same_scope = call && rendered_image_ && run && rendered_image_->run == run->identity()
            && rendered_image_->invocation.scope == call->scope;
        flow_image_->set_text_result(same_scope && (condition || formatting) ? detail_result : std::nullopt, layout,
            same_scope ? display_value_reader(*run, *call) : DisplayValueReader{});
    }
    else if (rendered_image_) { flow_image_->clear_frame(true); rendered_image_.reset(); }
    if (image_tabs_->currentIndex() == OutputTab) {
        if (!node && flow) {
            const auto& layout = run && !history_.following_latest() ? run->request().snapshot().solution() : draft;
            show_flow_outputs(flow, run, layout, registry, edit_generation);
        }
        else {
            rendered_flow_.reset();
            update_outputs(node, tool, run, history_.selection_message(), draft, edit_generation, editable && history_.following_latest());
        }
    }
    else if (output_run_) { output_run_.reset(); rendered_outputs_.reset(); rendered_flow_.reset(); outputs_->clear(); }
}

void WorkspaceResults::set_camera_tuning(CameraTuning* tuning)
{
    if (camera_form_->tuning) disconnect(camera_form_->tuning, nullptr, this, nullptr);
    camera_form_->tuning = tuning;
    connect(tuning, &CameraTuning::started, this, [this](ResourceId id) {
        if (resource_ != ResourceSubject{id}) return;
        ++resource_generation_;
        resource_reading_ = false;
        resource_timer_->stop();
        camera_error_.clear();
        camera_form_->render();
    });
    connect(tuning, &CameraTuning::finished, this, [this](ResourceId id, const QString& message) {
        if (resource_ != ResourceSubject{id}) return;
        camera_error_ = message;
        ++resource_generation_;
        resource_reading_ = false;
        resource_timer_->stop();
        emit view_changed();
    });
}

void WorkspaceResults::set_resource(RunController* controller, ResourceSubject subject)
{
    if (std::holds_alternative<ResourceId>(subject)) {
        const QSignalBlocker block(result_tabs_);
        result_tabs_->setCurrentIndex(0);
    } else if (resource_ == subject && controller_ == controller) { return; }
    invalidate_records_menu();
    controller_ = controller;
    resource_ = std::move(subject);
    ++resource_generation_;
    resource_timer_->stop();
    resource_reading_ = false;
    queue_name_.clear();
    missing_queue_message_.clear();
    missing_history_message_.clear();
    resource_table_->clear();
    resource_history_->clear();
    resource_status_->clear();
    camera_error_.clear();
    camera_form_->clear_device();
    camera_frame_.reset();
    camera_image_->clear_frame();
    output_run_.reset();
    rendered_flow_.reset();
    rendered_outputs_.reset();
    rendered_source_.reset();
    source_node_.reset();
    outputs_->clear();
    camera_variable_menu_->menuAction()->setVisible(false);
    const QSignalBlocker block(resource_page_);
    resource_page_->setValue(1);
    emit view_changed();
}

namespace {
struct ResourceRows {
    QString status;
    QStringList columns;
    std::vector<QStringList> rows;
    int pages{1};
    std::vector<ModuleHistoryPanel::QueueObservation> messages;
    std::shared_ptr<infrastructure::CameraDebugSession> camera{};
    std::optional<infrastructure::CameraCapabilities> features;
    std::optional<ResourceDefinition> definition;
};

void fill_table(QTreeWidget& table, const QStringList& columns, const std::vector<QStringList>& rows)
{
    table.setColumnCount(static_cast<int>(columns.size()));
    table.setHeaderLabels(columns);
    for (int i = 0; i < static_cast<int>(rows.size()); ++i) {
        auto* item = i < table.topLevelItemCount() ? table.topLevelItem(i) : new QTreeWidgetItem(&table);
        for (int j = 0; j < columns.size(); ++j) {
            const auto text = rows[i].value(j);
            if (item->text(j) != text) { item->setText(j, text); item->setToolTip(j, text); }
        }
    }
    while (table.topLevelItemCount() > static_cast<int>(rows.size())) {
        delete table.takeTopLevelItem(table.topLevelItemCount() - 1);
    }
}

// Resource and session changes clear both tables. Within one queue the sequence
// stays with a message even when older messages are consumed or new ones arrive.
void fill_queue_table(QTreeWidget& table, const QStringList& columns, const std::vector<QStringList>& rows,
    QString& missing_message)
{
    const QSignalBlocker guard(&table);
    const auto* item = table.selectedItems().value(0);
    const auto selected = item ? item->text(0) : QString{};
    fill_table(table, columns, rows);
    if (!selected.isEmpty()) {
        auto* match = table.findItems(selected, Qt::MatchExactly, 0).value(0);
        if (!match) {
            missing_message = selected;
            table.clearSelection();
            table.setCurrentItem(nullptr);
        } else if (match != table.currentItem() || !match->isSelected()) {
            table.setCurrentItem(match);
        }
    }
    auto* header = table.header();
    header->setSectionResizeMode(QHeaderView::Interactive);
    header->setStretchLastSection(true);
    header->setSectionResizeMode(0, QHeaderView::ResizeToContents);
    header->setSectionResizeMode(2, QHeaderView::ResizeToContents);
}

ResourceRows camera_rows(const ResourceDefinition& definition, const std::shared_ptr<infrastructure::SolutionDevices>& devices)
{
    using namespace infrastructure;
    ResourceRows result;
    result.definition = definition;
    result.status = QObject::tr("未连接");
    if (!devices) { return result; }
    auto debug = devices->camera_debug(definition);
    auto* access = std::get_if<std::shared_ptr<CameraDebugSession>>(&debug);
    if (!access) { return result; }
    result.camera = *access;
    auto values = result.camera->refresh_features();
    if (const auto* failure = std::get_if<Diagnostic>(&values)) {
        result.status = run_diagnostic_text(*failure);
        result.camera.reset();
    } else {
        result.features = std::get<CameraCapabilities>(std::move(values));
        result.status = result.features->role == CameraAccessRole::MulticastMonitor
            ? QObject::tr("组播监听，只读") : QObject::tr("已连接");
    }
    return result;
}
} // namespace

void WorkspaceResults::show_queue_selection()
{
    if (!std::holds_alternative<QueueId>(resource_)) { return; }
    const bool history = pages_->currentIndex() == ResourceHistory;
    auto* table = history ? resource_history_ : resource_table_;
    auto& missing = history ? missing_history_message_ : missing_queue_message_;
    const auto* selected = table->selectedItems().value(0);
    const auto source = queue_name_ + (history ? tr(" · 历史观察") : tr(" · 当前待取"));
    if (!selected || pages_->currentIndex() == HelpPage) {
        outputs_->clear();
        if (pages_->currentIndex() == HelpPage) {
            output_origin_->setText(tr("请在「数据队列」或「历史结果」中选择消息"));
        } else if (!missing.isEmpty()) {
            const auto reason = history ? tr("消息 %1 已移出最近 500 条记录")
                : resource_page_->value() == 1 ? tr("消息 %1 已移出队列") : tr("消息 %1 已移出当前页");
            output_origin_->setText(source + tr(" · ") + reason.arg(missing));
        } else {
            output_origin_->setText(source + (table->topLevelItemCount() ? tr(" · 请在下方选择消息") : tr(" · 暂无消息")));
        }
    } else {
        missing.clear();
        output_origin_->setText(source + tr(" · 消息 %1").arg(selected->text(0)));
        std::vector<QStringList> rows;
        for (int column = 0; column < table->columnCount(); ++column) {
            rows.push_back({table->headerItem()->text(column), selected->text(column)});
        }
        fill_table(*outputs_, {tr("结果名称"), tr("消息值"), tr("变量管理")}, rows);
    }
    outputs_->setToolTip(output_origin_->text());
}

void WorkspaceResults::update_resource(const Solution& draft, std::uint64_t edit_generation, bool editable)
{
    const auto* camera = std::get_if<ResourceId>(&resource_);
    show_pages(false, camera ? tr("常用参数") : tr("数据队列"));
    camera_form_->setVisible(camera != nullptr);
    resource_table_->setVisible(!camera);
    if (camera) {
        camera_form_->select(draft, *camera);
        camera_form_->setToolTip(editable ? QString{} : tr("方案只读"));
        if (camera_form_->editable != editable) {
            camera_form_->editable = editable;
            camera_form_->render();
        }
        if (camera_edit_generation_ != edit_generation) {
            camera_edit_generation_ = edit_generation;
            ++resource_generation_;
            resource_reading_ = false;
            resource_timer_->stop();
            const auto it = std::ranges::find(draft.resources, *camera, &ResourceDefinition::id);
            if (it == draft.resources.end() || !camera_form_->definition || it->location != camera_form_->definition->location)
                camera_form_->clear_device();
        }
    }
    resource_page_->setVisible(!camera && resource_page_->maximum() > 1);
    context_->setVisible(!camera && pages_->currentIndex() == ResourceHistory);
    if (!camera) {
        const auto queue = std::ranges::find(draft.queues, std::get<QueueId>(resource_), &DataQueueDefinition::id);
        queue_name_ = queue == draft.queues.end() ? tr("数据队列") : QString::fromStdString(queue->name);
        show_queue_selection();
        context_->setText(tr("最近 500 条观察记录，刷新间隔内已取走的消息可能漏记。"));
        context_->setToolTip(context_->text());
    }
    output_origin_->setVisible(!camera || history_.details_visible());
    condition_table_->hide();
    branch_detail_->hide();
    formatting_text_->hide();
    formatting_details_->hide();
    help_->setText(camera ? tr("功能　获取全局相机的图像，检查当前采集参数。\n操作\n"
        "1. 在相机管理中检查连接和采集权限。\n2. 设置曝光、增益及触发源。\n3. 运行后核对生效值与采集记录。")
        : tr("功能　查看流程间传递的待取数据，浏览时保留队列内容。\n操作\n"
             "1. 在方案资源中配置队列类型和容量。\n2. 运行发送流程。\n3. 按消息序号复核记录，跨队列按关联键核对工件。\n"
             "历史结果保留最近 500 条已观察到的消息。"));
    // A device poll can still be in flight when the current run times out.
    // Its parameter refresh must not delay invalidating the run's old pixels.
    const bool defer_poll = resource_reading_ || resource_timer_->isActive() ||
        (camera && camera_form_->tuning && camera_form_->tuning->busy(*camera));
    if (defer_poll && !camera) return;
    const auto generation = resource_generation_;
    const auto document = controller_->document_generation();
    const auto finish = [this, generation, document](Result<ResourceRows> outcome) {
        if (generation != resource_generation_) { return; }
        resource_reading_ = false;
        if (!controller_ || document != controller_->document_generation()) { return; }
        resource_timer_->start();
        if (const auto* issue = std::get_if<Diagnostic>(&outcome)) {
            resource_status_->setText(run_diagnostic_text(*issue));
            camera_form_->clear_device();
            resource_table_->clear();
            show_queue_selection();
            return;
        }
        auto& data = std::get<ResourceRows>(outcome);
        const QSignalBlocker guard(resource_page_);
        resource_page_->setMaximum(data.pages);
        resource_page_->setVisible(std::holds_alternative<QueueId>(resource_) && data.pages > 1);
        resource_status_->setText(data.status);
        resource_status_->setToolTip(data.status);
        if (const auto* queue = std::get_if<QueueId>(&resource_)) {
            fill_queue_table(*resource_table_, data.columns, data.rows, missing_queue_message_);
            resource_table_->header()->setSectionResizeMode(3, QHeaderView::ResizeToContents);
            auto& previous = queue_history_[*queue];
            auto& seen = queue_last_seen_[*queue];
            if (!data.messages.empty()) {
                seen = data.messages.back().sequence;
                previous.insert(previous.begin(), std::make_move_iterator(data.messages.rbegin()), std::make_move_iterator(data.messages.rend()));
                if (previous.size() > 500) { previous.erase(previous.begin() + 500, previous.end()); }
            }
            std::vector<QStringList> rows;
            for (const auto& message : previous) {
                rows.push_back({QString::number(message.sequence), message.correlation, message.timestamp, message.payload});
            }
            fill_queue_table(*resource_history_, {tr("消息序号"),tr("关联键"),tr("入队时间"),tr("消息")}, rows,
                missing_history_message_);
            show_queue_selection();
        } else {
            if (!data.camera || !data.camera->same_connection()) {
                camera_form_->clear_device();
                if (data.camera) resource_status_->setText(tr("未连接"));
            } else {
                camera_form_->definition = std::move(data.definition);
                camera_form_->session = std::move(data.camera);
                camera_form_->features = std::move(data.features);
                camera_form_->render();
                if (!camera_error_.isEmpty()) camera_form_->report(camera_error_);
            }
        }
    };
    if (camera) {
        const auto device = std::ranges::find(draft.resources, *camera, &ResourceDefinition::id);
        if (device == draft.resources.end() || !is_camera_resource(*device)) {
            camera_form_->clear_device();
            resource_history_->clear();
            outputs_->clear();
            camera_image_->clear_frame();
            camera_frame_.reset();
            resource_status_->setText(tr("相机已移除"));
            output_origin_->clear();
            return;
        }
        output_origin_->setText(tr("%1 · 相机采集记录").arg(QString::fromStdString(camera_display_name(draft, *device))));
        std::vector<QStringList> observations;
        std::optional<ResultIdentity> newest;
        bool current_request = false;
        QStringList current_frame;
        const auto collect = [&](const RunHandle& run, bool history) {
            const auto state = run.inspect();
            const auto* progress = std::get_if<RunProgress>(&state);
            const auto* flow = find_workflow(run.request().snapshot().solution(), run.identity().workflow);
            if (!progress || !flow) { return; }
            for (auto pos = progress->nodes.rbegin(); pos != progress->nodes.rend(); ++pos) {
                const auto& call = *pos;
                const auto* source = find_node(*flow, call.node);
                if (!history_.record_visible(run.identity(), call) || !is_image_source(source)) continue;
                const bool bound = std::ranges::any_of(source->resources, [&](const auto& binding) {
                    return binding.resource.id == *camera;
                });
                if (!call.invocation) {
                    if (!history && bound && call.status == ExecutionStatus::Running) { current_request = true; return; }
                    continue;
                }
                const auto found = run.lookup(*call.invocation);
                const auto* record = std::get_if<std::optional<NodeResult>>(&found);
                if (!record || !*record) {
                    if (!history && bound) { current_request = true; return; }
                    continue;
                }
                const auto& identity = (*record)->data().identity;
                if (bound && (*record)->data().status != ExecutionStatus::Succeeded) {
                    auto reason = node_execution_text(call);
                    if ((*record)->software_trigger_timed_out())
                        reason = tr("NG · %1").arg(run_diagnostic_hint((*record)->data().diagnostics.front()));
                    QStringList row{QString::number(identity.run.run.value()), QStringLiteral("—"), reason};
                    if (history) { observations.push_back(std::move(row)); continue; }
                    current_request = true;
                    newest = identity;
                    current_frame = std::move(row);
                    camera_image_->clear_frame();
                    camera_image_->set_provenance(tr("%1 · 第 %2 轮 · %3")
                        .arg(QString::fromStdString(device->name)).arg(identity.run.run.value()).arg(reason));
                    return;
                }
                const auto* slot = (*record)->output(source_key<OutputId>("image"));
                const auto* data = slot ? std::get_if<DataValue>(&slot->content) : nullptr;
                const auto* frame = data ? data->as_image() : nullptr;
                if (!frame || !frame->frame || frame->frame->source != *camera) {
                    if (!history && bound) { current_request = true; return; }
                    continue;
                }
                QStringList row{QString::number(identity.run.run.value()), QString::number(frame->frame->sequence),
                    tr("%1 × %2 px").arg(frame->image.width()).arg(frame->image.height())};
                if (history) { observations.push_back(std::move(row)); continue; }
                current_request = true;
                current_frame = std::move(row);
                newest = identity;
                if (newest == camera_frame_) { return; }
                camera_image_->clear_frame();
                const auto viewed = camera_image_->set_frame(frame->image);
                camera_image_->set_provenance(std::holds_alternative<Diagnostic>(viewed) ? run_diagnostic_text(std::get<Diagnostic>(viewed))
                    : tr("%1 · 最近交付 · 第 %2 轮 · 帧 %3").arg(QString::fromStdString(device->name)).arg(identity.run.run.value()).arg(frame->frame->sequence));
                return;
            }
        };
        const auto current = controller_->displayed_runs();
        for (auto it = current.rbegin(); it != current.rend() && !current_request; ++it) {
            collect(*it, false);
        }
        if (defer_poll && newest == camera_frame_) return;
        camera_frame_ = newest;
        if (!newest) { camera_image_->clear_frame(); camera_image_->set_provenance(tr("暂无此相机交付的画面")); }
        const auto runs = history_.retained_runs();
        for (auto it = runs.rbegin(); it != runs.rend(); ++it) { collect(*it, true); }
        fill_table(*resource_history_, {tr("执行序号"), tr("帧号"), tr("图像")}, observations);
        outputs_->clear();
        if (newest) {
            new QTreeWidgetItem(outputs_, {tr("帧号"), current_frame[1]});
            new QTreeWidgetItem(outputs_, {tr("图像"), current_frame[2]});
        }
        if (defer_poll) return;
        resource_reading_ = true;
        on_worker(this, [definition = *device, devices = controller_->existing_device_manager()]() -> Result<ResourceRows> {
            return camera_rows(definition, devices);
        }, finish);
        return;
    }
    const auto queue = std::get<QueueId>(resource_);
    camera_image_->set_provenance(tr("数据队列不提供图像预览"));
    auto shared = controller_->shared_preview();
    const auto* live = std::get_if<std::optional<SessionSharedPreview>>(&shared);
    if (!live || !*live) {
        resource_table_->clear();
        show_queue_selection();
        resource_status_->setText(live ? tr("尚无活动运行快照") : run_diagnostic_text(std::get<Diagnostic>(shared)));
        resource_timer_->start();
        return;
    }
    const auto observed = (*live)->snapshot.identity();
    if (queue_session_ != observed.session) {
        queue_session_ = observed.session;
        missing_queue_message_.clear();
        missing_history_message_.clear();
        resource_table_->clear();
        resource_history_->clear();
        queue_history_.clear();
        queue_last_seen_.clear();
        show_queue_selection();
    }
    resource_reading_ = true;
    on_worker(this, [data = (*live)->data, queue, page = resource_page_->value(), observed,
        solution = draft.id, seen = queue_last_seen_[queue]]() -> Result<ResourceRows> {
        auto snapshot = data->preview(queue);
        if (const auto* issue = std::get_if<Diagnostic>(&snapshot)) { return *issue; }
        const auto& preview = std::get<QueuePreview>(snapshot);
        ResourceRows result;
        result.columns = {QObject::tr("消息序号"), QObject::tr("关联键"), QObject::tr("入队时间"), QObject::tr("队列位置")};
        const auto* fields = preview.messages.empty() ? nullptr : preview.messages.front().payload.fields();
        if (fields && !fields->empty()) {
            for (const auto& field : *fields) { result.columns << QString::fromUtf8(field.id.text()); }
        } else { result.columns << QObject::tr("消息"); }
        result.status = QObject::tr("待取 %1 · 已取 %2 · 丢弃 %3 · 拒绝 %4")
            .arg(preview.messages.size()).arg(preview.received).arg(preview.dropped_oldest).arg(preview.rejected);
        constexpr std::size_t page_size = 100;
        result.pages = std::max(1, static_cast<int>((preview.messages.size() + page_size - 1) / page_size));
        const auto first = static_cast<std::size_t>(std::min(result.pages, page) - 1) * page_size;
        const auto correlation = [](const QueueMessage& message) {
            return QString::fromUtf8(message.correlation.domain().text()) + "/" + QString::fromUtf8(message.correlation.key());
        };
        const auto timestamp = [](const QueueMessage& message) {
            const auto millis = std::chrono::duration_cast<std::chrono::milliseconds>(message.created_at.time_since_epoch()).count();
            return QDateTime::fromMSecsSinceEpoch(millis).toString("yyyy-MM-dd HH:mm:ss.zzz");
        };
        for (std::size_t i = first; i < std::min(preview.messages.size(), first + page_size); ++i) {
            const auto& message = preview.messages[i];
            QStringList row{QString::number(message.sequence), correlation(message), timestamp(message), QString::number(i + 1)};
            if (fields && !fields->empty()) {
                for (const auto& field : *fields) {
                    const auto* value = message.payload.field(field.id);
                    row << (value ? shared_value_text(*value) : QObject::tr("未提供"));
                }
            } else { row << shared_value_text(message.payload); }
            result.rows.push_back(std::move(row));
        }
        // Keep the newest observations independent of paging and never hold image handles.
        for (std::size_t i = preview.messages.size() > 500 ? preview.messages.size() - 500 : 0; i < preview.messages.size(); ++i) {
            const auto& message = preview.messages[i];
            if (message.sequence <= seen) { continue; }
            result.messages.push_back({solution, observed, message.producer_origin, message.sequence,
                correlation(message), timestamp(message), shared_value_text(message.payload)});
        }
        return result;
    }, finish);
}

void WorkspaceResults::show_flow_outputs(const Workflow* flow, const std::optional<RunHandle>& run,
    const Solution& layout, const ToolRegistry& registry, std::uint64_t generation)
{
    const auto scope = history_.selected_scope();
    if (run && rendered_flow_ == run->identity() && output_generation_ == generation
        && flow_output_scope_ == scope && flow_output_live_ == history_.following_latest()) { return; }
    flow_output_scope_ = scope;
    flow_output_live_ = history_.following_latest();
    output_generation_ = generation;
    outputs_->clear();
    camera_variable_menu_->menuAction()->setVisible(false);
    output_run_.reset();
    output_call_.reset();
    rendered_source_.reset();
    rendered_outputs_.reset();
    rendered_flow_.reset();
    std::optional<WorkflowPublicResult> published;
    QString missing = tr("尚未运行");
    if (run) {
        auto result = run->public_result();
        if (auto* data = std::get_if<WorkflowPublicResult>(&result)) {
            published = std::move(*data);
            rendered_flow_ = run->identity();
        } else { missing = run_diagnostic_text(std::get<Diagnostic>(result)); }
    }
    const auto readings = display_readings(layout, *flow, registry, run, scope);
    output_origin_->setText(tr("%1 · %2").arg(QString::fromStdString(flow->name),
        flow->interface.outputs.empty() && readings.empty() ? tr("未配置公开输出") : published ? tr("流程第 %1 轮").arg(run->identity().run.value()) : missing));
    for (const auto& port : flow->interface.outputs) {
        auto reason = missing;
        auto label = QString::fromStdString(port.display_name);
        QString detail = QString::fromUtf8(port.id.text()) + QStringLiteral(" · ") + type_text(port.type);
        if (port.semantics.unit != MeasurementUnit::Unspecified) { detail += QStringLiteral(" · ") + unit_symbol(port.semantics.unit); }
        const DataValue* value = nullptr;
        if (published) {
            const auto slot = std::ranges::find(published->outputs, port.id, &OutputSlot::id);
            reason = tr("未产出");
            if (slot != published->outputs.end()) {
                value = std::get_if<DataValue>(&slot->content);
                if (auto* absent = std::get_if<NotProduced>(&slot->content)) { reason = absence(absent->reason); }
                if (auto* invalid = std::get_if<InvalidOutput>(&slot->content)) { reason = run_diagnostic_text(invalid->diagnostic); }
            }
            const auto trace = std::ranges::find(published->exports, port.id, &RunExportTrace::output);
            if (trace != published->exports.end()) {
                const auto& key = trace->producer.invocation;
                const auto* node = find_node(*flow, key.node);
                detail += tr("\n来源 %1 · 作用域 %2 · 调用 %3 · 尝试 %4")
                    .arg(QString::fromStdString(node ? node->name : key.node.to_string()))
                    .arg(key.scope.value()).arg(key.invocation.value()).arg(trace->producer.attempt.value());
            }
        }
        auto* item = value ? static_cast<QTreeWidgetItem*>(new ValueItem(label, *value)) : new QTreeWidgetItem({label, reason});
        item->setData(0, Qt::UserRole, QString::fromUtf8(port.id.text()));
        item->setData(0, PortIdRole, QString::fromUtf8(port.id.text()));
        item->setToolTip(0, detail);
        outputs_->addTopLevelItem(item);
    }
    for (const auto& field : readings) {
        auto* row = new QTreeWidgetItem({field.name, field.value});
        row->setToolTip(0, tr("显示设置 · %1 · %2").arg(QString::fromStdString(field.node.to_string()), QString::fromUtf8(field.port.text())));
        outputs_->addTopLevelItem(row);
    }
}

void WorkspaceResults::update_outputs(const Node* node, const ToolDescriptor* tool,
    const std::optional<RunHandle>& run, const QString& message,
    const Solution& draft, std::uint64_t edit_generation, bool editable)
{
    output_run_ = run;
    output_call_ = history_.selected_invocation();
    std::optional<NodeResult> result;
    QString missing = message;
    if (run && output_call_) {
        auto query = run->lookup(*output_call_);
        if (auto* found = std::get_if<std::optional<NodeResult>>(&query)) { result = *found; }
        else {
            const auto& error = std::get<Diagnostic>(query);
            missing = error.code == ErrorCode::ResultRetired ? tr("结果已淘汰 · %1").arg(run_diagnostic_text(error)) : run_diagnostic_text(error);
        }
    }
    const bool same_source = source_node_ && rendered_source_ == source_node_;
    const bool same_values = result ? rendered_outputs_ == result->data().identity
        : same_source && !rendered_outputs_ && output_message_ == missing && outputs_->topLevelItemCount() > 0;
    if (same_values && output_generation_ == edit_generation && mappings_editable_ == editable) { return; }
    QString selected;
    QStringList expanded;
    bool root_expanded = true;
    bool selected_image_data = false;
    if (same_source) {
        if (auto* row = outputs_->currentItem()) {
            selected = row->data(0, Qt::UserRole).toString();
            selected_image_data = row->data(0, Qt::UserRole + 2).toBool();
        }
        if (const auto* root = outputs_->topLevelItem(0)) {
            root_expanded = root->isExpanded();
            for (int i = 0; i < root->childCount(); ++i) {
                const auto* row = root->child(i);
                if (row->isExpanded()) { expanded << row->data(0, Qt::UserRole).toString(); }
            }
        }
    }
    rendered_source_ = source_node_;
    output_message_ = missing;
    output_generation_ = edit_generation;
    mappings_editable_ = editable;
    outputs_->clear();
    rendered_outputs_.reset();
    QString title = node ? QString::fromStdString(node->name) : tr("请选择模块");
    if (result) {
        const auto& id = result->data().identity;
        rendered_outputs_ = id;
        title += tr(" · 第 %1 轮").arg(id.run.run.value());
        const auto verdict = result->data().judgement;
        title += tr(" · 执行状态：%1　检测判定：%2").arg(execution_status_text(result->data().status),
            verdict == Judgement::OK ? QStringLiteral("OK") : verdict == Judgement::NG ? QStringLiteral("NG") : tr("未评价"));
        if (result->software_trigger_timed_out()) title += QStringLiteral(" · ") + run_diagnostic_hint(result->data().diagnostics.front());
        if (!is_image_source(node)) {
            title += tr(" · 作用域 %1 · 调用 %2 · 尝试 %3").arg(id.invocation.scope.value())
                .arg(id.invocation.invocation.value()).arg(id.attempt.value());
        }
    } else if (!missing.isEmpty()) { title += QStringLiteral(" · ") + missing; }
    const auto ports = declarations(node, tool);
    if (node && ports.empty()) { title += tr(" · 没有声明数据输出"); }
    output_origin_->setText(title);
    outputs_->setToolTip(title);
    QTreeWidgetItem* root = nullptr;
    if (source_page_) {
        const auto status = result ? tr("第 %1 轮").arg(result->data().identity.run.run.value()) : missing;
        root = new QTreeWidgetItem(outputs_, {QString::fromStdString(node->name), status});
        if (condition_outputs_ && result) {
            const auto& data = result->data();
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(data.recorded_at.time_since_epoch()).count();
            const auto time = QDateTime::fromMSecsSinceEpoch(ms).toString("HH:mm:ss.zzz");
            root->setText(1, tr("第 %1 次　%2").arg(data.identity.run.run.value()).arg(time));
            root->setTextAlignment(1, Qt::AlignRight | Qt::AlignVCenter);
        }
    }
    const auto* editable_flow = source_node_ ? find_workflow(draft, source_node_->workflow) : nullptr;
    const auto* editable_node = editable_flow ? find_node(*editable_flow, source_node_->node) : nullptr;
    const auto variable_caption = [&](const OutputId& port) -> QString {
        if (editable_node) {
            const auto binding = std::ranges::find(editable_node->result_variables, port, &ResultVariableBinding::output);
            if (binding != editable_node->result_variables.end()) {
                const bool global = binding->scope == VariableScope::Global;
                const auto& variables = global ? draft.variables : local_variable_definitions(*editable_flow, editable_node->id);
                const auto variable = std::ranges::find(variables, binding->variable, &GlobalVariableDefinition::id);
                const auto variable_name = variable == variables.end() ? tr("变量缺失") : QString::fromStdString(variable->name);
                return (global ? tr("全局 · %1") : tr("局部 · %1")).arg(variable_name);
            }
        }
        return {};
    };
    bool unavailable = false;
    const auto dim = [&](QTreeWidgetItem* row) {
        row->setText(1, tr("当前条件不适用"));
        row->setToolTip(1, tr("已保留引用。可解除变量映射，或在订阅方解除绑定。"));
        for (int column : {0, 1}) { row->setForeground(column, QBrush(QColor(0x969ca4))); }
    };
    const auto map_variable = [&](QTreeWidgetItem* row, const OutputId& port, const QString& name) {
        if (std::ranges::find(ports, port, &OutputDescriptor::id) == ports.end()) { return; }
        row->setData(0, PortIdRole, QString::fromUtf8(port.text()));
        const QString caption = variable_caption(port);
        if (unavailable) {
            dim(row);
            if (caption.isEmpty()) { return; }
        }
        auto* map = new QPushButton(workspace_icon(WorkspaceIcon::Link, QColor(0xc9cbcd)), caption, outputs_);
        map->setFlat(true);
        map->setObjectName(QStringLiteral("mapResultVariable.") + QString::fromUtf8(port.text()));
        map->setEnabled(editable && editable_node);
        const auto field_name = row->parent() != root ? tr("%1 · %2").arg(row->parent()->text(0), name) : name;
        const auto label = caption.isEmpty() ? tr("绑定全局或局部变量") : caption;
        map->setAccessibleName(tr("%1 · %2").arg(field_name, label));
        map->setToolTip(map->accessibleName());
        connect(map, &QPushButton::clicked, this, [this,target=*source_node_,port,field_name,unavailable] {
            emit source_variable_requested(target.workflow,target.node,port,field_name,unavailable);
        });
        outputs_->setItemWidget(row, 2, map);
    };
    camera_variable_menu_->clear();
    const auto source = source_page_ ? source_enum(*node, "source_type", "Local") : std::string_view{};
    camera_variable_menu_->menuAction()->setVisible(source == "Camera");
    camera_variable_menu_->setEnabled(editable && editable_node);
    if (source == "Camera") {
        for (const auto key : camera_diagnostic_outputs) {
            const auto port = source_key<OutputId>(key);
            const auto name = camera_diagnostic_name(key);
            const auto caption = variable_caption(port);
            auto* action = camera_variable_menu_->addAction(caption.isEmpty() ? name : tr("%1 · %2").arg(name, caption));
            connect(action, &QAction::triggered, this, [this, target=*source_node_,port,name] {
                emit source_variable_requested(target.workflow, target.node, port, name);
            });
        }
    }
    const auto add_port = [&](const OutputDescriptor& port, const QString& name) {
        const auto key = port.id.text();
        const auto* slot = result ? result->output(port.id) : nullptr;
        auto* value = slot ? std::get_if<DataValue>(&slot->content) : nullptr;
        QTreeWidgetItem* row;
        if (value) {
            row = new ValueItem(name, *value, is_image_threshold(node) && key == "shield_polygons");
            if (is_formatting(node) && key == "text" && value->as_string()) {
                row->setText(1, visible_format_text(QString::fromUtf8(*value->as_string())));
                row->setToolTip(1, tr("可见字符 · %1 个 UTF-8 字节").arg(value->as_string()->size()));
            }
            if (condition_outputs_ && (key == "module_status" || key == "result_text" || key == "result_int")) {
                const auto verdict = result->data().judgement;
                if (verdict == Judgement::OK) { row->setForeground(1, workspace_colors().positive); }
                if (verdict == Judgement::NG) { row->setForeground(1, workspace_colors().negative); }
            }
            if (condition_outputs_ && (key == "condition_results" || key == "condition_statuses")) {
                row->setText(1, condition_value_text(*value));
                row->setToolTip(1, row->text(1));
            }
            if (source_page_ && key == "elapsed_ms" && value->as_float64()) {
                row->setText(1, condition_outputs_ ? QString::number(*value->as_float64(), 'f', 4)
                                                  : tr("%1 ms").arg(*value->as_float64(), 0, 'f', 3));
                row->setToolTip(1, tr("%1 ms").arg(*value->as_float64(), 0, 'g', 16));
            }
            if ((is_image_output(node) || is_image_threshold(node) || is_blob_analysis(node)) && key == "module_status" && result) {
                const auto state = result->data().status;
                if (const auto code = module_completion_code(state)) {
                    row->setText(1, tr("%1（%2）").arg(*code).arg(execution_status_text(state)));
                }
            }
            if (preview_pixels(*value)) {
                const auto hint = tr("双击或按 Enter 预览此输出");
                row->setToolTip(1, value->as_raster_mask() ? row->toolTip(1) + u'\n' + hint : hint);
            }
        } else {
            QString reason = missing.isEmpty() ? tr("未产出") : missing;
            QString diagnostic;
            if (slot) {
                if (auto* invalid = std::get_if<InvalidOutput>(&slot->content)) {
                    diagnostic = run_diagnostic_text(invalid->diagnostic);
                    reason = tr("无效 · %1").arg(QString::fromStdString(invalid->diagnostic.message));
                } else {
                    const auto absent = std::get<NotProduced>(slot->content).reason;
                    const bool device_metric = key == "lost_frames" || key == "lost_packets"
                        || key == "acquire_failures" || key == "camera_frame_number";
                    reason = source_page_ && device_metric && absent == OutputAbsenceReason::ToolDidNotProduce
                        ? tr("设备未提供") : absence(absent);
                }
            }
            if (result && (is_image_output(node) || is_image_threshold(node) || is_blob_analysis(node))) {
                const auto& record = result->data();
                if (key == "module_status") {
                    if (const auto code = module_completion_code(record.status)) {
                        reason = tr("%1（%2）").arg(*code).arg(execution_status_text(record.status));
                    } else { reason = execution_status_text(record.status); }
                } else if (key == "elapsed_ms" && record.elapsed) {
                    reason = tr("%1 ms").arg(std::chrono::duration<double,std::milli>(*record.elapsed).count(), 0, 'f', 3);
                }
            }
            if (diagnostic.isEmpty() && result && !result->data().diagnostics.empty()) {
                diagnostic = run_diagnostic_text(result->data().diagnostics.front());
            }
            row = new QTreeWidgetItem({name, condition_outputs_ ? QStringLiteral("—") : reason});
            row->setData(1, Qt::UserRole, diagnostic);
            row->setToolTip(1, diagnostic.isEmpty() ? reason : tr("%1\n双击或按 Enter 查看诊断").arg(diagnostic));
        }
        const auto id = QString::fromUtf8(port.id.text());
        if (condition_outputs_) {
            const auto label = key == "elapsed_ms" ? "float" : key == "result_text" ? "string"
                : key == "condition_results" ? "string[]" : key == "condition_statuses" ? "int[]" : "int";
            row->setData(1, TypeLabelRole, QString::fromLatin1(label));
        }
        row->setData(0, Qt::UserRole, id);
        auto description = id + QStringLiteral(" · ") + type_text(port.type);
        if (port.semantics.unit != MeasurementUnit::Unspecified) { description += QStringLiteral(" · ") + unit_symbol(port.semantics.unit); }
        row->setToolTip(0, description);
        if (root) {
            root->addChild(row);
            map_variable(row, port.id, name);
            if (port.type == DataType::image()) {
                const auto* img = value && value->as_image() ? &value->as_image()->image : nullptr;
                auto* entry = new QTreeWidgetItem(row, {tr("图像数据"), img ? tr("双击预览") : row->text(1)});
                const bool threshold_image = is_image_threshold(node) && id == "binary"
                    && std::ranges::find(ports, source_key<OutputId>("image_data"), &OutputDescriptor::id) != ports.end();
                const bool threshold_mask = is_image_threshold(node) && id == "mask_image";
                entry->setData(0, Qt::UserRole, threshold_image ? QStringLiteral("image_data") : id);
                entry->setData(0, Qt::UserRole + 2, true);
                if (is_image_source(node)) {
                    entry->setData(0, PortIdRole, id);
                    if (unavailable) { dim(entry); }
                }
                if (threshold_image) {
                    const auto data_id = source_key<OutputId>("image_data");
                    if (const auto* data = result ? result->output(data_id) : nullptr) {
                        if (const auto* bytes = std::get_if<DataValue>(&data->content)) { entry->setText(1, shared_value_text(*bytes)); }
                    }
                    map_variable(entry, data_id, tr("图像数据"));
                }
                const auto child = [&](const QString& name, const QString& output, const QString& format = {}) {
                    const auto key = source_key<OutputId>(output.toStdString());
                    if (std::ranges::find(ports, key, &OutputDescriptor::id) == ports.end()) { return; }
                    auto* item = new QTreeWidgetItem(row, {name, row->text(1)});
                    item->setData(0,Qt::UserRole,output);
                    if (const auto* slot = result ? result->output(key) : nullptr) {
                        if (const auto* datum = std::get_if<DataValue>(&slot->content)) {
                            const auto current = shared_value_text(*datum);
                            item->setText(1, format.isEmpty() ? current : tr("%1（%2）").arg(current, format));
                        }
                    }
                    map_variable(item, key, name);
                };
                const bool blob_image = is_blob_analysis(node) && id.endsWith("_image");
                const auto prefix = blob_image ? id.chopped(6) : threshold_image ? QStringLiteral("image") : threshold_mask ? QStringLiteral("mask") : id;
                if (blob_image) {
                    const auto bytes = source_key<OutputId>((prefix + "_data").toStdString());
                    entry->setData(0, Qt::UserRole, prefix + "_data");
                    if (const auto* data = result ? result->output(bytes) : nullptr) {
                        if (const auto* v = std::get_if<DataValue>(&data->content)) { entry->setText(1, shared_value_text(*v)); }
                    }
                    map_variable(entry, bytes, tr("图像数据"));
                }
                child(tr("宽度"), prefix + "_width");
                child(tr("高度"), prefix + "_height");
                const auto format = !img ? QString{} : img->format().order == ChannelOrder::Mono ? tr("Mono8")
                    : img->format().order == ChannelOrder::RGB ? tr("RGB24") : tr("BGR8");
                child(tr("像素格式"), prefix == "image" ? QStringLiteral("pixel_format") : prefix + "_pixel_format", format);
            }
            if (expanded.contains(id)) { row->setExpanded(true); }
        } else {
            outputs_->addTopLevelItem(row);
            map_variable(row, port.id, name);
        }
    };
    if (root && (is_image_output(node) || is_image_threshold(node) || is_blob_analysis(node) || condition_outputs_)) {
        const auto priority = [](std::string_view key) {
            return key == "judgement_text" || key == "eligible_count" || key == "count" || key == "truncated" || key == "total_area";
        };
        if (is_blob_analysis(node)) {
            for (const auto& port : ports) {
                if (priority(port.id.text())) { add_port(port, display_field(QString::fromStdString(port.display_name))); }
            }
        }
        for (const auto& port : ports) {
            const auto key = port.id.text();
            if (is_blob_analysis(node) && priority(key)) { continue; }
            if (condition_outputs_ && key == "details") { continue; }
            if (is_blob_analysis(node) && (key.starts_with("binary_") || key.starts_with("blob_") || key.starts_with("mask_"))
                && !key.ends_with("_image")) { continue; }
            if (key == "image_width" || key == "image_height" || key == "pixel_format") { continue; }
            if (is_image_threshold(node) && (key == "image_data" || key == "mask_width" || key == "mask_height"
                    || key == "mask_pixel_format")) { continue; }
            add_port(port, key == "image" || key == "binary" ? tr("输出图像") : display_field(QString::fromStdString(port.display_name)));
        }
        root->setExpanded(root_expanded);
    } else if (root) {
        const auto references = editable_node ? referenced_source_fields(*editable_flow, *editable_node) : std::set<OutputId>{};
        const ImageSourceOutputs configured(run ? run->request().snapshot().solution() : draft, *node);
        const auto produced = [&](const OutputId& id) {
            const auto* slot = result ? result->output(id) : nullptr;
            return slot && std::holds_alternative<DataValue>(slot->content);
        };
        const bool actual_frame = produced(source_key<OutputId>("image"));
        for (const auto& field : source_result_fields) {
            const auto port = std::ranges::find(ports, field.id, [](const auto& p) { return p.id.text(); });
            if (port == ports.end()) { continue; }
            const bool dynamic_image = field.id == "gray_image" || field.id.starts_with("image_");
            unavailable = actual_frame && dynamic_image ? !produced(port->id) : !configured.allows(field.id);
            if (unavailable && !references.contains(port->id)) {
                const auto prefix = std::string(field.id) + "_";
                if (port->type != DataType::image() || std::ranges::none_of(references,
                    [&](const OutputId& id) { return id.text().starts_with(prefix); })) { continue; }
            }
            add_port(*port, tr(field.name));
        }
        root->setExpanded(root_expanded);
    } else {
        for (const auto& port : ports) { add_port(port, display_field(QString::fromStdString(port.display_name))); }
    }
    if (!selected.isEmpty()) {
        for (QTreeWidgetItemIterator it(outputs_); *it; ++it) {
            if ((*it)->data(0, Qt::UserRole).toString() == selected && (*it)->data(0, Qt::UserRole + 2).toBool() == selected_image_data) {
                outputs_->setCurrentItem(*it);
                break;
            }
        }
    }
}

void WorkspaceResults::update_flow_image(const Workflow* flow, const ToolRegistry& registry,
    const std::optional<RunHandle>& run, std::uint64_t edit_generation, const Solution& layout, const std::optional<InvocationKey>& overlay)
{
    const auto flow_id = flow ? std::optional{flow->id} : std::nullopt;
    const auto snap = run ? std::optional{run->identity().snapshot} : std::nullopt;
    if (workflow_ != flow_id || source_snapshot_ != snap || source_generation_ != edit_generation) {
        workflow_ = flow_id;
        source_snapshot_ = snap;
        source_generation_ = edit_generation;
        const QSignalBlocker guard(source_);
        ports_.clear();
        source_->clear();
        source_->addItem(tr("选择流程图像来源"));
        source_->setCurrentIndex(0);
        if (flow) {
            for (const auto& node : flow->nodes) {
                const auto* config = std::get_if<ToolConfiguration>(&node.configuration);
                const auto* tool = config ? (run ? run->request().snapshot().find_tool(node) : registry.find_descriptor(config->type)) : nullptr;
                std::optional<ToolDescriptor> projected;
                if (!run && tool && tool->specialize) { projected = specialize_tool(*tool, node); tool = &*projected; }
                for (const auto& port : declarations(&node, tool)) {
                    if (!is_preview_channel(port.type)) { continue; }
                    ports_.emplace_back(node.id, port.id);
                    source_->addItem(QStringLiteral("%1.%2").arg(QString::fromStdString(node.name), display_field(QString::fromStdString(port.display_name))));
                }
            }
            const auto saved = chosen_.find(flow->id);
            if (saved != chosen_.end()) {
                auto found = std::ranges::find(ports_, saved->second.first);
                if (found == ports_.end()) {
                    ports_.push_back(saved->second.first);
                    source_->addItem(saved->second.second);
                    source_->setCurrentIndex(source_->count() - 1);
                } else { source_->setCurrentIndex(1 + static_cast<int>(found - ports_.begin())); }
            } else {
                for (const auto& node : flow->nodes) {
                    const auto* placement = find_placement(layout, flow->id, node.id);
                    if (!placement) { continue; }
                    for (const auto& image : placement->debug.outputs) {
                        const auto found = std::ranges::find(ports_, Port{node.id, image.id});
                        if (found == ports_.end()) { continue; }
                        source_->setCurrentIndex(1 + static_cast<int>(found - ports_.begin()));
                        break;
                    }
                    if (source_->currentIndex() > 0) { break; }
                }
            }
        }
    }
    const auto clear = [&](const QString& message) {
        if (flow_image_->frame()) { flow_image_->clear_frame(true); }
        rendered_image_.reset();
        flow_image_->set_provenance(message);
    };
    source_->setToolTip(source_->currentText());
    const int index = source_->currentIndex() - 1;
    if (!flow || index < 0 || !run) {
        call_->hide();
        clear(!flow ? tr("请选择流程") : index < 0 ? tr("请选择一个流程图像来源") : tr("%1 · 尚未运行").arg(source_->currentText()));
        return;
    }
    const auto& [node, port] = ports_[index];
    const auto origin = tr("第 %1 轮 · %2").arg(run->identity().run.value()).arg(source_->currentText());
    const auto state = run->inspect();
    if (const auto* failure = std::get_if<Diagnostic>(&state)) {
        call_->hide();
        clear(origin + QStringLiteral(" · ") + run_diagnostic_text(*failure));
        return;
    }
    const auto& progress = std::get<RunProgress>(state);
    const auto scope = history_.selected_scope();
    if (calls_run_ != run->identity() || calls_scope_ != scope) { chosen_call_.reset(); }
    calls_run_ = run->identity();
    calls_scope_ = scope;
    const auto parent = std::ranges::find(flow->containment, node, &Containment::child);
    const bool same_group = scope && parent != flow->containment.end()
        && (std::ranges::any_of(progress.iterations, [&](const auto& i) { return i.scope == scope && i.loop.node == parent->parent; })
            || std::ranges::any_of(progress.groups, [&](const auto& g) { return g.scope == scope && g.group.node == parent->parent; }));
    std::vector<InvocationKey> candidates;
    QString missing = tr("本轮没有此来源的调用");
    for (const auto& item : progress.nodes) {
        if (item.node != node || (same_group && item.scope != scope)) { continue; }
        if (item.invocation) { candidates.push_back(*item.invocation); }
        else { missing = tr("模块%1，尚无图像输出").arg(execution_status_text(item.status)); }
    }
    if (calls_ != candidates) {
        const QSignalBlocker guard(call_);
        calls_ = std::move(candidates);
        call_->clear();
        for (const auto& key : calls_) {
            call_->addItem(tr("作用域 %1 · 调用 %2").arg(key.scope.value()).arg(key.invocation.value()));
        }
        call_->setCurrentIndex(-1);
    }
    call_->setVisible(calls_.size() > 1);
    if (calls_.size() == 1) { chosen_call_ = calls_.front(); }
    const auto selected = chosen_call_ ? std::ranges::find(calls_, *chosen_call_) : calls_.end();
    {
        const QSignalBlocker guard(call_);
        call_->setCurrentIndex(selected == calls_.end() ? -1 : static_cast<int>(selected - calls_.begin()));
    }
    if (selected == calls_.end()) {
        clear(origin + QStringLiteral(" · ") + (calls_.empty() ? missing : tr("请选择调用")));
        return;
    }
    auto lookup = run->lookup(*selected);
    auto* published = std::get_if<std::optional<NodeResult>>(&lookup);
    if (!published || !*published) {
        clear(origin + QStringLiteral(" · ") + (published ? tr("尚未产出") : run_diagnostic_text(std::get<Diagnostic>(lookup))));
        return;
    }
    const auto& result = **published;
    if (result.software_trigger_timed_out()) {
        clear(origin + QStringLiteral(" · NG · ") + run_diagnostic_hint(result.data().diagnostics.front()));
        return;
    }
    const auto* slot = result.output(port);
    if (!slot) { clear(origin + tr(" · 本轮未产出该端口")); return; }
    if (const auto* omitted = std::get_if<NotProduced>(&slot->content)) {
        clear(origin + QStringLiteral(" · ") + absence(omitted->reason));
        return;
    }
    if (const auto* invalid = std::get_if<InvalidOutput>(&slot->content)) {
        clear(origin + QStringLiteral(" · ") + run_diagnostic_text(invalid->diagnostic));
        return;
    }
    const auto consumer = overlay && overlay->scope == selected->scope ? overlay : std::nullopt;
    const auto style_generation = consumer && history_.following_latest() ? std::optional{edit_generation} : std::nullopt;
    if (rendered_image_ != result.data().identity || rendered_port_ != port || rendered_overlay_ != consumer
        || rendered_style_generation_ != style_generation) {
        const auto shown = show_run_image(*flow_image_, *run, *selected, port, &layout, !consumer, consumer);
        if (const auto* error = std::get_if<Diagnostic>(&shown)) { clear(origin + QStringLiteral(" · ") + run_diagnostic_text(*error)); return; }
        rendered_image_ = result.data().identity;
        rendered_port_ = port;
        rendered_overlay_ = consumer;
        rendered_style_generation_ = style_generation;
    }
    flow_image_->set_provenance(origin + tr(" · 作用域 %1 · 调用 %2").arg(selected->scope.value()).arg(selected->invocation.value()));
}

} // namespace visionpro::ui
