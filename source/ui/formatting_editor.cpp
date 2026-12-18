#include "formatting_editor.hpp"
#include "formatting_text.hpp"
#include "run_panel.hpp"

#include <visionpro/core/schema_id_factory.hpp>
#include <QCheckBox>
#include <QComboBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QGroupBox>
#include <QHeaderView>
#include <QInputDialog>
#include <QLabel>
#include <QLineEdit>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QTreeWidget>
#include <QUuid>
#include <QVBoxLayout>
#include <algorithm>
#include <limits>

namespace visionpro::ui {
namespace {
using namespace tools::formatting;
using core::ConfigValue;
using core::Diagnostic;

template<class Id> Id new_key(const char* prefix)
{
    const auto text = prefix + QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString();
    return std::get<Id>(core::SchemaIdFactory::parse<Id>(text));
}

Group new_group(std::size_t number)
{
    return {new_key<core::SchemaId>("group_"), QObject::tr("组 %1").arg(number).toStdString(), {}};
}

QString scalar_name(Scalar type)
{
    switch (type) {
    case Scalar::String: return QObject::tr("文本");
    case Scalar::Integer: return QObject::tr("整数");
    case Scalar::Real: return QObject::tr("浮点");
    }
    return {};
}

QString constant_text(const ConfigValue& value)
{
    if (const auto* text = value.as_string()) { return QString::fromUtf8(*text); }
    if (const auto* number = value.as_int64()) { return QString::number(*number); }
    return QString::number(*value.as_float64(), 'g', std::numeric_limits<double>::max_digits10);
}

QString diagnostic_text(const Diagnostic& issue)
{
    QStringList location;
    for (const auto& step : issue.location.path) {
        if (const auto* index = std::get_if<core::DiagnosticElementIndex>(&step)) {
            location.append(location.isEmpty() ? QObject::tr("第 %1 组").arg(index->value + 1)
                                               : QObject::tr("第 %1 项").arg(index->value + 1));
        }
    }
    location.append(QString::fromStdString(issue.message));
    return location.join(QStringLiteral(" · "));
}

template<class Action>
QPushButton* button(QHBoxLayout& layout, const QString& label, const char* name, Action action)
{
    auto* field = new QPushButton(label);
    field->setObjectName(name);
    layout.addWidget(field);
    QObject::connect(field, &QPushButton::clicked, field, action);
    return field;
}

std::optional<Rule> rule_dialog(QWidget* owner, const std::vector<Group>& groups, int& group_index, const Rule* original, bool escaped)
{
    QDialog dialog(owner);
    dialog.setObjectName("formatRuleDialog");
    dialog.setWindowTitle(original ? QObject::tr("编辑格式项") : QObject::tr("添加格式项"));
    auto* layout = new QVBoxLayout(&dialog);
    auto* form = new QFormLayout;
    layout->addLayout(form);
    auto* destination = new QComboBox(&dialog);
    destination->setObjectName("formatRuleGroup");
    for (const auto& group : groups) { destination->addItem(QString::fromUtf8(group.name)); }
    destination->setCurrentIndex(group_index);
    form->addRow(QObject::tr("所属规则组"), destination);
    auto* kind = new QComboBox(&dialog);
    kind->setObjectName("formatRuleKind");
    const bool initial_constant = !original || original->constant.has_value();
    auto* mode = new QComboBox(&dialog);
    mode->setObjectName("formatRuleSource");
    mode->addItems({QObject::tr("常量"), QObject::tr("订阅")});
    mode->setCurrentIndex(initial_constant ? 0 : 1);
    form->addRow(QObject::tr("数据来源"), mode);
    for (const auto scalar : {Scalar::String, Scalar::Integer, Scalar::Real}) {
        kind->addItem(scalar_name(scalar), static_cast<int>(scalar));
    }
    kind->setCurrentIndex(kind->findData(static_cast<int>(original ? original->type : Scalar::String)));
    form->addRow(QObject::tr("类型"), kind);
    auto* list = new QCheckBox(QObject::tr("订阅整个数组"), &dialog);
    list->setObjectName("formatRuleList");
    list->setChecked(original && original->list);
    form->addRow(list);
    const QString initial_text = original && original->constant ? constant_text(*original->constant) : QString{};
    // QTextDocument normalizes CR. Retain the escaped representation when editing such a constant.
    const bool edit_escaped = escaped || initial_text.contains(u'\r');
    auto* content = new QPlainTextEdit(&dialog);
    content->setObjectName("formatRuleContent");
    content->setTabChangesFocus(true);
    content->setMaximumHeight(83);
    const auto original_content = edit_escaped ? visible_format_text(initial_text) : initial_text;
    content->setPlainText(original_content);
    auto* content_label = new QLabel(&dialog);
    form->addRow(content_label, content);
    auto* conversion = new QComboBox(&dialog);
    conversion->setObjectName("formatRuleConversion");
    auto* width = new QSpinBox(&dialog);
    width->setObjectName("formatRuleWidth");
    width->setRange(0, max_format_extent);
    width->setValue(original ? original->format.width : 0);
    auto* precision = new QSpinBox(&dialog);
    precision->setObjectName("formatRulePrecision");
    precision->setRange(0, max_format_extent);
    form->addRow(QObject::tr("输出规范"), conversion);
    form->addRow(QObject::tr("最小宽度"), width);
    auto* precision_label = new QLabel(&dialog);
    form->addRow(precision_label, precision);
    auto* spec = new QLineEdit(&dialog);
    spec->setObjectName("formatRuleSpec");
    spec->setPlaceholderText(QObject::tr("例如 %10.3f"));
    form->addRow(QObject::tr("规范简写"), spec);
    auto* split = new QCheckBox(QObject::tr("拆分文本"), &dialog);
    split->setObjectName("formatRuleSplit");
    split->setChecked(original && original->string_split.has_value());
    form->addRow(split);
    auto* split_text = new QLineEdit(&dialog);
    split_text->setObjectName("formatSplitText");
    split_text->setText(original && original->string_split ? visible_format_text(QString::fromUtf8(*original->string_split)) : QStringLiteral(","));
    form->addRow(QObject::tr("拆分符（可见字符）"), split_text);
    auto* selection = new QLineEdit(original ? QString::fromStdString(original->selection) : QStringLiteral("*"), &dialog);
    selection->setObjectName("formatArraySelection");
    selection->setPlaceholderText(QStringLiteral("* / 0,2 / 1~ / ~3 / 1~3"));
    selection->setToolTip(QObject::tr("* 取全部。可填写下标列表或闭区间，区间端点可省略。"));
    auto* separator = new QLineEdit(original ? visible_format_text(QString::fromUtf8(original->array_separator)) : QStringLiteral(","), &dialog);
    separator->setObjectName("formatArraySeparator");
    form->addRow(QObject::tr("数组下标"), selection);
    form->addRow(QObject::tr("元素分隔符（可见字符）"), separator);

    const auto scalar = [&] { return static_cast<Scalar>(kind->currentData().toInt()); };
    const auto update = [&] {
        const bool constant = mode->currentIndex() == 0;
        form->setRowVisible(content, constant);
        content_label->setText(scalar() == Scalar::String && edit_escaped ? QObject::tr("内容（可见字符）") : QObject::tr("内容"));
        form->setRowVisible(list, !constant);
        const bool array = !constant && list->isChecked();
        const bool can_split = scalar() == Scalar::String && !array;
        form->setRowVisible(split, can_split);
        form->setRowVisible(split_text, can_split && split->isChecked());
        const bool sequence = array || (can_split && split->isChecked());
        form->setRowVisible(selection, sequence);
        form->setRowVisible(separator, sequence);
        form->setRowVisible(precision, scalar() == Scalar::Real);
    };
    const auto update_precision = [&] {
        const auto letter = conversion->currentData().toChar();
        precision->setMinimum(letter == u'g' ? 1 : 0);
        precision->setValue(original && original->format.conversion == letter.toLatin1() && original->format.precision
            ? *original->format.precision : letter == u'f' ? 3 : 6);
        precision_label->setText(letter == u'g' ? QObject::tr("有效数字") : QObject::tr("小数位数"));
    };
    const auto formats = [&] {
        const QSignalBlocker block(conversion);
        conversion->clear();
        const auto add = [&](const QString& name, QChar letter) { conversion->addItem(name, letter); };
        if (scalar() == Scalar::String) { add(QObject::tr("原样（s）"), u's'); }
        if (scalar() == Scalar::Integer) { add(QObject::tr("十进制（d）"), u'd'); }
        if (scalar() == Scalar::Real) {
            add(QObject::tr("固定小数（f）"), u'f');
            add(QObject::tr("通用（g）"), u'g');
            add(QObject::tr("科学计数（e）"), u'e');
            add(QObject::tr("科学计数（E）"), u'E');
        }
        if (original && original->type == scalar()) { conversion->setCurrentIndex(conversion->findData(QChar::fromLatin1(original->format.conversion))); }
        update_precision();
        update();
    };
    QObject::connect(kind, &QComboBox::currentIndexChanged, &dialog, formats);
    QObject::connect(mode, &QComboBox::currentIndexChanged, &dialog, update);
    QObject::connect(list, &QCheckBox::toggled, &dialog, update);
    QObject::connect(split, &QCheckBox::toggled, &dialog, update);
    QObject::connect(conversion, &QComboBox::currentIndexChanged, &dialog, update_precision);
    formats();
    const auto write_spec = [&] {
        spec->setText(QString::fromStdString(spec_text({conversion->currentData().toChar().toLatin1(), width->value(),
            scalar() == Scalar::Real ? std::optional{precision->value()} : std::nullopt})));
    };
    write_spec();
    if (original && !original->format.precision) { spec->setText(QString::fromStdString(spec_text(original->format))); }
    const auto read_spec = [&] {
        const auto parsed = parse_spec(spec->text().toStdString());
        const auto* options = std::get_if<FormatSpec>(&parsed);
        if (!options) { return; }
        const auto index = conversion->findData(QChar::fromLatin1(options->conversion));
        if (index < 0) { return; }
        const QSignalBlocker c(conversion), w(width), p(precision);
        conversion->setCurrentIndex(index);
        update_precision();
        width->setValue(options->width);
        if (options->precision) { precision->setValue(*options->precision); }
    };
    QObject::connect(spec, &QLineEdit::editingFinished, &dialog, read_spec);
    QObject::connect(kind, &QComboBox::currentIndexChanged, &dialog, write_spec);
    QObject::connect(conversion, &QComboBox::currentIndexChanged, &dialog, write_spec);
    QObject::connect(width, &QSpinBox::valueChanged, &dialog, write_spec);
    QObject::connect(precision, &QSpinBox::valueChanged, &dialog, write_spec);
    auto* issue = new QLabel(&dialog);
    issue->setTextFormat(Qt::PlainText);
    issue->setWordWrap(true);
    layout->addWidget(issue);
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
    layout->addWidget(buttons);
    std::optional<Rule> result;
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    QObject::connect(buttons, &QDialogButtonBox::accepted, &dialog, [&] {
        Rule rule{original ? original->id : new_key<core::InputId>("input_"), scalar()};
        const bool constant = mode->currentIndex() == 0;
        rule.list = !constant && list->isChecked();
        rule.optional = original && !constant && !original->constant && original->type == rule.type
            && original->list == rule.list && original->optional;
        const auto parsed = parse_spec(spec->text().toStdString());
        if (const auto* error = std::get_if<Diagnostic>(&parsed)) { issue->setText(QString::fromStdString(error->message)); return; }
        rule.format = std::get<FormatSpec>(parsed);
        const auto decoded = [&](const QString& text, bool visible, std::string& out) {
            auto decoded_text = visible ? parse_visible_format_text(text) : core::Result<QString>{text};
            if (const auto* error = std::get_if<Diagnostic>(&decoded_text)) { issue->setText(QString::fromStdString(error->message)); return false; }
            out = std::get<QString>(decoded_text).toStdString();
            return true;
        };
        if (constant && original && original->constant && original->type == rule.type && content->toPlainText() == original_content) {
            rule.constant = original->constant;
        } else if (constant) {
            const auto text = content->toPlainText();
            core::Result<ConfigValue> value = ConfigValue::integer(0);
            bool ok = true;
            if (scalar() == Scalar::String) {
                std::string raw;
                if (!decoded(text, edit_escaped, raw)) { return; }
                value = ConfigValue::string(std::move(raw));
            } else if (scalar() == Scalar::Integer) {
                value = ConfigValue::integer(text.toLongLong(&ok));
            } else {
                value = ConfigValue::real(text.toDouble(&ok));
            }
            if (!ok) { issue->setText(QObject::tr("请输入此类型的有效数值。")); return; }
            if (const auto* error = std::get_if<Diagnostic>(&value)) { issue->setText(QString::fromStdString(error->message)); return; }
            rule.constant = std::get<ConfigValue>(std::move(value));
        }
        if (rule.type == Scalar::String && !rule.list && split->isChecked()) {
            rule.string_split.emplace();
            if (!decoded(split_text->text(), true, *rule.string_split)) { return; }
        }
        if (rule.list || rule.string_split) {
            rule.selection = selection->text().toStdString();
            if (!decoded(separator->text(), true, rule.array_separator)) { return; }
        }
        Configuration check;
        const auto& group = groups.at(destination->currentIndex());
        check.groups.push_back({group.id, group.name, {rule}});
        const auto compiled = compile_format(check);
        if (const auto* error = std::get_if<Diagnostic>(&compiled)) { issue->setText(QString::fromStdString(error->message)); return; }
        result = std::move(rule);
        group_index = destination->currentIndex();
        dialog.accept();
    });
    dialog.resize(410, dialog.sizeHint().height());
    dialog.exec();
    return result;
}
} // namespace

FormattingEditor::FormattingEditor(Configuration config, std::map<core::InputId, QString> sources, FormatSelection selection,
    Save save, Subscribe subscribe, QWidget* parent)
    : QWidget(parent), config_(std::move(config)), program_(compile_format(config_)), sources_(std::move(sources)), selection_(std::move(selection)),
      save_(std::move(save)), subscribe_(std::move(subscribe))
{
    setObjectName("formattingEditor");
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    auto* settings = new QGroupBox(tr("格式参数"), this);
    auto* form = new QFormLayout(settings);
    auto* flags = new QHBoxLayout;
    auto* combine = new QCheckBox(tr("格式化合并"), settings);
    combine->setObjectName("formatCombine");
    combine->setChecked(config_.format_combine);
    combine->setToolTip(tr("跳过本轮未选中分支的输入。"));
    auto* zero = new QCheckBox(tr("数值补零"), settings);
    zero->setObjectName("formatZeroFill");
    zero->setChecked(config_.zero_fill);
    flags->addWidget(combine);
    flags->addWidget(zero);
    flags->addStretch();
    form->addRow(flags);
    auto* visible = new QCheckBox(tr("字符操作：显示控制字符"), settings);
    visible->setObjectName("formatVisibleControls");
    visible->setChecked(selection_.escaped);
    form->addRow(visible);
    auto* group_separator = new QLineEdit(visible_format_text(QString::fromUtf8(config_.group_separator)), settings);
    group_separator->setObjectName("formatGroupSeparator");
    form->addRow(tr("组间分隔符（可见字符）"), group_separator);
    auto* ending = new QComboBox(settings);
    ending->setObjectName("formatTerminator");
    ending->addItem(tr("无"), static_cast<int>(Terminator::None));
    ending->addItem(QStringLiteral("CR"), static_cast<int>(Terminator::CR));
    ending->addItem(QStringLiteral("LF"), static_cast<int>(Terminator::LF));
    ending->addItem(QStringLiteral("CRLF"), static_cast<int>(Terminator::CRLF));
    ending->setCurrentIndex(ending->findData(static_cast<int>(config_.terminator)));
    form->addRow(tr("字符串结束符"), ending);
    layout->addWidget(settings);

    auto* group = new QGroupBox(tr("格式化规则组"), this);
    auto* rules_layout = new QVBoxLayout(group);
    groups_ = new QComboBox(group);
    groups_->setObjectName("formatGroups");
    groups_->setAccessibleName(tr("当前规则组"));
    for (const auto& entry : config_.groups) { groups_->addItem(QString::fromUtf8(entry.name), QString::fromUtf8(entry.id.text())); }
    if (const auto index = groups_->findData(selection_.group); index >= 0) { groups_->setCurrentIndex(index); }
    rules_layout->addWidget(groups_);
    auto* group_actions = new QHBoxLayout;
    button(*group_actions, tr("添加组"), "formatGroupAdd", [this] {
        auto next = config_;
        next.groups.push_back(new_group(next.groups.size() + 1));
        selection_.group = QString::fromUtf8(next.groups.back().id.text());
        selection_.rule.clear();
        save_(next);
    });
    group_rename_ = button(*group_actions, tr("改名"), "formatGroupRename", [this] {
        auto next = config_;
        auto& group = next.groups.at(groups_->currentIndex());
        bool ok = false;
        const auto text = QInputDialog::getText(this, tr("修改组名"), tr("规则组名称"), QLineEdit::Normal, QString::fromUtf8(group.name), &ok);
        if (ok && !text.trimmed().isEmpty() && group.name != text.toStdString()) { group.name = text.toStdString(); save_(next); }
    });
    group_remove_ = button(*group_actions, tr("删除组"), "formatGroupRemove", [this] {
        auto next = config_;
        const int index = groups_->currentIndex();
        next.groups.erase(next.groups.begin() + index);
        selection_.group = next.groups.empty() ? QString{} : QString::fromUtf8(next.groups[std::min<std::size_t>(index, next.groups.size() - 1)].id.text());
        selection_.rule.clear();
        save_(next);
    });
    group_up_ = button(*group_actions, tr("上移"), "formatGroupUp", [this] { move_group(-1); });
    group_down_ = button(*group_actions, tr("下移"), "formatGroupDown", [this] { move_group(1); });
    group_actions->addStretch();
    rules_layout->addLayout(group_actions);
    rows_ = new QTreeWidget(group);
    rows_->setObjectName("formatRules");
    rows_->setAccessibleName(tr("格式项"));
    rows_->setRootIsDecorated(false);
    rows_->setAlternatingRowColors(true);
    rows_->setHeaderLabels({tr("序号"), tr("类型"), tr("规范"), tr("数据来源"), tr("下标 / 内容")});
    for (int column = 0; column < 4; ++column) { rows_->header()->setSectionResizeMode(column, QHeaderView::ResizeToContents); }
    rules_layout->addWidget(rows_);
    auto* row_actions = new QHBoxLayout;
    button(*row_actions, tr("添加输入…"), "formatRuleAdd", [this] { edit_rule(false); });
    row_edit_ = button(*row_actions, tr("编辑 / 分组…"), "formatRuleEdit", [this] { edit_rule(true); });
    row_subscribe_ = button(*row_actions, tr("订阅…"), "formatRuleSubscribe", [this] {
        const auto& rule = config_.groups.at(groups_->currentIndex()).rules.at(rows_->indexOfTopLevelItem(rows_->currentItem()));
        subscribe_(rule.id);
    });
    row_remove_ = button(*row_actions, tr("删除"), "formatRuleRemove", [this] {
        auto next = config_;
        auto& rules = next.groups.at(groups_->currentIndex()).rules;
        const int index = rows_->indexOfTopLevelItem(rows_->currentItem());
        rules.erase(rules.begin() + index);
        selection_.rule = rules.empty() ? QString{} : QString::fromUtf8(rules[std::min<std::size_t>(index, rules.size() - 1)].id.text());
        save_(next);
    });
    row_up_ = button(*row_actions, tr("上移"), "formatRuleUp", [this] { move_rule(-1); });
    row_down_ = button(*row_actions, tr("下移"), "formatRuleDown", [this] { move_rule(1); });
    row_actions->addStretch();
    rules_layout->addLayout(row_actions);
    layout->addWidget(group);

    auto* check = new QHBoxLayout;
    button(*check, tr("格式校验"), "formatValidate", [this, group_separator] {
        const auto separator = parse_visible_format_text(group_separator->text());
        if (const auto* issue = std::get_if<Diagnostic>(&separator)) {
            validation_->setText(QString::fromStdString(issue->message));
            group_separator->setFocus();
            return;
        }
        const auto* issue = std::get_if<Diagnostic>(&program_);
        validation_->setText(issue ? diagnostic_text(*issue) : tr("格式校验通过"));
        if (issue) { focus_diagnostic(issue->location); }
    });
    validation_ = new QLabel(this);
    validation_->setObjectName("formatValidation");
    validation_->setTextFormat(Qt::PlainText);
    validation_->setWordWrap(true);
    check->addWidget(validation_, 1);
    layout->addLayout(check);
    auto* preview_box = new QGroupBox(tr("草稿预览"), this);
    auto* preview_layout = new QVBoxLayout(preview_box);
    preview_state_ = new QLabel(preview_box);
    preview_state_->setObjectName("formatPreviewState");
    preview_state_->setTextFormat(Qt::PlainText);
    preview_state_->setWordWrap(true);
    preview_text_ = new FormattingTextView(preview_box);
    preview_layout->addWidget(preview_state_);
    auto* comparison = new QHBoxLayout;
    sample_ = new QLabel(preview_box);
    sample_->setObjectName("formatSampleInputs");
    sample_->setTextFormat(Qt::PlainText);
    sample_->setAlignment(Qt::AlignTop | Qt::AlignLeft);
    sample_->setTextInteractionFlags(Qt::TextSelectableByKeyboard | Qt::TextSelectableByMouse);
    sample_->setWordWrap(true);
    sample_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    comparison->addWidget(sample_, 2);
    comparison->addWidget(preview_text_, 3);
    preview_layout->addLayout(comparison);
    layout->addWidget(preview_box);
    connect(groups_, &QComboBox::currentIndexChanged, this, [this] { selection_.rule.clear(); show_group(); });
    connect(rows_, &QTreeWidget::currentItemChanged, this, [this] {
        if (auto* item = rows_->currentItem()) { selection_.rule = item->data(0, Qt::UserRole).toString(); }
        update_actions();
    });
    connect(rows_, &QTreeWidget::itemActivated, this, [this] { edit_rule(true); });
    connect(zero, &QCheckBox::toggled, this, [this](bool value) { auto next = config_; next.zero_fill = value; save_(next); });
    connect(combine, &QCheckBox::toggled, this, [this](bool value) { auto next = config_; next.format_combine = value; save_(next); });
    connect(visible, &QCheckBox::toggled, this, [this](bool value) { selection_.escaped = value; show_group(); });
    connect(ending, &QComboBox::currentIndexChanged, this, [this, ending] {
        auto next = config_;
        next.terminator = static_cast<Terminator>(ending->currentData().toInt());
        save_(next);
    });
    connect(group_separator, &QLineEdit::editingFinished, this, [this, group_separator] {
        auto decoded = parse_visible_format_text(group_separator->text());
        if (const auto* error = std::get_if<Diagnostic>(&decoded)) {
            validation_->setText(QString::fromStdString(error->message));
            return;
        }
        auto next = config_;
        next.group_separator = std::get<QString>(decoded).toStdString();
        if (next.group_separator != config_.group_separator) { save_(next); }
    });
    show_group();
}

void FormattingEditor::show_group()
{
    const auto group = groups_->currentIndex();
    const QSignalBlocker block(rows_);
    rows_->clear();
    selection_.group = groups_->currentData().toString();
    if (group >= 0) {
        for (const auto& rule : config_.groups[group].rules) {
            const auto source = sources_.find(rule.id);
            auto type = scalar_name(rule.type);
            if (rule.list) { type += tr("数组"); }
            const auto raw = rule.constant ? constant_text(*rule.constant) : QString{};
            const auto content = rule.constant ? (selection_.escaped ? visible_format_text(raw) : raw)
                : rule.list || rule.string_split ? QString::fromStdString(rule.selection) : tr("标量");
            auto* row = new QTreeWidgetItem(rows_, {QString::number(rows_->topLevelItemCount() + 1), type,
                QString::fromStdString(spec_text(rule.format)), rule.constant ? tr("常量") : source == sources_.end() ? tr("待订阅") : source->second,
                content});
            row->setData(0, Qt::UserRole, QString::fromUtf8(rule.id.text()));
            row->setToolTip(3, row->text(3));
            row->setToolTip(4, content);
            if (row->data(0, Qt::UserRole).toString() == selection_.rule) { rows_->setCurrentItem(row); }
        }
    }
    if (!rows_->currentItem() && rows_->topLevelItemCount()) { rows_->setCurrentItem(rows_->topLevelItem(0)); }
    selection_.rule = rows_->currentItem() ? rows_->currentItem()->data(0, Qt::UserRole).toString() : QString{};
    update_actions();
}

void FormattingEditor::update_actions()
{
    const int group = groups_->currentIndex(), row = rows_->indexOfTopLevelItem(rows_->currentItem());
    group_rename_->setEnabled(group >= 0);
    group_remove_->setEnabled(group >= 0);
    group_up_->setEnabled(group > 0);
    group_down_->setEnabled(group >= 0 && group + 1 < groups_->count());
    row_edit_->setEnabled(row >= 0);
    row_remove_->setEnabled(row >= 0);
    row_up_->setEnabled(row > 0);
    row_down_->setEnabled(row >= 0 && row + 1 < rows_->topLevelItemCount());
    row_subscribe_->setEnabled(group >= 0 && row >= 0 && !config_.groups[group].rules[row].constant);
}

void FormattingEditor::edit_rule(bool existing)
{
    auto next = config_;
    if (next.groups.empty()) { next.groups.push_back(new_group(1)); }
    const int start = std::max(0, groups_->currentIndex());
    int destination = start;
    auto& rules = next.groups[start].rules;
    const int row = rows_->indexOfTopLevelItem(rows_->currentItem());
    if (existing && row < 0) { return; }
    const auto result = rule_dialog(this, next.groups, destination, existing && row >= 0 ? &rules[row] : nullptr, selection_.escaped);
    if (!result) { return; }
    selection_.group = QString::fromUtf8(next.groups[destination].id.text());
    selection_.rule = QString::fromUtf8(result->id.text());
    if (existing && destination == start) { rules[row] = *result; }
    else {
        if (existing) { rules.erase(rules.begin() + row); }
        next.groups[destination].rules.push_back(*result);
    }
    save_(next);
}

void FormattingEditor::move_rule(int offset)
{
    const int row = rows_->indexOfTopLevelItem(rows_->currentItem());
    auto next = config_;
    auto& rules = next.groups.at(groups_->currentIndex()).rules;
    std::swap(rules.at(row), rules.at(row + offset));
    save_(next);
}

void FormattingEditor::move_group(int offset)
{
    const int group = groups_->currentIndex();
    auto next = config_;
    std::swap(next.groups.at(group), next.groups.at(group + offset));
    save_(next);
}

bool FormattingEditor::focus_diagnostic(const core::DiagnosticLocation& location)
{
    for (int i = 0; i < groups_->count(); ++i) {
        const auto& rules = config_.groups[i].rules;
        if (!location.input) { break; }
        const auto found = std::ranges::find(rules, *location.input, &Rule::id);
        if (found != rules.end()) {
            groups_->setCurrentIndex(i);
            rows_->setCurrentItem(rows_->topLevelItem(static_cast<int>(found - rules.begin())));
            rows_->setFocus();
            return true;
        }
    }
    if (!location.parameter || location.parameter->text() != "groups") { return false; }
    std::vector<std::size_t> indices;
    for (const auto& step : location.path) {
        if (const auto* index = std::get_if<core::DiagnosticElementIndex>(&step)) { indices.push_back(index->value); }
    }
    if (!indices.empty() && indices[0] < config_.groups.size()) {
        groups_->setCurrentIndex(static_cast<int>(indices[0]));
        if (indices.size() > 1 && indices[1] < static_cast<std::size_t>(rows_->topLevelItemCount())) {
            rows_->setCurrentItem(rows_->topLevelItem(static_cast<int>(indices[1])));
        }
    }
    rows_->setFocus();
    return true;
}

void FormattingEditor::set_preview_inputs(std::vector<core::FixedToolInput> inputs)
{
    inputs_ = std::move(inputs);
    preview();
}

void FormattingEditor::preview()
{
    QStringList samples;
    for (const auto& group : config_.groups) {
        for (const auto& rule : group.rules) {
            const auto input = std::ranges::find(inputs_, rule.id, &core::FixedToolInput::id);
            const auto value = rule.constant ? shared_value_text(*rule.constant)
                : input == inputs_.end() ? tr("待输入") : shared_value_text(input->value);
            const auto source = sources_.find(rule.id);
            const auto name = rule.constant ? tr("常量") : source != sources_.end() ? source->second : tr("待订阅");
            samples << tr("%1 · %2").arg(name, value);
        }
    }
    sample_->setText(tr("输入样本\n%1").arg(samples.isEmpty() ? tr("暂无规则") : samples.join(u'\n')));
    const auto pending = [this](const QString& message) {
        preview_text_->set_text(std::nullopt);
        preview_state_->setText(message);
    };
    if (const auto* issue = std::get_if<Diagnostic>(&program_)) { pending(diagnostic_text(*issue)); return; }
    for (const auto& group : config_.groups) {
        for (const auto& rule : group.rules) {
            if (!rule.constant && std::ranges::find(inputs_, rule.id, &core::FixedToolInput::id) == inputs_.end()) {
                pending(tr("待运行 / 待输入"));
                return;
            }
        }
    }
    const auto text = render_format(std::get<FormatProgram>(program_), inputs_);
    if (const auto* issue = std::get_if<Diagnostic>(&text)) { pending(diagnostic_text(*issue)); return; }
    preview_state_->clear();
    preview_text_->set_text(std::get<std::string>(text));
}

} // namespace visionpro::ui
