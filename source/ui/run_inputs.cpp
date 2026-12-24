#include "run_inputs.hpp"
#include "binary_editor.hpp"

#include <QComboBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFileDialog>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QScrollArea>
#include <QTextDocument>
#include <QVBoxLayout>

#include <algorithm>
#include <array>
#include <exception>

namespace visionpro::ui {
namespace {
using namespace core;

#ifdef VISIONPRO_WITH_OPENCV
constexpr bool image_decoder_available = true;
#else
constexpr bool image_decoder_available = false;
#endif

struct InputControls {
    InputDescriptor descriptor;
    QComboBox* mode{};
    QWidget* value{};
    QComboBox* frame{};
    QComboBox* decode{};
    QComboBox* image_source{};
    QComboBox* presence{};
    std::vector<CoordinateSystemId> frames;
    QString unavailable;
};

QString text(std::string_view bytes)
{ return QString::fromUtf8(bytes.data(), static_cast<qsizetype>(bytes.size())); }

QString type_label(TypeKind kind)
{
    switch (kind) {
    case TypeKind::Bool: return QObject::tr("布尔");
    case TypeKind::Int64: return QStringLiteral("Int64");
    case TypeKind::Float64: return QStringLiteral("Float64");
    case TypeKind::String: return QObject::tr("字符串");
    case TypeKind::Binary: return QObject::tr("二进制");
    case TypeKind::Image: return QObject::tr("图像");
    default: return {};
    }
}

QString default_label(const ConfigValue& value)
{
    QString shown;
    if (const auto* flag = value.as_bool()) { shown = *flag ? QObject::tr("真") : QObject::tr("假"); }
    else if (const auto* integer = value.as_int64()) { shown = QString::number(*integer); }
    else if (const auto* real = value.as_float64()) { shown = QString::number(*real, 'g', 17); }
    else if (const auto* bytes = value.as_binary()) { shown = binary_summary(*bytes); }
    else if (const auto* string = value.as_string()) {
        shown = string->empty() ? QObject::tr("空字符串") : text(*string).simplified();
        if (shown.size() > 48) { shown = shown.left(48) + QStringLiteral("…"); }
    }
    return shown.isEmpty() ? QObject::tr("使用声明的默认值") : QObject::tr("使用默认值（%1）").arg(shown);
}

void image_controls(InputControls& field, QWidget* owner, QVBoxLayout& layout, const workflow::Solution& solution,
    std::span<const PixelFormat> formats, bool sdk_sample)
{
    if (!image_decoder_available && !sdk_sample) {
        field.unavailable = QObject::tr("从文件读取图像需要启用 OpenCV。");
        return;
    }
    const auto& semantics = field.descriptor.semantics;
    if (semantics.unit == MeasurementUnit::Unspecified || semantics.unit == MeasurementUnit::Pixel) {
        for (const auto& frame : solution.coordinates) {
            if (frame.kind == CoordinateKind::Image && frame.unit == MeasurementUnit::Pixel
                && (!semantics.coordinate_system || frame.id == *semantics.coordinate_system)) {
                field.frames.push_back(frame.id);
            }
        }
    }
    if (field.frames.empty()) {
        field.unavailable = QObject::tr("请先在方案中添加与输入匹配的像素坐标系。");
        return;
    }
    const bool mono = formats.empty() || std::ranges::find(formats, PixelFormat{PixelDepth::UInt8, ChannelOrder::Mono}) != formats.end();
    const bool bgr = formats.empty() || std::ranges::find(formats, PixelFormat{PixelDepth::UInt8, ChannelOrder::BGR}) != formats.end();
    if (!mono && !bgr) {
        field.unavailable = QObject::tr("文件输入不支持此端口要求的图像格式。");
        return;
    }

    const auto id = text(field.descriptor.id.text());
    if (sdk_sample) {
        field.image_source = new QComboBox(owner);
        field.image_source->setObjectName(QStringLiteral("sdkDebugImageSource"));
        if (image_decoder_available) { field.image_source->addItem(QObject::tr("从文件注入图像"), false); }
        field.image_source->addItem(QObject::tr("注入示例帧（2 × 2，Mono8）"), true);
        layout.addWidget(field.image_source);
    }
    auto* file = new QLineEdit(owner);
    file->setObjectName(QStringLiteral("runInputFile.") + id);
    file->setPlaceholderText(QObject::tr("图像文件的绝对路径"));
    auto* browse = new QPushButton(QObject::tr("浏览…"), owner);
    browse->setObjectName(QStringLiteral("runInputBrowse.") + id);
    QObject::connect(browse, &QPushButton::clicked, owner, [owner, file] {
        const auto path = QFileDialog::getOpenFileName(owner, QObject::tr("选择输入图像"), file->text(),
            QObject::tr("图像 (*.bmp *.png *.jpg *.jpeg *.tif *.tiff *.pgm *.ppm);;所有文件 (*)"));
        if (!path.isEmpty()) { file->setText(path); }
    });
    auto* path_row = new QHBoxLayout;
    path_row->addWidget(file, 1);
    path_row->addWidget(browse);
    layout.addLayout(path_row);
    field.value = file;

    auto* options = new QFormLayout;
    field.frame = new QComboBox(owner);
    field.frame->setObjectName(QStringLiteral("runInputFrame.") + id);
    for (const auto& frame : field.frames) { field.frame->addItem(text(frame.text())); }
    options->addRow(QObject::tr("像素坐标系"), field.frame);
    field.decode = new QComboBox(owner);
    field.decode->setObjectName(QStringLiteral("runInputDecode.") + id);
    if (bgr) {
        field.decode->addItem(mono ? QObject::tr("保留原格式（8 位灰度或 BGR）")
                                  : QObject::tr("保留原格式（限 8 位 BGR）"), false);
    }
    if (mono) { field.decode->addItem(QObject::tr("转为 8 位灰度"), true); }
    options->addRow(QObject::tr("解码方式"), field.decode);
    layout.addLayout(options);
    if (field.image_source) {
        const auto toggle = [source = field.image_source, file, browse, decode = field.decode] {
            const bool from_file = !source->currentData().toBool();
            file->setEnabled(from_file);
            browse->setEnabled(from_file);
            decode->setEnabled(from_file);
        };
        QObject::connect(field.image_source, &QComboBox::currentIndexChanged, owner, toggle);
        toggle();
    }
}

TypeKind editor_kind(const DataType& type)
{
    if (type.kind() == TypeKind::Optional) {
        const auto element = type.element_type()->kind();
        if (element == TypeKind::Int64 || element == TypeKind::Float64) { return element; }
    }
    return type.kind();
}

InputControls add_input(QWidget* parent, QFormLayout& form, const workflow::Solution& solution,
    const InputDescriptor& input, std::span<const PixelFormat> formats, bool sdk_sample, bool formatting)
{
    InputControls field{.descriptor = input};
    auto* row = new QWidget(parent);
    auto* layout = new QVBoxLayout(row);
    layout->setContentsMargins(0, 0, 0, 0);
    auto* entry = new QWidget(row);
    auto* editors = new QVBoxLayout(entry);
    editors->setContentsMargins(0, 0, 0, 0);

    auto type = input.type;
    if (formatting && type.kind() == TypeKind::Optional) {
        field.presence = new QComboBox(row);
        field.presence->setObjectName(QStringLiteral("runInputPresence.") + text(input.id.text()));
        field.presence->addItem(QObject::tr("实际输入值"));
        field.presence->addItem(type.element_type()->kind() == TypeKind::Optional
            ? QObject::tr("分支未选中") : QObject::tr("来源已执行，测量为空"));
        type = *type.element_type();
        if (type.kind() == TypeKind::Optional) {
            field.presence->addItem(QObject::tr("来源已执行，测量为空"));
            type = *type.element_type();
        }
        layout->addWidget(field.presence);
        QObject::connect(field.presence, &QComboBox::currentIndexChanged, entry, [entry](int selected) { entry->setEnabled(selected == 0); });
    }
    const auto kind = editor_kind(type);
    const auto name = QStringLiteral("runInputValue.") + text(input.id.text());
    if (kind == TypeKind::Image) {
        image_controls(field, entry, *editors, solution, formats, sdk_sample);
    } else if (kind == TypeKind::Bool) {
        auto* choice = new QComboBox(entry);
        choice->setPlaceholderText(QObject::tr("请选择"));
        choice->addItem(QObject::tr("假"), false);
        choice->addItem(QObject::tr("真"), true);
        choice->setCurrentIndex(-1);
        field.value = choice;
    } else if (kind == TypeKind::Int64 || kind == TypeKind::Float64) {
        field.value = new QLineEdit(entry);
    } else if (kind == TypeKind::String || kind == TypeKind::Binary || (field.presence && (kind == TypeKind::List || kind == TypeKind::Record))) {
        auto* string = new QPlainTextEdit(entry);
        if (kind == TypeKind::List) { string->setPlaceholderText(QObject::tr("输入 JSON 数组，例如 [10,20] 或 [\"甲\",\"乙\"]；空数组填 []")); }
        if (kind == TypeKind::Record) { string->setPlaceholderText(QObject::tr("输入包含全部字段的 JSON 对象")); }
        if (kind == TypeKind::Binary) { string->setPlaceholderText(QObject::tr("十六进制字节，例如 41 00 42")); }
        string->setMaximumHeight(76);
        field.value = string;
    } else {
        field.unavailable = QObject::tr("此输入类型不支持在窗口中填写。");
    }
    if (field.value && !field.frame) {
        field.value->setObjectName(name);
        editors->addWidget(field.value);
    }
    if (!field.unavailable.isEmpty()) {
        auto* notice = new QLabel(field.unavailable, entry);
        notice->setWordWrap(true);
        editors->addWidget(notice);
    }
    if (!input.required && input.default_value && field.value) {
        field.mode = new QComboBox(row);
        field.mode->setObjectName(QStringLiteral("runInputMode.") + text(input.id.text()));
        field.mode->addItem(default_label(*input.default_value));
        field.mode->addItem(QObject::tr("指定本轮输入值"));
        layout->addWidget(field.mode);
        entry->setEnabled(false);
        QObject::connect(field.mode, &QComboBox::currentIndexChanged, entry,
            [entry](int index) { entry->setEnabled(index == 1); });
    } else if (!input.required && input.default_value) {
        auto* label = new QLabel(default_label(*input.default_value), row);
        label->setTextFormat(Qt::PlainText);
        layout->addWidget(label);
    }
    layout->addWidget(entry);

    const auto label_type = type_label(kind);
    auto* label = new QLabel(label_type.isEmpty() ? text(input.display_name) :
        QStringLiteral("%1 (%2)").arg(text(input.display_name), label_type), row);
    label->setTextFormat(Qt::PlainText);
    label->setToolTip(text(input.id.text()));
    label->setBuddy(field.mode ? static_cast<QWidget*>(field.mode) : field.value);
    form.addRow(label, row);
    return field;
}

Diagnostic invalid_input(std::string message)
{ return {ErrorCode::InvalidValue, Severity::Error, {}, std::move(message)}; }

template<class T, class ConfigFactory, class DataFactory>
Result<DataValue> checked_scalar(const InputDescriptor& input, T value, ConfigFactory configure, DataFactory materialize)
{
    Result<ConfigValue> configured = configure(value);
    if (const auto* failure = std::get_if<Diagnostic>(&configured)) { return *failure; }
    auto scalar = std::get<ConfigValue>(std::move(configured));
    const bool optional = input.type.kind() == TypeKind::Optional;
    auto checked = validate_input_value(input, optional ? ConfigValue::some(scalar) : scalar);
    if (const auto* failure = std::get_if<Diagnostic>(&checked)) { return *failure; }
    Result<DataValue> data = materialize(value);
    if (optional) {
        if (auto* actual = std::get_if<DataValue>(&data)) { return DataValue::some(*actual); }
    }
    return data;
}

Result<DataValue> scalar_input(const InputControls& field)
{
    const auto& input = field.descriptor;
    switch (editor_kind(input.type)) {
    case TypeKind::Bool: {
        auto* widget = static_cast<QComboBox*>(field.value);
        if (widget->currentIndex() < 0) { return invalid_input("请选择布尔值。"); }
        return checked_scalar(input, widget->currentData().toBool(), ConfigValue::boolean, DataValue::boolean);
    }
    case TypeKind::Int64: {
        bool valid = false;
        const auto value = static_cast<QLineEdit*>(field.value)->text().toLongLong(&valid, 10);
        if (!valid) { return invalid_input("请输入有效的 64 位整数。"); }
        return checked_scalar(input, value, ConfigValue::integer, DataValue::integer);
    }
    case TypeKind::Float64: {
        bool valid = false;
        const auto value = static_cast<QLineEdit*>(field.value)->text().toDouble(&valid);
        if (!valid) { return invalid_input("请输入有效的双精度浮点数。"); }
        return checked_scalar(input, value, ConfigValue::real, DataValue::real);
    }
    case TypeKind::String: {
        auto value = static_cast<QPlainTextEdit*>(field.value)->document()->toRawText();
        value.replace(QChar::ParagraphSeparator, QLatin1Char('\n'));
        return checked_scalar(input, value.toStdString(), ConfigValue::string, DataValue::string);
    }
    case TypeKind::Binary: {
        auto bytes = parse_hex_bytes(static_cast<QPlainTextEdit*>(field.value)->toPlainText());
        if (const auto* issue = std::get_if<Diagnostic>(&bytes)) { return *issue; }
        return checked_scalar(input, std::get<std::vector<std::uint8_t>>(std::move(bytes)), ConfigValue::binary, DataValue::binary);
    }
    default:
        return invalid_input("此输入类型不支持填写标量值。");
    }
}

Result<DataValue> send_json_input(const QJsonValue& json, const DataType& type)
{
    if (type.kind() == TypeKind::Int64 && json.isDouble() && QJsonValue(json.toInteger()) == json) { return DataValue::integer(json.toInteger()); }
    if (type.kind() == TypeKind::Float64 && json.isDouble()) { return DataValue::real(json.toDouble()); }
    if (type.kind() == TypeKind::String && json.isString()) { return DataValue::string(json.toString().toStdString()); }
    if (type.kind() == TypeKind::List && json.isArray()) {
        std::vector<DataValue> values;
        for (const auto& item : json.toArray()) {
            auto child = send_json_input(item, *type.element_type());
            if (const auto* issue = std::get_if<Diagnostic>(&child)) { return *issue; }
            values.push_back(std::get<DataValue>(std::move(child)));
        }
        return DataValue::list(*type.element_type(), values);
    }
    if (type.kind() == TypeKind::Record && json.isObject()) {
        const auto object = json.toObject();
        if (object.size() != static_cast<qsizetype>(type.fields().size())) { return invalid_input("消息字段与队列定义不一致。"); }
        std::vector<DataFieldValue> fields;
        for (const auto& field : type.fields()) {
            auto child = send_json_input(object.value(QString::fromUtf8(field.id.text())), field.type);
            if (const auto* issue = std::get_if<Diagnostic>(&child)) { return *issue; }
            fields.push_back({field.id, std::get<DataValue>(std::move(child))});
        }
        return DataValue::record(type, fields);
    }
    return invalid_input("输入值与字段类型不符。");
}

QString collect_input(const InputControls& field, EnteredRunInputs& result)
{
    const auto& input = field.descriptor;
    if (!input.required && input.default_value && (!field.mode || field.mode->currentIndex() == 0)) { return {}; }
    if (!field.unavailable.isEmpty()) { return field.unavailable; }
    if (field.presence) {
        const auto inner = *input.type.element_type();
        const bool nullable = inner.kind() == TypeKind::Optional;
        if (field.presence->currentIndex() == 1) {
            result.values.push_back({input.id, DataValue::none(inner)});
            return {};
        }
        const auto type = nullable ? *inner.element_type() : inner;
        if (field.presence->currentIndex() == 2) {
            result.values.push_back({input.id, DataValue::some(DataValue::none(type))});
            return {};
        }
        auto scalar_field = field;
        scalar_field.descriptor.type = type;
        // Absence belongs to the outer Optional input. The editor validates its present value here.
        scalar_field.descriptor.binding.required_absence.reset();
        const auto value = [&]() -> Result<DataValue> {
            if (type.kind() != TypeKind::List && type.kind() != TypeKind::Record) { return scalar_input(scalar_field); }
            QJsonParseError error;
            const auto json = QJsonDocument::fromJson(static_cast<QPlainTextEdit*>(field.value)->toPlainText().toUtf8(), &error);
            if (error.error != QJsonParseError::NoError) { return invalid_input("请输入合法的 JSON 数组或记录。"); }
            return send_json_input(json.isObject() ? QJsonValue(json.object()) : QJsonValue(json.array()), type);
        }();
        if (const auto* failure = std::get_if<Diagnostic>(&value)) { return text(failure->message); }
        auto wrapped = DataValue::some(std::get<DataValue>(value));
        result.values.push_back({input.id, nullable ? DataValue::some(wrapped) : wrapped});
    } else if (input.type.kind() == TypeKind::Image) {
        const auto index = field.frame->currentIndex();
        if (index < 0 || field.decode->currentIndex() < 0) { return QObject::tr("请选择像素坐标系和解码方式。"); }
        if (field.image_source && field.image_source->currentData().toBool()) {
            constexpr std::array bytes{std::byte{0}, std::byte{85}, std::byte{170}, std::byte{255}};
            auto pixels = ImageHandle::copy({2, 2, 2, {PixelDepth::UInt8, ChannelOrder::Mono}}, bytes, field.frames.at(index));
            if (const auto* bad = std::get_if<Diagnostic>(&pixels)) { return text(bad->message); }
            auto value = DataValue::image({std::get<ImageHandle>(std::move(pixels)), {}, {}});
            if (const auto* bad = std::get_if<Diagnostic>(&value)) { return text(bad->message); }
            result.values.push_back({input.id, std::get<DataValue>(std::move(value))});
            return {};
        }
        const std::filesystem::path file{static_cast<QLineEdit*>(field.value)->text().toStdU16String()};
        if (!file.is_absolute()) { return QObject::tr("请选择图像文件或输入其绝对路径。"); }
        result.images.push_back({input.id, file, field.frames[static_cast<std::size_t>(index)],
            field.decode->currentData().toBool()});
    } else {
        auto value = scalar_input(field);
        if (const auto* failure = std::get_if<Diagnostic>(&value)) { return text(failure->message); }
        result.values.push_back({input.id, std::get<DataValue>(std::move(value))});
    }
    return {};
}
} // namespace

std::optional<EnteredRunInputs> choose_run_inputs(QWidget* parent, const workflow::Solution& solution,
    std::span<const core::InputDescriptor> inputs, bool isolated, std::span<const core::PixelFormat> image_formats, bool group, bool sdk_sample,
    bool formatting)
{
    if (inputs.empty()) { return EnteredRunInputs{}; }
    QDialog dialog(parent);
    dialog.setObjectName(QStringLiteral("runInputsDialog"));
    dialog.setWindowTitle(sdk_sample ? QObject::tr("SDK 图像输入") : group ? QObject::tr("工具组输入")
        : isolated ? QObject::tr("本次模块调试输入") : QObject::tr("流程输入"));
    auto* layout = new QVBoxLayout(&dialog);
    auto* scroll = new QScrollArea(&dialog);
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    auto* contents = new QWidget(scroll);
    auto* form = new QFormLayout(contents);
    form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
    scroll->setWidget(contents);
    layout->addWidget(scroll);

    std::vector<InputControls> fields;
    fields.reserve(inputs.size());
    for (const auto& input : inputs) { fields.push_back(add_input(contents, *form, solution, input, image_formats, sdk_sample, formatting)); }
    auto* error = new QLabel(&dialog);
    error->setObjectName(QStringLiteral("runInputError"));
    error->setTextFormat(Qt::PlainText);
    error->setWordWrap(true);
    error->hide();
    layout->addWidget(error);
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
    buttons->setObjectName(QStringLiteral("runInputButtons"));
    buttons->button(QDialogButtonBox::Ok)->setText(isolated ? QObject::tr("调试") : QObject::tr("运行"));
    buttons->button(QDialogButtonBox::Cancel)->setText(QObject::tr("取消"));
    layout->addWidget(buttons);
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);

    std::optional<EnteredRunInputs> result;
    QObject::connect(buttons, &QDialogButtonBox::accepted, &dialog, [&] {
        try {
            EnteredRunInputs entered;
            for (const auto& field : fields) {
                const auto issue = collect_input(field, entered);
                if (!issue.isEmpty()) {
                    error->setText(QStringLiteral("%1 — %2").arg(text(field.descriptor.display_name), issue));
                    error->show();
                    if (field.value) {
                        scroll->ensureWidgetVisible(field.value);
                        field.value->setFocus();
                    }
                    return;
                }
            }
            result = std::move(entered);
            dialog.accept();
        } catch (const std::exception& failure) {
            error->setText(text(failure.what()));
            error->show();
        } catch (...) {
            error->setText(QObject::tr("读取本轮输入失败。"));
            error->show();
        }
    });
    dialog.resize(540, 360);
    dialog.exec();
    return result;
}

} // namespace visionpro::ui
