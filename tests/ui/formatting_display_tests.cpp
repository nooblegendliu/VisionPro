#include "empty_solution.hpp"
#include "formatting.hpp"
#include "formatting_display.hpp"
#include "formatting_text.hpp"
#include "image_panel.hpp"
#include "image_source_fields.hpp"
#include "module_display.hpp"
#include "production_tool_catalog.hpp"

#include <visionpro/core/id_factory.hpp>
#include <visionpro/infrastructure/solution_file.hpp>
#include <visionpro/workflow/copy.hpp>
#include <QAction>
#include <QApplication>
#include <QCheckBox>
#include <QDialog>
#include <QDir>
#include <QDoubleSpinBox>
#include <QGraphicsSimpleTextItem>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QPushButton>
#include <QTemporaryDir>
#include <QTest>
#include <QTimer>
#include <QToolButton>

#include <algorithm>
#include <array>
#include <chrono>
#include <filesystem>
#include <stdexcept>

namespace visionpro::ui {
namespace {
using namespace core;
using namespace workflow;
namespace fmt = tools::formatting;

template<class T> T take(Result<T> result)
{
    if (const auto* issue = std::get_if<Diagnostic>(&result)) { throw std::runtime_error(issue->message); }
    return std::get<T>(std::move(result));
}

constexpr auto payload = "NG{状态}\r\n第二行\r末尾";

struct Fixture {
    Solution solution = take(make_empty_solution("结果显示"));
    WorkflowId flow = solution.workflows.front().id;
    NodeId source = take(IdFactory::generate<NodeId>());
    NodeId target = take(IdFactory::generate<NodeId>());
    FormatSources fields{
        {{flow, source, source_key<OutputId>("module_status"), {}}, "1 源", "模块状态", DataType::integer(), {}},
        {{flow, source, source_key<OutputId>("text"), {}}, "1 源", "格式化结果", DataType::string(), {}}};

