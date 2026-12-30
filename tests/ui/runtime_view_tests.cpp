#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "../infrastructure/communication_loopback.hpp"
#include "inspection_station_cli.hpp"
#include "editor_window.hpp"
#include "control_scene.hpp"
#include "image_source_fields.hpp"
#include "empty_solution.hpp"
#include "image_panel.hpp"
#include "module_history_panel.hpp"
#include "production_tool_catalog.hpp"
#include "run_controller.hpp"
#include "runtime_layout.hpp"
#include "workspace_appearance.hpp"
#include "workspace_style.hpp"

#include <visionpro/core/id_factory.hpp>
#include <visionpro/core/schema_id_factory.hpp>
#include <visionpro/workflow/validation.hpp>

#include <QAction>
#include <QComboBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDirIterator>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QFontDatabase>
#include <QGraphicsView>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QScopeGuard>
#include <QSet>
#include <QSettings>
#include <QTableWidget>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>
#include <QTreeWidget>

#include <filesystem>
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <stdexcept>

namespace visionpro::ui {
namespace {
using namespace core;
using namespace workflow;

template<class T> T take(Result<T> value)
{
    if (const auto* failure = std::get_if<Diagnostic>(&value)) { throw std::runtime_error(failure->message); }
    return std::get<T>(std::move(value));
}
template<class T> T* child(QObject& owner, const char* name)
{
    auto* found = owner.findChild<T*>(QString::fromLatin1(name));
    if (!found) { throw std::runtime_error(std::string{"Missing control: "} + name); }
    return found;
}
void invoke(QObject& owner, const char* name) { child<QAction>(owner, name)->trigger(); }
std::filesystem::path sample()
{
#ifdef VISIONPRO_SAMPLES_DIRECTORY
    return std::filesystem::path(VISIONPRO_SAMPLES_DIRECTORY) / "blob-analysis";
#else
    return std::filesystem::path(QFileInfo(QFINDTESTDATA("../../samples/blob-analysis/solution.json")).absolutePath().toStdU16String());
#endif
}

std::filesystem::path fixture(QTemporaryDir& scratch)
{
    const auto directory = std::filesystem::path(scratch.path().toStdU16String());
    for (const auto* name : {"solution.json", "parts.png"}) {
        std::filesystem::copy_file(sample() / name, directory / name);
    }
    return directory;
}

void receive_first_tray(const test::loopback::Socket& peer)
{
    constexpr std::string_view expected{"SN=P0001,RESULT=OK,COUNT=3,AREA=10800.000\r\n"};
    std::array<std::uint8_t, expected.size()> bytes{};
    test::loopback::receive(peer, bytes);
    QCOMPARE(std::string(bytes.begin(), bytes.end()), std::string(expected));
}

QLabel* station_cell(QDialog& view, const QString& name)
{
    for (auto* label : view.findChildren<QLabel*>("runtimeDisplay")) {
        if (label->accessibleName() == name) { return label; }
    }
    throw std::runtime_error("Missing station cell: " + name.toStdString());
}

const DataValue& station_value(const WorkflowPublicResult& result, std::string_view name)
{
    for (const auto& slot : result.outputs) {
        if (slot.id.text() == name) { return std::get<DataValue>(slot.content); }
    }
    throw std::runtime_error("Missing station output: " + std::string(name));
}

QJsonArray station_cases()
{
    QFile file(QString::fromStdU16String((sample().parent_path() / "inspection-station/cases.json").u16string()));
    if (!file.open(QIODevice::ReadOnly)) { throw std::runtime_error("Missing station cases."); }
    return QJsonDocument::fromJson(file.readAll()).object()["cases"].toArray();
}

QByteArray station_message(const QJsonObject& row)
{
    return QStringLiteral("SN=%1,RESULT=%2,COUNT=%3,AREA=%4\r\n")
        .arg(row["part_id"].toString(), row["product"].toString())
        .arg(row["count"].toInt()).arg(row["area"].toDouble(), 0, 'f', 3).toUtf8();
}

const DataValue& station_output(const NodeResult& record, const char* name)
{
    const auto* slot = record.output(take(SchemaIdFactory::parse<OutputId>(name)));
    if (!slot) { throw std::runtime_error("Missing station node output: " + std::string(name)); }
    return std::get<DataValue>(slot->content);
}

QString station_text(const NodeResult& record, const char* name)
{
    const auto* text = station_output(record, name).as_string();
    return text ? QString::fromUtf8(*text) : QString{};
}

QSet<QString> station_archives(const QDir& results)
{
    // Compare paths relative to results. The archive also maintains private index and lock files.
    QSet<QString> paths;
    QDirIterator files(results.path(), {"*.png"}, QDir::Files | QDir::Hidden, QDirIterator::Subdirectories);
    while (files.hasNext()) { paths.insert(results.relativeFilePath(files.next())); }
    return paths;
}

double text_contrast(const QColor& ink, const QColor& background)
{
    const auto luminance = [](const QColor& c) {
        const auto linear = [](double value) {
            return value <= 0.04045 ? value / 12.92 : std::pow((value + 0.055) / 1.055, 2.4);
        };
        return 0.2126 * linear(c.redF()) + 0.7152 * linear(c.greenF()) + 0.0722 * linear(c.blueF());
    };
    const double a = luminance(ink), b = luminance(background);
    return (std::max(a, b) + 0.05) / (std::min(a, b) + 0.05);
}

void check_monitor_colors(QDialog& view)
{
    const auto colors = view.palette();
    QCOMPARE(colors.window().color(), workspace_colors().window);
    QVERIFY(colors.window().color().lightness() < 128);
    QVERIFY(text_contrast(colors.windowText().color(), colors.window().color()) >= 4.5);
    const auto* badge = child<QLabel>(view, "runtimeBadge");
    QVERIFY(text_contrast(badge->palette().color(badge->foregroundRole()),
                          badge->palette().color(badge->backgroundRole())) >= 4.5);
}

void check_station_layout(QDialog& view)
{
    const auto cells = view.findChildren<QLabel*>("runtimeDisplay");
    QCOMPARE(cells.size(), 9);
    QList<QRect> occupied;
    for (auto* cell : cells) {
        const auto bounds = QRect(cell->mapTo(&view, QPoint{}), cell->size());
        const auto name = cell->accessibleName();
        QVERIFY2(cell->isVisible() && !bounds.isEmpty() && view.rect().contains(bounds), qPrintable(name));
        for (const auto& other : occupied) { QVERIFY2(!bounds.intersects(other), qPrintable(name)); }
        occupied.append(bounds);
        if (name == "检测标注图") { continue; }
        const auto text = cell->fontMetrics().size(Qt::TextSingleLine, cell->text());
        QVERIFY2(cell->contentsRect().width() >= text.width() && cell->contentsRect().height() >= text.height(),
                 qPrintable(name + " " + cell->text()));
    }
    for (const auto* name : {"runtimeSingle", "runtimeContinuous"}) {
        auto* button = child<QPushButton>(view, name);
        QVERIFY2(button->isVisible() && button->width() >= button->sizeHint().width(), name);
    }
}

void check_station_wire(test::loopback::Listener& listener, const QByteArray& expected)
{
    const auto peer = listener.accept_client();
    std::vector<std::uint8_t> bytes(expected.size());
    test::loopback::receive(peer, bytes);
    QCOMPARE(QByteArray(reinterpret_cast<const char*>(bytes.data()), bytes.size()), expected);
    u_long pending{};
    QCOMPARE(ioctlsocket(peer.value, FIONREAD, &pending), 0);
    QCOMPARE(pending, 0ul);
    QVERIFY(!listener.has_client());
}

enum class PlcCase { StopAfterRound, Cancel, LostReply, BadEcho, Rejected };

u_long pending_bytes(const test::loopback::Socket& peer)
{
    u_long pending{};
    test::loopback::check(ioctlsocket(peer.value, FIONREAD, &pending) == 0, "Cannot inspect PLC socket.");
    return pending;
}

void check_plc_result(const RunHandle& run, PlcCase scenario)
{
    const auto progress = take(run.inspect());
    const auto expected = scenario == PlcCase::StopAfterRound ? ExecutionStatus::Succeeded :
        scenario == PlcCase::Cancel ? ExecutionStatus::Cancelled : ExecutionStatus::Failed;
    QCOMPARE(progress.status, expected);
    QVERIFY(progress.quiescent);
    QCOMPARE(progress.nodes.size(), 6u);
    const auto& send = progress.nodes.back();
    QCOMPARE(send.status, expected);
    QCOMPARE(send.attempts.size(), 1u);
    QCOMPARE(send.attempts.front().attempt.value(), 0u);
    QCOMPARE(send.attempts.front().status, expected);
    QVERIFY(send.invocation);
    const auto record = take(run.lookup(*send.invocation));
    QVERIFY(record);
    const auto value = [&](const char* name) {
        const auto* slot = record->output(take(SchemaIdFactory::parse<OutputId>(name)));
        return slot ? std::get_if<DataValue>(&slot->content) : nullptr;
    };
    const auto result = take(run.public_result());
    QCOMPARE(result.outputs.size(), 5u);
    const auto unknown = std::ranges::find(progress.diagnostics, ErrorCode::ExternalEffectUnknown, &Diagnostic::code);
    if (scenario == PlcCase::StopAfterRound) {
        QVERIFY(unknown == progress.diagnostics.end());
        QVERIFY(value("receipt") && value("sent_count") && value("sent_count")->as_int64());
        QCOMPARE(*value("sent_count")->as_int64(), 1);
        const auto* product = station_value(result, "product").as_enum();
        QVERIFY(product && product->text() == "OK");
        return;
    }
    QVERIFY(!value("receipt") && !value("sent_count"));
    for (const auto& slot : result.outputs) {
        const auto* absent = std::get_if<NotProduced>(&slot.content);
        QVERIFY(absent);
        QCOMPARE(absent->reason, scenario == PlcCase::Cancel ? OutputAbsenceReason::Cancelled : OutputAbsenceReason::Failed);
    }
    if (scenario == PlcCase::Rejected) {
        QVERIFY(unknown == progress.diagnostics.end());
        const auto rejected = std::ranges::find(progress.diagnostics, ErrorCode::IndexOutOfRange, &Diagnostic::code);
        QVERIFY(rejected != progress.diagnostics.end() && rejected->external);
        QCOMPARE(rejected->external->raw_code, 2);
        QCOMPARE(rejected->external->operation, std::string("FC16"));
        return;
    }
    QVERIFY(unknown != progress.diagnostics.end() && unknown->operation_key);
    QCOMPARE(unknown->operation_key->session, run.identity().snapshot.session);
    QCOMPARE(unknown->operation_key->key, *send.invocation);
    if (scenario == PlcCase::BadEcho) {
        QVERIFY(unknown->external);
        QCOMPARE(unknown->external->operation, std::string("modbus.echo.address"));
        QCOMPARE(unknown->external->raw_code, 25);
    } else if (scenario == PlcCase::LostReply) {
        QVERIFY(unknown->external);
        QCOMPARE(unknown->external->operation, std::string("SourceTimedOut"));
    }
}

void capture_station(QDialog& view, const QString& name)
{
    const auto folder = qEnvironmentVariable("VISIONPRO_CAPTURE_DIR");
    if (!folder.isEmpty()) { QVERIFY(view.grab().save(folder + "/station-" + name + ".png")); }
}

void set_entry(EditorWindow& window)
{
    QTimer::singleShot(0, &window, [&window] {
        auto* dialog = window.findChild<QDialog*>("solutionGraphDialog");
        if (!dialog) { return; }
        auto* list = dialog->findChild<QListWidget*>("solutionEntries");
        auto* buttons = dialog->findChild<QDialogButtonBox*>();
        if (!list || !list->count() || !buttons) { dialog->reject(); return; }
        list->item(0)->setCheckState(Qt::Checked);
        buttons->button(QDialogButtonBox::Ok)->click();
        if (dialog->isVisible()) { dialog->reject(); }
    });
    invoke(window, "solutionGraph");
}

} // namespace

class RuntimeViewTests final : public QObject {
    Q_OBJECT
private slots:
    void initTestCase()
    {
        if (const auto font = qEnvironmentVariable("VISIONPRO_CAPTURE_FONT"); !font.isEmpty()) {
            QVERIFY(QFontDatabase::addApplicationFont(font) >= 0);
        }
        qApp->setFont(workspace_font());
        initialize_workspace_appearance();
    }

