#pragma once

#include <visionpro/core/result.hpp>

#include <opencv2/core.hpp>

#include <array>
#include <cstdint>
#include <functional>
#include <optional>
#include <vector>

namespace visionpro::tools::vision::blob_analysis {

enum class Method { None, Single, Dual, Otsu };
enum class ContourMode { None, Unordered, Ordered };
enum class SortKey { Area, Perimeter, CentroidX, CentroidY, LongAxis, ShortAxis, Circularity, ScanOrder };
enum class Feature { Area, Perimeter, LongAxis, ShortAxis, RectWidth, RectHeight, Angle, Circularity,
    Rectangularity, CentroidOffset, AxisRatio, CentroidX, CentroidY };

struct Range {
    Feature feature;
    double minimum;
    double maximum;
};

struct Options {
    Method method{Method::Single};
    bool bright{};
    int low_threshold{100};
    int high_threshold{255};
    int connectivity{8};
    std::int64_t hole_fill_max_area{};
    SortKey sort_key{SortKey::Area};
    bool descending{true};
    int max_results{100};
    ContourMode contour_mode{ContourMode::None};
    bool output_binary{true};
    bool output_blob_image{true};
    bool output_histogram{};
    std::vector<Range> filters;
};

struct Ring {
    std::vector<cv::Point2d> points;
    bool is_hole{};
    std::optional<int> parent;
};

struct Item {
    int component_id{}; // One-based first-pixel scan order in this invocation.
    int pixel_count{};
    cv::Point2d centroid;
    cv::Rect bounds;
    cv::Point2d box_center;
    double long_axis{}, short_axis{}, angle_deg{};
    bool orientation_valid{};
    double perimeter{}, circularity{}, rectangularity{}, centroid_offset{}, axis_ratio{};
    double gray_min{}, gray_max{}, gray_mean{}, gray_stddev{};
    std::vector<cv::Point2d> points;
    std::vector<Ring> rings;
};

struct Analysis {
    int candidate_count{}, eligible_count{};
    std::vector<Item> items;
    std::optional<int> automatic_threshold;
    std::array<std::int64_t, 256> histogram{};
    cv::Mat binary_image, blob_image;
};

[[nodiscard]] bool matches(const Item& item, const Range& range);

// Source and membership are read-only, aligned Mono8 matrices. Empty membership means full image.
// The node resolves active parameter bindings and validates their domains before calling.
[[nodiscard]] core::Result<Analysis> analyze(const cv::Mat& source, const cv::Mat& membership,
    const Options& options, const std::function<bool()>& cancelled = {});

} // namespace visionpro::tools::vision::blob_analysis