    Fixture()
    {
        auto& wf = solution.workflows.front();
        const auto append = [&](NodeId id, const char* name, const char* content) {
            fmt::Configuration config;
            config.rows.push_back({{std::string(content)}});
            wf.nodes.push_back({id, name, ToolConfiguration{source_key<ToolTypeId>(fmt::tool_id), fmt::version},
                {{source_key<ParameterId>("settings"), {take(fmt::encode(config))}}}});
        };
        append(source, "源", "source");
        append(target, "格式化", payload);
        wf.control_links.push_back({take(IdFactory::generate<ControlLinkId>()), source, {}, target});
        wf.entries = {source};
        solution.layouts.push_back({flow, {{source, 0., 0.}, {target, 0., 100.}}});
    }
};

QAction* action(QMenu* menu, const QString& title)
{
    for (auto* entry : menu->actions()) {
        if (entry->text() == title || entry->data().toString() == title) { return entry; }
    }
    return nullptr;
}

void show(FormattingDisplay& page)
{
    QFont font;
    font.setFamilies({"Segoe UI", "Microsoft YaHei", "Microsoft YaHei UI"});
    font.setPixelSize(13);
    page.setFont(font);
    page.resize(464, 430);
    page.show();
    QCoreApplication::processEvents();
}

void capture(QWidget& widget, const QString& name)
{
    const auto shots = qEnvironmentVariable("VISIONPRO_FORMAT_SCREENSHOTS");
    if (shots.isEmpty()) { return; }
    QVERIFY(QDir().mkpath(shots));
    QVERIFY(widget.grab().save(QDir(shots).filePath(name + ".png")));
}

QGraphicsSimpleTextItem* overlay(ImagePanel& panel)
{
    for (auto* view : panel.findChildren<ImageView*>()) {
        for (auto* item : view->scene()->items()) {
            auto* label = qgraphicsitem_cast<QGraphicsSimpleTextItem*>(item);
            if (label && label->isVisible() && label->text().startsWith("检测:")) { return label; }
        }
    }
    return nullptr;
}
} // namespace

class FormattingDisplayTests final : public QObject {
    Q_OBJECT
private slots:
    void edit_and_reopen()
    {
        Fixture f;
        FormattingDisplay page({}, f.fields, {f.flow, f.target}, "2 格式化", nullptr);
        show(page);
        capture(page, "format-display");
        auto* caption = page.findChild<QLineEdit*>("formatCaption");
        auto* visible = page.findChild<QCheckBox*>("formatVisible");
        auto* x = page.findChild<QLineEdit*>("formatTextX");
        auto* y = page.findChild<QLineEdit*>("formatTextY");
        auto* size = page.findChild<QDoubleSpinBox*>("formatFontSize");
        auto* opacity = page.findChild<QDoubleSpinBox*>("formatOpacity");
        QVERIFY(caption && visible && x && y && size && opacity);
        QVERIFY(page.display().empty());
        QVERIFY(visible->isChecked());
        QCOMPARE(caption->text(), QStringLiteral("格式化结果:{格式化结果}"));
        QCOMPARE(x->text(), QStringLiteral("14"));
        QCOMPARE(y->text(), QStringLiteral("12"));
        QCOMPARE(size->value(), 16.);
        QCOMPARE(opacity->value(), 1.);
        auto* warning = page.findChild<QLabel*>("formatDisplayWarning");
        QVERIFY(warning && !warning->isVisible());
        page.set_image_size({14, 13});
        QCOMPARE(warning->text(), QStringLiteral("文字起点在图像范围外"));
        page.set_image_size({15, 13});
        QVERIFY(!warning->isVisible());
        QCOMPARE(caption->mapTo(&page, QPoint{}).x(), x->mapTo(&page, QPoint{}).x());
        QVERIFY(x->mapTo(&page, QPoint{}).y() < y->mapTo(&page, QPoint{}).y());

        QString message;
        caption->clear();
        QVERIFY(!page.validate(message));
        visible->click();
        QVERIFY(page.validate(message));
        visible->click();
        caption->setText("首尾");
        caption->setCursorPosition(1);
        auto* fields = page.findChild<QMenu*>("formatFields");
        auto* open = page.findChild<QAction*>("formatInsertField");
        QVERIFY(fields && open);
        open->trigger();
        auto* insert = action(fields, "{1 源.格式化结果}");
        QVERIFY(insert);
        insert->trigger();
        QCOMPARE(caption->text(), QStringLiteral("首{1 源.格式化结果}尾"));
        size->setValue(4096);
        opacity->setValue(.45);
        x->setText("-");
        QVERIFY(!page.validate(message));
        x->setText("-9");
        auto* menu = page.findChild<QMenu*>("formatTextYFields");
        QVERIFY(menu);
        auto* manual = action(menu, "手动输入");
        auto* link = page.findChild<QAction*>("formatTextY.source");
        auto* search = menu->findChild<QLineEdit*>("formatTextYFieldsSearch");
        QVERIFY(manual && link && search && !action(menu, "格式化结果"));
        const auto bind_status = [&] {
            link->trigger();
            search->setText("1 源.模块状态");
            QTest::keyClick(search, Qt::Key_Return);
        };
        bind_status();
        QVERIFY(y->isReadOnly());
        capture(page, "format-position");
        manual->trigger();
        QVERIFY(!y->isReadOnly());
        QCOMPARE(y->text(), QStringLiteral("12"));
        bind_status();
        QVERIFY(page.validate(message));
        auto& display = f.solution.layouts.front().nodes.back().display;
        display = page.display();
        const auto text = module_display::text(display, module_display::format_text);
        QCOMPARE(text.fields.size(), 1u);
        QVERIFY(text.fields.front().source.node == f.source);
        QVERIFY(text.text_y_source && text.text_y_source->node == f.source);
        QCOMPARE(text.text_x, -9);
        QCOMPARE(text.font_size, 4096);
        QCOMPARE(text.layer.style.opacity, 45);
        FormattingDisplay stale(display, {}, {f.flow, f.target}, "2 格式化", nullptr);
        QVERIFY(!stale.validate(message));

        QTemporaryDir folder;
        QVERIFY(folder.isValid());
        const std::filesystem::path path{folder.path().toStdU16String()};
        const auto registry = take(app::make_production_tool_registry());
        take(infrastructure::write_new_solution(path, f.solution));
        const auto loaded = take(infrastructure::load_solution(path, registry));
        const auto* restored = find_placement(loaded.solution(), f.flow, f.target);
        QVERIFY(restored && restored->display == display);
        const auto cloned = take(clone_solution(loaded.solution(), ExternalReferencePolicy::Reject));
        const auto copied_flow = cloned.identities.workflows.at(f.flow);
        const auto copied_source = cloned.identities.nodes.at(f.source);
        const auto* clone = find_placement(cloned.solution, copied_flow, cloned.identities.nodes.at(f.target));
        QVERIFY(clone);
        const auto copied = module_display::text(clone->display, module_display::format_text);
        QVERIFY(copied.text_y_source && copied.text_y_source->workflow == copied_flow && copied.text_y_source->node == copied_source);
        QVERIFY(copied.fields.size() == 1 && copied.fields.front().source.node == copied_source);
        QCOMPARE(copied.caption, text.caption);
        QCOMPARE(copied.text_x, -9);
        module_display::edit_text(display, module_display::format_text).font_size = 4097;
        QVERIFY(std::holds_alternative<Diagnostic>(validate_model_shape(f.solution)));
    }

