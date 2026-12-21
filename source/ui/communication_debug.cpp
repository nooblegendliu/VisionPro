#include "communication_debug.hpp"
#include "communication_workspace.hpp"
#include <visionpro/infrastructure/communication_event_validation.hpp>
#include <visionpro/core/text.hpp>
#include <visionpro/core/communication_adapter.hpp>
#include <QTabWidget>
#include <QTabBar>
#include <QAction>
#include <deque>
#include <QScrollArea>
#include "background_result.hpp"

#include <QComboBox>
#include <QCheckBox>
#include <QDateTime>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QSpinBox>
#include <QTextCursor>
#include <QTextCharFormat>
#include <QTimer>
#include <QTreeWidget>
#include <QVBoxLayout>

#include <algorithm>

namespace visionpro::ui {
namespace {
using namespace infrastructure;
using Bytes = std::vector<std::uint8_t>;
using Kind = CommunicationTraceKind;
using Outcome = core::Result<QString>;

QLabel* label(const QString& text)
{
    auto* out = new QLabel(text);
    out->setTextFormat(Qt::PlainText);
    out->setWordWrap(true);
    out->setTextInteractionFlags(Qt::TextSelectableByMouse);
    return out;
}
QByteArray array(const Bytes& bytes)
{ return QByteArray(reinterpret_cast<const char*>(bytes.data()), static_cast<qsizetype>(bytes.size())); }
QString hex(const QByteArray& bytes)
{ return QString::fromLatin1(bytes.toHex(' ').toUpper()); }
QString as_text(const QByteArray& bytes)
{
    QString result;
    for (const auto ch : QString::fromUtf8(bytes)) {
        if (ch == u'\r') { result += QStringLiteral("\\r"); }
        else if (ch == u'\n') { result += QStringLiteral("\\n"); }
        else if (ch == u'\\') { result += QStringLiteral("\\\\"); }
        else if (ch.unicode() < 32 || ch.unicode() == 127) { result += QStringLiteral("\\x%1").arg(static_cast<unsigned>(ch.unicode()), 2, 16, QLatin1Char('0')); }
        else { result += ch; }
    }
    return result;
}
core::Result<QByteArray> parse_hex(const QString& input)
{
    QByteArray digits;
    for (const auto c : input) {
        if (c.isSpace()) { continue; }
        const auto v = c.toLatin1();
        if (!((v >= '0' && v <= '9') || (v >= 'a' && v <= 'f') || (v >= 'A' && v <= 'F'))) {
            return core::Diagnostic{core::ErrorCode::ConstraintViolation, core::Severity::Error, {}, "十六进制只接受 0–9、A–F 和空白。"};
        }
        digits += v;
    }
    if (digits.size() % 2 != 0) {
        return core::Diagnostic{core::ErrorCode::ConstraintViolation, core::Severity::Error, {}, "十六进制每个字节须有两位。"};
    }
    return QByteArray::fromHex(digits);
}
QString issue_text(const core::Diagnostic& d)
{
    const auto text = QString::fromStdString(d.message);
    return d.code == core::ErrorCode::ExternalEffectUnknown ? QObject::tr("操作结果未知，请核对对端。本次不会自动重试。\n%1").arg(text) : text;
}
struct TraceRow final : QTreeWidgetItem {
    std::shared_ptr<const CommunicationTrace> record;
    explicit TraceRow(std::shared_ptr<const CommunicationTrace> value) : record(std::move(value)) {}
};
class DebugPanel final : public CommunicationDebug {
public:
    DebugPanel(QWidget* parent, const core::ResourceDefinition& resource,
        std::function<std::vector<workflow::CommunicationEventRule>()> rules)
        : CommunicationDebug(parent), preview_rules_(std::move(rules)), device_name_(QString::fromStdString(resource.name)),
          adapter_(std::get<core::DeviceResource>(resource.location).adapter.text()),
          plc_(core::is_plc_communication_adapter(adapter_))
    {
        setObjectName("communicationDebugDialog");
        const auto parsed = communication_endpoint(resource);
        if (const auto* endpoint = std::get_if<CommunicationEndpoint>(&parsed)) endpoint_ = *endpoint;
        auto* layout = new QVBoxLayout(this);
        layout->setContentsMargins(0, 0, 0, 0);
        tabs_ = new QTabWidget(this);
        tabs_->setObjectName("communicationDataTabs");
        tabs_->setDocumentMode(true);
        tabs_->tabBar()->setDrawBase(false);
        layout->addWidget(tabs_, 1);
        auto* monitor = new QWidget(tabs_);
        add_monitor(monitor);
        tabs_->addTab(monitor, plc_ ? tr("报文监视") : tr("接收数据"));
        auto* command = new QWidget;
        if (plc_) {
            auto* scroll = new QScrollArea(tabs_);
            scroll->setWidgetResizable(true);
            scroll->setFrameShape(QFrame::NoFrame);
            auto* form = new QFormLayout(command);
            form->setContentsMargins(5, 12, 5, 8);
            form->setSpacing(9);
            form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
            add_plc(*form);
            scroll->setWidget(command);
            scroll->viewport()->setAutoFillBackground(false);
            command->setAutoFillBackground(false);
            tabs_->addTab(scroll, tr("PLC 地址操作"));
        } else {
            add_tcp(command);
            tabs_->addTab(command, tr("发送数据"));
            count_ = new QLabel;
            count_->setProperty("commMuted", true);
            count_->setContentsMargins(0, 0, 6, 6);
            tabs_->setCornerWidget(count_);
            setStyleSheet(QStringLiteral(R"(
                #debugRecords, #debugSentRecords, #debugPayload {
                    background:white; color:#282c32; border:1px solid #d4d8dd; border-radius:2px;
                    font:13px "Consolas","Microsoft YaHei UI","DengXian";
                }
                #debugPayload:focus { border-color:#ea750b; }
                #debugRecords, #debugSentRecords { border-top:0; border-radius:0; padding:4px 6px; }
                #debugRecords::item { height:24px; padding:0 5px; }
                #debugRecords::item:selected { background:#f8ebdc; color:#282c32; }
            )"));
        }
        auto* advanced = new QWidget;
        auto* actions = new QHBoxLayout(advanced);
        actions->setContentsMargins(0, 0, 0, 0);
        timeout_ = new QSpinBox;
        timeout_->setAccessibleName(tr("本次操作总超时"));
        timeout_->setRange(1, 60000);
        timeout_->setValue(1000);
        timeout_->setSuffix(tr(" 毫秒"));
        actions->addWidget(label(tr("总超时")));
        actions->addWidget(timeout_);
        actions->addStretch();
        if (!plc_) {
            read_ = new QPushButton(tr("接收一条"));
            read_->setObjectName("debugReceive");
            read_->setAutoDefault(false);
            actions->addWidget(read_);
            connect(read_, &QPushButton::clicked, this, [this] { tcp_read(); });
        }
        execute_ = new QPushButton(plc_ ? tr("读一次") : tr("发送"));
        execute_->setObjectName("debugExecute");
        execute_->setAutoDefault(false);
        if (plc_) actions->addWidget(execute_);
        else {
            execute_->setProperty("commPrimary", true);
            send_controls_->insertWidget(1, execute_);
        }
        connect(execute_, &QPushButton::clicked, this, [this] { if (plc_) plc_command(); else tcp_send(); });
        layout->addWidget(advanced);
        result_ = label(tr("未连接设备，可离线预览。"));
        result_->setObjectName("debugCommandResult");
        layout->addWidget(result_);
        if (!plc_) {
            advanced->hide();
            result_->hide();
            auto* options = new QAction(tr("显示调试选项"), this);
            options->setCheckable(true);
            options->setObjectName("communicationDebugOptions");
            for (auto* w : {static_cast<QWidget*>(tabs_->tabBar()), static_cast<QWidget*>(rows_), static_cast<QWidget*>(sent_)}) {
                w->setContextMenuPolicy(Qt::ActionsContextMenu);
                w->addAction(options);
                w->setToolTip(tr("右键显示调试选项，可设置收发格式、超时或试解析报文。"));
            }
            connect(options, &QAction::toggled, this, [this, advanced](bool open) {
                advanced->setVisible(open);
                receive_options_->setVisible(open);
                send_options_->setVisible(open);
                detail_->setVisible(open);
                result_->setVisible(open);
                rows_->setHeaderHidden(!open);
                for (int column = 1; column <= 4; ++column) rows_->setColumnHidden(column, !open);
            });
        }
        connect(tabs_, &QTabWidget::currentChanged, this, [this](int index) {
            if (read_) read_->setVisible(index == 0);
            execute_->setVisible(index == 1);
            update_count();
        });
        execute_->hide();
        refresh();
    }
    ~DebugPanel() override { closing_.request_stop(); }
    void set_connection_hint(const QString& hint) override
    {
        connection_hint_ = hint;
        if (!lease_ && receive_hint_) receive_hint_->setText(hint);
    }
    void show_command(bool synchronize) override
    {
        tabs_->setCurrentIndex(1);
        if (input_) input_->setFocus();
        else address_->setFocus();
        if (synchronize && sync_) sync_->click();
    }
    void attach(std::shared_ptr<const CommunicationLease> lease) override
    {
        if (lease_ || !lease) return;
        lease_ = std::move(lease);
        monitor_ = lease_->monitor();
        result_->setText(tr("尚未执行手工操作。"));
        auto* timer = new QTimer(this);
        connect(timer, &QTimer::timeout, this, [this] { refresh(); });
        timer->start(120);
        refresh();
    }
private:
    std::function<std::vector<workflow::CommunicationEventRule>()> preview_rules_;
    std::shared_ptr<const CommunicationLease> lease_;
    std::stop_source closing_;
    std::shared_ptr<CommunicationMonitor> monitor_;
    QString device_name_;
    QString connection_hint_{tr("请先启用当前设备")};
    std::string adapter_;
    bool plc_;
    QTabWidget* tabs_{};
    std::uint64_t receipt_epoch_{};
    std::optional<core::PlcAddressId> receipt_address_;
    CommunicationEndpoint endpoint_{};
    bool busy_{};
    std::size_t retained_{};
    std::uint64_t hidden_{};
    QLabel *result_{}, *poll_{}, *preview_label_{}, *loss_{}, *typed_preview_{};
    QComboBox *encoding_{}, *ending_{}, *address_{}, *layers_{}, *display_{};
    QPlainTextEdit *input_{}, *preview_{}, *detail_{}, *sent_{};
    QTreeWidget* rows_{};
    QLineEdit *custom_{}, *typed_value_{};
    QPushButton* sync_{};
    QCheckBox* raw_registers_{};
    QSpinBox *value_{}, *timeout_{};
    QPushButton *read_{}, *execute_{};