    void graph_undo_and_control_free_handover()
    {
        QTemporaryDir scratch;
        QVERIFY(scratch.isValid());
        EditorWindow window(take(make_empty_solution("test")), take(app::make_production_tool_registry()));
        window.show();
        window.open_document(fixture(scratch));
        QTRY_VERIFY(!window.file_busy() && window.draft().workflows.size() == 3);
        auto* controller = child<RunController>(window, "runController");
        QVERIFY(!window.draft().graph);
        set_entry(window);
        QVERIFY(window.draft().graph);
        QCOMPARE(window.draft().format_version, solution_graph_manifest_version);
        QCOMPARE(window.draft().graph->entries.size(), 1u);
        invoke(window, "undoDraft");
        QVERIFY(!window.draft().graph);
        QCOMPARE(window.draft().format_version, 1u);
        invoke(window, "redoDraft");
        QVERIFY(window.draft().graph);
        controller->set_limits(0, controller->observation_capacity());
        invoke(window, "comprehensiveConfig");
        auto* config = child<QDialog>(window, "comprehensiveConfigDialog");
        child<QPushButton>(*config, "debugRepeat")->click();
        QTRY_VERIFY(controller->solution_report() && controller->solution_report()->status == ExecutionStatus::Succeeded);
        const auto first = *controller->solution_report();
        QCOMPARE(first.runs.size(), 1u);
        QVERIFY(controller->runs().empty());
        QTRY_VERIFY(child<ImagePanel>(*config, "debugImagePanel")->frame());
        auto* output = child<QTableWidget>(*config, "debugOutputs");
        QTRY_VERIFY(output->item(0, 1)->text().toDouble() > 0);
        QCOMPARE(output->item(1, 1)->text(), QStringLiteral("等待执行"));
        QVERIFY(controller->solution_continuous());
        config->close();
        QVERIFY(!child<QAction>(window, "runtimeDesigner")->isEnabled());
        invoke(window, "runtimeMode");
        auto* runtime = child<QDialog>(window, "runtimeWindow");
        QVERIFY(runtime->isWindow());
        QVERIFY(!runtime->findChild<QPushButton*>("runtimeSingle"));
        QVERIFY(!runtime->findChild<QPushButton*>("runtimeContinuous"));
        QVERIFY(!child<QPushButton>(*runtime, "runtimeDesignLayout")->isEnabled());
        QTRY_VERIFY(controller->solution_report()->sequence > first.sequence);
        QVERIFY(controller->solution_report()->snapshot == first.snapshot);
        QVERIFY(!controller->clear_retained_results());
        runtime->reject();
        QVERIFY(controller->solution_continuous());
        invoke(window, "runSolutionContinuous");
        QTRY_VERIFY(controller->can_start());
        QVERIFY(controller->clear_retained_results());
        QVERIFY(controller->runs().empty() && !controller->solution_report());
    }

    void designer_preview_and_saved_controls()
    {
        QTemporaryDir scratch;
        QVERIFY(scratch.isValid());
        QSettings layout(scratch.filePath("layout.ini"), QSettings::IniFormat);
        const auto directory = fixture(scratch);
        auto tools = take(app::make_production_tool_registry());
        {
            EditorWindow editor(take(make_empty_solution("test")), tools, nullptr, &layout);
            editor.show();
            editor.open_document(directory);
            QTRY_VERIFY(!editor.file_busy() && editor.draft().workflows.size() == 3);
            set_entry(editor);
            QVERIFY(editor.draft().graph);
            invoke(editor, "runtimeDesigner");
            auto* designer = child<QDialog>(editor, "runtimeDesignerWindow");
            QVERIFY(designer->isWindow());
            QCOMPARE(designer->palette().window().color(), configuration_colors().window);
            QVERIFY(designer->palette().window().color().lightness() > 128);
            auto* palette = child<QListWidget>(*designer, "runtimePalette");
            auto* add = child<QPushButton>(*designer, "runtimeInsert");
            invoke(*designer, "runtimeTemplateSingle");
            child<QPushButton>(*designer, "runtimeUndo")->click();
            palette->setCurrentRow(4);
            add->click();
            palette->setCurrentRow(3);
            add->click();
            auto* source = child<QComboBox>(*designer, "runtimeSource");
            int blob = -1;
            for (int i = 0; i < source->count(); ++i) {
                if (source->itemText(i).contains("Blob") && source->itemText(i).contains(QStringLiteral("检测判定"))) {
                    blob = i;
                    break;
                }
            }
            QVERIFY(blob > 0);
            source->setCurrentIndex(blob);
            emit source->activated(blob);
            const auto form = child<QLineEdit>(*designer, "runtimeSearch")->palette();
            QCOMPARE(form.base().color(), configuration_colors().surface);
            QVERIFY(text_contrast(form.text().color(), form.base().color()) >= 4.5);
            QVERIFY(text_contrast(form.placeholderText().color(), form.base().color()) >= 4.5);
            capture_station(*designer, "designer");
            child<QPushButton>(*designer, "runtimePreview")->click();
            auto* preview = child<QDialog>(*designer, "runtimePreviewWindow");
            auto* controller = child<RunController>(editor, "runController");
            QVERIFY(preview->isWindow() && controller->runs().empty() && !controller->has_session_work());
            QVERIFY(!child<QPushButton>(*preview, "runtimeSingle")->isEnabled());
            QVERIFY(!child<QPushButton>(*preview, "runtimeContinuous")->isEnabled());
            check_monitor_colors(*preview);
            const auto button = child<QPushButton>(*preview, "runtimeSingle")->palette();
            QVERIFY(text_contrast(button.color(QPalette::Disabled, QPalette::ButtonText),
                button.color(QPalette::Disabled, QPalette::Button)) >= 4.5);
            capture_station(*preview, "preview");
            child<QPushButton>(*preview, "runtimeSingle")->click();
            child<QPushButton>(*preview, "runtimeContinuous")->click();
            preview->reject();
            QVERIFY(!controller->has_session_work() && controller->runs().empty() && !controller->solution_report());
            child<QPushButton>(*designer, "runtimeTrial")->click();
            auto* trial = child<QDialog>(*designer, "runtimeTrialWindow");
            check_monitor_colors(*trial);
            QVERIFY(!controller->has_session_work() && controller->runs().empty());
            child<QPushButton>(*trial, "runtimeSingle")->click();
            QTRY_VERIFY(controller->solution_report() && controller->can_start());
            QTRY_COMPARE(child<QLabel>(*trial, "runtimeDisplay")->text(), QStringLiteral("OK"));
            auto* trial_result = child<QLabel>(*trial, "runtimeDisplay");
            QCOMPARE(trial_result->palette().color(trial_result->foregroundRole()), workspace_colors().positive);
            capture_station(*trial, "trial");
            trial->reject();
            QCOMPARE(designer->palette().window().color(), configuration_colors().window);
            child<QPushButton>(*designer, "runtimeSave")->click();
            designer->accept();
            QCOMPARE(controller->runs().size(), 1u);
        }
        EditorWindow reopened(take(make_empty_solution("test")), tools, nullptr, &layout);
        reopened.show();
        reopened.open_document(directory);
        QTRY_VERIFY(!reopened.file_busy() && reopened.draft().workflows.size() == 3);
        set_entry(reopened);
        invoke(reopened, "runtimeMode");
        auto* runtime = child<QDialog>(reopened, "runtimeWindow");
        auto* controller = child<RunController>(reopened, "runController");
        QVERIFY(controller->runs().empty());
        child<QPushButton>(*runtime, "runtimeContinuous")->click();
        QTRY_VERIFY(controller->solution_report() && controller->solution_report()->sequence >= 2);
        child<QPushButton>(*runtime, "runtimeContinuous")->click();
        QTRY_VERIFY(controller->can_start());
        QTRY_COMPARE(child<QLabel>(*runtime, "runtimeDisplay")->text(), QStringLiteral("OK"));
        runtime->reject();
    }

    void incomplete_template_is_a_draft_until_sources_are_resolved()
    {
        QTemporaryDir scratch;
        QVERIFY(scratch.isValid());
        QSettings settings(scratch.filePath("layout.ini"), QSettings::IniFormat);
        EditorWindow editor(take(make_empty_solution("test")), take(app::make_production_tool_registry()), nullptr, &settings);
        editor.show();
        editor.open_document(fixture(scratch));
        QTRY_VERIFY(!editor.file_busy() && editor.draft().workflows.size() == 3);
        set_entry(editor);
        auto* controller = child<RunController>(editor, "runController");
        invoke(editor, "runtimeDesigner");
        auto* designer = child<QDialog>(editor, "runtimeDesignerWindow");
        invoke(*designer, "runtimeTemplateSingle");
        child<QPushButton>(*designer, "runtimeTrial")->click();
        QVERIFY(!designer->findChild<QDialog*>("runtimeTrialWindow"));
        auto* missing = child<QComboBox>(*designer, "runtimeMissingSources");
        QCOMPARE(missing->count(), 4);
        emit missing->activated(1);
        auto* source = child<QComboBox>(*designer, "runtimeSource");
        QVERIFY(source->count() > 1);
        source->setCurrentIndex(1);
        emit source->activated(1);
        QCOMPARE(missing->count(), 3);
        child<QPushButton>(*designer, "runtimeUndo")->click();
        QCOMPARE(missing->count(), 4);
        child<QPushButton>(*designer, "runtimeSave")->click();
        designer->accept();
        invoke(editor, "runtimeMode");
        auto* live = child<QDialog>(editor, "runtimeWindow");
        for (const auto* name : {"runtimeSingle", "runtimeContinuous"}) {
            auto* button = child<QPushButton>(*live, name);
            QVERIFY(!button->isEnabled());
            button->click();
        }
        QVERIFY(controller->runs().empty() && !controller->has_session_work());
        child<QPushButton>(*live, "runtimeBindSources")->click();
        QTRY_VERIFY(editor.findChild<QDialog*>("runtimeDesignerWindow"));
        designer = child<QDialog>(editor, "runtimeDesignerWindow");
        invoke(*designer, "runtimeRemovePending");
        child<QPushButton>(*designer, "runtimeTrial")->click();
        auto* trial = child<QDialog>(*designer, "runtimeTrialWindow");
        child<QPushButton>(*trial, "runtimeSingle")->click();
        QTRY_VERIFY(controller->solution_report() && controller->can_start());
        QCOMPARE(controller->runs().size(), 1u);
        trial->reject();
        child<QPushButton>(*designer, "runtimeUndo")->click();
        QCOMPARE(child<QComboBox>(*designer, "runtimeMissingSources")->count(), 4);
        designer->accept();

        // The saved draft cannot start work, but must still allow an existing series to stop.
        invoke(editor, "runSolutionContinuous");
        QTRY_VERIFY(controller->solution_continuous() && controller->solution_report());
        invoke(editor, "runtimeMode");
        live = child<QDialog>(editor, "runtimeWindow");
        auto* stop = child<QPushButton>(*live, "runtimeContinuous");
        QVERIFY(stop->isEnabled());
        stop->click();
        QTRY_VERIFY(controller->can_start());
        QVERIFY(!stop->isEnabled() && !child<QPushButton>(*live, "runtimeSingle")->isEnabled());
        live->reject();
    }

