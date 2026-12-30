#include "image_view.hpp"
#include "roi_editor.hpp"
#include "context_menu_capture.hpp"

#include <visionpro/core/id_factory.hpp>
#include <visionpro/core/schema_id_factory.hpp>
#include <visionpro/core/tool_registry.hpp>

#include <QAction>
#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QContextMenuEvent>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMessageBox>
#include <QPushButton>
#include <QSignalSpy>
#include <QTest>

#include <array>
#include <cmath>
#include <stdexcept>

namespace visionpro::ui {
namespace {
using namespace core;

template<class T> T take(Result<T> value)
{
    if (const auto* issue = std::get_if<Diagnostic>(&value)) { throw std::runtime_error(issue->message); }
    return std::get<T>(std::move(value));
}

RegionDefinition sample_region()
{
    const auto frame = take(SchemaIdFactory::parse<CoordinateSystemId>("camera"));
    constexpr auto pixels = MeasurementUnit::Pixel;
    return {take(IdFactory::generate<RegionId>()), frame, pixels,
        RegionPrimitive{frame, pixels, RotatedRect{60, 50, 75, 60, 0.2}},
        {RegionPrimitive{frame, pixels, RingRegion{40, 50, 3, 9}}, RegionPrimitive{frame, pixels, CircleRegion{76, 50, 6}}}};
}

struct Host : QWidget {
    ImageView* view = new ImageView(this);
    QWidget* panel{};
    int completed{};
    std::optional<RegionDefinition> result;

    explicit Host(bool with_image = true, bool shields_only = false, const RegionDefinition* initial = nullptr,
        const RegionCapabilities* capabilities = nullptr)
    {
        const auto frame = take(SchemaIdFactory::parse<CoordinateSystemId>("camera"));
        constexpr auto pixels = MeasurementUnit::Pixel;
        workflow::Solution solution{take(IdFactory::generate<SolutionId>()), "ROI", 1, 1, {}};
        solution.coordinates.push_back({frame, CoordinateKind::Image, pixels, {0,0}, {1,0}, {0,-1}, Handedness::LeftHanded});
        const auto registry = take(ToolRegistry::create({}));
        const RegionDefinition region{take(IdFactory::generate<RegionId>()), frame, pixels,
            RegionPrimitive{frame, pixels, FullImageRegion{}}, {}};
        std::array<std::byte, 120 * 100> samples{};
        const auto image = take(ImageHandle::copy({120,100,120,{PixelDepth::UInt8,ChannelOrder::Mono}}, samples, frame));
        // All inputs expire before the first interaction with the embedded panel.
        const RoiEditContext context{solution, registry, nullptr, nullptr, capabilities, {}, with_image ? &image : nullptr,
            shields_only, [](const InheritedRegion&) { return take(DataValue::region2d(sample_region())); }};
        panel = make_roi_editor(this, *view, context, initial ? initial : &region, [this](auto value) {
            result = std::move(value);
            ++completed;
        });
        auto* row = new QHBoxLayout(this);
        row->addWidget(view, 3);
        row->addWidget(panel, 2);
        resize(1040, 680);
        show();
        QCoreApplication::processEvents();
    }

    void drag(QPointF from, QPointF to)
    {
        QTest::mousePress(view->viewport(), Qt::LeftButton, Qt::NoModifier, view->mapFromScene(from));
        QTest::mouseMove(view->viewport(), view->mapFromScene((from + to) / 2));
        QTest::mouseRelease(view->viewport(), Qt::LeftButton, Qt::NoModifier, view->mapFromScene(to));
        QCoreApplication::processEvents();
    }
    QLineEdit* field(const char* name) const { return panel->findChild<QLineEdit*>(name); }
    double number(const char* name) const { return field(name)->text().toDouble(); }
    void select(const QString& name) { panel->findChild<QComboBox*>("roiSource")->setCurrentText(name); }
    void click(const char* name) { panel->findChild<QPushButton*>(name)->click(); }

