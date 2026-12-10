#include "communication_loopback.hpp"
#include <iostream>

using namespace visionpro::test::loopback;
using Bytes = std::vector<std::uint8_t>;

int main()
{
    try {
        const auto decode = [](const ConfigValue& value, std::string_view adapter) {
            return communication_endpoint({take(IdFactory::generate<ResourceId>()), "fixture", ResourceKind::Device,
                DeviceResource{take(SchemaIdFactory::parse<SchemaId>(adapter)), value}});
        };
        const auto rejected = [](const auto& result) { return std::holds_alternative<Diagnostic>(result); };
        const auto replace = [](const ConfigValue& record, std::string_view name, const ConfigValue& value) {
            auto fields = *record.fields();
            for (auto& f : fields) { if (f.id.text() == name) { f.value = value; return take(ConfigValue::record(record.type(), fields)); } }
            throw std::runtime_error("Missing fixture field.");
        };
        const auto config = [](PlcAddressTable rows, std::optional<std::uint32_t> interval = {}) {
            return communication_config("127.0.0.1", 502, 7, {}, rows, {}, interval);
        };
        const auto tcp = "visionpro.tcp", plc = "visionpro.modbus.tcp";
        auto old = take(config({}));
        auto managed = take(communication_config("127.0.0.1", 502, 7, CommunicationSettings{}));
        auto old_book = take(config(std::vector<PlcAddressItem>{}));
        check(old.type().schema_version() == 1 && managed.type().schema_version() == 2 && old_book.type().schema_version() == 3,
            "An old project was rewritten in the policy format.");
        check(!take(decode(old, tcp)).receive_delimiter && !take(decode(old, plc)).addresses &&
            take(decode(old_book, plc)).addresses->empty(), "Legacy endpoint defaults changed.");
        PlcAddressItem a{take(IdFactory::generate<PlcAddressId>()), "read", PlcFunction::ReadHolding, 16, 321, 500, true};
        auto w = a; w.id = take(IdFactory::generate<PlcAddressId>()); w.function = PlcFunction::WriteSingle;
        w.poll_interval_ms.reset(); w.suppress_duplicates = false;
        std::vector<PlcAddressItem> rows{a, w};
        auto policy = take(config(rows));
        auto decoded = take(decode(policy, plc));
        check(policy.type().schema_version() == 4 && decoded.addresses == rows && !decoded.settings && decoded.poll_interval_ms == 500,
            "Poll options changed connection intent or address meaning.");
        check(take(config(decoded.addresses, decoded.poll_interval_ms)) == policy, "Poll config roundtrip changed bytes.");
        check(!take(decode(take(config({}, 2000)), plc)).addresses, "Preset interval created an address table.");
        auto delim = take(communication_config("127.0.0.1", 502, 7, {}, {}, Bytes{0, 0xff, 10}));
        check(take(decode(delim, tcp)).receive_delimiter == Bytes{0, 0xff, 10} && rejected(decode(delim, plc)) &&
            rejected(decode(policy, tcp)), "Binary delimiter lost or accepted for the wrong protocol.");
        check(rejected(communication_config("127.0.0.1", 502, 7, {}, {}, Bytes{})) &&
            rejected(communication_config("127.0.0.1", 502, 7, {}, {}, Bytes(257))) &&
            rejected(communication_config("127.0.0.1", 502, 7, {}, rows, Bytes{10})), "Invalid delimiter was accepted.");
        check(rejected(config(rows, 60001)) && rejected(config({}, 0)) &&
            rejected(decode(replace(policy, "poll_interval_ms", ConfigValue::none(DataType::integer())), plc)) &&
            rejected(decode(replace(policy, "poll_interval_ms", ConfigValue::some(ConfigValue::integer(-1))), plc)) &&
            rejected(decode(replace(delim, "receive_delimiter", ConfigValue::some(ConfigValue::binary({}))), tcp)),
            "Malformed stored policy was accepted.");
        auto block = a;
        block.quantity = 125;
        check(take(decode(take(config(std::vector{block})), plc)).addresses == std::vector{block}, "Maximum FC03 quantity not preserved.");
        block.address = 65535;
        check(rejected(config(std::vector{block})), "Read crossed the holding register address range.");
        w.quantity = 2;
        check(rejected(config(std::vector{w})), "FC06 accepted multiple registers.");
        check(rejected(decode(take(communication_config("127.0.0.1", 502, 7, {}, {}, {}, {}, TcpReceiveMode::ReadChunk)), plc)),
            "Modbus accepted TCP read-chunk framing.");
        rows[1].poll_interval_ms = 500;
        check(rejected(config(rows)), "A write address was enabled for polling.");
        rows[1].function = PlcFunction::ReadHolding; rows[1].poll_interval_ms = 750;
        check(rejected(config(rows)), "Different intervals on the same device were merged silently.");
        rows[1].poll_interval_ms.reset(); rows[1].suppress_duplicates = true;
        check(rejected(config(rows)), "Deduplication was enabled for an unpolled address.");
        return 0;
    } catch (const std::exception& ex) { std::cerr << ex.what() << '\n'; return 1; }
}
