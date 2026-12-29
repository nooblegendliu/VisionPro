#include <visionpro/infrastructure/mvs_camera.hpp>
#include <visionpro/infrastructure/camera.hpp>
#include "camera_profile_codec.hpp"
#include "resource_files.hpp"
#include <filesystem>

#include <visionpro/core/schema_id_factory.hpp>
#include <visionpro/core/text.hpp>

#ifdef VISIONPRO_WITH_MVS
#include <winsock2.h>
#include <windows.h>
#include <iphlpapi.h>
#include <shlwapi.h>
#include <xmllite.h>
#include <wrl/client.h>
#include "mvs_frame.hpp"
#include "mvs_reservations.hpp"
#include "mvs_controls.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <limits>
#include <mutex>
#include <tuple>
#include <set>
#include <map>
#include <cmath>
#include <thread>
#include <utility>
#endif

namespace visionpro::infrastructure {
using namespace core;

Result<std::string> resolve_gentl_producer(const std::string& path,const std::filesystem::path& directory)
{
    if (path.empty() || path.find('\0') != path.npos || !is_valid_utf8(path)) {
        return Diagnostic{ErrorCode::InvalidPath, Severity::Error, {}, "请选择有效的 GenTL 生产者文件。"};
    }
    const auto file = detail::utf8_path(path);
    const auto base=file.is_absolute() ? PathBase::Absolute : PathBase::SolutionDirectory;
    if (base == PathBase::SolutionDirectory && !directory.is_absolute()) {
        return Diagnostic{ErrorCode::InvalidPath, Severity::Error, {}, "相对 CTI 路径需要明确的方案目录。"};
    }
    auto resolved=detail::existing_path({base,path,{}},{directory,{}});
    if(auto* d=std::get_if<Diagnostic>(&resolved)) return *d;
    const auto& canonical = std::get<std::filesystem::path>(resolved);
    if (_wcsicmp(canonical.extension().c_str(), L".cti") != 0) {
        return Diagnostic{ErrorCode::InvalidPath, Severity::Error, {}, "请选择 .cti 格式的 GenTL 生产者文件。"};
    }
    const auto absolute=canonical.u8string();
    return std::string(absolute.begin(),absolute.end());
}

#ifdef VISIONPRO_WITH_MVS
namespace {
using Check = Result<std::monostate>;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

Diagnostic error(ErrorCode code, std::string message)
{ return {code, Severity::Error, {}, std::move(message)}; }

std::optional<ChannelOrder> packed_channels(unsigned pixel_type)
{
    switch (pixel_type) {
    case PixelType_Gvsp_Mono8: return ChannelOrder::Mono;
    case PixelType_Gvsp_RGB8_Packed: return ChannelOrder::RGB;
    case PixelType_Gvsp_BGR8_Packed: return ChannelOrder::BGR;
    default: return {};
    }
}

std::string sdk_version()
{
    const auto value = MV_CC_GetSDKVersion();
    return std::to_string(value >> 24) + "." + std::to_string((value >> 16) & 255)
        + "." + std::to_string((value >> 8) & 255) + "." + std::to_string(value & 255);
}

} // namespace

namespace mvs_detail {
Diagnostic sdk_error(ErrorCode fallback, std::string operation, int status)
{
    static const auto provider = std::get<SchemaId>(SchemaIdFactory::parse<SchemaId>("hikrobot.mvs"));
    auto code = fallback;
    auto mapping = ExternalCodeMapping::Mapped;
    switch (static_cast<std::uint32_t>(status)) {
    case MV_E_SUPPORT: code = ErrorCode::MissingCapability; break;
    case MV_E_PARAMETER: code = ErrorCode::ConstraintViolation; break;
    case MV_E_BUFOVER: code = ErrorCode::QueueFull; break;
    case MV_E_NODATA:
    case MV_E_GC_TIMEOUT: break; // A disconnected device can also end its frame wait with NODATA.
    case MV_E_ACCESS_DENIED:
    case MV_E_GC_ACCESS:
    case MV_E_BUSY:
    case MV_E_NETER:
    case MV_E_HANDLE: code = ErrorCode::InvalidResource; break;
    default: code = ErrorCode::ExecutionBoundaryFailure; mapping = ExternalCodeMapping::Unmapped; break;
    }
    return {code, Severity::Error, {}, "MVS call failed: " + operation,
        ExternalDiagnostic{provider, std::move(operation), ExternalStatusDomain::Call,
            static_cast<std::uint32_t>(status), mapping, {}, {}, sdk_version()}};
}
} // namespace mvs_detail

namespace {
using mvs_detail::sdk_error;

using mvs_detail::CameraClaim;

struct Runtime {
    // Device list pointers are owned by MVS and invalidated by another enumeration.
    std::mutex enumeration;
    bool initialized{};
    std::set<std::string> producers;
    mvs_detail::CameraReservations claims;

