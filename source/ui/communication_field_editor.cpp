#include "communication_field_editor.hpp"
#include "communication_automation_editor.hpp"
#include "communication_workspace.hpp"
#include "binary_editor.hpp"
#include <visionpro/core/text.hpp>
#include <QSpinBox>
#include <map>
#include <cmath>
#include <visionpro/core/schema_id_factory.hpp>
#include <visionpro/infrastructure/communication_event_validation.hpp>
#include <QCheckBox>
#include <QComboBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QScreen>
#include <QScrollArea>
#include <QSignalBlocker>
#include <QTableWidget>
#include <QUuid>
#include <QVBoxLayout>
#include <algorithm>

namespace visionpro::ui {
namespace {
using namespace core;
using namespace workflow;
QString text(std::string_view s) { return QString::fromUtf8(s); }
QString new_key() { return "field_"+QUuid::createUuid().toString(QUuid::WithoutBraces); }
bool edit_field_options(QWidget* parent,EventColumn& column,bool plc)
{
    QDialog dialog(parent);
    dialog.setObjectName("eventFieldOptionsDialog");
    auto* shell = new QVBoxLayout(&dialog);
    shell->setContentsMargins(0, 0, 0, 0);
    shell->setSpacing(0);
    const auto title = QObject::tr("字段配置 · %1").arg(text(column.name));
    add_communication_title(dialog, *shell, dialog.fontMetrics().elidedText(title, Qt::ElideRight, 360));
    dialog.setWindowTitle(title);
    auto* form = new QFormLayout;
    form->setContentsMargins(16, 10, 16, 12);
    form->setHorizontalSpacing(16);
    form->setVerticalSpacing(8);
    form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
    shell->addLayout(form);
    QSpinBox *begin=nullptr,*end=nullptr;
    QCheckBox *swap=nullptr,*reverse=nullptr;
    if (plc) {
        form->addRow(event_ui::section(QObject::tr("字节范围")));
        begin=new QSpinBox; end=new QSpinBox;
        begin->setRange(0,65535); end->setRange(0,65535);
        const auto s=column.slice.value_or(PlcByteSlice{0,2});
        begin->setValue(s.offset); end->setValue(s.offset+s.size-1);
        form->addRow(QObject::tr("起始字节（从 0 计）"),begin);
        form->addRow(QObject::tr("末字节（含）"),end);
        swap=new QCheckBox(QObject::tr("交换字内的两个字节"));
        reverse=new QCheckBox(QObject::tr("反转 16 位字序"));
        const bool ordered=column.type!=EventColumnType::Bytes;
        swap->setEnabled(ordered); reverse->setEnabled(ordered);
        swap->setChecked(ordered && s.swap_bytes); reverse->setChecked(ordered && s.reverse_words);
        form->addRow(swap); form->addRow(reverse);
    }
    form->addRow(event_ui::section(QObject::tr("匹配条件")));
    auto* enable=new QCheckBox(QObject::tr("比较此字段"));
    enable->setChecked(column.condition.has_value() || column.comparison!=EventComparison::Equal); form->addRow(enable);
    auto* comparison=new QComboBox;
    comparison->addItem(QObject::tr("等于／范围内"),int(EventComparison::Equal));
    comparison->addItem(QObject::tr("不等于／范围外"),int(EventComparison::NotEqual));
    if(column.type==EventColumnType::Int64) {
        comparison->addItem(QObject::tr("上升沿（其他值变为 1）"),int(EventComparison::Rising));
        comparison->addItem(QObject::tr("下降沿（1 变为其他值）"),int(EventComparison::Falling));
    }
    comparison->addItem(QObject::tr("更改为"),int(EventComparison::ChangedTo));
    comparison->setCurrentIndex(comparison->findData(int(column.comparison)));
    form->addRow(QObject::tr("比较方式"),comparison);
    auto* low=new QLineEdit; auto* high=new QLineEdit;
    const bool is_text=column.type==EventColumnType::Text || column.type==EventColumnType::Bytes;
    form->addRow(is_text?QObject::tr("等于文本"):QObject::tr("最小值（含）"),low);
    form->addRow(QObject::tr("最大值（含）"),high);
    if (column.condition) {
        std::visit([&](const auto& c) {
            using T=std::decay_t<decltype(c)>;
            if constexpr (std::is_same_v<T,std::string>) low->setText(text(c));
            else if constexpr (std::is_same_v<T,EventIntegerBounds>) {
                low->setText(QString::number(c.min)); high->setText(QString::number(c.max));
            } else {low->setText(QString::number(c.min,'g',17)); high->setText(QString::number(c.max,'g',17));}
        },*column.condition);
    }
    const auto refresh=[&]{
        const auto op=static_cast<EventComparison>(comparison->currentData().toInt());
        const bool bounds=enable->isChecked() && op!=EventComparison::Rising && op!=EventComparison::Falling;
        form->setRowVisible(comparison,enable->isChecked());
        form->setRowVisible(low,bounds);form->setRowVisible(high,bounds&&!is_text);
    };
    QObject::connect(comparison,&QComboBox::currentIndexChanged,&dialog,refresh);
    QObject::connect(enable,&QCheckBox::toggled,&dialog,refresh);refresh();
    auto* error=new QLabel;form->addRow(error);
    error->setWordWrap(true);
    error->setProperty("commError", true);
    shell->addStretch();
    auto* buttons = event_ui::editor_buttons(*shell);
    dialog.resize(440, plc ? 450 : 276);
    QObject::connect(buttons,&QDialogButtonBox::rejected,&dialog,&QDialog::reject);
    QObject::connect(buttons,&QDialogButtonBox::accepted,&dialog,[&]{
        auto next=column;
        if(plc){
            if(end->value()<begin->value()){error->setText(QObject::tr("末字节须大于或等于起始字节。"));return;}
            next.slice=PlcByteSlice{static_cast<std::uint32_t>(begin->value()),static_cast<std::uint32_t>(end->value()-begin->value()+1),swap->isChecked(),reverse->isChecked()};
        }
        next.condition.reset();
        next.comparison=enable->isChecked()?static_cast<EventComparison>(comparison->currentData().toInt()):EventComparison::Equal;
        if(enable->isChecked() && next.comparison!=EventComparison::Rising && next.comparison!=EventComparison::Falling){
            bool a{},b{};
            if(is_text) next.condition=low->text().toStdString();
            else if(next.type==EventColumnType::Int64){
                auto min=low->text().toLongLong(&a);auto max=high->text().toLongLong(&b);
                if(!a||!b||min>max){error->setText(QObject::tr("请填写有效且有序的整数上下限。"));return;}
                next.condition=EventIntegerBounds{min,max};
            }else{
                auto min=low->text().toDouble(&a);auto max=high->text().toDouble(&b);
                if(!a||!b||!std::isfinite(min)||!std::isfinite(max)||min>max){error->setText(QObject::tr("请填写有限且有序的小数上下限。"));return;}
                next.condition=EventRealBounds{min,max};
            }
        }
        column=std::move(next);dialog.accept();
    });
    return dialog.exec()==QDialog::Accepted;
}
}
std::optional<EventFieldSetup> edit_event_fields(QWidget* parent,const Solution& solution,const EventFieldSetup* saved,bool plc,const TcpEventReply* fixed_reply)
{
    QDialog dialog(parent);
    dialog.setObjectName("eventFieldEditor");
    auto* shell = new QVBoxLayout(&dialog);
    shell->setContentsMargins(0, 0, 0, 0);
    shell->setSpacing(0);
    add_communication_title(dialog, *shell, QObject::tr("接收正文解析与流程输入"));
    auto* scroll = new QScrollArea;
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    auto* body = new QWidget;
    auto* layout = new QVBoxLayout(body);
    layout->setContentsMargins(16, 10, 16, 10);
    layout->setSpacing(7);
    layout->setSizeConstraint(QLayout::SetMinAndMaxSize);
    scroll->setWidget(body);
    scroll->viewport()->setAutoFillBackground(false);
    body->setAutoFillBackground(false);
    shell->addWidget(scroll, 1);
    layout->addWidget(event_ui::section(QObject::tr("基本配置")));
    auto* settings = new QHBoxLayout;
    settings->setSpacing(24);
    layout->addLayout(settings);
    auto* form=new QFormLayout;
    auto* limits = new QFormLayout;
    for (auto* group : {form, limits}) {
        group->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
        group->setHorizontalSpacing(12);
        group->setVerticalSpacing(7);
        settings->addLayout(group, 1);
    }
    auto* delimiter=new QLineEdit(saved ? text(saved->parser.delimiter) : QStringLiteral(","),&dialog);
    delimiter->setObjectName("eventFieldDelimiter");
    delimiter->setToolTip(QObject::tr("匹配列之间的完整文本，不改变设备的收包结束符。文本不去空格，整数须为有符号 64 位十进制数。"));
    auto* format=new QComboBox(&dialog);
    if(!plc) format->addItem(QObject::tr("分隔文本"),int(EventInputFormat::Text));
    format->addItem(QObject::tr("原始字节"),int(EventInputFormat::Bytes));
    format->addItem(QObject::tr("十六进制文本转字节"),int(EventInputFormat::HexText));
    if(saved) format->setCurrentIndex(std::max(0,format->findData(int(saved->parser.options.format))));
    form->addRow(QObject::tr("报文格式"),format);
    form->addRow(QObject::tr("正文字段分隔符"),delimiter);
    const auto binary=[&]{return format->currentData().toInt()!=int(EventInputFormat::Text);};
    auto* length=new QSpinBox;length->setRange(-1,65536);length->setSpecialValueText(QObject::tr("不限"));
    length->setValue(saved && saved->parser.options.length?int(*saved->parser.options.length):-1);
    limits->addRow(QObject::tr("报文长度（文本按字符，含分隔符）"),length);
    auto* any=new QCheckBox(QObject::tr("满足任一比较条件即匹配"));any->setChecked(saved && saved->parser.options.match_any);limits->addRow(any);
    form->setRowVisible(delimiter,!binary());
    std::map<FieldId,EventColumn> options;
    if (saved) for (const auto& c:saved->parser.columns) options.emplace(c.id,c);
    layout->addWidget(event_ui::section(QObject::tr("字段配置")));
    auto* columns=new QTableWidget(0,3,&dialog);
    columns->setObjectName("eventColumns");
    columns->setHorizontalHeaderLabels({QObject::tr("字段名称（按报文顺序）"),QObject::tr("数据类型"),QObject::tr("匹配条件／字节范围")});
    event_ui::format_table(columns);
    columns->setMinimumHeight(106);
    columns->setSelectionBehavior(QAbstractItemView::SelectRows);
    layout->addWidget(columns,1);
    auto* edits=new QHBoxLayout; layout->addLayout(edits);
    auto button=[&](QString title,const char* name){auto* b=new QPushButton(title,&dialog); b->setObjectName(name); edits->addWidget(b);return b;};
    auto* add=button(QObject::tr("添加字段"),"addEventColumn");
    auto* remove=button(QObject::tr("移除字段"),"removeEventColumn");
    auto* up=button(QObject::tr("上移"),"moveEventColumnUp");
    auto* down=button(QObject::tr("下移"),"moveEventColumnDown"); edits->addStretch();
    auto* options_button=button(QObject::tr("编辑条件与范围…"),"eventColumnOptions");
    auto* compose=new QCheckBox(QObject::tr("匹配时按字段组装 TCP 回复"),&dialog);
    compose->setObjectName("eventComposeReply");
    compose->setChecked(saved && saved->reply_pattern.has_value());
    layout->addWidget(compose);compose->setVisible(!plc);
    auto* reply_edit=new QLineEdit(saved && saved->reply_pattern ? text(*saved->reply_pattern) : QString{},&dialog);
    reply_edit->setObjectName("eventReplyPattern");
    reply_edit->setPlaceholderText(QObject::tr("输入固定文字，选择字段行并点击插入。"));
    auto* insert_field=new QPushButton(QObject::tr("插入选中字段"),&dialog);
    insert_field->setObjectName("eventInsertReplyField");
    auto* reply_row=new QHBoxLayout;reply_row->addWidget(reply_edit);reply_row->addWidget(insert_field);layout->addLayout(reply_row);
    auto show_reply=[&]{reply_edit->setVisible(!plc && compose->isChecked());insert_field->setVisible(!plc && compose->isChecked());};
    QObject::connect(compose,&QCheckBox::toggled,&dialog,show_reply);show_reply();
    layout->addWidget(event_ui::section(QObject::tr("解析预览")));
    auto* sample=new QPlainTextEdit(&dialog); sample->setFixedHeight(52);
    sample->setStyleSheet("QPlainTextEdit { border:1px solid #c4c8ce; border-radius:3px; background:white; }"
                          "QPlainTextEdit:focus { border-color:#ea750b; }");
    sample->setObjectName("eventFieldSample");sample->setPlaceholderText(QObject::tr("粘贴完整正文，例如 ABC,2。预览不连接设备。"));
    if (plc) sample->setPlaceholderText(QObject::tr("PLC 应答数据区（十六进制），例如 00 5C 41 44"));
    layout->addWidget(sample);
    auto* preview=new QLabel(&dialog); preview->setTextFormat(Qt::PlainText);preview->setWordWrap(true);
    preview->setObjectName("eventFieldPreview");preview->setTextInteractionFlags(Qt::TextSelectableByMouse);
    preview->setProperty("commMuted", true);
    layout->addWidget(preview);
    layout->addWidget(event_ui::section(QObject::tr("流程输入")));
    auto* entries=new QTableWidget(0,3,&dialog);entries->setObjectName("eventFieldMappings");
    entries->setHorizontalHeaderLabels({QObject::tr("匹配时运行"),QObject::tr("流程公开输入"),QObject::tr("使用哪个报文字段")});
    event_ui::format_table(entries);
    entries->setMinimumHeight(106);
    entries->setEditTriggers(QAbstractItemView::NoEditTriggers);entries->verticalHeader()->hide();
    layout->addWidget(entries,1);
    auto* error=new QLabel(&dialog);error->setTextFormat(Qt::PlainText);error->setWordWrap(true);
    error->setProperty("commError", true);
    error->setContentsMargins(16, 0, 16, 4);
    shell->addWidget(error);
    struct InputRow { InputId input; std::optional<DataType> type; QComboBox* choice; };
    struct TargetRow { WorkflowId id; QCheckBox* use; std::vector<InputRow> inputs; bool removed{}; };
    std::vector<TargetRow> targets;
    for (const auto& f : solution.workflows) {
        const auto target=saved ? std::ranges::find(saved->targets,f.id,&CommunicationEventTarget::workflow) : std::vector<CommunicationEventTarget>::const_iterator{};
        const bool chosen=saved && target!=saved->targets.end();
        int first=entries->rowCount();
        entries->insertRow(first);
        auto* use=new QCheckBox(text(f.name),entries);use->setToolTip(text(f.id.to_string()));use->setChecked(chosen);
        entries->setCellWidget(first,0,use);
        TargetRow t{f.id,use,{}};
        for (const auto& in : f.interface.inputs) {
            if (!t.inputs.empty()) { entries->insertRow(entries->rowCount()); }
            int row=entries->rowCount()-1;
            auto* label=new QTableWidgetItem(text(in.display_name)+(in.required?QObject::tr("（必填）"):QString{}));
            label->setToolTip(text(in.id.text()));entries->setItem(row,1,label);
            auto* choice=new QComboBox(entries);
            if (chosen) {
                const auto m=std::ranges::find(target->fields,in.id,&EventFieldMapping::input);
                if (m!=target->fields.end()) { choice->addItem(QString{},text(m->field.text())); }
            }
            choice->setEnabled(use->isChecked());QObject::connect(use,&QCheckBox::toggled,choice,&QComboBox::setEnabled);
            entries->setCellWidget(row,2,choice);t.inputs.push_back({in.id,in.type,choice});
        }
        if (chosen) { for (const auto& m:target->fields) {
            if (std::ranges::find(t.inputs,m.input,&InputRow::input)!=t.inputs.end()) { continue; }
            if (!t.inputs.empty()) { entries->insertRow(entries->rowCount()); }
            const int row=entries->rowCount()-1;
            entries->setItem(row,1,new QTableWidgetItem(QObject::tr("输入已移除 · %1").arg(text(m.input.text()))));
            auto* choice=new QComboBox(entries);choice->addItem(QString{},text(m.field.text()));
            entries->setCellWidget(row,2,choice);t.inputs.push_back({m.input,std::nullopt,choice});
            QObject::connect(use,&QCheckBox::toggled,choice,&QComboBox::setEnabled);
        } }
        if (t.inputs.size()>1) { entries->setSpan(first,0,static_cast<int>(t.inputs.size()),1); }
        if (t.inputs.empty()) { entries->setItem(first,1,new QTableWidgetItem(QObject::tr("无公开输入"))); }
        targets.push_back(std::move(t));
    }
    if (saved) { for (const auto& t:saved->targets) {
        if (find_workflow(solution,t.workflow)) { continue; }
        const int row=entries->rowCount();entries->insertRow(row);
        auto* use=new QCheckBox(QObject::tr("流程已移除，请取消勾选"),entries);
        use->setChecked(true);use->setToolTip(text(t.workflow.to_string()));
        entries->setCellWidget(row,0,use);targets.push_back({t.workflow,use,{},true});
    } }
    const auto schema=[&] {
        DelimitedEventText result{delimiter->text().toStdString(),{}};
        result.options={static_cast<EventInputFormat>(format->currentData().toInt()),length->value()<0?std::nullopt:std::optional{std::uint32_t(length->value())},any->isChecked()};
        for (int i=0;i<columns->rowCount();++i) {
            const auto* item=columns->item(i,0);const auto* type=qobject_cast<QComboBox*>(columns->cellWidget(i,1));
            if (!item || !type) { continue; }
            auto id=SchemaIdFactory::parse<FieldId>(item->data(Qt::UserRole).toString().toStdString());
            EventColumn c{std::get<FieldId>(id),item->text().trimmed().toStdString(),static_cast<EventColumnType>(type->currentData().toInt())};
            if (auto it=options.find(c.id);it!=options.end()) {
                if(it->second.type==c.type) { c.condition=it->second.condition;c.comparison=it->second.comparison; }
                if(binary()) c.slice=it->second.slice;
            }
            if (binary() && !c.slice) c.slice=PlcByteSlice{static_cast<std::uint32_t>(i*2),2};
            if(c.slice && c.type==EventColumnType::Bytes) { c.slice->swap_bytes=false; c.slice->reverse_words=false; }
            result.columns.push_back(std::move(c));
        }
        return result;
    };
    const auto update=[&] {
        const auto parser=schema();
        const QSignalBlocker quiet(columns);
        for (int i=0;i<static_cast<int>(parser.columns.size());++i) {
            const auto& c=parser.columns[i];QStringList parts;
            if(c.slice) parts<<QObject::tr("字节 %1–%2").arg(c.slice->offset).arg(c.slice->offset+c.slice->size-1);
            if(c.condition) std::visit([&](const auto& v){
                using T=std::decay_t<decltype(v)>;
                if constexpr (std::is_same_v<T,std::string>) parts<<QObject::tr("等于 %1").arg(text(v));
                else parts<<QStringLiteral("[%1, %2]").arg(v.min).arg(v.max);
            },*c.condition);
            if(!columns->item(i,2)){auto* item=new QTableWidgetItem;item->setFlags(item->flags() & ~Qt::ItemIsEditable);columns->setItem(i,2,item);}
            columns->item(i,2)->setText(parts.isEmpty()?QObject::tr("不限"):parts.join(" · "));
        }
        for (auto& t : targets) { for (auto& in : t.inputs) {
            const auto old=in.choice->currentData().toString();
            in.choice->clear(); in.choice->addItem(QObject::tr("不映射"));
            for (size_t i=0;i<parser.columns.size();++i) {
                const auto& col=parser.columns[i];
                if (in.type!=event_column_type(col.type)) {continue;}
                in.choice->addItem(QObject::tr("第 %1 列 · %2").arg(i+1).arg(text(col.name)),text(col.id.text()));
            }
            if (!old.isEmpty()) {
                int n=in.choice->findData(old);
                if (n<0) {n=in.choice->count();in.choice->addItem(QObject::tr("原字段已移除或类型不符"),old);}
                in.choice->setCurrentIndex(n);
            }
        } }
        if (sample->document()->isEmpty()) { preview->setText(QObject::tr("样例仅在此窗口使用。")); return; }
        auto parsed=[&]() -> Result<std::vector<DataFieldValue>> {
            if(format->currentData().toInt()!=int(EventInputFormat::Bytes)) {
                const auto txt=sample->toPlainText().toUtf8();
                return infrastructure::parse_event_message(parser,{reinterpret_cast<const std::uint8_t*>(txt.constData()),std::size_t(txt.size())});
            }
            auto raw=parse_hex_bytes(sample->toPlainText());
            if (auto* e=std::get_if<Diagnostic>(&raw)) return *e;
            return infrastructure::parse_event_message(parser,std::get<std::vector<std::uint8_t>>(raw));
        }();
        if (const auto* issue=std::get_if<Diagnostic>(&parsed)) { preview->setText(text(issue->message)); return; }
        QStringList results;const auto& fields=std::get<std::vector<DataFieldValue>>(parsed);
        for (std::size_t i=0;i<fields.size();++i) {
            const auto& v=fields[i].value;
            results << text(parser.columns[i].name)+" = "+(v.as_string()?text(*v.as_string()):v.as_int64()?QString::number(*v.as_int64()):v.as_binary()?text(core::encode_hex(*v.as_binary())):QString::number(*v.as_float64(),'g',17));
        }
        if(auto mismatch=infrastructure::unmatched_event_field(parser.columns,fields,parser.options.match_any)) results<<text(*mismatch);
        else if(!plc && (compose->isChecked() || fixed_reply)) {
            auto bytes=infrastructure::event_reply_bytes(compose->isChecked()?TcpEventReply{{},reply_edit->text().toStdString()}:*fixed_reply,fields);
            if(auto* issue=std::get_if<Diagnostic>(&bytes)) results<<text(issue->message);
            else results<<QObject::tr("拟回复 HEX %1").arg(text(core::encode_hex(std::get<std::vector<std::uint8_t>>(bytes))));
        }
        preview->setText(results.join(QStringLiteral("　")));
    };
    const auto insert=[&](int row,QString id,QString title,EventColumnType kind){
        const QSignalBlocker quiet(columns);columns->insertRow(row);
        auto* item=new QTableWidgetItem(title);item->setData(Qt::UserRole,id);item->setToolTip(id);columns->setItem(row,0,item);
        auto* type=new QComboBox(columns);type->addItem(QObject::tr("UTF-8 文本"),static_cast<int>(EventColumnType::Text));
        type->addItem(QObject::tr("十进制整数"),static_cast<int>(EventColumnType::Int64));
        type->addItem(plc?QObject::tr("IEEE 浮点数"):QObject::tr("十进制小数"),static_cast<int>(EventColumnType::Float64));
        type->addItem(QObject::tr("原始字节"),int(EventColumnType::Bytes));
        if (binary()) {type->setItemText(0,QObject::tr("ASCII 文本"));type->setItemText(1,QObject::tr("无符号整数"));}
        type->setCurrentIndex(type->findData(static_cast<int>(kind)));columns->setCellWidget(row,1,type);
        QObject::connect(type,&QComboBox::currentIndexChanged,&dialog,update);
    };
    if (saved) {for(const auto& c:saved->parser.columns){insert(columns->rowCount(),text(c.id.text()),text(c.name),c.type);}}
    else if (plc) {insert(0,new_key(),QObject::tr("数值"),EventColumnType::Int64);insert(1,new_key(),QObject::tr("代号"),EventColumnType::Text);}
    else {insert(0,new_key(),QObject::tr("代号"),EventColumnType::Text);insert(1,new_key(),QObject::tr("序号"),EventColumnType::Int64);}
    QObject::connect(options_button,&QPushButton::clicked,&dialog,[&]{
        const int row=columns->currentRow();if(row<0)return;
        auto c=schema().columns.at(row);
        if(edit_field_options(&dialog,c,binary())){options.insert_or_assign(c.id,c);update();}
    });
    QObject::connect(insert_field,&QPushButton::clicked,&dialog,[&]{
        auto row=columns->currentRow(); if(row<0)return;
        auto c=schema().columns.at(row);
        const auto format=c.type==EventColumnType::Text?"text":c.type==EventColumnType::Int64?"int":c.type==EventColumnType::Bytes?"bytes":"fixed2";
        reply_edit->insert("{"+text(c.id.text())+":"+format+"}");
    });
    QObject::connect(compose,&QCheckBox::toggled,&dialog,update);
    QObject::connect(reply_edit,&QLineEdit::textChanged,&dialog,update);
    const auto move=[&](int delta){const auto row=columns->currentRow();const int to=row+delta;
        if (row<0 || to<0 || to>=columns->rowCount()){return;}
        const auto before=schema().columns.at(row);columns->removeRow(row);insert(to,text(before.id.text()),text(before.name),before.type);
        columns->setCurrentCell(to,0);update();
    };
    QObject::connect(up,&QPushButton::clicked,&dialog,[&]{move(-1);});QObject::connect(down,&QPushButton::clicked,&dialog,[&]{move(1);});
    QObject::connect(add,&QPushButton::clicked,&dialog,[&]{insert(columns->rowCount(),new_key(),QObject::tr("新字段"),EventColumnType::Text);update();});
    QObject::connect(remove,&QPushButton::clicked,&dialog,[&]{columns->removeRow(columns->currentRow());update();});
    QObject::connect(columns,&QTableWidget::itemChanged,&dialog,update);
    QObject::connect(format,&QComboBox::currentIndexChanged,&dialog,[&]{
        form->setRowVisible(delimiter,!binary());length->setMaximum(binary()?512:65536);update();
    });
    QObject::connect(length,&QSpinBox::valueChanged,&dialog,update);
    QObject::connect(any,&QCheckBox::toggled,&dialog,update);
    QObject::connect(delimiter,&QLineEdit::textChanged,&dialog,update);
    QObject::connect(sample,&QPlainTextEdit::textChanged,&dialog,update);update();
    auto* buttons = event_ui::editor_buttons(*shell);
    std::optional<EventFieldSetup> result;
    QObject::connect(buttons,&QDialogButtonBox::rejected,&dialog,&QDialog::reject);
    QObject::connect(buttons,&QDialogButtonBox::accepted,&dialog,[&]{
        EventFieldSetup s{schema(),{}};
        if (!plc && compose->isChecked()) s.reply_pattern=reply_edit->text().toStdString();
        if ((!binary() && s.parser.delimiter.empty())||s.parser.columns.empty()||std::ranges::any_of(s.parser.columns,[](const EventColumn& c){return c.name.empty();})) {
            error->setText(QObject::tr("请填写分隔符和至少一个具名字段。"));return;
        }
        for (const auto& t:targets) {if(t.use->isChecked()){
            if (t.removed) { error->setText(QObject::tr("请先取消已移除的流程。"));return; }
            CommunicationEventTarget target{t.id};
            for (const auto& in:t.inputs) {
                const auto field=in.choice->currentData().toString();
                if (field.isEmpty()){continue;}
                auto id=std::get<FieldId>(SchemaIdFactory::parse<FieldId>(field.toStdString()));
                const auto c=std::ranges::find(s.parser.columns,id,&EventColumn::id);
                if(c==s.parser.columns.end() || in.type!=event_column_type(c->type)){
                    error->setText(QObject::tr("流程 %1 的输入 %2 需要重新选择字段。").arg(t.use->text(),text(in.input.text())));return;
                }
                target.fields.push_back({id,in.input});
            }
            s.targets.push_back(std::move(target));
        }}
        result=std::move(s);dialog.accept();
    });
    dialog.resize(QSize(806, 710).boundedTo(dialog.screen()->availableGeometry().size() - QSize(48, 64)));
    dialog.exec();
    return result;
}
}
