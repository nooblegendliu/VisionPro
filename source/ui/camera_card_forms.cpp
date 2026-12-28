#include "camera_card_forms.hpp"
#include "camera_form_layout.hpp"
#include "prototype_icons.hpp"

#include <visionpro/workflow/frame_grabber_limits.hpp>
#include <QDialogButtonBox>
#include <QDir>
#include <QDoubleSpinBox>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QGroupBox>
#include <QScopedValueRollback>
#include <QScrollBar>
#include <QSpinBox>
#include <QStyle>
#include <QTreeWidget>

namespace visionpro::ui {
using namespace workflow;
using namespace frame_grabber_limits;
using namespace camera_form;
namespace {
QString unavailable() { return QObject::tr("当前版本未接入采集卡"); }

class FilePathField final : public QLineEdit {
public:
    FilePathField()
    {
        setObjectName("cardFilePath");
        setReadOnly(true);
        setFocusPolicy(Qt::NoFocus);
    }

    void set_path(const QString& path)
    {
        path_ = QDir::toNativeSeparators(path);
        setToolTip(path_);
        update_text();
    }

protected:
    void resizeEvent(QResizeEvent* event) override
    {
        QLineEdit::resizeEvent(event);
        update_text();
    }

private:
    void update_text()
    {
        setText(fontMetrics().elidedText(path_, Qt::ElideMiddle, qMax(0, contentsRect().width() - 16)));
        setCursorPosition(0);
    }
    QString path_;
};

struct FileField {
    FilePathField* path{};
    QToolButton* browse{};
    QString suffix;
};

// The extra minimum denotes an unset field. In particular, 0 dB is a real gain.
template<class Spin>
void optional_field(Spin* box, const char* name)
{
    box->setObjectName(name);
    box->setSpecialValueText(QStringLiteral("—"));
    box->setKeyboardTracking(false);
    box->setValue(box->minimum());
}

template<class T, class Spin>
void restore(Spin* box, std::optional<T> value)
{
    box->setValue(value ? static_cast<decltype(box->value())>(*value) : box->minimum());
}

template<class Enum>
void restore_choice(QComboBox* box, std::optional<Enum> current, const QStringList& names, int available)
{
    box->clear();
    box->addItems(names.first(available));
    const int index = current ? int(*current) : -1;
    // Preserve a saved hardware-dependent choice without offering it as a
    // command on a machine where the sensor type is unknown.
    box->setPlaceholderText(index >= available ? names.value(index) : QStringLiteral("—"));
    box->setCurrentIndex(index < available ? index : -1);
}
} // namespace

struct CameraCardForms::State {
    CameraCardForms& owner;
    std::optional<FrameGrabberCamera> row;
    QString directory;
    bool loading{}, editable{};
    Form hkr, dalsa, matrox;
    FileField hcf, ccf, dcf;
    QSpinBox *width{}, *height{}, *buffers{};
    QDoubleSpinBox *fps{}, *exposure{}, *gain{};
    QComboBox *source{}, *selector{}, *gain_mode{};
    QCheckBox* trigger{};

