#include "camera_debug_panel.hpp"
#include "background_result.hpp"
#include "image_view.hpp"
#include "workspace_appearance.hpp"
#include <QDateTime>
#include <QHBoxLayout>
#include <QHideEvent>
#include <QLabel>
#include <QScrollArea>
#include <QScroller>
#include <QComboBox>
#include <QMessageBox>
#include <QPushButton>
#include <QTimer>
#include <QVBoxLayout>

namespace visionpro::ui {
using namespace infrastructure;
using namespace std::chrono_literals;

CameraDebugPanel::CameraDebugPanel(QWidget* parent) : QWidget(parent)
{
    setPalette(configuration_palette());
    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(0,0,0,0);
    auto* controls = new QHBoxLayout;
    shot_ = new QPushButton(tr("试拍一张"),this); shot_->setObjectName("cameraTestShot");
    preview_ = new QPushButton(tr("开始预览"),this); preview_->setObjectName("cameraStartPreview");
    halt_ = new QPushButton(tr("停止预览"),this); halt_->setObjectName("cameraStopPreview");
    for (auto* b : {shot_,preview_,halt_}) { controls->addWidget(b); }
    controls->addStretch();
    zoom_=new QComboBox(this); zoom_->setObjectName("cameraPreviewZoom");
    zoom_->addItems({tr("适合窗口"),tr("原始大小")}); controls->addWidget(zoom_); layout->addLayout(controls);
    auto* acquisition=new QHBoxLayout;
    start_acquisition_=new QPushButton(tr("开始采集"),this);stop_acquisition_=new QPushButton(tr("停止采集"),this);
    pulse_=new QPushButton(tr("输出一次电平触发"),this);
    for(auto* b:{start_acquisition_,stop_acquisition_,pulse_})acquisition->addWidget(b);
    start_acquisition_->setObjectName("cameraStartAcquisition");stop_acquisition_->setObjectName("cameraStopAcquisition");
    connect(start_acquisition_,&QPushButton::clicked,this,[this]{control_device(1);});
    connect(stop_acquisition_,&QPushButton::clicked,this,[this]{control_device(0);});
    connect(pulse_,&QPushButton::clicked,this,[this]{control_device(2);});
    acquisition->addStretch();layout->addLayout(acquisition);
    acquisition_status_=new QLabel(tr("尚未连接"),this);acquisition_status_->setObjectName("cameraAcquisitionStatus");layout->addWidget(acquisition_status_);
    acquisition_status_->setWordWrap(true);
    save_=new QPushButton(tr("将当前参数保存到相机用户集 1"),this);
    save_->setObjectName("cameraSaveUserSet"); layout->addWidget(save_,0,Qt::AlignLeft);
    connect(save_,&QPushButton::clicked,this,&CameraDebugPanel::save_user_set);
    connect(zoom_,&QComboBox::currentIndexChanged,this,[this]{render_frame();});
    status_ = new QLabel(this); status_->setWordWrap(true); status_->setObjectName("cameraPreviewStatus"); layout->addWidget(status_);
    image_ = new QLabel(this); image_->setObjectName("cameraPreviewImage"); image_->setAlignment(Qt::AlignCenter);
    viewport_=new QScrollArea(this); viewport_->setAlignment(Qt::AlignCenter);
    viewport_->setObjectName("cameraPreviewViewport");
    viewport_->setFrameShape(QFrame::NoFrame);
    auto surround = workbench_palette();
    surround.setColor(QPalette::Window, QColor(0x202225));
    surround.setColor(QPalette::Base, QColor(0x202225));
    viewport_->setPalette(surround);
    viewport_->viewport()->setPalette(surround);
    viewport_->viewport()->setAutoFillBackground(true);
    viewport_->setMinimumSize(100,100); viewport_->setWidget(image_); layout->addWidget(viewport_,1);
    // setWidget enables background filling even when there is no frame yet.
    image_->setPalette(surround);
    image_->setAutoFillBackground(false);
    frame_info_ = new QLabel(viewport_->viewport());
    frame_info_->setObjectName("cameraFrameOrigin");
    frame_info_->setTextFormat(Qt::PlainText);
    frame_info_->setWordWrap(true);
    frame_info_->setMargin(4);
    frame_info_->setStyleSheet("QLabel#cameraFrameOrigin { background:#303439; color:#f1f2f4; border:none; }");
    frame_info_->setAttribute(Qt::WA_TransparentForMouseEvents);
    viewport_->viewport()->installEventFilter(this);
    QScroller::grabGesture(viewport_->viewport(),QScroller::LeftMouseButtonGesture);
    timer_ = new QTimer(this); timer_->setInterval(80);
    connect(timer_,&QTimer::timeout,this,[this]{ poll(); });
    connect(shot_,&QPushButton::clicked,this,[this]{ start(false); });
    connect(preview_,&QPushButton::clicked,this,[this]{ start(true); });
    connect(halt_,&QPushButton::clicked,this,[this]{ stop(tr("预览已停止")); });
    stop(tr("请选择已连接的相机"));
}
CameraDebugPanel::~CameraDebugPanel() {
    stop_.request_stop();
    if (session_) { QThreadPool::globalInstance()->start([old=std::move(session_)]() mutable { old.reset(); }); }
}
void CameraDebugPanel::hideEvent(QHideEvent* e)
{
    stop(tr("预览已停止")); QWidget::hideEvent(e);
}
void CameraDebugPanel::set_device(std::shared_ptr<SolutionDevices> manager,std::optional<core::ResourceDefinition> r,bool allow_save)
{
    const auto caps=manager && r ? manager->camera_capabilities(*r) : std::nullopt;
    const bool control=allow_save && caps && caps->role!=CameraAccessRole::MulticastMonitor;
    const bool idle=caps && caps->stream_use==CameraStreamUse::Idle;
    QString status;
    if(!r)status=tr("尚未连接");
    else if(!caps)status=tr("正在读取采集状态");
    else switch(caps->stream_use){
        case CameraStreamUse::Idle: status=tr("已连接 · 已停止采集");break;
        case CameraStreamUse::Manual: status=tr("已连接 · 手动采集");break;
        case CameraStreamUse::Preview: status=tr("已连接 · 调试取图中。可用“停止预览”释放调试占用。");break;
        case CameraStreamUse::Production: status=tr("已连接 · 流程正在使用相机。已布防的流程可在下方逐个撤防。");break;
    }
    acquisition_status_->setText(status);
    start_acquisition_->setEnabled(control && idle);
    stop_acquisition_->setEnabled(control && caps->stream_use==CameraStreamUse::Manual);
    pulse_->setVisible(caps && caps->software_output);pulse_->setEnabled(control);
    save_->setEnabled(control && idle && caps->user_set_save);
    if (manager_==manager && resource_.has_value()==r.has_value() && (!r ||
        same_camera_capture_config(*r,*resource_))) { return; }
    manager_=std::move(manager); resource_=std::move(r);
    stop(resource_ ? tr("等待试拍或预览") : tr("请选择已连接的相机"));
}
bool CameraDebugPanel::eventFilter(QObject* watched,QEvent* event)
{
    if (watched==viewport_->viewport() && event->type()==QEvent::Resize) {
        render_frame();
        frame_info_->setMaximumWidth(viewport_->viewport()->width());
        frame_info_->adjustSize();
    }
    return QWidget::eventFilter(watched,event);
}
void CameraDebugPanel::show_frame_origin(bool previous)
{
    if (frame_origin_.isEmpty()) {
        frame_info_->clear();
        frame_info_->hide();
        return;
    }
    frame_info_->setText(previous ? tr("上一帧 · %1").arg(frame_origin_) : frame_origin_);
    frame_info_->setMaximumWidth(viewport_->viewport()->width());
    frame_info_->adjustSize();
    frame_info_->show();
    frame_info_->raise();
}
void CameraDebugPanel::render_frame()
{
    if (original_.isNull()) return;
    const auto size=zoom_->currentIndex() ? original_.size() : original_.size().scaled(viewport_->viewport()->size(),Qt::KeepAspectRatio);
    image_->resize(size);
    image_->setPixmap(QPixmap::fromImage(zoom_->currentIndex() ? original_ : original_.scaled(size,Qt::KeepAspectRatio,Qt::SmoothTransformation)));
}
void CameraDebugPanel::control_device(int action)
{
    if(!resource_ || !manager_)return;
    on_worker(this,[manager=manager_,device=*resource_,action]()->core::Result<std::monostate>{
        auto opened=manager->camera_debug(device);if(auto* d=std::get_if<core::Diagnostic>(&opened))return *d;
        auto session=std::get<std::shared_ptr<CameraDebugSession>>(std::move(opened));
        return action==2 ? session->pulse_output() : session->set_acquisition(action==1);
    },[this,action,id=resource_->id](core::Result<std::monostate> r){
        if(!resource_ || resource_->id!=id)return;
        if(auto* d=std::get_if<core::Diagnostic>(&r))status_->setText(QString::fromStdString(d->message));
        else status_->setText(action==2 ? tr("已执行一次输出") : action ? tr("正在采集") : tr("已停采 · 已连接"));
    });
}
void CameraDebugPanel::save_user_set()
{
    if (!resource_ || !manager_) return;
    using Readback=std::pair<std::shared_ptr<CameraDebugSession>,CameraCurrentSettings>;
    on_worker(this,[manager=manager_,device=*resource_]() -> core::Result<Readback> {
        auto opened=manager->camera_debug(device);
        if (auto* e=std::get_if<core::Diagnostic>(&opened)) return *e;
        auto session=std::get<std::shared_ptr<CameraDebugSession>>(std::move(opened));
        auto values=session->current_settings();
        if (auto* e=std::get_if<core::Diagnostic>(&values)) return *e;
        return Readback{std::move(session),std::get<CameraCurrentSettings>(std::move(values))};
    },[this,id=resource_->id](core::Result<Readback> result){
        if (!resource_ || resource_->id!=id) return;
        if (auto* e=std::get_if<core::Diagnostic>(&result)) { status_->setText(QString::fromStdString(e->message)); return; }
        auto [session,s]=std::get<Readback>(std::move(result));
        const auto number=[&](auto v){return v ? QString::number(*v) : tr("不可用");};
        const auto text=tr("将相机「%1」当前生效的参数写入机内用户集 1？\n曝光 %2 µs，增益 %3\n图像 %4 × %5，%6\n目标帧率 %7 Hz，触发延迟 %8 µs")
            .arg(QString::fromStdString(resource_->name),number(s.exposure_us),number(s.gain),number(s.width),number(s.height),
                s.pixel_format ? QString::fromStdString(*s.pixel_format) : tr("不可用"),number(s.frame_rate),number(s.delay_us));
        if (QMessageBox::question(this,tr("保存机内用户集"),text)!=QMessageBox::Yes) return;
        on_worker(this,[session]{return session->save_user_set();},[this,id](core::Result<std::monostate> out){
            if (!resource_ || resource_->id!=id) return;
            auto* e=std::get_if<core::Diagnostic>(&out);
            status_->setText(e ? QString::fromStdString(e->message) : tr("已写入相机用户集 1"));
        });
    });
}
void CameraDebugPanel::stop(const QString& message)
{
    ++generation_; stop_.request_stop(); timer_->stop();
    if (session_) { QThreadPool::globalInstance()->start([old=std::move(session_)]() mutable { old.reset(); }); }
    active_=pending_=false;
    frame_origin_.clear();
    show_frame_origin(false);
    original_={}; image_->clear(); status_->setText(message); shot_->setEnabled(manager_ && resource_);
    preview_->setEnabled(shot_->isEnabled()); halt_->setEnabled(false);
}
void CameraDebugPanel::start(bool continuous)
{
    if (!manager_ || !resource_) { return; }
    stop(tr("正在准备调试")); stop_=std::stop_source{}; active_=pending_=true; continuous_=continuous;
    shot_->setEnabled(false); preview_->setEnabled(false); halt_->setEnabled(true);
    const auto cfg=camera_acquisition_settings(*resource_);
    if (const auto* e=std::get_if<core::Diagnostic>(&cfg)) { stop(QString::fromStdString(e->message)); return; }
    settings_=std::get<std::optional<CameraAcquisitionSettings>>(cfg).value_or(CameraAcquisitionSettings{});
    on_worker(this,[manager=manager_,resource=*resource_]{ return manager->camera_debug(resource); },
        [this,g=generation_](core::Result<std::shared_ptr<CameraDebugSession>> result){
            if (g!=generation_) { return; }
            pending_=false;
            if (const auto* e=std::get_if<core::Diagnostic>(&result)) { stop(QString::fromStdString(e->message)); return; }
            session_=std::get<std::shared_ptr<CameraDebugSession>>(std::move(result));
            deadline_=std::chrono::steady_clock::now()+settings_.timeout;
            status_->setText(settings_.mode==core::CameraMode::Hardware ? tr("等待外部触发") : tr("等待新帧"));
            timer_->start(); poll();
        });
}
void CameraDebugPanel::poll()
{
    if (!session_) { return; }
    if (!session_->same_connection()) { stop(tr("相机已离线或连接已更换，预览已停止")); return; }
    if (pending_) { return; }
    if (!active_) {
        pending_=true;
        on_worker(this,[s=session_]() -> core::Result<bool> { return s->current(); },
            [this,g=generation_](core::Result<bool> result) {
                if (g!=generation_) { return; }
                pending_=false; const auto* valid=std::get_if<bool>(&result);
                if (!valid || !*valid) { stop(tr("相机已离线，画面已清除")); }
            });
        return;
    }
    auto timeout=settings_.timeout;
    if (!continuous_) {
        timeout=std::chrono::ceil<std::chrono::milliseconds>(deadline_-std::chrono::steady_clock::now());
        if (timeout<=0ms) { stop(tr("试拍超时，未收到新帧")); return; }
    }
    struct Display { QImage image; std::uint64_t sequence{}; QString time; bool passive{}; QString statistics; };
    pending_=true;
    on_worker(this,[session=session_,mode=settings_.mode,timeout,continuous=continuous_,token=stop_.get_token()]()->core::Result<Display>{
        auto got=session->next(mode,timeout,continuous,token);
        if (auto* e=std::get_if<core::Diagnostic>(&got)) { return *e; }
        auto& delivery=std::get<CameraDebugFrame>(got);
        if (!delivery.frame) { return Display{{},0,{},delivery.passive}; }
        const auto& frame=delivery.frame->image;
        auto converted=to_display_image(frame.image);
        if (auto* e=std::get_if<core::Diagnostic>(&converted)) { return *e; }
        const auto time=frame.captured_at ? QDateTime::fromMSecsSinceEpoch(std::chrono::floor<std::chrono::milliseconds>(
            frame.captured_at->time_since_epoch()).count()).toString("yyyy-MM-dd HH:mm:ss.zzz") : QStringLiteral("无时间戳");
        const auto fps=delivery.frame->actual_fps;
        const auto loss=delivery.frame->lost_packets;
        const auto stats=tr("本次取流 %1 张 · 设备实际帧率 %2 · 丢包 %3").arg(delivery.frame->received_in_stream)
            .arg(fps ? QString::number(*fps,'f',2) : tr("不可用"),loss ? QString::number(*loss) : tr("不可用"));
        return Display{std::get<QImage>(std::move(converted)),frame.frame ? frame.frame->sequence : 0,time,delivery.passive,stats};
    },[this,g=generation_](core::Result<Display> result){
        if (g!=generation_) { return; }
        pending_=false;
        if (!session_ || !session_->same_connection()) { stop(tr("相机已离线或连接已更换，预览已停止")); return; }
        if (const auto* e=std::get_if<core::Diagnostic>(&result)) {
            if (continuous_ && e->code==core::ErrorCode::SourceTimedOut) {
                show_frame_origin(true);
                status_->setText(tr("取帧超时，等待新帧或外部触发"));
                return;
            }
            stop(QString::fromStdString(e->message)); return;
        }
        auto& d=std::get<Display>(result);
        if (d.image.isNull()) {
            show_frame_origin(true);
            status_->setText(settings_.mode==core::CameraMode::Hardware ? tr("等候生产帧 · 等待外部触发") :
                !session_->capabilities().independent_preview ? tr("设备未报告独立连续预览能力，可试拍或等候生产帧") :
                tr("等候生产路径取得新帧")); return;
        }
        original_=std::move(d.image); render_frame();
        frame_origin_ = tr("%1 · 帧 %2 · 采集时间 %3").arg(d.passive ? tr("生产帧") : tr("调试帧")).arg(d.sequence).arg(d.time);
        show_frame_origin(false);
        status_->setText(d.statistics);
        if (!continuous_) { active_=false; shot_->setEnabled(true); preview_->setEnabled(true); }
    });
}
}
