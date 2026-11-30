#include "blob_analysis_algorithm.hpp"
#include "blob_analysis_contours.hpp"
#include "opencv_image.hpp"

#include <visionpro/core/schema_id_factory.hpp>
#include <opencv2/imgproc.hpp>

#include <algorithm>
#include <cmath>
#include <limits>
#include <numbers>
#include <numeric>
#include <tuple>

namespace visionpro::tools::vision::blob_analysis {
namespace {
using Cancellation = std::function<bool()>;
using Histogram = std::array<std::int64_t, 256>;

// Also poll inside unusually wide rows, where a row boundary is not a useful cancellation interval.
void check_column(int x, const Cancellation& cancelled)
{ if ((x & 0x3ffff) == 0 && x) { checkpoint(cancelled); } }

Histogram histogram(const cv::Mat& source, const cv::Mat& members, const Cancellation& cancelled)
{
    Histogram bins{};
    for (int y = 0; y < source.rows; ++y) {
        if (y % 64 == 0) { checkpoint(cancelled); }
        const auto* pixels = source.ptr<uchar>(y);
        const auto* mask = members.empty() ? nullptr : members.ptr<uchar>(y);
        for (int x = 0; x < source.cols; ++x) {
            check_column(x, cancelled);
            if (!mask || mask[x]) { ++bins[pixels[x]]; }
        }
    }
    return bins;
}

std::optional<int> otsu(const Histogram& bins)
{
    const auto count = std::accumulate(bins.begin(), bins.end(), std::int64_t{});
    if (!count) { return {}; }
    std::int64_t sum = 0;
    for (int i = 1; i < 256; ++i) { sum += bins[i] * i; }
    std::int64_t left_count = 0, left_sum = 0;
    int best = static_cast<int>(std::ranges::find_if(bins, [](auto n) { return n != 0; }) - bins.begin());
    double best_score = -1;
    for (int t = best; t < 255; ++t) {
        if (!bins[t]) { continue; } // Same partition as the preceding threshold.
        left_count += bins[t];
        left_sum += bins[t] * t;
        const auto right_count = count - left_count;
        if (!right_count) { break; }
        const double difference = static_cast<double>(left_sum) * static_cast<double>(count)
            - static_cast<double>(sum) * static_cast<double>(left_count);
        const double score = difference * difference / (static_cast<double>(left_count) * static_cast<double>(right_count));
        if (score > best_score) { best_score = score; best = t; }
    }
    return best;
}

cv::Mat segment(const cv::Mat& source, const cv::Mat& members, const Options& options, std::optional<int> threshold)
{
    cv::Mat foreground;
    switch (options.method) {
    case Method::None:
        cv::compare(source, 0, foreground, cv::CMP_NE);
        break;
    case Method::Single:
        cv::compare(source, options.low_threshold, foreground, options.bright ? cv::CMP_GE : cv::CMP_LT);
        break;
    case Method::Dual:
        if (options.low_threshold <= options.high_threshold) {
            cv::inRange(source, options.low_threshold, options.high_threshold, foreground);
        } else {
            cv::inRange(source, options.high_threshold + 1, options.low_threshold - 1, foreground);
            cv::bitwise_not(foreground, foreground);
        }
        break;
    case Method::Otsu:
        if (!threshold) { return cv::Mat::zeros(source.size(), CV_8U); }
        cv::compare(source, *threshold, foreground, options.bright ? cv::CMP_GT : cv::CMP_LE);
        break;
    }
    if (!members.empty()) { foreground.setTo(0, members == 0); }
    return foreground;
}

void fill_holes(cv::Mat& foreground, const cv::Mat& members, const Options& options, const Cancellation& cancelled)
{
    cv::Mat background_labels;
    const int count = cv::connectedComponents(foreground == 0, background_labels, 12 - options.connectivity, CV_32S);
    // Every excluded cell is already background. A label containing one, or reaching the image edge, is exterior.
    constexpr int exterior = -1;
    std::vector<int> areas(count);
    areas.front() = exterior; // Label zero belongs to the foreground.
    for (int y = 0; y < foreground.rows; ++y) {
        if (y % 64 == 0) { checkpoint(cancelled); }
        const auto* row = background_labels.ptr<int>(y);
        const auto* mask = members.empty() ? nullptr : members.ptr<uchar>(y);
        for (int x = 0; x < foreground.cols; ++x) {
            check_column(x, cancelled);
            auto& area = areas[row[x]];
            if (area == exterior) { continue; }
            if (x == 0 || y == 0 || x + 1 == foreground.cols || y + 1 == foreground.rows || (mask && !mask[x])) {
                area = exterior;
            } else { ++area; }
        }
    }
    for (int label = 0; label < count; ++label) {
        check_column(label, cancelled);
        auto& area = areas[label];
        area = area != exterior && area <= options.hole_fill_max_area;
    }
    for (int y = 0; y < foreground.rows; ++y) {
        if (y % 64 == 0) { checkpoint(cancelled); }
        const auto* row = background_labels.ptr<int>(y);
        auto* pixels = foreground.ptr<uchar>(y);
        for (int x = 0; x < foreground.cols; ++x) {
            check_column(x, cancelled);
            if (areas[row[x]]) { pixels[x] = 255; }
        }
    }
}

std::int64_t cross(cv::Point a, cv::Point b)
{ return static_cast<std::int64_t>(a.x) * b.y - static_cast<std::int64_t>(a.y) * b.x; }

// Horizontal run endpoints arrive in (y,x) order. The two monotone chains discard interior
// centers immediately, so a large solid component retains only its hull.
struct CenterHull {
    std::vector<cv::Point> left, right;