    explicit State(CameraCardForms& widget) : owner(widget)
    {
        for (auto* page : {&hkr, &dalsa, &matrox}) {
            owner.addWidget(page->scroll);
            page->group(tr("基本参数"));
        }
        hkr.scroll->setObjectName("hkrCameraPage");
        dalsa.scroll->setObjectName("dalsaCameraPage");
        matrox.scroll->setObjectName("matroxCameraPage");
        auto* board = choices();
        board->setObjectName("hkrBoard");
        board->setToolTip(unavailable());
        hkr.row(tr("选择采集卡"), board);
        camera_row(hkr);
        file_row(hkr, hcf, ".hcf");
        hkr.group(tr("图像参数"));
        width = integer(hkr, tr("图像宽度"), "hkrWidth", max_dimension, &HkrConfig::width);
        height = integer(hkr, tr("图像高度"), "hkrHeight", max_dimension, &HkrConfig::height);
        hkr.row(tr("脉冲数"), reading("hkrPulses"));
        hkr.group(tr("触发设置"));
        source = choice(hkr, tr("触发源"), "hkrSource", &HkrConfig::source);
        selector = choice(hkr, tr("触发选择器"), "hkrSelector", &HkrConfig::selector);
        hkr.row(tr("触发模式"), trigger = toggle("cardTrigger"));
        connect(trigger, &QCheckBox::clicked, &owner, [this](bool on) {
            update(&HkrConfig::trigger_enabled, on);
        });

        camera_row(dalsa);
        file_row(dalsa, ccf, ".ccf");
        buffers = integer(dalsa, tr("缓存张数"), "dalsaBuffers", max_buffers, &DalsaConfig::buffer_count);

        file_row(matrox, dcf, ".dcf");
        camera_row(matrox);
        matrox.group(tr("图像参数"));
        fps = decimal(tr("帧率"), "matroxFrameRate", min_rate, max_rate, &MatroxConfig::frame_rate);
        matrox.row(tr("实际帧率"), reading("matroxActualRate"));
        exposure = decimal(tr("曝光时间"), "matroxExposure", min_exposure, max_exposure, &MatroxConfig::exposure_us);
        matrox.group(tr("增益"));
        gain = decimal(tr("增益"), "matroxGain", min_gain, max_gain, &MatroxConfig::gain);
        gain_mode = choice(matrox, tr("增益模式"), "matroxGainMode", &MatroxConfig::gain_mode);
    }

    template<class Config, class Value>
    void update(Value Config::*field, Value value)
    {
        if (loading || !editable || !row) return;
        auto* config = std::get_if<Config>(&row->config);
        if (!config || config->*field == value) return;
        config->*field = value;
        refresh();
        if (owner.changed) owner.changed(*row);
    }

    template<class Config>
    QSpinBox* integer(Form& page, const QString& label, const char* name, int maximum,
        std::optional<std::uint32_t> Config::*field)
    {
        auto* box = new QSpinBox;
        box->setRange(0, maximum);
        optional_field(box, name);
        page.row(label, box);
        connect(box, &QSpinBox::valueChanged, &owner, [this,field](int value) {
            update(field, value ? std::optional{static_cast<std::uint32_t>(value)} : std::nullopt);
        });
        return box;
    }

    QDoubleSpinBox* decimal(const QString& label, const char* name, double minimum, double maximum,
        std::optional<double> MatroxConfig::*field)
    {
        auto* box = new QDoubleSpinBox;
        box->setDecimals(6);
        box->setRange(minimum - .1, maximum);
        box->setSingleStep(.1);
        optional_field(box, name);
        matrox.row(label, box);
        connect(box, &QDoubleSpinBox::valueChanged, &owner, [this,field,minimum,box](double value) {
            if (loading) return;
            if (value < minimum && value != box->minimum()) {
                box->setValue(minimum);
                return;
            }
            update(field, value < minimum ? std::nullopt : std::optional{value});
        });
        return box;
    }

    template<class Config, class Enum>
    QComboBox* choice(Form& page, const QString& label, const char* name, std::optional<Enum> Config::*field)
    {
        auto* box = choices();
        box->setObjectName(name);
        page.row(label, box);
        connect(box, &QComboBox::activated, &owner, [this,field,box](int index) {
            if (box->isEnabled() && index >= 0 && index < box->count())
                update(field, std::optional{static_cast<Enum>(index)});
        });
        return box;
    }

    static void camera_row(Form& page)
    {
        auto* camera = choices();
        camera->setObjectName("cardCamera");
        camera->setToolTip(unavailable());
        auto* refresh = icon_button("cardRefresh", unavailable(), prototype_icon("RotateCcw", QColor(0x858b93)));
        refresh->setEnabled(false);
        page.row(tr("选择相机"), camera, refresh);
    }

