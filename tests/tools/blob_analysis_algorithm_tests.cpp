#include "vision/blob_analysis_algorithm.hpp"

#include <opencv2/imgproc.hpp>

#include <algorithm>
#include <cmath>
#include <iostream>
#include <numbers>
#include <numeric>
#include <set>
#include <stdexcept>
#include <string_view>

namespace {
using namespace visionpro::tools::vision::blob_analysis;
using visionpro::core::Diagnostic;
using visionpro::core::ErrorCode;

void check(bool condition, std::string_view message)
{ if (!condition) { throw std::runtime_error(std::string(message)); } }

void close(double actual, double expected)
{ check(std::abs(actual - expected) < 1e-8, "Unexpected geometric or intensity measurement."); }

Options binary()
{
    Options o;
    o.method = Method::None;
    return o;
}

cv::Mat mask(std::initializer_list<std::string_view> rows)
{
    cv::Mat result(static_cast<int>(rows.size()), static_cast<int>(rows.begin()->size()), CV_8U);
    int y = 0;
    for (const auto row : rows) {
        auto* pixel = result.ptr<uchar>(y++);
        for (const char c : row) { *pixel++ = c == '#' ? 255 : 0; }
    }
    return result;
}

Analysis run(const cv::Mat& source, const Options& options, const cv::Mat& members = {})
{
    auto result = analyze(source, members, options);
    if (const auto* failure = std::get_if<Diagnostic>(&result)) { throw std::runtime_error(failure->message); }
    return std::get<Analysis>(std::move(result));
}

void same(const cv::Mat& actual, const cv::Mat& expected)
{ check(cv::countNonZero(actual != expected) == 0, "Unexpected output pixel membership."); }

void threshold_endpoints()
{
    Options o = binary();
    same(run((cv::Mat_<uchar>(1,4) << 0,1,100,255), o).binary_image, mask({".###"}));
    const cv::Mat image = (cv::Mat_<uchar>(1,5) << 49,50,100,150,151);
    o.method = Method::Single;
    o.low_threshold = 50;
    o.bright = true;
    same(run(image, o).binary_image, mask({".####"}));
    o.bright = false;
    same(run(image, o).binary_image, mask({"#...."}));
    o.method = Method::Dual;
    o.high_threshold = 150;
    same(run(image, o).binary_image, mask({".###."}));
    std::swap(o.low_threshold, o.high_threshold);
    same(run(image, o).binary_image, mask({"##.##"}));
    o.low_threshold = o.high_threshold = 100;
    same(run(image, o).binary_image, mask({"..#.."}));
    o.low_threshold = 51;
    o.high_threshold = 50;
    same(run(image, o).binary_image, mask({"#####"}));

    const cv::Mat members = (cv::Mat_<uchar>(1,5) << 1,0,0,0,7);
    const cv::Mat gray = (cv::Mat_<uchar>(1,5) << 0,99,100,101,200);
    o.method = Method::Otsu;
    o.bright = true;
    o.output_histogram = true;
    auto result = run(gray, o, members);
    check(result.automatic_threshold == 0 && result.histogram[0] == 1 && result.histogram[200] == 1
        && std::accumulate(result.histogram.begin(), result.histogram.end(), std::int64_t{}) == 2, "Otsu uses only effective members.");
    same(result.binary_image, mask({"....#"}));
    result = run(cv::Mat(1,5,CV_8U,cv::Scalar(77)), o, members);
    check(result.automatic_threshold == 77 && result.items.empty(), "Uniform Otsu bright is empty.");
    o.bright = false;
    same(run(cv::Mat(1,5,CV_8U,cv::Scalar(77)), o, members).binary_image, mask({"#...#"}));
    result = run(gray, o, mask({"....."}));
    check(!result.automatic_threshold && result.items.empty(), "Empty membership has no automatic threshold.");
}

void topology()
{
    Options o = binary();
    o.contour_mode = ContourMode::Ordered;
    const auto diagonal = mask({"##..","##..","..##","..##"});
    o.connectivity = 4;
    const auto four = run(diagonal, o);
    check(four.candidate_count == 2 && four.items[0].pixel_count == 4 && four.items[1].pixel_count == 4, "Four connectivity.");
    o.connectivity = 8;
    auto item = run(diagonal, o).items.front();
    check(item.pixel_count == 8 && item.rings.size() == 2 && !item.rings[0].parent && !item.rings[1].parent,
        "Corner-touching squares share a component with two outer rings.");
    const auto donut = mask({"###","#.#","###"});
    item = run(donut, o).items.front();
    check(item.pixel_count == 8 && item.rings.size() == 2 && item.rings[1].is_hole && item.rings[1].parent == 0,
        "Ordered hole references its enclosing ring.");
    close(item.perimeter, 16);
    o.hole_fill_max_area = 1;
    o.output_histogram = true;
    auto filled = run(donut, o);
    item = filled.items.front();
    check(item.pixel_count == 9 && item.rings.size() == 1 && filled.histogram[0] == 1 && filled.histogram[255] == 8,
        "Filling recomputes final geometry and preserves source histogram.");
    close(item.gray_min, 0);
    close(item.gray_max, 255);
    close(item.gray_mean, 255.0 * 8 / 9);
    close(item.gray_stddev, 255 * std::sqrt(8.0) / 9);
    same(filled.binary_image, donut);
    same(filled.blob_image, mask({"###","###","###"}));
    same(run(donut, o, donut).blob_image, donut);
    const auto opening = mask({".##","#.#","###"});
    o.connectivity = 4;
    same(run(opening, o).blob_image, opening);
    o.connectivity = 8;
    same(run(opening, o).blob_image, mask({".##","###","###"}));
    const auto island = mask({"#####","#...#","#.#.#","#...#","#####"});
    o.hole_fill_max_area = 8;
    check(run(island, o).items[0].pixel_count == 25, "Filling can merge an interior island.");

    o.contour_mode = ContourMode::Unordered;
    o.hole_fill_max_area = 0;
    item = run(diagonal, o).items.front();
    check(item.rings.empty() && item.points.size() == 15 && item.points.front() == cv::Point2d(-0.5, -0.5),
        "Unordered corner points are unique including the shared corner.");
    check(std::ranges::is_sorted(item.points, {}, [](auto p) { return std::pair{p.y,p.x}; }), "Unordered vertices have stable scan order.");
}

void features_and_selection()
{
    Options o = binary();
    auto item = run(mask({"#"}), o).items.front();
    close(item.perimeter, 4);
    close(item.rectangularity, 1);
    close(item.circularity, std::numbers::pi / 4);
    check(!item.orientation_valid && item.pixel_count == 1 && item.long_axis == 1 && item.short_axis == 1, "Single cell geometry.");
    cv::Mat source(30, 42, CV_8U, cv::Scalar(0));
    auto crop = source.colRange(1, 41);
    crop(cv::Rect{2,3,4,3}).setTo(20);
    crop(cv::Rect{12,3,5,4}).setTo(20);
    crop(cv::Rect{25,15,6,5}).setTo(20);
    crop.at<uchar>(26,36) = 20;
    auto original = source.clone();
    o.filters = {{Feature::Area, 5, 30}, {Feature::RectHeight, 3, 5}};
    auto result = run(crop, o);
    check(result.items.size() == 3 && result.candidate_count == 4 && result.eligible_count == 3, "AND range selection.");
    check(result.items[0].pixel_count == 30 && result.items[1].pixel_count == 20 && result.items[2].pixel_count == 12,
        "Area ranking descends.");
    item = result.items[2];
    check(item.bounds == cv::Rect{2,3,4,3} && item.component_id == 1 && item.centroid == cv::Point2d{3.5,4}
        && item.orientation_valid && item.angle_deg == 0, "AABB and centroid use current image coordinates.");
    close(item.perimeter, 14);
    close(item.long_axis, 4);
    close(item.short_axis, 3);
    close(item.centroid_offset, 0);
    close(item.axis_ratio, 0.75);
    o.max_results = 2;
    result = run(crop, o);
    check(result.items.size() == 2 && result.eligible_count == 3 && cv::countNonZero(result.blob_image) == 50,
        "Blob image contains exactly the truncated selection.");
    same(source, original);
    o = binary();
    o.filters = {{Feature::Angle, -90, -90}};
    result = run(mask({"#.#.","..#."}), o);
    check(result.items.size() == 1 && result.items[0].component_id == 2 && result.items[0].angle_deg == -90,
        "An angle filter excludes equal-sided rectangles and includes its endpoint.");
    const auto tie = mask({"#..#..#"});
    o.filters.clear();
    result = run(tie, o);
    for (int i = 0; i < 3; ++i) { check(result.items[i].component_id == i + 1, "Area ties retain scan order."); }
    o.sort_key = SortKey::CentroidX;
    result = run(tie, o);
    check(result.items.front().centroid.x == 6, "Centroid sort descends.");
    o.sort_key = SortKey::ScanOrder;
    result = run(tie, o);
    check(result.items.front().centroid.x == 0, "Scan order always ascends.");
    o.output_binary = o.output_blob_image = false;
    result = run(tie, o);
    check(result.binary_image.empty() && result.blob_image.empty() && result.items.front().rings.empty(), "Inactive outputs omit samples.");
}

void check_geometry(const Item& item)
{
    std::vector<cv::Point2f> corners;
    double area = 0, perimeter = 0;
    for (const auto& ring : item.rings) {
        std::set<std::pair<double,double>> unique;
        double ring_area = 0;
        auto previous = ring.points.back();
        for (auto p : ring.points) {
            corners.emplace_back(static_cast<float>(p.x), static_cast<float>(p.y));
            check(unique.emplace(p.x, p.y).second, "A simple ring must not revisit a vertex.");
            ring_area += (previous.x * p.y - p.x * previous.y) / 2;
            perimeter += cv::norm(previous - p);
            previous = p;
        }
        area += ring_area;
        check(ring.is_hole == (ring_area < 0) && (!ring.is_hole || ring.parent.has_value()), "Winding and hole containment.");
    }
    close(area, item.pixel_count);
    close(perimeter, item.perimeter);
    const auto reference = cv::minAreaRect(corners);
    check(std::abs(reference.size.area() - item.long_axis * item.short_axis) < 1e-4,
        "Minimum box area matches an independent fit to boundary vertices.");
    const double radians = item.angle_deg * std::numbers::pi / 180.0;
    for (const auto& ring : item.rings) {
        for (auto p : ring.points) {
            const auto d = p - item.box_center;
            check(std::abs(d.x * std::cos(radians) + d.y * std::sin(radians)) <= item.long_axis / 2 + 1e-8
                && std::abs(d.y * std::cos(radians) - d.x * std::sin(radians)) <= item.short_axis / 2 + 1e-8,
                "All pixel-cell vertices lie inside the measured box.");
        }
    }
}

void small_geometry()
{
    Options o = binary();
    o.contour_mode = ContourMode::Ordered;
    cv::Mat input(3,3,CV_8U);
    for (unsigned bits = 1; bits < 512; ++bits) {
        for (int i = 0; i < 9; ++i) { input.data[i] = (bits >> i) & 1; }
        for (const int connectivity : {4, 8}) {
            o.connectivity = connectivity;
            for (const auto& item : run(input, o).items) { check_geometry(item); }
        }
    }
    cv::RNG rng(175);
    input.create(9, 9, CV_8U);
    for (int i = 0; i < 150; ++i) {
        rng.fill(input, cv::RNG::UNIFORM, 0, 2);
        for (const auto& item : run(input, o).items) { check_geometry(item); }
    }
    auto diamond = mask({"..#..",".###.","#####",".###.","..#.."});
    const auto square = run(diamond, o).items.front();
    check(!square.orientation_valid && std::abs(square.angle_deg + 45.) < 1e-8,
        "An equal-sided rotated box retains its canonical rendering angle.");
}

void limits_and_cancel()
{
    auto o = binary();
    const auto one = mask({"#"});
    o.hole_fill_max_area = 2;
    check(std::get<Diagnostic>(analyze(one, {}, o)).code == ErrorCode::ConstraintViolation, "Oversized hole fill limit fails.");
    o.hole_fill_max_area = 0;
    o.connectivity = 4;
    cv::Mat noise(640,640,CV_8U,cv::Scalar(0));
    for (int y = 0; y < noise.rows; y += 2) {
        for (int x = 0; x < noise.cols; x += 2) { noise.at<uchar>(y,x) = 1; }
    }
    check(std::get<Diagnostic>(analyze(noise, {}, o)).code == ErrorCode::SizeOverflow, "Candidate budget is independent of output limit.");
    int polls = 0;
    check(std::get<Diagnostic>(analyze(one, {}, o, [&] { return ++polls == 3; })).code == ErrorCode::SourceCancelled,
        "Cancellation between segmentation and publication produces no partial result.");
    cv::Mat comb(2001,2001,CV_8U,cv::Scalar(0));
    for (int x = 0; x < comb.cols; x += 2) { comb.col(x).setTo(1); }
    comb.row(0).setTo(1);
    o.contour_mode = ContourMode::Ordered;
    check(std::get<Diagnostic>(analyze(comb, {}, o)).code == ErrorCode::SizeOverflow, "Ordered contour budget is independent of candidate count.");
}
} // namespace

int main()
{
    try {
        threshold_endpoints();
        topology();
        features_and_selection();
        small_geometry();
        limits_and_cancel();
        std::cout << "Blob segmentation, topology, geometry, selection and budget checks passed.\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
