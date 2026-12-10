#include <visionpro/infrastructure/simulated_controller.hpp>
#include <visionpro/core/schema_id_factory.hpp>
#include <visionpro/workflow/model.hpp>
#include <algorithm>
#include <array>
namespace visionpro::infrastructure {
std::span<const ControllerModel> controller_models()
{
    using L=ControllerLight;
    // VM 4.4.3 Lite, table 5-5 and pp. 115–117. Input and output counts are simulated.
    static constexpr ControllerModel models[]{
        {"VC2000/2100",true,true,true,false,true,4,L::State},
        {"VC3000H/X",true,true,true,false,true,4,L::Timed,true},
        {"VC3000",true,true,true,true,false,0,L::None},
        {"VC3000 IO",true,true,true,true,true,0,L::None},
        {"VC3000 Light",true,false,true,false,true,4,L::Timed,true},
        {"VC4000",true,true,true,false,true,4,L::Timed},
        {"VC5000",false,true,true,true,true,8,L::State},
        {"VB2200",true,true,true,false,true,1,L::State},
        {"VB2230",true,true,true,false,true,2,L::State},
        {"VT2000",true,true,true,false,true,0,L::None},
        {"VT3000",true,true,true,false,false,0,L::None},
        {"HKR",true,false,false,false,false,16,L::Brightness},
        {"DPS2",true,false,false,false,false,4,L::Brightness},
        {"MV-AP1024-2T",true,false,false,false,false,4,L::Brightness},
        {"MV-LEVD-125-4-SY",true,false,false,false,false,4,L::Brightness},
        {"MV-LEVD-200-6-SY",true,false,false,false,false,6,L::Brightness}
    };
    return models;
}
const ControllerModel* controller_model(std::string_view name)
{
    const auto models=controller_models();
    const auto found=std::ranges::find(models,name,&ControllerModel::name);
    return found==models.end()?nullptr:&*found;
}
namespace {
using namespace core;
template<class Id> Id key(std::string_view s){return std::get<Id>(SchemaIdFactory::parse<Id>(s));}
using Field=BasicFieldValue<ValueDomain::Config>;
const DataType& channel_type(){
    static const auto type=[]{
        std::vector<FieldSchema> fields;
        for(auto name:{"condition","delay","duration","interval","brightness","light_duration"})
            fields.push_back({key<FieldId>(name),DataType::integer()});
        for(auto name:{"active_high","falling_light","normally_on"})
            fields.push_back({key<FieldId>(name),DataType::boolean()});
        fields.push_back({key<FieldId>("source_node"),DataType::string()});
        return std::get<DataType>(DataType::record(key<SchemaId>("visionpro.controller.channel"),1,fields));
    }();
    return type;
}
const DataType& legacy_settings_type(){
    static const auto type=std::get<DataType>(DataType::record(key<SchemaId>("visionpro.controller.settings"),1,{
        {key<FieldId>("use"),DataType::integer()},{key<FieldId>("poll"),DataType::boolean()},
        {key<FieldId>("poll_us"),DataType::integer()},{key<FieldId>("channels"),DataType::list(channel_type())}}));
    return type;
}
const DataType& settings_type(){
    static const auto type=std::get<DataType>(DataType::record(key<SchemaId>("visionpro.controller.settings"),2,{
        {key<FieldId>("model"),DataType::string()},{key<FieldId>("inputs"),DataType::integer()},
        {key<FieldId>("outputs"),DataType::integer()},{key<FieldId>("pnp"),DataType::boolean()},
        {key<FieldId>("poll"),DataType::boolean()},{key<FieldId>("poll_us"),DataType::integer()},
        {key<FieldId>("channels"),DataType::list(channel_type())}}));
    return type;
}
Diagnostic invalid(){return {ErrorCode::InvalidResource,Severity::Error,{},"控制器的能力、通道或时间设置无效。"};}
bool valid(const ControllerSettings& s) {
    return s.input_count<=16 && s.output_count<=16 && s.poll_us && s.poll_us<=60'000'000 && s.channels.size()<=16 &&
        std::ranges::all_of(s.channels,[](const auto& c){return c.condition<=OutputCondition::Ng && c.brightness<=255 &&
            c.delay_ms<=60000 && c.duration_ms<=60000 && c.interval_ms<=60000 && c.light_duration_ms<=60000;});
}
}
std::vector<std::string> controller_issues(const ControllerSettings& s,const workflow::Solution* draft)
{
    std::vector<std::string> issues;
    const auto* model=controller_model(s.model);
    if(!model) {
        issues.push_back((s.model.empty()?std::string("未指定控制器型号"):std::string("未知控制器型号 ")+s.model)+
            "。请核对原有模拟输入 "+std::to_string(s.input_count)+" 路、输出 "+std::to_string(s.output_count)+" 路"+
            (s.legacy_light_count?"、光源 "+std::to_string(*s.legacy_light_count)+" 路":"")+"及各通道配置后选型。");
    }
    if(!valid(s)) issues.emplace_back("模拟通道数或时间设置超出范围。");
    if(model) {
        if((s.input_count!=0)!=model->inputs) issues.emplace_back("请按型号设置模拟输入路数。");
        if((s.output_count!=0)!=model->outputs) issues.emplace_back("请按型号设置模拟输出路数。");
        if(!model->inputs && s.poll) issues.emplace_back("该型号没有 IO 输入，请关闭输入轮询。");
        if(s.pnp && !model->polarity) issues.emplace_back("该型号没有 NPN/PNP 输出极性选项。");
        if(s.channels.size()!=std::max(s.output_count,model->lights)) issues.emplace_back("输出及光源通道清单与所选型号和模拟路数不一致。");
    }
    for(std::size_t i=0;i<s.channels.size();++i) {
        const auto& c=s.channels[i];
        const auto prefix="通道 "+std::to_string(i+1)+" · ";
        if(!model && c!=ControllerChannel{}) issues.push_back(prefix+"原配置含自定义输出或光源参数。");
        const auto output=i<s.output_count && (!model || model->outputs);
        if(!output && (c.condition!=OutputCondition::Manual || !c.source_node.empty() || !c.active_high || c.delay_ms ||
                c.duration_ms!=ControllerChannel{}.duration_ms || c.interval_ms))
            issues.push_back(prefix+"已设置的 IO 输出超出范围。");
        if(output) {
            if(c.condition!=OutputCondition::Manual && c.source_node.empty()) issues.push_back(prefix+"请绑定 OK/NG 的判定模块，或改为手动。");
            else if(draft && !c.source_node.empty() && !std::ranges::any_of(draft->workflows,[&](const auto& f){
                return std::ranges::any_of(f.nodes,[&](const auto& n){return controller_node_key(f.id,n.id)==c.source_node;});
            })) issues.push_back(prefix+"判定来源模块已移除，请重新绑定。");
        }
        if(!model) continue;
        if(output && !model->output_interval && c.interval_ms) issues.push_back(prefix+"该型号没有输出发送间隔。");
        const auto light=i<model->lights?model->light:ControllerLight::None;
        if((light==ControllerLight::None && c.brightness) || (light<ControllerLight::State && c.light_normally_on) ||
            (light!=ControllerLight::Timed && (c.falling_light_edge || c.light_duration_ms!=ControllerChannel{}.light_duration_ms)))
            issues.push_back(prefix+"已有光源参数超出所选型号的能力。");
    }
    return issues;
}
core::Result<ConfigValue> controller_config(const ControllerSettings& settings)
{
    const auto issues=controller_issues(settings);
    if(!issues.empty()) return Diagnostic{ErrorCode::InvalidResource,Severity::Error,{},issues.front()};
    std::vector<ConfigValue> channels;
    for(const auto& c:settings.channels) {
        const auto number=[](const char* name,unsigned v){return Field{key<FieldId>(name),ConfigValue::integer(v)};};
        const auto flag=[](const char* name,bool v){return Field{key<FieldId>(name),ConfigValue::boolean(v)};};
        channels.push_back(std::get<ConfigValue>(ConfigValue::record(channel_type(),{
            number("condition",static_cast<unsigned>(c.condition)),number("delay",c.delay_ms),number("duration",c.duration_ms),
            number("interval",c.interval_ms),number("brightness",c.brightness),number("light_duration",c.light_duration_ms),
            flag("active_high",c.active_high),flag("falling_light",c.falling_light_edge),flag("normally_on",c.light_normally_on),{key<FieldId>("source_node"),std::get<ConfigValue>(ConfigValue::string(c.source_node))}})));
    }
    return ConfigValue::record(settings_type(),{{key<FieldId>("model"),std::get<ConfigValue>(ConfigValue::string(settings.model))},
        {key<FieldId>("inputs"),ConfigValue::integer(settings.input_count)},{key<FieldId>("outputs"),ConfigValue::integer(settings.output_count)},
        {key<FieldId>("pnp"),ConfigValue::boolean(settings.pnp)},
        {key<FieldId>("poll"),ConfigValue::boolean(settings.poll)},{key<FieldId>("poll_us"),ConfigValue::integer(settings.poll_us)},
        {key<FieldId>("channels"),std::get<ConfigValue>(ConfigValue::list(channel_type(),channels))}});
}
core::Result<ControllerSettings> controller_settings(const ConfigValue& v)
{
    const bool legacy=v.type()==legacy_settings_type();
    if(!legacy && v.type()!=settings_type()) return invalid();
    const auto number=[](const ConfigValue& o,const char* n){return *o.field(key<FieldId>(n))->as_int64();};
    const auto flag=[](const ConfigValue& o,const char* n){return *o.field(key<FieldId>(n))->as_bool();};
    ControllerSettings s;
    const auto interval=number(v,"poll_us");
    if(interval<=0 || interval>60'000'000) return invalid();
    s.poll=flag(v,"poll"); s.poll_us=static_cast<unsigned>(interval); s.channels.clear();
    for(const auto& obj:*v.field(key<FieldId>("channels"))->elements()){
        const auto condition=number(obj,"condition");
        if(condition<0 || condition>2) return invalid();
        for(auto n:{"delay","duration","interval","brightness","light_duration"}) if(number(obj,n)<0 || number(obj,n)>60000) return invalid();
        s.channels.push_back({static_cast<OutputCondition>(condition),flag(obj,"active_high"),flag(obj,"falling_light"),flag(obj,"normally_on"),
            static_cast<unsigned>(number(obj,"delay")),static_cast<unsigned>(number(obj,"duration")),static_cast<unsigned>(number(obj,"interval")),
            static_cast<unsigned>(number(obj,"brightness")),static_cast<unsigned>(number(obj,"light_duration")),*obj.field(key<FieldId>("source_node"))->as_string()});
    }
    if(legacy){
        const auto use=number(v,"use");
        if(use<0 || use>2 || s.channels.empty()) return invalid();
        s.input_count=s.output_count=use==2?0u:static_cast<unsigned>(s.channels.size());
        s.legacy_light_count=use==1?0u:static_cast<unsigned>(s.channels.size());
    } else {
        const auto inputs=number(v,"inputs"),outputs=number(v,"outputs");
        if(inputs<0 || inputs>16 || outputs<0 || outputs>16) return invalid();
        s.model=*v.field(key<FieldId>("model"))->as_string(); s.pnp=flag(v,"pnp");
        s.input_count=static_cast<unsigned>(inputs);s.output_count=static_cast<unsigned>(outputs);
    }
    if(!valid(s)) return invalid();
    return s;
}
SimulatedController::SimulatedController(ControllerSettings settings):settings_(std::move(settings)),inputs_(settings_.input_count),available_(settings_.output_count){}
void SimulatedController::connect(){
    std::lock_guard lock(mutex_); if(online_) return;
    online_=true; sample_.clear(); next_poll_=Clock::now(); pending_.clear(); history_.clear();
    std::ranges::fill(available_,next_poll_);
    const auto* model=controller_model(settings_.model);
    if(model){
        light_triggers_.assign(model->lights,0);light_levels_.resize(model->lights);
        for(unsigned i=0;i<model->lights;++i){
            const auto& c=settings_.channels[i];
            light_levels_[i]=(model->light==ControllerLight::Brightness || c.light_normally_on)?c.brightness:0;
        }
    }
}
void SimulatedController::disconnect(){std::lock_guard lock(mutex_);online_=false;pending_.clear();sample_.clear();}
void SimulatedController::advance(Clock::time_point now){
    while(!pending_.empty() && pending_.front().time<=now){
        const auto& change=pending_.front();
        if(change.light) light_levels_[change.channel-1]=change.value;
        history_.push_back(change); pending_.pop_front();
        if(history_.size()>256) history_.pop_front();
    }
}
bool SimulatedController::set_input(unsigned channel,bool high){
    std::lock_guard lock(mutex_);
    if(!online_ || !channel || channel>inputs_.size()) return false;
    const auto i=channel-1;const bool old=inputs_[i]!=0;inputs_[i]=high;
    if(old!=high && i<light_triggers_.size()) light_edge(i,high);
    return true;
}
void SimulatedController::light_edge(unsigned i,bool high)
{
    const auto* model=controller_model(settings_.model);
    if(model->light<ControllerLight::State || (light_triggers_[i]!=0)==high) return;
    light_triggers_[i]=high;
    const auto& c=settings_.channels[i];
    const auto now=Clock::now();advance(now);
    if(model->light==ControllerLight::State) {
        pending_.push_back({now,i+1,true,high!=c.light_normally_on?c.brightness:0u});
    } else if(high!=c.falling_light_edge) {
        pending_.push_back({now,i+1,true,c.light_normally_on?0u:c.brightness});
        pending_.push_back({now+std::chrono::milliseconds(c.light_duration_ms),i+1,true,c.light_normally_on?c.brightness:0u});
    }
    std::ranges::stable_sort(pending_,{},&ControllerTransition::time);
}
bool SimulatedController::set_light_trigger(unsigned channel,bool high)
{
    std::lock_guard lock(mutex_);
    if(!online_ || !channel || channel>light_triggers_.size() || controller_model(settings_.model)->light<ControllerLight::State) return false;
    light_edge(channel-1,high);
    return true;
}
std::vector<unsigned> SimulatedController::light_levels()
{
    std::lock_guard lock(mutex_);
    if(!online_) return {};
    advance(Clock::now());return light_levels_;
}
std::optional<std::vector<std::uint8_t>> SimulatedController::input_levels() const
{
    std::lock_guard lock(mutex_);
    if(!online_) return {};
    return inputs_;
}
std::optional<std::vector<std::uint8_t>> SimulatedController::next_input(){
    std::lock_guard lock(mutex_);const auto now=Clock::now();advance(now);
    if(!online_ || !settings_.poll || inputs_.empty() || now<next_poll_) return {};
    next_poll_=now+std::chrono::microseconds(settings_.poll_us);
    if(sample_==inputs_) return {};
    sample_=inputs_;return sample_;
}
void SimulatedController::pulse(unsigned i,Clock::time_point now){
    const auto& c=settings_.channels[i];
    const auto start=std::max(available_[i],now+std::chrono::milliseconds(c.delay_ms));
    const auto end=start+std::chrono::milliseconds(c.duration_ms);
    available_[i]=end+std::chrono::milliseconds(c.interval_ms);
    pending_.push_back({start,i+1,false,c.active_high});pending_.push_back({end,i+1,false,!c.active_high});
}
void SimulatedController::inspection_result(bool ok,std::string_view node){
    std::lock_guard lock(mutex_);if(!online_ || node.empty()) return;
    const auto now=Clock::now();advance(now);
    for(unsigned i=0;i<settings_.output_count;++i) if(settings_.channels[i].condition==(ok?OutputCondition::Ok:OutputCondition::Ng) && settings_.channels[i].source_node==node) pulse(i,now);
    std::ranges::stable_sort(pending_,{},&ControllerTransition::time);
}
bool SimulatedController::ingest_output(std::span<const std::uint8_t> values){
    std::lock_guard lock(mutex_);
    const bool light=settings_.output_count==0;
    const auto* model=controller_model(settings_.model);
    if(!online_ || !model || values.size()!=(light?model->lights:settings_.output_count) || (!light &&
        std::ranges::any_of(values,[](auto v){return v>1;}))) return false;
    const auto now=Clock::now();advance(now);
    for(unsigned i=0;i<values.size();++i) pending_.push_back({now,i+1,light,values[i]});
    std::ranges::stable_sort(pending_,{},&ControllerTransition::time); return true;
}
std::vector<ControllerTransition> SimulatedController::transitions(){
    std::lock_guard lock(mutex_);advance(Clock::now());return {history_.begin(),history_.end()};
}
}
