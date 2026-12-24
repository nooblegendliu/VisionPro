#include "formatting_part_dialog.hpp"
#include "debug_configuration_widgets.hpp"
#include "prototype_icons.hpp"

#include <visionpro/core/schema_id_factory.hpp>
#include <QComboBox>
#include <QGridLayout>
#include <QHeaderView>
#include <QPainter>
#include <QPushButton>
#include <QScreen>
#include <QScrollArea>
#include <QScrollBar>
#include <QSignalBlocker>
#include <QTreeWidget>
#include <QUuid>
#include <QVBoxLayout>
#include <algorithm>
#include <functional>

namespace visionpro::ui {
using namespace tools::formatting;
using core::TypeKind;

Subscription new_format_subscription()
{
    const auto name = "field_" + QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString();
    return {std::get<core::InputId>(core::SchemaIdFactory::parse<core::InputId>(name))};
}

const FormatSource* format_source(const FormatSources& sources, const FormatBindings& bindings, core::InputId id)
{
    const auto found = bindings.find(id);
    if (found == bindings.end()) { return nullptr; }
    const auto source = std::ranges::find(sources, found->second, &FormatSource::ref);
    return source == sources.end() ? nullptr : &*source;
}

namespace {
class PartDialog final : public QDialog {
public:
    PartDialog(QWidget* owner, const char* name, const QString& title, int width)
        : QDialog(owner, Qt::Dialog | Qt::FramelessWindowHint)
    {
        setObjectName(name);
        setWindowTitle(title);
        setFixedWidth(width);
        setPalette(configuration_palette());
        auto font = owner->font();
        font.setPixelSize(13);
        setFont(font);
        setStyleSheet(R"(
            QDialog { background:#f4f5f7; border:1px solid #9299a1; }
            #debugCaption { background:#26282c; border-top:2px solid #dc4437; }
            #debugCaption QLabel { color:white; font-weight:600; padding-left:11px; }
            #debugClose { background:transparent; color:white; font-size:19px; border:none; }
            #debugClose:hover { background:#bd3427; }
            #formatPartFooter { background:#e9ebee; border-top:1px solid #cbd0d7; }
            QLabel { color:#38424d; background:transparent; }
            QLabel[muted="true"] { color:#64717f; font-size:12px; }
            #formatPartError { color:#bd3528; font-size:12px; }
            QLineEdit, QComboBox { padding:2px 6px; background:white; color:#2c343e;
                border:1px solid #bbc4cd; border-radius:2px; }
            QComboBox QLineEdit { border:0; padding:0; }
            QComboBox QAbstractItemView { background:white; color:#34393f; selection-background-color:#ffead6; selection-color:#34393f; }
            QPushButton { background:qlineargradient(x1:0,y1:0,x2:0,y2:1,stop:0 white,stop:1 #f5f6f8);
                border:1px solid #c0c7ce; border-radius:2px; color:#39414b; padding:0 8px; }
            QPushButton:flat { border-color:transparent; padding:0; background:transparent; }
            QPushButton:disabled { color:#929aa3; }
            QPushButton:hover:enabled, QPushButton:focus { border-color:#ed882d; background:#fff3e7; }
            QLineEdit:focus, QComboBox:focus { border-color:#eb8b2c; }
            QLineEdit:disabled { color:#737f8a; background:#e9ebee; }
            #formatConfirm { color:white; background:#ea7912; border:1px solid #d86b08; font-weight:600; }
            #formatConfirm:enabled:hover { background:#db680a; }
            #formatConfirm:disabled { background:#bc8a5e; }
            QTreeWidget, QScrollArea { background:white; color:#333b45; border:1px solid #cdd2d7; outline:0; }
            QTreeWidget::item { height:33px; border-bottom:1px solid #eef0f2; }
            QTreeWidget::item:hover { background:#fff5e7; }
            QTreeWidget::item:selected { background:#ffead6; color:#303740; }
            QHeaderView::section, #formatArrayHeading { color:#505b67; background:#e6e9ec; font-size:12px;
                border:none; border-bottom:1px solid #cdd2d7; height:31px; padding-left:7px; }
            #formatArrayContents { background:white; }
            #formatArrayLine { border-bottom:1px solid #eceef0; }
            #formatArrayPreview { background:#eef1f5; border:1px solid #d7dce2; border-radius:2px; }
        )");
        auto* root = new QVBoxLayout(this);
        root->setContentsMargins(1, 1, 1, 1);
        root->setSpacing(0);
        auto* caption = new debug_widgets::Caption(*this);
        caption->setFixedHeight(35);
        root->addWidget(caption);
        body = new QVBoxLayout;
        body->setContentsMargins(21, 16, 21, 16);
        body->setSpacing(9);
        root->addLayout(body, 1);
        auto* footer = new QWidget(this);
        footer->setObjectName("formatPartFooter");
        auto* controls = new QHBoxLayout(footer);
        controls->setContentsMargins(15, 10, 15, 10);
        controls->setSpacing(9);
        error_ = new QLabel(footer);
        error_->setObjectName("formatPartError");
        error_->setTextFormat(Qt::PlainText);
        error_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
        controls->addWidget(error_, 1);
        auto* cancel = new QPushButton(tr("取消"), footer);
        cancel->setObjectName("formatCancel");
        cancel->setFixedSize(75, 28);
        cancel->setAutoDefault(false);
        controls->addWidget(cancel);
        connect(cancel, &QPushButton::clicked, this, &QDialog::reject);
        confirm = new QPushButton(tr("确定"), footer);
        confirm->setObjectName("formatConfirm");
        confirm->setFixedSize(75, 28);
        confirm->setDefault(true);
        controls->addWidget(confirm);
        connect(confirm, &QPushButton::clicked, this, &QDialog::accept);
        root->addWidget(footer);
    }
    void validate(const QString& error)
    {
        confirm->setEnabled(error.isEmpty());
        error_->setText(error);
        error_->setToolTip(error);
    }
    QVBoxLayout* body{};
    QPushButton* confirm{};
private:
    QLabel* error_{};
};

QLabel* caption(const QString& text, bool muted = false)
{
    auto* label = new QLabel(text);
    label->setTextFormat(Qt::PlainText);
    if (muted) { label->setProperty("muted", true); }
    return label;
}

QComboBox* choice(QWidget* owner, const QString& name, const QString& label, bool editable = false)
{
    auto* field = new QComboBox(owner);
    field->setObjectName(name);
    field->setAccessibleName(label);
    // Keep explicit widths in the form and table columns, while variable source names elide.
    field->setSizePolicy(editable ? QSizePolicy::Fixed : QSizePolicy::Ignored, QSizePolicy::Fixed);
    field->setFixedHeight(29);
    if (editable) {
        field->setEditable(true);
        field->setInsertPolicy(QComboBox::NoInsert);
        field->setCompleter(nullptr);
        field->lineEdit()->setAccessibleName(label);
    }
    return field;
}

void formats(QComboBox* field, const Subscription& sub)
{
    const QSignalBlocker guard(field);
    field->clear();
    if (sub.type == Scalar::Real) {
        field->addItems({"%1.3f", "%1.2f", "%1.1f", "%1.0f", "%1.4f", "%1.6f", "%08.3f"});
    } else if (sub.type == Scalar::Integer) { field->addItems({"%0d", "%d", "%02d", "%03d", "%04d", "%06d"}); }
    else { field->addItem("%s"); }
    field->setEditText(QString::fromStdString(sub.format));
    field->lineEdit()->setReadOnly(sub.type == Scalar::String);
    field->lineEdit()->setPlaceholderText(QObject::tr("原值"));
    field->setToolTip(QObject::tr("空白时输出原值"));
}

QString name_of(const FormatSource& field) { return field.module + u'.' + field.field; }
bool is_list(const core::DataType& type)
{
    return (type.kind() == TypeKind::Optional ? type.element_type()->kind() : type.kind()) == TypeKind::List;
}

QString type_name(const core::DataType& type)
{
    const auto scalar = scalar_type(type);
    const QString name = scalar == Scalar::Integer ? "int" : scalar == Scalar::Real ? "float" : "string";
    return is_list(type) ? name + "[]" : name;
}

void bind_source(Subscription& sub, const FormatSource& source, FormatBindings& bindings)
{
    sub.type = scalar_type(source.type).value();
    sub.list = is_list(source.type);
    sub.optional = source.type.kind() == TypeKind::Optional;
    sub.format = default_format(sub.type);
    sub.index = 0;
    bindings.insert_or_assign(sub.id, source.ref);
}

QString sample(const core::DataValue& value)
{
    if (value.type().kind() == TypeKind::Optional) {
        return value.optional_value() ? sample(*value.optional_value()) : QObject::tr("无结果");
    }
    if (const auto* list = value.elements()) {
        QStringList result;
        for (const auto& item : *list) {
            if (result.size() == 32) { result.append("…"); break; }
            result.append(sample(item));
        }
        return u'[' + result.join(", ") + u']';
    }
    if (const auto* text = value.as_string()) { return QString::fromStdString(*text); }
    if (const auto* number = value.as_int64()) { return QString::number(*number); }
    if (const auto* real = value.as_float64()) { return QString::number(*real, 'g', QLocale::FloatingPointShortest); }
    return {};
}

std::optional<std::uint32_t> index_number(const QString& text)
{
    bool ok = false;
    const auto value = text.toInt(&ok);
    if (!ok || value < 0 || QString::number(value) != text) { return {}; }
    return static_cast<std::uint32_t>(value);
}

void preview(PartDialog& dialog, QLabel* output, const Part& part, const FormatSources& sources,
             const FormatBindings& bindings, const std::string& group_separator, QString error = {})
{
    // This isolated fragment always occupies (0,0). Only the full editor knows the real row.
    const auto reason = [](const core::Diagnostic& failure) {
        const auto text = QString::fromStdString(failure.message);
        return failure.location.path.empty() ? text : text.section(" · ", -1);
    };
    Configuration config;
    config.array_separator = group_separator;
    config.rows.push_back({{part}});
    auto program = compile_format(config);
    if (const auto* diag = std::get_if<core::Diagnostic>(&program); diag && error.isEmpty()) {
        error = reason(*diag);
    }
    std::vector<core::FixedToolInput> inputs;
    bool pending = false;
    const auto read = [&](core::InputId id, const core::DataType& type) {
        const auto* source = format_source(sources, bindings, id);
        if (!source || source->type != type) { error = QObject::tr("订阅源已失效，请重新选择前序模块结果"); }
        else if (!source->value) { pending = true; }
        else { inputs.push_back({id, *source->value}); }
    };
    if (const auto* ref = std::get_if<Subscription>(&part)) { read(ref->id, source_type(*ref)); }
    if (const auto* array = std::get_if<Array>(&part)) {
        for (const auto& item : array->items) {
            if (const auto* sub = std::get_if<Subscription>(&item)) { read(sub->id, source_type(*sub)); }
        }
        if (const auto* index = std::get_if<core::InputId>(&array->index)) { read(*index, core::DataType::integer()); }
    }
    // A missing sample or a runtime error may prevent preview without invalidating the editable rule.
    dialog.validate(error);
    QString value = QObject::tr("待执行");
    if (error.isEmpty() && !pending) {
        const auto rendered = render_format(std::get<FormatProgram>(program), inputs);
        if (auto* diag = std::get_if<core::Diagnostic>(&rendered)) { error = reason(*diag); }
        else {
            value = QString::fromStdString(std::get<std::string>(rendered));
            value.replace(u'\r', "\\r").replace(u'\n', "\\n").replace(u'\t', "\\t");
        }
    }
    output->setStyleSheet(error.isEmpty() ? "color:#215698; font:13px Consolas;" : "color:#bd3528; font-size:12px;");
    const auto shown = error.isEmpty() ? value : error;
    output->setToolTip(shown);
    output->setText(shown);
}

bool text_dialog(QWidget* owner, const QString& title, std::string& text)
{
    PartDialog dialog(owner, "formatTextDialog", title, 420);
    auto* field = new QLineEdit(QString::fromStdString(text), &dialog);
    field->setObjectName("formatContent");
    field->setFixedHeight(32);
    field->setPlaceholderText(QObject::tr("例如 工件编号或坐标标签"));
    field->setAccessibleName(QObject::tr("文本内容"));
    dialog.body->addWidget(caption(QObject::tr("文本内容")));
    dialog.body->addWidget(field);
    dialog.body->addWidget(caption(QObject::tr("文本按输入内容输出。回车与换行请在行尾设置。"), true));
    const auto update = [&] { dialog.validate(field->text().isEmpty() ? QObject::tr("请输入文本内容") : QString{}); };
    QObject::connect(field, &QLineEdit::textChanged, &dialog, update);
    update();
    field->setFocus();
    field->selectAll();
    if (dialog.exec() != QDialog::Accepted) { return false; }
    text = field->text().toStdString();
    return true;
}

QIcon radio(bool checked)
{
    QPixmap pixmap(28, 28);
    pixmap.setDevicePixelRatio(2);
    pixmap.fill(Qt::transparent);
    QPainter painter(&pixmap);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.setPen(QColor(checked ? "#d6751d" : "#86909a"));
    painter.setBrush(Qt::white);
    painter.drawEllipse(QRectF(1, 1, 12, 12));
    if (checked) {
        painter.setPen(Qt::NoPen);
        painter.setBrush(QColor("#df7313"));
        painter.drawEllipse(QRectF(4, 4, 6, 6));
    }
    return QIcon(pixmap);
}

bool subscription_dialog(QWidget* owner, const QString& title, Subscription& sub, FormatBindings& bindings,
                         const FormatSources& sources)
{
    PartDialog dialog(owner, "formatSubscriptionDialog", title, 540);
    auto* search = new QLineEdit(&dialog);
    search->setObjectName("formatSearch");
    search->setFixedHeight(30);
    search->setAccessibleName(QObject::tr("搜索模块或字段"));
    search->setPlaceholderText(search->accessibleName());
    search->addAction(prototype_icon("Search", QColor("#555e6a")), QLineEdit::LeadingPosition);
    search->setClearButtonEnabled(true);
    dialog.body->addWidget(search);

    auto* tree = new QTreeWidget(&dialog);
    tree->setObjectName("formatSources");
    tree->setAccessibleName(QObject::tr("前序模块结果"));
    tree->setFixedHeight(32 + std::clamp(owner->screen()->availableGeometry().height() * 36 / 100, 160, 316));
    tree->setHeaderLabels({QObject::tr("前序模块结果"), QObject::tr("类型"), QObject::tr("当前值")});
    tree->header()->setStretchLastSection(false);
    tree->header()->setSectionResizeMode(0, QHeaderView::Stretch);
    tree->setColumnWidth(1, 72);
    tree->setColumnWidth(2, 179);
    tree->setIconSize({14, 14});
    tree->setIndentation(16);
    tree->setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
    dialog.body->addWidget(tree);
    auto* empty = caption(sources.empty() ? QObject::tr("当前没有前序模块，请先在画布连接上游节点。")
                                          : QObject::tr("没有匹配的结果"), true);
    empty->setParent(tree->viewport());
    empty->move(12, 24);
    empty->adjustSize();
    empty->setVisible(sources.empty());
    const auto* original = format_source(sources, bindings, sub.id);
    const auto on = radio(true), off = radio(false);
    QTreeWidgetItem* selected = nullptr;
    std::map<core::NodeId, QTreeWidgetItem*> groups;
    for (int i = 0; i < std::ssize(sources); ++i) {
        const auto& source = sources[i];
        auto*& group = groups[source.ref.node];
        if (!group) {
            group = new QTreeWidgetItem(tree, {source.module});
            group->setFlags(Qt::ItemIsEnabled);
            group->setFirstColumnSpanned(true);
            group->setBackground(0, QColor("#f3f5f7"));
            group->setExpanded(true);
        }
        const auto current = source.value ? sample(*source.value) : QObject::tr("待执行");
        auto* item = new QTreeWidgetItem(group, {source.field, type_name(source.type), current});
        item->setToolTip(0, name_of(source));
        item->setToolTip(2, current);
        item->setForeground(2, QColor("#305c8e"));
        item->setData(0, Qt::UserRole, i);
        item->setIcon(0, off);
        if (original == &source) { selected = item; }
    }

    auto* holder = new QWidget(&dialog);
    auto* bottom = new QHBoxLayout(holder);
    bottom->setContentsMargins(0, 2, 0, 0);
    bottom->setSpacing(9);
    auto* format = choice(holder, "formatCode", QObject::tr("数据格式"), true);
    format->setFixedWidth(89);
    auto* index = new QLineEdit(holder);
    index->setObjectName("formatIndex");
    index->setAccessibleName(QObject::tr("下标"));
    index->setFixedSize(60, 29);
    auto* result = caption({});
    result->setObjectName("formatPreview");
    result->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    bottom->addWidget(caption(QObject::tr("数据格式")));
    bottom->addWidget(format);
    bottom->addWidget(caption(QObject::tr("下标")));
    bottom->addWidget(index);
    bottom->addWidget(caption(QObject::tr("预览")));
    bottom->addWidget(result, 1);
    dialog.body->addWidget(holder);
    auto* help = caption(QObject::tr("选择一个字段后，可设置数据格式和下标。"), true);
    help->setFixedHeight(31);
    dialog.body->addWidget(help);
    const auto update = [&] {
        const auto number = index_number(index->text());
        sub.index = number.value_or(0);
        sub.format = format->currentText().toStdString();
        preview(dialog, result, sub, sources, bindings, {}, number ? QString{} : QObject::tr("请输入非负整数下标"));
    };
    const auto choose = [&](QTreeWidgetItem* item) {
        if (!item || !item->parent()) { return; }
        if (selected) { selected->setIcon(0, off); }
        selected = item;
        selected->setIcon(0, on);
        const auto& source = sources[item->data(0, Qt::UserRole).toInt()];
        if (format_source(sources, bindings, sub.id) != &source || source_type(sub) != source.type) {
            bind_source(sub, source, bindings);
        }
        holder->show();
        help->hide();
        formats(format, sub);
        const QSignalBlocker blocked(index);
        index->setEnabled(sub.list);
        index->setText(QString::number(sub.index));
        update();
    };
    if (selected) {
        tree->setCurrentItem(selected);
        tree->scrollToItem(selected);
        choose(selected);
    } else {
        holder->hide();
        dialog.confirm->setEnabled(false);
        if (bindings.contains(sub.id)) { dialog.validate(QObject::tr("订阅源已失效，请重新选择")); }
    }
    QObject::connect(search, &QLineEdit::textChanged, &dialog, [&](const QString& text) {
        bool any = false;
        for (const auto& [_, group] : groups) {
            bool matched = false;
            for (int i = 0; i < group->childCount(); ++i) {
                auto* item = group->child(i);
                const bool shown = item->toolTip(0).contains(text.trimmed(), Qt::CaseInsensitive);
                item->setHidden(!shown);
                matched |= shown;
            }
            group->setHidden(!matched);
            group->setExpanded(matched);
            any |= matched;
        }
        empty->setVisible(!any);
    });
    QObject::connect(format, &QComboBox::editTextChanged, &dialog, update);
    QObject::connect(index, &QLineEdit::textChanged, &dialog, update);
    QObject::connect(tree, &QTreeWidget::currentItemChanged, &dialog, choose);
    QObject::connect(tree, &QTreeWidget::itemDoubleClicked, &dialog, [&](QTreeWidgetItem* item) {
        if (!item->parent()) { return; }
        choose(item);
        dialog.confirm->click();
    });
    search->setFocus();
    return dialog.exec() == QDialog::Accepted;
}

void source_choices(QComboBox* box, const FormatSources& sources, const FormatBindings& bindings,
                    const std::optional<core::InputId>& id, bool index)
{
    const auto* current = id ? format_source(sources, bindings, *id) : nullptr;
    box->addItem(index ? QObject::tr("手动输入") : QObject::tr("自定义输入"), -1);
    int choice = -1;
    for (int i = 0; i < std::ssize(sources); ++i) {
        const auto& source = sources[i];
        if (index && source.type.kind() != TypeKind::Int64) { continue; }
        if (current == &source) { choice = box->count(); }
        box->addItem(name_of(source) + (is_list(source.type) ? " []" : ""), i);
    }
    if (id && choice < 0) {
        choice = box->count();
        box->addItem(QObject::tr("订阅已失效"), -2);
    }
    box->setCurrentIndex(id ? choice : 0);
    box->setToolTip(box->currentText());
}

QPushButton* array_button(QHBoxLayout& layout, const QString& name, const QString& tip, const QString& icon,
                          const QString& text = {})
{
    auto* button = new QPushButton(prototype_icon(icon, QColor("#515d6b")), text);
    button->setIconSize({15, 15});
    button->setObjectName(name);
    button->setAccessibleName(tip);
    button->setToolTip(tip);
    button->setAutoDefault(false);
    button->setFixedHeight(26);
    if (text.isEmpty()) {
        button->setFlat(true);
        button->setFixedWidth(26);
    }
    layout.addWidget(button);
    return button;
}

bool array_dialog(QWidget* owner, const QString& title, Array& array, FormatBindings& bindings,
                  const FormatSources& sources, const std::string& groups)
{
    PartDialog dialog(owner, "formatArrayDialog", title, 644);
    auto* top = new QGridLayout;
    top->setHorizontalSpacing(18);
    top->setVerticalSpacing(5);
    top->setColumnStretch(1, 1);
    top->addWidget(caption(QObject::tr("分隔符")), 0, 0);
    top->addWidget(caption(QObject::tr("数组下标")), 0, 1);
    auto* separator = format_separator(&dialog, "formatInnerSeparator", QObject::tr("分隔符"), false);
    separator->setFixedWidth(150);
    separator->setEditText(QString::fromStdString(array.separator));
    top->addWidget(separator, 1, 0);
    auto* columns = new QHBoxLayout;
    columns->setSpacing(6);
    const auto* fixed = std::get_if<std::uint32_t>(&array.index);
    auto* index = new QLineEdit(fixed ? QString::number(*fixed) : QString("*"), &dialog);
    index->setFixedSize(74, 29);
    index->setObjectName("formatArrayIndex");
    index->setAccessibleName(QObject::tr("数组下标"));
    index->setToolTip(QObject::tr("输入 * 输出全部，0 表示第一组"));
    auto* from = choice(&dialog, "formatIndexSource", QObject::tr("数组下标来源"));
    std::optional<core::InputId> index_id;
    if (const auto* id = std::get_if<core::InputId>(&array.index)) { index_id = *id; }
    source_choices(from, sources, bindings, index_id, true);
    columns->addWidget(index);
    columns->addWidget(from, 1);
    top->addLayout(columns, 1, 1);
    dialog.body->addLayout(top);
    dialog.body->addWidget(caption(QObject::tr("* 输出全部组，0 输出第一组。下标也可以订阅前序模块的 int 型结果。"), true));

    auto* actions = new QHBoxLayout;
    actions->addWidget(caption(QObject::tr("数组列表")));
    actions->addStretch();
    auto* pair = array_button(*actions, "formatPair", QObject::tr("添加匹配点 X 和 Y"), "Plus", QObject::tr("匹配点 X / Y"));
    auto* append = array_button(*actions, "formatArrayAdd", QObject::tr("添加数组内容"), "Plus", QObject::tr("添加"));
    dialog.body->addLayout(actions);

    auto* table = new QVBoxLayout;
    table->setSpacing(0);
    auto* header = new QWidget(&dialog);
    header->setObjectName("formatArrayHeading");
    header->setFixedHeight(31);
    auto* labels = new QHBoxLayout(header);
    labels->setContentsMargins(7, 0, 7, 0);
    labels->setSpacing(8);
    auto* number = caption(QObject::tr("序号"), true);
    auto* content = caption(QObject::tr("内容 / 格式"), true);
    auto* edits = caption(QObject::tr("操作"), true);
    number->setFixedWidth(39);
    content->setFixedWidth(124);
    edits->setFixedWidth(90);
    labels->addWidget(number);
    labels->addWidget(caption(QObject::tr("内容来源"), true), 1);
    labels->addWidget(content);
    labels->addWidget(edits);
    table->addWidget(header);
    auto* scroll = new QScrollArea(&dialog);
    scroll->setWidgetResizable(true);
    scroll->setFixedHeight(130);
    table->addWidget(scroll);
    dialog.body->addLayout(table);

    auto* box = new QWidget(&dialog);
    box->setObjectName("formatArrayPreview");
    auto* output = new QVBoxLayout(box);
    output->setContentsMargins(12, 10, 12, 10);
    auto* detail = new QHBoxLayout;
    detail->addWidget(caption(QObject::tr("数组预览"), true));
    detail->addStretch();
    detail->addWidget(caption(QObject::tr("数组间分隔符　%1").arg(groups.empty() ? QObject::tr("无") :
        QString::fromStdString(groups)), true));
    output->addLayout(detail);
    auto* result = caption({});
    result->setObjectName("formatPreview");
    result->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    result->setWordWrap(true);
    result->setMinimumHeight(24);
    result->setMaximumHeight(88);
    output->addWidget(result);
    dialog.body->addWidget(box);

    QString manual = index->text();
    const auto update = [&] {
        auto error = QString{};
        const QSignalBlocker guard(index);
        const auto selected = from->currentData().toInt();
        from->setToolTip(from->currentText());
        index->setEnabled(selected == -1);
        if (selected >= 0) {
            if (!index_id) { index_id = new_format_subscription().id; }
            const auto& source = sources[selected];
            bindings.insert_or_assign(*index_id, source.ref);
            array.index = *index_id;
            index->setText(source.value ? sample(*source.value) : QObject::tr("待执行"));
        } else if (selected == -2) {
            index->setText(QObject::tr("失效"));
            error = QObject::tr("下标只能订阅 int 型单值");
        } else {
            if (index->text() != manual) { index->setText(manual); }
            if (manual == "*") { array.index = std::monostate{}; }
            else if (const auto value = index_number(manual)) { array.index = *value; }
            else { error = QObject::tr("下标请输入 * 或非负整数"); }
        }
        array.separator = separator->currentText().toStdString();
        preview(dialog, result, array, sources, bindings, groups, error);
    };
    QObject::connect(from, &QComboBox::currentIndexChanged, &dialog, update);
    QObject::connect(separator, &QComboBox::editTextChanged, &dialog, update);
    QObject::connect(index, &QLineEdit::textChanged, &dialog, [&] { manual = index->text(); update(); });

    std::function<void()> paint = [&] {
        const auto position = scroll->verticalScrollBar()->value();
        if (auto* previous = scroll->takeWidget()) { previous->hide(); previous->deleteLater(); }
        auto* list = new QWidget;
        list->setObjectName("formatArrayContents");
        auto* rows = new QVBoxLayout(list);
        rows->setContentsMargins(0, 0, 0, 0);
        rows->setSpacing(0);
        if (array.items.empty()) {
            auto* empty = caption(QObject::tr("点击“添加”选择订阅结果或输入固定文本。"), true);
            empty->setAlignment(Qt::AlignCenter);
            rows->addWidget(empty, 1);
        }
        for (int i = 0; i < std::ssize(array.items); ++i) {
            auto* row = new QWidget(list);
            row->setObjectName("formatArrayLine");
            row->setFixedHeight(40);
            auto* cells = new QHBoxLayout(row);
            cells->setContentsMargins(7, 5, 7, 6);
            cells->setSpacing(8);
            auto* label = caption(QString::number(i), true);
            label->setFixedWidth(39);
            cells->addWidget(label);
            auto* source = choice(row, QString("formatItemSource_%1").arg(i), QObject::tr("第 %1 项来源").arg(i));
            const auto* sub = std::get_if<Subscription>(&array.items[i]);
            source_choices(source, sources, bindings, sub ? std::optional{sub->id} : std::nullopt, false);
            cells->addWidget(source, 1);
            QObject::connect(source, &QComboBox::currentIndexChanged, &dialog, [&, i, source] {
                const int selected = source->currentData().toInt();
                auto& item = array.items[i];
                if (selected >= 0) {
                    if (!std::holds_alternative<Subscription>(item)) { item = new_format_subscription(); }
                    bind_source(std::get<Subscription>(item), sources[selected], bindings);
                } else if (selected == -1) { item = std::string{}; }
                paint();
            });
            if (sub) {
                auto* format = choice(row, QString("formatItemCode_%1").arg(i), QObject::tr("数据格式"), true);
                format->setFixedWidth(124);
                formats(format, *sub);
                cells->addWidget(format);
                QObject::connect(format, &QComboBox::editTextChanged, &dialog, [&, i](const QString& text) {
                    std::get<Subscription>(array.items[i]).format = text.toStdString();
                    update();
                });
            } else {
                auto* entry = new QLineEdit(QString::fromStdString(std::get<std::string>(array.items[i])), row);
                entry->setObjectName(QString("formatItemText_%1").arg(i));
                entry->setAccessibleName(QObject::tr("第 %1 项内容").arg(i));
                entry->setPlaceholderText(QObject::tr("输入文本"));
                entry->setFixedSize(124, 29);
                cells->addWidget(entry);
                QObject::connect(entry, &QLineEdit::textChanged, &dialog, [&, i](const QString& text) {
                    array.items[i] = text.toStdString();
                    update();
                });
            }
            auto* tools = new QHBoxLayout;
            tools->setSpacing(4);
            cells->addLayout(tools);
            auto* up = array_button(*tools, QString("formatItemUp_%1").arg(i), QObject::tr("上移数组项"), "ChevronUp");
            auto* down = array_button(*tools, QString("formatItemDown_%1").arg(i), QObject::tr("下移数组项"), "ChevronDown");
            auto* remove = array_button(*tools, QString("formatItemDelete_%1").arg(i), QObject::tr("删除数组项"), "Trash2");
            up->setEnabled(i > 0);
            down->setEnabled(i + 1 < std::ssize(array.items));
            QObject::connect(up, &QPushButton::clicked, &dialog, [&, i] { std::swap(array.items[i], array.items[i-1]); paint(); });
            QObject::connect(down, &QPushButton::clicked, &dialog, [&, i] { std::swap(array.items[i], array.items[i+1]); paint(); });
            QObject::connect(remove, &QPushButton::clicked, &dialog, [&, i] { array.items.erase(array.items.begin() + i); paint(); });
            rows->addWidget(row);
        }
        if (!array.items.empty()) { rows->addStretch(); }
        const auto limit = std::max(130, owner->screen()->availableGeometry().height() * 3 / 10);
        scroll->setFixedHeight(std::clamp(static_cast<int>(array.items.size()) * 40 + 2, 130, limit));
        scroll->setWidget(list);
        scroll->verticalScrollBar()->setValue(position);
        update();
    };
    const auto appended = [&] {
        paint();
        scroll->verticalScrollBar()->setValue(scroll->verticalScrollBar()->maximum());
        if (auto* last = scroll->widget()->findChild<QComboBox*>(QString("formatItemSource_%1").arg(array.items.size() - 1))) {
            last->setFocus();
        }
    };
    QObject::connect(append, &QPushButton::clicked, &dialog, [&] {
        array.items.emplace_back(std::string{});
        appended();
    });
    pair->setEnabled(false);
    for (const auto& source : sources) {
        if (source.field != QObject::tr("匹配点X") || !is_list(source.type)) { continue; }
        const auto y = std::ranges::find_if(sources, [&](const auto& field) {
            return field.ref.node == source.ref.node && field.field == QObject::tr("匹配点Y") && is_list(field.type);
        });
        if (y == sources.end()) { continue; }
        pair->setEnabled(true);
        QObject::connect(pair, &QPushButton::clicked, &dialog, [&, x = &source, y] {
            for (const auto* field : {x, &*y}) {
                auto sub = new_format_subscription();
                bind_source(sub, *field, bindings);
                array.items.emplace_back(std::move(sub));
            }
            appended();
        });
        break;
    }
    paint();
    return dialog.exec() == QDialog::Accepted;
}
} // namespace

QComboBox* format_separator(QWidget* owner, const QString& name, const QString& title, bool groups)
{
    auto* field = choice(owner, name, title, true);
    if (groups) { field->addItems({"()", "[]", "{}", "<>", "（）"}); }
    field->addItems({",", ";", "|", ":", "/", "-", " ", "，", "；"});
    field->lineEdit()->setPlaceholderText(QObject::tr("无"));
    field->setToolTip(QObject::tr("可直接输入，留空表示无分隔符"));
    field->setStyleSheet(R"(
        QComboBox { color:#2c343e; background:white; font:14px Consolas; border:1px solid #bbc4cd;
            border-radius:2px; padding:2px 6px; }
        QComboBox:focus { border-color:#eb8b2c; }
        QComboBox QLineEdit { border:0; background:white; color:#2c343e; padding:0; }
        QComboBox QAbstractItemView { background:white; color:#34393f; selection-background-color:#ffead6; selection-color:#34393f; }
    )");
    return field;
}

bool edit_format_part(QWidget* owner, Part& part, bool existing, FormatBindings& bindings,
                      const FormatSources& sources, const std::string& array_separator)
{
    const QString action = existing ? QObject::tr("编辑") : QObject::tr("插入");
    if (auto* text = std::get_if<std::string>(&part)) { return text_dialog(owner, action + QObject::tr("文本"), *text); }
    if (auto* ref = std::get_if<Subscription>(&part)) {
        return subscription_dialog(owner, action + QObject::tr("订阅"), *ref, bindings, sources);
    }
    return array_dialog(owner, action + QObject::tr("数组"), std::get<Array>(part), bindings, sources, array_separator);
}
} // namespace visionpro::ui