    ~Runtime() { for(const auto& path:producers)MV_CC_UnloadGenTLLibrary(path.c_str()); if (initialized) { MV_CC_Finalize(); } }
};

Result<std::shared_ptr<Runtime>> runtime()
{
    static std::mutex init;
    static std::shared_ptr<Runtime> active;
    std::lock_guard lock(init);
    if (!active) {
        auto next = std::make_shared<Runtime>();
        const auto code = MV_CC_Initialize();
        if (code != MV_OK) { return sdk_error(ErrorCode::MissingCapability, "MV_CC_Initialize", code); }
        next->initialized = true;
        active = std::move(next);
    }
    return active;
}

template<class Char, std::size_t Size>
std::string field(const Char (&bytes)[Size])
{
    const auto end = std::find(bytes, bytes + Size, 0);
    return {reinterpret_cast<const char*>(bytes), static_cast<std::size_t>(end - bytes)};
}

std::string ip_text(unsigned ip)
{
    return std::to_string(ip >> 24) + "." + std::to_string((ip >> 16) & 255) + "." +
        std::to_string((ip >> 8) & 255) + "." + std::to_string(ip & 255);
}

bool unicast(unsigned ip)
{
    const auto first = ip >> 24;
    return first != 0 && first != 127 && first < 224;
}

Check check_local_address(unsigned local, unsigned remote)
{
    ULONG size{};
    auto status = GetIpAddrTable(nullptr, &size, FALSE);
    std::vector<DWORD> buffer;
    for (int retry = 0; status == ERROR_INSUFFICIENT_BUFFER && retry < 3; ++retry) {
        buffer.resize((size + sizeof(DWORD) - 1) / sizeof(DWORD));
        status = GetIpAddrTable(reinterpret_cast<PMIB_IPADDRTABLE>(buffer.data()), &size, FALSE);
    }
    if (status != NO_ERROR || buffer.empty()) {
        return error(ErrorCode::InvalidResource, "读取本机 IPv4 地址失败，系统错误码 " + std::to_string(status) + "。");
    }
    const auto* addresses = reinterpret_cast<const MIB_IPADDRTABLE*>(buffer.data());
    bool found = false;
    for (DWORD i = 0; i < addresses->dwNumEntries; ++i) {
        const auto& row = addresses->table[i];
        if (row.wType & (MIB_IPADDR_DISCONNECTED | MIB_IPADDR_DELETED)) { continue; }
        const auto ip = ntohl(row.dwAddr);
        if (ip == remote) { return error(ErrorCode::InvalidResource, "相机 IP 不能使用本机网卡地址。"); }
        if (ip == local) { found = true; }
    }
    if (!found) { return error(ErrorCode::ResourceNotFound, "本机没有使用所选 IPv4 地址的已连接网卡。"); }
    return std::monostate{};
}

// MVS owns the enumeration results. Copy them before another enumeration.
Result<std::vector<MV_GENTL_DEV_INFO>> gentl_devices(Runtime& sdk,const std::string& path,std::vector<std::string>& interfaces)
{
    const auto filename=detail::utf8_path(path).filename().wstring();
    // These native MVS producers are explicitly excluded by MV_CC_EnumInterfacesByGenTL.
    if (!_wcsicmp(filename.c_str(),L"MvProducerGEV.cti") || !_wcsicmp(filename.c_str(),L"MvProducerU3V.cti"))
        return error(ErrorCode::MissingCapability,"MVS 不支持用 GenTL 接口加载此生产者。请使用按序列号枚举 GigE / USB 设备。");
    std::lock_guard lock(sdk.enumeration);
    MV_GENTL_IF_INFO_LIST list{};
    auto rc=MV_CC_EnumInterfacesByGenTL(&list,path.c_str());
    if(rc!=MV_OK)return sdk_error(ErrorCode::InvalidResource,"MV_CC_EnumInterfacesByGenTL: "+path,rc);
    sdk.producers.insert(path);
    if (list.nInterfaceNum > MV_MAX_GENTL_IF_NUM) {
        return error(ErrorCode::InvalidResource, "GenTL 返回的接口数量无效。");
    }
    std::vector<MV_GENTL_DEV_INFO> result;
    for(unsigned j=0;j<list.nInterfaceNum;++j){
        auto* iface=list.pIFInfo[j];
        if (!iface || !iface->chInterfaceID[0]) { return error(ErrorCode::InvalidResource, "GenTL 接口缺少标识。"); }
        interfaces.push_back(field(iface->chInterfaceID));
        MV_GENTL_DEV_INFO_LIST devices{};
        rc=MV_CC_EnumDevicesByGenTL(iface,&devices);
        if(rc!=MV_OK)return sdk_error(ErrorCode::InvalidResource,"MV_CC_EnumDevicesByGenTL: "+interfaces.back(),rc);
        if (devices.nDeviceNum > MV_MAX_GENTL_DEV_NUM) { return error(ErrorCode::InvalidResource, "GenTL 返回的设备数量无效。"); }
        for(unsigned i=0;i<devices.nDeviceNum;++i) {
            const auto* item = devices.pDeviceInfo[i];
            if (!item || !item->chDeviceID[0] || field(item->chInterfaceID) != interfaces.back()) {
                return error(ErrorCode::InvalidResource, "GenTL 设备缺少标识或所属接口不匹配。");
            }
            result.push_back(*item);
        }
    }
    return result;
}
const char* bayer_name(unsigned format){
    switch(format){
      case PixelType_Gvsp_BayerRG8:return "BayerRG8";case PixelType_Gvsp_BayerBG8:return "BayerBG8";
      case PixelType_Gvsp_BayerGR8:return "BayerGR8";case PixelType_Gvsp_BayerGB8:return "BayerGB8";
      default:return nullptr;
    }
}
std::optional<MvsCameraInfo> describe(const MV_CC_DEVICE_INFO& device)
{
    switch (device.nTLayerType) {
    case MV_GIGE_DEVICE:
    case MV_GENTL_GIGE_DEVICE: {
        const auto& info = device.SpecialInfo.stGigEInfo;
        MvsCameraInfo result{field(info.chSerialNumber), field(info.chModelName), field(info.chDeviceVersion), "GigE"};
        result.local_ip = ip_text(info.nNetExport);
        result.camera_ip = ip_text(info.nCurrentIp);
        result.subnet_mask = ip_text(info.nCurrentSubNetMask);
        const auto mask = info.nCurrentSubNetMask;
        if (mask && ((~mask & (~mask + 1u)) == 0) && unicast(info.nNetExport) && unicast(info.nCurrentIp)) {
            result.same_subnet = info.nNetExport != info.nCurrentIp && ((info.nNetExport ^ info.nCurrentIp) & mask) == 0;
        }
        return result;
    }
    case MV_USB_DEVICE: {
        const auto& info = device.SpecialInfo.stUsb3VInfo;
        return MvsCameraInfo{field(info.chSerialNumber), field(info.chModelName), field(info.chDeviceVersion), "USB3"};
    }
    default: return {};
    }
}

// Copy device information while the process-wide enumeration lock is held.
Result<std::vector<MV_CC_DEVICE_INFO>> enumerate(Runtime& sdk)
{
    std::lock_guard lock(sdk.enumeration);
    MV_CC_DEVICE_INFO_LIST list{};
    const auto status = MV_CC_EnumDevices(MV_GIGE_DEVICE | MV_USB_DEVICE, &list);
    if (status != MV_OK) { return sdk_error(ErrorCode::InvalidResource, "MV_CC_EnumDevices", status); }
    if (list.nDeviceNum > MV_MAX_DEVICE_NUM) { return error(ErrorCode::InvalidResource, "MVS returned an invalid device count."); }
    std::vector<MV_CC_DEVICE_INFO> records;
    for (unsigned i = 0; i < list.nDeviceNum; ++i) {
        if (!list.pDeviceInfo[i]) { return error(ErrorCode::InvalidResource, "MVS returned an empty device record."); }
        records.push_back(*list.pDeviceInfo[i]);
    }
    return records;
}

Result<MV_CC_DEVICE_INFO> select(Runtime& sdk, std::string_view serial)
{
    auto listed = enumerate(sdk);
    if (const auto* failure = std::get_if<Diagnostic>(&listed)) { return *failure; }
    std::optional<MV_CC_DEVICE_INFO> match;
    bool off_subnet = false;
    for (const auto& device : std::get<std::vector<MV_CC_DEVICE_INFO>>(listed)) {
        const auto item = describe(device);
        if (!item || item->serial != serial) { continue; }
        if (device.nTLayerType != MV_USB_DEVICE && !item->same_subnet.value_or(false)) {
            off_subnet = true;
            continue;
        }
        if (match) { return error(ErrorCode::InvalidResource, "Multiple MVS devices report the configured serial."); }
        match = device;
    }
    if (!match && off_subnet) { return error(ErrorCode::InvalidResource, "无法确认相机与本机网卡同网段，请检查网络配置或使用跨网段 IP。"); }
    if (!match) { return error(ErrorCode::ResourceNotFound, "The MVS camera with the configured serial was not found."); }
    return *match;
}

Check set_enum(void* handle, const char* feature, const char* value)
{
    // Fixed features can be readable but not writable on a particular camera.
    MVCC_ENUMVALUE current{};
    MVCC_ENUMENTRY entry{};
    if (MV_CC_GetEnumValue(handle, feature, &current) == MV_OK) {
        entry.nValue = current.nCurValue;
        if (MV_CC_GetEnumEntrySymbolic(handle, feature, &entry) == MV_OK &&
            std::string_view(entry.chSymbolic, std::find(std::begin(entry.chSymbolic),
                std::end(entry.chSymbolic), '\0') - std::begin(entry.chSymbolic)) == value) { return std::monostate{}; }
    }
    const int code = MV_CC_SetEnumValueByString(handle, feature, value);
    if (code != MV_OK) {
        return sdk_error(ErrorCode::MissingCapability, std::string("MV_CC_SetEnumValueByString(") + feature + "=" + value + ")", code);
    }
    return std::monostate{};
}

struct BorrowedFrame {
    void* handle;
    MV_FRAME_OUT frame{};
    bool acquired{};
    int release() noexcept {
        if (!acquired) { return MV_OK; }
        acquired = false;
        return MV_CC_FreeImageBuffer(handle, &frame);
    }
    ~BorrowedFrame() { release(); }
};
} // namespace

namespace mvs_detail {

Result<CameraFrame> copy_frame(const CameraCaptureRequest& request, const MV_FRAME_OUT& frame,
    std::optional<std::uint64_t> tick_frequency)
{
    const auto& info = frame.stFrameInfo;
    const auto width = info.nExtendWidth ? info.nExtendWidth : info.nWidth;
    const auto height = info.nExtendHeight ? info.nExtendHeight : info.nHeight;
    if (!frame.pBufAddr || !width || !height || info.nLostPacket || info.nExtraType != MV_FRAME_EXTRA_NO_INFO) {
        return error(ErrorCode::InvalidImage, "MVS delivered an incomplete or multipart image.");
    }
    const auto channels = packed_channels(info.enPixelType);
    if (!channels) {
        return error(ErrorCode::UnsupportedPixelFormat, "MVS capture supports native Mono8, packed RGB8 and packed BGR8 pixels.");
    }
    const PixelFormat format{PixelDepth::UInt8, *channels};
    const ImageLayout layout{width, height, static_cast<std::size_t>(width) * (format.order == ChannelOrder::Mono ? 1u : 3u), format};
    const auto needed = required_image_bytes(layout);
    if (const auto* failure = std::get_if<Diagnostic>(&needed)) { return *failure; }
    const auto bytes = std::get<std::size_t>(needed);
    const auto length = info.nFrameLenEx ? info.nFrameLenEx : info.nFrameLen;
    if (length != bytes) { return error(ErrorCode::InvalidImage, "MVS frame length differs from the supported packed image layout."); }
    const auto received = std::chrono::system_clock::now();
    auto image = ImageHandle::copy(layout, std::as_bytes(std::span(frame.pBufAddr, bytes)), request.coordinates);
    if (const auto* failure = std::get_if<Diagnostic>(&image)) { return *failure; }
    // A stream reopen may reset the raw 32-bit device counter. Publish a separate application sequence.
    static std::mutex sequence_mutex;
    static std::uint64_t sequence{};
    std::lock_guard lock(sequence_mutex);
    if (sequence == std::numeric_limits<std::uint64_t>::max()) {
        return error(ErrorCode::IdentityExhausted, "MVS application frame sequence exhausted.");
    }
    const auto ticks = (static_cast<std::uint64_t>(info.nDevTimeStampHigh) << 32) | info.nDevTimeStampLow;
    return CameraFrame{{std::get<ImageHandle>(std::move(image)), FrameId{request.source, ++sequence}, received},
        "host_receive_utc", ticks ? std::optional{ticks} : std::nullopt, tick_frequency, {}, TimingUnit::Unknown, info.nFrameNum};
}
// The SDK's line splitter also accepts ordinary images. Only use it after a
// positive MultiLightControl readback, never to manufacture missing channels.
static Result<CameraFrame> reconstruct(void* handle, const CameraCaptureRequest& request,
    const MV_FRAME_OUT& frame, std::optional<std::uint64_t> frequency, std::optional<unsigned> verified)
{
    const auto count = request.strobe_channels;
    if (!verified || *verified != count || !count || count > 3) {
        return error(ErrorCode::MissingCapability, "分时频闪路数与相机已确认的逐行曝光模式不符。");
    }
    const auto& info = frame.stFrameInfo;
    if (info.enPixelType != PixelType_Gvsp_Mono8) {
        return error(ErrorCode::UnsupportedPixelFormat, "分时频闪逐行拆图仅支持原始 Mono8 帧。");
    }
    const unsigned width = info.nExtendWidth ? info.nExtendWidth : info.nWidth;
    const unsigned height = info.nExtendHeight ? info.nExtendHeight : info.nHeight;
    const auto bytes = static_cast<std::uint64_t>(width) * height;
    if (height % count || bytes > std::numeric_limits<unsigned>::max()) {
        return error(ErrorCode::InvalidImage, "分时频闪帧高度无法按路数整分，或帧长超出 MVS 拆图范围。");
    }
    // Validate the packed frame (including packet loss, extra data and exact
    // byte length) before passing its borrowed buffer to the SDK.
    auto main = copy_frame(request, frame, frequency);
    if (const auto* issue = std::get_if<Diagnostic>(&main)) return *issue;
    auto& output = std::get<CameraFrame>(main);
    if (count == 1) {
        auto plane = output.image.image.clone();
        if (const auto* issue = std::get_if<Diagnostic>(&plane)) return *issue;
        output.strobe_images.push_back({std::get<ImageHandle>(std::move(plane)), output.image.frame, output.image.captured_at});
        return main;
    }
    const auto plane_bytes = static_cast<unsigned>(bytes / count);
    std::array<std::vector<unsigned char>, 3> planes;
    MV_RECONSTRUCT_IMAGE_PARAM split{};
    split.nWidth = width;
    split.nHeight = height;
    split.enPixelType = info.enPixelType;
    split.pSrcData = frame.pBufAddr;
    split.nSrcDataLen = static_cast<unsigned>(bytes);
    split.nExposureNum = count;
    split.enReconstructMethod = MV_SPLIT_BY_LINE;
    for (unsigned i = 0; i < count; ++i) {
        planes[i].resize(plane_bytes);
        split.stDstBufList[i].pBuf = planes[i].data();
        split.stDstBufList[i].nBufSize = plane_bytes;
    }
    const int status = MV_CC_ReconstructImage(handle, &split);
    if (status != MV_OK) {
        auto issue = error(ErrorCode::MissingCapability, "当前 MVS 设备或运行库未能按已确认路序拆图。");
        issue.related.push_back(sdk_error(ErrorCode::MissingCapability, "MV_CC_ReconstructImage", status));
        return issue;
    }
    const ImageLayout layout{width, height / count, width, {PixelDepth::UInt8, ChannelOrder::Mono}};
    for (unsigned i = 0; i < count; ++i) {
        const auto& part = split.stDstBufList[i];
        if (part.pBuf != planes[i].data() || part.nBufLen != plane_bytes || part.nWidth != width ||
            part.nHeight != height / count || part.enPixelType != info.enPixelType) {
            return error(ErrorCode::MissingCapability, "MVS 分时频闪拆图缺路或子图格式与原帧不一致。");
        }
        auto plane = ImageHandle::copy(layout, std::as_bytes(std::span(planes[i])), request.coordinates);
        if (const auto* issue = std::get_if<Diagnostic>(&plane)) return *issue;
        output.strobe_images.push_back({std::get<ImageHandle>(std::move(plane)), output.image.frame, output.image.captured_at});
    }
    return main;
}

Result<CameraFrame> convert_frame(void* handle,BayerQuality quality,const CameraCaptureRequest& request,
    const MV_FRAME_OUT& frame,std::optional<std::uint64_t> frequency, std::optional<unsigned> verified_exposures)
{
    if (request.strobe_channels) return reconstruct(handle, request, frame, frequency, verified_exposures);
    const auto& info=frame.stFrameInfo;
    if(!bayer_name(info.enPixelType))return copy_frame(request,frame,frequency);
    const unsigned width=info.nExtendWidth ? info.nExtendWidth : info.nWidth;
    const unsigned height=info.nExtendHeight ? info.nExtendHeight : info.nHeight;
    const auto size=static_cast<std::uint64_t>(width)*height;
    const auto length=info.nFrameLenEx ? info.nFrameLenEx : info.nFrameLen;
    if(!frame.pBufAddr || !size || length!=size || size>UINT_MAX/3 || info.nLostPacket || info.nExtraType!=MV_FRAME_EXTRA_NO_INFO)
        return error(ErrorCode::InvalidImage,"Bayer 原始帧长度、尺寸或完整性无效。");
    std::vector<unsigned char> pixels(static_cast<std::size_t>(size)*3);
    MV_CC_PIXEL_CONVERT_PARAM_EX params{};params.nWidth=width;params.nHeight=height;
    params.enSrcPixelType=info.enPixelType;params.pSrcData=frame.pBufAddr;params.nSrcDataLen=static_cast<unsigned>(size);
    params.enDstPixelType=PixelType_Gvsp_BGR8_Packed;params.pDstBuffer=pixels.data();params.nDstBufferSize=static_cast<unsigned>(pixels.size());
    int rc=MV_CC_SetBayerCvtQuality(handle,static_cast<unsigned>(quality));
    if(rc==MV_OK)rc=MV_CC_ConvertPixelTypeEx(handle,&params);
    if(rc!=MV_OK)return sdk_error(ErrorCode::UnsupportedPixelFormat,"MVS Bayer conversion",rc);
    if(params.nDstLen!=pixels.size())return error(ErrorCode::InvalidImage,"Bayer 转换返回的图像长度与尺寸不符。");
    auto result=frame;result.pBufAddr=pixels.data();result.stFrameInfo.enPixelType=params.enDstPixelType;
    result.stFrameInfo.nFrameLen=params.nDstLen;
    result.stFrameInfo.nFrameLenEx=params.nDstLen;
    return copy_frame(request,result,frequency);
}
} // namespace mvs_detail

namespace {
const char* pixel_name(unsigned pixel)
{
    if (const auto* bayer = bayer_name(pixel)) return bayer;
    const auto order = packed_channels(pixel);
    if (!order) return nullptr;
    return *order == ChannelOrder::Mono ? "Mono8" : *order == ChannelOrder::RGB ? "RGB8Packed" : "BGR8Packed";
}

std::string symbolic(void* handle, const char* name, unsigned value)
{
    if (std::string_view(name) == "PixelFormat") {
        if (const auto* known = pixel_name(value)) return known;
    }
    MVCC_ENUMENTRY entry{};
    entry.nValue = value;
    if (MV_CC_GetEnumEntrySymbolic(handle, name, &entry) != MV_OK) return {};
    const auto end = std::find(std::begin(entry.chSymbolic), std::end(entry.chSymbolic), '\0');
    if (end == std::end(entry.chSymbolic)) return {};
    std::string result(entry.chSymbolic, end);
    return is_valid_utf8(result) ? result : std::string{};
}

std::vector<std::string> supported_entries(void* handle, const char* name, const MVCC_ENUMVALUE_EX& choices)
{
    std::vector<std::string> result;
    const std::string_view key(name);
    for (unsigned i = 0; i < std::min<std::size_t>(choices.nSupportedNum, std::size(choices.nSupportValue)); ++i) {
        const auto value = choices.nSupportValue[i];
        if (key == "PixelFormat" && !pixel_name(value)) continue;
        auto option = symbolic(handle, name, value);
        if (option.empty()) continue;
        if ((key == "ExposureAuto" || key == "GainAuto") &&
            option != "Off" && option != "Once" && option != "Continuous") continue;
        if (key == "GammaSelector" && option != "sRGB" && option != "User") continue;
        result.push_back(std::move(option));
    }
    return result;
}

std::vector<std::string> supported_entries(void* handle, const char* name)
{
    MVCC_ENUMVALUE_EX choices{};
    if (MV_CC_GetEnumValueEx(handle, name, &choices) != MV_OK) return {};
    return supported_entries(handle, name, choices);
}

std::string selected_entry(void* handle, const char* name)
{
    MVCC_ENUMVALUE_EX entry{};
    if (MV_CC_GetEnumValueEx(handle, name, &entry) != MV_OK) return {};
    return symbolic(handle, name, entry.nCurValue);
}

// MultiLightCtrl_ImageStitching and MultiLightCtrlDemo encode the exposure
// count in the low nibble. Do not select another mode or infer it from height.
std::optional<unsigned> current_strobe_count(void* handle)
{
    const auto scan = selected_entry(handle, "DeviceScanType");
    if (scan != "Linescan" && scan != "LineScan") return {};
    MVCC_ENUMVALUE_EX light{};
    if (MV_CC_GetEnumValueEx(handle, "MultiLightControl", &light) != MV_OK ||
        light.nSupportedNum > std::size(light.nSupportValue)) return {};
    const std::span supported(light.nSupportValue, light.nSupportedNum);
    const unsigned count = light.nCurValue & 0x0fu;
    if (!count || count > 3 || std::ranges::find(supported, light.nCurValue) == supported.end()) return {};
    const auto symbol = symbolic(handle, "MultiLightControl", light.nCurValue);
    if (symbol.empty() || symbol == "Off" || symbol == "Disabled" || symbol == "Disable") return {};
    MVCC_ENUMVALUE_EX pixel{};
    MVCC_INTVALUE_EX height{}, width{};
    if (MV_CC_GetEnumValueEx(handle, "PixelFormat", &pixel) != MV_OK || pixel.nCurValue != PixelType_Gvsp_Mono8 ||
        MV_CC_GetIntValueEx(handle, "Height", &height) != MV_OK || height.nCurValue <= 0 || height.nCurValue % count ||
        MV_CC_GetIntValueEx(handle, "Width", &width) != MV_OK || width.nCurValue <= 0 ||
        width.nCurValue > std::numeric_limits<unsigned>::max() / height.nCurValue) return {};
    return count;
}

struct XmlFeature {
    std::string category, label, unit;
    double increment{};
    std::set<std::string> selectors;
};

struct CameraXmlCatalog {
    std::map<std::string, XmlFeature> entries;
    std::vector<std::pair<std::string, std::optional<CameraFeature>>> extensions;
};
std::string utf8_text(const wchar_t* text,UINT len) {
    const int n=WideCharToMultiByte(CP_UTF8,0,text,static_cast<int>(len),nullptr,0,nullptr,nullptr);
    std::string result(n,0);if(n)WideCharToMultiByte(CP_UTF8,0,text,static_cast<int>(len),result.data(),n,nullptr,nullptr);return result;
}
CameraXmlCatalog feature_catalog(void* handle)
{
    using Microsoft::WRL::ComPtr;
    unsigned size{};(void)MV_XML_GetGenICamXML(handle,nullptr,0,&size);
    if(!size || size>16u*1024*1024)return {};
    std::vector<unsigned char> bytes(size);
    if(MV_XML_GetGenICamXML(handle,bytes.data(),size,&size)!=MV_OK || size>bytes.size())return {};
    const auto apartment=CoInitializeEx(nullptr,COINIT_MULTITHREADED);
    if(FAILED(apartment) && apartment!=RPC_E_CHANGED_MODE)return {};
    struct Apartment {bool owns;~Apartment(){if(owns)CoUninitialize();}} cleanup{SUCCEEDED(apartment)};
    ComPtr<IStream> stream;stream.Attach(SHCreateMemStream(bytes.data(),size));ComPtr<IXmlReader> xml;
    if(!stream || FAILED(CreateXmlReader(__uuidof(IXmlReader),reinterpret_cast<void**>(xml.GetAddressOf()),nullptr))
        || FAILED(xml->SetProperty(XmlReaderProperty_DtdProcessing,DtdProcessing_Prohibit)) || FAILED(xml->SetInput(stream.Get())))return {};
    // Only pFeature references expose public GenICam features. The XML is
    // static for this connection. Live values and permissions come from MVS.
    CameraXmlCatalog catalog;
    XmlNodeType type;
    std::optional<UINT> node, child;
    std::wstring field;
    std::string name;
    HRESULT hr{};
    while ((hr = xml->Read(&type)) == S_OK) {
        UINT depth{};if(FAILED(xml->GetDepth(&depth)))return {};
        if(node && depth<=*node){node.reset();name.clear();}
        if(child && depth<=*child)child.reset();
        if(type==XmlNodeType_Element){
            const wchar_t* tag{};if(FAILED(xml->GetLocalName(&tag,nullptr)))continue;
            const std::wstring_view label(tag);
            if (node && depth == *node + 1 && (label == L"Unit" || label == L"pFeature" ||
                label == L"DisplayName" || label == L"Inc" || label == L"pSelected")) {
                child = depth;
                field = label;
            }
            // A named Group is an XML container, not a feature. Its children
            // may contain both categories and actual feature declarations.
            else if(!node && label != L"Group" && label != L"RegisterDescription" &&
                    xml->MoveToAttributeByName(L"Name",nullptr)==S_OK){
                const wchar_t* text{};UINT len{};
                if(SUCCEEDED(xml->GetValue(&text,&len))){name=utf8_text(text,len);node=depth;}xml->MoveToElement();
            }
        }else if((type==XmlNodeType_Text || type==XmlNodeType_CDATA) && child && depth==*child+1 && !name.empty()){
            const wchar_t* text{};UINT len{};
            if(FAILED(xml->GetValue(&text,&len)) || len>256)continue;
            auto value = utf8_text(text,len);
            const auto first = value.find_first_not_of(" \t\r\n");
            if (first == std::string::npos) continue;
            value = value.substr(first, value.find_last_not_of(" \t\r\n") - first + 1);
            if (field == L"pFeature") catalog.entries[value].category = name;
            else if (field == L"pSelected") catalog.entries[value].selectors.insert(name);
            else if (field == L"DisplayName") catalog.entries[name].label = std::move(value);
            else if (field == L"Unit") catalog.entries[name].unit = std::move(value);
            else if (field == L"Inc") {
                double inc{};
                const auto* end = value.data() + value.size();
                const auto parsed = std::from_chars(value.data(), end, inc);
                if (parsed.ec == std::errc{} && parsed.ptr == end && std::isfinite(inc) && inc > 0.)
                    catalog.entries[name].increment = inc;
            }
        }
    }
    if (FAILED(hr)) return {};
    for (auto& [key, metadata] : catalog.entries) {
        const auto category = catalog.entries.find(metadata.category);
        if (category != catalog.entries.end() && !category->second.label.empty())
            metadata.category = category->second.label;
    }
    return catalog;
}

bool can_write(void* handle, const char* name, bool command = false)
{
    MV_XML_AccessMode access{};
    return MV_XML_GetNodeAccessMode(handle, name, &access) == MV_OK &&
        (access == AM_RW || (command && access == AM_WO));
}

bool can_select_user_set(void* handle)
{
    MVCC_ENUMVALUE_EX sets{};
    if (MV_CC_GetEnumValueEx(handle, "UserSetSelector", &sets) != MV_OK) return false;
    if (symbolic(handle, "UserSetSelector", sets.nCurValue) == "UserSet1") return true;
    const auto choices = supported_entries(handle, "UserSetSelector", sets);
    return can_write(handle, "UserSetSelector") && std::ranges::find(choices, "UserSet1") != choices.end();
}

constexpr std::array common_keys{"Width", "Height", "PixelFormat", "AcquisitionFrameRate",
    "ResultingFrameRate", "AcquisitionFrameRateEnable", "ExposureAuto", "ExposureTime",
    "GainAuto", "Gain", "AutoGainLowerLimit", "AutoGainUpperLimit", "GammaEnable",
    "GammaSelector", "Gamma", "AcquisitionLineRate", "ResultingLineRate", "AcquisitionLineRateEnable"};

bool managed_elsewhere(std::string_view key)
{
    // These require a command, a line/trigger context or a connection change.
    // Expose readable values without a second path for editing them.
    if (camera_control_legacy_key(key)) return true;
    for (const auto* prefix : {"Trigger", "UserSet", "Resulting", "Line", "Light", "Strobe", "UserOutput",
        "Counter", "Timer", "Event", "Action", "Gev", "Chunk", "File", "Sequencer", "LUT"})
        if (key.starts_with(prefix)) return true;
    return key == "ActiveHigh" || key == "AcquisitionMode" || key == "AcquisitionStart" ||
        key == "AcquisitionStop" || key == "AcquisitionFrameRateEnable" || key == "AcquisitionLineRateEnable" ||
        key == "TLParamsLocked" || key == "ExposureMode" || (key.ends_with("Selector") && key != "GammaSelector");
}

std::optional<CameraFeature> read_node(void* handle, const char* name, const CameraXmlCatalog& catalog,
    bool control_context = false)
{
    MV_XML_AccessMode access{};
    MV_XML_InterfaceType type{};
    if (MV_XML_GetNodeAccessMode(handle, name, &access) != MV_OK ||
        (access != AM_RO && access != AM_RW && access != AM_WO) ||
        MV_XML_GetNodeInterfaceType(handle, name, &type) != MV_OK) return {};
    CameraFeature field{name, name, {}, std::string{}, access == AM_RW};
    if (const auto it = catalog.entries.find(field.key); it != catalog.entries.end()) {
        const auto& meta = it->second;
        field.category = meta.category;
        if (!meta.label.empty()) field.label = meta.label;
        field.unit = meta.unit;
        if (!control_context && !meta.selectors.empty() && std::ranges::find(common_keys, field.key) == common_keys.end())
            field.writable = false;
        if (type == IFT_IFloat) field.increment = meta.increment;
    }
    if (access == AM_WO || type == IFT_ICommand) {
        field.readable = field.writable = false;
    } else if (type == IFT_IBoolean) {
        bool v{};
        if (MV_CC_GetBoolValue(handle, name, &v) != MV_OK) return {};
        field.current = v;
    } else if (type == IFT_IFloat) {
        MVCC_FLOATVALUE v{};
        if (MV_CC_GetFloatValue(handle, name, &v) != MV_OK || !std::isfinite(v.fCurValue)) return {};
        field.current = double(v.fCurValue);
        if (std::isfinite(v.fMin) && std::isfinite(v.fMax) && v.fMin <= v.fMax) {
            field.minimum = v.fMin;
            field.maximum = v.fMax;
        } else field.writable = false;
    } else if (type == IFT_IInteger) {
        MVCC_INTVALUE_EX v{};
        if (MV_CC_GetIntValueEx(handle, name, &v) != MV_OK) return {};
        constexpr std::int64_t exact = 9007199254740991LL;
        field.integral = true;
        if (v.nCurValue < -exact || v.nCurValue > exact || v.nMin < -exact || v.nMax > exact ||
            v.nMin > v.nMax || v.nInc < 0 || v.nInc > exact) {
            field.current = std::to_string(v.nCurValue);
            field.writable = false;
        } else {
            field.current = double(v.nCurValue);
            field.minimum = double(v.nMin);
            field.maximum = double(v.nMax);
            field.increment = double(v.nInc);
        }
    } else if (type == IFT_IEnumeration) {
        MVCC_ENUMVALUE_EX v{};
        if (MV_CC_GetEnumValueEx(handle, name, &v) != MV_OK) return {};
        auto current = symbolic(handle, name, v.nCurValue);
        if (current.empty()) return {};
        field.current = std::move(current);
        field.choices = supported_entries(handle, name, v);
        if (field.choices.empty()) field.writable = false;
    } else if (type == IFT_IString) {
        MVCC_STRINGVALUE v{};
        if (MV_CC_GetStringValue(handle, name, &v) != MV_OK) return {};
        const auto end = std::find(std::begin(v.chCurValue), std::end(v.chCurValue), '\0');
        if (end == std::end(v.chCurValue)) return {};
        std::string current(v.chCurValue, end);
        if (!is_valid_utf8(current)) return {};
        field.current = std::move(current);
    } else return {};
    const auto& key = field.key;
    if (!control_context && managed_elsewhere(key)) field.writable = false;
    if ((key == "ExposureAuto" || key == "GainAuto" || key == "PixelFormat" || key == "GammaSelector") &&
        type != IFT_IEnumeration) field.writable = false;
    if ((key == "Width" || key == "Height") && type != IFT_IInteger) field.writable = false;
    if (key == "GammaEnable" && type != IFT_IBoolean) field.writable = false;
    return field;
}

const CameraFeature* feature(const CameraCapabilities& caps, std::string_view key)
{
    const auto item = std::ranges::find(caps.features, key, &CameraFeature::key);
    return item != caps.features.end() && item->readable ? &*item : nullptr;
}

template<typename T> const T* value_of(const CameraCapabilities& caps, std::string_view key)
{
    const auto* item = feature(caps, key);
    return item ? std::get_if<T>(&item->current) : nullptr;
}

const char* rate_enable(std::string_view key)
{
    if (key == "AcquisitionFrameRate") return "AcquisitionFrameRateEnable";
    if (key == "AcquisitionLineRate") return "AcquisitionLineRateEnable";
    return nullptr;
}

Check write_node(void* handle, const CameraFeatureSetting& change)
{
    const auto& [key, value] = change;
    const auto* name = key.c_str();
    MV_XML_InterfaceType type{};
    int rc = MV_XML_GetNodeInterfaceType(handle, name, &type);
    if (rc != MV_OK) return sdk_error(ErrorCode::MissingCapability, name, rc);
    if (!can_write(handle, name)) return error(ErrorCode::InputUnavailable, key + " 当前不可写。");
    const auto* number = std::get_if<double>(&value);
    const auto* flag = std::get_if<bool>(&value);
    const auto* text = std::get_if<std::string>(&value);
    if (number && type == IFT_IFloat) rc = MV_CC_SetFloatValue(handle, name, static_cast<float>(*number));
    else if (number && type == IFT_IInteger && std::trunc(*number) == *number && std::abs(*number) <= 9007199254740991.)
        rc = MV_CC_SetIntValueEx(handle, name, static_cast<std::int64_t>(*number));
    else if (flag && type == IFT_IBoolean) rc = MV_CC_SetBoolValue(handle, name, *flag);
    else if (text && type == IFT_IEnumeration && key == "PixelFormat") {
        // MVS symbols differ across SFNC versions (e.g. RGB8 vs RGB8Packed).
        MVCC_ENUMVALUE_EX values{};
        rc = MV_CC_GetEnumValueEx(handle, name, &values);
        if (rc != MV_OK) return sdk_error(ErrorCode::MissingCapability, name, rc);
        const auto* end = values.nSupportValue + std::min<std::size_t>(values.nSupportedNum, std::size(values.nSupportValue));
        const auto* format = std::find_if(static_cast<const unsigned*>(values.nSupportValue), end, [&](unsigned pixel) {
            const auto* known = pixel_name(pixel);
            return known && *text == known;
        });
        if (format == end) return error(ErrorCode::UnsupportedPixelFormat, "设备或转换器不支持该像素格式。");
        rc = MV_CC_SetEnumValue(handle, name, *format);
    } else if (text && type == IFT_IEnumeration) rc = MV_CC_SetEnumValueByString(handle, name, text->c_str());
    else if (text && type == IFT_IString) {
        MVCC_STRINGVALUE data{};
        rc = MV_CC_GetStringValue(handle, name, &data);
        if (rc != MV_OK) return sdk_error(ErrorCode::MissingCapability, name, rc);
        if (text->size() >= std::size(data.chCurValue) ||
            (data.nMaxLength > 0 && text->size() > static_cast<std::size_t>(data.nMaxLength)))
            return error(ErrorCode::ConstraintViolation, key + " 文本超出设备或可回读长度。");
        rc = MV_CC_SetStringValue(handle, name, text->c_str());
    } else return error(ErrorCode::MissingCapability, "设备属性类型不一致：" + key);
    if (rc != MV_OK) return sdk_error(ErrorCode::InvalidResource, name, rc);
    return std::monostate{};
}

// LineSelector is shared by the line properties on this device. The owning
// camera holds its SDK mutex across selection, access, verification and restore.
class LineSelection {
public:
    LineSelection(void* handle, bool control) : handle_(handle),
        original_(selected_entry(handle, "LineSelector")),
        movable_(control && !original_.empty() && can_write(handle, "LineSelector")) {}
    ~LineSelection() {
        if (changed_) (void)MV_CC_SetEnumValueByString(handle_, "LineSelector", original_.c_str());
    }
    bool reachable(const std::string& line) const { return movable_ || line == original_; }
    Check select(const std::string& line) {
        if (!reachable(line)) return error(ErrorCode::InputUnavailable, "无法切换相机 IO 线路至 " + line);
        if (selected_entry(handle_, "LineSelector") == line) return std::monostate{};
        if (!movable_) return error(ErrorCode::InputUnavailable, "IO 选择器当前不可写。");
        changed_ = true;
        const auto rc = MV_CC_SetEnumValueByString(handle_, "LineSelector", line.c_str());
        if (rc != MV_OK) return sdk_error(ErrorCode::InputUnavailable, "LineSelector=" + line, rc);
        if (selected_entry(handle_, "LineSelector") != line)
            return error(ErrorCode::ResultIdentityMismatch, "IO 选择器未切换到目标线路 " + line);
        return std::monostate{};
    }
    Check restore() {
        if (!std::exchange(changed_, false)) return std::monostate{};
        if (selected_entry(handle_, "LineSelector") == original_) return std::monostate{};
        const auto rc = MV_CC_SetEnumValueByString(handle_, "LineSelector", original_.c_str());
        if (rc != MV_OK) return sdk_error(ErrorCode::InvalidResource, "restore LineSelector=" + original_, rc);
        if (selected_entry(handle_, "LineSelector") != original_)
            return error(ErrorCode::ResultIdentityMismatch, "恢复 IO 选择器后回读值不符。");
        return std::monostate{};
    }
private:
    void* handle_;
    std::string original_;
    bool movable_{}, changed_{};
};

class MvsCamera final : public CameraDevice {
public:
    MvsCamera(std::string_view serial,CameraLocator locator) : serial_(serial),locator_(std::move(locator)) {}
    ~MvsCamera() override { close(); }