    void repairs_legacy_status_binding_and_distinguishes_failed_inspection()
    {
        QTemporaryDir scratch;
        QVERIFY(scratch.isValid());
        QSettings settings(scratch.filePath("layout.ini"), QSettings::IniFormat);
        EditorWindow editor(take(make_empty_solution("test")), take(app::make_production_tool_registry()), nullptr, &settings);
        editor.show();
        editor.open_document(fixture(scratch));
        QTRY_VERIFY(!editor.file_busy() && editor.draft().workflows.size() == 3);
        set_entry(editor);
        auto* scene = dynamic_cast<ControlScene*>(child<QGraphicsView>(editor, "workflowCanvas")->scene());
        QVERIFY(scene);
        QVERIFY(scene->edit_draft("要求四个零件", [](Solution& draft) -> Result<std::monostate> {
            auto& blob = draft.workflows.front().nodes.at(1);
            set_source_value(blob, "judge_count_max", ConfigValue::integer(4));
            set_source_value(blob, "judge_count_min", ConfigValue::integer(4));
            return std::monostate{};
        }));
        const auto& flow = editor.draft().workflows.front();
        const QJsonObject bad{{"workflow", QString::fromStdString(flow.id.to_string())},
            {"node", QString::fromStdString(flow.nodes.at(1).id.to_string())}, {"output", "module_status"}};
        const QJsonObject cell{{"kind", 3}, {"title", "OK / NG"}, {"page", 1}, {"x", 2}, {"y", 1},
            {"width", 3}, {"height", 2}, {"commands", 0}, {"source", bad}};
        const auto key = QStringLiteral("runtime/layout/") + QString::fromStdString(editor.draft().id.to_string());
        const auto legacy = QJsonDocument(QJsonObject{{"version", 1}, {"pages", 1}, {"items", QJsonArray{cell}}}).toJson();
        settings.setValue(key, legacy);
        invoke(editor, "runtimeDesigner");
        auto* designer = child<QDialog>(editor, "runtimeDesignerWindow");
        auto* source = child<QComboBox>(*designer, "runtimeSource");
        QVERIFY(source->currentText().contains(QStringLiteral("失效")));
        for (int i = 0; i < source->count(); ++i) {
            QVERIFY(!source->itemText(i).contains("module_status") && !source->itemText(i).contains("count"));
        }
        auto* save = child<QPushButton>(*designer, "runtimeSave");
        save->click();
        QCOMPARE(settings.value(key).toByteArray(), legacy);
        child<QPushButton>(*designer, "runtimeTrial")->click();
        QVERIFY(!designer->findChild<QDialog*>("runtimeTrialWindow"));
        auto* search = child<QLineEdit>(*designer, "runtimeSearch");
        const auto choose = [&](const QString& suffix) {
            search->setText("Blob");
            for (int i = 0; i < source->count(); ++i) {
                if (!source->itemText(i).endsWith(suffix)) { continue; }
                source->setCurrentIndex(i);
                emit source->activated(i);
                return true;
            }
            return false;
        };
        QVERIFY(choose(QStringLiteral("检测判定")));
        const auto add = [&](int row) {
            child<QListWidget>(*designer, "runtimePalette")->setCurrentRow(row);
            child<QPushButton>(*designer, "runtimeInsert")->click();
        };
        add(5);
        QVERIFY(choose(QStringLiteral("执行状态")));
        add(2);
        QVERIFY(choose(QStringLiteral(" · count")));
        add(2);
        QVERIFY(choose(QStringLiteral(" · total_area")));
        add(4);
        save->click();
        const auto repaired = QJsonDocument::fromJson(settings.value(key).toByteArray()).object()["items"].toArray().first().toObject();
        QCOMPARE(repaired["x"].toInt(), 2);
        QCOMPARE(repaired["y"].toInt(), 1);
        QVERIFY(!repaired["source"].toObject().contains("output"));
        designer->accept();
        invoke(editor, "runtimeMode");
        auto* runtime = child<QDialog>(editor, "runtimeWindow");
        const auto results = runtime->findChildren<QLabel*>("runtimeDisplay");
        QCOMPARE(results.size(), 4);
        child<QPushButton>(*runtime, "runtimeSingle")->click();
        QTRY_COMPARE(results.at(0)->text(), QStringLiteral("NG"));
        QCOMPARE(results.at(0)->palette().color(results.at(0)->foregroundRole()), workspace_colors().negative);
        QCOMPARE(results.at(1)->text(), QStringLiteral("成功"));
        QCOMPARE(results.at(1)->palette().color(results.at(1)->foregroundRole()), workspace_colors().text);
        QCOMPARE(results.at(2)->text(), QStringLiteral("3 个"));
        QVERIFY(results.at(3)->text().endsWith(QStringLiteral(" px²")));
        const auto detail = child<QLabel>(*runtime, "runtimeDetail")->text();
        QVERIFY2(detail.contains(QStringLiteral("3 个，要求 4 个")) && detail.contains(QStringLiteral("调用")), qPrintable(detail));
        runtime->reject();
    }

    void product_requires_a_matching_solution_round()
    {
        QTemporaryDir scratch;
        QVERIFY(scratch.isValid());
        QSettings settings(scratch.filePath("layout.ini"), QSettings::IniFormat);
        auto tools = take(app::make_production_tool_registry());
        EditorWindow editor(take(make_empty_solution("test")), tools, nullptr, &settings);
        editor.show();
        editor.open_document(fixture(scratch));
        QTRY_VERIFY(!editor.file_busy() && editor.draft().workflows.size() == 3);
        set_entry(editor);
        auto* scene = dynamic_cast<ControlScene*>(child<QGraphicsView>(editor, "workflowCanvas")->scene());
        QVERIFY(scene);
        using runtime::Kind;
        const auto product = source_key<OutputId>("product");
        const auto id = editor.draft().workflows.front().id;
        const auto before = runtime::runtime_channels(editor.draft(), tools);
        QVERIFY(std::ranges::none_of(before, [](const auto& source) { return source.kind == Kind::Product; }));
        QVERIFY(scene->edit_draft("公开判定", [product](Solution& draft) -> Result<std::monostate> {
            auto& flow = draft.workflows.front();
            flow.interface.outputs.push_back({product, "整件结果", take(system_field_type(SystemField::Judgement)), {}});
            flow.outputs.push_back({product, {flow.id, flow.nodes.at(1).id, SystemField::Judgement, {}}});
            return std::monostate{};
        }));
        const auto channels = runtime::runtime_channels(editor.draft(), tools);
        const auto result = std::ranges::find(channels, Kind::Product, &runtime::Channel::kind);
        QVERIFY(result != channels.end() && result->flow == id && result->port == product);
        const auto flow_button = std::ranges::find_if(channels, [id](const auto& source) {
            return source.kind == Kind::Control && source.flow == id;
        });
        QVERIFY(flow_button != channels.end());
        const runtime::Layout layout{1, {
            {Kind::Product, {}, 1, {0, 0, 4, 2}, *result},
            {Kind::Control, {}, 1, {0, 2, 2, 1}, channels.front(), 0},
            {Kind::Control, {}, 1, {2, 2, 2, 1}, *flow_button, 1}}};
        const auto key = QStringLiteral("runtime/layout/") + QString::fromStdString(editor.draft().id.to_string());
        settings.setValue(key, layout.encode());
        const auto report_text = [&] {
            invoke(editor, "viewSolutionRunReport");
            auto* dialog = child<QDialog>(editor, "solutionRunReportDialog");
            const auto text = dialog->findChild<QPlainTextEdit*>()->toPlainText();
            dialog->close();
            QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
            return text;
        };
        invoke(editor, "runtimeMode");
        auto* view = child<QDialog>(editor, "runtimeWindow");
        auto* display = child<QLabel>(*view, "runtimeDisplay");
        const auto buttons = view->findChildren<QPushButton*>("runtimeSingle");
        QCOMPARE(buttons.size(), 2);
        buttons[0]->click();
        QTRY_COMPARE(display->text(), QStringLiteral("OK"));
        QTRY_VERIFY(buttons[1]->isEnabled());
        auto* controller = child<RunController>(editor, "runController");
        QCOMPARE(controller->runs().size(), 1U);
        controller->set_limits(0, controller->observation_capacity());
        QVERIFY(controller->runs().empty());
        QVERIFY(controller->solution_report() && controller->solution_report()->runs.size() == 1);
        QVERIFY(controller->displayed_workflow(id));
        QCOMPARE(controller->displayed_workflow(id)->identity(), controller->solution_report()->runs.front().identity());
        QTRY_COMPARE(display->text(), QStringLiteral("OK"));
        buttons[1]->click();
        QTRY_VERIFY(controller->can_start() && controller->displayed_workflow(id) &&
            controller->displayed_workflow(id)->identity() != controller->solution_report()->runs.front().identity());
        QVERIFY(controller->runs().empty());
        QTRY_COMPARE(display->text(), QStringLiteral("无同轮整件判定"));
        view->reject();
        // A later layout edit must not change the accepted round's report.
        settings.remove(key);
        const auto ok = report_text();
        QVERIFY2(ok.contains(QStringLiteral("整件判定 · OK")) && ok.contains("product = OK"), qPrintable(ok));
        QVERIFY(scene->edit_draft("要求四个零件", [](Solution& draft) -> Result<std::monostate> {
            auto& blob = draft.workflows.front().nodes.at(1);
            set_source_value(blob, "judge_count_max", ConfigValue::integer(4));
            set_source_value(blob, "judge_count_min", ConfigValue::integer(4));
            return std::monostate{};
        }));
        invoke(editor, "runSolution");
        QTRY_VERIFY(controller->solution_report() && controller->can_start());
        const auto unbound = report_text();
        QVERIFY2(unbound.contains(QStringLiteral("整件判定 · 未配置")) && unbound.contains("product = NG"), qPrintable(unbound));
        settings.setValue(key, layout.encode());
        invoke(editor, "runtimeMode");
        view = child<QDialog>(editor, "runtimeWindow");
        child<QPushButton>(*view, "runtimeSingle")->click();
        QTRY_COMPARE(child<QLabel>(*view, "runtimeDisplay")->text(), QStringLiteral("NG"));
        view->reject();
        const auto ng = report_text();
        QVERIFY2(ng.contains(QStringLiteral("整件判定 · NG")) && ng.contains("product = NG")
            && !ng.contains(QStringLiteral("未配置")), qPrintable(ng));
        QVERIFY(scene->edit_draft("判定 NG 时停止", [](Solution& draft) -> Result<std::monostate> {
            draft.workflows.front().run_policy.stop_on_ng = true;
            return std::monostate{};
        }));
        invoke(editor, "runtimeMode");
        view = child<QDialog>(editor, "runtimeWindow");
        child<QPushButton>(*view, "runtimeContinuous")->click();
        QTRY_VERIFY(controller->can_start() && controller->solution_report() && controller->solution_report()->policy_stop);
        const auto& stopped = *controller->solution_report();
        QCOMPARE(stopped.status, ExecutionStatus::Succeeded);
        QCOMPARE(stopped.policy_stop->reason, WorkflowStopReason::BusinessNG);
        QVERIFY(!controller->solution_continuous() && controller->runs().empty() && controller->displayed_workflow(id));
        const auto retained = *controller->displayed_workflow(id);
        QCOMPARE(retained.identity(), stopped.runs.front().identity());
        const auto progress = take(retained.inspect());
        QVERIFY(progress.nodes.at(1).invocation);
        QCOMPARE(take(retained.lookup(*progress.nodes.at(1).invocation)).value().data().judgement, Judgement::NG);
        QVERIFY(progress.nodes.at(2).skip_reason == NodeSkipReason::BusinessNG);
        QTRY_VERIFY(child<QLabel>(*view, "runtimeActivity")->text().contains(QStringLiteral("因 NG 停止")));
        QTRY_COMPARE(child<QLabel>(*view, "runtimeDisplay")->text(), QStringLiteral("无同轮整件判定"));
        view->reject();
        const auto early = report_text();
        QVERIFY2(early.contains(QStringLiteral("因 NG 停止")) && !early.contains(QStringLiteral("整件判定 · OK"))
            && !early.contains(QStringLiteral("整件判定 · NG")), qPrintable(early));
        QVERIFY(scene->edit_draft("关闭判定和依赖判定的存图", [](Solution& draft) -> Result<std::monostate> {
            draft.workflows.front().run_policy.stop_on_ng = false;
            auto& nodes = draft.workflows.front().nodes;
            set_source_value(nodes.at(1), "judge_count_enabled", ConfigValue::boolean(false));
            set_source_value(nodes.at(2), "save_enabled", ConfigValue::boolean(false));
            return std::monostate{};
        }));
        invoke(editor, "runSolution");
        QTRY_VERIFY(controller->can_start() && controller->solution_report());
        const auto undecided = report_text();
        QVERIFY2(undecided.contains(QStringLiteral("整件判定 · 未判定")), qPrintable(undecided));
    }

