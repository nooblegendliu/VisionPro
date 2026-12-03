#include "formatting_text.hpp"
#include "formatting.hpp"
#include "image_source_fields.hpp"
#include <visionpro/workflow/run_handle.hpp>
#include <algorithm>

#include <QApplication>
#include <QClipboard>
#include <QComboBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QMimeData>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QVBoxLayout>

namespace visionpro::ui {

std::optional<std::string_view> formatting_output(const workflow::NodeResult& result)
{
    if (result.data().status != workflow::ExecutionStatus::Succeeded) { return {}; }
    const auto* slot = result.output(source_key<core::OutputId>("text"));
    const auto* value = slot ? std::get_if<core::DataValue>(&slot->content) : nullptr;
    return value && value->as_string() ? std::optional<std::string_view>{*value->as_string()} : std::nullopt;
}

QString formatting_snapshot_text(const workflow::Node& node, std::span<const workflow::RunBindingTrace> bindings)
{
    const bool combine = source_flag(node, "format_combine");
    const auto* separator = source_value(node, "group_separator");
    const auto group_separator = separator && separator->as_string() ? QString::fromUtf8(*separator->as_string()) : QString{};
    QStringList lines{QObject::tr("组间分隔符「%1」 · 结束符 %2 · 补零%3 · 合并%4")
        .arg(visible_format_text(group_separator), QString::fromUtf8(source_enum(node, "terminator", "None")),
            source_flag(node, "zero_fill", true) ? QObject::tr("开") : QObject::tr("关"),
            combine ? QObject::tr("开") : QObject::tr("关"))};
    if (const auto* configured = source_value(node, "groups")) {
        const auto decoded = tools::formatting::decode_groups(*configured);
        if (const auto* groups = std::get_if<std::vector<tools::formatting::Group>>(&decoded)) {
            for (const auto& group : *groups) {
                QStringList rules;
                int subscribed = 0, skipped = 0;
                for (const auto& rule : group.rules) {
                    QString name = QString::fromUtf8(rule.id.text());
                    if (rule.constant) {
                        if (const auto* s = rule.constant->as_string()) { name = QObject::tr("「%1」").arg(visible_format_text(QString::fromUtf8(*s))); }
                        else if (const auto* i = rule.constant->as_int64()) { name = QString::number(*i); }
                        else if (const auto* f = rule.constant->as_float64()) { name = QString::number(*f, 'g', 17); }
                    } else if (combine) {
                        ++subscribed;
                        const auto bound = std::ranges::find(bindings, workflow::BindingTarget{rule.id}, &workflow::RunBindingTrace::target);
                        if (bound != bindings.end() && std::ranges::any_of(bound->sources, [](const workflow::SourceTrace& source) {
                            return !source.selector_step && source.accepted_absence == workflow::MissingReason::NotSelected;
                        })) { ++skipped; }
                    }
                    rules.append(name + QStringLiteral(" (") + QString::fromStdString(tools::formatting::spec_text(rule.format)) + u')');
                }
                auto name = QString::fromUtf8(group.name);
                if (subscribed && skipped == subscribed) { name += QObject::tr("（本轮未选中）"); }
                lines.append(name + QStringLiteral(" · ") + rules.join(QStringLiteral("、")));
            }
        }
    }
    return lines.join(u'\n');
}

QString visible_format_text(const QString& raw)
{
    QString result;
    for (const auto ch : raw) {
        switch (ch.unicode()) {
        case '\\': result += QStringLiteral("\\\\"); break;
        case '\r': result += QStringLiteral("\\r"); break;
        case '\n': result += QStringLiteral("\\n"); break;
        case '\t': result += QStringLiteral("\\t"); break;
        case 0: result += QStringLiteral("\\0"); break;
        default:
            if (ch.unicode() < 32 || ch.unicode() == 127) {
                result += QStringLiteral("\\x%1").arg(static_cast<unsigned>(ch.unicode()), 2, 16, QLatin1Char('0'));
            } else { result += ch; }
        }
    }
    return result;
}

core::Result<QString> parse_visible_format_text(const QString& visible)
{
    QString result;
    for (qsizetype i = 0; i < visible.size(); ++i) {
        const auto ch = visible.at(i);
        if (ch != u'\\') { result += ch; continue; }
        if (++i < visible.size()) {
            switch (visible.at(i).unicode()) {
            case '\\': result += u'\\'; continue;
            case 'r': result += u'\r'; continue;
            case 'n': result += u'\n'; continue;
            case 't': result += u'\t'; continue;
            case '0': result += QChar{0}; continue;
            case 'x':
                if (i + 2 < visible.size()) {
                    const auto hex = QStringView{visible}.sliced(i + 1, 2);
                    const auto digit = [](QChar c) { return (c >= u'0' && c <= u'9') || (c >= u'a' && c <= u'f') || (c >= u'A' && c <= u'F'); };
                    if (digit(hex[0]) && digit(hex[1])) {
                        result += QChar{hex.toUShort(nullptr, 16)};
                        i += 2;
                        continue;
                    }
                }
            }
        }
        return core::Diagnostic{core::ErrorCode::InvalidValue, core::Severity::Error, {}, "请输入有效的转义字符。"};
    }
    return result;
}

FormattingTextView::FormattingTextView(QWidget* parent) : QWidget(parent)
{
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    auto* header = new QHBoxLayout;
    mode_ = new QComboBox(this);
    mode_->addItems({tr("文本"), tr("可见字符"), tr("NUL 前文本")});
    mode_->setCurrentIndex(1);
    mode_->setObjectName("formatTextMode");
    mode_->setAccessibleName(tr("输出查看方式"));
    size_ = new QLabel(this);
    size_->setObjectName("formatTextBytes");
    header->addWidget(mode_);
    header->addStretch();
    header->addWidget(size_);
    layout->addLayout(header);
    text_ = new QPlainTextEdit(this);
    text_->setObjectName("formatTextOutput");
    text_->setAccessibleName(tr("格式化输出"));
    text_->setReadOnly(true);
    layout->addWidget(text_, 1);
    auto* buttons = new QHBoxLayout;
    copy_raw_ = new QPushButton(tr("复制原文"), this);
    copy_raw_->setObjectName("formatCopyRaw");
    copy_visible_ = new QPushButton(tr("复制可见字符"), this);
    copy_visible_->setObjectName("formatCopyVisible");
    buttons->addWidget(copy_raw_);
    buttons->addWidget(copy_visible_);
    buttons->addStretch();
    layout->addLayout(buttons);
    connect(mode_, &QComboBox::currentIndexChanged, this, [this] { refresh(); });
    connect(copy_raw_, &QPushButton::clicked, this, [this] {
        if (!raw_) { return; }
        auto* mime = new QMimeData;
        mime->setText(*raw_);
        // Native text clipboard formats can end at NUL. Keep an explicitly sized UTF-8 representation too.
        mime->setData("text/plain;charset=utf-8", raw_->toUtf8());
        QApplication::clipboard()->setMimeData(mime);
    });
    connect(copy_visible_, &QPushButton::clicked, this, [this] {
        if (raw_) { QApplication::clipboard()->setText(visible_format_text(*raw_)); }
    });
    set_text(std::nullopt);
}

void FormattingTextView::set_text(std::optional<std::string_view> utf8)
{
    const auto next = utf8 ? std::optional{QString::fromUtf8(utf8->data(), static_cast<qsizetype>(utf8->size()))} : std::nullopt;
    if (next == raw_ && !size_->text().isEmpty()) { return; }
    raw_ = next;
    size_->setText(utf8 ? tr("UTF-8 字节数 %1").arg(utf8->size()) : tr("UTF-8 字节数 —"));
    copy_raw_->setEnabled(utf8.has_value());
    copy_visible_->setEnabled(utf8.has_value());
    refresh();
}

void FormattingTextView::refresh()
{
    QString shown;
    if (raw_) {
        shown = *raw_;
        if (mode_->currentIndex() == 1) { shown = visible_format_text(shown); }
        else if (mode_->currentIndex() == 2) {
            const auto nul = shown.indexOf(QChar{0});
            if (nul >= 0) { shown.truncate(nul); }
        }
    }
    text_->setPlainText(shown);
}

} // namespace visionpro::ui
