#include "formatting_editor.hpp"
#include "workspace_appearance.hpp"

#include <visionpro/core/id_factory.hpp>
#include <visionpro/core/schema_id_factory.hpp>
#include <QApplication>
#include <QComboBox>
#include <QDialog>
#include <QDir>
#include <QFontDatabase>
#include <QHelpEvent>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPushButton>
#include <QTest>
#include <QTimer>
#include <QToolTip>
#include <QTreeWidget>
#include <QWindow>
#include <algorithm>
#include <stdexcept>

namespace visionpro::ui {
namespace {
using namespace core;
using namespace tools::formatting;

template<class T> T take(Result<T> value)
{
    if (const auto* failure = std::get_if<Diagnostic>(&value)) { throw std::runtime_error(failure->message); }
    return std::get<T>(std::move(value));
}

FormatSources measurements()
{
    const auto flow = take(IdFactory::generate<WorkflowId>());
    const auto node = take(IdFactory::generate<NodeId>());
    FormatSources sources;
    const auto add = [&](const char* key, const QString& label, DataValue data) {
        sources.push_back({{flow, node, take(SchemaIdFactory::parse<OutputId>(key)), {}},
                           "3 快速匹配1", label, data.type(), data});
    };
    add("status", "模块状态", DataValue::integer(1));
    add("score", "分数", take(DataValue::list(DataType::real(), {take(DataValue::real(1.)), take(DataValue::real(.982))})));
    add("x", "匹配点X", take(DataValue::list(DataType::real(), {take(DataValue::real(1733.151)), take(DataValue::real(571.757))})));
    add("y", "匹配点Y", take(DataValue::list(DataType::real(), {take(DataValue::real(1007.865)), take(DataValue::real(1001.634))})));
    add("states", "单体状态", take(DataValue::list(DataType::integer(), {DataValue::integer(1), DataValue::integer(1)})));
    return sources;
}

Result<std::string> evaluate(const FormattingEditor& editor, const FormatSources& sources)
{
    std::vector<FixedToolInput> inputs;
    for (const auto& [id, ref] : editor.bindings()) {
        const auto it = std::ranges::find(sources, ref, &FormatSource::ref);
        if (it != sources.end() && it->value) { inputs.push_back({id, *it->value}); }
    }
    return render_format(take(compile_format(editor.config())), inputs);
}

void capture(QWidget& widget, const QString& name)
{
    const QString folder = qEnvironmentVariable("VISIONPRO_FORMAT_SCREENSHOTS");
    if (folder.isEmpty()) { return; }
    QCoreApplication::processEvents();
    QVERIFY(QDir().mkpath(folder));
    QVERIFY(widget.grab().save(QDir(folder).filePath(name + ".png")));
}

QPushButton* button(QWidget& owner, const char* name)
{
    auto* control = owner.findChild<QPushButton*>(name);
    if (!control) { throw std::runtime_error(std::string("Missing button ") + name); }
    return control;
}

void click(QWidget& owner, const char* name)
{
    auto* b = button(owner, name);
    QVERIFY2(b->isEnabled() && b->isVisible(), name);
    QTest::mouseClick(b, Qt::LeftButton);
}

template<class Trigger, class Exercise>
void modal(Trigger trigger, Exercise exercise)
{
    auto* owner = QApplication::activeWindow();
    bool opened = false;
    QTimer timer;
    timer.setSingleShot(true);
    QObject::connect(&timer, &QTimer::timeout, [&] {
        auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
        QVERIFY(dialog);
        opened = true;
        exercise(*dialog);
        // A failed assertion in the exercise must not leave the nested event loop running.
        if (dialog->isVisible()) { dialog->reject(); }
    });
    timer.start(0);
    trigger();
    QVERIFY(opened);
    // Offscreen QPA doesn't always reactivate the test window when a modal dialog is closed.
    if (owner && QGuiApplication::platformName() == "offscreen") { owner->activateWindow(); }
    QCoreApplication::processEvents();
}

void insert_text(FormattingEditor& editor, const QString& text)
{
    modal([&] { click(editor, "formatText"); }, [&](QDialog& dialog) {
        QCOMPARE(dialog.objectName(), "formatTextDialog");
        QVERIFY(!button(dialog, "formatConfirm")->isEnabled());
        auto* field = dialog.findChild<QLineEdit*>("formatContent");
        QVERIFY(field);
        field->setText(text);
        capture(dialog, "format-text");
        click(dialog, "formatConfirm");
    });
}

void insert_subscription(FormattingEditor& editor, int position)
{
    modal([&] { click(editor, "formatSubscribe"); }, [&](QDialog& dialog) {
        QCOMPARE(dialog.objectName(), "formatSubscriptionDialog");
        auto* tree = dialog.findChild<QTreeWidget*>("formatSources");
        auto* code = dialog.findChild<QComboBox*>("formatCode");
        auto* index = dialog.findChild<QLineEdit*>("formatIndex");
        auto* search = dialog.findChild<QLineEdit*>("formatSearch");
        auto* preview = dialog.findChild<QLabel*>("formatPreview");
        QVERIFY(tree && code && index && search && preview);
        QCOMPARE(tree->topLevelItemCount(), 1);
        auto* module = tree->topLevelItem(0);
        search->setText("分数");
        QVERIFY(module->child(0)->isHidden() && !module->child(1)->isHidden());
        search->clear();
        tree->setCurrentItem(module->child(position));
        QCOMPARE(index->isEnabled(), position == 1);
        const QString expected = position ? "%1.3f" : "%0d";
        QCOMPARE(code->currentText(), expected);
        code->setEditText("%e");
        QVERIFY(!button(dialog, "formatConfirm")->isEnabled());
        code->setEditText(expected);
        QCOMPARE(preview->text(), position ? "1.000" : "1");
        if (position) {
            index->setText("-1");
            QVERIFY(!button(dialog, "formatConfirm")->isEnabled());
            index->setText("0");
            capture(dialog, "format-subscription");
        }
        click(dialog, "formatConfirm");
    });
}

void show(FormattingEditor& editor)
{
    QFont font;
    font.setFamilies({"Segoe UI", "Microsoft YaHei UI"});
    font.setPixelSize(13);
    editor.setFont(font);
    editor.resize(752, 300);
    editor.show();
    editor.activateWindow();
    QCoreApplication::processEvents();
}
} // namespace

class FormattingEditorTests final : public QObject {
    Q_OBJECT
private slots:
    void initTestCase()
    {
        initialize_workspace_appearance();
        const auto font = qEnvironmentVariable("VISIONPRO_CAPTURE_FONT");
        if (!font.isEmpty()) { QVERIFY(QFontDatabase::addApplicationFont(font) >= 0); }
    }