    void invalid_graph_does_not_publish()
    {
        auto tools = take(app::make_production_tool_registry());
        RunController controller(tools);
        auto document = take(infrastructure::load_solution(sample(), tools));
        std::optional<Diagnostic> rejected;
        connect(&controller, &RunController::operation_failed, &controller,
            [&](const Diagnostic& failure) { rejected = failure; });
        controller.start_solution(document.solution(), RunDocument{document}, {}, true);
        QTRY_VERIFY(rejected && controller.can_start());
        QVERIFY(controller.runs().empty() && !controller.solution_report() && !controller.solution_continuous());
        QVERIFY(!take(controller.shared_preview()).has_value());
    }

    void current_flows_survive_history_eviction()
    {
        QTemporaryDir scratch;
        QVERIFY(scratch.isValid());
        auto tools = take(app::make_production_tool_registry());
        auto document = take(infrastructure::load_solution(fixture(scratch), tools));
        auto draft = document.solution();
        draft.format_version = solution_graph_manifest_version;
        const auto first = draft.workflows.front().id;
        const auto second = take(IdFactory::generate<WorkflowId>());
        set_source_value(draft.workflows.front().nodes.at(2), "save_enabled", ConfigValue::boolean(false));
        auto source = draft.workflows.front().nodes.front();
        source.id = take(IdFactory::generate<NodeId>());
        draft.workflows.push_back(Workflow{second, "Second source",
            {take(SchemaIdFactory::parse<SchemaId>("second.source")), 1}, {source}, {}, {}, {source.id}});
        draft.graph = SolutionGraph{{first, second}, {}, {}};
        RunController controller(tools);
        controller.set_limits(1, controller.observation_capacity());
        controller.start_solution(draft, RunDocument{document}, {});
        QTRY_VERIFY(controller.can_start());
        QVERIFY(controller.solution_report());
        QCOMPARE(controller.solution_report()->status, ExecutionStatus::Succeeded);
        QCOMPARE(controller.solution_report()->runs.size(), 2U);
        QCOMPARE(controller.runs().size(), 1U);
        controller.set_limits(0, controller.observation_capacity());
        QVERIFY(controller.runs().empty());
        for (const auto& run : controller.solution_report()->runs) {
            const auto displayed = controller.displayed_workflow(run.identity().workflow);
            QVERIFY(displayed);
            QCOMPARE(displayed->identity(), run.identity());
        }
        draft.workflows.back().enabled = false;
        controller.start_solution(draft, RunDocument{document}, {});
        QTRY_VERIFY(controller.can_start());
        QVERIFY(controller.solution_report() && controller.solution_report()->runs.size() == 1);
        QCOMPARE(controller.solution_report()->skipped, std::vector<WorkflowId>{second});
        QVERIFY(controller.displayed_workflow(first));
        QVERIFY(!controller.displayed_workflow(second));
        QVERIFY(controller.clear_retained_results());
        QVERIFY(!controller.solution_report() && controller.displayed_runs().empty());
    }

    void continuous_history_is_bounded()
    {
        QTemporaryDir scratch;
        QVERIFY(scratch.isValid());
        auto tools = take(app::make_production_tool_registry());
        auto document = take(infrastructure::load_solution(fixture(scratch), tools));
        auto draft = document.solution();
        draft.format_version = solution_graph_manifest_version;
        draft.graph = SolutionGraph{{draft.workflows.front().id}, {}, {}};
        set_source_value(draft.workflows.front().nodes.at(2), "save_enabled", ConfigValue::boolean(false));
        const int target = std::clamp(qEnvironmentVariableIntValue("VISIONPRO_SERIES_ROUNDS"), 6, 5000);
        int rounds{};
        std::optional<SnapshotIdentity> capture;
        bool consistent = true;
        RunController controller(tools);
        controller.set_limits(16, controller.observation_capacity());
        connect(&controller, &RunController::snapshot_published, &controller, [&](const SnapshotIdentity& snapshot) {
            const auto& report = controller.solution_report();
            if (!capture) { capture = snapshot; }
            ++rounds;
            const auto current = controller.displayed_workflow(draft.workflows.front().id);
            consistent &= report && report->status == ExecutionStatus::Succeeded && report->runs.size() == 1 &&
                report->sequence == static_cast<std::uint64_t>(rounds) && *capture == snapshot &&
                current && current->identity() == report->runs.front().identity() &&
                controller.displayed_runs().size() == 1 && controller.runs().size() <= 17;
            if (!consistent || rounds == target) { controller.stop_continuous_solution(); }
        });
        controller.start_solution(draft, RunDocument{document}, {}, true);
        QTRY_VERIFY_WITH_TIMEOUT(controller.can_start(), 8000 + target * 300);
        QVERIFY(consistent);
        QCOMPARE(rounds, target);
        QCOMPARE(controller.runs().size(), static_cast<std::size_t>(std::min(16, target)));
        QVERIFY(controller.clear_retained_results());
        QVERIFY(controller.runs().empty() && controller.displayed_runs().empty() && !controller.solution_report());
    }

    void solution_series_observes_independent_intervals()
    {
        using namespace std::chrono;
        QTemporaryDir scratch;
        QVERIFY(scratch.isValid());
        const auto tools = take(app::make_production_tool_registry());
        const auto document = take(infrastructure::load_solution(fixture(scratch), tools));
        auto draft = document.solution();
        draft.format_version = solution_graph_manifest_version;
        const auto a = draft.workflows.front().id;
        const auto b = take(IdFactory::generate<WorkflowId>());
        auto source = draft.workflows.front().nodes.front();
        source.id = take(IdFactory::generate<NodeId>());
        draft.workflows.push_back(Workflow{b, "第二入口", {source_key<SchemaId>("second.source"), 1},
            {source}, {}, {}, {source.id}});
        draft.graph = SolutionGraph{{a, b}, {}, {}};
        set_source_value(draft.workflows.front().nodes.at(2), "save_enabled", ConfigValue::boolean(false));
        draft.workflows.front().run_policy.interval_ms = 300;
        draft.workflows.back().run_policy.interval_ms = 50;
        std::vector<SolutionRunReport> rounds;
        RunController controller(tools);
        connect(&controller, &RunController::snapshot_published, &controller, [&] {
            rounds.push_back(*controller.solution_report());
            if (rounds.size() == 2) { controller.stop_continuous_solution(); }
        });
        const auto start = steady_clock::now();
        controller.start_solution(draft, RunDocument{document}, {}, true);
        QTRY_VERIFY(controller.can_start());
        QCOMPARE(rounds.size(), 2u);
        for (const auto& round : rounds) {
            QCOMPARE(round.status, ExecutionStatus::Succeeded);
            QCOMPARE(round.runs.size(), 2u);
        }
        QCOMPARE(rounds.back().runs.front().identity().workflow, b);
        const auto began = [](const RunHandle& run) { return take(run.inspect()).started_at.value(); };
        QVERIFY(began(rounds.back().runs.front()) >= start + 100ms);
        QVERIFY(began(rounds.back().runs.front()) >= began(rounds.front().runs.back()) + 50ms);
        QVERIFY(began(rounds.back().runs.back()) >= began(rounds.front().runs.front()) + 300ms);
    }

    void solution_interval_wait_can_cancel_restart_and_retire()
    {
        QTemporaryDir scratch;
        QVERIFY(scratch.isValid());
        const auto tools = take(app::make_production_tool_registry());
        const auto document = take(infrastructure::load_solution(fixture(scratch), tools));
        auto draft = document.solution();
        draft.format_version = solution_graph_manifest_version;
        auto& flow = draft.workflows.front();
        draft.graph = SolutionGraph{{flow.id}, {}, {}};
        flow.run_policy.interval_ms = WorkflowRunPolicy::max_ms;
        set_source_value(flow.nodes.at(2), "save_enabled", ConfigValue::boolean(false));
        RunController controller(tools);
        controller.start_solution(draft, RunDocument{document}, {}, true);
        QTRY_VERIFY(controller.solution_report() && controller.can_cancel_solution());
        QCOMPARE(controller.solution_report()->runs.size(), 1u);
        controller.cancel_solution();
        QTRY_VERIFY(controller.can_start());
        QVERIFY(controller.solution_report());
        QCOMPARE(controller.solution_report()->status, ExecutionStatus::Cancelled);
        QCOMPARE(controller.solution_report()->skipped, std::vector<WorkflowId>{flow.id});
        QVERIFY(!controller.displayed_workflow(flow.id) && !controller.solution_continuous());

        controller.start_solution(draft, RunDocument{document}, {}, true);
        QTRY_VERIFY(controller.solution_report() && controller.can_cancel_solution());
        QCOMPARE(controller.solution_report()->status, ExecutionStatus::Succeeded);
        QCOMPARE(controller.solution_report()->runs.size(), 1u);
        controller.reset_document();
        QTRY_VERIFY(controller.can_start() && !controller.has_session_work());
        QVERIFY(!controller.solution_report() && controller.runs().empty() && !controller.solution_continuous());
    }

    void continuous_republishes_only_at_round_boundary()
    {
        QTemporaryDir scratch;
        QVERIFY(scratch.isValid());
        auto tools = take(app::make_production_tool_registry());
        auto document = take(infrastructure::load_solution(fixture(scratch), tools));
        auto draft = document.solution();
        draft.format_version = solution_graph_manifest_version;
        draft.graph = SolutionGraph{{draft.workflows.front().id}, {}, {}};
        std::vector<SolutionRunReport> rounds;
        std::uint64_t generation{};
        RunController controller(tools);
        connect(&controller, &RunController::snapshot_published, &controller,
            [&] { rounds.push_back(*controller.solution_report()); });
        controller.set_current_solution([&](std::uint64_t previous)
            -> std::optional<std::pair<Solution, RunDocument>> {
            if (previous == generation) { return {}; }
            return std::pair{draft, RunDocument{document, {}, {}, generation}};
        });
        controller.start_solution(draft, RunDocument{document}, {}, true);
        // The first round already owns its draft. Edit before returning to the event loop.
        set_source_value(draft.workflows.front().nodes.at(1), "area_min", take(ConfigValue::real(25)));
        draft.layouts.front().nodes.at(1).x += 10;
        ++generation;
        QTRY_VERIFY(!rounds.empty());
        const auto first = rounds.front();
        QCOMPARE(first.status, ExecutionStatus::Succeeded);
        const auto blob = draft.workflows.front().nodes.at(1).id;
        const auto judge = [&](const RunHandle& run) {
            const auto state = take(run.inspect());
            const auto found = std::ranges::find(state.nodes, blob, &RunNodeProgress::node);
            if (found == state.nodes.end() || !found->invocation) { return Judgement::NotEvaluated; }
            return take(run.lookup(*found->invocation)).value().data().judgement;
        };
        QCOMPARE(judge(first.runs.front()), Judgement::OK);
        // A second start must not replace the active series or reopen its session.
        controller.start_solution(draft, RunDocument{document}, {}, true);
        QVERIFY(controller.solution_report());
        QTRY_VERIFY(rounds.size() >= 2);
        const auto changed = rounds.at(1);
        QCOMPARE(changed.status, ExecutionStatus::Succeeded);
        QCOMPARE(changed.sequence, first.sequence + 1);
        QVERIFY(changed.snapshot != first.snapshot);
        QVERIFY(changed.snapshot.session == first.snapshot.session);
        QCOMPARE(judge(first.runs.front()), Judgement::OK);
        QCOMPARE(judge(changed.runs.front()), Judgement::NG);
        QTRY_VERIFY(controller.solution_report()->sequence > changed.sequence);
        QVERIFY(controller.solution_report()->snapshot == changed.snapshot);
        controller.stop_continuous_solution();
        QTRY_VERIFY(controller.can_start());
        const auto final_round = controller.solution_report()->sequence;
        QTest::qWait(150);
        QCOMPARE(controller.solution_report()->sequence, final_round);
    }

    void continuous_stops_before_incompatible_publication_data()
    {
        QTest::addColumn<QString>("change");
        for (const auto* name : {"tool", "version", "public-input", "device", "send", "signal", "result-variable", "save",
                "interval", "stop-on-ng", "workflow-timeout"}) {
            QTest::newRow(name) << QString::fromLatin1(name);
        }
    }

