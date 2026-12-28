#include "mvs_frame.hpp"
#include "mvs_controls.hpp"
#include <visionpro/core/id_factory.hpp>
#include <visionpro/core/schema_id_factory.hpp>

#include <algorithm>
#include <array>
#include <iostream>
#include <span>
#include <stdexcept>
#include <vector>

namespace {
using namespace visionpro::core;
using namespace visionpro::infrastructure;

void check(bool passed, const char* message)
{ if (!passed) { throw std::runtime_error(message); } }

template<class T> T take(Result<T> result)
{
    if (const auto* failure = std::get_if<Diagnostic>(&result)) { throw std::runtime_error(failure->message); }
    return std::get<T>(std::move(result));
}
void frame_copy()
{
    const auto source = take(IdFactory::parse<ResourceId>("00000000-0000-4000-8000-000000000001"));
    const auto coordinates = take(SchemaIdFactory::parse<CoordinateSystemId>("camera"));
    const CameraCaptureRequest request{source, coordinates, CameraMode::Continuous, std::chrono::milliseconds{50}};
    MV_FRAME_OUT frame{};
    std::array<unsigned char, 3> borrowed{7, 0, 19};
    frame.pBufAddr = borrowed.data();
    auto& info = frame.stFrameInfo;
    info.nWidth = info.nHeight = 1;
    info.nFrameLen = 3;
    info.enPixelType = PixelType_Gvsp_BGR8_Packed;
    info.nFrameNum = 1;
    info.nDevTimeStampHigh = 2;
    info.nDevTimeStampLow = 5;
    const auto first = take(mvs_detail::copy_frame(request, frame, 1000));
    borrowed[0] = 31;
    info.nDevTimeStampLow = 6;
    const auto second = take(mvs_detail::copy_frame(request, frame, 1000));
    check(first.image.image.copy_pixels() == std::vector<std::byte>{std::byte{7}, std::byte{0}, std::byte{19}}
        && second.image.image.copy_pixels() == std::vector<std::byte>{std::byte{31}, std::byte{0}, std::byte{19}},
        "Native buffer reuse must preserve each retained BGR frame, including embedded zero bytes.");
    check(first.device_ticks == ((2ULL << 32) | 5) && first.tick_frequency_hz == 1000
        && first.timestamp_source == "host_receive_utc" && first.image.captured_at.has_value(), "Clock metadata mismatch.");
    check(first.image.frame && second.image.frame && first.image.frame->source == source
        && second.image.frame->sequence > first.image.frame->sequence && first.device_frame_number == 1
        && second.device_frame_number == 1, "Reset native counters must retain distinct published identities.");
    info.enPixelType = PixelType_Gvsp_RGB8_Packed;
    const auto rgb = take(mvs_detail::copy_frame(request, frame, {}));
    check(rgb.image.image.format().order == ChannelOrder::RGB &&
        rgb.image.image.copy_pixels() == std::vector<std::byte>{std::byte{31}, std::byte{0}, std::byte{19}},
        "Packed RGB24 must retain its declared channel order and native bytes.");
    info.enPixelType = PixelType_Gvsp_Mono8;
    info.nExtendWidth = 3;
    const auto mono = take(mvs_detail::copy_frame(request, frame, {}));
    check(mono.image.image.width() == 3 && mono.image.image.format().order == ChannelOrder::Mono
        && !mono.tick_frequency_hz, "Extended width, native Mono8 or unknown clock frequency lost.");
    info.nFrameLenEx = 4;
    check(std::get<Diagnostic>(mvs_detail::copy_frame(request, frame, {})).code == ErrorCode::InvalidImage, "Unexpected packing accepted.");
    info.nFrameLenEx = 3;
    info.nLostPacket = 1;
    check(std::get<Diagnostic>(mvs_detail::copy_frame(request, frame, {})).code == ErrorCode::InvalidImage, "Incomplete frame accepted.");
    info.nLostPacket = 0;
    info.enPixelType = PixelType_Gvsp_BayerRG8;
    check(std::get<Diagnostic>(mvs_detail::copy_frame(request, frame, {})).code == ErrorCode::UnsupportedPixelFormat, "Bayer misinterpreted.");
    info.enPixelType = PixelType_Gvsp_Mono8;
    frame.pBufAddr = nullptr;
    check(std::get<Diagnostic>(mvs_detail::copy_frame(request, frame, {})).code == ErrorCode::InvalidImage,
        "A declared frame length requires a valid pixel buffer.");
}

void packed_rows()
{
    const CameraCaptureRequest request{take(IdFactory::generate<ResourceId>()),
        take(SchemaIdFactory::parse<CoordinateSystemId>("camera")), CameraMode::Continuous, std::chrono::milliseconds{50}};
    MV_FRAME_OUT frame{};
    auto& info = frame.stFrameInfo;
    // Three pixels per row exposes accidental alignment to four-byte boundaries.
    info.nWidth = 3;
    info.nHeight = 2;
    struct Format { decltype(info.enPixelType) native; ChannelOrder order; unsigned stride; };
    for (const auto& [native, order, stride] : {Format{PixelType_Gvsp_Mono8, ChannelOrder::Mono, 3},
             Format{PixelType_Gvsp_RGB8_Packed, ChannelOrder::RGB, 9},
             Format{PixelType_Gvsp_BGR8_Packed, ChannelOrder::BGR, 9}}) {
        std::array<unsigned char, 18> pattern{35, 0, 200, 91, 7, 205, 33, 120, 99, 201, 80, 12, 255, 15, 0, 37, 1, 92};
        frame.pBufAddr = pattern.data();
        info.enPixelType = native;
        info.nFrameLenEx = stride * 2;
        const auto pixels = std::as_bytes(std::span(pattern)).first(stride * 2);
        const std::vector<std::byte> expected(pixels.begin(), pixels.end());
        const auto retained = take(mvs_detail::copy_frame(request, frame, {}));
        pattern.fill(0);
        const auto& image = retained.image.image;
        check(image.width() == 3 && image.height() == 2 && image.row_stride() == stride &&
            image.format().order == order && image.copy_pixels() == expected,
            "Packed camera rows were padded, reordered or retained a borrowed SDK buffer.");
        ++info.nFrameLenEx;
        check(std::get<Diagnostic>(mvs_detail::copy_frame(request, frame, {})).code == ErrorCode::InvalidImage,
            "Unknown row padding was interpreted as packed camera data.");
    }
}

void strobe_reconstruction(void* handle, CameraCaptureRequest request)
{
    constexpr unsigned width = 16, height = 12;
    std::array<unsigned char, width * height> raw{};
    for (unsigned i = 0; i < raw.size(); ++i) raw[i] = static_cast<unsigned char>(i);
    MV_FRAME_OUT frame{};
    frame.pBufAddr = raw.data();
    auto& info = frame.stFrameInfo;
    info.nExtendWidth = width;
    info.nExtendHeight = height;
    info.nFrameLenEx = raw.size();
    info.enPixelType = PixelType_Gvsp_Mono8;
    info.nFrameNum = 89;
    info.nDevTimeStampLow = 331;
    const auto convert = [&](unsigned channels, std::optional<unsigned> verified) {
        request.strobe_channels = channels;
        // Single exposure must not invoke the SDK splitter.
        return mvs_detail::convert_frame(channels == 1 ? nullptr : handle, BayerQuality::Balance,
            request, frame, 1000, verified);
    };
    for (unsigned count : {1u, 2u, 3u}) {
        auto result = take(convert(count, count));
        check(result.device_frame_number == 89 && result.device_ticks == 331 &&
            result.strobe_images.size() == count && result.image.image.height() == height,
            "Strobe exposure count, raw frame or device metadata changed.");
        for (unsigned c = 0; c < count; ++c) {
            const auto& plane = result.strobe_images[c];
            check(plane.frame == result.image.frame && plane.captured_at == result.image.captured_at &&
                plane.image.width() == width && plane.image.height() == height / count &&
                !plane.image.shares_storage_with(result.image.image), "Subimages must own pixels and share capture identity.");
            for (unsigned other = 0; other < c; ++other) {
                check(!plane.image.shares_storage_with(result.strobe_images[other].image), "Strobe plane aliasing.");
            }
            for (unsigned row = 0; row < height / count; ++row) {
                const auto offset = (row * count + c) * width;
                const auto expected = std::as_bytes(std::span(raw).subspan(offset, width));
                check(std::ranges::equal(take(plane.image.row(row)), expected) &&
                    std::ranges::equal(take(result.image.image.row(row * count + c)), expected),
                    "MVS line reconstruction changed exposure order, row boundaries or raw pixels.");
            }
        }
        raw.front() = 255;
        check(result.strobe_images[0].image.copy_pixels().front() == std::byte{0} &&
            result.image.image.copy_pixels().front() == std::byte{0}, "MVS borrowed buffer escaped conversion.");
        raw.front() = 0;
    }
    const auto reject = [&](unsigned request_count, std::optional<unsigned> actual, ErrorCode expected) {
        auto result = convert(request_count, actual);
        const auto* issue = std::get_if<Diagnostic>(&result);
        check(issue && issue->code == expected, "Invalid strobe input was not rejected at the conversion boundary.");
    };
    reject(2, {}, ErrorCode::MissingCapability);
    reject(3, 2, ErrorCode::MissingCapability);
    reject(4, 4, ErrorCode::MissingCapability);
    --info.nExtendHeight;
    info.nFrameLenEx -= width;
    reject(3, 3, ErrorCode::InvalidImage);
    ++info.nExtendHeight;
    reject(2, 2, ErrorCode::InvalidImage);
    info.nFrameLenEx = raw.size();
    info.nLostPacket = 1;
    reject(2, 2, ErrorCode::InvalidImage);
    info.nLostPacket = 0;
    info.enPixelType = PixelType_Gvsp_BayerRG8;
    reject(2, 2, ErrorCode::UnsupportedPixelFormat);
}

void bayer_color_patch()
{
    const auto source=take(IdFactory::generate<ResourceId>());
    const auto coordinates=take(SchemaIdFactory::parse<CoordinateSystemId>("camera"));
    CameraCaptureRequest request{source,coordinates,CameraMode::Continuous,std::chrono::milliseconds{50}};
    // The conversion API requires a handle, not an opened physical device.
    check(MV_CC_Initialize()==MV_OK,"MVS initialize failed.");
    struct RuntimeCleanup { ~RuntimeCleanup(){ MV_CC_Finalize(); } } runtime;
    MV_CC_DEVICE_INFO info{};info.nTLayerType=MV_GIGE_DEVICE;info.SpecialInfo.stGigEInfo.nCurrentIp=0x7f000001;
    void* h{};check(MV_CC_CreateHandle(&h,&info)==MV_OK,"Offline pixel converter handle unavailable.");
    struct HandleCleanup {void* h;~HandleCleanup(){MV_CC_DestroyHandle(h);}} cleanup{h};
    strobe_reconstruction(h, request);
    std::vector<unsigned char> raw(32*32);
    MV_FRAME_OUT frame{};frame.pBufAddr=raw.data();frame.stFrameInfo.nWidth=frame.stFrameInfo.nHeight=32;
    frame.stFrameInfo.nFrameLen = static_cast<unsigned>(raw.size());
    // Position of the red sample in a 2 x 2 tile. Blue is diagonally opposite.
    struct Mosaic { decltype(frame.stFrameInfo.enPixelType) type; unsigned red; };
    for (auto [type, red] : {Mosaic{PixelType_Gvsp_BayerRG8, 0}, Mosaic{PixelType_Gvsp_BayerGR8, 1},
                            Mosaic{PixelType_Gvsp_BayerGB8, 2}, Mosaic{PixelType_Gvsp_BayerBG8, 3}}) {
        frame.stFrameInfo.enPixelType = type;
        for (unsigned y = 0; y < 32; ++y) for (unsigned x = 0; x < 32; ++x) {
            const auto cell = (y % 2) * 2 + x % 2;
            raw[y * 32 + x] = cell == red ? (y < 16 ? 180 : 35) : cell == 3 - red ? (y < 16 ? 20 : 170) : 80;
        }
        for (auto q : {BayerQuality::Quick, BayerQuality::Balance, BayerQuality::Optimal, BayerQuality::OptimalPlus}) {
            auto cap = take(mvs_detail::convert_frame(h, q, request, frame, {}));
            const auto pixels = cap.image.image.copy_pixels();
            const auto i = (8 * 32 + 16) * 3;
            const auto j = (24 * 32 + 16) * 3;
            check(cap.image.image.width() == 32 && cap.image.image.height() == 32 &&
                cap.image.image.row_stride() == 96 && pixels.size() == 32 * 96 &&
                cap.image.image.format().order == ChannelOrder::BGR && std::abs(int(pixels[i])-20) <= 2 &&
                std::abs(int(pixels[i+1])-80) <= 2 && std::abs(int(pixels[i+2])-180) <= 2 &&
                std::abs(int(pixels[j])-170) <= 2 && std::abs(int(pixels[j+1])-80) <= 2 &&
                std::abs(int(pixels[j+2])-35) <= 2,
                "Bayer conversion changed channel order, row stride or patch positions.");
        }
    }
    const auto retained = take(mvs_detail::convert_frame(h, BayerQuality::Balance, request, frame, {}));
    const auto before = retained.image.image.copy_pixels();
    std::ranges::fill(raw, 0);
    const auto black = take(mvs_detail::convert_frame(h, BayerQuality::Balance, request, frame, {}));
    check(retained.image.image.copy_pixels() == before && black.image.image.copy_pixels() != before,
        "A second Bayer conversion overwrote an earlier preview.");
    --frame.stFrameInfo.nFrameLen;
    check(std::get<Diagnostic>(mvs_detail::convert_frame(h, BayerQuality::Balance, request, frame, {})).code ==
        ErrorCode::InvalidImage, "Truncated Bayer data reached the converter.");
}
void control_values()
{
    CameraFeature source{"LineSource", "Output", "", std::string("SOFTWARETRIGGER"), true,
        {}, {}, {"Off", "SOFTWARETRIGGER", "ExposureStartActive"}};
    mvs_detail::control_choices(source, {"Off", "SoftwareTrigger"});
    check(source.writable && std::get<std::string>(source.current) == "SoftwareTrigger" &&
        source.choices == std::vector<std::string>{"Off", "SoftwareTrigger"},
        "An unsupported signal source was exposed as a manual output.");
    source.current = std::string("ExposureStartActive");
    mvs_detail::control_choices(source, {"Off", "SoftwareTrigger"});
    check(!source.writable && std::get<std::string>(source.current) == "ExposureStartActive",
        "An unknown active source must remain visible and read-only.");
    const CameraFeature ns{"LightDelay", "Delay", "ns", 1500., true, 500., 4000., {}, true, 250.};
    auto display = ns;
    check(mvs_detail::microsecond_field(display) && display.unit == "µs" &&
        std::get<double>(display.current) == 1.5 && display.minimum == .5 && display.maximum == 4. &&
        display.increment == .25 && !display.integral && mvs_detail::native_time(ns, 1.75) == 1750. &&
        !mvs_detail::native_time(ns, 1.8) && !mvs_detail::native_time(ns, 5.),
        "The native light timing range or step did not survive conversion.");
    const CameraFeature ms{"LightDuration", "Duration", "ms", .125, true, 0., 3.};
    display = ms;
    check(mvs_detail::microsecond_field(display) && std::get<double>(display.current) == 125. &&
        mvs_detail::native_time(ms, 125.) == .125, "Millisecond timing did not round-trip.");
    display.unit.clear();
    check(!mvs_detail::microsecond_field(display) && !mvs_detail::native_time(display, 125.),
        "An unknown light unit must not be assumed to be microseconds.");
}
void vendor_diagnostics()
{
    const auto known = mvs_detail::sdk_error(ErrorCode::SourceTimedOut, "MV_CC_GetImageBuffer", static_cast<int>(MV_E_NODATA));
    check(known.code == ErrorCode::SourceTimedOut && known.external && known.external->raw_code == MV_E_NODATA
        && known.external->mapping == ExternalCodeMapping::Mapped, "Known timeout lost its vendor status.");
    constexpr std::uint32_t injected = 0x88abcdef;
    const auto unknown = mvs_detail::sdk_error(ErrorCode::ExecutionBoundaryFailure, "injected", static_cast<int>(injected));
    check(unknown.external && unknown.external->raw_code == injected && unknown.external->mapping == ExternalCodeMapping::Unmapped
        && unknown.external->backend_version.has_value(), "Unknown status must retain raw bits and SDK version.");
}
}
int main()
{
    try { frame_copy(); packed_rows(); bayer_color_patch(); control_values(); vendor_diagnostics(); }
    catch (const std::exception& failure) { std::cerr << failure.what() << '\n'; return 1; }
}
