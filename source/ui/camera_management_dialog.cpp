#include "camera_management_dialog.hpp"

#include "background_result.hpp"
#include "camera_card_forms.hpp"
#include "camera_management_forms.hpp"
#include "camera_tuning.hpp"
#include "communication_workspace.hpp"
#include "control_scene.hpp"
#include "image_view.hpp"
#include "prototype_icons.hpp"
#include "run_controller.hpp"
#include "workspace_style.hpp"
#include <visionpro/infrastructure/camera_trigger_route.hpp>
#include <visionpro/infrastructure/mvs_camera.hpp>
#include <visionpro/infrastructure/solution_devices.hpp>

#include <QDialogButtonBox>
#include <QElapsedTimer>
#include <QFileDialog>
#include <QListWidget>
#include <QMenu>
#include <QPersistentModelIndex>
#include <QPointer>
#include <QScreen>
#include <QStandardItemModel>
#include <QTimer>
#include <QUndoStack>
#include <QVBoxLayout>
#include <algorithm>
#include <map>
#include <utility>

namespace visionpro::ui {
using namespace core;
using namespace infrastructure;
using namespace std::chrono_literals;

namespace {
using Session = std::shared_ptr<CameraSetupSession>;
using Batch = std::shared_ptr<CameraSetupCommit>;
using Check = Result<std::monostate>;

QString text(const std::string& s) { return QString::fromStdString(s); }

bool usable_ip(const QString& address)
{
    const auto parts = address.split('.');
    if (parts.size() != 4) return false;
    for (const auto& part : parts) {
        bool valid{};
        const auto value = part.toUInt(&valid);
        if (!valid || value > 255 || QString::number(value) != part) return false;
    }
    const auto first = parts.front().toUInt();
    return first > 0 && first < 224 && first != 127;
}

void release_session(Session session)
{
    if (session) QThreadPool::globalInstance()->start([session = std::move(session)] {
        (void)session->close();
    });
}

// A queued result may be discarded without delivery when its window is destroyed.
// Even in that case the last reference must not close a device on the GUI thread.
struct Opened {
    Session session;
    CameraReadback readback;
    QString warning;
    ~Opened() { release_session(std::move(session)); }
};

// If the window disappears during preflight, release the reservation before
// dropping its last session references. Either step may retire a camera.
struct Prepared {
    Batch batch;
    std::vector<Session> sessions;
    ~Prepared()
    {
        if (!batch || sessions.empty()) return;
        QThreadPool::globalInstance()->start([batch = std::move(batch), sessions = std::move(sessions)]() mutable {
            batch.reset();
            sessions.clear();
        });
    }
};

struct Channel {
    Session session;
    std::stop_source stop;
    std::uint64_t inventory_request{};
    std::uint64_t read_revision{};
    bool reborrow{};
    std::vector<MvsCameraInfo> inventory;
    CameraLocator locator;
    std::optional<CameraReadback> live;
    DevicePhase phase{DevicePhase::Offline};
    bool busy{}, scanning{}, checking{}, opening_ip{}, acquisition_intent{};
    QString error;
};

struct Observation {
    DeviceStatus status;
    std::optional<CameraReadback> live{};
    QString error;
};

// Reuse the current selector across refreshes. A new connection first reads
// the inventory, then resolves the saved line against that device's options.
Result<CameraControlState> read_controls(const Session& session, CameraCategory category,
    std::string line, std::stop_token stop)
{
    auto result = session->device_controls({}, {}, stop);
    auto* state = std::get_if<CameraControlState>(&result);
    if (!state) return result;
    const auto& options = category == CameraCategory::Smart ? state->outputs : state->lines;
    if (options.empty()) return result;
    if (std::ranges::find(options, line) == options.end()) line = options.front();
    auto selected = session->device_controls(line, {}, stop);
    if (auto* actual = std::get_if<CameraControlState>(&selected)) return std::move(*actual);
    // A selector may be fixed while streaming. Keep the independent light
    // readback and the available lines, without borrowing another line's values.
    return result;
}

struct PreviewFrame {
    QImage image;
    QString counters;
};

Result<PreviewFrame> preview_frame(const Session& session, CameraMode mode, std::stop_token stop)
{
    auto value = session->preview(mode, 400ms, stop);
    if (auto* d = std::get_if<Diagnostic>(&value)) return *d;
    auto& captured = std::get<CameraDebugFrame>(value);
    if (!captured.frame) return PreviewFrame{};
    const auto& frame = *captured.frame;
    auto image = to_display_image(frame.image.image);
    if (auto* d = std::get_if<Diagnostic>(&image)) return *d;
    return PreviewFrame{std::get<QImage>(std::move(image)), frame.lost_packets ?
        QString::number(*frame.lost_packets) : QStringLiteral("—")};
}

void setup_prompt(QDialog& dialog, int width, const QString& title, const QString& caption, QWidget* editor,
    const std::function<QString()>& validate = {})
{
    auto* layout = new QVBoxLayout(&dialog);
    layout->setContentsMargins(0,0,0,0);
    layout->setSpacing(0);
    add_communication_title(dialog, *layout, title);
    auto* field = new QHBoxLayout;
    field->setContentsMargins(24,24,24,24);
    field->setSpacing(20);
    field->addWidget(new QLabel(caption));
    field->addWidget(editor, 1);
    layout->addLayout(field);
    auto* error = new QLabel;
    error->hide();
    error->setProperty("commError", true);
    error->setContentsMargins(24,0,24,12);
    error->setWordWrap(true);
    error->setTextFormat(Qt::PlainText);
    layout->addWidget(error);
    auto* buttons = new QDialogButtonBox(QDialogButtonBox::Cancel | QDialogButtonBox::Ok);
    buttons->button(QDialogButtonBox::Ok)->setText(QObject::tr("确定"));
    buttons->button(QDialogButtonBox::Cancel)->setText(QObject::tr("取消"));
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    QObject::connect(buttons, &QDialogButtonBox::accepted, &dialog, [=, &dialog] {
        const auto message = validate ? validate() : QString{};
        if (message.isEmpty()) { dialog.accept(); return; }
        error->setText(message);
        error->show();
        editor->setFocus();
    });
    add_communication_footer(*layout, buttons);
    dialog.setFixedWidth(width);
    editor->setFocus();
}

QString camera_style()
{
    return QStringLiteral(R"(
        QWidget#cameraRail { background:#e6e8ea; border-right:1px solid #d4d7db; }
        QWidget#cameraRailTitle { background:#e6e8ea; border-bottom:1px solid #d4d7db; }
        QListWidget#cameraDeviceList { background:transparent; border:0; outline:none; }
        QListWidget#cameraDeviceList::item { height:38px; padding:0 11px; border-left:3px solid transparent; }
        QListWidget#cameraDeviceList::item:hover { background:#f2f3f4; }
        QListWidget#cameraDeviceList::item:selected { background:#f8ebdc; color:#313337; border-left-color:#e97b1a; }
        QLabel[cameraHeading="true"] { font-weight:600; font-size:14px; color:#282c32; }
        QTabWidget#cameraManagementTabs::pane { border:0; border-top:1px solid #d4d7db; }
        #cameraPages QTabBar::tab { background:transparent; border-bottom:2px solid transparent;
            color:#383b40; min-height:42px; padding:0 25px; }
        #cameraPages QTabBar::tab:selected { color:#d86200; border-bottom-color:#e97b1a; font-weight:600; }
        #cameraPages QTabBar::tab:hover { background:#f8ebdc; }
        #cameraPages QLineEdit, #cameraPages QComboBox, #cameraPages QDoubleSpinBox { min-height:28px; }
        #cameraPages QDoubleSpinBox QLineEdit { min-height:0; }
        QWidget#cameraFooter { background:#ebedf0; border-top:1px solid #d4d7db; }
    )");
}
} // namespace

struct CameraManagementDialog::State {
    CameraManagementDialog& window;
    ControlGraphModel& model;
    ControlScene& scene;
    RunController& controller;
    CameraTuning& tuning;
    bool editable;
    std::filesystem::path directory;
    std::uint64_t generation;
    std::shared_ptr<SolutionDevices> manager;
    CameraManagementModel draft;
    std::optional<CameraId> selected;
    std::optional<CameraBindingTarget> origin;
    std::map<CameraId, Channel> channels;
    std::uint64_t ticket{};
    std::uint64_t edit_generation{};
    bool finishing{}, closing{}, confirming_removal{};
    std::optional<ResourceId> submit_after_write;
    bool input_rejected{};
    CameraManagementForms* form{};
    QListWidget* list{};
    QToolButton* add{};
    QPushButton* confirm{};
    QLabel* error{};
    QPointer<QDialog> preview;
    std::stop_source preview_stop;
    QElapsedTimer last_preview;

