#include "camera_feature_widgets.hpp"

#include <QAbstractItemView>
#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QDoubleSpinBox>
#include <QHBoxLayout>
#include <QLineEdit>
#include <QSpinBox>
#include <algorithm>
#include <cmath>
#include <limits>
#include <type_traits>

namespace visionpro::ui {
using namespace infrastructure;

namespace {
const CameraFeature* find_feature(const CameraCapabilities* capabilities, const std::string& key)
{
    if (!capabilities) return nullptr;
    const auto& features = capabilities->features;
    auto it = std::ranges::find(features, key, &CameraFeature::key);
    return it == features.end() ? nullptr : &*it;
}

enum class Type { Empty, Integer, Real, Flag, Choice, Text, LargeInteger };

bool integer_input(const CameraFeature& f)
{
    return f.key == "Width" || f.key == "Height" || f.integral;
}

Type field_type(const std::string& key, const CameraFeature* feature)
{
    if (feature && integer_input(*feature)) {
        const auto* n = std::get_if<double>(&feature->current);
        constexpr auto lo = (std::numeric_limits<int>::min)();
        constexpr auto hi = (std::numeric_limits<int>::max)();
        if (!n || !std::isfinite(*n) || *n < lo || *n > hi || std::trunc(*n) != *n ||
            feature->minimum.value_or(0) < lo || feature->maximum.value_or(0) > hi ||
            feature->increment > hi) return Type::LargeInteger;
    }
    if (key == "Width" || key == "Height") return Type::Integer;
    if (key == "ExposureTime" || key == "Gain" || key == "AcquisitionFrameRate" ||
        key == "ResultingFrameRate" || key == "AutoGainLowerLimit" || key == "AutoGainUpperLimit" ||
        key == "Gamma") return Type::Real;
    if (key == "PixelFormat" || key == "BayerQuality" || key == "ExposureAuto" ||
        key == "GainAuto" || key == "GammaSelector") return Type::Choice;
    if (key == "GammaEnable") return Type::Flag;
    if (!feature) return Type::Empty;
    if (std::holds_alternative<bool>(feature->current)) return Type::Flag;
    if (std::holds_alternative<double>(feature->current)) return feature->integral ? Type::Integer : Type::Real;
    return feature->choices.empty() ? Type::Text : Type::Choice;
}

bool allows_write(const CameraCapabilities& caps, const CameraFeature& f)
{
    if (!f.readable || !f.writable || caps.role == CameraAccessRole::MulticastMonitor ||
        caps.stream_use == CameraStreamUse::Production) return false;
    const auto matches = [&](const std::string& key, const CameraFeatureValue& value) {
        const auto* control = find_feature(&caps, key);
        return !control || (control->readable && control->current == value);
    };
    const auto& key = f.key;
    if (key.starts_with("UserSet") || key.starts_with("Trigger") || key.starts_with("Line") ||
        key.starts_with("Light") || key.starts_with("Resulting") || key == "ActiveHigh" ||
        key == "AcquisitionStart" || key == "AcquisitionStop") return false;
    if (key == "Width" || key == "Height" || key == "PixelFormat") return caps.stream_use == CameraStreamUse::Idle;
    if (key == "ExposureTime") return matches("ExposureAuto", std::string("Off"));
    if (key == "Gain") return matches("GainAuto", std::string("Off"));
    if (key == "AutoGainLowerLimit" || key == "AutoGainUpperLimit")
        return matches("GainAuto", std::string("Continuous"));
    if (key == "GammaSelector") return matches("GammaEnable", true);
    if (key == "Gamma") return matches("GammaEnable", true) && matches("GammaSelector", std::string("User"));
    return true;
}

QString choice_label(const std::string& key, const std::string& value)
{
    const auto label = QString::fromStdString(value);
    if (key == "ExposureAuto" || key == "GainAuto") return label.toUpper();
    if (key == "GammaSelector" && value == "User") return QObject::tr("用户");
    return label;
}

// Only a focus transfer to a different camera cancels the text. Enter and the
// step buttons explicitly confirm it, also when the other window has focus.
template<class Control>
class FocusField : public Control {
public:
    using Control::Control;
    bool leaving{};
protected:
    void focusOutEvent(QFocusEvent* event) override
    {
        leaving = true;
        Control::focusOutEvent(event);
        leaving = false;
    }
};

// Qt normally restores the previous value before emitting editingFinished for
// an invalid number. Preserve the operator's text so we can report the reason
// instead of silently substituting the old value or a clamped limit.
template<class Spin>
class Number final : public FocusField<Spin> {
public:
    explicit Number(QWidget* parent) : FocusField<Spin>(parent)
    {
        this->setKeyboardTracking(false);
        this->setLocale(QLocale::c());
        this->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
    }
    std::function<void()> after_step;
    std::function<bool()> before_step;
protected:
    QValidator::State validate(QString& input, int& position) const override
    {
        const auto state = Spin::validate(input, position);
        return state == QValidator::Invalid ? QValidator::Intermediate : state;
    }
    void stepBy(int steps) override
    {
        if (before_step && !before_step()) return;
        const auto previous = this->value();
        Spin::stepBy(steps);
        if (after_step && previous != this->value()) after_step();
    }
};

QString number_text(double value)
{
    return QString::number(value, 'f', QLocale::FloatingPointShortest);
}

class Decimal : public QDoubleSpinBox {
public:
    using QDoubleSpinBox::QDoubleSpinBox;
protected:
    QString textFromValue(double value) const override { return number_text(value); }
};

bool switching_target()
{
    for (auto* w = QApplication::focusWidget(); w; w = w->parentWidget()) {
        const auto& name = w->objectName();
        if (name == "cameraDeviceList" || name == "resourceCameraSelection" ||
            name == "globalCameraCard" || name == "cameraSelection" || name == "commClose") return true;
    }
    return false;
}
}

struct CameraFeatureEditor::State {
    CameraFeatureEditor& owner;
    std::string key;
    QString object_name;
    QHBoxLayout* row;
    QWidget* editor{};
    Type type{Type::Empty};
    std::optional<CameraFeature> feature;
    std::optional<double> peer_limit;
    bool writable{}, rendering{}, dirty{};
    QString input;

