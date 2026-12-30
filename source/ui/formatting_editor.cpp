#include "formatting_editor.hpp"
#include "formatting_part_dialog.hpp"
#include "prototype_icons.hpp"
#include "workspace_style.hpp"

#include <QComboBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QMessageBox>
#include <QMouseEvent>
#include <QPointer>
#include <QPushButton>
#include <QScrollArea>
#include <QScrollBar>
#include <QShortcut>
#include <QSignalBlocker>
#include <QStyle>
#include <QTimer>
#include <QVBoxLayout>
#include <algorithm>
#include <set>

namespace visionpro::ui {
namespace {
using namespace tools::formatting;
constexpr const char* endings[] = {"", "\\r", "\\n", "\\r\\n"};

template<class Visit>
void each_input(const Part& part, Visit visit)
{
    if (const auto* source = std::get_if<Subscription>(&part)) { visit(source->id); }
    if (const auto* array = std::get_if<Array>(&part)) {
        if (const auto* index = std::get_if<core::InputId>(&array->index)) { visit(*index); }
        for (const auto& entry : array->items) {
            if (const auto* field = std::get_if<Subscription>(&entry)) { visit(field->id); }
        }
    }
}

QString describe(const Part& part, const FormatSources& sources, const FormatBindings& bindings, bool& broken)
{
    const auto label = [&](core::InputId id) {
        const auto* source = format_source(sources, bindings, id);
        if (!source) { broken = true; return QObject::tr("订阅失效"); }
        return source->module + u'.' + source->field;
    };
    const auto field = [&](const Subscription& sub) {
        QString text = u'<' + label(sub.id);
        if (!sub.format.empty()) { text += u'(' + QString::fromStdString(sub.format) + u')'; }
        return text + u'>';
    };
    if (const auto* text = std::get_if<std::string>(&part)) { return QString::fromStdString(*text); }
    if (const auto* sub = std::get_if<Subscription>(&part)) {
        return field(*sub) + u'[' + QString::number(sub->index) + u']';
    }
    const auto& array = std::get<Array>(part);
    QStringList fields;
    for (const auto& item : array.items) {
        if (const auto* sub = std::get_if<Subscription>(&item)) { fields.append(field(*sub)); }
        else { fields.append(QString::fromStdString(std::get<std::string>(item))); }
    }
    QString index = "*";
    if (const auto* fixed = std::get_if<std::uint32_t>(&array.index)) { index = QString::number(*fixed); }
    if (const auto* id = std::get_if<core::InputId>(&array.index)) { index = label(*id); }
    return u'{' + fields.join(QString::fromStdString(array.separator)) + "}[" + index + u']';
}

void active(QWidget* widget, bool enabled)
{
    if (widget->property("active").toBool() == enabled) { return; }
    widget->setProperty("active", enabled);
    widget->style()->unpolish(widget);
    widget->style()->polish(widget);
    widget->update();
}

QPushButton* button(QHBoxLayout& layout, const char* name, const QString& label, const QString& icon,
                    const QString& tip, int width, bool flat = false)
{
    auto* b = new QPushButton(label);
    b->setObjectName(name);
    b->setToolTip(tip);
    b->setAccessibleName(tip);
    b->setFixedSize(width, 29);
    b->setAutoDefault(false);
    b->setFlat(flat);
    if (!icon.isEmpty()) {
        b->setIcon(prototype_icon(icon, QColor("#67717c")));
        b->setIconSize({17, 17});
    }
    layout.addWidget(b);
    return b;
}

void divider(QHBoxLayout& tools)
{
    auto* line = new QWidget;
    line->setFixedSize(1, 19);
    line->setStyleSheet("background:#cfd3d8");
    tools.addSpacing(4);
    tools.addWidget(line);
    tools.addSpacing(4);
}
} // namespace

FormattingEditor::FormattingEditor(Configuration config, FormatBindings bindings, const FormatSources& sources, QWidget* parent)
    : QWidget(parent), sources_(sources), draft_{std::move(config), std::move(bindings)}
{
    setObjectName("formattingEditor");
    setStyleSheet(R"(
        #formatTools, #formatOptions { background:#f6f7f8; }
        #formatTools { border-bottom:1px solid #ccd1d6; }
        #formatOptions { border-top:1px solid #cfd4d9; }
        #formatOptions QLabel { font-size:13px; font-weight:600; color:#39414b; }
        #formatTools QPushButton, #formatOptions QPushButton {
            background:qlineargradient(x1:0,y1:0,x2:0,y2:1, stop:0 white, stop:1 #f5f6f8);
            color:#3d4954; border:1px solid #c8ced4; border-radius:2px; padding:0; }
        #formatTools #formatAdd { background:#e9ebee; font-weight:500; }
        #formatTools QPushButton:flat { background:transparent; border-color:transparent; }
        #formatOptions QPushButton { background:white; color:#b55408; font:600 14px Consolas; }
        #formatOptions QPushButton:checked { background:#ffebd5; border-color:#ed8b38; }
        #formatTools QPushButton:enabled:hover, #formatTools QPushButton:focus,
        #formatOptions QPushButton:enabled:hover, #formatOptions QPushButton:focus {
            background:#fff3e7; border-color:#eb8b2c; }
        #formatTools QPushButton:disabled, #formatOptions QPushButton:disabled { color:#91969b; }
        #formatGrid, #formatRows { background:white; border:0; }
        #formatRows #formatGutter { background:#f2f4f6; border-right:1px solid #dee2e6; }
        #formatRows #formatLine { border-bottom:1px solid #f0f1f3; }
        #formatRows #formatLine[active="true"] { background:#fff8ef; border-bottom:1px solid #ffe0bf; }
        #formatRows QLabel { color:#747e88; font-size:12px; }
        #formatRows QPushButton { padding:0 6px; color:#363f49; background:#edf0f3; border:1px solid transparent; border-radius:2px; }
        #formatRows QPushButton[kind="number"] { font:13px Consolas; border-radius:0; padding:0;
            background:#f2f4f6; color:#586371; border-right:1px solid #dee2e6; }
        #formatRows QPushButton[kind="number"][active="true"] { color:#aa4b06; background:#ffebd6; border-left:3px solid #f58217; }
        #formatRows QPushButton[kind="number"]:checked { font-weight:bold; }
        #formatRows QPushButton[kind="text"] { text-align:left; background:#eef0f2; }
        #formatRows QPushButton[kind="array"] { background:#eaf0fc; color:#2656ac; }
        #formatRows QPushButton[kind="end"] { background:#f5ede4; color:#845020; font:13px Consolas; }
        #formatRows QPushButton[kind="broken"] { color:#b12716; background:#fbe4dd; }
        #formatRows QPushButton[compact="true"] { font-size:12px; padding:0 4px; }
        #formatRows QPushButton:hover, #formatRows QPushButton:focus { border-color:#eea766; }
        #formatRows QPushButton[fragment="true"]:checked { border-color:#e97d1b; background:#ffe9d1; }
    )");
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);
    auto* bar = new QWidget(this);
    bar->setObjectName("formatTools");
    auto* tools = tools_ = new QHBoxLayout(bar);
    tools->setContentsMargins(12, 9, 12, 10);
    tools->setSpacing(5);
    auto* add_button = button(*tools, "formatAdd", tr("添加"), "Plus", tr("添加数据"), 71);
    connect(add_button, &QPushButton::clicked, this, &FormattingEditor::add);
    divider(*tools);
    insert_[0] = button(*tools, "formatText", {}, "FmtText", tr("插入文本"), 33);
    insert_[1] = button(*tools, "formatSubscribe", {}, "Link2", tr("插入订阅"), 33);
    insert_[2] = button(*tools, "formatArray", {}, "FmtArray", tr("插入数组"), 33);
    connect(insert_[0], &QPushButton::clicked, this, [this] { edit(std::string{}, false); });
    connect(insert_[1], &QPushButton::clicked, this, [this] { edit(new_format_subscription(), false); });
    connect(insert_[2], &QPushButton::clicked, this, [this] { edit(Array{}, false); });
    auto* info = button(*tools, "formatInfo", {}, "Info", tr("查看格式化规则说明"), 25, true);
    connect(info, &QPushButton::clicked, this, [this] {
        QMessageBox::information(this, tr("格式化规则说明"),
            tr("选择行号，在行尾添加文本、订阅或数组。选择片段后，新内容插在其后。双击编辑，右键清空或删除。\n\n"
               "整数可用 %03d，浮点可用 %08.3f，字符串使用 %s。数组下标 * 输出全部组，0 输出第一组，也可以订阅前序模块的 int 单值。\n\n"
               "行尾结束符优先于分隔符。F5 试算当前配置，Ctrl+S 保存，Esc 取消。"));
    });
    tools->addStretch();
    const char* names[] = {"formatUp", "formatDown", "formatLeft", "formatRight"};
    const QString tips[] = {tr("上移整行"), tr("下移整行"), tr("前移片段"), tr("后移片段")};
    const int degrees[] = {0, 180, -90, 90};
    const auto arrow = prototype_icon("MoveUpSolid").pixmap(34, 34);
    for (int i = 0; i < 4; ++i) {
        auto* b = moves_[i] = button(*tools, names[i], {}, {}, tips[i], 25, true);
        b->setIcon(QIcon(arrow.transformed(QTransform().rotate(degrees[i]))));
        b->setIconSize({17, 17});
        connect(b, &QPushButton::clicked, this, [this, i] { move_selection(i); });
    }
    divider(*tools);
    clear_ = button(*tools, "formatClear", {}, "Trash2", tr("删除全部数据"), 25, true);
    connect(clear_, &QPushButton::clicked, this, [this] {
        if (QMessageBox::question(this, tr("删除全部数据"), tr("删除所有数据行及其内容？分隔符和显示设置将保留。"),
                                  QMessageBox::Ok | QMessageBox::Cancel, QMessageBox::Cancel) != QMessageBox::Ok) { return; }
        remember();
        draft_.config.rows.clear();
        draft_.row = draft_.part = -1;
        refresh();
    });
    layout->addWidget(bar);

    grid_ = new QScrollArea(this);
    grid_->setObjectName("formatGrid");
    grid_->setAccessibleName(tr("配置数据规则"));
    grid_->setWidgetResizable(true);
    grid_->viewport()->installEventFilter(this);
    grid_->setFocusPolicy(Qt::StrongFocus);
    layout->addWidget(grid_, 1);
    connect(grid_->horizontalScrollBar(), &QScrollBar::valueChanged, this, [this](int left) {
        for (auto* number : numbers_) { number->move(left, 0); }
    });

    auto* options = new QWidget(this);
    options->setObjectName("formatOptions");
    auto* fields = options_ = new QHBoxLayout(options);
    fields->setContentsMargins(15, 10, 15, 12);
    fields->setSpacing(22);
    const auto section = [&](const QString& title) {
        auto* column = new QVBoxLayout;
        column->setSpacing(5);
        column->addWidget(new QLabel(title, options));
        fields->addLayout(column);
        return column;
    };
    auto* row = new QHBoxLayout;
    row->setSpacing(12);
    section(tr("输入结束符"))->addLayout(row);
    const char* end_names[] = {"formatCR", "formatLF", "formatCRLF"};
    const QString end_tips[] = {tr("回车"), tr("换行"), tr("回车换行")};
    for (int i = 0; i < 3; ++i) {
        const QString caption = endings[i + 1];
        auto* end = ends_[i] = button(*row, end_names[i], caption, {}, end_tips[i] + u' ' + caption, i == 2 ? 54 : 37);
        end->setCheckable(true);
        connect(end, &QPushButton::clicked, this, [this, i] {
            if (auto* current = this->row()) {
                remember();
                const auto ending = static_cast<Terminator>(i + 1);
                current->end = current->end == ending ? Terminator::None : ending;
                draft_.part = -1;
                refresh();
            }
        });
    }
    const auto add_separator = [&](const char* name, const QString& title, bool groups) {
        auto* box = format_separator(options, name, title, groups);
        box->setMinimumWidth(88);
        box->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
        section(title)->addWidget(box);
        connect(box, &QComboBox::editTextChanged, this, [this, box, groups](const QString& text) {
            auto& value = groups ? draft_.config.array_separator : draft_.config.separator;
            if (value == text.toStdString()) { return; }
            if (editing_separator_ != box) { remember(); editing_separator_ = box; }
            ++revision_;
            value = text.toStdString();
            emit message(tr("规则已修改，按 F5 重新试算"));
        });
        connect(box->lineEdit(), &QLineEdit::editingFinished, this, [this] { editing_separator_ = nullptr; });
        connect(box, &QComboBox::activated, this, [this] { editing_separator_ = nullptr; });
        return box;
    };
    separator_ = add_separator("formatSeparator", tr("分隔符"), false);
    groups_ = add_separator("formatGroups", tr("数组间分隔符"), true);
    fields->setStretch(1, 1);
    fields->setStretch(2, 1);
    fields->addStretch(0);
    layout->addWidget(options);

    const auto shortcut = [this](QKeySequence sequence, auto run) {
        auto* key = new QShortcut(sequence, this);
        connect(key, &QShortcut::activated, this, [this, run] {
            if (!isVisible() || qobject_cast<QLineEdit*>(window()->focusWidget())
                || qobject_cast<QComboBox*>(window()->focusWidget())) { return; }
            run();
        });
    };
    shortcut(Qt::Key_Insert, [this] { add(); });
    shortcut(Qt::Key_F2, [this] { if (part()) { edit_selected(); } });
    shortcut(Qt::Key_Delete, [this] { remove_selection(); });
    shortcut(QKeySequence::Undo, [this] { restore(false); });
    shortcut(Qt::CTRL | Qt::Key_Y, [this] { restore(true); });
    shortcut(Qt::CTRL | Qt::SHIFT | Qt::Key_Z, [this] { restore(true); });
    const Qt::Key arrows[] = {Qt::Key_Up, Qt::Key_Down, Qt::Key_Left, Qt::Key_Right};
    for (int i = 0; i < 4; ++i) { shortcut(Qt::ALT | arrows[i], [this, i] { move_selection(i); }); }
    if (!draft_.config.rows.empty()) { draft_.row = 0; }
    refresh();
}

void FormattingEditor::resizeEvent(QResizeEvent* event)
{
    QWidget::resizeEvent(event);
    const int margin = width() <= 590 ? 8 : 12;
    tools_->setContentsMargins(margin, 9, margin, 10);
    tools_->setSpacing(width() <= 590 ? 3 : 5);
    options_->setSpacing(width() <= 522 ? 22 : std::clamp(width() * 6 / 100, 15, 50));
    const int size = std::clamp(width() * 19 / 100, 88, 160);
    separator_->setMaximumWidth(size);
    groups_->setMaximumWidth(size);
    size_rows();
}

void FormattingEditor::size_rows()
{
    const bool compact = width() <= 590;
    for (auto* number : numbers_) {
        auto* strip = number->parentWidget();
        strip->layout()->setSpacing(compact ? 5 : 8);
        strip->layout()->setContentsMargins(compact ? 44 : 47, 5, compact ? 6 : 9, 6);
        for (auto* chip : strip->findChildren<QPushButton*>(Qt::FindDirectChildrenOnly)) {
            if (chip == number) { continue; }
            if (chip->property("kind").toString() == "text") {
                chip->setMinimumWidth(width() <= 522 ? 0 : compact ? 56 : 65);
            }
            if (chip->property("compact").toBool() != compact) {
                chip->setProperty("compact", compact);
                chip->style()->unpolish(chip);
                chip->style()->polish(chip);
                chip->updateGeometry();
            }
        }
    }
}

Row* FormattingEditor::row()
{
    if (draft_.row < 0 || draft_.row >= std::ssize(draft_.config.rows)) { return nullptr; }
    return &draft_.config.rows[draft_.row];
}

Part* FormattingEditor::part()
{
    auto* line = row();
    if (!line || draft_.part < 0 || draft_.part >= std::ssize(line->parts)) { return nullptr; }
    return &line->parts[draft_.part];
}

QString FormattingEditor::hint() const
{
    if (draft_.row < 0) { return tr("请先添加一条数据"); }
    const auto& line = draft_.config.rows[draft_.row];
    if (draft_.part >= 0) {
        return draft_.part < std::ssize(line.parts) ? tr("双击编辑片段，按 Delete 删除") : tr("点击相同的结束符可取消设置");
    }
    if (line.parts.empty()) { return tr("请选择文本、订阅或数组"); }
    return line.end == Terminator::None ? tr("双击片段编辑，右键行号可清空或删除") : tr("此行使用结束符，忽略通用分隔符");
}

void FormattingEditor::remember()
{
    editing_separator_ = nullptr;
    if (undo_.size() == 80) { undo_.pop_front(); }
    undo_.push_back(draft_);
    redo_.clear();
}

void FormattingEditor::restore(bool redo)
{
    auto& from = redo ? redo_ : undo_;
    auto& to = redo ? undo_ : redo_;
    if (from.empty()) { return; }
    to.push_back(std::move(draft_));
    draft_ = std::move(from.back());
    from.pop_back();
    refresh();
}

void FormattingEditor::add()
{
    remember();
    draft_.row = static_cast<int>(draft_.config.rows.size());
    draft_.config.rows.emplace_back();
    draft_.part = -1;
    refresh();
}

void FormattingEditor::edit(Part value, bool existing)
{
    if (!row()) { return; }
    const auto revision = revision_;
    QPointer<FormattingEditor> owner(this);
    auto proposed = draft_.bindings;
    const auto separator = draft_.config.array_separator;
    if (!edit_format_part(this, value, existing, proposed, sources_, separator)
        || !owner || !isEnabled() || !isVisible() || revision != revision_) { return; }
    remember();
    draft_.bindings = std::move(proposed);
    if (existing) { *part() = std::move(value); }
    else {
        auto& parts = row()->parts;
        draft_.part = part() ? draft_.part + 1 : static_cast<int>(parts.size());
        parts.insert(parts.begin() + draft_.part, std::move(value));
    }
    refresh();
}

void FormattingEditor::edit_selected()
{
    if (const auto* current = part()) { edit(*current, true); }
    else if (draft_.part >= 0) { remove_selection(); }
}

void FormattingEditor::move_selection(int direction)
{
    if (!moves_[direction]->isEnabled()) { return; }
    remember();
    const auto move = [direction](auto& items, int& index) {
        const int target = index + ((direction % 2) ? 1 : -1);
        std::swap(items[index], items[target]);
        index = target;
    };
    if (direction < 2) { move(draft_.config.rows, draft_.row); }
    else { move(row()->parts, draft_.part); }
    refresh();
}

void FormattingEditor::remove_selection(bool contents_only)
{
    auto* current = row();
    if (!current) { return; }
    remember();
    if (contents_only) { *current = Row{}; }
    else if (draft_.part < 0) {
        auto& rows = draft_.config.rows;
        rows.erase(rows.begin() + draft_.row);
        draft_.row = std::min(draft_.row, static_cast<int>(rows.size()) - 1);
    } else if (part()) { current->parts.erase(current->parts.begin() + draft_.part); }
    else { current->end = Terminator::None; }
    draft_.part = -1;
    refresh();
}

void FormattingEditor::select(int index, int fragment)
{
    if (index != draft_.row || fragment != draft_.part) { ++revision_; }
    const auto update = [&](int line, bool selected) {
        if (line < 0) { return; }
        auto* number = numbers_[line];
        auto* strip = number->parentWidget();
        active(strip, selected);
        active(number, selected);
        number->setChecked(selected && fragment < 0);
        for (auto* chip : strip->findChildren<QPushButton*>(Qt::FindDirectChildrenOnly)) {
            if (chip == number) { continue; }
            chip->setChecked(selected && fragment == chip->property("column").toInt());
        }
    };
    if (index != draft_.row) { update(draft_.row, false); }
    draft_.row = index;
    draft_.part = fragment;
    update(index, true);
    auto* current = row();
    for (auto* action : insert_) { action->setEnabled(current); }
    for (int i = 0; i < 3; ++i) {
        ends_[i]->setEnabled(current);
        ends_[i]->setChecked(current && static_cast<int>(current->end) == i + 1);
    }
    clear_->setEnabled(!draft_.config.rows.empty());
    moves_[0]->setEnabled(current && fragment < 0 && index > 0);
    moves_[1]->setEnabled(current && fragment < 0 && index + 1 < std::ssize(draft_.config.rows));
    moves_[2]->setEnabled(part() && fragment > 0);
    moves_[3]->setEnabled(part() && fragment + 1 < std::ssize(current->parts));
    emit message(hint());
}

void FormattingEditor::refresh()
{
    ++revision_;
    editing_separator_ = nullptr;
    const QSignalBlocker block_separator(separator_), block_groups(groups_);
    separator_->setEditText(QString::fromStdString(draft_.config.separator));
    groups_->setEditText(QString::fromStdString(draft_.config.array_separator));
    const auto left = grid_->horizontalScrollBar()->value();
    const auto top = grid_->verticalScrollBar()->value();
    numbers_.clear();
    if (auto* previous = grid_->takeWidget()) {
        previous->hide();
        previous->deleteLater();
    }
    auto* rows = new QWidget;
    rows->setObjectName("formatRows");
    auto* gutter = new QWidget(rows);
    gutter->setObjectName("formatGutter");
    gutter->setGeometry(0, 0, 38, grid_->viewport()->height());
    gutter->setAttribute(Qt::WA_TransparentForMouseEvents);
    auto* list = new QVBoxLayout(rows);
    list->setContentsMargins(0, 0, 0, 0);
    list->setSpacing(0);
    if (draft_.config.rows.empty()) {
        auto* empty = new QHBoxLayout;
        auto* icon = new QLabel;
        icon->setPixmap(prototype_icon("ClipboardList", QColor("#9099a4")).pixmap(26, 26));
        empty->addStretch();
        empty->addWidget(icon);
        empty->addSpacing(8);
        empty->addWidget(new QLabel(tr("点击“添加”创建第一条数据")));
        empty->addStretch();
        list->addLayout(empty, 1);
    }
    std::set<core::InputId> used;
    for (int i = 0; i < std::ssize(draft_.config.rows); ++i) {
        const auto& line = draft_.config.rows[i];
        auto* strip = new QWidget(rows);
        strip->setObjectName("formatLine");
        strip->setFixedHeight(36);
        auto* parts = new QHBoxLayout(strip);
        parts->setSpacing(8);
        parts->setContentsMargins(47, 5, 9, 6);
        const auto listen = [this, i](QWidget* target, int column) {
            target->setProperty("row", i);
            target->setProperty("column", column);
            target->installEventFilter(this);
            if (!qobject_cast<QPushButton*>(target)) {
                target->setContextMenuPolicy(Qt::PreventContextMenu);
                return;
            }
            target->setContextMenuPolicy(Qt::CustomContextMenu);
            connect(target, &QWidget::customContextMenuRequested, this, [this, target, i, column](const QPoint& pos) {
                if (!target->isEnabled() || !target->isVisible() || !isAncestorOf(target)) { return; }
                menu(i, column, target->mapToGlobal(pos));
            });
        };
        listen(strip, -1);
        if (line.parts.empty() && line.end == Terminator::None) {
            auto* blank = new QLabel(tr("选择上方工具插入内容"));
            blank->setAttribute(Qt::WA_TransparentForMouseEvents);
            parts->addWidget(blank);
        }
        for (int j = 0; j < std::ssize(line.parts) + (line.end != Terminator::None); ++j) {
            const bool ending = j == std::ssize(line.parts);
            bool broken = false;
            const QString label = ending ? QString::fromLatin1(endings[static_cast<int>(line.end)])
                                         : describe(line.parts[j], sources_, draft_.bindings, broken);
            if (!ending) { each_input(line.parts[j], [&](core::InputId id) { used.insert(id); }); }
            const auto kind = ending ? "end" : broken ? "broken" :
                std::holds_alternative<Array>(line.parts[j]) ? "array" :
                std::holds_alternative<Subscription>(line.parts[j]) ? "subscription" : "text";
            // QPushButton interprets ampersands as accelerators. A literal must look exactly as entered.
            auto* chip = new QPushButton(QString(label).replace("&", "&&"), strip);
            chip->setObjectName(QString("formatPart_%1_%2").arg(i).arg(j));
            chip->setProperty("fragment", true);
            chip->setProperty("kind", kind);
            chip->setToolTip(ending ? tr("结束符 · 双击移除") : QString("<qt>%1<br>%2</qt>").arg(label.toHtmlEscaped(), tr("双击编辑，右键查看更多操作")));
            chip->setAccessibleName(label);
            chip->setAutoDefault(false);
            chip->setCheckable(true);
            chip->setFixedHeight(24);
            chip->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
            listen(chip, j);
            connect(chip, &QPushButton::clicked, this, [this, i, j] { select(i, j); });
            parts->addWidget(chip);
        }
        parts->addStretch();
        // The number stays at the leading edge while long fragments scroll horizontally.
        auto* number = new QPushButton(QString::number(i), strip);
        numbers_.push_back(number);
        number->setObjectName(QString("formatRow_%1").arg(i));
        number->setFixedSize(38, 36);
        number->setAutoDefault(false);
        number->setCheckable(true);
        number->setAccessibleName(tr("第 %1 行").arg(i));
        number->setToolTip(tr("单击选择整行，右键可清空或删除"));
        number->setProperty("kind", "number");
        listen(number, -1);
        connect(number, &QPushButton::clicked, this, [this, i] { select(i); });
        list->addWidget(strip);
    }
    std::erase_if(draft_.bindings, [&](const auto& pair) { return !used.contains(pair.first); });
    if (!numbers_.empty()) { list->addStretch(); }
    grid_->setWidget(rows);
    size_rows();
    grid_->horizontalScrollBar()->setValue(left);
    grid_->verticalScrollBar()->setValue(top);
    for (auto* number : numbers_) { number->move(grid_->horizontalScrollBar()->value(), 0); }
    select(draft_.row, draft_.part);
    grid_->setFocus();
    QTimer::singleShot(0, this, &FormattingEditor::show_selection);
}

void FormattingEditor::show_selection()
{
    if (!row()) { return; }
    auto* number = numbers_[draft_.row];
    auto* target = draft_.part < 0 ? number : number->parentWidget()->findChild<QPushButton*>(
        QString("formatPart_%1_%2").arg(draft_.row).arg(draft_.part));
    if (!target) { return; }
    const auto pos = target->mapTo(grid_->viewport(), QPoint());
    auto* vertical = grid_->verticalScrollBar();
    if (pos.y() < 0) { vertical->setValue(vertical->value() + pos.y()); }
    else if (pos.y() + target->height() > grid_->viewport()->height()) {
        vertical->setValue(vertical->value() + pos.y() + target->height() - grid_->viewport()->height());
    }
    if (target == number) { return; }
    auto* horizontal = grid_->horizontalScrollBar();
    if (pos.x() < 42 || target->width() > grid_->viewport()->width() - 42) {
        horizontal->setValue(horizontal->value() + pos.x() - 42);
    } else if (pos.x() + target->width() > grid_->viewport()->width()) {
        horizontal->setValue(horizontal->value() + pos.x() + target->width() - grid_->viewport()->width());
    }
}

bool FormattingEditor::eventFilter(QObject* object, QEvent* event)
{
    if (object == grid_->viewport() && event->type() == QEvent::Resize && grid_->widget()) {
        if (auto* gutter = grid_->widget()->findChild<QWidget*>("formatGutter")) {
            gutter->setGeometry(0, 0, 38, grid_->viewport()->height());
        }
    }
    if (object->property("row").isValid()) {
        const auto index = object->property("row").toInt();
        const auto column = object->property("column").toInt();
        if (event->type() == QEvent::MouseButtonPress && !qobject_cast<QPushButton*>(object)
            && static_cast<QMouseEvent*>(event)->button() == Qt::LeftButton) {
            select(index, column);
            grid_->setFocus();
        } else if (event->type() == QEvent::MouseButtonDblClick && column >= 0
                   && static_cast<QMouseEvent*>(event)->button() == Qt::LeftButton) {
            select(index, column);
            edit_selected();
            return true;
        }
    }
    return QWidget::eventFilter(object, event);
}

void FormattingEditor::menu(int index, int fragment, const QPoint& pos)
{
    select(index, fragment);
    const auto current = [this, revision = revision_, index, fragment] {
        return isEnabled() && isVisible() && revision_ == revision && draft_.row == index && draft_.part == fragment;
    };
    auto* list = new QMenu(this);
    list->setObjectName("formatContextMenu");
    list->setAttribute(Qt::WA_DeleteOnClose);
    style_context_menu(*list);
    const auto erase = [this, current] { if (current()) { remove_selection(); } };
    if (fragment < 0) {
        list->addAction(tr("删除"), this, erase)->setObjectName("deleteFormatRow");
        auto* clear = list->addAction(tr("清空内容"), this, [this, current] {
            if (current()) { remove_selection(true); }
        });
        clear->setObjectName("clearFormatRow");
        clear->setEnabled(!row()->parts.empty() || row()->end != Terminator::None);
    } else if (part()) {
        list->addAction(tr("编辑"), this, [this, current] {
            if (current()) { edit_selected(); }
        })->setObjectName("editFormatPart");
        list->addAction(tr("删除片段"), this, erase)->setObjectName("deleteFormatPart");
    } else {
        list->addAction(tr("移除结束符"), this, erase)->setObjectName("removeFormatEnding");
    }
    list->popup(pos);
}

bool FormattingEditor::focus_diagnostic(const core::DiagnosticLocation& location)
{
    int line = -1, column = -1;
    for (const auto& step : location.path) {
        if (const auto* index = std::get_if<core::DiagnosticElementIndex>(&step)) {
            if (line < 0) { line = static_cast<int>(index->value); }
            else { column = static_cast<int>(index->value); break; }
        }
    }
    for (int i = 0; i < std::ssize(draft_.config.rows); ++i) {
        const auto& parts = draft_.config.rows[i].parts;
        if (i == line) {
            select(i, column < std::ssize(parts) ? column : -1);
            show_selection();
            return true;
        }
        if (line < 0 && location.input) {
            for (int j = 0; j < std::ssize(parts); ++j) {
                bool matches = false;
                each_input(parts[j], [&](core::InputId id) { if (id == *location.input) { matches = true; } });
                if (matches) { select(i, j); show_selection(); return true; }
            }
        }
    }
    return false;
}
} // namespace visionpro::ui
