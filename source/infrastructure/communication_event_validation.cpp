#include <visionpro/infrastructure/communication_event_validation.hpp>
#include <visionpro/infrastructure/communication.hpp>
#include <visionpro/core/text.hpp>

#include <visionpro/core/send_pattern.hpp>
#include <algorithm>
#include <bit>
#include <cmath>
#include <charconv>

namespace visionpro::infrastructure {

core::Result<std::vector<core::DataFieldValue>> parse_event_fields(const workflow::DelimitedEventText& parser, std::string_view body)
{
    using namespace core;
    const auto error = [](std::string message) { return Diagnostic{ErrorCode::InvalidValue,Severity::Error,{},std::move(message)}; };
    if (parser.delimiter.empty() || !is_valid_utf8(parser.delimiter) || parser.columns.empty()) {
        return error("请先设置非空的 UTF-8 分隔符和解析字段。");
    }
    std::vector<DataFieldValue> values;
    for (std::size_t i=0; i<parser.columns.size(); ++i) {
        const auto& column=parser.columns[i];
        const auto label="第 "+std::to_string(i+1)+" 列「"+column.name+"」";
        const auto end=body.find(parser.delimiter);
        auto cell=body.substr(0,end);
        if (!is_valid_utf8(cell)) { return error(label+"不是有效 UTF-8。"); }
        if (column.type==workflow::EventColumnType::Text) {
            auto value=DataValue::string(cell);
            if (auto* f=std::get_if<Diagnostic>(&value)) { return *f; }
            values.push_back({column.id,std::get<DataValue>(std::move(value))});
        } else if (column.type==workflow::EventColumnType::Float64) {
            if (cell.starts_with('+')) {
                cell.remove_prefix(1);
                if (cell.starts_with('-')) return error(label+"不是有效的小数。");
            }
            if (cell.empty()) return error(label+"缺少小数。");
            double number{};
            const auto parsed=std::from_chars(cell.data(),cell.data()+cell.size(),number);
            if (parsed.ec != std::errc{} || parsed.ptr != cell.data()+cell.size() || !std::isfinite(number)) {
                return error(label+"不是有效的有限小数。");
            }
            values.push_back({column.id,std::get<DataValue>(DataValue::real(number))});
        } else {
            if (cell.starts_with('+')) {
                cell.remove_prefix(1);
                if (cell.starts_with('-')) { return error(label+"不是十进制整数。"); }
            }
            std::int64_t number{};
            if (cell.empty()) { return error(label+"缺少整数。"); }
            const auto parsed=std::from_chars(cell.data(),cell.data()+cell.size(),number,10);
            if (parsed.ec!=std::errc{} || parsed.ptr!=cell.data()+cell.size()) {
                return error(label+"不是有效的有符号 64 位十进制整数。");
            }
            values.push_back({column.id,DataValue::integer(number)});
        }
        if (end==std::string_view::npos) {
            if (i+1<parser.columns.size()) { return error("报文缺少第 "+std::to_string(i+2)+" 列「"+parser.columns[i+1].name+"」。"); }
            break;
        }
        if (i+1==parser.columns.size()) { return error("报文多出第 "+std::to_string(i+2)+" 列。"); }
        body.remove_prefix(end+parser.delimiter.size());
    }
    return values;
}

core::Result<std::vector<core::DataFieldValue>> parse_plc_event_fields(
    const std::vector<workflow::EventColumn>& columns, std::span<const std::uint8_t> bytes)
{
    using namespace core;
    using namespace workflow;
    std::vector<DataFieldValue> fields;
    for (const auto& column : columns) {
        const auto fail = [&](std::string msg) { return Diagnostic{ErrorCode::InvalidValue,Severity::Error,{},"字段「"+column.name+"」"+msg}; };
        if (!column.slice) return fail("缺少字节范围。");
        const auto& slice = *column.slice;
        if (slice.size == 0 || slice.offset > bytes.size() || slice.size > bytes.size()-slice.offset)
            return fail("超出本次应答的数据区。");
        const auto source = bytes.subspan(slice.offset,slice.size);
        std::vector<std::uint8_t> octets(source.begin(),source.end());
        if (column.type == EventColumnType::Bytes) {
            fields.push_back({column.id,DataValue::binary(std::move(octets))});
            continue;
        }
        if ((slice.swap_bytes || slice.reverse_words) && octets.size()%2) return fail("字序调整需要偶数字节。");
        if (slice.reverse_words) std::ranges::reverse(octets);
        if (slice.swap_bytes != slice.reverse_words) {
            for (std::size_t i=0;i<octets.size();i+=2) std::swap(octets[i],octets[i+1]);
        }
        if (column.type == EventColumnType::Text) {
            if (std::ranges::any_of(octets,[](auto b){ return b > 127; })) return fail("含非 ASCII 字节。");
            fields.push_back({column.id,std::get<DataValue>(DataValue::string(std::string(octets.begin(),octets.end())))});
            continue;
        }
        if (column.type==EventColumnType::Int64 && octets.size()!=1 && octets.size()!=2 && octets.size()!=4)
            return fail("无符号整数字段需要 1、2 或 4 字节。");
        if (column.type==EventColumnType::Float64 && octets.size()!=4 && octets.size()!=8)
            return fail("浮点字段需要 4 或 8 字节。");
        std::uint64_t bits=0;
        for (auto b:octets) bits=(bits<<8)|b;
        if (column.type==EventColumnType::Int64) fields.push_back({column.id,DataValue::integer(static_cast<std::int64_t>(bits))});
        else {
            const double number=octets.size()==4 ? static_cast<double>(std::bit_cast<float>(static_cast<std::uint32_t>(bits))) : std::bit_cast<double>(bits);
            auto value=DataValue::real(number);
            if (auto* issue=std::get_if<Diagnostic>(&value)) return fail(issue->message);
            fields.push_back({column.id,std::get<DataValue>(std::move(value))});
        }
    }
    return fields;
}

core::Result<std::vector<core::DataFieldValue>> parse_event_message(
    const workflow::DelimitedEventText& parser, std::span<const std::uint8_t> bytes)
{
    using namespace workflow;
    const std::string_view text=bytes.empty()?std::string_view{}:
        std::string_view(reinterpret_cast<const char*>(bytes.data()),bytes.size());
    std::optional<std::vector<std::uint8_t>> decoded;
    if(parser.options.format==EventInputFormat::HexText) {
        decoded=core::decode_hex(text);
        if(!decoded) return core::Diagnostic{core::ErrorCode::InvalidValue,core::Severity::Error,{},"正文需要偶数个十六进制字符。"};
        bytes=*decoded;
    }
    if(parser.options.length) {
        const auto count=parser.options.format==EventInputFormat::Text
            ? static_cast<std::size_t>(std::ranges::count_if(bytes,[](auto c){return (c&0xc0)!=0x80;})) : bytes.size();
        if(count!=*parser.options.length) return core::Diagnostic{core::ErrorCode::InvalidValue,core::Severity::Error,{},"报文长度与规则不符。"};
    }
    return parser.options.format==EventInputFormat::Text ? parse_event_fields(parser,text) : parse_plc_event_fields(parser.columns,bytes);
}

std::optional<std::string> unmatched_event_field(const std::vector<workflow::EventColumn>& columns,
    const std::vector<core::DataFieldValue>& values, bool match_any, std::span<const core::DataFieldValue> previous,
    std::vector<std::optional<bool>>* comparisons)
{
    using namespace workflow;
    std::optional<std::string> mismatch;
    bool any_passed=false;
    if(comparisons) comparisons->assign(columns.size(),std::nullopt);
    for (std::size_t i=0;i<columns.size();++i) {
        const auto& column=columns[i];
        const auto& value=values.at(i).value;
        const auto* last=i<previous.size()?&previous[i].value:nullptr;
        const auto equals=[&](const core::DataValue& v) {
            if (!column.condition) return true;
            return std::visit([&](const auto& condition){
            using T=std::decay_t<decltype(condition)>;
            if constexpr (std::is_same_v<T,std::string>) {
                if(auto raw=v.as_binary()) return core::decode_hex(condition)==*raw;
                return v.as_string() && *v.as_string()==condition;
            }
            else if constexpr (std::is_same_v<T,workflow::EventIntegerBounds>) return v.as_int64() &&
                *v.as_int64()>=condition.min && *v.as_int64()<=condition.max;
            else return v.as_float64() && *v.as_float64()>=condition.min && *v.as_float64()<=condition.max;
            },*column.condition);
        };
        bool match{};
        switch(column.comparison) {
        case EventComparison::Equal:
            if(!column.condition) continue;
            match=equals(value); break;
        case EventComparison::NotEqual: match=!equals(value); break;
        case EventComparison::ChangedTo: match=last && !equals(*last) && equals(value); break;
        case EventComparison::Rising: case EventComparison::Falling:
            if(last && last->as_int64() && value.as_int64()) {
                const bool was_one=*last->as_int64()==1, is_one=*value.as_int64()==1;
                match=column.comparison==EventComparison::Rising ? !was_one && is_one : was_one && !is_one;
            }
            break;
        }
        if(comparisons) (*comparisons)[i]=match;
        any_passed |= match;
        if(!match && !mismatch) {
            mismatch="字段「"+column.name+"」未满足匹配条件。";
        }
    }
    return match_any && any_passed ? std::nullopt : mismatch;
}

core::Result<std::vector<std::uint8_t>> event_reply_bytes(const workflow::TcpEventReply& reply,
    const std::vector<core::DataFieldValue>& values)
{
    using namespace core;
    if (!reply.pattern) return reply.bytes;
    auto pattern=parse_send_pattern(*reply.pattern,false);
    if (auto* issue=std::get_if<Diagnostic>(&pattern)) return *issue;
    auto result=render_send_pattern(std::get<SendPattern>(pattern),[&](const InputId& id)->const DataValue* {
        const auto field=std::ranges::find_if(values,[&](const auto& x){return x.id.text()==id.text();});
        return field==values.end() ? nullptr : &field->value;
    });
    if (auto* issue=std::get_if<Diagnostic>(&result)) return *issue;
    const auto& bytes=std::get<std::string>(result);
    if (bytes.size()>workflow::communication_event_max_bytes) return Diagnostic{ErrorCode::SizeOverflow,Severity::Error,{},"事件回复大于 64 KiB。"};
    return std::vector<std::uint8_t>(bytes.begin(),bytes.end());
}

core::Result<std::monostate> validate_communication_event(const workflow::Solution& solution,
    const workflow::CommunicationEventRule& rule)
{
    using namespace core;
    using namespace workflow;
    if (auto shape = validate_communication_event_shape(solution, rule); std::holds_alternative<Diagnostic>(shape)) { return shape; }
    const auto device = std::ranges::find(solution.resources, rule.device, &ResourceDefinition::id);
    const auto endpoint = communication_endpoint(*device);
    if (const auto* failure = std::get_if<Diagnostic>(&endpoint)) { return *failure; }
    const auto* plc = std::get_if<PlcPollEvent>(&rule.source);
    if (!plc) {
        const auto& t=std::get<TcpFrameEvent>(rule.source);
        const auto& transport=std::get<CommunicationEndpoint>(endpoint).transport;
        if(transport.kind==CommunicationTransportKind::SimulatedController && !transport.controller.input_count)
            return Diagnostic{ErrorCode::MissingCapability,Severity::Error,{},"当前光源控制器没有 IO 输入。"};
        if(t.uploaded && *t.uploaded!=TcpFrameEvent::StringMatch::Any && (!t.equals || t.equals->empty()))
            return Diagnostic{ErrorCode::InvalidValue,Severity::Error,{},"字符串匹配需要非空的触发字符。"};
        return std::monostate{};
    }
    const auto& table = std::get<CommunicationEndpoint>(endpoint).addresses;
    const auto check = [&](PlcAddressId id, PlcFunction function) -> Result<std::monostate> {
        const bool reading = function == PlcFunction::ReadHolding;
        const auto fail = [&](ErrorCode code, std::string reason) {
            Diagnostic d{code, Severity::Error, {}, "通信事件 " + rule.name + " [" + rule.id.to_string() + "] "
                + (reading ? "接收地址 " : "回复地址 ") + id.to_string() + " " + reason};
            d.location.resource = rule.device; d.location.solution = solution.id;
            return d;
        };
        if (!table) { return fail(ErrorCode::ResourceNotFound, "所在设备未定义 PLC 地址表。"); }
        const auto row = std::ranges::find(*table, id, &PlcAddressItem::id);
        if (row == table->end()) { return fail(ErrorCode::ResourceNotFound, "不在来源设备的地址表中。"); }
        if ((row->function==PlcFunction::ReadHolding) != reading) { return fail(ErrorCode::ResourceKindMismatch, reading ? "需要 FC03 读地址。" : "需要 FC06 写地址。"); }
        if (reading && !row->poll_interval_ms && !row->follows) { return fail(ErrorCode::InvalidResource, "未启用轮询，无法产生事件。"); }
        if(!reading) {
            const auto& reply=std::get<PlcEventReply>(*rule.reply);
            auto parsed=parse_plc_value(*row,reply.typed_value.value_or(std::to_string(reply.value)));
            if(auto* e=std::get_if<Diagnostic>(&parsed)) return *e;
            auto encoded=encode_plc_value(*row,std::get<PlcValue>(parsed));
            if(auto* e=std::get_if<Diagnostic>(&encoded)) return *e;
        }
        if (reading) {
            if (row->quantity != 1 && (plc->equals || std::ranges::any_of(rule.targets,[](const auto& t){return t.input.has_value();})))
                return fail(ErrorCode::TypeMismatch,"为多寄存器，请将单值条件或流程输入改绑至解析字段。");
            for (const auto& col : plc->columns) {
                const auto& s=*col.slice;
                const std::uint32_t size=2u*row->quantity;
                if (s.offset>=size || s.size>size-s.offset) return fail(ErrorCode::ConstraintViolation,"中的字段「"+col.name+"」超出应答数据区。");
            }
        }
        return std::monostate{};
    };
    if (auto read = check(plc->address, PlcFunction::ReadHolding); std::holds_alternative<Diagnostic>(read)) { return read; }
    if (rule.reply) { return check(std::get<PlcEventReply>(*rule.reply).address, PlcFunction::WriteSingle); }
    return std::monostate{};
}

} // namespace visionpro::infrastructure