    State(CameraFeatureEditor& field, std::string name, const char* object)
        : owner(field), key(std::move(name)), object_name(QString::fromUtf8(object)), row(new QHBoxLayout(&field))
    {
        row->setContentsMargins(0,0,0,0);
        row->setSpacing(0);
        owner.setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    }

    void changed(QString value)
    {
        if (rendering || !writable) return;
        dirty = true;
        input = std::move(value);
    }

    void issue(const QString& reason)
    {
        const auto message = QString::fromStdString(feature->label.empty() ? key : feature->label)
            + QStringLiteral("　") + reason;
        show_value();
        editor->setToolTip(message);
        if (owner.validation_error) owner.validation_error(message);
    }

    std::optional<double> checked_number()
    {
        bool ok{};
        const auto raw = input.trimmed();
        const auto value = raw.toDouble(&ok);
        const auto& f = *feature;
        if (!ok || !std::isfinite(value) || raw.endsWith('.') || (integer_input(f) && std::trunc(value) != value)) {
            issue(integer_input(f) ? tr("请输入有效整数。") : tr("请输入完整的数值。"));
            return {};
        }
        if (f.minimum && value < *f.minimum) {
            issue(tr("不能小于 %1。").arg(number_text(*f.minimum)));
            return {};
        }
        if (f.maximum && value > *f.maximum) {
            issue(tr("不能大于 %1。").arg(number_text(*f.maximum)));
            return {};
        }
        if (peer_limit && ((key == "AutoGainLowerLimit" && value > *peer_limit) ||
            (key == "AutoGainUpperLimit" && value < *peer_limit))) {
            issue(tr("最小增益不能大于最大增益。"));
            return {};
        }
        if (f.increment > 0) {
            const auto steps = (value - f.minimum.value_or(0)) / f.increment;
            if (!std::isfinite(steps) || std::abs(steps - std::round(steps)) > 1e-6) {
                issue(tr("请按步长 %1 输入。").arg(number_text(f.increment)));
                return {};
            }
        }
        return value;
    }

