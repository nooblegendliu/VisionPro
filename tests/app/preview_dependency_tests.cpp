#include "visual_preview.hpp"

#include <visionpro/core/schema_id_factory.hpp>

#include <iostream>

int main(int argc, char** argv)
{
    using namespace visionpro::core;
    if (argc != 2) { return 1; }
    const auto frame = std::get<CoordinateSystemId>(SchemaIdFactory::parse<CoordinateSystemId>("preview.fixture"));
    const auto decoded = visionpro::app::read_preview_image(argv[1], frame, true);
    if (const auto* error = std::get_if<Diagnostic>(&decoded)) {
        std::cerr << error->message << '\n';
        return 1;
    }
    const auto& image = std::get<ImageHandle>(decoded);
    return image.width() == 40 && image.height() == 30 && image.coordinate_frame() == frame
        && image.format() == PixelFormat{PixelDepth::UInt8, ChannelOrder::Mono} ? 0 : 1;
}