    State(CameraManagementDialog& owner, ControlGraphModel& graph, ControlScene& canvas, RunController& run,
        CameraTuning& commands, bool writable, std::filesystem::path dir, std::uint64_t document_generation)
        : window(owner), model(graph), scene(canvas), controller(run), tuning(commands), editable(writable), directory(std::move(dir)),
          generation(document_generation), manager(run.device_manager()), draft(model.draft())
    {
        for (const auto& e : draft.entries()) channels[e.number].locator = e.base.setup.profile.locator;
        build();
        tuning.attach(&window);
        bind();
        rebuild({});
    }
    ~State() { cancel(); }

    CameraDraft* current() { return selected ? draft.find(*selected) : nullptr; }
    bool valid() const
    {
        return !closing && manager && generation == controller.document_generation() &&
            manager == controller.existing_device_manager();
    }
    bool pending() const
    {
        return std::ranges::any_of(channels, [](const auto& c) { return c.second.busy; }) ||
            std::ranges::any_of(draft.entries(), [&](const auto& e) { return e.id && tuning.busy(*e.id); });
    }
    void write(CameraDraft&, std::optional<CameraFeatureSetting>);
    void build();
    void bind();
    void rebuild(std::optional<CameraId> focus);
    void select(QListWidgetItem*);
    void focus(std::optional<ResourceId> id);
    void add_camera(const std::function<bool()>& still_current = {});
    void context_menu(QPoint position);
    void report(const QString& message);
    void fail(const Diagnostic& reason);
    void show_locator();
    void update_controls();
    void sync_device(const ResourceDefinition&);
    void poll();
    void scan();
    void populate_devices(const CameraDraft&, const Channel&);
    void choose(int index);
    void open_camera(CameraDraft proposed, bool borrow_only = false);
    void disconnect_camera();
    void acquire(bool on);
    void change_trigger(CameraMode mode, std::optional<std::string> line = {}, std::optional<double> delay = {});
    void device_control(std::string line, std::optional<CameraControlChange> change = {}, bool pulse = false);
    void show_preview();
    void request_frame(QDialog* target, QLabel* image, QLabel* counters, Session session, CameraMode mode);
    void stop_preview();
    void submit();
    void cancel();
};

void CameraManagementDialog::State::build()
{
    window.setObjectName("cameraManagementDialog");
    window.setAttribute(Qt::WA_DeleteOnClose);
    auto* layout = new QVBoxLayout(&window);
    layout->setSpacing(0);
    layout->setContentsMargins(0,0,0,0);
    add_communication_title(window, *layout, tr("相机管理"));
    window.findChild<QWidget*>("communicationHeader")->setFixedHeight(36);
    auto* content = new QWidget;
    content->setStyleSheet(camera_style());
    layout->addWidget(content, 1);
    auto* body = new QVBoxLayout(content);
    body->setContentsMargins(0,0,0,0);
    body->setSpacing(0);
    auto* columns = new QHBoxLayout;
    columns->setSpacing(0);
    auto* rail = new QWidget;
    rail->setObjectName("cameraRail");
    auto* left = new QVBoxLayout(rail);
    left->setContentsMargins(0,0,1,0);
    left->setSpacing(0);
    auto* header = new QWidget;
    header->setObjectName("cameraRailTitle");
    header->setFixedHeight(45);
    auto* title = new QHBoxLayout(header);
    title->setContentsMargins(14,0,12,0);
    auto* label = new QLabel(tr("设备列表"));
    label->setProperty("cameraHeading", true);
    title->addWidget(label);
    title->addStretch();
    add = new QToolButton;
    add->setObjectName("addManagedCamera");
    add->setProperty("commAdd", true);
    add->setToolTip(tr("添加相机"));
    add->setAccessibleName(add->toolTip());
    add->setIcon(prototype_icon("Plus", QColor("#41464d")));
    add->setEnabled(editable);
    title->addWidget(add);
    left->addWidget(header);
    list = new QListWidget;
    list->setObjectName("cameraDeviceList");
    list->setTextElideMode(Qt::ElideRight);
    list->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    CameraManagementForms::prepare_context_view(*list);
    left->addWidget(list, 1);
    columns->addWidget(rail, 265);
    form = new CameraManagementForms(&window);
    columns->addWidget(form, 735);
    body->addLayout(columns, 1);
    auto* footer = new QWidget;
    footer->setObjectName("cameraFooter");
    footer->setFixedHeight(41);
    auto* bottom = new QHBoxLayout(footer);
    bottom->setContentsMargins(14,5,14,5);
    error = new QLabel;
    error->setObjectName("cameraManagementError");
    error->setTextFormat(Qt::PlainText);
    error->setProperty("commError", true);
    error->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    bottom->addWidget(error, 1);
    confirm = new QPushButton(tr("确定"));
    confirm->setObjectName("cameraManagementConfirm");
    confirm->setProperty("commPrimary", true);
    confirm->setMinimumWidth(80);
    confirm->setAutoDefault(false);
    // Let submit() finish the active field. Mouse focus transfer would start
    // its asynchronous write and disable the button before clicked().
    confirm->setFocusPolicy(Qt::TabFocus);
    bottom->addWidget(confirm, 0, Qt::AlignRight);
    body->addWidget(footer);
    const auto area = window.screen()->availableGeometry().size();
    const auto width = qRound(area.width() * .94);
    window.setMinimumWidth(qMin(750, width));
    window.resize(qMin(890, width), qMin(674, area.height() - 24));
}

void CameraManagementDialog::State::bind()
{
    form->cards->changed = [this](const workflow::FrameGrabberCamera& card) {
        if (!valid() || !editable || finishing) return;
        auto* entry = draft.find(card.camera_id);
        if (!entry || !entry->card || entry->card->id != card.id) return;
        entry->card = card;
        report({});
    };
    form->cards->feedback = [this](const QString& reason) { report(reason); };
    form->validation_error = [this](const QString& reason) {
        input_rejected = true;
        report(reason);
    };
    form->write_feature = [this](CameraFeatureSetting change) {
        if (auto* entry = current(); entry && entry->id) write(*entry, std::move(change));
    };
    form->favorite_revision = [this]() -> std::optional<quint64> {
        if (!valid() || !editable || !window.isEnabled() || finishing) return {};
        return scene.revision();
    };
    form->edit_favorites = [this](std::vector<CameraFavoriteGroup> groups) {
        auto* entry = current();
        if (!entry || !entry->id || !editable || !valid() || finishing) return;
        if (entry->base.setup.profile.favorites != groups) {
            entry->base.setup.profile.favorites = std::move(groups);
            entry->edited = true;
            update_controls();
        }
    };
    connect(form->saveSet, &QPushButton::clicked, &window, [this] {
        if (auto* entry = current(); entry && entry->id) write(*entry, {});
    });
    connect(form->loadSet, &QCheckBox::clicked, &window, [this](bool value) {
        auto* entry = current();
        if (!entry || !editable || finishing || !valid()) return;
        entry->base.setup.load_user_set = value;
        entry->edited = true;
    });
    connect(&tuning, &CameraTuning::started, &window, [this](ResourceId id) {
        if (auto* entry = draft.find(id); entry && !entry->removed) ++channels.at(entry->number).read_revision;
        update_controls();
    });
    connect(&tuning, &CameraTuning::finished, &window, [this](ResourceId id, const QString& message) {
        if (!valid()) return;
        const auto& devices = model.draft().resources;
        const auto it = std::ranges::find(devices, id, &ResourceDefinition::id);
        if (it != devices.end()) sync_device(*it);
        update_controls();
        if (submit_after_write == id) {
            submit_after_write.reset();
            if (message.isEmpty() && error->text().isEmpty() && current() && current()->id == id) {
                submit();
                return;
            }
        }
        if (auto* e = current(); e && e->id == id) poll();
    });
    connect(&scene.undoStack(), &QUndoStack::indexChanged, &window, [this] {
        ++edit_generation;
        if (!valid() || finishing) return;
        for (const auto& device : model.draft().resources) sync_device(device);
    });
    connect(confirm, &QPushButton::clicked, &window, &QDialog::accept);
    connect(add, &QToolButton::clicked, &window, [this] { add_camera(); });
    connect(list, &QListWidget::currentItemChanged, &window, [this](QListWidgetItem* row) { select(row); });
    connect(list, &QListWidget::customContextMenuRequested, &window, [this](QPoint at) { context_menu(at); });
    const auto switch_method = [this] {
        auto& c = channels.at(*selected);
        c.locator.method = form->gentl->isChecked() ? CameraConnectionMethod::GenTL :
            form->method->currentIndex() == 1 ? CameraConnectionMethod::Ip : CameraConnectionMethod::Enumerate;
        c.error.clear();
        show_locator();
        scan();
    };
    connect(form->gentl, &QCheckBox::clicked, &window, switch_method);
    connect(form->method, &QComboBox::activated, &window, switch_method);
    connect(form->browse, &QToolButton::clicked, &window, [this] {
        const auto path = QFileDialog::getOpenFileName(&window, tr("选择 Cti 文件"), form->cti->text(), tr("Cti 文件 (*.cti)"));
        if (path.isEmpty()) return;
        auto& locator = channels.at(*selected).locator;
        locator.cti_path = path.toStdString();
        show_locator();
        scan();
    });
    const auto addresses = [this] {
        auto& c = channels.at(*selected);
        c.locator.local_ip = form->local->text().trimmed().toStdString();
        c.locator.camera_ip = form->remote->text().trimmed().toStdString();
        update_controls();
    };
    connect(form->local, &QLineEdit::textChanged, &window, addresses);
    connect(form->remote, &QLineEdit::textChanged, &window, addresses);
    connect(form->scan, &QToolButton::clicked, &window, [this] { scan(); });
    connect(form->devices, &QComboBox::activated, &window, [this](int index) { choose(index); });
    connect(form->connectIp, &QCheckBox::clicked, &window, [this](bool enabled) {
        auto& channel = channels.at(*selected);
        if (!enabled && channel.opening_ip) {
            channel.stop.request_stop();
            channel.stop = std::stop_source{};
            channel.opening_ip = channel.busy = false;
            channel.phase = DevicePhase::Offline;
            update_controls();
            return;
        }
        if (!enabled) { disconnect_camera(); return; }
        auto proposed = *current();
        CameraLocator locator;
        locator.method = CameraConnectionMethod::Ip;
        locator.local_ip = form->local->text().trimmed().toStdString();
        locator.camera_ip = form->remote->text().trimmed().toStdString();
        const auto& saved = proposed.base.setup.profile.locator;
        if (locator.method == saved.method && saved.camera_ip == locator.camera_ip && saved.local_ip == locator.local_ip)
            proposed.set_target(proposed.serial, saved);
        else proposed.set_target("ip:" + locator.camera_ip, locator);
        open_camera(std::move(proposed));
    });
    connect(form->reconnect, &QCheckBox::clicked, &window, [this](bool on) {
        auto& entry = *current();
        entry.connection.auto_reconnect = on;
        entry.edited = true;
        update_controls();
    });
    connect(form->reconnectSeconds, &QDoubleSpinBox::valueChanged, &window, [this] {
        auto* entry = current();
        if (!entry || !entry->id || !editable || closing || finishing) return;
        const auto timeout = std::chrono::milliseconds(qRound64(form->reconnectSeconds->value() * 1000.));
        if (entry->connection.reconnect_timeout != timeout) {
            entry->connection.reconnect_timeout = timeout;
            entry->edited = true;
        }
    });
    connect(form->category, &QComboBox::activated, &window, [this](int index) {
        auto* row = current();
        if (!row || !row->id || index < 0 || !form->category->isEnabled()) return;
        auto& profile = row->base.setup.profile;
        const auto category = static_cast<CameraCategory>(form->category->itemData(index).toInt());
        if (profile.category == category) return;
        profile.category = category;
        row->edited = true;
        auto& channel = channels.at(row->number);
        if (!channel.live) { update_controls(); return; }
        const auto& io = channel.live->io;
        const auto& options = category == CameraCategory::Smart ? io.outputs : io.lines;
        const auto preferred = profile.controls.active_line.value_or(io.line);
        device_control(std::ranges::find(options, preferred) != options.end() ? preferred :
            options.empty() ? std::string{} : options.front());
    });
    for (auto* selector : {form->ioLine, form->outputLine}) {
        connect(selector, &QComboBox::activated, &window, [this, selector](int i) {
            if (selector->isEnabled() && i >= 0) device_control(selector->itemData(i).toString().toStdString());
        });
    }
    form->write_control = [this](CameraControlChange change) {
        if (!selected) return;
        auto& c = channels.at(*selected);
        if (c.live) device_control(c.live->io.line, std::move(change));
    };
    connect(form->pulse, &QPushButton::clicked, &window, [this] {
        if (!selected || !form->pulse->isEnabled()) return;
        const auto& c = channels.at(*selected);
        if (c.live && c.live->io.can_pulse) device_control(c.live->io.line, {}, true);
    });
    connect(form->split, &QCheckBox::clicked, &window, [this](bool enabled) {
        auto* row = current();
        if (!row || !row->id || !form->split->isEnabled()) return;
        const auto& live = channels.at(row->number).live;
        if (enabled && (!live || live->capabilities.strobe_counts.empty())) { update_controls(); return; }
        row->strobe = enabled ? live->capabilities.strobe_counts.front() : 0;
        row->edited = true;
        update_controls();
    });
    connect(form->splitCount, &QSpinBox::valueChanged, &window, [this](int count) {
        auto* row = current();
        if (!row || !row->id || !row->strobe || !form->splitCount->isEnabled()) return;
        const auto& live = channels.at(row->number).live;
        if (!live || std::ranges::find(live->capabilities.strobe_counts, unsigned(count)) ==
            live->capabilities.strobe_counts.end()) { update_controls(); return; }
        row->strobe = unsigned(count);
        row->edited = true;
    });
    connect(form->acquire, &QCheckBox::clicked, &window, [this](bool on) { acquire(on); });
    connect(form->triggerMode, &QCheckBox::clicked, &window, [this](bool on) {
        if (!on) { change_trigger(CameraMode::Continuous); return; }
        auto* box = form->triggerSource;
        auto preferred = box->findData(QString::fromStdString(current()->base.trigger_line.value_or("Software")));
        auto key = box->itemData(preferred < 0 ? 0 : preferred).toString().toStdString();
        if (key == "Software") change_trigger(CameraMode::Software);
        else change_trigger(CameraMode::Hardware, key);
    });
    connect(form->triggerSource, &QComboBox::activated, &window, [this](int index) {
        if (index < 0) return;
        auto key = form->triggerSource->itemData(index).toString().toStdString();
        if (key == "Software") change_trigger(CameraMode::Software);
        else change_trigger(CameraMode::Hardware, key);
    });
    connect(form->delay, &QDoubleSpinBox::valueChanged, &window, [this](double value) {
        change_trigger(CameraMode::Hardware, form->triggerSource->currentData().toString().toStdString(), value);
    });
    connect(form->timeout, &QDoubleSpinBox::valueChanged, &window, [this](double seconds) {
        auto* row = current();
        if (!row || !row->acquisition || !form->timeout->isEnabled()) return;
        row->acquisition->timeout = std::chrono::milliseconds(qRound64(seconds * 1000.));
        row->edited = true;
    });
    for (auto* box : {form->batch, form->batchWait, form->buffer, form->connectionWait}) {
        connect(box, &QSpinBox::valueChanged, &window, [this, box](int value) {
            auto* row = current();
            if (!row || !row->id || !box->isEnabled() || !valid() || finishing) return;
            auto& settings = row->base.setup;
            if (box == form->batch) settings.batch_size = value;
            if (box == form->batchWait) settings.batch_wait = std::chrono::milliseconds(value);
            if (box == form->buffer) settings.profile.buffer_capacity = value;
            if (box == form->connectionWait) settings.profile.load_wait_ms = value;
            row->edited = true;
        });
    }
    for (auto* button : {form->preview, form->customPreview})
        connect(button, &QPushButton::clicked, &window, [this] { show_preview(); });
    auto* timer = new QTimer(&window);
    connect(timer, &QTimer::timeout, &window, [this] { poll(); });
    timer->start(800);
}

void CameraManagementDialog::State::report(const QString& message)
{
    form->show_feature_error(message);
    error->setToolTip(message);
    error->setText(error->fontMetrics().elidedText(message, Qt::ElideRight, qMax(200, window.width() - 140)));
}

void CameraManagementDialog::State::fail(const Diagnostic& reason)
{
    if (reason.location.resource) focus(reason.location.resource);
    else if (const auto card = std::ranges::find_if(draft.entries(), [](const auto& e) {
        return !e.removed && !e.id;
    }); card != draft.entries().end()) rebuild(card->number);
    if (auto* e = current(); e && e->id) {
        form->tabs->setCurrentIndex(0);
        if (form->local->isVisible()) form->local->setFocus();
        else if (form->cti->isVisible() && form->cti->text().isEmpty()) form->browse->setFocus();
        else form->devices->setFocus();
    }
    report(text(reason.message));
}

void CameraManagementDialog::State::rebuild(std::optional<CameraId> focus)
{
    const QSignalBlocker guard(list);
    list->clear();
    int index = focus ? -1 : 0;
    for (const auto& e : draft.entries()) {
        if (e.removed) continue;
        if (e.number == focus) index = list->count();
        const auto label = text(workflow::camera_display_name(e.number, e.name.toStdString()));
        auto* row = new QListWidgetItem(label, list);
        row->setSizeHint(QSize(0, qMax(38, list->fontMetrics().height() + 10)));
        if (e.id) row->setData(Qt::UserRole, text(e.id->to_string()));
        row->setData(Qt::UserRole + 1, e.number);
        row->setToolTip(label);
    }
    list->setCurrentRow(index);
    select(list->currentItem());
}

void CameraManagementDialog::State::select(QListWidgetItem* row)
{
    const auto number = row ? std::optional{row->data(Qt::UserRole + 1).toUInt()} : std::nullopt;
    if (selected != number) {
        submit_after_write.reset();
        form->discard_edit();
        stop_preview();
    }
    selected = number;
    report({});
    auto* entry = current();
    form->show_camera(entry);
    if (entry && entry->card) {
        form->cards->show_card(*entry->card, QString::fromStdU16String(directory.u16string()), editable && valid());
    }
    if (entry && entry->id) {
        show_locator();
        poll();
    }
    update_controls();
}

void CameraManagementDialog::State::focus(std::optional<ResourceId> id)
{
    if (!id || finishing || closing) return;
    for (int i = 0; i < list->count(); ++i) {
        if (list->item(i)->data(Qt::UserRole).toString() != text(id->to_string())) continue;
        list->setCurrentRow(i);
        list->scrollToItem(list->item(i));
        return;
    }
    // A stale caller must not bind the currently selected, unrelated item.
    list->setCurrentRow(-1);
    report(tr("目标相机已移除，请重新选择。"));
}

void CameraManagementDialog::State::add_camera(const std::function<bool()>& still_current)
{
    if (!valid() || !add->isEnabled() || (still_current && !still_current())) return;
    const auto revision = scene.revision();
    // Replacing the document can destroy the management window during exec().
    QPointer<QDialog> prompt = new QDialog(&window);
    prompt->setObjectName("cameraTypeDialog");
    auto* type = new QComboBox;
    type->setObjectName("cameraType");
    for (auto kind : {CameraKind::Hkr, CameraKind::Global, CameraKind::Dalsa, CameraKind::Matrox})
        type->addItem(camera_kind_name(kind), static_cast<int>(kind));
    type->setCurrentIndex(1);
    setup_prompt(*prompt, 392, tr("选择相机类型"), tr("相机类型"), type);
    const auto accepted = prompt->exec() == QDialog::Accepted;
    if (!prompt) return;
    const auto kind = static_cast<CameraKind>(type->currentData().toInt());
    delete prompt.data();
    if (!accepted || !valid() || !add->isEnabled() || revision != scene.revision()
        || (still_current && !still_current())) return;
    auto value = draft.add(kind, model.draft());
    if (auto* d = std::get_if<Diagnostic>(&value)) { fail(*d); return; }
    const auto number = std::get<CameraId>(value);
    channels.try_emplace(number);
    rebuild(number);
    if (current()->id) scan();
}

void CameraManagementDialog::State::context_menu(QPoint position)
{
    const QPersistentModelIndex index(list->indexAt(position));
    if (!index.isValid() || !valid() || finishing) return;
    const auto number = index.data(Qt::UserRole + 1).toUInt();
    if (!draft.find(number)) return;
    const QPointer<CameraManagementDialog> owner = &window;
    const auto can_edit = [this, owner, index, number, revision = scene.revision(), selection = selected] {
        if (!owner || !owner->isEnabled() || !owner->isVisible() || !valid() || finishing || !editable ||
            revision != scene.revision() || selection != selected || !index.isValid() ||
            index.data(Qt::UserRole + 1).toUInt() != number) return false;
        const auto* entry = draft.find(number);
        const auto channel = channels.find(number);
        return entry && channel != channels.end() && !channel->second.busy && !channel->second.reborrow &&
            (!entry->id || !tuning.busy(*entry->id));
    };
    const auto in_use = [this, number] {
        const auto& original = draft.find(number)->original;
        return original && manager->camera_capabilities(*original).value_or(CameraCapabilities{}).stream_use
            == CameraStreamUse::Production;
    };
    const QPointer<QMenu> menu = new QMenu(&window);
    menu->setObjectName("cameraDeviceMenu");
    style_context_menu(*menu);
    auto* rename = menu->addAction(tr("重命名"));
    rename->setObjectName("renameCameraHere");
    auto* remove = menu->addAction(tr("删除"));
    remove->setObjectName("removeCameraHere");
    const auto blocked = tr("请先停止使用该相机的流程，再删除相机。");
    const bool occupied = in_use();
    rename->setEnabled(can_edit());
    remove->setEnabled(can_edit() && !occupied);
    if (occupied) {
        menu->setToolTipsVisible(true);
        remove->setToolTip(blocked);
    }
    const auto* action = menu->exec(list->viewport()->mapToGlobal(position));
    const bool renaming = menu && action == rename && rename->isEnabled();
    const bool removing = menu && action == remove && remove->isEnabled();
    delete menu.data();
    if ((!renaming && !removing) || !can_edit()) return;
    if (renaming) {
        const QPointer<QDialog> prompt = new QDialog(&window);
        prompt->setObjectName("cameraRenameDialog");
        auto* input = new QLineEdit(draft.find(number)->name);
        input->setObjectName("cameraDeviceName");
        input->selectAll();
        setup_prompt(*prompt, 360, tr("重命名"), tr("相机名称"), input, [this, number, input, can_edit] {
            if (!can_edit()) return tr("相机或方案已变化，请重新选择。");
            return draft.check_name(number, input->text());
        });
        const bool accepted = prompt->exec() == QDialog::Accepted;
        if (!prompt) return;
        const auto name = input->text().trimmed();
        delete prompt.data();
        if (accepted && can_edit() && draft.rename(number, name).isEmpty()) {
            // A display name change must not reselect the device or refresh its settings.
            auto* row = list->item(index.row());
            const auto label = text(workflow::camera_display_name(number, name.toStdString()));
            row->setText(label);
            row->setToolTip(label);
        }
    } else {
        if (in_use()) { report(blocked); return; }
        const bool removing_current_card = draft.find(number)->card && selected == number;
        // A reference remap is staged until the confirmation and its target are both current.
        auto proposed = draft;
        confirming_removal = true;
        const bool erased = proposed.erase(&window, number, model.draft());
        if (!owner) return;
        confirming_removal = false;
        if (!erased || !can_edit()) return;
        if (in_use()) { report(blocked); return; }
        draft = std::move(proposed);
        if (selected == number) stop_preview();
        auto& c = channels.at(number);
        c.stop.request_stop();
        release_session(std::move(c.session));
        channels.erase(number);
        if (removing_current_card) {
            // Do not implicitly start polling a global camera when a card is removed.
            const auto other = std::ranges::find_if(draft.entries(), [](const auto& e) {
                return !e.removed && e.card.has_value();
            });
            rebuild(other != draft.entries().end() ? other->number : number);
            return;
        }
        rebuild(selected == number ? std::nullopt : selected);
    }
}

void CameraManagementDialog::State::show_locator()
{
    const auto& e = *current();
    const auto& locator = channels.at(e.number).locator;
    form->gentl->setChecked(locator.method == CameraConnectionMethod::GenTL);
    form->method->setCurrentIndex(locator.method == CameraConnectionMethod::Ip ? 1 : 0);
    form->cti->setText(text(locator.cti_path));
    form->cti->setToolTip(form->cti->text());
    const QSignalBlocker local(form->local), remote(form->remote);
    form->local->setText(text(locator.local_ip));
    form->remote->setText(text(locator.camera_ip));
    form->show_method(locator.method, e.simulated);
}

void CameraManagementDialog::State::sync_device(const ResourceDefinition& device)
{
    auto* entry = draft.find(device.id);
    if (!entry || !entry->original || entry->original->location == device.location) return;
    draft.sync_unchanged(device);
    if (entry->original->location != device.location) return;
    // The compact form advanced the software baseline while another camera
    // was selected. Renew just this borrow before editing the row again.
    auto& c = channels.at(entry->number);
    if (c.session && !c.session->temporary()) {
        c.reborrow = true;
        ++c.read_revision;
        if (selected == entry->number) poll();
    }
}

void CameraManagementDialog::State::update_controls()
{
    if (closing) return;
    list->setEnabled(!finishing);
    add->setEnabled(editable && !finishing && valid());
    confirm->setEnabled(!finishing && !pending());
    form->cards->setEnabled(!finishing);
    const auto* entry = current();
    if (!entry || !entry->id) return;
    auto& c = channels.at(entry->number);
    const bool online = c.session && c.live;
    const bool production = online && c.live->capabilities.stream_use == CameraStreamUse::Production;
    const bool working = finishing || c.busy || c.reborrow || tuning.busy(*entry->id);
    const bool can_edit = editable && valid() && !entry->invalid && !working;
    const bool movable = can_edit && !production;
    const bool normal = movable && !entry->simulated;
    const bool same_method = c.locator.method == entry->base.setup.profile.locator.method;
    const bool active = same_method && (online || c.phase == DevicePhase::Reconnecting || c.phase == DevicePhase::Connecting);
    const bool locked = c.opening_ip || (active && c.locator.method == CameraConnectionMethod::Ip);
    const bool valid_ips = usable_ip(form->local->text()) && usable_ip(form->remote->text()) &&
        form->local->text() != form->remote->text();
    form->gentl->setEnabled(normal && !locked);
    form->method->setEnabled(normal && !locked);
    form->browse->setEnabled(normal);
    form->scan->setEnabled(normal && !c.scanning &&
        (c.locator.method != CameraConnectionMethod::GenTL || !c.locator.cti_path.empty()));
    form->local->setEnabled(normal && !locked);
    form->remote->setEnabled(normal && !locked);
    form->connectIp->setChecked(locked);
    form->connectIp->setEnabled(c.opening_ip || (normal && (locked || valid_ips)));
    form->connectIp->setToolTip(valid_ips ? QString{} : tr("请填写两个不同的有效 IPv4 地址。"));
    populate_devices(*entry, c);
    form->devices->setEnabled(movable && form->devices->count() > 1);
    form->reconnect->setEnabled(can_edit);
    form->reconnectSeconds->setEnabled(can_edit && entry->connection.auto_reconnect);
    form->show_readback(*entry, online ? &*c.live : nullptr, editable && valid() && !entry->invalid, working);
    const bool monitor = entry->base.setup.profile.locator.role == CameraAccessRole::MulticastMonitor;
    form->loadSet->setEnabled(movable && !monitor && (!online || c.live->capabilities.user_set_load));
    form->saveSet->setEnabled(movable && online && !monitor && c.live->capabilities.user_set_save &&
        c.live->capabilities.stream_use == CameraStreamUse::Idle && !c.live->acquiring && !preview);
    const bool retrying = c.phase == DevicePhase::Reconnecting && c.acquisition_intent;
    form->acquire->setEnabled(can_edit && !preview && (retrying || (online && !monitor &&
        (!production || (controller.is_camera_receiver_for(*entry->id) && c.live->acquiring)))));
    if (retrying) {
        form->acquire->setTristate(true);
        form->acquire->setCheckState(Qt::PartiallyChecked);
    } else form->acquire->setTristate(false);
    const bool can_preview = !working && online && c.live->capabilities.multicast &&
        (production || c.live->capabilities.independent_preview);
    form->preview->setEnabled(can_preview);
    form->customPreview->setEnabled(can_preview);
    const auto message = entry->invalid ? text(entry->invalid->message) : c.error;
    form->connectionError->setText(message);
    form->connectionError->setVisible(!message.isEmpty());
}

void CameraManagementDialog::State::poll()
{
    auto* entry = current();
    if (!valid() || !window.isEnabled() || finishing || !entry || !entry->id || entry->invalid) return;
    auto& c = channels.at(entry->number);
    if (c.busy || c.checking || tuning.busy(*entry->id) || (!c.session && !entry->original)) return;
    if (c.reborrow) { open_camera(*entry, true); return; }
    auto r = entry->definition();
    // A borrowed handle still belongs to the committed definition. A draft
    // line edit or split count can differ from the published capture recipe.
    if (c.session && !c.session->temporary() && entry->original) r = *entry->original;
    if (!std::holds_alternative<ResourceDefinition>(r)) return;
    c.checking = true;
    const auto number = entry->number;
    const auto token = c.stop.get_token();
    const auto& profile = entry->base.setup.profile;
    on_worker(&window, [service = manager, def = std::get<ResourceDefinition>(std::move(r)), token,
                        category = profile.category, preferred = profile.controls.active_line.value_or(""),
                        line = c.live ? c.live->io.line : std::string{}, session = c.session]() -> Result<Observation> {
        Observation snapshot{session && session->temporary() ?
            DeviceStatus{DevicePhase::Connected} : service->status(def)};
        if (session && snapshot.status.phase == DevicePhase::Connected) {
            auto features = session->refresh_features();
            if (!session->same_connection()) snapshot.status.phase = DevicePhase::Offline;
            else if (auto* caps = std::get_if<CameraCapabilities>(&features)) {
                snapshot.live = CameraReadback{std::move(*caps), session->acquiring()};
                const auto use = snapshot.live->capabilities.stream_use;
                if (use != CameraStreamUse::Production && use != CameraStreamUse::Preview) {
                    auto io = line.empty() ? read_controls(session, category, preferred, token)
                                           : session->device_controls(line, {}, token);
                    if (auto* data = std::get_if<CameraControlState>(&io)) snapshot.live->io = std::move(*data);
                    else snapshot.error = text(std::get<Diagnostic>(io).message);
                }
            } else snapshot.error = text(std::get<Diagnostic>(features).message);
        }
        return snapshot;
    }, [this, number, token, revision = c.read_revision](Result<Observation> outcome) {
        if (!valid() || token.stop_requested()) return;
        auto& channel = channels.at(number);
        channel.checking = false;
        const auto* snapshot = std::get_if<Observation>(&outcome);
        if (!snapshot || selected != number || finishing || channel.busy || channel.read_revision != revision) return;
        const auto& state = snapshot->status;
        const auto previous = channel.phase;
        channel.phase = state.phase;
        channel.acquisition_intent = state.acquisition_enabled;
        if (channel.phase == DevicePhase::Connected && !channel.session) {
            open_camera(*current(), true);
        } else if (channel.phase != DevicePhase::Connected && channel.session) {
            stop_preview();
            release_session(std::move(channel.session));
            channel.live.reset();
            channel.error = state.error ? text(state.error->message) : tr("连接已失效。");
            update_controls();
        } else if (snapshot->live || !snapshot->error.isEmpty()) {
            channel.live = std::move(snapshot->live);
            channel.error = snapshot->error;
            update_controls();
        } else if (previous != channel.phase || channel.phase == DevicePhase::Reconnecting) {
            if (state.error) channel.error = text(state.error->message);
            update_controls();
        }
    });
}

void CameraManagementDialog::State::scan()
{
    const auto& e = *current();
    auto& c = channels.at(e.number);
    c.inventory.clear();
    c.error.clear();
    const auto request = c.inventory_request = ++ticket;
    const auto type = c.locator.method;
    c.scanning = !e.simulated && (type == CameraConnectionMethod::Enumerate ||
        (type == CameraConnectionMethod::GenTL && !c.locator.cti_path.empty()));
    update_controls();
    if (!c.scanning) return;
    on_worker(&window, [type, file = c.locator.cti_path, base = directory] {
        return type == CameraConnectionMethod::GenTL ? query_gentl_cameras(file, base) : query_mvs_cameras();
    }, [this, number = e.number, request, type](Result<MvsCameraInventory> result) {
        if (!valid() || !channels.contains(number)) return;
        auto& target = channels.at(number);
        if (request != target.inventory_request) return;
        target.scanning = false;
        if (auto* failure = std::get_if<Diagnostic>(&result)) target.error = text(failure->message);
        else {
            auto& inventory = std::get<MvsCameraInventory>(result);
            for (auto& device : inventory.devices) {
                if (type == CameraConnectionMethod::Enumerate && device.same_subnet == false) continue;
                target.inventory.push_back(std::move(device));
            }
            if (target.inventory.empty()) target.error =
                type == CameraConnectionMethod::GenTL && inventory.interfaces.empty() ?
                    tr("未找到 GenTL 接口。") : tr("未发现相机。");
        }
        if (selected == number) update_controls();
    });
}

void CameraManagementDialog::State::populate_devices(const CameraDraft& entry, const Channel& c)
{
    auto* box = form->devices;
    if (box->view()->isVisible()) return;
    const QSignalBlocker guard(box);
    box->clear();
    box->addItem(QString{});
    box->setItemData(0, tr("断开相机"), Qt::ToolTipRole);
    const auto& saved = entry.base.setup.profile.locator;
    const auto gentl = c.locator.method == CameraConnectionMethod::GenTL;
    const auto matches = saved.method == c.locator.method && (!gentl || saved.cti_path == c.locator.cti_path);
    int active = -1;
    for (const auto& device : c.inventory) {
        const bool current_target = matches && (gentl ?
            saved.interface_id == device.interface_id && saved.device_id == device.device_id :
            entry.serial == device.serial);
        const bool owned = current_target && c.session;
        const auto& key = device.serial.empty() ? device.device_id : device.serial;
        QString label = (text(device.model) + "  " + text(key)).trimmed();
        if (!device.camera_ip.empty()) label += "  " + text(device.camera_ip);
        if (gentl) label += "  " + text(device.interface_id);
        const bool unavailable = !owned && (device.accessible == false || key.empty());
        if (unavailable) label += tr("（不可用）");
        if (current_target) active = box->count();
        box->addItem(label);
        if (unavailable) {
            auto* items = qobject_cast<QStandardItemModel*>(box->model());
            if (items) items->item(box->count() - 1)->setEnabled(false);
        }
    }
    if (matches && active < 0 && !entry.serial.empty()) {
        active = box->count();
        box->addItem(text(entry.serial));
    }
    if (active > 0 && (c.session || c.phase == DevicePhase::Reconnecting || c.phase == DevicePhase::Connecting))
        box->setCurrentIndex(active);
    else box->setCurrentIndex(0);
    box->setToolTip(box->currentText());
}

void CameraManagementDialog::State::choose(int index)
{
    if (index < 0) return;
    if (!index) { disconnect_camera(); return; }
    auto proposed = *current();
    const auto& c = channels.at(*selected);
    auto locator = proposed.base.setup.profile.locator;
    auto serial = proposed.serial;
    if (static_cast<std::size_t>(index) <= c.inventory.size()) {
        const auto& item = c.inventory[index - 1];
        CameraLocator next;
        next.method = c.locator.method;
        if (next.method == CameraConnectionMethod::GenTL) {
            next.cti_path = c.locator.cti_path;
            next.interface_id = item.interface_id;
            next.device_id = item.device_id;
        }
        if (next.method != locator.method || next.cti_path != locator.cti_path ||
            next.device_id != locator.device_id || next.interface_id != locator.interface_id ||
            (next.method == CameraConnectionMethod::Enumerate && item.serial != serial)) {
            serial = item.serial.empty() ? "gentl:" + next.interface_id + "/" + next.device_id : item.serial;
            locator = std::move(next);
        }
    }
    proposed.set_target(std::move(serial), std::move(locator));
    open_camera(std::move(proposed));
}

void CameraManagementDialog::State::open_camera(CameraDraft proposed, bool borrow_only)
{
    auto& c = channels.at(proposed.number);
    if (finishing || !valid() || c.busy) return;
    if (!c.reborrow && c.session && proposed.serial == current()->serial &&
        proposed.base.setup.profile.locator == current()->base.setup.profile.locator) {
        update_controls();
        return;
    }
    auto definition = proposed.definition();
    if (auto* d = std::get_if<Diagnostic>(&definition)) { fail(*d); update_controls(); return; }
    stop_preview();
    c.stop.request_stop();
    c.stop = std::stop_source{};
    c.checking = false;
    c.busy = true;
    c.reborrow = false;
    c.opening_ip = !borrow_only && proposed.base.setup.profile.locator.method == CameraConnectionMethod::Ip;
    c.phase = DevicePhase::Connecting;
    c.live.reset();
    c.error.clear();
    auto previous = std::move(c.session);
    const auto token = c.stop.get_token();
    const auto category = proposed.base.setup.profile.category;
    const auto preferred = proposed.base.setup.profile.controls.active_line.value_or("");
    update_controls();
    on_worker(&window, [service = manager, base = directory, current_generation = generation, token, borrow_only,
        category, preferred,
        old = std::move(previous), target = std::get<ResourceDefinition>(std::move(definition))]() -> Result<std::shared_ptr<Opened>> {
        if (old) {
            auto closed = old->close();
            if (auto* failure = std::get_if<Diagnostic>(&closed)) return *failure;
        }
        auto result = service->begin_camera_setup(target, base, current_generation, token, borrow_only);
        if (auto* failure = std::get_if<Diagnostic>(&result)) return *failure;
        auto opened = std::make_shared<Opened>();
        opened->session = std::get<Session>(std::move(result));
        auto& session = *opened->session;
        if (!borrow_only && session.temporary() && !token.stop_requested()) {
            auto started = session.set_acquisition(true);
            if (auto* d = std::get_if<Diagnostic>(&started)) opened->warning = text(d->message);
        }
        opened->readback.acquiring = session.acquiring();
        auto caps = session.refresh_features();
        if (auto* values = std::get_if<CameraCapabilities>(&caps)) opened->readback.capabilities = std::move(*values);
        else opened->warning = text(std::get<Diagnostic>(caps).message);
        if (opened->readback.capabilities.stream_use != CameraStreamUse::Production) {
            auto io = read_controls(opened->session, category, preferred, token);
            if (auto* data = std::get_if<CameraControlState>(&io)) opened->readback.io = std::move(*data);
            else if (opened->warning.isEmpty()) opened->warning = text(std::get<Diagnostic>(io).message);
        }
        if (token.stop_requested() || !session.same_connection())
            return Diagnostic{ErrorCode::SourceCancelled, Severity::Error, {}, "相机连接已失效。"};
        return opened;
    }, [this, token, borrow_only, proposed = std::move(proposed)](Result<std::shared_ptr<Opened>> result) {
        if (token.stop_requested() || !valid()) return;
        auto& channel = channels.at(proposed.number);
        channel.opening_ip = channel.busy = false;
        if (auto* failure = std::get_if<Diagnostic>(&result)) {
            channel.phase = DevicePhase::Offline;
            channel.error = text(failure->message);
        } else {
            auto& opened = *std::get<std::shared_ptr<Opened>>(result);
            auto& entry = *draft.find(proposed.number);
            if (!borrow_only) {
                const auto name = entry.name;
                entry = proposed;
                entry.name = name;
            }
            channel.session = std::move(opened.session);
            channel.phase = DevicePhase::Connected;
            channel.live = std::move(opened.readback);
            channel.error = std::move(opened.warning);
        }
        update_controls();
    });
}

void CameraManagementDialog::State::disconnect_camera()
{
    auto& e = *current();
    auto& c = channels.at(e.number);
    if (!c.session && c.phase != DevicePhase::Reconnecting && c.phase != DevicePhase::Connecting) return;
    auto definition = e.definition();
    if (auto* d = std::get_if<Diagnostic>(&definition)) { fail(*d); return; }
    stop_preview();
    c.stop.request_stop();
    c.stop = std::stop_source{};
    c.checking = false;
    c.busy = true;
    auto session = std::move(c.session);
    update_controls();
    on_worker(&window, [service = manager, session = std::move(session),
        target = std::get<ResourceDefinition>(std::move(definition))]() -> Check {
        if (session) {
            auto closed = session->close();
            if (session->temporary() || std::holds_alternative<Diagnostic>(closed)) return closed;
        }
        return service->disconnect(target, nullptr, true);
    }, [this, number = e.number, token = c.stop.get_token()](Check result) {
        if (!valid() || token.stop_requested()) return;
        auto& channel = channels.at(number);
        channel.busy = false;
        channel.live.reset();
        if (auto* d = std::get_if<Diagnostic>(&result)) {
            channel.error = text(d->message);
            channel.phase = DevicePhase::Offline;
        } else {
            auto& entry = *draft.find(number);
            entry.connection.enabled = false;
            entry.edited = true;
            channel.phase = DevicePhase::Disabled;
            channel.error.clear();
        }
        update_controls();
    });
}

void CameraManagementDialog::State::write(CameraDraft& entry, std::optional<CameraFeatureSetting> change)
{
    if (!editable || !valid() || !window.isEnabled() || finishing || !entry.id || entry.removed) return;
    auto& channel = channels.at(entry.number);
    if (!channel.session || channel.busy || tuning.busy(*entry.id) || !channel.live) return;
    if (change) {
        auto checked = validate_camera_feature(channel.live->capabilities, *change);
        if (auto* issue = std::get_if<Diagnostic>(&checked)) {
            input_rejected = true;
            if (selected == entry.number) { report(text(issue->message)); update_controls(); }
            return;
        }
    } else if (!form->saveSet->isEnabled()) return;
    const auto number = entry.number;
    channel.busy = true;
    if (selected == number) report({});
    tuning.submit(*entry.id, channel.session, change, channel.stop.get_token(),
        [this, number, change](const CameraCapabilities* caps, const QString& reason) {
        if (!valid()) return;
        auto* row = draft.find(number);
        if (!row) return;
        auto& c = channels.at(number);
        c.busy = false;
        QString message = reason;
        if (caps && c.live) {
            c.live->capabilities = *caps;
            if (change && message.isEmpty()) {
                auto updated = merge_camera_feature(row->base, *change, *caps);
                if (auto* d = std::get_if<Diagnostic>(&updated)) message = text(d->message);
                else row->edited = true;
            }
        } else c.live.reset();
        if (selected == number) report(message);
        else c.error = message;
    });
}

bool CameraManagementDialog::write_from_results(const ResourceDefinition& device, const CameraFeatureSetting& change)
{
    auto* row = state_->draft.find(device.id);
    if (!row) return false;
    if (state_->closing || state_->finishing || row->removed || !row->original) return true;
    if (state_->selected != row->number && !row->edited && row->name.toStdString() == row->original->name) return false;
    // A replacement still held by the dialog is never a result-pane target.
    auto& channel = state_->channels.at(row->number);
    if (row->original->location != device.location || !channel.session || channel.session->temporary() ||
        channel.busy || channel.reborrow || !channel.live || !state_->valid() || !state_->editable) {
        emit state_->tuning.finished(device.id, tr("请先确认相机连接或等待参数刷新。"));
        return true;
    }
    auto checked = validate_camera_feature(channel.live->capabilities, change);
    if (const auto* issue = std::get_if<Diagnostic>(&checked)) {
        emit state_->tuning.finished(device.id, text(issue->message));
        return true;
    }
    state_->write(*row, change);
    return true;
}

void CameraManagementDialog::State::change_trigger(CameraMode mode, std::optional<std::string> line,
    std::optional<double> delay)
{
    auto* row = current();
    if (!row || !row->id || !editable || !valid() || finishing) return;
    auto& channel = channels.at(row->number);
    if (!channel.live || !channel.session || channel.busy || tuning.busy(*row->id)) return;
    const auto& caps = channel.live->capabilities;
    if (!caps.trigger_writable || channel.live->acquiring || caps.stream_use != CameraStreamUse::Idle) {
        report(tr("请先停止采集和预览。"));
        update_controls();
        return;
    }
    auto request = row->acquisition.value_or(CameraAcquisitionSettings{});
    request.mode = mode;
    if (mode == CameraMode::Hardware && !delay) delay = row->base.setup.trigger_delay_us;
    channel.busy = true;
    ++channel.read_revision;
    report({});
    update_controls();
    const auto token = channel.stop.get_token();
    on_worker(&window, [session = channel.session, request, line, delay, token] {
        return session->set_trigger(request, line, delay, token);
    }, [this, number = row->number, request, delay, token](Result<CameraCapabilities> result) {
        if (!valid() || token.stop_requested()) return;
        auto& c = channels.at(number);
        c.busy = false;
        auto* entry = draft.find(number);
        if (!entry || !c.live) return;
        if (auto* failure = std::get_if<Diagnostic>(&result)) {
            c.error = text(failure->message);
            if (selected == number) report(c.error);
        } else {
            c.error.clear();
            c.live->capabilities = std::get<CameraCapabilities>(std::move(result));
            entry->acquisition = request;
            if (request.mode == CameraMode::Hardware) {
                entry->base.trigger_line = c.live->capabilities.trigger_source;
                if (delay) entry->base.setup.trigger_delay_us = c.live->capabilities.trigger_delay_us;
            }
            entry->edited = true;
        }
        update_controls();
        if (selected == number) poll();
    });
}

void CameraManagementDialog::State::device_control(std::string line,
    std::optional<CameraControlChange> change, bool pulse)
{
    auto* entry = current();
    if (!entry || !entry->id || !valid() || finishing || ((change || pulse) && !editable)) return;
    auto& c = channels.at(entry->number);
    if (!c.session || !c.live || c.busy || tuning.busy(*entry->id) || !c.session->same_connection()) {
        update_controls();
        return;
    }
    if (change || pulse) {
        if (c.live->io.line != line) { update_controls(); return; }
        if (pulse && (line.empty() || !c.live->io.can_pulse || change)) return;
    }
    const auto revision = ++c.read_revision;
    const auto token = c.stop.get_token();
    c.busy = true;
    report({});
    update_controls();
    struct Outcome {
        CameraControlState actual;
        std::optional<CameraCapabilities> capabilities;
    };
    on_worker(&window, [session = c.session, line, change, pulse, token]() -> Result<Outcome> {
        if (pulse) {
            auto sent = session->pulse_output(line, token);
            if (auto* d = std::get_if<Diagnostic>(&sent)) return *d;
            return Outcome{};
        }
        const bool light = change && change->field >= CameraControlField::LightEnabled;
        auto io = session->device_controls(light ? std::string_view{} : std::string_view(line), change, token);
        if (auto* d = std::get_if<Diagnostic>(&io)) return *d;
        Outcome result{std::get<CameraControlState>(std::move(io)), {}};
        if (change && (change->field == CameraControlField::Mode || change->field == CameraControlField::Source)) {
            auto refreshed = session->refresh_features();
            if (auto* caps = std::get_if<CameraCapabilities>(&refreshed)) result.capabilities = std::move(*caps);
        }
        return result;
    }, [this, number = entry->number, id = *entry->id, token, revision, line, change, pulse](Result<Outcome> result) {
        if (token.stop_requested() || !valid()) return;
        auto& channel = channels.at(number);
        if (channel.read_revision != revision) return;
        channel.busy = false;
        auto* row = draft.find(number);
        if (!row || row->id != id || row->removed) return;
        auto& live = channel.live;
        if (!channel.session || !channel.session->same_connection() || !live) {
            live.reset();
            channel.error = pulse ? tr("相机连接失效，电平触发结果未知，未重试。") : tr("相机连接已失效。");
        } else if (const auto* failure = std::get_if<Diagnostic>(&result)) {
            channel.error = text(failure->message);
        } else {
            channel.error.clear();
            auto& outcome = std::get<Outcome>(result);
            if (!pulse) {
                auto& state = outcome.actual;
                const bool light = change && change->field >= CameraControlField::LightEnabled;
                if ((!light && state.line != line) || (change && live->io.line != line)) {
                    channel.error = tr("设备线路已变化，请重新读取。");
                } else {
                    if (change) {
                        auto merged = merge_camera_control(row->base.setup.profile.controls, *change, state);
                        if (auto* d = std::get_if<Diagnostic>(&merged)) channel.error = text(d->message);
                        else row->edited = true;
                    }
                    if (light) {
                        live->io.light_enabled = std::move(state.light_enabled);
                        live->io.light_mode = std::move(state.light_mode);
                        live->io.delay_us = std::move(state.delay_us);
                        live->io.duration_us = std::move(state.duration_us);
                        live->io.advance_us = std::move(state.advance_us);
                    } else live->io = std::move(state);
                    if (outcome.capabilities) live->capabilities = std::move(*outcome.capabilities);
                }
            }
        }
        if (selected == number) report(channel.error);
        update_controls();
        if (selected == number && !channel.error.isEmpty()) poll();
    });
}

void CameraManagementDialog::State::acquire(bool on)
{
    auto& c = channels.at(*selected);
    if (c.busy || !valid() || !current() || !current()->id) return;
    if (c.phase == DevicePhase::Reconnecting && c.acquisition_intent) on = false;
    if (on && (!c.session || !c.live)) return;
    auto target = current()->definition();
    if (auto* d = std::get_if<Diagnostic>(&target)) { fail(*d); return; }
    c.busy = true;
    ++c.read_revision;
    update_controls();
    on_worker(&window, [session = c.session, on, owner = manager,
                        target = std::get<ResourceDefinition>(std::move(target))]() -> Result<bool> {
        auto result = on ? session->set_acquisition(true) : owner->stop_camera_acquisition(target);
        if (auto* d = std::get_if<Diagnostic>(&result)) return *d;
        return on && session->acquiring();
    }, [this, number = *selected, token = c.stop.get_token()](Result<bool> result) {
        if (token.stop_requested() || !valid()) return;
        auto& channel = channels.at(number);
        channel.busy = false;
        if (auto* d = std::get_if<Diagnostic>(&result)) {
            channel.error = text(d->message);
            if (selected == number) report(channel.error);
        }
        else {
            channel.acquisition_intent = std::get<bool>(result);
            if (channel.live) channel.live->acquiring = channel.acquisition_intent;
            if (selected == number) report({});
        }
        update_controls();
        poll();
    });
}

void CameraManagementDialog::State::show_preview()
{
    if (preview) { preview->raise(); preview->activateWindow(); return; }
    auto& c = channels.at(*selected);
    if (!c.session || !valid()) return;
    auto* dialog = new QDialog(&window);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->setObjectName("cameraPreviewDialog");
    auto* root = new QVBoxLayout(dialog);
    root->setContentsMargins(0,0,0,0);
    root->setSpacing(0);
    add_communication_title(*dialog, *root, tr("相机预览 · %1").arg(current()->name));
    auto* image = new QLabel(tr("等待图像…"));
    image->setObjectName("cameraPreviewImage");
    image->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Ignored);
    image->setTextFormat(Qt::PlainText);
    image->setWordWrap(true);
    image->setStyleSheet("background:#1c1d1f;color:#ddd");
    image->setAlignment(Qt::AlignCenter);
    root->addWidget(image, 1);
    auto* counts = new QLabel(tr("丢包数  —      图像数  —"));
    counts->setObjectName("cameraPreviewCounts");
    counts->setContentsMargins(12,7,12,7);
    counts->setTextFormat(Qt::PlainText);
    root->addWidget(counts);
    const auto size = window.screen()->availableGeometry().size();
    dialog->resize(qMin(size.width() - 24, 730), qMin(size.height() - 24, 485));
    preview = dialog;
    last_preview.invalidate();
    preview_stop = std::stop_source{};
    connect(dialog, &QDialog::finished, &window, [this, session = c.session] {
        preview_stop.request_stop();
        preview.clear();
        if (closing || finishing) return; // Session close and batch prepare stop the preview themselves.
        on_worker(&window, [session] { return session->stop_preview(); }, [this](Check result) {
            if (!valid()) return;
            if (auto* d = std::get_if<Diagnostic>(&result)) report(text(d->message));
        });
    });
    dialog->show();
    update_controls();
    request_frame(dialog, image, counts, c.session, current()->acquisition.value_or(CameraAcquisitionSettings{}).mode);
}

void CameraManagementDialog::State::request_frame(QDialog* target, QLabel* image, QLabel* counters, Session session, CameraMode mode)
{
    const auto token = preview_stop.get_token();
    on_worker(target, [session, mode, token] { return preview_frame(session, mode, token); },
        [this, target, image, counters, session, mode, token](Result<PreviewFrame> result) {
        if (token.stop_requested() || !valid() || target != preview) return;
        if (auto* d = std::get_if<Diagnostic>(&result)) {
            image->setText(text(d->message));
            if (d->code != ErrorCode::SourceTimedOut) return;
        } else {
            const auto& frame = std::get<PreviewFrame>(result);
            if (frame.image.isNull()) {
                // Production publishes only on a new camera frame. An empty
                // poll between frames must not make a slow stream flicker.
                if (!last_preview.isValid() || last_preview.hasExpired(400)) image->setText(tr("等待图像…"));
            } else {
                last_preview.start();
                image->setPixmap(QPixmap::fromImage(frame.image).scaled(image->size(), Qt::KeepAspectRatio, Qt::SmoothTransformation));
                const auto count = counters->property("received").toULongLong() + 1;
                counters->setProperty("received", count);
                counters->setText(tr("丢包数  %1      图像数  %2").arg(frame.counters).arg(count));
            }
        }
        QTimer::singleShot(33, target, [this, target, image, counters, session, mode, token] {
            if (token.stop_requested() || !valid() || target != preview) return;
            request_frame(target, image, counters, session, mode);
        });
    });
}

void CameraManagementDialog::State::stop_preview()
{
    if (preview) preview->reject();
    preview_stop.request_stop();
}

void CameraManagementDialog::State::submit()
{
    if (closing || finishing || pending() || !window.isEnabled()) return;
    if (!valid()) { report(tr("方案已变化，请重新打开相机管理。")); return; }
    if (!editable) { cancel(); window.QDialog::accept(); return; }
    input_rejected = false;
    if (auto* field = window.focusWidget()) field->clearFocus();
    if (input_rejected) return;
    if (pending()) {
        if (auto* entry = current(); entry && entry->id && tuning.busy(*entry->id))
            submit_after_write = entry->id;
        return;
    }
    for (const auto& entry : draft.entries()) {
        if (entry.removed || !entry.id || !entry.connection.enabled || entry.serial.empty()) continue;
        const auto& setup = entry.base.setup;
        if (entry.edited && entry.acquisition && entry.acquisition->mode == CameraMode::Hardware &&
            setup.profile.buffer_capacity && setup.profile.buffer_capacity < static_cast<unsigned>(setup.batch_size)) {
            focus(entry.id);
            report(tr("图像缓存数量不能小于条件触发数。"));
            return;
        }
        const auto& c = channels.at(entry.number);
        if (!entry.original && !c.session) {
            focus(entry.id);
            report(tr("新相机连接已失效，请重新连接后确认。"));
            return;
        }
    }
    const auto selected_id = current() ? current()->id : std::nullopt;
    auto prepared = model.draft();
    auto applied = draft.apply(prepared, origin, selected_id);
    if (auto* d = std::get_if<Diagnostic>(&applied)) { fail(*d); return; }
    // A form-only edit has no device ownership to transfer and no trigger
    // bindings to derive. Do not stage, query or reconnect unrelated handles.
    const bool card_edit = (current() && current()->card) ||
        prepared.frame_grabber_cameras != model.draft().frame_grabber_cameras;
    if (card_edit && !draft.has_device_edits() && !(origin && selected_id) &&
        std::ranges::none_of(channels, [](const auto& item) {
            return item.second.session && item.second.session->temporary();
        })) {
        if (std::get<bool>(applied) && !scene.edit_draft(tr("相机管理"), [&](workflow::Solution& next) -> Check {
            auto merged = draft.apply(next, origin, selected_id);
            if (auto* failure = std::get_if<Diagnostic>(&merged)) return *failure;
            return std::monostate{};
        })) {
            report(tr("无法提交采集卡配置，请检查参数和编辑权限。"));
            return;
        }
        cancel();
        window.QDialog::accept();
        return;
    }
    if (std::get<bool>(applied)) {
        auto result = validate_camera_edit(model.draft(), prepared, model.tool_registry());
        if (auto* failure = std::get_if<Diagnostic>(&result)) {
            fail(*failure);
            return;
        }
    }
    finishing = true;
    stop_preview();
    update_controls();
    report({});
    std::vector<Session> sessions;
    for (const auto& [_, c] : channels) if (c.session) sessions.push_back(c.session);

    using Reservation = std::shared_ptr<Prepared>;
    on_worker(&window, [service = manager, sessions = std::move(sessions),
        catalog = std::move(prepared.resources), document = generation]() mutable -> Result<Reservation> {
        auto result = service->prepare_camera_setups(sessions, catalog, document);
        if (auto* failure = std::get_if<Diagnostic>(&result)) return *failure;
        auto reservation = std::make_shared<Prepared>();
        reservation->sessions = std::move(sessions);
        reservation->batch = std::get<Batch>(std::move(result));
        return reservation;
    }, [this, selected_id, position = edit_generation, changed = std::get<bool>(applied)](Result<Reservation> result) {
        if (closing) return;
        if (auto* failure = std::get_if<Diagnostic>(&result)) {
            finishing = false;
            update_controls();
            fail(*failure);
            return;
        }
        auto transaction = std::move(std::get<Reservation>(result)->batch);
        if (!valid() || !window.isEnabled() || position != edit_generation) {
            finishing = false;
            update_controls();
            report(tr("提交期间方案已变化，请核对后重新确认。"));
            return;
        }
        if (changed && !scene.edit_draft(tr("相机管理"), [&](workflow::Solution& next) -> Check {
            auto merged = draft.apply(next, origin, selected_id);
            if (auto* d = std::get_if<Diagnostic>(&merged)) return *d;
            return std::monostate{};
        })) {
            finishing = false;
            update_controls();
            report(tr("无法提交相机配置，请检查引用和编辑权限。"));
            return;
        }
        transaction->commit();
        for (auto& [_, c] : channels) c.session.reset();
        on_worker(&controller, [transaction] { return transaction->cleanup(); }, [run = &controller](Check result) {
            if (auto* d = std::get_if<Diagnostic>(&result)) Q_EMIT run->operation_failed(*d);
        });
        cancel();
        window.QDialog::accept();
    });
}

void CameraManagementDialog::State::cancel()
{
    if (std::exchange(closing, true)) return;
    stop_preview();
    for (auto& [_, c] : channels) {
        c.stop.request_stop();
        release_session(std::move(c.session));
    }
}

CameraManagementDialog::CameraManagementDialog(QWidget* parent, ControlGraphModel& model, ControlScene& scene,
    RunController& controller, CameraTuning& tuning, bool editable, std::filesystem::path directory, std::uint64_t generation)
    : QDialog(parent), state_(std::make_unique<State>(*this, model, scene, controller, tuning, editable, std::move(directory), generation))
{}

CameraManagementDialog::~CameraManagementDialog()
{
    // The shared deletion and reference dialogs are stack objects. A document
    // replacement can destroy this window while their nested event loop runs.
    if (state_->confirming_removal) {
        for (auto* prompt : findChildren<QDialog*>(Qt::FindDirectChildrenOnly)) {
            if (!prompt->isModal()) continue;
            prompt->reject();
            prompt->setParent(nullptr);
        }
    }
    state_->cancel();
    for (auto* sender : findChildren<QObject*>()) QObject::disconnect(sender, nullptr, this, nullptr);
}

void CameraManagementDialog::add_camera(const std::function<bool()>& still_current)
{
    state_->add_camera(still_current);
}

void CameraManagementDialog::focus_resource(std::optional<ResourceId> selected, std::optional<CameraBindingTarget> origin)
{
    if (state_->closing || state_->finishing) return;
    state_->origin = std::move(origin);
    state_->focus(selected);
}

void CameraManagementDialog::accept() { state_->submit(); }

void CameraManagementDialog::reject()
{
    state_->cancel();
    QDialog::reject();
}

} // namespace visionpro::ui
