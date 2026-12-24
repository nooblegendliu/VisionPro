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
    using namespace tools::formatting;
    const auto* stored = source_value(node, "settings");
    if (!stored) { return QObject::tr("尚未添加数据"); }
    const auto parsed = decode(*stored);
    if (const auto* error = std::get_if<core::Diagnostic>(&parsed)) { return QString::fromStdString(error->message); }
    const auto& config = std::get<Configuration>(parsed);
    const auto literal = [](const auto& s) { return visible_format_text(QString::fromStdString(s)); };
    QStringList lines{QObject::tr("分隔符「%1」 · 数组间分隔符「%2」")
        .arg(literal(config.separator),literal(config.array_separator))};
    const auto label = [&](core::InputId id) {
        const auto trace = std::ranges::find(bindings, workflow::BindingTarget{id}, &workflow::RunBindingTrace::target);
        const auto bound = std::ranges::find(node.bindings, workflow::BindingTarget{id}, &workflow::Binding::target);
        QString field = QString::fromUtf8(id.text());
        if (bound != node.bindings.end() && bound->sources.size() == 1) {
            if (const auto* output = std::get_if<workflow::OutputReference>(&bound->sources.front())) {
                if (const auto* key = std::get_if<core::OutputId>(&output->output)) {
                    field = QString::fromStdString(output->node.to_string()).left(8) + u'.' + QString::fromUtf8(key->text());
                }
            }
        }
        if (!bindings.empty() && trace == bindings.end()) { field += QObject::tr("（无本次输入）"); }
        return field;
    };
    const auto describe = [&](const auto& item, bool standalone) {
        if (const auto* s = std::get_if<std::string>(&item)) { return QStringLiteral("「") + literal(*s) + u'」'; }
        const auto& ref = std::get<Subscription>(item);
        auto name = label(ref.id) + u'(' + QString::fromStdString(ref.format) + u')';
        if (standalone && ref.list) { name += QStringLiteral("[%1]").arg(ref.index); }
        return name;
    };
    const QString ends[]{QString(),QStringLiteral("\\r"),QStringLiteral("\\n"),QStringLiteral("\\r\\n")};
    for (const auto& row : config.rows) {
        QStringList parts;
        for (const auto& part : row.parts) {
            if (const auto* array = std::get_if<Array>(&part)) {
                QStringList columns;
                for (const auto& item : array->items) { columns.append(describe(item,false)); }
                QString index = "*";
                if (const auto* fixed = std::get_if<std::uint32_t>(&array->index)) { index = QString::number(*fixed); }
                if (const auto* source = std::get_if<core::InputId>(&array->index)) { index = label(*source); }
                parts.append(u'{' + columns.join(literal(array->separator)) + "}[" + index + u']');
            } else { parts.append(describe(part,true)); }
        }
        lines.append(QString::number(lines.size()-1) + QStringLiteral(" · ") + parts.join(u' ') + ends[static_cast<int>(row.end)]);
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
