#include "switch_settings.hpp"

#include "background_result.hpp"
#include "control_scene.hpp"
#include "editor_window.hpp"
#include "run_controller.hpp"
#include "run_image.hpp"
#include "workspace_icons.hpp"
#include "../workflow/solution_preflight.hpp"

#include <visionpro/core/id_factory.hpp>
#include <visionpro/core/runtime_id_factory.hpp>
#include <visionpro/core/schema_id_factory.hpp>
#include <visionpro/workflow/validation.hpp>

#include <QApplication>
#include <QCheckBox>
#include <QCryptographicHash>
#include <QDialog>
#include <QDir>
#include <QElapsedTimer>
#include <QFileDialog>
#include <QFileInfo>
#include <QHeaderView>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QPainter>
#include <QPlainTextEdit>
#include <QPointer>
#include <QPushButton>
#include <QSet>
#include <QSettings>
#include <QSysInfo>
#include <QTableWidget>
#include <QToolButton>
#include <QUndoStack>
#include <QUuid>
#include <QVBoxLayout>

#include <algorithm>

namespace visionpro::ui {
namespace {
using namespace core;
using namespace workflow;
using namespace infrastructure;
namespace fs = std::filesystem;

QString settings_key()
{
    auto host = QSysInfo::machineUniqueId();
    if (host.isEmpty()) { host = QSysInfo::machineHostName().toUtf8(); }
    return QStringLiteral("machine/%1/solutionSwitch").arg(QString::fromLatin1(
        QCryptographicHash::hash(host, QCryptographicHash::Sha256).toHex()));
}

Diagnostic error(QString message)
{ return {ErrorCode::InvalidState, Severity::Error, {}, message.toStdString()}; }

bool enabled(const SwitchTable& table)
{ return std::ranges::any_of(table.rows, &SwitchRow::enabled); }

struct Endpoint {
    QString key;
    ResourceId id;
    QString name;
    QString scope;
};

// Remap by wire configuration, since an independent copy has new resource IDs.
// ReadChunk cannot distinguish a split command from two complete commands.
std::vector<Endpoint> endpoints(const Solution& solution)
{
    std::vector<Endpoint> result;
    for (const auto& resource : solution.resources) {
        const auto* device = std::get_if<DeviceResource>(&resource.location);
        if (!device || !is_byte_communication_adapter(device->adapter.text())) { continue; }
        const auto decoded = communication_endpoint(resource);
        const auto* endpoint = std::get_if<CommunicationEndpoint>(&decoded);
        if (!endpoint || !endpoint->settings || !endpoint->settings->enabled) { continue; }
        const auto& t = endpoint->transport;
        if (t.kind == CommunicationTransportKind::SimulatedController) { continue; }
        if (t.kind != CommunicationTransportKind::Udp && endpoint->receive_mode != TcpReceiveMode::Delimiter) { continue; }
        QJsonArray fields{QString::fromUtf8(device->adapter.text())};
        QString protocol;
        if (t.kind == CommunicationTransportKind::Serial) {
            const auto& s = t.serial;
            protocol = QObject::tr("串口 %1").arg(QString::fromStdString(s.port));
            fields << QString::fromStdString(s.port).toUpper() << int(s.baud) << int(s.data_bits)
                << int(s.stop_bits) << int(s.parity) << int(s.character_timeout_ms);
        } else {
            protocol = t.kind == CommunicationTransportKind::Udp ? QStringLiteral("UDP") :
                t.kind == CommunicationTransportKind::TcpClient ? QObject::tr("TCP 客户端") : QObject::tr("TCP 服务端");
            if (t.kind == CommunicationTransportKind::TcpClient) {
                protocol += QStringLiteral(" %1:%2").arg(QString::fromStdString(endpoint->host)).arg(endpoint->port);
            } else {
                protocol += QStringLiteral(" %1:%2").arg(QString::fromStdString(t.local_host)).arg(t.local_port);
            }
            if (t.kind != CommunicationTransportKind::TcpClient) {
                fields << QString::fromStdString(t.local_host).toLower() << int(t.local_port);
            }
            if (t.kind != CommunicationTransportKind::TcpServer) {
                fields << QString::fromStdString(endpoint->host).toLower() << int(endpoint->port);
            }
        }
        fields << int(endpoint->receive_mode);
        auto framing = t.kind == CommunicationTransportKind::Udp ? QObject::tr("按数据报") : QObject::tr("按结束符");
        if (endpoint->receive_delimiter) {
            const auto& bytes = *endpoint->receive_delimiter;
            const QByteArray delimiter(reinterpret_cast<const char*>(bytes.data()), static_cast<qsizetype>(bytes.size()));
            fields << QString::fromLatin1(delimiter.toHex());
            if (t.kind != CommunicationTransportKind::Udp) {
                framing += QStringLiteral(" HEX %1").arg(QString::fromLatin1(delimiter.toHex(' ').toUpper()));
            }
        }
        result.push_back({QString::fromUtf8(QJsonDocument(fields).toJson(QJsonDocument::Compact)),
            resource.id, QString::fromStdString(resource.name), protocol + QStringLiteral(" · ") + framing});
    }
    return result;
}

Result<MachineSwitchPolicy> resolve_policy(const Solution& solution, const SwitchTable& table)
{
    MachineSwitchPolicy policy;
    const auto candidates = endpoints(solution);
    for (const auto& key : table.endpoints) {
        const auto it = std::ranges::find(candidates, key, &Endpoint::key);
        if (it == candidates.end()) { continue; }
        if (std::ranges::count(candidates, key, &Endpoint::key) != 1) {
            return error(QObject::tr("通信设备「%1」的端点重复，无法唯一绑定。").arg(it->name));
        }
        for (const auto& row : table.rows) {
            if (row.enabled) {
                policy.rules.push_back({it->id, row.command.toStdString(), row.path.toStdString(), row.id.toStdString()});
            }
        }
    }
    if (policy.rules.empty()) {
        return error(QObject::tr("方案「%1」需要启用与本机配置相同的通信设备和分帧方式。")
            .arg(QString::fromStdString(solution.name)));
    }
    return policy;
}

const Workflow* trigger_target(const Solution& solution)
{
    if (!solution.graph || solution.graph->entries.size() != 1 || !solution.graph->links.empty()) { return nullptr; }
    const auto* flow = find_workflow(solution, solution.graph->entries.front());
    return flow && flow->enabled && flow->trigger ? flow : nullptr;
}

Result<SolutionDocument> preflight(const QString& path, const SwitchTable& table,
    const ToolRegistry& registry, const std::vector<NamedResourceRoot>& roots)
{
    auto loaded = load_communication_switch({}, fs::path(path.toStdU16String()), registry, roots);
    if (auto* failure = std::get_if<Diagnostic>(&loaded)) { return *failure; }
    auto& document = std::get<SolutionDocument>(loaded);
    const auto& solution = document.solution();
    if (document.offline_device_draft()) { return error(QObject::tr("目标方案的设备迁移尚未确认。")); }
    if (!solution.graph || !std::ranges::any_of(solution.graph->entries, [&](auto id) {
        const auto* flow = find_workflow(solution, id);
        return flow && flow->enabled;
    })) { return error(QObject::tr("请先为目标方案配置并启用整方案入口。")); }
    auto checked = validate_solution(solution, registry.descriptors());
    if (auto* failure = std::get_if<Diagnostic>(&checked)) { return *failure; }
    auto policy = resolve_policy(solution, table);
    if (auto* failure = std::get_if<Diagnostic>(&policy)) { return *failure; }
    if (trigger_target(solution)) { return loaded; }
    for (auto id : solution.graph->entries) {
        const auto* flow = find_workflow(solution, id);
        if (flow && flow->enabled && flow->trigger) {
            return error(QObject::tr("多流程编排不能自动启动独立的触发入口。"));
        }
    }
    auto owner = IdFactory::generate<SolutionSessionId>();
    if (auto* failure = std::get_if<Diagnostic>(&owner)) { return *failure; }
    const SnapshotIdentity identity{std::get<SolutionSessionId>(owner),
        std::get<ConfigSnapshotId>(RuntimeIdFactory::from_value<ConfigSnapshotId>(1))};
    const RunTrigger trigger{TriggerKind::Manual,
        std::get<SchemaId>(SchemaIdFactory::parse<SchemaId>("visionpro.editor.solution"))};
    if (auto failure = workflow::detail::preflight_solution_inputs(solution, registry.descriptors(), identity, {}, trigger)) {
        return failure->diagnostic;
    }
    return loaded;
}
QString locate_rule(QTableWidget* view, const QString& id, int column, const QString& reason)
{
    for (int i = 0; i < view->rowCount(); ++i) {
        auto* number = view->item(i, 0);
        if (number->data(Qt::UserRole).toString() != id) { continue; }
        view->item(i, 2)->setText(QObject::tr("检查失败"));
        view->setCurrentCell(i, column);
        view->scrollToItem(number);
        auto* cell = view->cellWidget(i, column);
        auto* editor = column == 1 ? cell->findChild<QLineEdit*>() : qobject_cast<QLineEdit*>(cell);
        if (editor) { editor->setFocus(); editor->selectAll(); }
        return QObject::tr("第 %1 行　%2").arg(i + 1).arg(reason);
    }
    return reason;
}

QString check_rules(const SwitchTable& table, QTableWidget* view)
{
    QSet<QString> commands, ids;
    for (const auto& row : table.rows) {
        const auto prefix = QObject::tr("第 %1 行　").arg(ids.size() + 1);
        const auto issue = [&](int column, const QString& reason) {
            return view ? locate_rule(view, row.id, column, reason) : prefix + reason;
        };
        if (QUuid(row.id).isNull() || ids.contains(row.id)) { return issue(1, QObject::tr("规则标识无效或重复。")); }
        ids.insert(row.id);
        if (!fs::path(row.path.toStdU16String()).is_absolute() ||
            QFileInfo(row.path).fileName() != QStringLiteral("solution.json")) {
            return issue(1, QObject::tr("请选择完整的 solution.json 路径。"));
        }
        if (row.command.isEmpty() || !std::ranges::all_of(row.command.toUcs4(), [](char32_t c) {
            return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')
                || (QChar::script(c) == QChar::Script_Han && QChar::isLetter(c));
        })) { return issue(3, QObject::tr("通信字符串仅可使用数字、英文字母和汉字。")); }
        if (row.command.toUtf8().size() > static_cast<qsizetype>(communication_event_max_bytes)) {
            return issue(3, QObject::tr("通信字符串超过单帧长度限制。"));
        }
        if (commands.contains(row.command)) { return issue(3, QObject::tr("通信字符串重复。")); }
        commands.insert(row.command);
    }
    if (enabled(table) && table.endpoints.isEmpty()) {
        return QObject::tr("请先启用按结束符分帧的 TCP、串口设备或 UDP 设备。");
    }
    return {};
}
} // namespace

QString validate_switch_table(const SwitchTable& table)
{
    return check_rules(table, nullptr);
}

QString read_switch_table(QSettings* settings, SwitchTable& table)
{
    QSettings defaults(QSettings::defaultFormat(), QSettings::UserScope, QStringLiteral("VisionPro"), QStringLiteral("VisionPro"));
    auto& store = settings ? *settings : defaults;
    table = {};
    const auto value = store.value(settings_key());
    if (!value.isValid()) { return {}; }
    const auto json = QJsonDocument::fromJson(value.toByteArray()).object();
    if (json.value("version").toInt() != 1 || !json.value("rules").isArray() || !json.value("endpoints").isArray()) {
        return QObject::tr("本机切换配置版本未知或已损坏，未覆盖原配置。");
    }
    for (const auto& key : json.value("endpoints").toArray()) { table.endpoints << key.toString(); }
    for (const auto& item : json.value("rules").toArray()) {
        const auto row = item.toObject();
        if (!row.value("enabled").isBool()) { return QObject::tr("本机切换规则的开关无效。"); }
        table.rows.push_back({row.value("id").toString(), row.value("path").toString(),
            row.value("command").toString(), row.value("enabled").toBool()});
    }
    return validate_switch_table(table);
}

QString write_switch_table(QSettings* settings, const SwitchTable& table)
{
    if (auto reason = validate_switch_table(table); !reason.isEmpty()) { return reason; }
    QJsonArray rules;
    for (const auto& row : table.rows) {
        rules.push_back(QJsonObject{{"id",row.id}, {"path",row.path}, {"command",row.command}, {"enabled",row.enabled}});
    }
    QSettings defaults(QSettings::defaultFormat(), QSettings::UserScope, QStringLiteral("VisionPro"), QStringLiteral("VisionPro"));
    auto& store = settings ? *settings : defaults;
    store.setValue(settings_key(), QJsonDocument(QJsonObject{{"version",1}, {"rules",rules},
        {"endpoints",QJsonArray::fromStringList(table.endpoints)}}).toJson(QJsonDocument::Compact));
    store.sync();
    return store.status() == QSettings::NoError ? QString{} : QObject::tr("无法保存本机方案切换配置。");
}

namespace {
class SwitchToggle final : public QCheckBox {
public:
    explicit SwitchToggle(QWidget* owner) : QCheckBox(owner)
    {
        setObjectName(QStringLiteral("machineSwitchEnabled"));
        setAccessibleName(tr("通信切换"));
        setCursor(Qt::PointingHandCursor);
        setFocusPolicy(Qt::StrongFocus);
    }
    QSize sizeHint() const override { return {50, 28}; }
    QSize minimumSizeHint() const override { return sizeHint(); }
protected:
    bool hitButton(const QPoint& point) const override { return rect().contains(point); }
    void paintEvent(QPaintEvent*) override
    {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        p.translate(width() / 2.0, height() / 2.0);
        p.setPen(Qt::NoPen);
        p.setBrush(palette().brush(isChecked() ? QPalette::Accent : QPalette::Mid));
        p.drawRoundedRect(QRectF(-20,-10,40,20),10,10);
        p.setBrush(palette().brush(QPalette::Base));
        p.drawEllipse(QPointF(isChecked() ? 10.0 : -10.0, 0), 8, 8);
        if (hasFocus()) {
            p.setPen(QPen(palette().accent(), 2));
            p.setBrush(Qt::NoBrush);
            p.drawRoundedRect(QRectF(-23,-13,46,26),13,13);
        }
    }
};

QHBoxLayout* cell_layout(QWidget* cell)
{
    auto* line = new QHBoxLayout(cell);
    line->setContentsMargins(3, 2, 3, 2);
    line->setSpacing(2);
    return line;
}

void refresh_rows(QTableWidget* view)
{
    for (int row = 0; row < view->rowCount(); ++row) {
        view->item(row, 0)->setText(QString::number(row + 1));
    }
    view->setFixedHeight(view->horizontalHeader()->sizeHint().height() +
        std::min(7, view->rowCount()) * view->verticalHeader()->defaultSectionSize() + 4);
}

void append_row(QTableWidget* view, SwitchRow value = {})
{
    const int row = view->rowCount();
    view->insertRow(row);
    auto* number = new QTableWidgetItem;
    number->setTextAlignment(Qt::AlignCenter);
    number->setData(Qt::UserRole, value.id.isEmpty() ? QUuid::createUuid().toString(QUuid::WithoutBraces) : value.id);
    view->setItem(row, 0, number);
    auto* pathCell = new QWidget(view);
    auto* line = cell_layout(pathCell);
    auto* path = new QLineEdit(value.path, pathCell);
    path->setObjectName(QStringLiteral("machineSwitchPath"));
    path->setAccessibleName(QObject::tr("方案路径"));
    path->setToolTip(value.path);
    QObject::connect(path, &QLineEdit::textChanged, path, &QWidget::setToolTip);
    auto* browse = new QToolButton(pathCell);
    browse->setObjectName(QStringLiteral("machineSwitchBrowse"));
    browse->setAccessibleName(QObject::tr("选择方案文件"));
    browse->setToolTip(browse->accessibleName());
    browse->setIcon(workspace_icon(WorkspaceIcon::Open));
    browse->setAutoRaise(true);
    QObject::connect(browse, &QToolButton::clicked, path, [path] {
        const auto name = QFileDialog::getOpenFileName(path->window(), QObject::tr("选择目标方案"),
            path->text(), QStringLiteral("VisionPro (solution.json)"));
        if (!name.isEmpty()) { path->setText(QDir::toNativeSeparators(name)); }
    });
    line->addWidget(path, 1);
    line->addWidget(browse);
    view->setCellWidget(row, 1, pathCell);
    auto* state = new QTableWidgetItem;
    state->setTextAlignment(Qt::AlignCenter);
    view->setItem(row, 2, state);
    auto* command = new QLineEdit(value.command, view);
    command->setObjectName(QStringLiteral("machineSwitchCommand"));
    command->setAccessibleName(QObject::tr("通信字符串"));
    command->setToolTip(QObject::tr("仅支持数字、英文字母和汉字，区分大小写。"));
    view->setCellWidget(row, 3, command);
    auto* actions = new QWidget(view);
    auto* buttons = cell_layout(actions);
    auto* toggle = new SwitchToggle(actions);
    toggle->setChecked(value.enabled);
    const auto changed = [toggle, state] {
        state->setText(toggle->isChecked() ? QObject::tr("待检查") : QObject::tr("已停用"));
    };
    QObject::connect(toggle, &QCheckBox::toggled, view, changed);
    QObject::connect(path, &QLineEdit::textChanged, view, changed);
    QObject::connect(command, &QLineEdit::textChanged, view, changed);
    changed();
    auto* remove = new QToolButton(actions);
    remove->setObjectName(QStringLiteral("machineSwitchRemove"));
    remove->setText(QStringLiteral("⊗"));
    remove->setAccessibleName(QObject::tr("删除本行"));
    remove->setToolTip(remove->accessibleName());
    remove->setAutoRaise(true);
    QObject::connect(remove, &QToolButton::clicked, view, [view, number] {
        view->removeRow(number->row());
        refresh_rows(view);
    });
    buttons->addWidget(toggle);
    buttons->addWidget(remove);
    view->setCellWidget(row, 4, actions);
    refresh_rows(view);
    view->scrollToItem(number);
}
} // namespace

void EditorWindow::show_switch_settings()
{
    const auto name = QStringLiteral("solutionSwitchSettingsDialog");
    if (auto* existing = findChild<QDialog*>(name); existing && existing->isVisible()) {
        existing->raise();
        existing->activateWindow();
        return;
    }
    SwitchTable saved;
    if (const auto reason = read_switch_table(layout_settings_, saved); !reason.isEmpty()) {
        report_error(reason);
        return;
    }
    QWidget* owner = QApplication::activeWindow();
    if (!owner || !isAncestorOf(owner)) { owner = this; }
    auto* dialog = new QDialog(owner);
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->setObjectName(name);
    dialog->setWindowTitle(tr("本机通信切换"));
    dialog->setWindowModality(Qt::WindowModal);
    dialog->resize(760, 465);
    auto* layout = new QVBoxLayout(dialog);
    auto* note = new QLabel(tr("运行模式下，以下每个设备都匹配所有启用的命令。完整 UTF-8 字符串匹配后，独占该帧并自动切换、运行目标方案。仅支持未加密方案。"), dialog);
    note->setWordWrap(true);
    layout->addWidget(note);
    const auto candidates = endpoints(draft());
    QStringList names;
    for (const auto& device : candidates) { names << tr("%1 · %2").arg(device.name, device.scope); }
    auto* scope = new QPlainTextEdit(dialog);
    scope->setReadOnly(true);
    scope->setObjectName(QStringLiteral("machineSwitchScope"));
    scope->setAccessibleName(tr("本机接收设备与分帧方式"));
    scope->setPlainText(names.isEmpty() ? tr("尚无可用端点。请先启用按结束符分帧的 TCP、串口设备或 UDP 设备。") :
        names.join(u'\n'));
    scope->setFixedHeight(scope->fontMetrics().lineSpacing() * std::clamp(int(names.size()), 2, 3) + 16);
    layout->addWidget(scope);

    auto* view = new QTableWidget(0, 5, dialog);
    view->setObjectName(QStringLiteral("machineSwitchTable"));
    view->setHorizontalHeaderLabels({tr("序号"), tr("自动运行的目标方案"), tr("检查状态"), tr("通信命令"), tr("通信切换")});
    view->verticalHeader()->hide();
    view->verticalHeader()->setDefaultSectionSize(std::max(38, view->fontMetrics().height() + 16));
    view->horizontalHeader()->setSectionResizeMode(QHeaderView::Fixed);
    view->horizontalHeader()->setSectionResizeMode(1, QHeaderView::Stretch);
    view->horizontalHeader()->setMinimumSectionSize(42);
    view->setColumnWidth(0, 50);
    view->setColumnWidth(2, 104);
    view->setColumnWidth(3, 146);
    view->setColumnWidth(4, 104);
    view->setShowGrid(false);
    view->setFrameShape(QFrame::NoFrame);
    view->setEditTriggers(QAbstractItemView::NoEditTriggers);
    view->setSelectionMode(QAbstractItemView::NoSelection);
    view->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    layout->addWidget(view);
    for (const auto& row : saved.rows) { append_row(view, row); }
    if (saved.rows.empty()) { append_row(view); }
    auto* add = new QToolButton(dialog);
    add->setObjectName(QStringLiteral("machineSwitchAdd"));
    add->setText(QStringLiteral("＋"));
    add->setAccessibleName(tr("添加方案"));
    add->setToolTip(add->accessibleName());
    layout->addWidget(add, 0, Qt::AlignLeft);
    connect(add, &QToolButton::clicked, dialog, [view] {
        append_row(view);
        view->cellWidget(view->rowCount() - 1, 1)->findChild<QLineEdit*>()->setFocus();
    });
    layout->addStretch();
    auto* feedback = new QLabel(dialog);
    feedback->setTextFormat(Qt::PlainText);
    feedback->setWordWrap(true);
    feedback->setObjectName(QStringLiteral("machineSwitchFeedback"));
    layout->addWidget(feedback);
    auto* ok = new QPushButton(tr("检查并保存到本机"), dialog);
    ok->setDefault(true);
    ok->setObjectName(QStringLiteral("machineSwitchOk"));
    layout->addWidget(ok, 0, Qt::AlignRight);
    connect(ok, &QPushButton::clicked, dialog, [=, this] {
        SwitchTable table;
        for (const auto& endpoint : candidates) { table.endpoints << endpoint.key; }
        for (int row = 0; row < view->rowCount(); ++row) {
            auto path = view->cellWidget(row, 1)->findChild<QLineEdit*>()->text().trimmed();
            const auto command = qobject_cast<QLineEdit*>(view->cellWidget(row, 3))->text();
            const bool active = view->cellWidget(row, 4)->findChild<QCheckBox*>()->isChecked();
            view->item(row, 2)->setText(active ? tr("待检查") : tr("已停用"));
            if (path.isEmpty() && command.isEmpty() && !active) { continue; }
            path = QDir::toNativeSeparators(QDir::cleanPath(QDir::fromNativeSeparators(path)));
            table.rows.push_back({view->item(row, 0)->data(Qt::UserRole).toString(), path, command, active});
        }
        if (const auto reason = check_rules(table, view); !reason.isEmpty()) { feedback->setText(reason); return; }
        if (enabled(table)) {
            auto resolved = resolve_policy(draft(), table);
            if (auto* reason = std::get_if<Diagnostic>(&resolved)) {
                feedback->setText(QString::fromStdString(reason->message));
                return;
            }
        }
        ok->setEnabled(false);
        view->setEnabled(false);
        add->setEnabled(false);
        feedback->setText(tr("正在检查方案和入口参数…"));
        struct CheckedTargets {
            std::vector<std::pair<QString, SolutionDocument>> documents;
            QString failed_rule, reason;
        };
        using Check = Result<CheckedTargets>;
        on_worker(dialog, [table, registry = registry_, roots = roots_]() -> Check {
            CheckedTargets checked_targets;
            for (const auto& rule : table.rows) {
                if (!rule.enabled) { continue; }
                auto checked = preflight(rule.path, table, registry, roots);
                if (auto* failure = std::get_if<Diagnostic>(&checked)) {
                    return CheckedTargets{{}, rule.id, QString::fromStdString(failure->message)};
                }
                checked_targets.documents.emplace_back(rule.id, std::get<SolutionDocument>(std::move(checked)));
            }
            return checked_targets;
        }, [=, this](Check checked) {
            ok->setEnabled(true);
            view->setEnabled(true);
            add->setEnabled(true);
            if (auto* failure = std::get_if<Diagnostic>(&checked)) {
                feedback->setText(QString::fromStdString(failure->message));
                return;
            }
            const auto& targets = std::get<CheckedTargets>(checked);
            if (!targets.failed_rule.isEmpty()) {
                feedback->setText(locate_rule(view, targets.failed_rule, 1, targets.reason));
                return;
            }
            for (const auto& [id, doc] : targets.documents) {
                if (!runtime_layout_valid(doc.solution())) {
                    feedback->setText(locate_rule(view, id, 1, tr("目标方案的运行布局无效或仍有控件待绑定。")));
                    return;
                }
            }
            if (auto reason = write_switch_table(layout_settings_, table); !reason.isEmpty()) {
                feedback->setText(reason);
                return;
            }
            if (switch_runtime_) { set_switch_runtime(false); set_switch_runtime(true); }
            dialog->accept();
            show_status(tr("本机方案切换配置已保存。"));
        });
    });
    dialog->open();
}

struct EditorWindow::SwitchRuntime {
    enum class LaunchMode { Single, Continuous, ArmTrigger };
    struct Launch {
        std::uint64_t generation;
        std::uint64_t edit_generation;
        SolutionId target;
        LaunchMode mode;
        // Only a same-document launch retains the original listener.
        std::function<bool()> current;
    };
    SwitchTable table;
    MachineSwitchPolicy policy;
    QTimer timer;
    QElapsedTimer elapsed;
    bool attaching{};
    bool loading{};
    bool checking{};
    std::optional<Launch> launch;
};

void EditorWindow::retry_machine_switch()
{
    if (!run_controller_->can_retry_station() || !source_ || busy_ || close_confirmed_ || close_when_idle_) { return; }
    if (!scene_->undoStack().isClean()) {
        emit run_controller_->trigger_notice(tr("请先保存方案，再重试连接。"));
        return;
    }
    set_switch_runtime(false);
    run_controller_->retry_station(*source_, workspace_image_selection_->edit_generation);
    set_switch_runtime(true);
}

void EditorWindow::set_switch_runtime(bool active)
{
    if (!active) {
        auto old = std::exchange(switch_runtime_, {});
        if (!old) { return; }
        old->timer.stop();
        old->launch.reset();
        if (old->attaching) {
            if (old->policy.include_solution_events && run_controller_->set_machine_switches({})) { return; }
            run_controller_->stop_communication_events();
        }
        if (run_controller_->station_phase() != StationPhase::Idle &&
            run_controller_->station_phase() != StationPhase::Faulted) {
            run_controller_->station_failed(tr("已退出运行模式，方案交接已停止。"));
        }
        return;
    }
    if (switch_runtime_ || run_controller_->station_phase() == StationPhase::Faulted) { return; }
    const auto unavailable = [this](const QString& reason) {
        if (run_controller_->station_phase() != StationPhase::Idle) { run_controller_->station_failed(reason); }
        else { emit run_controller_->trigger_notice(reason); }
    };
    auto state = std::make_shared<SwitchRuntime>();
    if (const auto reason = read_switch_table(layout_settings_, state->table); !reason.isEmpty()) {
        unavailable(reason);
        return;
    }
    if (!enabled(state->table)) {
        if (run_controller_->station_phase() != StationPhase::Idle) { unavailable(tr("本机方案切换已停用。")); }
        return;
    }
    auto resolved = resolve_policy(draft(), state->table);
    if (auto* failure = std::get_if<Diagnostic>(&resolved)) {
        unavailable(QString::fromStdString(failure->message));
        return;
    }
    state->policy = std::get<MachineSwitchPolicy>(std::move(resolved));
    // A switch-only listener must never arm unrelated business actions that
    // were not previously running. Preserve the original reader where possible.
    state->policy.include_solution_events = run_controller_->communication_events_running();
    if (state->policy.include_solution_events) {
        state->attaching = run_controller_->set_machine_switches(state->policy.rules);
        if (!state->attaching) { run_controller_->stop_communication_events(); }
    }
    switch_runtime_ = state;
    state->elapsed.start();
    connect(run_controller_, &RunController::changed, &state->timer, [this, weak = std::weak_ptr{state}] {
        if (const auto runtime = weak.lock(); runtime && run_controller_->station_phase() == StationPhase::Faulted) {
            runtime->launch.reset();
            runtime->timer.stop();
        }
    });
    // Check the deadline again when the worker returns. A late readiness
    // reply can be delivered before the next timer event.
    const auto expired = [this](SwitchRuntime& runtime) {
        if (runtime.elapsed.elapsed() < 30000) { return false; }
        runtime.timer.stop();
        runtime.launch.reset();
        const auto message = tr("方案或通信设备在 30 秒内未就绪，已停止自动启动。");
        if (run_controller_->station_phase() != StationPhase::Idle) { run_controller_->station_failed(message); }
        else { emit run_controller_->trigger_notice(message); }
        return true;
    };
    connect(&state->timer, &QTimer::timeout, this, [this, weak = std::weak_ptr{state}, expired] {
        const auto runtime = weak.lock();
        if (!runtime || runtime != switch_runtime_ || close_confirmed_ || close_when_idle_ || expired(*runtime)) { return; }
        if (busy_) { return; }
        if (!runtime->attaching) {
            if (!run_controller_->can_attach_machine_switch()) { return; }
            runtime->attaching = true;
            run_controller_->start_communication_events(draft(),
                {source_, directory_, roots_, workspace_image_selection_->edit_generation}, runtime->policy);
            return;
        }
        if (!run_controller_->communication_events_running()) { return; }
        if (!runtime->launch && run_controller_->station_phase() == StationPhase::Idle) {
            runtime->timer.stop();
            emit run_controller_->trigger_notice(tr("正在监听本机方案切换命令。"));
            return;
        }
        const auto devices = run_controller_->existing_device_manager();
        if (!devices || runtime->checking) { return; }
        std::vector<ResourceDefinition> endpoints;
        for (const auto& device : draft().resources) {
            if (std::ranges::find(runtime->policy.rules, device.id, &MachineSwitchRule::device) ==
                runtime->policy.rules.end()) { continue; }
            endpoints.push_back(device);
        }
        runtime->checking = true;
        on_worker(this, [devices, endpoints = std::move(endpoints)]() -> Result<bool> {
            for (const auto& device : endpoints) {
                const auto status = devices->status(device);
                if (status.phase == DevicePhase::InitializationFailed || status.phase == DevicePhase::Disabled) {
                    return error(QObject::tr("通信设备「%1」未启用或初始化失败。").arg(QString::fromStdString(device.name)));
                }
                if (status.phase != DevicePhase::Connected) { return false; }
            }
            return !endpoints.empty();
        }, [this, weak, expired](Result<bool> result) {
            const auto current = weak.lock();
            if (!current || current != switch_runtime_ || !current->timer.isActive()) { return; }
            current->checking = false;
            if (busy_ || close_confirmed_ || close_when_idle_ || expired(*current) ||
                !run_controller_->communication_events_running()) { return; }
            if (const auto* failure = std::get_if<Diagnostic>(&result)) {
                run_controller_->station_failed(QString::fromStdString(failure->message));
                return;
            }
            if (!std::get<bool>(result)) { return; }
            current->timer.stop();
            auto launch = std::exchange(current->launch, {});
            if (run_controller_->station_phase() == StationPhase::Waiting) { run_controller_->station_ready(); }
            if (!launch) {
                emit run_controller_->trigger_notice(tr("通信已恢复，等待新的运行命令。"));
                return;
            }
            SwitchTable live;
            if (launch->generation != run_controller_->stop_generation() || launch->target != draft().id ||
                launch->edit_generation != workspace_image_selection_->edit_generation ||
                !read_switch_table(layout_settings_, live).isEmpty() || live != current->table ||
                (launch->current && !launch->current()) || !scene_->undoStack().isClean() || !run_controller_->can_start()) {
                emit run_controller_->trigger_notice(tr("运行状态、连接或方案已改变，本次自动启动已取消。"));
                return;
            }
            RunDocument document{source_, directory_, roots_, workspace_image_selection_->edit_generation};
            if (launch->mode == SwitchRuntime::LaunchMode::ArmTrigger) {
                const auto* flow = trigger_target(draft());
                if (flow && run_controller_->uses_camera_reception(flow->id)) return;
                if (!flow || !run_controller_->can_arm_trigger(*flow)) {
                    emit run_controller_->trigger_notice(tr("目标流程无法启动触发。"));
                    return;
                }
                run_controller_->arm_trigger(draft(), std::move(document), flow->id);
                emit run_controller_->trigger_notice(tr("已切换方案，正在启动目标流程触发。"));
            } else {
                const bool repeat = launch->mode == SwitchRuntime::LaunchMode::Continuous;
                run_controller_->start_solution(draft(), std::move(document), {}, repeat);
                emit run_controller_->trigger_notice(repeat ? tr("已切换方案，正在接续连续运行。") : tr("已切换方案，正在单次运行。"));
            }
        });
    });
    state->timer.start(50);
}

void EditorWindow::handle_machine_switch(const CommunicationSolutionSwitch& request)
{
    const auto state = switch_runtime_;
    if (!state || state->loading || state->launch || run_controller_->station_phase() != StationPhase::Idle) { return; }
    if (!scene_->undoStack().isClean()) {
        emit run_controller_->trigger_notice(tr("当前方案尚未保存，本次自动切换未受理。"));
        return;
    }
    const auto target = QString::fromStdString(request.path);
    const auto rule = std::ranges::find(state->table.rows, QString::fromStdString(request.machine_rule), &SwitchRow::id);
    if (rule == state->table.rows.end() || !rule->enabled || rule->path != target) { return; }
    const auto current = directory_ ? QDir::cleanPath(QDir::fromNativeSeparators(
        QString::fromStdU16String(directory_->u16string()))) : QString{};
    const bool same = current.compare(QFileInfo(target).absolutePath(), Qt::CaseInsensitive) == 0;
    if (same && (!run_controller_->can_start() ||
        (trigger_target(draft()) && run_controller_->can_stop_trigger(trigger_target(draft())->id)))) { return; }
    const auto trace = tr("通信切换　%1　规则 %2　%3 → %4").arg(QString::fromStdString(request.source),
        rule->command, QString::fromStdString(draft().name), target);
    record_event(trace);
    state->loading = true;
    const auto generation = workspace_image_selection_->edit_generation;
    const auto stop = run_controller_->stop_generation();
    const bool continuous = run_controller_->solution_continuous();
    on_worker(this, [target, table = state->table, registry = registry_, roots = roots_] {
        return preflight(target, table, registry, roots);
    }, [this, weak = std::weak_ptr{state}, request, generation, stop, continuous, same, trace](Result<SolutionDocument> result) {
        const auto runtime = weak.lock();
        if (!runtime || runtime != switch_runtime_) { return; }
        runtime->loading = false;
        if (busy_ || close_confirmed_ || close_when_idle_ || !request.current() ||
            stop != run_controller_->stop_generation() || continuous != run_controller_->solution_continuous() ||
            workspace_image_selection_->edit_generation != generation || !scene_->undoStack().isClean()) {
            emit run_controller_->trigger_notice(tr("方案或通信连接已改变，原切换命令已失效。"));
            return;
        }
        if (auto* failure = std::get_if<Diagnostic>(&result)) {
            emit run_controller_->trigger_notice(tr("目标方案预检失败　%1").arg(QString::fromStdString(failure->message)));
            return;
        }
        SwitchTable live;
        if (!read_switch_table(layout_settings_, live).isEmpty() || live != runtime->table) {
            emit run_controller_->trigger_notice(tr("本机切换规则已变更，请重新进入运行模式。"));
            return;
        }
        auto doc = std::get<SolutionDocument>(std::move(result));
        if (!runtime_layout_valid(doc.solution())) { emit run_controller_->trigger_notice(tr("目标方案的运行布局无效或仍有控件待绑定。")); return; }
        const auto mode = trigger_target(doc.solution()) ? SwitchRuntime::LaunchMode::ArmTrigger :
            continuous ? SwitchRuntime::LaunchMode::Continuous : SwitchRuntime::LaunchMode::Single;
        if (same && source_ && source_->same_manifest(doc)) {
            runtime->launch.emplace(stop, generation, doc.solution().id, mode, request.current);
            runtime->elapsed.restart();
            runtime->timer.start(50);
            return;
        }
        // The request was checked against the old connection above. Retiring
        // it is now intentional. Only the newly installed runtime may launch.
        try {
            record_event(tr("通信切换已受理，正在停止旧方案并交接设备。"));
            run_controller_->stop_communication_events();
            set_switch_runtime(false);
            accept_opened(std::move(doc), true);
            record_event(trace);
            show_runtime_mode();
            if (switch_runtime_) {
                switch_runtime_->launch.emplace(run_controller_->stop_generation(), workspace_image_selection_->edit_generation,
                    draft().id, mode, std::function<bool()>{});
            } else if (run_controller_->station_phase() != StationPhase::Faulted) {
                run_controller_->station_failed(tr("已切换文档，未能启动目标方案监听。"));
            }
        } catch (const std::exception& exception) {
            report_error(tr("切换方案失败　%1").arg(QString::fromUtf8(exception.what())));
        }
    });
}

} // namespace visionpro::ui