    void submit(CameraFeatureValue value)
    {
        if (rendering || !writable || !feature || !editor->isEnabled()) return;
        const bool changed_value = feature->current != value;
        show_value();
        if (changed_value && owner.write_feature) owner.write_feature({key, std::move(value)});
    }

    void commit(bool leaving = false)
    {
        if (rendering || !dirty || !feature || !writable) return;
        if (!owner.isVisible() || !owner.isEnabled() || (leaving && switching_target())) { show_value(); return; }
        if (type == Type::Text) submit(input.toStdString());
        else if (const auto value = checked_number()) submit(*value);
    }

    template<class Spin>
    QWidget* spin()
    {
        auto* box = new Number<Spin>(&owner);
        if constexpr (std::is_same_v<Spin, Decimal>) box->setDecimals(15);
        connect(box->template findChild<QLineEdit*>(), &QLineEdit::textEdited, &owner, [this, box] {
            changed(box->cleanText());
        });
        connect(box, &Spin::valueChanged, &owner, [this, box] {
            if (!dirty) changed(box->cleanText());
        });
        connect(box, &Spin::editingFinished, &owner, [this, box] { commit(box->leaving); });
        box->before_step = [this] { return !dirty || checked_number().has_value(); };
        box->after_step = [this, box] {
            changed(box->cleanText());
            commit();
        };
        return box;
    }

    void make_editor(Type next)
    {
        if (editor && type == next) return;
        if (editor) {
            owner.setFocusProxy(nullptr);
            row->removeWidget(editor);
            editor->disconnect(&owner);
            editor->setObjectName({});
            editor->hide();
            editor->deleteLater();
        }
        type = next;
        switch (type) {
        case Type::Flag: {
            auto* toggle = new QCheckBox(&owner);
            toggle->setProperty("commSwitch", true);
            toggle->setFixedSize(35,19);
            connect(toggle, &QCheckBox::clicked, &owner, [this](bool on) { submit(on); });
            editor = toggle;
            break;
        }
        case Type::Choice: {
            auto* choices = new QComboBox(&owner);
            choices->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
            choices->setPlaceholderText(QStringLiteral("—"));
            connect(choices, &QComboBox::activated, &owner, [this, choices](int index) {
                if (index >= 0 && choices->itemData(index).isValid()) submit(choices->itemData(index).toString().toStdString());
            });
            editor = choices;
            break;
        }
        case Type::Integer: editor = spin<QSpinBox>(); break;
        case Type::Real: editor = spin<Decimal>(); break;
        default: {
            auto* line = new FocusField<QLineEdit>(&owner);
            line->setPlaceholderText(QStringLiteral("—"));
            connect(line, &QLineEdit::textChanged, &owner, [this](const QString& value) { changed(value); });
            connect(line, &QLineEdit::editingFinished, &owner, [this, line] { commit(line->leaving); });
            editor = line;
            break;
        }
        }
        editor->setObjectName(object_name);
        editor->setProperty("cameraKey", QString::fromStdString(key));
        owner.setFocusProxy(editor);
        row->addWidget(editor, 1, type == Type::Flag ? Qt::AlignLeft : Qt::Alignment{});
    }

    template<class Spin>
    void show_number(Spin& box, const CameraFeature* f)
    {
        using NumberType = decltype(box.value());
        const auto* value = f ? std::get_if<double>(&f->current) : nullptr;
        box.setReadOnly(!writable);
        box.setButtonSymbols(writable ? QAbstractSpinBox::UpDownArrows : QAbstractSpinBox::NoButtons);
        if (!value || !std::isfinite(*value)) {
            box.setSpecialValueText(QStringLiteral("—"));
            box.setSuffix({});
            box.setRange(0, 1);
            box.setValue(0);
            return;
        }
        box.setSpecialValueText({});
        const bool frame_rate = key == "AcquisitionFrameRate" || key == "ResultingFrameRate";
        box.setSuffix(frame_rate ? QStringLiteral(" fps") :
            f->unit.empty() ? QString{} : QStringLiteral(" ") + QString::fromStdString(f->unit));
        const auto min = f->minimum.value_or((std::numeric_limits<NumberType>::lowest)());
        const auto max = f->maximum.value_or((std::numeric_limits<NumberType>::max)());
        box.setRange(static_cast<NumberType>(std::min(min, *value)), static_cast<NumberType>(std::max(max, *value)));
        box.setSingleStep(static_cast<NumberType>(f->increment > 0 ? f->increment : 1));
        box.setValue(static_cast<NumberType>(*value));
    }

