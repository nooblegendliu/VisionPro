#include "image_view.hpp"
#include "image_panel.hpp"

#include <visionpro/core/id_factory.hpp>
#include <visionpro/core/schema_id_factory.hpp>

#include <QGraphicsPathItem>
#include <QGraphicsScene>
#include <QCheckBox>
#include <QComboBox>
#include <QDialog>
#include <QDoubleSpinBox>
#include <QGroupBox>
#include <QLabel>
#include <QListView>
#include <QToolButton>
#include <QMouseEvent>
#include <QSignalSpy>
#include <QTest>
#include <QWheelEvent>

#include <algorithm>
#include <array>
#include <cmath>
#include <numbers>
#include <stdexcept>

namespace {

using namespace visionpro;

constexpr core::PixelFormat mono8{core::PixelDepth::UInt8, core::ChannelOrder::Mono};

template<class T>
T take(core::Result<T> result)
{
    if (const auto* diagnostic = std::get_if<core::Diagnostic>(&result)) {
        throw std::runtime_error(diagnostic->message);
    }
    return std::get<T>(std::move(result));
}

core::CoordinateSystemId frame(std::string_view name)
{
    return take(core::SchemaIdFactory::parse<core::CoordinateSystemId>(name));
}

core::ImageHandle cropped_bgr()
{
    std::array<std::byte, 48> source;
    source.fill(std::byte{238});
    for (std::size_t y = 0; y < 3; ++y) {
        for (std::size_t x = 0; x < 4; ++x) {
            const auto pixel = 16 * y + 3 * x;
            source[pixel] = static_cast<std::byte>(10 * x + y);
            source[pixel + 1] = static_cast<std::byte>(60 + 10 * x + y);
            source[pixel + 2] = static_cast<std::byte>(120 + 10 * x + y);
        }
    }
    const auto root = take(core::ImageHandle::copy({4, 3, 16, {core::PixelDepth::UInt8, core::ChannelOrder::BGR}},
        source, frame("root")));
    return take(root.crop({1, 1, 2, 2}, frame("cropped")));
}

core::ImageHandle cropped_mono(const core::PixelRect& rectangle)
{
    const std::vector<std::byte> pixels(96 * 72, std::byte{40});
    const auto root = take(core::ImageHandle::copy({96, 72, 96, mono8}, pixels, frame("root")));
    return take(root.crop(rectangle, frame("cropped")));
}

void move_pointer(QWidget* viewport, const QPoint& position, Qt::MouseButtons buttons = Qt::NoButton)
{
    QMouseEvent move(QEvent::MouseMove, position, viewport->mapToGlobal(position), Qt::NoButton, buttons, Qt::NoModifier);
    QCoreApplication::sendEvent(viewport, &move);
}

QImage render_viewport(ui::ImageView& view)
{
    QImage raster(view.viewport()->size(), QImage::Format_ARGB32);
    view.viewport()->render(&raster);
    return raster;
}

std::vector<QPainterPath> visible_paths(const ui::ImageView& view)
{
    std::vector<QPainterPath> paths;
    for (const auto* item : view.scene()->items(Qt::AscendingOrder)) {
        const auto* outline = qgraphicsitem_cast<const QGraphicsPathItem*>(item);
        if (outline && outline->isVisible() && !outline->path().isEmpty()) { paths.push_back(outline->path()); }
    }
    return paths;
}

class ImageViewTests final : public QObject {
    Q_OBJECT

private slots:
    void owns_and_displays_strided_cropped_bgr();
    void rgb24_preserves_channels_and_pixel_readout();
    void aligns_effective_mask_and_geometry_in_the_crop();
    void preserves_business_coordinates_through_zoom_pan_and_draw();
    void edits_rotated_rectangle_with_one_commit_per_gesture();
    void keyboard_pixel_inspection_and_compatible_frames();
    void panel_sources_navigation_and_pixel_overlay();
    void crosshair_drag_and_lock();
};

void ImageViewTests::panel_sources_navigation_and_pixel_overlay()
{
    ui::ImagePanel panel;
    panel.set_mode(ui::ImagePanel::Mode::Module);
    panel.resize(620, 360);
    panel.show();
    QVERIFY(QTest::qWaitForWindowExposed(&panel));
    panel.set_sources({"output", "predecessor"}, 0);
    take(panel.set_frame(cropped_bgr()));
    auto* view = panel.findChild<ui::ImageView*>("imageView");
    auto* readout = view->viewport()->findChild<QLabel*>("viewportReadout");
    QVERIFY(readout && readout->isVisible() && readout->testAttribute(Qt::WA_TransparentForMouseEvents));
    move_pointer(view->viewport(), view->mapFromScene(QPointF(1, 1)));
    QVERIFY(readout->text().contains("R:142") && readout->text().contains("B:22"));
    QVERIFY(readout->text().contains("X:1") && readout->text().contains("Y:1"));
    QCOMPARE(readout->geometry().bottomRight(), view->viewport()->rect().bottomRight());

    auto* picker = panel.findChild<QComboBox*>("workspaceImageSource");
    QSignalSpy layers(&panel, &ui::ImagePanel::layers_changed);
    picker->showPopup();
    auto* list = picker->view();
    const auto item = picker->model()->index(1, 0);
    list->setCurrentIndex(item);
    QTest::keyClick(list, Qt::Key_Space);
    QCOMPARE(layers.count(), 1);
    QCOMPARE(panel.overlay_rows(), std::vector<int>{1});
    QCOMPARE(panel.selected_source(), 0);
    picker->hidePopup();
    panel.set_navigation(0, 2, false);
    auto* back = panel.findChild<QToolButton*>("viewportPreviousImage");
    auto* next = panel.findChild<QToolButton*>("viewportNextImage");
    QVERIFY(back && next && !back->isEnabled() && next->isVisible());
    QSignalSpy advance(&panel, &ui::ImagePanel::next_requested);
    next->click();
    QCOMPARE(advance.count(), 1);
    panel.set_navigation(0, 2, true);
    QVERIFY(back->isVisible() && next->isVisible() && !back->isEnabled() && !next->isEnabled());
    panel.set_navigation(0, 1, false);
    QVERIFY(back->isVisible() && next->isVisible() && !back->isEnabled() && !next->isEnabled());
    panel.set_navigation(-1, 0, false);
    QVERIFY(!back->isVisible() && !next->isVisible());

    panel.set_input_views({{"first", cropped_bgr()}, {"second", cropped_mono({0,0,30,20})}});
    panel.findChild<QToolButton*>("imageDual")->click();
    auto* inputs = panel.findChild<QComboBox*>("subscribedInputs");
    auto* left = panel.findChild<ui::ImageView*>("subscribedInputImage");
    QVERIFY(inputs && inputs->isVisible() && left && left->isVisible());
    QCOMPARE(inputs->count(), 2);
    inputs->setCurrentIndex(1);
    const auto pixel = left->pixel_at(left->mapFromScene(QPointF(1,1)));
    QVERIFY(pixel && pixel->order == core::ChannelOrder::Mono);
    QCOMPARE(panel.selected_source(), 0);
    panel.clear_frame();
    QVERIFY(!left->isVisible() && !readout->isVisible() && inputs->count() == 0);
}

void ImageViewTests::crosshair_drag_and_lock()
{
    ui::ImageView view;
    view.resize(500, 340);
    view.show();
    QVERIFY(QTest::qWaitForWindowExposed(&view));
    take(view.set_image(cropped_mono({0,0,90,70})));
    view.configure_crosshairs();
    auto* box = view.findChild<QGroupBox*>("crosshair1");
    QVERIFY(box);
    box->setChecked(true);
    auto* x = box->findChild<QDoubleSpinBox*>("coordinateX");
    auto* y = box->findChild<QDoubleSpinBox*>("coordinateY");
    const auto drag = [&](QPointF target) {
        auto* viewport = view.viewport();
        const auto start = view.mapFromScene(QPointF(x->value(), y->value()));
        const auto end = view.mapFromScene(target);
        QTest::mousePress(viewport, Qt::LeftButton, Qt::NoModifier, start);
        move_pointer(viewport, end, Qt::LeftButton);
        QTest::mouseRelease(viewport, Qt::LeftButton, Qt::NoModifier, end);
    };
    drag({10, 12});
    QVERIFY(std::abs(x->value() - 10) < 0.2 && std::abs(y->value() - 12) < 0.2);
    const QPointF recorded(x->value(), y->value());
    box->findChild<QCheckBox*>("lockCrosshair")->setChecked(true);
    drag({26, 36});
    QCOMPARE(QPointF(x->value(), y->value()), recorded);
}

void ImageViewTests::edits_rotated_rectangle_with_one_commit_per_gesture()
{
    ui::ImageView view;
    view.resize(640, 480);
    view.show();
    QVERIFY(QTest::qWaitForWindowExposed(&view));
    take(view.set_image(cropped_mono({0, 0, 90, 70})));
    const core::RotatedRect original{40, 35, 20, 12, std::numbers::pi / 2};
    view.set_editable_rectangle(original);
    std::vector<core::RotatedRect> commits;
    connect(&view, &ui::ImageView::rectangle_edited, &view, [&](const auto& box) { commits.push_back(box); });
    auto* viewport = view.viewport();
    const auto drag = [&](QPoint from, QPoint to, bool cancel = false) {
        QTest::mousePress(viewport, Qt::LeftButton, Qt::NoModifier, from);
        move_pointer(viewport, (from + to) / 2, Qt::LeftButton);
        move_pointer(viewport, to, Qt::LeftButton);
        if (cancel) { QTest::keyClick(&view, Qt::Key_Escape); }
        QTest::mouseRelease(viewport, Qt::LeftButton, Qt::NoModifier, to);
    };
    const auto point = [&](double x, double y) { return view.mapFromScene(QPointF(x, y)); };
    drag(point(40, 35), point(43, 38), true);
    QVERIFY(commits.empty());
    drag(point(40, 35), point(43, 38));
    QCOMPARE(commits.size(), 1u);
    QVERIFY(std::abs(commits.back().center_x - 43) < 0.25 && std::abs(commits.back().center_y - 38) < 0.25);
    // Width points down in the image. Resizing its positive edge anchors the opposite edge.
    drag(point(43, 48), point(43, 53));
    QCOMPARE(commits.size(), 2u);
    const auto resized = commits.back();
    QVERIFY(std::abs(resized.width - 25) < 0.25 && std::abs(resized.center_y - resized.width / 2 - 28) < 0.25);
    QCOMPARE(resized.height, original.height);
    const auto center = point(resized.center_x, resized.center_y);
    const auto rotate = point(resized.center_x + resized.height / 2, resized.center_y) + QPoint(22, 0);
    drag(rotate, center + QPoint(0, rotate.x() - center.x()));
    QCOMPARE(commits.size(), 3u);
    QVERIFY(std::abs(std::abs(commits.back().angle_radians) - std::numbers::pi) < 0.05);
    QCOMPARE(commits.back().width, resized.width);
    view.set_editable_rectangle({});
    drag(center, center + QPoint(10, 10));
    QCOMPARE(commits.size(), 3u);
}

void ImageViewTests::owns_and_displays_strided_cropped_bgr()
{
    const auto converted = take(ui::to_display_image(cropped_bgr()));
    QCOMPARE(converted.size(), QSize(2, 2));
    QCOMPARE(converted.pixelColor(0, 0), QColor(131, 71, 11));
    QCOMPARE(converted.pixelColor(1, 0), QColor(141, 81, 21));
    QCOMPARE(converted.pixelColor(0, 1), QColor(132, 72, 12));
    QCOMPARE(converted.pixelColor(1, 1), QColor(142, 82, 22));

    ui::ImageView view;
    view.resize(360, 280);
    view.show();
    QVERIFY(QTest::qWaitForWindowExposed(&view));
    take(view.set_image(cropped_bgr()));
    const QPoint position = view.mapFromScene(QPointF(1, 1));
    const auto pixel = view.pixel_at(position);
    QVERIFY(pixel.has_value());
    QCOMPARE(pixel->x, std::size_t{1});
    QCOMPARE(pixel->y, std::size_t{1});
    QCOMPARE(pixel->root_x, std::size_t{2});
    QCOMPARE(pixel->root_y, std::size_t{2});
    QCOMPARE(pixel->order, core::ChannelOrder::BGR);
    QCOMPARE(pixel->samples[0], std::uint8_t{22});
    QCOMPARE(pixel->samples[1], std::uint8_t{82});
    QCOMPARE(pixel->samples[2], std::uint8_t{142});
    QCOMPARE(render_viewport(view).pixelColor(position), QColor(142, 82, 22));

    QSignalSpy pixel_changed(&view, &ui::ImageView::pixel_changed);
    move_pointer(view.viewport(), position);
    QCOMPARE(pixel_changed.size(), qsizetype{1});
    const auto description = pixel_changed.takeFirst().front().toString();
    QVERIFY(description.contains(QStringLiteral("像素 (1, 1)")));
    QVERIFY(description.contains(QStringLiteral("根坐标 (2, 2)")));
    QVERIFY(description.contains(QStringLiteral("B 22, G 82, R 142")));
    QEvent leave(QEvent::Leave);
    QCoreApplication::sendEvent(view.viewport(), &leave);
    QCOMPARE(pixel_changed.takeFirst().front().toString(), QString{});

    const auto incompatible = take(core::ImageHandle::copy({1, 1, 2, {core::PixelDepth::UInt16, core::ChannelOrder::Mono}},
        std::array{std::byte{1}, std::byte{2}}, frame("other")));
    const auto failed = view.set_image(incompatible);
    QVERIFY(std::holds_alternative<core::Diagnostic>(failed));
    QCOMPARE(std::get<core::Diagnostic>(failed).code, core::ErrorCode::UnsupportedPixelFormat);
    QCOMPARE(render_viewport(view).pixelColor(position), QColor(142, 82, 22));
    view.clear_image();
    QVERIFY(!view.pixel_at(position));
}

void ImageViewTests::rgb24_preserves_channels_and_pixel_readout()
{
    const auto image = take(core::ImageHandle::copy({1,1,3,{core::PixelDepth::UInt8,core::ChannelOrder::RGB}},
        std::array{std::byte{190},std::byte{11},std::byte{38}}, frame("rgb")));
    QCOMPARE(take(ui::to_display_image(image)).pixelColor(0,0), QColor(190,11,38));
    ui::ImageView view;
    view.show();
    QVERIFY(QTest::qWaitForWindowExposed(&view));
    take(view.set_image(image));
    QSignalSpy changed(&view,&ui::ImageView::pixel_changed);
    move_pointer(view.viewport(),view.mapFromScene(QPointF(0,0)));
    QVERIFY(!changed.isEmpty());
    QVERIFY(changed.takeLast().front().toString().contains("R 190, G 11, B 38"));
}

void ImageViewTests::aligns_effective_mask_and_geometry_in_the_crop()
{
    const auto image = cropped_mono({2, 3, 9, 9});
    const auto placed = frame("placed");
    const auto& target = image.coordinate_frame();
    const auto px = core::MeasurementUnit::Pixel;
    const core::Transform2D correction{placed, target, px, px, core::TransformModel::Similarity,
        {1, 0, 1, 0, 1, 0, 0, 0, 1}};
    const core::RegionDefinition region{
        take(core::IdFactory::parse<core::RegionId>("00000000-0000-4000-8000-000000000001")), target, px,
        core::RegionPrimitive{placed, px, core::RotatedRect{4, 4, 4, 2, std::numbers::pi / 4}, 0, correction},
        {core::RegionPrimitive{target, px, core::AxisAlignedRect{5, 4, 1, 1}}}};
    // Fixed expected V08 members after shifting V07 and excluding (5,4).
    const std::array members{QPoint(4, 3), QPoint(5, 3), QPoint(4, 4), QPoint(6, 4), QPoint(5, 5), QPoint(6, 5)};
    std::array<std::byte, 9 * 11> pixels;
    pixels.fill(std::byte{1});
    for (const auto& member : members) {
        pixels[static_cast<std::size_t>(member.y() * 11 + member.x())] = std::byte{128};
    }
    const core::RasterMask mask{take(image.copy_with_pixels({9, 9, 11, mono8}, pixels)),
        {target, 9, 9}, {core::MaskValueMode::AtLeastThreshold, 128}};
    const std::array blobs{ui::BlobAnnotation{{4, 3, 3, 3}, {target, px, 5, 4}, 6}};

    ui::ImageView view;
    view.resize(460, 460);
    view.show();
    QVERIFY(QTest::qWaitForWindowExposed(&view));
    take(view.set_image(image));
    take(view.set_overlays(std::nullopt, mask));
    const auto member_layer = render_viewport(view);
    for (int y = 0; y < 9; ++y) {
        for (int x = 0; x < 9; ++x) {
            const auto color = member_layer.pixelColor(view.mapFromScene(QPointF(x, y)));
            const bool inside = std::ranges::find(members, QPoint(x, y)) != members.end();
            if (inside) { QVERIFY(color.green() > 80); }
            else { QCOMPARE(color, QColor(40, 40, 40)); }
        }
    }

    take(view.set_overlays(region, mask));
    take(view.append_blob_annotations(blobs, ui::ImageView::BlobMarker::Bounds, {}, true));
    take(view.append_blob_annotations(blobs, ui::ImageView::BlobMarker::Centroids, {{}, {}, 100, 3, "#7BC2FF"}, true));
    const auto outlines = visible_paths(view);
    QCOMPARE(outlines.size(), std::size_t{4});
    QCOMPARE(outlines[0].boundingRect(), QRectF(3.5, 2.5, 3, 3));
    QCOMPARE(outlines[1].boundingRect(), QRectF(3, 2, 4, 4));
    const auto a = 1 / std::sqrt(2.0);
    const auto first = outlines[2].elementAt(0);
    const auto second = outlines[2].elementAt(1);
    QVERIFY(std::abs(first.x - (5 - a)) < 1e-9 && std::abs(first.y - (4 - 3 * a)) < 1e-9);
    QVERIFY(std::abs(second.x - (5 + 3 * a)) < 1e-9 && std::abs(second.y - (4 + a)) < 1e-9);
    QVERIFY(!outlines[2].contains(QPointF(3.1, 2.1)));
    QCOMPARE(outlines[3].boundingRect(), QRectF(5, 4, 1, 1));
    const auto center_position = view.mapFromScene(QPointF(5, 4));
    // The shield starts at the centroid and is painted above appended annotations.
    view.set_roi_visible(false);
    QVERIFY(render_viewport(view).pixelColor(center_position).blue() > 200);
    view.set_roi_visible(true);
    const auto center_color = render_viewport(view).pixelColor(center_position);
    QCOMPARE(view.pixel_at(center_position)->samples[0], std::uint8_t{40});

    auto invalid_mask = mask;
    invalid_mask.mapping.target_frame = frame("other");
    QCOMPARE(std::get<core::Diagnostic>(view.set_overlays(std::nullopt, invalid_mask)).code,
        core::ErrorCode::CoordinateMismatch);
    auto deferred_mask = mask;
    deferred_mask.mapping.transform = core::Transform2D{target, target, px, px};
    deferred_mask.mapping.sampling = core::MaskSampling::Nearest;
    QCOMPARE(std::get<core::Diagnostic>(view.set_overlays(std::nullopt, deferred_mask)).code, core::ErrorCode::InvalidMask);

    auto unsupported = region;
    std::get<core::RegionPrimitive>(unsupported.source).transform->valid_domain = core::TransformDomain{0, 0, 8, 8};
    QCOMPARE(std::get<core::Diagnostic>(view.set_overlays(unsupported, mask)).code, core::ErrorCode::UnsupportedConversion);
    QCOMPARE(visible_paths(view), outlines);
    QCOMPARE(render_viewport(view).pixelColor(center_position), center_color);

    view.clear_overlays();
    QVERIFY(visible_paths(view).empty());
    auto sector = region;
    auto& shape = std::get<core::RegionPrimitive>(sector.source);
    shape.geometry = core::SectorRingRegion{4, 4, 1, 3, -std::numbers::pi / 4, std::numbers::pi / 2};
    take(view.set_overlays(sector, {}));
    const auto sector_path = visible_paths(view).front();
    QVERIFY(sector_path.contains({7, 4}));
    QVERIFY(!sector_path.contains({5.5, 4})); // Inside the translated hole.
    QVERIFY(!sector_path.contains({4, 3}));   // Outside the positive sweep.
}

void ImageViewTests::preserves_business_coordinates_through_zoom_pan_and_draw()
{
    const auto image = cropped_mono({5, 7, 80, 60});
    ui::ImageView view;
    view.resize(480, 360);
    view.show();
    QVERIFY(QTest::qWaitForWindowExposed(&view));
    take(view.set_image(image));
    const auto fitted_scale = view.transform().m11();
    const auto cursor = view.mapFromScene(QPointF(33, 21));
    const auto fixed_coordinate = view.image_coordinates(cursor);
    QVERIFY(fixed_coordinate.has_value());

    auto* viewport = view.viewport();
    QWheelEvent wheel(cursor, viewport->mapToGlobal(cursor), {}, QPoint(0, 240), Qt::NoButton,
        Qt::NoModifier, Qt::NoScrollPhase, false);
    QCoreApplication::sendEvent(viewport, &wheel);
    QVERIFY(view.transform().m11() > fitted_scale);
    const auto after_zoom = view.image_coordinates(cursor);
    QVERIFY(after_zoom.has_value());
    QVERIFY(QLineF(*after_zoom, *fixed_coordinate).length() < 3 / view.transform().m11());

    view.set_drawing_mode(ui::ImageView::DrawingMode::Rectangle);
    QSignalSpy rectangle_drawn(&view, &ui::ImageView::rectangle_drawn);
    const auto pan_end = cursor + QPoint(32, -20);
    QTest::mousePress(viewport, Qt::MiddleButton, Qt::NoModifier, cursor);
    move_pointer(viewport, pan_end, Qt::MiddleButton);
    QTest::mouseRelease(viewport, Qt::MiddleButton, Qt::NoModifier, pan_end);
    const auto after_pan = view.image_coordinates(cursor);
    QVERIFY(after_pan.has_value());
    QVERIFY(after_pan->x() < after_zoom->x() - 2);
    QVERIFY(after_pan->y() > after_zoom->y() + 1);
    QVERIFY(rectangle_drawn.isEmpty());

    const auto origin = view.mapFromScene(QPointF(24, 19));
    const auto end = view.mapFromScene(QPointF(40, 30));
    const auto crop_pixel = view.pixel_at(origin);
    QVERIFY(crop_pixel.has_value());
    QCOMPARE(crop_pixel->x, std::size_t{24});
    QCOMPARE(crop_pixel->y, std::size_t{19});
    QCOMPARE(crop_pixel->root_x, std::size_t{29});
    QCOMPARE(crop_pixel->root_y, std::size_t{26});
    QTest::mousePress(viewport, Qt::LeftButton, Qt::NoModifier, end);
    move_pointer(viewport, origin, Qt::LeftButton);
    QTest::mouseRelease(viewport, Qt::LeftButton, Qt::NoModifier, origin);
    QCOMPARE(rectangle_drawn.size(), qsizetype{1});
    const auto actual = rectangle_drawn.takeFirst().front().toRectF();
    const auto scene_rectangle = QRectF(view.mapToScene(origin), view.mapToScene(end)).normalized();
    QCOMPARE(actual, scene_rectangle);
    QVERIFY(QLineF(actual.topLeft(), QPointF(24, 19)).length() < 1 / view.transform().m11());
    QVERIFY(QLineF(actual.bottomRight(), QPointF(40, 30)).length() < 1 / view.transform().m11());
    QTest::mouseClick(viewport, Qt::LeftButton, Qt::NoModifier, origin);
    QVERIFY(rectangle_drawn.isEmpty());

    view.fit_image();
    QCOMPARE(view.transform().m11(), fitted_scale);
    QVERIFY(QLineF(*view.image_coordinates(cursor), *fixed_coordinate).length() < 1 / fitted_scale);
}

void ImageViewTests::keyboard_pixel_inspection_and_compatible_frames()
{
    ui::ImageView view;
    view.resize(400, 300);
    view.show();
    QVERIFY(QTest::qWaitForWindowExposed(&view));
    const auto image = cropped_mono({5, 7, 60, 45});
    take(view.set_image(image));
    const auto fitted = view.transform();
    QSignalSpy pixels(&view, &ui::ImageView::pixel_changed);
    move_pointer(view.viewport(), view.mapFromScene(QPointF(24, 18)));
    const auto mouse = pixels.last().front().toString();
    QVERIFY(mouse.contains(QStringLiteral("像素 (24, 18)")) && mouse.contains(QStringLiteral("根坐标 (29, 25)"))
        && mouse.contains(QStringLiteral("灰度 40")));
    QTest::keyClick(&view, Qt::Key_Right);
    QVERIFY(pixels.last().front().toString().contains(QStringLiteral("像素 (25, 18)")));
    QTest::keyClick(&view, Qt::Key_Left);
    QCOMPARE(pixels.last().front().toString(), mouse);

    QTest::keyClick(&view, Qt::Key_1);
    QVERIFY(qFuzzyCompare(view.transform().m11() * view.viewport()->devicePixelRatioF(), 1.0));
    QTest::keyClick(&view, Qt::Key_Plus);
    QVERIFY(view.transform().m11() > 1 / view.viewport()->devicePixelRatioF());
    QTest::keyClick(&view, Qt::Key_Minus);
    QVERIFY(qFuzzyCompare(view.transform().m11() * view.viewport()->devicePixelRatioF(), 1.0));

    view.fit_image();
    view.zoom_by(3);
    view.centerOn(24, 18);
    const auto zoom = view.transform();
    const auto viewport_center = view.viewport()->rect().center();
    const auto center = view.mapToScene(viewport_center);
    const std::vector<std::byte> changed(60 * 45, std::byte{72});
    take(view.set_image(take(image.copy_with_pixels({60, 45, 60, mono8}, changed)), true));
    QCOMPARE(view.transform(), zoom);
    QCOMPARE(view.mapToScene(viewport_center), center);
    QVERIFY(pixels.last().front().toString().contains(QStringLiteral("灰度 72")));

    view.clear_image(true);
    QVERIFY(!view.pixel_at(viewport_center));
    QVERIFY(pixels.last().front().toString().isEmpty());
    take(view.set_image(image, true));
    QCOMPARE(view.transform(), zoom);
    QCOMPARE(view.mapToScene(viewport_center), center);
    take(view.set_image(cropped_mono({6, 7, 60, 45}), true));
    QCOMPARE(view.transform(), fitted);
    QVERIFY(pixels.last().front().toString().isEmpty());
    view.zoom_by(3);
    take(view.set_image(cropped_mono({6, 7, 30, 20}), true));
    const auto resized = view.transform();
    view.fit_image();
    QCOMPARE(view.transform(), resized);
    QVERIFY(resized != zoom);
    view.zoom_by(2);
    const auto different_frame = take(core::ImageHandle::copy({30, 20, 30, mono8},
        std::span(changed).first(30 * 20), frame("other")));
    take(view.set_image(different_frame, true));
    QCOMPARE(view.transform(), resized);
}

} // namespace

QTEST_MAIN(ImageViewTests)
#include "image_view_tests.moc"