    Check connect() override
    {
        const std::lock_guard lock(mutex_);
        return ensure_open();
    }

    bool connected() const override
    {
        // A grab may be waiting for an external pulse. Never block status queries on that wait.
        std::unique_lock lock(mutex_, std::try_to_lock);
        return lock ? open_ && MV_CC_IsDeviceConnected(handle_) : open_.load();
    }
    CameraIdentity identity() const override
    {
        const std::lock_guard lock(mutex_);
        return identity_;
    }
    CameraCapabilities capabilities() const override
    {
        std::lock_guard lock(mutex_);
        return open_ ? capabilities_locked() : CameraCapabilities{};
    }

    Result<CameraCapabilities> refresh_features() const override
    {
        std::lock_guard lock(mutex_);
        if (!open_ || !MV_CC_IsDeviceConnected(handle_))
            return error(ErrorCode::InputUnavailable, "请先连接相机再读取属性。");
        auto caps = capabilities_locked();
        if (!MV_CC_IsDeviceConnected(handle_) || caps.features.empty())
            return error(ErrorCode::InputUnavailable, "无法读取当前相机的属性。");
        return caps;
    }

    Check write_feature(const CameraFeatureSetting& change, std::stop_token stop) override
    {
        const auto generation = close_generation_.load();
        std::lock_guard lock(mutex_);
        const auto cancelled = [&] { return stop.stop_requested() || generation != close_generation_.load(); };
        if (cancelled()) return error(ErrorCode::SourceCancelled, "参数写入已取消。");
        if (!open_ || !MV_CC_IsDeviceConnected(handle_) || locator_.role == CameraAccessRole::MulticastMonitor)
            return error(ErrorCode::InputUnavailable, "请使用控制角色连接相机再修改属性。");
        if (exposure_ || gain_) return error(ErrorCode::InputUnavailable, "采集参数临时覆盖期间不能调参。");

        if (change.key != "BayerQuality") next_extension_.reset();
        auto written = set_feature_locked(change, stop);
        if (const auto* d = std::get_if<Diagnostic>(&written)) return *d;
        const auto& key = change.key;
        const auto* option = std::get_if<std::string>(&change.value);
        const bool once = (key == "ExposureAuto" || key == "GainAuto") && option && *option == "Once";
        if (once) {
            // The camera adjusts on sensor frames. Never trigger or restart
            // acquisition, or send Once again while waiting for completion.
            const auto deadline = Clock::now() + 2s;
            for (;;) {
                if (cancelled()) return error(ErrorCode::SourceCancelled, key + " 一次调节等待已取消。");
                MVCC_ENUMVALUE_EX mode{};
                const int rc = MV_CC_GetEnumValueEx(handle_, key.c_str(), &mode);
                if (rc != MV_OK) return sdk_error(ErrorCode::InputUnavailable, key, rc);
                const auto current = symbolic(handle_, key.c_str(), mode.nCurValue);
                if (current == "Off") break;
                if (current != "Once") return error(ErrorCode::InvalidResource, key + " 调节状态异常，请刷新参数。");
                if (Clock::now() >= deadline)
                    return error(ErrorCode::SourceTimedOut, key + " 一次调节超时，未回到 Off，请检查相机是否正在取帧。");
                std::this_thread::sleep_for(20ms);
            }
        }

        // Keep only the accepted field in the driver's local baseline. A node
        // override will still save and restore the real hardware value.
        auto readback = features_locked(key);
        if (key == "BayerQuality") {
            // This setting belongs to the SDK pixel converter, not the camera.
            for (auto& field : readback.features) if (field.key == key) field.current = change.value;
        }
        // Numerical settings may be quantized by the device. For selectors,
        // text and switches, a different state is not a successful change.
        const auto* actual = feature(readback, key);
        if (!actual || (!std::holds_alternative<double>(change.value) &&
                actual->current != (once ? CameraFeatureValue{std::string("Off")} : change.value)))
            return error(ErrorCode::InputUnavailable, key + " 写入后未能确认实际状态，请刷新参数。");
        auto updated = applied_.value_or(CameraBaseSettings{});
        auto merged = merge_camera_feature(updated, change, readback);
        if (const auto* d = std::get_if<Diagnostic>(&merged)) return *d;
        applied_ = std::move(updated);
        return std::monostate{};
    }
    CameraCurrentSettings current_settings() const override
    {
        std::lock_guard lock(mutex_);
        CameraCurrentSettings values;
        if (!open_) return values;
        for (auto [feature,out]:{std::pair{"ExposureTime",&values.exposure_us},std::pair{"Gain",&values.gain},
            std::pair{"AcquisitionFrameRate",&values.frame_rate},std::pair{"TriggerDelay",&values.delay_us}}) {
            MVCC_FLOATVALUE v{};
            if (MV_CC_GetFloatValue(handle_,feature,&v)==MV_OK) *out=v.fCurValue;
        }
        for (auto [feature,out]:{std::pair{"Width",&values.width},std::pair{"Height",&values.height}}) {
            MVCC_INTVALUE_EX v{};
            if (MV_CC_GetIntValueEx(handle_,feature,&v)==MV_OK && v.nCurValue<=INT_MAX) *out=static_cast<int>(v.nCurValue);
        }
        MVCC_ENUMVALUE_EX value{};
        if (MV_CC_GetEnumValueEx(handle_,"PixelFormat",&value)==MV_OK) {
            auto current = symbolic(handle_, "PixelFormat", value.nCurValue);
            if (!current.empty()) values.pixel_format = std::move(current);
        }
        return values;
    }
    Check user_set(bool save) override
    {
        std::lock_guard lock(mutex_);
        if (!open_ || grabbing_ || exposure_ || gain_ || !MV_CC_IsDeviceConnected(handle_))
            return error(ErrorCode::InputUnavailable,"使用用户集前需连接并停止取流。");
        if(locator_.role==CameraAccessRole::MulticastMonitor)return error(ErrorCode::InputUnavailable,"监听角色不能修改用户集。");
        const auto* command=save ? "UserSetSave" : "UserSetLoad";
        if (!can_select_user_set(handle_) || !can_write(handle_, command, true))
            return error(ErrorCode::MissingCapability, "当前相机不支持选择或操作用户集 1。");
        next_extension_.reset();
        auto selected=set_enum(handle_,"UserSetSelector","UserSet1");
        if (auto* issue=std::get_if<Diagnostic>(&selected)) return *issue;
        MVCC_ENUMVALUE_EX actual{};
        if (MV_CC_GetEnumValueEx(handle_, "UserSetSelector", &actual) != MV_OK ||
            symbolic(handle_, "UserSetSelector", actual.nCurValue) != "UserSet1" || !can_write(handle_, command, true))
            return error(ErrorCode::InputUnavailable, "用户集 1 未选中或命令权限已变化。");
        const auto code=MV_CC_SetCommandValue(handle_,command);
        if (code!=MV_OK) return sdk_error(ErrorCode::InvalidResource,command,code);
        if (!save) {
            applied_.reset(); loaded_line_.reset();
            line_outputs_.clear();
            MVCC_ENUMVALUE selector{},source{};
            const bool has_selector=MV_CC_GetEnumValue(handle_,"TriggerSelector",&selector)==MV_OK;
            const bool needs_selection = has_selector && symbolic(handle_, "TriggerSelector", selector.nCurValue) != "FrameStart";
            const bool frame_selector = !needs_selection || (can_write(handle_, "TriggerSelector") &&
                MV_CC_SetEnumValueByString(handle_, "TriggerSelector", "FrameStart") == MV_OK);
            if (frame_selector && MV_CC_GetEnumValue(handle_,"TriggerSource",&source)==MV_OK) {
                MVCC_ENUMENTRY entry{}; entry.nValue=source.nCurValue;
                if (MV_CC_GetEnumEntrySymbolic(handle_,"TriggerSource",&entry)==MV_OK) {
                    std::string name(entry.chSymbolic,std::find(std::begin(entry.chSymbolic),std::end(entry.chSymbolic),'\0'));
                    if (name.starts_with("Line")) loaded_line_=std::move(name);
                }
            }
            if (needs_selection && frame_selector) {
                const int restored=MV_CC_SetEnumValue(handle_,"TriggerSelector",selector.nCurValue);
                if (restored!=MV_OK) return sdk_error(ErrorCode::InvalidResource,"TriggerSelector",restored);
            }
        }
        return std::monostate{};
    }
    Check apply_base(const CameraBaseSettings& base) override
    {
        std::lock_guard lock(mutex_);
        if (!open_ || grabbing_) { return error(ErrorCode::InputUnavailable,"相机未连接或正在采集，不能设置基础参数。"); }
        if(locator_.role==CameraAccessRole::MulticastMonitor){
            if(!camera_monitor_writes(base).empty())
                return error(ErrorCode::InputUnavailable,"组播监听者不能更改相机参数。");
            applied_=base;return std::monostate{};
        }
        if (base.trigger_line && (!applied_ || base.trigger_line != applied_->trigger_line)) {
            auto lines = supported_entries(handle_,"TriggerSource");
            if (!base.trigger_line->starts_with("Line") || std::ranges::find(lines,*base.trigger_line) == lines.end()) {
                return error(ErrorCode::MissingCapability,"该相机没有报告此硬触发输入线。");
            }
        }
        next_extension_.reset();
        const auto& setup = base.setup;
        auto properties = setup.profile.settings;
        std::erase_if(properties, [](const auto& item) { return camera_control_legacy_key(item.key); });
        for (const auto& setting : properties) {
            const auto& key = setting.key;
            if (managed_elsewhere(key) || key == "Width" || key == "Height" || key == "PixelFormat" ||
                key == "BayerQuality" || key == "AcquisitionFrameRate" || key == "ExposureAuto" ||
                key == "ExposureTime" || key == "GainAuto" || key == "Gain")
                return error(ErrorCode::ConstraintViolation, key + " 不能通过自定义配置写入。");
            if ((key == "AutoGainLowerLimit" || key == "AutoGainUpperLimit") &&
                base.gain.mode != CameraControlMode::Continuous)
                return error(ErrorCode::ConstraintViolation, "增益上下限仅适用于连续自动增益。");
        }
        const auto apply = [&](const CameraControlSetting& setting, const char* name, const char* automatic) -> Check {
            if (setting.mode == CameraControlMode::Current) return std::monostate{};
            if (setting.mode != CameraControlMode::Fixed)
                return set_feature_locked({automatic, std::string(setting.mode == CameraControlMode::Once ? "Once" : "Continuous")});
            if (!setting.value) return error(ErrorCode::ConstraintViolation, "缺少手动调节的固定值。");
            MV_XML_AccessMode access{};
            const int inspect = MV_XML_GetNodeAccessMode(handle_, automatic, &access);
            if (inspect != MV_OK) return sdk_error(ErrorCode::MissingCapability, automatic, inspect);
            if (access != AM_NI) {
                auto off = set_enum(handle_, automatic, "Off");
                if (std::holds_alternative<Diagnostic>(off)) return off;
            }
            return set_feature_locked({name, *setting.value});
        };
        if (!applied_ || applied_->exposure != base.exposure) {
            auto result = apply(base.exposure, "ExposureTime", "ExposureAuto");
            if (std::holds_alternative<Diagnostic>(result)) return result;
        }
        if (!applied_ || applied_->gain != base.gain) {
            auto result = apply(base.gain, "Gain", "GainAuto");
            if (std::holds_alternative<Diagnostic>(result)) return result;
        }
        if (setup.pixel_format && (!applied_ || applied_->setup.pixel_format != setup.pixel_format)) {
            auto result = set_feature_locked({"PixelFormat", *setup.pixel_format});
            if (std::holds_alternative<Diagnostic>(result)) return result;
        }
        if (setup.width && (!applied_ || applied_->setup.width != setup.width)) {
            auto result = set_feature_locked({"Width", double(*setup.width)});
            if (std::holds_alternative<Diagnostic>(result)) return result;
        }
        if (setup.height && (!applied_ || applied_->setup.height != setup.height)) {
            auto result = set_feature_locked({"Height", double(*setup.height)});
            if (std::holds_alternative<Diagnostic>(result)) return result;
        }
        if (setup.frame_rate && (!applied_ || applied_->setup.frame_rate != setup.frame_rate)) {
            auto result = set_feature_locked({"AcquisitionFrameRate", *setup.frame_rate});
            if (std::holds_alternative<Diagnostic>(result)) return result;
        }

        // Expand the active gain interval before narrowing its other end.
        // This also works when the old and new intervals do not overlap.
        bool upper_first = false;
        const auto lower = std::ranges::find(properties, "AutoGainLowerLimit", &CameraFeatureSetting::key);
        if (lower != properties.end()) {
            const auto* requested = std::get_if<double>(&lower->value);
            const auto limits = features_locked(lower->key);
            const auto* upper = value_of<double>(limits, "AutoGainUpperLimit");
            upper_first = requested && upper && *requested > *upper;
        }
        const auto rank = [&](const CameraFeatureSetting& s) {
            if (s.key.ends_with("Enable")) return 0;
            if (s.key.ends_with("Selector") || s.key.ends_with("Mode")) return 1;
            if (s.key == "AutoGainLowerLimit") return upper_first ? 3 : 2;
            if (s.key == "AutoGainUpperLimit") return upper_first ? 2 : 3;
            return 2;
        };
        std::ranges::stable_sort(properties, {}, rank);
        bool gamma_changed = false;
        for (const auto& setting : properties) {
            const auto& key = setting.key;
            const bool gamma_dependency = key == "Gamma" || key == "GammaSelector";
            if (applied_ && !(gamma_dependency && gamma_changed) &&
                std::ranges::find(applied_->setup.profile.settings, setting) != applied_->setup.profile.settings.end()) continue;
            if (gamma_dependency) {
                const auto current = features_locked(key);
                const auto* enabled = value_of<bool>(current, "GammaEnable");
                const auto* selector = value_of<std::string>(current, "GammaSelector");
                if ((enabled && !*enabled) || (key == "Gamma" && selector && *selector != "User")) continue;
            }
            auto result = set_feature_locked(setting);
            if (std::holds_alternative<Diagnostic>(result)) return result;
            if (key == "GammaEnable" || key == "GammaSelector") gamma_changed = true;
        }
        if (!applied_ || applied_->setup.profile.controls != setup.profile.controls) {
            auto controls = apply_controls_locked(setup.profile.controls);
            if (const auto* d = std::get_if<Diagnostic>(&controls)) return *d;
        }
        applied_ = base;
        return std::monostate{};
    }