    void palette_cancel_and_accept()
    {
        Fixture f;
        FormattingDisplay page({}, f.fields, {f.flow, f.target}, "2 格式化", nullptr);
        show(page);
        auto* ok = page.findChild<QPushButton*>("formatOkColor");
        auto* ng = page.findChild<QPushButton*>("formatNgColor");
        QVERIFY(ok && ng);
        const auto choose = [&](QPushButton* field, bool confirm) {
            QTimer::singleShot(0, &page, [confirm] {
                auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
                if (!dialog) { return; }
                for (auto* chip : dialog->findChildren<QToolButton*>()) {
                    if (chip->accessibleName() == "20, 149, 255") { chip->click(); break; }
                }
                if (confirm) { capture(*dialog, "format-palette"); dialog->accept(); }
                else { dialog->reject(); }
            });
            field->click();
        };
        choose(ok, false);
        QVERIFY(page.display().empty());
        choose(ng, true);
        const auto text = module_display::text(page.display(), module_display::format_text);
        QCOMPARE(text.layer.style.ok_color, std::string("#88FF3B"));
        QCOMPARE(text.layer.style.ng_color, std::string("#1495FF"));
    }

    void current_invocation_overlay_preserves_raw_text()
    {
        Fixture f;
        auto& display = f.solution.layouts.front().nodes.back().display;
        auto& text = module_display::edit_text(display, module_display::format_text);
        text.layer.style.ok_color = "#1495FF";
        text.layer.style.ng_color = "#FF0000";
        text.layer.style.opacity = 45;
        text.font_size = 32;
        text.caption = "检测:{格式化结果} {状态}";
        IndexOutputReference status{f.flow, f.source, source_key<OutputId>("module_status"), {}};
        text.fields.push_back({"{状态}", status});
        text.text_x_source = status;
        text.text_y = 23;

        auto& flow = f.solution.workflows.front();
        const auto downstream = take(IdFactory::generate<NodeId>());
        const auto input = source_key<InputId>("message");
        const fmt::Configuration passthrough{{fmt::Row{{fmt::Subscription{input}}}}};
        flow.nodes.push_back({downstream, "下游", ToolConfiguration{source_key<ToolTypeId>(fmt::tool_id), fmt::version},
            {{source_key<ParameterId>("settings"), {take(fmt::encode(passthrough))}},
             {input, {OutputReference{f.flow, f.target, source_key<OutputId>("text"), {}}}}}});
        flow.control_links.push_back({take(IdFactory::generate<ControlLinkId>()), f.target, {}, downstream});
        const auto registry = take(app::make_production_tool_registry());
        const auto session = take(WorkflowSession::create(registry));
        const auto snapshot = take(session->activate(f.solution));
        const auto request = take(RunRequest::create(snapshot, WorkflowTarget{f.flow}, {},
            {TriggerKind::Manual, source_key<SchemaId>("test.format.display")}));
        const auto run = std::get<RunHandle>(session->submit(request));
        const auto done = take(run.wait(RunWaitTarget::Quiescence,
            std::chrono::steady_clock::now() + std::chrono::seconds(5)));
        QCOMPARE(done.progress.status, ExecutionStatus::Succeeded);
        const auto found = std::ranges::find(done.progress.nodes, f.target, &RunNodeProgress::node);
        QVERIFY(found != done.progress.nodes.end() && found->invocation);
        const auto record = take(run.lookup(*found->invocation));
        QVERIFY(record);
        ImagePanel panel;
        std::array<std::byte, 96 * 64> pixels{};
        const auto frame = take(ImageHandle::copy({96, 64, 96, {PixelDepth::UInt8, ChannelOrder::Mono}},
            pixels, f.solution.coordinates.front().id));
        take(panel.set_frame(frame));
        panel.set_text_result(record, f.solution, display_value_reader(run, *found->invocation));
        auto* label = overlay(panel);
        QVERIFY(label);
        QCOMPARE(label->text(), QStringLiteral("检测:NG{状态}\n第二行\n末尾 1"));
        QCOMPARE(label->pos(), QPointF(.5, 22.5));
        QCOMPARE(label->font().pixelSize(), 32);
        QCOMPARE(label->brush().color(), QColor("#1495FF"));
        QCOMPARE(label->opacity(), .45);
        text.layer.visible = false;
        take(panel.refresh_display(f.solution));
        QVERIFY(!overlay(panel));
        // A pinned invocation must still use its saved visibility and styling.
        panel.set_text_result(record, run.request().snapshot().solution(), display_value_reader(run, *found->invocation));
        QVERIFY(overlay(panel));
        QCOMPARE(overlay(panel)->font().pixelSize(), 32);
        text.layer.visible = true;
        text.font_size = 4096;
        take(panel.refresh_display(f.solution));
        QVERIFY(overlay(panel));
        QCOMPARE(overlay(panel)->font().pixelSize() * overlay(panel)->scale(), 4096.);
        panel.set_text_result(std::nullopt, f.solution);
        QVERIFY(!overlay(panel));
        QVERIFY(formatting_output(*record) == std::string_view(payload));
        const auto consumer = std::ranges::find(done.progress.nodes, downstream, &RunNodeProgress::node);
        QVERIFY(consumer != done.progress.nodes.end() && consumer->invocation);
        const auto delivered = take(run.lookup(*consumer->invocation));
        QVERIFY(delivered && formatting_output(*delivered) == std::string_view(payload));
    }
};
} // namespace visionpro::ui

QTEST_MAIN(visionpro::ui::FormattingDisplayTests)
#include "formatting_display_tests.moc"