    void show_value()
    {
        dirty = false;
        rendering = true;
        const QSignalBlocker block(editor);
        const auto* f = feature && feature->readable ? &*feature : nullptr;
        editor->setEnabled(writable);
        const auto label = f && !f->label.empty() ? f->label : key;
        editor->setAccessibleName(QString::fromStdString(label));
        auto hint = QString::fromStdString(key);
        if (!f) hint += tr("　不可用");
        else if (!writable) hint += tr("　只读");
        editor->setToolTip(hint);
        switch (type) {
        case Type::Flag: {
            const auto* value = f ? std::get_if<bool>(&f->current) : nullptr;
            auto* flag = static_cast<QCheckBox*>(editor);
            flag->setTristate(!value);
            flag->setCheckState(!value ? Qt::PartiallyChecked : *value ? Qt::Checked : Qt::Unchecked);
            break;
        }
        case Type::Integer: show_number(*static_cast<QSpinBox*>(editor), f); break;
        case Type::Real: show_number(*static_cast<QDoubleSpinBox*>(editor), f); break;
        case Type::Choice: {
            auto* box = static_cast<QComboBox*>(editor);
            if (writable && box->view()->isVisible()) break;
            const auto* value = f ? std::get_if<std::string>(&f->current) : nullptr;
            box->clear();
            if (value) {
                for (const auto& option : f->choices)
                    box->addItem(choice_label(key, option), QString::fromStdString(option));
                const auto index = box->findData(QString::fromStdString(*value));
                box->setPlaceholderText(choice_label(key, *value));
                box->setCurrentIndex(index);
            } else {
                box->setPlaceholderText(QStringLiteral("—"));
                box->setCurrentIndex(-1);
            }
            break;
        }
        default: {
            auto* line = static_cast<QLineEdit*>(editor);
            line->setReadOnly(!writable);
            const auto* value = f ? std::get_if<std::string>(&f->current) : nullptr;
            const auto* number = f ? std::get_if<double>(&f->current) : nullptr;
            line->setText(value ? QString::fromStdString(*value) : number ? number_text(*number) : QString{});
            break;
        }
        }
        rendering = false;
    }
};

CameraFeatureEditor::CameraFeatureEditor(std::string key, const char* object_name, QWidget* parent)
    : QWidget(parent), state_(std::make_unique<State>(*this, std::move(key), object_name))
{
    display(nullptr, false, false);
}

CameraFeatureEditor::~CameraFeatureEditor()
{
    state_->rendering = true;
    for (auto* sender : findChildren<QObject*>()) QObject::disconnect(sender, nullptr, this, nullptr);
}

void CameraFeatureEditor::discard_edit()
{
    state_->show_value();
}

void CameraFeatureEditor::display(const CameraCapabilities* caps, bool editable, bool pending)
{
    auto& s = *state_;
    const auto* f = find_feature(caps, s.key);
    const auto type = field_type(s.key, f);
    const bool writable = editable && !pending && f && allows_write(*caps, *f) &&
        type != Type::LargeInteger && (type != Type::Choice || !f->choices.empty());
    s.peer_limit.reset();
    if (s.key == "AutoGainLowerLimit" || s.key == "AutoGainUpperLimit") {
        const auto* peer = find_feature(caps, s.key == "AutoGainLowerLimit" ? "AutoGainUpperLimit" : "AutoGainLowerLimit");
        if (peer && peer->readable)
            if (const auto* n = std::get_if<double>(&peer->current)) s.peer_limit = *n;
    }
    if (s.editor && s.writable == writable && (f ? s.feature && *s.feature == *f : !s.feature)) return;
    s.feature = f ? std::optional{*f} : std::nullopt;
    s.writable = writable;
    if (s.dirty && writable && s.type == type && s.editor->hasFocus()) return;
    s.rendering = true;
    s.make_editor(type);
    s.show_value();
}
} // namespace visionpro::ui