    void continuous_stops_before_incompatible_publication()
    {
        QFETCH(QString, change);
        QTemporaryDir scratch;
        QVERIFY(scratch.isValid());
        auto tools = take(app::make_production_tool_registry());
        auto document = take(infrastructure::load_solution(fixture(scratch), tools));
        auto draft = document.solution();
        auto& flow = draft.workflows.front();
        draft.format_version = solution_graph_manifest_version;
        draft.graph = SolutionGraph{{flow.id}, {}, {}};
        const auto endpoint = [](int port) {
            return take(infrastructure::communication_config("127.0.0.1", port, 1,
                infrastructure::CommunicationSettings{false, false}, {}, std::vector<std::uint8_t>{10}));
        };
        const auto device = take(IdFactory::generate<ResourceId>());
        draft.resources.push_back({device, "Offline", ResourceKind::Device,
            DeviceResource{take(SchemaIdFactory::parse<SchemaId>("visionpro.tcp")), endpoint(16111)}});
        draft.send_definitions.push_back({take(IdFactory::generate<SendDefinitionId>()), "Result", device, "{result:int}"});
        const auto variable = take(IdFactory::generate<VariableId>());
        draft.variables.push_back({variable, "Count", DataType::integer(), ConfigValue::integer(0)});

        std::optional<Diagnostic> failure;
        int published = 0;
        RunController controller(tools);
        connect(&controller, &RunController::operation_failed, &controller, [&](const Diagnostic& d) { failure = d; });
        connect(&controller, &RunController::snapshot_published, &controller, [&] { ++published; });
        controller.set_current_solution([&](std::uint64_t previous) -> std::optional<std::pair<Solution, RunDocument>> {
            if (previous) { return {}; }
            return std::pair{draft, RunDocument{document, {}, {}, 1}};
        });
        controller.start_solution(draft, RunDocument{document}, {}, true);
        auto& blob = flow.nodes.at(1);
        auto& tool = std::get<ToolConfiguration>(blob.configuration);
        if (change == "tool") { tool.type = take(SchemaIdFactory::parse<ToolTypeId>("visionpro.logic.format")); }
        else if (change == "version") { ++tool.config_version; }
        else if (change == "interval") { flow.run_policy.interval_ms = 50; }
        else if (change == "stop-on-ng") { flow.run_policy.stop_on_ng = true; }
        else if (change == "workflow-timeout") { flow.run_policy.timeout_ms = 1500; }
        else if (change == "public-input") {
            flow.interface.inputs.push_back({take(SchemaIdFactory::parse<InputId>("batch")), "Batch",
                DataType::integer(), false, ConfigValue::integer(1)});
        } else if (change == "device") {
            std::get<DeviceResource>(draft.resources.back().location).configuration = endpoint(16112);
        } else if (change == "send") { draft.send_definitions.front().pattern = "new={result:int}"; }
        else if (change == "signal") {
            draft.communication_signals.push_back({take(IdFactory::generate<CommunicationSignalId>()), "Pulse",
                false, device, HeartbeatSignal{}, TcpSignalPayload{{1}}});
        } else if (change == "result-variable") {
            blob.result_variables.push_back({take(SchemaIdFactory::parse<OutputId>("count")), VariableScope::Global, variable});
        } else if (change == "save") {
            set_source_value(flow.nodes.back(), "save_enabled", ConfigValue::boolean(false));
        } else { QFAIL("Unknown draft edit"); }

        QTRY_VERIFY(failure || published > 1 || !controller.solution_continuous());
        QVERIFY(failure && failure->code == ErrorCode::InvalidState && !failure->message.empty());
        QVERIFY(!controller.solution_continuous() && controller.can_start());
        QCOMPARE(published, 1);
        QVERIFY(controller.solution_report() && controller.solution_report()->status == ExecutionStatus::Succeeded);
        QCOMPARE(controller.runs().size(), 1u);
    }

    void inspection_station_import_and_continuous()
    {
        WSADATA data{};
        QCOMPARE(WSAStartup(MAKEWORD(2, 2), &data), 0);
        const auto cleanup = qScopeGuard([] { WSACleanup(); });
        test::loopback::Listener listener;
        QTemporaryDir scratch;
        QVERIFY(scratch.isValid());
        const auto directory = std::filesystem::path(scratch.path().toStdU16String());
        const auto station = sample().parent_path() / "inspection-station";
        test_station::prepare_copy(station, directory, 0, ntohs(listener.address.sin_port));
        const auto file = QString::fromStdU16String((station / "runtime.json").u16string());
        auto tools = take(app::make_production_tool_registry());
        {
            QSettings settings(scratch.filePath("layout.ini"), QSettings::IniFormat);
            EditorWindow editor(take(make_empty_solution("test")), tools, nullptr, &settings);
            editor.show();
            editor.open_document(directory);
            auto* controller = child<RunController>(editor, "runController");
            QTRY_VERIFY(!editor.file_busy() && editor.draft().workflows.size() == 1 && controller->can_start());
            const auto key = QStringLiteral("runtime/layout/") + QString::fromStdString(editor.draft().id.to_string());
            QVERIFY(!settings.contains(key));
            invoke(editor, "runtimeDesigner");
            auto* designer = child<QDialog>(editor, "runtimeDesignerWindow");
            const bool previous = QCoreApplication::testAttribute(Qt::AA_DontUseNativeDialogs);
            QCoreApplication::setAttribute(Qt::AA_DontUseNativeDialogs);
            QTimer::singleShot(0, designer, [file] {
                auto* picker = qobject_cast<QFileDialog*>(QApplication::activeModalWidget());
                QVERIFY(picker);
                QTimer::singleShot(2500, picker, &QDialog::reject);
                picker->selectFile(file);
                QMetaObject::invokeMethod(picker, "accept", Qt::QueuedConnection);
            });
            child<QPushButton>(*designer, "runtimeImport")->click();
            QCoreApplication::setAttribute(Qt::AA_DontUseNativeDialogs, previous);
            QTRY_VERIFY(child<QPushButton>(*designer, "runtimeUndo")->isEnabled());
            QVERIFY(!settings.contains(key));
            child<QPushButton>(*designer, "runtimePreview")->click();
            auto* preview = child<QDialog>(*designer, "runtimePreviewWindow");
            QCOMPARE(preview->findChildren<QLabel*>("runtimeDisplay").size(), 9);
            QVERIFY(!child<QPushButton>(*preview, "runtimeSingle")->isEnabled());
            QVERIFY(!child<QPushButton>(*preview, "runtimeContinuous")->isEnabled());
            preview->reject();
            child<QPushButton>(*designer, "runtimeSave")->click();
            QFile original(file);
            QVERIFY(original.open(QIODevice::ReadOnly));
            QCOMPARE(QJsonDocument::fromJson(settings.value(key).toByteArray()), QJsonDocument::fromJson(original.readAll()));
            designer->accept();
            QVERIFY(controller->runs().empty() && !controller->solution_report());
            QVERIFY(!QDir(scratch.filePath("results")).exists());
        }
        // Opening a managed station may connect. Preview and saving must not send a business message.
        while (listener.has_client()) {
            const auto peer = listener.accept_client();
            char byte{};
            QCOMPARE(recv(peer.value, &byte, 1, 0), 0);
        }
        QSettings reopened(scratch.filePath("layout.ini"), QSettings::IniFormat);
        EditorWindow editor(take(make_empty_solution("test")), tools, nullptr, &reopened);
        editor.show();
        editor.open_document(directory);
        auto* controller = child<RunController>(editor, "runController");
        QTRY_VERIFY(!editor.file_busy() && editor.draft().workflows.size() == 1 && controller->can_start());
        invoke(editor, "runtimeMode");
        auto* view = child<QDialog>(editor, "runtimeWindow");
        view->resize(1280, 720);
        auto* once = child<QPushButton>(*view, "runtimeSingle");
        auto* repeat = child<QPushButton>(*view, "runtimeContinuous");
        QVERIFY(once->isEnabled() && repeat->isEnabled());
        QTRY_COMPARE(station_cell(*view, "整件判定")->text(), QStringLiteral("等待首次运行"));
        once->setFocus();
        QTest::keyClick(once, Qt::Key_Tab);
        QCOMPARE(view->focusWidget(), repeat);
        QTRY_VERIFY(repeat->hasFocus());
        capture_station(*view, "ready");
        QTest::keyClick(repeat, Qt::Key_Space);
        QTRY_VERIFY_WITH_TIMEOUT(controller->solution_report() && controller->can_start(), 12000);
        QVERIFY(!controller->solution_continuous());
        QCOMPARE(controller->runs().size(), 6u);
        QByteArray wire;
        for (int i = 0; i < 6; ++i) {
            const auto& run = controller->runs().at(i);
            const auto result = take(run.public_result());
            const auto* part = station_value(result, "part_id").as_string();
            const auto* product = station_value(result, "product").as_enum();
            const auto* message = station_value(result, "message").as_string();
            QVERIFY(part && product && message);
            QCOMPARE(QString::fromUtf8(*part), QStringLiteral("P000%1").arg(i + 1));
            QCOMPARE(product->text(), std::string_view(i == 0 || i == 5 ? "OK" : "NG"));
            QCOMPARE(take(run.inspect()).end_continuous, i == 5);
            wire += QByteArray::fromStdString(*message);
        }
        check_station_wire(listener, wire);
        QTRY_COMPARE(station_cell(*view, "工件号")->text(), QStringLiteral("P0006"));
        QCOMPARE(station_cell(*view, "整件判定")->text(), QStringLiteral("OK"));
        QCOMPARE(QDir(scratch.filePath("results/OK")).entryList({"*.png"}, QDir::Files).size(), 2);
        QCOMPARE(QDir(scratch.filePath("results/NG")).entryList({"*.png"}, QDir::Files).size(), 4);
        capture_station(*view, "continuous");
        QCOMPARE(view->size(), QSize(1280, 720));
        check_station_layout(*view);
        auto* verdict = station_cell(*view, "整件判定");
        auto enlarged = verdict->font();
        enlarged.setPointSizeF(enlarged.pointSizeF() * 1.25);
        verdict->setFont(enlarged);
        const auto required = verdict->fontMetrics().size(Qt::TextSingleLine, verdict->text());
        QTRY_VERIFY(verdict->width() >= required.width() && verdict->height() >= required.height());
        view->reject();
    }