    void file_row(Form& page, FileField& field, const QString& suffix)
    {
        field.suffix = suffix;
        field.path = new FilePathField;
        field.path->setPlaceholderText("*" + suffix);
        field.browse = icon_button("cardFile", tr("选择配置文件"), field.path->style()->standardIcon(QStyle::SP_DirOpenIcon));
        page.row(tr("配置文件"), field.path, field.browse);
        connect(field.browse, &QToolButton::clicked, &owner, [this,&field] {
            if (!row || !editable) return;
            auto* picker = new QFileDialog(&owner, tr("选择配置文件"), directory,
                tr("配置文件 (*%1)").arg(field.suffix));
            picker->setFileMode(QFileDialog::ExistingFile);
            picker->setAttribute(Qt::WA_DeleteOnClose);
            connect(picker, &QFileDialog::fileSelected, &owner, [this,&field,id = row->id](const QString& file) {
                if (!row || !editable || row->id != id || file.isEmpty()) return;
                if (!QDir::isAbsolutePath(file) || !file.endsWith(field.suffix, Qt::CaseInsensitive) ||
                    QFileInfo(file).fileName().size() <= field.suffix.size()) {
                    if (owner.feedback) owner.feedback(tr("请选择 %1 配置文件。").arg(field.suffix));
                    return;
                }
                QString path = QDir::cleanPath(file);
                auto base = core::PathBase::Absolute;
                if (!directory.isEmpty() && QDir::isAbsolutePath(directory)) {
                    const auto relative = QDir(directory).relativeFilePath(path);
                    if (!relative.startsWith("../") && QDir::isRelativePath(relative)) {
                        path = relative;
                        base = core::PathBase::SolutionDirectory;
                    }
                }
                row->file = core::ResourcePath{base, path.toStdString(), {}};
                show_file(field);
                refresh();
                if (owner.feedback) owner.feedback({});
                if (owner.changed) owner.changed(*row);
            });
            picker->open();
        });
    }

    void show_file(FileField& field)
    {
        QString text;
        if (row->file) {
            text = QString::fromStdString(row->file->path);
            if (row->file->named_root)
                text.prepend(QString::fromStdString(std::string(row->file->named_root->text())) + "/");
        }
        field.path->set_path(text);
        field.browse->setEnabled(editable);
    }