    QMenu* right_click(QPointF point)
    {
        QCoreApplication::processEvents();
        auto* viewport = view->viewport();
        const auto pos = view->mapFromScene(point);
        QTest::mouseClick(viewport, Qt::RightButton, {}, pos);
        QContextMenuEvent request(QContextMenuEvent::Mouse, pos, viewport->mapToGlobal(pos));
        QCoreApplication::sendEvent(viewport, &request);
        QCoreApplication::processEvents();
        return qobject_cast<QMenu*>(QApplication::activePopupWidget());
    }

    void remove(QMenu* menu)
    {
        QVERIFY(menu && menu->objectName() == "roiContextMenu");
        QCOMPARE(menu->actions().size(), 1);
        auto* action = menu->actions().front();
        QCOMPARE(action->text(), QStringLiteral("删除"));
        QVERIFY(action->isEnabled());
        QTest::mouseClick(menu, Qt::LeftButton, {}, menu->actionGeometry(action).center());
        QCoreApplication::processEvents();
    }
};

class RoiEditorTests final : public QObject {
    Q_OBJECT

private slots:
    void deletes_hit_geometry_in_draft()
    {
        const auto original = sample_region();
        Host host(true, false, &original);
        host.view->zoom_by(1.6);
        host.view->centerOn(55, 50);
        host.view->setContextMenuPolicy(Qt::CustomContextMenu);
        QSignalSpy base(host.view, &QWidget::customContextMenuRequested);
        auto* list = host.panel->findChild<QListWidget*>("roiExclusions");
        list->setCurrentRow(1);
        auto* menu = host.right_click({46, 50});
        QVERIFY(menu && menu->objectName() == "roiContextMenu");
        capture_context_menu(host, QStringLiteral("phase2-roi"));
        host.remove(menu);
        QCOMPARE(list->count(), 1);
        QCOMPARE(host.completed, 0);
        for (auto answer : {QMessageBox::Cancel, QMessageBox::Yes}) {
            host.remove(host.right_click({60, 50}));
            auto* prompt = qobject_cast<QMessageBox*>(QApplication::activeModalWidget());
            QVERIFY(prompt && prompt->text().contains("全图"));
            QCOMPARE(prompt->standardButton(prompt->defaultButton()), QMessageBox::Cancel);
            QTest::mouseClick(prompt->button(answer), Qt::LeftButton);
            QCoreApplication::processEvents();
            QCOMPARE(host.completed, 0);
            QCOMPARE(host.panel->findChild<QComboBox*>("roiSource")->currentText(),
                answer == QMessageBox::Yes ? QStringLiteral("全图") : QStringLiteral("旋转矩形"));
        }
        QCOMPARE(base.count(), 0);
        QVERIFY(!host.right_click({60, 50}));
        QCOMPARE(base.count(), 1);
        host.click("roiApply");
        QVERIFY(host.result && host.result->id == original.id && host.result->coordinate_frame == original.coordinate_frame);
        QVERIFY(std::holds_alternative<FullImageRegion>(std::get<RegionPrimitive>(host.result->source).geometry));
        QVERIFY(host.result->exclusions == std::vector<RegionSource>{original.exclusions.back()});
    }

    void shields_keep_dormant_roi_and_reject_stale_delete()
    {
        const auto original = sample_region();
        Host host(true, true, &original);
        auto* menu = host.right_click({40, 50}); // The hole in the ring exposes the image.
        QVERIFY(menu && menu->objectName() == "imageContextMenu");
        menu->close();
        auto* list = host.panel->findChild<QListWidget*>("roiExclusions");
        menu = host.right_click({46, 50});
        QVERIFY(menu && menu->objectName() == "roiContextMenu");
        list->setCurrentRow(0);
        host.click("removeRoiExclusion");
        host.remove(menu);
        QCOMPARE(list->count(), 1);
        host.remove(host.right_click({76, 50}));
        host.click("roiApply");
        QVERIFY(host.result && host.result->source == original.source && host.result->exclusions.empty());
        QCOMPARE(host.result->empty_policy, original.empty_policy);
    }