    void inspection_station_batches()
    {
        WSADATA data{};
        QCOMPARE(WSAStartup(MAKEWORD(2, 2), &data), 0);
        const auto cleanup = qScopeGuard([] { WSACleanup(); });
        test::loopback::Listener listener;
        QTemporaryDir scratch;
        QVERIFY(scratch.isValid());
        const auto station = sample().parent_path() / "inspection-station";
        const auto directory = std::filesystem::path(scratch.path().toStdU16String());
        test_station::prepare_copy(station, directory, 0, ntohs(listener.address.sin_port));
        const auto cases = station_cases();
        QCOMPARE(cases.size(), 6);
        QByteArray expected;
        for (const auto& row : cases) { expected += station_message(row.toObject()); }
        auto tools = take(app::make_production_tool_registry());
        QSettings settings(scratch.filePath("layout.ini"), QSettings::IniFormat);
        EditorWindow editor(take(make_empty_solution("test")), tools, nullptr, &settings);
        editor.show();
        editor.open_document(directory);
        auto* controller = child<RunController>(editor, "runController");
        QTRY_VERIFY(!editor.file_busy() && editor.draft().workflows.size() == 1 && controller->can_start());
        controller->set_limits(cases.size(), controller->observation_capacity());
        QFile layout(QString::fromStdU16String((station / "runtime.json").u16string()));
        QVERIFY(layout.open(QIODevice::ReadOnly));
        settings.setValue(QStringLiteral("runtime/layout/") + QString::fromStdString(editor.draft().id.to_string()), layout.readAll());
        invoke(editor, "runtimeMode");
        auto* view = child<QDialog>(editor, "runtimeWindow");
        view->resize(1440, 800);
        auto* repeat = child<QPushButton>(*view, "runtimeContinuous");
        QTRY_VERIFY(repeat->isEnabled() && listener.has_client());
        const auto peer = listener.accept_client();
        QCOMPARE(pending_bytes(peer), 0ul);
        QSet<quint64> runs;
        QSet<QString> receipts;
        const QDir results(scratch.filePath("results"));
        std::optional<SnapshotIdentity> previous_batch;
        const auto& flow = editor.draft().workflows.front();
        const runtime::Channel image{runtime::Kind::Image, {}, flow.id, flow.nodes.at(4).id,
            take(SchemaIdFactory::parse<OutputId>("image"))};
        // Reuse the same live session, TCP stream and archive. Only an explicit click starts each new batch.
        for (int batch = 1; batch <= 20; ++batch) {
            QTRY_VERIFY(repeat->isEnabled());
            repeat->click();
            QVERIFY(controller->solution_continuous());
            QTRY_VERIFY_WITH_TIMEOUT(controller->solution_report() && controller->can_start(), 12000);
            const auto& report = *controller->solution_report();
            QCOMPARE(report.status, ExecutionStatus::Succeeded);
            QCOMPARE(report.sequence, static_cast<quint64>(batch * cases.size()));
            // Each explicit start publishes the draft. Its six rounds must share that new snapshot.
            if (previous_batch) {
                QCOMPARE(report.snapshot.session, previous_batch->session);
                QVERIFY(report.snapshot.snapshot.value() > previous_batch->snapshot.value());
            }
            previous_batch = report.snapshot;
            QCOMPARE(controller->runs().size(), 6u);
            for (int i = 0; i < cases.size(); ++i) {
                const auto row = cases[i].toObject();
                const auto& run = controller->runs().at(i);
                QCOMPARE(run.identity().snapshot, report.snapshot);
                QVERIFY(!runs.contains(run.identity().run.value()));
                runs.insert(run.identity().run.value());
                const auto progress = take(run.inspect());
                QVERIFY(progress.quiescent && progress.status == ExecutionStatus::Succeeded);
                QCOMPARE(progress.end_continuous, i == cases.size() - 1);
                QCOMPARE(progress.nodes.size(), 6u);
                QCOMPARE(progress.call_order.size(), 6u);
                for (const auto& node : progress.nodes) {
                    QVERIFY(node.invocation && node.status == ExecutionStatus::Succeeded);
                    QCOMPARE(node.attempts.size(), 1u);
                }
                const auto values = take(run.public_result());
                const auto part = row["part_id"].toString();
                const auto product = row["product"].toString();
                const auto* id = station_value(values, "part_id").as_string();
                const auto* verdict = station_value(values, "product").as_enum();
                const auto* count = station_value(values, "count").as_int64();
                const auto* area = station_value(values, "area").as_float64();
                const auto* message = station_value(values, "message").as_string();
                QVERIFY(id && verdict && count && area && message);
                QCOMPARE(QString::fromUtf8(*id), part);
                QCOMPARE(QString::fromUtf8(verdict->text()), product);
                QCOMPARE(*count, row["count"].toInt());
                QCOMPARE(*area, row["area"].toDouble());
                QCOMPARE(QByteArray::fromStdString(*message), station_message(row));
                const auto sent = take(run.lookup(*progress.nodes.back().invocation));
                QVERIFY(sent);
                const auto* sent_count = station_output(*sent, "sent_count").as_int64();
                const auto* skipped = station_output(*sent, "skipped_count").as_int64();
                QVERIFY(sent_count && *sent_count == 1 && skipped && *skipped == 0);
                const auto archive = take(run.lookup(*progress.nodes.at(4).invocation));
                QVERIFY(archive);
                const QDir folder(station_text(*archive, "rendered_path"));
                const auto name = station_text(*archive, "rendered_name");
                QCOMPARE(folder, QDir(scratch.filePath("results/" + product)));
                QVERIFY(name.startsWith(part + "-" + product + "-") && name.endsWith(".png"));
                const auto path = product + "/" + name;
                QVERIFY2(!receipts.contains(path), qPrintable(path));
                receipts.insert(path);
                const QImage saved(results.filePath(path));
                QCOMPARE(saved.size(), QSize(640, 480));
                QCOMPARE(saved.convertToFormat(QImage::Format_RGB888),
                         runtime::read_visual(image, run).image.convertToFormat(QImage::Format_RGB888));
            }
            QTRY_COMPARE(station_cell(*view, "工件号")->text(), QStringLiteral("P0006"));
            QCOMPARE(station_cell(*view, "整件判定")->text(), QStringLiteral("OK"));
            QTest::qWait(150); // Cross the next 100 ms scheduling interval before counting all effects.
            QVERIFY(controller->can_start() && !listener.has_client());
            QCOMPARE(pending_bytes(peer), static_cast<u_long>(expected.size()));
            std::vector<std::uint8_t> bytes(expected.size());
            test::loopback::receive(peer, bytes);
            const QByteArray received(reinterpret_cast<const char*>(bytes.data()), bytes.size());
            QCOMPARE(received, expected);
            const auto actual = station_archives(results);
            QCOMPARE(actual.size(), batch * cases.size());
            QCOMPARE(actual, receipts);
            qInfo() << "batch" << batch << "runs" << runs.size() << "PNG" << actual.size()
                    << "TCP frames" << received.count("\r\n") << "bytes" << received.size() << "DPR" << view->devicePixelRatioF();
        }
        QCOMPARE(runs.size(), 120);
        QCOMPARE(receipts.size(), 120);
        QCOMPARE(view->size(), QSize(1440, 800));
        check_station_layout(*view);
        capture_station(*view, "batch-20");
        view->reject();
        QTest::qWait(150);
        QCOMPARE(pending_bytes(peer), 0ul);
        QVERIFY(!listener.has_client());
        QCOMPARE(station_archives(results), receipts);
        QCOMPARE(controller->solution_report()->sequence, 120u);
    }

    void inspection_station_matches_cli_data()
    {
        QTest::addColumn<int>("index");
        for (int i = 0; i < 6; ++i) { QTest::newRow(qPrintable(QStringLiteral("P000%1").arg(i + 1))) << i; }
    }

    void inspection_station_matches_cli()
    {
        QFETCH(int, index);
        WSADATA data{};
        QCOMPARE(WSAStartup(MAKEWORD(2, 2), &data), 0);
        const auto cleanup = qScopeGuard([] { WSACleanup(); });
        const auto station = sample().parent_path() / "inspection-station";
        const auto cli = test_station::run_cli(station, index);
        QCOMPARE(cli.part, QStringLiteral("P000%1").arg(index + 1));

        test::loopback::Listener listener;
        QTemporaryDir scratch;
        QVERIFY(scratch.isValid());
        const auto directory = std::filesystem::path(scratch.path().toStdU16String());
        test_station::prepare_copy(station, directory, index, ntohs(listener.address.sin_port));
        auto tools = take(app::make_production_tool_registry());
        QSettings settings(scratch.filePath("layout.ini"), QSettings::IniFormat);
        EditorWindow editor(take(make_empty_solution("test")), tools, nullptr, &settings);
        editor.show();
        editor.open_document(directory);
        auto* controller = child<RunController>(editor, "runController");
        QTRY_VERIFY(!editor.file_busy() && editor.draft().workflows.size() == 1 && controller->can_start());
        QFile file(QString::fromStdU16String((station / "runtime.json").u16string()));
        QVERIFY(file.open(QIODevice::ReadOnly));
        const auto bytes = file.readAll();
        const auto layout = runtime::decode_layout(bytes, runtime::runtime_channels(editor.draft(), tools));
        QVERIFY(layout && layout->items.size() == 10 && !layout->missing_sources());
        const auto image = std::ranges::find(layout->items, runtime::Kind::Image, &runtime::Item::kind);
        QVERIFY(image != layout->items.end() && image->channel && image->channel->port);
        const auto& flow = editor.draft().workflows.front();
        QCOMPARE(image->channel->node, flow.nodes.at(4).id);
        QCOMPARE(image->channel->port->text(), std::string_view("image"));
        settings.setValue(QStringLiteral("runtime/layout/") + QString::fromStdString(editor.draft().id.to_string()), bytes);
        invoke(editor, "runtimeMode");
        auto* view = child<QDialog>(editor, "runtimeWindow");
        view->resize(1440, 800);
        check_monitor_colors(*view);
        const auto* viewport = station_cell(*view, "检测标注图");
        QCOMPARE(viewport->palette().color(viewport->backgroundRole()), workspace_colors().canvas);
        auto* single = child<QPushButton>(*view, "runtimeSingle");
        QVERIFY(single->isEnabled() && controller->runs().empty());
        QTest::mouseClick(single, Qt::LeftButton);
        QTRY_VERIFY_WITH_TIMEOUT(controller->solution_report() && controller->can_start(), 8000);
        const auto& report = *controller->solution_report();
        QCOMPARE(report.status, ExecutionStatus::Succeeded);
        QCOMPARE(report.runs.size(), 1u);
        const auto& run = report.runs.front();
        const auto result = take(run.public_result());
        QCOMPARE(result.outputs.size(), 5u);
        const auto* part = station_value(result, "part_id").as_string();
        const auto* product = station_value(result, "product").as_enum();
        const auto* count = station_value(result, "count").as_int64();
        const auto* area = station_value(result, "area").as_float64();
        const auto* message = station_value(result, "message").as_string();
        QVERIFY(part && product && count && area && message);
        QCOMPARE(QString::fromUtf8(*part), cli.part);
        QCOMPARE(QString::fromUtf8(product->text()), cli.product);
        QCOMPARE(*count, cli.count);
        QCOMPARE(*area, cli.area);
        QCOMPARE(QByteArray::fromStdString(*message), cli.message);
        check_station_wire(listener, cli.message);

        QTRY_COMPARE(station_cell(*view, "工件号")->text(), cli.part);
        auto* verdict = station_cell(*view, "整件判定");
        QCOMPARE(verdict->text(), cli.product);
        QCOMPARE(verdict->palette().color(verdict->foregroundRole()), workspace_colors().surface);
        const auto verdict_background = verdict->parentWidget()->palette().color(QPalette::Base);
        QCOMPARE(verdict_background, cli.product == "OK" ? workspace_colors().positive : workspace_colors().negative);
        QVERIFY(text_contrast(verdict->palette().color(verdict->foregroundRole()), verdict_background) >= 4.5);
        QVERIFY(child<QLabel>(*view, "runtimeOrigin")->text().contains(QStringLiteral("快照")));
        QVERIFY(verdict->accessibleDescription().contains(QStringLiteral("调用")));
        QCOMPARE(station_cell(*view, "有效数量")->text(), QString::number(cli.count) + " 个");
        QCOMPARE(station_cell(*view, "总面积")->text(), QString::number(cli.area) + " px²");
        for (const auto* name : {"图像采集", "标注存图", "TCP 发送"}) {
            QCOMPARE(station_cell(*view, name)->text(), QStringLiteral("成功"));
        }
        // Compare the source supplied to the image cell before display scaling, and the two decoded archives.
        const auto visual = runtime::read_visual(*image->channel, run);
        QVERIFY(visual.invocation);
        QCOMPARE(visual.image.convertToFormat(QImage::Format_RGB888), cli.image);
        const auto archive = take(run.lookup(visual.invocation.value()));
        QVERIFY(archive);
        const QDir folder(station_text(*archive, "rendered_path"));
        QCOMPARE(folder, QDir(scratch.filePath("results/" + cli.product)));
        const auto name = station_text(*archive, "rendered_name");
        QCOMPARE(station_cell(*view, "已保存文件")->text(), name);
        QVERIFY(name.startsWith(cli.part + "-" + cli.product + "-"));
        QCOMPARE(QImage(folder.filePath(name)).convertToFormat(QImage::Format_RGB888), cli.image);
        check_station_layout(*view);
        qInfo().noquote() << cli.part << cli.product << "count" << cli.count << "area" << cli.area
                          << "TCP bytes" << cli.message.size() << "RGB pixels matched" << cli.image.width() * cli.image.height();
        capture_station(*view, cli.part);
        if (index == 0) {
            // A fault after a good tray must also clear the on-screen product and annotation.
            const auto& resources = editor.draft().resources;
            const auto sequence = std::ranges::find(resources, ResourceKind::DirectorySequence, &ResourceDefinition::kind);
            QVERIFY(sequence != resources.end());
            const auto& images = std::get<ImageSequenceResource>(sequence->location);
            const auto& next_path = std::get<std::vector<ResourcePath>>(images.selection).at(1);
            QVERIFY(next_path.base == PathBase::SolutionDirectory);
            QFile next(scratch.filePath(QString::fromStdString(next_path.path)));
            QVERIFY(next.open(QIODevice::WriteOnly | QIODevice::Truncate));
            QCOMPARE(next.write("broken"), 6);
            next.close();
            single->click();
            QTRY_VERIFY(controller->solution_report() && controller->can_start());
            QCOMPARE(controller->solution_report()->status, ExecutionStatus::Failed);
            QTRY_COMPARE(station_cell(*view, "图像采集")->text(), QStringLiteral("失败"));
            QCOMPARE(verdict->text(), QStringLiteral("无同轮整件判定"));
            QCOMPARE(verdict->parentWidget()->palette().color(QPalette::Base), view->palette().color(QPalette::Base));
            QCOMPARE(verdict->palette().color(verdict->foregroundRole()), workspace_colors().text);
            QCOMPARE(viewport->palette().color(viewport->backgroundRole()), workspace_colors().canvas);
            QCOMPARE(station_cell(*view, "检测标注图")->text(), QStringLiteral("—"));
            QCOMPARE(station_cell(*view, "标注存图")->text(), QStringLiteral("已跳过"));
            QCOMPARE(station_cell(*view, "TCP 发送")->text(), QStringLiteral("已跳过"));
            capture_station(*view, "failure");
        }
        view->reject();
    }