    void refresh()
    {
        const bool with_file = editable && row->file.has_value();
        if (auto* config = std::get_if<HkrConfig>(&row->config)) {
            width->setEnabled(editable);
            height->setEnabled(editable);
            trigger->setEnabled(editable);
            source->setEnabled(editable && config->trigger_enabled);
            selector->setEnabled(editable && config->trigger_enabled);
        } else if (std::holds_alternative<DalsaConfig>(row->config)) {
            buffers->setEnabled(with_file);
        } else {
            fps->setEnabled(with_file);
            exposure->setEnabled(with_file);
            gain_mode->setEnabled(with_file);
            gain->setEnabled(with_file && std::get<MatroxConfig>(row->config).gain_mode == MatroxGainMode::Off);
        }
    }
};

CameraCardForms::CameraCardForms(QWidget* parent) : QStackedWidget(parent), state_(std::make_unique<State>(*this))
{
    setObjectName("cameraCardForms");
}

CameraCardForms::~CameraCardForms() = default;

void CameraCardForms::show_card(const FrameGrabberCamera& card, const QString& directory,
    bool editable, HkrCameraClass sensor)
{
    auto& s = *state_;
    const QScopedValueRollback guard(s.loading, true);
    s.row = card;
    s.directory = directory;
    s.editable = editable;
    if (const auto* hkr = std::get_if<HkrConfig>(&card.config)) {
        setCurrentWidget(s.hkr.scroll);
        s.show_file(s.hcf);
        restore(s.width, hkr->width);
        restore(s.height, hkr->height);
        s.trigger->setChecked(hkr->trigger_enabled);
        restore_choice(s.source, hkr->source, {"SOFTWARE", "Line0", "Line1", "Line2", "Line3"},
            sensor == HkrCameraClass::Unknown ? 1 : 5);
        restore_choice(s.selector, hkr->selector, {"FrameBurstStart", "LineStart"}, sensor == HkrCameraClass::Line ? 2 : 1);
    } else if (const auto* dalsa = std::get_if<DalsaConfig>(&card.config)) {
        setCurrentWidget(s.dalsa.scroll);
        s.show_file(s.ccf);
        restore(s.buffers, dalsa->buffer_count);
    } else {
        const auto& matrox = std::get<MatroxConfig>(card.config);
        setCurrentWidget(s.matrox.scroll);
        s.show_file(s.dcf);
        restore(s.fps, matrox.frame_rate);
        restore(s.exposure, matrox.exposure_us);
        restore(s.gain, matrox.gain);
        restore_choice(s.gain_mode, matrox.gain_mode, {"OFF", "ONCE", "CONTINUOUS"}, 3);
    }
    s.refresh();
    static_cast<QScrollArea*>(currentWidget())->verticalScrollBar()->setValue(0);
}

MatroxSerialDialog::MatroxSerialDialog(QWidget* parent) : QDialog(parent)
{
    setWindowTitle("Select a serial device");
    setObjectName("matroxSerialDialog");
    auto* layout = new QVBoxLayout(this);
    auto* columns = new QHBoxLayout;
    layout->addLayout(columns);
    auto* left = new QVBoxLayout;
    auto* tree = new QTreeWidget;
    tree->setObjectName("serialDeviceTree");
    tree->setHeaderHidden(true);
    left->addWidget(tree, 1);
    auto* filter = new QCheckBox("Show CameraLink related data only");
    filter->setObjectName("cameraLinkOnly");
    left->addWidget(filter);
    auto* skip = new QCheckBox("Don't show this window next time");
    skip->setObjectName("serialSkip");
    left->addWidget(skip);
    columns->addLayout(left, 1);
    auto* right = new QVBoxLayout;
    auto* description = new QGroupBox("Description");
    auto* info = new QFormLayout(description);
    for (const auto name : {"Product", "System", "Node", "Channel", "Device"})
        info->addRow(QString::fromLatin1(name), new QLabel(QStringLiteral("—")));
    right->addWidget(description);
    auto* settings = new QGroupBox("Settings");
    auto* fields = new QFormLayout(settings);
    const auto setting = [&](const QString& label, const char* name, const QStringList& values) {
        auto* combo = new QComboBox;
        combo->setObjectName(name);
        combo->addItems(values);
        fields->addRow(label, combo);
        return combo;
    };
    setting("Baud rate", "serialBaudRate", {"9600", "19200", "38400", "57600", "115200"})->setCurrentIndex(4);
    setting("Data bits", "serialDataBits", {"8"});
    setting("Parity", "serialParity", {"None"});
    setting("Stop bits", "serialStopBits", {"1"});
    right->addWidget(settings);
    columns->addLayout(right);
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Cancel | QDialogButtonBox::Ok);
    buttons->button(QDialogButtonBox::Ok)->setEnabled(false);
    buttons->button(QDialogButtonBox::Ok)->setToolTip(unavailable());
    buttons->button(QDialogButtonBox::Cancel)->setText("Cancel");
    layout->addWidget(buttons);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    connect(filter, &QCheckBox::toggled, this, [tree](bool checked) {
        for (int i = 0; i < tree->topLevelItemCount(); ++i) {
            auto* item = tree->topLevelItem(i);
            item->setHidden(checked && !item->data(0, Qt::UserRole).toBool());
        }
    });
    resize(498, sizeHint().height());
}

} // namespace visionpro::ui