    void prevents_delete_during_drag_and_without_fallback()
    {
        auto region = sample_region();
        region.exclusions.clear();
        RegionCapabilities caps{{RegionShapeKind::RotatedRect}, {RegionBoundaryPolicy::Reject}};
        Host host(true, false, &region, &caps);
        auto* viewport = host.view->viewport();
        const auto center = host.view->mapFromScene(QPointF(60, 50));
        QTest::mousePress(viewport, Qt::LeftButton, {}, center);
        QVERIFY(!host.right_click({60, 50}));
        QTest::mouseRelease(viewport, Qt::LeftButton, {}, center);
        auto* menu = host.right_click({60, 50});
        QVERIFY(menu && menu->objectName() == "roiContextMenu");
        QCOMPARE(menu->actions().size(), 1);
        QVERIFY(!menu->actions().front()->isEnabled());
        menu->close();
        host.click("roiCancel");
        QVERIFY(host.completed == 1 && !host.result);
    }

    void resolved_inherited_geometry_is_read_only()
    {
        auto region = sample_region();
        region.source = InheritedRegion{take(IdFactory::generate<WorkflowId>()), take(IdFactory::generate<NodeId>()),
            take(SchemaIdFactory::parse<OutputId>("region")), region.coordinate_frame, region.unit};
        region.exclusions.clear();
        Host host(true, false, &region);
        const auto* message = host.panel->findChild<QLabel*>("roiInheritedState");
        QVERIFY(message && message->isVisible() && message->text().contains("只读"));
        for (auto point : {QPointF(60, 50), QPointF(76, 50)}) {
            auto* menu = host.right_click(point);
            QVERIFY(menu && menu->objectName() == "imageContextMenu");
            menu->close();
        }
        host.click("roiApply");
        QVERIFY(host.result && *host.result == region);
    }

    void edits_ring_and_sector_in_image_coordinates()
    {
        Host host;
        auto* global_undo = host.addAction(QStringLiteral("撤销方案"), QKeySequence(QKeySequence::Undo));
        QSignalSpy edits(global_undo, &QAction::triggered);
        host.view->setFocus();
        QTest::keySequence(host.view, QKeySequence(QKeySequence::Undo));
        QCOMPARE(edits.size(), 0);
        host.select(QStringLiteral("圆环"));
        host.panel->findChild<QCheckBox*>("roiDrawRectangle")->setChecked(true);
        host.drag({50, 50}, {74, 50});
        QVERIFY(std::abs(host.number("roiX") - 50) < 0.5);
        QVERIFY(std::abs(host.number("roiRadius") - 24) < 0.5);
        host.field("roiInnerRadius")->setText("8");
        host.drag({58, 50}, {62, 50});
        QVERIFY(std::abs(host.number("roiInnerRadius") - 12) < 0.5);
        QTest::keySequence(host.view, QKeySequence(QKeySequence::Undo));
        QCOMPARE(host.number("roiInnerRadius"), 8);
        QTest::keySequence(host.view, QKeySequence(QKeySequence::Redo));
        QVERIFY(std::abs(host.number("roiInnerRadius") - 12) < 0.5);
        host.select(QStringLiteral("圆弧"));
        host.drag({50, 68}, {32, 50});
        QVERIFY(std::abs(host.number("roiSweep") - 180) < 1);
        host.drag({74, 50}, {50, 74});
        QVERIFY(std::abs(host.number("roiStart") - 90) < 1);
        QVERIFY(std::abs(host.number("roiSweep") - 90) < 1);
        host.click("roiApply");
        QCOMPARE(host.completed, 1);
        QVERIFY(host.result);
        const auto& sector = std::get<SectorRingRegion>(std::get<RegionPrimitive>(host.result->source).geometry);
        QVERIFY(std::abs(sector.outer_radius - 24) < 0.5);
        QVERIFY(std::abs(sector.inner_radius - 12) < 0.5);
        QCOMPARE(edits.size(), 0);
        QTest::keySequence(host.view, QKeySequence(QKeySequence::Undo));
        QCOMPARE(edits.size(), 1);
    }