    Check set_trigger(CameraMode mode, const std::optional<std::string>& line,
        std::optional<double> delay, std::stop_token stop) override
    {
        const std::lock_guard lock(mutex_);
        if (!open_ || !MV_CC_IsDeviceConnected(handle_) || grabbing_ || exposure_ || gain_ ||
            locator_.role == CameraAccessRole::MulticastMonitor || !can_write(handle_, "TriggerMode")) {
            return error(ErrorCode::InputUnavailable, "请先连接有控制权的相机并停止采集。");
        }
        if (mode == CameraMode::Hardware) {
            const auto lines = supported_entries(handle_, "TriggerSource");
            if (!line || !line->starts_with("Line") || std::ranges::find(lines, *line) == lines.end() ||
                (line_outputs_.contains(*line) && line_outputs_.at(*line)))
                return error(ErrorCode::MissingCapability, "当前相机未报告此硬触发源。");
        } else {
            delay.reset();
        }
        auto result = configure_trigger(mode, line, delay, stop);
        if (std::holds_alternative<Diagnostic>(result)) return result;
        if (mode == CameraMode::Hardware) {
            if (!applied_) applied_.emplace();
            applied_->trigger_line = line;
            if (delay) {
                MVCC_FLOATVALUE actual{};
                const int rc = MV_CC_GetFloatValue(handle_, "TriggerDelay", &actual);
                if (rc != MV_OK) return sdk_error(ErrorCode::InvalidResource, "MV_CC_GetFloatValue(TriggerDelay)", rc);
                applied_->setup.trigger_delay_us = actual.fCurValue;
            }
        }
        return result;
    }

    Check start_stream(CameraMode mode) override{
        std::lock_guard lock(mutex_);if(!open_)return error(ErrorCode::InputUnavailable,"请先连接相机。");
        const auto selected=mode==CameraMode::Single ? CameraMode::Continuous : mode;
        if(grabbing_ && mode_==selected && controls_==CameraCaptureControls{})return std::monostate{};
        if(grabbing_){
            auto halted=halt_stream();if(std::holds_alternative<Diagnostic>(halted))return halted;
        }
        return start(selected,{});
    }
    bool acquiring() const override { return grabbing_.load(); }
    Check pulse_output() override {
        return error(ErrorCode::InputUnavailable, "请先指定相机输出线路。");
    }
    Check pulse_output(std::string_view line, std::stop_token stop) override {
        const auto generation = close_generation_.load();
        std::lock_guard lock(mutex_);
        auto result = controls_locked(line, {}, stop, generation, true);
        if (const auto* d = std::get_if<Diagnostic>(&result)) return *d;
        return std::monostate{};
    }
    Result<CameraControlState> device_controls(std::string_view line, std::optional<CameraControlChange> change,
        std::stop_token stop) override {
        const auto generation = close_generation_.load();
        std::lock_guard lock(mutex_);
        auto result = controls_locked(line, change, stop, generation);
        if (change && std::holds_alternative<CameraControlState>(result)) {
            if (!applied_) applied_.emplace();
            auto merged = merge_camera_control(applied_->setup.profile.controls, *change, std::get<CameraControlState>(result));
            if (const auto* d = std::get_if<Diagnostic>(&merged)) return *d;
            next_extension_.reset();
        }
        return result;
    }
    Check stop_stream() override
    {
        const std::lock_guard lock(mutex_);
        auto stopped = halt_stream();
        if (std::holds_alternative<Diagnostic>(stopped)) { return stopped; }
        return restore_controls();
    }
    Check stop_preview() override
    {
        auto stopped=stop_stream();
        if (std::holds_alternative<Diagnostic>(stopped)) { return stopped; }
        const std::lock_guard lock(mutex_);
        if (!open_) { return error(ErrorCode::InputUnavailable,"调试连接已关闭。"); }
        // Purge unread diagnostic frames before any production StartGrabbing or external trigger.
        const auto code=MV_CC_ClearImageBuffer(handle_);
        if (code!=MV_OK) { return sdk_error(ErrorCode::InvalidResource,"MV_CC_ClearImageBuffer",code); }
        return std::monostate{};
    }

