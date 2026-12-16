#include "control_scene.hpp"
#include "editor_inspector.hpp"
#include "empty_solution.hpp"
#include "image_source_fields.hpp"
#include "module_config.hpp"
#include "module_preview.hpp"
#include "production_tool_catalog.hpp"

#include <visionpro/core/id_factory.hpp>
#include <QComboBox>
#include <QLineEdit>
#include <QPushButton>
#include <QSpinBox>
#include <QTabBar>
#include <QTest>
#include <QUndoStack>

#include <algorithm>
#include <stdexcept>

namespace visionpro::ui {
namespace {
using namespace core;
using namespace workflow;

template<class T> T take(Result<T> result)
{
    if (const auto* issue = std::get_if<Diagnostic>(&result)) { throw std::runtime_error(issue->message); }
    return std::get<T>(std::move(result));
}

struct Fixture {
    ToolRegistry tools = take(app::make_production_tool_registry());
    Solution initial = take(make_empty_solution("Module configuration"));
    WorkflowId flow = initial.workflows.front().id;
    ControlGraphModel model{initial, flow, tools};
    ControlScene scene{model};
    EditorInspector inspector{model, scene, tools};
    NodeId add(std::string_view type)
    {
        if (!scene.add_tool(source_key<ToolTypeId>(type), {0, 0})) { throw std::runtime_error("Cannot add module"); }
        return scene.selected_nodes().front();
    }
    const Node& node(NodeId id) const { return *find_node(model.draft().workflows.front(), id); }
    QTabBar* open(NodeId id)
    {
        inspector.enable_module_preview();
        inspector.resize(1060, 640);
        inspector.pin(NodeTarget{flow, id});
        inspector.show();
        QCoreApplication::processEvents();
        return inspector.findChild<QTabBar*>("moduleConfigTabs");
    }
    template<class W> W* active(const char* name, const QString& key = {}) const
    {
        for (auto* field : inspector.findChildren<W*>(QString::fromLatin1(name))) {
            if (field->isVisible() && (key.isEmpty() || field->property("bindingTarget") == key)) { return field; }
        }
        return nullptr;
    }
};
} // namespace

class ModuleConfigTests final : public QObject {
    Q_OBJECT
private slots:
    void production_pages_and_standard_fallback()
    {
        Fixture f;
        struct Expected { const char* type; int pages; bool visual; bool active; };
        const Expected expected[] = {
            {"visionpro.image.source", 1, true}, {"visionpro.image.threshold", 3, true},
            {"visionpro.locate.blob_analysis", 3, true}, {"visionpro.image.output", 3, true},
            {"visionpro.logic.condition_detection", 2}, {"visionpro.logic.branch", 1},
            {"visionpro.logic.format", 2}, {"visionpro.communication.send_data", 2, false, true}};
        for (const auto& entry : expected) {
            const auto id = f.add(entry.type);
            const auto& node = f.node(id);
            auto descriptor = *f.tools.find_descriptor(source_key<ToolTypeId>(entry.type));
            const auto spec = ModuleEditorRegistry::describe(specialize_tool(descriptor, node), node, true);
            QVERIFY2(spec.registered, entry.type);
            QCOMPARE(spec.pages.size(), static_cast<std::size_t>(entry.pages));
            QCOMPARE(spec.image_preview, entry.visual);
            QCOMPARE(spec.active_debug, entry.active);
            QCOMPARE(spec.pages.front().id, ConfigPage::Basic);
            auto* tabs = f.open(id);
            QCOMPARE(tabs->count(), entry.pages);
            QCOMPARE(tabs->isVisible(), entry.pages > 1);
            QCOMPARE(bool(f.inspector.module_preview()), entry.visual);
            if (!is_image_threshold(&node)) { continue; }
            descriptor.id = source_key<ToolTypeId>("example.standard");
            const auto automatic = ModuleEditorRegistry::describe(descriptor, node, true);
            QVERIFY(!automatic.registered);
            const auto* run = automatic.find(ConfigPage::Run);
            QVERIFY(run);
            QCOMPARE(run->sections.front().fields.size(), descriptor.parameters.size());
        }
    }

