#include "formatting_display.hpp"
#include "communication_workspace.hpp"
#include "image_source_fields.hpp"
#include "module_display_settings.hpp"

#include <QColorDialog>
#include <QDialogButtonBox>
#include <QDoubleSpinBox>
#include <QGridLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QScrollArea>
#include <QToolButton>
#include <QVBoxLayout>

#include <algorithm>
#include <array>

namespace visionpro::ui {
namespace {
using namespace core;
using namespace workflow;

std::vector<DisplayField> format_fields(const FormatSources& sources, NodeTarget target, const QString& module)
{
    const auto own = [&](std::string_view port) {
        return IndexOutputReference{target.workflow, target.node, source_key<OutputId>(port), {}};
    };
    std::vector<DisplayField> fields{
        {module, QObject::tr("格式化结果"), "string", own("text"), true},
        {module, QObject::tr("耗时（ms）"), "float", own("elapsed_ms"), true, true},
        {module, QObject::tr("模块状态"), "int", own("module_status"), true, true},
    };
    for (const auto& source : sources) {
        const auto* type = &source.type;
        if (type->kind() == TypeKind::Optional) { type = type->element_type(); }
        const bool list = type->kind() == TypeKind::List;
        if (list) { type = type->element_type(); }
        const auto kind = type->kind();
        if (kind != TypeKind::Int64 && kind != TypeKind::Float64 && kind != TypeKind::String) { continue; }
        auto index = make_index_source(source.ref);
        auto* path = std::get_if<IndexSource>(&index);
        auto* ref = path ? std::get_if<IndexOutputReference>(path) : nullptr;
        if (!ref) { continue; }
        // Optional<List> cannot be traversed by a selector. Its first item is read after projection.
        if (source.type.kind() == TypeKind::List) { ref->selector.emplace_back(ElementSelection{0}); }
        const auto label = kind == TypeKind::Int64 ? "int" : kind == TypeKind::Float64 ? "float" : "string";
        fields.push_back({source.module, list ? source.field + "[0]" : source.field, label,
            std::move(*ref), false, kind != TypeKind::String});
    }
    return fields;
}

QString rgb(const QColor& value)
{
    return QStringLiteral("%1, %2, %3").arg(value.red()).arg(value.green()).arg(value.blue());
}
} // namespace

FormattingDisplay::FormattingDisplay(ModuleDisplayConfig display, const FormatSources& sources,
    NodeTarget target, const QString& module, QWidget* parent)
    : QWidget(parent), display_(std::move(display)), warning_(new QLabel(this))
{
    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(0, 0, 0, 0);
    auto* scroll = new QScrollArea(this);
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setWidgetResizable(true);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    root->addWidget(scroll);
    auto* body = new QWidget;
    scroll->setWidget(body);
    auto* page = new QVBoxLayout(body);
    const auto fields = format_fields(sources, target, module);
    for (const auto& option : fields) {
        if (option.numeric) { numeric_sources_.push_back(option.source); }
    }
    const auto label = [&](const IndexOutputReference& ref) {
        const auto field = std::ranges::find(fields, ref, &DisplayField::source);
        return field == fields.end() ? tr("订阅源已失效") : field->group + u'.' + field->name;
    };
    warning_->setObjectName("formatDisplayWarning");
    warning_->setStyleSheet("QLabel { color:#ba4e1b; font-size:12px; }");
    warning_->setWordWrap(true);
    result_text_settings(*page, module_display::text(display_, module_display::format_text), module_display::format_text,
        fields, {}, label, [this](const ModuleDisplayChange& change) {
            change(display_);
            update_warning();
        }, warning_);
    update_warning();
}

void FormattingDisplay::set_image_size(QSize size)
{
    image_size_ = size;
    update_warning();
}

bool FormattingDisplay::missing(const std::optional<IndexOutputReference>& source) const
{
    return source && std::ranges::find(numeric_sources_, *source) == numeric_sources_.end();
}

void FormattingDisplay::update_warning()
{
    const auto text = module_display::text(display_, module_display::format_text);
    const auto outside = [](int start, int length) { return start < 0 || (length > 0 && start >= length); };
    QString message;
    if (text.layer.visible && QString::fromStdString(text.caption).trimmed().isEmpty()) {
        message = tr("请填写文本内容或关闭文本显示");
    } else if (missing(text.text_x_source) || missing(text.text_y_source)) {
        message = tr("位置订阅源已失效，请重新选择");
    } else if (text.layer.visible && ((!text.text_x_source && outside(text.text_x, image_size_.width()))
            || (!text.text_y_source && outside(text.text_y, image_size_.height())))) {
        message = tr("文字起点在图像范围外");
    }
    warning_->setText(message);
    warning_->setVisible(!message.isEmpty());
}

bool FormattingDisplay::validate(QString& message)
{
    message.clear();
    for (auto* spin : findChildren<QDoubleSpinBox*>()) {
        if (!spin->hasAcceptableInput()) {
            message = tr("请检查%1").arg(spin->accessibleName());
            spin->setFocus();
            return false;
        }
        spin->interpretText();
    }
    const auto text = module_display::text(display_, module_display::format_text);
    if (text.layer.visible && QString::fromStdString(text.caption).trimmed().isEmpty()) {
        message = tr("请填写文本内容或关闭文本显示");
        findChild<QLineEdit*>("formatCaption")->setFocus();
        return false;
    }
    const auto valid = [&](const char* id, const std::optional<IndexOutputReference>& ref) {
        auto* field = findChild<QLineEdit*>(id);
        if (missing(ref)) {
            message = tr("位置订阅源已失效，请重新选择");
        } else if (!ref && !field->hasAcceptableInput()) {
            message = tr("请检查%1").arg(field->accessibleName());
        } else { return true; }
        field->setFocus();
        return false;
    };
    return valid("formatTextX", text.text_x_source) && valid("formatTextY", text.text_y_source);
}

QColor formatting_display_color(QWidget* owner, const QString& title, const QColor& initial)
{
    static constexpr std::array colors{
        "#ffffff", "#000000", "#d5d7dc", "#1d4d82", "#4e8bc2", "#b44848", "#799734", "#7867aa", "#43b8bc", "#f79440",
        "#ff0000", "#ff604e", "#ffff00", "#66ff00", "#00ff00", "#00ffff", "#1495ff", "#0000ff", "#9900ff", "#ff00ff"};
    QDialog dialog(owner);
    dialog.setObjectName("formatPalette");
    dialog.setFixedWidth(328);
    auto* shell = new QVBoxLayout(&dialog);
    shell->setContentsMargins(0, 0, 0, 0);
    shell->setSpacing(0);
    add_communication_title(dialog, *shell, title);
    auto* body = new QVBoxLayout;
    body->setContentsMargins(18, 16, 18, 16);
    body->setSpacing(11);
    shell->addLayout(body);
    body->addWidget(new QLabel(QObject::tr("主题颜色")));
    auto* grid = new QGridLayout;
    grid->setSpacing(5);
    body->addLayout(grid);
    auto* line = new QHBoxLayout;
    body->addLayout(line);
    auto* more = new QToolButton;
    more->setFixedSize(55, 25);
    more->setAccessibleName(QObject::tr("更多颜色"));
    auto* output = new QLabel;
    line->addWidget(new QLabel(more->accessibleName()));
    line->addWidget(more);
    line->addWidget(output, 1);
    QColor selected;
    std::array<QToolButton*, colors.size()> choices{};
    const auto select = [&](const QColor& next) {
        if (!next.isValid()) { return; }
        selected = next;
        output->setText(rgb(next));
        more->setStyleSheet(QStringLiteral("QToolButton {background:%1; border:1px solid #a9aeb6;}").arg(next.name()));
        for (std::size_t i = 0; i < colors.size(); ++i) { choices[i]->setChecked(next.name() == colors[i]); }
    };
    for (std::size_t i = 0; i < colors.size(); ++i) {
        auto* choice = choices[i] = new QToolButton;
        const QColor color(colors[i]);
        choice->setCheckable(true);
        choice->setAccessibleName(rgb(color));
        choice->setToolTip(rgb(color));
        choice->setFixedSize(24, 21);
        choice->setStyleSheet(QStringLiteral(
            "QToolButton {background:%1;border:1px solid rgba(0,0,0,34);border-radius:0px;}"
            "QToolButton:checked,QToolButton:hover,QToolButton:focus {border:2px solid #ea750b;}").arg(color.name()));
        grid->addWidget(choice, static_cast<int>(i / 10), static_cast<int>(i % 10));
        QObject::connect(choice, &QToolButton::clicked, &dialog, [&, color] { select(color); });
    }
    QObject::connect(more, &QToolButton::clicked, &dialog, [&] {
        select(QColorDialog::getColor(selected, &dialog, title));
    });
    select(initial);
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Cancel | QDialogButtonBox::Ok);
    buttons->button(QDialogButtonBox::Cancel)->setText(QObject::tr("取消"));
    buttons->button(QDialogButtonBox::Ok)->setText(QObject::tr("确定"));
    QObject::connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    add_communication_footer(*shell, buttons);
    return dialog.exec() == QDialog::Accepted ? selected : QColor{};
}

} // namespace visionpro::ui