    void add(cv::Point p)
    {
        auto append = [p](auto& chain, int sign) {
            while (chain.size() >= 2) {
                const auto last = chain.back();
                if (sign * cross(last - chain[chain.size() - 2], p - last) > 0) { break; }
                chain.pop_back();
            }
            chain.push_back(p);
        };
        append(left, 1);
        append(right, -1);
    }

    std::vector<cv::Point> cell_hull() const
    {
        // Expand the hull of pixel centers by a unit square using integral grid corners.
        // The grid origin is (-0.5,-0.5) in the image frame.
        std::vector<cv::Point> corners;
        auto expand = [&](cv::Point p) {
            for (const auto offset : {cv::Point{0,0}, {1,0}, {1,1}, {0,1}}) { corners.push_back(p + offset); }
        };
        for (const auto p : left) { expand(p); }
        for (std::size_t i = 1; i + 1 < right.size(); ++i) { expand(right[i]); }
        std::vector<cv::Point> hull;
        cv::convexHull(corners, hull, false);
        return hull;
    }
};

std::int64_t dot(cv::Point a, cv::Point b)
{ return static_cast<std::int64_t>(a.x) * b.x + static_cast<std::int64_t>(a.y) * b.y; }

double normalized_angle(double angle)
{
    if (angle >= 90) { angle -= 180; }
    if (angle < -90) { angle += 180; }
    return angle;
}

void measure_box(Item& item, const CenterHull& centers)
{
    if (item.pixel_count == item.bounds.area()) {
        const auto& b = item.bounds;
        item.box_center = {b.x + (b.width - 1) / 2.0, b.y + (b.height - 1) / 2.0};
        item.long_axis = std::max(b.width, b.height);
        item.short_axis = std::min(b.width, b.height);
        item.angle_deg = b.height > b.width ? -90 : 0;
        item.orientation_valid = item.long_axis - item.short_axis > 1e-9 * item.long_axis;
        return;
    }
    const auto hull = centers.cell_hull();
    double best_area = std::numeric_limits<double>::infinity();
    // For successive CCW edges the three supporting vertices advance around the hull once.
    std::size_t left = 0, right = 0, top = 0;
    auto support = [&](cv::Point direction, std::size_t& index, bool first) {
        if (first) {
            index = static_cast<std::size_t>(std::ranges::max_element(hull, {},
                [direction](auto p) { return dot(p, direction); }) - hull.begin());
        }
        auto next = (index + 1) % hull.size();
        while (dot(hull[next] - hull[index], direction) > 0) {
            index = next;
            next = (index + 1) % hull.size();
        }
    };
    for (std::size_t i = 0; i < hull.size(); ++i) {
        const auto origin = hull[i];
        const auto edge = hull[(i + 1) % hull.size()] - origin;
        const cv::Point normal{-edge.y, edge.x};
        support(-edge, left, i == 0);
        support(edge, right, i == 0);
        support(normal, top, i == 0);
        const double length = std::hypot(edge.x, edge.y);
        const double width = static_cast<double>(dot(hull[right] - hull[left], edge)) / length;
        const double height = static_cast<double>(dot(hull[top] - origin, normal)) / length;
        const double area = width * height;
        const auto axis = height > width ? normal : edge;
        double angle = normalized_angle(std::atan2(axis.y, axis.x) * 180 / std::numbers::pi);
        if (std::abs(width - height) <= 1e-12 * std::max(width, height)) {
            const double other = normalized_angle(angle + 90);
            if (std::tuple(std::abs(other), other) < std::tuple(std::abs(angle), angle)) { angle = other; }
        }
        const double tolerance = 1e-12 * area;
        if (area > best_area + tolerance) { continue; }
        if (std::abs(area - best_area) <= tolerance
            && std::tuple(std::abs(angle), angle) >= std::tuple(std::abs(item.angle_deg), item.angle_deg)) { continue; }
        best_area = area;
        const double mid_along = static_cast<double>(dot(hull[left] - origin, edge)) / length + width / 2;
        const cv::Point2d center = cv::Point2d(origin) + cv::Point2d(edge) * (mid_along / length)
            + cv::Point2d(normal) * (height / (2 * length));
        item.box_center = center - cv::Point2d{0.5, 0.5};
        item.long_axis = std::max(width, height);
        item.short_axis = std::min(width, height);
        item.angle_deg = angle;
    }
    item.orientation_valid = item.long_axis - item.short_axis > 1e-9 * item.long_axis;
}

struct Statistics {
    Item item;
    CenterHull hull;
    std::int64_t sum_x{}, sum_y{}, gray_sum{}, gray_square_sum{};
};

std::vector<Statistics> measure(const cv::Mat& labels, const cv::Mat& source, int count, const Cancellation& cancelled)
{
    std::vector<Statistics> stats(count);
    int next_id = 0;
    for (int y = 0; y < labels.rows; ++y) {
        if (y % 64 == 0) { checkpoint(cancelled); }
        const auto* row = labels.ptr<int>(y);
        const auto* previous = y ? labels.ptr<int>(y - 1) : nullptr;
        const auto* pixels = source.ptr<uchar>(y);
        for (int x = 0; x < labels.cols;) {
            const int label = row[x];
            if (!label) { check_column(x++, cancelled); continue; }
            const int first = x;
            auto& s = stats[label];
            auto& item = s.item;
            if (!item.component_id) {
                item.component_id = ++next_id;
                item.gray_min = 255;
            }
            int shared_top = 0;
            do {
                check_column(x, cancelled);
                const int value = pixels[x];
                s.gray_sum += value;
                s.gray_square_sum += value * value;
                item.gray_min = std::min(item.gray_min, static_cast<double>(value));
                item.gray_max = std::max(item.gray_max, static_cast<double>(value));
                shared_top += previous && previous[x] == label;
                ++x;
            } while (x < labels.cols && row[x] == label);
            const int length = x - first;
            item.bounds |= cv::Rect{first, y, length, 1};
            item.pixel_count += length;
            item.perimeter += 2.0 + 2.0 * (length - shared_top);
            s.sum_x += (static_cast<std::int64_t>(first) + x - 1) * length / 2;
            s.sum_y += static_cast<std::int64_t>(y) * length;
            s.hull.add({first, y});
            if (length > 1) { s.hull.add({x - 1, y}); }
        }
    }
    return stats;
}

void finish(Statistics& s)
{
    auto& item = s.item;
    const double area = item.pixel_count;
    item.centroid = {static_cast<double>(s.sum_x) / area, static_cast<double>(s.sum_y) / area};
    item.gray_mean = static_cast<double>(s.gray_sum) / area;
    item.gray_stddev = std::sqrt(std::max(0., static_cast<double>(s.gray_square_sum) / area - item.gray_mean * item.gray_mean));
    measure_box(item, s.hull);
    item.circularity = 4 * std::numbers::pi * area / (item.perimeter * item.perimeter);
    item.rectangularity = area / (item.long_axis * item.short_axis);
    if (item.rectangularity > 1.0 + 1e-9) {
        throw core::Diagnostic{core::ErrorCode::ExecutionBoundaryFailure, core::Severity::Error, {},
            "Measured Blob box does not enclose its pixel cells."};
    }
    item.rectangularity = std::min(item.rectangularity, 1.0);
    item.centroid_offset = cv::norm(item.box_center - item.centroid);
    item.axis_ratio = item.short_axis / item.long_axis;
}

double sort_value(const Item& item, SortKey key)
{
    switch (key) {
    case SortKey::Perimeter: return item.perimeter;
    case SortKey::CentroidX: return item.centroid.x;
    case SortKey::CentroidY: return item.centroid.y;
    case SortKey::LongAxis: return item.long_axis;
    case SortKey::ShortAxis: return item.short_axis;
    case SortKey::Circularity: return item.circularity;
    case SortKey::ScanOrder: return item.component_id;
    case SortKey::Area: return item.pixel_count;
    }
    return 0;
}

std::vector<int> select(Analysis& output, std::vector<Statistics> stats, const Options& options,
    const Cancellation& cancelled)
{
    std::vector<int> eligible;
    for (int label = 1; label <= output.candidate_count; ++label) {
        if (label % 256 == 0) { checkpoint(cancelled); }
        auto& s = stats[label];
        finish(s);
        if (std::ranges::all_of(options.filters, [&](const Range& range) { return matches(s.item, range); })) {
            eligible.push_back(label);
        }
    }
    output.eligible_count = static_cast<int>(eligible.size());
    std::ranges::sort(eligible, [&](int a, int b) {
        const auto& first = stats[a].item;
        const auto& second = stats[b].item;
        const double v1 = sort_value(first, options.sort_key);
        const double v2 = sort_value(second, options.sort_key);
        if (v1 == v2) { return first.component_id < second.component_id; }
        return options.descending && options.sort_key != SortKey::ScanOrder ? v1 > v2 : v1 < v2;
    });
    if (eligible.size() > static_cast<std::size_t>(options.max_results)) { eligible.resize(options.max_results); }

    std::vector<int> indices(stats.size(), -1);
    output.items.reserve(eligible.size());
    for (const int label : eligible) {
        indices[label] = static_cast<int>(output.items.size());
        output.items.push_back(std::move(stats[label].item));
    }
    return indices;
}

cv::Mat selected_pixels(const cv::Mat& labels, const std::vector<int>& indices, const Cancellation& cancelled)
{
    cv::Mat image(labels.size(), CV_8U);
    for (int y = 0; y < labels.rows; ++y) {
        if (y % 64 == 0) { checkpoint(cancelled); }
        const auto* row = labels.ptr<int>(y);
        auto* dst = image.ptr<uchar>(y);
        for (int x = 0; x < labels.cols; ++x) {
            check_column(x, cancelled);
            dst[x] = indices[row[x]] < 0 ? 0 : 255;
        }
    }
    return image;
}
} // namespace

bool matches(const Item& item, const Range& range)
{
    double value{};
    switch (range.feature) {
    case Feature::Area: value = item.pixel_count; break;
    case Feature::Perimeter: value = item.perimeter; break;
    case Feature::LongAxis: value = item.long_axis; break;
    case Feature::ShortAxis: value = item.short_axis; break;
    case Feature::RectWidth: value = item.bounds.width; break;
    case Feature::RectHeight: value = item.bounds.height; break;
    case Feature::Angle:
        if (!item.orientation_valid) { return false; }
        value = item.angle_deg; break;
    case Feature::Circularity: value = item.circularity; break;
    case Feature::Rectangularity: value = item.rectangularity; break;
    case Feature::CentroidOffset: value = item.centroid_offset; break;
    case Feature::AxisRatio: value = item.axis_ratio; break;
    case Feature::CentroidX: value = item.centroid.x; break;
    case Feature::CentroidY: value = item.centroid.y; break;
    }
    return value >= range.minimum && value <= range.maximum;
}

core::Result<Analysis> analyze(const cv::Mat& source, const cv::Mat& membership, const Options& options,
    const std::function<bool()>& cancelled)
{
    try {
        checkpoint(cancelled);
        if (source.total() > std::numeric_limits<int>::max() - 1u) {
            return core::Diagnostic{core::ErrorCode::SizeOverflow, core::Severity::Error, {}, "Blob input exceeds the signed label range."};
        }
        if (options.hole_fill_max_area > static_cast<std::int64_t>(source.total())) {
            core::DiagnosticLocation location;
            location.parameter = std::get<core::ParameterId>(core::SchemaIdFactory::parse<core::ParameterId>("hole_fill_max_area"));
            return core::Diagnostic{core::ErrorCode::ConstraintViolation, core::Severity::Error, std::move(location),
                "Hole fill area exceeds the input pixel count."};
        }
        Analysis result;
        if (options.output_histogram || options.method == Method::Otsu) {
            result.histogram = histogram(source, membership, cancelled);
            if (options.method == Method::Otsu) { result.automatic_threshold = otsu(result.histogram); }
        }
        cv::Mat foreground = segment(source, membership, options, result.automatic_threshold);
        if (options.output_binary) { result.binary_image = foreground; }
        checkpoint(cancelled);
        if (options.hole_fill_max_area) {
            if (options.output_binary) { foreground = foreground.clone(); }
            fill_holes(foreground, membership, options, cancelled);
        }
        checkpoint(cancelled);
        cv::Mat labels;
        const int label_count = cv::connectedComponents(foreground, labels, options.connectivity, CV_32S);
        foreground.release();
        result.candidate_count = label_count - 1;
        if (result.candidate_count > 100'000) {
            return core::Diagnostic{core::ErrorCode::SizeOverflow, core::Severity::Error, {}, "Blob analysis exceeds the 100000 candidate budget."};
        }
        checkpoint(cancelled);
        const auto indices = select(result, measure(labels, source, label_count, cancelled), options, cancelled);
        checkpoint(cancelled);
        if (options.output_blob_image) { result.blob_image = selected_pixels(labels, indices, cancelled); }
        if (options.contour_mode != ContourMode::None && !result.items.empty()) {
            collect_contours(labels, indices, options.contour_mode, result.items, cancelled);
        }
        checkpoint(cancelled);
        return result;
    } catch (const core::Diagnostic& failure) {
        return failure;
    } catch (const cv::Exception& failure) {
        return opencv_error(core::ErrorCode::ExecutionBoundaryFailure, "Blob analysis", failure);
    }
}
} // namespace visionpro::tools::vision::blob_analysis