    void edits_polygon_and_shields_without_touching_main_source()
    {
        Host host;
        host.select(QStringLiteral("多边形"));
        host.panel->findChild<QCheckBox*>("roiDrawRectangle")->setChecked(true);
        for (auto p : {QPointF(10,10), QPointF(90,10), QPointF(90,70)}) {
            QTest::mouseClick(host.view->viewport(), Qt::LeftButton, Qt::NoModifier, host.view->mapFromScene(p));
        }
        host.drag({90,70}, {80,65});
        host.click("addRoiExclusion");
        auto* shield = host.panel->findChild<QWidget*>("roiExclusionEditor");
        QVERIFY(shield && shield->isVisible());
        shield->findChild<QComboBox*>("roiSource")->setCurrentText(QStringLiteral("圆"));
        shield->findChild<QCheckBox*>("roiDrawRectangle")->setChecked(true);
        host.drag({60,25}, {66,25});
        host.click("roiApply");
        QCOMPARE(host.completed, 0);
        QCOMPARE(host.panel->findChild<QListWidget*>("roiExclusions")->count(), 1);
        host.click("editRoiExclusion");
        host.drag({60,25}, {70,25});
        host.click("roiCancel");
        host.click("roiApply");
        QCOMPARE(host.completed, 1);
        QVERIFY(host.result);
        const auto& polygon = std::get<PolygonRegion>(std::get<RegionPrimitive>(host.result->source).geometry);
        QCOMPARE(polygon.vertices.size(), 3);
        QVERIFY(std::abs(polygon.vertices.back().x - 80) < 0.5);
        QCOMPARE(host.result->exclusions.size(), 1);
        const auto& exclusion = std::get<RegionPrimitive>(host.result->exclusions.front());
        const auto& circle = std::get<CircleRegion>(exclusion.geometry);
        QVERIFY(std::abs(circle.center_x - 60) < 0.5);
        QVERIFY(std::abs(circle.radius - 6) < 0.5);
    }

    void validates_numeric_edit_without_preview_and_cancels_once()
    {
        Host host(false);
        host.select(QStringLiteral("矩形"));
        host.field("roiWidth")->setText("-2");
        host.click("roiApply");
        QCOMPARE(host.completed, 0);
        host.field("roiWidth")->setText("40");
        host.click("roiCancel");
        host.click("roiApply");
        QCOMPARE(host.completed, 1);
        QVERIFY(!host.result);
    }

    void edits_shields_for_image_roi_and_keeps_the_main_source()
    {
        Host host(true, true);
        QVERIFY(!host.panel->findChild<QComboBox*>("roiSource")->isVisible());
        host.click("addRoiExclusion");
        auto* shield = host.panel->findChild<QWidget*>("roiExclusionEditor");
        QVERIFY(shield);
        shield->findChild<QComboBox*>("roiSource")->setCurrentText(QStringLiteral("矩形"));
        shield->findChild<QCheckBox*>("roiDrawRectangle")->setChecked(true);
        host.drag({20,20}, {60,60});
        host.click("roiApply");
        host.click("roiApply");
        QCOMPARE(host.completed, 1);
        QVERIFY(host.result);
        QVERIFY(std::holds_alternative<FullImageRegion>(std::get<RegionPrimitive>(host.result->source).geometry));
        QCOMPARE(host.result->exclusions.size(), 1);
        const auto& box = std::get<AxisAlignedRect>(std::get<RegionPrimitive>(host.result->exclusions.front()).geometry);
        QVERIFY(std::abs(box.width - 40) < 0.5);
    }

    void detaches_when_host_discards_an_unfinished_edit()
    {
        Host host;
        host.select(QStringLiteral("矩形"));
        host.panel->findChild<QCheckBox*>("roiDrawRectangle")->setChecked(true);
        host.drag({10,10}, {70,60});
        host.drag({70,60}, {85,70});
        QVERIFY(std::abs(host.number("roiWidth") - 75) < 0.5);
        delete host.panel;
        QSignalSpy picked(host.view, &ImageView::rectangle_drawn);
        host.drag({20,20}, {40,40});
        QCOMPARE(host.completed, 0);
        QCOMPARE(picked.size(), 0);
    }
};
} // namespace
} // namespace visionpro::ui

QTEST_MAIN(visionpro::ui::RoiEditorTests)
#include "roi_editor_tests.moc"