    void inspection_station_history_data()
    {
        QTest::addColumn<int>("capacity");
        QTest::newRow("pinned") << 6;
        QTest::newRow("evicted") << 1;
        QTest::newRow("current-only") << 0;
    }

    void inspection_station_history()
    {
        QFETCH(int, capacity);
        WSADATA data{};
        QCOMPARE(WSAStartup(MAKEWORD(2, 2), &data), 0);
        const auto cleanup = qScopeGuard([] { WSACleanup(); });
        test::loopback::Listener listener;
        QTemporaryDir scratch;
        QVERIFY(scratch.isValid());
        const auto station = sample().parent_path() / "inspection-station";
        const auto directory = std::filesystem::path(scratch.path().toStdU16String());
        test_station::prepare_copy(station, directory, 0, ntohs(listener.address.sin_port));
        auto tools = take(app::make_production_tool_registry());
        QSettings settings(scratch.filePath("layout.ini"), QSettings::IniFormat);
        EditorWindow editor(take(make_empty_solution("test")), tools, nullptr, &settings);
        editor.show();
        editor.open_document(directory);
        auto* controller = child<RunController>(editor, "runController");
        QTRY_VERIFY(!editor.file_busy() && editor.draft().workflows.size() == 1 && controller->can_start());
        QFile layout(QString::fromStdU16String((station / "runtime.json").u16string()));
        QVERIFY(layout.open(QIODevice::ReadOnly));
        settings.setValue(QStringLiteral("runtime/layout/") + QString::fromStdString(editor.draft().id.to_string()), layout.readAll());
        controller->set_limits(capacity, controller->observation_capacity());
        auto& scene = dynamic_cast<ControlScene&>(*child<QGraphicsView>(editor, "workflowCanvas")->scene());
        const auto& flow = editor.draft().workflows.front();
        QVERIFY(scene.reveal_node(flow.nodes.at(4).id));
        auto* history = editor.findChild<ModuleHistoryPanel*>();
        QVERIFY(history);
        auto* rows = child<QTreeWidget>(editor, "moduleHistoryTable");
        auto* panel = child<ImagePanel>(editor, "imagePanel");
        invoke(editor, "runtimeMode");
        auto* initial = child<QDialog>(editor, "runtimeWindow");
        child<QPushButton>(*initial, "runtimeContinuous")->click();
        QVERIFY(controller->solution_continuous() && controller->can_cancel_solution());
        child<QPushButton>(*initial, "runtimeBack")->click();
        QVERIFY(!initial->isVisible() && controller->solution_continuous());

        // Use the publication boundary after the workbench refresh, independent of processing speed.
        bool switched = false;
        QObject observation;
        connect(controller, &RunController::changed, &observation, [&] {
            const auto& report = controller->solution_report();
            if (switched || !report || report->sequence != 3) { return; }
            switched = true;
            QVERIFY(controller->solution_continuous());
            QCOMPARE(rows->topLevelItemCount(), std::min(capacity, 3));
            if (capacity > 1) {
                rows->setCurrentItem(rows->topLevelItem(1)); // P0002, behind P0003.
            } else {
                history->set_following(false); // P0003 can be pinned only if retained.
            }
            QCOMPARE(history->following_latest(), capacity == 0);
            QVERIFY(history->selected_run() && history->selected_invocation());
            if (capacity) { QCOMPARE(history->selected_run()->identity(), controller->runs().at(capacity > 1 ? 1 : 0).identity()); }
            invoke(editor, "runtimeMode");
        });
        QTRY_VERIFY_WITH_TIMEOUT(controller->solution_report() && controller->can_start(), 12000);
        QVERIFY(switched && !controller->solution_continuous());
        QCOMPARE(controller->solution_report()->sequence, 6u);
        const auto latest = controller->solution_report()->runs.at(0);
        QCOMPARE(controller->runs().size(), static_cast<std::size_t>(capacity));
        QCOMPARE(rows->topLevelItemCount(), capacity);
        auto* view = child<QDialog>(editor, "runtimeWindow");
        QTRY_COMPARE(station_cell(*view, "工件号")->text(), QStringLiteral("P0006"));
        QCOMPARE(station_cell(*view, "整件判定")->text(), QStringLiteral("OK"));
        QVERIFY(station_cell(*view, "检测标注图")->accessibleDescription().contains(
            QStringLiteral("方案 #6 · 运行 %1 · 快照 %2").arg(latest.identity().run.value()).arg(latest.identity().snapshot.snapshot.value())));
        child<QPushButton>(*view, "runtimeBack")->click();
        const auto check_frame = [&](const RunHandle& run, const char* verdict) {
            QVERIFY(history->selected_run() && history->selected_invocation() && panel->frame());
            QCOMPARE(history->selected_run()->identity(), run.identity());
            QCOMPARE(history->selected_invocation(), take(run.inspect()).nodes.at(4).invocation);
            const auto result = take(run.public_result());
            const auto* product = station_value(result, "product").as_enum();
            QVERIFY(product);
            QCOMPARE(product->text(), std::string_view(verdict));
            const auto record = take(run.lookup(*history->selected_invocation()));
            QVERIFY(record);
            const auto* image = station_output(*record, "image").as_image();
            QVERIFY(image && std::ranges::equal(panel->frame()->copy_pixels(), image->image.copy_pixels()));
        };
        if (capacity == 6) {
            QVERIFY(!history->following_latest());
            check_frame(controller->runs().at(1), "NG");
            QTest::keyClick(rows, Qt::Key_Escape);
        } else if (capacity == 1) {
            QVERIFY(!history->following_latest() && !history->selected_run() && !history->selected_invocation());
            QVERIFY(history->selection_message().contains(QStringLiteral("已淘汰")));
            QVERIFY(!panel->frame());
            QTest::keyClick(rows, Qt::Key_Escape);
        } else {
            history->browse_run(latest);
            history->set_following(false);
        }
        QVERIFY(history->following_latest());
        check_frame(latest, "OK");
        QTest::qWait(150);
        QVERIFY(controller->can_start() && controller->solution_report()->sequence == 6);
        const auto cases = station_cases();
        QCOMPARE(cases.size(), 6);
        QByteArray wire;
        for (const auto& entry : cases) {
            const auto row = entry.toObject();
            wire += station_message(row);
            const auto verdict = row["product"].toString();
            const QDir folder(scratch.filePath("results/" + verdict));
            QCOMPARE(folder.entryList({row["part_id"].toString() + "-" + verdict + "-*.png"}, QDir::Files).size(), 1);
        }
        QCOMPARE(station_archives(QDir(scratch.filePath("results"))).size(), 6);
        check_station_wire(listener, wire);
    }

    void inspection_station_plc_data()
    {
        QTest::addColumn<PlcCase>("scenario");
        for (int i = 1; i <= 20; ++i) {
            QTest::newRow(qPrintable(QStringLiteral("stop-%1").arg(i))) << PlcCase::StopAfterRound;
        }
        QTest::newRow("cancel") << PlcCase::Cancel;
        QTest::newRow("lost-reply") << PlcCase::LostReply;
        QTest::newRow("bad-echo") << PlcCase::BadEcho;
        QTest::newRow("rejected") << PlcCase::Rejected;
    }

    void inspection_station_plc()
    {
        QFETCH(PlcCase, scenario);
        WSADATA data{};
        QCOMPARE(WSAStartup(MAKEWORD(2, 2), &data), 0);
        const auto cleanup = qScopeGuard([] { WSACleanup(); });
        test::loopback::Listener listener;
        QTemporaryDir scratch;
        QVERIFY(scratch.isValid());
        const auto station = sample().parent_path() / "inspection-station";
        const auto directory = std::filesystem::path(scratch.path().toStdU16String());
        // A cancelled send must finish before either the response or the operation deadline.
        const test_station::ModbusTcp plc{scenario == PlcCase::Cancel ? 15000u : 1500u};
        test_station::prepare_copy(station, directory, 0, ntohs(listener.address.sin_port), plc);
        auto tools = take(app::make_production_tool_registry());
        QSettings settings(scratch.filePath("layout.ini"), QSettings::IniFormat);
        EditorWindow editor(take(make_empty_solution("test")), tools, nullptr, &settings);
        editor.show();
        editor.open_document(directory);
        auto* controller = child<RunController>(editor, "runController");
        QTRY_VERIFY(!editor.file_busy() && editor.draft().workflows.size() == 1 && controller->can_start());
        QFile layout(QString::fromStdU16String((station / "runtime.json").u16string()));
        QVERIFY(layout.open(QIODevice::ReadOnly));
        settings.setValue(QStringLiteral("runtime/layout/") + QString::fromStdString(editor.draft().id.to_string()), layout.readAll());
        invoke(editor, "runtimeMode");
        auto* view = child<QDialog>(editor, "runtimeWindow");
        auto* repeat = child<QPushButton>(*view, "runtimeContinuous");
        auto* cancel = child<QPushButton>(*view, "runtimeCancelSolution");
        QVERIFY(repeat->isEnabled());
        repeat->click();
        QTRY_VERIFY_WITH_TIMEOUT(listener.has_client(), 5000);
        const auto peer = listener.accept_client();

        // Act only after the PLC has the entire P0001 write, while the confirmation is still withheld.
        std::array<std::uint8_t, 77> request{};
        QTRY_VERIFY_WITH_TIMEOUT(pending_bytes(peer) >= request.size(), 5000);
        test::loopback::receive(peer, request);
        const QByteArray frame(reinterpret_cast<const char*>(request.data()), request.size());
        const auto body = QByteArray("SN=P0001,RESULT=OK,COUNT=3,AREA=10800.000\r\n").leftJustified(64, '\0');
        QCOMPARE(frame.mid(2), QByteArray::fromHex("0000 0047 01 10 0018 0020 40") + body);
        QVERIFY(controller->solution_continuous() && controller->can_cancel_solution());
        QVERIFY(!controller->solution_report() && controller->runs().empty());
        QCOMPARE(QDir(scratch.filePath("results/OK")).entryList({"P0001-OK-*.png"}, QDir::Files).size(), 1);
        const auto transaction = frame.left(2);
        QByteArray reply;
        if (scenario == PlcCase::StopAfterRound) {
            QCOMPARE(repeat->text(), QStringLiteral("本轮后停止"));
            repeat->click();
            QVERIFY(!controller->solution_continuous() && controller->can_cancel_solution());
            QTest::qWait(120);
            QVERIFY(!controller->solution_report() && !controller->can_start());
            QCOMPARE(pending_bytes(peer), 0ul);
            reply = transaction + QByteArray::fromHex("0000 0006 01 10 0018 0020");
        } else if (scenario == PlcCase::Cancel) {
            QVERIFY(cancel->isVisible() && cancel->isEnabled());
            cancel->click();
            QVERIFY(!controller->solution_continuous() && !controller->can_cancel_solution());
            QCOMPARE(controller->solution_activity(), SolutionActivity::CancelRequested);
        } else if (scenario == PlcCase::BadEcho) {
            reply = transaction + QByteArray::fromHex("0000 0006 01 10 0019 0020");
        } else if (scenario == PlcCase::Rejected) {
            reply = transaction + QByteArray::fromHex("0000 0003 01 90 02");
        }
        if (!reply.isEmpty()) {
            QCOMPARE(::send(peer.value, reply.constData(), static_cast<int>(reply.size()), 0), reply.size());
        }
        QTRY_VERIFY_WITH_TIMEOUT(controller->solution_report() && controller->can_start(), 6000);
        QVERIFY(!controller->solution_continuous());
        const auto& report = *controller->solution_report();
        QCOMPARE(report.runs.size(), 1u);
        const auto& run = report.runs.front();
        QCOMPARE(report.status, take(run.inspect()).status);
        check_plc_result(run, scenario);
        const bool completed = scenario == PlcCase::StopAfterRound;
        QTRY_COMPARE(station_cell(*view, "整件判定")->text(), completed ? QStringLiteral("OK") : QStringLiteral("无同轮整件判定"));

        // Wait through the next scheduling interval and, for a broken stream, the actual managed reconnect.
        const bool reconnect = !completed && scenario != PlcCase::Rejected;
        if (reconnect) { QTRY_VERIFY_WITH_TIMEOUT(listener.has_client(), 5000); }
        QTest::qWait(150);
        QCOMPARE(pending_bytes(peer), 0ul);
        if (reconnect) {
            const auto next = listener.accept_client();
            QCOMPARE(pending_bytes(next), 0ul);
        }
        QVERIFY(!listener.has_client());
        QCOMPARE(controller->runs().size(), 1u);
        QCOMPARE(controller->solution_report()->sequence, 1u);
        QDirIterator files(scratch.filePath("results"), {"*.png"}, QDir::Files, QDirIterator::Subdirectories);
        QVERIFY(files.hasNext() && files.next().contains("/OK/P0001-OK-") && !files.hasNext());
        view->reject();
    }