    void toolbar_data()
    {
        QTest::addColumn<int>("width");
        QTest::newRow("narrow") << 464;
        QTest::newRow("compact") << 519;
        QTest::newRow("wide") << 860;
    }

    void toolbar()
    {
        QFETCH(int, width);
        const FormatSources sources;
        FormattingEditor editor({}, {}, sources, nullptr);
        show(editor);
        editor.resize(width, 300);
        QCoreApplication::processEvents();
        QCOMPARE(editor.width(), width);
        QCOMPARE(button(editor, "formatAdd")->text(), "添加");
        const auto* tools = editor.findChild<QWidget*>("formatTools");
        QVERIFY(tools);
        int right = -1;
        const int top = button(editor, "formatAdd")->geometry().top();
        for (const char* name : {"formatAdd", "formatText", "formatSubscribe", "formatArray", "formatInfo",
                                 "formatUp", "formatDown", "formatLeft", "formatRight", "formatClear"}) {
            const auto rect = button(editor, name)->geometry();
            QVERIFY2(tools->rect().contains(rect) && rect.left() > right, name);
            QCOMPARE(rect.top(), top);
            right = rect.right();
        }
        QVERIFY(!button(editor, "formatText")->isEnabled());
        capture(editor, QString("format-empty-%1").arg(width));
        click(editor, "formatAdd");
        // Send through the window system interface so a disconnected desktop, or an unrelated
        // window under the physical mouse, cannot swallow the test's movement.
        auto* window = editor.windowHandle();
        QVERIFY(window);
        for (const auto& [name, hint] : {std::pair{"formatText", "插入文本"}, std::pair{"formatSubscribe", "插入订阅"},
                                        std::pair{"formatArray", "插入数组"}}) {
            auto* b = button(editor, name);
            QVERIFY(b->isEnabled() && b->text().isEmpty() && !b->icon().isNull());
            const auto pos = b->rect().center();
            const auto bounds = b->geometry();
            QTest::mouseMove(window, b->mapTo(&editor, pos));
            // Offscreen QPA lacks the platform hover timer. An interactive Windows run uses it directly.
            if (QGuiApplication::platformName() != "windows") {
                QHelpEvent event(QEvent::ToolTip, pos, b->mapToGlobal(pos));
                QApplication::sendEvent(b, &event);
            }
            QTRY_VERIFY_WITH_TIMEOUT(QToolTip::isVisible(), 2400);
            QCOMPARE(QToolTip::text(), QString::fromUtf8(hint));
            QCOMPARE(b->geometry(), bounds);
            QTest::mouseMove(window, QPoint(width / 2, 110));
            QTRY_VERIFY_WITH_TIMEOUT(!QToolTip::isVisible(), 1600);
            QCOMPARE(b->geometry(), bounds);
        }
        capture(editor, QString("format-toolbar-%1").arg(width));
    }