    void close() noexcept override
    {
        close_generation_.fetch_add(1);
        std::lock_guard lock(mutex_);
        shutdown();
    }

    Check finish() override
    {
        close_generation_.fetch_add(1);
        std::lock_guard lock(mutex_);
        shutdown();
        if (close_failure_.first != MV_OK) {
            return sdk_error(ErrorCode::InvalidResource, close_failure_.second, close_failure_.first);
        }
        return std::monostate{};
    }

    Result<CameraFrame> capture(const CameraCaptureRequest& request, std::stop_token stop) override
    {
        const auto generation = close_generation_.load();
        std::unique_lock capture_lock(acquisition_, std::try_to_lock);
        if (!capture_lock) { return error(ErrorCode::InputUnavailable, "An MVS capture already owns this camera."); }
        // Brief status queries share mutex_ and must never reject an acquisition.
        const std::lock_guard lock(mutex_);
        if (close_failure_.first != MV_OK) {
            return sdk_error(ErrorCode::InvalidResource, close_failure_.second, close_failure_.first);
        }
        if (request.timeout <= 0ms || request.timeout > std::chrono::milliseconds(std::numeric_limits<int>::max())) {
            return error(ErrorCode::ConstraintViolation, "A positive bounded MVS acquisition timeout is required.");
        }
        const auto deadline = Clock::now() + request.timeout;
        const auto cancelled = [&] { return stop.stop_requested() || generation != close_generation_.load(); };
        if (cancelled()) { return error(ErrorCode::SourceCancelled, "MVS acquisition cancelled."); }
        if (grabbing_ && (mode_ != request.mode || controls_ != request.controls)) {
            if (auto halted = halt_stream(); const auto* issue = std::get_if<Diagnostic>(&halted)) { return *issue; }
        }
        if (!grabbing_) {
            if (auto opened = ensure_open(); const auto* issue = std::get_if<Diagnostic>(&opened)) { return *issue; }
        }
        if (request.strobe_channels && current_strobe_count(handle_) != request.strobe_channels) {
            return error(ErrorCode::MissingCapability, "未确认当前线扫相机逐行频闪映射、格式及路数，已停止本次采集。");
        }
        if (!grabbing_) {
            auto started = start(request.mode, request.controls);
            if (auto* failure = std::get_if<Diagnostic>(&started)) { return *failure; }
        } else if (request.first_stream_wait && request.mode == CameraMode::Hardware) {
            // The manual receiver may have been running while all bound
            // workflows were disabled. Never flush between ordinary waits.
            const auto cleared = MV_CC_ClearImageBuffer(handle_);
            if (cleared != MV_OK) return sdk_error(ErrorCode::InvalidResource, "MV_CC_ClearImageBuffer", cleared);
        }
        auto frame = receive(request, deadline, cancelled);
        if (auto* captured = std::get_if<CameraFrame>(&frame); captured && network_counters_) {
            // SDK network counters cover the current StartGrabbing/StopGrabbing interval.
            MV_MATCH_INFO_NET_DETECT counters{};
            MV_ALL_MATCH_INFO info{MV_MATCH_TYPE_NET_DETECT, &counters, sizeof(counters)};
            if (MV_CC_GetAllMatchInfo(handle_, &info) == MV_OK) {
                captured->received_in_stream = counters.nNetRecvFrameCount;
                captured->lost_frames = counters.nLostFrameCount;
                if (counters.nLostPacketCount >= 0) { captured->lost_packets = static_cast<std::uint64_t>(counters.nLostPacketCount); }
            }
        }
        if (auto* captured=std::get_if<CameraFrame>(&frame)) {
            ++received_in_stream_;
            if (!captured->received_in_stream) captured->received_in_stream = received_in_stream_;
            if (rate_feature_ && Clock::now()>=next_rate_read_) {
                MVCC_FLOATVALUE actual{};
                actual_rate_.reset();
                if (MV_CC_GetFloatValue(handle_,rate_feature_,&actual)==MV_OK) actual_rate_=actual.fCurValue;
                next_rate_read_=Clock::now()+std::chrono::seconds(1);
            }
            captured->actual_fps=actual_rate_;
        }
        if (cancelled()) { frame = error(ErrorCode::SourceCancelled, "MVS acquisition cancelled."); }
        const auto* issue=std::get_if<Diagnostic>(&frame);
        const bool waiting_hardware=issue && issue->code==ErrorCode::SourceTimedOut && request.mode==CameraMode::Hardware;
        if ((issue && !waiting_hardware) || request.mode==CameraMode::Single) {
            auto halted = halt_stream();
            if (const auto* stop_issue = std::get_if<Diagnostic>(&halted)) {
                if (auto* primary = std::get_if<Diagnostic>(&frame)) primary->related.push_back(*stop_issue);
                else return *stop_issue;
            }
        }
        return frame;
    }

private:
    // A public XML node must belong to the exact context we selected.
    // A node shared with another selector cannot be addressed unambiguously.
    bool control_context(const char* key, bool line) const
    {
        const auto found = catalog_->entries.find(key);
        if (found == catalog_->entries.end() || found->second.category.empty()) return false;
        const auto& selectors = found->second.selectors;
        return line ? selectors.size() == 1 && selectors.contains("LineSelector") : selectors.empty();
    }
    std::optional<CameraFeature> control_node(const char* key, bool line, bool allow_write) const
    {
        if (!control_context(key, line)) return {};
        auto value = read_node(handle_, key, *catalog_, true);
        if (!value || !value->readable) return {};
        value->writable &= allow_write;
        return value;
    }
    std::optional<CameraFeature> control_enum(const char* key, bool line, bool allow_write,
        std::initializer_list<std::string_view> choices) const
    {
        auto value = control_node(key, line, allow_write);
        if (!value || !std::holds_alternative<std::string>(value->current)) return {};
        MV_XML_InterfaceType type{};
        if (MV_XML_GetNodeInterfaceType(handle_, key, &type) != MV_OK || type != IFT_IEnumeration) return {};
        mvs_detail::control_choices(*value, choices);
        return value;
    }
    static bool option(const std::optional<CameraFeature>& field, std::string_view value)
    {
        const auto* symbol = field ? std::get_if<std::string>(&field->current) : nullptr;
        return symbol && mvs_detail::same_symbol(*symbol, value);
    }
    void read_light_locked(CameraControlState& state, bool writable) const
    {
        // StrobeLine* and MultiLightControl address different hardware.
        // This panel has no selector for a multi-light controller.
        if (catalog_->entries.contains("LightSelector") || catalog_->entries.contains("LightSourceSelector"))
            writable = false;
        state.light_enabled = control_node("LightEnable", false, writable);
        if (state.light_enabled && !std::holds_alternative<bool>(state.light_enabled->current)) state.light_enabled.reset();
        const bool on = writable && state.light_enabled && std::get<bool>(state.light_enabled->current);
        state.light_mode = control_enum("LightMode", false, on, {"Strobe", "Constant"});
        const bool strobe = option(state.light_mode, "Strobe");
        const auto time = [&](const char* name, bool applicable) -> std::optional<CameraFeature> {
            auto value = control_node(name, false, on && applicable);
            if (!value || !mvs_detail::microsecond_field(*value)) return {};
            return value;
        };
        state.delay_us = time("LightDelay", strobe);
        state.duration_us = time("LightDuration", strobe || option(state.light_mode, "Constant"));
        state.advance_us = time("LightAdvance", strobe || option(state.light_mode, "Constant"));
    }
    void read_line_locked(CameraControlState& state, bool writable)
    {
        state.mode = control_enum("LineMode", true, writable && !grabbing_, {"Input", "Strobe"});
        const bool input = option(state.mode, "Input");
        const bool output = option(state.mode, "Strobe") || option(state.mode, "Output");
        if (!input) state.source = control_enum("LineSource", true, writable, {"Off", "SoftwareTrigger"});
        const bool verified = output || (!state.mode && state.source.has_value());
        line_outputs_[state.line] = verified;
        if (!verified) {
            if (state.source) state.source->writable = false;
            return;
        }
        const bool software = option(state.source, "SoftwareTrigger");
        state.inverted = control_node("LineInverter", true, writable && software);
        if (state.inverted && !std::holds_alternative<bool>(state.inverted->current)) state.inverted.reset();
        // Active level is independent of inversion. Only an explicit idle
        // level and a matching physical status can establish this mapping.
        auto idle = control_enum("LineIdleLevel", true, writable, {"Low", "High"});
        auto actual = control_node("LineStatus", true, false);
        const auto* high = actual ? std::get_if<bool>(&actual->current) : nullptr;
        if (high && (option(idle, "Low") || option(idle, "High")) && *high == option(idle, "High")) {
            idle->current = !*high;
            idle->choices.clear();
            state.active_high = std::move(idle);
        }
        MV_XML_InterfaceType type{};
        state.can_pulse = writable && software && control_context("LineTriggerSoftware", true) &&
            MV_XML_GetNodeInterfaceType(handle_, "LineTriggerSoftware", &type) == MV_OK && type == IFT_ICommand &&
            can_write(handle_, "LineTriggerSoftware", true);
    }
    Check write_control_locked(const CameraControlState& state, const CameraControlChange& change,
        std::stop_token stop, std::uint64_t generation)
    {
        const auto* field = camera_control_field(state, change.field);
        if (!field || !field->writable || field->current.index() != change.value.index())
            return error(ErrorCode::InputUnavailable, "相机未提供当前线路或光源参数的写权限。");
        auto value = change.value;
        if ((change.field == CameraControlField::Mode && std::get<std::string>(value) == "Strobe") ||
            (change.field == CameraControlField::Source && std::get<std::string>(value) == "SoftwareTrigger")) {
            const auto trigger = selected_entry(handle_, "TriggerMode");
            const auto source = selected_entry(handle_, "TriggerSource");
            if (trigger == "On" && (source.empty() || source == state.line))
                return error(ErrorCode::ConstraintViolation, state.line + " 正用于外部触发，不能切换为输出。");
        }
        if (change.field == CameraControlField::ActiveHigh) value = std::string(std::get<bool>(value) ? "Low" : "High");
        if (auto* text = std::get_if<std::string>(&value)) {
            if (change.field != CameraControlField::ActiveHigh &&
                std::ranges::find(field->choices, *text) == field->choices.end())
                return error(ErrorCode::ConstraintViolation, field->key + " 不支持该选项。");
            const auto entries = supported_entries(handle_, field->key.c_str());
            const auto entry = std::ranges::find_if(entries, [&](const auto& raw) {
                return mvs_detail::same_symbol(raw, *text);
            });
            if (entry == entries.end()) return error(ErrorCode::MissingCapability, field->key + " 的可用选项已变更。");
            *text = *entry;
        } else if (const auto* number = std::get_if<double>(&value)) {
            const auto native = control_node(field->key.c_str(), false, true);
            const auto converted = native ? mvs_detail::native_time(*native, *number) : std::nullopt;
            if (!converted || *number < 0.)
                return error(ErrorCode::ConstraintViolation, field->key + " 的时间值超出设备范围或不符合步长。");
            value = *converted;
        }
        if (change.field <= CameraControlField::ActiveHigh && selected_entry(handle_, "LineSelector") != state.line)
            return error(ErrorCode::ResultIdentityMismatch, "写入前相机线路已改变。");
        if (stop.stop_requested() || generation != close_generation_.load())
            return error(ErrorCode::SourceCancelled, "相机设备控制已取消。");
        return write_node(handle_, {field->key, value});
    }
    Result<CameraControlState> controls_locked(std::string_view line, const std::optional<CameraControlChange>& change,
        std::stop_token stop, std::uint64_t generation, bool pulse = false, bool replay = false)
    {
        const auto cancelled = [&] { return stop.stop_requested() || generation != close_generation_.load(); };
        const auto aborted = [] { return error(ErrorCode::SourceCancelled, "相机设备控制已取消。"); };
        if (cancelled()) return aborted();
        if (!open_ || !MV_CC_IsDeviceConnected(handle_)) return error(ErrorCode::InputUnavailable, "相机已断开。");
        const bool writable = locator_.role != CameraAccessRole::MulticastMonitor && !exposure_ && !gain_;
        if (!writable && (change || pulse)) return error(ErrorCode::InputUnavailable, "当前相机访问角色或采集状态不允许写入。");
        const bool light = change && change->field >= CameraControlField::LightEnabled;
        if ((pulse || (change && !light)) && line.empty())
            return error(ErrorCode::InvalidResource, "未选择目标 IO 线路。");
        load_catalog_locked();
        CameraControlState state;
        state.lines = supported_entries(handle_, "LineSelector");
        state.line = std::string(line);
        LineSelection selector(handle_, writable && !grabbing_);
        const auto transaction = [&]() -> Result<CameraControlState> {
            if (state.line.empty() && !change) {
                // Only a full inventory request probes other lines. Periodic
                // readback of one selected line never sweeps all selectors.
                for (const auto& target : state.lines) {
                    if (cancelled()) return aborted();
                    if (!selector.reachable(target)) continue;
                    auto selected = selector.select(target);
                    if (auto* d = std::get_if<Diagnostic>(&selected)) return *d;
                    CameraControlState probe;
                    probe.line = target;
                    read_line_locked(probe, false);
                }
            } else if (!light && !state.line.empty()) {
                if (std::ranges::find(state.lines, state.line) == state.lines.end())
                    return error(ErrorCode::MissingCapability, "设备未报告 IO 线路 " + state.line);
                auto selected = selector.select(state.line);
                if (auto* d = std::get_if<Diagnostic>(&selected)) return *d;
                read_line_locked(state, writable);
            }
            if (!pulse) read_light_locked(state, writable);
            if (cancelled()) return aborted();
            if (pulse) {
                if (!state.can_pulse || selected_entry(handle_, "LineSelector") != state.line ||
                    !mvs_detail::same_symbol(selected_entry(handle_, "LineSource"), "SoftwareTrigger") ||
                    !can_write(handle_, "LineTriggerSoftware", true))
                    return error(ErrorCode::InputUnavailable, "目标线路未启用软件输出或不允许电平触发。");
                if (cancelled()) return aborted();
                const int code = MV_CC_SetCommandValue(handle_, "LineTriggerSoftware");
                if (code != MV_OK) {
                    auto failure = sdk_error(ErrorCode::InvalidResource, "LineTriggerSoftware", code);
                    failure.message = state.line + " 电平触发结果未知，未重试。";
                    return failure;
                }
            } else if (change) {
                const auto* existing = camera_control_field(state, change->field);
                if (!(replay && existing && existing->current == change->value)) {
                    auto result = write_control_locked(state, *change, stop, generation);
                    if (auto* d = std::get_if<Diagnostic>(&result)) return *d;
                    if (cancelled()) return aborted();
                    if (!light && selected_entry(handle_, "LineSelector") != state.line)
                        return error(ErrorCode::ResultIdentityMismatch, "写入后 IO 选择器已改变，无法确认线路。");
                    CameraControlState actual;
                    actual.line = state.line;
                    if (!light) read_line_locked(actual, writable);
                    read_light_locked(actual, writable);
                    const auto* observed = camera_control_field(actual, change->field);
                    if (!observed || (observed->current != change->value &&
                        (!std::holds_alternative<double>(change->value) || !existing || observed->current == existing->current)))
                        return error(ErrorCode::ResultIdentityMismatch, "设备控制回读值与请求不符。");
                    if ((change->field == CameraControlField::Inverted && state.active_high &&
                            (!actual.active_high || state.active_high->current != actual.active_high->current)) ||
                        (change->field == CameraControlField::ActiveHigh && state.inverted &&
                            (!actual.inverted || state.inverted->current != actual.inverted->current)))
                        return error(ErrorCode::ResultIdentityMismatch, "设备无法独立保持当前反相设置和空闲电平。");
                    actual.lines = std::move(state.lines);
                    state = std::move(actual);
                }
            }
            for (const auto& item : state.lines) {
                if (line_outputs_.contains(item) && line_outputs_.at(item)) state.outputs.push_back(item);
            }
            return std::move(state);
        };
        auto result = transaction();
        const auto restored = selector.restore();
        if (const auto* d = std::get_if<Diagnostic>(&restored)) {
            if (auto* primary = std::get_if<Diagnostic>(&result)) primary->related.push_back(*d);
            else {
                auto recovery = *d;
                if (pulse) recovery.message = "电平触发命令已发出，恢复线路选择器失败。" + recovery.message;
                return recovery;
            }
        }
        return result;
    }