    QHBoxLayout* send_controls_{};
    QWidget *send_options_{}, *receive_options_{};
    QLabel *count_{}, *receive_hint_{}, *send_hint_{};
    QCheckBox* sent_hex_{};
    std::deque<std::pair<QString, QByteArray>> sent_records_;

    QLabel* hint(QWidget* viewport, const QString& text)
    {
        auto* center = new QVBoxLayout(viewport);
        auto* message = new QLabel(text);
        message->setProperty("commMuted", true);
        message->setAttribute(Qt::WA_TransparentForMouseEvents);
        center->addWidget(message, 0, Qt::AlignCenter);
        return message;
    }
    void update_count()
    {
        if (!count_) return;
        int received = 0;
        for (int i = 0; i < rows_->topLevelItemCount(); ++i) {
            if (!rows_->topLevelItem(i)->isHidden()) ++received;
        }
        const int sent = static_cast<int>(sent_records_.size());
        receive_hint_->setVisible(!received);
        send_hint_->setVisible(!sent);
        count_->setText(tr("%1 条").arg(tabs_->currentIndex() ? sent : received));
        count_->setToolTip(loss_->text());
    }
    void render_sent()
    {
        auto cursor = sent_->textCursor();
        cursor.beginEditBlock();
        cursor.select(QTextCursor::Document);
        cursor.removeSelectedText();
        QTextCharFormat clock, payload;
        clock.setForeground(QColor("#67717d"));
        clock.setProperty(QTextFormat::FontPixelSize, 12);
        payload.setForeground(QColor("#282c32"));
        bool first = true;
        for (const auto& [time, bytes] : sent_records_) {
            const auto sample = bytes.left(1024);
            if (!first) cursor.insertBlock();
            first = false;
            cursor.insertText(time + "   ", clock);
            cursor.insertText((sent_hex_->isChecked() || !sample.isValidUtf8() ? hex(sample) : as_text(sample))
                + (bytes.size() > sample.size() ? QStringLiteral("…") : QString{}), payload);
        }
        cursor.endEditBlock();
        sent_->moveCursor(QTextCursor::End);
        update_count();
    }
    void add_tcp(QWidget* page)
    {
        auto* layout = new QVBoxLayout(page);
        layout->setContentsMargins(0, 0, 0, 0);
        layout->setSpacing(9);
        sent_ = new QPlainTextEdit;
        sent_->setObjectName("debugSentRecords");
        sent_->setReadOnly(true);
        sent_->setUndoRedoEnabled(false);
        sent_->setLineWrapMode(QPlainTextEdit::WidgetWidth);
        send_hint_ = hint(sent_->viewport(), tr("在下方输入测试内容并发送"));
        layout->addWidget(sent_, 1);
        send_controls_ = new QHBoxLayout;
        layout->addLayout(send_controls_);
        input_ = new QPlainTextEdit;
        input_->setObjectName("debugPayload");
        input_->setPlaceholderText(tr("输入发送内容"));
        input_->setFixedHeight(29);
        input_->setTabChangesFocus(true);
        input_->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
        send_controls_->addWidget(input_, 1);
        sent_hex_ = new QCheckBox(tr("16进制显示"));
        sent_hex_->setObjectName("debugSentHex");
        send_controls_->addWidget(sent_hex_);
        connect(sent_hex_, &QCheckBox::toggled, this, [this] { render_sent(); });
        auto* clear = new QPushButton(tr("清空"));
        clear->setObjectName("debugClearSent");
        clear->setAutoDefault(false);
        send_controls_->addWidget(clear);
        connect(clear, &QPushButton::clicked, this, [this] { sent_records_.clear(); render_sent(); });
        send_options_ = new QWidget;
        auto& form = *new QFormLayout(send_options_);
        form.setContentsMargins(0, 0, 0, 0);
        layout->addWidget(send_options_);
        send_options_->hide();
        auto* options = new QHBoxLayout;
        encoding_ = new QComboBox; encoding_->addItems({tr("UTF-8 文本"), tr("十六进制")});
        encoding_->setObjectName(QStringLiteral("debugEncoding"));
        encoding_->setAccessibleName(tr("输入格式"));
        ending_ = new QComboBox; ending_->addItems({tr("无结束符"), QStringLiteral("LF"), QStringLiteral("CR"), QStringLiteral("CRLF"), tr("自定 HEX")});
        ending_->setObjectName(QStringLiteral("debugEnding"));
        ending_->setAccessibleName(tr("发送结束符"));
        custom_ = new QLineEdit; custom_->setPlaceholderText(tr("如 0D 0A")); custom_->setMaxLength(256);
        custom_->setAccessibleName(tr("自定结束符十六进制字节"));
        options->addWidget(encoding_); options->addWidget(ending_); options->addWidget(custom_);
        form.addRow(tr("发送格式"), options);
        preview_ = new QPlainTextEdit; preview_->setMaximumHeight(54); preview_->setReadOnly(true);
        preview_->setLineWrapMode(QPlainTextEdit::NoWrap); preview_->setObjectName(QStringLiteral("debugWirePreview"));
        preview_label_ = label(tr("线上字节（HEX）")); form.addRow(preview_label_, preview_);
        preview_->setPlaceholderText(tr("按所选格式和结束符预览实际字节"));
        for (auto* item : {encoding_, ending_}) {
            connect(item, &QComboBox::currentIndexChanged, this, [this] { preview_send(); });
        }
        connect(custom_, &QLineEdit::textChanged, this, [this] { preview_send(); });
        connect(input_, &QPlainTextEdit::textChanged, this, [this] { preview_send(); });
        form.addRow(label(tr("手动发送会写入设备，对端回复仍可触发已启用的规则。")));
        preview_send();
    }
    core::Result<QByteArray> body() const
    {
        const auto text = input_->toPlainText();
        auto parsed = encoding_->currentIndex() == 1 ? parse_hex(text) : core::Result<QByteArray>{text.toUtf8()};
        if (const auto* d = std::get_if<core::Diagnostic>(&parsed)) { return *d; }
        auto& raw_bytes = std::get<QByteArray>(parsed);
        switch (ending_->currentIndex()) {
        case 1: raw_bytes += '\n'; break;
        case 2: raw_bytes += '\r'; break;
        case 3: raw_bytes += "\r\n"; break;
        case 4: {
            const auto end = parse_hex(custom_->text());
            if (const auto* d = std::get_if<core::Diagnostic>(&end)) { return *d; }
            raw_bytes += std::get<QByteArray>(end); break;
        }
        }
        if (raw_bytes.size() > static_cast<qsizetype>(CommunicationLease::max_payload_size) || raw_bytes.isEmpty()) {
            return core::Diagnostic{core::ErrorCode::ConstraintViolation, core::Severity::Error, {}, "原始试发不可为空，含结束符的正文最多 65536 字节。"};
        }
        return parsed;
    }
    void preview_send()
    {
        custom_->setVisible(ending_->currentIndex() == 4);
        if (input_->toPlainText().isEmpty() && ending_->currentIndex() == 0) {
            preview_label_->setText(tr("线上字节（HEX）"));
            preview_->clear();
            return;
        }
        const auto parsed = body();
        if (const auto* d = std::get_if<core::Diagnostic>(&parsed)) {
            preview_label_->setText(tr("线上字节（HEX）")); preview_->setPlainText(issue_text(*d)); return;
        }
        const auto& raw_bytes = std::get<QByteArray>(parsed);
        preview_label_->setText(tr("线上 %1 字节（HEX）").arg(raw_bytes.size()));
        preview_->setPlainText(hex(raw_bytes));
    }
    const PlcAddressItem* selected() const
    {
        const int index = address_->currentIndex();
        return endpoint_.addresses && index >= 0 && static_cast<std::size_t>(index) < endpoint_.addresses->size()
            ? &(*endpoint_.addresses)[index] : nullptr;
    }
    void add_plc(QFormLayout& form)
    {
        address_ = new QComboBox;
        if (endpoint_.addresses) {
            for (const auto& item : *endpoint_.addresses) {
                address_->addItem(tr("%1　%2　寄存器 %3 × %4").arg(QString::fromStdString(item.name),
                    adapter_.starts_with("visionpro.modbus.") ? QStringLiteral("FC%1").arg(static_cast<int>(item.function),2,10,QChar('0'))
                    : (item.function==PlcFunction::ReadHolding?tr("读"):tr("写"))).arg(item.address).arg(item.quantity));
            }
        }
        address_->setObjectName(QStringLiteral("debugPlcAddress"));
        form.addRow(tr("发布的地址项"), address_);
        value_ = new QSpinBox; value_->setRange(0, 65535); form.addRow(tr("写入值"), value_);
        typed_value_=new QLineEdit;form.addRow(tr("按地址类型写入"),typed_value_);
        typed_preview_=label({});form.addRow(typed_preview_);
        connect(typed_value_,&QLineEdit::textChanged,this,[this]{refresh();});
        connect(value_,&QSpinBox::valueChanged,this,[this]{refresh();});
        raw_registers_=new QCheckBox(tr("显示原始十六进制"));form.addRow(raw_registers_);
        sync_=new QPushButton(tr("同步全部可读地址"));
        sync_->setAutoDefault(false);
        form.addRow(sync_);
        connect(sync_,&QPushButton::clicked,this,[this]{
            run([table=endpoint_.addresses,raw=raw_registers_->isChecked()](const auto& lease,auto epoch,auto timeout,auto stop)->Outcome {
                QStringList values;
                if(table) for(const auto& a:*table) if(a.function==PlcFunction::ReadHolding){
                    auto raw_bytes=lease.debug_read_block(epoch,a.id,timeout,stop);
                    if(auto* d=std::get_if<core::Diagnostic>(&raw_bytes))return *d;
                    values<<QString::fromStdString(a.name)+"  "+format_registers(a,std::get<Bytes>(raw_bytes),raw);
                }
                return values.isEmpty()?tr("没有可同步的读地址。"):values.join("\n");
            }, sync_->text());
        });
        poll_ = label({}); form.addRow(tr("轮询最近值"), poll_);
        connect(address_, &QComboBox::currentIndexChanged, this, [this] {
            if (!receipt_epoch_ && !busy_) { result_->setText(tr("当前地址尚未执行手工操作。")); }
            refresh();
        });
    }
    template<class Job> void run(Job job, QString operation = {})
    {
        if (busy_ || !lease_ || closing_.stop_requested()) { return; }
        receipt_epoch_ = 0;
        receipt_address_.reset();
        const auto epoch = lease_->output_epoch().id;
        if (!epoch) { result_->setText(tr("请先在通信管理连接设备。")); return; }
        if (operation.isEmpty()) {
            operation = execute_->text();
            if (address_ && selected()) {
                operation += QStringLiteral(" · ") + address_->currentText();
                receipt_address_ = selected()->id;
            }
        }
        const auto origin = tr("%1 · %2 · %3\n").arg(device_name_, operation, QTime::currentTime().toString("HH:mm:ss.zzz"));
        busy_ = true; refresh(); result_->setText(origin + tr("正在执行本次操作…"));
        on_worker(this, [lease = lease_, source = closing_, epoch,
            budget = std::chrono::milliseconds{timeout_->value()}, job = std::move(job)]() mutable -> Outcome {
            return job(*lease, epoch, budget, source.get_token());
        }, [this, origin, epoch](Outcome out) {
            busy_ = false;
            receipt_epoch_ = epoch;
            result_->setText(origin + (std::holds_alternative<QString>(out) ? std::get<QString>(out) : issue_text(std::get<core::Diagnostic>(out))));
            refresh();
        });
    }
    void tcp_send()
    {
        const auto parsed = body();
        if (const auto* d = std::get_if<core::Diagnostic>(&parsed)) { receipt_epoch_ = 0; result_->show(); result_->setText(issue_text(*d)); return; }
        const auto& raw_bytes = std::get<QByteArray>(parsed);
        result_->show();
        run([payload = Bytes(raw_bytes.begin(), raw_bytes.end())](const auto& lease, auto epoch, auto timeout, auto stop) -> Outcome {
            const auto r = lease.debug_send(epoch, payload, timeout, stop);
            if (const auto* d = std::get_if<core::Diagnostic>(&r)) { return *d; }
            return tr("已发送 %1 字节。").arg(payload.size());
        });
    }
    void tcp_read()
    {
        run([](const auto& lease, auto epoch, auto timeout, auto stop) -> Outcome {
            const auto r = lease.debug_receive(epoch, timeout, stop);
            if (const auto* d = std::get_if<core::Diagnostic>(&r)) { return *d; }
            return tr("已接收一条，正文 %1 字节。完整内容见下方监视。").arg(std::get<Bytes>(r).size());
        }, read_->text());
    }
    static QString format_registers(const PlcAddressItem& a,const Bytes& bytes,bool raw)
    {
        if(!raw){
            auto v=decode_plc_value(a,bytes);
            if(auto* value=std::get_if<PlcValue>(&v)) return std::visit([](const auto& item)->QString {
                if constexpr(std::is_same_v<std::decay_t<decltype(item)>,std::string>) return QString::fromStdString(item);
                else return QString::number(item);
            },*value);
        }
        return hex(array(bytes));
    }
    void plc_command()
    {
        const auto* item = selected(); if (!item) { return; }
        if(item->function==PlcFunction::WriteMultiple || (item->function==PlcFunction::WriteSingle &&
                (item->value_type!=PlcValueType::UInt16 || item->order!=PlcByteOrder::ABCD))){
            auto v=parse_plc_value(*item,typed_value_->text().toStdString());
            if(auto* d=std::get_if<core::Diagnostic>(&v)){receipt_epoch_ = 0;result_->setText(issue_text(*d));return;}
            run([item=*item,value=std::get<PlcValue>(v)](const auto& lease,auto epoch,auto timeout,auto stop)->Outcome {
                auto wrote=lease.debug_write_plc(epoch,item,value,timeout,stop);
                if(auto* d=std::get_if<core::Diagnostic>(&wrote)) return *d;
                auto raw_bytes=encode_plc_value(item,value);
                return tr("对端已确认。写入字节 %1").arg(hex(array(std::get<Bytes>(raw_bytes))));
            });
            return;
        }
        const auto write = item->function == PlcFunction::WriteSingle ? std::optional{static_cast<std::uint16_t>(value_->value())} : std::nullopt;
        run([item=*item,id = item->id, addr = item->address, count = item->quantity, write,raw=raw_registers_->isChecked()](const auto& lease, auto epoch, auto timeout, auto stop) -> Outcome {
            if (!write && (count > 1 || raw || item.value_type!=PlcValueType::UInt16 || item.order!=PlcByteOrder::ABCD)) {
                auto block = lease.debug_read_block(epoch, id, timeout, stop);
                if (const auto* failure = std::get_if<core::Diagnostic>(&block)) { return *failure; }
                return tr("寄存器 %1 起，共 %2 个，本次读到 %3。").arg(addr).arg(count).arg(format_registers(item,std::get<Bytes>(block),raw));
            }
            const auto r = lease.debug_register(epoch, id, write, timeout, stop);
            if (const auto* d = std::get_if<core::Diagnostic>(&r)) {
                if (write && d->code == core::ErrorCode::ExternalEffectUnknown) {
                    return tr("寄存器 %1 写入 %2，写入结果未知。请核对 PLC，本次不补写。\n%3").arg(addr).arg(*write).arg(QString::fromStdString(d->message));
                }
                return *d;
            }
            return (write ? tr("寄存器 %1 已确认写入 %2。") : tr("寄存器 %1 本次读到 %2。")).arg(addr).arg(std::get<std::uint16_t>(r));
        });
    }
    void add_monitor(QWidget* page)
    {
        auto* box = new QVBoxLayout(page);
        box->setContentsMargins(0, 0, 0, 0);
        box->setSpacing(9);
        receive_options_ = new QWidget;
        auto* bar = new QHBoxLayout(receive_options_);
        bar->setContentsMargins(0, 0, 0, 0);
        if (plc_) box->addWidget(label(tr("显示实际收发记录。查看和清屏不会读取 PLC。")));
        box->addWidget(receive_options_);
        receive_options_->setVisible(plc_);
        layers_ = new QComboBox; layers_->addItems({tr("全部记录"), tr("线路字节"), plc_ ? tr("完整报文") :
            endpoint_.receive_mode == TcpReceiveMode::ReadChunk ? tr("本次读取") : tr("完整正文")});
        if (!plc_) {
            layers_->addItem(tr("仅接收"));
            layers_->setCurrentIndex(3);
        }
        layers_->setAccessibleName(tr("显示记录类型"));
        display_ = new QComboBox; display_->addItems({tr("十六进制"), tr("UTF-8 文本")}); display_->setAccessibleName(tr("内容显示格式"));
        loss_ = label({});
        auto* clear = new QPushButton(tr("清屏")); clear->setObjectName(QStringLiteral("debugClear"));
        bar->addWidget(layers_); bar->addWidget(display_); bar->addWidget(loss_); bar->addStretch();
        if (plc_) bar->addWidget(clear);
        rows_ = new QTreeWidget; rows_->setObjectName(QStringLiteral("debugRecords")); rows_->setRootIsDecorated(false);
        rows_->setHeaderLabels({tr("时间"), tr("连接代次"), tr("方向"), tr("记录"), tr("字节"), tr("内容预览")});
        rows_->header()->setSectionResizeMode(QHeaderView::ResizeToContents); rows_->header()->setStretchLastSection(true);
        box->addWidget(rows_, 1);
        auto* analyze=new QPushButton(tr("试解析所选报文…"));
        analyze->setObjectName("debugPreviewEvent");analyze->setEnabled(false);bar->insertWidget(2,analyze);
        const auto update_analysis = [this, analyze] {
            const auto* row = static_cast<TraceRow*>(rows_->currentItem());
            analyze->setEnabled(preview_rules_ && row && !row->isHidden() && row->record->kind == Kind::ReceiveFrame);
        };
        connect(rows_, &QTreeWidget::currentItemChanged, this, update_analysis);
        connect(analyze,&QPushButton::clicked,this,[this]{
            const auto* row=static_cast<TraceRow*>(rows_->currentItem());
            if (row && !row->isHidden()) preview_record(*row->record);
        });
        detail_ = new QPlainTextEdit; detail_->setReadOnly(true); detail_->setMaximumHeight(65);
        detail_->setLineWrapMode(QPlainTextEdit::NoWrap); detail_->setPlaceholderText(tr("选择上方记录查看或复制完整内容")); box->addWidget(detail_);
        if (!plc_) {
            rows_->setHeaderHidden(true);
            for (int column = 1; column <= 4; ++column) rows_->setColumnHidden(column, true);
            detail_->hide();
            receive_hint_ = hint(rows_->viewport(), tr("请先启用当前设备"));
            auto* controls = new QHBoxLayout;
            controls->addStretch();
            auto* display = new QCheckBox(tr("16进制显示"));
            display->setObjectName("debugReceiveHex");
            display_->setCurrentIndex(1);
            connect(display, &QCheckBox::toggled, this, [this](bool on) { display_->setCurrentIndex(on ? 0 : 1); });
            connect(display_, &QComboBox::currentIndexChanged, display, [display](int i) { display->setChecked(i == 0); });
            controls->addWidget(display);
            clear->setText(tr("清空"));
            controls->addWidget(clear);
            box->addLayout(controls);
        }
        connect(rows_, &QTreeWidget::itemSelectionChanged, this, [this] { show_detail(); });
        for (auto* item : {display_, layers_}) {
            connect(item, &QComboBox::currentIndexChanged, this, [this, update_analysis] {
                for (int i = 0; i < rows_->topLevelItemCount(); ++i) { paint_row(static_cast<TraceRow*>(rows_->topLevelItem(i))); }
                update_analysis();
                show_detail();
                update_count();
            });
        }
        connect(clear, &QPushButton::clicked, this, [this] {
            if (monitor_) monitor_->clear();
            rows_->clear(); detail_->clear(); retained_ = hidden_ = 0; loss_->clear();
            update_count();
        });
    }
    void preview_record(const CommunicationTrace& trace)
    {
        using namespace workflow;
        QDialog dialog(this);
        dialog.setObjectName("communicationTracePreview");
        auto* frame = new QVBoxLayout(&dialog);
        frame->setContentsMargins(0, 0, 0, 0);
        frame->setSpacing(0);
        add_communication_title(dialog, *frame, tr("按本设备的接收规则试解析（离线）"));
        auto* box = new QVBoxLayout;
        box->setContentsMargins(21, 17, 21, 17);
        frame->addLayout(box, 1);
        auto* report = new QPlainTextEdit;
        report->setStyleSheet("background:white; color:#282c32; border:1px solid #d4d8dd; padding:8px;"
                              "font:13px Consolas, 'Microsoft YaHei UI';");
        report->setReadOnly(true);
        box->addWidget(report);
        QStringList lines;
        if (plc_ && !trace.plc_data)
            lines<<tr("请选择已成功读到寄存器数据的应答。");
        if(lines.empty()) {
            for (const auto& rule:preview_rules_()) {
                const auto* tcp=std::get_if<TcpFrameEvent>(&rule.source);
                const auto* plc=std::get_if<PlcPollEvent>(&rule.source);
                const auto* columns=tcp && tcp->parser ? &tcp->parser->columns : plc && !plc->columns.empty()?&plc->columns:nullptr;
                if(!columns)continue;
                auto raw_bytes=std::span<const std::uint8_t>{trace.bytes};
                if(plc) {
                    if(!trace.plc_data || !endpoint_.addresses)continue;
                    const auto address=std::ranges::find(*endpoint_.addresses,plc->address,&PlcAddressItem::id);
                    if(address==endpoint_.addresses->end())continue;
                    raw_bytes=trace.plc_data->slice(*address,endpoint_.unit);
                    if(raw_bytes.empty())continue;
                }
                lines<<QString::fromStdString(rule.name);
                if(tcp && tcp->equals && *tcp->equals!=trace.bytes){lines<<tr("整帧条件不匹配");continue;}
                if(plc && plc->equals && (raw_bytes.size()!=2 || *plc->equals!=((raw_bytes[0]<<8)|raw_bytes[1]))){lines<<tr("寄存器整值条件不匹配");continue;}
                const auto parser=tcp ? *tcp->parser : DelimitedEventText{"",*columns,plc->options};
                const auto parsed=parse_event_message(parser,raw_bytes);
                if(const auto* e=std::get_if<core::Diagnostic>(&parsed)){lines<<QString::fromStdString(e->message);continue;}
                const auto& fields=std::get<std::vector<core::DataFieldValue>>(parsed);
                for(std::size_t i=0;i<fields.size();++i) {
                    const auto& v=fields[i].value;
                    lines<<QString::fromStdString((*columns)[i].name)+" = "+(v.as_string()?QString::fromStdString(*v.as_string()):
                        v.as_binary()?hex(array(*v.as_binary())):v.as_int64()?QString::number(*v.as_int64()):QString::number(*v.as_float64(),'g',17));
                }
                if(auto reason=unmatched_event_field(*columns,fields,parser.options.match_any)) lines<<QString::fromStdString(*reason);
                else if(rule.reply) {
                    if(auto* ack=std::get_if<TcpEventReply>(&*rule.reply)){
                        auto raw=event_reply_bytes(*ack,fields);
                        if(auto* e=std::get_if<core::Diagnostic>(&raw))lines<<QString::fromStdString(e->message);
                        else lines<<tr("拟回复 HEX %1").arg(hex(array(std::get<Bytes>(raw))));
                    } else { const auto& p=std::get<PlcEventReply>(*rule.reply);lines<<tr("拟写入寄存器值 %1").arg(QString::fromStdString(p.typed_value.value_or(std::to_string(p.value)))); }
                }
            }
        }
        if(lines.empty())lines<<tr("选中报文没有适用的字段解析规则。");
        report->setPlainText(lines.join(QStringLiteral("\n")));
        auto* buttons=new QDialogButtonBox(QDialogButtonBox::Close);
        buttons->button(QDialogButtonBox::Close)->setText(tr("关闭"));
        add_communication_footer(*frame, buttons);
        connect(buttons,&QDialogButtonBox::rejected,&dialog,&QDialog::reject);
        dialog.resize(560,400);dialog.exec();
    }
    void paint_row(TraceRow* row)
    {
        const auto& r = *row->record;
        const bool frame = r.kind == Kind::SendFrame || r.kind == Kind::ReceiveFrame || r.kind==Kind::UploadedData;
        const bool sent = r.kind == Kind::SendBytes || r.kind == Kind::SendFrame;
        row->setHidden((layers_->currentIndex() == 1 && frame) || (layers_->currentIndex() == 2 && !frame)
            || (layers_->currentIndex() == 3 && sent));
        const auto stamp = std::chrono::duration_cast<std::chrono::milliseconds>(r.time.time_since_epoch()).count();
        row->setText(0, QDateTime::fromMSecsSinceEpoch(stamp).toString(QStringLiteral("HH:mm:ss.zzz")));
        row->setForeground(0, QColor("#67717d"));
        QFont time_font = rows_->font();
        time_font.setPixelSize(12);
        row->setFont(0, time_font);
        row->setText(1, QString::number(r.epoch)); row->setText(2, sent ? tr("发送") : tr("接收"));
        const bool chunk = r.kind == Kind::ReceiveFrame && endpoint_.receive_mode == TcpReceiveMode::ReadChunk;
        row->setText(3, r.kind==Kind::UploadedData ? tr("上传数据") : !frame ? tr("线路字节") : plc_ ? tr("完整报文") : chunk ? tr("本次读取") : tr("完整正文"));
        row->setText(4, QString::number(r.bytes.size()));
        const auto sample = QByteArrayView(reinterpret_cast<const char*>(r.bytes.data()), std::min<qsizetype>(r.bytes.size(), 48)).toByteArray();
        row->setText(5, (display_->currentIndex() ? as_text(sample) : hex(sample)) + (r.bytes.size() > 48 ? QStringLiteral("…") : QString{}));
    }
    void show_detail()
    {
        const auto* item = static_cast<TraceRow*>(rows_->currentItem());
        if (!item || item->isHidden()) { detail_->clear(); return; }
        const auto bytes = array(item->record->bytes);
        detail_->setPlainText(display_->currentIndex() ? as_text(bytes) : hex(bytes));
    }
    void refresh()
    {
        const auto phase = lease_ ? lease_->status().phase : CommunicationPhase::Offline;
        if (receipt_epoch_ && (phase != CommunicationPhase::Connected || lease_->output_epoch().id != receipt_epoch_ ||
            (receipt_address_ && (!selected() || selected()->id != *receipt_address_)))) {
            result_->setText(tr("上一操作 · %1").arg(result_->text()));
            receipt_epoch_ = 0;
        }
        const bool enabled = phase == CommunicationPhase::Connected && !busy_;
        if (read_) { read_->setEnabled(enabled); }
        execute_->setEnabled(enabled);
        if (plc_) {
            const auto* selected_item = selected();
            const bool write = selected_item && selected_item->function != PlcFunction::ReadHolding;
            const bool typed=write && (selected_item->function==PlcFunction::WriteMultiple ||
                selected_item->value_type!=PlcValueType::UInt16 || selected_item->order!=PlcByteOrder::ABCD);
            typed_value_->setVisible(typed); value_->setVisible(!typed); sync_->setEnabled(enabled);
            typed_preview_->setVisible(write);
            if(write){
                const auto value=typed ? parse_plc_value(*selected_item,typed_value_->text().toStdString()) :
                    core::Result<PlcValue>{PlcValue{std::int64_t{value_->value()}}};
                if(const auto* failure=std::get_if<core::Diagnostic>(&value))typed_preview_->setText(issue_text(*failure));
                else{
                    auto bytes=encode_plc_value(*selected_item,std::get<PlcValue>(value));
                    if(auto* raw_bytes=std::get_if<Bytes>(&bytes))
                        typed_preview_->setText(tr("将写入 %1 个寄存器　%2").arg(raw_bytes->size()/2).arg(hex(array(*raw_bytes))));
                    else typed_preview_->setText(issue_text(std::get<core::Diagnostic>(bytes)));
                }
            }
            value_->setEnabled(write && !busy_); address_->setEnabled(!busy_);
            execute_->setEnabled(enabled && selected_item); execute_->setText(write ? tr("写一次") : tr("读一次"));
            QString latest = selected_item ? tr("未启用此地址轮询") : tr("没有可用的发布地址项");
            if (selected_item && lease_) {
                for (const auto& row : lease_->poll_status()) {
                    if (row.id == selected_item->id) {
                        if (row.error) { latest = issue_text(*row.error); }
                        else if (row.sampled_at) {
                            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(row.sampled_at->time_since_epoch()).count();
                            latest = format_registers(*selected_item,row.bytes,raw_registers_->isChecked()) +
                                QStringLiteral(" · ") + QDateTime::fromMSecsSinceEpoch(ms).toString("HH:mm:ss.zzz");
                        } else { latest = tr("暂无本连接读值"); }
                        break;
                    }
                }
            }
            poll_->setText(latest);
        }
        if (receive_hint_) {
            receive_hint_->setText(phase != CommunicationPhase::Connected ? connection_hint_ :
                endpoint_.transport.upload ? tr("等待接收数据") : tr("数据上传已关闭，接收事件仍可处理报文"));
            update_count();
        }
        if (!monitor_) return;
        auto batch = monitor_->take();
        hidden_ += batch.dropped;
        for (auto& record : batch.records) {
            auto* row = new TraceRow(std::move(record)); retained_ += row->record->bytes.size();
            rows_->addTopLevelItem(row); paint_row(row);
            if (sent_ && row->record->kind == Kind::SendFrame) {
                sent_records_.emplace_back(row->text(0), array(row->record->bytes).left(1025));
                if (sent_records_.size() > 32) sent_records_.pop_front();
                render_sent();
            }
            while (rows_->topLevelItemCount() > 256 || retained_ > 1024 * 1024) {
                auto* first = static_cast<TraceRow*>(rows_->takeTopLevelItem(0)); retained_ -= first->record->bytes.size(); delete first; ++hidden_;
            }
        }
        if (!batch.records.empty()) update_count();
        if (hidden_) { loss_->setText(tr("已移出 %1 条较早记录").arg(hidden_)); }
    }
};
} // namespace
CommunicationDebug* make_communication_debug(QWidget* parent, const core::ResourceDefinition& device,
    std::function<std::vector<workflow::CommunicationEventRule>()> preview_rules)
{
    return new DebugPanel(parent, device, std::move(preview_rules));
}
} // namespace visionpro::ui