    void editing_and_shortcuts()
    {
        const FormatSources sources;
        FormattingEditor editor({}, {}, sources, nullptr);
        show(editor);
        QTest::keyClick(&editor, Qt::Key_Insert);
        QCOMPARE(editor.config().rows.size(), 1u);
        insert_text(editor, "A");
        insert_text(editor, "B");
        click(editor, "formatPart_0_0");
        insert_text(editor, "C");
        QCOMPARE(take(evaluate(editor, sources)), "ACB");
        QVERIFY(!button(editor, "formatUp")->isEnabled());
        QTest::keyClick(&editor, Qt::Key_Left, Qt::AltModifier);
        QCOMPARE(take(evaluate(editor, sources)), "CAB");
        QVERIFY(!button(editor, "formatLeft")->isEnabled());
        modal([&] { QTest::keyClick(&editor, Qt::Key_F2); }, [&](QDialog& dialog) {
            auto* line = dialog.findChild<QLineEdit*>("formatContent");
            QVERIFY(line);
            QCOMPARE(line->text(), "C");
            line->setText("discard");
            QTest::keyClick(line, Qt::Key_Escape);
        });
        QCOMPARE(take(evaluate(editor, sources)), "CAB");
        click(editor, "formatCRLF");
        click(editor, "formatAdd");
        insert_text(editor, "D");
        click(editor, "formatRow_1");
        QVERIFY(!button(editor, "formatDown")->isEnabled());
        click(editor, "formatUp");
        QCOMPARE(take(evaluate(editor, sources)), "D;CAB\r\n");
        QVERIFY(!button(editor, "formatUp")->isEnabled());
        QTest::keyClick(&editor, Qt::Key_Delete);
        QCOMPARE(take(evaluate(editor, sources)), "CAB\r\n");
        QTest::keyClick(&editor, Qt::Key_Z, Qt::ControlModifier);
        QCOMPARE(take(evaluate(editor, sources)), "D;CAB\r\n");
        QTest::keyClick(&editor, Qt::Key_Y, Qt::ControlModifier);
        QCOMPARE(take(evaluate(editor, sources)), "CAB\r\n");
        click(editor, "formatCRLF");
        QCOMPARE(take(evaluate(editor, sources)), "CAB");
        auto* separator = editor.findChild<QComboBox*>("formatSeparator");
        QVERIFY(separator);
        separator->setEditText(" - ");
        modal([&] { click(editor, "formatClear"); }, [&](QDialog& dialog) {
            auto* confirm = qobject_cast<QMessageBox*>(&dialog);
            QVERIFY(confirm);
            confirm->button(QMessageBox::Ok)->click();
        });
        QVERIFY(editor.config().rows.empty());
        QCOMPARE(editor.config().separator, " - ");
    }

