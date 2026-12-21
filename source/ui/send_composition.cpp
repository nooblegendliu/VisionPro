#include "send_composition.hpp"
#include "communication_automation_editor.hpp"
#include "communication_workspace.hpp"
#include <visionpro/core/send_pattern.hpp>
#include <QComboBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QHeaderView>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QPlainTextEdit>
#include <QRegularExpression>
#include <QScreen>
#include <QTableWidget>
#include <QVBoxLayout>
#include <map>
#include <algorithm>
#include <set>

namespace visionpro::ui {
using namespace core;
using namespace infrastructure;
namespace {
QString field_type(const SendField& field)
{
    if(field.type==DataType::string())return "text";
    if(field.type==DataType::binary())return "bytes";
    if(field.type==DataType::integer())return "int";
    return "fixed"+QString::number(field.precision);
}
QString escape_literal(const std::string& value)
{
    QString result;
    for(auto c:QString::fromStdString(value)){
        if(c=='\r')result+="\\r";
        else if(c=='\n')result+="\\n";
        else {if(c=='\\'||c=='{'||c=='}')result+='\\';result+=c;}
    }
    return result;
}
Result<DataValue> sample_value(const SendField& field,const QString& text)
{
    if(field.type==DataType::string())return DataValue::string(text.toStdString());
    if(field.type==DataType::binary()){
        const auto digits=QString(text).remove(QRegularExpression("\\s")).toLatin1();
        const auto bytes=QByteArray::fromHex(digits);
        if(bytes.toHex()==digits.toLower())return DataValue::binary(std::vector<std::uint8_t>(bytes.begin(),bytes.end()));
    }else{
        bool ok{};
        if(field.type==DataType::integer()){auto n=text.toLongLong(&ok);if(ok)return DataValue::integer(n);}
        else {auto n=text.toDouble(&ok);if(ok)return DataValue::real(n);}
    }
    return Diagnostic{ErrorCode::InvalidValue,Severity::Error,{},"样本类型不符："+std::string(field.id.text())};
}
}
std::optional<QString> edit_send_composition(QWidget* parent,const QString& original,bool editable,bool plc,
    const std::optional<PlcAddressItem>& target,std::optional<std::string>* direct_separator)
{
    QDialog dlg(parent);
    dlg.setObjectName("sendCompositionDialog");
    auto* shell = new QVBoxLayout(&dlg);
    shell->setContentsMargins(0, 0, 0, 0);
    shell->setSpacing(0);
    add_communication_title(dlg, *shell, QObject::tr("发送格式与样本预览"));
    auto* layout = new QVBoxLayout;
    layout->setContentsMargins(16, 10, 16, 12);
    layout->setSpacing(8);
    shell->addLayout(layout, 1);
    layout->addWidget(event_ui::section(QObject::tr("基本配置")));
    auto* settings = new QFormLayout;
    settings->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
    settings->setHorizontalSpacing(16);
    settings->setVerticalSpacing(8);
    layout->addLayout(settings);
    auto* mode=new QComboBox(&dlg);
    mode->setFixedWidth(236);
    mode->addItems({QObject::tr("直接输出 · 按入参顺序"),QObject::tr("组装输出 · 按表格顺序")});
    settings->addRow(QObject::tr("输出方式"), mode);
    auto* separators=new QHBoxLayout;
    auto* separator_label=new QLabel(QObject::tr("相邻参数分隔符"),&dlg);
    auto* separator=new QComboBox(&dlg);
    separator->addItem(QObject::tr("无"),QString{});
    separator->addItem(QObject::tr("逗号 ,"),","); separator->addItem(QObject::tr("分号 ;"),";");
    separator->addItem(QObject::tr("竖线 |"),"|"); separator->addItem(QObject::tr("空格")," ");
    separator->addItem(QObject::tr("制表符"),"\t"); separator->addItem(QObject::tr("换行 CRLF"),"\r\n");
    separator->addItem(QObject::tr("自定义"));
    auto* custom=new QLineEdit(&dlg);
    const auto custom_index=separator->count()-1;
    if(direct_separator && *direct_separator && !(**direct_separator).empty()) {
        const auto saved=QString::fromStdString(**direct_separator);
        const auto index=separator->findData(saved);
        separator->setCurrentIndex(index<0 ? custom_index : index);
        if(index<0) custom->setText(saved);
    }
    const auto delimiter=[&]{return (separator->currentIndex()==custom_index ? custom->text() : separator->currentData().toString()).toStdString();};
    separator->setFixedWidth(236);
    separators->addWidget(separator);
    separators->addWidget(custom, 1);
    settings->addRow(separator_label, separators);
    layout->addWidget(event_ui::section(QObject::tr("输入参数")));
    auto* table=new QTableWidget(0,3,&dlg);
    table->setHorizontalHeaderLabels({QObject::tr("类型"),QObject::tr("字段 ID 或固定内容"),QObject::tr("预览样本（bytes 填十六进制）")});
    event_ui::format_table(table);
    table->setObjectName("sendCompositionFields");
    table->setSelectionBehavior(QAbstractItemView::SelectRows);
    layout->addWidget(table, 1);
    const QString literal=QObject::tr("固定内容 / 分隔符");
    const auto row=[&](const QString& type,const QString& value){
        int i=table->rowCount();table->insertRow(i);
        auto* box=new QComboBox(table);
        box->addItems({"int","text","bytes","fixed0","fixed1","fixed2","fixed3","fixed4","fixed5","fixed6","fixed7","fixed8","fixed9",literal});
        box->setCurrentText(type);box->setEnabled(editable);table->setCellWidget(i,0,box);
        auto* key=new QTableWidgetItem(value);if(!editable)key->setFlags(key->flags()&~Qt::ItemIsEditable);table->setItem(i,1,key);
        table->setItem(i,2,new QTableWidgetItem(type=="text"||type==literal?QString{}:type=="bytes"?QString("00"):QString("0")));
        table->setCurrentCell(i,1);
    };
    auto parsed=parse_send_pattern(original.toStdString(),plc);
    bool direct=true;std::set<std::size_t> seen;
    if(auto* saved=std::get_if<SendPattern>(&parsed))for(const auto& p:saved->parts){
        if(auto* text=std::get_if<std::string>(&p)){
            if(direct_separator && *direct_separator) continue;
            row(literal,escape_literal(*text));direct=false;
        }
        else{
            auto i=std::get<std::size_t>(p);if(!seen.insert(i).second)direct=false;
            const auto& field=saved->fields.at(i);row(field_type(field),QString::fromStdString(std::string(field.id.text())));
        }
    }
    if (table->rowCount()) {
        table->setCurrentCell(0, 1);
        table->scrollToTop();
    }
    if(direct_separator && !plc && !original.isEmpty()) direct=direct_separator->has_value();
    mode->setCurrentIndex(direct?0:1);mode->setEnabled(editable&&!plc);
    auto* controls=new QHBoxLayout;layout->addLayout(controls);
    auto button=[&](QString label){auto* b=new QPushButton(label,&dlg);controls->addWidget(b);return b;};
    auto* add=button(QObject::tr("加参数"));auto* constant=button(QObject::tr("加固定内容"));auto* remove=button(QObject::tr("删行"));
    auto* up=button(QObject::tr("上移"));auto* down=button(QObject::tr("下移"));
    for(auto* b:{add,constant,remove,up,down})b->setVisible(editable);
    const auto update=[&]{
        const bool direct=mode->currentIndex()==0 && !plc;
        constant->setEnabled(!direct&&!plc);
        settings->setRowVisible(separators, direct);
        separator->setEnabled(editable);
        custom->setVisible(direct && separator->currentIndex()==custom_index);custom->setReadOnly(!editable);
    };
    QObject::connect(separator,&QComboBox::currentIndexChanged,&dlg,update);
    QObject::connect(mode,&QComboBox::currentIndexChanged,&dlg,update);update();
    QObject::connect(add,&QPushButton::clicked,&dlg,[&]{row("int","value"+QString::number(table->rowCount()+1));});
    QObject::connect(constant,&QPushButton::clicked,&dlg,[&]{row(literal,",");});
    QObject::connect(remove,&QPushButton::clicked,&dlg,[&]{if(table->currentRow()>=0)table->removeRow(table->currentRow());});
    const auto type_at=[&](int i){return static_cast<QComboBox*>(table->cellWidget(i,0));};
    const auto move=[&](int delta){
        int a=table->currentRow(),b=a+delta;if(a<0||b<0||b>=table->rowCount())return;
        auto type=type_at(a)->currentText();type_at(a)->setCurrentText(type_at(b)->currentText());type_at(b)->setCurrentText(type);
        for(int c:{1,2}){auto* first=table->takeItem(a,c);auto* second=table->takeItem(b,c);table->setItem(a,c,second);table->setItem(b,c,first);}
        table->setCurrentCell(b,1);
    };
    QObject::connect(up,&QPushButton::clicked,&dlg,[&]{move(-1);});QObject::connect(down,&QPushButton::clicked,&dlg,[&]{move(1);});
    controls->addStretch();
    auto* preview=button(QObject::tr("预览"));auto* clear=button(QObject::tr("清空显示"));
    layout->addWidget(event_ui::section(QObject::tr("样本预览")));
    auto* result=new QPlainTextEdit(&dlg);result->setReadOnly(true);result->setFixedHeight(100);
    result->setStyleSheet("QPlainTextEdit { background:white; color:#282c32; border:1px solid #c4c8ce; border-radius:3px; }");
    layout->addWidget(result);
    QObject::connect(clear,&QPushButton::clicked,result,&QPlainTextEdit::clear);
    const auto format=[&]() -> Result<std::string>{
        QString text;std::set<QString> unique;
        for(int i=0;i<table->rowCount();++i){
            auto type=type_at(i)->currentText(),key=table->item(i,1)->text();
            if(mode->currentIndex()==0 && (type==literal||!unique.insert(key).second))
                return Diagnostic{ErrorCode::InvalidValue,Severity::Error,{},"直接输出要求每个入参出现一次。含固定片段或重复字段时请选择组装输出。"};
            if(i && mode->currentIndex()==0 && !plc) text+=escape_literal(delimiter());
            text+=type==literal?key:"{"+key+":"+type+"}";
        }
        auto encoded=text.toStdString();auto parsed=parse_send_pattern(encoded,plc);
        if(auto* d=std::get_if<Diagnostic>(&parsed))return *d;
        const auto& fields=std::get<SendPattern>(parsed);
        if(plc && target){
            auto type=target->value_type==PlcValueType::String?DataType::string():target->value_type==PlcValueType::Float32?DataType::real():DataType::integer();
            if(fields.fields.front().type!=type)return Diagnostic{ErrorCode::TypeMismatch,Severity::Error,{},"入参类型与所选 PLC 写地址不符。"};
        }
        return encoded;
    };
    QObject::connect(preview,&QPushButton::clicked,&dlg,[&]{
        auto source=format();const auto fail=[&](const Diagnostic& d){result->setPlainText(QString::fromStdString(d.message));};
        if(auto* e=std::get_if<Diagnostic>(&source)){fail(*e);return;}
        const auto pattern=std::get<SendPattern>(parse_send_pattern(std::get<std::string>(source),plc));
        std::map<InputId,DataValue> samples;
        for(int i=0;i<table->rowCount();++i){
            if(type_at(i)->currentText()==literal)continue;
            const auto key=table->item(i,1)->text().toStdString();
            auto f=std::ranges::find_if(pattern.fields,[&](const SendField& x){return x.id.text()==key;});
            if(f==pattern.fields.end()||samples.contains(f->id))continue;
            auto value=sample_value(*f,table->item(i,2)->text());
            if(auto* d=std::get_if<Diagnostic>(&value)){fail(*d);return;}
            samples.emplace(f->id,std::get<DataValue>(std::move(value)));
        }
        QByteArray bytes;
        if(plc){
            if(!target){result->setPlainText(QObject::tr("请先选择 PLC 写地址。"));return;}
            const auto& v=samples.at(pattern.fields.front().id);PlcValue data;
            if(auto n=v.as_int64())data=*n;else if(auto nreal=v.as_float64())data=*nreal;else data=*v.as_string();
            auto out=encode_plc_value(*target,data);
            if(auto* d=std::get_if<Diagnostic>(&out)){fail(*d);return;}
            const auto& wire=std::get<std::vector<std::uint8_t>>(out);bytes=QByteArray(reinterpret_cast<const char*>(wire.data()),qsizetype(wire.size()));
        }else{
            auto rendered=render_send_pattern(pattern,[&](const InputId& id){auto it=samples.find(id);return it==samples.end()?nullptr:&it->second;});
            if(auto* d=std::get_if<Diagnostic>(&rendered)){fail(*d);return;}
            bytes=QByteArray::fromStdString(std::get<std::string>(rendered));
        }
        auto text=QString::fromUtf8(bytes);text.replace('\r',"\\r").replace('\n',"\\n").replace(QChar(0),"\\0");
        result->setPlainText(QObject::tr("%1（%2 字节）\n文本　%3\nHEX　%4").arg(plc?QObject::tr("寄存器数据"):QObject::tr("报文正文")).arg(bytes.size()).arg(text,QString::fromLatin1(bytes.toHex(' ').toUpper())));
    });
    auto* bars = event_ui::editor_buttons(*shell, editable);
    std::optional<QString> out;
    QObject::connect(bars,&QDialogButtonBox::accepted,&dlg,[&]{auto encoded=format();if(auto* e=std::get_if<Diagnostic>(&encoded)){result->setPlainText(QString::fromStdString(e->message));return;}
        out=QString::fromStdString(std::get<std::string>(encoded));
        if(direct_separator) *direct_separator=!plc && mode->currentIndex()==0 ? std::optional{delimiter()} : std::nullopt;
        dlg.accept();});
    QObject::connect(bars,&QDialogButtonBox::rejected,&dlg,&QDialog::reject);
    // Three inputs with separators occupy five rows. Keep all five visible at normal DPI.
    dlg.resize(QSize(820, 610).boundedTo(dlg.screen()->availableGeometry().size() - QSize(48, 48)));
    dlg.exec();
    return out;
}
}