    Check apply_controls_locked(const CameraDeviceControls& controls)
    {
        const auto generation = close_generation_.load();
        using enum CameraControlField;
        const auto apply = [&](std::string_view line, CameraControlField field, CameraFeatureValue value) -> Check {
            auto readback = controls_locked(line, CameraControlChange{field, std::move(value)}, {}, generation, false, true);
            if (const auto* d = std::get_if<Diagnostic>(&readback)) return *d;
            return std::monostate{};
        };
        for (const auto& line : controls.lines) {
            if (line.mode) {
                auto mode = apply(line.id, Mode, std::string(*line.mode == CameraLineMode::Input ? "Input" : "Strobe"));
                if (const auto* d = std::get_if<Diagnostic>(&mode)) return *d;
                if (*line.mode == CameraLineMode::Input) continue;
            }
            if (line.source) {
                auto source = apply(line.id, Source, std::string(*line.source == CameraOutputSource::Off ? "Off" : "SoftwareTrigger"));
                if (const auto* d = std::get_if<Diagnostic>(&source)) return *d;
                if (*line.source == CameraOutputSource::Off) continue;
            }
            if (line.inverted) {
                auto inverted = apply(line.id, Inverted, *line.inverted);
                if (const auto* d = std::get_if<Diagnostic>(&inverted)) return *d;
            }
        }
        if (controls.active_high) {
            if (!controls.active_line) return error(ErrorCode::InvalidResource, "有效电平缺少已确认的 IO 线路。");
            auto level = apply(*controls.active_line, ActiveHigh, *controls.active_high);
            if (const auto* d = std::get_if<Diagnostic>(&level)) return *d;
        }
        const auto& light = controls.light;
        if (light.enabled) {
            auto enabled = apply({}, LightEnabled, *light.enabled);
            if (std::holds_alternative<Diagnostic>(enabled) || !*light.enabled) return enabled;
        }
        if (light.mode) {
            auto mode = apply({}, LightMode, std::string(*light.mode == CameraLightMode::Strobe ? "Strobe" : "Constant"));
            if (const auto* d = std::get_if<Diagnostic>(&mode)) return *d;
        }
        for (const auto& [field, value] : {std::pair{Delay, light.delay_us}, std::pair{Duration, light.duration_us},
                                           std::pair{Advance, light.advance_us}}) {
            if (!value || (field == Delay && light.mode == CameraLightMode::Constant)) continue;
            auto time = apply({}, field, *value);
            if (const auto* d = std::get_if<Diagnostic>(&time)) return *d;
        }
        return std::monostate{};
    }
    void load_catalog_locked() const
    {
        if (!catalog_) {
            catalog_ = feature_catalog(handle_);
            for (const auto& [key, meta] : catalog_->entries) {
                if (!meta.category.empty() && key != "BayerQuality" && key != "AcquisitionResultingFrameRate" &&
                    key != "AcquisitionResultingLineRate" && std::ranges::find(common_keys, key) == common_keys.end())
                    catalog_->extensions.emplace_back(key, std::nullopt);
            }
        }
    }
    // A write needs only its own node and the dependencies used by the same
    // validator as the full directory. Do not scan unrelated registers here.
    CameraCapabilities features_locked(const std::string& target = {}) const
    {
        load_catalog_locked();
        CameraCapabilities caps;
        caps.role = locator_.role;
        const bool control = caps.role != CameraAccessRole::MulticastMonitor && !exposure_ && !gain_;
        std::set<std::string> keys;
        if (target.empty()) {
            keys.insert(common_keys.begin(), common_keys.end());
        } else {
            const auto it = catalog_->entries.find(target);
            if (target != "BayerQuality" && std::ranges::find(common_keys, target) == common_keys.end() &&
                (it == catalog_->entries.end() || it->second.category.empty())) return caps;
            keys.insert(target);
            if (target == "BayerQuality") keys.insert("PixelFormat");
            if (target == "ExposureTime" || target == "ExposureAuto") keys.insert({"ExposureTime", "ExposureAuto"});
            if (target == "Gain" || target == "GainAuto") keys.insert({"Gain", "GainAuto"});
            if (target == "AutoGainLowerLimit" || target == "AutoGainUpperLimit")
                keys.insert({"GainAuto", "AutoGainLowerLimit", "AutoGainUpperLimit"});
            if (target == "Gamma" || target == "GammaSelector") keys.insert({"GammaSelector", "GammaEnable"});
            if (const auto* enable = rate_enable(target)) keys.insert(enable);
        }
        auto& extensions = catalog_->extensions;
        caps.features.reserve(keys.size() + 1 + (target.empty() ? extensions.size() : 0));
        for (const auto& key : keys) {
            if (key == "BayerQuality" || key == "AcquisitionResultingFrameRate" || key == "AcquisitionResultingLineRate") continue;
            auto field = read_node(handle_, key.c_str(), *catalog_);
            if (!field && (key == "ResultingFrameRate" || key == "ResultingLineRate")) {
                field = read_node(handle_, ("Acquisition" + key).c_str(), *catalog_);
                if (field) {
                    field->key = key;
                    field->writable = false;
                }
            }
            if (field) caps.features.push_back(std::move(*field));
        }
        if (target.empty() && !extensions.empty()) {
            // Periodic UI polls read the common fields and a bounded slice of
            // vendor nodes. A connection, write (including partial failure),
            // stream or user-set change invalidates the whole slice. A write
            // always reads the target directly above, never from this cache.
            const auto generation = close_generation_.load();
            const auto count = next_extension_ ? std::min<std::size_t>(8, extensions.size()) : extensions.size();
            auto next = next_extension_.value_or(0);
            for (std::size_t i = 0; i < count; ++i) {
                if (close_generation_.load() != generation) return {};
                auto& [key, value] = extensions[next];
                value = read_node(handle_, key.c_str(), *catalog_);
                next = (next + 1) % extensions.size();
            }
            next_extension_ = next;
            for (const auto& [key, value] : extensions) if (value) caps.features.push_back(*value);
        }

        // A dependency that exists but cannot be read is not equivalent to a
        // camera that has no such selector/enable.
        const auto absent = [&](const char* key) {
            MV_XML_AccessMode access{};
            if (MV_XML_GetNodeAccessMode(handle_, key, &access) == MV_OK) return access == AM_NI;
            return !catalog_->entries.contains(key);
        };
        const auto allows = [&](const char* key, const CameraFeatureValue& expected) {
            const auto* f = feature(caps, key);
            return f ? f->current == expected : absent(key);
        };
        for (auto& f : caps.features) {
            const auto& key = f.key;
            if (!control || !f.readable || (grabbing_ && (key == "Width" || key == "Height" || key == "PixelFormat"))) {
                f.writable = false;
                continue;
            }
            if (key == "ExposureTime") f.writable &= allows("ExposureAuto", std::string("Off"));
            if (key == "Gain") f.writable &= allows("GainAuto", std::string("Off"));
            if (key == "AutoGainLowerLimit" || key == "AutoGainUpperLimit") {
                const auto* mode = value_of<std::string>(caps, "GainAuto");
                f.writable &= mode && *mode == "Continuous" && value_of<double>(caps, "AutoGainLowerLimit") &&
                    value_of<double>(caps, "AutoGainUpperLimit");
            }
            if (key == "Gamma" || key == "GammaSelector") f.writable &= allows("GammaEnable", true);
            if (key == "Gamma") f.writable &= allows("GammaSelector", std::string("User"));
            if (const char* gate = rate_enable(key)) {
                const auto* enabled = value_of<bool>(caps, gate);
                if (enabled && !*enabled) {
                    // Some cameras report the rate node RO until this gate is
                    // enabled. Recheck its true permissions and range afterwards.
                    f.writable = can_write(handle_, gate) && f.minimum && f.maximum && std::holds_alternative<double>(f.current);
                } else if (!enabled && !absent(gate)) f.writable = false;
            }
        }

        const auto* format = value_of<std::string>(caps, "PixelFormat");
        if (format && (*format == "BayerRG8" || *format == "BayerGR8" || *format == "BayerGB8" || *format == "BayerBG8")) {
            const auto quality = applied_ ? applied_->setup.profile.bayer : BayerQuality::Balance;
            CameraFeature bayer{"BayerQuality", "Bayer 插值算法", {}, std::string{}, control, {}, {},
                {"Quick", "Balance", "Optimal", "OptimalPlus"}};
            bayer.category = "图像转换";
            bayer.current = bayer.choices.at(static_cast<std::size_t>(quality));
            caps.features.push_back(std::move(bayer));
        }
        return caps;
    }

    CameraCapabilities capabilities_locked() const
    {
        auto caps = features_locked();
        if (const auto count = current_strobe_count(handle_)) caps.strobe_counts.push_back(*count);
        const auto control = [&](const char* key, CameraControlCapability& out, const char* automatic = nullptr) {
            if (const auto* node = feature(caps, key)) {
                out.unit = node->unit;
                if (node->writable) { out.minimum = node->minimum; out.maximum = node->maximum; }
            }
            if (!automatic) return;
            if (const auto* modes = feature(caps, automatic); modes && modes->writable) {
                out.once = std::ranges::find(modes->choices, "Once") != modes->choices.end();
                out.continuous = std::ranges::find(modes->choices, "Continuous") != modes->choices.end();
            }
        };
        control("ExposureTime", caps.exposure, "ExposureAuto");
        control("Gain", caps.gain, "GainAuto");
        control("AcquisitionFrameRate", caps.frame_rate);
        const auto selector = selected_entry(handle_, "TriggerSelector");
        const auto selected = selected_entry(handle_, "TriggerMode");
        const auto source = selected_entry(handle_, "TriggerSource");
        const bool frame = selector.empty() || selector == "FrameStart";
        if (frame && selected == "Off") caps.trigger_mode = CameraMode::Continuous;
        if (frame && selected == "On" && !source.empty()) {
            caps.trigger_source = source;
            if (source == "Software") caps.trigger_mode = CameraMode::Software;
            else if (source.starts_with("Line")) caps.trigger_mode = CameraMode::Hardware;
        }
        caps.trigger_writable = !grabbing_ && !exposure_ && !gain_ && locator_.role != CameraAccessRole::MulticastMonitor &&
            (frame || can_write(handle_, "TriggerSelector")) && can_write(handle_, "TriggerMode");
        MVCC_FLOATVALUE delay{};
        if (frame && MV_CC_GetFloatValue(handle_, "TriggerDelay", &delay) == MV_OK) {
            caps.trigger_delay_us = delay.fCurValue;
            if (caps.trigger_writable && can_write(handle_, "TriggerDelay")) {
                caps.trigger_delay.minimum = delay.fMin;
                caps.trigger_delay.maximum = delay.fMax;
                caps.trigger_delay.unit = "us";
            }
        }
        for (auto [key, axis] : {std::pair{"Width", &caps.width}, std::pair{"Height", &caps.height}}) {
            const auto* f = feature(caps, key);
            if (f && f->writable && f->integral && f->minimum && f->maximum && *f->minimum >= 0 &&
                *f->maximum <= INT_MAX && f->increment <= INT_MAX)
                *axis = CameraAxis{int(*f->minimum), int(*f->maximum), std::max(1, int(f->increment))};
        }
        if (const auto* format = feature(caps, "PixelFormat")) caps.pixel_formats = format->choices;

        const auto acquisition = supported_entries(handle_, "AcquisitionMode");
        const auto trigger = supported_entries(handle_, "TriggerMode");
        MVCC_ENUMVALUE_EX format{};
        caps.independent_preview = std::ranges::find(acquisition, "Continuous") != acquisition.end() &&
            std::ranges::find(trigger, "Off") != trigger.end() &&
            MV_CC_GetEnumValueEx(handle_, "PixelFormat", &format) == MV_OK && pixel_name(format.nCurValue);
        caps.multicast = multicast_ready_;
        if (locator_.role != CameraAccessRole::MulticastMonitor) {
            if (selected == "Off" || can_write(handle_, "TriggerSource")) {
                caps.trigger_lines = supported_entries(handle_, "TriggerSource");
                caps.trigger_software = std::ranges::find(caps.trigger_lines, "Software") != caps.trigger_lines.end();
                std::erase_if(caps.trigger_lines, [this](const auto& line) {
                    return !line.starts_with("Line") || (line_outputs_.contains(line) && line_outputs_.at(line));
                });
            }
            if (!grabbing_ && !exposure_ && !gain_ && can_select_user_set(handle_)) {
                caps.user_set_load = can_write(handle_, "UserSetLoad", true);
                caps.user_set_save = can_write(handle_, "UserSetSave", true);
            }
            // Output availability is specific to a verified selector and
            // source. Only CameraControlState::can_pulse advertises it.
        }
        return caps;
    }

    Check set_feature_locked(const CameraFeatureSetting& change, std::stop_token stop = {})
    {
        const auto& key = change.key;
        if (key.empty()) return error(ErrorCode::ConstraintViolation, "属性名不能为空。");
        auto before = features_locked(key);
        auto checked = validate_camera_feature(before, change);
        if (const auto* d = std::get_if<Diagnostic>(&checked)) return *d;
        if (stop.stop_requested()) return error(ErrorCode::SourceCancelled, "参数写入已取消。");
        if (key == "BayerQuality") return std::monostate{};
        if (const auto* gate = rate_enable(key)) {
            if (const auto* enabled = value_of<bool>(before, gate); enabled && !*enabled) {
                auto result = write_node(handle_, {gate, true});
                if (const auto* d = std::get_if<Diagnostic>(&result)) return *d;
                before = features_locked(key);
                enabled = value_of<bool>(before, gate);
                if (!enabled || !*enabled) return error(ErrorCode::InputUnavailable, key + " 使能未生效。");
                checked = validate_camera_feature(before, change);
                if (const auto* d = std::get_if<Diagnostic>(&checked)) return *d;
            }
        }
        if (stop.stop_requested()) return error(ErrorCode::SourceCancelled, "参数写入已取消。");
        const auto* current = feature(before, key);
        if (current && current->current == change.value) return std::monostate{};
        return write_node(handle_, change);
    }

