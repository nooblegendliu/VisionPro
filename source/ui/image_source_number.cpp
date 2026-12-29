#include "image_source_number.hpp"

#include <QApplication>
#include <QBoxLayout>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QMouseEvent>
#include <QScreen>
#include <QSignalBlocker>
#include <QSlider>
#include <QToolButton>
#include <QUndoStack>

#include <algorithm>
#include <cmath>
#include <limits>

namespace visionpro::ui {
namespace {
using namespace core;

class NumberEdit final : public QLineEdit {
public:
    NumberEdit(QWidget* owner, QUndoStack& history, ConfigValue current, const SourceNumberRange& range,
        std::function<bool(const ConfigValue&)> commit)
        : QLineEdit(owner), history_(history), value_(std::move(current)), range_(range), commit_(std::move(commit))
    {
        const auto arrow = [this](int sign) {
            auto* button = new QToolButton(this);
            button->setObjectName(sign > 0 ? "sourceStepUp" : "sourceStepDown");
            button->setAccessibleName(sign > 0 ? tr("增加") : tr("减少"));
            button->setFocusPolicy(Qt::NoFocus);
            button->setAutoRepeat(true);
            button->setAutoRepeatDelay(400);
            button->setAutoRepeatInterval(70);
            button->setIcon(QIcon(sign > 0 ? ":/workspace/icons/up.svg" : ":/workspace/icons/down.svg"));
            button->setIconSize({8, 5});
            button->installEventFilter(this);
            connect(button, &QToolButton::pressed, this, [this,sign] { step(sign); });
            return button;
        };
        up_ = arrow(1);
        down_ = arrow(-1);
        setTextMargins(0, 0, 18, 0);
        setToolTip(tr("%1 – %2 %3").arg(integer() ? QStringLiteral("0") : decimal(range.minimum),
            integer() ? QString::number(limit()) : decimal(range.maximum), range.unit).trimmed());
        connect(this, &QLineEdit::textEdited, this, [this](const QString& text) {
            bool ok{};
            if (integer()) {
                const auto n = text.toLongLong(&ok);
                ok = ok && n >= 0 && n <= limit();
                if (ok) { submit(ConfigValue::integer(n)); }
            } else {
                const double n = text.toDouble(&ok);
                ok = ok && !text.endsWith('.') && std::isfinite(n) && n >= range_.minimum && n <= range_.maximum
                    && std::abs(quantize(n) - n) <= 1e-10 * std::max(1., std::abs(n));
                if (ok) { submitReal(n); }
            }
            indicate(ok);
        });
        connect(this, &QLineEdit::editingFinished, this, [this] { restore(); });
        restore();
    }
    ~NumberEdit() override { finishGesture(); }

private:
    static QString decimal(double n) { return QString::number(n, 'g', 15); }
    bool integer() const { return value_.as_int64() != nullptr; }
    qint64 limit() const
    {
        constexpr auto maximum = std::numeric_limits<qint64>::max();
        return range_.maximum >= static_cast<double>(maximum) ? maximum : static_cast<qint64>(range_.maximum);
    }
    double quantize(double n) const
    {
        if (range_.increment <= 0) { return n; }
        const auto steps = std::round((n - range_.minimum) / range_.increment);
        return range_.minimum + std::clamp(steps, 0., std::floor((range_.maximum-range_.minimum)/range_.increment + 1e-9))
            * range_.increment;
    }
    void indicate(bool good)
    {
        setStyleSheet(good ? QString{} : QStringLiteral("QLineEdit { border:1px solid #c1342c; }"));
        setAccessibleDescription(good ? toolTip() : tr("数值无效，允许范围 %1").arg(toolTip()));
    }
    void restore()
    {
        indicate(true);
        setText(integer() ? QString::number(*value_.as_int64()) : decimal(*value_.as_float64()));
        updateRange();
    }
    void updateRange()
    {
        up_->setEnabled(integer() ? *value_.as_int64() < limit() : *value_.as_float64() < quantize(range_.maximum));
        down_->setEnabled(integer() ? *value_.as_int64() > 0 : *value_.as_float64() > range_.minimum);
        if (scale_) {
            const auto n = integer() ? static_cast<double>(*value_.as_int64()) : *value_.as_float64();
            const QSignalBlocker lock(scale_);
            const double span = range_.maximum - range_.minimum;
            scale_->setValue(span > 0 ? qRound(std::clamp((n - range_.minimum) / span, 0., 1.) * scale_->maximum()) : 0);
        }
    }
    void submit(const ConfigValue& next)
    {
        if (next == value_) { return; }
        if (gesture_ && !macro_) {
            history_.beginMacro(tr("调整图像源参数"));
            macro_ = true;
        }
        if (commit_(next)) { value_ = next; }
        updateRange();
    }
    void submitReal(double n)
    {
        auto value = ConfigValue::real(n);
        if (auto* valid = std::get_if<ConfigValue>(&value)) { submit(*valid); }
    }
    void step(int direction)
    {
        if (integer()) {
            const auto v = *value_.as_int64();
            if (direction > 0 ? v < limit() : v > 0) { submit(ConfigValue::integer(v + direction)); }
        } else {
            const double step = range_.increment > 0 ? range_.increment : 0.01;
            submitReal(quantize(std::clamp(*value_.as_float64() + direction * step, range_.minimum, range_.maximum)));
        }
        restore();
    }
    void finishGesture()
    {
        gesture_ = false;
        if (macro_) {
            macro_ = false;
            history_.endMacro();
        }
        if (!floating_ || !floating_->isVisible()) { qApp->removeEventFilter(this); }
    }
    bool eventFilter(QObject* receiver, QEvent* event) override
    {
        if (event->type() == QEvent::MouseButtonPress) {
            if (receiver == up_ || receiver == down_ || (scale_ && receiver == scale_)) {
                gesture_ = true;
                qApp->installEventFilter(this);
            } else if (floating_ && floating_->isVisible() && receiver != this) {
                auto* widget = qobject_cast<QWidget*>(receiver);
                if (!widget || (widget != floating_ && !floating_->isAncestorOf(widget))) { dismiss(); }
            }
        } else if (gesture_ && event->type() == QEvent::MouseButtonRelease) {
            finishGesture();
        } else if (event->type() == QEvent::KeyPress && floating_ && floating_->isVisible()
            && static_cast<QKeyEvent*>(event)->key() == Qt::Key_Escape) {
            dismiss();
            return true;
        } else if (event->type() == QEvent::WindowDeactivate && receiver == window()) {
            dismiss();
        }
        return false;
    }
    void resizeEvent(QResizeEvent* event) override
    {
        QLineEdit::resizeEvent(event);
        up_->setGeometry(width()-24, 1, 21, height()/2-1);
        down_->setGeometry(width()-24, height()/2, 21, height()/2-1);
    }
    void hideEvent(QHideEvent* event) override { dismiss(); QLineEdit::hideEvent(event); }
    void changeEvent(QEvent* event) override
    {
        if (event->type() == QEvent::EnabledChange && !isEnabled()) { dismiss(); }
        QLineEdit::changeEvent(event);
    }
    void focusOutEvent(QFocusEvent* event) override
    {
        QLineEdit::focusOutEvent(event);
        if (!gesture_) { dismiss(); restore(); }
    }
    void keyPressEvent(QKeyEvent* event) override
    {
        if (event->key() == Qt::Key_Up || event->key() == Qt::Key_Down) {
            step(event->key() == Qt::Key_Up ? 1 : -1);
        } else { QLineEdit::keyPressEvent(event); }
    }
    void dismiss()
    {
        if (floating_) { floating_->hide(); }
        finishGesture();
    }
    void mousePressEvent(QMouseEvent* event) override
    {
        QLineEdit::mousePressEvent(event);
        if (event->button() != Qt::LeftButton || !isEnabled() || isReadOnly()) { return; }
        if (!floating_) { makeScale(); }
        const auto area = screen()->availableGeometry();
        const auto below = mapToGlobal(QPoint(0,height()+1));
        floating_->resize(width(), floating_->sizeHint().height());
        floating_->move(below.x(), below.y() + floating_->height() <= area.bottom()
            ? below.y() : mapToGlobal(QPoint(0,0)).y() - floating_->height()-1);
        updateRange();
        floating_->show();
        qApp->installEventFilter(this);
    }
    void makeScale()
    {
        floating_ = new QWidget(this, Qt::Tool | Qt::FramelessWindowHint | Qt::WindowDoesNotAcceptFocus);
        floating_->setObjectName("sourceNumberPopup");
        floating_->setAttribute(Qt::WA_ShowWithoutActivating);
        floating_->setStyleSheet(R"(
            #sourceNumberPopup { background:white; border:1px solid #c5cad0; }
            #sourceNumberPopup QLabel { font-size:11px; color:#59616b; }
            QSlider::groove:horizontal { height:3px; background:#bec5cd; }
            QSlider::handle:horizontal { background:white; border:2px solid #f48014; border-radius:6px;
                                        margin:-5px 0; width:9px; }
        )");
        auto* panel = new QVBoxLayout(floating_);
        panel->setContentsMargins(10,6,10,5);
        panel->setSpacing(0);
        scale_ = new QSlider(Qt::Horizontal, floating_);
        scale_->setFocusPolicy(Qt::NoFocus);
        scale_->setObjectName("sourceNumberSlider");
        scale_->setAccessibleName(accessibleName());
        const bool small = integer() && limit() <= 5;
        scale_->setRange(0, integer() && limit() <= 20000 ? int(limit()) : 100000);
        scale_->setFixedHeight(21);
        panel->addWidget(scale_);
        auto* labels = new QHBoxLayout;
        const int count = small ? int(limit()) : 1;
        for (int i=0; i<=count; ++i) {
            if (i) { labels->addStretch(); }
            const auto text = integer() ? QString::number(small ? i : i ? limit() : 0)
                : decimal(i ? range_.maximum : range_.minimum);
            labels->addWidget(new QLabel(text, floating_));
        }
        panel->addLayout(labels);
        connect(scale_, &QSlider::valueChanged, this, [this](int position) {
            const auto span = scale_->maximum();
            if (integer()) {
                // Split quotient and remainder before multiplication to avoid signed overflow.
                const auto hi = limit();
                submit(ConfigValue::integer((hi / span) * position + ((hi % span) * position + span/2) / span));
            } else {
                submitReal(quantize(std::lerp(range_.minimum, range_.maximum, double(position) / span)));
            }
            restore();
        });
    }

    QUndoStack& history_;
    ConfigValue value_;
    SourceNumberRange range_;
    std::function<bool(const ConfigValue&)> commit_;
    QToolButton *up_{}, *down_{};
    QWidget* floating_{};
    QSlider* scale_{};
    bool gesture_{}, macro_{};
};
} // namespace

QWidget* source_number(QWidget* owner, QUndoStack& history, const ConfigValue& current,
    const SourceNumberRange& range, const std::function<bool(const ConfigValue&)>& commit)
{
    return new NumberEdit(owner, history, current, range, commit);
}
} // namespace visionpro::ui