    void coordinates()
    {
        auto sources = measurements();
        FormattingEditor editor({}, {}, sources, nullptr);
        show(editor);
        click(editor, "formatAdd");
        insert_text(editor, "匹配结果：");
        insert_subscription(editor, 0);
        click(editor, "formatAdd");
        insert_text(editor, "匹配分数：");
        insert_subscription(editor, 1);
        click(editor, "formatCRLF");
        click(editor, "formatAdd");
        insert_text(editor, "匹配点：");
        modal([&] { click(editor, "formatArray"); }, [&](QDialog& dialog) {
            QCOMPARE(dialog.objectName(), "formatArrayDialog");
            QVERIFY(!button(dialog, "formatConfirm")->isEnabled());
            click(dialog, "formatPair");
            auto* index = dialog.findChild<QLineEdit*>("formatArrayIndex");
            auto* from = dialog.findChild<QComboBox*>("formatIndexSource");
            auto* preview = dialog.findChild<QLabel*>("formatPreview");
            QVERIFY(index && from && preview);
            QCOMPARE(from->count(), 2); // Manual and scalar int. No array source, including int[].
            QCOMPARE(index->text(), "*");
            QCOMPARE(preview->text(), "(1733.151;1007.865)(571.757;1001.634)");
            capture(dialog, "format-array");
            for (const auto* bad : {"-1", "1:2", "0,1", "1.5"}) {
                index->setText(bad);
                QVERIFY(!button(dialog, "formatConfirm")->isEnabled());
            }
            index->setText("*");
            from->setCurrentIndex(1);
            QVERIFY(!index->isEnabled());
            QCOMPARE(preview->text(), "(571.757;1001.634)");
            from->setCurrentIndex(0);
            QCOMPARE(index->text(), "*");
            click(dialog, "formatConfirm");
        });
        click(editor, "formatCR");
        QCOMPARE(editor.bindings().size(), 4u);
        const auto full = take(evaluate(editor, sources));
        QCOMPARE(full, "匹配结果：1;匹配分数：1.000\r\n匹配点：(1733.151;1007.865)(571.757;1001.634)\r");
        QCOMPARE(full.size(), 89u);
        for (const int width : {464, 860}) {
            editor.resize(width, 300);
            QCoreApplication::processEvents();
            capture(editor, QString("format-example-%1").arg(width));
        }
        const auto previous = editor.bindings();
        modal([&] { QTest::mouseDClick(button(editor, "formatPart_2_1"), Qt::LeftButton); }, [&](QDialog& dialog) {
            auto* index = dialog.findChild<QLineEdit*>("formatArrayIndex");
            QVERIFY(index);
            index->setText("0");
            click(dialog, "formatConfirm");
        });
        QVERIFY(previous == editor.bindings());
        const auto first = take(evaluate(editor, sources));
        QCOMPARE(first, "匹配结果：1;匹配分数：1.000\r\n匹配点：(1733.151;1007.865)\r");
        QCOMPARE(first.size(), 71u);
        const auto y = sources[3].value;
        sources[3].value = take(DataValue::list(DataType::real(), {take(DataValue::real(1007.865))}));
        const auto failed = evaluate(editor, sources);
        const auto* issue = std::get_if<Diagnostic>(&failed);
        QVERIFY(issue && editor.focus_diagnostic(issue->location));
        QVERIFY(button(editor, "formatPart_2_1")->isChecked());
        modal([&] { QTest::keyClick(&editor, Qt::Key_F2); }, [&](QDialog& dialog) {
            auto* result = dialog.findChild<QLabel*>("formatPreview");
            QVERIFY(result && result->text().contains("数组长度不一致"));
            QVERIFY(!result->text().contains("第 0 行"));
            capture(dialog, "format-mismatch");
            click(dialog, "formatItemDelete_0");
            click(dialog, "formatCancel");
        });
        QVERIFY(previous == editor.bindings());
        sources[3].value = y;
        QCOMPARE(take(evaluate(editor, sources)), first);
        click(editor, "formatPart_2_1");
        QTest::keyClick(&editor, Qt::Key_Delete);
        QCOMPARE(editor.bindings().size(), 2u);
        QTest::keyClick(&editor, Qt::Key_Z, Qt::ControlModifier);
        QVERIFY(previous == editor.bindings());
    }

    void no_pair_and_pending_source()
    {
        auto sources = measurements();
        sources[3].ref.node = take(IdFactory::generate<NodeId>());
        sources[2].value.reset();
        FormattingEditor editor({}, {}, sources, nullptr);
        show(editor);
        click(editor, "formatAdd");
        modal([&] { click(editor, "formatArray"); }, [&](QDialog& dialog) {
            QVERIFY(!button(dialog, "formatPair")->isEnabled());
            click(dialog, "formatArrayAdd");
            auto* entry = dialog.findChild<QLineEdit*>("formatItemText_0");
            QVERIFY(entry);
            entry->setText("X");
            click(dialog, "formatArrayAdd");
            auto* from = dialog.findChild<QComboBox*>("formatItemSource_1");
            QVERIFY(from);
            from->setCurrentIndex(3);
            QCOMPARE(dialog.findChild<QLabel*>("formatPreview")->text(), "待执行");
            click(dialog, "formatItemUp_1");
            click(dialog, "formatConfirm");
        });
        QCOMPARE(editor.bindings().size(), 1u);
        sources[2].value = take(DataValue::list(DataType::real(), {take(DataValue::real(5.))}));
        QCOMPARE(take(evaluate(editor, sources)), "(5.000;X)");
    }
};
} // namespace visionpro::ui

QTEST_MAIN(visionpro::ui::FormattingEditorTests)
#include "formatting_editor_tests.moc"
