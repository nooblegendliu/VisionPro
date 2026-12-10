#include "../../source/ui/send_composition.hpp"
#include <visionpro/core/id_factory.hpp>
#include <QApplication>
#include <QDialog>
#include <QDialogButtonBox>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QTableWidget>
#include <QTimer>
#include <iostream>

using namespace visionpro::ui;
using namespace visionpro::infrastructure;
namespace {
bool preview(QString pattern,const QList<QString>& samples,const QString& hex,std::optional<PlcAddressItem> address={})
{
    bool matched=false;
    QTimer::singleShot(0,[&]{
        auto* dialog=qobject_cast<QDialog*>(QApplication::activeModalWidget());
        auto* table=dialog->findChild<QTableWidget*>();
        if(table->rowCount()!=samples.size()){dialog->reject();return;}
        for(int i=0;i<samples.size();++i)table->item(i,2)->setText(samples.at(i));
        for(auto* b:dialog->findChildren<QPushButton*>())if(b->text()==QStringLiteral("预览"))b->click();
        const auto output=dialog->findChild<QPlainTextEdit*>()->toPlainText();
        matched=output.endsWith(hex);
        if(!matched)std::cerr<<output.toStdString()<<'\n';
        dialog->findChild<QDialogButtonBox*>()->button(QDialogButtonBox::Ok)->click();
        if(dialog->isVisible())dialog->reject();
    });
    const auto saved=edit_send_composition(nullptr,pattern,true,address.has_value(),address);
    return matched && saved==pattern;
}
}
int main(int argc,char** argv)
{
    QApplication app(argc,argv);
    if(!preview("{id:int}{blob:bytes}",{"42","00 FF"},"34 32 00 FF"))return 1;
    if(!preview("OK,{n:fixed2},{n:fixed2}\\r\\n",{"","1.25","","9",""},"4F 4B 2C 31 2E 32 35 2C 31 2E 32 35 0D 0A"))return 2;
    using namespace visionpro::core;
    PlcAddressItem row{std::get<PlcAddressId>(IdFactory::generate<PlcAddressId>()),"float",PlcFunction::WriteMultiple,20};
    row.value_type=PlcValueType::Float32;row.order=PlcByteOrder::CDAB;row.quantity=2;
    return preview("{weight:fixed2}",{"1.25"},"00 00 3F A0",row)?0:3;
}