    void inspection_station_stops_on_failure_data()
    {
        QTest::addColumn<int>("failed_node");
        QTest::addColumn<ErrorCode>("expected");
        QTest::newRow("corrupt") << 0 << ErrorCode::InvalidImage;
        QTest::newRow("missing") << -1 << ErrorCode::ResourceNotFound;
        QTest::newRow("archive") << 4 << ErrorCode::SolutionIoFailure;
        QTest::newRow("disconnect") << 5 << ErrorCode::InvalidResource;
    }

    void inspection_station_stops_on_failure()
    {
        QFETCH(int, failed_node);
        QFETCH(ErrorCode, expected);
        WSADATA data{};
        QCOMPARE(WSAStartup(MAKEWORD(2, 2), &data), 0);
        const auto cleanup = qScopeGuard([] { WSACleanup(); });
        std::optional<test::loopback::Listener> listener(std::in_place);
        QTemporaryDir scratch;
        QVERIFY(scratch.isValid());
        const auto directory = std::filesystem::path(scratch.path().toStdU16String());
        const auto station = sample().parent_path() / "inspection-station";
        std::filesystem::copy_file(station / "solution.json", directory / "solution.json");
        std::filesystem::copy(station / "images", directory / "images", std::filesystem::copy_options::recursive);
        auto tools = take(app::make_production_tool_registry());
        auto document = take(infrastructure::load_solution(directory, tools));
        auto draft = document.solution();
        auto device = std::ranges::find(draft.resources, ResourceKind::Device, &ResourceDefinition::kind);
        QVERIFY(device != draft.resources.end());
        auto endpoint = take(infrastructure::communication_endpoint(*device));
        QCOMPARE(endpoint.host, std::string("127.0.0.1"));
        endpoint.port = ntohs(listener->address.sin_port);
        std::get<DeviceResource>(device->location).configuration = take(infrastructure::communication_config(endpoint));
        const auto& flow = draft.workflows.front();
        QCOMPARE(flow.nodes.size(), 6u);
        std::vector<SolutionRunReport> rounds;
        RunController controller(tools);
        connect(&controller, &RunController::snapshot_published, &controller, [&] {
            rounds.push_back(*controller.solution_report());
            if (rounds.size() != 1 || rounds.front().status != ExecutionStatus::Succeeded) { return; }
            // The controller has published P0001 but cannot schedule P0002 until this slot returns.
            QFile next(scratch.filePath("images/P0002.png"));
            if (expected == ErrorCode::InvalidImage) {
                QVERIFY(next.open(QIODevice::WriteOnly | QIODevice::Truncate));
                QCOMPARE(next.write("broken PNG"), 10);
            } else if (expected == ErrorCode::ResourceNotFound) {
                QVERIFY(next.remove());
            } else if (expected == ErrorCode::SolutionIoFailure) {
                QFile blocker(scratch.filePath("results/NG"));
                QVERIFY(blocker.open(QIODevice::WriteOnly | QIODevice::NewOnly));
            } else {
                try {
                    const auto peer = listener->accept_client();
                    listener.reset();
                    receive_first_tray(peer);
                    const linger reset{1, 0};
                    QCOMPARE(setsockopt(peer.value, SOL_SOCKET, SO_LINGER, reinterpret_cast<const char*>(&reset), sizeof(reset)), 0);
                } catch (const std::exception& error) { QFAIL(error.what()); }
            }
        });
        controller.start_solution(draft, RunDocument{document}, {}, true);
        QTRY_VERIFY_WITH_TIMEOUT(controller.can_start(), 8000);
        QTest::qWait(150);
        QVERIFY(!controller.solution_continuous());
        QCOMPARE(rounds.size(), 2u);
        QCOMPARE(rounds[0].status, ExecutionStatus::Succeeded);
        // If the TCP idle monitor sees the reset before send(), the next write waits
        // for a connection until its deadline. Otherwise Winsock reports the reset.
        const bool timeout = failed_node == 5 && rounds[1].status == ExecutionStatus::TimedOut;
        const auto terminal = timeout ? ExecutionStatus::TimedOut : ExecutionStatus::Failed;
        QCOMPARE(rounds[1].status, terminal);
        QCOMPARE(rounds[1].sequence, rounds[0].sequence + 1);
        QCOMPARE(rounds[1].snapshot, rounds[0].snapshot);
        QCOMPARE(rounds[0].runs.size(), 1u);
        const auto& first = rounds[0].runs.front();
        const runtime::Channel product{runtime::Kind::Product, {}, flow.id, {}, take(SchemaIdFactory::parse<OutputId>("product"))};
        const runtime::Channel image{runtime::Kind::Image, {}, flow.id, flow.nodes.at(4).id,
            take(SchemaIdFactory::parse<OutputId>("image"))};
        QCOMPARE(runtime::read_visual(product, first).text, QStringLiteral("OK"));
        QVERIFY(!runtime::read_visual(image, first).image.isNull());
        QVERIFY(!rounds[1].diagnostics.empty());
        const auto& failure = rounds[1].diagnostics.front();
        QCOMPARE(failure.code, timeout ? ErrorCode::SourceTimedOut : expected);
        QVERIFY(!failure.message.empty());
        const auto current = controller.displayed_workflow(flow.id);
        if (failed_node < 0) {
            // The sequence is checked again at admission, before a new child can be started.
            QVERIFY(rounds[1].runs.empty() && !current && controller.displayed_runs().empty());
            QCOMPARE(controller.runs().size(), 1u);
            QVERIFY(failure.location.resource);
        } else {
            QCOMPARE(rounds[1].runs.size(), 1u);
            QCOMPARE(controller.runs().size(), 2u);
            const auto& failed = rounds[1].runs.front();
            QVERIFY(current && current->identity() == failed.identity() && failed.identity() != first.identity());
            QCOMPARE(failure.location.node, flow.nodes.at(failed_node).id);
            const auto progress = take(failed.inspect());
            QCOMPARE(progress.status, terminal);
            QCOMPARE(progress.nodes.size(), flow.nodes.size());
            for (int i = 0; i != 6; ++i) {
                const auto& node = progress.nodes.at(i);
                QCOMPARE(node.node, flow.nodes.at(i).id);
                QCOMPARE(node.status, i < failed_node ? ExecutionStatus::Succeeded :
                    i == failed_node ? terminal : ExecutionStatus::Skipped);
                QCOMPARE(node.attempts.size(), i <= failed_node ? 1u : 0u);
            }
            if (timeout) {
                const auto unknown = std::ranges::find(progress.diagnostics, ErrorCode::ExternalEffectUnknown, &Diagnostic::code);
                QVERIFY(unknown != progress.diagnostics.end() && unknown->operation_key);
                QCOMPARE(unknown->operation_key->session, failed.identity().snapshot.session);
                QCOMPARE(unknown->operation_key->key, progress.nodes.back().invocation);
            } else if (failed_node == 5) {
                QVERIFY(failure.external && failure.external->raw_code == WSAECONNRESET);
            }
            const auto result = take(failed.public_result());
            QVERIFY(result.exports.empty());
            QCOMPARE(result.outputs.size(), 5u);
            for (const auto& output : result.outputs) {
                const auto* absent = std::get_if<NotProduced>(&output.content);
                QVERIFY(absent);
                QCOMPARE(absent->reason, timeout ? OutputAbsenceReason::TimedOut : OutputAbsenceReason::Failed);
            }
            const auto shown = runtime::read_visual(product, failed).text;
            QVERIFY(shown != "OK" && shown != "NG");
            QVERIFY(runtime::read_visual(image, failed).image.isNull());
        }
        QStringList saved;
        QDirIterator files(scratch.filePath("results"), {"*.png"}, QDir::Files, QDirIterator::Subdirectories);
        while (files.hasNext()) { saved << files.next(); }
        QCOMPARE(saved.size(), failed_node == 5 ? 2 : 1);
        QVERIFY(saved.join(' ').contains("/OK/P0001-OK-"));
        if (failed_node == 5) { QVERIFY(saved.join(' ').contains("/NG/P0002-NG-")); }
        if (listener) {
            const auto peer = listener->accept_client();
            receive_first_tray(peer);
            u_long pending{};
            QCOMPARE(ioctlsocket(peer.value, FIONREAD, &pending), 0);
            QCOMPARE(pending, 0ul);
            QVERIFY(!listener->has_client());
        }
    }

    void image_sequence_stops_on_final_frame()
    {
        QTemporaryDir scratch;
        QVERIFY(scratch.isValid());
        auto tools = take(app::make_production_tool_registry());
        const auto directory = fixture(scratch);
        std::filesystem::copy_file(directory / "parts.png", directory / "second.png");
        auto document = take(infrastructure::load_solution(directory, tools));
        auto draft = document.solution();
        auto& flow = draft.workflows.front();
        auto& node = flow.nodes.front();
        draft.format_version = solution_graph_manifest_version;
        draft.graph = SolutionGraph{{flow.id}, {}, {}};
        const auto id = take(IdFactory::generate<ResourceId>());
        const std::vector<ResourcePath> files{{PathBase::SolutionDirectory, "parts.png", {}},
            {PathBase::SolutionDirectory, "second.png", {}}};
        draft.resources.push_back({id, "Sequence", ResourceKind::DirectorySequence,
            ImageSequenceResource{files, SequenceSort::ExplicitOrder, SequenceAdvance::PerInvocation,
                SequenceRepeat::Stop, SequenceMissing::Fail, SequenceTrigger::Manual, 0}});
        node.resources = {{take(SchemaIdFactory::parse<SchemaId>("sequence")), {id, ResourceKind::DirectorySequence, {}}}};
        for (const auto* name : {"auto_next", "stop_at_end"}) {
            const BindingTarget field = take(SchemaIdFactory::parse<ParameterId>(name));
            std::erase_if(node.bindings, [&](const Binding& binding) { return binding.target == field; });
            node.bindings.push_back({field, {ConfigValue::boolean(true)}});
        }
        RunController controller(tools);
        controller.start_solution(draft, RunDocument{document}, {}, true);
        QTRY_VERIFY(controller.can_start());
        QCOMPARE(controller.runs().size(), 2u);
        QVERIFY(!take(controller.runs().front().inspect()).end_continuous);
        QVERIFY(take(controller.runs().back().inspect()).end_continuous);
        QVERIFY(!controller.solution_continuous());
    }
};
} // namespace visionpro::ui

QTEST_MAIN(visionpro::ui::RuntimeViewTests)
#include "runtime_view_tests.moc"