    void restore_run_page_preserves_roi_and_undo()
    {
        Fixture f;
        const auto id = f.add("visionpro.image.threshold");
        auto* tabs = f.open(id);
        const auto roi = *source_value(f.node(id), "roi");
        tabs->setCurrentIndex(1);
        auto* low = f.active<QSpinBox>("inlineConstant", "low_threshold");
        QVERIFY(low);
        low->setValue(49);
        QTRY_VERIFY(f.active<QPushButton>("resetParameter", "low_threshold"));
        f.active<QPushButton>("resetParameter", "low_threshold")->click();
        QTRY_VERIFY(!source_value(f.node(id), "low_threshold"));
        f.scene.undoStack().undo();
        QTRY_VERIFY(f.active<QSpinBox>("inlineConstant", "low_threshold")->value() == 49);
        auto* method = f.active<QComboBox>("inlineConstant", "method");
        QVERIFY(method && method->findData("Gaussian") >= 0);
        method->setCurrentIndex(method->findData("Gaussian"));
        method->activated(method->currentIndex());
        QTRY_VERIFY(f.active<QSpinBox>("inlineConstant", "gaussian_kernel"));
        QVERIFY(!f.active<QSpinBox>("inlineConstant", "low_threshold"));
        QCOMPARE(*source_value(f.node(id), "low_threshold")->as_int64(), 49);
        const int before = f.scene.undoStack().index();
        auto* reset = f.active<QPushButton>("resetRunParameters");
        QVERIFY(reset && reset->isEnabled());
        reset->click();
        QTRY_VERIFY(f.active<QSpinBox>("inlineConstant", "low_threshold"));
        QCOMPARE(f.active<QSpinBox>("inlineConstant", "low_threshold")->value(), 128);
        QCOMPARE(tabs->currentIndex(), 1);
        QCOMPARE(f.scene.undoStack().index(), before + 1);
        QVERIFY(roi == *source_value(f.node(id), "roi"));
        f.scene.undoStack().undo();
        QTRY_VERIFY(f.active<QSpinBox>("inlineConstant", "gaussian_kernel"));
        QCOMPARE(*source_value(f.node(id), "low_threshold")->as_int64(), 49);
    }

    void image_shields_keep_the_geometric_binding()
    {
        Fixture f;
        const auto id = f.add("visionpro.image.threshold");
        f.open(id);
        const auto prior = *source_value(f.node(id), "roi")->as_region2d();
        const auto mode = [&] { return f.active<QComboBox>("inlineConstant", "roi_mode"); };
        QVERIFY(mode());
        mode()->setCurrentIndex(mode()->findData("Image"));
        mode()->activated(mode()->currentIndex());
        QTRY_VERIFY(f.active<QPushButton>("editBinding", "mask_source"));
        auto* edit = f.active<QPushButton>("editRegion");
        QVERIFY(edit);
        edit->click();
        auto* add = f.active<QPushButton>("addRoiExclusion");
        QVERIFY(add);
        add->click();
        auto* shield = f.active<QWidget>("roiExclusionEditor");
        QVERIFY(shield);
        shield->findChild<QComboBox*>("roiSource")->setCurrentText(QStringLiteral("矩形"));
        f.active<QPushButton>("roiApply")->click();
        f.active<QPushButton>("roiApply")->click();
        QTRY_VERIFY(mode());
        mode()->setCurrentIndex(mode()->findData("Geometry"));
        mode()->activated(mode()->currentIndex());
        QTRY_VERIFY(!f.active<QPushButton>("editBinding", "mask_source"));
        const auto* stored = source_value(f.node(id), "roi");
        QVERIFY(stored && stored->as_region2d());
        QVERIFY(stored->as_region2d()->source == prior.source);
        QCOMPARE(stored->as_region2d()->exclusions.size(), 1U);
    }

    void embedded_region_commit_and_cancel()
    {
        Fixture f;
        const auto id = f.add("visionpro.image.threshold");
        auto* tabs = f.open(id);
        const auto prior = *source_value(f.node(id), "roi");
        const int before = f.scene.undoStack().index();
        for (bool apply : {false, true}) {
            auto* draw = f.active<QPushButton>("editRegion");
            QVERIFY(draw);
            draw->click();
            auto* panel = f.active<QWidget>("roiInlineEditor");
            QVERIFY(panel && !tabs->isVisible() && !QApplication::activeModalWidget());
            panel->findChild<QComboBox*>("roiSource")->setCurrentText(QStringLiteral("矩形"));
            panel->findChild<QLineEdit*>("roiWidth")->setText("40");
            panel->findChild<QPushButton*>(apply ? "roiApply" : "roiCancel")->click();
            QTRY_VERIFY(tabs->isVisible() && f.inspector.module_preview()->isVisible());
            if (!apply) {
                QCOMPARE(f.scene.undoStack().index(), before);
                QVERIFY(prior == *source_value(f.node(id), "roi"));
            }
        }
        QCOMPARE(f.scene.undoStack().index(), before + 1);
        const auto& shape = std::get<RegionPrimitive>(source_value(f.node(id), "roi")->as_region2d()->source);
        QCOMPARE(std::get<AxisAlignedRect>(shape.geometry).width, 40.0);
        f.scene.undoStack().undo();
        QVERIFY(prior == *source_value(f.node(id), "roi"));
    }
};
} // namespace visionpro::ui

QTEST_MAIN(visionpro::ui::ModuleConfigTests)
#include "module_config_tests.moc"
