#include "module_display_settings.hpp"
#include "formatting_display.hpp"
#include "image_output_settings.hpp"
#include "image_source_fields.hpp"
#include "toolbox_catalog.hpp"
#include "prototype_icons.hpp"

#include <QAction>
#include <QCheckBox>
#include <QColorDialog>
#include <QCoreApplication>
#include <QDoubleSpinBox>
#include <QGridLayout>
#include <QHeaderView>
#include <QIntValidator>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QMouseEvent>
#include <QPainter>
#include <QPushButton>
#include <QScreen>
#include <QTimer>
#include <QToolButton>
#include <QTreeWidget>
#include <QVBoxLayout>

#include <algorithm>
#include <cmath>
#include <limits>

namespace visionpro::ui {
namespace {
using namespace core;
using namespace workflow;

class TextVisibility final : public QCheckBox {
public:
    using QCheckBox::QCheckBox;
    QSize sizeHint() const override { return {29, 26}; }
    bool hitButton(const QPoint& pos) const override { return rect().contains(pos); }

protected:
    void paintEvent(QPaintEvent*) override
    {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        const bool active = isEnabled() && (hasFocus() || underMouse());
        if (active) { painter.fillRect(rect(), QColor(0xfff4e7)); }
        (active ? highlighted_ : normal_).paint(&painter, QRect(5, 3, 19, 19), Qt::AlignCenter,
            isEnabled() ? QIcon::Normal : QIcon::Disabled);
        if (!isChecked()) {
            painter.translate(width() / 2., height() / 2.);
            painter.rotate(-45);
            painter.fillRect(QRectF(-10, -1.9, 20, 1.8), Qt::white);
            painter.fillRect(QRectF(-10, -.9, 20, 1.8), active ? QColor(0xdf700c) : QColor(0x717981));
        }
    }

private:
    const QIcon normal_ = prototype_icon("Eye", QColor(0x717981));
    const QIcon highlighted_ = prototype_icon("Eye", QColor(0xdf700c));
};

// Keep the icon inside the input border without relying on the platform's
// private clear-button geometry. A bound position also opens on its text.
class FieldButton final : public QToolButton {
public:
    FieldButton(QLineEdit* field, const QString& id, const QString& title, const QString& icon, int side, QMenu* menu)
        : QToolButton(field), field_(field), menu_(menu),
          normal_(prototype_icon(icon, QColor(icon == "ChevronDown" ? 0x717981 : 0xb8794b))),
          highlighted_(prototype_icon(icon, QColor(0xdf700c)))
    {
        auto* action = new QAction(title, field);
        action->setObjectName(id);
        setDefaultAction(action);
        setAccessibleName(title);
        setFixedSize(29, 26);
        setIconSize({side, side});
        setFocusPolicy(Qt::NoFocus);
        setCursor(Qt::PointingHandCursor);
        field->setTextMargins(0, 0, width(), 0);
        if (field->isReadOnly()) { field->setCursor(Qt::PointingHandCursor); }
        field->installEventFilter(this);
        connect(menu, &QMenu::aboutToShow, this, [this] { update(); });
        connect(menu, &QMenu::aboutToHide, this, [this] { update(); });
    }
protected:
    bool eventFilter(QObject* watched, QEvent* event) override
    {
        if (watched == field_ && event->type() == QEvent::Resize) {
            move(field_->width() - width() - 1, (field_->height() - height()) / 2);
        } else if (watched == field_ && event->type() == QEvent::MouseButtonRelease && field_->isReadOnly()
            && static_cast<QMouseEvent*>(event)->button() == Qt::LeftButton) {
            click();
            return true;
        }
        return QToolButton::eventFilter(watched, event);
    }
    void paintEvent(QPaintEvent*) override
    {
        QPainter painter(this);
        const bool active = underMouse() || field_->isReadOnly() || menu_->isVisible();
        if (active) { painter.fillRect(rect(), QColor(0xfff4e7)); }
        const auto side = iconSize().width();
        (active ? highlighted_ : normal_).paint(&painter,
            QRect((width() - side) / 2, (height() - side) / 2, side, side));
    }
private:
    QLineEdit* field_;
    QMenu* menu_;
    QIcon normal_, highlighted_;
};

using Field = DisplayField;

bool has_numeric(const DataType& type)
{
    if (type.element_type()) { return has_numeric(*type.element_type()); }
    if (type.kind() == TypeKind::Int64 || type.kind() == TypeKind::Float64) { return true; }
    return std::ranges::any_of(type.selectable_fields(), [](const FieldSchema& field) { return has_numeric(field.type); });
}

std::vector<Field> display_fields(const Workflow& flow, const Node& node, const ToolDescriptor& tool,
    const ToolRegistry& registry)
{
    std::vector<Field> fields;
    const auto populate = [&](const Node& source, const auto& ports) {
        const auto ordinal = std::ranges::find(flow.nodes, source.id, &Node::id) - flow.nodes.begin() + 1;
        const auto group = QStringLiteral("%1 %2").arg(ordinal).arg(QString::fromStdString(source.name));
        const bool own = source.id == node.id;
        for (const auto& port : ports) {
            const auto key = port.id.text();
            const auto name = key == "result_text" ? QObject::tr("结果（STRING）")
                : key == "result_int" ? QObject::tr("结果（INT）")
                : key == "elapsed_ms" ? QObject::tr("耗时（ms）") : display_field(QString::fromStdString(port.display_name));
            const auto* type = &port.type;
            while (type->element_type()) { type = type->element_type(); }
            const auto kind = type->kind();
            const auto label = kind == TypeKind::Int64 ? "int" : kind == TypeKind::Float64 ? "float"
                : kind == TypeKind::String ? "string" : kind == TypeKind::Bool ? "bool" : kind == TypeKind::Enum ? "enum" : "";
            const bool scalar = *label != '\0';
            const bool numeric = has_numeric(port.type);
            if (!scalar && !numeric) { continue; }
            const bool list = port.type.kind() == TypeKind::List;
            const auto text = scalar ? QString::fromLatin1(label) : QObject::tr("记录");
            if (is_condition_detection(&source) && (key == "condition_results" || key == "condition_statuses")) {
                const auto* rows = source_value(source, "conditions");
                if (const auto* entries = rows ? rows->elements() : nullptr) {
                    for (std::size_t i = 0; i < entries->size(); ++i) {
                        fields.push_back({group, name + QStringLiteral("[%1]").arg(i), text,
                            {flow.id, source.id, port.id, {ElementSelection{i}}}, own, numeric, false});
                    }
                }
            }
            fields.push_back({group, name, list ? text + "[]" : text, {flow.id, source.id, port.id, {}},
                own, numeric, !scalar || list || port.type.kind() == TypeKind::Optional, !scalar});
        }
    };
    populate(node, tool.outputs);
    // The display form presents the two results first, followed by each
    // condition's result/status pair. Keep whole arrays available afterwards.
    std::ranges::stable_sort(fields, {}, [](const Field& field) -> std::size_t {
        const auto key = std::get<OutputId>(field.source.output).text();
        if (key == "result_text") { return 0; }
        if (key == "result_int") { return 1; }
        if (key == "module_status") { return 2; }
        if (key == "elapsed_ms") { return 3; }
        if (field.source.selector.empty()) { return std::numeric_limits<std::size_t>::max(); }
        return 4 + std::get<ElementSelection>(field.source.selector.front()).index * 2 + (key == "condition_statuses");
    });
    const auto previous = preceding_nodes(flow, node.id);
    for (const auto& source : flow.nodes) {
        if (!previous.contains(source.id)) { continue; }
        const auto* config = std::get_if<ToolConfiguration>(&source.configuration);
        const auto* known = config ? registry.find_descriptor(config->type) : nullptr;
        if (known && known->config_version == config->config_version) {
            populate(source, specialize_tool(*known, source).outputs);
        } else if (const auto* group = std::get_if<GroupConfiguration>(&source.configuration)) {
            populate(source, group->interface.outputs);
        }
    }
    return fields;
}

// Commands remain QActions. The popup presents them in a scrollable list so
// the search field stays visible even for modules with many outputs.
class FieldMenu final : public QMenu {
public:
    FieldMenu(QLineEdit* owner, const QString& id) : QMenu(owner), field_(owner)
    {
        setObjectName(id);
        auto* panel = new QWidget(this);
        panel->setObjectName("conditionFieldPanel");
        panel->setStyleSheet(QStringLiteral(
            "QWidget#conditionFieldPanel { background:white; border:1px solid #a9aeb6; border-radius:2px; }"
            "QTreeWidget { background:white; color:#29323d; font-size:13px; border:none; border-top:1px solid #dadce0;"
            " padding:3px 0; outline:none; }"
            "QTreeWidget::item { height:29px; border:0; padding:0 5px; }"
            "QTreeWidget::item:hover, QTreeWidget::item:selected { background:#ffeddb; color:#6a3304; }"));
        auto* frame = new QVBoxLayout(this);
        frame->setContentsMargins(0, 0, 0, 0);
        frame->addWidget(panel);
        auto* layout = new QVBoxLayout(panel);
        layout->setContentsMargins(1, 1, 1, 1);
        layout->setSpacing(0);
        auto* bar = new QHBoxLayout;
        bar->setContentsMargins(9, 6, 9, 6);
        bar->setSpacing(6);
        auto* icon = new QLabel(panel);
        icon->setPixmap(prototype_icon("Search", QColor(0x717880)).pixmap(15));
        bar->addWidget(icon);
        search_ = new QLineEdit(panel);
        search_->setObjectName(id + "Search");
        search_->setPlaceholderText(tr("搜索模块或字段"));
        search_->setAccessibleName(tr("搜索字段"));
        search_->setFixedHeight(26);
        search_->setStyleSheet("QLineEdit { font-size:13px; color:#29323d; background:white; border:1px solid #c7cbd1;"
            " border-radius:2px; padding:0 6px; } QLineEdit:focus { border-color:#ee8a37; }");
        bar->addWidget(search_, 1);
        layout->addLayout(bar);
        tree_ = new QTreeWidget(panel);
        tree_->setHeaderHidden(true);
        tree_->setColumnCount(2);
        tree_->setIndentation(15);
        tree_->setMouseTracking(true);
        tree_->setUniformRowHeights(true);
        tree_->setExpandsOnDoubleClick(false);
        tree_->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        tree_->header()->setStretchLastSection(false);
        tree_->header()->setSectionResizeMode(0, QHeaderView::Stretch);
        tree_->setColumnWidth(1, 80);
        layout->addWidget(tree_);
        empty_ = new QTreeWidgetItem(tree_, {tr("无匹配字段")});
        empty_->setHidden(true);
        empty_->setFlags(Qt::ItemIsEnabled);
        connect(search_, &QLineEdit::textChanged, this, [this] { filter(); });
        connect(search_, &QLineEdit::returnPressed, this, [this] {
            for (auto* group : groups_) {
                if (group->isHidden() || !group->isExpanded()) { continue; }
                for (int i = 0; i < group->childCount(); ++i) {
                    if (!group->child(i)->isHidden()) { choose(group->child(i)); return; }
                }
            }
        });
        connect(tree_, &QTreeWidget::itemClicked, this, [this](QTreeWidgetItem* item) {
            if (item->childCount()) { item->setExpanded(!item->isExpanded()); }
            else { choose(item); }
        });
        connect(tree_, &QTreeWidget::itemActivated, this, [this](QTreeWidgetItem* item) { choose(item); });
    }

