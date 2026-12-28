#include "camera_profile_codec.hpp"
#include <visionpro/core/schema_id_factory.hpp>
#include <visionpro/core/text.hpp>
#include <algorithm>
#include <charconv>
#include <cmath>
#include <set>
#include <climits>

namespace visionpro::infrastructure {
namespace {
using namespace core;
template<class I> I key(std::string_view s) {return std::get<I>(SchemaIdFactory::parse<I>(s));}
using F=BasicFieldValue<ValueDomain::Config>;
using D=DataType; using V=ConfigValue;
Diagnostic invalid(std::string text){return {ErrorCode::ConstraintViolation,Severity::Error,{},std::move(text)};}
const D& group_type() {
    static const auto t=std::get<D>(D::record(key<SchemaId>("visionpro.camera.favorites"),1,
        {{key<FieldId>("name"),D::string()},{key<FieldId>("features"),D::list(D::string())}}));
    return t;
}
const D& setting_type() {
    static const auto t=std::get<D>(D::record(key<SchemaId>("visionpro.camera.property"),1,{
        {key<FieldId>("name"),D::string()},{key<FieldId>("flag"),D::optional(D::boolean())},
        {key<FieldId>("number"),D::optional(D::real())},{key<FieldId>("choice"),D::optional(D::string())}}));return t;
}
const D& line_type() {
    static const auto t=std::get<D>(D::record(key<SchemaId>("visionpro.camera.line"),1,{
        {key<FieldId>("id"),D::string()}, {key<FieldId>("mode"),D::optional(D::integer())},
        {key<FieldId>("source"),D::optional(D::integer())}, {key<FieldId>("inverted"),D::optional(D::boolean())}}));
    return t;
}
const D& light_type() {
    static const auto t=std::get<D>(D::record(key<SchemaId>("visionpro.camera.light"),1,{
        {key<FieldId>("enabled"),D::optional(D::boolean())}, {key<FieldId>("mode"),D::optional(D::integer())},
        {key<FieldId>("delay_us"),D::optional(D::real())}, {key<FieldId>("duration_us"),D::optional(D::real())},
        {key<FieldId>("advance_us"),D::optional(D::real())}}));
    return t;
}
bool clean(std::string_view s){return s.find('\0')==s.npos && is_valid_utf8(s);}
bool valid_line_id(std::string_view id) {
    return !id.empty() && clean(id) && id.front()!=' ' && id.back()!=' ' &&
        std::ranges::none_of(id,[](unsigned char c){return c<32 || c==127;});
}
Result<std::monostate> validate_controls(const CameraDeviceControls& controls) {
    if (controls.active_high.has_value()!=controls.active_line.has_value() ||
        (controls.active_line && !valid_line_id(*controls.active_line)))
        return invalid("相机有效电平必须同时指定所属线路。");
    std::set<std::string> ids;
    for (const auto& line:controls.lines) {
        if (!valid_line_id(line.id) || !ids.insert(line.id).second)
            return invalid("相机线路标识无效或重复。");
        if (!line.mode && !line.source && !line.inverted)
            return invalid("相机线路缺少配置项。");
        if ((line.mode && static_cast<unsigned>(*line.mode)>1) ||
            (line.source && static_cast<unsigned>(*line.source)>1))
            return invalid("相机线路模式或输出源无效。");
    }
    const auto& light=controls.light;
    if (light.mode && static_cast<unsigned>(*light.mode)>1) return invalid("相机光源模式无效。");
    for (const auto value:{light.delay_us,light.duration_us,light.advance_us})
        if (value && (!std::isfinite(*value) || *value<0)) return invalid("光源时间必须为非负有限数值。");
    return std::monostate{};
}
Result<std::monostate> validate(const CameraProfile& p) {
    const auto& l=p.locator;
    if(static_cast<unsigned>(l.method)>2 || static_cast<unsigned>(l.role)>2 || static_cast<unsigned>(p.bayer)>3 ||
       static_cast<unsigned>(p.category)>2 || p.load_wait_ms>INT_MAX || p.buffer_capacity>INT_MAX) return invalid("相机配置选项或容量无效。");
    if(l.method==CameraConnectionMethod::Ip && (!camera_ip_number(l.local_ip) || !camera_ip_number(l.camera_ip)))
        return invalid("跨网段连接需要本机网卡和相机的 IPv4 地址。");
    if(l.method==CameraConnectionMethod::GenTL && (l.cti_path.empty() || l.interface_id.empty() || l.device_id.empty()))
        return invalid("请选择 CTI 文件、接口和设备。");
    for(auto* value:{&l.local_ip,&l.camera_ip,&l.cti_path,&l.interface_id,&l.device_id,&l.multicast_ip}) if(!clean(*value))return invalid("相机定位文本无效。");
    if(l.role!=CameraAccessRole::Exclusive) {
        auto ip=camera_ip_number(l.multicast_ip);
        if (!ip || (*ip>>28)!=14 || !l.multicast_port || l.multicast_port>65535) return invalid("请选择有效的 IPv4 组播组和端口。");
    }
    std::set<std::string> groups,features,settings;
    for(const auto& g:p.favorites) {
        if(g.name.empty() || !clean(g.name) || !groups.insert(g.name).second) return invalid("收藏组名称为空或重复。");
        for(const auto& name:g.features) if(name.empty()||!clean(name)||!features.insert(name).second) return invalid("同一属性只能出现在一个收藏组。");
    }
    for(const auto& s:p.settings) {
        if(s.key.empty()|| !clean(s.key)|| !settings.insert(s.key).second) return invalid("相机属性名称为空或重复。");
        if(s.key=="LineTriggerSoftware") return invalid("手动输出命令不能作为相机属性保存。");
        if(auto v=std::get_if<double>(&s.value);v && !std::isfinite(*v))return invalid("相机属性数值无效。");
        if(auto v=std::get_if<std::string>(&s.value);v && !clean(*v))return invalid("相机属性选项无效。");
    }
    return validate_controls(p.controls);
}
V str(std::string_view s){return std::get<V>(V::string(s));}
void encode_controls(std::vector<F>& fields,const CameraDeviceControls& controls) {
    const auto option=[](const auto& v) {return v ? V::some(V::integer(static_cast<int>(*v))) : V::none(D::integer());};
    const auto flag=[](std::optional<bool> v) {return v ? V::some(V::boolean(*v)) : V::none(D::boolean());};
    const auto real=[](std::optional<double> v) {return v ? V::some(std::get<V>(V::real(*v))) : V::none(D::real());};
    std::vector<V> lines;
    for (const auto& line:controls.lines) {
        lines.push_back(std::get<V>(V::record(line_type(),{
            {key<FieldId>("id"),str(line.id)}, {key<FieldId>("mode"),option(line.mode)},
            {key<FieldId>("source"),option(line.source)}, {key<FieldId>("inverted"),flag(line.inverted)}})));
    }
    fields.push_back({key<FieldId>("lines"),std::get<V>(V::list(line_type(),lines))});
    fields.push_back({key<FieldId>("active_high"),flag(controls.active_high)});
    fields.push_back({key<FieldId>("active_line"),controls.active_line ? V::some(str(*controls.active_line)) : V::none(D::string())});
    const auto& light=controls.light;
    fields.push_back({key<FieldId>("light"),std::get<V>(V::record(light_type(),{
        {key<FieldId>("enabled"),flag(light.enabled)}, {key<FieldId>("mode"),option(light.mode)},
        {key<FieldId>("delay_us"),real(light.delay_us)}, {key<FieldId>("duration_us"),real(light.duration_us)},
        {key<FieldId>("advance_us"),real(light.advance_us)}}))});
}
Result<std::monostate> decode_controls(const V& profile,CameraDeviceControls& controls) {
    const auto option=[]<class E>(const V& row,const char* name,std::optional<E>& result) {
        if (const auto* value=row.field(key<FieldId>(name))->optional_value()) {
            const auto number=*value->as_int64();
            if (number<0 || number>1) return false;
            result=static_cast<E>(number);
        }
        return true;
    };
    for (const auto& row:*profile.field(key<FieldId>("lines"))->elements()) {
        CameraLineSettings line{*row.field(key<FieldId>("id"))->as_string()};
        if (!option(row,"mode",line.mode) || !option(row,"source",line.source))
            return invalid("相机线路模式或输出源无效。");
        if (const auto* v=row.field(key<FieldId>("inverted"))->optional_value()) line.inverted=*v->as_bool();
        controls.lines.push_back(std::move(line));
    }
    if (const auto* v=profile.field(key<FieldId>("active_high"))->optional_value()) controls.active_high=*v->as_bool();
    if (const auto* v=profile.field(key<FieldId>("active_line"))->optional_value()) controls.active_line=*v->as_string();
    const auto& row=*profile.field(key<FieldId>("light"));
    auto& light=controls.light;
    if (!option(row,"mode",light.mode)) return invalid("相机光源模式无效。");
    if (const auto* v=row.field(key<FieldId>("enabled"))->optional_value()) light.enabled=*v->as_bool();
    if (const auto* v=row.field(key<FieldId>("delay_us"))->optional_value()) light.delay_us=*v->as_float64();
    if (const auto* v=row.field(key<FieldId>("duration_us"))->optional_value()) light.duration_us=*v->as_float64();
    if (const auto* v=row.field(key<FieldId>("advance_us"))->optional_value()) light.advance_us=*v->as_float64();
    return std::monostate{};
}
}
std::optional<unsigned> camera_ip_number(std::string_view s) {
    unsigned result=0;
    for(int i=0;i<4;++i) {
        auto dot=s.find('.');
        if((dot==s.npos)!=(i==3))return {};
        auto part=s.substr(0,dot); unsigned n=0;
        const auto conv=std::from_chars(part.data(),part.data()+part.size(),n);
        if(conv.ec!=std::errc{}||conv.ptr!=part.data()+part.size()||part.size()>3||n>255)return {};
        result=(result<<8)|n;
        if(i!=3)s.remove_prefix(dot+1);
    }
    return result;
}
const D& camera_profile_type(bool controls) {
    static const auto legacy=[] {
        std::vector<FieldSchema> f;
        for(const char* k:{"method","role","port","bayer","capacity","wait"})f.push_back({key<FieldId>(k),D::integer()});
        for(const char* k:{"local_ip","camera_ip","cti","interface","device","multicast"})f.push_back({key<FieldId>(k),D::string()});
        f.push_back({key<FieldId>("groups"),D::list(group_type())});f.push_back({key<FieldId>("properties"),D::list(setting_type())});
        return std::get<D>(D::record(key<SchemaId>("visionpro.camera.profile"),1,f));
    }();
    if (!controls) return legacy;
    static const auto current=[] {
        auto f=legacy.fields();
        f.insert(f.end(),{
            {key<FieldId>("category"),D::integer()}, {key<FieldId>("lines"),D::list(line_type())},
            {key<FieldId>("active_high"),D::optional(D::boolean())}, {key<FieldId>("active_line"),D::optional(D::string())},
            {key<FieldId>("light"),light_type()}});
        return std::get<D>(D::record(key<SchemaId>("visionpro.camera.profile"),2,f));
    }();
    return current;
}
Result<V> encode_camera_profile(const CameraProfile& p) {
    auto ok=validate(p);if(auto d=std::get_if<Diagnostic>(&ok))return *d;
    const auto& l=p.locator;std::vector<F> f;
    auto number=[&](const char* k,unsigned v){f.push_back({key<FieldId>(k),V::integer(v)});};
    auto string=[&](const char* k,const std::string& v){f.push_back({key<FieldId>(k),str(v)});};
    number("method",unsigned(l.method));number("role",unsigned(l.role));number("port",l.multicast_port);
    number("bayer",unsigned(p.bayer));number("capacity",p.buffer_capacity);number("wait",p.load_wait_ms);
    string("local_ip",l.local_ip);string("camera_ip",l.camera_ip);string("cti",l.cti_path);
    string("interface",l.interface_id);string("device",l.device_id);string("multicast",l.multicast_ip);
    std::vector<V> groups,settings;
    for(const auto& g:p.favorites) {
        std::vector<V> names;for(const auto& name:g.features)names.push_back(str(name));
        groups.push_back(std::get<V>(V::record(group_type(),{{key<FieldId>("name"),str(g.name)},
            {key<FieldId>("features"),std::get<V>(V::list(D::string(),names))}})));
    }
    for(const auto& s:p.settings){
        auto flag=V::none(D::boolean()),num=V::none(D::real()),choice=V::none(D::string());
        if(auto b=std::get_if<bool>(&s.value))flag=V::some(V::boolean(*b));
        else if(auto d=std::get_if<double>(&s.value))num=V::some(std::get<V>(V::real(*d)));
        else choice=V::some(str(std::get<std::string>(s.value)));
        settings.push_back(std::get<V>(V::record(setting_type(),{{key<FieldId>("name"),str(s.key)},
            {key<FieldId>("flag"),flag},{key<FieldId>("number"),num},{key<FieldId>("choice"),choice}})));
    }
    f.push_back({key<FieldId>("groups"),std::get<V>(V::list(group_type(),groups))});
    f.push_back({key<FieldId>("properties"),std::get<V>(V::list(setting_type(),settings))});
    const bool controls=p.category!=CameraCategory::Area || p.controls!=CameraDeviceControls{};
    if (controls) {
        number("category",static_cast<unsigned>(p.category));
        encode_controls(f,p.controls);
    }
    return V::record(camera_profile_type(controls),f);
}
Result<CameraProfile> decode_camera_profile(const V& v) {
    const bool controls=v.type()==camera_profile_type(true);
    if (!controls && v.type()!=camera_profile_type(false))
        return invalid("不支持的相机参数记录版本或结构。");
    CameraProfile p;auto& l=p.locator;
    const auto field=[&](const char* k)->const V& {return *v.field(key<FieldId>(k));};
    const auto n=[&](const char* k){return *field(k).as_int64();};
    for(auto k:{"method","role","port","bayer","capacity","wait"})if(n(k)<0||n(k)>INT_MAX)return invalid("相机配置数字超出范围。");
    l.method=static_cast<CameraConnectionMethod>(n("method"));l.role=static_cast<CameraAccessRole>(n("role"));l.multicast_port=unsigned(n("port"));
    p.bayer=static_cast<BayerQuality>(n("bayer"));p.buffer_capacity=unsigned(n("capacity"));p.load_wait_ms=unsigned(n("wait"));
    l.local_ip=*field("local_ip").as_string();l.camera_ip=*field("camera_ip").as_string();
    l.cti_path=*field("cti").as_string();l.interface_id=*field("interface").as_string();l.device_id=*field("device").as_string();
    l.multicast_ip=*field("multicast").as_string();
    for(const auto& g:*field("groups").elements()){
        CameraFavoriteGroup group{*g.field(key<FieldId>("name"))->as_string()};
        for(const auto& k:*g.field(key<FieldId>("features"))->elements())group.features.push_back(*k.as_string());
        p.favorites.push_back(std::move(group));
    }
    for(const auto& row:*field("properties").elements()){
        const auto b=row.field(key<FieldId>("flag"))->optional_value(),d=row.field(key<FieldId>("number"))->optional_value(),s=row.field(key<FieldId>("choice"))->optional_value();
        if(static_cast<int>(!!b)+static_cast<int>(!!d)+static_cast<int>(!!s)!=1)return invalid("相机属性只可有一个类型值。");
        CameraFeatureValue value=b ? CameraFeatureValue{*b->as_bool()} : d ? CameraFeatureValue{*d->as_float64()} : CameraFeatureValue{*s->as_string()};
        p.settings.push_back({*row.field(key<FieldId>("name"))->as_string(),std::move(value)});
    }
    if (controls) {
        if (n("category")<0 || n("category")>2) return invalid("相机类型无效。");
        p.category=static_cast<CameraCategory>(n("category"));
        auto result=decode_controls(v,p.controls);
        if (auto d=std::get_if<Diagnostic>(&result)) return *d;
    }
    auto ok=validate(p);if(auto d=std::get_if<Diagnostic>(&ok))return *d;return p;
}
std::vector<CameraFeature> simulated_camera_features(){
    return {
      {"AutoGainLowerLimit","连续增益下限","dB",-12.0,true,-12,48},{"AutoGainUpperLimit","连续增益上限","dB",48.0,true,-12,48},
      {"GammaEnable","启用 Gamma","",false,true},{"GammaSelector","Gamma 模式","",std::string("User"),true,{},{},{"User","sRGB"}},
      {"Gamma","Gamma","",1.0,true,0,4},{"AcquisitionLineRate","目标行频","Hz",1000.0,true,1,100000},
      {"ResultingLineRate","实际行频","Hz",1000.0,false},
      {"LineSelector","IO 线","",std::string("Line0"),true,{},{},{"Line0","Line1","Line2"}},
      {"LineMode","IO 模式","",std::string("Input"),true,{},{},{"Input","Strobe"}},
      {"LineSource","输出源","",std::string("Off"),true,{},{},{"Off","SoftwareTrigger"}},
      {"LineInverter","反相输出","",false,true},{"ActiveHigh","高电平有效","",true,true},
      {"LightEnable","光源使能","",false,true},{"LightMode","光源模式","",std::string("Constant"),true,{},{},{"Strobe","Constant"}},
      {"LightDelay","光源延迟","µs",0.0,true,0,1000000},{"LightDuration","持续时间","µs",0.0,true,0,1000000},
      {"LightAdvance","提前点亮","µs",0.0,true,0,1000000}};
}
}
