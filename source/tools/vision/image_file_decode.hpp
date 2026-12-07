#pragma once

#include <visionpro/core/image.hpp>

namespace visionpro::tools::vision {

enum class FileImageDecodeMode { Gray8, Native8 };

[[nodiscard]] core::Result<core::ImageHandle> decode_file_image(std::span<const std::byte> bytes,
    FileImageDecodeMode mode, const core::CoordinateSystemId& coordinates);

} // namespace visionpro::tools::vision