    QAction* append(const QString& group, const QString& name, const QString& type)
    {
        auto* command = addAction(name);
        auto* item = new QTreeWidgetItem({name, type});
        item->setData(0, Qt::UserRole, QVariant::fromValue(command));
        if (group.isEmpty()) {
            tree_->insertTopLevelItem(0, item);
            item->setFirstColumnSpanned(true);
            item->setForeground(0, QColor(0x86551e));
        } else {
            if (groups_.isEmpty() || groups_.last()->text(0) != group) {
                auto* section = new QTreeWidgetItem(tree_, {group});
                section->setFirstColumnSpanned(true);
                section->setBackground(0, QColor(0xf6f7f8));
                auto font = tree_->font();
                font.setWeight(QFont::Medium);
                section->setFont(0, font);
                groups_.append(section);
            }
            groups_.last()->addChild(item);
            item->setToolTip(0, group + u'.' + name);
            item->setForeground(1, QColor(0x707983));
            item->setTextAlignment(1, Qt::AlignRight | Qt::AlignVCenter);
            QFont font("Consolas");
            font.setPixelSize(12);
            item->setFont(1, font);
        }
        connect(command, &QAction::triggered, this, &QMenu::hide);
        return command;
    }

    void open()
    {
        search_->clear();
        filter();
        const auto screen = field_->screen()->availableGeometry().adjusted(8, 8, -8, -8);
        const auto top = field_->mapToGlobal(QPoint{});
        const auto below = screen.bottom() - top.y() - field_->height();
        const auto above = top.y() - screen.top();
        const bool up = below < 260 && above > below;
        const int width = std::clamp(field_->width(), 275, 352);
        const int height = std::clamp(up ? above - 3 : below - 3, 125, 320);
        setFixedSize(width, height);
        popup(QPoint(std::max(screen.left(), top.x() + field_->width() - width),
            top.y() + (up ? -height - 2 : field_->height() + 2)));
        search_->setFocus(Qt::PopupFocusReason);
    }

protected:
    void keyPressEvent(QKeyEvent* event) override
    {
        if (event->key() == Qt::Key_Return && activeAction()) { activeAction()->trigger(); return; }
        if (!tree_->hasFocus() && (event->key() == Qt::Key_Down || event->key() == Qt::Key_Up)) {
            tree_->setFocus();
            QCoreApplication::sendEvent(tree_, event);
            return;
        }
        QMenu::keyPressEvent(event);
    }
private:
    void choose(QTreeWidgetItem* item)
    {
        if (!isVisible()) { return; }
        if (auto* action = item->data(0, Qt::UserRole).value<QAction*>()) { action->trigger(); }
    }
    void filter()
    {
        const auto text = search_->text().trimmed();
        int count = 0;
        for (auto* group : groups_) {
            const int prior = count;
            for (int i = 0; i < group->childCount(); ++i) {
                auto* item = group->child(i);
                const bool match = item->toolTip(0).contains(text, Qt::CaseInsensitive);
                item->setHidden(!match);
                if (match) { ++count; }
            }
            group->setHidden(prior == count);
            group->setExpanded(!text.isEmpty() || group == groups_.first() || groups_.size() < 3);
        }
        empty_->setHidden(count != 0);
        tree_->scrollToTop();
    }
    QLineEdit *field_, *search_;
    QTreeWidget* tree_;
    QTreeWidgetItem* empty_;
    QList<QTreeWidgetItem*> groups_;
};

// A field keeps its original source even when a module is renamed. Old
// prefix/whole-caption configurations are converted only after a text edit.
class CaptionEditor final : public QLineEdit {
public:
    CaptionEditor(QWidget* owner, const TextDisplayItem& display, const module_display::Text& spec, const std::vector<Field>& options,
        const DisplaySourceLabel& label, std::function<void(const ModuleDisplayChange&)> edit)
        : QLineEdit(owner), spec_(spec), menu_(new FieldMenu(this, QString::fromLatin1(spec.prefix) + "Fields")),
          fields_(display.fields), edit_(std::move(edit))
    {
        setObjectName(spec.caption_widget);
        setPlaceholderText(tr("输入文字或订阅字段"));
        setToolTip(tr("输入文字，或输入 { 选择模块字段"));
        menu_->setAccessibleName(tr("订阅文本内容"));
        auto caption = QString::fromStdString(display.caption);
        if (display.caption_source) { caption = token(label(*display.caption_source), *display.caption_source); }
        for (const auto& option : options) {
            if (option.record) { continue; }
            const auto placeholder = token(option.own && &spec == &module_display::condition_text
                ? option.name : option.group + u'.' + option.name, option.source);
            const auto* port = std::get_if<OutputId>(&option.source.output);
            if (option.own && port && port->text() == "result_text" && display.append_judgement && !display.caption_source) {
                caption += placeholder;
            }
            auto* action = menu_->append(option.group, option.name, option.type);
            action->setData(placeholder);
            connect(action, &QAction::triggered, this, [this, placeholder] { insert_field_at_cursor(placeholder); });
        }
        setText(caption);
        auto* open = (new FieldButton(this, QString::fromLatin1(spec.prefix) + "InsertField",
            tr("在光标处订阅字段"), "ChevronDown", 16, menu_))->defaultAction();
        open->setToolTip(tr("插入本模块或上游字段"));
        connect(open, &QAction::triggered, this, &CaptionEditor::show_fields);
        if (&spec_ == &module_display::format_text) {
            connect(this, &QLineEdit::textChanged, this, &CaptionEditor::write_caption);
        }
        connect(this, &QLineEdit::editingFinished, this, [this] {
            if (!menu_->isVisible()) { commit(); }
        });
    }

protected:
    void hideEvent(QHideEvent* event) override
    {
        // Switching tabs may hide a line edit while a popup owns the focus.
        commit();
        QLineEdit::hideEvent(event);
    }

