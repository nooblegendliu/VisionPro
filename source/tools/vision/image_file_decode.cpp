#include "image_file_decode.hpp"
#include "opencv_image.hpp"

#include <opencv2/imgproc.hpp>

namespace visionpro::tools::vision {
namespace {
using namespace core;
constexpr PixelFormat mono8{PixelDepth::UInt8, ChannelOrder::Mono};
constexpr PixelFormat bgr8{PixelDepth::UInt8, ChannelOrder::BGR};
} // namespace

core::Result<core::ImageHandle> decode_file_image(std::span<const std::byte> bytes,
    FileImageDecodeMode mode, const core::CoordinateSystemId& coordinates)
{
    auto decoded = decode_image_bytes(bytes);
    if (auto* failure = std::get_if<Diagnostic>(&decoded)) { return std::move(*failure); }
    const auto& pixels = std::get<cv::Mat>(decoded);
    if (pixels.type() == CV_8UC1) { return copy_from_cv_mat(pixels, mono8, coordinates); }
    if (pixels.type() != CV_8UC3) {
        return Diagnostic{ErrorCode::UnsupportedPixelFormat, Severity::Error, {}, "Decoded images must be UInt8 Mono or BGR."};
    }
    if (mode == FileImageDecodeMode::Native8) { return copy_from_cv_mat(pixels, bgr8, coordinates); }
    cv::Mat gray;
    try {
        cv::cvtColor(pixels, gray, cv::COLOR_BGR2GRAY);
    } catch (const cv::Exception& failure) {
        return opencv_error(ErrorCode::InvalidImage, "cvtColor", failure);
    }
    return copy_from_cv_mat(gray, mono8, coordinates);
}

} // namespace visionpro::tools::vision
