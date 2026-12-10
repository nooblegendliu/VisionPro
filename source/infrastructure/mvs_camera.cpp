#include <visionpro/infrastructure/mvs_camera.hpp>
#include <visionpro/infrastructure/camera.hpp>
#include "camera_profile_codec.hpp"
#include "resource_files.hpp"
#include <filesystem>

#include <visionpro/core/schema_id_factory.hpp>
#include <visionpro/core/text.hpp>

#ifdef VISIONPRO_WITH_MVS
#include <windows.h>
#include <shlwapi.h>
#include <xmllite.h>
#include <wrl/client.h>
#include "mvs_frame.hpp"

#include <algorithm>
#include <atomic>
#include <limits>
#include <mutex>
#include <tuple>
#include <set>
#include <map>
#include <cmath>
#endif

namespace visionpro::infrastructure {
using namespace core;

Result<std::string> resolve_gentl_producer(const std::string& path,const std::filesystem::path& directory)
{
    const auto base=detail::utf8_path(path).is_absolute() ? PathBase::Absolute : PathBase::SolutionDirectory;
    auto resolved=detail::existing_path({base,path,{}},{directory,{}});
    if(auto* d=std::get_if<Diagnostic>(&resolved)) return *d;
    const auto absolute=std::get<std::filesystem::path>(resolved).u8string();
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

struct Runtime {
    // Device list pointers are owned by MVS and invalidated by another enumeration.
    std::mutex enumeration;
    bool initialized{};
    std::set<std::string> producers;
    std::set<std::string> online_serials;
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

template<std::size_t Size>
std::string field(const unsigned char (&bytes)[Size])
{
    const auto end = std::find(bytes, bytes + Size, 0);
    return {reinterpret_cast<const char*>(bytes), static_cast<std::size_t>(end - bytes)};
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
    std::vector<MV_GENTL_DEV_INFO> result;
    for(unsigned j=0;j<list.nInterfaceNum && j<MV_MAX_GENTL_IF_NUM;++j){
        auto* iface=list.pIFInfo[j]; if(!iface)continue;
        interfaces.push_back(field(iface->chInterfaceID));
        MV_GENTL_DEV_INFO_LIST devices{};
        rc=MV_CC_EnumDevicesByGenTL(iface,&devices);
        if(rc!=MV_OK)return sdk_error(ErrorCode::InvalidResource,"MV_CC_EnumDevicesByGenTL: "+interfaces.back(),rc);
        for(unsigned i=0;i<devices.nDeviceNum && i<MV_MAX_GENTL_DEV_NUM;++i)
            if(devices.pDeviceInfo[i])result.push_back(*devices.pDeviceInfo[i]);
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
    case MV_GENTL_GIGE_DEVICE:
    case MV_VIR_GIGE_DEVICE: {
        const auto& info = device.SpecialInfo.stGigEInfo;
        return MvsCameraInfo{field(info.chSerialNumber), field(info.chModelName), field(info.chDeviceVersion),
            device.nTLayerType == MV_VIR_GIGE_DEVICE ? "VirtualGigE" : "GigE"};
    }
    case MV_USB_DEVICE:
    case MV_VIR_USB_DEVICE: {
        const auto& info = device.SpecialInfo.stUsb3VInfo;
        return MvsCameraInfo{field(info.chSerialNumber), field(info.chModelName), field(info.chDeviceVersion),
            device.nTLayerType == MV_VIR_USB_DEVICE ? "VirtualUSB" : "USB3"};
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
    for (const auto& device : std::get<std::vector<MV_CC_DEVICE_INFO>>(listed)) {
        const auto item = describe(device);
        if (!item || item->serial != serial) { continue; }
        if (match) { return error(ErrorCode::InvalidResource, "Multiple MVS devices report the configured serial."); }
        match = device;
    }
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
Result<CameraFrame> convert_frame(void* handle,BayerQuality quality,const CameraCaptureRequest& request,
    const MV_FRAME_OUT& frame,std::optional<std::uint64_t> frequency)
{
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
std::vector<std::string> supported_entries(void* handle, const char* name)
{
    std::vector<std::string> result;
    MVCC_ENUMVALUE_EX choices{};
    if (MV_CC_GetEnumValueEx(handle, name, &choices) != MV_OK) { return result; }
    for (unsigned i = 0; i < std::min<std::size_t>(choices.nSupportedNum, std::size(choices.nSupportValue)); ++i) {
        MVCC_ENUMENTRY entry{};
        entry.nValue = choices.nSupportValue[i];
        if (MV_CC_GetEnumEntrySymbolic(handle, name, &entry) != MV_OK) { continue; }
        result.emplace_back(entry.chSymbolic, std::find(std::begin(entry.chSymbolic), std::end(entry.chSymbolic), '\0'));
    }
    return result;
}
struct CameraXmlCatalog {
    std::set<std::string> public_features;
    std::map<std::string,std::string> units;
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
    CameraXmlCatalog catalog;
    XmlNodeType type;std::optional<UINT> node,child;bool feature_ref{};std::string name;
    while(xml->Read(&type)==S_OK) {
        UINT depth{};if(FAILED(xml->GetDepth(&depth)))break;
        if(node && depth<=*node){node.reset();name.clear();}
        if(child && depth<=*child)child.reset();
        if(type==XmlNodeType_Element){
            const wchar_t* tag{};if(FAILED(xml->GetLocalName(&tag,nullptr)))continue;
            const std::wstring_view label(tag);
            if(node && depth==*node+1 && (label==L"Unit"||label==L"pFeature")){child=depth;feature_ref=label==L"pFeature";}
            else if(!node && xml->MoveToAttributeByName(L"Name",nullptr)==S_OK){
                const wchar_t* text{};UINT len{};
                if(SUCCEEDED(xml->GetValue(&text,&len))){name=utf8_text(text,len);node=depth;}xml->MoveToElement();
            }
        }else if(type==XmlNodeType_Text && child && depth==*child+1){
            const wchar_t* text{};UINT len{};
            if(FAILED(xml->GetValue(&text,&len)) || len>256)continue;
            if(feature_ref)catalog.public_features.insert(utf8_text(text,len));
            else catalog.units[name]=utf8_text(text,len);
        }
    }
    return catalog;
}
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
    CameraCapabilities capabilities() const override
    {
        std::lock_guard lock(mutex_);
        if (!open_) { return {}; }
        const auto writable=[&](const char* feature) {
            MV_XML_AccessMode mode{};
            return MV_XML_GetNodeAccessMode(handle_,feature,&mode)==MV_OK && (mode==AM_RW || mode==AM_WO);
        };
        const auto capability = [&](const char* feature, const char* automatic, std::string unit) {
            CameraControlCapability result;
            MVCC_FLOATVALUE range{};
            if (writable(feature) && MV_CC_GetFloatValue(handle_, feature, &range) == MV_OK) { result.minimum=range.fMin; result.maximum=range.fMax; }
            result.unit = std::move(unit);
            const auto modes = writable(automatic) ? supported_entries(handle_, automatic) : std::vector<std::string>{};
            result.once = std::ranges::find(modes, "Once") != modes.end();
            result.continuous = std::ranges::find(modes, "Continuous") != modes.end();
            return result;
        };
        auto lines = writable("TriggerSource") ? supported_entries(handle_,"TriggerSource") : std::vector<std::string>{};
        std::erase_if(lines, [](const auto& line){ return !line.starts_with("Line"); });
        const auto acquisition=supported_entries(handle_,"AcquisitionMode");
        const auto trigger=supported_entries(handle_,"TriggerMode");
        MVCC_ENUMVALUE format{};
        // Ordinary exclusive acquisition on the already-open handle. No multicast capability is inferred.
        const bool preview=std::ranges::find(acquisition,"Continuous")!=acquisition.end() &&
            std::ranges::find(trigger,"Off")!=trigger.end() && MV_CC_GetEnumValue(handle_,"PixelFormat",&format)==MV_OK &&
            packed_channels(format.nCurValue).has_value();
        auto catalog=feature_catalog(handle_);
        CameraCapabilities caps{capability("ExposureTime","ExposureAuto","µs"),capability("Gain","GainAuto",catalog.units["Gain"]),std::move(lines),preview};
        caps.role=locator_.role;
        for (auto [name,axis] : {std::pair{"Width",&caps.width},std::pair{"Height",&caps.height}}) {
            MVCC_INTVALUE_EX info{};
            if (writable(name) && MV_CC_GetIntValueEx(handle_,name,&info)==MV_OK && info.nMax<=INT_MAX)
                *axis=CameraAxis{static_cast<int>(info.nMin),static_cast<int>(info.nMax),static_cast<int>(std::max<int64_t>(info.nInc,1))};
        }
        if (writable("PixelFormat")) {
            MVCC_ENUMVALUE_EX formats{};
            if (MV_CC_GetEnumValueEx(handle_,"PixelFormat",&formats)==MV_OK) {
                for (unsigned i=0;i<std::min<std::size_t>(formats.nSupportedNum,std::size(formats.nSupportValue));++i) {
                    const auto order=packed_channels(formats.nSupportValue[i]);
                    if(auto bayer=bayer_name(formats.nSupportValue[i]))caps.pixel_formats.emplace_back(bayer);
                    if (order) caps.pixel_formats.push_back(*order==ChannelOrder::Mono ? "Mono8" : *order==ChannelOrder::RGB ? "RGB8Packed" : "BGR8Packed");
                }
            }
        }
        for (auto [name,range] : {std::pair{"AcquisitionFrameRate",&caps.frame_rate},std::pair{"TriggerDelay",&caps.trigger_delay}}) {
            MVCC_FLOATVALUE value{};
            if (writable(name) && MV_CC_GetFloatValue(handle_,name,&value)==MV_OK) { range->minimum=value.fMin; range->maximum=value.fMax; }
        }
        const auto sets=supported_entries(handle_,"UserSetSelector");
        if (std::ranges::find(sets,"UserSet1")!=sets.end()) {
            caps.user_set_load=locator_.role!=CameraAccessRole::MulticastMonitor && writable("UserSetLoad");
            caps.user_set_save=locator_.role!=CameraAccessRole::MulticastMonitor && writable("UserSetSave");
        }
        caps.multicast=network_counters_;
        auto candidates=simulated_camera_features();
        for(const auto& name:catalog.public_features){
            if(std::ranges::find(candidates,name,&CameraFeature::key)==candidates.end())
                candidates.push_back({name,name,catalog.units[name],false,false});
        }
        for(auto f:std::move(candidates)){
            const char* name=f.key.c_str();
            MV_XML_AccessMode access{};
            if(MV_XML_GetNodeAccessMode(handle_,name,&access)!=MV_OK || (access!=AM_RO && access!=AM_RW && access!=AM_WO))continue;
            f.writable=access==AM_RW && locator_.role!=CameraAccessRole::MulticastMonitor;
            MV_XML_InterfaceType type{};
            if(MV_XML_GetNodeInterfaceType(handle_,name,&type)!=MV_OK)continue;
            if(type==IFT_ICommand){f.current=std::string("命令");f.writable=false;}
            else if(type==IFT_IString){
                MVCC_STRINGVALUE v{};if(MV_CC_GetStringValue(handle_,name,&v)!=MV_OK)continue;
                f.current=std::string(v.chCurValue);
            }else if(type==IFT_IFloat){
                MVCC_FLOATVALUE v{};if(MV_CC_GetFloatValue(handle_,name,&v)!=MV_OK)continue;
                f.current=double(v.fCurValue);f.minimum=v.fMin;f.maximum=v.fMax;
            }else if(type==IFT_IInteger){
                MVCC_INTVALUE_EX v{};if(MV_CC_GetIntValueEx(handle_,name,&v)!=MV_OK)continue;
                f.current=double(v.nCurValue);f.minimum=double(v.nMin);f.maximum=double(v.nMax);
                f.integral=true;f.increment=double(v.nInc);
                if (std::abs(double(v.nCurValue))>=9e15)f.writable=false;
            }else if(type==IFT_IEnumeration){
                MVCC_ENUMVALUE v{};MVCC_ENUMENTRY entry{};
                if(MV_CC_GetEnumValue(handle_,name,&v)!=MV_OK)continue;
                entry.nValue=v.nCurValue;if(MV_CC_GetEnumEntrySymbolic(handle_,name,&entry)!=MV_OK)continue;
                f.current=std::string(entry.chSymbolic);f.choices=supported_entries(handle_,name);
            }else if(type==IFT_IBoolean){
                bool v=false;if(MV_CC_GetBoolValue(handle_,name,&v)!=MV_OK)continue;f.current=v;
            }else continue;
            if(catalog.units.contains(f.key))f.unit=catalog.units[f.key];
            for(auto managed:{"ExposureTime","ExposureAuto","Gain","GainAuto","Width","Height","TriggerMode","TriggerSelector",
                "TriggerSource","TriggerDelay","AcquisitionMode","AcquisitionFrameRate","PixelFormat","UserSetSelector"})
                if(f.key==managed)f.writable=false;
            caps.features.push_back(std::move(f));
        }
        caps.software_output=locator_.role!=CameraAccessRole::MulticastMonitor && writable("LineTriggerSoftware");
        return caps;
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
        MVCC_ENUMVALUE value{}; MVCC_ENUMENTRY entry{};
        if (MV_CC_GetEnumValue(handle_,"PixelFormat",&value)==MV_OK) {
            entry.nValue=value.nCurValue;
            if (MV_CC_GetEnumEntrySymbolic(handle_,"PixelFormat",&entry)==MV_OK)
                values.pixel_format=std::string(entry.chSymbolic,std::find(std::begin(entry.chSymbolic),std::end(entry.chSymbolic),'\0'));
        }
        return values;
    }
    Check user_set(bool save) override
    {
        std::lock_guard lock(mutex_);
        if (!open_ || grabbing_) return error(ErrorCode::InputUnavailable,"使用用户集前需连接并停止取流。");
        if(locator_.role==CameraAccessRole::MulticastMonitor)return error(ErrorCode::InputUnavailable,"监听角色不能修改用户集。");
        auto selected=set_enum(handle_,"UserSetSelector","UserSet1");
        if (auto* issue=std::get_if<Diagnostic>(&selected)) return *issue;
        const auto* command=save ? "UserSetSave" : "UserSetLoad";
        const auto code=MV_CC_SetCommandValue(handle_,command);
        if (code!=MV_OK) return sdk_error(ErrorCode::InvalidResource,command,code);
        if (!save) {
            applied_.reset(); loaded_line_.reset();
            MVCC_ENUMVALUE selector{},source{};
            const bool has_selector=MV_CC_GetEnumValue(handle_,"TriggerSelector",&selector)==MV_OK;
            const bool frame_selector=!has_selector || MV_CC_SetEnumValueByString(handle_,"TriggerSelector","FrameStart")==MV_OK;
            if (frame_selector && MV_CC_GetEnumValue(handle_,"TriggerSource",&source)==MV_OK) {
                MVCC_ENUMENTRY entry{}; entry.nValue=source.nCurValue;
                if (MV_CC_GetEnumEntrySymbolic(handle_,"TriggerSource",&entry)==MV_OK) {
                    std::string name(entry.chSymbolic,std::find(std::begin(entry.chSymbolic),std::end(entry.chSymbolic),'\0'));
                    if (name.starts_with("Line")) loaded_line_=std::move(name);
                }
            }
            if (has_selector && frame_selector) {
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
        const auto apply = [&](const CameraControlSetting& setting, const char* feature, const char* automatic) -> Check {
            if (setting.mode == CameraControlMode::Current) { return std::monostate{}; }
            if (setting.mode != CameraControlMode::Fixed) {
                return set_enum(handle_, automatic, setting.mode == CameraControlMode::Once ? "Once" : "Continuous");
            }
            MVCC_FLOATVALUE range{};
            const auto read = MV_CC_GetFloatValue(handle_,feature,&range);
            if (read != MV_OK) { return sdk_error(ErrorCode::MissingCapability,feature,read); }
            if (!setting.value || *setting.value < range.fMin || *setting.value > range.fMax) { return error(ErrorCode::ConstraintViolation,"固定值超出设备报告的范围。"); }
            MV_XML_AccessMode access{};
            const int inspect = MV_XML_GetNodeAccessMode(handle_,automatic,&access);
            if (inspect != MV_OK) { return sdk_error(ErrorCode::MissingCapability, automatic, inspect); }
            if (access != AM_NI) {
                auto off = set_enum(handle_,automatic,"Off");
                if (std::holds_alternative<Diagnostic>(off)) { return off; }
            }
            const auto written = MV_CC_SetFloatValue(handle_,feature,static_cast<float>(*setting.value));
            if (written != MV_OK) { return sdk_error(ErrorCode::InvalidResource,feature,written); }
            return std::monostate{};
        };
        if (!applied_ || applied_->exposure != base.exposure) {
            auto result = apply(base.exposure,"ExposureTime","ExposureAuto"); if (std::holds_alternative<Diagnostic>(result)) { return result; }
        }
        if (!applied_ || applied_->gain != base.gain) {
            auto result = apply(base.gain,"Gain","GainAuto"); if (std::holds_alternative<Diagnostic>(result)) { return result; }
        }
        const auto& setup=base.setup;
        if (setup.pixel_format && (!applied_ || applied_->setup.pixel_format!=setup.pixel_format)) {
            const auto code=MV_CC_SetEnumValueByString(handle_,"PixelFormat",setup.pixel_format->c_str());
            if (code!=MV_OK) return sdk_error(ErrorCode::InvalidResource,"PixelFormat",code);
        }
        for (auto [name,value] : {std::pair{"Width",setup.width},std::pair{"Height",setup.height}}) {
            if (!value) continue;
            const int code=MV_CC_SetIntValueEx(handle_,name,*value);
            if (code!=MV_OK) return sdk_error(ErrorCode::InvalidResource,name,code);
        }
        if (setup.frame_rate && (!applied_ || applied_->setup.frame_rate!=setup.frame_rate)) {
            MV_XML_AccessMode access{};
            if (MV_XML_GetNodeAccessMode(handle_,"AcquisitionFrameRateEnable",&access)==MV_OK && access==AM_RW) {
                const int code=MV_CC_SetBoolValue(handle_,"AcquisitionFrameRateEnable",true);
                if (code!=MV_OK) return sdk_error(ErrorCode::InvalidResource,"AcquisitionFrameRateEnable",code);
            }
            const int code=MV_CC_SetFloatValue(handle_,"AcquisitionFrameRate",static_cast<float>(*setup.frame_rate));
            if (code!=MV_OK) return sdk_error(ErrorCode::InvalidResource,"AcquisitionFrameRate",code);
        }
        // Selectors and enables take effect before their dependent values, irrespective of edit order.
        auto properties=setup.profile.settings;
        const auto rank=[](const CameraFeatureSetting& s) {
            if (s.key.ends_with("Enable") || s.key=="LineSelector") return 0;
            if (s.key.ends_with("Selector") || s.key.ends_with("Mode")) return 1;
            return 2;
        };
        std::ranges::stable_sort(properties,{},rank);
        for(const auto& setting:properties){
            if(setting.key=="Gamma" || setting.key=="GammaSelector") {
                bool enabled=true;
                if(MV_CC_GetBoolValue(handle_,"GammaEnable",&enabled)==MV_OK && !enabled) continue;
                if(setting.key=="Gamma") {
                    MVCC_ENUMVALUE selector{};
                    MVCC_ENUMENTRY entry{};
                    if (MV_CC_GetEnumValue(handle_,"GammaSelector",&selector)==MV_OK) {
                        entry.nValue=selector.nCurValue;
                        if (MV_CC_GetEnumEntrySymbolic(handle_,"GammaSelector",&entry)==MV_OK && std::string_view(entry.chSymbolic)=="sRGB") continue;
                    }
                }
            }
            const auto* name=setting.key.c_str();
            MV_XML_InterfaceType type{};int rc=MV_XML_GetNodeInterfaceType(handle_,name,&type);
            if(rc!=MV_OK)return sdk_error(ErrorCode::MissingCapability,name,rc);
            const auto number=std::get_if<double>(&setting.value);
            const auto flag=std::get_if<bool>(&setting.value);
            const auto text=std::get_if<std::string>(&setting.value);
            if(number && type==IFT_IFloat)rc=MV_CC_SetFloatValue(handle_,name,float(*number));
            else if(number && type==IFT_IInteger && std::trunc(*number)==*number && std::abs(*number)<9e15)rc=MV_CC_SetIntValueEx(handle_,name,static_cast<int64_t>(*number));
            else if(flag && type==IFT_IBoolean)rc=MV_CC_SetBoolValue(handle_,name,*flag);
            else if(text && type==IFT_IEnumeration)rc=MV_CC_SetEnumValueByString(handle_,name,text->c_str());
            else if(text && type==IFT_IString)rc=MV_CC_SetStringValue(handle_,name,text->c_str());
            else return error(ErrorCode::MissingCapability,"设备属性类型不一致："+setting.key);
            if(rc!=MV_OK)return sdk_error(ErrorCode::InvalidResource,name,rc);
        }
        applied_ = base;
        return std::monostate{};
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
    bool acquiring() const override {const std::lock_guard lock(mutex_);return grabbing_;}
    Check pulse_output() override {
        std::lock_guard lock(mutex_);
        if(!open_ || locator_.role==CameraAccessRole::MulticastMonitor)return error(ErrorCode::InputUnavailable,"请使用控制角色连接相机。");
        int rc=MV_CC_SetCommandValue(handle_,"LineTriggerSoftware");if(rc!=MV_OK)return sdk_error(ErrorCode::MissingCapability,"LineTriggerSoftware",rc);
        return std::monostate{};
    }
    Check stop_stream() override
    {
        const std::lock_guard lock(mutex_);
        auto stopped = halt_stream();
        if (std::holds_alternative<Diagnostic>(stopped)) { return stopped; }
        auto exposure = restore_control("ExposureTime", "ExposureAuto", exposure_);
        auto gain = restore_control("Gain", "GainAuto", gain_);
        return std::holds_alternative<Diagnostic>(exposure) ? exposure : gain;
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
            auto started = start(request.mode, request.controls);
            if (auto* failure = std::get_if<Diagnostic>(&started)) { return *failure; }
        }
        auto frame = receive(request, deadline, cancelled);
        if (auto* captured = std::get_if<CameraFrame>(&frame); captured && network_counters_) {
            // SDK network counters cover the current StartGrabbing/StopGrabbing interval.
            MV_MATCH_INFO_NET_DETECT counters{};
            MV_ALL_MATCH_INFO info{MV_MATCH_TYPE_NET_DETECT, &counters, sizeof(counters)};
            if (MV_CC_GetAllMatchInfo(handle_, &info) == MV_OK) {
                captured->lost_frames = counters.nLostFrameCount;
                if (counters.nLostPacketCount >= 0) { captured->lost_packets = static_cast<std::uint64_t>(counters.nLostPacketCount); }
            }
        }
        if (auto* captured=std::get_if<CameraFrame>(&frame)) {
            captured->received_in_stream=++received_in_stream_;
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
            if (const auto* stop_issue = std::get_if<Diagnostic>(&halted); stop_issue && !std::holds_alternative<Diagnostic>(frame)) { return *stop_issue; }
        }
        return frame;
    }

private:
    Check ensure_open()
    {
        if (open_) { return std::monostate{}; }
        auto opened = open_device();
        if (std::holds_alternative<Diagnostic>(opened)) { shutdown(); }
        return opened;
    }

    Check open_device()
    {
        auto acquired = runtime();
        if (const auto* failure = std::get_if<Diagnostic>(&acquired)) { return *failure; }
        runtime_ = std::get<std::shared_ptr<Runtime>>(std::move(acquired));
        int code;
        if(locator_.method==CameraConnectionMethod::GenTL){
            std::vector<std::string> interfaces;
            auto listed=gentl_devices(*runtime_,locator_.cti_path,interfaces);
            if(auto* e=std::get_if<Diagnostic>(&listed))return *e;
            auto& devices=std::get<std::vector<MV_GENTL_DEV_INFO>>(listed);
            auto i=std::ranges::find_if(devices,[&](const auto& d){return field(d.chInterfaceID)==locator_.interface_id && field(d.chDeviceID)==locator_.device_id;});
            if(i==devices.end())return error(ErrorCode::ResourceNotFound,"CTI 未枚举到已保存的接口和设备。");
            code=MV_CC_CreateHandleByGenTL(&handle_,&*i);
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
            }
            network_counters_=selected.nTLayerType==MV_GIGE_DEVICE || selected.nTLayerType==MV_GENTL_GIGE_DEVICE;
            code=MV_CC_CreateHandle(&handle_,&selected);
        }
        if (code != MV_OK) { return sdk_error(ErrorCode::InvalidResource, "MV_CC_CreateHandle", code); }
        code = MV_CC_OpenDevice(handle_, locator_.role==CameraAccessRole::Exclusive ? MV_ACCESS_Exclusive : locator_.role==CameraAccessRole::MulticastControl ? MV_ACCESS_Control : MV_ACCESS_Monitor, 0);
        if (code != MV_OK) { return sdk_error(ErrorCode::InvalidResource, "MV_CC_OpenDevice", code); }
        open_ = true;
        MVCC_STRINGVALUE actual{};
        if(MV_CC_GetStringValue(handle_,"DeviceSerialNumber",&actual)==MV_OK && actual.chCurValue[0]){
            std::string resolved(actual.chCurValue);
            if(locator_.method!=CameraConnectionMethod::Ip && resolved!=serial_)
                return error(ErrorCode::ResourceVersionMismatch,"物理相机序列号与保存的设备不符。");
            std::lock_guard lock(runtime_->enumeration);
            if(!runtime_->online_serials.insert(resolved).second)return error(ErrorCode::InputUnavailable,"此物理相机已由方案中的另一设备使用。");
            registered_serial_=std::move(resolved);
        }
        if(locator_.role!=CameraAccessRole::Exclusive){
            if(!network_counters_)return error(ErrorCode::MissingCapability,"此设备未报告原生 GigE 组播能力。");
            auto group=camera_ip_number(locator_.multicast_ip);
            if(!group)return error(ErrorCode::InvalidResource,"组播地址无效。");
            MV_TRANSMISSION_TYPE transmission{};transmission.enTransmissionType=MV_GIGE_TRANSTYPE_MULTICAST;
            transmission.nDestIp=*group;transmission.nDestPort=static_cast<unsigned short>(locator_.multicast_port);
            code=MV_GIGE_SetTransmissionType(handle_,&transmission);
            if(code!=MV_OK)return sdk_error(ErrorCode::MissingCapability,"MV_GIGE_SetTransmissionType",code);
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

    Check set_control(const char* feature, const char* automatic, unsigned once,unsigned continuous,
        std::optional<double> value, std::optional<Override>& saved)
    {
        if (!value) { return restore_control(feature, automatic, saved); }
        MVCC_FLOATVALUE range{};
        int code = MV_CC_GetFloatValue(handle_, feature, &range);
        if (code != MV_OK) { return sdk_error(ErrorCode::MissingCapability, feature, code); }
        if (*value < range.fMin || *value > range.fMax) {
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

    Check start(CameraMode mode, const CameraCaptureControls& controls)
    {
        if(locator_.role==CameraAccessRole::MulticastMonitor){
            if(mode==CameraMode::Software || controls.exposure_us || controls.gain)return error(ErrorCode::InputUnavailable,"监听者不能触发相机或修改参数。");
            const auto rc=MV_CC_StartGrabbing(handle_);
            if(rc!=MV_OK)return sdk_error(ErrorCode::InvalidResource,"MV_CC_StartGrabbing",rc);
            grabbing_=true;mode_=mode;controls_=controls;received_in_stream_=0;return std::monostate{};
        }
        if (auto set = set_control("ExposureTime", "ExposureAuto", MV_EXPOSURE_AUTO_MODE_ONCE, MV_EXPOSURE_AUTO_MODE_CONTINUOUS, controls.exposure_us, exposure_);
            auto* issue = std::get_if<Diagnostic>(&set)) { return *issue; }
        if (auto set = set_control("Gain", "GainAuto", MV_GAIN_MODE_ONCE, MV_GAIN_MODE_CONTINUOUS, controls.gain, gain_);
            auto* issue = std::get_if<Diagnostic>(&set)) { return *issue; }
        const bool triggered = mode == CameraMode::Software || mode == CameraMode::Hardware;
        auto setting = set_enum(handle_, "AcquisitionMode", mode == CameraMode::Single ? "SingleFrame" : "Continuous");
        if (auto* failure = std::get_if<Diagnostic>(&setting)) { return *failure; }
        if (triggered) {
            setting = set_enum(handle_, "TriggerSelector", "FrameStart");
            if (auto* failure = std::get_if<Diagnostic>(&setting)) { return *failure; }
        }
        setting = set_enum(handle_, "TriggerMode", triggered ? "On" : "Off");
        if (auto* failure = std::get_if<Diagnostic>(&setting)) { return *failure; }
        if (triggered) {
            const char* line = applied_ && applied_->trigger_line ? applied_->trigger_line->c_str() :
                applied_ && applied_->setup.load_user_set && loaded_line_ ? loaded_line_->c_str() : "Line0";
            setting = set_enum(handle_, "TriggerSource", mode == CameraMode::Hardware ? line : "Software");
            if (auto* failure = std::get_if<Diagnostic>(&setting)) { return *failure; }
        }
        if (mode==CameraMode::Hardware && applied_ && applied_->setup.trigger_delay_us) {
            if (!prior_delay_) {
                MVCC_FLOATVALUE value{};
                const auto rc=MV_CC_GetFloatValue(handle_,"TriggerDelay",&value);
                if (rc!=MV_OK) return sdk_error(ErrorCode::MissingCapability,"TriggerDelay",rc);
                prior_delay_=value.fCurValue;
            }
            const auto rc=MV_CC_SetFloatValue(handle_,"TriggerDelay",static_cast<float>(*applied_->setup.trigger_delay_us));
            if (rc!=MV_OK) return sdk_error(ErrorCode::InvalidResource,"TriggerDelay",rc);
        } else if (prior_delay_) {
            const auto rc=MV_CC_SetFloatValue(handle_,"TriggerDelay",*prior_delay_);
            if (rc!=MV_OK) return sdk_error(ErrorCode::InvalidResource,"TriggerDelay",rc);
            prior_delay_.reset();
        }
        MVCC_ENUMVALUE format{};
        int code = MV_CC_GetEnumValue(handle_, "PixelFormat", &format);
        if (code != MV_OK) { return sdk_error(ErrorCode::InvalidResource, "MV_CC_GetEnumValue(PixelFormat)", code); }
        if (!packed_channels(format.nCurValue)) {
            return error(ErrorCode::UnsupportedPixelFormat, "Configured camera format must be Mono8, RGB8Packed or BGR8Packed.");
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

    template<class Cancelled>
    Result<CameraFrame> receive(const CameraCaptureRequest& request, Clock::time_point deadline, Cancelled cancelled)
    {
        if (cancelled()) { return error(ErrorCode::SourceCancelled, "MVS acquisition cancelled before trigger."); }
        if (Clock::now() >= deadline) { return error(ErrorCode::SourceTimedOut, "MVS acquisition timed out before retrieving a frame."); }
        if (request.mode == CameraMode::Software) {
            const int code = MV_CC_SetCommandValue(handle_, "TriggerSoftware");
            if (code != MV_OK) { return sdk_error(ErrorCode::InvalidResource, "MV_CC_SetCommandValue(TriggerSoftware)", code); }
        }
        BorrowedFrame buffer{handle_};
        int last = MV_OK;
        while (!cancelled()) {
            const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now());
            if (remaining <= 0ms) {
                if (last != MV_OK) { return sdk_error(ErrorCode::SourceTimedOut, "MV_CC_GetImageBuffer", last); }
                return error(ErrorCode::SourceTimedOut, "MVS frame wait timed out.");
            }
            const auto wait = static_cast<unsigned>(std::min(remaining, 25ms).count());
            last = MV_CC_GetImageBuffer(handle_, &buffer.frame, wait);
            if (last == MV_OK) {
                buffer.acquired = true;
                Result<CameraFrame> frame = Clock::now() <= deadline
                    ? mvs_detail::convert_frame(handle_,applied_ ? applied_->setup.profile.bayer : BayerQuality::Balance,request, buffer.frame, frequency_)
                    : Result<CameraFrame>{error(ErrorCode::SourceTimedOut, "MVS delivered a frame after the request deadline.")};
                const int freed = buffer.release();
                if (freed != MV_OK) { return sdk_error(ErrorCode::InvalidResource, "MV_CC_FreeImageBuffer", freed); }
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
        if (open_) {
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
        open_ = grabbing_ = false;
        frequency_.reset();
        applied_.reset();
        prior_delay_.reset(); loaded_line_.reset(); rate_feature_=nullptr;
        if(runtime_ && !registered_serial_.empty()){std::lock_guard lock(runtime_->enumeration);runtime_->online_serials.erase(registered_serial_);registered_serial_.clear();}
        runtime_.reset();
        if (close_failure_.first == MV_OK && first.first != MV_OK) { close_failure_ = first; }
        return first;
    }

    std::string serial_, registered_serial_;
    CameraLocator locator_;
    std::shared_ptr<Runtime> runtime_;
    std::mutex acquisition_;
    mutable std::mutex mutex_;
    std::atomic<std::uint64_t> close_generation_{};
    void* handle_{};
    std::atomic_bool open_{};
    bool grabbing_{};
    bool network_counters_{};
    std::uint64_t received_in_stream_{};
    std::optional<float> prior_delay_;
    std::optional<std::string> loaded_line_;
    const char* rate_feature_{};
    std::optional<double> actual_rate_;
    Clock::time_point next_rate_read_{};
    CameraMode mode_{CameraMode::Single};
    CameraCaptureControls controls_{};
    std::optional<CameraBaseSettings> applied_{};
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
    for (const auto& device : std::get<std::vector<MV_CC_DEVICE_INFO>>(list)) {
        if (auto item = describe(device)) { result.devices.push_back(std::move(*item)); }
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
    if (serial.empty() || serial.find('\0') != serial.npos || !is_valid_utf8(serial)) {
        return error(ErrorCode::InvalidResource, "MVS requires a nonempty UTF-8 serial without embedded NUL bytes.");
    }
    return std::shared_ptr<CameraDevice>{std::make_shared<MvsCamera>(serial,locator)};
}
#else
Result<MvsCameraInventory> query_mvs_cameras()
{ return Diagnostic{ErrorCode::MissingCapability, Severity::Error, {}, "MVS camera support is disabled in this build."}; }

Result<MvsCameraInventory> query_gentl_cameras(const std::string&,const std::filesystem::path&){return query_mvs_cameras();}
Result<std::shared_ptr<CameraDevice>> open_mvs_camera(std::string_view,const CameraLocator&)
{ return Diagnostic{ErrorCode::MissingCapability, Severity::Error, {}, "MVS camera support is disabled in this build."}; }
#endif
} // namespace visionpro::infrastructure
