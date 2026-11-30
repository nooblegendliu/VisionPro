#include "blob_analysis_contours.hpp"

#include <algorithm>
#include <bit>
#include <tuple>

namespace visionpro::tools::vision::blob_analysis {
namespace {
constexpr std::size_t max_points = 4'000'000;
const std::array<cv::Point, 4> steps{{{1, 0}, {0, 1}, {-1, 0}, {0, -1}}};

struct Vertex {
    cv::Point point;
    unsigned outgoing, unused;
    int path_index{-1};
};

template<class Point>
auto scan_key(const Point& point) { return std::tuple{point.y, point.x}; }

cv::Point2d image_point(cv::Point p) { return {p.x - 0.5, p.y - 0.5}; }

int successor(unsigned outgoing, int incoming)
{
    // Orient edges with foreground on the right. At a corner-touching pair,
    // the right turn stays on the same pixel-cell boundary.
    const int right = (incoming + 1) % 4;
    if (outgoing & (1u << right)) { return right; }
    if (outgoing & (1u << incoming)) { return incoming; }
    return (incoming + 3) % 4;
}

Ring close_ring(const std::vector<int>& path, int first, const std::vector<Vertex>& vertices,
    const std::function<bool()>& cancelled)
{
    Ring ring;
    ring.points.reserve(path.size() - first);
    std::int64_t signed_area = 0;
    for (std::size_t i = first; i < path.size(); ++i) {
        if ((i & 0x3ffff) == 0) { checkpoint(cancelled); }
        const auto p = vertices[path[i]].point;
        const auto q = vertices[path[i + 1 == path.size() ? first : i + 1]].point;
        signed_area += static_cast<std::int64_t>(p.x) * (q.y - p.y);
        ring.points.push_back(image_point(p));
    }
    ring.is_hole = signed_area < 0;
    const auto anchor = std::ranges::min_element(ring.points, {}, [](auto p) { return scan_key(p); });
    std::rotate(ring.points.begin(), anchor, ring.points.end());
    return ring;
}

std::vector<Ring> trace(std::vector<Vertex> vertices, const std::function<bool()>& cancelled)
{
    std::vector<Ring> rings;
    std::vector<int> path;
    std::size_t visited = 0;
    for (int start = 0; start < static_cast<int>(vertices.size()); ++start) {
        while (vertices[start].unused) {
            int current = start;
            int direction = std::countr_zero(vertices[start].unused);
            path.assign(1, start);
            vertices[start].path_index = 0;
            while (vertices[current].unused & (1u << direction)) {
                if (++visited % 4096 == 0) { checkpoint(cancelled); }
                auto& from = vertices[current];
                from.unused &= ~(1u << direction);
                const auto next = from.point + steps[direction];
                const auto found = std::ranges::lower_bound(vertices, scan_key(next), {},
                    [](const auto& vertex) { return scan_key(vertex.point); });
                current = static_cast<int>(found - vertices.begin());
                auto& to = vertices[current];
                if (to.path_index >= 0) {
                    // Even a single directed walk can meet itself at a shared corner.
                    // Split there so every published ring is a simple closed polygon.
                    rings.push_back(close_ring(path, to.path_index, vertices, cancelled));
                    while (path.back() != current) {
                        vertices[path.back()].path_index = -1;
                        path.pop_back();
                    }
                } else {
                    to.path_index = static_cast<int>(path.size());
                    path.push_back(current);
                }
                direction = successor(to.outgoing, direction);
            }
            vertices[start].path_index = -1;
        }
    }
    std::ranges::sort(rings, {}, [](const Ring& ring) {
        return std::tuple{scan_key(ring.points.front()), scan_key(ring.points[1])};
    });
    return rings;
}

void assign_parents(std::vector<Ring>& rings, const std::function<bool()>& cancelled)
{
    if (std::ranges::none_of(rings, &Ring::is_hole)) { return; }
    struct Crossing { double y, x; int ring; bool enters; };
    // Scan only rows through a ring's topmost cells. Its first crossing opens the ring.
    // The previous crossing either entered its parent or left a sibling of the same parent.
    std::vector<double> top_rows;
    for (const auto& ring : rings) {
        const auto y = ring.points.front().y;
        if (top_rows.empty() || top_rows.back() != y) { top_rows.push_back(y); }
    }
    std::vector<Crossing> crossings;
    std::size_t visited = 0;
    for (int i = 0; i < static_cast<int>(rings.size()); ++i) {
        const auto& ring = rings[i];
        auto previous = ring.points.back();
        for (const auto p : ring.points) {
            if (++visited % 65536 == 0) { checkpoint(cancelled); }
            const auto y = std::min(previous.y, p.y);
            if (p.y != previous.y && std::ranges::binary_search(top_rows, y)) {
                crossings.push_back({y, p.x, i, (p.y < previous.y) != ring.is_hole});
            }
            previous = p;
        }
    }
    std::ranges::sort(crossings, {}, [](const Crossing& c) { return std::tuple{c.y, c.x}; });
    std::vector<bool> seen(rings.size());
    const Crossing* previous = nullptr;
    for (const auto& c : crossings) {
        if (!seen[c.ring]) {
            if (previous && previous->y == c.y) {
                rings[c.ring].parent = previous->enters ? std::optional{previous->ring} : rings[previous->ring].parent;
            }
            seen[c.ring] = true;
        }
        previous = &c;
    }
}
} // namespace

void collect_contours(const cv::Mat& labels, const std::vector<int>& indices, ContourMode mode,
    std::vector<Item>& items, const std::function<bool()>& cancelled)
{
    std::vector<std::vector<Vertex>> vertices(items.size());
    std::size_t point_count = 0;
    // Each exposed edge contributes exactly one ordered vertex. Reject oversized output
    // before allocating any boundary storage, even for a single very long ring.
    double edges = 0;
    for (const auto& item : items) { edges += item.perimeter; }
    if (edges > max_points * (mode == ContourMode::Ordered ? 1 : 2)) {
        throw core::Diagnostic{core::ErrorCode::SizeOverflow, core::Severity::Error, {},
            "Blob analysis exceeds the 4000000 published contour point budget."};
    }
    for (int y = 0; y <= labels.rows; ++y) {
        if (y % 64 == 0) { checkpoint(cancelled); }
        const auto* above = y > 0 ? labels.ptr<int>(y - 1) : nullptr;
        const auto* below = y < labels.rows ? labels.ptr<int>(y) : nullptr;
        for (int x = 0; x <= labels.cols; ++x) {
            if ((x & 0x3ffff) == 0 && x) { checkpoint(cancelled); }
            const int nw = above && x > 0 ? above[x - 1] : 0;
            const int ne = above && x < labels.cols ? above[x] : 0;
            const int sw = below && x > 0 ? below[x - 1] : 0;
            const int se = below && x < labels.cols ? below[x] : 0;
            if (nw == ne && ne == sw && sw == se) { continue; }
            // East, south, west, north: the previous entry lies on the edge's left.
            const std::array<int, 4> right_cell{se, sw, nw, ne};
            for (int d = 0; d < 4; ++d) {
                const int label = right_cell[d];
                if (label == right_cell[(d + 3) % 4] || indices[label] < 0) { continue; }
                // Only diagonally coincident outgoing edges can share this start and label.
                if (d >= 2 && label == right_cell[d - 2] && label != right_cell[(d + 1) % 4]) { continue; }
                unsigned outgoing = 1u << d;
                if (label == right_cell[(d + 2) % 4] && label != right_cell[(d + 1) % 4]) {
                    outgoing |= 1u << ((d + 2) % 4);
                }
                point_count += mode == ContourMode::Ordered ? std::popcount(outgoing) : 1;
                if (point_count > max_points) {
                    throw core::Diagnostic{core::ErrorCode::SizeOverflow, core::Severity::Error, {},
                        "Blob analysis exceeds the 4000000 published contour point budget."};
                }
                const auto index = indices[label];
                if (mode == ContourMode::Unordered) { items[index].points.push_back(image_point({x, y})); }
                else { vertices[index].push_back({{x, y}, outgoing, outgoing}); }
            }
        }
    }
    if (mode == ContourMode::Ordered) {
        for (std::size_t i = 0; i < items.size(); ++i) {
            checkpoint(cancelled);
            items[i].rings = trace(std::move(vertices[i]), cancelled);
            assign_parents(items[i].rings, cancelled);
        }
    }
}
} // namespace visionpro::tools::vision::blob_analysis
