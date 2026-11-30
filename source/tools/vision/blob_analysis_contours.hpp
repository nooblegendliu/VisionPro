#pragma once

#include "blob_analysis_algorithm.hpp"

namespace visionpro::tools::vision::blob_analysis {

inline void checkpoint(const std::function<bool()>& cancelled)
{
    if (cancelled && cancelled()) {
        throw core::Diagnostic{core::ErrorCode::SourceCancelled, core::Severity::Error, {}, "Blob analysis was cancelled."};
    }
}

void collect_contours(const cv::Mat& labels, const std::vector<int>& output_indices, ContourMode mode,
    std::vector<Item>& items, const std::function<bool()>& cancelled);

} // namespace visionpro::tools::vision::blob_analysis