    Check ensure_open()
    {
        if (open_) { return std::monostate{}; }
        try {
            auto opened = open_device();
            if (std::holds_alternative<Diagnostic>(opened)) { shutdown(); }
            else { open_ = true; }
            return opened;
        } catch (...) {
            shutdown();
            throw;
        }
    }

    Check read_identity(CameraClaim& claim)
    {
        if (locator_.method == CameraConnectionMethod::Ip) {
            MV_CC_DEVICE_INFO actual{};
            const int status = MV_CC_GetDeviceInfo(handle_, &actual);
            if (status != MV_OK) { return sdk_error(ErrorCode::InvalidResource, "MV_CC_GetDeviceInfo", status); }
            const auto& network = actual.SpecialInfo.stGigEInfo;
            if (actual.nTLayerType != MV_GIGE_DEVICE || ip_text(network.nNetExport) != claim.local_ip ||
                ip_text(network.nCurrentIp) != claim.camera_ip) {
                return error(ErrorCode::ResourceVersionMismatch, "打开后读取到的本机网卡或相机 IP 与指定地址不符。");
            }
        }
        // GetDeviceInfo does not support GenTL. Read the remote device nodes on the opened handle.
        CameraIdentity actual;
        for (auto [feature, target] : {std::pair{"DeviceSerialNumber", &actual.serial},
                                       std::pair{"DeviceModelName", &actual.model}}) {
            MVCC_STRINGVALUE value{};
            const int status = MV_CC_GetStringValue(handle_, feature, &value);
            if (status != MV_OK) {
                return sdk_error(ErrorCode::MissingCapability, std::string("MV_CC_GetStringValue(") + feature + ")", status);
            }
            *target = field(value.chCurValue);
            if (target->find_first_not_of(" \t\r\n") == std::string::npos || !is_valid_utf8(*target)) {
                return error(ErrorCode::InvalidResource, std::string("无法读取有效的相机身份字段 ") + feature + "。");
            }
        }
        if (!claim.serial.empty() && claim.serial != actual.serial) {
            return error(ErrorCode::ResourceVersionMismatch, "物理相机序列号与保存或枚举的设备不符。");
        }
        claim.serial = actual.serial;
        if (!runtime_->claims.reserve(this, claim)) { return occupied(); }
        identity_ = std::move(actual);
        return std::monostate{};
    }

    static Diagnostic occupied()
    { return error(ErrorCode::InputUnavailable, "此物理相机已被其他连接占用。"); }

    Check open_device()
    {
        CameraClaim claim{};
        claim.serial = serial_;
        if (locator_.method == CameraConnectionMethod::Ip) {
            const auto local = *camera_ip_number(locator_.local_ip);
            const auto remote = *camera_ip_number(locator_.camera_ip);
            auto checked = check_local_address(local, remote);
            if (auto* failure = std::get_if<Diagnostic>(&checked)) { return *failure; }
            claim.local_ip = ip_text(local);
            claim.camera_ip = ip_text(remote);
        } else if (locator_.method == CameraConnectionMethod::GenTL) {
            claim.producer = locator_.cti_path;
            claim.interface_id = locator_.interface_id;
            claim.device_id = locator_.device_id;
        }
        auto acquired = runtime();
        if (const auto* failure = std::get_if<Diagnostic>(&acquired)) { return *failure; }
        runtime_ = std::get<std::shared_ptr<Runtime>>(std::move(acquired));
        if (!runtime_->claims.reserve(this, claim)) { return occupied(); }
        const unsigned access = locator_.role == CameraAccessRole::Exclusive ? MV_ACCESS_Exclusive :
            locator_.role == CameraAccessRole::MulticastControl ? MV_ACCESS_Control : MV_ACCESS_Monitor;
        int code;
        if(locator_.method==CameraConnectionMethod::GenTL){
            std::vector<std::string> interfaces;
            auto listed=gentl_devices(*runtime_,locator_.cti_path,interfaces);
            if(auto* e=std::get_if<Diagnostic>(&listed))return *e;
            auto& devices=std::get<std::vector<MV_GENTL_DEV_INFO>>(listed);
            const MV_GENTL_DEV_INFO* match{};
            for (const auto& device : devices) {
                if (field(device.chInterfaceID) != claim.interface_id || field(device.chDeviceID) != claim.device_id) { continue; }
                if (match) { return error(ErrorCode::InvalidResource, "CTI 枚举到重复的接口与设备标识。"); }
                match = &device;
            }
            if (!match) { return error(ErrorCode::ResourceNotFound,"CTI 未枚举到已保存的接口和设备。"); }
            const auto reported = field(match->chSerialNumber);
            if (!reported.empty()) {
                if (!claim.serial.empty() && claim.serial != reported) {
                    return error(ErrorCode::ResourceVersionMismatch, "CTI 枚举的相机序列号与保存的设备不符。");
                }
                claim.serial = reported;
                if (!runtime_->claims.reserve(this, claim)) { return occupied(); }
            }
            code=MV_CC_CreateHandleByGenTL(&handle_,match);
            if (code != MV_OK) { return sdk_error(ErrorCode::InvalidResource, "MV_CC_CreateHandleByGenTL", code); }
            network_counters_=false;
        }else{
            MV_CC_DEVICE_INFO selected{};
            if(locator_.method==CameraConnectionMethod::Ip){
                auto local=camera_ip_number(locator_.local_ip),remote=camera_ip_number(locator_.camera_ip);
                if(!local||!remote)return error(ErrorCode::InvalidResource,"相机 IPv4 定位无效。");
                selected.nTLayerType=MV_GIGE_DEVICE;
                selected.SpecialInfo.stGigEInfo.nCurrentIp=*remote;selected.SpecialInfo.stGigEInfo.nNetExport=*local;
            }else{
                auto chosen=select(*runtime_,serial_);
                if(auto e=std::get_if<Diagnostic>(&chosen))return *e;
                selected=std::get<MV_CC_DEVICE_INFO>(chosen);
                const auto item = describe(selected);
                claim.local_ip = item->local_ip;
                claim.camera_ip = item->camera_ip;
                if (!runtime_->claims.reserve(this, claim)) { return occupied(); }
                if (!MV_CC_IsDeviceAccessible(&selected, access)) {
                    return error(ErrorCode::InputUnavailable, "相机已占用或当前访问角色不可用。");
                }
            }
            network_counters_=selected.nTLayerType==MV_GIGE_DEVICE || selected.nTLayerType==MV_GENTL_GIGE_DEVICE;
            code=MV_CC_CreateHandle(&handle_,&selected);
            if (code != MV_OK) { return sdk_error(ErrorCode::InvalidResource, "MV_CC_CreateHandle", code); }
        }
        code = MV_CC_OpenDevice(handle_, access, 0);
        if (code != MV_OK) { return sdk_error(ErrorCode::InvalidResource, "MV_CC_OpenDevice", code); }
        sdk_open_ = true;
        auto verified = read_identity(claim);
        if (auto* failure = std::get_if<Diagnostic>(&verified)) { return *failure; }
        if(locator_.role!=CameraAccessRole::Exclusive){
            if(!network_counters_)return error(ErrorCode::MissingCapability,"此设备未报告原生 GigE 组播能力。");
            auto group=camera_ip_number(locator_.multicast_ip);
            if(!group)return error(ErrorCode::InvalidResource,"组播地址无效。");
            MV_TRANSMISSION_TYPE transmission{};transmission.enTransmissionType=MV_GIGE_TRANSTYPE_MULTICAST;
            transmission.nDestIp=*group;transmission.nDestPort=static_cast<unsigned short>(locator_.multicast_port);
            code=MV_GIGE_SetTransmissionType(handle_,&transmission);
            if(code!=MV_OK)return sdk_error(ErrorCode::MissingCapability,"MV_GIGE_SetTransmissionType",code);
            multicast_ready_ = true;
        } else if (network_counters_) {
            // SDK status describes the current destination, not general support.
            // For unicast, require a writable stream destination whose advertised
            // range includes multicast, without changing the device's destination.
            MV_CC_DEVICE_INFO device{};
            bool active{};
            MVCC_INTVALUE_EX destination{};
            if (MV_CC_GetDeviceInfo(handle_, &device) == MV_OK && device.nTLayerType == MV_GIGE_DEVICE &&
                MV_GIGE_GetMulticastStatus(&device, &active) == MV_OK) {
                multicast_ready_ = active || (can_write(handle_, "GevSCDA") &&
                    MV_CC_GetIntValueEx(handle_, "GevSCDA", &destination) == MV_OK &&
                    destination.nMin <= 0xef000001LL && destination.nMax >= 0xef000001LL);
            }
        }
        MVCC_FLOATVALUE current_rate{};
        for (const char* feature:{"ResultingFrameRate","AcquisitionResultingFrameRate"}) {
            if (MV_CC_GetFloatValue(handle_,feature,&current_rate)==MV_OK) { rate_feature_=feature; break; }
        }
        return std::monostate{};
    }

    struct Override {
        float original{};
        std::optional<unsigned> continuous_auto;
    };

    Check restore_control(const char* feature, const char* automatic, std::optional<Override>& saved)
    {
        if (!saved) { return std::monostate{}; }
        int code = MV_CC_SetFloatValue(handle_, feature, saved->original);
        if (code != MV_OK) { return sdk_error(ErrorCode::MissingCapability, feature, code); }
        // Never retrigger Once when releasing a node override.
        if (saved->continuous_auto) {
            code = MV_CC_SetEnumValue(handle_, automatic, *saved->continuous_auto);
            if (code != MV_OK) { return sdk_error(ErrorCode::MissingCapability, automatic, code); }
        }
        saved.reset();
        return std::monostate{};
    }

    Check restore_controls()
    {
        // A partial write may leave both settings to restore. Always attempt
        // both, including when returning to a manually started acquisition.
        auto exposure = restore_control("ExposureTime", "ExposureAuto", exposure_);
        auto gain = restore_control("Gain", "GainAuto", gain_);
        if (auto* issue = std::get_if<Diagnostic>(&exposure)) {
            if (auto* other = std::get_if<Diagnostic>(&gain)) issue->related.push_back(std::move(*other));
            return exposure;
        }
        return gain;
    }

    Check set_control(const char* feature, const char* automatic, unsigned once,unsigned continuous,
        std::optional<double> value, std::optional<Override>& saved)
    {
        if (!value) { return restore_control(feature, automatic, saved); }
        MVCC_FLOATVALUE range{};
        int code = MV_CC_GetFloatValue(handle_, feature, &range);
        if (code != MV_OK) { return sdk_error(ErrorCode::MissingCapability, feature, code); }
        if (!std::isfinite(*value) || *value < range.fMin || *value > range.fMax) {
            return error(ErrorCode::ConstraintViolation, std::string(feature) + " is outside the supported camera range.");
        }
        if (!saved) {
            Override base{range.fCurValue, {}};
            MVCC_ENUMVALUE mode{};
            const int mode_status = MV_CC_GetEnumValue(handle_, automatic, &mode);
            if (mode_status == MV_OK) {
                if (mode.nCurValue==once) {
                    return error(ErrorCode::InputUnavailable,std::string(automatic)+" 一次自动尚未完成，请先按设备当前设置取帧，再临时覆盖。");
                }
                if (mode.nCurValue == continuous) { base.continuous_auto = continuous; }
                if (mode.nCurValue != 0) {
                    code = MV_CC_SetEnumValueByString(handle_, automatic, "Off");
                    if (code != MV_OK) { return sdk_error(ErrorCode::MissingCapability, automatic, code); }
                }
            } else {
                MV_XML_AccessMode access{};
                if (MV_XML_GetNodeAccessMode(handle_, automatic, &access) != MV_OK || access != AM_NI) {
                    return sdk_error(ErrorCode::MissingCapability,automatic,mode_status);
                }
            }
            saved = base;
        }
        code = MV_CC_SetFloatValue(handle_, feature, static_cast<float>(*value));
        if (code != MV_OK) { return sdk_error(ErrorCode::MissingCapability, feature, code); }
        return std::monostate{};
    }

    Check configure_trigger(CameraMode mode, const std::optional<std::string>& line, std::optional<double> delay,
        std::stop_token stop = {})
    {
        const bool triggered = mode == CameraMode::Software || mode == CameraMode::Hardware;
        const auto write = [&](const char* key, const char* value) -> Check {
            if (stop.stop_requested()) return error(ErrorCode::SourceCancelled, "触发设置已取消。");
            return set_enum(handle_, key, value);
        };
        if (!selected_entry(handle_, "TriggerSelector").empty()) {
            auto selector = write("TriggerSelector", "FrameStart");
            if (auto* d = std::get_if<Diagnostic>(&selector)) return *d;
        }
        auto setting = write("TriggerMode", triggered ? "On" : "Off");
        if (auto* d = std::get_if<Diagnostic>(&setting)) return *d;
        if (!triggered) return std::monostate{};
        const char* source = mode == CameraMode::Software ? "Software" : line ? line->c_str() : "Line0";
        setting = write("TriggerSource", source);
        if (auto* d = std::get_if<Diagnostic>(&setting)) return *d;
        if (selected_entry(handle_, "TriggerMode") != "On" || selected_entry(handle_, "TriggerSource") != source)
            return error(ErrorCode::InvalidResource, "设备触发模式或来源与请求不一致。");
        if (mode != CameraMode::Hardware || !delay) return std::monostate{};
        MVCC_FLOATVALUE actual{};
        const int rc = MV_CC_GetFloatValue(handle_, "TriggerDelay", &actual);
        if (rc != MV_OK) return sdk_error(ErrorCode::MissingCapability, "MV_CC_GetFloatValue(TriggerDelay)", rc);
        if (!std::isfinite(*delay) || *delay < actual.fMin || *delay > actual.fMax)
            return error(ErrorCode::ConstraintViolation, "触发延迟超出当前设备允许的范围。");
        const auto requested = static_cast<float>(*delay);
        if (actual.fCurValue == requested) return std::monostate{};
        if (!can_write(handle_, "TriggerDelay")) return error(ErrorCode::InputUnavailable, "触发延迟当前不可写。");
        if (stop.stop_requested()) return error(ErrorCode::SourceCancelled, "触发设置已取消。");
        const int written = MV_CC_SetFloatValue(handle_, "TriggerDelay", requested);
        if (written != MV_OK) return sdk_error(ErrorCode::InvalidResource, "MV_CC_SetFloatValue(TriggerDelay)", written);
        return std::monostate{};
    }

