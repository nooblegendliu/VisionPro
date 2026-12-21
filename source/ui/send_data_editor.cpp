#include "send_data_editor.hpp"
#include "binary_editor.hpp"
#include "formatting.hpp"
#include "data_type_text.hpp"
#include "formatting_text.hpp"
#include "image_source_fields.hpp"
#include "run_panel.hpp"

#include <QCheckBox>
#include <QComboBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QGroupBox>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QSpinBox>
#include <QSignalBlocker>
#include <QTreeWidget>
#include <QUuid>
#include <QVBoxLayout>
#include <algorithm>

namespace visionpro::ui {
namespace {
using namespace core;
using namespace workflow;
using namespace tools::send_data;

bool supported(const DataType& type)
{
    const auto scalar = type.kind() == TypeKind::List ? type.element_type()->kind() : type.kind();
    return scalar == TypeKind::Int64 || scalar == TypeKind::Float64 || scalar == TypeKind::String;
}

InputId row_key()
{
    return source_key<InputId>("data." + QUuid::createUuid().toString(QUuid::WithoutBraces).toStdString());
}

QString processing_text(Processing value)
{
    switch (value) {
    case Processing::Original: return QObject::tr("原值");
    case Processing::ToString: return QObject::tr("转字符串");
    case Processing::Substring: return QObject::tr("字符截取");
    case Processing::ToReal: return QObject::tr("整数转浮点");
    }
    return {};
}

template<class F>
QPushButton* button(QBoxLayout& layout, const QString& label, const char* name, F callback)
{
    auto* widget = new QPushButton(label, layout.parentWidget());
    widget->setObjectName(name);
    layout.addWidget(widget);
    QObject::connect(widget, &QPushButton::clicked, widget, std::move(callback));
    return widget;
}

QFormLayout* form(QVBoxLayout& layout)
{
    auto* fields = new QFormLayout;
    fields->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
    layout.addLayout(fields);
    return fields;
}

QString payload_text(const DataValue& value)
{
    if (const auto* bytes = value.as_binary()) {
        const QByteArrayView view(reinterpret_cast<const char*>(bytes->data()), static_cast<qsizetype>(bytes->size()));
        const auto preview = view.first(std::min<qsizetype>(view.size(), 256));
        auto text = binary_summary(*bytes);
        if (!preview.isEmpty() && preview.isValidUtf8()) {
            text += u'\n' + visible_format_text(QString::fromUtf8(preview));
            if (preview.size() < view.size()) { text += QStringLiteral("…"); }
        }
        return text;
    }
    if (const auto* fields = value.fields()) {
        QStringList entries;
        for (const auto& field : *fields) { entries << QString::fromUtf8(field.id.text()) + QStringLiteral(" = ") + shared_value_text(field.value); }
        return entries.join(u'\n');
    }
    return shared_value_text(value);
}

void queue_rows(Configuration& settings)
{
    settings.rows.clear();
    if (!settings.queue_schema) { return; }
    if (settings.whole_record) { settings.rows.push_back({row_key(), *settings.queue_schema}); return; }
    for (const auto& field : settings.queue_schema->fields()) {
        settings.rows.push_back({row_key(), field.type, field.id});
    }
}

} // namespace

SendDataEditor::SendDataEditor(SendDraft draft, const Solution& solution, std::map<InputId, QString> sources,
    std::vector<FixedToolInput> constants, QString selected, Save save, Source source, std::function<void()> manage, QWidget* parent)
    : QWidget(parent), draft_(std::move(draft)), save_(std::move(save)), source_(std::move(source)),
      constants_(std::move(constants)), sources_(std::move(sources)), selection_(std::move(selected))
{
    setObjectName("sendDataEditor");
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    auto* destination = new QComboBox(this);
    destination->setObjectName("sendDestination");
    destination->addItems({tr("发送事件"), tr("数据队列"), tr("全局变量")});
    destination->setCurrentIndex(static_cast<int>(draft_.settings.destination));
    auto* header = form(*layout);
    auto* modes = new QHBoxLayout;
    modes->addWidget(destination, 1);
    const bool device_target = draft_.settings.destination == Destination::Device;
    auto* resources = button(*modes, device_target ? tr("通信管理…") : tr("方案资源…"), "sendManage", [manage] { if (manage) { manage(); } });
    resources->setEnabled(bool(manage));
    resources->setAccessibleName(device_target ? tr("管理关联的通信设备") : tr("管理方案资源"));
    header->addRow(tr("发送至"), modes);
    auto* hint = new QLabel(tr("切换类别会清除当前目标和来源，可撤销。"), this);
    hint->setWordWrap(true);
    header->addRow(hint);
    connect(destination, &QComboBox::currentIndexChanged, this, [this](int index) {
        SendDraft next{default_configuration()};
        next.settings.destination = static_cast<Destination>(index);
        next.settings.ignore_invalid = draft_.settings.ignore_invalid;
        if (next.settings.destination != Destination::Device) { next.settings.rows.clear(); }
        save_(next);
    });

    const auto& settings = draft_.settings;
    if (settings.destination == Destination::Device) {
        auto* guide = new QLabel(tr("在「通信管理」的「发送事件」页创建事件，再从上方选择并订阅输出字段。"), this);
        guide->setWordWrap(true);
        header->addRow(guide);
        return;
    }
    else if (settings.destination == Destination::Queue) { queues(*layout, solution); }
    else { variables(*layout, solution); }

    rows_ = new QTreeWidget(this);
    rows_->setObjectName("sendRows");
    rows_->setAccessibleName(tr("发送内容"));
    rows_->setRootIsDecorated(false);
    rows_->setHeaderLabels({tr("目标 / 字段"), tr("输入类型"), tr("数据来源"), tr("处理方式")});
    rows_->header()->setSectionResizeMode(QHeaderView::ResizeToContents);
    rows_->setMinimumHeight(90);
    rows_->setMaximumHeight(200);
    layout->addWidget(rows_);
    for (size_t i = 0; i < settings.rows.size(); ++i) {
        const auto& row = settings.rows[i];
        const auto source_it = sources_.find(row.id);
        const auto name = i < labels_.size() ? labels_[i] : tr("目标缺失");
        auto* item = new QTreeWidgetItem(rows_, {name, type_text(row.type),
            source_it == sources_.end() ? tr("待绑定") : source_it->second, processing_text(row.processing)});
        item->setData(0, Qt::UserRole, QString::fromUtf8(row.id.text()));
        item->setToolTip(0, QString::fromUtf8(row.id.text()));
        item->setToolTip(2, item->text(2));
        if (item->data(0, Qt::UserRole).toString() == selection_) { rows_->setCurrentItem(item); }
    }
    if (!rows_->currentItem() && rows_->topLevelItemCount()) { rows_->setCurrentItem(rows_->topLevelItem(0)); }
    auto* edits = new QHBoxLayout;
    layout->addLayout(edits);
    const auto choose_source = [this](bool fixed) {
        const auto index = row_index();
        if (index >= 0 && index < static_cast<int>(draft_.settings.rows.size())) { source_(draft_.settings.rows[index].id, fixed); }
    };
    auto* subscribe = button(*edits, tr("订阅来源…"), "sendSubscribe", [choose_source] { choose_source(false); });
    auto* constant = button(*edits, tr("常量…"), "sendConstant", [choose_source] { choose_source(true); });
    auto* process = button(*edits, tr("处理方式…"), "sendProcessing", [this] { edit_processing(); });
    const bool have_rows = !settings.rows.empty();
    subscribe->setEnabled(have_rows);
    constant->setEnabled(have_rows && !settings.whole_record);
    process->setEnabled(have_rows && !settings.whole_record);
    if (settings.destination == Destination::GlobalVariables) {
        auto* order = new QHBoxLayout;
        layout->addLayout(order);
        const auto move = [this](int step) {
            const int from = row_index(), to = from + step;
            if (from < 0 || to < 0 || draft_.targets.size() != draft_.settings.rows.size() || to >= static_cast<int>(draft_.targets.size())) { return; }
            auto next = draft_;
            std::swap(next.settings.rows[from], next.settings.rows[to]);
            std::swap(next.targets[from], next.targets[to]);
            save_(next);
        };
        auto* up = button(*order, tr("上移"), "sendRowUp", [move] { move(-1); });
        auto* down = button(*order, tr("下移"), "sendRowDown", [move] { move(1); });
        auto* remove = button(*order, tr("删除行"), "sendRowRemove", [this] {
            const int index = row_index();
            if (index < 0 || index >= static_cast<int>(draft_.settings.rows.size())) { return; }
            auto next = draft_;
            next.settings.rows.erase(next.settings.rows.begin() + index);
            if (index < static_cast<int>(next.targets.size())) { next.targets.erase(next.targets.begin() + index); }
            save_(next);
        });
        const auto update = [=, this] {
            const auto index = row_index();
            up->setEnabled(index > 0 && draft_.targets.size() == settings.rows.size());
            down->setEnabled(index >= 0 && draft_.targets.size() == settings.rows.size() && index + 1 < static_cast<int>(draft_.targets.size()));
            remove->setEnabled(index >= 0);
        };
        connect(rows_, &QTreeWidget::currentItemChanged, this, update);
        update();
    }
    auto* ignore = new QCheckBox(tr("忽略错误数据（跳过本轮无业务值的项）"), this);
    ignore->setObjectName("sendIgnoreInvalid");
    ignore->setChecked(settings.ignore_invalid);
    layout->addWidget(ignore);
    connect(ignore, &QCheckBox::toggled, this, [this](bool enable) { auto next = draft_; next.settings.ignore_invalid = enable; save_(next); });

    add_preview(*layout);
}

SendDataEditor::SendDataEditor(Configuration settings, QString device, std::vector<FixedToolInput> constants, QWidget* parent)
    : QWidget(parent), draft_{std::move(settings), {}}, constants_(std::move(constants)), target_names_{std::move(device)}
{
    auto* column = new QVBoxLayout(this);
    column->setContentsMargins(0, 0, 0, 0);
    add_preview(*column);
}

void SendDataEditor::add_preview(QVBoxLayout& layout)
{
    auto* group = new QGroupBox(tr("草稿预览，未发送"), this);
    auto* preview_layout = new QVBoxLayout(group);
    preview_ = new QPlainTextEdit(group);
    preview_->setReadOnly(true);
    preview_->setObjectName("sendPreview");
    preview_->setMaximumHeight(155);
    preview_layout->addWidget(preview_);
    layout.addWidget(group);
}

int SendDataEditor::row_index() const { return rows_?rows_->indexOfTopLevelItem(rows_->currentItem()):-1; }
QString SendDataEditor::selected_row() const
{
    if (property("preferredRow").isValid()) { return property("preferredRow").toString(); }
    return rows_ && rows_->currentItem() ? rows_->currentItem()->data(0, Qt::UserRole).toString() : QString{};
}

void SendDataEditor::queues(QVBoxLayout& layout, const Solution& solution)
{
    auto* fields = form(layout);
    auto* queue = new QComboBox(this);
    queue->setObjectName("sendQueue");
    queue->addItem(tr("请选择队列"));
    std::vector<std::pair<QueueId, DataType>> choices;
    for (const auto& definition : solution.queues) {
        const auto& schema = definition.message_schema;
        if (schema.kind() != TypeKind::Record || !std::ranges::all_of(schema.fields(), [](const auto& field) { return supported(field.type); })) { continue; }
        choices.emplace_back(definition.id, schema);
        queue->addItem(tr("%1 · %2 个字段").arg(QString::fromStdString(definition.name)).arg(schema.fields().size()));
        queue->setItemData(queue->count() - 1, type_text(schema), Qt::ToolTipRole);
        if (!draft_.targets.empty() && draft_.targets.front() == SharedTargetId{definition.id}) { queue->setCurrentIndex(queue->count() - 1); }
    }
    fields->addRow(tr("首个队列"), queue);
    connect(queue, &QComboBox::currentIndexChanged, this, [this, choices](int index) {
        auto next = draft_;
        const auto schema = index ? std::optional{choices.at(index - 1).second} : std::nullopt;
        if (schema != next.settings.queue_schema) {
            next.targets.clear();
            next.settings.queue_schema = schema;
            queue_rows(next.settings);
        }
        else if (!next.targets.empty()) { next.targets.erase(next.targets.begin()); }
        if (index) {
            SharedTargetId primary{choices.at(index - 1).first};
            std::erase(next.targets, primary);
            next.targets.insert(next.targets.begin(), primary);
        }
        save_(next);
    });
    if (!draft_.settings.queue_schema) { return; }
    if (!draft_.targets.empty()) {
        for (const auto& [id, type] : choices) {
            if (type != *draft_.settings.queue_schema || draft_.targets.front() == SharedTargetId{id}) { continue; }
            const auto& def = *std::ranges::find(solution.queues, id, &DataQueueDefinition::id);
            auto* target = new QCheckBox(QString::fromStdString(def.name), this);
            target->setChecked(std::ranges::find(draft_.targets, SharedTargetId{id}) != draft_.targets.end());
            fields->addRow(tr("同时入队"), target);
            connect(target, &QCheckBox::toggled, this, [this, id](bool checked) {
                auto next = draft_;
                if (checked) { next.targets.emplace_back(id); } else { std::erase(next.targets, SharedTargetId{id}); }
                save_(next);
            });
        }
    }
    for (const auto& target : draft_.targets) {
        const auto* id = std::get_if<QueueId>(&target);
        const auto queue_def = id ? std::ranges::find(solution.queues, *id, &DataQueueDefinition::id) : solution.queues.end();
        target_names_ << (queue_def != solution.queues.end() ? QString::fromStdString(queue_def->name) : tr("目标队列缺失"));
    }
    auto* content = new QComboBox(this);
    content->setObjectName("sendQueueMode");
    content->addItems({tr("按字段配置"), tr("订阅完整记录")});
    content->setCurrentIndex(draft_.settings.whole_record ? 1 : 0);
    fields->addRow(tr("消息内容"), content);
    connect(content, &QComboBox::currentIndexChanged, this, [this](int index) {
        auto next = draft_;
        next.settings.whole_record = index == 1;
        queue_rows(next.settings);
        save_(next);
    });
    for (const auto& row : draft_.settings.rows) {
        labels_.push_back(row.field ? QString::fromUtf8(row.field->text()) : tr("完整记录"));
        target_types_.push_back(processed_type(row));
    }
    auto* business_key = new QCheckBox(tr("指定业务关联键"), this);
    business_key->setChecked(draft_.settings.explicit_correlation);
    fields->addRow(business_key);
    connect(business_key, &QCheckBox::toggled, this, [this](bool checked) { auto next = draft_; next.settings.explicit_correlation = checked; save_(next); });
    if (draft_.settings.explicit_correlation) {
        auto* actions = new QHBoxLayout;
        const auto key = source_key<InputId>("correlation");
        const auto found = sources_.find(key);
        button(*actions, found == sources_.end() ? tr("订阅关联键…") : found->second, "sendCorrelation", [this, key] { source_(key, false); });
        button(*actions, tr("常量…"), "sendKeyConstant", [this, key] { source_(key, true); });
        fields->addRow(tr("关联键"), actions);
    }
}

void SendDataEditor::variables(QVBoxLayout& layout, const Solution& solution)
{
    auto* fields = form(layout);
    auto* vars = new QComboBox(this);
    vars->setObjectName("sendVariable");
    std::vector<std::pair<VariableId, DataType>> choices;
    for (const auto& var : solution.variables) {
        if (!supported(var.type) || std::ranges::find(draft_.targets, SharedTargetId{var.id}) != draft_.targets.end()) { continue; }
        choices.emplace_back(var.id, var.type);
        vars->addItem(QString::fromStdString(var.name) + QStringLiteral(" · ") + type_text(var.type));
    }
    auto* actions = new QHBoxLayout;
    actions->addWidget(vars, 1);
    const auto change = [this, vars, choices](bool replace) {
        if (vars->currentIndex() < 0) { return; }
        const auto& [id, type] = choices.at(vars->currentIndex());
        auto next = draft_;
        if (replace) {
            const auto index = row_index();
            if (index < 0 || index >= static_cast<int>(next.settings.rows.size()) || index > static_cast<int>(next.targets.size())) { return; }
            if (index == static_cast<int>(next.targets.size())) { next.targets.emplace_back(id); } else { next.targets[index] = id; }
            if (processed_type(next.settings.rows[index]) != type) { next.settings.rows[index] = Row{next.settings.rows[index].id, type}; }
        } else {
            next.targets.emplace_back(id);
            next.settings.rows.push_back({row_key(), type});
            setProperty("preferredRow", QString::fromUtf8(next.settings.rows.back().id.text()));
        }
        save_(next);
    };
    auto* add = button(*actions, tr("添加行"), "sendRowAdd", [change] { change(false); });
    add->setEnabled(!choices.empty());
    auto* replace = button(*actions, tr("替换目标"), "sendReplaceTarget", [change] { change(true); });
    replace->setEnabled(!choices.empty() && !draft_.settings.rows.empty());
    fields->addRow(tr("目标变量"), actions);
    if (draft_.targets.size() > draft_.settings.rows.size()) {
        auto* fix = new QPushButton(tr("移除没有映射行的目标"), this);
        fields->addRow(fix);
        connect(fix, &QPushButton::clicked, this, [this] {
            auto next = draft_;
            next.targets.erase(next.targets.begin() + next.settings.rows.size(), next.targets.end());
            save_(next);
        });
    }
    for (size_t i = 0; i < draft_.settings.rows.size(); ++i) {
        const auto* id = i < draft_.targets.size() ? std::get_if<VariableId>(&draft_.targets[i]) : nullptr;
        const auto def = id ? std::ranges::find(solution.variables, *id, &GlobalVariableDefinition::id) : solution.variables.end();
        const auto name = def == solution.variables.end() ? tr("目标缺失") : QString::fromStdString(def->name);
        const auto type = def == solution.variables.end() ? processed_type(draft_.settings.rows[i]) : def->type;
        labels_.push_back(name + QStringLiteral(" · ") + type_text(type));
        target_types_.push_back(type);
        target_names_ << name;
    }
}

void SendDataEditor::edit_processing()
{
    const auto index = row_index();
    if (index < 0 || index >= static_cast<int>(target_types_.size())) { return; }
    auto next = draft_;
    auto& row = next.settings.rows[index];
    const auto target = target_types_[index];
    QDialog dialog(this);
    dialog.setWindowTitle(tr("发送前处理"));
    auto* fields = new QFormLayout(&dialog);
    auto* mode = new QComboBox(&dialog);
    mode->setObjectName("sendProcessingMode");
    for (const auto option : {Processing::Original, Processing::ToString, Processing::Substring, Processing::ToReal}) {
        if ((option == Processing::Substring || option == Processing::ToString) && target != DataType::string()) { continue; }
        if (option == Processing::ToReal && target != DataType::real()) { continue; }
        mode->addItem(processing_text(option), static_cast<int>(option));
    }
    mode->setCurrentIndex(mode->findData(static_cast<int>(row.processing)));
    fields->addRow(tr("处理方式"), mode);
    auto* type = new QComboBox(&dialog);
    type->setObjectName("sendSourceType");
    fields->addRow(tr("输入类型"), type);
    auto* precision = new QSpinBox(&dialog);
    precision->setRange(0, tools::formatting::max_format_extent);
    precision->setValue(row.precision);
    fields->addRow(tr("小数位数"), precision);
    auto* separator = new QLineEdit(QString::fromUtf8(row.separator), &dialog);
    fields->addRow(tr("元素分隔符"), separator);
    auto* start = new QLineEdit(QString::number(row.start), &dialog);
    fields->addRow(tr("起点（从 0 开始的 Unicode 字符）"), start);
    auto* end = new QComboBox(&dialog);
    end->addItems({tr("到文本末尾"), tr("指定字符数量"), tr("到结束标记之前")});
    end->setCurrentIndex(static_cast<int>(row.end));
    fields->addRow(tr("截取结束方式"), end);
    auto* count = new QLineEdit(QString::number(row.count), &dialog);
    fields->addRow(tr("字符数量"), count);
    auto* marker = new QLineEdit(QString::fromUtf8(row.marker), &dialog);
    fields->addRow(tr("截取结束标记"), marker);
    std::vector<DataType> types;
    const auto update = [&] {
        const auto choice = static_cast<Processing>(mode->currentData().toInt());
        const bool substring = choice == Processing::Substring, format = choice == Processing::ToString;
        fields->setRowVisible(start, substring);
        fields->setRowVisible(end, substring);
        fields->setRowVisible(count, substring && end->currentIndex() == static_cast<int>(SliceEnd::Count));
        fields->setRowVisible(marker, substring && end->currentIndex() == static_cast<int>(SliceEnd::Marker));
        const auto source = type->currentIndex() >= 0 ? types.at(type->currentIndex()) : row.type;
        fields->setRowVisible(separator, format && source.kind() == TypeKind::List);
        fields->setRowVisible(precision, format && (source == DataType::real() || source == DataType::list(DataType::real())));
    };
    const auto change_mode = [&] {
        const auto choice = static_cast<Processing>(mode->currentData().toInt());
        const QSignalBlocker block(type);
        type->clear();
        types.clear();
        if (choice == Processing::Original) { types = {target}; }
        if (choice == Processing::ToReal) { types = {DataType::integer()}; }
        if (choice == Processing::Substring) { types = {DataType::string()}; }
        if (choice == Processing::ToString) {
            types = {DataType::integer(), DataType::real(), DataType::list(DataType::integer()), DataType::list(DataType::real()), DataType::list(DataType::string())};
        }
        for (const auto& item : types) { type->addItem(type_text(item)); }
        const auto existing = std::ranges::find(types, row.type);
        if (existing != types.end()) { type->setCurrentIndex(static_cast<int>(existing - types.begin())); }
        update();
    };
    connect(mode, &QComboBox::currentIndexChanged, &dialog, change_mode);
    connect(end, &QComboBox::currentIndexChanged, &dialog, update);
    connect(type, &QComboBox::currentIndexChanged, &dialog, update);
    change_mode();
    auto* error = new QLabel(&dialog);
    fields->addRow(error);
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
    fields->addRow(buttons);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    connect(buttons, &QDialogButtonBox::accepted, &dialog, [&] {
        row.processing = static_cast<Processing>(mode->currentData().toInt());
        const auto new_type = types.at(type->currentIndex());
        if (row.type != new_type) { row.optional = false; row.type = new_type; }
        row.precision = precision->value();
        row.separator = separator->text().toStdString();
        if (row.processing == Processing::Substring) {
            bool ok_start, ok_count;
            row.start = start->text().toLongLong(&ok_start);
            row.count = count->text().toLongLong(&ok_count);
            row.end = static_cast<SliceEnd>(end->currentIndex());
            row.marker = marker->text().toStdString();
            if (!ok_start || row.start < 0 || (row.end == SliceEnd::Count && (!ok_count || row.count < 0)) ||
                (row.end == SliceEnd::Marker && row.marker.empty())) { error->setText(tr("请输入非负字符位置、数量或非空结束标记。")); return; }
        }
        dialog.accept();
    });
    if (dialog.exec() == QDialog::Accepted) { save_(next); }
}

void SendDataEditor::set_preview_inputs(std::vector<FixedToolInput> inputs)
{
    if(!preview_) return;
    for (const auto& constant : constants_) {
        std::erase_if(inputs, [&](const auto& input) { return input.id == constant.id; });
        inputs.push_back(constant);
    }
    const auto& cfg = draft_.settings;
    QStringList lines;
    const auto mode = cfg.destination == Destination::Queue ? (cfg.whole_record ? tr("整条记录入队") : tr("按字段入队"))
        : cfg.destination == Destination::GlobalVariables ? tr("写入变量")
        : cfg.device_mode == DeviceMode::TcpRaw ? tr("TCP 原始字节") : tr("PLC 寄存器写入");
    lines << tr("%1 · %2").arg(mode, target_names_.isEmpty() ? tr("待选择目标") : target_names_.join(QStringLiteral(" → ")));
    const auto has = [&](InputId id) { return std::ranges::find(inputs, id, &FixedToolInput::id) != inputs.end(); };
    QStringList missing;
    for (size_t i = 0; i < cfg.rows.size(); ++i) {
        const auto& row = cfg.rows[i];
        if (!has(row.id)) {
            missing << (i < labels_.size() ? labels_[i] : tr("第 %1 项").arg(i + 1));
        }
    }
    if (cfg.explicit_correlation && !has(source_key<InputId>("correlation"))) { missing << tr("业务关联键"); }
    if (!missing.isEmpty()) { lines << tr("待输入 · %1").arg(missing.join(QStringLiteral("、"))); }
    else if (cfg.rows.empty() && !cfg.named_pattern) { lines << tr("待输入"); }
    else {
        const auto prepared = prepare_send(cfg, inputs);
        if (const auto* problem = std::get_if<Diagnostic>(&prepared)) { lines << QString::fromUtf8(problem->message); }
        else {
            const auto& value = std::get<PreparedSend>(prepared);
            if (value.message) {
                const auto& message = *value.message;
                if (const auto* fields = message.fields()) {
                    lines << tr("记录 · %1 个字段").arg(fields->size());
                    for (const auto& field : *fields) {
                        auto type = type_text(field.value.type());
                        if (const auto* text = field.value.as_string()) {
                            type = tr("文本 · UTF-8 %1 字节").arg(text->size());
                        }
                        lines << tr("%1 = %2（%3）").arg(QString::fromUtf8(field.id.text()), shared_value_text(field.value), type);
                    }
                } else { lines << payload_text(message); }
            }
            for (size_t i = 0; i < value.variables.size(); ++i) {
                lines << tr("%1 = %2").arg(i < labels_.size() ? labels_[i] : tr("目标缺失"),
                    value.variables[i] ? shared_value_text(*value.variables[i]) : tr("本轮跳过"));
            }
            if (!value.message && value.variables.empty()) { lines << tr("无有效数据，未发送"); }
        }
    }
    preview_->setPlainText(lines.join(u'\n'));
}

std::vector<FixedToolInput> send_constant_inputs(const Node& node, const ToolDescriptor& tool)
{
    std::vector<FixedToolInput> result;
    for (const auto& port : tool.inputs) {
        const auto binding = std::ranges::find(node.bindings, BindingTarget{port.id}, &Binding::target);
        if (binding == node.bindings.end() || binding->sources.size() != 1) { continue; }
        const auto* value = std::get_if<ConfigValue>(&binding->sources.front());
        if (!value) { continue; }
        const auto materialized = materialize_constant(*value);
        if (const auto* data = std::get_if<DataValue>(&materialized)) {
            auto input = binding->conversion == ConversionKind::WrapOptional ? DataValue::some(*data) : *data;
            if (input.type() == port.type) { result.push_back({port.id, std::move(input)}); }
        }
    }
    return result;
}

std::optional<DataValue> send_result_payload(const NodeResult& result)
{
    const auto* out = result.output(source_key<OutputId>("receipt"));
    const auto* receipt = out ? std::get_if<DataValue>(&out->content) : nullptr;
    const auto* payload = receipt ? receipt->field(source_key<FieldId>("payload")) : nullptr;
    return payload && payload->optional_value() ? std::optional{*payload->optional_value()} : std::nullopt;
}

QString send_result_text(const NodeResult& result, const Solution* snapshot, QString* technical_details)
{
    const auto& call = result.data().identity;
    if (technical_details) {
        *technical_details = QObject::tr("节点 %1 · 作用域 %2 · 调用 %3\n")
            .arg(QString::fromStdString(call.invocation.node.to_string())).arg(call.invocation.scope.value())
            .arg(call.invocation.invocation.value());
    }
    const auto output = [&](std::string_view id) -> const DataValue* {
        const auto* slot = result.output(source_key<OutputId>(id));
        return slot ? std::get_if<DataValue>(&slot->content) : nullptr;
    };
    const auto* receipt = output("receipt");
    if (!receipt) {
        QStringList lines{execution_status_text(result.data().status)};
        const auto* flow = snapshot ? find_workflow(*snapshot, call.run.workflow) : nullptr;
        const auto* node = flow ? find_node(*flow, call.invocation.node) : nullptr;
        const auto* config = node ? std::get_if<ToolConfiguration>(&node->configuration) : nullptr;
        for (const auto& issue : result.data().diagnostics) {
            const auto diagnostic = run_diagnostic_text(issue);
            if (technical_details) { *technical_details += diagnostic + u'\n'; }
            if (!config || !issue.location.queue || issue.location.input) { lines << diagnostic; continue; }
            const auto& targets = config->shared_targets;
            const auto failed = std::ranges::find(targets, SharedTargetId{*issue.location.queue});
            if (failed == targets.end()) { lines << diagnostic; continue; }
            // send_queues visits the frozen target list in order and stops at the first rejected send.
            const auto reason = issue.code == ErrorCode::QueueFull ? QObject::tr("队列已满，拒绝入队")
                : QString::fromStdString(issue.message).section(QStringLiteral(" 失败目标 "), 0, 0);
            for (auto it = targets.begin(); it != targets.end(); ++it) {
                const auto* id = std::get_if<QueueId>(&*it);
                if (!id) { continue; }
                const auto queue = std::ranges::find(snapshot->queues, *id, &DataQueueDefinition::id);
                const auto name = queue == snapshot->queues.end() ? QObject::tr("队列缺失") : QString::fromStdString(queue->name);
                const auto state = it < failed ? QObject::tr("已入队")
                    : it == failed ? QObject::tr("入队失败 · %1").arg(reason) : QObject::tr("未尝试 · 前一目标入队失败");
                lines << QObject::tr("%1 · %2").arg(name, state);
            }
        }
        return lines.join(u'\n');
    }
    const auto field = [&](const DataValue& object, std::string_view key) { return object.field(source_key<FieldId>(key)); };
    const auto string = [&](const DataValue& object, std::string_view key) {
        const auto* item = field(object, key);
        return item && item->as_string() ? QString::fromUtf8(*item->as_string()) : QString{};
    };
    const auto* count = output("sent_count");
    const auto* skipped = output("skipped_count");
    const auto* elapsed = output("elapsed_ms");
    const auto dest = string(*receipt, "destination");
    const auto n = count && count->as_int64() ? *count->as_int64() : 0;
    const auto status = n == 0 ? QObject::tr("未发送") : dest == "queue" ? QObject::tr("已入队") :
        dest == "global_variables" ? QObject::tr("已更新") : QObject::tr("已发送");
    QStringList lines{QObject::tr("%1 · 成功 %2 · 跳过 %3").arg(status).arg(n).arg(skipped && skipped->as_int64() ? *skipped->as_int64() : 0)};
    if (elapsed && elapsed->as_float64()) { lines << QObject::tr("耗时 %1 ms").arg(*elapsed->as_float64(), 0, 'f', 3); }
    const auto* items = field(*receipt, "items");
    if (items && items->elements()) {
        for (const auto& item : *items->elements()) {
            const auto state = string(item, "state");
            const auto status_label = state == "skipped" ? QObject::tr("已跳过") : state == "empty" ? QObject::tr("空消息")
                : state == "sent" ? QObject::tr("已发送") : state == "updated" ? QObject::tr("已更新")
                : state == "enqueued" ? QObject::tr("已入队") : state;
            const auto target = string(item, "target");
            const auto summary = string(item, "summary");
            if (technical_details) {
                *technical_details += QStringLiteral("%1 · %2 · %3\n").arg(target, string(item, "row_id"), summary);
            }
            lines << (technical_details && state == "enqueued" ? QObject::tr("%1 · %2").arg(status_label, target)
                : QObject::tr("%1 · %2 · %3").arg(status_label, target, summary));
        }
    }
    const auto* payload = field(*receipt, "payload");
    if (payload && payload->optional_value()) { lines << payload_text(*payload->optional_value()); }
    return lines.join(u'\n');
}
} // namespace visionpro::ui