    void keyPressEvent(QKeyEvent* event) override
    {
        if (event->text() == QStringLiteral("{") || event->key() == Qt::Key_Down) { show_fields(); return; }
        QLineEdit::keyPressEvent(event);
    }

private:
    void commit()
    {
        if (!isModified() || &spec_ == &module_display::format_text) { return; }
        setModified(false);
        write_caption();
    }
    void write_caption()
    {
        edit_([this](ModuleDisplayConfig& draft) {
            auto& display = module_display::edit_text(draft, spec_);
            display.caption = text().toStdString();
            display.caption_source.reset();
            display.append_judgement = false;
            display.fields.clear();
            for (const auto& field : fields_) {
                if (display.caption.find(field.token) != std::string::npos) { display.fields.push_back(field); }
            }
        });
    }

    void show_fields()
    {
        position_ = hasSelectedText() ? selectionStart() : cursorPosition();
        length_ = selectionLength();
        if (length_ == 0 && position_ > 0) {
            const auto left = text().left(position_);
            const auto start = left.lastIndexOf(u'{');
            if (start > left.lastIndexOf(u'}')) {
                const auto end = text().indexOf(u'}', position_);
                const auto next = text().indexOf(u'{', position_);
                length_ = static_cast<int>((end >= 0 && (next < 0 || end < next) ? end + 1 : position_) - start);
                position_ = static_cast<int>(start);
            }
        }
        menu_->open();
    }