    Check start(CameraMode mode, const CameraCaptureControls& controls)
    {
        next_extension_.reset();
        if(locator_.role==CameraAccessRole::MulticastMonitor){
            if(mode==CameraMode::Software || controls.exposure_us || controls.gain)return error(ErrorCode::InputUnavailable,"监听者不能触发相机或修改参数。");
            const auto rc=MV_CC_StartGrabbing(handle_);
            if(rc!=MV_OK)return sdk_error(ErrorCode::InvalidResource,"MV_CC_StartGrabbing",rc);
            grabbing_=true;mode_=mode;controls_=controls;received_in_stream_=0;return std::monostate{};
        }
        if (!controls.exposure_us && !controls.gain) {
            if (auto restored = restore_controls(); std::holds_alternative<Diagnostic>(restored)) return restored;
        } else {
            if (auto set = set_control("ExposureTime", "ExposureAuto", MV_EXPOSURE_AUTO_MODE_ONCE, MV_EXPOSURE_AUTO_MODE_CONTINUOUS, controls.exposure_us, exposure_);
                auto* issue = std::get_if<Diagnostic>(&set)) { return *issue; }
            if (auto set = set_control("Gain", "GainAuto", MV_GAIN_MODE_ONCE, MV_GAIN_MODE_CONTINUOUS, controls.gain, gain_);
                auto* issue = std::get_if<Diagnostic>(&set)) { return *issue; }
        }
        auto setting = set_enum(handle_, "AcquisitionMode", mode == CameraMode::Single ? "SingleFrame" : "Continuous");
        if (auto* failure = std::get_if<Diagnostic>(&setting)) { return *failure; }
        const auto line = applied_ && applied_->trigger_line ? applied_->trigger_line :
            applied_ && applied_->setup.load_user_set ? loaded_line_ : std::nullopt;
        setting = configure_trigger(mode, line, applied_ ? applied_->setup.trigger_delay_us : std::nullopt);
        if (auto* failure = std::get_if<Diagnostic>(&setting)) { return *failure; }
        MVCC_ENUMVALUE format{};
        int code = MV_CC_GetEnumValue(handle_, "PixelFormat", &format);
        if (code != MV_OK) { return sdk_error(ErrorCode::InvalidResource, "MV_CC_GetEnumValue(PixelFormat)", code); }
        if (!pixel_name(format.nCurValue)) {
            return error(ErrorCode::UnsupportedPixelFormat, "仅支持 Mono8、RGB8Packed、BGR8Packed 或 Bayer8。");
        }
        MVCC_INTVALUE_EX frequency{};
        if (MV_CC_GetIntValueEx(handle_, "GevTimestampTickFrequency", &frequency) == MV_OK && frequency.nCurValue > 0) {
            frequency_ = static_cast<std::uint64_t>(frequency.nCurValue);
        }
        code = MV_CC_StartGrabbing(handle_);
        if (code != MV_OK) { return sdk_error(ErrorCode::InvalidResource, "MV_CC_StartGrabbing", code); }
        received_in_stream_=0;
        actual_rate_.reset(); next_rate_read_={};
        grabbing_ = true;
        mode_ = mode;
        controls_ = controls;
        return std::monostate{};
    }

    // An accepted trigger may still be exposing when the SDK wait expires.
    // Clearing the host queue alone cannot exclude that in-flight exposure.
    // Obtain a barrier in the same device clock used by MV_FRAME_OUT_INFO_EX.
    Result<std::uint64_t> timestamp_barrier()
    {
        for (const auto& [command, value] : {std::pair{"TimestampLatch", "TimestampLatchValue"},
                                            std::pair{"GevTimestampControlLatch", "GevTimestampValue"}}) {
            if (MV_CC_SetCommandValue(handle_, command) != MV_OK) continue;
            MVCC_INTVALUE_EX timestamp{};
            const auto code = MV_CC_GetIntValueEx(handle_, value, &timestamp);
            if (code != MV_OK) return sdk_error(ErrorCode::MissingCapability, value, code);
            if (timestamp.nCurValue > 0) return static_cast<std::uint64_t>(timestamp.nCurValue);
        }
        return error(ErrorCode::MissingCapability, "相机未提供可验证的设备时间戳，无法安全区分上一次软触发的迟到帧。");
    }

    template<class Cancelled>
    Result<CameraFrame> receive(const CameraCaptureRequest& request, Clock::time_point deadline, Cancelled cancelled)
    {
        if (cancelled()) { return error(ErrorCode::SourceCancelled, "MVS acquisition cancelled before trigger."); }
        if (Clock::now() >= deadline) { return error(ErrorCode::SourceTimedOut, "MVS acquisition timed out before retrieving a frame."); }
        const bool software = request.mode == CameraMode::Software;
        std::optional<std::uint64_t> boundary;
        if (software || software_pending_) {
            const int cleared = MV_CC_ClearImageBuffer(handle_);
            if (cleared != MV_OK) return sdk_error(ErrorCode::InvalidResource, "MV_CC_ClearImageBuffer", cleared);
            if (software_pending_) {
                auto barrier = timestamp_barrier();
                if (auto* failure = std::get_if<Diagnostic>(&barrier)) return *failure;
                boundary = std::get<std::uint64_t>(barrier);
            }
        }
        if (software) {
            if (Clock::now() >= deadline) return error(ErrorCode::SourceTimedOut, "软触发发令前等待已超时。");
            if (cancelled() || (request.still_enabled && !request.still_enabled()))
                return error(ErrorCode::SourceCancelled, "流程已停用或取消，未发送软触发命令。");
            const int code = MV_CC_SetCommandValue(handle_, "TriggerSoftware");
            if (code != MV_OK) { return sdk_error(ErrorCode::InvalidResource, "MV_CC_SetCommandValue(TriggerSoftware)", code); }
            software_pending_ = true;
        }
        BorrowedFrame buffer{handle_};
        int last = MV_OK;
        const auto timeout = [&]() -> Diagnostic {
            if (!MV_CC_IsDeviceConnected(handle_))
                return error(ErrorCode::ResourceNotFound, "取帧等待期间相机已断开。");
            auto failure = last != MV_OK ? sdk_error(ErrorCode::SourceTimedOut, "MV_CC_GetImageBuffer", last)
                                         : error(ErrorCode::SourceTimedOut, "MVS frame wait timed out.");
            if (software) {
                failure.location.resource = request.source;
                failure.software_trigger_timeout = SoftwareTriggerFrameTimeout{request.timeout};
            }
            return failure;
        };
        while (!cancelled()) {
            const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now());
            if (remaining <= 0ms) return timeout();
            const auto wait = static_cast<unsigned>(std::min(remaining, 25ms).count());
            last = MV_CC_GetImageBuffer(handle_, &buffer.frame, wait);
            if (last == MV_OK) {
                buffer.acquired = true;
                const auto& info = buffer.frame.stFrameInfo;
                const auto ticks = (static_cast<std::uint64_t>(info.nDevTimeStampHigh) << 32) | info.nDevTimeStampLow;
                if (boundary && ticks <= *boundary) {
                    const int freed = buffer.release();
                    if (freed != MV_OK) return sdk_error(ErrorCode::InvalidResource, "MV_CC_FreeImageBuffer", freed);
                    continue;
                }
                software_pending_ = false;
                Result<CameraFrame> frame = Clock::now() <= deadline
                    ? mvs_detail::convert_frame(handle_,applied_ ? applied_->setup.profile.bayer : BayerQuality::Balance,request, buffer.frame, frequency_,
                        request.strobe_channels ? current_strobe_count(handle_) : std::nullopt)
                    : Result<CameraFrame>{timeout()};
                const int freed = buffer.release();
                if (freed != MV_OK) {
                    auto failure = sdk_error(ErrorCode::InvalidResource, "MV_CC_FreeImageBuffer", freed);
                    if (auto* primary = std::get_if<Diagnostic>(&frame)) primary->related.push_back(std::move(failure));
                    else return failure;
                }
                return frame;
            }
            if (static_cast<unsigned>(last) != MV_E_NODATA && static_cast<unsigned>(last) != MV_E_GC_TIMEOUT) {
                return sdk_error(ErrorCode::InvalidResource, "MV_CC_GetImageBuffer", last);
            }
            if (!MV_CC_IsDeviceConnected(handle_)) {
                auto failure = sdk_error(ErrorCode::ResourceNotFound, "MV_CC_GetImageBuffer", last);
                failure.message = "MVS reports that the camera disconnected while waiting for a frame.";
                return failure;
            }
        }
        return error(ErrorCode::SourceCancelled, "MVS frame wait cancelled.");
    }

    Check halt_stream()
    {
        if (grabbing_) {
            next_extension_.reset();
            const auto code = MV_CC_StopGrabbing(handle_);
            if (code != MV_OK) { return sdk_error(ErrorCode::InvalidResource, "MV_CC_StopGrabbing", code); }
            grabbing_ = false;
        }
        return std::monostate{};
    }

    std::pair<int, const char*> shutdown() noexcept
    {
        std::pair<int, const char*> first{MV_OK, ""};
        const auto record = [&](int result, const char* operation) {
            if (first.first == MV_OK && result != MV_OK) { first = {result, operation}; }
        };
        if (grabbing_) { record(MV_CC_StopGrabbing(handle_), "MV_CC_StopGrabbing"); }
        if (sdk_open_) {
            // A node's final override must not become the next solution's device baseline.
            // Record restore errors with the same cleanup path as SDK close failures.
            for (auto [feature, automatic, base] : {std::tuple{"ExposureTime","ExposureAuto",&exposure_},
                                                    std::tuple{"Gain","GainAuto",&gain_}}) {
                if (!*base) { continue; }
                record(MV_CC_SetFloatValue(handle_, feature, (*base)->original), feature);
                if ((*base)->continuous_auto) {
                    record(MV_CC_SetEnumValue(handle_, automatic, *(*base)->continuous_auto), automatic);
                }
                base->reset();
            }
            record(MV_CC_CloseDevice(handle_), "MV_CC_CloseDevice");
        }
        if (handle_) { record(MV_CC_DestroyHandle(handle_), "MV_CC_DestroyHandle"); }
        handle_ = nullptr;
        open_ = sdk_open_ = grabbing_ = false;
        multicast_ready_ = false;
        frequency_.reset();
        applied_.reset();
        catalog_.reset();
        line_outputs_.clear();
        next_extension_.reset();
        software_pending_ = false;
        loaded_line_.reset(); rate_feature_=nullptr;
        identity_ = {};
        if (runtime_) { runtime_->claims.release(this); }
        runtime_.reset();
        if (close_failure_.first == MV_OK && first.first != MV_OK) { close_failure_ = first; }
        return first;
    }

    std::string serial_;
    CameraIdentity identity_{};
    CameraLocator locator_;
    std::shared_ptr<Runtime> runtime_;
    std::mutex acquisition_;
    mutable std::mutex mutex_;
    std::atomic<std::uint64_t> close_generation_{};
    void* handle_{};
    std::atomic_bool open_{};
    bool sdk_open_{};
    std::atomic_bool grabbing_{};
    bool network_counters_{};
    bool multicast_ready_{};
    std::uint64_t received_in_stream_{};
    bool software_pending_{};
    std::optional<std::string> loaded_line_;
    const char* rate_feature_{};
    std::optional<double> actual_rate_;
    Clock::time_point next_rate_read_{};
    CameraMode mode_{CameraMode::Single};
    CameraCaptureControls controls_{};
    std::optional<CameraBaseSettings> applied_{};
    mutable std::optional<CameraXmlCatalog> catalog_;
    std::map<std::string, bool> line_outputs_;
    mutable std::optional<std::size_t> next_extension_;
    std::optional<Override> exposure_, gain_;
    std::optional<std::uint64_t> frequency_;
    // Capture failure can initiate teardown before the owner explicitly finishes the lease.
    std::pair<int, const char*> close_failure_{MV_OK, ""};
};
} // namespace

Result<MvsCameraInventory> query_mvs_cameras()
{
    auto sdk = runtime();
    if (const auto* failure = std::get_if<Diagnostic>(&sdk)) { return *failure; }
    auto list = enumerate(*std::get<std::shared_ptr<Runtime>>(sdk));
    if (const auto* failure = std::get_if<Diagnostic>(&list)) { return *failure; }
    MvsCameraInventory result{sdk_version(), {}};
    for (auto& device : std::get<std::vector<MV_CC_DEVICE_INFO>>(list)) {
        if (auto item = describe(device)) {
            item->accessible = MV_CC_IsDeviceAccessible(&device, MV_ACCESS_Exclusive);
            result.devices.push_back(std::move(*item));
        }
    }
    return result;
}

Result<MvsCameraInventory> query_gentl_cameras(const std::string& path,const std::filesystem::path& directory){
    auto resolved=resolve_gentl_producer(path,directory);
    if(auto* failure=std::get_if<Diagnostic>(&resolved))return *failure;
    auto sdk=runtime();if(auto* d=std::get_if<Diagnostic>(&sdk))return *d;
    MvsCameraInventory inventory{sdk_version(),{}};
    auto result=gentl_devices(*std::get<std::shared_ptr<Runtime>>(sdk),std::get<std::string>(resolved),inventory.interfaces);
    if(auto* d=std::get_if<Diagnostic>(&result))return *d;
    for(const auto& device:std::get<std::vector<MV_GENTL_DEV_INFO>>(result))
        inventory.devices.push_back({field(device.chSerialNumber),field(device.chModelName),field(device.chDeviceVersion),
             field(device.chTLType),field(device.chInterfaceID),field(device.chDeviceID)});
    return inventory;
}
Result<std::shared_ptr<CameraDevice>> open_mvs_camera(std::string_view serial,const CameraLocator& locator)
{
    const auto valid = [](std::string_view value) {
        return value.find_first_not_of(" \t\r\n") != value.npos && value.find('\0') == value.npos && is_valid_utf8(value);
    };
    if (!valid(serial)) {
        return error(ErrorCode::InvalidResource, "MVS requires a nonempty UTF-8 serial without embedded NUL bytes.");
    }
    auto resolved = locator;
    std::string placeholder;
    if (locator.method == CameraConnectionMethod::Ip) {
        const auto local = camera_ip_number(locator.local_ip), remote = camera_ip_number(locator.camera_ip);
        if (!local || !remote || !unicast(*local) || !unicast(*remote) || *local == *remote) {
            return error(ErrorCode::InvalidResource, "跨网段连接需要两个不同的有效 IPv4 单播地址。");
        }
        placeholder = "ip:" + locator.camera_ip;
    } else if (locator.method == CameraConnectionMethod::GenTL) {
        if (!valid(locator.interface_id) || !valid(locator.device_id)) {
            return error(ErrorCode::InvalidResource, "GenTL 连接需要接口和设备标识。");
        }
        auto path = resolve_gentl_producer(locator.cti_path, {});
        if (auto* failure = std::get_if<Diagnostic>(&path)) { return *failure; }
        resolved.cti_path = std::get<std::string>(std::move(path));
        placeholder = "gentl:" + locator.interface_id + "/" + locator.device_id;
    } else if (locator.method != CameraConnectionMethod::Enumerate) {
        return error(ErrorCode::InvalidEnumValue, "未知相机连接方式。");
    }
    if (serial.starts_with("ip:") || serial.starts_with("gentl:")) {
        if (serial != placeholder) { return error(ErrorCode::ResourceVersionMismatch, "相机占位标识与当前定位方式不匹配。"); }
        serial = {};
    }
    return std::shared_ptr<CameraDevice>{std::make_shared<MvsCamera>(serial,std::move(resolved))};
}
#else
Result<MvsCameraInventory> query_mvs_cameras()
{ return Diagnostic{ErrorCode::MissingCapability, Severity::Error, {}, "MVS camera support is disabled in this build."}; }

Result<MvsCameraInventory> query_gentl_cameras(const std::string&,const std::filesystem::path&){return query_mvs_cameras();}
Result<std::shared_ptr<CameraDevice>> open_mvs_camera(std::string_view,const CameraLocator&)
{ return Diagnostic{ErrorCode::MissingCapability, Severity::Error, {}, "MVS camera support is disabled in this build."}; }
#endif
} // namespace visionpro::infrastructure
