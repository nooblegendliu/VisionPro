#include "binding_result_tree.hpp"
#include "prototype_icons.hpp"
#include "coordinate_text.hpp"
#include "data_type_text.hpp"

#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QPainter>
#include <QPushButton>
#include <QRegularExpressionValidator>
#include <QTreeWidget>
#include <QVBoxLayout>

#include <map>
#include <algorithm>
#include <limits>

namespace visionpro::ui {
using namespace core;
using namespace workflow;

QString binding_field_label(const FieldId& id)
{
    static const std::map<std::string_view, QString> labels{
        {"area", QObject::tr("面积")}, {"area_pixels", QObject::tr("像素面积")}, {"centroid", QObject::tr("质心")},
        {"x", QStringLiteral("X")}, {"y", QStringLiteral("Y")}, {"rotated_box", QObject::tr("旋转框")},
        {"bounds", QObject::tr("包围框")}, {"center", QObject::tr("中心")}, {"origin", QObject::tr("原点")},
        {"width", QObject::tr("宽度")}, {"height", QObject::tr("高度")}, {"angle_deg", QObject::tr("角度 (°)")},
        {"pixel_count", QObject::tr("像素数")}, {"perimeter", QObject::tr("周长")}, {"ordinal", QObject::tr("序号")},
        {"item_status", QObject::tr("单体状态")}, {"item_judgement", QObject::tr("单体判定")}, {"contours", QObject::tr("轮廓")},
        {"points", QObject::tr("点集")}, {"orientation_valid", QObject::tr("方向有效")}};
    const auto found = labels.find(id.text());
    return found == labels.end() ? QString::fromUtf8(id.text()) : found->second;
}

namespace {
QString type_label(const DataType& type)
{
    switch (type.kind()) {
    case TypeKind::Int64: return QObject::tr("整数");
    case TypeKind::Float64: return QObject::tr("浮点");
    case TypeKind::Bool: return QObject::tr("布尔");
    case TypeKind::String: return QObject::tr("文本");
    case TypeKind::Optional: return QObject::tr("%1（可空）").arg(type_label(*type.element_type()));
    case TypeKind::List: return QObject::tr("数组");
    case TypeKind::Record: return QObject::tr("结构");
    case TypeKind::Enum: return QObject::tr("枚举");
    case TypeKind::Point2D: return QObject::tr("点");
    case TypeKind::Region2D: return QObject::tr("区域");
    case TypeKind::Image: return QObject::tr("图像");
    default: return type_text(type);
    }
}

QString category(BindingSourceKind kind)
{
    switch (kind) {
    case BindingSourceKind::RunOutput: return QObject::tr("模块结果");
    case BindingSourceKind::PublicInput: return QObject::tr("流程或分组输入");
    case BindingSourceKind::GlobalRead: return QObject::tr("全局与局部变量");
    case BindingSourceKind::Resource: return QObject::tr("资源");
    default: return {};
    }
}

class ResultNode final : public QTreeWidgetItem {
public:
    ResultNode(QTreeWidgetItem* parent, QString label, int root, std::optional<SelectionStep> step, DataType type)
        : QTreeWidgetItem(parent, {std::move(label)}, QTreeWidgetItem::UserType), root(root), step(std::move(step)), value_type(std::move(type)) {}
    int root;
    std::optional<SelectionStep> step;
    DataType value_type;
    bool selectable{};
    bool valid_index{true};
};

class ConditionTree final : public QTreeWidget {
public:
    explicit ConditionTree(QWidget* parent) : QTreeWidget(parent)
    {
        // Keep the module chevron inside its header and indent the result rows only once.
        setRootIsDecorated(false);
        setIconSize({13, 13});
        setIndentation(14);
        setExpandsOnDoubleClick(false);
        connect(this, &QTreeWidget::itemClicked, this, [](QTreeWidgetItem* item) {
            if (!item->parent()) { item->setExpanded(!item->isExpanded()); }
        });
        connect(this, &QTreeWidget::itemExpanded, this, [this](QTreeWidgetItem* item) {
            if (!item->parent()) { item->setIcon(0, open_); }
        });
        connect(this, &QTreeWidget::itemCollapsed, this, [this](QTreeWidgetItem* item) {
            if (!item->parent()) { item->setIcon(0, closed_); }
        });
    }
protected:
    void drawBranches(QPainter* painter, const QRect& rect, const QModelIndex& index) const override
    {
        if (!model()->hasChildren(index)) { return; }
        const auto& icon = isExpanded(index) ? open_ : closed_;
        icon.paint(painter, rect.right() - 12, rect.center().y() - 6, 13, 13);
    }
    void drawRow(QPainter* painter, const QStyleOptionViewItem& option, const QModelIndex& index) const override
    {
        if (!index.parent().isValid()) { painter->fillRect(option.rect, QColor("#f2f3f5")); }
        QTreeWidget::drawRow(painter, option, index);
    }
private:
    const QIcon open_ = prototype_icon("ChevronDown", QColor("#333841"));
    const QIcon closed_ = prototype_icon("ChevronRight", QColor("#333841"));
};

class SourceTree final : public QWidget {
public:
    SourceTree(QWidget* owner, const SourceChoices& choices, const CheckSource& accepts, PickIndex pick_index,
        const BindingSource* current, TreeSelectionChanged changed, const SourcePreview& preview, QLineEdit* search)
        : QWidget(owner), pick_index_(std::move(pick_index)), changed_(std::move(changed)), preview_(preview)
    {
        auto* layout = new QVBoxLayout(this);
        layout->setContentsMargins(0, 0, 0, 0);
        if (!search) {
            search = new QLineEdit(this);
            layout->addWidget(search);
        }
        search->setObjectName("bindingSearch");
        search->setPlaceholderText(tr("搜索模块或结果"));
        tree_ = preview_ ? new ConditionTree(this) : new QTreeWidget(this);
        tree_->setObjectName("bindingResultTree");
        tree_->setHeaderLabels({tr("来源或字段"), tr("类型 / 下标")});
        tree_->header()->setSectionResizeMode(0, QHeaderView::Stretch);
        tree_->setColumnWidth(1, 165);
        if (preview_) {
            tree_->setHeaderLabels({tr("模块结果"), QString{}, tr("当前值")});
            tree_->header()->setStretchLastSection(false);
            tree_->header()->setSectionResizeMode(QHeaderView::Fixed);
            tree_->header()->setSectionResizeMode(0, QHeaderView::Stretch);
            tree_->header()->setFixedHeight(33);
            tree_->headerItem()->setTextAlignment(2, Qt::AlignRight | Qt::AlignVCenter);
            tree_->setColumnWidth(1, 88);
            tree_->setColumnHidden(1, true);
            tree_->setColumnWidth(2, 130);
            tree_->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
            tree_->setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
            tree_->setMouseTracking(true);
        }
        layout->addWidget(tree_);
        summary_ = new QLabel(this);
        summary_->setWordWrap(true);
        summary_->setTextFormat(Qt::PlainText);
        summary_->setTextInteractionFlags(Qt::TextSelectableByKeyboard | Qt::TextSelectableByMouse);
        summary_->setFocusPolicy(Qt::StrongFocus);
        layout->addWidget(summary_);
        if (preview_) { summary_->hide(); }

        std::map<BindingSourceKind, QTreeWidgetItem*> groups;
        std::map<NodeId, QTreeWidgetItem*> producers;
        ResultNode* initial = nullptr;
        for (std::size_t i = 0; i < choices.size(); ++i) {
            const auto& [label, source] = choices[i];
            const auto kind = source_kind(source.source);
            auto*& group = groups[kind];
            if (!group) {
                group = preview_ && kind == BindingSourceKind::RunOutput ? tree_->invisibleRootItem()
                    : new QTreeWidgetItem(tree_, {category(kind)});
            }
            auto* parent = group;
            QString port_label = label;
            if (const auto* ref = std::get_if<OutputReference>(&source.source)) {
                const auto split = label.lastIndexOf(QStringLiteral(" → "));
                auto*& producer = producers[ref->node];
                if (!producer) {
                    auto module = label.left(split);
                    if (preview_) {
                        module.remove(QRegularExpression(QStringLiteral(" \\[[-a-fA-F0-9]+\\]$")));
                    }
                    producer = new QTreeWidgetItem(group, {module});
                    producer->setToolTip(0, label.left(split));
                }
                parent = producer;
                if (split >= 0) { port_label = label.mid(split + 3); }
                if (const auto* port = std::get_if<OutputId>(&ref->output); preview_ && port && port->text() == "elapsed_ms") {
                    port_label = tr("耗时 (ms)");
                }
            }
            const auto valid = [&](const DataType& type) {
                return std::holds_alternative<std::monostate>(accepts(kind, type, source.semantics));
            };
            auto* root = append(parent, port_label, static_cast<int>(i), {}, source.type, valid);
            if (!root) { continue; }
            if (source.semantics.unit != MeasurementUnit::Unspecified) {
                const auto unit = QStringLiteral(" · ") + unit_symbol(source.semantics.unit);
                if (preview_) { root->setToolTip(0, root->toolTip(0) + unit); }
                else { root->setText(1, root->text(1) + unit); }
            }

            if (current) {
                auto base = *current;
                std::visit([](auto& value) { if constexpr (requires { value.selector; }) { value.selector.clear(); } }, base);
                if (base == source.source) { initial = restore(root, binding_selector(*current)); }
            }
            if (preview_) {
                references_.emplace(root->root, source.source);
                show_values(root);
            }
        }
        if (preview_) {
            int height = 0;
            for (int i = 0; i < tree_->topLevelItemCount(); ++i) {
                auto* group = tree_->topLevelItem(i);
                group->setExpanded(true);
                group->setFlags(group->flags() & ~Qt::ItemIsSelectable);
                auto title = group->font(0);
                title.setBold(true);
                group->setFont(0, title);
                group->setSizeHint(0, {0, 28});
                height += 28 + group->childCount() * 32;
            }
            tree_->setFixedHeight(35 + std::clamp(height, 96, 320));
            const auto indices = [this] {
                // Only expanded array elements need the inline index editor.
                const bool visible = std::ranges::any_of(indices_, [](auto* item) {
                    for (auto* parent = item->parent(); parent; parent = parent->parent()) {
                        if (!parent->isExpanded()) { return false; }
                    }
                    return !item->isHidden();
                });
                tree_->setColumnHidden(1, !visible);
            };
            indices();
            connect(tree_, &QTreeWidget::itemExpanded, this, indices);
            connect(tree_, &QTreeWidget::itemCollapsed, this, indices);
        } else { tree_->expandToDepth(1); }
        connect(tree_, &QTreeWidget::currentItemChanged, this, [this](auto* current, auto* previous) {
            if (preview_) {
                const auto check = [](QTreeWidgetItem* item, Qt::CheckState state) {
                    if (item && item->data(0, Qt::CheckStateRole).isValid()) { item->setCheckState(0, state); }
                };
                check(previous, Qt::Unchecked);
                check(current, Qt::Checked);
            }
            notify_selection();
        });
        connect(search, &QLineEdit::textChanged, this, [this](const QString& query) {
            filter(tree_->invisibleRootItem(), query.trimmed(), false);
            if (auto* item = tree_->currentItem(); item && item->isHidden()) { tree_->setCurrentItem(nullptr); }
        });
        if (initial) { tree_->setCurrentItem(initial); tree_->scrollToItem(initial); }
        else { notify_selection(); }
    }
private:
    void show_values(ResultNode* item, Selector path = {}, bool valid = true)
    {
        valid &= item->valid_index;
        if (item->step) { path.push_back(*item->step); }
        if (item->selectable) {
            auto ref = references_.at(item->root);
            std::visit([&](auto& value) {
                if constexpr (requires { value.selector; }) { value.selector = path; }
            }, ref);
            const auto reading = valid ? preview_(ref) : QStringLiteral("—");
            item->setText(2, reading);
            auto font = item->font(2);
            font.setFamily(QStringLiteral("Consolas"));
            font.setPixelSize(13);
            item->setFont(2, font);
            item->setToolTip(2, reading);
            item->setTextAlignment(2, Qt::AlignRight | Qt::AlignVCenter);
        }
        for (int child = 0; child < item->childCount(); ++child) {
            show_values(static_cast<ResultNode*>(item->child(child)), path, valid);
        }
    }
    void index_changed(ResultNode* element)
    {
        if (preview_) {
            if (element->selectable) { tree_->setCurrentItem(element); }
            auto* root = element;
            while (root->parent() && root->parent()->type() == QTreeWidgetItem::UserType) {
                root = static_cast<ResultNode*>(root->parent());
            }
            show_values(root);
        }
        notify_selection();
    }
    ResultNode* append(QTreeWidgetItem* parent, const QString& label, int root, std::optional<SelectionStep> step,
        const DataType& type, const std::function<bool(const DataType&)>& valid)
    {
        auto* item = new ResultNode(parent, label, root, std::move(step), type);
        item->selectable = valid(type);
        if (type.kind() == TypeKind::List) {
            if (auto* element = append(item, tr("数组元素"), root, ElementSelection{0}, *type.element_type(), valid)) {
                auto* box = new QWidget(tree_);
                auto* row = new QHBoxLayout(box);
                row->setContentsMargins(0, 0, 0, 0);
                auto* index = new QLineEdit(QStringLiteral("0"), box);
                index->setObjectName("bindingElementIndex");
                index->setAccessibleName(tr("从 0 开始的下标"));
                index->setValidator(new QRegularExpressionValidator(QRegularExpression(QStringLiteral("[0-9]+")), index));
                if (preview_) {
                    indices_.push_back(element);
                    row->setContentsMargins(1, 3, 1, 3);
                    row->setSpacing(3);
                    index->setMinimumWidth(32);
                    index->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
                }
                row->addWidget(index);
                connect(index, &QLineEdit::textEdited, this, [this, element](const QString& text) {
                    bool ok{};
                    auto n = text.toULongLong(&ok);
                    element->valid_index = ok && n <= std::numeric_limits<std::size_t>::max();
                    if (element->valid_index) { element->step = ElementSelection{static_cast<std::size_t>(n)}; }
                    index_changed(element);
                });
                if (pick_index_) {
                    auto* pick = new QPushButton(tr("订阅…"), box);
                    pick->setToolTip(tr("选择整数结果作为下标"));
                    if (preview_) {
                        pick->setText({});
                        pick->setIcon(prototype_icon("Link2", QColor("#bf845b")));
                        pick->setFixedSize(24, 26);
                        pick->setAccessibleName(pick->toolTip());
                        pick->setAutoDefault(false);
                    }
                    row->addWidget(pick);
                    connect(pick, &QPushButton::clicked, this, [this, element, index] {
                        const auto* previous = std::get_if<DynamicElementSelection>(&*element->step);
                        if (auto source = pick_index_(this, previous ? &previous->source : nullptr)) {
                            element->step = DynamicElementSelection{std::move(*source)};
                            element->valid_index = true;
                            index->clear();
                            index->setPlaceholderText(tr("已订阅"));
                            index_changed(element);
                        }
                    });
                }
                tree_->setItemWidget(element, 1, box);
            }
        }
        for (const auto& field : type.selectable_fields()) {
            append(item, binding_field_label(field.id), root, FieldSelection{field.id}, field.type, valid);
        }
        if (!item->selectable && item->childCount() == 0) { delete item; return nullptr; }
        if (preview_) {
            item->setSizeHint(0, {0, 32});
            item->setToolTip(0, label + QStringLiteral(" · ") + type_label(type));
            item->setFlags(item->flags() & ~Qt::ItemIsUserCheckable);
            if (item->selectable) { item->setCheckState(0, Qt::Unchecked); }
            else { item->setFlags(item->flags() & ~Qt::ItemIsSelectable); }
        } else { item->setText(1, type_label(type)); }
        return item;
    }
    ResultNode* restore(ResultNode* node, const Selector* path)
    {
        if (!path) { return node; }
        for (const auto& step : *path) {
            if (std::holds_alternative<DynamicElementSelection>(step) && !pick_index_) { return nullptr; }
            ResultNode* next{};
            for (int i = 0; i < node->childCount(); ++i) {
                auto* child = static_cast<ResultNode*>(node->child(i));
                if (*child->step == step || (!std::holds_alternative<FieldSelection>(step)
                    && std::holds_alternative<ElementSelection>(*child->step))) { next = child; break; }
            }
            if (!next) { return nullptr; }
            next->step = step;
            if (auto* box = tree_->itemWidget(next, 1)) {
                auto* index = box->findChild<QLineEdit*>();
                if (const auto* fixed = std::get_if<ElementSelection>(&step)) { index->setText(QString::number(fixed->index)); }
                else { index->clear(); index->setPlaceholderText(tr("已订阅")); }
            }
            node->setExpanded(true);
            node = next;
        }
        return node;
    }
    bool filter(QTreeWidgetItem* node, const QString& query, bool inherited)
    {
        const bool match = inherited || (!query.isEmpty() && node->text(0).contains(query, Qt::CaseInsensitive));
        bool visible = query.isEmpty() || match;
        for (int i = 0; i < node->childCount(); ++i) { visible |= filter(node->child(i), query, match); }
        node->setHidden(!visible);
        if (!query.isEmpty() && visible && !match) { node->setExpanded(true); }
        return visible;
    }
    void notify_selection()
    {
        auto* selected = tree_->currentItem();
        if (!selected || selected->type() != QTreeWidgetItem::UserType) {
            summary_->setText(tr("请选择一个适用于目标的结果或字段。"));
            changed_(-1, {}, nullptr);
            return;
        }
        const auto* result = static_cast<ResultNode*>(selected);
        bool valid = result->selectable;
        Selector path;
        QStringList names;
        for (auto* item = selected; item; item = item->parent()) {
            auto name = item->text(0);
            if (item->type() == QTreeWidgetItem::UserType) {
                auto* entry = static_cast<ResultNode*>(item);
                valid &= entry->valid_index;
                if (entry->step) {
                    path.push_back(*entry->step);
                    if (const auto* fixed = std::get_if<ElementSelection>(&*entry->step)) { name = tr("元素[%1]").arg(fixed->index); }
                    if (std::holds_alternative<DynamicElementSelection>(*entry->step)) { name = tr("元素[订阅下标]"); }
                }
            }
            if (item->parent()) { names.prepend(name); }
        }
        std::ranges::reverse(path);
        const auto type = type_label(result->value_type);
        const auto state = valid ? type : !result->selectable ? tr("%1 · 此类型与目标不匹配，请展开选择字段").arg(type)
                                                             : tr("请输入有效的数组下标");
        summary_->setText(names.join(QStringLiteral(" → ")) + QStringLiteral(" · ") + state);
        changed_(result->root, path, valid ? &result->value_type : nullptr);
    }
    QTreeWidget* tree_{};
    QLabel* summary_{};
    PickIndex pick_index_;
    TreeSelectionChanged changed_;
    SourcePreview preview_;
    std::map<int, BindingSource> references_;
    std::vector<QTreeWidgetItem*> indices_;
};
} // namespace

QWidget* binding_result_tree(QWidget* owner, const SourceChoices& choices, const CheckSource& accepts,
    const PickIndex& pick_index, const BindingSource* current, const TreeSelectionChanged& changed, const SourcePreview& preview, QLineEdit* search)
{ return new SourceTree(owner, choices, accepts, pick_index, current, changed, preview, search); }
} // namespace visionpro::ui