    void insert_field_at_cursor(const QString& placeholder)
    {
        setFocus();
        setSelection(position_, length_);
        insert(placeholder);
        const int cursor = cursorPosition();
        setModified(true);
        commit();
        // The undo command schedules a replacement of the inspector page.
        auto* dialog = window();
        QTimer::singleShot(0, dialog, [dialog, cursor, id = objectName()] {
            auto* field = dialog->findChild<QLineEdit*>(id);
            if (!field || !field->isVisible()) { return; }
            field->setFocus(Qt::OtherFocusReason);
            field->setCursorPosition(cursor);
        });
    }
    QString token(QString label, const IndexOutputReference& source)
    {
        const auto existing = std::ranges::find(fields_, source, &DisplayTextField::source);
        if (existing != fields_.end()) { return QString::fromStdString(existing->token); }
        label.replace(u'{', u'｛').replace(u'}', u'｝');
        auto placeholder = u'{' + label + u'}';
        for (int index = 2; std::ranges::find(fields_, placeholder.toStdString(), &DisplayTextField::token) != fields_.end(); ++index) {
            placeholder = QStringLiteral("{%1 #%2}").arg(label).arg(index);
        }
        fields_.push_back({placeholder.toStdString(), source});
        return placeholder;
    }
    const module_display::Text& spec_;
    FieldMenu* menu_;
    std::vector<DisplayTextField> fields_;
    std::function<void(const ModuleDisplayChange&)> edit_;
    int position_{}, length_{};
};

void set_swatch(QPushButton& button, const QColor& color)
{
    QPixmap swatch(24, 20);
    swatch.fill(color);
    QPainter painter(&swatch);
    painter.setPen(QColor(0, 0, 0, 17));
    painter.drawRect(swatch.rect().adjusted(0, 0, -1, -1));
    painter.end();
    button.setIcon(QIcon(swatch));
    button.setIconSize(swatch.size());
    button.setText(QStringLiteral("  %1, %2, %3").arg(color.red()).arg(color.green()).arg(color.blue()));
}
} // namespace

void condition_display_settings(QVBoxLayout& page, const TextDisplayItem& display, const Node& node,
    const ToolDescriptor& tool, const Workflow& flow, const ToolRegistry& registry, const DisplaySourcePicker& pick,
    const DisplaySourceLabel& label, const std::function<void(const ModuleDisplayChange&)>& edit)
{
    result_text_settings(page, display, module_display::condition_text, display_fields(flow, node, tool, registry),
        pick, label, edit);
}

void result_text_settings(QVBoxLayout& page, const TextDisplayItem& display, const module_display::Text& spec,
    const std::vector<DisplayField>& options, const DisplaySourcePicker& pick, const DisplaySourceLabel& label,
    const std::function<void(const ModuleDisplayChange&)>& edit, QLabel* warning)
{
    const bool format = &spec == &module_display::format_text;
    const auto prefix = QString::fromLatin1(spec.prefix);
    const auto modify = [edit, &spec](const auto& change) {
        edit([&](ModuleDisplayConfig& draft) { change(module_display::edit_text(draft, spec)); });
    };
    page.setContentsMargins(0, 0, 0, 0);
    page.setAlignment(Qt::Alignment{});
    auto* body = new QWidget(page.parentWidget());
    body->setObjectName(prefix + "Display");
    body->setStyleSheet(QStringLiteral(
        "QWidget#%1 { background:white; }"
        "QWidget#%1 QLabel { color:#39414c; font-size:14px; }"
        "QWidget#%1 QLabel[heading=true] { color:#2b333d; font-weight:bold; }"
        "QWidget#%1 QLineEdit, QWidget#%1 QDoubleSpinBox, QWidget#%1 QPushButton {"
        " border:1px solid #c7cbd1; border-radius:2px; padding:0px 6px; color:#313b4c; background:white; font-size:14px; }"
        "QWidget#%1 QDoubleSpinBox QLineEdit { border:none; padding:0; }"
        "QWidget#%1 QPushButton { text-align:left; padding:0 5px; }"
        "QWidget#%1 QLineEdit:read-only { color:#56647b; }"
        "QWidget#%1 QLineEdit:hover, QWidget#%1 QDoubleSpinBox:hover,"
        "QWidget#%1 QLineEdit:focus, QWidget#%1 QDoubleSpinBox:focus,"
        "QWidget#%1 QPushButton:hover, QWidget#%1 QPushButton:focus { border-color:#ee8a37; }")
        .arg(body->objectName()));
    page.addWidget(body);
    auto* form = new QGridLayout(body);
    form->setContentsMargins(22, 14, 22, 25);
    form->setSpacing(0);
    form->setColumnMinimumWidth(0, 16);
    form->setColumnMinimumWidth(1, 127);
    form->setColumnStretch(2, 1);
    form->setColumnMinimumWidth(3, 12);
    int row = 0;
    const auto heading = [&](const QString& title) {
        auto* section = new QLabel(title, body);
        section->setProperty("heading", true);
        section->setFixedHeight(23);
        form->addWidget(section, row++, 0, 1, 4);
        form->setRowMinimumHeight(row++, 7);
    };
    const auto add = [&](const QString& title, QWidget* control, Qt::Alignment alignment = {}) {
        auto* name = new QLabel(title, body);
        name->setBuddy(control);
        control->setAccessibleName(title);
        const bool visibility = alignment.testFlag(Qt::AlignLeft);
        if (visibility) { control->setFixedSize(29, 26); }
        else { control->setFixedHeight(31); }
        form->setRowMinimumHeight(row, visibility ? 27 : 31);
        form->addWidget(name, row, 1);
        form->addWidget(control, row++, 2, alignment);
        if (!visibility) { form->setRowMinimumHeight(row++, 5); }
    };
    heading(QObject::tr("图像显示"));
    auto* visible = new TextVisibility(body);
    visible->setObjectName(format ? "formatVisible" : "conditionText");
    visible->setChecked(display.layer.visible);
    visible->setToolTip(visible->isChecked() ? QObject::tr("隐藏文本") : QObject::tr("显示文本"));
    QObject::connect(visible, &QCheckBox::toggled, visible, [modify, visible](bool state) {
        visible->setToolTip(state ? QObject::tr("隐藏文本") : QObject::tr("显示文本"));
        modify([&](auto& item) { item.layer.visible = state; });
    });
    add(QObject::tr("文本"), visible, Qt::AlignLeft);
    visible->setAccessibleName(QObject::tr("文本可见性"));
    auto* separator = new QWidget(body);
    separator->setFixedHeight(1);
    separator->setStyleSheet("background:#dadde0;");
    form->setRowMinimumHeight(row++, 11);
    form->addWidget(separator, row++, 0, 1, 4);
    form->setRowMinimumHeight(row++, 14);
    heading(QObject::tr("文本显示"));
    auto* caption = new CaptionEditor(body, display, spec, options, label, edit);
    add(QObject::tr("内容"), caption);
    const auto color = [&](const QString& title, const char* id, std::string DisplayItemStyle::* member) {
        auto* field = new QPushButton(body);
        field->setObjectName(prefix + id);
        field->setAutoDefault(false);
        const auto& style = display.layer.style;
        const auto& current = style.*member;
        const auto& fallback = spec.initial.style.*member;
        auto initial = QColor(QString::fromStdString(current.empty() ? fallback : current));
        set_swatch(*field, initial);
        QObject::connect(field, &QPushButton::clicked, field, [field, initial, title, modify, member, format]() mutable {
            const auto next = format ? formatting_display_color(field, title, initial) : QColorDialog::getColor(initial, field, title);
            if (!next.isValid() || next == initial) { return; }
            initial = next;
            set_swatch(*field, next);
            modify([&](auto& item) { item.layer.style.*member = next.name().toUpper().toStdString(); });
        });
        add(title, field);
    };
    color(QObject::tr("OK颜色"), "OkColor", &DisplayItemStyle::ok_color);
    color(QObject::tr("NG颜色"), "NgColor", &DisplayItemStyle::ng_color);
    const auto numeric = [&](const QString& title, const char* id, double value, bool opacity) {
        auto* spin = new QDoubleSpinBox(body);
        spin->setObjectName(prefix + id);
        spin->setRange(opacity ? 0 : 1, opacity ? 1 : (format ? 4096 : 512));
        spin->setSingleStep(opacity ? .05 : 1.);
        spin->setButtonSymbols(QAbstractSpinBox::NoButtons);
        spin->setKeyboardTracking(false);
        spin->setValue(value);
        QObject::connect(spin, &QDoubleSpinBox::valueChanged, spin, [modify, opacity, spin](double number) {
            if (!opacity && number != std::round(number)) { spin->setValue(std::round(number)); return; }
            modify([&](auto& item) {
                if (opacity) { item.layer.style.opacity = qRound(number * 100.); }
                else { item.font_size = qRound(number); }
            });
        });
        add(title, spin);
    };
    numeric(QObject::tr("字号"), "FontSize", display.font_size, false);
    numeric(QObject::tr("透明度"), "Opacity", display.layer.style.opacity / 100., true);
    const auto axis = [&](const QString& title, const QString& id, int TextDisplayItem::* member,
        std::optional<IndexOutputReference> TextDisplayItem::* source) {
        const auto bound = display.*source;
        auto* field = new QLineEdit(body);
        field->setObjectName(id);
        field->setReadOnly(bound.has_value());
        field->setText(bound ? label(*bound) : QString::number(display.*member));
        field->setToolTip(bound ? field->text() : QObject::tr("自底图左上角起的像素坐标"));
        if (!bound || format) {
            auto* validator = new QIntValidator(format ? std::numeric_limits<int>::min() : 0,
                std::numeric_limits<int>::max(), field);
            auto locale = QLocale::c();
            locale.setNumberOptions(QLocale::RejectGroupSeparator);
            validator->setLocale(locale);
            field->setValidator(validator);
            const auto update = [field, modify, member, format] {
                if (field->isReadOnly() || !field->hasAcceptableInput() || (!format && !field->isModified())) { return; }
                if (!format) { field->setModified(false); }
                modify([&](auto& item) { item.*member = field->text().toInt(); });
            };
            if (format) { QObject::connect(field, &QLineEdit::textChanged, field, update); }
            else { QObject::connect(field, &QLineEdit::editingFinished, field, update); }
        }
        auto* menu = new FieldMenu(field, id + "Fields");
        menu->setAccessibleName(QObject::tr("订阅%1").arg(title));
        auto* manual = menu->append({}, QObject::tr("手动输入"), {});
        QObject::connect(manual, &QAction::triggered, field, [field, id, modify, source, member, format] {
            auto* dialog = field->window();
            if (field->isReadOnly()) {
                int value = 0;
                modify([&](auto& item) { (item.*source).reset(); value = item.*member; });
                if (format) {
                    field->setText(QString::number(value));
                    field->setReadOnly(false);
                    field->setCursor(Qt::IBeamCursor);
                    field->setToolTip(QObject::tr("自底图左上角起的像素坐标"));
                }
            }
            QTimer::singleShot(0, dialog, [dialog, id] {
                if (auto* input = dialog->findChild<QLineEdit*>(id)) { input->setFocus(); }
            });
        });
        for (const auto& option : options) {
            if (!option.numeric) { continue; }
            auto* action = menu->append(option.group, option.name, option.type);
            if (bound && *bound == option.source) {
                field->setText(option.group + u'.' + option.name);
                field->setToolTip(field->text());
                field->setCursorPosition(0);
            }
            QObject::connect(action, &QAction::triggered, field,
                [field, ref = option.source, composite = option.composite, bound, modify, source, pick, format,
                    name = option.group + u'.' + option.name] {
                    std::optional<IndexOutputReference> next{ref};
                    if (composite) {
                        // Preserve the existing selector editor for record fields and variable-size arrays.
                        const bool same = bound && bound->node == ref.node && bound->output == ref.output;
                        next = pick(field, same ? bound : next, false);
                    }
                    if (!next) { return; }
                    modify([&](auto& item) { item.*source = next; });
                    if (format) {
                        field->setReadOnly(true);
                        field->setCursor(Qt::PointingHandCursor);
                        field->setText(name);
                        field->setToolTip(name);
                        field->setCursorPosition(0);
                    }
                });
        }
        auto* link = new FieldButton(field, id + ".source", menu->accessibleName(), "Link2", 17, menu);
        QObject::connect(link->defaultAction(), &QAction::triggered, menu, &FieldMenu::open);
        add(title, field);
    };
    axis(QObject::tr("位置X"), prefix + "TextX", &TextDisplayItem::text_x, &TextDisplayItem::text_x_source);
    axis(QObject::tr("位置Y"), prefix + "TextY", &TextDisplayItem::text_y, &TextDisplayItem::text_y_source);
    if (warning) { form->addWidget(warning, row++, 1, 1, 2); }
    form->setRowStretch(row, 1);
}
} // namespace visionpro::ui
